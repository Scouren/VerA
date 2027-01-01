// File input and output of IEEE 1364-2005 17.2 (sim/fileio.h).
#include "vams/sim/fileio.h"
#include "vams/sim/transcript.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <utility>

namespace vams::sim {

std::string FileTable::resolve(const std::string& name, bool forRead) const {
  std::string path = workDir.empty() || name.empty() || name[0] == '/' ? name : workDir + "/" + name;
  if (forRead && !sourceDir.empty() && !name.empty() && name[0] != '/') {
    if (std::FILE* probe = std::fopen(path.c_str(), "rb"))
      std::fclose(probe);
    else
      path = sourceDir + "/" + name;
  }
  if (forRead && !name.empty() && std::ranges::find(inputs, path) == inputs.end()) inputs.push_back(path);
  return path;
}

bool FileTable::opened(File& f) {
  if (std::exchange(f.pending, false)) {
    const std::string path = resolve(f.name, f.type[0] == 'r');
    if (f.type[0] != 'r' || f.type.contains('+')) outputs.push_back(path);
    if (f.type[0] == 'a') {
      std::error_code none;
      uint64_t size = std::filesystem::file_size(path, none);
      if (none) size = 0;
      if (!cutTo.empty()) {
        if (cutTo.front().second < size) std::filesystem::resize_file(path, size = cutTo.front().second, none);
        cutTo.erase(cutTo.begin());
      }
      appended.emplace_back(path, size);
    }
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
  if (!log_) log_ = std::fopen(resolve(logName, false).c_str(), "w");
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

void FileTable::takeRun(FileTable& other) {
  takeLog(other);
  quiet = other.quiet, usedStdin_ = other.usedStdin_;
  inputs = std::move(other.inputs), outputs = std::move(other.outputs);
  appended = std::move(other.appended), cutTo = std::move(other.cutTo);
}

void FileTable::write(uint32_t fd, std::string_view text) {
  if (fd & kFdBit) {
    uint32_t n = fd & ~kFdBit;
    if (n == 1) {
      if (toStdout && !quiet) toStdout(text);
      toLog(text);
    } else if (n == 2) {
      if (quiet) return;
      flushTranscript();
      std::fwrite(text.data(), 1, text.size(), stderr);
    } else if (File* f = find(fd)) {
      std::fwrite(text.data(), 1, text.size(), f->f);
    }
    return;
  }
  if ((fd & 1u) && toStdout && !quiet) toStdout(text);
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
  int c = std::fgetc(f->f);
  f->lastError = c == EOF && std::ferror(f->f) ? errno : 0;
  return c == EOF ? kEof : c;
}

int FileTable::ungetc(int c, uint32_t fd) {
  File* f = input(fd);
  if (!f) return kEof;
  int r = std::ungetc(c, f->f);
  return r == EOF ? kEof : r;
}

std::string FileTable::gets(uint32_t fd, size_t max) {
  File* f = input(fd);
  std::string s;
  if (!f) return s;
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
  return std::fread(dst, 1, n, f->f);
}

}  // namespace vams::sim
