#include "wasi/wasi.h"

#include "runtime/planted.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <random>
#include <thread>

namespace pendulum {

using namespace hostfs;

// ---------------------------------------------------------------------------
// Host services
// ---------------------------------------------------------------------------

u64 WasiHost::realtime_ns() {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

u64 WasiHost::monotonic_ns() {
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
}

void WasiHost::random_bytes(u8* buf, std::size_t len) {
  static std::random_device device;  // the operating system's generator
  std::size_t i = 0;
  while (i < len) {
    const unsigned int word = device();
    for (std::size_t k = 0; k < sizeof word && i < len; ++k) buf[i++] = static_cast<u8>(word >> (8 * k));
  }
}

void DeterministicWasiHost::adjust_stat(hostfs::Stat& s) {
  const auto [it, added] = file_numbers_.try_emplace({s.dev, s.ino}, next_file_number_);
  if (added) ++next_file_number_;
  s.dev = 1;
  s.ino = it->second;
  s.atim = s.mtim = s.ctim = kEpochNs;
  using hostfs::FileType;
  if (s.type == FileType::Directory) {
    // A directory's size and link count are the file system's bookkeeping,
    // not its contents: NTFS says 0 bytes and 1 link, ext4 4,096 bytes and
    // 2 plus the number of subdirectories, Emscripten's in-memory file
    // system 4,096 and 1.
    if (!planted::deterministic_dir_metadata_passthrough) {
      s.size = kDirectorySize;
      s.nlink = kDirectoryLinks;
    }
  } else if (s.type != FileType::Regular && s.type != FileType::Symlink) {
    // What the host reports for a pipe or a terminal (bytes waiting, link
    // counts) depends on the moment and on who started the program.
    s.size = 0;
    s.nlink = 1;
  }
}

void DeterministicWasiHost::adjust_listing(std::vector<hostfs::DirEntry>& entries) {
  // NTFS lists a directory in its own collation order, ext4 in hash order,
  // Emscripten's in-memory file system in the order of creation.
  std::sort(entries.begin(), entries.end(),
            [](const hostfs::DirEntry& a, const hostfs::DirEntry& b) { return a.name < b.name; });
  // The host's own numbers (POSIX readdir gives them) are replaced, as
  // fd_readdir returns each entry, by the numbers adjust_stat gives.
  for (hostfs::DirEntry& e : entries) e.ino = 0;
}

void DeterministicWasiHost::random_bytes(u8* buf, std::size_t len) {
  for (std::size_t i = 0; i < len; ++i) {
    // splitmix64, one byte per step.
    u64 z = (random_state_ += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    buf[i] = static_cast<u8>((z ^ (z >> 31)) >> 24);
  }
}

void WasiHost::sleep_ns(u64 ns) { std::this_thread::sleep_for(std::chrono::nanoseconds(ns)); }

namespace {

// ---------------------------------------------------------------------------
// Constants of the preview 1 ABI
// ---------------------------------------------------------------------------

constexpr u16 kFdflagAppend = 1;
constexpr u16 kOflagCreat = 1, kOflagDirectory = 2, kOflagExcl = 4, kOflagTrunc = 8;
constexpr u32 kLookupSymlinkFollow = 1;
constexpr u16 kFstAtim = 1, kFstAtimNow = 2, kFstMtim = 4, kFstMtimNow = 8;

constexpr u64 bit(unsigned n) { return static_cast<u64>(1) << n; }
constexpr u64 kRightFdRead = bit(1), kRightFdSeek = bit(2), kRightFdTell = bit(5), kRightFdWrite = bit(6);
constexpr u64 kRightPathFilestatSetSize = bit(19);
constexpr u64 kRightsAll = bit(30) - 1;
// datasync, read, seek, fdstat_set_flags, sync, tell, write, advise, allocate,
// filestat_get, filestat_set_size, filestat_set_times, poll_fd_readwrite
constexpr u64 kRightsFile = bit(0) | bit(1) | bit(2) | bit(3) | bit(4) | bit(5) | bit(6) | bit(7) | bit(8) | bit(21) |
                            bit(22) | bit(23) | bit(27);
// Everything except the rights that only make sense on an open file.
constexpr u64 kRightsDir = kRightsAll & ~(bit(1) | bit(2) | bit(5) | bit(6) | bit(8) | bit(22));

constexpr int kSymlinkBudget = 40;
constexpr u32 kMaxFds = 1 << 16;
constexpr u32 kMaxIoChunk = 1 << 20;  // bytes moved per host call

// ---------------------------------------------------------------------------
// Guest memory: every access is bounds-checked, and every write obtains its
// pointer from Memory::write_ptr.
// ---------------------------------------------------------------------------

class GuestMemory {
 public:
  explicit GuestMemory(Memory* m) : m_(m) {}

  const u8* read_span(u32 addr, u32 len) const {
    return m_ && m_->in_bounds(addr, len) ? m_->read_ptr(addr) : nullptr;
  }
  u8* write_span(u32 addr, u32 len) const {
    return m_ && m_->in_bounds(addr, len) ? m_->write_ptr(addr, len) : nullptr;
  }
  template <class T>
  bool get(u32 addr, T& out) const {
    const u8* p = read_span(addr, sizeof(T));
    if (!p) return false;
    std::memcpy(&out, p, sizeof(T));
    return true;
  }
  template <class T>
  bool put(u32 addr, T value) const {
    u8* p = write_span(addr, sizeof(T));
    if (!p) return false;
    std::memcpy(p, &value, sizeof(T));
    return true;
  }
  bool put_bytes(u32 addr, const void* src, u32 len) const {
    u8* p = write_span(addr, len);
    if (!p) return false;
    if (len) std::memcpy(p, src, len);
    return true;
  }
  bool get_string(u32 addr, u32 len, std::string& out) const {
    const u8* p = read_span(addr, len);
    if (!p) return false;
    out.assign(reinterpret_cast<const char*>(p), len);
    return true;
  }

 private:
  Memory* m_;
};

struct Iovec {
  u32 buf;
  u32 len;
};

bool read_iovecs(const GuestMemory& mem, u32 addr, u32 count, std::vector<Iovec>& out) {
  out.clear();
  if (count > 4096) count = 4096;
  for (u32 i = 0; i < count; ++i) {
    Iovec v;
    if (!mem.get(addr + i * 8, v.buf) || !mem.get(addr + i * 8 + 4, v.len)) return false;
    out.push_back(v);
  }
  return true;
}

u8 filetype_code(FileType t) { return static_cast<u8>(t); }

// A standard stream as a pipe, whatever it is on the host (a terminal, a
// file, a pipe): for a host that wants every run to see the same thing
// (WasiHost::streams_as_pipes). Standard input can only be read and the
// output streams only written, nothing can seek, and the metadata is that
// of a pipe. The browser build's streams behave the same way
// (web/src/pendulum_web.cpp).
class PipeStream final : public File {
 public:
  PipeStream(std::unique_ptr<File> inner, bool input) : inner_(std::move(inner)), input_(input) {}
  Errno read(u8* buf, std::size_t len, std::size_t& n) override {
    n = 0;
    return input_ ? inner_->read(buf, len, n) : kBadf;
  }
  Errno write(const u8* buf, std::size_t len, std::size_t& n) override {
    n = 0;
    return input_ ? kBadf : inner_->write(buf, len, n);
  }
  Errno pread(u8*, std::size_t, u64, std::size_t& n) override {
    n = 0;
    return kSpipe;
  }
  Errno pwrite(const u8*, std::size_t, u64, std::size_t& n) override {
    n = 0;
    return kSpipe;
  }
  Errno seek(i64, Whence, u64&) override { return kSpipe; }
  Errno stat(Stat& out) override {
    out = Stat{};
    out.type = FileType::Unknown;  // WASI has no type for a pipe
    return kSuccess;
  }
  Errno set_size(u64) override { return kSpipe; }
  Errno set_times(const TimeUpdate&) override { return kSuccess; }
  Errno sync() override { return kSuccess; }
  bool is_terminal() override { return false; }

 private:
  std::unique_ptr<File> inner_;
  bool input_;
};

}  // namespace

// ---------------------------------------------------------------------------
// The calls. A struct of static functions with access to Wasi's internals;
// each returns a WASI errno and receives its arguments as raw values.
// ---------------------------------------------------------------------------

struct WasiCalls {
  Wasi& w;
  GuestMemory mem;
  HostContext& cx;

  WasiState& st() const { return w.state_; }

  // ---- descriptor table ----
  WasiFd* fd(u32 n) const {
    if (n >= st().fds.size() || !st().fds[n]) return nullptr;
    return &*st().fds[n];
  }

  Errno allocate_fd(WasiFd entry, u32& out) const {
    auto& fds = st().fds;
    for (u32 i = 0; i < fds.size(); ++i) {
      if (!fds[i]) {
        fds[i] = std::move(entry);
        out = i;
        return kSuccess;
      }
    }
    if (fds.size() >= kMaxFds) return static_cast<Errno>(33);  // EMFILE
    fds.emplace_back(std::move(entry));
    out = static_cast<u32>(fds.size() - 1);
    return kSuccess;
  }

  // ---- path resolution ----
  struct Resolved {
    u32 preopen = 0;
    std::vector<std::string> comps;  // below the pre-open root
    std::string host;                // absolute host path
    bool trailing_slash = false;
  };

  // Roots are stored without a trailing separator ("C:", "" for "/",
  // "/home/x"), so that joining is uniform; the root itself needs one back.
  std::string host_path(u32 preopen, const std::vector<std::string>& comps) const {
    std::string p = st().preopen_roots[preopen];
    if (comps.empty() && (p.empty() || (p.size() == 2 && p[1] == ':'))) p += separator();
    for (const std::string& c : comps) {
      p += separator();
      p += c;
    }
    return p;
  }

  // Resolves `path` relative to directory descriptor `dir`, staying inside
  // its pre-open. With `follow_final`, a symbolic link as the last component
  // is followed too; intermediate links always are.
  Errno resolve(const WasiFd& dir, const std::string& path, bool follow_final, Resolved& out) const {
    if (dir.kind != WasiFd::Kind::Directory) return kNotdir;
    if (path.empty()) return kNoent;
    if (path.find('\0') != std::string::npos) return kIlseq;
    if (path[0] == '/') return kPerm;  // absolute paths cannot be confined to the pre-open

    out.preopen = dir.preopen;
    out.comps = dir.rel;
    out.trailing_slash = path.back() == '/';
    // The sandbox is the directory the path is relative to, not merely the
    // pre-open it came from: ".." may never climb above `dir` itself.
    const std::size_t floor = dir.rel.size();

    // Components still to be processed, last one first.
    std::vector<std::string> todo;
    auto push_path = [&todo](const std::string& p) {
      std::vector<std::string> parts;
      std::size_t start = 0;
      while (start <= p.size()) {
        const std::size_t slash = p.find('/', start);
        const std::size_t end = slash == std::string::npos ? p.size() : slash;
        if (end > start) parts.push_back(p.substr(start, end - start));
        if (slash == std::string::npos) break;
        start = slash + 1;
      }
      for (std::size_t i = parts.size(); i-- > 0;) todo.push_back(std::move(parts[i]));
    };
    push_path(path);

    int budget = kSymlinkBudget;
    while (!todo.empty()) {
      const std::string comp = std::move(todo.back());
      todo.pop_back();
      if (comp == ".") continue;
      if (comp == "..") {
        if (out.comps.size() <= floor) return kPerm;  // would leave the directory
        out.comps.pop_back();
        continue;
      }
      // A component the host would interpret specially (a drive, a device,
      // a backslash) names nothing inside the sandbox.
      if (unsafe_component(comp)) return kNoent;
      out.comps.push_back(comp);
      const bool last = todo.empty();
      if (last && !follow_final) break;
      Stat s;
      const Errno e = stat(host_path(out.preopen, out.comps), false, s);
      if (e != kSuccess) {
        if (last) break;  // a missing final component is the caller's business
        return e == kNoent ? kNoent : e;
      }
      if (s.type == FileType::Symlink) {
        if (--budget < 0) return kLoop;
        std::string target;
        if (const Errno le = read_link(host_path(out.preopen, out.comps), target); le != kSuccess) return le;
        if (target.empty()) return kNoent;
        if (target[0] == '/' || target.find(':') != std::string::npos) return kPerm;  // absolute: outside the sandbox
        out.comps.pop_back();  // the link is replaced by what it points to
        if (target.back() == '/' && last) out.trailing_slash = true;
        push_path(target);
      } else if (!last && s.type != FileType::Directory) {
        return kNotdir;
      }
    }
    out.host = host_path(out.preopen, out.comps);
    return kSuccess;
  }

  Errno resolve_at(u32 dirfd, u32 path_ptr, u32 path_len, bool follow_final, Resolved& out) const {
    const WasiFd* dir = fd(dirfd);
    if (!dir) return kBadf;
    std::string path;
    if (!mem.get_string(path_ptr, path_len, path)) return kFault;
    return resolve(*dir, path, follow_final, out);
  }

  // ---- helpers ----
  bool write_filestat(u32 addr, Stat s) const {
    u8 buf[64] = {};
    w.host_->adjust_stat(s);
    std::memcpy(buf + 0, &s.dev, 8);
    std::memcpy(buf + 8, &s.ino, 8);
    buf[16] = filetype_code(s.type);
    std::memcpy(buf + 24, &s.nlink, 8);
    std::memcpy(buf + 32, &s.size, 8);
    std::memcpy(buf + 40, &s.atim, 8);
    std::memcpy(buf + 48, &s.mtim, 8);
    std::memcpy(buf + 56, &s.ctim, 8);
    return mem.put_bytes(addr, buf, sizeof buf);
  }

  Errno time_update(u64 atim, u64 mtim, u32 flags, TimeUpdate& t) const {
    if ((flags & kFstAtim) && (flags & kFstAtimNow)) return kInval;
    if ((flags & kFstMtim) && (flags & kFstMtimNow)) return kInval;
    if (flags & ~static_cast<u32>(kFstAtim | kFstAtimNow | kFstMtim | kFstMtimNow)) return kInval;
    const u64 now = (flags & (kFstAtimNow | kFstMtimNow)) ? w.host_->realtime_ns() : 0;
    t.set_atim = flags & (kFstAtim | kFstAtimNow);
    t.set_mtim = flags & (kFstMtim | kFstMtimNow);
    t.atim = (flags & kFstAtimNow) ? now : atim;
    t.mtim = (flags & kFstMtimNow) ? now : mtim;
    return kSuccess;
  }

  // ---- arguments and environment ----
  Errno strings_sizes(const std::vector<std::string>& v, u32 count_ptr, u32 size_ptr) const {
    u32 bytes = 0;
    for (const std::string& s : v) bytes += static_cast<u32>(s.size()) + 1;
    if (!mem.put(count_ptr, static_cast<u32>(v.size())) || !mem.put(size_ptr, bytes)) return kFault;
    return kSuccess;
  }
  Errno strings_get(const std::vector<std::string>& v, u32 ptrs, u32 buf) const {
    for (const std::string& s : v) {
      if (!mem.put(ptrs, buf)) return kFault;
      if (!mem.put_bytes(buf, s.c_str(), static_cast<u32>(s.size()) + 1)) return kFault;
      ptrs += 4;
      buf += static_cast<u32>(s.size()) + 1;
    }
    return kSuccess;
  }

  // ---- clocks ----
  Errno clock_now(u32 id, u64& ns) const {
    switch (id) {
      case 0: ns = w.host_->realtime_ns(); return kSuccess;
      case 1: ns = w.host_->monotonic_ns(); return kSuccess;
      case 2:
      case 3: return kNotsup;  // process and thread CPU time are not provided
      default: return kInval;
    }
  }
  Errno clock_res_get(u32 id, u32 out) const {
    u64 dummy;
    if (const Errno e = clock_now(id, dummy); e != kSuccess) return e;
    // Reported as 1 microsecond: a conservative statement about the host clocks.
    return mem.put(out, static_cast<u64>(1000)) ? kSuccess : kFault;
  }
  Errno clock_time_get(u32 id, u32 out) const {
    u64 ns = 0;
    if (const Errno e = clock_now(id, ns); e != kSuccess) return e;
    return mem.put(out, ns) ? kSuccess : kFault;
  }

  // ---- descriptor operations ----
  Errno fd_close(u32 n) const {
    if (!fd(n)) return kBadf;
    st().fds[n].reset();
    return kSuccess;
  }

  Errno fd_fdstat_get(u32 n, u32 out) const {
    WasiFd* f = fd(n);
    if (!f) return kBadf;
    FileType type = FileType::Regular;
    u64 base = f->rights_base;
    if (f->kind == WasiFd::Kind::Directory) {
      type = FileType::Directory;
    } else if (f->kind == WasiFd::Kind::Stream) {
      Stat s;
      f->file->stat(s);
      type = s.type;
      // libc recognises a terminal as a character device that cannot seek.
      if (type == FileType::CharDevice) base &= ~(kRightFdSeek | kRightFdTell);
    }
    u8 buf[24] = {};
    buf[0] = filetype_code(type);
    std::memcpy(buf + 2, &f->fdflags, 2);
    std::memcpy(buf + 8, &base, 8);
    std::memcpy(buf + 16, &f->rights_inheriting, 8);
    return mem.put_bytes(out, buf, sizeof buf) ? kSuccess : kFault;
  }

  Errno fd_fdstat_set_flags(u32 n, u32 flags) const {
    WasiFd* f = fd(n);
    if (!f) return kBadf;
    if (flags & ~0x1Fu) return kInval;
    f->fdflags = static_cast<u16>(flags);
    return kSuccess;
  }

  Errno fd_fdstat_set_rights(u32 n, u64 base, u64 inheriting) const {
    WasiFd* f = fd(n);
    if (!f) return kBadf;
    // Rights can only be dropped, never added.
    if ((base & ~f->rights_base) || (inheriting & ~f->rights_inheriting)) return kNotcapable;
    f->rights_base = base;
    f->rights_inheriting = inheriting;
    return kSuccess;
  }

  Errno fd_filestat_get(u32 n, u32 out) const {
    WasiFd* f = fd(n);
    if (!f) return kBadf;
    Stat s;
    const Errno e = f->kind == WasiFd::Kind::Directory ? stat(f->host_path, true, s) : f->file->stat(s);
    if (e != kSuccess) return e;
    return write_filestat(out, s) ? kSuccess : kFault;
  }

  Errno fd_filestat_set_size(u32 n, u64 size) const {
    WasiFd* f = fd(n);
    if (!f) return kBadf;
    if (f->kind != WasiFd::Kind::File) return kBadf;
    if (!(f->rights_base & kRightFdWrite)) return kBadf;
    return f->file->set_size(size);
  }

  Errno fd_filestat_set_times(u32 n, u64 atim, u64 mtim, u32 flags) const {
    WasiFd* f = fd(n);
    if (!f) return kBadf;
    TimeUpdate t;
    if (const Errno e = time_update(atim, mtim, flags, t); e != kSuccess) return e;
    if (!f->host_path.empty()) return set_times(f->host_path, true, t);
    return f->file->set_times(t);
  }

  // Shared by fd_read, fd_pread, fd_write and fd_pwrite.
  Errno transfer(u32 n, u32 iovs, u32 iovs_len, bool writing, bool positional, u64 offset, u32 count_out) const {
    WasiFd* f = fd(n);
    if (!f) return kBadf;
    if (f->kind == WasiFd::Kind::Directory) return writing ? kBadf : kIsdir;
    if (!(f->rights_base & (writing ? kRightFdWrite : kRightFdRead))) return kBadf;
    std::vector<Iovec> vecs;
    if (!read_iovecs(mem, iovs, iovs_len, vecs)) return kFault;
    // Validate every buffer before moving any data.
    for (const Iovec& v : vecs)
      if (!mem.read_span(v.buf, v.len)) return kFault;
    if (writing && !positional && (f->fdflags & kFdflagAppend) && f->kind == WasiFd::Kind::File) {
      u64 pos;
      f->file->seek(0, Whence::End, pos);
    }
    u64 total = 0;
    for (const Iovec& v : vecs) {
      u32 done = 0;
      while (done < v.len) {
        const u32 chunk = std::min(v.len - done, kMaxIoChunk);
        std::size_t moved = 0;
        Errno e;
        if (writing) {
          const u8* src = mem.read_span(v.buf + done, chunk);
          e = positional ? f->file->pwrite(src, chunk, offset + total, moved) : f->file->write(src, chunk, moved);
        } else {
          u8* dst = mem.write_span(v.buf + done, chunk);
          e = positional ? f->file->pread(dst, chunk, offset + total, moved) : f->file->read(dst, chunk, moved);
        }
        if (e != kSuccess) {
          if (total == 0) return e;
          goto finished;  // report what was moved before the error
        }
        done += static_cast<u32>(moved);
        total += moved;
        if (moved < chunk) goto finished;  // short read or write: stop here
      }
    }
  finished:
    return mem.put(count_out, static_cast<u32>(total)) ? kSuccess : kFault;
  }

  Errno fd_seek(u32 n, i64 offset, u32 whence, u32 out) const {
    WasiFd* f = fd(n);
    if (!f) return kBadf;
    if (f->kind == WasiFd::Kind::Directory) return kBadf;
    if (whence > 2) return kInval;
    u64 pos = 0;
    if (const Errno e = f->file->seek(offset, static_cast<Whence>(whence), pos); e != kSuccess) return e;
    return mem.put(out, pos) ? kSuccess : kFault;
  }

  Errno fd_sync(u32 n) const {
    WasiFd* f = fd(n);
    if (!f) return kBadf;
    return f->kind == WasiFd::Kind::Directory ? kSuccess : f->file->sync();
  }

  Errno fd_advise(u32 n, u32 advice) const {
    WasiFd* f = fd(n);
    if (!f) return kBadf;
    if (advice > 5) return kInval;
    return f->kind == WasiFd::Kind::File ? kSuccess : kBadf;
  }

  Errno fd_allocate(u32 n) const {
    const WasiFd* f = fd(n);
    if (!f || f->kind != WasiFd::Kind::File) return kBadf;
    return kNotsup;  // preallocation is not offered
  }

  Errno fd_prestat_get(u32 n, u32 out) const {
    WasiFd* f = fd(n);
    if (!f || !f->is_preopen) return kBadf;
    u8 buf[8] = {};  // tag 0: directory
    const u32 len = static_cast<u32>(f->guest_name.size());
    std::memcpy(buf + 4, &len, 4);
    return mem.put_bytes(out, buf, sizeof buf) ? kSuccess : kFault;
  }

  Errno fd_prestat_dir_name(u32 n, u32 path, u32 path_len) const {
    WasiFd* f = fd(n);
    if (!f || !f->is_preopen) return kBadf;
    if (path_len < f->guest_name.size()) return kNametoolong;
    return mem.put_bytes(path, f->guest_name.data(), static_cast<u32>(f->guest_name.size())) ? kSuccess : kFault;
  }

  Errno fd_renumber(u32 from, u32 to) const {
    if (!fd(from) || !fd(to)) return kBadf;
    if (from == to) return kSuccess;
    st().fds[to] = std::move(st().fds[from]);
    st().fds[from].reset();
    return kSuccess;
  }

  Errno fd_readdir(u32 n, u32 buf, u32 buf_len, u64 cookie, u32 used_out) const {
    WasiFd* f = fd(n);
    if (!f) return kBadf;
    if (f->kind != WasiFd::Kind::Directory) return kNotdir;
    if (!mem.write_span(buf, buf_len)) return kFault;
    if (cookie == 0 || !f->listing_valid) {
      // A fresh listing: "." and ".." first, then the host's entries.
      std::vector<DirEntry> entries;
      if (const Errno e = read_directory(f->host_path, entries); e != kSuccess) return e;
      w.host_->adjust_listing(entries);
      f->listing.clear();
      f->listing.push_back(DirEntry{".", FileType::Directory, 0});
      f->listing.push_back(DirEntry{"..", FileType::Directory, 0});
      for (DirEntry& e : entries) f->listing.push_back(std::move(e));
      f->listing_valid = true;
    }
    u32 used = 0;
    for (u64 i = cookie; i < f->listing.size() && used < buf_len; ++i) {
      DirEntry& e = f->listing[static_cast<std::size_t>(i)];
      if (e.ino == 0) {
        // Inode numbers are looked up only for entries that are returned.
        Stat s;
        const std::string p = e.name == "." ? f->host_path : e.name == ".." ? std::string() : f->host_path + separator() + e.name;
        if (!p.empty() && stat(p, false, s) == kSuccess) {
          w.host_->adjust_stat(s);
          e.ino = s.ino;
        }
      }
      u8 head[24] = {};
      const u64 next = i + 1;
      const u32 namlen = static_cast<u32>(e.name.size());
      std::memcpy(head + 0, &next, 8);
      std::memcpy(head + 8, &e.ino, 8);
      std::memcpy(head + 16, &namlen, 4);
      head[20] = filetype_code(e.type);
      // An entry that does not fit is truncated; a full buffer tells the
      // guest to call again.
      const u32 n_head = std::min<u32>(24, buf_len - used);
      mem.put_bytes(buf + used, head, n_head);
      used += n_head;
      const u32 n_name = std::min<u32>(namlen, buf_len - used);
      mem.put_bytes(buf + used, e.name.data(), n_name);
      used += n_name;
    }
    return mem.put(used_out, used) ? kSuccess : kFault;
  }

  // ---- path operations ----
  Errno path_create_directory(u32 dirfd, u32 path, u32 len) const {
    Resolved r;
    if (const Errno e = resolve_at(dirfd, path, len, false, r); e != kSuccess) return e;
    if (r.comps.empty()) return kExist;
    return make_directory(r.host);
  }

  Errno path_filestat_get(u32 dirfd, u32 flags, u32 path, u32 len, u32 out) const {
    Resolved r;
    if (const Errno e = resolve_at(dirfd, path, len, flags & kLookupSymlinkFollow, r); e != kSuccess) return e;
    Stat s;
    if (const Errno e = stat(r.host, false, s); e != kSuccess) return e;
    if (r.trailing_slash && s.type != FileType::Directory) return kNotdir;
    return write_filestat(out, s) ? kSuccess : kFault;
  }

  Errno path_filestat_set_times(u32 dirfd, u32 flags, u32 path, u32 len, u64 atim, u64 mtim, u32 fst) const {
    Resolved r;
    if (const Errno e = resolve_at(dirfd, path, len, flags & kLookupSymlinkFollow, r); e != kSuccess) return e;
    TimeUpdate t;
    if (const Errno e = time_update(atim, mtim, fst, t); e != kSuccess) return e;
    return set_times(r.host, false, t);
  }

  Errno path_link(u32 old_fd, u32 old_flags, u32 old_path, u32 old_len, u32 new_fd, u32 new_path, u32 new_len) const {
    if (old_flags & kLookupSymlinkFollow) return kInval;
    Resolved from, to;
    if (const Errno e = resolve_at(old_fd, old_path, old_len, false, from); e != kSuccess) return e;
    if (const Errno e = resolve_at(new_fd, new_path, new_len, false, to); e != kSuccess) return e;
    if (from.trailing_slash || to.trailing_slash) return kNoent;
    Stat s;
    if (const Errno e = stat(from.host, false, s); e != kSuccess) return e;
    if (s.type == FileType::Directory) return kPerm;
    return make_hard_link(from.host, to.host);
  }

  Errno path_open(u32 dirfd, u32 dirflags, u32 path, u32 len, u32 oflags, u64 rights_base, u64 rights_inheriting,
                  u32 fdflags, u32 fd_out) const {
    Resolved r;
    if (const Errno e = resolve_at(dirfd, path, len, dirflags & kLookupSymlinkFollow, r); e != kSuccess) return e;
    const WasiFd* dir = fd(dirfd);
    // Truncating through a directory needs that directory's right to resize files.
    if ((oflags & kOflagTrunc) && !(dir->rights_base & kRightPathFilestatSetSize)) return kNotcapable;
    const bool want_write = rights_base & kRightFdWrite;
    const bool want_read = (rights_base & kRightFdRead) || !want_write;

    Stat s;
    const Errno se = stat(r.host, false, s);
    if (se != kSuccess && se != kNoent) return se;
    const bool exists = se == kSuccess;

    WasiFd entry;
    entry.preopen = r.preopen;
    entry.host_path = r.host;
    entry.fdflags = static_cast<u16>(fdflags & 0x1F);

    if (exists && s.type == FileType::Symlink) return kLoop;  // not following, and the last component is a link
    if (exists && s.type == FileType::Directory) {
      if ((oflags & kOflagCreat) && (oflags & kOflagExcl)) return kExist;
      if ((oflags & kOflagTrunc) || want_write) return kIsdir;
      entry.kind = WasiFd::Kind::Directory;
      entry.rel = r.comps;
      entry.rights_base = kRightsDir & dir->rights_inheriting;
      entry.rights_inheriting = dir->rights_inheriting;
    } else {
      if (oflags & kOflagDirectory) return exists ? kNotdir : ((oflags & kOflagCreat) ? kInval : kNoent);
      if (r.trailing_slash) return exists ? kNotdir : kNoent;
      if (!exists && !(oflags & kOflagCreat)) return kNoent;
      OpenFlags of;
      of.read = want_read;
      of.write = want_write || (fdflags & kFdflagAppend);
      of.create = oflags & kOflagCreat;
      of.exclusive = oflags & kOflagExcl;
      of.truncate = oflags & kOflagTrunc;
      std::unique_ptr<File> file;
      if (const Errno e = open(r.host, of, file); e != kSuccess) return e;
      entry.kind = WasiFd::Kind::File;
      entry.file = std::move(file);
      u64 rights = kRightsFile;
      if (!of.read) rights &= ~kRightFdRead;
      if (!of.write) rights &= ~kRightFdWrite;
      entry.rights_base = rights;
      entry.rights_inheriting = rights_inheriting & kRightsAll;
    }
    u32 n = 0;
    if (const Errno e = allocate_fd(std::move(entry), n); e != kSuccess) return e;
    if (!mem.put(fd_out, n)) {
      st().fds[n].reset();
      return kFault;
    }
    return kSuccess;
  }

  Errno path_readlink(u32 dirfd, u32 path, u32 len, u32 buf, u32 buf_len, u32 used_out) const {
    Resolved r;
    if (const Errno e = resolve_at(dirfd, path, len, false, r); e != kSuccess) return e;
    std::string target;
    if (const Errno e = read_link(r.host, target); e != kSuccess) return e;
    const u32 n = std::min<u32>(static_cast<u32>(target.size()), buf_len);
    if (!mem.put_bytes(buf, target.data(), n) || !mem.put(used_out, n)) return kFault;
    return kSuccess;
  }

  Errno path_remove_directory(u32 dirfd, u32 path, u32 len) const {
    Resolved r;
    if (const Errno e = resolve_at(dirfd, path, len, false, r); e != kSuccess) return e;
    if (r.comps.empty()) return kInval;  // the pre-open itself
    Stat s;
    if (const Errno e = stat(r.host, false, s); e != kSuccess) return e;
    if (s.type != FileType::Directory) return kNotdir;
    const Errno e = remove_directory(r.host);
    if (e == kSuccess) w.host_->file_removed(s);
    return e;
  }

  Errno path_rename(u32 old_fd, u32 old_path, u32 old_len, u32 new_fd, u32 new_path, u32 new_len) const {
    Resolved from, to;
    if (const Errno e = resolve_at(old_fd, old_path, old_len, false, from); e != kSuccess) return e;
    if (const Errno e = resolve_at(new_fd, new_path, new_len, false, to); e != kSuccess) return e;
    if (from.comps.empty() || to.comps.empty()) return kInval;
    Stat s;
    if (const Errno e = stat(from.host, false, s); e != kSuccess) return e;
    // A trailing slash asserts "this is a directory".
    if ((from.trailing_slash || to.trailing_slash) && s.type != FileType::Directory) return kNotdir;
    Stat replaced;
    const bool replaces = stat(to.host, false, replaced) == kSuccess;
    const Errno e = rename(from.host, to.host);
    // A file the rename replaced is gone (unless it was another name of the
    // file being renamed, or has more names).
    if (e == kSuccess && replaces && (replaced.dev != s.dev || replaced.ino != s.ino) &&
        (replaced.nlink <= 1 || replaced.type == FileType::Directory))
      w.host_->file_removed(replaced);
    return e;
  }

  Errno path_symlink(u32 target_ptr, u32 target_len, u32 dirfd, u32 path, u32 len) const {
    std::string target;
    if (!mem.get_string(target_ptr, target_len, target)) return kFault;
    if (target.empty()) return kNoent;
    if (target[0] == '/') return kPerm;  // an absolute link could never be followed inside the sandbox
    Resolved r;
    if (const Errno e = resolve_at(dirfd, path, len, false, r); e != kSuccess) return e;
    if (r.comps.empty()) return kExist;
    Stat s;
    if (stat(r.host, false, s) == kSuccess) return kExist;
    if (r.trailing_slash) return kNoent;
    return make_symlink(target, r.host);
  }

  Errno path_unlink_file(u32 dirfd, u32 path, u32 len) const {
    Resolved r;
    if (const Errno e = resolve_at(dirfd, path, len, false, r); e != kSuccess) return e;
    if (r.comps.empty()) return kIsdir;
    Stat s;
    if (const Errno e = stat(r.host, false, s); e != kSuccess) return e;
    if (s.type == FileType::Directory) return kIsdir;
    if (r.trailing_slash) return kNotdir;
    const Errno e = remove_file(r.host);
    if (e == kSuccess && s.nlink <= 1) w.host_->file_removed(s);
    return e;
  }

  // ---- polling ----
  Errno poll_oneoff(u32 in, u32 out, u32 nsubs, u32 nevents_out) const {
    if (nsubs == 0) return kInval;
    if (nsubs > 4096) return kInval;
    struct Sub {
      u64 userdata;
      u8 tag;
      u32 clock_id;
      u64 timeout;
      u16 flags;
      u32 fd;
    };
    std::vector<Sub> subs(nsubs);
    for (u32 i = 0; i < nsubs; ++i) {
      const u32 at = in + i * 48;
      Sub& s = subs[i];
      if (!mem.get(at, s.userdata) || !mem.get(at + 8, s.tag)) return kFault;
      if (s.tag == 0) {
        if (!mem.get(at + 16, s.clock_id) || !mem.get(at + 24, s.timeout) || !mem.get(at + 40, s.flags)) return kFault;
      } else if (!mem.get(at + 16, s.fd)) {
        return kFault;
      }
    }
    if (!mem.write_span(out, nsubs * 32)) return kFault;

    struct Event {
      u64 userdata;
      u16 error;
      u8 type;
    };
    std::vector<Event> events;
    // Descriptor subscriptions: files and the standard streams are always
    // reported ready; this implementation never blocks waiting for input.
    for (const Sub& s : subs) {
      if (s.tag == 0) continue;
      if (s.tag > 2) return kInval;
      events.push_back(Event{s.userdata, static_cast<u16>(fd(s.fd) ? kSuccess : kBadf), s.tag});
    }
    if (events.empty()) {
      // Only clocks: sleep until the earliest one, then report every clock
      // that has expired by then.
      u64 shortest = ~static_cast<u64>(0);
      std::vector<u64> remaining(nsubs, 0);
      for (u32 i = 0; i < nsubs; ++i) {
        const Sub& s = subs[i];
        u64 now = 0;
        if (const Errno e = clock_now(s.clock_id, now); e != kSuccess) {
          events.push_back(Event{s.userdata, static_cast<u16>(e), 0});
          continue;
        }
        remaining[i] = (s.flags & 1) ? (s.timeout > now ? s.timeout - now : 0) : s.timeout;  // bit 0: absolute time
        shortest = std::min(shortest, remaining[i]);
      }
      if (events.empty()) {
        if (shortest) w.host_->sleep_ns(shortest);
        for (u32 i = 0; i < nsubs; ++i)
          if (remaining[i] <= shortest) events.push_back(Event{subs[i].userdata, 0, 0});
      }
    }
    for (std::size_t i = 0; i < events.size(); ++i) {
      u8 buf[32] = {};
      std::memcpy(buf + 0, &events[i].userdata, 8);
      std::memcpy(buf + 8, &events[i].error, 2);
      buf[10] = events[i].type;
      mem.put_bytes(out + static_cast<u32>(i) * 32, buf, sizeof buf);
    }
    return mem.put(nevents_out, static_cast<u32>(events.size())) ? kSuccess : kFault;
  }

  Errno random_get(u32 buf, u32 len) const {
    u8* p = mem.write_span(buf, len);
    if (!p) return kFault;
    w.host_->random_bytes(p, len);
    return kSuccess;
  }

  Errno sock(u32 n) const { return fd(n) ? kNotsock : kBadf; }
};

// One line per call on stderr; paths are shown for the path_* functions.
static void trace_call(const char* name, const WasiCalls& c, std::span<const Value> args, Errno e) {
  std::string line = name;
  line += '(';
  for (std::size_t i = 0; i < args.size(); ++i) {
    if (i) line += ", ";
    line += std::to_string(args[i].type.kind == ValType::I64 ? args[i].as_i64() : args[i].as_i32());
  }
  line += ')';
  const std::string_view n(name);
  if (n.rfind("path_", 0) == 0 && n != "path_symlink" && args.size() >= 3) {
    const std::size_t at =
        (n == "path_filestat_get" || n == "path_open" || n == "path_filestat_set_times" || n == "path_link") ? 2 : 1;
    std::string path;
    if (c.mem.get_string(args[at].as_i32(), args[at + 1].as_i32(), path)) line += " \"" + path + "\"";
  }
  line += " -> " + std::to_string(static_cast<unsigned>(e)) + "\n";
  std::fputs(line.c_str(), stderr);
}

// ---------------------------------------------------------------------------
// Registration
// ---------------------------------------------------------------------------

Wasi::Wasi(const WasiConfig& config, WasiHost* host, std::vector<std::string>* errors)
    : host_(host ? host : &default_host_) {
  state_.args = config.args;
  state_.env = config.env;
  for (int i = 0; i < 3; ++i) {
    WasiFd f;
    f.kind = WasiFd::Kind::Stream;
    f.file = host_->streams_as_pipes() ? std::make_unique<PipeStream>(standard_stream(i), i == 0) : standard_stream(i);
    f.rights_base = kRightsFile;
    f.rights_inheriting = 0;
    state_.fds.emplace_back(std::move(f));
  }
  for (const WasiPreopen& p : config.preopens) {
    std::string root;
    if (!canonical_directory(p.host_path, root)) {
      if (errors) errors->push_back("not a directory: " + p.host_path);
      continue;
    }
    WasiFd f;
    f.kind = WasiFd::Kind::Directory;
    f.host_path = root;
    if (root.empty() || (root.size() == 2 && root[1] == ':')) f.host_path += separator();
    f.preopen = static_cast<u32>(state_.preopen_roots.size());
    f.is_preopen = true;
    f.guest_name = p.guest_path;
    f.rights_base = kRightsDir;
    f.rights_inheriting = kRightsAll;
    state_.preopen_roots.push_back(root);
    state_.fds.emplace_back(std::move(f));
  }
}

void Wasi::define(Store& store, Linker& linker) {
  // `sig`: i = i32, I = i64, parameters only. Every function returns an
  // errno as i32 except proc_exit, which returns nothing.
  using Fn = Errno (*)(const WasiCalls&, const Value*);
  struct Def {
    const char* name;
    const char* sig;
    Fn fn;
  };
#define A32(k) a[k].as_i32()
#define A64(k) a[k].as_i64()
  static const Def defs[] = {
      {"args_get", "ii", [](const WasiCalls& c, const Value* a) { return c.strings_get(c.st().args, A32(0), A32(1)); }},
      {"args_sizes_get", "ii", [](const WasiCalls& c, const Value* a) { return c.strings_sizes(c.st().args, A32(0), A32(1)); }},
      {"environ_get", "ii", [](const WasiCalls& c, const Value* a) { return c.strings_get(c.st().env, A32(0), A32(1)); }},
      {"environ_sizes_get", "ii", [](const WasiCalls& c, const Value* a) { return c.strings_sizes(c.st().env, A32(0), A32(1)); }},
      {"clock_res_get", "ii", [](const WasiCalls& c, const Value* a) { return c.clock_res_get(A32(0), A32(1)); }},
      {"clock_time_get", "iIi", [](const WasiCalls& c, const Value* a) { return c.clock_time_get(A32(0), A32(2)); }},
      {"fd_advise", "iIIi", [](const WasiCalls& c, const Value* a) { return c.fd_advise(A32(0), A32(3)); }},
      {"fd_allocate", "iII", [](const WasiCalls& c, const Value* a) { return c.fd_allocate(A32(0)); }},
      {"fd_close", "i", [](const WasiCalls& c, const Value* a) { return c.fd_close(A32(0)); }},
      {"fd_datasync", "i", [](const WasiCalls& c, const Value* a) { return c.fd_sync(A32(0)); }},
      {"fd_fdstat_get", "ii", [](const WasiCalls& c, const Value* a) { return c.fd_fdstat_get(A32(0), A32(1)); }},
      {"fd_fdstat_set_flags", "ii", [](const WasiCalls& c, const Value* a) { return c.fd_fdstat_set_flags(A32(0), A32(1)); }},
      {"fd_fdstat_set_rights", "iII", [](const WasiCalls& c, const Value* a) { return c.fd_fdstat_set_rights(A32(0), A64(1), A64(2)); }},
      {"fd_filestat_get", "ii", [](const WasiCalls& c, const Value* a) { return c.fd_filestat_get(A32(0), A32(1)); }},
      {"fd_filestat_set_size", "iI", [](const WasiCalls& c, const Value* a) { return c.fd_filestat_set_size(A32(0), A64(1)); }},
      {"fd_filestat_set_times", "iIIi", [](const WasiCalls& c, const Value* a) { return c.fd_filestat_set_times(A32(0), A64(1), A64(2), A32(3)); }},
      {"fd_pread", "iiiIi", [](const WasiCalls& c, const Value* a) { return c.transfer(A32(0), A32(1), A32(2), false, true, A64(3), A32(4)); }},
      {"fd_prestat_get", "ii", [](const WasiCalls& c, const Value* a) { return c.fd_prestat_get(A32(0), A32(1)); }},
      {"fd_prestat_dir_name", "iii", [](const WasiCalls& c, const Value* a) { return c.fd_prestat_dir_name(A32(0), A32(1), A32(2)); }},
      {"fd_pwrite", "iiiIi", [](const WasiCalls& c, const Value* a) { return c.transfer(A32(0), A32(1), A32(2), true, true, A64(3), A32(4)); }},
      {"fd_read", "iiii", [](const WasiCalls& c, const Value* a) { return c.transfer(A32(0), A32(1), A32(2), false, false, 0, A32(3)); }},
      {"fd_readdir", "iiiIi", [](const WasiCalls& c, const Value* a) { return c.fd_readdir(A32(0), A32(1), A32(2), A64(3), A32(4)); }},
      {"fd_renumber", "ii", [](const WasiCalls& c, const Value* a) { return c.fd_renumber(A32(0), A32(1)); }},
      {"fd_seek", "iIii", [](const WasiCalls& c, const Value* a) { return c.fd_seek(A32(0), static_cast<i64>(A64(1)), A32(2), A32(3)); }},
      {"fd_sync", "i", [](const WasiCalls& c, const Value* a) { return c.fd_sync(A32(0)); }},
      {"fd_tell", "ii", [](const WasiCalls& c, const Value* a) { return c.fd_seek(A32(0), 0, 1, A32(1)); }},
      {"fd_write", "iiii", [](const WasiCalls& c, const Value* a) { return c.transfer(A32(0), A32(1), A32(2), true, false, 0, A32(3)); }},
      {"path_create_directory", "iii", [](const WasiCalls& c, const Value* a) { return c.path_create_directory(A32(0), A32(1), A32(2)); }},
      {"path_filestat_get", "iiiii", [](const WasiCalls& c, const Value* a) { return c.path_filestat_get(A32(0), A32(1), A32(2), A32(3), A32(4)); }},
      {"path_filestat_set_times", "iiiiIIi", [](const WasiCalls& c, const Value* a) { return c.path_filestat_set_times(A32(0), A32(1), A32(2), A32(3), A64(4), A64(5), A32(6)); }},
      {"path_link", "iiiiiii", [](const WasiCalls& c, const Value* a) { return c.path_link(A32(0), A32(1), A32(2), A32(3), A32(4), A32(5), A32(6)); }},
      {"path_open", "iiiiiIIii", [](const WasiCalls& c, const Value* a) { return c.path_open(A32(0), A32(1), A32(2), A32(3), A32(4), A64(5), A64(6), A32(7), A32(8)); }},
      {"path_readlink", "iiiiii", [](const WasiCalls& c, const Value* a) { return c.path_readlink(A32(0), A32(1), A32(2), A32(3), A32(4), A32(5)); }},
      {"path_remove_directory", "iii", [](const WasiCalls& c, const Value* a) { return c.path_remove_directory(A32(0), A32(1), A32(2)); }},
      {"path_rename", "iiiiii", [](const WasiCalls& c, const Value* a) { return c.path_rename(A32(0), A32(1), A32(2), A32(3), A32(4), A32(5)); }},
      {"path_symlink", "iiiii", [](const WasiCalls& c, const Value* a) { return c.path_symlink(A32(0), A32(1), A32(2), A32(3), A32(4)); }},
      {"path_unlink_file", "iii", [](const WasiCalls& c, const Value* a) { return c.path_unlink_file(A32(0), A32(1), A32(2)); }},
      {"poll_oneoff", "iiii", [](const WasiCalls& c, const Value* a) { return c.poll_oneoff(A32(0), A32(1), A32(2), A32(3)); }},
      {"proc_raise", "i", [](const WasiCalls&, const Value*) { return kNosys; }},
      {"random_get", "ii", [](const WasiCalls& c, const Value* a) { return c.random_get(A32(0), A32(1)); }},
      {"sched_yield", "", [](const WasiCalls&, const Value*) { return kSuccess; }},
      {"sock_accept", "iii", [](const WasiCalls& c, const Value* a) { return c.sock(A32(0)); }},
      {"sock_recv", "iiiiii", [](const WasiCalls& c, const Value* a) { return c.sock(A32(0)); }},
      {"sock_send", "iiiii", [](const WasiCalls& c, const Value* a) { return c.sock(A32(0)); }},
      {"sock_shutdown", "ii", [](const WasiCalls& c, const Value* a) { return c.sock(A32(0)); }},
  };
#undef A32
#undef A64

  for (const Def& def : defs) {
    FuncType type;
    for (const char* p = def.sig; *p; ++p) type.params.push_back(*p == 'I' ? ValType::i64() : ValType::i32());
    type.results.push_back(ValType::i32());
    const Fn fn = def.fn;
    const char* const name = def.name;
    linker.define_host_func(store, "wasi_snapshot_preview1", def.name, type,
                            [this, fn, name](HostContext& cx, std::span<const Value> args, std::span<Value> results) {
                              if (cx.caller != cached_instance_) {
                                cached_instance_ = cx.caller;
                                cached_memory_ = nullptr;
                                if (cx.caller) {
                                  const std::optional<Extern> e = cx.caller->find_export("memory");
                                  if (e && e->kind == ExternKind::Memory) cached_memory_ = cx.store.memories[e->addr].get();
                                }
                              }
                              const WasiCalls calls{*this, GuestMemory(cached_memory_), cx};
                              const Errno e = fn(calls, args.data());
                              results[0] = Value::i32(e);
                              if (trace) trace_call(name, calls, args, e);
                              return Trap::None;
                            });
  }
  linker.define_host_func(store, "wasi_snapshot_preview1", "proc_exit", FuncType{{ValType::i32()}, {}},
                          [this](HostContext& cx, std::span<const Value> args, std::span<Value>) {
                            state_.exit_code = args[0].as_i32();
                            cx.exit = true;
                            cx.exit_code = args[0].as_i32();
                            return Trap::None;
                          });
}

}  // namespace pendulum
