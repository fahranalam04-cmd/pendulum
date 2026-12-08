// WASI preview 1 ("wasi_snapshot_preview1") as a host module.
//
// Structure:
//   - hostfs.h         host filesystem primitives (Windows and POSIX backends)
//   - WasiHost         every other source of non-determinism: clocks, random
//                      bytes, sleeping. Virtual, so tests can substitute it.
//   - WasiState        all host-side state a checkpoint must capture: the
//                      descriptor table, arguments, environment, exit status.
//   - Wasi             the 46 functions, sandboxed path resolution, and
//                      marshalling. Guest memory is only reached through
//                      GuestMemory, which takes every write pointer from
//                      Memory::write_ptr.
//
// A guest path is resolved one component at a time against a pre-opened
// directory. ".." may not climb above the pre-open, symbolic links are
// followed inside the sandbox only, and components that mean something
// special to the host (see hostfs::unsafe_component) are refused.
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "runtime/linker.h"
#include "runtime/store.h"
#include "wasi/hostfs.h"

namespace pendulum {

struct WasiPreopen {
  std::string host_path;   // an existing host directory
  std::string guest_path;  // the name the guest sees, e.g. "/" or "."
};

struct WasiConfig {
  std::vector<std::string> args;  // argv, including argv[0]
  std::vector<std::string> env;   // "NAME=value"
  std::vector<WasiPreopen> preopens;
};

// Clocks, randomness and waiting. The default implementation uses the host.
class WasiHost {
 public:
  virtual ~WasiHost() = default;
  // Nanoseconds: realtime counts from the Unix epoch, monotonic from an
  // arbitrary point.
  virtual u64 realtime_ns();
  virtual u64 monotonic_ns();
  virtual void random_bytes(u8* buf, std::size_t len);
  virtual void sleep_ns(u64 ns);
  // The last word on what the program sees of the host. The defaults pass
  // the host through; DeterministicWasiHost overrides them (the audit of
  // every field is in docs/DESIGN.md, section 10.1).
  // A file's metadata, as filestat and readdir report it.
  virtual void adjust_stat(hostfs::Stat& s) { (void)s; }
  // A fresh directory listing, before "." and ".." are put in front.
  virtual void adjust_listing(std::vector<hostfs::DirEntry>& entries) { (void)entries; }
  // The program removed the last name of the file `s` describes (as the
  // host reported it, before adjust_stat).
  virtual void file_removed(const hostfs::Stat& s) { (void)s; }
  // Whether the standard streams are shown to the program as pipes,
  // whatever they are on the host (a terminal, a file, a pipe).
  virtual bool streams_as_pipes() const { return false; }
};

// A host with no outside inputs: the clocks start at a fixed instant and
// advance by one millisecond every time they are read, sleeping only moves
// them forward, the "random" bytes are a fixed pseudo-random stream, every
// file carries the same timestamp, files are numbered in the order the
// program first sees them instead of by the file system's own numbers (a
// number is forgotten when its file is removed, so that a host that reuses
// numbers and one that does not agree), a directory reports the same size
// and link count on every file system, a directory listing is in byte
// order of the names rather than the file system's order, and the
// standard streams are pipes.
// A program given the same arguments, files and standard input then takes
// exactly the same steps on every run, on any file system, which is what
// lets two engines (or the native and the browser build) be compared step
// for step on programs that consult the clock, ask for entropy or stat
// files. What it cannot fix is in docs/DESIGN.md, section 10.1; a
// recording (--record) captures everything instead.
class DeterministicWasiHost final : public WasiHost {
 public:
  // What a directory reports as its size and link count: the size most
  // Unix file systems give a small directory, and the link count that
  // means "not maintained" (btrfs, NTFS), which tools such as find(1) read
  // as "do not infer the number of subdirectories from it".
  static constexpr u64 kDirectorySize = 4096;
  static constexpr u64 kDirectoryLinks = 1;

  u64 realtime_ns() override { return kEpochNs + tick(); }
  u64 monotonic_ns() override { return tick(); }
  void random_bytes(u8* buf, std::size_t len) override;
  void sleep_ns(u64 ns) override { elapsed_ns_ += ns; }
  void adjust_stat(hostfs::Stat& s) override;
  void adjust_listing(std::vector<hostfs::DirEntry>& entries) override;
  void file_removed(const hostfs::Stat& s) override { file_numbers_.erase({s.dev, s.ino}); }
  bool streams_as_pipes() const override { return true; }

 private:
  static constexpr u64 kEpochNs = 1'767'225'600'000'000'000ull;  // 2026-01-01T00:00:00Z
  std::map<std::pair<u64, u64>, u64> file_numbers_;  // the host's (dev, ino) -> the number shown
  u64 next_file_number_ = 1;
  u64 tick() { return elapsed_ns_ += 1'000'000; }
  u64 elapsed_ns_ = 0;
  u64 random_state_ = 0x70656E64756C756Dull;  // "pendulum"
};

// One open descriptor.
struct WasiFd {
  enum class Kind : u8 { Stream, File, Directory };
  Kind kind = Kind::File;
  std::shared_ptr<hostfs::File> file;  // Stream and File
  std::string host_path;               // File and Directory
  u32 preopen = 0;                     // which pre-open it lives under
  std::vector<std::string> rel;        // Directory: components below the pre-open root
  bool is_preopen = false;
  std::string guest_name;              // pre-opens: the guest-visible name
  u16 fdflags = 0;
  u64 rights_base = 0;
  u64 rights_inheriting = 0;
  // Directory: the listing fd_readdir is iterating (cookies index into it).
  std::vector<hostfs::DirEntry> listing;
  bool listing_valid = false;
};

struct WasiState {
  std::vector<std::optional<WasiFd>> fds;
  std::vector<std::string> args;
  std::vector<std::string> env;
  std::vector<std::string> preopen_roots;  // canonical host directories
  std::optional<u32> exit_code;            // set by proc_exit
};

class Wasi {
 public:
  // `host` may be null (the real host is used). Pre-opens whose host path is
  // not an existing directory are reported in `errors` and skipped.
  explicit Wasi(const WasiConfig& config, WasiHost* host = nullptr, std::vector<std::string>* errors = nullptr);

  // Defines every wasi_snapshot_preview1 function in `linker`. The Wasi
  // object must outlive the store.
  void define(Store& store, Linker& linker);

  // When set, every call is logged to stderr as "name(args) -> errno".
  bool trace = false;

  WasiState& state() { return state_; }
  std::optional<u32> exit_code() const { return state_.exit_code; }

 private:
  friend struct WasiCalls;
  WasiState state_;
  WasiHost default_host_;
  WasiHost* host_;
  // The memory of the instance that made the most recent call.
  Instance* cached_instance_ = nullptr;
  Memory* cached_memory_ = nullptr;
};

}  // namespace pendulum
