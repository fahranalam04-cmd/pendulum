// The command-line debugger: a command interpreter over a session
// (docs/DESIGN.md section 9.4). Everything it prints is a function of the
// program, its recorded inputs and the commands, so a command file together
// with the transcript it produces is a test.
#include "debugger.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <sstream>

#include "wasm/opcodes.h"

namespace pendulum {

namespace {

class Debugger {
 public:
  Debugger(Session& session, const Module& module, Instance& instance)
      : s_(session), m_(module), inst_(instance) {}

  int run(std::istream& in, bool echo) {
    std::printf("pendulum debugger: %s, %zu functions; type help for commands\n",
                s_.replaying() ? "replaying a recording" : "recording", m_.funcs.size());
    where();
    std::string line;
    while (std::getline(in, line)) {
      while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
      if (line.empty() || line[0] == '#') continue;
      if (echo) std::printf("(pendulum) %s\n", line.c_str());
      std::fflush(stdout);
      if (!command(line)) break;
      std::fflush(stdout);
    }
    return 0;
  }

 private:
  // ---- names ----

  std::string function_name(u32 func_addr) const {
    const FuncInst& f = s_.store().funcs[func_addr];
    if (f.is_host()) return "host[" + std::to_string(func_addr) + "]";
    const Module& m = *f.instance->module;
    const auto it = m.func_names.find(f.func_index);
    if (it != m.func_names.end()) return it->second;
    for (const Export& e : m.exports)
      if (e.kind == ExternKind::Func && e.index == f.func_index) return e.name;
    return "func[" + std::to_string(f.func_index) + "]";
  }

  std::string describe(Location l) const {
    const FuncInst& f = s_.store().funcs[l.func];
    std::string out = function_name(l.func) + "+" + std::to_string(l.pc);
    if (!f.is_host() && l.pc < f.code->instrs.size())
      out += std::string("  ") + op_info(f.code->instrs[l.pc].opcode()).name;
    return out;
  }

  // A function by its name-section name, its export name, or "#index".
  bool find_function(const std::string& name, u32& func_addr) const {
    if (name.size() > 1 && name[0] == '#') {
      const u64 index = std::strtoull(name.c_str() + 1, nullptr, 0);
      if (index >= inst_.funcs.size()) return false;
      func_addr = inst_.funcs[static_cast<std::size_t>(index)];
      return true;
    }
    for (const auto& [index, n] : m_.func_names) {
      if (n == name && index < inst_.funcs.size()) {
        func_addr = inst_.funcs[index];
        return true;
      }
    }
    if (const Export* e = m_.find_export(name); e && e->kind == ExternKind::Func) {
      func_addr = inst_.funcs[e->index];
      return true;
    }
    return false;
  }

