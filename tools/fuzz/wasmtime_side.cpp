// wasmtime-fuzz-run: the oracle's half of the differential fuzzer, written
// against wasmtime's C API. Prints the transcript described in transcript.h.
//
// Built only when PENDULUM_WASMTIME_C_API points at an unpacked wasmtime
// C API release (see docs/DESIGN.md, "Differential fuzzing").
#include <wasmtime.h>

#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "transcript.h"

namespace {

const char* trap_class(wasmtime_trap_code_t code) {
  switch (code) {
    case WASMTIME_TRAP_CODE_STACK_OVERFLOW: return fuzz::kStack;
    case WASMTIME_TRAP_CODE_MEMORY_OUT_OF_BOUNDS: return fuzz::kMemOob;
    case WASMTIME_TRAP_CODE_TABLE_OUT_OF_BOUNDS: return fuzz::kTableOob;
    case WASMTIME_TRAP_CODE_INDIRECT_CALL_TO_NULL: return fuzz::kIndirectNull;
    case WASMTIME_TRAP_CODE_BAD_SIGNATURE: return fuzz::kIndirectSig;
    case WASMTIME_TRAP_CODE_INTEGER_OVERFLOW: return fuzz::kIntOverflow;
    case WASMTIME_TRAP_CODE_INTEGER_DIVISION_BY_ZERO: return fuzz::kDivZero;
    case WASMTIME_TRAP_CODE_BAD_CONVERSION_TO_INTEGER: return fuzz::kBadConversion;
    case WASMTIME_TRAP_CODE_UNREACHABLE_CODE_REACHED: return fuzz::kUnreachable;
    case WASMTIME_TRAP_CODE_NULL_REFERENCE: return fuzz::kNullRef;
    case WASMTIME_TRAP_CODE_OUT_OF_FUEL: return fuzz::kFuel;
    case WASMTIME_TRAP_CODE_ALLOCATION_TOO_LARGE: return fuzz::kResource;
    default: return "!other";
  }
}

std::string describe_trap(wasm_trap_t* trap) {
  wasmtime_trap_code_t code;
  std::string s = wasmtime_trap_code(trap, &code) ? trap_class(code) : "!host-trap";
  if (s == "!host-trap") {
    // wasmtime reports a WebAssembly exception that leaves the outermost
    // frame as a trap without a trap code; only its message says what it is.
    wasm_message_t msg;
    wasm_trap_message(trap, &msg);
    std::string text(msg.data, msg.size);
    wasm_byte_vec_delete(&msg);
    if (text.find("thrown Wasm exception") != std::string::npos) s = fuzz::kException;
    for (char& c : text)
      if (c == '\n' || c == '\r') c = ' ';
    std::printf("# wasmtime trap without a code: %s\n", text.c_str());
  }
  wasm_trap_delete(trap);
  return s;
}

std::string error_text(wasmtime_error_t* err) {
  wasm_byte_vec_t msg;
  wasmtime_error_message(err, &msg);
  std::string s(msg.data, msg.size);
  wasm_byte_vec_delete(&msg);
  wasmtime_error_delete(err);
  for (char& c : s)
    if (c == '\n' || c == '\r') c = ' ';
  return s;
}

std::string format(wasmtime_context_t* cx, wasmtime_val_t& v) {
  std::string s;
  switch (v.kind) {
    case WASMTIME_I32: s = fuzz::fmt_i32(static_cast<std::uint32_t>(v.of.i32)); break;
    case WASMTIME_I64: s = fuzz::fmt_i64(static_cast<std::uint64_t>(v.of.i64)); break;
    case WASMTIME_F32: {
      std::uint32_t bits;
      std::memcpy(&bits, &v.of.f32, 4);
      s = fuzz::fmt_f32(bits);
      break;
    }
    case WASMTIME_F64: {
      std::uint64_t bits;
      std::memcpy(&bits, &v.of.f64, 8);
      s = fuzz::fmt_f64(bits);
      break;
    }
    case WASMTIME_V128: s = fuzz::fmt_v128(v.of.v128); break;
    case WASMTIME_FUNCREF: s = fuzz::fmt_ref("funcref", wasmtime_funcref_is_null(&v.of.funcref)); break;
    case WASMTIME_EXTERNREF: s = fuzz::fmt_ref("externref", wasmtime_externref_is_null(&v.of.externref)); break;
    case WASMTIME_EXNREF: s = fuzz::fmt_ref("exnref", wasmtime_exnref_is_null(&v.of.exnref)); break;
    default: s = "ref:?"; break;
  }
  (void)cx;
  wasmtime_val_unroot(&v);
  return s;
}

std::string state_hash(wasmtime_context_t* cx, const wasmtime_instance_t* inst) {
  fuzz::Hash h;
  for (std::size_t i = 0;; ++i) {
    char* name;
    std::size_t name_len;
    wasmtime_extern_t item;
    if (!wasmtime_instance_export_nth(cx, inst, i, &name, &name_len, &item)) break;
    switch (item.kind) {
      case WASMTIME_EXTERN_MEMORY: {
        const std::size_t size = wasmtime_memory_data_size(cx, &item.of.memory);
        h.u64(size);
        h.bytes(wasmtime_memory_data(cx, &item.of.memory), size);
        break;
      }
      case WASMTIME_EXTERN_GLOBAL: {
        wasmtime_val_t v;
        wasmtime_global_get(cx, &item.of.global, &v);
        switch (v.kind) {
          case WASMTIME_I32: h.u64(static_cast<std::uint32_t>(v.of.i32)); h.u64(0); break;
          case WASMTIME_I64: h.u64(static_cast<std::uint64_t>(v.of.i64)); h.u64(0); break;
          case WASMTIME_F32: {
            std::uint32_t bits;
            std::memcpy(&bits, &v.of.f32, 4);
            h.u64(bits);
            h.u64(0);
            break;
          }
          case WASMTIME_F64: {
            std::uint64_t bits;
            std::memcpy(&bits, &v.of.f64, 8);
            h.u64(bits);
            h.u64(0);
            break;
          }
          case WASMTIME_V128: {
            std::uint64_t lo, hi;
            std::memcpy(&lo, v.of.v128, 8);
            std::memcpy(&hi, v.of.v128 + 8, 8);
            h.u64(lo);
            h.u64(hi);
            break;
          }
          case WASMTIME_FUNCREF: h.u64(wasmtime_funcref_is_null(&v.of.funcref) ? 0 : 1); break;
          case WASMTIME_EXTERNREF: h.u64(wasmtime_externref_is_null(&v.of.externref) ? 0 : 1); break;
          case WASMTIME_EXNREF: h.u64(wasmtime_exnref_is_null(&v.of.exnref) ? 0 : 1); break;
          default: h.u64(0xBAD); break;
        }
        wasmtime_val_unroot(&v);
        break;
      }
      case WASMTIME_EXTERN_TABLE: {
        const std::uint64_t size = wasmtime_table_size(cx, &item.of.table);
        h.u64(size);
        for (std::uint64_t k = 0; k < size; ++k) {
          wasmtime_val_t v;
          if (!wasmtime_table_get(cx, &item.of.table, k, &v)) {
            h.u64(0xBAD);
            continue;
          }
          const bool null = v.kind == WASMTIME_FUNCREF   ? wasmtime_funcref_is_null(&v.of.funcref)
                            : v.kind == WASMTIME_EXTERNREF ? wasmtime_externref_is_null(&v.of.externref)
                            : v.kind == WASMTIME_EXNREF    ? wasmtime_exnref_is_null(&v.of.exnref)
                                                           : false;
          h.u64(null ? 0 : 1);
          wasmtime_val_unroot(&v);
        }
        break;
      }
      default: break;
    }
  }
  return fuzz::hex(h.h, 16);
}

// The signatures of the exported functions, in export order, read straight
// from the binary. wasmtime's C API cannot describe a function type that
// mentions v128 (its generic type reflection aborts), so the oracle does not
// ask it. This reader is independent of Pendulum's decoder on purpose, and it
// only has to understand what the generator emits: plain function types and
// no imports.
struct Signature {
  std::vector<unsigned char> params, results;
};

struct BinaryReader {
  const std::vector<unsigned char>& b;
  std::size_t at = 0;
  bool ok = true;
  unsigned char byte() {
    if (at >= b.size()) {
      ok = false;
      return 0;
    }
    return b[at++];
  }
  std::uint32_t leb() {
    std::uint32_t result = 0;
    for (unsigned shift = 0; shift < 35; shift += 7) {
      const unsigned char c = byte();
      result |= static_cast<std::uint32_t>(c & 0x7F) << shift;
      if (!(c & 0x80)) break;
    }
    return result;
  }
};

bool exported_signatures(const std::vector<unsigned char>& bytes, std::vector<Signature>& out) {
  std::vector<Signature> types;
  std::vector<std::uint32_t> funcs;  // type index of every function
  BinaryReader r{bytes};
  r.at = 8;
  while (r.ok && r.at < bytes.size()) {
    const unsigned char id = r.byte();
    const std::uint32_t size = r.leb();
    const std::size_t end = r.at + size;
    if (end > bytes.size()) return false;
    if (id == 1) {
      const std::uint32_t n = r.leb();
      for (std::uint32_t i = 0; i < n && r.ok; ++i) {
        if (r.byte() != 0x60) return false;
        Signature s;
        for (std::uint32_t k = r.leb(); k > 0 && r.ok; --k) s.params.push_back(r.byte());
        for (std::uint32_t k = r.leb(); k > 0 && r.ok; --k) s.results.push_back(r.byte());
        types.push_back(s);
      }
    } else if (id == 2) {
      if (r.leb() != 0) return false;  // imports are not generated
    } else if (id == 3) {
      for (std::uint32_t n = r.leb(); n > 0 && r.ok; --n) funcs.push_back(r.leb());
    } else if (id == 7) {
      for (std::uint32_t n = r.leb(); n > 0 && r.ok; --n) {
        r.at += r.leb();  // the name
        const unsigned char kind = r.byte();
        const std::uint32_t index = r.leb();
        if (kind != 0) continue;
        if (index >= funcs.size() || funcs[index] >= types.size()) return false;
        out.push_back(types[funcs[index]]);
      }
    }
    r.at = end;
  }
  return r.ok;
}

}  // namespace

