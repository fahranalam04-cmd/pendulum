// Bounds-checked cursor over a byte range, with LEB128 decoding.
#pragma once

#include "base/common.h"

namespace pendulum {

class Reader {
 public:
  // `base` is the absolute offset of bytes[0] in the module, for messages.
  explicit Reader(Bytes bytes, std::size_t base = 0)
      : begin_(bytes.data()), p_(bytes.data()), end_(bytes.data() + bytes.size()), base_(base) {}

  std::size_t offset() const { return base_ + static_cast<std::size_t>(p_ - begin_); }
  std::size_t remaining() const { return static_cast<std::size_t>(end_ - p_); }
  bool at_end() const { return p_ == end_; }

  [[noreturn]] void fail(const char* message) const {
    throw ModuleError(ErrorKind::Malformed, message, offset());
  }

  u8 byte() {
    if (p_ == end_) fail("unexpected end");
    return *p_++;
  }
  u8 peek() const {
    if (p_ == end_) fail("unexpected end");
    return *p_;
  }
  Bytes bytes(std::size_t n) {
    if (n > remaining()) fail("unexpected end");
    Bytes r(p_, n);
    p_ += n;
    return r;
  }
  // A reader over the next n bytes; this reader skips them.
  Reader sub(std::size_t n) {
    const std::size_t at = offset();
    return Reader(bytes(n), at);
  }

  u32 fixed_u32() {
    u32 v;
    std::memcpy(&v, bytes(4).data(), 4);
    return v;
  }
  u64 fixed_u64() {
    u64 v;
    std::memcpy(&v, bytes(8).data(), 8);
    return v;
  }

  u32 leb_u32() { return static_cast<u32>(uleb<32>()); }
  u64 leb_u64() { return uleb<64>(); }
  i32 leb_s32() { return static_cast<i32>(sleb<32>()); }
  i64 leb_s33() { return sleb<33>(); }
  i64 leb_s64() { return sleb<64>(); }

 private:
  // Unsigned LEB128 of an N-bit integer: at most ceil(N/7) bytes, and the
  // bits of the last byte that do not fit in N bits must be zero.
  template <unsigned N>
  u64 uleb() {
    u64 result = 0;
    unsigned shift = 0;
    for (;;) {
      const u8 b = byte();
      if (shift + 7 > N) {  // the last byte this integer may have
        const unsigned avail = N - shift;
        if (b & 0x80) fail("integer representation too long");
        if (b >> avail) fail("integer too large");
      }
      result |= static_cast<u64>(b & 0x7F) << shift;
      if (!(b & 0x80)) return result;
      shift += 7;
    }
  }

  // Signed LEB128 of an N-bit integer: in the last possible byte, the bits
  // above the value's sign bit must all equal the sign bit.
  template <unsigned N>
  i64 sleb() {
    u64 result = 0;
    unsigned shift = 0;
    for (;;) {
      const u8 b = byte();
      if (shift + 7 > N) {
        const unsigned avail = N - shift;  // 1..6 meaningful bits
        if (b & 0x80) fail("integer representation too long");
        const unsigned top = static_cast<unsigned>(b & 0x7F) >> (avail - 1);
        const unsigned ones = 0x7Fu >> (avail - 1);
        if (top != 0 && top != ones) fail("integer too large");
      }
      result |= static_cast<u64>(b & 0x7F) << shift;
      shift += 7;
      if (!(b & 0x80)) {
        if (shift < 64 && (b & 0x40)) result |= ~static_cast<u64>(0) << shift;
        return static_cast<i64>(result);
      }
    }
  }

  const u8* begin_;
  const u8* p_;
  const u8* end_;
  std::size_t base_;
};

}  // namespace pendulum
