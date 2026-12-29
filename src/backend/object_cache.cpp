// The store behind object_cache.h.
#include "object_cache.h"

#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <format>

#if __has_include(<llvm-c/blake3.h>) && !defined(VAMS_LLVM_FORCE_DECLS)
#include <llvm-c/blake3.h>
#else
// llvm-c/blake3.h, as include/vams/backend/llvm_c.h stands in for the other headers. The
// hasher is 1912 bytes; Hasher reserves 2048.
extern "C" {
typedef struct llvm_blake3_hasher llvm_blake3_hasher;
void llvm_blake3_hasher_init(llvm_blake3_hasher* self);
void llvm_blake3_hasher_update(llvm_blake3_hasher* self, const void* input, size_t input_len);
void llvm_blake3_hasher_finalize(const llvm_blake3_hasher* self, uint8_t* out, size_t out_len);
}
#endif

namespace vams::be {
namespace fs = std::filesystem;

namespace {
constexpr std::string_view kRecordMagic = "vamsc-record-2\n";
constexpr time_t kTouchAfter = 3600, kPruneEvery = 3600, kStaleTmp = 3600;
constexpr time_t kMaxAge = 14 * 24 * 3600;

// The whole file, or false. No stream: a warm build is mostly these reads.
bool readFile(const fs::path& path, std::string& out, struct stat* info = nullptr) {
  int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  struct stat st {};
  bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
  if (ok) {
    out.resize(static_cast<size_t>(st.st_size));
    size_t at = 0;
    while (at < out.size()) {
      ssize_t n = ::read(fd, out.data() + at, out.size() - at);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      at += static_cast<size_t>(n);
    }
    ok = at == out.size();
  }
  ::close(fd);
  if (info) *info = st;
  return ok;
}
// Recently used entries survive a prune; the time is written at most once an hour.
void touch(const fs::path& path, const struct stat& st) {
  if (st.st_mtime + kTouchAfter < time(nullptr)) utimensat(AT_FDCWD, path.c_str(), nullptr, 0);
}
}  // namespace

std::string Hash256::hex() const {
  static constexpr char kDigits[] = "0123456789abcdef";
  std::string s(64, '0');
  for (size_t i = 0; i < bytes.size(); ++i) s[2 * i] = kDigits[bytes[i] >> 4], s[2 * i + 1] = kDigits[bytes[i] & 15];
  return s;
}

#if __has_include(<llvm-c/blake3.h>) && !defined(VAMS_LLVM_FORCE_DECLS)
static_assert(sizeof(llvm_blake3_hasher) <= 2048);
#endif
Hasher::Hasher() {
  llvm_blake3_hasher_init(reinterpret_cast<llvm_blake3_hasher*>(state_.data()));
}
Hasher& Hasher::field(std::string_view s) {
  uint64_t n = s.size();
  llvm_blake3_hasher_update(reinterpret_cast<llvm_blake3_hasher*>(state_.data()), &n, sizeof n);
  llvm_blake3_hasher_update(reinterpret_cast<llvm_blake3_hasher*>(state_.data()), s.data(), s.size());
  return *this;
}
Hash256 Hasher::finish() const {
  Hash256 h;
  llvm_blake3_hasher_finalize(reinterpret_cast<const llvm_blake3_hasher*>(state_.data()), h.bytes.data(),
                              h.bytes.size());
  return h;
}
Hash256 hashOf(std::string_view bytes) {
  alignas(8) std::array<unsigned char, 2048> state;
  auto* h = reinterpret_cast<llvm_blake3_hasher*>(state.data());
  llvm_blake3_hasher_init(h);
  llvm_blake3_hasher_update(h, bytes.data(), bytes.size());
  Hash256 out;
  llvm_blake3_hasher_finalize(h, out.bytes.data(), out.bytes.size());
  return out;
}

std::unique_ptr<ObjectCache> ObjectCache::open(const CacheOptions& options, std::string& why) {
  if (!options.enabled) {
    why = "switched off";
    return nullptr;
  }
  std::unique_ptr<ObjectCache> c(new ObjectCache(options));
  fs::path dir = options.dir;
  const bool own = dir.empty();  // the per-user directory: nobody else may write to it
  if (own) {
    const char* xdg = std::getenv("XDG_CACHE_HOME");
    const char* home = std::getenv("HOME");
    if (xdg && xdg[0] == '/')
      dir = fs::path(xdg) / "vamsc";  // a relative path is invalid (XDG base directory specification)
    else if (home && home[0] == '/')
      dir = fs::path(home) / ".cache" / "vamsc";
    else {
      why = "neither $XDG_CACHE_HOME nor $HOME is set";
      return nullptr;
    }
  }
  std::error_code ec;
  if (!fs::exists(dir, ec)) {
    fs::create_directories(dir.parent_path(), ec);
    if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) {  // EEXIST: another vamsc was faster
      why = "cannot create " + dir.string();
      return nullptr;
    }
  }
  struct stat st {};
  if (::stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
    why = dir.string() + " is not a directory";
    return nullptr;
  }
  // What the cache holds is linked into programs: the default directory must be the user's alone.
  if (own && (st.st_uid != geteuid() || (st.st_mode & (S_IWGRP | S_IWOTH)) != 0)) {
    why = dir.string() + " is not the user's own (or others may write to it)";
    return nullptr;
  }
  c->root_ = fs::absolute(dir, ec) / "v1";
  for (const char* sub : {"ac", "cas", "tmp"}) fs::create_directories(c->root_ / sub, ec);
  if (ec || ::access((c->root_ / "tmp").c_str(), W_OK) != 0) {
    why = "cannot write to " + dir.string();
    return nullptr;
  }
  return c;
}

