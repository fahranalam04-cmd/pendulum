// The program the debugger tests run. No C library and one WASI import, so
// that the binary is a few hundred bytes and its instruction numbers are
// stable. demo.wasm is committed; rebuild it (and then the expected
// transcripts) with:
//
//   clang --target=wasm32-wasip1 -O1 -nostdlib -Wl,--export=_start -o demo.wasm demo.c
//
// (wasi-sdk 34 was used; the name section it writes is where the debugger
// gets "fill", "sum" and "square" from.)
typedef unsigned int u32;

__attribute__((import_module("wasi_snapshot_preview1"), import_name("fd_write")))
int fd_write(int fd, const void* iovs, int iovs_len, u32* nwritten);

u32 table[16];
char line[16];

__attribute__((noinline)) u32 square(u32 x) { return x * x; }

__attribute__((noinline)) void fill(u32 n) {
  for (u32 i = 0; i < n; i++) table[i] = square(i) + 1;
}

__attribute__((noinline)) u32 sum(u32 n) {
  u32 s = 0;
  for (u32 i = 0; i < n; i++) s += table[i];
  return s;
}

__attribute__((noinline)) void print(u32 v) {
  int at = sizeof line;
  line[--at] = '\n';
  do {
    line[--at] = (char)('0' + v % 10);
    v /= 10;
  } while (v);
  struct {
    const char* buf;
    u32 len;
  } iov = {line + at, (u32)(sizeof line - at)};
  u32 written;
  fd_write(1, &iov, 1, &written);
}

void _start(void) {
  fill(16);
  table[3] = 99;
  print(sum(16));
}
