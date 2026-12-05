// The reverse-execution property test (docs/DESIGN.md section 9.3):
//
//   state(run to N, then go back k)  ==  state(run forward to N - k from the start)
//
// The left side is one long-lived session that is pushed forwards and
// backwards to random positions. The right side is a fresh instance each
// time, run forward only, with no write tracking, no checkpoints and no log:
// nothing the left side relies on. The two states are compared by checksum
// and field by field.
//
//   pendulum-ttcheck [options] module.wasm
//       every exported function of a module without imports, with the
//       argument values the differential fuzzer uses
//   pendulum-ttcheck [options] --wasi [--dir H::G] [--env K=V] program.wasm [args...]
//       a WASI program's _start, on the deterministic host
//
//   --trials N        positions to try (default 20), spread over the targets
//   --seed S          for the positions and the checkpoint intervals
//   --engine NAME     reference, fast, ...
//   --plant BUG       switch on a planted bug (negative control)
//   --max-steps N     skip a target that runs longer (default 50,000,000)
//
// Prints one line of JSON. Exit status 0 if every trial agreed, 1 if any did
// not, 2 for a usage error.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "debug/session.h"
#include "runtime/exec.h"
#include "runtime/fast.h"
#include "runtime/linker.h"
#include "runtime/planted.h"
#include "transcript.h"
#include "wasi/wasi.h"
#include "wasm/module.h"

using namespace pendulum;

namespace {

struct Config {
  std::string engine = "reference";
  bool wasi = false;
  WasiConfig wasi_config;
  u64 max_steps = 50'000'000;
};

// One instance of the module, with its own store and its own (deterministic)
// outside world.
struct World {
  Store store;
  Linker linker;
  DeterministicWasiHost host;
  std::unique_ptr<Wasi> wasi;
  Instance* instance = nullptr;
  bool ok = false;

  World(const std::shared_ptr<const Module>& m, const Config& config) {
    if (!select_engine(store, config.engine)) return;
    if (config.wasi) {
      wasi = std::make_unique<Wasi>(config.wasi_config, &host);
      wasi->define(store, linker);
    }
    const Instantiation inst = linker.instantiate(store, m, 10'000'000);
    instance = inst.instance;
    ok = inst.ok();
  }
};

struct Target {
  u32 func_index = 0;  // module function index
  std::vector<Value> args;
  std::string name;
};

std::vector<Target> targets_of(const Module& m, const Config& config) {
  std::vector<Target> out;
  if (config.wasi) {
    if (const Export* e = m.find_export("_start"); e && e->kind == ExternKind::Func)
      out.push_back(Target{e->index, {}, "_start"});
    return out;
  }
  unsigned ordinal = 0;
  for (const Export& e : m.exports) {
    if (e.kind != ExternKind::Func) continue;
    if (ordinal >= static_cast<unsigned>(fuzz::kMaxExportedFunctionsCalled)) break;
    const FuncType& type = m.func_type(e.index);
    Target t;
    t.func_index = e.index;
    t.name = e.name;
    for (unsigned p = 0; p < type.params.size(); ++p) {
      fuzz::ArgGen gen(ordinal, 0, p);
      const ValType vt = type.params[p];
      switch (vt.kind) {
        case ValType::I32: t.args.push_back(Value::i32(gen.i32())); break;
        case ValType::I64: t.args.push_back(Value::i64(gen.i64())); break;
        case ValType::F32: t.args.push_back(Value::f32_bits(gen.f32())); break;
        case ValType::F64: t.args.push_back(Value::f64_bits(gen.f64())); break;
        case ValType::V128: {
          V128 v;
          const u64 lo = gen.next(), hi = gen.next();
          std::memcpy(v.bytes, &lo, 8);
          std::memcpy(v.bytes + 8, &hi, 8);
          t.args.push_back(Value::v128(v));
          break;
        }
        default: t.args.push_back(Value::null_ref(vt)); break;
      }
    }
    out.push_back(std::move(t));
    ++ordinal;
  }
  return out;
}

// Field-by-field comparison of two states that should be the same position
// of the same execution. Returns what differs, or an empty string.
std::string difference(const Session& a, const Store& sa, const Session& b, const Store& sb) {
  if (a.now() != b.now()) return "step";
  if (a.at_end() != b.at_end()) return "ended";
  if (a.at_end() && (a.end().stop != b.end().stop || a.end().trap != b.end().trap || a.end().exit_code != b.end().exit_code))
    return "how it ended";
  const bool trapped = a.at_end() && a.end().stop == Stop::Trapped;
  if (!trapped) {
    const Thread& ta = a.thread();
    const Thread& tb = b.thread();
    if (ta.sp != tb.sp || ta.frames.size() != tb.frames.size()) return "stack depth";
    for (std::size_t i = 0; i < ta.frames.size(); ++i)
      if (ta.frames[i].func != tb.frames[i].func || ta.frames[i].pc != tb.frames[i].pc || ta.frames[i].base != tb.frames[i].base)
        return "frames";
    if (std::memcmp(ta.slots.get(), tb.slots.get(), ta.sp * sizeof(u64)) != 0) return "value stack";
  }
  if (sa.memories.size() != sb.memories.size()) return "memory count";
  for (std::size_t m = 0; m < sa.memories.size(); ++m) {
    if (sa.memories[m]->size() != sb.memories[m]->size()) return "memory size";
    if (std::memcmp(sa.memories[m]->data(), sb.memories[m]->data(), static_cast<std::size_t>(sa.memories[m]->size())) != 0)
      return "memory contents";
  }
  if (sa.globals.size() != sb.globals.size()) return "global count";
  for (std::size_t g = 0; g < sa.globals.size(); ++g)
    if (sa.globals[g].lo != sb.globals[g].lo || sa.globals[g].hi != sb.globals[g].hi) return "globals";
  if (sa.tables.size() != sb.tables.size()) return "table count";
  for (std::size_t t = 0; t < sa.tables.size(); ++t)
    if (sa.tables[t].elems != sb.tables[t].elems) return "tables";
  if (sa.exns.size() != sb.exns.size()) return "exception objects";
  for (std::size_t i = 0; i < sa.instances.size(); ++i) {
    const Instance& ia = *sa.instances[i];
    const Instance& ib = *sb.instances[i];
    for (std::size_t e = 0; e < ia.elems.size(); ++e)
      if (ia.elems[e].refs != ib.elems[e].refs) return "element segments";
    for (std::size_t d = 0; d < ia.datas.size(); ++d)
      if (ia.datas[d].size != ib.datas[d].size) return "data segments";
  }
  if (a.state_hash() != b.state_hash()) return "state checksum";
  return {};
}

int usage() {
  std::fprintf(stderr,
               "usage: pendulum-ttcheck [--trials N] [--seed S] [--engine NAME] [--plant BUG] [--max-steps N]\n"
               "                        [--wasi [--dir H::G] [--env K=V]] module.wasm [args...]\n");
  return 2;
}

}  // namespace

