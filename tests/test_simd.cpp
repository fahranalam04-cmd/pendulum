#include "runtime/simd.h"
#include "test.h"

using namespace pendulum;

namespace {
V128 from_u16(std::initializer_list<u16> lanes) {
  V128 v;
  unsigned i = 0;
  for (u16 x : lanes) simd::set_lane<u16>(v, i++, x);
  return v;
}
}  // namespace

TEST(simd_saturation_and_narrowing) {
  CHECK_EQ((simd::saturate<i8, i32>(200)), 127);
  CHECK_EQ((simd::saturate<i8, i32>(-200)), -128);
  CHECK_EQ((simd::saturate<u8, i32>(-1)), 0);
  CHECK_EQ((simd::saturate<u8, i32>(256)), 255);
  CHECK_EQ(simd::add_sat<i8>(100, 100), 127);
  CHECK_EQ(simd::add_sat<u8>(200, 100), 255);
  CHECK_EQ(simd::sub_sat<u8>(1, 2), 0);
  CHECK_EQ(simd::sub_sat<i16>(-32768, 1), -32768);
  CHECK_EQ(simd::add_sat<u16>(65535, 1), 65535);
  // Narrowing treats its input lanes as signed even for the unsigned result.
  const V128 a = from_u16({0x0100, 0xFFFF, 0x007F, 0x8000, 0, 0, 0, 0});
  const V128 s = simd::narrow<i16, i8>(a, a);
  CHECK_EQ(simd::lane<i8>(s, 0), 127);   // 256 saturates
  CHECK_EQ(simd::lane<i8>(s, 1), -1);    // -1 stays
  CHECK_EQ(simd::lane<i8>(s, 3), -128);  // -32768 saturates
  const V128 u = simd::narrow<i16, u8>(a, a);
  CHECK_EQ(simd::lane<u8>(u, 0), 255);
  CHECK_EQ(simd::lane<u8>(u, 1), 0);     // -1 clamps to 0
  CHECK_EQ(simd::lane<u8>(u, 2), 127);
  CHECK_EQ(simd::lane<u8>(u, 8), 255);   // b's lanes fill the upper half
}

TEST(simd_multiplication_does_not_overflow_int) {
  // 0xFFFF * 0xFFFF does not fit in int; the widening multiply must not be
  // computed in a promoted signed type.
  const V128 a = from_u16({0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF});
  const V128 lo = simd::extmul<u16, u32>(a, a, false);
  CHECK_EQ(simd::lane<u32>(lo, 0), 0xFFFE0001u);
  const V128 hi = simd::extmul<i16, i32>(a, a, true);
  CHECK_EQ(simd::lane<i32>(hi, 3), 1);  // -1 * -1
  CHECK_EQ(simd::q15mulr_sat(static_cast<i16>(-32768), static_cast<i16>(-32768)), 32767);
  CHECK_EQ(simd::q15mulr_sat(static_cast<i16>(16384), static_cast<i16>(16384)), 8192);
  // dot: (-32768 * -32768) * 2 wraps to INT32_MIN.
  const V128 m = from_u16({0x8000, 0x8000, 1, 2, 0, 0, 0, 0});
  const V128 d = simd::dot_i16x8(m, m);
  CHECK_EQ(simd::lane<u32>(d, 0), 0x80000000u);
  CHECK_EQ(simd::lane<u32>(d, 1), 5u);
}

TEST(simd_lane_helpers) {
  CHECK_EQ(simd::avgr<u8>(255, 255), 255);
  CHECK_EQ(simd::avgr<u8>(1, 2), 2);
  CHECK_EQ(simd::avgr<u16>(65535, 65534), 65535);
  CHECK_EQ(simd::abs<i8>(-128), -128);  // wraps, as specified
  CHECK_EQ(simd::abs<i32>(-5), 5);
  V128 v = simd::splat<u8>(0x81);
  CHECK_EQ(simd::bitmask<u8>(v), 0xFFFFu);
  CHECK_EQ(simd::bitmask<u32>(v), 0xFu);
  CHECK(simd::all_true<u8>(v));
  v.bytes[5] = 0;
  CHECK(!simd::all_true<u8>(v));
  CHECK(simd::all_true<u64>(v));
  CHECK(simd::any_true(v));
  CHECK(!simd::any_true(V128{}));
  // Shift counts wrap at the lane width.
  CHECK_EQ(simd::lane<u8>(simd::shl<u8>(simd::splat<u8>(1), 9), 0), 2);
  CHECK_EQ(simd::lane<i8>(simd::shr<i8>(simd::splat<u8>(0x80), 7), 0), -1);
  CHECK_EQ(simd::lane<u8>(simd::shr<u8>(simd::splat<u8>(0x80), 7), 0), 1);
  // extend picks the low or high half.
  V128 seq;
  for (unsigned i = 0; i < 16; ++i) seq.bytes[i] = static_cast<u8>(0xF0 + i);
  CHECK_EQ(simd::lane<i16>(simd::extend<i8, i16>(seq, false), 0), -16);
  CHECK_EQ(simd::lane<u16>(simd::extend<u8, u16>(seq, true), 0), 0xF8);
  CHECK_EQ(simd::lane<i16>(simd::extadd_pairwise<i8, i16>(seq), 0), -31);
  // swizzle zeroes out-of-range selectors; shuffle indexes the concatenation.
  V128 sel;
  for (unsigned i = 0; i < 16; ++i) sel.bytes[i] = static_cast<u8>(i == 0 ? 16 : 15 - i);
  const V128 sw = simd::swizzle(seq, sel);
  CHECK_EQ(sw.bytes[0], 0);
  CHECK_EQ(sw.bytes[1], 0xFE);
  V128 idx;
  for (unsigned i = 0; i < 16; ++i) idx.bytes[i] = static_cast<u8>(i + 16);
  CHECK(simd::shuffle(V128{}, seq, idx) == seq);
}
