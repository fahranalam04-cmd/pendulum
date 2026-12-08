// pendulum: the command-line tool. Milestone 1 provides `validate`,
// `inspect` and `run --invoke`; WASI, the debugger and record/replay arrive
// in later milestones.
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include <algorithm>
#include <chrono>
#include <iostream>
#include <random>

#include "debug/session.h"
#include "debugger.h"
#include "runtime/exec.h"
#include "runtime/fast.h"
#include "runtime/linker.h"
#include "runtime/planted.h"
#include "wasi/wasi.h"
#include "wasm/module.h"

using namespace pendulum;

namespace {

int usage() {
  std::fprintf(stderr,
               "usage:\n"
               "  pendulum validate [--wasm2] <file.wasm>\n"
               "  pendulum inspect  [--wasm2] [--code] <file.wasm>\n"
               "  pendulum run      [options] <file.wasm> [program arguments...]\n"
               "      --dir HOST[::GUEST]    give the program a directory (repeatable)\n"
               "      --env NAME=VALUE       set an environment variable (repeatable)\n"
               "      --invoke EXPORT        call this export instead of _start;\n"
               "                             the arguments are then numbers\n"
               "      --fuel N               stop after N instructions (a recording or a replay too)\n"
               "      --max-memory-pages N   per-memory limit (64 KiB pages)\n"
               "      --max-call-depth N     call stack limit in frames\n"
               "      --engine NAME          reference (default), fast, or one fast variant:\n"
               "                             fast-switch, fast-goto, fast-tail, each also with -plain\n"
               "      --stats FILE           write the step count and engine statistics to FILE\n"
               "      --deterministic        give the program a fixed clock and fixed \"random\" bytes,\n"
               "                             so that every run takes exactly the same steps\n"
               "      --record FILE          record the run: save every answer the host gave to FILE\n"
               "      --replay FILE          replay a recording: the host is not consulted or touched\n"
               "      --hashes FILE, --hash-every N   write a checksum of the whole state every N steps\n"
               "      --checkpoint-interval N         steps between checkpoints while recording\n"
               "      --checkpoint-budget MB          bound on checkpoint memory (default 256; 0: none); older\n"
               "                                      checkpoints are thinned out to stay within it\n"
               "      --trace-wasi           log every WASI call and its result to stderr\n"
               "      --wasm2                accept WebAssembly 2.0 only\n"
               "  pendulum debug    [run options] [--script FILE] <file.wasm> [program arguments...]\n"
               "      the debugger: break, step, next, finish, continue, their reverse- forms, goto,\n"
               "      watch, last-write, backtrace, locals, stack, x; commands from FILE or standard input\n"
               "  pendulum --version\n");
  return 2;
}

std::optional<std::vector<u8>> read_file(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::nullopt;
  return std::vector<u8>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

std::shared_ptr<const Module> load(const std::string& path, Features features) {
  const auto bytes = read_file(path);
  if (!bytes) {
    std::fprintf(stderr, "error: cannot read %s\n", path.c_str());
    return nullptr;
  }
  auto m = load_module(*bytes, features);
  if (!m) {
    std::fprintf(stderr, "%s: %s module: %s (at offset 0x%zx)\n", path.c_str(),
                 error_kind_name(m.error().kind), m.error().message.c_str(), m.error().offset);
    return nullptr;
  }
  return *m;
}

std::string func_label(const Module& m, u32 index) {
  const auto it = m.func_names.find(index);
  return it != m.func_names.end() ? "$" + it->second : "func[" + std::to_string(index) + "]";
}

void print_value(const Value& v) {
  switch (v.type.kind) {
    case ValType::I32: std::printf("%d:i32", static_cast<i32>(v.as_i32())); break;
    case ValType::I64: std::printf("%lld:i64", static_cast<long long>(v.as_i64())); break;
    case ValType::F32: std::printf("%.9g:f32", static_cast<double>(v.as_f32())); break;
    case ValType::F64: std::printf("%.17g:f64", v.as_f64()); break;
    case ValType::V128:
      std::printf("0x%016llx%016llx:v128", static_cast<unsigned long long>(v.hi),
                  static_cast<unsigned long long>(v.lo));
      break;
    default:
      if (v.is_null_ref()) std::printf("null:%s", to_string(v.type).c_str());
      else std::printf("ref(%llu):%s", static_cast<unsigned long long>(v.ref_payload()), to_string(v.type).c_str());
  }
}

int inspect(const Module& m, bool with_code) {
  std::printf("types: %zu, functions: %zu (%u imported), tables: %zu, memories: %zu, globals: %zu\n",
              m.types.size(), m.funcs.size(), m.num_imported_funcs, m.tables.size(), m.memories.size(),
              m.globals.size());
  std::printf("element segments: %zu, data segments: %zu\n", m.elems.size(), m.datas.size());
  for (const Import& i : m.imports) std::printf("import %s.%s\n", i.module.c_str(), i.name.c_str());
  for (const Export& e : m.exports) {
    static const char* kinds[] = {"func", "table", "memory", "global", "tag"};
    std::printf("export %s %s[%u]", e.name.c_str(), kinds[static_cast<int>(e.kind)], e.index);
    if (e.kind == ExternKind::Func) std::printf(" %s", to_string(m.func_type(e.index)).c_str());
    std::printf("\n");
  }
  if (!with_code) return 0;
  for (u32 i = 0; i < m.code.size(); ++i) {
    const u32 index = m.num_imported_funcs + i;
    const Code& c = m.code[i];
    std::printf("\n%s %s  ; %zu instructions, frame %u slots\n", func_label(m, index).c_str(),
                to_string(m.func_type(index)).c_str(), c.instrs.size(), c.max_slots);
    for (u32 pc = 0; pc < c.instrs.size(); ++pc) {
      const Instr& ins = c.instrs[pc];
      std::printf("  %5u  %06x  %s", pc, c.offsets[pc], op_info(ins.opcode()).name);
      switch (ins.opcode()) {
        case Op::Br:
        case Op::BrIf:
          std::printf(" -> %u (carry %u, height %u)", ins.a, static_cast<u32>(ins.b), static_cast<u32>(ins.b >> 32));
          break;
        case Op::If:
        case Op::Else: std::printf(" -> %u", ins.a); break;
        case Op::Call:
        case Op::ReturnCall: std::printf(" %s", func_label(m, ins.a).c_str()); break;
        case Op::I32Const: std::printf(" %d", static_cast<i32>(ins.b)); break;
        case Op::I64Const: std::printf(" %lld", static_cast<long long>(ins.b)); break;
        case Op::LocalGet:
        case Op::LocalSet:
        case Op::LocalTee: std::printf(" slot %u", ins.a); break;
        default:
          if (ins.a || ins.b) std::printf(" %u %llu", ins.a, static_cast<unsigned long long>(ins.b));
      }
      std::printf("\n");
    }
  }
  return 0;
}

struct RunOptions {
  std::string file;
  std::string invoke_export;        // empty: run the WASI command (_start)
  std::vector<std::string> args;    // program arguments (after the file)
  std::vector<std::string> env;
  std::vector<WasiPreopen> dirs;
  u64 fuel = kNoStepLimit;
  StoreLimits limits;
  bool trace_wasi = false;
  std::string engine = "reference";
  std::string stats_file;
  bool deterministic = false;
  // Time travel (docs/DESIGN.md section 9).
  std::string record_file;   // save the input log here
  std::string replay_file;   // answer host calls from this log instead of the host
  std::string hashes_file;   // write "step hash" lines here
  u64 hash_every = 0;        // ... every this many steps (and at the end)
  u64 checkpoint_interval = 0;  // 0: the session's default
  u64 checkpoint_budget_mb = ~u64{0};  // all ones: the session's default; 0: no bound
  bool debug = false;           // `pendulum debug`: the command-line debugger
  std::string script_file;      // ... reading its commands from here instead of standard input
  bool session = false;         // run under a session even with none of the above
  bool no_time_travel = false;  // ... but without tracking, checkpoints or log
  u64 reverse_samples = 0;      // after the run, time this many single reverse steps at random positions
};

// A session's run of the program: recording or replaying, with state hashes
// at regular steps if asked for. Returns the process exit code.
int run_session(Store& store, const Module& module, const RunOptions& opt, u32 func, std::span<const Value> args,
                bool print_results) {
  // A recording names the module it was made from, so that it is not
  // replayed against another one.
  char module_digest[17];
  std::snprintf(module_digest, sizeof module_digest, "%016llx",
                static_cast<unsigned long long>(checksum_bytes(module.bytes.data(), module.bytes.size())));
  SessionOptions so;
  if (opt.checkpoint_interval) so.checkpoint_interval = opt.checkpoint_interval;
  if (opt.checkpoint_budget_mb != ~u64{0}) so.checkpoint_budget_bytes = opt.checkpoint_budget_mb << 20;
  so.time_travel = !opt.no_time_travel;
  Session session(store, so);
  if (!opt.replay_file.empty()) {
    std::string digest;
    std::optional<InputLog> log = load_log(opt.replay_file, digest);
    if (!log) {
      std::fprintf(stderr, "error: cannot read the recording %s\n", opt.replay_file.c_str());
      return 1;
    }
    if (digest.substr(0, 16) != module_digest) {
      std::fprintf(stderr, "error: %s was recorded from a different module\n", opt.replay_file.c_str());
      return 1;
    }
    session.use_log(std::move(*log), true);
  }
  if (const Trap trap = session.start(func, args); trap != Trap::None) {
    std::fprintf(stderr, "trap: %s\n", trap_message(trap));
    return 134;
  }
  std::FILE* hashes = opt.hashes_file.empty() ? nullptr : std::fopen(opt.hashes_file.c_str(), "w");
  // --fuel stops the session at that step, as it stops a plain run: a
  // recording then ends there, a replay goes no further (and never past
  // its log into live host calls), and the last hash is that step's.
  const u64 fuel = opt.fuel;
  StopInfo end;
  if (opt.hash_every && hashes) {
    for (u64 step = opt.hash_every;; step += opt.hash_every) {
      end = session.run_to(std::min(step, fuel));
      std::fprintf(hashes, "%llu %016llx\n", static_cast<unsigned long long>(session.now()),
                   static_cast<unsigned long long>(session.state_hash()));
      if (end.ended() || session.now() >= fuel) break;
    }
  } else {
    end = session.run_to(fuel);
  }
  if (hashes) std::fclose(hashes);
  const bool stopped_by_fuel = !end.ended() && session.now() >= fuel;
  // Reverse-step latency: from random positions of the finished run, how
  // long "one step back" takes (restore the checkpoint before it, replay to
  // it). Getting to each position is timed separately, as a jump: where
  // old checkpoints have been thinned out that is the long part.
  const u64 end_step = session.now();
  std::vector<double> reverse_ms, jump_ms;
  if (opt.reverse_samples && end.ended() && end.stop != Stop::Diverged && end_step > 0 && so.time_travel) {
    std::mt19937_64 rng(20261205);
    for (u64 i = 0; i < opt.reverse_samples; ++i) {
      const u64 at = 1 + rng() % end_step;
      const auto j0 = std::chrono::steady_clock::now();
      session.run_to(at);
      jump_ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - j0).count());
      const auto t0 = std::chrono::steady_clock::now();
      session.run_to(at - 1);
      reverse_ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    std::sort(reverse_ms.begin(), reverse_ms.end());
    std::sort(jump_ms.begin(), jump_ms.end());
    session.run();  // back to the end, so that what follows describes the whole run
  }
  if (!opt.record_file.empty() && !save_log(opt.record_file, session.log(), module_digest)) {
    std::fprintf(stderr, "error: cannot write the recording %s\n", opt.record_file.c_str());
    return 1;
  }
  if (!opt.stats_file.empty()) {
    if (std::FILE* f = std::fopen(opt.stats_file.c_str(), "w")) {
      std::fprintf(f,
                   "{\"engine\": \"%s\", \"steps\": %llu, \"state_hash\": \"%016llx\", \"time_travel\": %s, "
                   "\"checkpoint_interval\": %llu, \"checkpoint_budget_bytes\": %llu, \"checkpoints\": %llu, "
                   "\"checkpoints_thinned\": %llu, \"checkpoint_bytes\": %llu, "
                   "\"log_entries\": %llu, \"log_bytes\": %llu, \"stopped_by_fuel\": %s",
                   opt.engine.c_str(), static_cast<unsigned long long>(session.now()),
                   static_cast<unsigned long long>(session.state_hash()), so.time_travel ? "true" : "false",
                   static_cast<unsigned long long>(so.checkpoint_interval),
                   static_cast<unsigned long long>(so.checkpoint_budget_bytes),
                   static_cast<unsigned long long>(session.checkpoints().size()),
                   static_cast<unsigned long long>(session.checkpoints_thinned()),
                   static_cast<unsigned long long>(session.checkpoint_bytes()),
                   static_cast<unsigned long long>(session.log().entries.size()),
                   static_cast<unsigned long long>(session.log().bytes()), stopped_by_fuel ? "true" : "false");
      if (!reverse_ms.empty()) {
        const std::size_t n = reverse_ms.size();
        std::fprintf(f, ", \"reverse_step_ms\": {\"samples\": %zu, \"median\": %.4f, \"p99\": %.4f, \"max\": %.4f}", n,
                     reverse_ms[n / 2], reverse_ms[std::min(n - 1, n * 99 / 100)], reverse_ms[n - 1]);
        std::fprintf(f, ", \"jump_ms\": {\"samples\": %zu, \"median\": %.4f, \"p99\": %.4f, \"max\": %.4f}", n,
                     jump_ms[n / 2], jump_ms[std::min(n - 1, n * 99 / 100)], jump_ms[n - 1]);
      }
      std::fprintf(f, "}\n");
      std::fclose(f);
    }
  }
  switch (end.stop) {
    case Stop::Exited: return static_cast<int>(end.exit_code);
    case Stop::Trapped:
      std::fprintf(stderr, "trap: %s (after %llu steps)\n", trap_message(end.trap),
                   static_cast<unsigned long long>(session.now()));
      return 134;
    case Stop::Diverged:
      std::fprintf(stderr, "error: %s\n", end.message.c_str());
      return 3;
    default: break;
  }
  if (stopped_by_fuel) {
    // As a plain run reports it (run() below).
    std::fprintf(stderr, "trap: %s (after %llu steps)\n", trap_message(Trap::FuelExhausted),
                 static_cast<unsigned long long>(session.now()));
    return 134;
  }
  if (print_results) {
    std::vector<Value> values;
    u32 n = 0;
    for (ValType t : store.funcs[func].type->results) {
      Value v{t, session.thread().slots[n++], 0};
      if (t.kind == ValType::V128) v.hi = session.thread().slots[n++];
      values.push_back(v);
    }
    for (std::size_t i = 0; i < values.size(); ++i) {
      if (i) std::printf(" ");
      print_value(values[i]);
    }
    if (!values.empty()) std::printf("\n");
  }
  return 0;
}

// Writes what `--stats` asks for: one JSON object. The step count is exact
// for both engines, so equal counts are evidence the engines took the same
// path through the program.
void write_stats(const RunOptions& opt, const Store& store, const InvokeResult& r) {
  if (opt.stats_file.empty()) return;
  std::FILE* f = std::fopen(opt.stats_file.c_str(), "w");
  if (!f) return;
  std::fprintf(f, "{\"engine\": \"%s\", \"steps\": %llu", opt.engine.c_str(),
               static_cast<unsigned long long>(r.steps));
  if (const FastState* fs = store.fast.get()) {
    std::fprintf(f,
                 ", \"dispatch\": \"%s\", \"fusion\": %s, \"functions_translated\": %llu, "
                 "\"functions_left_to_reference\": %llu, \"source_instructions\": %llu, "
                 "\"fast_instructions\": %llu, \"source_instructions_left_to_reference\": %llu",
                 dispatch_name(fs->options.dispatch), fs->options.fusion ? "true" : "false",
                 static_cast<unsigned long long>(fs->functions_translated),
                 static_cast<unsigned long long>(fs->functions_unusable),
                 static_cast<unsigned long long>(fs->source_instrs),
                 static_cast<unsigned long long>(fs->fast_instrs),
                 static_cast<unsigned long long>(fs->fallback_instrs));
  }
  // The state the run ended in. A run stopped by --fuel is at an exact step,
  // so its thread is part of the hash; that makes "the state at step N"
  // comparable between engines.
  const bool paused = r.trap == Trap::FuelExhausted && store.main_thread;
  std::fprintf(f, ", \"stopped_by_fuel\": %s, \"state_hash\": \"%016llx\"", paused ? "true" : "false",
               static_cast<unsigned long long>(hash_state(store, paused ? store.main_thread.get() : nullptr)));
  std::fprintf(f, "}\n");
  std::fclose(f);
}

int run(std::shared_ptr<const Module> m, const RunOptions& opt) {
  Store store(opt.limits);
  if (!select_engine(store, opt.engine)) {
    std::fprintf(stderr, "pendulum: unknown or unavailable engine: %s\n", opt.engine.c_str());
    return 2;
  }
  Linker linker;
  WasiConfig config;
  // argv[0] is the file's name without its directory, as wasmtime does it;
  // programs derive paths from it and the host path means nothing to them.
  const std::size_t slash = opt.file.find_last_of("/\\");
  config.args.push_back(slash == std::string::npos ? opt.file : opt.file.substr(slash + 1));
  if (opt.invoke_export.empty()) config.args.insert(config.args.end(), opt.args.begin(), opt.args.end());
  config.env = opt.env;
  config.preopens = opt.dirs;
  std::vector<std::string> wasi_errors;
  DeterministicWasiHost deterministic_host;
  Wasi wasi(config, opt.deterministic ? &deterministic_host : nullptr, &wasi_errors);
  for (const std::string& e : wasi_errors) std::fprintf(stderr, "warning: --dir: %s\n", e.c_str());
  wasi.trace = opt.trace_wasi;
  wasi.define(store, linker);

  const Instantiation inst = linker.instantiate(store, m, opt.fuel);
  if (inst.error) {
    std::fprintf(stderr, "link error: %s\n", inst.error->message.c_str());
    return 1;
  }
  if (inst.trap != Trap::None) {
    std::fprintf(stderr, "trap during instantiation: %s\n", trap_message(inst.trap));
    return 134;
  }
  const std::string export_name = opt.invoke_export.empty() ? "_start" : opt.invoke_export;
  const std::optional<Extern> ext = inst.instance->find_export(export_name);
  if (!ext || ext->kind != ExternKind::Func) {
    std::fprintf(stderr, "error: no exported function named %s\n", export_name.c_str());
    return 1;
  }
  const FuncType& type = *store.funcs[ext->addr].type;
  std::vector<Value> args;
  if (!opt.invoke_export.empty()) {
    if (opt.args.size() != type.params.size()) {
      std::fprintf(stderr, "error: %s takes %zu arguments\n", export_name.c_str(), type.params.size());
      return 1;
    }
    for (std::size_t i = 0; i < opt.args.size(); ++i) {
      const char* s = opt.args[i].c_str();
      switch (type.params[i].kind) {
        case ValType::I32: args.push_back(Value::i32(static_cast<u32>(std::strtoll(s, nullptr, 0)))); break;
        case ValType::I64: args.push_back(Value::i64(static_cast<u64>(std::strtoll(s, nullptr, 0)))); break;
        case ValType::F32: args.push_back(Value::f32(std::strtof(s, nullptr))); break;
        case ValType::F64: args.push_back(Value::f64(std::strtod(s, nullptr))); break;
        default:
          std::fprintf(stderr, "error: argument %zu has a type that cannot be given on the command line\n", i);
          return 1;
      }
    }
  } else if (!type.params.empty()) {
    std::fprintf(stderr, "error: _start takes parameters; use --invoke\n");
    return 1;
  }
  if (opt.debug) {
    if (opt.fuel != kNoStepLimit) {
      std::fprintf(stderr, "error: --fuel does not apply to the debugger (use goto <step>)\n");
      return 2;
    }
    SessionOptions so;
    if (opt.checkpoint_interval) so.checkpoint_interval = opt.checkpoint_interval;
    if (opt.checkpoint_budget_mb != ~u64{0}) so.checkpoint_budget_bytes = opt.checkpoint_budget_mb << 20;
    Session session(store, so);
    if (const Trap trap = session.start(ext->addr, args); trap != Trap::None) {
      std::fprintf(stderr, "trap: %s\n", trap_message(trap));
      return 134;
    }
    if (opt.script_file.empty()) return run_debugger(session, *m, *inst.instance, std::cin, false);
    std::ifstream script(opt.script_file);
    if (!script) {
      std::fprintf(stderr, "error: cannot read %s\n", opt.script_file.c_str());
      return 1;
    }
    return run_debugger(session, *m, *inst.instance, script, true);
  }
  if (opt.session || !opt.record_file.empty() || !opt.replay_file.empty() || opt.hash_every)
    return run_session(store, *m, opt, ext->addr, args, !opt.invoke_export.empty());
  const InvokeResult r = invoke(store, ext->addr, args, opt.fuel);
  write_stats(opt, store, r);
  if (r.exited) return static_cast<int>(r.exit_code);
  if (r.trap != Trap::None) {
    std::fprintf(stderr, "trap: %s (after %llu steps)\n", trap_message(r.trap),
                 static_cast<unsigned long long>(r.steps));
    return 134;
  }
  if (!opt.invoke_export.empty()) {
    for (std::size_t i = 0; i < r.values.size(); ++i) {
      if (i) std::printf(" ");
      print_value(r.values[i]);
    }
    if (!r.values.empty()) std::printf("\n");
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) return usage();
  const std::string command = argv[1];
  if (command == "--version") {
    std::printf("pendulum 0.2.0\n");
    return 0;
  }
  Features features = Features::wasm3();
  bool with_code = false;
  RunOptions opt;
  // Options come before the file; everything after the file belongs to the
  // program being run.
  int i = 2;
  for (; i < argc; ++i) {
    const std::string a = argv[i];
    auto value = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
    if (a == "--wasm2") {
      features = Features::wasm2();
    } else if (a == "--engine") {
      const char* v = value();
      if (!v) return usage();
      opt.engine = v;
    } else if (a == "--deterministic") {
      opt.deterministic = true;
    } else if (a == "--record" || a == "--replay" || a == "--hashes" || a == "--script") {
      const char* v = value();
      if (!v) return usage();
      (a == "--record" ? opt.record_file : a == "--replay" ? opt.replay_file : a == "--hashes" ? opt.hashes_file : opt.script_file) = v;
    } else if (a == "--hash-every" || a == "--checkpoint-interval" || a == "--reverse-samples" || a == "--checkpoint-budget") {
      const char* v = value();
      if (!v) return usage();
      (a == "--hash-every" ? opt.hash_every
       : a == "--checkpoint-interval" ? opt.checkpoint_interval
       : a == "--checkpoint-budget" ? opt.checkpoint_budget_mb
       : opt.reverse_samples) = std::strtoull(v, nullptr, 0);
      if (a == "--reverse-samples") opt.session = true;
    } else if (a == "--plant") {
      // A planted bug, for negative controls (test builds only).
      const char* v = value();
      if (!v || !planted::enable(v)) {
        std::fprintf(stderr, "error: unknown planted bug (or planted bugs are not compiled in): %s\n", v ? v : "");
        return 2;
      }
    } else if (a == "--session") {
      opt.session = true;
    } else if (a == "--no-time-travel") {
      opt.session = true;
      opt.no_time_travel = true;
    } else if (a == "--stats") {
      const char* v = value();
      if (!v) return usage();
      opt.stats_file = v;
    } else if (a == "--trace-wasi") {
      opt.trace_wasi = true;
    } else if (a == "--code") {
      with_code = true;
    } else if (a == "--fuel") {
      const char* v = value();
      if (!v) return usage();
      opt.fuel = std::strtoull(v, nullptr, 0);
    } else if (a == "--max-memory-pages") {
      const char* v = value();
      if (!v) return usage();
      opt.limits.max_memory_pages = std::strtoull(v, nullptr, 0);
    } else if (a == "--max-call-depth") {
      const char* v = value();
      if (!v) return usage();
      opt.limits.max_frames = static_cast<u32>(std::strtoull(v, nullptr, 0));
    } else if (a == "--invoke") {
      const char* v = value();
      if (!v) return usage();
      opt.invoke_export = v;
    } else if (a == "--env") {
      const char* v = value();
      if (!v) return usage();
      opt.env.push_back(v);
    } else if (a == "--dir") {
      const char* v = value();
      if (!v) return usage();
      const std::string spec = v;
      const std::size_t sep = spec.find("::");
      if (sep == std::string::npos) opt.dirs.push_back(WasiPreopen{spec, spec});
      else opt.dirs.push_back(WasiPreopen{spec.substr(0, sep), spec.substr(sep + 2)});
    } else if (a == "--") {
      ++i;
      break;
    } else if (a.size() > 1 && a[0] == '-') {
      std::fprintf(stderr, "error: unknown option %s\n", a.c_str());
      return usage();
    } else {
      break;
    }
  }
  if (i >= argc) return usage();
  opt.file = argv[i++];
  for (; i < argc; ++i) opt.args.push_back(argv[i]);

  const std::shared_ptr<const Module> m = load(opt.file, features);
  if (!m) return 1;
  if (command == "validate") {
    std::printf("%s: valid\n", opt.file.c_str());
    return 0;
  }
  if (command == "inspect") return inspect(*m, with_code);
  if (command == "run") return run(m, opt);
  if (command == "debug") {
    opt.debug = true;
    return run(m, opt);
  }
  return usage();
}
