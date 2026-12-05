// Shared vocabulary types.
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace pendulum {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
#if defined(PENDULUM_LP64_TYPE_CHECK)
// For scripts/clang_syntax_check.sh only. On Linux and macOS a 64-bit integer
// is `long`, so `u64` and a `ull` literal are different types and cannot be
// mixed where a type is deduced; on Windows they are the same type and the
// mistake compiles. The check compiles for a target whose `long` is 64 bits
// with these definitions, which makes a Windows machine see what Linux sees.
using u64 = unsigned long;
#else
using u64 = std::uint64_t;
#endif
using i8 = std::int8_t;
using i16 = std::int16_t;
using i32 = std::int32_t;
#if defined(PENDULUM_LP64_TYPE_CHECK)
using i64 = long;
#else
using i64 = std::int64_t;
#endif
using f32 = float;
using f64 = double;

using Bytes = std::span<const u8>;

// Guest memory, v128 lanes and the slot stack are all defined little-endian;
// the implementation reads them with memcpy and so requires an LE host.
static_assert(std::endian::native == std::endian::little,
              "Pendulum requires a little-endian host");
static_assert(sizeof(f32) == 4 && sizeof(f64) == 8);

// The phase in which a module was rejected. These mirror the outcome classes
// of the spec test suite: malformed (decoding), invalid (validation),
// unlinkable (import resolution).
//
// Unsupported is not a spec outcome: it means the binary uses an encoding
// that belongs to a WebAssembly 3.0 proposal this build does not implement.
// Such a module is refused, but it has not been judged malformed or invalid,
// and the conformance harness must not count the refusal as a correct
// rejection.
enum class ErrorKind : u8 { Malformed, Invalid, Unlinkable, Io, Unsupported };

struct Error {
  ErrorKind kind = ErrorKind::Malformed;
  std::string message;
  std::size_t offset = 0;  // byte offset in the binary, when known
};

// Thrown inside the decoder, validator and linker (cold paths only) and
// converted to an Error value at the public API boundary. Never thrown on an
// execution path.
struct ModuleError : std::exception {
  Error error;
  ModuleError(ErrorKind kind, std::string message, std::size_t offset = 0)
      : error{kind, std::move(message), offset} {}
  const char* what() const noexcept override { return error.message.c_str(); }
};

// A value or an Error.
template <class T>
class Result {
 public:
  Result(T value) : v_(std::move(value)) {}
  Result(Error error) : v_(std::move(error)) {}
  bool ok() const { return v_.index() == 0; }
  explicit operator bool() const { return ok(); }
  T& value() { return std::get<0>(v_); }
  const T& value() const { return std::get<0>(v_); }
  T& operator*() { return value(); }
  T* operator->() { return &value(); }
  const Error& error() const { return std::get<1>(v_); }

 private:
  std::variant<T, Error> v_;
};

inline const char* error_kind_name(ErrorKind k) {
  switch (k) {
    case ErrorKind::Malformed: return "malformed";
    case ErrorKind::Invalid: return "invalid";
    case ErrorKind::Unlinkable: return "unlinkable";
    case ErrorKind::Io: return "io";
    case ErrorKind::Unsupported: return "unsupported";
  }
  return "?";
}

}  // namespace pendulum
