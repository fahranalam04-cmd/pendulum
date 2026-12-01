// A linear memory. The only way the engine reaches guest bytes.
#pragma once

#include "base/common.h"
#include "wasm/types.h"

namespace pendulum {

// A budget shared by every memory of a store (StoreLimits::max_total_memory_pages).
struct PageBudget {
  u64 used = 0;
  u64 limit = ~static_cast<u64>(0);
};

class Memory {
 public:
  // `page_cap` is the store's limit on pages per memory; `budget`, if given,
  // is the store-wide page budget this memory draws from. The constructor
  // allocates the minimum size; check ok() afterwards.
  Memory(MemType type, u64 page_cap, PageBudget* budget = nullptr);
  ~Memory();
  Memory(const Memory&) = delete;
  Memory& operator=(const Memory&) = delete;

  bool ok() const { return ok_; }
  const MemType& type() const { return type_; }
  bool is64() const { return type_.limits.is64; }
  u64 pages() const { return pages_; }
  u64 size() const { return size_; }  // bytes

  // True if data() keeps its value when the memory grows. That holds when
  // the host could reserve the memory's maximum size as address space; on
  // hosts that cannot (32-bit, Emscripten) the memory is a heap block that
  // may move on grow.
  bool stable_base() const { return reserved_ != 0; }
  const u8* data() const { return data_; }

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
  // kGrowFailed. Whether it succeeds depends only on the declared maximum,
  // the store's per-memory cap and the store's page budget, unless the host
  // itself cannot provide the memory.
  static constexpr u64 kGrowFailed = ~static_cast<u64>(0);
  u64 grow(u64 delta);

  // The largest size this memory may reach, in pages.
  u64 max_pages() const { return max_pages_; }

 private:
  MemType type_;
  PageBudget* budget_;
  u64 max_pages_ = 0;  // min(declared maximum, per-memory cap)
  u8* data_ = nullptr;
  u64 reserved_ = 0;   // bytes of reserved address space, or 0 for a heap block
  u64 pages_ = 0;
  u64 size_ = 0;
  bool ok_ = false;
};

}  // namespace pendulum
