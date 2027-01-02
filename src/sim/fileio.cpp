// File input and output of IEEE 1364-2005 17.2 (sim/fileio.h).
#include "vams/sim/fileio.h"
#include "vams/sim/transcript.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <utility>

#include <fcntl.h>
#include <unistd.h>

namespace vams::sim {

std::string FileTable::resolve(const std::string& name, bool forRead) const {
  std::string path = workDir.empty() || name.empty() || name[0] == '/' ? name : workDir + "/" + name;
  if (forRead && !sourceDir.empty() && !name.empty() && name[0] != '/') {
    if (std::FILE* probe = std::fopen(path.c_str(), "rb"))
      std::fclose(probe);
    else
      path = sourceDir + "/" + name;
  }
  return path;
}

bool FileTable::opened(File& f) {
  if (std::exchange(f.pending, false)) {
    const std::string path = resolve(f.name, f.type[0] == 'r');
    if (f.type[0] != 'r' || f.type.contains('+')) wrote(path, f.type[0] == 'w');
    f.f = std::fopen(path.c_str(), f.type.c_str());
  }
  return f.f != nullptr;
}
FileTable::File* FileTable::find(uint32_t fd) {
  for (File& f : files_)
    if (f.id == fd && opened(f)) return &f;
  return nullptr;
}
const FileTable::File* FileTable::find(uint32_t fd) const {
  for (const File& f : files_)
    if (f.id == fd && (f.f || f.pending)) return &f;
  return nullptr;
}

uint32_t FileTable::findMcd(const std::string& name) const {
  for (const File& o : files_)
    if (o.isMcd && (o.f || o.pending) && o.name == name) return o.id;
  return 0;
}

void FileTable::sync() {
  for (File& f : files_)
    if (f.f) std::fflush(f.f);
}

bool FileTable::view(uint32_t fd, View& out) {
  if (vpiChannels && fd == 4) return false;
  const File* f = std::as_const(*this).find(fd);
  if (!f) return false;
  const bool plus = f->type.find('+') != std::string::npos;
  out = View{
      resolve(f->name, f->type[0] == 'r'), 0, f->type[0] == 'r' || plus, f->type[0] != 'r' || plus, f->type[0] == 'a',
      f->pending && f->type[0] == 'w'};
  std::error_code none;
  if (out.append)
    out.pos = static_cast<size_t>(std::filesystem::file_size(out.path, none));  // where it writes
  else if (f->f)
    out.pos = static_cast<size_t>(std::max(0L, std::ftell(f->f)));
  if (none) out.pos = 0;
  return true;
}

bool FileTable::name(uint32_t fd, std::string& out) const {
  if (fd == 1 || fd == (kFdBit | 1)) return out = "stdout", true;
  if ((vpiChannels && fd == 2) || fd == (kFdBit | 2)) return out = "stderr", true;
  if (vpiChannels && fd == 4) return out = logName, true;
  if (fd == kFdBit) return out = "stdin", true;
  if (!(fd & kFdBit) && (fd == 0 || (fd & (fd - 1)) != 0)) return false;  // not one channel
  const File* f = find(fd);
  if (!f) return false;
  out = f->name;
  return true;
}

uint32_t FileTable::closeMcd(uint32_t mcd) {
  if (mcd & kFdBit) {
    if (!find(mcd)) return mcd;
    close(mcd);
    return 0;
  }
  uint32_t left = 0;
  for (uint32_t bit = 0; bit < 31; ++bit) {
    uint32_t m = 1u << bit;
    if (!(mcd & m)) continue;
    if (m == 1 || (vpiChannels && (m == 2 || m == 4)) || !find(m)) {
      left |= m;
      continue;
    }
    close(m);
  }
  return left;
}

uint32_t FileTable::reserve(const std::string& name, const std::string& type, bool channel, uint32_t again) {
  for (File& f : files_)
    if (f.id == again && f.isMcd == channel && (f.pending || (f.f && f.name == name && f.type == type))) {
      f.name = name;
      f.type = type;
      return again;
    }
  File f;
  f.name = name;
  f.type = type;
  f.isMcd = channel;
  f.pending = true;
  if (channel) {
    uint32_t used = vpiChannels ? 7 : 1;
    for (const File& o : files_)
      if (o.isMcd && (o.f || o.pending)) used |= o.id;
    uint32_t bit = 1;
    while (bit < 31 && (used & (1u << bit))) ++bit;
    if (bit >= 31) return 0;
    f.id = 1u << bit;
  } else {
    f.id = kFdBit | nextFd_++;
  }
  files_.push_back(std::move(f));
  return files_.back().id;
}

uint32_t FileTable::openMcd(const std::string& name) {
  const uint32_t channel = reserve(name, "w", true);
  if (!channel || find(channel)) return channel;
  files_.pop_back();
  return 0;
}

uint32_t FileTable::open(const std::string& name, const std::string& type) {
  if (!isType(type)) return 0;
  const uint32_t fd = reserve(name, type, false);
  if (find(fd)) return fd;
  files_.pop_back();
  --nextFd_;
  return 0;
}

bool FileTable::isOpen(uint32_t fd) const {
  if (fd & kFdBit) {
    uint32_t n = fd & ~kFdBit;
    return n <= 2 || find(fd) != nullptr;
  }
  return fd != 0;
}

void FileTable::close(uint32_t fd) {
  for (File& f : files_)
    if (f.id == fd || (f.isMcd && !(fd & kFdBit) && (f.id & fd))) {
      if (f.f) std::fclose(f.f);
      f.f = nullptr;
      f.pending = false;
    }
}

void FileTable::closeAll() {
  if (log_) {
    std::fclose(log_);
    log_ = nullptr;
  }
  for (File& f : files_)
    if (f.f) {
      std::fclose(f.f);
      f.f = nullptr;
    }
  files_.clear();
}

bool FileTable::startLog(const std::string* name) {
  if (name) {
    if (log_) std::fclose(log_);
    log_ = nullptr;
    logName = *name;
  }
  if (const std::string path = resolve(logName, false); !log_) wrote(path, true), log_ = std::fopen(path.c_str(), "w");
  logging = log_ != nullptr;
  return logging;
}

void FileTable::toLog(std::string_view text) {
  if (logging && log_) std::fwrite(text.data(), 1, text.size(), log_);
}

void FileTable::takeLog(FileTable& other) {
  log_ = std::exchange(other.log_, nullptr);
  logName = other.logName;
  logging = std::exchange(other.logging, false);
}

void FileTable::write(uint32_t fd, std::string_view text) {
  if (fd & kFdBit) {
    uint32_t n = fd & ~kFdBit;
    if (n == 1) {
      if (toStdout) toStdout(text);
      toLog(text);
    } else if (n == 2 && toStderr) {
      toStderr(text);
    } else if (n == 2) {
      flushTranscript();
      std::fwrite(text.data(), 1, text.size(), stderr);
    } else if (File* f = find(fd)) {
      std::fwrite(text.data(), 1, text.size(), f->f);
    }
    return;
  }
  if ((fd & 1u) && toStdout) toStdout(text);
  if (fd & 1u) toLog(text);
  if (vpiChannels && (fd & 2u)) flushTranscript(), std::fwrite(text.data(), 1, text.size(), stderr);
  if (vpiChannels && (fd & 4u) && !(logging && (fd & 1u))) {
    if (!log_) log_ = std::fopen(resolve(logName, false).c_str(), "w");
    if (log_) std::fwrite(text.data(), 1, text.size(), log_);
  }
  for (File& f : files_)
    if (f.isMcd && (f.id & fd) && opened(f)) std::fwrite(text.data(), 1, text.size(), f.f);
}

void FileTable::flush(uint32_t fd) {
  if (fd == 0 || fd == (kFdBit | 1u) || (!(fd & kFdBit) && (fd & 1u))) flushTranscript();
  if (log_ && (fd == 0 || (!(fd & kFdBit) && (fd & 4u)))) std::fflush(log_);  // the VPI's log file (mcd 4)
  for (File& f : files_)
    if (f.f && (fd == 0 || f.id == fd || (f.isMcd && !(fd & kFdBit) && (f.id & fd)))) std::fflush(f.f);
}

int FileTable::getc(uint32_t fd) {
  File* f = input(fd);
  if (!f) return kEof;
  f->pushed = kEof;
  int c = std::fgetc(f->f);
  f->lastError = c == EOF && std::ferror(f->f) ? errno : 0;
  return c == EOF ? kEof : c;
}

int FileTable::ungetc(int c, uint32_t fd) {
  File* f = input(fd);
  if (!f) return kEof;
  int r = f->pushed = std::ungetc(c, f->f);
  return r == EOF ? kEof : r;
}

std::string FileTable::gets(uint32_t fd, size_t max) {
  File* f = input(fd);
  std::string s;
  if (!f) return s;
  f->pushed = kEof;
  while (s.size() < max) {
    int c = std::fgetc(f->f);
    if (c == EOF) break;
    s += static_cast<char>(c);
    if (c == '\n') break;
  }
  return s;
}

int64_t FileTable::tell(uint32_t fd) {
  File* f = input(fd);
  if (!f) return -1;
  long p = std::ftell(f->f);
  return p;
}

int FileTable::seek(uint32_t fd, int64_t offset, int whence) {
  File* f = input(fd);
  if (!f || whence < 0 || whence > 2) return -1;
  f->pushed = kEof;
  int r = std::fseek(f->f, static_cast<long>(offset), whence == 0 ? SEEK_SET : whence == 1 ? SEEK_CUR : SEEK_END);
  f->lastError = r ? errno : 0;
  return r ? -1 : 0;
}

bool FileTable::eof(uint32_t fd) {
  File* f = input(fd);
  if (!f) return true;
  return std::feof(f->f) != 0;
}

int FileTable::error(uint32_t fd, std::string& message) {
  File* f = input(fd);
  int code = f ? f->lastError : (isOpen(fd) ? 0 : EBADF);
  message = code ? std::strerror(code) : "";
  return code;
}

size_t FileTable::read(uint32_t fd, uint8_t* dst, size_t n) {
  File* f = input(fd);
  if (!f) return 0;
  f->pushed = kEof;
  return std::fread(dst, 1, n, f->f);
}

// ---- a run that is saved ------------------------------------------------------------------------------
namespace {
constexpr uint64_t kTail = 4096;  // ponytail: a file that was changed further up is taken for the same one
uint64_t tailOf(const std::string& path, uint64_t size) {
  char bytes[kTail];
  const uint64_t n = std::min(size, kTail);
  std::FILE* f = std::fopen(path.c_str(), "rb");
  const bool all = f && !std::fseek(f, static_cast<long>(size - n), SEEK_SET) && std::fread(bytes, 1, n, f) == n;
  if (f) std::fclose(f);
  uint64_t h = 0xcbf29ce484222325;  // FNV-1a
  for (uint64_t i = 0; i < n; ++i) h = (h ^ static_cast<unsigned char>(bytes[i])) * 0x100000001b3;
  return all ? h | 1 : 0;
}
}  // namespace

FileState FileState::of(const std::string& path, bool written) {
  std::error_code none;
  FileState s{.path = path, .regular = std::filesystem::is_regular_file(path, none), .text = {}};
  if (s.regular) s.size = std::filesystem::file_size(path, none), s.tail = tailOf(path, s.size);
  if (!written || !s.regular || s.size > kKept) return s;
  s.text.resize(s.size);
  std::FILE* f = std::fopen(path.c_str(), "rb");
  if (!f || std::fread(s.text.data(), 1, s.size, f) != s.size) s.text.clear();
  if (f) std::fclose(f);
  return s;
}
bool FileState::stands() const {
  std::error_code none;
  return !regular || (std::filesystem::is_regular_file(path, none) && std::filesystem::file_size(path, none) >= size &&
                      tailOf(path, size) == tail);
}

FileTable::Saved FileTable::save() {
  sync();
  Saved s{.nextFd = nextFd_, .logName = logName, .logOpen = log_ != nullptr, .logging = logging};
  if (log_) std::fflush(log_), s.log = FileState::of(resolve(logName, false), false);
  for (const auto& [path, emptied] : written_) s.written.push_back(FileState::of(path, true));
  for (File& f : files_) {
    if (!f.f) continue;  // (reserve is for the analog half of a mixed design, which is not saved)
    Saved::Open& o = s.files.emplace_back(
        Saved::Open{.id = f.id, .name = f.name, .type = f.type, .isMcd = f.isMcd, .lastError = f.lastError});
    o.file = FileState::of(resolve(f.name, f.type[0] == 'r'), false);
    o.at = std::ftell(f.f), o.atEnd = std::feof(f.f) != 0, o.pushed = f.pushed;
  }
  return s;
}

std::string FileTable::restore(const Saved& s, const std::vector<FileState>& dumps) {
  namespace fs = std::filesystem;
  const auto writes = [](const Saved::Open& o) {
    return !isType(o.type) || o.type[0] != 'r' || o.type.contains('+');
  };
  const auto other = [](const std::string& path) {
    return "`" + path + "` is not what it was when the run was saved";
  };
  std::map<std::string, const FileState*>
      again;  // what is written on, and what this run has emptied before it came here
  for (const FileState& f : dumps) again[f.path] = &f;
  if (s.logOpen) again[s.log.path] = &s.log;
  for (const Saved::Open& o : s.files)
    if (writes(o)) again[o.file.path] = &o.file;
  for (const FileState& f : s.written)
    if (const auto mine = written_.find(f.path); again.contains(f.path) || (mine != written_.end() && mine->second))
      again[f.path] = &f;

  // First all of them are looked at, then something is done.
  for (const Saved::Open& o : s.files)
    if (!writes(o) && !again.contains(o.file.path) && !o.file.stands()) return other(o.file.path);
  std::vector<const FileState*> make, cut, fill;
  for (const auto& [path, f] : again) {
    const auto mine = written_.find(path);
    const bool opened = mine != written_.end(), emptied = opened && mine->second;
    std::error_code none;
    const bool there = fs::exists(fs::symlink_status(path, none)), whole = f->text.size() == f->size;
    if (there && ::access(path.c_str(), W_OK)) return other(path);
    if (!f->regular) {  // a device: this run has to have found the way there itself
      if (!opened) return other(path);
    } else if (!there && !f->size) {
      make.push_back(f);
    } else if (there && (emptied || f->size) && f->stands()) {
      cut.push_back(f);
    } else if (emptied && whole) {
      fill.push_back(f);
    } else if (!f->size && !(opened && fs::file_size(path, none) == 0)) {
      return "`" + path + "` is there already, and the run had written nothing to it";
    } else if (f->size) {
      return other(path);
    }
  }
  for (size_t i = 0; i < make.size(); ++i) {
    const int fd = ::open(make[i]->path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (fd >= 0 && !::close(fd)) continue;
    const std::string& path = make[i]->path;
    while (i-- > 0) std::remove(make[i]->path.c_str());
    return "cannot write `" + path + "`";
  }
  for (const FileState* f : cut) {
    std::error_code failed;
    fs::resize_file(f->path, f->size, failed);
    if (failed) return other(f->path);
  }
  for (const FileState* f : fill) {
    std::FILE* to = std::fopen(f->path.c_str(), "wb");
    const bool all = to && std::fwrite(f->text.data(), 1, f->size, to) == f->size;
    if (!to || std::fclose(to) || !all) return "cannot write `" + f->path + "`";
  }

  closeAll();
  for (const auto& [path, f] : again) wrote(path, false);
  nextFd_ = s.nextFd, logging = s.logOpen && s.logging;
  if (s.logOpen) logName = s.logName;
  if (s.logOpen && !(log_ = std::fopen(s.log.path.c_str(), "a"))) return other(s.log.path);
  for (const Saved::Open& o : s.files) {
    File f{.id = o.id, .name = o.name, .type = o.type, .isMcd = o.isMcd, .lastError = o.lastError};
    const int how = o.type.contains('+') ? O_RDWR : writes(o) ? O_WRONLY : O_RDONLY;
    const int fd = ::open(o.file.path.c_str(), how | O_CLOEXEC | (o.type[0] == 'a' ? O_APPEND : 0));
    f.f = fd < 0 ? nullptr : ::fdopen(fd, o.type.c_str());  // (that does not empty it)
    if (!f.f) return other(o.file.path);
    if (o.at >= 0) std::fseek(f.f, static_cast<long>(o.at + (o.pushed != kEof)), SEEK_SET);
    if (o.atEnd) std::fgetc(f.f);
    if (o.pushed != kEof) f.pushed = std::ungetc(o.pushed, f.f);
    files_.push_back(std::move(f));
  }
  return "";
}

}  // namespace vams::sim
