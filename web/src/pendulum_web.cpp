// The engine's interface for JavaScript (web/API.md): a C ABI over one
// Session, compiled with Emscripten into web/dist/pendulum-web.{mjs,wasm}.
//
// One WebAssembly instance of this file holds at most one loaded program;
// web/engine.mjs wraps these functions and web/pendulum-worker.mjs runs them
// in a Web Worker. Everything returns either a number or a JSON document in
// a buffer that stays valid until the next call (pw_result_len gives its
// length). Step counts cross the boundary as doubles, exact up to 2^53.
//
// What JavaScript gets here and nowhere else:
//   - the program's standard output and error, each write stamped with the
//     step at which the program made it, so that "the output as of step N"
//     is a filter rather than a re-run (pw_output);
//   - a standard input fed from JavaScript (pw_stdin_push);
//   - a per-page summary of where memory was written between two steps,
//     at checkpoint resolution, from data the session keeps anyway (pw_heat).
#include <emscripten/emscripten.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "debug/session.h"
#include "json.h"
#include "runtime/exec.h"
#include "runtime/fast.h"
#include "runtime/linker.h"
#include "wasi/wasi.h"
#include "wasm/module.h"
#include "wasm/opcodes.h"

using namespace pendulum;

namespace {

// ---- JSON output ----

class Json {
 public:
  Json& raw(std::string_view s) {
    out_ += s;
    return *this;
  }
  Json& str(std::string_view s) {
    out_ += '"';
    for (const char c : s) {
      const auto u = static_cast<unsigned char>(c);
      if (c == '"' || c == '\\') {
        out_ += '\\';
        out_ += c;
      } else if (u < 0x20) {
        char buf[8];
        std::snprintf(buf, sizeof buf, "\\u%04x", u);
        out_ += buf;
      } else {
        out_ += c;
      }
    }
    out_ += '"';
    return *this;
  }
  Json& num(u64 v) {
    out_ += std::to_string(v);
    return *this;
  }
  Json& key(std::string_view k) {
    if (!out_.empty() && out_.back() != '{' && out_.back() != '[') out_ += ',';
    str(k);
    out_ += ':';
    return *this;
  }
  Json& comma() {
    if (!out_.empty() && out_.back() != '{' && out_.back() != '[') out_ += ',';
    return *this;
  }
  std::string& text() { return out_; }

 private:
  std::string out_;
};

std::string hex64(u64 v) {
  char buf[20];
  std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(v));
  return buf;
}

// ---- standard streams ----

struct Chunk {
  u64 step;  // the step count when the program made the write
  std::string bytes;
};

class Program;

// Standard output or error: kept, stamped with the step of each write.
// Only live host calls reach it; replay answers fd_write from the log, so
// nothing is written twice when the program is rewound and run again.
class CaptureStream final : public hostfs::File {
 public:
  CaptureStream(const Session* const* session, std::vector<Chunk>* chunks) : session_(session), chunks_(chunks) {}
  hostfs::Errno read(u8*, std::size_t, std::size_t& n) override {
    n = 0;
    return hostfs::kBadf;
  }
  hostfs::Errno write(const u8* buf, std::size_t len, std::size_t& n) override {
    const u64 step = *session_ ? (*session_)->now() : 0;
    if (chunks_->empty() || chunks_->back().step != step) chunks_->push_back(Chunk{step, {}});
    chunks_->back().bytes.append(reinterpret_cast<const char*>(buf), len);
    n = len;
    return hostfs::kSuccess;
  }
  hostfs::Errno pread(u8*, std::size_t, u64, std::size_t& n) override {
    n = 0;
    return hostfs::kSpipe;
  }
  hostfs::Errno pwrite(const u8*, std::size_t, u64, std::size_t& n) override {
    n = 0;
    return hostfs::kSpipe;
  }
  hostfs::Errno seek(i64, hostfs::Whence, u64&) override { return hostfs::kSpipe; }
  hostfs::Errno stat(hostfs::Stat& out) override {
    out = hostfs::Stat{};
    out.type = hostfs::FileType::Unknown;  // as a pipe is on the command line
    return hostfs::kSuccess;
  }
  hostfs::Errno set_size(u64) override { return hostfs::kSpipe; }
  hostfs::Errno set_times(const hostfs::TimeUpdate&) override { return hostfs::kSuccess; }
  hostfs::Errno sync() override { return hostfs::kSuccess; }
  bool is_terminal() override { return false; }

 private:
  const Session* const* session_;
  std::vector<Chunk>* chunks_;
};