  // "name", "name+pc" or "@offset" (a byte offset into the module's binary).
  bool parse_location(const std::string& text, Location& out) const {
    if (!text.empty() && text[0] == '@') {
      const u64 offset = std::strtoull(text.c_str() + 1, nullptr, 0);
      for (u32 d = 0; d < m_.code.size(); ++d) {
        const Code& code = m_.code[d];
        const auto it = std::lower_bound(code.offsets.begin(), code.offsets.end(), static_cast<u32>(offset));
        if (it != code.offsets.end() && *it == offset) {
          out = Location{inst_.funcs[m_.num_imported_funcs + d], static_cast<u32>(it - code.offsets.begin())};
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
    if (!find_function(name, func) || s_.store().funcs[func].is_host()) return false;
    if (pc >= s_.store().funcs[func].code->instrs.size()) return false;
    out = Location{func, pc};
    return true;
  }

  // ---- printing ----

  unsigned long long now() const { return static_cast<unsigned long long>(s_.now()); }

  void where() const {
    if (s_.at_end()) {
      const StopInfo& e = s_.end();
      switch (e.stop) {
        case Stop::Finished: {
          std::printf("step %llu: the program returned", now());
          u32 n = 0;
          for (ValType t : s_.store().funcs[s_.function()].type->results) {
            std::printf(" %s", format(t, s_.thread().slots.get() + n).c_str());
            n += t.kind == ValType::V128 ? 2 : 1;
          }
          std::printf("\n");
          break;
        }
        case Stop::Exited: std::printf("step %llu: the program exited with code %u\n", now(), e.exit_code); break;
        case Stop::Trapped: std::printf("step %llu: trap: %s\n", now(), trap_message(e.trap)); break;
        default: std::printf("step %llu: %s\n", now(), e.message.c_str()); break;
      }
      return;
    }
    std::printf("step %llu: %s\n", now(), describe(s_.location()).c_str());
  }

  static std::string format(ValType t, const u64* slot) {
    char buf[96];
    switch (t.kind) {
      case ValType::I32: std::snprintf(buf, sizeof buf, "%d (0x%x) i32", static_cast<i32>(slot[0]), static_cast<u32>(slot[0])); break;
      case ValType::I64:
        std::snprintf(buf, sizeof buf, "%lld (0x%llx) i64", static_cast<long long>(slot[0]), static_cast<unsigned long long>(slot[0]));
        break;
      case ValType::F32: {
        f32 v;
        const u32 bits = static_cast<u32>(slot[0]);
        std::memcpy(&v, &bits, 4);
        std::snprintf(buf, sizeof buf, "%.9g f32", static_cast<double>(v));
        break;
      }
      case ValType::F64: {
        f64 v;
        std::memcpy(&v, slot, 8);
        std::snprintf(buf, sizeof buf, "%.17g f64", v);
        break;
      }
      case ValType::V128:
        std::snprintf(buf, sizeof buf, "0x%016llx%016llx v128", static_cast<unsigned long long>(slot[1]),
                      static_cast<unsigned long long>(slot[0]));
        break;
      default:
        if (slot[0] == kNullRef) std::snprintf(buf, sizeof buf, "null ref");
        else std::snprintf(buf, sizeof buf, "ref %llu", static_cast<unsigned long long>(slot[0] - 1));
    }
    return buf;
  }

  void report(const StopInfo& s) const {
    switch (s.stop) {
      case Stop::Breakpoint: std::printf("breakpoint\n"); break;
      case Stop::Watchpoint: std::printf("watchpoint: the instruction before this one wrote the watched range\n"); break;
      case Stop::Start: std::printf("at the start of the recording\n"); break;
      default: break;
    }
    where();
  }

  void backtrace() const {
    const Thread& t = s_.thread();
    if (t.frames.empty()) {
      std::printf("no frames\n");
      return;
    }
    for (std::size_t i = t.frames.size(); i-- > 0;) {
      const Frame& f = t.frames[i];
      // A caller is "at" its call instruction, one before where it resumes.
      const u32 pc = i + 1 == t.frames.size() ? f.pc : f.pc - 1;
      std::printf("#%zu  %s\n", t.frames.size() - 1 - i, describe(Location{f.func, pc}).c_str());
    }
  }

  void locals() const {
    const Thread& t = s_.thread();
    if (t.frames.empty()) {
      std::printf("no frames\n");
      return;
    }
    const Frame& f = t.frames.back();
    const Code& code = *s_.store().funcs[f.func].code;
    const u64* base = t.slots.get() + f.base;
    const u32 params = static_cast<u32>(s_.store().funcs[f.func].type->params.size());
    for (const LocalGroup& g : code.locals) {
      const u32 width = g.type.kind == ValType::V128 ? 2 : 1;
      for (u32 k = 0; k < g.count && k < 64; ++k) {
        const u32 index = g.first_index + k;
        std::printf("  %s %u = %s\n", index < params ? "param" : "local", index,
                    format(g.type, base + g.first_slot + static_cast<u64>(k) * width).c_str());
      }
      if (g.count > 64) std::printf("  ... %u more of the same type\n", g.count - 64);
    }
  }

  void stack() const {
    const Thread& t = s_.thread();
    if (t.frames.empty()) {
      std::printf("no frames\n");
      return;
    }
    const Frame& f = t.frames.back();
    const u32 first = f.base + s_.store().funcs[f.func].code->local_slots;
    if (first >= t.sp) std::printf("  the operand stack is empty\n");
    // Slots carry no types at run time, so they are shown raw, top first.
    for (u32 i = t.sp; i-- > first;)
      std::printf("  [%u] 0x%016llx\n", i - first, static_cast<unsigned long long>(t.slots[i]));
  }

  void dump(u64 addr, u64 len) const {
    if (s_.store().memories.empty()) {
      std::printf("the program has no memory\n");
      return;
    }
    const Memory& mem = *s_.store().memories[inst_.memories.empty() ? 0 : inst_.memories[0]];
    if (!mem.in_bounds(addr, len)) {
      std::printf("0x%llx+%llu is outside the memory (%llu bytes)\n", static_cast<unsigned long long>(addr),
                  static_cast<unsigned long long>(len), static_cast<unsigned long long>(mem.size()));
      return;
    }
    for (u64 at = 0; at < len; at += 16) {
      std::printf("%08llx ", static_cast<unsigned long long>(addr + at));
      std::string text;
      for (u64 i = at; i < at + 16; ++i) {
        if (i < len) {
          const u8 b = mem.data()[addr + i];
          std::printf(" %02x", b);
          text += b >= 0x20 && b < 0x7F ? static_cast<char>(b) : '.';
        } else {
          std::printf("   ");
        }
      }
      std::printf("  |%s|\n", text.c_str());
    }
  }

  // ---- commands ----

  static u64 number(const std::string& text, u64 fallback) {
    return text.empty() ? fallback : std::strtoull(text.c_str(), nullptr, 0);
  }

  u32 memory0() const { return inst_.memories.empty() ? 0 : inst_.memories[0]; }

  bool command(const std::string& line) {
    std::istringstream words(line);
    std::string cmd, a, b;
    words >> cmd >> a >> b;
    if (cmd == "quit" || cmd == "q") return false;
    if (cmd == "help") {
      std::printf("break <function>[+<instruction>] | break @<code offset> | delete [<n>]\n"
                  "watch <address> [<length>] | unwatch\n"
                  "continue (c) | step [n] (s) | next (n) | finish\n"
                  "reverse-continue (rc) | reverse-step [n] (rs) | reverse-next (rn) | reverse-finish (rf)\n"
                  "goto <step> | last-write <address> [<length>]\n"
                  "backtrace (bt) | locals | stack | x <address> [<length>] | where | info | quit\n");
    } else if (cmd == "break" || cmd == "b") {
      Location l;
      if (!parse_location(a, l)) {
        std::printf("no such place: %s\n", a.c_str());
        return true;
      }
      breakpoints_.push_back(l);
      s_.set_breakpoints(breakpoints_);
      std::printf("breakpoint %zu at %s\n", breakpoints_.size(), describe(l).c_str());
    } else if (cmd == "delete") {
      if (a.empty()) {
        breakpoints_.clear();
      } else {
        const u64 n = number(a, 0);
        if (n == 0 || n > breakpoints_.size()) {
          std::printf("no breakpoint %s\n", a.c_str());
          return true;
        }
        breakpoints_.erase(breakpoints_.begin() + static_cast<std::ptrdiff_t>(n - 1));
      }
      s_.set_breakpoints(breakpoints_);
      std::printf("%zu breakpoints\n", breakpoints_.size());
    } else if (cmd == "watch") {
      const u64 addr = number(a, 0), len = number(b, 1);
      s_.set_watch(memory0(), addr, len);
      std::printf("watching %llu bytes at 0x%llx\n", static_cast<unsigned long long>(len),
                  static_cast<unsigned long long>(addr));
    } else if (cmd == "unwatch") {
      s_.set_watch(0, 0, 0);
      std::printf("not watching\n");
    } else if (cmd == "continue" || cmd == "c") {
      report(s_.continue_to());
    } else if (cmd == "reverse-continue" || cmd == "rc") {
      report(s_.reverse_continue());
    } else if (cmd == "step" || cmd == "s") {
      report(s_.run_to(s_.now() + number(a, 1)));
    } else if (cmd == "reverse-step" || cmd == "rs") {
      const u64 n = number(a, 1);
      if (s_.now() == 0) report(StopInfo{Stop::Start, Trap::None, 0, {}});
      else report(s_.run_to(s_.now() - std::min(n, s_.now())));
    } else if (cmd == "next" || cmd == "n") {
      report(s_.next());
    } else if (cmd == "reverse-next" || cmd == "rn") {
      report(s_.reverse_next());
    } else if (cmd == "finish") {
      report(s_.finish());
    } else if (cmd == "reverse-finish" || cmd == "rf") {
      report(s_.reverse_finish());
    } else if (cmd == "goto") {
      report(s_.run_to(number(a, 0)));
    } else if (cmd == "last-write") {
      const u64 addr = number(a, 0), len = number(b, 1);
      const std::optional<WriteInfo> w = s_.last_write(memory0(), addr, len);
      if (!w) {
        std::printf("nothing before step %llu wrote 0x%llx\n", now(), static_cast<unsigned long long>(addr));
      } else {
        std::printf("0x%llx was last written at step %llu by %s%s\n", static_cast<unsigned long long>(addr),
                    static_cast<unsigned long long>(w->step), describe(w->where).c_str(), w->by_host ? " (a host call wrote it)" : "");
        where();
      }
    } else if (cmd == "backtrace" || cmd == "bt") {
      backtrace();
    } else if (cmd == "locals") {
      locals();
    } else if (cmd == "stack") {
      stack();
    } else if (cmd == "x") {
      dump(number(a, 0), number(b, 64));
    } else if (cmd == "where") {
      where();
    } else if (cmd == "info") {
      std::printf("step %llu, %s; %zu host calls recorded, %zu checkpoints, %zu breakpoints; state %016llx\n",
                  now(), s_.at_end() ? "ended" : s_.replaying() ? "in the past" : "at the present", s_.log().entries.size(),
                  s_.checkpoints().size(), breakpoints_.size(), static_cast<unsigned long long>(s_.state_hash()));
    } else {
      std::printf("unknown command: %s (try help)\n", cmd.c_str());
    }
    return true;
  }

  Session& s_;
  const Module& m_;
  Instance& inst_;
  std::vector<Location> breakpoints_;
};

}  // namespace

int run_debugger(Session& session, const Module& module, Instance& instance, std::istream& commands, bool echo) {
  return Debugger(session, module, instance).run(commands, echo);
}

}  // namespace pendulum
