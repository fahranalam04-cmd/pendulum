// The host filesystem as WASI needs it: a small set of primitives on host
// paths and open files, implemented once for Windows and once for POSIX.
//
// Everything above this interface (the descriptor table, sandboxed path
// resolution, marshalling into guest memory) is shared code in wasi.cpp.
// Paths given to these functions are already resolved, absolute host paths;
// nothing here decides what a guest may reach.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "base/common.h"

namespace pendulum::hostfs {

// WASI preview 1 errno values (the subset this implementation produces).
enum Errno : u16 {
  kSuccess = 0,
  kAcces = 2,
  kAgain = 6,
  kBadf = 8,
  kBusy = 10,
  kExist = 20,
  kFault = 21,
  kIlseq = 25,
  kInval = 28,
  kIo = 29,
  kIsdir = 31,
  kLoop = 32,
  kNametoolong = 37,
  kNoent = 44,
  kNomem = 48,
  kNospc = 51,
  kNosys = 52,
  kNotdir = 54,
  kNotempty = 55,
  kNotsock = 57,
  kNotsup = 58,
  kOverflow = 61,
  kPerm = 63,
  kPipe = 64,
  kRofs = 69,
  kSpipe = 70,
  kXdev = 75,
  kNotcapable = 76,
};

// WASI filetype values.
enum class FileType : u8 {
  Unknown = 0,
  BlockDevice = 1,
  CharDevice = 2,
  Directory = 3,
  Regular = 4,
  SocketDgram = 5,
  SocketStream = 6,
  Symlink = 7,
};

struct Stat {
  u64 dev = 0;
  u64 ino = 0;
  FileType type = FileType::Unknown;
  u64 nlink = 1;
  u64 size = 0;
  u64 atim = 0;  // nanoseconds since the Unix epoch
  u64 mtim = 0;
  u64 ctim = 0;
};

struct DirEntry {
  std::string name;
  FileType type = FileType::Unknown;
  u64 ino = 0;
};

struct OpenFlags {
  bool read = false;
  bool write = false;
  bool create = false;
  bool exclusive = false;
  bool truncate = false;
};

// Which timestamps set_times changes.
struct TimeUpdate {
  bool set_atim = false;
  bool set_mtim = false;
  u64 atim = 0;  // nanoseconds since the Unix epoch
  u64 mtim = 0;
};

enum class Whence : u8 { Set = 0, Cur = 1, End = 2 };

// An open regular file or stream.
class File {
 public:
  virtual ~File() = default;
  // Sequential I/O at the current position. `n` receives the bytes moved;
  // a read at end of file succeeds with n == 0.
  virtual Errno read(u8* buf, std::size_t len, std::size_t& n) = 0;
  virtual Errno write(const u8* buf, std::size_t len, std::size_t& n) = 0;
  // Positional I/O; the current position is unchanged.
  virtual Errno pread(u8* buf, std::size_t len, u64 offset, std::size_t& n) = 0;
  virtual Errno pwrite(const u8* buf, std::size_t len, u64 offset, std::size_t& n) = 0;
  virtual Errno seek(i64 offset, Whence whence, u64& position) = 0;
  virtual Errno stat(Stat& out) = 0;
  virtual Errno set_size(u64 size) = 0;
  virtual Errno set_times(const TimeUpdate& t) = 0;
  virtual Errno sync() = 0;
  // True for a terminal (reported to the guest as a character device).
  virtual bool is_terminal() = 0;
};

// The process's standard streams (0 = stdin, 1 = stdout, 2 = stderr), as raw
// byte streams: no newline translation on any platform.
std::unique_ptr<File> standard_stream(int which);

Errno open(const std::string& path, const OpenFlags& flags, std::unique_ptr<File>& out);
// `follow`: stat the target of a final symbolic link rather than the link.
Errno stat(const std::string& path, bool follow, Stat& out);
Errno set_times(const std::string& path, bool follow, const TimeUpdate& t);
Errno make_directory(const std::string& path);
Errno remove_directory(const std::string& path);
Errno remove_file(const std::string& path);
Errno rename(const std::string& from, const std::string& to);
// All entries except "." and "..".
Errno read_directory(const std::string& path, std::vector<DirEntry>& out);
Errno read_link(const std::string& path, std::string& target);
Errno make_symlink(const std::string& target, const std::string& path);
Errno make_hard_link(const std::string& existing, const std::string& path);

// Turns a path given on the command line into the absolute form the other
// functions expect (on Windows: backslashes and a drive letter, no trailing
// separator). Returns false if it does not name an existing directory.
bool canonical_directory(const std::string& given, std::string& out);

// The separator host paths are joined with ('\' on Windows, '/' elsewhere).
char separator();

// True if `component` cannot be one path component of a guest path on this
// host without risking an escape or a different meaning: on Windows that
// covers backslashes, colons (drives and alternate data streams), reserved
// device names, control characters and trailing dots or spaces.
bool unsafe_component(const std::string& component);

// The Windows rules behind unsafe_component, on every platform (the POSIX
// backend applies them too when it runs under Node on Windows).
bool windows_unsafe_component(const std::string& component);

}  // namespace pendulum::hostfs