// Standard input: bytes JavaScript pushed. A read when none are queued is
// the end of the input (the program is not suspended to wait for more).
class InputStream final : public hostfs::File {
 public:
  explicit InputStream(std::deque<u8>* queue) : queue_(queue) {}
  hostfs::Errno read(u8* buf, std::size_t len, std::size_t& n) override {
    n = 0;
    while (n < len && !queue_->empty()) {
      buf[n++] = queue_->front();
      queue_->pop_front();
    }
    return hostfs::kSuccess;
  }
  hostfs::Errno write(const u8*, std::size_t, std::size_t& n) override {
    n = 0;
    return hostfs::kBadf;
  }
  hostfs::Errno pread(u8*, std::size_t, u64, std::size_t& n) override {
    n = 0;
    return hostfs::kSpipe;
  }
  hostfs::Errno pwrite(const u8*, std::size_t, u64, std::size_t& n) override {
    n = 0;
    return hostfs::kSpipe;
  }
  hostfs::Errno seek(i64, hostfs::Whence, u64&) override { return hostfs::kSpipe; }
  hostfs::Errno stat(hostfs::Stat& out) override {
    out = hostfs::Stat{};
    out.type = hostfs::FileType::Unknown;  // as a pipe is on the command line
    return hostfs::kSuccess;
  }
  hostfs::Errno set_size(u64) override { return hostfs::kSpipe; }
  hostfs::Errno set_times(const hostfs::TimeUpdate&) override { return hostfs::kSuccess; }
  hostfs::Errno sync() override { return hostfs::kSuccess; }
  bool is_terminal() override { return false; }

 private:
  std::deque<u8>* queue_;
};

// ---- the loaded program ----

class Program {
 public:
  // Members are destroyed in reverse order: the session before the store,
  // the store before the WASI host whose functions it holds.
  std::unique_ptr<DeterministicWasiHost> deterministic;
  std::unique_ptr<Wasi> wasi;
  std::unique_ptr<Store> store;
  Linker linker;
  std::shared_ptr<const Module> module;
  Instance* instance = nullptr;
  std::unique_ptr<Session> session;
  const Session* session_ptr = nullptr;  // what the capture streams read the step from
  std::string digest;                    // names the module in recordings, as the command line does
  std::string engine;
  std::vector<Chunk> out_chunks, err_chunks;
  std::deque<u8> in;
  u64 interval = 0;
  u64 watch_addr = 0;
  u64 watch_len = 0;
  std::string options;  // the LoadOptions text it was loaded with (pw_fork loads it again)

  u32 memory0() const { return instance && !instance->memories.empty() ? instance->memories[0] : ~u32{0}; }
  const Memory* memory() const {
    const u32 m = memory0();
    return m == ~u32{0} ? nullptr : store->memories[m].get();
  }

  std::string function_name(u32 func_addr) const {
    const FuncInst& f = store->funcs[func_addr];
    if (f.is_host()) return "host[" + std::to_string(func_addr) + "]";
    const Module& m = *f.instance->module;
    if (const auto it = m.func_names.find(f.func_index); it != m.func_names.end()) return it->second;
    for (const Export& e : m.exports)
      if (e.kind == ExternKind::Func && e.index == f.func_index) return e.name;
    return "func[" + std::to_string(f.func_index) + "]";
  }

  bool find_function(const std::string& name, u32& func_addr) const {
    const Module& m = *module;
    if (name.size() > 1 && name[0] == '#') {
      const u64 index = std::strtoull(name.c_str() + 1, nullptr, 0);
      if (index >= instance->funcs.size()) return false;
      func_addr = instance->funcs[static_cast<std::size_t>(index)];
      return true;
    }
    for (const auto& [index, n] : m.func_names) {
      if (n == name && index < instance->funcs.size()) {
        func_addr = instance->funcs[static_cast<std::size_t>(index)];
        return true;
      }
    }
    if (const Export* e = m.find_export(name); e && e->kind == ExternKind::Func) {
      func_addr = instance->funcs[e->index];
      return true;
    }
    return false;
  }

  // "name", "name+pc", "#index", "#index+pc" or "@offset", as in the
  // command-line debugger.
  bool parse_location(const std::string& text, Location& out) const {
    const Module& m = *module;
    if (!text.empty() && text[0] == '@') {
      const u64 offset = std::strtoull(text.c_str() + 1, nullptr, 0);
      for (u32 d = 0; d < m.code.size(); ++d) {
        const Code& code = m.code[d];
        const auto it = std::lower_bound(code.offsets.begin(), code.offsets.end(), static_cast<u32>(offset));
        if (it != code.offsets.end() && *it == offset) {
          out = Location{instance->funcs[m.num_imported_funcs + d], static_cast<u32>(it - code.offsets.begin())};
          return true;
        }
      }
      return false;
    }
    const std::size_t plus = text.rfind('+');
    std::string name = text;
    u32 pc = 0;
    if (plus != std::string::npos && plus + 1 < text.size() && std::isdigit(static_cast<unsigned char>(text[plus + 1]))) {
      name = text.substr(0, plus);
      pc = static_cast<u32>(std::strtoul(text.c_str() + plus + 1, nullptr, 0));
    }
    u32 func = 0;
    if (!find_function(name, func) || store->funcs[func].is_host()) return false;
    if (pc >= store->funcs[func].code->instrs.size()) return false;
    out = Location{func, pc};
    return true;
  }

