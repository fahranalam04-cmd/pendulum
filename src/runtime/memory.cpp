#include "runtime/memory.h"

#include <algorithm>
#include <cstdlib>

namespace pendulum {

Memory::Memory(MemType type, u64 page_cap) : type_(type), page_cap_(page_cap) {
  // Never null, so that zero-length accesses to an empty memory still have a
  // valid pointer to hand to memcpy.
  data_ = static_cast<u8*>(std::malloc(1));
  ok_ = data_ != nullptr && grow(type.limits.min) != kGrowFailed;
}

Memory::~Memory() { std::free(data_); }

u64 Memory::grow(u64 delta) {
  const u64 old_pages = pages_;
  u64 limit = page_cap_;
  if (type_.limits.has_max) limit = std::min(limit, type_.limits.max);
  if (delta > limit || old_pages > limit - delta) return kGrowFailed;
  if (delta == 0) return old_pages;
  const u64 new_pages = old_pages + delta;
  const u64 new_size = new_pages * kPageSize;
  if (new_size > static_cast<u64>(SIZE_MAX)) return kGrowFailed;
  u8* p = static_cast<u8*>(std::realloc(data_, static_cast<std::size_t>(new_size)));
  if (!p) return kGrowFailed;
  std::memset(p + size_, 0, static_cast<std::size_t>(new_size - size_));
  data_ = p;
  pages_ = new_pages;
  size_ = new_size;
  return old_pages;
}

}  // namespace pendulum
