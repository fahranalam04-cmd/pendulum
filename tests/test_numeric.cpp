// Scalar numeric semantics: the places where C++ and WebAssembly disagree
// unless the code is careful.
#include <cfenv>
#include <cmath>
#include <limits>

#include "runtime/numeric.h"
#include "test.h"

using namespace pendulum;

namespace {
u32 bits(f32 x) { return std::bit_cast<u32>(x); }
u64 bits(f64 x) { return std::bit_cast<u64>(x); }
f32 f32_of(u32 b) { return std::bit_cast<f32>(b); }
f64 f64_of(u64 b) { return std::bit_cast<f64>(b); }
const f32 inf32 = std::numeric_limits<f32>::infinity();
const f64 inf64 = std::numeric_limits<f64>::infinity();

// xorshift64*: deterministic input sweep, no dependence on <random>'s
// implementation-defined distributions.
struct Rng {
  u64 s;
  u64 next() {
    s ^= s >> 12;
    s ^= s << 25;
    s ^= s >> 27;
    return s * 0x2545F4914F6CDD1Dull;
  }
};
}  // namespace

TEST(float_arithmetic_returns_canonical_nan) {
  // On x86 the hardware's default NaN is negative (0xFFC00000); the engine
  // must return the positive canonical NaN on every host.
  CHECK_EQ(bits(num::fadd(inf32, -inf32)), 0x7FC00000u);
  CHECK_EQ(bits(num::fsub(inf32, inf32)), 0x7FC00000u);
  CHECK_EQ(bits(num::fmul(0.0f, inf32)), 0x7FC00000u);
  CHECK_EQ(bits(num::fdiv(0.0f, 0.0f)), 0x7FC00000u);
  CHECK_EQ(bits(num::fsqrt(-1.0f)), 0x7FC00000u);
  CHECK_EQ(bits(num::fadd(inf64, -inf64)), 0x7FF8000000000000ull);
  CHECK_EQ(bits(num::fdiv(0.0, 0.0)), 0x7FF8000000000000ull);
  CHECK_EQ(bits(num::fsqrt(-4.0)), 0x7FF8000000000000ull);
  // A NaN operand with a payload and a sign also comes out canonical.
  const f32 payload = f32_of(0xFFC12345u);
  CHECK_EQ(bits(num::fadd(payload, 1.0f)), 0x7FC00000u);
  CHECK_EQ(bits(num::fceil(payload)), 0x7FC00000u);
  CHECK_EQ(bits(num::fnearest(payload)), 0x7FC00000u);
  CHECK_EQ(bits(num::fmin(payload, 1.0f)), 0x7FC00000u);
  CHECK_EQ(bits(num::fmax(1.0f, payload)), 0x7FC00000u);
  CHECK_EQ(bits(num::promote(f32_of(0xFF800001u))), 0x7FF8000000000000ull);  // signalling NaN in
  CHECK_EQ(bits(num::demote(f64_of(0xFFF0000000000001ull))), 0x7FC00000u);
}

TEST(float_min_max_zero_signs_and_infinities) {
  CHECK_EQ(bits(num::fmin(0.0f, -0.0f)), 0x80000000u);
  CHECK_EQ(bits(num::fmin(-0.0f, 0.0f)), 0x80000000u);
  CHECK_EQ(bits(num::fmax(0.0f, -0.0f)), 0x00000000u);
  CHECK_EQ(bits(num::fmax(-0.0f, 0.0f)), 0x00000000u);
  CHECK_EQ(bits(num::fmin(-0.0, 0.0)), 0x8000000000000000ull);
  CHECK_EQ(bits(num::fmax(-0.0, 0.0)), 0ull);
  CHECK_EQ(num::fmin(1.0f, 2.0f), 1.0f);
  CHECK_EQ(num::fmax(1.0f, 2.0f), 2.0f);
  CHECK_EQ(num::fmin(-inf32, 5.0f), -inf32);
  CHECK_EQ(num::fmax(inf64, 5.0), inf64);
  CHECK_EQ(num::fmin(3.0, 3.0), 3.0);
  // Pseudo-min/max are plain comparisons: a NaN in the second operand loses.
  CHECK_EQ(bits(num::fpmin(1.0f, f32_of(0x7FC00001u))), bits(1.0f));
  CHECK_EQ(bits(num::fpmin(f32_of(0x7FC00001u), 1.0f)), 0x7FC00001u);
  CHECK_EQ(bits(num::fpmax(0.0f, -0.0f)), 0x00000000u);
  CHECK_EQ(bits(num::fpmin(-0.0f, 0.0f)), 0x80000000u);
}