  void location(Json& j, Location l) const {
    const FuncInst& f = store->funcs[l.func];
    j.raw("{").key("func").num(l.func).key("name").str(function_name(l.func)).key("pc").num(l.pc);
    if (!f.is_host() && l.pc < f.code->instrs.size()) {
      j.key("op").str(op_info(f.code->instrs[l.pc].opcode()).name);
      j.key("offset").num(f.code->offsets[l.pc]);
    }
    j.raw("}");
  }
};

std::unique_ptr<Program> g_program;
std::string g_result;  // the buffer the last call's JSON or bytes live in
std::string g_error;

const char* result(std::string s) {
  g_result = std::move(s);
  return g_result.c_str();
}

const char* stop_name(Stop s) {
  switch (s) {
    case Stop::Step: return "step";
    case Stop::Finished: return "finished";
    case Stop::Trapped: return "trapped";
    case Stop::Exited: return "exited";
    case Stop::Diverged: return "diverged";
    case Stop::Breakpoint: return "breakpoint";
    case Stop::Watchpoint: return "watchpoint";
    case Stop::Start: return "start";
    case Stop::BreakHead: return "break-head";
  }
  return "?";
}

void stop_fields(Json& j, const StopInfo& s) {
  j.key("stop").str(stop_name(s.stop));
  if (s.stop == Stop::Trapped) j.key("trap").str(trap_message(s.trap));
  if (s.stop == Stop::Exited) j.key("exit_code").num(s.exit_code);
  if (!s.message.empty()) j.key("message").str(s.message);
}

// The position and what is known about the session there.
std::string state_json(const StopInfo* why) {
  Program& p = *g_program;
  Session& s = *p.session;
  Json j;
  j.raw("{");
  if (why) {
    j.key("reason").raw("{");
    stop_fields(j, *why);
    j.raw("}");
  }
  j.key("step").num(s.now());
  j.key("ended").raw(s.at_end() ? "true" : "false");
  if (s.at_end()) {
    j.key("end").raw("{");
    stop_fields(j, s.end());
    j.raw("}");
  } else {
    j.key("location");
    p.location(j, s.location());
  }
  j.key("depth").num(s.depth());
  j.key("replaying").raw(s.replaying() ? "true" : "false");
  j.key("checkpoints").num(s.checkpoints().size());
  j.key("checkpoint_bytes").num(s.checkpoint_bytes());
  j.key("checkpoints_thinned").num(s.checkpoints_thinned());
  j.key("log_entries").num(s.log().entries.size());
  j.key("log_bytes").num(s.log().bytes());
  const Memory* mem = p.memory();
  j.key("memory_bytes").num(mem ? mem->size() : 0);
  j.raw("}");
  return j.text();
}

bool loaded() {
  if (g_program && g_program->session) return true;
  g_error = "no program is loaded";
  return false;
}

std::vector<std::string> strings(const json::Value* v) {
  std::vector<std::string> out;
  if (v && v->kind == json::Value::Kind::Array)
    for (const json::Value& e : v->array) out.push_back(e.string);
  return out;
}

u64 number(const json::Value& config, std::string_view key, u64 fallback) {
  const json::Value* v = config.get(key);
  return v && v->kind == json::Value::Kind::Number ? static_cast<u64>(v->number) : fallback;
}

bool flag(const json::Value& config, std::string_view key, bool fallback) {
  const json::Value* v = config.get(key);
  return v && v->kind == json::Value::Kind::Bool ? v->boolean : fallback;
}

