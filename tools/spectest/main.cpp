// pendulum-spectest: runs one converted spec-test script.
//
//   pendulum-spectest [--features wasm2|wasm3] [--engine <name>] [--plant <bug>] file.json
//
// The input is the JSON that `wasm-tools json-from-wast` writes for a .wast
// script, next to the .wasm files it refers to. Every command produces one
// line on stdout:
//
//   cmd <TAB> index <TAB> line <TAB> type <TAB> pass|fail <TAB> detail
//
// followed by `steps <TAB> n`, the total number of instructions executed.
// This program decides nothing about skipping: it attempts every command, and
// scripts/conformance.py applies the committed skip list to the results.
//
// Assertions are judged by outcome class, never by message text: a module
// that must be rejected has to be rejected before instantiation; one that
// must not link has to fail at import resolution; and so on.
#include <cstdio>
#include <exception>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "compare.h"
#include "json.h"
#include "runtime/exec.h"
#include "runtime/fast.h"
#include "runtime/linker.h"
#include "runtime/planted.h"
#include "wasm/module.h"

using namespace pendulum;
using namespace spectest;

namespace {

std::optional<std::vector<u8>> read_file(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::nullopt;
  std::vector<u8> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  return data;
}

std::string dirname(const std::string& path) {
  const std::size_t slash = path.find_last_of("/\\");
  return slash == std::string::npos ? "." : path.substr(0, slash);
}

std::string one_line(std::string s) {
  for (char& c : s)
    if (c == '\t' || c == '\n' || c == '\r') c = ' ';
  return s;
}

struct Outcome {
  bool pass = false;
  std::string detail;
  static Outcome ok(std::string detail = "") { return {true, std::move(detail)}; }
  static Outcome fail(std::string detail) { return {false, std::move(detail)}; }
};

// The result of performing an action (invoke or get).
struct ActionResult {
  bool performed = false;  // false: the action could not even be attempted
  std::string problem;
  Trap trap = Trap::None;
  std::vector<Value> values;
};

class Runner {
 public:
  Runner(std::string dir, Features features) : dir_(std::move(dir)), features_(features) {
    define_spectest();
  }

  bool select_engine(const std::string& name) { return pendulum::select_engine(store_, name); }

  u64 steps() const { return steps_; }

  Outcome run(const json::Value& cmd) {
    const std::string type = cmd.str("type");
    if (type == "module") return cmd_module(cmd);
    if (type == "module_definition") return cmd_module_definition(cmd);
    if (type == "module_instance") return cmd_module_instance(cmd);
    if (type == "register") return cmd_register(cmd);
    if (type == "action") return cmd_action(cmd);
    if (type == "assert_return") return cmd_assert_return(cmd);
    if (type == "assert_trap") return cmd_assert_trap(cmd, false);
    if (type == "assert_exhaustion") return cmd_assert_trap(cmd, true);
    if (type == "assert_exception") return cmd_assert_exception(cmd);
    if (type == "assert_malformed" || type == "assert_invalid") return cmd_assert_rejected(cmd);
    if (type == "assert_unlinkable") return cmd_assert_unlinkable(cmd);
    if (type == "assert_uninstantiable") return cmd_assert_uninstantiable(cmd);
    return Outcome::fail("command type not supported by this runner: " + type);
  }

 private:
  // The host module every spec script may import from.
  void define_spectest() {
    auto print = [](HostContext&, std::span<const Value>, std::span<Value>) { return Trap::None; };
    const ValType i32 = ValType::i32(), i64 = ValType::i64(), f32 = ValType::f32(), f64 = ValType::f64();
    linker_.define_host_func(store_, "spectest", "print", FuncType{{}, {}}, print);
    linker_.define_host_func(store_, "spectest", "print_i32", FuncType{{i32}, {}}, print);
    linker_.define_host_func(store_, "spectest", "print_i64", FuncType{{i64}, {}}, print);
    linker_.define_host_func(store_, "spectest", "print_f32", FuncType{{f32}, {}}, print);
    linker_.define_host_func(store_, "spectest", "print_f64", FuncType{{f64}, {}}, print);
    linker_.define_host_func(store_, "spectest", "print_i32_f32", FuncType{{i32, f32}, {}}, print);
    linker_.define_host_func(store_, "spectest", "print_f64_f64", FuncType{{f64, f64}, {}}, print);
    auto global = [&](const char* name, Value v) {
      linker_.define("spectest", name, Extern{ExternKind::Global, store_.add_global(GlobalType{v.type, false}, v)});
    };
    global("global_i32", Value::i32(666));
    global("global_i64", Value::i64(666));
    global("global_f32", Value::f32(666.6f));
    global("global_f64", Value::f64(666.6));
    TableType table;
    table.limits = Limits{10, 20, true, false};
    linker_.define("spectest", "table", Extern{ExternKind::Table, *store_.add_table(table)});
    if (features_.memory64) {
      TableType table64;
      table64.limits = Limits{10, 20, true, true};
      linker_.define("spectest", "table64", Extern{ExternKind::Table, *store_.add_table(table64)});
    }
    MemType mem;
    mem.limits = Limits{1, 2, true, false};
    linker_.define("spectest", "memory", Extern{ExternKind::Memory, *store_.add_memory(mem)});
  }

