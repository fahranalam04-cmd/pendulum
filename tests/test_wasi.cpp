// WASI preview 1 through real host calls: a module of thin wrappers around
// the imports, a temporary host directory as the pre-open, and a fake host
// for clocks and randomness.
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <random>

#include "helpers.h"
#include "wasi/wasi.h"

using namespace pendulum;
using namespace helpers;
using wb::cat;
namespace fs = std::filesystem;

namespace {

struct FakeHost : WasiHost {
  u64 now = 1'700'000'000'000'000'000ull;
  u64 slept = 0;
  u64 realtime_ns() override { return now; }
  u64 monotonic_ns() override { return now; }
  void random_bytes(u8* buf, std::size_t len) override {
    for (std::size_t i = 0; i < len; ++i) buf[i] = static_cast<u8>(i * 7 + 1);
  }
  void sleep_ns(u64 ns) override {
    slept += ns;
    now += ns;
  }
};

// A scratch directory that is removed again.
struct TempDir {
  fs::path path;
  TempDir() {
    static int counter = 0;
    path = fs::temp_directory_path() / ("pendulum-test-" + std::to_string(std::random_device{}()) + "-" +
                                        std::to_string(counter++));
    fs::create_directories(path);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

struct Sandbox {
  TempDir outer;            // contains "root" (the pre-open) and a file outside it
  FakeHost host;
  std::unique_ptr<Wasi> wasi;
  World w;
  u32 scratch = 1024;       // where the next string goes in guest memory

  Sandbox() {
    fs::create_directories(outer.path / "root" / "dir" / "nested");
    std::ofstream(outer.path / "secret.txt", std::ios::binary) << "outside";
    std::ofstream(outer.path / "root" / "hello.txt", std::ios::binary) << "hello";
    std::ofstream(outer.path / "root" / "dir" / "nested" / "file", std::ios::binary) << "deep";

    WasiConfig config;
    config.args = {"prog", "one"};
    config.env = {"K=V"};
    config.preopens.push_back(WasiPreopen{(outer.path / "root").string(), "/"});
    wasi = std::make_unique<Wasi>(config, &host);
    wasi->define(w.store, w.linker);

    // One wrapper per import: same signature, forwards its arguments.
    wb::Module m;
    m.memory(1);
    m.export_memory("memory", 0);
    struct Imp { const char* name; const char* sig; };
    const Imp imps[] = {
        {"path_open", "iiiiiIIii"}, {"fd_read", "iiii"},    {"fd_write", "iiii"},          {"fd_close", "i"},
        {"fd_seek", "iIii"},        {"fd_readdir", "iiiIi"}, {"path_create_directory", "iii"},
        {"path_unlink_file", "iii"}, {"path_filestat_get", "iiiii"}, {"clock_time_get", "iIi"},
        {"random_get", "ii"},       {"args_sizes_get", "ii"}, {"args_get", "ii"},          {"poll_oneoff", "iiii"},
        {"path_rename", "iiiiii"},  {"path_remove_directory", "iii"}, {"fd_prestat_get", "ii"},
    };
    std::vector<std::pair<std::string, u32>> wrappers;
    std::vector<u32> types;
    for (const Imp& imp : imps) {
      wb::Bytes params;
      for (const char* p = imp.sig; *p; ++p) params.push_back(*p == 'I' ? wb::kI64 : wb::kI32);
      types.push_back(m.type(params, {wb::kI32}));
      m.import_func("wasi_snapshot_preview1", imp.name, types.back());
    }
    const u32 exit_type = m.type({wb::kI32}, {});
    const u32 exit_import = m.import_func("wasi_snapshot_preview1", "proc_exit", exit_type);
    for (u32 i = 0; i < std::size(imps); ++i) {
      wb::Bytes body;
      for (u32 k = 0; imps[i].sig[k]; ++k) body = cat({body, wb::local_get(k)});
      m.export_func(imps[i].name, m.func(types[i], cat({body, wb::call(i)})));
    }
    m.export_func("exit_then_store", m.func(exit_type, cat({wb::local_get(0), wb::call(exit_import),
                                                           wb::i32_const(0), wb::i32_const(1), {0x36, 0x02, 0x00}})));
    if (!w.load(m.build())) std::printf("  sandbox module failed to load\n");
  }

  Memory& mem() { return *w.instance->memory_ptrs[0]; }
  u32 put(const std::string& s) {
    const u32 at = scratch;
    std::memcpy(mem().write_ptr(at, s.size()), s.data(), s.size());
    scratch += static_cast<u32>(s.size()) + 8;
    return at;
  }
  u32 get32(u32 addr) {
    u32 v;
    std::memcpy(&v, mem().read_ptr(addr), 4);
    return v;
  }
  u32 call(const char* name, std::vector<Value> args) {
    const InvokeResult r = w.call(name, std::move(args));
    return r.trap == Trap::None && !r.values.empty() ? r.values[0].as_i32() : 0xFFFF;
  }
  // path_open relative to `dirfd`; returns the errno and stores the new fd.
  u32 open(u32 dirfd, const std::string& path, u32 oflags, bool write, u32* fd_out = nullptr) {
    const u32 p = put(path);
    const u64 rights = write ? ((1ull << 1) | (1ull << 6)) : (1ull << 1);
    const u32 e = call("path_open", {Value::i32(dirfd), Value::i32(1), Value::i32(p),
                                     Value::i32(static_cast<u32>(path.size())), Value::i32(oflags), Value::i64(rights),
                                     Value::i64(rights), Value::i32(0), Value::i32(512)});
    if (fd_out) *fd_out = get32(512);
    return e;
  }
};

constexpr u32 kPreopenFd = 3;

}  // namespace

TEST(wasi_reads_and_writes_files_as_raw_bytes) {
  Sandbox s;
  u32 fd = 0;
  REQUIRE(s.open(kPreopenFd, "out.bin", 1 | 8, true, &fd) == 0);  // create | truncate
  // Bytes that a text-mode stream would alter: LF, CR LF, NUL, 0x1A, 0xFF.
  const std::string data("a\nb\r\n\0\x1A\xFF", 9);
  const u32 buf = s.put(data);
  std::memcpy(s.mem().write_ptr(600, 8), &buf, 4);
  const u32 len = static_cast<u32>(data.size());
  std::memcpy(s.mem().write_ptr(604, 4), &len, 4);
  CHECK_EQ(s.call("fd_write", {Value::i32(fd), Value::i32(600), Value::i32(1), Value::i32(616)}), 0u);
  CHECK_EQ(s.get32(616), len);
  CHECK_EQ(s.call("fd_close", {Value::i32(fd)}), 0u);
  CHECK_EQ(fs::file_size(s.outer.path / "root" / "out.bin"), std::uintmax_t{9});
  std::ifstream in(s.outer.path / "root" / "out.bin", std::ios::binary);
  const std::string back((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  CHECK(back == data);

  // Read an existing file.
  REQUIRE(s.open(kPreopenFd, "hello.txt", 0, false, &fd) == 0);
  const u32 dst = 2000, cap = 64;
  std::memcpy(s.mem().write_ptr(600, 4), &dst, 4);
  std::memcpy(s.mem().write_ptr(604, 4), &cap, 4);
  CHECK_EQ(s.call("fd_read", {Value::i32(fd), Value::i32(600), Value::i32(1), Value::i32(616)}), 0u);
  CHECK_EQ(s.get32(616), 5u);
  CHECK(std::memcmp(s.mem().read_ptr(dst), "hello", 5) == 0);
  // A read at end of file succeeds with zero bytes.
  CHECK_EQ(s.call("fd_read", {Value::i32(fd), Value::i32(600), Value::i32(1), Value::i32(616)}), 0u);
  CHECK_EQ(s.get32(616), 0u);
  // Writing through a descriptor opened for reading is refused.
  CHECK_EQ(s.call("fd_write", {Value::i32(fd), Value::i32(600), Value::i32(1), Value::i32(616)}), 8u);  // EBADF
}

TEST(wasi_paths_cannot_leave_the_preopen) {
  Sandbox s;
  const u32 kPerm = 63, kNoent = 44;
  // ".." above the root, in several spellings.
  CHECK_EQ(s.open(kPreopenFd, "..", 0, false), kPerm);
  CHECK_EQ(s.open(kPreopenFd, "../secret.txt", 0, false), kPerm);
  CHECK_EQ(s.open(kPreopenFd, "dir/../../secret.txt", 0, false), kPerm);
  CHECK_EQ(s.open(kPreopenFd, "dir/nested/../../../secret.txt", 0, false), kPerm);
  CHECK_EQ(s.open(kPreopenFd, "./dir/./../../secret.txt", 0, false), kPerm);
  // Absolute paths.
  CHECK_EQ(s.open(kPreopenFd, "/secret.txt", 0, false), kPerm);
  CHECK_EQ(s.open(kPreopenFd, "/", 0, false), kPerm);
  // Creating outside must fail too, and must create nothing.
  CHECK_EQ(s.open(kPreopenFd, "../made.txt", 1, true), kPerm);
  CHECK(!fs::exists(s.outer.path / "made.txt"));
  // ".." that stays inside is fine.
  CHECK_EQ(s.open(kPreopenFd, "dir/../hello.txt", 0, false), 0u);
  CHECK_EQ(s.open(kPreopenFd, "dir/nested/../nested/file", 0, false), 0u);
  CHECK_EQ(s.open(kPreopenFd, "missing/../hello.txt", 0, false), kNoent);
  // A NUL in a path is never passed on to the host.
  CHECK(s.open(kPreopenFd, std::string("hello.txt\0x", 11), 0, false) != 0);
  CHECK(s.open(kPreopenFd, "", 0, false) != 0);
}

TEST(wasi_a_directory_descriptor_is_its_own_sandbox) {
  Sandbox s;
  u32 dir = 0;
  REQUIRE(s.open(kPreopenFd, "dir", 2, false, &dir) == 0);  // O_DIRECTORY
  CHECK_EQ(s.open(dir, "nested/file", 0, false), 0u);
  // hello.txt is inside the pre-open but above this directory.
  CHECK_EQ(s.open(dir, "../hello.txt", 0, false), 63u);
  CHECK_EQ(s.open(dir, "nested/../../hello.txt", 0, false), 63u);
  CHECK_EQ(s.open(dir, "nested/..", 2, false), 0u);
}

TEST(wasi_host_specific_path_tricks_name_nothing) {
  Sandbox s;
  // On Windows each of these could reach outside the pre-open or open a
  // device if it were handed to the Win32 API as-is. On POSIX they are
  // ordinary names of files that do not exist. Either way: no success.
  const char* tricks[] = {
      "..\\secret.txt",   "dir\\..\\..\\secret.txt", "C:\\Windows\\win.ini", "C:/Windows/win.ini", "C:secret.txt",
      "\\\\?\\C:\\Windows", "hello.txt:stream",       "NUL",                  "nul.txt",            "CON",
      "COM1",             "dir/..\\..\\secret.txt",
  };
  for (const char* t : tricks) {
    CHECK(s.open(kPreopenFd, t, 0, false) != 0);
    // Creation must not succeed in making something outside the sandbox.
    s.open(kPreopenFd, t, 1, true);
  }
  // Nothing appeared next to the pre-open, and the outside file is intact.
  int outside = 0;
  for (const auto& e : fs::directory_iterator(s.outer.path)) {
    (void)e;
    ++outside;
  }
  CHECK_EQ(outside, 2);  // "root" and "secret.txt"
  std::ifstream in(s.outer.path / "secret.txt", std::ios::binary);
  const std::string secret((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  CHECK(secret == "outside");
#if defined(_WIN32)
  // "hello.txt." and "hello.txt " would alias hello.txt under Win32 rules.
  CHECK(s.open(kPreopenFd, "hello.txt.", 0, false) != 0);
  CHECK(s.open(kPreopenFd, "hello.txt ", 0, false) != 0);
  CHECK(hostfs::unsafe_component("aux"));
  CHECK(hostfs::unsafe_component("LPT1.txt"));
  CHECK(!hostfs::unsafe_component("console"));
  CHECK(!hostfs::unsafe_component("com10"));
#endif
}

TEST(wasi_directory_listing_create_rename_remove) {
  Sandbox s;
  const u32 p = s.put("made");
  CHECK_EQ(s.call("path_create_directory", {Value::i32(kPreopenFd), Value::i32(p), Value::i32(4)}), 0u);
  CHECK_EQ(s.call("path_create_directory", {Value::i32(kPreopenFd), Value::i32(p), Value::i32(4)}), 20u);  // EEXIST
  CHECK(fs::is_directory(s.outer.path / "root" / "made"));
  const u32 q = s.put("moved");
  CHECK_EQ(s.call("path_rename", {Value::i32(kPreopenFd), Value::i32(p), Value::i32(4), Value::i32(kPreopenFd),
                                  Value::i32(q), Value::i32(5)}), 0u);
  CHECK(fs::is_directory(s.outer.path / "root" / "moved"));

  // List the root: ".", "..", dir, hello.txt, moved.
  u32 root = 0;
  REQUIRE(s.open(kPreopenFd, ".", 2, false, &root) == 0);
  CHECK_EQ(s.call("fd_readdir", {Value::i32(root), Value::i32(4096), Value::i32(2048), Value::i64(0), Value::i32(616)}), 0u);
  const u32 used = s.get32(616);
  std::vector<std::string> names;
  for (u32 at = 0; at + 24 <= used;) {
    const u32 namlen = s.get32(4096 + at + 16);
    names.emplace_back(reinterpret_cast<const char*>(s.mem().read_ptr(4096 + at + 24)), namlen);
    at += 24 + namlen;
  }
  std::sort(names.begin(), names.end());
  REQUIRE(names.size() == 5);
  CHECK(names[0] == "." && names[1] == ".." && names[2] == "dir" && names[3] == "hello.txt" && names[4] == "moved");

  CHECK_EQ(s.call("path_remove_directory", {Value::i32(kPreopenFd), Value::i32(q), Value::i32(5)}), 0u);
  CHECK(!fs::exists(s.outer.path / "root" / "moved"));
  const u32 h = s.put("hello.txt");
  CHECK_EQ(s.call("path_remove_directory", {Value::i32(kPreopenFd), Value::i32(h), Value::i32(9)}), 54u);  // ENOTDIR
  const u32 d = s.put("dir");
  CHECK_EQ(s.call("path_unlink_file", {Value::i32(kPreopenFd), Value::i32(d), Value::i32(3)}), 31u);  // EISDIR
  CHECK_EQ(s.call("path_remove_directory", {Value::i32(kPreopenFd), Value::i32(d), Value::i32(3)}), 55u);  // ENOTEMPTY
  CHECK_EQ(s.call("path_unlink_file", {Value::i32(kPreopenFd), Value::i32(h), Value::i32(9)}), 0u);
  CHECK(!fs::exists(s.outer.path / "root" / "hello.txt"));
}

TEST(wasi_clock_random_and_arguments_come_from_the_host_interface) {
  Sandbox s;
  CHECK_EQ(s.call("clock_time_get", {Value::i32(0), Value::i64(1), Value::i32(700)}), 0u);
  u64 t = 0;
  std::memcpy(&t, s.mem().read_ptr(700), 8);
  CHECK_EQ(t, 1'700'000'000'000'000'000ull);
  CHECK_EQ(s.call("clock_time_get", {Value::i32(9), Value::i64(1), Value::i32(700)}), 28u);  // EINVAL
  CHECK_EQ(s.call("random_get", {Value::i32(800), Value::i32(4)}), 0u);
  CHECK_EQ(s.get32(800), 0x160F0801u);  // 1, 8, 15, 22 from the fake generator
  CHECK_EQ(s.call("args_sizes_get", {Value::i32(900), Value::i32(904)}), 0u);
  CHECK_EQ(s.get32(900), 2u);
  CHECK_EQ(s.get32(904), 9u);  // "prog\0one\0"
  CHECK_EQ(s.call("args_get", {Value::i32(920), Value::i32(940)}), 0u);
  CHECK(std::memcmp(s.mem().read_ptr(s.get32(924)), "one", 4) == 0);
  // A relative clock subscription sleeps for exactly its timeout.
  u8 sub[48] = {};
  const u64 userdata = 0xABCD, timeout = 5'000'000;
  std::memcpy(sub, &userdata, 8);
  std::memcpy(sub + 24, &timeout, 8);
  std::memcpy(s.mem().write_ptr(1200, 48), sub, 48);
  CHECK_EQ(s.call("poll_oneoff", {Value::i32(1200), Value::i32(1300), Value::i32(1), Value::i32(616)}), 0u);
  CHECK_EQ(s.get32(616), 1u);
  CHECK_EQ(s.host.slept, timeout);
  // Out-of-bounds guest pointers are an error, never a host fault.
  CHECK_EQ(s.call("random_get", {Value::i32(0xFFFFFFF0), Value::i32(64)}), 21u);  // EFAULT
  CHECK_EQ(s.call("clock_time_get", {Value::i32(0), Value::i64(1), Value::i32(0xFFFFFFFE)}), 21u);
  CHECK_EQ(s.call("fd_prestat_get", {Value::i32(kPreopenFd), Value::i32(65532)}), 21u);
  CHECK_EQ(s.call("fd_prestat_get", {Value::i32(99), Value::i32(0)}), 8u);  // EBADF
}

TEST(wasi_proc_exit_ends_the_run_without_being_a_trap) {
  Sandbox s;
  const InvokeResult r = s.w.call("exit_then_store", {Value::i32(42)});
  CHECK(r.trap == Trap::None);
  CHECK(r.exited);
  CHECK_EQ(r.exit_code, 42u);
  CHECK(r.values.empty());
  CHECK_EQ(s.get32(0), 0u);  // the store after the call never ran
  CHECK_EQ(r.steps, 1ull);   // local.get completed; the call to proc_exit did not
  REQUIRE(s.wasi->exit_code().has_value());
  CHECK_EQ(*s.wasi->exit_code(), 42u);
}

// The host used to compare engines step for step has no outside inputs: two
// instances answer every question identically.
TEST(deterministic_host_gives_the_same_answers_every_time) {
  DeterministicWasiHost a, b;
  u8 ra[64], rb[64];
  a.random_bytes(ra, sizeof ra);
  b.random_bytes(rb, sizeof rb);
  CHECK(std::equal(ra, ra + sizeof ra, rb));
  CHECK(!std::all_of(ra, ra + sizeof ra, [&](u8 x) { return x == ra[0]; }));  // not a constant
  u8 more[64];
  a.random_bytes(more, sizeof more);
  CHECK(!std::equal(ra, ra + sizeof ra, more));  // a stream, not a repeat

  const u64 t0 = a.realtime_ns();
  CHECK_EQ(t0, b.realtime_ns());
  CHECK(a.realtime_ns() > t0);  // time passes, by being read
  const u64 m0 = a.monotonic_ns();
  a.sleep_ns(5'000'000'000ull);  // returns at once
  CHECK(a.monotonic_ns() >= m0 + 5'000'000'000ull);

  // Files are numbered in the order they are first seen, whatever the file
  // system calls them, and all carry one timestamp.
  hostfs::Stat x, y, x_again;
  x.dev = 77, x.ino = 123456789, x.atim = 5, x.mtim = 6, x.ctim = 7, x.type = hostfs::FileType::Regular, x.size = 10;
  y.dev = 77, y.ino = 42, y.type = hostfs::FileType::Unknown, y.size = 999, y.nlink = 3;
  x_again = x;
  a.adjust_stat(x);
  a.adjust_stat(y);
  a.adjust_stat(x_again);
  CHECK_EQ(x.ino, 1ull);
  CHECK_EQ(y.ino, 2ull);
  CHECK_EQ(x_again.ino, 1ull);
  CHECK(x.atim == x.mtim && x.mtim == x.ctim && x.mtim == y.mtim);
  CHECK_EQ(x.size, 10ull);  // a file keeps its size
  CHECK_EQ(y.size, 0ull);   // a pipe or terminal has none
  CHECK_EQ(y.nlink, 1ull);
}

// What the file system decides rather than the program's files: a
// directory's size and link count, the order of a listing, whether a freed
// inode number comes back, what the standard streams are. The deterministic
// host gives one answer for all of them (docs/DESIGN.md section 10.1).
TEST(deterministic_host_hides_what_the_file_system_decides) {
  DeterministicWasiHost h;
  CHECK(h.streams_as_pipes());
  hostfs::Stat ntfs_dir, ext4_dir;
  ntfs_dir.type = ext4_dir.type = hostfs::FileType::Directory;
  ntfs_dir.dev = 1234, ntfs_dir.ino = 5, ntfs_dir.size = 0, ntfs_dir.nlink = 1;
  ext4_dir.dev = 2049, ext4_dir.ino = 6, ext4_dir.size = 12288, ext4_dir.nlink = 5;
  h.adjust_stat(ntfs_dir);
  h.adjust_stat(ext4_dir);
  CHECK_EQ(ntfs_dir.size, DeterministicWasiHost::kDirectorySize);
  CHECK_EQ(ext4_dir.size, DeterministicWasiHost::kDirectorySize);
  CHECK_EQ(ntfs_dir.nlink, DeterministicWasiHost::kDirectoryLinks);
  CHECK_EQ(ext4_dir.nlink, DeterministicWasiHost::kDirectoryLinks);

  // A file removed, then a new one that a reusing file system gives the old
  // host number: it must get a new number, as on a file system that never
  // reuses them.
  hostfs::Stat f, reused;
  f.type = reused.type = hostfs::FileType::Regular;
  f.dev = reused.dev = 2049;
  f.ino = reused.ino = 77;
  const hostfs::Stat f_raw = f;
  h.adjust_stat(f);
  CHECK_EQ(f.ino, 3ull);
  h.file_removed(f_raw);
  h.adjust_stat(reused);
  CHECK_EQ(reused.ino, 4ull);

  // Listings come in byte order of the names, without the host's numbers.
  std::vector<hostfs::DirEntry> listing = {
      {"b.txt", hostfs::FileType::Regular, 11}, {"_x", hostfs::FileType::Regular, 12},
      {"A.txt", hostfs::FileType::Regular, 13}, {"Inner", hostfs::FileType::Directory, 14}};
  h.adjust_listing(listing);
  std::string names;
  for (const hostfs::DirEntry& e : listing) {
    names += e.name + " ";
    CHECK_EQ(e.ino, 0ull);
  }
  CHECK(names == "A.txt Inner _x b.txt ");

  // The default host passes all of it through.
  WasiHost real;
  CHECK(!real.streams_as_pipes());
  hostfs::Stat d = ext4_dir;
  d.size = 12288, d.nlink = 5;
  real.adjust_stat(d);
  CHECK_EQ(d.size, 12288ull);
  CHECK_EQ(d.nlink, 5ull);
}