TEST(float_nearest_ties_to_even) {
  CHECK_EQ(num::fnearest(0.5), 0.0);
  CHECK_EQ(num::fnearest(1.5), 2.0);
  CHECK_EQ(num::fnearest(2.5), 2.0);
  CHECK_EQ(num::fnearest(3.5), 4.0);
  CHECK_EQ(num::fnearest(-1.5), -2.0);
  CHECK_EQ(num::fnearest(-2.5), -2.0);
  CHECK_EQ(num::fnearest(2.4999999999999996), 2.0);
  CHECK_EQ(num::fnearest(2.5000000000000004), 3.0);
  // Results that round to zero keep the sign of the input.
  CHECK_EQ(bits(num::fnearest(-0.5)), 0x8000000000000000ull);
  CHECK_EQ(bits(num::fnearest(-0.2)), 0x8000000000000000ull);
  CHECK_EQ(bits(num::fnearest(-0.0)), 0x8000000000000000ull);
  CHECK_EQ(bits(num::fnearest(0.2)), 0ull);
  CHECK_EQ(bits(num::fnearest(-0.5f)), 0x80000000u);
  // Values at or beyond 2^52 (2^23 for f32) are already integers.
  CHECK_EQ(num::fnearest(4503599627370497.0), 4503599627370497.0);
  CHECK_EQ(num::fnearest(8388609.0f), 8388609.0f);
  CHECK_EQ(num::fnearest(4503599627370495.5), 4503599627370496.0);
  CHECK_EQ(num::fnearest(inf64), inf64);
  CHECK_EQ(num::fnearest(-inf32), -inf32);
}

TEST(float_nearest_agrees_with_libm_on_a_sweep) {
  // Cross-check the hand-written rounding against the C library in the
  // default (to-nearest-even) rounding mode over random bit patterns.
  REQUIRE(std::fegetround() == FE_TONEAREST);
  Rng rng{0x9E3779B97F4A7C15ull};
  int mismatches = 0;
  for (int i = 0; i < 200000; ++i) {
    const f64 d = f64_of(rng.next());
    if (d == d && bits(num::fnearest(d)) != bits(std::nearbyint(d))) ++mismatches;
    const f32 f = f32_of(static_cast<u32>(rng.next()));
    if (f == f && bits(num::fnearest(f)) != bits(std::nearbyintf(f))) ++mismatches;
    // Random patterns are mostly huge or tiny; also sweep the interesting range.
    const f64 small = static_cast<f64>(static_cast<i64>(rng.next() % 2000001) - 1000000) / 8.0;
    if (bits(num::fnearest(small)) != bits(std::nearbyint(small))) ++mismatches;
    const f32 smallf = static_cast<f32>(small);
    if (bits(num::fnearest(smallf)) != bits(std::nearbyintf(smallf))) ++mismatches;
  }
  CHECK_EQ(mismatches, 0);
}

TEST(float_ceil_floor_trunc_keep_negative_zero) {
  CHECK_EQ(bits(num::fceil(-0.5)), 0x8000000000000000ull);
  CHECK_EQ(bits(num::ftrunc(-0.9f)), 0x80000000u);
  CHECK_EQ(bits(num::ffloor(-0.0)), 0x8000000000000000ull);
  CHECK_EQ(num::ffloor(-0.5), -1.0);
  CHECK_EQ(num::fceil(0.5f), 1.0f);
}

TEST(trunc_traps_exactly_at_the_range_boundaries) {
  i32 s32 = 0;
  u32 un32 = 0;
  i64 s64 = 0;
  u64 un64 = 0;
  // f32 -> i32: 2^31 is out, the largest float below it is in; -2^31 is in.
  CHECK(num::trunc<i32, f32>(2147483648.0f, s32) == Trap::IntegerOverflow);
  CHECK(num::trunc<i32, f32>(2147483520.0f, s32) == Trap::None);
  CHECK_EQ(s32, 2147483520);
  CHECK(num::trunc<i32, f32>(-2147483648.0f, s32) == Trap::None);
  CHECK_EQ(s32, INT32_MIN);
  CHECK(num::trunc<i32, f32>(-2147483904.0f, s32) == Trap::IntegerOverflow);
  // f64 -> i32: fractions just outside the integer range still truncate into it.
  CHECK(num::trunc<i32, f64>(2147483647.9, s32) == Trap::None);
  CHECK_EQ(s32, INT32_MAX);
  CHECK(num::trunc<i32, f64>(2147483648.0, s32) == Trap::IntegerOverflow);
  CHECK(num::trunc<i32, f64>(-2147483648.9, s32) == Trap::None);
  CHECK_EQ(s32, INT32_MIN);
  CHECK(num::trunc<i32, f64>(-2147483649.0, s32) == Trap::IntegerOverflow);
  // unsigned: anything above -1 truncates to 0.
  CHECK(num::trunc<u32, f64>(-0.9999, un32) == Trap::None);
  CHECK_EQ(un32, 0u);
  CHECK(num::trunc<u32, f64>(-1.0, un32) == Trap::IntegerOverflow);
  CHECK(num::trunc<u32, f64>(4294967295.9, un32) == Trap::None);
  CHECK_EQ(un32, 0xFFFFFFFFu);
  CHECK(num::trunc<u32, f64>(4294967296.0, un32) == Trap::IntegerOverflow);
  CHECK(num::trunc<u32, f32>(4294967040.0f, un32) == Trap::None);
  CHECK(num::trunc<u32, f32>(4294967296.0f, un32) == Trap::IntegerOverflow);
  // 64-bit.
  CHECK(num::trunc<i64, f64>(9223372036854775808.0, s64) == Trap::IntegerOverflow);
  CHECK(num::trunc<i64, f64>(9223372036854774784.0, s64) == Trap::None);
  CHECK(num::trunc<i64, f64>(-9223372036854775808.0, s64) == Trap::None);
  CHECK_EQ(s64, INT64_MIN);
  CHECK(num::trunc<i64, f64>(-9223372036854777856.0, s64) == Trap::IntegerOverflow);
  CHECK(num::trunc<i64, f32>(9223372036854775808.0f, s64) == Trap::IntegerOverflow);
  CHECK(num::trunc<u64, f64>(18446744073709551616.0, un64) == Trap::IntegerOverflow);
  CHECK(num::trunc<u64, f64>(18446744073709549568.0, un64) == Trap::None);
  CHECK_EQ(un64, 18446744073709549568ull);
  CHECK(num::trunc<u64, f32>(-1.0f, un64) == Trap::IntegerOverflow);
  // NaN and infinities.
  CHECK(num::trunc<i32, f32>(std::numeric_limits<f32>::quiet_NaN(), s32) == Trap::InvalidConversionToInteger);
  CHECK(num::trunc<u64, f64>(std::numeric_limits<f64>::quiet_NaN(), un64) == Trap::InvalidConversionToInteger);
  CHECK(num::trunc<i64, f64>(inf64, s64) == Trap::IntegerOverflow);
  CHECK(num::trunc<i32, f32>(-inf32, s32) == Trap::IntegerOverflow);
}