  // Loads the module a command refers to. A text module can only be loaded
  // if the converter also produced a binary for it.
  Result<std::shared_ptr<const Module>> load(const json::Value& cmd) {
    std::string file;
    if (cmd.str("module_type") == "binary") {
      file = cmd.str("filename");
    } else if (cmd.has("binary_filename")) {
      file = cmd.str("binary_filename");
    } else {
      return Error{ErrorKind::Io, "text-format module (no binary form)", 0};
    }
    const auto bytes = read_file(dir_ + "/" + file);
    if (!bytes) return Error{ErrorKind::Io, "cannot read " + file, 0};
    return load_module(*bytes, features_);
  }

  Instance* find_instance(const json::Value& holder) {
    if (holder.has("module")) {
      const auto it = named_.find(holder.str("module"));
      return it == named_.end() ? nullptr : it->second;
    }
    return current_;
  }

  Outcome instantiate(std::shared_ptr<const Module> module, const std::string& name) {
    const Instantiation inst = linker_.instantiate(store_, std::move(module));
    current_ = nullptr;
    if (inst.error) return Outcome::fail("link error: " + inst.error->message);
    if (inst.trap != Trap::None) return Outcome::fail(std::string("trap during instantiation: ") + trap_message(inst.trap));
    current_ = inst.instance;
    if (!name.empty()) named_[name] = inst.instance;
    return Outcome::ok();
  }

  Outcome cmd_module(const json::Value& cmd) {
    current_ = nullptr;
    auto m = load(cmd);
    if (!m) return Outcome::fail(std::string(error_kind_name(m.error().kind)) + ": " + m.error().message);
    return instantiate(*m, cmd.str("name"));
  }

  Outcome cmd_module_definition(const json::Value& cmd) {
    auto m = load(cmd);
    if (!m) return Outcome::fail(std::string(error_kind_name(m.error().kind)) + ": " + m.error().message);
    last_definition_ = *m;
    if (cmd.has("name")) definitions_[cmd.str("name")] = *m;
    return Outcome::ok();
  }

  Outcome cmd_module_instance(const json::Value& cmd) {
    std::shared_ptr<const Module> m = last_definition_;
    if (cmd.has("module")) {
      const auto it = definitions_.find(cmd.str("module"));
      if (it == definitions_.end()) return Outcome::fail("unknown module definition");
      m = it->second;
    }
    if (!m) return Outcome::fail("no module definition");
    return instantiate(m, cmd.str("instance"));
  }

  Outcome cmd_register(const json::Value& cmd) {
    Instance* inst = current_;
    if (cmd.has("name")) {
      const auto it = named_.find(cmd.str("name"));
      inst = it == named_.end() ? nullptr : it->second;
    }
    if (!inst) return Outcome::fail("no instance to register");
    linker_.define_instance(cmd.str("as"), *inst);
    return Outcome::ok();
  }

