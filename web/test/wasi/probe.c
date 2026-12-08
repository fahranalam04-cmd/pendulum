// probe.wasm: asks the host every question whose answer could depend on the
// host rather than on the program's input (docs/DESIGN.md, section 10.1),
// and prints the answers. web/test/node_check.mjs runs it natively and in
// the browser build with the same pre-opened directory (probe-dir) and
// compares the output and the state hashes, live in deterministic mode and
// as recordings replayed on the other side.
//
// Build (wasi-sdk 34):
//   $WASI_SDK_PATH/bin/clang --target=wasm32-wasip1 -O2 -Wall -Wextra -Werror \
//     web/test/wasi/probe.c -Wl,--strip-debug -o web/test/wasi/probe.wasm
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wasi/api.h>

static void show_stat(const char* what, const struct stat* st) {
  printf("%-22s dev=%llu ino=%llu mode=%o nlink=%llu size=%lld atim=%lld mtim=%lld ctim=%lld\n", what,
         (unsigned long long)st->st_dev, (unsigned long long)st->st_ino, (unsigned)st->st_mode,
         (unsigned long long)st->st_nlink, (long long)st->st_size, (long long)st->st_atim.tv_sec,
         (long long)st->st_mtim.tv_sec, (long long)st->st_ctim.tv_sec);
}

static void stat_path(const char* path) {
  struct stat st;
  if (stat(path, &st) == 0) show_stat(path, &st);
  else printf("%-22s errno=%d\n", path, errno);
}

static void write_file(const char* path, const char* text) {
  FILE* f = fopen(path, "w");
  if (!f) {
    printf("fopen %s: errno=%d\n", path, errno);
    return;
  }
  fputs(text, f);
  fclose(f);
}

static void list(const char* path) {
  DIR* d = opendir(path);
  if (!d) {
    printf("opendir %s: errno=%d\n", path, errno);
    return;
  }
  printf("listing of %s:", path);
  for (struct dirent* e; (e = readdir(d));) printf(" %s(ino=%llu,type=%d)", e->d_name, (unsigned long long)e->d_ino, e->d_type);
  printf("\n");
  closedir(d);
}

static void standard_stream(int fd) {
  __wasi_fdstat_t fs;
  const __wasi_errno_t e = __wasi_fd_fdstat_get(fd, &fs);
  printf("fd %d: fdstat errno=%d filetype=%d flags=%d rights=%llx/%llx", fd, e, fs.fs_filetype, fs.fs_flags,
         (unsigned long long)fs.fs_rights_base, (unsigned long long)fs.fs_rights_inheriting);
  __wasi_filestat_t st;
  const __wasi_errno_t e2 = __wasi_fd_filestat_get(fd, &st);
  printf(" filestat errno=%d filetype=%d nlink=%llu size=%llu", e2, st.filetype, (unsigned long long)st.nlink,
         (unsigned long long)st.size);
  __wasi_filesize_t pos = 0;
  printf(" seek errno=%d isatty=%d\n", __wasi_fd_seek(fd, 0, __WASI_WHENCE_CUR, &pos), isatty(fd));
}

int main(void) {
  // The pre-opened directory, a file and a directory that came with it.
  stat_path("/work");
  stat_path("/work/seed.txt");
  stat_path("/work/sub");
  stat_path("/work/sub/keep.txt");
  // Files made by the program, in an order that is neither byte order nor
  // NTFS's (upper-case) order.
  mkdir("/work/made", 0777);
  mkdir("/work/made/Inner", 0777);
  write_file("/work/made/b.txt", "b");
  write_file("/work/made/_x", "x");
  write_file("/work/made/A.txt", "A");
  write_file("/work/made/c.txt", "cc");
  stat_path("/work/made");
  stat_path("/work/made/Inner");
  stat_path("/work/made/c.txt");
  list("/work");
  list("/work/made");
  // A file removed and another made in its place: some file systems give
  // the new one the old one's number, others never reuse numbers.
  unlink("/work/made/b.txt");
  write_file("/work/made/d.txt", "d");
  stat_path("/work/made/d.txt");
  rename("/work/made/d.txt", "/work/made/c.txt");
  stat_path("/work/made/c.txt");
  rmdir("/work/made/Inner");
  stat_path("/work/made");
  list("/work/made");
  // Errors: the same question, the same answer, on every host.
  stat_path("/work/missing");
  stat_path("/work/seed.txt/below");
  printf("rmdir of a non-empty directory: %d errno=%d\n", rmdir("/work/made"), errno);
  printf("mkdir of an existing one: %d errno=%d\n", mkdir("/work/sub", 0777), errno);
  // The standard streams.
  for (int fd = 0; fd <= 3; ++fd) standard_stream(fd);
  // The pre-open itself.
  __wasi_prestat_t pre;
  if (__wasi_fd_prestat_get(3, &pre) == 0) {
    char name[64] = {0};
    const __wasi_errno_t e = __wasi_fd_prestat_dir_name(3, (uint8_t*)name, sizeof name - 1);
    printf("pre-open 3: errno=%d name=%s\n", e, name);
  }
  // Clocks and entropy.
  struct timespec ts, res;
  clock_gettime(CLOCK_REALTIME, &ts);
  clock_getres(CLOCK_MONOTONIC, &res);
  unsigned char bytes[8];
  getentropy(bytes, sizeof bytes);
  printf("realtime=%lld.%09ld monotonic resolution=%ld ns entropy=%02x%02x%02x%02x\n", (long long)ts.tv_sec, ts.tv_nsec,
         res.tv_nsec, bytes[0], bytes[1], bytes[2], bytes[3]);
  // Standard input, to the end.
  char line[256];
  int lines = 0;
  while (fgets(line, sizeof line, stdin)) ++lines;
  printf("standard input: %d lines\n", lines);
  printf("environment: %s\n", getenv("PROBE") ? getenv("PROBE") : "(none)");
  return 0;
}
