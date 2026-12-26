#include "runtime/vfs.h"

#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <strings.h>
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <fstream>
#include <stdexcept>
#include <string_view>

#include <cctype>
#include <map>
#include <memory>
#include <mutex>
#include <set>

#include "common/file.h"
#include "runtime/config.h"
#include "runtime/hle.h"
#include "runtime/log.h"

namespace rt::vfs {
namespace fs = std::filesystem;
namespace {

struct Mount {
  std::string prefix;  // e.g. "/dev_bdvd"
  fs::path host;
  bool writable;
  std::vector<std::string> parts;  // the prefix's components
};
std::vector<Mount> g_mounts;
fs::path g_disc, g_overlay;  // test overlay over the disc (vfs.h)
std::mutex g_overlay_mu;
std::map<std::string, fs::path> g_replaced;  // disc-relative path (lower case, '/') -> host file (vfs.h)

std::string lower_generic(const fs::path& p) {
  std::string s = p.generic_string();
  for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}
std::set<std::string> g_overlaid;  // logged once each

// In ACFA a regulation override applies both to the disc param/regulation.bin
// and to the installed USRDIR/regulation.bin. Only private app files are used.
fs::path g_mods;
std::map<std::string, fs::path> g_mod_files;  // lower-case relative path ('/') -> the file
std::mutex g_mod_mu;
std::set<std::string> g_mod_noted;   // replacements already logged
std::set<std::string> g_mod_dropped;  // mods whose file the game removed: its own file from then on (g_mod_mu)
// What a path is resolved for: reading (a mod stands for the file), writing or creating (the game's
// own file; the mod stays), removing or renaming (the game's own file; the mod ends for the run).
enum class ModUse { Read, Write, Remove };

std::string lower(std::string s) {
  for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

void scan_mods(const std::string& regulation) {
  std::error_code ec;
  if (!g_mods.empty() && fs::is_directory(g_mods, ec)) {
    for (auto it = fs::recursive_directory_iterator(g_mods, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
      if (!it->is_regular_file(ec)) continue;
      std::u8string rel = fs::relative(it->path(), g_mods, ec).generic_u8string();
      g_mod_files[lower(std::string(rel.begin(), rel.end()))] = it->path();
    }
  }
  if (!regulation.empty()) {
    if (fs::is_regular_file(fs::path(regulation), ec)) {
      if (g_mod_files.count("regulation.bin")) LOG_I("vfs", "the launcher's regulation is used instead of the mods folder's regulation.bin");
      g_mod_files["regulation.bin"] = fs::path(regulation);
    } else {
      LOG_W("vfs", "the launcher's regulation %s is not there: the game's own is used", regulation.c_str());
    }
  }
  if (!g_mod_files.empty()) {
    std::string names;
    for (const auto& [k, v] : g_mod_files) names += (names.empty() ? "" : ", ") + k;
    LOG_I("vfs", "mods: %zu file(s) replace the game's: %s", g_mod_files.size(), names.c_str());
  }
}

// Apply overrides only to reads. Guest writes still go to its own HDD data.
fs::path mod_for(const std::vector<std::string>& parts, ModUse use, const fs::path& own, bool packed_file) {
  if (g_mod_files.empty()) return {};
  auto at = [&](std::initializer_list<const char*> pre) {
    if (parts.size() <= pre.size()) return false;
    size_t k = 0;
    for (const char* p : pre)
      if (::strcasecmp(parts[k++].c_str(), p) != 0) return false;
    return true;
  };
  size_t base = at({"dev_bdvd", "PS3_GAME", "USRDIR"}) ? 3 : at({"app_home"}) ? 1 : at({"dev_hdd0", "game", kRuntimeTitleId, "USRDIR"}) ? 4 : 0;
  if (!base) return {};
  std::string rel;
  for (size_t k = base; k < parts.size(); ++k) rel += (rel.empty() ? "" : "/") + lower(parts[k]);
  auto it = g_mod_files.find(rel);
  if (it == g_mod_files.end() && rel == "param/regulation.bin") it = g_mod_files.find("regulation.bin");
  if (it == g_mod_files.end()) return {};
  std::lock_guard lk(g_mod_mu);
  if (g_mod_dropped.count(it->first) || use == ModUse::Write) return {};
  if (use == ModUse::Remove) {
    g_mod_dropped.insert(it->first);
    LOG_W("vfs", "mods: the game removes its %s: %s is not used any more in this run", rel.c_str(), it->second.string().c_str());
    return {};
  }
  std::error_code ec;
  if (!packed_file && !fs::is_regular_file(own, ec)) return {};
  if (g_mod_noted.insert(rel).second) LOG_I("vfs", "mods: %s replaces the game's %s", it->second.string().c_str(), rel.c_str());
  return it->second;
}

struct Entry {
  bool directory = true;
  u64 offset = 0, length = 0;
  std::vector<std::pair<u8, std::string>> children;
};

struct Pack {
  int fd = -1;
  s64 mtime = 0;
  std::map<std::string, Entry> entries;
  ~Pack() { if (fd >= 0) ::close(fd); }
};
std::shared_ptr<Pack> g_pack;

struct File {
  int h = -1;
  std::shared_ptr<Pack> pack;
  const Entry* entry = nullptr;
  u64 cursor = 0;
  std::string path;
  bool dir = false;
  std::vector<std::pair<u8, std::string>> entries;
  size_t next = 0;
  bool append = false, readonly = false;
  std::mutex m;
  // A close racing with an AIO read must not recycle its host descriptor.
  ~File() { if (h >= 0) ::close(h); }
};
std::mutex g_mu;
std::map<u32, std::shared_ptr<File>> g_files;
u32 g_next_fd = 3;

std::shared_ptr<File> get(u32 fd) {
  std::lock_guard lk(g_mu);
  auto it = g_files.find(fd);
  return it == g_files.end() ? nullptr : it->second;
}

s32 host_error(int e) {
  switch (e) {
    case ENOENT: return CELL_ENOENT;
    case EACCES: case EPERM: case ELOOP: return CELL_EACCES;
    case EBADF: return CELL_EBADF;
    case EEXIST: return CELL_EEXIST;
    case ENOTEMPTY: return CELL_ENOTEMPTY;
    case ENOSPC: case EDQUOT: return CELL_ENOSPC;
    case EBUSY: return CELL_EBUSY;
    case EROFS: return CELL_EROFS;
    case EINVAL: return CELL_EINVAL;
    case EISDIR: return CELL_EISDIR;
    case ENOTDIR: return CELL_ENOTDIR;
    case EMFILE: return CELL_EMFILE;
    case ENFILE: return CELL_ENFILE;
    case EFBIG: case EOVERFLOW: return CELL_EFBIG;
    case ENAMETOOLONG: return CELL_ENAMETOOLONG;
    case EXDEV: return CELL_EXDEV;
    case ESPIPE: return CELL_ESPIPE;
    case EINTR: return CELL_EINTR;
    default: return CELL_EIO;
  }
}

// Preserve case on host files. Try exact components first and fall back to
// a directory scan only for mismatches on the case-sensitive Android FS.
bool append_host(fs::path& dir, const std::string& leaf) {
  fs::path child = dir / leaf;
  struct stat st{};
  if (::lstat(child.c_str(), &st) == 0) {
    if (S_ISLNK(st.st_mode)) return false;
  } else if (errno == ENOENT) {
    std::error_code ec;
    auto wanted = lower(leaf);
    for (auto it = fs::directory_iterator(dir, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
      if (lower(it->path().filename().string()) != wanted) continue;
      if (it->is_symlink(ec) || ec) return false;
      child = it->path();
      break;
    }
  } else if (errno != ENOTDIR) return false;
  dir = std::move(child);
  return true;
}

const Entry* lookup(const std::string& key) {
  if (!g_pack || key.empty()) return nullptr;
  auto it = g_pack->entries.find(key);
  return it == g_pack->entries.end() ? nullptr : &it->second;
}

void pack_stat(const Pack& p, const Entry& entry, Stat* st) {
  *st = {entry.directory, entry.length, p.mtime, p.mtime, p.mtime, true};
}

void host_stat(const struct stat& a, bool readonly, Stat* st) {
  bool dir = S_ISDIR(a.st_mode);
  *st = {dir, dir ? 0 : u64(a.st_size), a.st_atime, a.st_mtime, a.st_ctime, readonly || !(a.st_mode & 0222)};
}

}  // namespace

void attach_pack(int fd, const std::string& index) {
  static_assert(sizeof(off_t) >= 8);
  if (g_mounts.empty()) throw std::runtime_error("vfs::init must precede attach_pack");
  auto pack = std::make_shared<Pack>();
  pack->fd = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
  if (pack->fd < 0) throw std::runtime_error("Cannot duplicate data descriptor");
  struct stat st{};
  char probe;
  if (::fstat(pack->fd, &st) || st.st_size < 128 || ::pread(pack->fd, &probe, 1, 127) != 1)
    throw std::runtime_error("Data file must support random access and report its size");
  pack->mtime = st.st_mtime;
  std::ifstream in(index, std::ios::binary);
  if (!in) throw std::runtime_error("Cannot read game index: " + index);
  // Java verifies the 128-byte header. Parse only the application's matching
  // index, not any offsets supplied by the external storage provider.
  pack->entries.emplace("/", Entry{});
  std::string line;
  u64 expected = 128;
  size_t rows = 0;
  while (std::getline(in, line)) {
    ++rows;
    auto bad = [&] { throw std::runtime_error("Invalid game index row " + std::to_string(rows)); };
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.size() > 8192 || line.find('\0') != std::string::npos) bad();
    std::string_view tail(line);
    auto field = [&]() {
      size_t tab = tail.find('\t');
      if (tab == std::string_view::npos) bad();
      auto value = tail.substr(0, tab);
      tail.remove_prefix(tab + 1);
      return value;
    };
    auto number = [&](std::string_view s) {
      u64 n = 0;
      auto result = std::from_chars(s.begin(), s.end(), n);
      if (s.empty() || result.ec != std::errc{} || result.ptr != s.end()) bad();
      return n;
    };
    const u64 off = number(field());
    const u64 bytes = number(field());
    if (off != expected || off > u64(st.st_size) || bytes > u64(st.st_size) - off) bad();
    expected += bytes;
    const auto hash = field();
    if (hash.size() != 64 || hash.find_first_not_of("abcdef0123456789ABCDEF") != std::string_view::npos) bad();
    if (tail.empty() || tail.find_first_of("\r\n\t:\\") != std::string_view::npos) bad();
    std::string key = "/";
    Entry* parent = &pack->entries.at(key);
    for (;;) {
      const auto slash = tail.find('/');
      const bool dir = slash != std::string_view::npos;
      const std::string name(tail.substr(0, slash));
      if (name.empty() || name == "." || name == ".." || name.size() > 255) bad();
      if (key.size() > 1) key += '/';
      key += lower(name);
      auto [it, added] = pack->entries.try_emplace(key);
      Entry& item = it->second;
      if (added) {
        item.directory = dir;
        parent->children.emplace_back(dir ? 1 : 2, name);
      } else if (!dir || !item.directory) bad(); // duplicate or file/directory collision
      if (!dir) {
        item.offset = off;
        item.length = bytes;
        break;
      }
      parent = &item;
      tail.remove_prefix(slash + 1);
    }
  }
  if (in.bad() || !rows || expected != u64(st.st_size))
    throw std::runtime_error("Data length does not match game index");
  LOG_I("vfs", "mounted %zu files in %zu directories (%llu bytes)", rows,
        pack->entries.size() - rows, (unsigned long long)expected);
  g_pack = std::move(pack);  // publish only after every record was validated
}

void init(const std::string& disc, const std::string& hdd0, const std::string& hdd1, const std::string& flash,
          const std::string& saves, const std::string& test_overlay, const std::string& regulation) {
  g_pack.reset();
  g_mod_files.clear();
  g_mod_noted.clear();
  g_mod_dropped.clear();
  g_replaced.clear();
  g_overlaid.clear();
  g_disc = fs::path(disc);
  g_overlay = test_overlay.empty() ? fs::path() : fs::path(test_overlay);
  if (!g_overlay.empty()) LOG_W("vfs", "TEST OVERLAY %s: its files replace disc files (test aid)", test_overlay.c_str());
  g_mounts = {
      {"/dev_bdvd", fs::path(disc), false, {}},
      {"/app_home", fs::path(disc) / "PS3_GAME" / "USRDIR", false, {}},
      {"/dev_hdd0", fs::path(hdd0), true, {}},
      {"/dev_hdd1", fs::path(hdd1), true, {}},
      {"/dev_flash", fs::path(flash), false, {}},
  };
  if (!saves.empty()) {
    g_mounts.push_back({"/dev_hdd0/home/00000001/savedata", fs::path(saves), true, {}});
    fs::create_directories(saves);
  }
  for (Mount& m : g_mounts) {
    for (size_t i = 1; i <= m.prefix.size();) {
      size_t j = std::min(m.prefix.find('/', i), m.prefix.size());
      m.parts.push_back(m.prefix.substr(i, j - i));
      i = j + 1;
    }
  }
  fs::create_directories(hdd0);
  fs::create_directories(hdd1);
  g_mods = (saves.empty() ? fs::path(hdd0) : fs::path(saves)).parent_path() / "mods";
  {
    std::error_code ec;
    fs::create_directories(g_mods, ec);  // there for the player to fill
  }
  scan_mods(regulation);
}

static bool resolve_use(const std::string& gp, Resolved& out, ModUse use);

bool resolve(const std::string& gp, Resolved& out, bool mods) { return resolve_use(gp, out, mods ? ModUse::Read : ModUse::Write); }

static bool resolve_use(const std::string& gp, Resolved& out, ModUse use) {
  if (gp.find('\0') != std::string::npos) return false;
  // Normalise: split on '/', drop empty and '.', resolve '..' without escaping the mount.
  std::vector<std::string> parts;
  size_t i = 0;
  while (i <= gp.size()) {
    size_t j = gp.find('/', i);
    if (j == std::string::npos) j = gp.size();
    std::string p = gp.substr(i, j - i);
    if (p == "..") {
      if (parts.size() <= 1) return false;
      parts.pop_back();
    } else if (!p.empty() && p != ".") {
      parts.push_back(p);
    }
    i = j + 1;
  }
  if (parts.empty()) return false;
  const Mount* best = nullptr;  // the longest mount prefix that matches whole components
  for (const auto& m : g_mounts) {
    if (m.parts.size() > parts.size() || (best && m.parts.size() <= best->parts.size())) continue;
    bool match = true;
    for (size_t k = 0; k < m.parts.size() && match; ++k) match = ::strcasecmp(m.parts[k].c_str(), parts[k].c_str()) == 0;
    if (match) best = &m;
  }
  if (!best) return false;
  const bool disc = best->prefix == "/dev_bdvd" || best->prefix == "/app_home";
  const bool packed = disc && bool(g_pack);
  fs::path h = best->host;
  fs::path rel = best->prefix == "/app_home" ? fs::path("PS3_GAME/USRDIR") : fs::path();
  for (size_t k = best->parts.size(); k < parts.size(); ++k) {
    if (parts[k].find_first_of(":\\") != std::string::npos) return false;
    if (disc) rel /= parts[k];
    if (packed) h /= parts[k];
    else if (!append_host(h, parts[k])) return false;
  }
  std::string key = disc ? lower_generic(rel) : "";
  out = {h, best->writable, best->prefix, packed ? "/" + key : ""};
  bool replaced = false;
  if (!g_replaced.empty() && disc) {
    auto it = g_replaced.find(key);
    if (it != g_replaced.end()) {
      out.host = it->second;
      out.packed_key.clear();
      replaced = true;
    }
  }
  if (!replaced && !g_mod_files.empty()) {
    auto* item = lookup(out.packed_key);
    if (fs::path m = mod_for(parts, use, out.host, item && !item->directory); !m.empty())
      out = {m, false, best->prefix, {}};
  }
  if (!g_overlay.empty() && disc) {
    std::error_code ec;
    fs::path o = g_overlay / rel;
    if (!rel.empty() && fs::is_regular_file(o, ec)) {
      out.host = o;
      out.packed_key.clear();
      std::lock_guard lk(g_overlay_mu);
      if (g_overlaid.insert(o.string()).second) LOG_W("vfs", "TEST OVERLAY: %s read from %s", gp.c_str(), o.string().c_str());
    }
  }
  return true;
}

void replace(const std::string& disc_relative, const std::string& host) {
  g_replaced[lower_generic(fs::path(disc_relative))] = fs::path(host);
  LOG_I("vfs", "%s is served from %s", disc_relative.c_str(), host.c_str());
}

static s32 resolve_for(const std::string& path, bool want_write, Resolved& r, bool removing = false) {
  // Mods replace files for reading only (ModUse).
  if (!resolve_use(path, r, !want_write ? ModUse::Read : removing ? ModUse::Remove : ModUse::Write)) return CELL_ENOENT;
  if (want_write && !r.writable) return CELL_EROFS;
  if (want_write) {
    try {
      acfa::guard_write(r.host);
    } catch (...) {
      return CELL_EROFS;
    }
  }
  return CELL_OK;
}

s32 open(const std::string& path, s32 flags, u32* fd) {
  constexpr s32 ACC = 3, WR = 1, RDWR = 2, CREAT = 0x40, EXCL = 0x80, TRUNC = 0x200, APPEND = 0x400;
  if ((flags & ACC) == ACC) return CELL_EINVAL;
  bool writing = (flags & ACC) || (flags & (CREAT | TRUNC | APPEND));
  Resolved r;
  if (s32 e = resolve_for(path, writing, r)) return e;
  auto f = std::make_shared<File>();
  f->path = path;
  f->readonly = !r.writable;
  if (!r.packed_key.empty()) {
    f->pack = g_pack;
    f->entry = lookup(r.packed_key);
    if (!f->entry) return CELL_ENOENT;
    if (f->entry->directory) return CELL_EISDIR;
  } else {
    int access = (flags & ACC) == WR ? O_WRONLY : (flags & ACC) == RDWR ? O_RDWR : O_RDONLY;
    if (flags & CREAT) access |= O_CREAT;
    if ((flags & CREAT) && (flags & EXCL)) access |= O_EXCL;
    if (flags & TRUNC) access |= O_TRUNC;
    // Linux O_APPEND also changes pwrite. Apply append only to ordinary writes.
    f->append = flags & APPEND;
    f->h = ::open(r.host.c_str(), access | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (f->h < 0) return host_error(errno);
    struct stat st{};
    if (::fstat(f->h, &st)) return host_error(errno);
    if (S_ISDIR(st.st_mode)) return CELL_EISDIR;
  }
  std::lock_guard lk(g_mu);
  *fd = g_next_fd++;
  g_files[*fd] = f;
  return CELL_OK;
}

s32 close(u32 fd) {
  std::lock_guard lk(g_mu);
  auto it = g_files.find(fd);
  if (it == g_files.end() || it->second->dir) return CELL_EBADF;
  g_files.erase(it);
  return CELL_OK;
}

static s32 read_bytes(File& f, bool positioned, u64 offset, void* buf, u64 n, u64* done) {
  if (done) *done = 0;
  int handle = f.h;
  if (f.entry) {
    if (!positioned) offset = f.cursor;
    if (offset >= f.entry->length) return CELL_OK;
    n = std::min(n, f.entry->length - offset);
    offset += f.entry->offset; // attach_pack proved the whole range is within the fd
    handle = f.pack->fd;
  }
  if (offset > INT64_MAX || n > INT64_MAX - offset) return CELL_EINVAL;
  u64 total = 0;
  while (total < n) {
    const size_t count = std::min<u64>(n - total, 1u << 30);
    auto* dest = static_cast<u8*>(buf) + total;
    const ssize_t got = f.entry || positioned ? ::pread(handle, dest, count, off_t(offset + total))
                                             : ::read(handle, dest, count);
    if (got < 0 && errno == EINTR) continue;
    if (got < 0) return host_error(errno);
    if (!got) return f.entry ? CELL_EIO : CELL_OK; // unexpected EOF in the backing file
    total += u64(got);
    if (f.entry && !positioned) f.cursor += u64(got);
    if (done) *done = total;
  }
  return CELL_OK;
}

s32 read(u32 fd, void* buf, u64 n, u64* done) {
  auto f = get(fd);
  if (!f || f->dir) return CELL_EBADF;
  std::lock_guard lk(f->m);
  return read_bytes(*f, false, 0, buf, n, done);
}

s32 pread(u32 fd, u64 offset, void* buf, u64 n, u64* done) {
  auto f = get(fd);
  if (!f || f->dir) return CELL_EBADF;
  // Pack entries are immutable and pread never touches a shared cursor.
  if (f->entry) return read_bytes(*f, true, offset, buf, n, done);
  std::lock_guard lk(f->m);
  return read_bytes(*f, true, offset, buf, n, done);
}

static s32 write_bytes(u32 fd, bool positioned, u64 offset, const void* buf, u64 n, u64* done) {
  if (done) *done = 0;
  auto f = get(fd);
  if (!f || f->dir) return CELL_EBADF;
  if (f->readonly) return CELL_EROFS;
  if (offset > INT64_MAX || n > INT64_MAX - offset) return CELL_EINVAL;
  std::lock_guard lk(f->m);
  if (f->append && !positioned && ::lseek(f->h, 0, SEEK_END) < 0) return host_error(errno);
  u64 total = 0;
  while (total < n) {
    const auto* source = static_cast<const u8*>(buf) + total;
    const size_t count = std::min<u64>(n - total, 1u << 30);
    const ssize_t wrote = positioned ? ::pwrite(f->h, source, count, off_t(offset+total))
                                     : ::write(f->h, source, count);
    if (wrote < 0 && errno == EINTR) continue;
    if (wrote < 0) return host_error(errno);
    if (!wrote) return CELL_EIO;
    total += u64(wrote);
    if (done) *done = total;
  }
  return CELL_OK;
}

s32 write(u32 fd, const void* buf, u64 n, u64* done) { return write_bytes(fd, false, 0, buf, n, done); }
s32 pwrite(u32 fd, u64 offset, const void* buf, u64 n, u64* done) { return write_bytes(fd, true, offset, buf, n, done); }

s32 lseek(u32 fd, s64 off, s32 whence, u64* pos) {
  auto f = get(fd);
  if (!f || f->dir) return CELL_EBADF;
  if (whence < 0 || whence > 2) return CELL_EINVAL;
  std::lock_guard lk(f->m);
  if (f->entry) {
    const u64 base = whence == SEEK_END ? f->entry->length : whence == SEEK_CUR ? f->cursor : 0;
    if ((off < 0 && (u64(0) - u64(off)) > base) || (off > 0 && u64(off) > INT64_MAX-base)) return CELL_EINVAL;
    f->cursor = base + u64(off);
    if (pos) *pos = f->cursor;
    return CELL_OK;
  }
  off_t np = ::lseek(f->h, off_t(off), whence);
  if (np < 0) return host_error(errno);
  if (pos) *pos = u64(np);
  return CELL_OK;
}

s32 fstat(u32 fd, Stat* st) {
  auto f = get(fd);
  if (!f) return CELL_EBADF;
  if (f->dir) return stat(f->path, st);
  if (f->entry) {
    pack_stat(*f->pack, *f->entry, st);
    return CELL_OK;
  }
  struct stat a{};
  if (::fstat(f->h, &a)) return host_error(errno);
  host_stat(a, f->readonly, st);
  return CELL_OK;
}

s32 stat(const std::string& path, Stat* st) {
  Resolved r;
  if (!resolve(path,r)) return CELL_ENOENT;
  if (!r.packed_key.empty()) {
    auto* e = lookup(r.packed_key);
    if (!e) return CELL_ENOENT;
    pack_stat(*g_pack, *e, st);
    return CELL_OK;
  }
  struct stat a{};
  if (::stat(r.host.c_str(), &a)) return host_error(errno);
  host_stat(a, !r.writable, st);
  return CELL_OK;
}

s32 fsync(u32 fd) {
  auto f = get(fd);
  if (!f || f->dir) return CELL_EBADF;
  if (f->readonly) return CELL_OK;
  std::lock_guard lk(f->m);
  int result;
  do {
    result = ::fsync(f->h);
  } while (result < 0 && errno == EINTR);
  return result ? host_error(errno) : CELL_OK;
}

s32 ftruncate(u32 fd, u64 size) {
  auto f = get(fd);
  if (!f || f->dir) return CELL_EBADF;
  if (f->readonly) return CELL_EROFS;
  if (size > INT64_MAX) return CELL_EFBIG;
  std::lock_guard lk(f->m);
  return ::ftruncate(f->h, off_t(size)) ? host_error(errno) : CELL_OK;
}

s32 truncate(const std::string& path, u64 size) {
  u32 fd;
  s32 e = open(path, 1, &fd);
  if (e != CELL_OK) return e;
  e = ftruncate(fd, size);
  close(fd);
  return e;
}

s32 opendir(const std::string& path, u32* fd) {
  Resolved r;
  if (!resolve(path, r)) return CELL_ENOENT;
  auto f = std::make_shared<File>();
  f->dir = true;
  f->path = path;
  f->entries.push_back({1, "."});
  f->entries.push_back({1, ".."});
  if (!r.packed_key.empty()) {
    auto* e = lookup(r.packed_key);
    if (!e) return CELL_ENOENT;
    if (!e->directory) return CELL_ENOTDIR;
    f->entries.insert(f->entries.end(), e->children.begin(), e->children.end());
  } else {
    std::error_code ec;
    for (auto it = fs::directory_iterator(r.host,ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
      if (it->is_symlink(ec)) continue;
      if (ec) break;
      f->entries.emplace_back(it->is_directory(ec) ? 1 : 2, it->path().filename().string());
      if (ec) break;
    }
    if (ec) return host_error(ec.value());
  }
  std::lock_guard lk(g_mu);
  *fd = g_next_fd++;
  g_files[*fd] = f;
  return CELL_OK;
}

s32 readdir(u32 fd, bool* got, u8* type, std::string* name) {
  auto f = get(fd);
  if (!f || !f->dir) return CELL_EBADF;
  std::lock_guard lk(f->m);
  if (f->next >= f->entries.size()) {
    *got = false;
    return CELL_OK;
  }
  *got = true;
  *type = f->entries[f->next].first;
  *name = f->entries[f->next].second;
  ++f->next;
  return CELL_OK;
}

s32 closedir(u32 fd) {
  std::lock_guard lk(g_mu);
  auto it = g_files.find(fd);
  if (it == g_files.end() || !it->second->dir) return CELL_EBADF;
  g_files.erase(it);
  return CELL_OK;
}

s32 mkdir(const std::string& path) {
  Resolved r;
  if (s32 e = resolve_for(path, true, r)) return e;
  return ::mkdir(r.host.c_str(),0700) ? host_error(errno) : CELL_OK;
}

s32 rmdir(const std::string& path) {
  Resolved r;
  if (s32 e = resolve_for(path, true, r, true)) return e;
  return ::rmdir(r.host.c_str()) ? host_error(errno) : CELL_OK;
}

s32 unlink(const std::string& path) {
  Resolved r;
  if (s32 e = resolve_for(path, true, r, true)) return e;
  return ::unlink(r.host.c_str()) ? host_error(errno) : CELL_OK;
}

s32 rename(const std::string& from, const std::string& to) {
  Resolved a, b;
  if (s32 e = resolve_for(from, true, a, true)) return e;
  if (s32 e = resolve_for(to, true, b, true)) return e;
  return ::rename(a.host.c_str(), b.host.c_str()) ? host_error(errno) : CELL_OK;
}

s32 utime(const std::string& path, s64 atime, s64 mtime) {
  Resolved r;
  if (s32 e = resolve_for(path, true, r)) return e;
  timespec times[2] = {{time_t(atime),0},{time_t(mtime),0}};
  return ::utimensat(AT_FDCWD, r.host.c_str(), times, AT_SYMLINK_NOFOLLOW) ? host_error(errno) : CELL_OK;
}

std::string fd_path(u32 fd) {
  auto f = get(fd);
  return f ? f->path : std::string();
}

}  // namespace rt::vfs
