// Host filesystem primitives for Windows (Win32, wide-character API).
#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winioctl.h>

#include <algorithm>

#include "wasi/hostfs.h"

namespace pendulum::hostfs {

namespace {

constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
constexpr DWORD kTagSymlink = 0xA000000CUL;
constexpr DWORD kTagMountPoint = 0xA0000003UL;

// UTF-8 -> UTF-16. Fails on ill-formed input instead of substituting.
bool to_wide(const std::string& s, std::wstring& out) {
  out.clear();
  if (s.empty()) return true;
  const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
  if (n <= 0) return false;
  out.resize(static_cast<std::size_t>(n));
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), out.data(), n);
  return true;
}

std::string to_utf8(const wchar_t* s, std::size_t len) {
  if (len == 0) return {};
  const int n = WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
  std::string out(static_cast<std::size_t>(std::max(n, 0)), '\0');
  if (n > 0) WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(len), out.data(), n, nullptr, nullptr);
  return out;
}

// A host path as the Win32 API should receive it. Absolute drive paths get
// the \\?\ prefix, which switches off Win32 path normalisation: the system
// then uses exactly the components this code has already checked, and the
// 260-character limit does not apply.
bool api_path(const std::string& path, std::wstring& out) {
  std::wstring w;
  if (!to_wide(path, w)) return false;
  if (w.size() >= 3 && w[1] == L':' && w[2] == L'\\') {
    out = L"\\\\?\\" + w;
  } else {
    out = std::move(w);
  }
  return true;
}

Errno map_error(DWORD e) {
  switch (e) {
    case ERROR_SUCCESS: return kSuccess;
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_NAME:
    case ERROR_BAD_PATHNAME:
    case ERROR_INVALID_DRIVE:
    case ERROR_BAD_NETPATH:
      return kNoent;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
    case ERROR_WRITE_PROTECT:
      return kAcces;
    case ERROR_ALREADY_EXISTS:
    case ERROR_FILE_EXISTS:
      return kExist;
    case ERROR_DIR_NOT_EMPTY: return kNotempty;
    case ERROR_DIRECTORY: return kNotdir;
    case ERROR_INVALID_HANDLE: return kBadf;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
      return kNomem;
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
      return kNospc;
    case ERROR_PRIVILEGE_NOT_HELD: return kPerm;
    case ERROR_NOT_SAME_DEVICE: return kXdev;
    case ERROR_FILENAME_EXCED_RANGE: return kNametoolong;
    case ERROR_NEGATIVE_SEEK:
    case ERROR_INVALID_PARAMETER:
      return kInval;
    case ERROR_BROKEN_PIPE:
    case ERROR_NO_DATA:
      return kPipe;
    case ERROR_NOT_SUPPORTED:
    case ERROR_INVALID_FUNCTION:
      return kNotsup;
    case ERROR_NOT_A_REPARSE_POINT: return kInval;
    default: return kIo;
  }
}

Errno last_error() { return map_error(GetLastError()); }

// FILETIME counts 100 ns units from 1601-01-01; WASI counts ns from 1970.
constexpr u64 kEpochDiff100ns = 116444736000000000ULL;

u64 ticks_to_ns(u64 ticks) { return ticks < kEpochDiff100ns ? 0 : (ticks - kEpochDiff100ns) * 100; }
u64 filetime_ns(const FILETIME& ft) {
  return ticks_to_ns((static_cast<u64>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime);
}
FILETIME ns_filetime(u64 ns) {
  const u64 ticks = ns / 100 + kEpochDiff100ns;
  FILETIME ft;
  ft.dwLowDateTime = static_cast<DWORD>(ticks);
  ft.dwHighDateTime = static_cast<DWORD>(ticks >> 32);
  return ft;
}

FileType type_of(DWORD attrs, DWORD reparse_tag) {
  if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) && (reparse_tag == kTagSymlink || reparse_tag == kTagMountPoint))
    return FileType::Symlink;
  return (attrs & FILE_ATTRIBUTE_DIRECTORY) ? FileType::Directory : FileType::Regular;
}

