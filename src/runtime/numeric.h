// Scalar numeric semantics, as small pure functions.
//
// Floats: every operator the specification calls arithmetic returns the
// canonical NaN (positive, quiet, zero payload) whenever its result is a NaN.
// That is always within the set the specification allows, and it makes
// results independent of the host CPU. Sign-bit operators (abs, neg,
// copysign) work on bit patterns and never canonicalise.
#pragma once

#include <bit>
#include <cmath>
#include <limits>

#include "base/common.h"
#include "runtime/value.h"

namespace pendulum::num {

inline constexpr u32 kF32CanonicalNan = 0x7FC0'0000u;
inline constexpr u64 kF64CanonicalNan = 0x7FF8'0000'0000'0000ull;

inline f32 canon(f32 x) { return x != x ? std::bit_cast<f32>(kF32CanonicalNan) : x; }
inline f64 canon(f64 x) { return x != x ? std::bit_cast<f64>(kF64CanonicalNan) : x; }

// ---- float arithmetic ----

template <class F> F fadd(F a, F b) { return canon(a + b); }
template <class F> F fsub(F a, F b) { return canon(a - b); }
template <class F> F fmul(F a, F b) { return canon(a * b); }
template <class F> F fdiv(F a, F b) { return canon(a / b); }
template <class F> F fsqrt(F a) { return canon(std::sqrt(a)); }
template <class F> F fceil(F a) { return canon(std::ceil(a)); }
template <class F> F ffloor(F a) { return canon(std::floor(a)); }
template <class F> F ftrunc(F a) { return canon(std::trunc(a)); }

// Round to nearest integer, ties to even. Written out so that it does not
// depend on the host's current rounding mode.
template <class F>
F fnearest(F x) {
  // At or above 2^(mantissa bits) every value is already an integer.
  const F big = static_cast<F>(static_cast<u64>(1) << (std::numeric_limits<F>::digits - 1));
  if (x != x) return canon(x);
  if (!(std::fabs(x) < big)) return x;  // also infinities
  F r = std::floor(x);
  const F diff = x - r;  // exact for |x| < big
  if (diff > F(0.5)) {
    r += F(1);
  } else if (diff == F(0.5)) {
    if (std::fmod(r, F(2)) != F(0)) r += F(1);  // odd floor: round up to even
  }
  return std::copysign(r, x);  // keeps -0 for inputs in [-0.5, -0]
}

template <class F> using BitsOf = std::conditional_t<sizeof(F) == 4, u32, u64>;

template <class F>
F fmin(F a, F b) {
  using U = BitsOf<F>;
  if (a != a || b != b) return canon(std::numeric_limits<F>::quiet_NaN());
  // Equal operands differ at most in the sign of zero: -0 is the minimum.
  if (a == b) return std::bit_cast<F>(static_cast<U>(std::bit_cast<U>(a) | std::bit_cast<U>(b)));
  return a < b ? a : b;
}

template <class F>
F fmax(F a, F b) {
  using U = BitsOf<F>;
  if (a != a || b != b) return canon(std::numeric_limits<F>::quiet_NaN());
  if (a == b) return std::bit_cast<F>(static_cast<U>(std::bit_cast<U>(a) & std::bit_cast<U>(b)));
  return a > b ? a : b;
}

// SIMD pseudo-minimum and pseudo-maximum: defined as plain C comparisons, so
// NaNs and zero signs follow from the comparison, with no canonicalisation.
template <class F> F fpmin(F a, F b) { return b < a ? b : a; }
template <class F> F fpmax(F a, F b) { return a < b ? b : a; }

inline f64 promote(f32 a) { return canon(static_cast<f64>(a)); }
inline f32 demote(f64 a) { return canon(static_cast<f32>(a)); }

// ---- float -> integer ----
//
// A cast from a float that is out of range for the integer type is undefined
// in C++, so every conversion checks the range first. The bounds are written
// as exact powers of two, which are exactly representable in both float
// types; whether the lower bound is inclusive depends on whether -2^(N-1)-1
// is representable in the source type (it is only for f64 -> 32-bit).

template <class I, class F>
bool in_trunc_range(F x) {
  if constexpr (std::numeric_limits<I>::is_signed) {
    const F lim = sizeof(I) == 4 ? F(2147483648.0) : F(9223372036854775808.0);
    if constexpr (sizeof(F) == 8 && sizeof(I) == 4) {
      return x > F(-2147483649.0) && x < lim;
    } else {
      return x >= -lim && x < lim;
    }
  } else {
    const F lim = sizeof(I) == 4 ? F(4294967296.0) : F(18446744073709551616.0);
    return x > F(-1) && x < lim;
  }
}

// Trapping truncation. Returns Trap::None on success.
template <class I, class F>
Trap trunc(F x, I& out) {
  if (x != x) return Trap::InvalidConversionToInteger;
  if (!in_trunc_range<I, F>(x)) return Trap::IntegerOverflow;
  out = static_cast<I>(x);
  return Trap::None;
}

// Saturating truncation: NaN gives 0, out-of-range values clamp.
template <class I, class F>
I trunc_sat(F x) {
  if (x != x) return 0;
  if (in_trunc_range<I, F>(x)) return static_cast<I>(x);
  return x < F(0) ? std::numeric_limits<I>::min() : std::numeric_limits<I>::max();
}

// ---- integers ----

// S is given explicitly; the operands are its unsigned counterpart, written
// so that they are not deduced (a `ull` literal is not `u64` on LP64 hosts).
template <class S>
Trap div_s(std::make_unsigned_t<S> a, std::make_unsigned_t<S> b, std::make_unsigned_t<S>& out) {
  using U = std::make_unsigned_t<S>;
  if (b == 0) return Trap::IntegerDivideByZero;
  const S sa = static_cast<S>(a), sb = static_cast<S>(b);
  if (sa == std::numeric_limits<S>::min() && sb == -1) return Trap::IntegerOverflow;
  out = static_cast<U>(sa / sb);
  return Trap::None;
}

template <class U>
Trap div_u(U a, U b, U& out) {
  if (b == 0) return Trap::IntegerDivideByZero;
  out = a / b;
  return Trap::None;
}

template <class S>
Trap rem_s(std::make_unsigned_t<S> a, std::make_unsigned_t<S> b, std::make_unsigned_t<S>& out) {
  using U = std::make_unsigned_t<S>;
  if (b == 0) return Trap::IntegerDivideByZero;
  const S sa = static_cast<S>(a), sb = static_cast<S>(b);
  // MIN % -1 overflows in C++ although the mathematical result is 0.
  out = sb == -1 ? U(0) : static_cast<U>(sa % sb);
  return Trap::None;
}

template <class U>
Trap rem_u(U a, U b, U& out) {
  if (b == 0) return Trap::IntegerDivideByZero;
  out = a % b;
  return Trap::None;
}

template <class U> U shl(U a, U b) { return static_cast<U>(a << (b & (sizeof(U) * 8 - 1))); }
template <class U> U shr_u(U a, U b) { return static_cast<U>(a >> (b & (sizeof(U) * 8 - 1))); }
template <class U> U shr_s(U a, U b) {
  using S = std::make_signed_t<U>;
  return static_cast<U>(static_cast<S>(a) >> (b & (sizeof(U) * 8 - 1)));  // arithmetic since C++20
}

}  // namespace pendulum::num
