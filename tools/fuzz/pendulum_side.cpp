// pendulum-fuzz-run: Pendulum's half of the differential fuzzer.
//
//   pendulum-fuzz-run [--engine <name>] [--plant <bug>] module.wasm
//
// Prints the transcript described in transcript.h. Always exits 0 unless it
// could not read the file; a crash is therefore a finding in itself.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <vector>

#include "runtime/exec.h"
#include "runtime/fast.h"
#include "runtime/linker.h"
#include "runtime/planted.h"
#include "transcript.h"
#include "wasm/module.h"

using namespace pendulum;

namespace {

// Guards against a hang in this engine; the generated modules carry their own
// termination counter, so reaching this is itself worth looking at.
constexpr u64 kStepLimit = 200'000'000;

const char* trap_class(Trap t) {
  switch (t) {
    case Trap::Unreachable: return fuzz::kUnreachable;
    case Trap::MemoryOutOfBounds: return fuzz::kMemOob;
    case Trap::TableOutOfBounds:
    case Trap::UndefinedElement: return fuzz::kTableOob;
    case Trap::UninitializedElement: return fuzz::kIndirectNull;
    case Trap::IndirectCallTypeMismatch: return fuzz::kIndirectSig;
    case Trap::IntegerDivideByZero: return fuzz::kDivZero;
    case Trap::IntegerOverflow: return fuzz::kIntOverflow;
    case Trap::InvalidConversionToInteger: return fuzz::kBadConversion;
    case Trap::NullReference: return fuzz::kNullRef;
    case Trap::UncaughtException: return fuzz::kException;
    case Trap::StackExhausted: return fuzz::kStack;
    case Trap::FuelExhausted: return fuzz::kFuel;
    case Trap::ResourceLimit: return fuzz::kResource;
    default: return "!other";
  }
}

std::string format(const Value& v) {
  switch (v.type.kind) {
    case ValType::I32: return fuzz::fmt_i32(v.as_i32());
    case ValType::I64: return fuzz::fmt_i64(v.as_i64());
    case ValType::F32: return fuzz::fmt_f32(v.as_i32());
    case ValType::F64: return fuzz::fmt_f64(v.as_i64());
    case ValType::V128: return fuzz::fmt_v128(v.as_v128().bytes);
    default:
      return fuzz::fmt_ref(v.type.heap == kHeapFunc     ? "funcref"
                           : v.type.heap == kHeapExtern ? "externref"
                           : v.type.heap == kHeapExn    ? "exnref"
                                                        : "ref",
                           v.is_null_ref());
  }
}

// Memories by content, globals by value, tables by which entries are null:
// everything a later call could observe, in export order.
std::string state_hash(const Store& store, const Instance& inst) {
  fuzz::Hash h;
  for (const Export& e : inst.module->exports) {
    switch (e.kind) {
      case ExternKind::Memory: {
        const Memory& m = *store.memories[inst.memories[e.index]];
        h.u64(m.size());
        h.bytes(m.data(), static_cast<std::size_t>(m.size()));
        break;
      }
      case ExternKind::Global: {
        const Global& g = store.globals[inst.globals[e.index]];
        if (g.type.type.is_ref()) {
          h.u64(g.lo == kNullRef ? 0 : 1);
        } else {
          h.u64(g.lo);
          h.u64(g.type.type.kind == ValType::V128 ? g.hi : 0);
        }
        break;
      }
      case ExternKind::Table: {
        const Table& t = store.tables[inst.tables[e.index]];
        h.u64(t.elems.size());
        for (u64 ref : t.elems) h.u64(ref == kNullRef ? 0 : 1);
        break;
      }
      default: break;
    }
  }
  return fuzz::hex(h.h, 16);
}

}  // namespace

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IOLBF, 1 << 16);
  std::string path;
  std::string engine = "reference";
  StoreLimits limits;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--max-memory-pages" && i + 1 < argc) {
      // For diagnosing a slow module only: a cap changes memory.grow results.
      limits.max_memory_pages = std::strtoull(argv[++i], nullptr, 0);
    } else if (a == "--engine" && i + 1 < argc) {
      engine = argv[++i];
    } else if (a == "--plant" && i + 1 < argc) {
      if (!planted::enable(argv[++i])) {
        std::fprintf(stderr, "unknown planted bug (or planted bugs not compiled in): %s\n", argv[i]);
        return 2;
      }
    } else {
      path = a;
    }
  }
  std::ifstream in(path, std::ios::binary);
  if (path.empty() || !in) {
    std::fprintf(stderr, "usage: pendulum-fuzz-run [--engine <name>] [--plant <bug>] module.wasm\n");
    return 2;
  }
  const std::vector<u8> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

  auto loaded = load_module(bytes, Features::wasm3());
  if (!loaded) {
    // "unsupported" is not a verdict on the module; the driver counts it apart.
    std::printf("load %s\n", loaded.error().kind == ErrorKind::Unsupported ? "unsupported" : "rejected");
    std::printf("# %s\n", loaded.error().message.c_str());
    return 0;
  }
  std::printf("load ok\n");

  Store store(limits);
  if (!select_engine(store, engine)) {
    std::fprintf(stderr, "unknown or unavailable engine: %s\n", engine.c_str());
    return 2;
  }
  Linker linker;
  const Instantiation inst = linker.instantiate(store, *loaded, kStepLimit);
  if (inst.error) {
    std::printf("instantiate link-error\n# %s\n", inst.error->message.c_str());
    return 0;
  }
  if (inst.trap != Trap::None) {
    std::printf("instantiate trap %s\n", trap_class(inst.trap));
    return 0;
  }
  std::printf("instantiate ok\n");
  std::printf("state %s\n", state_hash(store, *inst.instance).c_str());

  const Module& m = **loaded;
  unsigned ordinal = 0;
  for (const Export& e : m.exports) {
    if (e.kind != ExternKind::Func) continue;
    if (ordinal >= static_cast<unsigned>(fuzz::kMaxExportedFunctionsCalled)) break;
    const u32 addr = inst.instance->funcs[e.index];
    const FuncType& type = m.func_type(e.index);
    for (int call = 0; call < fuzz::kCallsPerExport; ++call) {
      std::vector<Value> args;
      for (unsigned p = 0; p < type.params.size(); ++p) {
        fuzz::ArgGen gen(ordinal, static_cast<unsigned>(call), p);
        const ValType t = type.params[p];
        switch (t.kind) {
          case ValType::I32: args.push_back(Value::i32(gen.i32())); break;
          case ValType::I64: args.push_back(Value::i64(gen.i64())); break;
          case ValType::F32: args.push_back(Value::f32_bits(gen.f32())); break;
          case ValType::F64: args.push_back(Value::f64_bits(gen.f64())); break;
          case ValType::V128: {
            V128 v;
            const u64 lo = gen.next(), hi = gen.next();
            std::memcpy(v.bytes, &lo, 8);
            std::memcpy(v.bytes + 8, &hi, 8);
            args.push_back(Value::v128(v));
            break;
          }
          default: args.push_back(Value::null_ref(t)); break;
        }
      }
      const auto started = std::chrono::steady_clock::now();
      const InvokeResult r = invoke(store, addr, args, kStepLimit);
      const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
      // Comment lines are not compared; they are there for a human reading a
      // saved transcript.
      std::printf("# %llu steps, %lld ms\n", static_cast<unsigned long long>(r.steps),
                  static_cast<long long>(ms.count()));
      std::string line = "call " + std::to_string(ordinal) + " " + std::to_string(call);
      if (r.trap != Trap::None) {
        line += std::string(" trap ") + trap_class(r.trap);
      } else {
        line += " ok";
        for (const Value& v : r.values) line += " " + format(v);
      }
      std::printf("%s\n", line.c_str());
      if (r.trap != Trap::None && trap_class(r.trap)[0] == '!') {
        std::printf("done\n");
        return 0;
      }
      std::printf("state %s\n", state_hash(store, *inst.instance).c_str());
    }
    ++ordinal;
  }
#if defined(PENDULUM_PLANTED_BUGS)
  // A comment line (not compared): how often this module's execution was in
  // a situation where each planted bug would have changed a result.
  std::printf("# observable load16_s %llu/%llu min %llu/%llu br_table %llu/%llu"
              " catch_all %llu catch_all_ref %llu caught %llu\n",
              static_cast<unsigned long long>(planted::observed.load16_s_top_bit_set),
              static_cast<unsigned long long>(planted::observed.load16_s_executed),
              static_cast<unsigned long long>(planted::observed.min_zeros_of_opposite_sign),
              static_cast<unsigned long long>(planted::observed.min_executed),
              static_cast<unsigned long long>(planted::observed.br_table_index_out_of_range),
              static_cast<unsigned long long>(planted::observed.br_table_executed),
              static_cast<unsigned long long>(planted::observed.catch_all_with_payload),
              static_cast<unsigned long long>(planted::observed.catch_all_ref_with_payload),
              static_cast<unsigned long long>(planted::observed.exceptions_caught));
#endif
  std::printf("done\n");
  return 0;
}
