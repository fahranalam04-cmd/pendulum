// Host filesystem primitives for POSIX systems.
#if !defined(_WIN32)

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstdlib>

#include "wasi/hostfs.h"

namespace pendulum::hostfs {

namespace {

Errno map_errno(int e) {
  switch (e) {
    case 0: return kSuccess;
    case EACCES: return kAcces;
    case EAGAIN: return kAgain;
    case EBADF: return kBadf;
    case EBUSY: return kBusy;
    case EEXIST: return kExist;
    case EFAULT: return kFault;
    case EILSEQ: return kIlseq;
    case EINVAL: return kInval;
    case EIO: return kIo;
    case EISDIR: return kIsdir;
    case ELOOP: return kLoop;
    case ENAMETOOLONG: return kNametoolong;
    case ENOENT: return kNoent;
    case ENOMEM: return kNomem;
    case ENOSPC: return kNospc;
    case ENOSYS: return kNosys;
    case ENOTDIR: return kNotdir;
    case ENOTEMPTY: return kNotempty;
    case ENOTSUP: return kNotsup;
    case EOVERFLOW: return kOverflow;
    case EPERM: return kPerm;
    case EPIPE: return kPipe;
    case EROFS: return kRofs;
    case ESPIPE: return kSpipe;
    case EXDEV: return kXdev;
    default: return kIo;
  }
}

Errno last_error() { return map_errno(errno); }

FileType type_of(mode_t mode) {
  if (S_ISREG(mode)) return FileType::Regular;
  if (S_ISDIR(mode)) return FileType::Directory;
  if (S_ISLNK(mode)) return FileType::Symlink;
  if (S_ISCHR(mode)) return FileType::CharDevice;
  if (S_ISBLK(mode)) return FileType::BlockDevice;
  if (S_ISSOCK(mode)) return FileType::SocketStream;
  return FileType::Unknown;
}

u64 ts_ns(const struct timespec& ts) {
  return ts.tv_sec < 0 ? 0 : static_cast<u64>(ts.tv_sec) * 1000000000ull + static_cast<u64>(ts.tv_nsec);
}

void fill(const struct stat& st, Stat& out) {
  out.dev = static_cast<u64>(st.st_dev);
  out.ino = static_cast<u64>(st.st_ino);
  out.type = type_of(st.st_mode);
  out.nlink = static_cast<u64>(st.st_nlink);
  out.size = static_cast<u64>(st.st_size);
#if defined(__APPLE__)
  out.atim = ts_ns(st.st_atimespec);
  out.mtim = ts_ns(st.st_mtimespec);
  out.ctim = ts_ns(st.st_ctimespec);
#else
  out.atim = ts_ns(st.st_atim);
  out.mtim = ts_ns(st.st_mtim);
  out.ctim = ts_ns(st.st_ctim);
#endif
}

void to_timespecs(const TimeUpdate& t, struct timespec ts[2]) {
  ts[0].tv_sec = static_cast<time_t>(t.atim / 1000000000ull);
  ts[0].tv_nsec = t.set_atim ? static_cast<long>(t.atim % 1000000000ull) : UTIME_OMIT;
  ts[1].tv_sec = static_cast<time_t>(t.mtim / 1000000000ull);
  ts[1].tv_nsec = t.set_mtim ? static_cast<long>(t.mtim % 1000000000ull) : UTIME_OMIT;
}

class PosixFile final : public File {
 public:
  PosixFile(int fd, bool owned) : fd_(fd), owned_(owned) {}
  ~PosixFile() override {
    if (owned_ && fd_ >= 0) ::close(fd_);
  }

  Errno read(u8* buf, std::size_t len, std::size_t& n) override {
    n = 0;
    ssize_t r;
    do {
      r = ::read(fd_, buf, len);
    } while (r < 0 && errno == EINTR);
    if (r < 0) return last_error();
    n = static_cast<std::size_t>(r);
    return kSuccess;
  }

  Errno write(const u8* buf, std::size_t len, std::size_t& n) override {
    n = 0;
    while (n < len) {
      const ssize_t r = ::write(fd_, buf + n, len - n);
      if (r < 0) {
        if (errno == EINTR) continue;
        return n ? kSuccess : last_error();
      }
      if (r == 0) break;
      n += static_cast<std::size_t>(r);
    }
    return kSuccess;
  }