int main(int argc, char** argv) {
  Config config;
  u64 trials = 20, seed = 1;
  std::string path;
  int i = 1;
  for (; i < argc; ++i) {
    const std::string a = argv[i];
    auto value = [&]() -> const char* { return i + 1 < argc ? argv[++i] : nullptr; };
    if (a == "--trials" || a == "--seed" || a == "--max-steps") {
      const char* v = value();
      if (!v) return usage();
      (a == "--trials" ? trials : a == "--seed" ? seed : config.max_steps) = std::strtoull(v, nullptr, 0);
    } else if (a == "--engine") {
      const char* v = value();
      if (!v) return usage();
      config.engine = v;
    } else if (a == "--plant") {
      const char* v = value();
      if (!v || !planted::enable(v)) {
        std::fprintf(stderr, "unknown planted bug (or planted bugs not compiled in): %s\n", v ? v : "");
        return 2;
      }
    } else if (a == "--wasi") {
      config.wasi = true;
    } else if (a == "--dir") {
      const char* v = value();
      if (!v) return usage();
      const std::string spec = v;
      const std::size_t sep = spec.find("::");
      config.wasi_config.preopens.push_back(sep == std::string::npos ? WasiPreopen{spec, spec}
                                                                     : WasiPreopen{spec.substr(0, sep), spec.substr(sep + 2)});
    } else if (a == "--env") {
      const char* v = value();
      if (!v) return usage();
      config.wasi_config.env.push_back(v);
    } else if (a.size() > 1 && a[0] == '-') {
      return usage();
    } else {
      path = a;
      ++i;
      break;
    }
  }
  if (path.empty()) return usage();
  const std::size_t slash = path.find_last_of("/\\");
  config.wasi_config.args.push_back(slash == std::string::npos ? path : path.substr(slash + 1));
  for (; i < argc; ++i) config.wasi_config.args.push_back(argv[i]);

  std::ifstream in(path, std::ios::binary);
  if (!in) {
    std::fprintf(stderr, "cannot read %s\n", path.c_str());
    return 2;
  }
  const std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  auto loaded = load_module(bytes, Features::wasm3());
  u64 done = 0, mismatches = 0, targets_used = 0, steps_forward = 0, went_back = 0, checkpoints = 0, host_calls = 0;
  u64 thinned = 0, snapshots = 0;
  const char* skipped = "";
  if (!loaded) {
    skipped = "the module does not load";
  } else {
    const std::shared_ptr<const Module> m = *loaded;
    const std::vector<Target> targets = targets_of(*m, config);
    std::mt19937_64 rng(seed);
    // The checkpoint interval is part of what is being tested: from "every
    // few steps" to "only the first checkpoint".
    // (But never so small that the run needs more than a few thousand.)
    auto pick_interval = [&rng](u64 end) -> u64 {
      static const u64 choices[] = {1, 3, 16, 100, 1000, 10'000, 1'000'000, u64{1} << 40};
      for (;;) {
        const u64 interval = choices[rng() % (sizeof choices / sizeof choices[0])];
        if (end / interval <= 4000) return interval;
      }
    };
    if (targets.empty()) skipped = "no function to run";
    for (std::size_t t = 0; t < targets.size() && done < trials; ++t) {
      const Target& target = targets[t];
      // Trials for this target: an even share of what is left.
      const u64 share = (trials - done + (targets.size() - t) - 1) / (targets.size() - t);
      // How long is this execution? Found on an instance of its own, so
      // that the interval can be chosen to fit.
      u64 end = 0;
      {
        World probe(m, config);
        if (!probe.ok) {
          skipped = "the module does not instantiate";
          break;
        }
        SessionOptions plain;
        plain.time_travel = false;
        Session sp(probe.store, plain);
        if (sp.start(probe.instance->funcs[target.func_index], target.args) != Trap::None) continue;
        sp.run_to(config.max_steps);
        if (!sp.at_end()) continue;  // too long for this test
        end = sp.now();
      }
      if (end == 0) continue;
      World a(m, config);
      if (!a.ok) break;
      SessionOptions options;
      options.checkpoint_interval = pick_interval(end);
      // So is the bound on checkpoint memory: none, one so small that
      // everything that may be thinned out is, and sizes in between.
      static const u64 budgets[] = {0, 1, 96 << 10, 512 << 10, 8 << 20};
      options.checkpoint_budget_bytes = budgets[rng() % (sizeof budgets / sizeof budgets[0])];
      Session sa(a.store, options);
      if (sa.start(a.instance->funcs[target.func_index], target.args) != Trap::None) continue;
      sa.run();
      if (sa.now() != end) {
        ++mismatches;
        std::fprintf(stderr, "MISMATCH %s: function %s ends after %llu steps when recorded, %llu when not\n",
                     path.c_str(), target.name.c_str(), static_cast<unsigned long long>(sa.now()),
                     static_cast<unsigned long long>(end));
        continue;
      }
      ++targets_used;
      steps_forward += end;
      for (u64 trial = 0; trial < share; ++trial) {
        const u64 n = 1 + rng() % end;
        const u64 k = 1 + rng() % n;
        sa.run_to(n);
        // Now and then, a pinned checkpoint in the middle of history.
        if (rng() % 6 == 0 && !sa.at_end()) {
          sa.snapshot();
          ++snapshots;
        }
        sa.run_to(n - k);
        went_back += k;
        World b(m, config);
        SessionOptions plain;
        plain.time_travel = false;
        Session sb(b.store, plain);
        std::string diff = "the fresh instance did not start";
        if (b.ok && sb.start(b.instance->funcs[target.func_index], target.args) == Trap::None) {
          sb.run_to(n - k);
          diff = difference(sa, a.store, sb, b.store);
        }
        ++done;
        if (!diff.empty()) {
          ++mismatches;
          std::fprintf(stderr,
                       "MISMATCH %s: function %s, run to %llu, back %llu, checkpoint interval %llu, budget %llu: %s differs\n",
                       path.c_str(), target.name.c_str(), static_cast<unsigned long long>(n),
                       static_cast<unsigned long long>(k), static_cast<unsigned long long>(options.checkpoint_interval),
                       static_cast<unsigned long long>(options.checkpoint_budget_bytes), diff.c_str());
        }
      }
      checkpoints += sa.checkpoints().size();
      thinned += sa.checkpoints_thinned();
      host_calls += sa.log().entries.size();
    }
  }
  std::printf("{\"trials\": %llu, \"mismatches\": %llu, \"targets\": %llu, \"steps_forward\": %llu, "
              "\"steps_gone_back\": %llu, \"checkpoints\": %llu, \"checkpoints_thinned\": %llu, \"snapshots\": %llu, "
              "\"host_calls_logged\": %llu, \"skipped\": \"%s\"}\n",
              static_cast<unsigned long long>(done), static_cast<unsigned long long>(mismatches),
              static_cast<unsigned long long>(targets_used), static_cast<unsigned long long>(steps_forward),
              static_cast<unsigned long long>(went_back), static_cast<unsigned long long>(checkpoints),
              static_cast<unsigned long long>(thinned), static_cast<unsigned long long>(snapshots),
              static_cast<unsigned long long>(host_calls), skipped);
  return mismatches ? 1 : 0;
}
