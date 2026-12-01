#include "runtime/memory.h"

#include <algorithm>
#include <cstdlib>

#include "base/vmem.h"

namespace pendulum {

Memory::Memory(MemType type, u64 page_cap, PageBudget* budget) : type_(type), budget_(budget) {
  max_pages_ = page_cap;
  if (type_.limits.has_max) max_pages_ = std::min(max_pages_, type_.limits.max);

  // Preferred: reserve the maximum size as address space so the base never
  // moves and growth commits pages lazily. An empty reservation is not
  // possible, so reserve at least one page.
  const u64 want = std::max<u64>(max_pages_, 1) * kPageSize;
  if (max_pages_ <= (~static_cast<u64>(0) / kPageSize) - 1) {
    if (u8* base = vmem::reserve(want)) {
      data_ = base;
      reserved_ = want;
    }
  }
  if (!reserved_) {
    // Fallback: a heap block. Never null, so that zero-length accesses to an
    // empty memory still have a valid pointer to hand to memcpy.
    data_ = static_cast<u8*>(std::malloc(1));
    if (!data_) return;
  }
  ok_ = grow(type.limits.min) != kGrowFailed;
}

Memory::~Memory() {
  if (budget_) budget_->used -= pages_;
  if (reserved_) {
    vmem::release(data_, reserved_);
  } else {
    std::free(data_);
  }
}

u64 Memory::grow(u64 delta) {
  const u64 old_pages = pages_;
  if (delta > max_pages_ || old_pages > max_pages_ - delta) return kGrowFailed;
  if (delta == 0) return old_pages;
  if (budget_ && (delta > budget_->limit || budget_->used > budget_->limit - delta)) return kGrowFailed;
  const u64 new_pages = old_pages + delta;
  const u64 new_size = new_pages * kPageSize;
  if (reserved_) {
    if (!vmem::commit(data_, size_, new_size)) return kGrowFailed;
  } else {
    if (new_size > static_cast<u64>(SIZE_MAX)) return kGrowFailed;
    u8* p = static_cast<u8*>(std::realloc(data_, static_cast<std::size_t>(new_size)));
    if (!p) return kGrowFailed;
    std::memset(p + size_, 0, static_cast<std::size_t>(new_size - size_));
    data_ = p;
  }
  if (budget_) budget_->used += delta;
  pages_ = new_pages;
  size_ = new_size;
  return old_pages;
}

}  // namespace pendulum
