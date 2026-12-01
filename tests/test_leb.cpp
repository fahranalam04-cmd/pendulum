#include <vector>

#include "base/reader.h"
#include "base/utf8.h"
#include "test.h"

using namespace pendulum;

namespace {

template <class Fn>
bool malformed(std::vector<u8> bytes, Fn fn) {
  Reader r{Bytes(bytes)};
  try {
    fn(r);
  } catch (const ModuleError& e) {
    return e.error.kind == ErrorKind::Malformed;
  }
  return false;
}

u32 u32_of(std::vector<u8> b) { Reader r{Bytes(b)}; return r.leb_u32(); }
i32 s32_of(std::vector<u8> b) { Reader r{Bytes(b)}; return r.leb_s32(); }
u64 u64_of(std::vector<u8> b) { Reader r{Bytes(b)}; return r.leb_u64(); }
i64 s64_of(std::vector<u8> b) { Reader r{Bytes(b)}; return r.leb_s64(); }
i64 s33_of(std::vector<u8> b) { Reader r{Bytes(b)}; return r.leb_s33(); }

}  // namespace

TEST(leb_unsigned_values) {
  CHECK_EQ(u32_of({0x00}), 0u);
  CHECK_EQ(u32_of({0x7F}), 127u);
  CHECK_EQ(u32_of({0x80, 0x01}), 128u);
  CHECK_EQ(u32_of({0xE5, 0x8E, 0x26}), 624485u);
  CHECK_EQ(u32_of({0xFF, 0xFF, 0xFF, 0xFF, 0x0F}), 0xFFFFFFFFu);
  // Non-minimal encodings are allowed as long as they fit in ceil(32/7) bytes.
  CHECK_EQ(u32_of({0x80, 0x80, 0x80, 0x80, 0x00}), 0u);
  CHECK_EQ(u64_of({0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01}), ~0ull);
}

TEST(leb_unsigned_rejects_overlong_and_overflow) {
  auto u32 = [](Reader& r) { r.leb_u32(); };
  auto u64 = [](Reader& r) { r.leb_u64(); };
  CHECK(malformed({0x80, 0x80, 0x80, 0x80, 0x80, 0x00}, u32));  // six bytes
  CHECK(malformed({0xFF, 0xFF, 0xFF, 0xFF, 0x1F}, u32));        // bit 32 set
  CHECK(malformed({0xFF, 0xFF, 0xFF, 0xFF, 0x7F}, u32));
  CHECK(malformed({0x80}, u32));                                // truncated
  CHECK(malformed({}, u32));
  CHECK(malformed({0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x02}, u64));  // bit 64 set
  CHECK(malformed({0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x00}, u64));
}

TEST(leb_signed_values) {
  CHECK_EQ(s32_of({0x00}), 0);
  CHECK_EQ(s32_of({0x7F}), -1);
  CHECK_EQ(s32_of({0x40}), -64);
  CHECK_EQ(s32_of({0x3F}), 63);
  CHECK_EQ(s32_of({0xC0, 0xBB, 0x78}), -123456);
  CHECK_EQ(s32_of({0x80, 0x80, 0x80, 0x80, 0x78}), INT32_MIN);
  CHECK_EQ(s32_of({0xFF, 0xFF, 0xFF, 0xFF, 0x07}), INT32_MAX);
  CHECK_EQ(s32_of({0xFF, 0xFF, 0xFF, 0xFF, 0x7F}), -1);  // sign-extended padding is fine
  CHECK_EQ(s64_of({0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x7F}), INT64_MIN);
  CHECK_EQ(s64_of({0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00}), INT64_MAX);
  CHECK_EQ(s33_of({0xFF, 0xFF, 0xFF, 0xFF, 0x0F}), 0xFFFFFFFFll);  // a block type index of 2^32-1
  CHECK_EQ(s33_of({0x40}), -64ll);
}

TEST(leb_signed_rejects_bad_padding) {
  auto s32 = [](Reader& r) { r.leb_s32(); };
  auto s64 = [](Reader& r) { r.leb_s64(); };
  auto s33 = [](Reader& r) { r.leb_s33(); };
  // In the fifth byte of an s32 only bits 0..3 carry value; bits 3..6 must agree.
  CHECK(malformed({0xFF, 0xFF, 0xFF, 0xFF, 0x0F}, s32));  // positive, but sign bit of the value set
  CHECK(malformed({0xFF, 0xFF, 0xFF, 0xFF, 0x4F}, s32));
  CHECK(malformed({0x80, 0x80, 0x80, 0x80, 0x70}, s32));  // negative padding, value sign bit clear
  CHECK(malformed({0x80, 0x80, 0x80, 0x80, 0x80, 0x00}, s32));
  CHECK(malformed({0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x7E}, s64));
  CHECK(malformed({0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01}, s64));
  CHECK(malformed({0xFF, 0xFF, 0xFF, 0xFF, 0x1F}, s33));
}

TEST(reader_bounds) {
  std::vector<u8> b = {1, 2, 3};
  Reader r{Bytes(b)};
  CHECK_EQ(r.bytes(2).size(), std::size_t{2});
  CHECK_EQ(r.offset(), std::size_t{2});
  bool threw = false;
  try {
    r.bytes(2);
  } catch (const ModuleError&) {
    threw = true;
  }
  CHECK(threw);
  CHECK(malformed({1, 2, 3}, [](Reader& x) { x.fixed_u32(); }));
}

TEST(utf8_validation) {
  auto ok = [](std::vector<u8> b) { return is_valid_utf8(Bytes(b)); };
  CHECK(ok({}));
  CHECK(ok({'a', 'b'}));
  CHECK(ok({0xC2, 0xA9}));              // U+00A9
  CHECK(ok({0xE2, 0x82, 0xAC}));        // U+20AC
  CHECK(ok({0xF0, 0x9F, 0x98, 0x80}));  // U+1F600
  CHECK(ok({0xF4, 0x8F, 0xBF, 0xBF}));  // U+10FFFF
  CHECK(!ok({0x80}));                   // stray continuation byte
  CHECK(!ok({0xC0, 0x80}));             // overlong NUL
  CHECK(!ok({0xC1, 0xBF}));             // overlong
  CHECK(!ok({0xE0, 0x80, 0x80}));       // overlong
  CHECK(!ok({0xED, 0xA0, 0x80}));       // surrogate U+D800
  CHECK(!ok({0xF0, 0x80, 0x80, 0x80})); // overlong
  CHECK(!ok({0xF4, 0x90, 0x80, 0x80})); // above U+10FFFF
  CHECK(!ok({0xF5, 0x80, 0x80, 0x80}));
  CHECK(!ok({0xE2, 0x82}));             // truncated
  CHECK(!ok({0xFF}));
}