TEST(trunc_sat_clamps) {
  CHECK_EQ((num::trunc_sat<i32, f32>(std::numeric_limits<f32>::quiet_NaN())), 0);
  CHECK_EQ((num::trunc_sat<i32, f32>(inf32)), INT32_MAX);
  CHECK_EQ((num::trunc_sat<i32, f32>(-inf32)), INT32_MIN);
  CHECK_EQ((num::trunc_sat<i32, f64>(1e30)), INT32_MAX);
  CHECK_EQ((num::trunc_sat<u32, f64>(-5.0)), 0u);
  CHECK_EQ((num::trunc_sat<u32, f64>(1e30)), 0xFFFFFFFFu);
  CHECK_EQ((num::trunc_sat<i64, f32>(-1e30f)), INT64_MIN);
  CHECK_EQ((num::trunc_sat<u64, f64>(inf64)), ~0ull);
  CHECK_EQ((num::trunc_sat<i32, f64>(-3.99)), -3);
  CHECK_EQ((num::trunc_sat<u64, f64>(-0.5)), 0ull);
}

TEST(integer_division_edge_cases) {
  u32 r32 = 0;
  u64 r64 = 0;
  CHECK(num::div_s<i32>(7u, 0u, r32) == Trap::IntegerDivideByZero);
  CHECK(num::div_s<i32>(0x80000000u, 0xFFFFFFFFu, r32) == Trap::IntegerOverflow);
  CHECK(num::div_s<i32>(static_cast<u32>(-7), 2u, r32) == Trap::None);
  CHECK_EQ(static_cast<i32>(r32), -3);  // truncates toward zero
  CHECK(num::rem_s<i32>(0x80000000u, 0xFFFFFFFFu, r32) == Trap::None);
  CHECK_EQ(r32, 0u);  // defined as 0, although INT_MIN % -1 is undefined in C++
  CHECK(num::rem_s<i32>(static_cast<u32>(-7), 2u, r32) == Trap::None);
  CHECK_EQ(static_cast<i32>(r32), -1);  // sign of the dividend
  CHECK(num::rem_s<i32>(7u, 0u, r32) == Trap::IntegerDivideByZero);
  CHECK(num::div_s<i64>(0x8000000000000000ull, ~0ull, r64) == Trap::IntegerOverflow);
  CHECK(num::rem_s<i64>(0x8000000000000000ull, ~0ull, r64) == Trap::None);
  CHECK_EQ(r64, 0ull);
  CHECK(num::div_u<u32>(0xFFFFFFFFu, 2u, r32) == Trap::None);
  CHECK_EQ(r32, 0x7FFFFFFFu);
  CHECK(num::rem_u<u64>(10ull, 0ull, r64) == Trap::IntegerDivideByZero);
}

TEST(shift_counts_are_taken_modulo_the_width) {
  CHECK_EQ(num::shl<u32>(1u, 32u), 1u);
  CHECK_EQ(num::shl<u32>(1u, 33u), 2u);
  CHECK_EQ(num::shr_u<u32>(0x80000000u, 63u), 1u);
  CHECK_EQ(num::shr_s<u32>(0x80000000u, 31u), 0xFFFFFFFFu);
  CHECK_EQ(num::shr_s<u32>(0x80000000u, 32u), 0x80000000u);
  CHECK_EQ(num::shl<u64>(1ull, 64ull), 1ull);
  CHECK_EQ(num::shr_s<u64>(0x8000000000000000ull, 127ull), ~0ull);
}