// Loads a module, links WASI, instantiates it and starts a session on its
// entry point at step 0. With `fork_log`, the session replays that log and
// then goes live (pw_fork); otherwise the "replay" option, if given, names
// a recording to replay. Returns null with g_error set.
std::unique_ptr<Program> build_program(std::span<const u8> bytes, const char* config_text, InputLog* fork_log) {
  json::Value config;
  try {
    config = json::parse(config_text ? config_text : "{}");
  } catch (const std::exception& e) {
    g_error = std::string("bad options: ") + e.what();
    return nullptr;
  }
  auto p = std::make_unique<Program>();
  p->options = config_text ? config_text : "{}";
  auto loaded_module = load_module(bytes, Features::wasm3());
  if (!loaded_module) {
    g_error = std::string(error_kind_name(loaded_module.error().kind)) + " module: " + loaded_module.error().message;
    return nullptr;
  }
  p->module = *loaded_module;
  p->digest = hex64(checksum_bytes(p->module->bytes.data(), p->module->bytes.size()));

  StoreLimits limits;
  limits.max_memory_pages = number(config, "max_memory_pages", limits.max_memory_pages);
  p->store = std::make_unique<Store>(limits);
  p->engine = config.str("engine", "fast");
  if (!select_engine(*p->store, p->engine)) {
    g_error = "unknown or unavailable engine: " + p->engine;
    return nullptr;
  }

  WasiConfig wc;
  wc.args = strings(config.get("args"));
  if (wc.args.empty()) wc.args.push_back("program.wasm");
  wc.env = strings(config.get("env"));
  if (const json::Value* pre = config.get("preopens"); pre && pre->kind == json::Value::Kind::Array)
    for (const json::Value& e : pre->array) wc.preopens.push_back(WasiPreopen{e.str("host"), e.str("guest")});
  std::vector<std::string> wasi_errors;
  if (flag(config, "deterministic", false)) p->deterministic = std::make_unique<DeterministicWasiHost>();
  p->wasi = std::make_unique<Wasi>(wc, p->deterministic.get(), &wasi_errors);
  if (!wasi_errors.empty()) {
    g_error = "preopen: " + wasi_errors.front();
    return nullptr;
  }
  // The standard streams are JavaScript's, not the process's.
  auto& fds = p->wasi->state().fds;
  for (int i = 0; i < 3 && i < static_cast<int>(fds.size()); ++i) {
    if (!fds[static_cast<std::size_t>(i)]) continue;
    std::shared_ptr<hostfs::File> f;
    if (i == 0) f = std::make_shared<InputStream>(&p->in);
    else f = std::make_shared<CaptureStream>(&p->session_ptr, i == 1 ? &p->out_chunks : &p->err_chunks);
    fds[static_cast<std::size_t>(i)]->file = std::move(f);
  }
  p->wasi->define(*p->store, p->linker);

  const Instantiation inst = p->linker.instantiate(*p->store, p->module, kNoStepLimit);
  if (inst.error) {
    g_error = "link error: " + inst.error->message;
    return nullptr;
  }
  if (inst.trap != Trap::None) {
    g_error = std::string("trap during instantiation: ") + trap_message(inst.trap);
    return nullptr;
  }
  p->instance = inst.instance;
  const std::string entry = config.str("invoke", "_start");
  const std::optional<Extern> ext = p->instance->find_export(entry);
  if (!ext || ext->kind != ExternKind::Func || !p->store->funcs[ext->addr].type->params.empty()) {
    g_error = "no exported function " + entry + " without parameters";
    return nullptr;
  }

  SessionOptions so;
  so.checkpoint_interval = number(config, "checkpoint_interval", 1'000'000);
  so.checkpoint_budget_bytes = number(config, "checkpoint_budget_mb", 64) << 20;
  p->interval = so.checkpoint_interval;
  p->session = std::make_unique<Session>(*p->store, so);
  p->session_ptr = p->session.get();
  if (fork_log) {
    p->session->use_log(std::move(*fork_log), false);
  } else if (const std::string replay = config.str("replay"); !replay.empty()) {
    std::string digest;
    std::optional<InputLog> log = load_log(replay, digest);
    if (!log) {
      g_error = "cannot read the recording " + replay;
      return nullptr;
    }
    if (digest.substr(0, 16) != p->digest) {
      g_error = "the recording was made from a different module";
      return nullptr;
    }
    p->session->use_log(std::move(*log), flag(config, "replay_strict", true));
  }
  if (const Trap trap = p->session->start(ext->addr, {}); trap != Trap::None) {
    g_error = std::string("trap: ") + trap_message(trap);
    return nullptr;
  }
  return p;
}

}  // namespace

