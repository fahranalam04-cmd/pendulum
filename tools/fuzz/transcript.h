// What the differential fuzzer compares.
//
// Two programs, one per engine, each load the same module, call the same
// exports with the same arguments and print a transcript: one line per event.
// The driver (scripts/fuzz.py) compares the transcripts line by line. This
// header holds everything both programs must agree on: the argument values,
// the line formats, the names of trap classes and the state hash.
//
// It deliberately depends on neither engine.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace fuzz {

inline constexpr int kCallsPerExport = 3;
inline constexpr int kMaxExportedFunctionsCalled = 40;

// FNV-1a, 64 bit. Not cryptographic; it only has to make differing states
// produce differing lines.
struct Hash {
  std::uint64_t h = 1469598103934665603ull;
  void bytes(const void* p, std::size_t n) {
    const unsigned char* b = static_cast<const unsigned char*>(p);
    for (std::size_t i = 0; i < n; ++i) {
      h ^= b[i];
      h *= 1099511628211ull;
    }
  }
  void u64(std::uint64_t v) { bytes(&v, 8); }
};

// Deterministic argument values: a function of (export ordinal, call number,
// parameter position) only. Half the time a value comes from a pool of
// boundary cases, because that is where engines disagree.
struct ArgGen {
  std::uint64_t s;
  ArgGen(unsigned export_ordinal, unsigned call, unsigned param)
      : s(0x9E3779B97F4A7C15ull * (export_ordinal + 1) + 0xBF58476D1CE4E5B9ull * (call + 1) + 0x94D049BB133111EBull * param) {}
  std::uint64_t next() {  // splitmix64
    std::uint64_t z = (s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
  }
  std::uint32_t i32() {
    static const std::uint32_t pool[] = {0, 1, 2, 0xFFFFFFFFu, 0x80000000u, 0x7FFFFFFFu, 0xFFFF, 0x10000, 0x8000, 31, 32, 33, 0xFFFFFFFEu};
    const std::uint64_t r = next();
    return (r & 1) ? pool[(r >> 1) % (sizeof pool / sizeof pool[0])] : static_cast<std::uint32_t>(r >> 16);
  }
  std::uint64_t i64() {
    static const std::uint64_t pool[] = {0, 1, 2, ~0ull, 0x8000000000000000ull, 0x7FFFFFFFFFFFFFFFull, 0xFFFFFFFFull, 0x100000000ull, 63, 64, 65};
    const std::uint64_t r = next();
    return (r & 1) ? pool[(r >> 1) % (sizeof pool / sizeof pool[0])] : next();
  }
  std::uint32_t f32() {  // as bits
    static const std::uint32_t pool[] = {0x00000000u, 0x80000000u, 0x3F800000u, 0xBF800000u, 0x7F800000u, 0xFF800000u,
                                         0x7FC00000u, 0x00000001u, 0x4F000000u, 0xCF000000u, 0x3F000000u, 0x7F7FFFFFu};
    const std::uint64_t r = next();
    return (r & 1) ? pool[(r >> 1) % (sizeof pool / sizeof pool[0])] : static_cast<std::uint32_t>(r >> 16);
  }
  std::uint64_t f64() {  // as bits
    static const std::uint64_t pool[] = {0x0000000000000000ull, 0x8000000000000000ull, 0x3FF0000000000000ull,
                                         0xBFF0000000000000ull, 0x7FF0000000000000ull, 0xFFF0000000000000ull,
                                         0x7FF8000000000000ull, 0x0000000000000001ull, 0x41E0000000000000ull,
                                         0xC1E0000000000000ull, 0x43E0000000000000ull, 0x3FE0000000000000ull};
    const std::uint64_t r = next();
    return (r & 1) ? pool[(r >> 1) % (sizeof pool / sizeof pool[0])] : next();
  }
};

// ---- line formats ----

inline std::string hex(std::uint64_t v, int digits) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%0*llx", digits, static_cast<unsigned long long>(v));
  return buf;
}
inline std::string fmt_i32(std::uint32_t v) { return "i32:" + hex(v, 8); }
inline std::string fmt_i64(std::uint64_t v) { return "i64:" + hex(v, 16); }
inline std::string fmt_f32(std::uint32_t bits) { return "f32:" + hex(bits, 8); }
inline std::string fmt_f64(std::uint64_t bits) { return "f64:" + hex(bits, 16); }
inline std::string fmt_v128(const unsigned char* bytes16) {
  std::string s = "v128:";
  for (int i = 15; i >= 0; --i) s += hex(bytes16[i], 2);
  return s;
}
inline std::string fmt_ref(const char* kind, bool null) { return std::string(kind) + (null ? ":null" : ":ref"); }

// Trap classes. Both engines' own trap kinds are mapped onto these names.
// A class starting with '!' is not comparable between engines (limits that
// are implementation-defined); the driver stops comparing a module there.
inline constexpr const char* kUnreachable = "unreachable";
inline constexpr const char* kMemOob = "memory-out-of-bounds";
inline constexpr const char* kTableOob = "table-out-of-bounds";
inline constexpr const char* kIndirectNull = "indirect-call-to-null";
inline constexpr const char* kIndirectSig = "indirect-call-type-mismatch";
inline constexpr const char* kDivZero = "integer-divide-by-zero";
inline constexpr const char* kIntOverflow = "integer-overflow";
inline constexpr const char* kBadConversion = "invalid-conversion-to-integer";
inline constexpr const char* kNullRef = "null-reference";
inline constexpr const char* kException = "uncaught-exception";
inline constexpr const char* kStack = "!stack-exhausted";
inline constexpr const char* kFuel = "!step-limit";
inline constexpr const char* kResource = "!resource-limit";

}  // namespace fuzz
