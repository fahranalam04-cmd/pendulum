// pendulum: the command-line tool. Milestone 1 provides `validate`,
// `inspect` and `run --invoke`; WASI, the debugger and record/replay arrive
// in later milestones.
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include "runtime/exec.h"
#include "runtime/linker.h"
#include "wasm/module.h"

using namespace pendulum;

namespace {

int usage() {
  std::fprintf(stderr,
               "usage:\n"
               "  pendulum validate [--wasm2] <file.wasm>\n"
               "  pendulum inspect  [--wasm2] [--code] <file.wasm>\n"
               "  pendulum run      [--wasm2] [--fuel N] <file.wasm> --invoke <export> [args...]\n"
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

int run(std::shared_ptr<const Module> m, const std::string& export_name, const std::vector<std::string>& raw_args,
        u64 fuel) {
  Store store;
  Linker linker;
  const Instantiation inst = linker.instantiate(store, m);
  if (inst.error) {
    std::fprintf(stderr, "link error: %s\n", inst.error->message.c_str());
    return 1;
  }
  if (inst.trap != Trap::None) {
    std::fprintf(stderr, "trap during instantiation: %s\n", trap_message(inst.trap));
    return 1;
  }
  const std::optional<Extern> ext = inst.instance->find_export(export_name);
  if (!ext || ext->kind != ExternKind::Func) {
    std::fprintf(stderr, "error: no exported function named %s\n", export_name.c_str());
    return 1;
  }
  const FuncType& type = *store.funcs[ext->addr].type;
  if (raw_args.size() != type.params.size()) {
    std::fprintf(stderr, "error: %s takes %zu arguments\n", export_name.c_str(), type.params.size());
    return 1;
  }
  std::vector<Value> args;
  for (std::size_t i = 0; i < raw_args.size(); ++i) {
    const char* s = raw_args[i].c_str();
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
  const InvokeResult r = invoke(store, ext->addr, args, fuel);
  if (r.trap != Trap::None) {
    std::fprintf(stderr, "trap: %s (after %llu steps)\n", trap_message(r.trap),
                 static_cast<unsigned long long>(r.steps));
    return 1;
  }
  for (std::size_t i = 0; i < r.values.size(); ++i) {
    if (i) std::printf(" ");
    print_value(r.values[i]);
  }
  if (!r.values.empty()) std::printf("\n");
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) return usage();
  const std::string command = argv[1];
  if (command == "--version") {
    std::printf("pendulum 0.1.0\n");
    return 0;
  }
  Features features = Features::wasm3();
  bool with_code = false;
  u64 fuel = kNoStepLimit;
  std::string file, export_name;
  std::vector<std::string> args;
  for (int i = 2; i < argc; ++i) {
    const std::string a = argv[i];
    if (!export_name.empty()) args.push_back(a);
    else if (a == "--wasm2") features = Features::wasm2();
    else if (a == "--code") with_code = true;
    else if (a == "--fuel" && i + 1 < argc) fuel = std::strtoull(argv[++i], nullptr, 0);
    else if (a == "--invoke" && i + 1 < argc) export_name = argv[++i];
    else if (file.empty()) file = a;
    else return usage();
  }
  if (file.empty()) return usage();
  const std::shared_ptr<const Module> m = load(file, features);
  if (!m) return 1;
  if (command == "validate") {
    std::printf("%s: valid\n", file.c_str());
    return 0;
  }
  if (command == "inspect") return inspect(*m, with_code);
  if (command == "run") {
    if (export_name.empty()) return usage();
    return run(m, export_name, args, fuel);
  }
  return usage();
}
