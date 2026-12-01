// Address-space reservation with on-demand commit, for linear memories.
//
// A linear memory wants two things from the host: a base pointer that never
// moves when the memory grows, and growth that costs nothing until the pages
// are touched. Both come from reserving the maximum size as inaccessible
// address space and committing ranges as the guest grows.
#pragma once

#include "base/common.h"

namespace pendulum::vmem {

// True if this platform can reserve address space without committing it.
bool supported();

// Reserves `bytes` of inaccessible address space. Returns nullptr on failure
// (or when !supported()).
u8* reserve(u64 bytes);

// Makes [base + from, base + to) readable and writable. Newly committed bytes
// read as zero. Returns false if the host cannot provide the memory.
bool commit(u8* base, u64 from, u64 to);

// Releases a reservation made by reserve().
void release(u8* base, u64 bytes);

}  // namespace pendulum::vmem
