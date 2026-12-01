// Values at the embedding boundary, and traps.
//
// Inside the engine a value is one or two untyped 64-bit slots (see
// docs/DESIGN.md section 3.1). `Value` is the typed form used by the API.
#pragma once

#include "base/common.h"
#include "wasm/types.h"

namespace pendulum {

// The slot encoding of a null reference. A non-null function reference is
// its store address plus one; a non-null external reference is the host's
// handle plus one.
inline constexpr u64 kNullRef = 0;

struct Value {
  ValType type = ValType::i32();
  u64 lo = 0;  // the slot; for v128 the low 8 bytes
  u64 hi = 0;  // for v128 the high 8 bytes

  static Value i32(u32 v) { return {ValType::i32(), v, 0}; }
  static Value i64(u64 v) { return {ValType::i64(), v, 0}; }
  static Value f32_bits(u32 bits) { return {ValType::f32(), bits, 0}; }
  static Value f64_bits(u64 bits) { return {ValType::f64(), bits, 0}; }
  static Value f32(float v) { return f32_bits(std::bit_cast<u32>(v)); }
  static Value f64(double v) { return f64_bits(std::bit_cast<u64>(v)); }
  static Value v128(const V128& v) {
    Value r{ValType::v128(), 0, 0};
    std::memcpy(&r.lo, v.bytes, 8);
    std::memcpy(&r.hi, v.bytes + 8, 8);
    return r;
  }
  static Value null_ref(ValType t) { return {t, kNullRef, 0}; }
  static Value extern_ref(u64 handle) { return {ValType::externref(), handle + 1, 0}; }
  static Value func_ref(u32 func_addr) { return {ValType::funcref(), static_cast<u64>(func_addr) + 1, 0}; }

  u32 as_i32() const { return static_cast<u32>(lo); }
  u64 as_i64() const { return lo; }
  float as_f32() const { return std::bit_cast<float>(static_cast<u32>(lo)); }
  double as_f64() const { return std::bit_cast<double>(lo); }
  V128 as_v128() const {
    V128 v;
    std::memcpy(v.bytes, &lo, 8);
    std::memcpy(v.bytes + 8, &hi, 8);
    return v;
  }
  bool is_null_ref() const { return lo == kNullRef; }
  u64 ref_payload() const { return lo - 1; }  // handle or function address
};

// Why execution stopped abnormally. The names follow the specification's
// trap descriptions.
enum class Trap : u8 {
  None,
  Unreachable,
  MemoryOutOfBounds,
  TableOutOfBounds,
  UndefinedElement,          // call_indirect index outside the table
  UninitializedElement,      // call_indirect through a null entry
  IndirectCallTypeMismatch,
  IntegerDivideByZero,
  IntegerOverflow,
  InvalidConversionToInteger,
  StackExhausted,            // frame or value-stack limit reached
  NullReference,             // throw_ref of a null exception reference
  UncaughtException,         // an exception left the outermost frame
  ResourceLimit,             // a store limit other than the stack was reached
  HostError,                 // a host function reported failure
  FuelExhausted,             // the step limit of an invoke was reached
};

inline const char* trap_message(Trap t) {
  switch (t) {
    case Trap::None: return "no trap";
    case Trap::Unreachable: return "unreachable";
    case Trap::MemoryOutOfBounds: return "out of bounds memory access";
    case Trap::TableOutOfBounds: return "out of bounds table access";
    case Trap::UndefinedElement: return "undefined element";
    case Trap::UninitializedElement: return "uninitialized element";
    case Trap::IndirectCallTypeMismatch: return "indirect call type mismatch";
    case Trap::IntegerDivideByZero: return "integer divide by zero";
    case Trap::IntegerOverflow: return "integer overflow";
    case Trap::InvalidConversionToInteger: return "invalid conversion to integer";
    case Trap::StackExhausted: return "call stack exhausted";
    case Trap::NullReference: return "null reference";
    case Trap::UncaughtException: return "uncaught exception";
    case Trap::ResourceLimit: return "resource limit exceeded";
    case Trap::HostError: return "host function failed";
    case Trap::FuelExhausted: return "fuel exhausted";
  }
  return "?";
}

}  // namespace pendulum