ObjectCache::~ObjectCache() {
  prune();
}

void ObjectCache::mismatch(std::string what) {
  std::lock_guard<std::mutex> lock(mismatchLock_);
  mismatches_.push_back(std::move(what));
}
std::vector<std::string> ObjectCache::mismatches() const {
  std::lock_guard<std::mutex> lock(mismatchLock_);
  std::vector<std::string> out = mismatches_;
  std::sort(out.begin(), out.end());  // found by several threads
  return out;
}

fs::path ObjectCache::recordPath(const Hash256& key) const {
  std::string h = key.hex();
  return root_ / "ac" / h.substr(0, 2) / h.substr(2);
}
fs::path ObjectCache::blobPath(const Hash256& hash) const {
  std::string h = hash.hex();
  return root_ / "cas" / h.substr(0, 2) / h.substr(2);
}

// Which key a record is of is part of its check: one that stands in another's place is damaged.
static Hash256 checkOf(std::string_view body, const Hash256& key) {
  return Hasher().field(body).field(key.view()).finish();
}

// A record: the magic line, its kind, per blob the hash and the size, then checkOf() all that.
bool ObjectCache::get(Kind kind, const Hash256& key, std::vector<std::string>& blobs, std::vector<Blob>* refs) {
  constexpr size_t kPer = 32 + 8;
  Counter& counter = count_[static_cast<size_t>(kind)];
  auto miss = [&] {
    ++counter.misses;
    return false;
  };
  auto bad = [&](const fs::path& p) {  // damaged: gone, so that the next build writes it again
    ++damaged_;
    ::unlink(p.c_str());
    return miss();
  };
  fs::path at = recordPath(key);
  std::string text;
  struct stat st {};
  if (!readFile(at, text, &st)) return miss();
  const size_t head = kRecordMagic.size() + 1;
  if (text.size() < head + kPer + 32 || (text.size() - head - 32) % kPer != 0 || !text.starts_with(kRecordMagic) ||
      text[kRecordMagic.size()] != static_cast<char>(kind))
    return bad(at);
  std::string_view body(text.data(), text.size() - 32);
  if (checkOf(body, key).view() != std::string_view(text).substr(body.size())) return bad(at);
  size_t n = (body.size() - head) / kPer;
  std::vector<std::string> out(n);
  std::vector<Blob> list(n);
  for (size_t i = 0; i < n; ++i) {
    std::memcpy(list[i].hash.bytes.data(), body.data() + head + i * kPer, 32);
    std::memcpy(&list[i].size, body.data() + head + i * kPer + 32, 8);
    fs::path p = blobPath(list[i].hash);
    struct stat bs {};
    if (!readFile(p, out[i], &bs)) return miss();  // evicted
    if (out[i].size() != list[i].size || !(hashOf(out[i]) == list[i].hash)) return bad(p);
    touch(p, bs);
    readBytes_ += out[i].size();
  }
  touch(at, st);
  ++counter.hits;
  blobs = std::move(out);
  if (refs) *refs = std::move(list);
  return true;
}

