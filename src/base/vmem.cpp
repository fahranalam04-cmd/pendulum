#include "base/vmem.h"

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#if !defined(__EMSCRIPTEN__)
#define PENDULUM_HAVE_MMAP 1
#endif
#endif

namespace pendulum::vmem {

#if defined(_WIN32)

bool supported() { return sizeof(void*) == 8; }

u8* reserve(u64 bytes) {
  if (!supported() || bytes == 0) return nullptr;
  return static_cast<u8*>(VirtualAlloc(nullptr, static_cast<SIZE_T>(bytes), MEM_RESERVE, PAGE_NOACCESS));
}

bool commit(u8* base, u64 from, u64 to) {
  if (to <= from) return true;
  // Committed pages are zero-filled by the system on first touch.
  return VirtualAlloc(base + from, static_cast<SIZE_T>(to - from), MEM_COMMIT, PAGE_READWRITE) != nullptr;
}

void release(u8* base, u64) {
  if (base) VirtualFree(base, 0, MEM_RELEASE);
}

#elif defined(PENDULUM_HAVE_MMAP)

bool supported() { return sizeof(void*) == 8; }

u8* reserve(u64 bytes) {
  if (!supported() || bytes == 0) return nullptr;
  int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#if defined(MAP_NORESERVE)
  flags |= MAP_NORESERVE;
#endif
  void* p = mmap(nullptr, static_cast<size_t>(bytes), PROT_NONE, flags, -1, 0);
  return p == MAP_FAILED ? nullptr : static_cast<u8*>(p);
}

bool commit(u8* base, u64 from, u64 to) {
  if (to <= from) return true;
  // Anonymous pages are zero-filled on first touch.
  return mprotect(base + from, static_cast<size_t>(to - from), PROT_READ | PROT_WRITE) == 0;
}

void release(u8* base, u64 bytes) {
  if (base) munmap(base, static_cast<size_t>(bytes));
}

#else

bool supported() { return false; }
u8* reserve(u64) { return nullptr; }
bool commit(u8*, u64, u64) { return false; }
void release(u8*, u64) {}

#endif

}  // namespace pendulum::vmem