extern "C" {

// The message of the last failure (a call that returned 0 or null).
EMSCRIPTEN_KEEPALIVE const char* pw_error() { return g_error.c_str(); }
// The length in bytes of the last result.
EMSCRIPTEN_KEEPALIVE double pw_result_len() { return static_cast<double>(g_result.size()); }

// Loads a module, links WASI, instantiates it and starts a session on its
// _start at step 0. `config` is JSON (web/API.md, LoadOptions). Returns the
// state as JSON, or null with pw_error() set.
EMSCRIPTEN_KEEPALIVE const char* pw_load(const u8* bytes, double length, const char* config_text) {
  g_program.reset();
  std::unique_ptr<Program> p =
      build_program(std::span<const u8>(bytes, static_cast<std::size_t>(length)), config_text, nullptr);
  if (!p) return nullptr;
  g_program = std::move(p);
  return result(state_json(nullptr));
}

// Drops the loaded program and everything it holds.
EMSCRIPTEN_KEEPALIVE void pw_unload() { g_program.reset(); }

EMSCRIPTEN_KEEPALIVE const char* pw_state() { return loaded() ? result(state_json(nullptr)) : nullptr; }

// Forward by at most `steps`, stopping early at the end, a breakpoint or a
// watchpoint. With neither set this is Session::run_to, the fast path.
EMSCRIPTEN_KEEPALIVE const char* pw_run(double steps) {
  if (!loaded()) return nullptr;
  Session& s = *g_program->session;
  const u64 limit = s.now() + static_cast<u64>(steps);
  const StopInfo why = s.breakpoints().empty() && g_program->watch_len == 0 ? s.run_to(limit) : s.continue_to(limit);
  return result(state_json(&why));
}

// To an exact step, forwards or backwards; breakpoints are not consulted.
EMSCRIPTEN_KEEPALIVE const char* pw_run_to(double step) {
  if (!loaded()) return nullptr;
  const StopInfo why = g_program->session->run_to(static_cast<u64>(step));
  return result(state_json(&why));
}

// One instruction forward or back (into calls), stepping over calls
// ("next"), out of the function ("finish"), and their mirror images; and
// backwards to the previous breakpoint or watchpoint hit.
//   0 step  1 reverse-step  2 next  3 reverse-next  4 finish  5 reverse-finish
//   6 reverse-continue
EMSCRIPTEN_KEEPALIVE const char* pw_move(int how) {
  if (!loaded()) return nullptr;
  Session& s = *g_program->session;
  StopInfo why;
  switch (how) {
    case 0: why = s.run_to(s.now() + 1); break;
    case 1:
      why = s.now() == 0 ? StopInfo{Stop::Start, Trap::None, 0, {}} : s.run_to(s.now() - 1);
      break;
    case 2: why = s.next(); break;
    case 3: why = s.reverse_next(); break;
    case 4: why = s.finish(); break;
    case 5: why = s.reverse_finish(); break;
    case 6: why = s.reverse_continue(); break;
    default: g_error = "unknown move"; return nullptr;
  }
  return result(state_json(&why));
}

// Makes the current position cheap to come back to (a pinned checkpoint).
EMSCRIPTEN_KEEPALIVE double pw_snapshot() { return loaded() ? static_cast<double>(g_program->session->snapshot()) : -1; }

// Replaces the breakpoints with `list`: locations separated by newlines
// ("name", "name+pc", "#index+pc", "@offset"). Returns JSON: the locations
// set, and the texts that name nothing.
EMSCRIPTEN_KEEPALIVE const char* pw_set_breakpoints(const char* list) {
  if (!loaded()) return nullptr;
  Program& p = *g_program;
  std::vector<Location> set;
  Json j;
  j.raw("{").key("set").raw("[");
  std::string text = list ? list : "";
  std::vector<std::string> bad;
  std::size_t start = 0;
  while (start <= text.size()) {
    std::size_t end = text.find('\n', start);
    if (end == std::string::npos) end = text.size();
    const std::string item = text.substr(start, end - start);
    start = end + 1;
    if (item.empty()) continue;
    Location l;
    if (p.parse_location(item, l)) {
      set.push_back(l);
      j.comma();
      p.location(j, l);
    } else {
      bad.push_back(item);
    }
  }
  j.raw("]").key("unknown").raw("[");
  for (const std::string& b : bad) j.comma().str(b);
  j.raw("]}");
  p.session->set_breakpoints(std::move(set));
  return result(std::move(j.text()));
}

// Watches [addr, addr + len) of the program's memory 0; len 0 clears it.
EMSCRIPTEN_KEEPALIVE int pw_watch(double addr, double len) {
  if (!loaded()) return 0;
  Program& p = *g_program;
  if (p.memory0() == ~u32{0}) {
    g_error = "the program has no memory";
    return 0;
  }
  p.watch_addr = static_cast<u64>(addr);
  p.watch_len = static_cast<u64>(len);
  p.session->set_watch(p.memory0(), static_cast<u64>(addr), p.watch_len);
  return 1;
}

// The last write to [addr, addr + len) before the current position. On
// success the session is moved to just after it. JSON, or "null" if nothing
// wrote the range.
EMSCRIPTEN_KEEPALIVE const char* pw_last_write(double addr, double len) {
  if (!loaded()) return nullptr;
  Program& p = *g_program;
  if (p.memory0() == ~u32{0}) {
    g_error = "the program has no memory";
    return nullptr;
  }
  const std::optional<WriteInfo> w = p.session->last_write(p.memory0(), static_cast<u64>(addr), static_cast<u64>(len));
  if (!w) return result("null");
  Json j;
  j.raw("{").key("step").num(w->step).key("by_host").raw(w->by_host ? "true" : "false").key("where");
  p.location(j, w->where);
  j.key("state").raw(state_json(nullptr)).raw("}");
  return result(std::move(j.text()));
}

// The call stack, innermost frame first. A caller's pc is its call
// instruction (one before where it resumes).
EMSCRIPTEN_KEEPALIVE const char* pw_frames() {
  if (!loaded()) return nullptr;
  Program& p = *g_program;
  const Thread& t = p.session->thread();
  Json j;
  j.raw("[");
  for (std::size_t i = t.frames.size(); i-- > 0;) {
    const Frame& f = t.frames[i];
    j.comma();
    p.location(j, Location{f.func, i + 1 == t.frames.size() ? f.pc : f.pc - 1});
  }
  j.raw("]");
  return result(std::move(j.text()));
}

namespace {
void value_json(Json& j, ValType t, const u64* slot) {
  char buf[96];
  j.raw("{").key("type").str(to_string(t));
  switch (t.kind) {
    case ValType::I32: j.key("value").raw(std::to_string(static_cast<i32>(slot[0]))); break;
    case ValType::I64: j.key("value").str(std::to_string(static_cast<long long>(slot[0]))); break;
    case ValType::F32: {
      f32 v;
      const u32 bits = static_cast<u32>(slot[0]);
      std::memcpy(&v, &bits, 4);
      std::snprintf(buf, sizeof buf, "%.9g", static_cast<double>(v));
      j.key("value").str(buf);
      break;
    }
    case ValType::F64: {
      f64 v;
      std::memcpy(&v, slot, 8);
      std::snprintf(buf, sizeof buf, "%.17g", v);
      j.key("value").str(buf);
      break;
    }
    case ValType::V128: j.key("value").str("0x" + hex64(slot[1]) + hex64(slot[0])); break;
    default:
      if (slot[0] == kNullRef) j.key("value").raw("null");
      else j.key("value").num(slot[0] - 1);
  }
  j.key("bits").str(hex64(slot[0])).raw("}");
}
}  // namespace

// The parameters and locals of frame `frame` (0 = innermost), typed; at most
// 64 of each declared group. i64 values are decimal strings (they do not fit
// a double), f32/f64 are strings too, so that NaNs and -0 survive.
EMSCRIPTEN_KEEPALIVE const char* pw_locals(int frame) {
  if (!loaded()) return nullptr;
  Program& p = *g_program;
  const Thread& t = p.session->thread();
  if (frame < 0 || static_cast<std::size_t>(frame) >= t.frames.size()) return result("[]");
  const Frame& f = t.frames[t.frames.size() - 1 - static_cast<std::size_t>(frame)];
  const Code& code = *p.store->funcs[f.func].code;
  const u64* base = t.slots.get() + f.base;
  const u32 params = static_cast<u32>(p.store->funcs[f.func].type->params.size());
  Json j;
  j.raw("[");
  for (const LocalGroup& g : code.locals) {
    const u32 width = g.type.kind == ValType::V128 ? 2 : 1;
    for (u32 k = 0; k < g.count && k < 64; ++k) {
      const u32 index = g.first_index + k;
      j.comma().raw("{").key("index").num(index).key("param").raw(index < params ? "true" : "false").key("v");
      value_json(j, g.type, base + g.first_slot + static_cast<u64>(k) * width);
      j.raw("}");
    }
  }
  j.raw("]");
  return result(std::move(j.text()));
}

// The innermost frame's operand stack, top first, as raw 64-bit slots in
// hex: slots carry no types at run time.
EMSCRIPTEN_KEEPALIVE const char* pw_stack() {
  if (!loaded()) return nullptr;
  Program& p = *g_program;
  const Thread& t = p.session->thread();
  Json j;
  j.raw("[");
  if (!t.frames.empty()) {
    const Frame& f = t.frames.back();
    const u32 first = f.base + p.store->funcs[f.func].code->local_slots;
    for (u32 i = t.sp; i-- > first;) j.comma().str(hex64(t.slots[i]));
  }
  j.raw("]");
  return result(std::move(j.text()));
}

// Every function of the program: index, name, instruction count.
EMSCRIPTEN_KEEPALIVE const char* pw_functions() {
  if (!loaded()) return nullptr;
  Program& p = *g_program;
  Json j;
  j.raw("[");
  for (std::size_t i = 0; i < p.instance->funcs.size(); ++i) {
    const u32 addr = p.instance->funcs[i];
    const FuncInst& f = p.store->funcs[addr];
    j.comma().raw("{").key("index").num(i).key("name").str(p.function_name(addr));
    j.key("imported").raw(f.is_host() || f.instance != p.instance ? "true" : "false");
    j.key("instructions").num(f.is_host() ? 0 : f.code->instrs.size()).raw("}");
  }
  j.raw("]");
  return result(std::move(j.text()));
}

// A pointer into this module's heap where [addr, addr + len) of the
// program's memory 0 is, or 0 if out of bounds. Valid until the next call.
EMSCRIPTEN_KEEPALIVE const u8* pw_memory(double addr, double len) {
  if (!loaded()) return nullptr;
  const Memory* mem = g_program->memory();
  const u64 a = static_cast<u64>(addr), n = static_cast<u64>(len);
  if (!mem || !mem->in_bounds(a, n)) {
    g_error = "out of bounds";
    return nullptr;
  }
  return mem->data() + a;
}

// What the program had written to `fd` (1 or 2) before position `step`:
// the bytes, in the result buffer (pointer returned, pw_result_len bytes).
EMSCRIPTEN_KEEPALIVE const char* pw_output(int fd, double step) {
  if (!loaded()) return nullptr;
  const std::vector<Chunk>& chunks = fd == 2 ? g_program->err_chunks : g_program->out_chunks;
  const u64 before = static_cast<u64>(step);
  std::string out;
  for (const Chunk& c : chunks) {
    if (c.step >= before) break;
    out += c.bytes;
  }
  g_result = std::move(out);
  return g_result.data();
}

// Every write to `fd` with its step, as JSON [[step, byte count], ...]: what
// a timeline draws output markers from.
EMSCRIPTEN_KEEPALIVE const char* pw_output_marks(int fd) {
  if (!loaded()) return nullptr;
  const std::vector<Chunk>& chunks = fd == 2 ? g_program->err_chunks : g_program->out_chunks;
  Json j;
  j.raw("[");
  for (const Chunk& c : chunks) j.comma().raw("[").num(c.step).raw(",").num(c.bytes.size()).raw("]");
  j.raw("]");
  return result(std::move(j.text()));
}

// Appends bytes to standard input. The program reads them when it is live
// (not when it replays a part of the run it has been through before).
EMSCRIPTEN_KEEPALIVE int pw_stdin_push(const u8* bytes, double len) {
  if (!loaded()) return 0;
  g_program->in.insert(g_program->in.end(), bytes, bytes + static_cast<std::size_t>(len));
  return 1;
}

// Where memory 0 was written between steps `from` and `to`, per 4 KiB page:
// JSON {"page_size", "pages" (the memory's size in pages), "resolution"
// (the checkpoint interval), "intervals", "heat": [[page, intervals], ...]}.
// The count is the number of checkpoint intervals inside (from, to] in
// which the page was written. It comes from the pages each checkpoint
// copied, so it costs one pass over those lists, runs nothing, and is at
// checkpoint resolution: an interval that thinning merged counts once, and
// a checkpoint added while replaying covers the pages written since the
// one the replay started from (the counts are then an upper bound). Pages
// written since the newest checkpoint before the current position count as
// one more interval when that position is inside the range.
EMSCRIPTEN_KEEPALIVE const char* pw_heat(double from_step, double to_step) {
  if (!loaded()) return nullptr;
  Program& p = *g_program;
  const Memory* mem = p.memory();
  const u64 from = static_cast<u64>(from_step), to = static_cast<u64>(to_step);
  const u64 page = 4096;
  std::vector<u32> count(mem ? static_cast<std::size_t>((mem->size() + page - 1) / page) : 0, 0);
  u64 intervals = 0;
  const auto& cps = p.session->checkpoints();
  const u32 m = p.memory0();
  u64 newest_before_now = 0;
  for (std::size_t i = 0; i < cps.size(); ++i) {
    const Checkpoint& c = cps[i];
    if (c.steps <= p.session->now()) newest_before_now = c.steps;
    // The first checkpoint holds every page that is not zero, not writes.
    if (i == 0 || c.steps <= from || c.steps > to || m >= c.memories.size()) continue;
    ++intervals;
    for (const u32 pg : c.memories[m].page_index)
      if (pg < count.size()) ++count[pg];
  }
  const u64 now = p.session->now();
  if (mem && mem->tracking() && now > from && now <= to && newest_before_now >= from) {
    ++intervals;
    for (u64 pg = 0; pg < count.size() && pg < mem->tracked_pages(); ++pg)
      if (mem->page_dirty(pg)) ++count[static_cast<std::size_t>(pg)];
  }
  Json j;
  j.raw("{").key("page_size").num(page).key("pages").num(count.size()).key("resolution").num(p.interval);
  j.key("intervals").num(intervals).key("heat").raw("[");
  for (std::size_t pg = 0; pg < count.size(); ++pg)
    if (count[pg]) j.comma().raw("[").num(pg).raw(",").num(count[pg]).raw("]");
  j.raw("]}");
  return result(std::move(j.text()));
}

// The hash of the whole canonical state here (Session::state_hash), hex.
EMSCRIPTEN_KEEPALIVE const char* pw_state_hash() {
  return loaded() ? result(hex64(g_program->session->state_hash())) : nullptr;
}

// Writes the recording (every answer the host gave) to `path` in the
// virtual file system, in the command-line tool's format: a recording made
// here replays with `pendulum run --replay` and the other way round.
EMSCRIPTEN_KEEPALIVE int pw_save_recording(const char* path) {
  if (!loaded()) return 0;
  if (!save_log(path, g_program->session->log(), g_program->digest)) {
    g_error = std::string("cannot write ") + path;
    return 0;
  }
  return 1;
}

// Forgets the recorded future after the current position, so that the run
// continues live from here: "go back and take a different path". The
// session cannot drop part of its log, so this loads the module again with
// the same options and replays the log entries made before this step,
// non-strictly; past the last of them the new session is live. The replay
// starts at step 0 (its cost is the whole distance, at full speed), the
// output captured before this step is kept, the standard input queue is
// emptied, breakpoints and the watchpoint are set again; checkpoints and
// pinned snapshots start over. Does nothing if the position is already live.
// Host state outside the log is not carried over: a deterministic host's
// clock and random sequence start again from their beginning (the page's
// guests do not use them). Returns the state, or null with pw_error() set.
EMSCRIPTEN_KEEPALIVE const char* pw_fork() {
  if (!loaded()) return nullptr;
  Program& old = *g_program;
  Session& s = *old.session;
  if (!s.replaying()) return result(state_json(nullptr));
  const u64 at = s.now();
  InputLog kept;
  for (const LogEntry& e : s.log().entries) {
    if (e.step >= at) break;
    kept.entries.push_back(e);
  }
  const std::vector<u8> bytes = old.module->bytes;
  std::unique_ptr<Program> p = build_program(bytes, old.options.c_str(), &kept);
  if (!p) return nullptr;
  const StopInfo why = p->session->run_to(at);
  if (p->session->now() != at || p->session->replaying()) {
    g_error = "fork: the replay stopped at step " + std::to_string(p->session->now()) + " instead of " + std::to_string(at);
    return nullptr;
  }
  for (const Chunk& c : old.out_chunks)
    if (c.step < at) p->out_chunks.push_back(c);
  for (const Chunk& c : old.err_chunks)
    if (c.step < at) p->err_chunks.push_back(c);
  p->session->set_breakpoints(s.breakpoints());
  if (old.watch_len) {
    p->watch_addr = old.watch_addr;
    p->watch_len = old.watch_len;
    p->session->set_watch(p->memory0(), p->watch_addr, p->watch_len);
  }
  g_program = std::move(p);
  return result(state_json(&why));
}

// The checkpoints as JSON [[step, pinned (0 or 1)], ...], oldest first: what
// a timeline draws its ticks from.
EMSCRIPTEN_KEEPALIVE const char* pw_checkpoints() {
  if (!loaded()) return nullptr;
  Json j;
  j.raw("[");
  for (const Checkpoint& c : g_program->session->checkpoints())
    j.comma().raw("[").num(c.steps).raw(",").raw(c.pinned ? "1" : "0").raw("]");
  j.raw("]");
  return result(std::move(j.text()));
}

// Up to `count` instructions of function `func` (a store address, as in a
// Location) from instruction `from`, as the engine holds them: JSON
// {"name", "instructions", "code": [{"pc", "offset", "op", "arg"?}, ...]}.
// "arg" is the immediate in the form `pendulum inspect --code` prints it.
EMSCRIPTEN_KEEPALIVE const char* pw_disassemble(double func_addr, double from, double count) {
  if (!loaded()) return nullptr;
  Program& p = *g_program;
  const auto f = static_cast<std::size_t>(func_addr);
  if (f >= p.store->funcs.size() || p.store->funcs[f].is_host()) {
    g_error = "not a function with code";
    return nullptr;
  }
  const FuncInst& fi = p.store->funcs[f];
  const Code& code = *fi.code;
  const std::size_t n = code.instrs.size();
  const std::size_t lo = std::min(static_cast<std::size_t>(from), n);
  const std::size_t hi = std::min(lo + static_cast<std::size_t>(count), n);
  const Instance& owner = *fi.instance;
  Json j;
  j.raw("{").key("name").str(p.function_name(static_cast<u32>(f))).key("instructions").num(n).key("code").raw("[");
  char buf[64];
  for (std::size_t pc = lo; pc < hi; ++pc) {
    const Instr& ins = code.instrs[pc];
    j.comma().raw("{").key("pc").num(pc).key("offset").num(code.offsets[pc]).key("op").str(op_info(ins.opcode()).name);
    std::string arg;
    switch (ins.opcode()) {
      case Op::Br:
      case Op::BrIf:
      case Op::If:
      case Op::Else: arg = "-> " + std::to_string(ins.a); break;
      case Op::Call:
      case Op::ReturnCall:
        if (ins.a < owner.funcs.size()) arg = p.function_name(owner.funcs[ins.a]);
        break;
      case Op::I32Const: arg = std::to_string(static_cast<i32>(ins.b)); break;
      case Op::I64Const: arg = std::to_string(static_cast<long long>(ins.b)); break;
      case Op::F32Const: {
        f32 v;
        const u32 bits = static_cast<u32>(ins.b);
        std::memcpy(&v, &bits, 4);
        std::snprintf(buf, sizeof buf, "%g", static_cast<double>(v));
        arg = buf;
        break;
      }
      case Op::F64Const: {
        f64 v;
        std::memcpy(&v, &ins.b, 8);
        std::snprintf(buf, sizeof buf, "%g", v);
        arg = buf;
        break;
      }
      case Op::LocalGet:
      case Op::LocalSet:
      case Op::LocalTee: arg = "slot " + std::to_string(ins.a); break;
      default:
        if (op_info(ins.opcode()).imm == ImmKind::Mem) {
          if (ins.b) arg = "offset=" + std::to_string(ins.b);
        } else if (ins.a || ins.b) {
          arg = std::to_string(ins.a) + (ins.b ? " " + std::to_string(ins.b) : "");
        }
    }
    if (!arg.empty()) j.key("arg").str(arg);
    j.raw("}");
  }
  j.raw("]}");
  return result(std::move(j.text()));
}

}  // extern "C"