bool ObjectCache::writeFile(const fs::path& to, std::string_view bytes) {
  static std::atomic<uint64_t> serial{0};  // of the process: it may have several caches open
  // A name that is taken belongs to a process that crashed or, where containers share the directory, to one at work that
  // has the same id: it is left alone (prune() removes what is old).
  fs::path tmp;
  int fd = -1;
  for (int attempt = 0; fd < 0 && attempt < 100; ++attempt) {
    timespec now{};
    clock_gettime(CLOCK_REALTIME, &now);
    tmp = root_ / "tmp" / std::format("{}.{}.{:x}", getpid(), serial++, now.tv_nsec);
    fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0 && errno != EEXIST) break;
  }
  if (fd < 0) return false;
  size_t at = 0;
  while (at < bytes.size()) {
    ssize_t n = ::write(fd, bytes.data() + at, bytes.size() - at);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) break;  // a full disk, a quota
    at += static_cast<size_t>(n);
  }
  bool ok = ::close(fd) == 0 && at == bytes.size();
  if (ok && ::rename(tmp.c_str(), to.c_str()) != 0) {  // most often: the first entry of its subdirectory
    ::mkdir(to.parent_path().c_str(), 0700);
    ok = ::rename(tmp.c_str(), to.c_str()) == 0;
  }
  if (!ok)
    ::unlink(tmp.c_str());
  else
    writtenBytes_ += bytes.size();
  return ok;
}

ObjectCache::Blob ObjectCache::putBlob(std::string_view bytes) {
  Blob b{hashOf(bytes), bytes.size()};
  fs::path p = blobPath(b.hash);
  struct stat st {};
  if (::stat(p.c_str(), &st) == 0 && static_cast<uint64_t>(st.st_size) == b.size)
    touch(p, st);
  else
    writeFile(p, bytes);
  return b;
}

void ObjectCache::putRecord(Kind kind, const Hash256& key, std::span<const Blob> blobs) {
  std::string text(kRecordMagic);
  text.push_back(static_cast<char>(kind));
  for (const Blob& b : blobs) {
    text.append(b.hash.view());
    text.append(reinterpret_cast<const char*>(&b.size), 8);
  }
  text.append(checkOf(text, key).view());
  writeFile(recordPath(key), text);
}