  ActionResult perform(const json::Value& action) {
    ActionResult r;
    Instance* inst = find_instance(action);
    if (!inst) {
      r.problem = "no such instance";
      return r;
    }
    const std::string field = action.str("field");
    const std::optional<Extern> ext = inst->find_export(field);
    if (!ext) {
      r.problem = "no such export: " + field;
      return r;
    }
    const std::string kind = action.str("type");
    if (kind == "get") {
      if (ext->kind != ExternKind::Global) {
        r.problem = "export is not a global";
        return r;
      }
      r.performed = true;
      r.values.push_back(store_.global_value(ext->addr));
      return r;
    }
    if (kind != "invoke" || ext->kind != ExternKind::Func) {
      r.problem = "unsupported action";
      return r;
    }
    const FuncType& type = *store_.funcs[ext->addr].type;
    std::vector<Value> args;
    if (const json::Value* list = action.get("args")) {
      for (const json::Value& a : list->array) {
        const std::optional<Value> v = parse_value(a);
        if (!v) {
          r.problem = "unsupported argument type: " + a.str("type");
          return r;
        }
        args.push_back(*v);
      }
    }
    if (args.size() != type.params.size()) {
      r.problem = "argument count does not match the function type";
      return r;
    }
    for (std::size_t i = 0; i < args.size(); ++i) {
      if (args[i].type != type.params[i]) {
        r.problem = "argument type does not match the function type";
        return r;
      }
    }
    const InvokeResult res = invoke(store_, ext->addr, args);
    steps_ += res.steps;
    r.performed = true;
    r.trap = res.trap;
    r.values = res.values;
    return r;
  }

  Outcome cmd_action(const json::Value& cmd) {
    const ActionResult r = perform(*cmd.get("action"));
    if (!r.performed) return Outcome::fail(r.problem);
    if (r.trap != Trap::None) return Outcome::fail(std::string("unexpected trap: ") + trap_message(r.trap));
    return Outcome::ok();
  }

  Outcome cmd_assert_return(const json::Value& cmd) {
    const ActionResult r = perform(*cmd.get("action"));
    if (!r.performed) return Outcome::fail(r.problem);
    if (r.trap != Trap::None) return Outcome::fail(std::string("unexpected trap: ") + trap_message(r.trap));
    const json::Value* expected = cmd.get("expected");
    const std::size_t n = expected ? expected->array.size() : 0;
    if (n != r.values.size())
      return Outcome::fail("expected " + std::to_string(n) + " results, got " + std::to_string(r.values.size()));
    for (std::size_t i = 0; i < n; ++i) {
      if (!matches(r.values[i], expected->array[i])) {
        const json::Value& e = expected->array[i];
        std::string want = e.str("type");
        if (const json::Value* v = e.get("value")) {
          if (v->kind == json::Value::Kind::String) want += ":" + v->string;
          for (const json::Value& lane : v->array) want += " " + lane.string;
        }
        return Outcome::fail("result " + std::to_string(i) + ": got " + describe(r.values[i]) + ", expected " + want);
      }
    }
    return Outcome::ok();
  }

  // assert_trap and assert_exhaustion: the action must trap, and stack
  // exhaustion is its own class.
  Outcome cmd_assert_trap(const json::Value& cmd, bool exhaustion) {
    if (!cmd.has("action")) return Outcome::fail("assert_trap on a module is not supported");
    const ActionResult r = perform(*cmd.get("action"));
    if (!r.performed) return Outcome::fail(r.problem);
    if (r.trap == Trap::None) return Outcome::fail("expected a trap, the call returned");
    if (r.trap == Trap::UncaughtException) return Outcome::fail("expected a trap, got an uncaught exception");
    const bool is_exhaustion = r.trap == Trap::StackExhausted;
    if (exhaustion != is_exhaustion)
      return Outcome::fail(std::string("wrong trap class: ") + trap_message(r.trap));
    return Outcome::ok(trap_message(r.trap));
  }

  // assert_exception: the action must end with an exception that nothing caught.
  Outcome cmd_assert_exception(const json::Value& cmd) {
    const ActionResult r = perform(*cmd.get("action"));
    if (!r.performed) return Outcome::fail(r.problem);
    if (r.trap == Trap::None) return Outcome::fail("expected an exception, the call returned");
    if (r.trap != Trap::UncaughtException) return Outcome::fail(std::string("expected an exception, got trap: ") + trap_message(r.trap));
    return Outcome::ok();
  }

  // assert_malformed and assert_invalid: the module must be rejected before
  // instantiation. Which of the two phases rejects it is reported but not
  // judged; implementations legitimately differ on where a check lives.
  Outcome cmd_assert_rejected(const json::Value& cmd) {
    auto m = load(cmd);
    if (m) return Outcome::fail("module was accepted");
    if (m.error().kind == ErrorKind::Io) return Outcome::fail(m.error().message);
    // Refusing a module because it uses an unimplemented proposal is not the
    // rejection the assertion asks for.
    if (m.error().kind == ErrorKind::Unsupported) return Outcome::fail("not judged: " + m.error().message);
    return Outcome::ok(std::string(error_kind_name(m.error().kind)) + ": " + m.error().message);
  }

