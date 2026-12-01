// Fixed-width SIMD semantics on V128, written lane by lane.
//
// Nothing here uses host vector instructions: the reference engine wants the
// definition, not the speed. Lanes are little-endian, lane 0 first.
#pragma once

#include <algorithm>
#include <bit>
#include <limits>
#include <type_traits>

#include "runtime/numeric.h"
#include "wasm/types.h"

namespace pendulum::simd {

template <class T>
T lane(const V128& v, unsigned i) {
  T x;
  std::memcpy(&x, v.bytes + i * sizeof(T), sizeof(T));
  return x;
}

template <class T>
void set_lane(V128& v, unsigned i, T x) {
  std::memcpy(v.bytes + i * sizeof(T), &x, sizeof(T));
}

template <class T> inline constexpr unsigned kLanes = 16 / sizeof(T);

template <class T>
V128 splat(T x) {
  V128 r;
  for (unsigned i = 0; i < kLanes<T>; ++i) set_lane<T>(r, i, x);
  return r;
}

// r[i] = f(a[i])
template <class T, class F>
V128 map(const V128& a, F f) {
  V128 r;
  for (unsigned i = 0; i < kLanes<T>; ++i) set_lane<T>(r, i, static_cast<T>(f(lane<T>(a, i))));
  return r;
}

// r[i] = f(a[i], b[i])
template <class T, class F>
V128 zip(const V128& a, const V128& b, F f) {
  V128 r;
  for (unsigned i = 0; i < kLanes<T>; ++i)
    set_lane<T>(r, i, static_cast<T>(f(lane<T>(a, i), lane<T>(b, i))));
  return r;
}

// r[i] = all ones if f(a[i], b[i]) else zero. T is the lane type compared;
// the mask lane has the same width.
template <class T, class F>
V128 compare(const V128& a, const V128& b, F f) {
  V128 r;
  for (unsigned i = 0; i < kLanes<T>; ++i) {
    const bool t = f(lane<T>(a, i), lane<T>(b, i));
    std::memset(r.bytes + i * sizeof(T), t ? 0xFF : 0x00, sizeof(T));
  }
  return r;
}

template <class T>
bool all_true(const V128& a) {
  for (unsigned i = 0; i < kLanes<T>; ++i)
    if (lane<T>(a, i) == 0) return false;
  return true;
}

inline bool any_true(const V128& a) {
  for (u8 b : a.bytes)
    if (b) return true;
  return false;
}

// The top bit of each lane, lane 0 in bit 0.
template <class T>
u32 bitmask(const V128& a) {
  using S = std::make_signed_t<T>;
  u32 m = 0;
  for (unsigned i = 0; i < kLanes<T>; ++i)
    if (static_cast<S>(lane<T>(a, i)) < 0) m |= 1u << i;
  return m;
}

// Clamp a wide integer to the range of the narrow integer type N.
template <class N, class W>
N saturate(W x) {
  const W lo = static_cast<W>(std::numeric_limits<N>::min());
  const W hi = static_cast<W>(std::numeric_limits<N>::max());
  return static_cast<N>(std::clamp(x, lo, hi));
}

// Narrowing: each signed lane of type From saturates to To; a's lanes fill
// the low half of the result, b's the high half.
template <class From, class To>
V128 narrow(const V128& a, const V128& b) {
  V128 r;
  const unsigned n = kLanes<From>;
  for (unsigned i = 0; i < n; ++i) {
    set_lane<To>(r, i, saturate<To, From>(lane<From>(a, i)));
    set_lane<To>(r, n + i, saturate<To, From>(lane<From>(b, i)));
  }
  return r;
}

// Widening: lanes [first, first + n) of type From become the n lanes of To.
template <class From, class To>
V128 extend(const V128& a, bool high) {
  V128 r;
  const unsigned n = kLanes<To>;
  for (unsigned i = 0; i < n; ++i) set_lane<To>(r, i, static_cast<To>(lane<From>(a, (high ? n : 0) + i)));
  return r;
}

template <class From, class To>
V128 extmul(const V128& a, const V128& b, bool high) {
  V128 r;
  const unsigned n = kLanes<To>;
  for (unsigned i = 0; i < n; ++i) {
    // Widen through i64 first, then multiply as u64: a product of two u16
    // would otherwise be computed in (overflowing) int.
    const u64 x = static_cast<u64>(static_cast<i64>(static_cast<To>(lane<From>(a, (high ? n : 0) + i))));
    const u64 y = static_cast<u64>(static_cast<i64>(static_cast<To>(lane<From>(b, (high ? n : 0) + i))));
    set_lane<To>(r, i, static_cast<To>(x * y));
  }
  return r;
}

template <class From, class To>
V128 extadd_pairwise(const V128& a) {
  V128 r;
  for (unsigned i = 0; i < kLanes<To>; ++i) {
    const To x = static_cast<To>(lane<From>(a, 2 * i));
    const To y = static_cast<To>(lane<From>(a, 2 * i + 1));
    set_lane<To>(r, i, static_cast<To>(x + y));
  }
  return r;
}

// Lane-wise shifts: the count is taken modulo the lane width.
template <class T>
V128 shl(const V128& a, u32 count) {
  const unsigned c = count & (sizeof(T) * 8 - 1);
  return map<T>(a, [c](T x) { return static_cast<T>(static_cast<std::make_unsigned_t<T>>(x) << c); });
}
template <class T>
V128 shr(const V128& a, u32 count) {  // arithmetic for signed T, logical for unsigned
  const unsigned c = count & (sizeof(T) * 8 - 1);
  return map<T>(a, [c](T x) { return static_cast<T>(x >> c); });
}

template <class T>
T add_sat(T a, T b) {
  using W = std::conditional_t<std::is_signed_v<T>, i32, u32>;
  return saturate<T, W>(static_cast<W>(a) + static_cast<W>(b));
}
template <class T>
T sub_sat(T a, T b) {
  // Computed in i32 so that the unsigned case can go below zero and clamp.
  return saturate<T, i32>(static_cast<i32>(a) - static_cast<i32>(b));
}
template <class T>
T avgr(T a, T b) {
  return static_cast<T>((static_cast<u32>(a) + static_cast<u32>(b) + 1) >> 1);
}
template <class T>
T abs(T x) {  // wraps for the minimum value, as specified
  using U = std::make_unsigned_t<T>;
  return x < 0 ? static_cast<T>(U(0) - static_cast<U>(x)) : x;
}

inline i16 q15mulr_sat(i16 a, i16 b) {
  return saturate<i16, i32>((static_cast<i32>(a) * static_cast<i32>(b) + 0x4000) >> 15);
}

inline V128 swizzle(const V128& a, const V128& s) {
  V128 r;
  for (unsigned i = 0; i < 16; ++i) r.bytes[i] = s.bytes[i] < 16 ? a.bytes[s.bytes[i]] : 0;
  return r;
}

inline V128 shuffle(const V128& a, const V128& b, const V128& lanes) {
  V128 r;
  for (unsigned i = 0; i < 16; ++i) {
    const u8 k = lanes.bytes[i];
    r.bytes[i] = k < 16 ? a.bytes[k] : b.bytes[k - 16];
  }
  return r;
}

inline V128 dot_i16x8(const V128& a, const V128& b) {
  V128 r;
  for (unsigned i = 0; i < 4; ++i) {
    const i32 lo = static_cast<i32>(lane<i16>(a, 2 * i)) * lane<i16>(b, 2 * i);
    const i32 hi = static_cast<i32>(lane<i16>(a, 2 * i + 1)) * lane<i16>(b, 2 * i + 1);
    set_lane<u32>(r, i, static_cast<u32>(lo) + static_cast<u32>(hi));  // wraps for -32768^2 * 2
  }
  return r;
}

inline V128 bitselect(const V128& v1, const V128& v2, const V128& mask) {
  V128 r;
  for (unsigned i = 0; i < 16; ++i)
    r.bytes[i] = static_cast<u8>((v1.bytes[i] & mask.bytes[i]) | (v2.bytes[i] & ~mask.bytes[i]));
  return r;
}

}  // namespace pendulum::simd