// Entries unused for two weeks go, then the least recently used ones down to the size limit.
// Once an hour, or as soon as a quarter of the limit was written since the last time: the
// stamp file is as long as that amount in units of 64 KiB (every run appends its share, so
// a burst of builds is noticed without a scan or a lock).
// Runs when a build ends, at most once an hour per directory and in one process at a time.
void ObjectCache::prune(bool force) {
  fs::path stamp = root_ / "stamp";
  struct stat st {};
  const time_t now = time(nullptr);
  if (uint64_t units = (writtenBytes_ + 65535) / 65536; units != 0)
    if (int fd = ::open(stamp.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600); fd >= 0) {
      const bool existed = ::fstat(fd, &st) == 0;
      const timespec keep[2] = {st.st_atim, st.st_mtim};
      std::string share(std::min<uint64_t>(units, 1 << 20), '\0');
      if (::write(fd, share.data(), share.size()) > 0 && existed)
        futimens(fd, keep);  // the time stays that of the last prune
      ::close(fd);
    }
  const uint64_t burst = std::max<uint64_t>(options_.maxBytes / 4 / 65536, 1);
  if (!force && ::stat(stamp.c_str(), &st) == 0 && st.st_mtime + kPruneEvery > now &&
      static_cast<uint64_t>(st.st_size) < burst)
    return;
  int fd = ::open(stamp.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0) return;
  if (flock(fd, LOCK_EX | LOCK_NB) != 0) {  // another vamsc is at it
    ::close(fd);
    return;
  }
  if (::ftruncate(fd, 0) != 0) return void(::close(fd));
  futimens(fd, nullptr);
  struct Entry {
    fs::path path;
    time_t used;
    uint64_t size;
  };
  std::vector<Entry> entries;
  uint64_t total = 0;
  std::error_code ec;
  for (const char* sub : {"ac", "cas"})
    for (fs::recursive_directory_iterator it(root_ / sub, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
      struct stat es {};
      if (::lstat(it->path().c_str(), &es) != 0 || !S_ISREG(es.st_mode)) continue;
      if (es.st_mtime + kMaxAge < now) {
        ::unlink(it->path().c_str());
        continue;
      }
      uint64_t disk = static_cast<uint64_t>(es.st_blocks) * 512;
      entries.push_back({it->path(), es.st_mtime, disk});
      total += disk;
    }
  ec.clear();
  for (fs::directory_iterator it(root_ / "tmp", ec), end; !ec && it != end; it.increment(ec)) {
    struct stat es {};
    if (::lstat(it->path().c_str(), &es) == 0 && es.st_mtime + kStaleTmp < now) ::unlink(it->path().c_str());
  }
  if (total > options_.maxBytes) {
    std::sort(entries.begin(), entries.end(),
              [](const Entry& a, const Entry& b) { return a.used != b.used ? a.used < b.used : a.path < b.path; });
    for (const Entry& e : entries) {
      if (total <= options_.maxBytes) break;
      if (::unlink(e.path.c_str()) == 0) total -= std::min(total, e.size);
    }
  }
  flock(fd, LOCK_UN);
  ::close(fd);
}

std::string ObjectCache::statsReport() const {
  auto of = [&](Kind k) -> const Counter& {
    return count_[static_cast<size_t>(k)];
  };
  auto row = [&](const char* what, Kind k) {
    return std::format("  {:<8} {:>6} hits {:>6} misses\n", what, of(k).hits.load(), of(k).misses.load());
  };
  std::string s = "object cache " + root_.parent_path().string() + ":\n";
  s += row("units", Kind::Unit) + row("modules", Kind::Module) + row("links", Kind::Link);
  s += std::format("  read {} bytes, wrote {} bytes, {} damaged entries dropped\n", readBytes_.load(),
                   writtenBytes_.load(), damaged_.load());
  uint64_t bytes = 0, files = 0;
  std::error_code ec;
  for (fs::recursive_directory_iterator it(root_, fs::directory_options::skip_permission_denied, ec), end;
       !ec && it != end; it.increment(ec)) {
    struct stat es {};
    if (::lstat(it->path().c_str(), &es) != 0 || !S_ISREG(es.st_mode)) continue;
    bytes += static_cast<uint64_t>(es.st_blocks) * 512;
    ++files;
  }
  s += std::format("  holds {} files, {:.1f} MiB on disk (limit {} MiB)\n", files,
                   static_cast<double>(bytes) / 1048576.0, options_.maxBytes / 1048576);
  return s;
}

std::string fileIdentity(const fs::path& path) {
  std::error_code ec;
  fs::path real = fs::canonical(path, ec);
  struct stat st {};
  if (ec || ::stat(real.c_str(), &st) != 0) return "missing:" + path.string();
  return std::format("{}:{}:{}.{}", real.string(), st.st_size, st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
}

std::string imageIdentity(const void* address) {
  struct Query {
    const void* address;
    std::string id;
  } q{address, {}};
  dl_iterate_phdr(
      [](dl_phdr_info* info, size_t, void* data) {
        auto& query = *static_cast<Query*>(data);
        auto at = reinterpret_cast<uintptr_t>(query.address);
        bool here = false;
        for (int i = 0; i < info->dlpi_phnum; ++i) {
          const ElfW(Phdr)& ph = info->dlpi_phdr[i];
          uintptr_t begin = info->dlpi_addr + ph.p_vaddr;
          here = here || (ph.p_type == PT_LOAD && at >= begin && at < begin + ph.p_memsz);
        }
        if (!here) return 0;
        for (int i = 0; i < info->dlpi_phnum; ++i) {
          const ElfW(Phdr)& ph = info->dlpi_phdr[i];
          if (ph.p_type != PT_NOTE) continue;
          const char* p = reinterpret_cast<const char*>(info->dlpi_addr + ph.p_vaddr);
          const char* end = p + ph.p_memsz;
          const size_t align = ph.p_align == 8 ? 8 : 4;
          auto up = [&](size_t n) {
            return (n + align - 1) / align * align;
          };
          while (p + sizeof(ElfW(Nhdr)) <= end) {
            ElfW(Nhdr) note;
            std::memcpy(&note, p, sizeof note);
            const char* name = p + sizeof note;
            const char* desc = p + up(sizeof note + note.n_namesz);
            if (desc + note.n_descsz > end) break;
            if (note.n_type == NT_GNU_BUILD_ID && note.n_namesz == 4 && std::memcmp(name, "GNU", 4) == 0) {
              query.id = "build-id:";
              for (size_t k = 0; k < note.n_descsz; ++k)
                query.id += std::format("{:02x}", static_cast<unsigned char>(desc[k]));
              return 1;
            }
            p = desc + up(note.n_descsz);
          }
        }
        return 1;
      },
      &q);
  if (!q.id.empty()) return q.id;
  Dl_info info{};
  if (dladdr(address, &info) == 0 || !info.dli_fname) return "unknown";
  std::error_code ec;
  fs::path file = info.dli_fname;
  if (!fs::exists(file, ec)) file = "/proc/self/exe";  // the program itself: argv[0]
  return fileIdentity(file);
}

}  // namespace vams::be