  Outcome cmd_assert_unlinkable(const json::Value& cmd) {
    auto m = load(cmd);
    if (!m) return Outcome::fail(std::string("rejected before linking: ") + m.error().message);
    const Instantiation inst = linker_.instantiate(store_, *m);
    if (!inst.error) return Outcome::fail("module linked");
    return Outcome::ok(inst.error->message);
  }

  Outcome cmd_assert_uninstantiable(const json::Value& cmd) {
    auto m = load(cmd);
    if (!m) return Outcome::fail(std::string("rejected before instantiation: ") + m.error().message);
    const Instantiation inst = linker_.instantiate(store_, *m);
    if (inst.error) return Outcome::fail("link error: " + inst.error->message);
    if (inst.trap == Trap::None) return Outcome::fail("module instantiated");
    return Outcome::ok(trap_message(inst.trap));
  }

  std::string dir_;
  Features features_;
  Store store_;
  Linker linker_;
  Instance* current_ = nullptr;
  std::map<std::string, Instance*> named_;
  std::map<std::string, std::shared_ptr<const Module>> definitions_;
  std::shared_ptr<const Module> last_definition_;
  u64 steps_ = 0;
};

}  // namespace

int main(int argc, char** argv) {
  Features features = Features::wasm3();
  std::string path;
  std::string engine = "reference";
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--version") {
      // Which engine a run used is its --engine argument, recorded with the
      // command; this line only says what the binary contains.
      std::printf("pendulum-spectest 0.3.0 (engines: reference, fast; fast means fast-%s in this build)\n",
                  dispatch_name(best_dispatch()));
      return 0;
    } else if (arg == "--features" && i + 1 < argc) {
      const std::string level = argv[++i];
      if (level == "wasm2") features = Features::wasm2();
      else if (level == "wasm3") features = Features::wasm3();
      else {
        std::fprintf(stderr, "unknown feature level: %s\n", level.c_str());
        return 2;
      }
    } else if (arg == "--engine" && i + 1 < argc) {
      engine = argv[++i];
    } else if (arg == "--plant" && i + 1 < argc) {
      if (!planted::enable(argv[++i])) {
        std::fprintf(stderr, "unknown planted bug (or planted bugs not compiled in): %s\n", argv[i]);
        return 2;
      }
    } else {
      path = arg;
    }
  }
  if (path.empty()) {
    std::fprintf(stderr, "usage: pendulum-spectest [--features wasm2|wasm3] [--engine <name>] [--plant <bug>] file.json\n");
    return 2;
  }

  const auto text = read_file(path);
  if (!text) {
    std::fprintf(stderr, "cannot read %s\n", path.c_str());
    return 2;
  }
  json::Value doc;
  try {
    doc = json::parse(std::string_view(reinterpret_cast<const char*>(text->data()), text->size()));
  } catch (const std::exception& e) {
    std::fprintf(stderr, "%s: %s\n", path.c_str(), e.what());
    return 2;
  }
  const json::Value* commands = doc.get("commands");
  if (!commands) {
    std::fprintf(stderr, "%s: no commands\n", path.c_str());
    return 2;
  }

  Runner runner(dirname(path), features);
  if (!runner.select_engine(engine)) {
    std::fprintf(stderr, "unknown or unavailable engine: %s\n", engine.c_str());
    return 2;
  }
  for (std::size_t i = 0; i < commands->array.size(); ++i) {
    const json::Value& cmd = commands->array[i];
    Outcome o;
    try {
      o = runner.run(cmd);
    } catch (const std::exception& e) {
      o = Outcome::fail(std::string("exception: ") + e.what());
    }
    const json::Value* line = cmd.get("line");
    std::printf("cmd\t%zu\t%d\t%s\t%s\t%s\n", i, line ? static_cast<int>(line->number) : 0,
                cmd.str("type").c_str(), o.pass ? "pass" : "fail", one_line(o.detail).c_str());
  }
  std::printf("steps\t%llu\n", static_cast<unsigned long long>(runner.steps()));
  return 0;
}
