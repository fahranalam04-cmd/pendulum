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