  Errno pread(u8* buf, std::size_t len, u64 offset, std::size_t& n) override {
    n = 0;
    ssize_t r;
    do {
      r = ::pread(fd_, buf, len, static_cast<off_t>(offset));
    } while (r < 0 && errno == EINTR);
    if (r < 0) return last_error();
    n = static_cast<std::size_t>(r);
    return kSuccess;
  }

  Errno pwrite(const u8* buf, std::size_t len, u64 offset, std::size_t& n) override {
    n = 0;
    ssize_t r;
    do {
      r = ::pwrite(fd_, buf, len, static_cast<off_t>(offset));
    } while (r < 0 && errno == EINTR);
    if (r < 0) return last_error();
    n = static_cast<std::size_t>(r);
    return kSuccess;
  }

  Errno seek(i64 offset, Whence whence, u64& position) override {
    const int how = whence == Whence::Set ? SEEK_SET : whence == Whence::Cur ? SEEK_CUR : SEEK_END;
    const off_t r = ::lseek(fd_, static_cast<off_t>(offset), how);
    if (r < 0) return last_error();
    position = static_cast<u64>(r);
    return kSuccess;
  }

  Errno stat(Stat& out) override {
    out = Stat{};
    struct stat st;
    if (::fstat(fd_, &st) != 0) return last_error();
    fill(st, out);
    // A pipe or socket on a standard stream has no meaningful WASI type.
    if (S_ISFIFO(st.st_mode)) out.type = FileType::Unknown;
    return kSuccess;
  }

  Errno set_size(u64 size) override { return ::ftruncate(fd_, static_cast<off_t>(size)) == 0 ? kSuccess : last_error(); }

  Errno set_times(const TimeUpdate& t) override {
    struct timespec ts[2];
    to_timespecs(t, ts);
    return ::futimens(fd_, ts) == 0 ? kSuccess : last_error();
  }

  Errno sync() override {
    if (::fsync(fd_) == 0) return kSuccess;
    // Terminals and pipes cannot be synced; that is not an error here.
    return (errno == EINVAL || errno == EROFS || errno == ENOTSUP) ? kSuccess : last_error();
  }

  bool is_terminal() override { return ::isatty(fd_) == 1; }

