// A linear memory. The only way the engine reaches guest bytes.
#pragma once

#include <vector>

#include "base/common.h"
#include "runtime/planted.h"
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
    if (dirty_) {
      // Mark the tracking pages of the first and last byte; a write that
      // spans more than two pages takes the slow path.
      const u64 first = addr >> kTrackShift;
      const u64 last = (addr + len - (len != 0)) >> kTrackShift;
      dirty_[first] = 1;
      dirty_[last] = 1;
      if (last - first > 1 || observed_ || (planted::dirty_page_not_tracked && last != first)) note_write(addr, len);
    }
    return data_ + addr;
  }

  // ---- write tracking (docs/DESIGN.md sections 3.3, 9.2 and 9.3) ----
  // Off unless a session switches it on; a memory nobody tracks pays one
  // well-predicted branch per write.

  // Tracking pages are 4 KiB: small enough that a checkpoint copies little,
  // large enough that the map is 1/4096 of the memory.
  static constexpr unsigned kTrackShift = 12;
  static constexpr u64 kTrackPage = u64{1} << kTrackShift;

  // Starts (with an empty map) or stops tracking which pages are written.
  void track_writes(bool on);
  bool tracking() const { return dirty_ != nullptr; }
  u64 tracked_pages() const { return (size_ + kTrackPage - 1) >> kTrackShift; }
  bool page_dirty(u64 page) const { return dirty_[page] != 0; }
  void clear_dirty();

  // While a list is set, every range handed out by write_ptr is appended to
  // it. This is how a host function's writes are found for the input log.
  struct Range {
    u64 addr = 0;
    u64 len = 0;
  };
  void capture_writes(std::vector<Range>* into) {
    capture_ = into;
    update_observed();
  }

  // A watched range: writes overlapping it are counted. Used for watchpoints
  // and "last write to this address". Requires tracking to be on.
  void watch(u64 addr, u64 len) {
    watch_addr_ = addr;
    watch_len_ = len;
    update_observed();
  }
  void unwatch() { watch(0, 0); }
  u64 watch_hits() const { return watch_hits_; }

  // Sets the size back to `pages`, which must not exceed the current size:
  // the inverse of grow(), for restoring a checkpoint. The part given up is
  // zeroed, so that growing again finds zeroes.
  void restore_pages(u64 pages);
  // For putting a checkpointed page back. Not a guest-visible write: it
  // marks nothing and is seen by no watch.
  u8* restore_ptr(u64 addr) { return data_ + addr; }

  // Grows by `delta` pages. Returns the previous size in pages, or
  // kGrowFailed. Whether it succeeds depends only on the declared maximum,
  // the store's per-memory cap and the store's page budget, unless the host
  // itself cannot provide the memory.
  static constexpr u64 kGrowFailed = ~static_cast<u64>(0);
  u64 grow(u64 delta);

  // The largest size this memory may reach, in pages.
  u64 max_pages() const { return max_pages_; }

 private:
  void note_write(u64 addr, u64 len);
  void update_observed() { observed_ = capture_ != nullptr || watch_len_ != 0; }

  u8* dirty_ = nullptr;  // into dirty_map_, or null when tracking is off
  bool observed_ = false;  // a capture list or a watched range is set
  std::vector<u8> dirty_map_;
  std::vector<Range>* capture_ = nullptr;
  u64 watch_addr_ = 0;
  u64 watch_len_ = 0;
  u64 watch_hits_ = 0;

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