int main(int argc, char** argv) {
  std::setvbuf(stdout, nullptr, _IOLBF, 1 << 16);
  if (argc != 2) {
    std::fprintf(stderr, "usage: wasmtime-fuzz-run module.wasm\n");
    return 2;
  }
  std::ifstream in(argv[1], std::ios::binary);
  if (!in) {
    std::fprintf(stderr, "cannot read %s\n", argv[1]);
    return 2;
  }
  const std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

  wasm_config_t* config = wasm_config_new();
  // The same point in the specification's NaN freedom that Pendulum picks:
  // arithmetic results are canonical NaNs.
  wasmtime_config_cranelift_nan_canonicalization_set(config, true);
  wasmtime_config_parallel_compilation_set(config, false);  // one core per child process
  wasmtime_config_wasm_simd_set(config, true);
  wasmtime_config_wasm_bulk_memory_set(config, true);
  wasmtime_config_wasm_reference_types_set(config, true);
  wasmtime_config_wasm_multi_value_set(config, true);
  wasmtime_config_wasm_multi_memory_set(config, true);
  wasmtime_config_wasm_memory64_set(config, true);
  wasmtime_config_wasm_tail_call_set(config, true);
  wasmtime_config_wasm_exceptions_set(config, true);
  wasm_engine_t* engine = wasm_engine_new_with_config(config);
  wasmtime_store_t* store = wasmtime_store_new(engine, nullptr, nullptr);
  wasmtime_context_t* cx = wasmtime_store_context(store);

  wasmtime_module_t* module = nullptr;
  if (wasmtime_error_t* err = wasmtime_module_new(engine, bytes.data(), bytes.size(), &module)) {
    std::printf("load rejected\n# %s\n", error_text(err).c_str());
    return 0;
  }
  std::printf("load ok\n");

  wasmtime_instance_t instance;
  wasm_trap_t* trap = nullptr;
  if (wasmtime_error_t* err = wasmtime_instance_new(cx, module, nullptr, 0, &instance, &trap)) {
    // An exception thrown out of the start function comes back as an error,
    // not a trap (found by campaign 7; reports/fuzz.json); only the message
    // tells it from a link error. Pendulum reports it as the trap it is.
    const std::string text = error_text(err);
    if (text.find("thrown Wasm exception") != std::string::npos)
      std::printf("instantiate trap %s\n# wasmtime error: %s\n", fuzz::kException, text.c_str());
    else
      std::printf("instantiate link-error\n# %s\n", text.c_str());
    return 0;
  }
  if (trap) {
    std::printf("instantiate trap %s\n", describe_trap(trap).c_str());
    return 0;
  }
  std::printf("instantiate ok\n");
  std::printf("state %s\n", state_hash(cx, &instance).c_str());

  std::vector<Signature> signatures;
  if (!exported_signatures(bytes, signatures)) {
    std::printf("# the oracle could not read the export signatures\n");
    return 3;
  }
  unsigned ordinal = 0;
  for (std::size_t i = 0;; ++i) {
    char* name;
    std::size_t name_len;
    wasmtime_extern_t item;
    if (!wasmtime_instance_export_nth(cx, &instance, i, &name, &name_len, &item)) break;
    if (item.kind != WASMTIME_EXTERN_FUNC) continue;
    if (ordinal >= static_cast<unsigned>(fuzz::kMaxExportedFunctionsCalled)) break;
    if (ordinal >= signatures.size()) return 3;
    const wasmtime_func_t func = item.of.func;
    const std::vector<unsigned char>& params = signatures[ordinal].params;
    const std::size_t num_results = signatures[ordinal].results.size();
    for (int call = 0; call < fuzz::kCallsPerExport; ++call) {
      std::vector<wasmtime_val_t> args(params.size());
      for (unsigned p = 0; p < params.size(); ++p) {
        fuzz::ArgGen gen(ordinal, static_cast<unsigned>(call), p);
        wasmtime_val_t& v = args[p];
        std::memset(&v, 0, sizeof v);
        switch (params[p]) {
          case 0x7F: v.kind = WASMTIME_I32; v.of.i32 = static_cast<std::int32_t>(gen.i32()); break;
          case 0x7E: v.kind = WASMTIME_I64; v.of.i64 = static_cast<std::int64_t>(gen.i64()); break;
          case 0x7D: {
            const std::uint32_t bits = gen.f32();
            v.kind = WASMTIME_F32;
            std::memcpy(&v.of.f32, &bits, 4);
            break;
          }
          case 0x7C: {
            const std::uint64_t bits = gen.f64();
            v.kind = WASMTIME_F64;
            std::memcpy(&v.of.f64, &bits, 8);
            break;
          }
          case 0x6F: v.kind = WASMTIME_EXTERNREF; break;  // zeroed: null
          case 0x70: v.kind = WASMTIME_FUNCREF; break;    // zeroed: null
          case 0x69: v.kind = WASMTIME_EXNREF; break;     // zeroed: null
          default: {  // 0x7B, v128
            const std::uint64_t lo = gen.next(), hi = gen.next();
            v.kind = WASMTIME_V128;
            std::memcpy(v.of.v128, &lo, 8);
            std::memcpy(v.of.v128 + 8, &hi, 8);
            break;
          }
        }
      }
      std::vector<wasmtime_val_t> out(num_results);
      trap = nullptr;
      wasmtime_error_t* err = wasmtime_func_call(cx, &func, args.data(), args.size(), out.data(), out.size(), &trap);
      std::string line = "call " + std::to_string(ordinal) + " " + std::to_string(call);
      bool stop = false;
      if (err) {
        line += " error " + error_text(err);
        stop = true;
      } else if (trap) {
        const std::string cls = describe_trap(trap);
        line += " trap " + cls;
        stop = cls[0] == '!';
      } else {
        line += " ok";
        for (wasmtime_val_t& v : out) line += " " + format(cx, v);
      }
      std::printf("%s\n", line.c_str());
      if (stop) {
        std::printf("done\n");
        return 0;
      }
      std::printf("state %s\n", state_hash(cx, &instance).c_str());
    }
    ++ordinal;
  }
  std::printf("done\n");
  return 0;
}