 private:
  int fd_;
  bool owned_;
};

}  // namespace

std::unique_ptr<File> standard_stream(int which) { return std::make_unique<PosixFile>(which, false); }

Errno open(const std::string& path, const OpenFlags& flags, std::unique_ptr<File>& out) {
  int oflags = O_CLOEXEC;
  if (flags.read && flags.write) oflags |= O_RDWR;
  else if (flags.write) oflags |= O_WRONLY;
  else oflags |= O_RDONLY;
  if (flags.create) oflags |= O_CREAT;
  if (flags.exclusive) oflags |= O_EXCL;
  if (flags.truncate) oflags |= O_TRUNC;
  // The caller has already resolved symbolic links inside the sandbox; never
  // follow one here.
  oflags |= O_NOFOLLOW;
  const int fd = ::open(path.c_str(), oflags, 0666);
  if (fd < 0) return last_error();
  out = std::make_unique<PosixFile>(fd, true);
  return kSuccess;
}

Errno stat(const std::string& path, bool follow, Stat& out) {
  struct stat st;
  const int r = follow ? ::stat(path.c_str(), &st) : ::lstat(path.c_str(), &st);
  if (r != 0) return last_error();
  fill(st, out);
  return kSuccess;
}

Errno set_times(const std::string& path, bool follow, const TimeUpdate& t) {
  struct timespec ts[2];
  to_timespecs(t, ts);
  return ::utimensat(AT_FDCWD, path.c_str(), ts, follow ? 0 : AT_SYMLINK_NOFOLLOW) == 0 ? kSuccess : last_error();
}

Errno make_directory(const std::string& path) { return ::mkdir(path.c_str(), 0777) == 0 ? kSuccess : last_error(); }

Errno remove_directory(const std::string& path) { return ::rmdir(path.c_str()) == 0 ? kSuccess : last_error(); }

Errno remove_file(const std::string& path) { return ::unlink(path.c_str()) == 0 ? kSuccess : last_error(); }

Errno rename(const std::string& from, const std::string& to) {
  return ::rename(from.c_str(), to.c_str()) == 0 ? kSuccess : last_error();
}

Errno read_directory(const std::string& path, std::vector<DirEntry>& out) {
  out.clear();
  DIR* d = ::opendir(path.c_str());
  if (!d) return last_error();
  for (;;) {
    errno = 0;
    const struct dirent* e = ::readdir(d);
    if (!e) break;
    const std::string name = e->d_name;
    if (name == "." || name == "..") continue;
    DirEntry entry;
    entry.name = name;
    entry.ino = static_cast<u64>(e->d_ino);
    switch (e->d_type) {
      case DT_REG: entry.type = FileType::Regular; break;
      case DT_DIR: entry.type = FileType::Directory; break;
      case DT_LNK: entry.type = FileType::Symlink; break;
      case DT_CHR: entry.type = FileType::CharDevice; break;
      case DT_BLK: entry.type = FileType::BlockDevice; break;
      case DT_SOCK: entry.type = FileType::SocketStream; break;
      default: {
        // Some filesystems do not report the type in the directory entry.
        Stat s;
        if (stat(path + "/" + name, false, s) == kSuccess) entry.type = s.type;
        break;
      }
    }
    out.push_back(std::move(entry));
  }
  const int err = errno;
  ::closedir(d);
  return map_errno(err);
}

Errno read_link(const std::string& path, std::string& target) {
  char buf[PATH_MAX];
  const ssize_t n = ::readlink(path.c_str(), buf, sizeof buf);
  if (n < 0) return last_error();
  target.assign(buf, static_cast<std::size_t>(n));
  return kSuccess;
}

Errno make_symlink(const std::string& target, const std::string& path) {
  return ::symlink(target.c_str(), path.c_str()) == 0 ? kSuccess : last_error();
}

Errno make_hard_link(const std::string& existing, const std::string& path) {
  return ::link(existing.c_str(), path.c_str()) == 0 ? kSuccess : last_error();
}

bool canonical_directory(const std::string& given, std::string& out) {
  struct stat st;
  char* resolved = ::realpath(given.c_str(), nullptr);
  if (resolved) {
    out = resolved;
    std::free(resolved);
  }
#if defined(__EMSCRIPTEN__)
  // Under Node on Windows with NODERAWFS, Emscripten's realpath() does not
  // understand drive letters: "C:/x" fails with ENOENT, a relative path
  // comes back half in backslashes, and "/tmp" (which Node takes to be
  // C:\tmp) fails too, although stat() and open() handle all of them. Node
  // resolves such paths itself, so take the path as given, made absolute,
  // when realpath() fails or gives something that is not a directory.
  // (A symbolic link in the pre-open's own path is then left in it; that
  // is harmless, since guest paths are resolved below the root.)
  if (!resolved || ::stat(out.c_str(), &st) != 0) {
    out = given;
    const bool absolute = !out.empty() && (out[0] == '/' || out[0] == '\\' || (out.size() >= 2 && out[1] == ':'));
    if (!absolute) {
      char cwd[PATH_MAX];
      if (!::getcwd(cwd, sizeof cwd)) return false;
      out = std::string(cwd) + "/" + out;
    }
    // No trailing separator ("C:/" becomes "C:"), as the joining code expects.
    while (out.size() > 1 && (out.back() == '/' || out.back() == '\\')) out.pop_back();
  }
#else
  if (!resolved) return false;
#endif
  if (::stat(out.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return false;
  if (out == "/") out.clear();  // so that joining adds exactly one separator
  return true;
}

char separator() { return '/'; }

#if defined(__EMSCRIPTEN__)
// Overridden by src/wasi/noderawfs.cpp in the builds that run under Node
// with the real file system; the browser build keeps this default.
extern "C" __attribute__((weak)) int pendulum_host_paths_are_windows() { return 0; }
#endif

bool unsafe_component(const std::string& c) {
#if defined(__EMSCRIPTEN__)
  // Under Node on Windows the "POSIX" calls reach the Win32 API through
  // Node, which reads backslashes, drives and device names as Win32 does.
  if (pendulum_host_paths_are_windows()) return windows_unsafe_component(c);
#endif
  // On POSIX only the separator and NUL are special, and the resolver has
  // already split on '/' and rejected NUL.
  return c.empty() || c.find('/') != std::string::npos;
}

}  // namespace pendulum::hostfs

#endif  // !_WIN32
