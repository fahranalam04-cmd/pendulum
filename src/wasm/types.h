// WebAssembly types and the language-level feature switches.
#pragma once

#include <string>
#include <vector>

#include "base/common.h"

namespace pendulum {

// Heap types are either a type index or one of these abstract codes.
inline constexpr u32 kHeapFunc = 0xFFFF'FFF0;
inline constexpr u32 kHeapExtern = 0xFFFF'FFF1;
inline constexpr u32 kHeapExn = 0xFFFF'FFF2;

struct ValType {
  enum Kind : u8 {
    I32,
    I64,
    F32,
    F64,
    V128,
    Ref,
    Bot,  // the unknown type of an operand in unreachable code (validator only)
  };
  Kind kind = I32;
  bool nullable = false;  // meaningful for Ref only
  u32 heap = 0;           // meaningful for Ref only

  static constexpr ValType i32() { return {I32, false, 0}; }
  static constexpr ValType i64() { return {I64, false, 0}; }
  static constexpr ValType f32() { return {F32, false, 0}; }
  static constexpr ValType f64() { return {F64, false, 0}; }
  static constexpr ValType v128() { return {V128, false, 0}; }
  static constexpr ValType bot() { return {Bot, false, 0}; }
  static constexpr ValType funcref() { return {Ref, true, kHeapFunc}; }
  static constexpr ValType externref() { return {Ref, true, kHeapExtern}; }
  static constexpr ValType exnref() { return {Ref, true, kHeapExn}; }

  constexpr bool is_num() const { return kind <= F64; }
  constexpr bool is_vec() const { return kind == V128; }
  constexpr bool is_ref() const { return kind == Ref; }
  constexpr bool is_bot() const { return kind == Bot; }
  // Number of 64-bit stack slots a value of this type occupies.
  constexpr u32 slots() const { return kind == V128 ? 2 : 1; }

  friend constexpr bool operator==(const ValType&, const ValType&) = default;
};

std::string to_string(ValType t);

struct FuncType {
  std::vector<ValType> params;
  std::vector<ValType> results;
  friend bool operator==(const FuncType&, const FuncType&) = default;
};

inline u32 slot_count(const std::vector<ValType>& types) {
  u32 n = 0;
  for (ValType t : types) n += t.slots();
  return n;
}

std::string to_string(const FuncType& t);

struct Limits {
  u64 min = 0;
  u64 max = 0;
  bool has_max = false;
  bool is64 = false;  // address type i64 (memory64 proposal)
};

struct TableType {
  ValType elem = ValType::funcref();
  Limits limits;
};

struct MemType {
  Limits limits;
};

struct GlobalType {
  ValType type;
  bool mut = false;
};

inline constexpr u64 kPageSize = 65536;

// A 128-bit vector as 16 little-endian bytes: lane i of an NxM shape is the
// M/8 bytes starting at byte i*M/8.
struct V128 {
  u8 bytes[16] = {};
  friend bool operator==(const V128& a, const V128& b) {
    return std::memcmp(a.bytes, b.bytes, 16) == 0;
  }
};

enum class ExternKind : u8 { Func = 0, Table = 1, Memory = 2, Global = 3, Tag = 4 };

// Which proposals beyond WebAssembly 2.0 the decoder and validator accept.
// WebAssembly 2.0 itself (multi-value, sign extension, saturating
// conversions, bulk memory, reference types, SIMD) is always on.
struct Features {
  bool tail_call = false;
  bool extended_const = false;
  bool multi_memory = false;
  bool memory64 = false;
  bool exceptions = false;
  // The one part of the typed-function-references proposal implemented so
  // far: a table may carry an initialiser expression for its elements.
  bool table_initializers = false;
  // At the 3.0 level, encodings of the 3.0 proposals that are not
  // implemented (typed function references, GC, relaxed SIMD) are reported
  // as ErrorKind::Unsupported instead of Malformed. At the 2.0 level those
  // encodings simply do not exist and are malformed.
  bool report_unsupported = false;

  static constexpr Features wasm2() { return {}; }
  // Every 3.0 proposal this build implements.
  static constexpr Features wasm3() {
    Features f;
    f.tail_call = true;
    f.extended_const = true;
    f.multi_memory = true;
    f.memory64 = true;
    f.exceptions = true;
    f.table_initializers = true;
    f.report_unsupported = true;
    return f;
  }
};

}  // namespace pendulum
