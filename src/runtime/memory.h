// A linear memory. The only way the engine reaches guest bytes.
#pragma once

#include "base/common.h"
#include "wasm/types.h"

namespace pendulum {

class Memory {
 public:
  // `page_cap` is the store's limit on pages per memory. The constructor
  // allocates the minimum size; check ok() afterwards.
  Memory(MemType type, u64 page_cap);
  ~Memory();
  Memory(const Memory&) = delete;
  Memory& operator=(const Memory&) = delete;

  bool ok() const { return ok_; }
  const MemType& type() const { return type_; }
  bool is64() const { return type_.limits.is64; }
  u64 pages() const { return pages_; }
  u64 size() const { return size_; }  // bytes

  bool in_bounds(u64 addr, u64 len) const { return len <= size_ && addr <= size_ - len; }

  // Pointer for reading [addr, addr+len). The caller has checked in_bounds.
  const u8* read_ptr(u64 addr) const { return data_ + addr; }

  // Pointer for writing [addr, addr+len). The caller has checked in_bounds.
  // Every guest-visible write, from an instruction or from a host function,
  // gets its pointer here: this is the single place where dirty-page tracking
  // and watchpoints hook in (docs/DESIGN.md section 3.3).
  u8* write_ptr(u64 addr, u64 len) {
    (void)len;
    return data_ + addr;
  }

  // Grows by `delta` pages. Returns the previous size in pages, or
  // kGrowFailed. Whether it succeeds depends only on the declared maximum and
  // the store's page cap, unless the host itself runs out of memory.
  static constexpr u64 kGrowFailed = ~static_cast<u64>(0);
  u64 grow(u64 delta);

 private:
  MemType type_;
  u64 page_cap_;
  u8* data_ = nullptr;
  u64 pages_ = 0;
  u64 size_ = 0;
  bool ok_ = false;
};

}  // namespace pendulum