Errno stat_handle(HANDLE h, Stat& out) {
  BY_HANDLE_FILE_INFORMATION info;
  if (!GetFileInformationByHandle(h, &info)) return last_error();
  DWORD tag = 0;
  if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
    FILE_ATTRIBUTE_TAG_INFO ti;
    if (GetFileInformationByHandleEx(h, FileAttributeTagInfo, &ti, sizeof ti)) tag = ti.ReparseTag;
  }
  out.dev = info.dwVolumeSerialNumber;
  out.ino = (static_cast<u64>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
  out.type = type_of(info.dwFileAttributes, tag);
  out.nlink = info.nNumberOfLinks;
  out.size = (static_cast<u64>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
  out.atim = filetime_ns(info.ftLastAccessTime);
  out.mtim = filetime_ns(info.ftLastWriteTime);
  out.ctim = out.mtim;
  FILE_BASIC_INFO basic;
  if (GetFileInformationByHandleEx(h, FileBasicInfo, &basic, sizeof basic))
    out.ctim = ticks_to_ns(static_cast<u64>(basic.ChangeTime.QuadPart));
  return kSuccess;
}

Errno apply_times(HANDLE h, const TimeUpdate& t) {
  FILETIME a = ns_filetime(t.atim), m = ns_filetime(t.mtim);
  if (!SetFileTime(h, nullptr, t.set_atim ? &a : nullptr, t.set_mtim ? &m : nullptr)) return last_error();
  return kSuccess;
}

// Opens a path only to query or change metadata; works for directories.
HANDLE open_meta(const std::wstring& w, DWORD access, bool follow) {
  return CreateFileW(w.c_str(), access, kShareAll, nullptr, OPEN_EXISTING,
                     FILE_FLAG_BACKUP_SEMANTICS | (follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT), nullptr);
}

DWORD attributes(const std::wstring& w) { return GetFileAttributesW(w.c_str()); }

class WinFile final : public File {
 public:
  WinFile(HANDLE h, bool owned) : h_(h), owned_(owned), disk_(GetFileType(h) == FILE_TYPE_DISK) {}
  ~WinFile() override {
    if (owned_ && h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
  }

  Errno read(u8* buf, std::size_t len, std::size_t& n) override {
    n = 0;
    DWORD got = 0;
    const DWORD want = static_cast<DWORD>(std::min<std::size_t>(len, 1u << 30));
    if (!ReadFile(h_, buf, want, &got, nullptr)) {
      const DWORD e = GetLastError();
      // A closed pipe and a read past the end both mean end of file.
      if (e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF) return kSuccess;
      return map_error(e);
    }
    n = got;
    return kSuccess;
  }

  Errno write(const u8* buf, std::size_t len, std::size_t& n) override {
    n = 0;
    while (n < len) {
      DWORD put = 0;
      const DWORD want = static_cast<DWORD>(std::min<std::size_t>(len - n, 1u << 30));
      if (!WriteFile(h_, buf + n, want, &put, nullptr)) return n ? kSuccess : last_error();
      if (put == 0) break;
      n += put;
    }
    return kSuccess;
  }

  Errno pread(u8* buf, std::size_t len, u64 offset, std::size_t& n) override {
    n = 0;
    if (!disk_) return kSpipe;
    // On a synchronous handle a positional read moves the file pointer, so
    // remember it and put it back.
    LARGE_INTEGER zero{}, saved{};
    if (!SetFilePointerEx(h_, zero, &saved, FILE_CURRENT)) return last_error();
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(offset);
    ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
    DWORD got = 0;
    Errno result = kSuccess;
    const DWORD want = static_cast<DWORD>(std::min<std::size_t>(len, 1u << 30));
    if (!ReadFile(h_, buf, want, &got, &ov)) {
      const DWORD e = GetLastError();
      if (e != ERROR_HANDLE_EOF) result = map_error(e);
    }
    n = got;
    SetFilePointerEx(h_, saved, nullptr, FILE_BEGIN);
    return result;
  }

  Errno pwrite(const u8* buf, std::size_t len, u64 offset, std::size_t& n) override {
    n = 0;
    if (!disk_) return kSpipe;
    LARGE_INTEGER zero{}, saved{};
    if (!SetFilePointerEx(h_, zero, &saved, FILE_CURRENT)) return last_error();
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(offset);
    ov.OffsetHigh = static_cast<DWORD>(offset >> 32);
    DWORD put = 0;
    Errno result = kSuccess;
    const DWORD want = static_cast<DWORD>(std::min<std::size_t>(len, 1u << 30));
    if (!WriteFile(h_, buf, want, &put, &ov)) result = last_error();
    n = put;
    SetFilePointerEx(h_, saved, nullptr, FILE_BEGIN);
    return result;
  }

  Errno seek(i64 offset, Whence whence, u64& position) override {
    if (!disk_) return kSpipe;
    LARGE_INTEGER to, now{};
    to.QuadPart = offset;
    const DWORD method = whence == Whence::Set ? FILE_BEGIN : whence == Whence::Cur ? FILE_CURRENT : FILE_END;
    if (!SetFilePointerEx(h_, to, &now, method)) return last_error();
    position = static_cast<u64>(now.QuadPart);
    return kSuccess;
  }

  Errno stat(Stat& out) override {
    out = Stat{};
    if (disk_) return stat_handle(h_, out);
    out.type = is_terminal() ? FileType::CharDevice : FileType::Unknown;
    return kSuccess;
  }

  Errno set_size(u64 size) override {
    if (!disk_) return kInval;
    LARGE_INTEGER zero{}, saved{}, to;
    if (!SetFilePointerEx(h_, zero, &saved, FILE_CURRENT)) return last_error();
    to.QuadPart = static_cast<LONGLONG>(size);
    Errno result = kSuccess;
    if (!SetFilePointerEx(h_, to, nullptr, FILE_BEGIN) || !SetEndOfFile(h_)) result = last_error();
    SetFilePointerEx(h_, saved, nullptr, FILE_BEGIN);
    return result;
  }

  Errno set_times(const TimeUpdate& t) override { return apply_times(h_, t); }

  Errno sync() override {
    if (!disk_) return kSuccess;
    return FlushFileBuffers(h_) ? kSuccess : last_error();
  }

  bool is_terminal() override {
    DWORD mode;
    return GetFileType(h_) == FILE_TYPE_CHAR && GetConsoleMode(h_, &mode);
  }

 private:
  HANDLE h_;
  bool owned_;
  bool disk_;
};

// REPARSE_DATA_BUFFER for symbolic links and mount points (from the DDK;
// not in the SDK headers).
struct ReparseBuffer {
  ULONG tag;
  USHORT data_length;
  USHORT reserved;
  USHORT substitute_offset;
  USHORT substitute_length;
  USHORT print_offset;
  USHORT print_length;
  // symbolic links have a ULONG flags field here; mount points do not
};

}  // namespace

std::unique_ptr<File> standard_stream(int which) {
  const DWORD id = which == 0 ? STD_INPUT_HANDLE : which == 1 ? STD_OUTPUT_HANDLE : STD_ERROR_HANDLE;
  return std::make_unique<WinFile>(GetStdHandle(id), false);
}

Errno open(const std::string& path, const OpenFlags& flags, std::unique_ptr<File>& out) {
  std::wstring w;
  if (!api_path(path, w)) return kIlseq;
  DWORD access = FILE_READ_ATTRIBUTES;
  if (flags.read) access |= GENERIC_READ;
  if (flags.write || flags.truncate) access |= GENERIC_WRITE;
  DWORD disposition = OPEN_EXISTING;
  if (flags.create && flags.exclusive) disposition = CREATE_NEW;
  else if (flags.create && flags.truncate) disposition = CREATE_ALWAYS;
  else if (flags.create) disposition = OPEN_ALWAYS;
  else if (flags.truncate) disposition = TRUNCATE_EXISTING;
  const HANDLE h = CreateFileW(w.c_str(), access, kShareAll, nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) return last_error();
  out = std::make_unique<WinFile>(h, true);
  return kSuccess;
}

Errno stat(const std::string& path, bool follow, Stat& out) {
  std::wstring w;
  if (!api_path(path, w)) return kIlseq;
  const HANDLE h = open_meta(w, FILE_READ_ATTRIBUTES, follow);
  if (h == INVALID_HANDLE_VALUE) return last_error();
  const Errno e = stat_handle(h, out);
  CloseHandle(h);
  return e;
}

Errno set_times(const std::string& path, bool follow, const TimeUpdate& t) {
  std::wstring w;
  if (!api_path(path, w)) return kIlseq;
  const HANDLE h = open_meta(w, FILE_WRITE_ATTRIBUTES, follow);
  if (h == INVALID_HANDLE_VALUE) return last_error();
  const Errno e = apply_times(h, t);
  CloseHandle(h);
  return e;
}

Errno make_directory(const std::string& path) {
  std::wstring w;
  if (!api_path(path, w)) return kIlseq;
  return CreateDirectoryW(w.c_str(), nullptr) ? kSuccess : last_error();
}

Errno remove_directory(const std::string& path) {
  std::wstring w;
  if (!api_path(path, w)) return kIlseq;
  if (RemoveDirectoryW(w.c_str())) return kSuccess;
  return last_error();
}

Errno remove_file(const std::string& path) {
  std::wstring w;
  if (!api_path(path, w)) return kIlseq;
  const DWORD attrs = attributes(w);
  if (attrs == INVALID_FILE_ATTRIBUTES) return last_error();
  if (attrs & FILE_ATTRIBUTE_DIRECTORY) {
    // A symbolic link to a directory is itself a directory entry on Windows
    // and is removed as one; a real directory is not a file.
    if (!(attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return kIsdir;
    return RemoveDirectoryW(w.c_str()) ? kSuccess : last_error();
  }
  if (DeleteFileW(w.c_str())) return kSuccess;
  if (GetLastError() == ERROR_ACCESS_DENIED && (attrs & FILE_ATTRIBUTE_READONLY)) {
    // POSIX unlink does not care about the file's own write permission.
    SetFileAttributesW(w.c_str(), attrs & ~static_cast<DWORD>(FILE_ATTRIBUTE_READONLY));
    if (DeleteFileW(w.c_str())) return kSuccess;
  }
  return last_error();
}

Errno rename(const std::string& from, const std::string& to) {
  std::wstring wf, wt;
  if (!api_path(from, wf) || !api_path(to, wt)) return kIlseq;
  const DWORD fa = attributes(wf);
  if (fa == INVALID_FILE_ATTRIBUTES) return last_error();
  const DWORD ta = attributes(wt);
  if (ta != INVALID_FILE_ATTRIBUTES) {
    const bool from_dir = fa & FILE_ATTRIBUTE_DIRECTORY, to_dir = ta & FILE_ATTRIBUTE_DIRECTORY;
    if (from_dir && !to_dir) return kNotdir;
    if (!from_dir && to_dir) return kIsdir;
    // POSIX lets a directory replace an empty directory; MoveFileEx does not.
    if (from_dir && to_dir && !RemoveDirectoryW(wt.c_str())) return last_error();
  }
  return MoveFileExW(wf.c_str(), wt.c_str(), MOVEFILE_REPLACE_EXISTING) ? kSuccess : last_error();
}

Errno read_directory(const std::string& path, std::vector<DirEntry>& out) {
  out.clear();
  std::wstring w;
  if (!api_path(path, w)) return kIlseq;
  w += L"\\*";
  WIN32_FIND_DATAW fd;
  const HANDLE h = FindFirstFileExW(w.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
  if (h == INVALID_HANDLE_VALUE) return last_error();
  do {
    const std::wstring_view name(fd.cFileName);
    if (name == L"." || name == L"..") continue;
    DirEntry e;
    e.name = to_utf8(name.data(), name.size());
    e.type = type_of(fd.dwFileAttributes, fd.dwReserved0);
    out.push_back(std::move(e));
  } while (FindNextFileW(h, &fd));
  const DWORD err = GetLastError();
  FindClose(h);
  return err == ERROR_NO_MORE_FILES ? kSuccess : map_error(err);
}

Errno read_link(const std::string& path, std::string& target) {
  std::wstring w;
  if (!api_path(path, w)) return kIlseq;
  const HANDLE h = open_meta(w, FILE_READ_ATTRIBUTES, false);
  if (h == INVALID_HANDLE_VALUE) return last_error();
  alignas(8) u8 buf[MAXIMUM_REPARSE_DATA_BUFFER_SIZE];
  DWORD got = 0;
  const BOOL ok = DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, nullptr, 0, buf, sizeof buf, &got, nullptr);
  const DWORD err = GetLastError();
  CloseHandle(h);
  if (!ok) return map_error(err);
  ReparseBuffer rb;
  std::memcpy(&rb, buf, sizeof rb);
  if (rb.tag != kTagSymlink && rb.tag != kTagMountPoint) return kInval;
  // The path buffer follows the header (and the flags word for symlinks).
  const std::size_t names = sizeof(ReparseBuffer) + (rb.tag == kTagSymlink ? sizeof(ULONG) : 0);
  if (names + rb.print_offset + rb.print_length > got) return kIo;
  std::wstring wide(rb.print_length / sizeof(wchar_t), L'\0');
  std::memcpy(wide.data(), buf + names + rb.print_offset, rb.print_length);
  target = to_utf8(wide.data(), wide.size());
  std::replace(target.begin(), target.end(), '\\', '/');
  return kSuccess;
}

Errno make_symlink(const std::string& target, const std::string& path) {
  std::wstring wp, wt;
  if (!api_path(path, wp)) return kIlseq;
  std::string native = target;
  std::replace(native.begin(), native.end(), '/', '\\');
  if (!to_wide(native, wt)) return kIlseq;
  // Windows needs to know whether the link is to a directory. Resolve the
  // target relative to the link's own directory to find out.
  DWORD flags = 0x2;  // SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
  const std::size_t slash = path.find_last_of('\\');
  if (slash != std::string::npos) {
    std::wstring probe;
    if (api_path(path.substr(0, slash + 1) + native, probe)) {
      const DWORD attrs = attributes(probe);
      if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) flags |= SYMBOLIC_LINK_FLAG_DIRECTORY;
    }
  }
  if (CreateSymbolicLinkW(wp.c_str(), wt.c_str(), flags)) return kSuccess;
  return last_error();
}

Errno make_hard_link(const std::string& existing, const std::string& path) {
  std::wstring we, wp;
  if (!api_path(existing, we) || !api_path(path, wp)) return kIlseq;
  return CreateHardLinkW(wp.c_str(), we.c_str(), nullptr) ? kSuccess : last_error();
}

bool canonical_directory(const std::string& given, std::string& out) {
  std::wstring w;
  if (!to_wide(given, w) || w.empty()) return false;
  wchar_t full[32768];
  const DWORD n = GetFullPathNameW(w.c_str(), 32768, full, nullptr);
  if (n == 0 || n >= 32768) return false;
  std::wstring f(full, n);
  while (f.size() > 3 && f.back() == L'\\') f.pop_back();
  const DWORD attrs = GetFileAttributesW(f.c_str());
  if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) return false;
  out = to_utf8(f.data(), f.size());
  if (out.size() == 3 && out[2] == '\\') out.pop_back();  // "C:\" -> "C:" so that joining adds one separator
  return true;
}

char separator() { return '\\'; }

bool unsafe_component(const std::string& c) {
  if (c.empty()) return true;
  for (const char ch : c) {
    const unsigned char u = static_cast<unsigned char>(ch);
    if (u < 0x20) return true;
    switch (ch) {
      case '\\': case ':': case '*': case '?': case '"': case '<': case '>': case '|': return true;
      default: break;
    }
  }
  // Win32 silently strips trailing dots and spaces, so "name." would alias "name".
  if (c.back() == '.' || c.back() == ' ') return true;
  // Device names are reserved with or without an extension: NUL, nul.txt, COM1.log ...
  std::string stem = c.substr(0, c.find('.'));
  while (!stem.empty() && stem.back() == ' ') stem.pop_back();
  for (char& ch : stem) ch = static_cast<char>(ch >= 'a' && ch <= 'z' ? ch - 32 : ch);
  static const char* const reserved[] = {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"};
  for (const char* r : reserved)
    if (stem == r) return true;
  if (stem.size() == 4 && (stem.compare(0, 3, "COM") == 0 || stem.compare(0, 3, "LPT") == 0) && stem[3] >= '0' &&
      stem[3] <= '9')
    return true;
  return false;
}

}  // namespace pendulum::hostfs

#endif  // _WIN32
