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
  if (name.empty() || name[0] == '/') return name;
  std::string path = workDir.empty() ? name : workDir + "/" + name;
  if (forRead && !sourceDir.empty()) {
    if (std::FILE* probe = std::fopen(path.c_str(), "rb")) {
      std::fclose(probe);
      return path;
    }
    return sourceDir + "/" + name;
  }
  return path;
}

bool FileTable::opened(File& f) {
  if (std::exchange(f.pending, false)) f.f = std::fopen(resolve(f.name, f.type[0] == 'r').c_str(), f.type.c_str());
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

void FileTable::write(uint32_t fd, std::string_view text) {
  if (fd & kFdBit) {
    uint32_t n = fd & ~kFdBit;
    if (n == 1) {
      if (toStdout) toStdout(text);
      toLog(text);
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

// ---- scanning (17.2.4.3) -----------------------------------------------------------------------
namespace {
bool isSpace(int c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}
int skipSpace(CharSource& src) {
  int c;
  do c = src.get();
  while (c >= 0 && isSpace(c));
  return c;
}
int digitValue(int c, unsigned base) {
  int d = -1;
  if (c >= '0' && c <= '9')
    d = c - '0';
  else if (c >= 'a' && c <= 'f')
    d = c - 'a' + 10;
  else if (c >= 'A' && c <= 'F')
    d = c - 'A' + 10;
  return d >= 0 && d < static_cast<int>(base) ? d : -1;
}
}  // namespace

LogicVec signedDecimal(std::string_view digits, bool negative, uint32_t width) {
  LogicVec v;
  char bad = 0;
  if (!lv::parseDigits(digits, 10, v, bad)) return LogicVec::filled(std::max<uint32_t>(width, 32), Bit::X);
  if (v.hasUnknown())
    return LogicVec::filled(std::max<uint32_t>(width, 1), v.bit(0));  // a decimal x or z is every bit (3.5.1)
  v = lv::resize(v, std::max({v.width() + 1, width, 32u}), false);    // as wide as the target, and with a sign bit
  return negative ? lv::neg(v) : v;
}

int scan(CharSource& src, std::string_view fmt, const std::vector<uint32_t>& widths, std::vector<ScanItem>& items) {
  int converted = 0;
  bool anyInput = false;
  size_t dest = 0;
  for (size_t i = 0; i < fmt.size(); ++i) {
    char f = fmt[i];
    if (isSpace(static_cast<unsigned char>(f))) {
      int c = skipSpace(src);
      if (c >= 0) src.unget(c);
      continue;
    }
    if (f != '%') {
      int c = src.get();
      if (c < 0) return anyInput || converted ? converted : FileTable::kEof;
      anyInput = true;
      if (c != static_cast<unsigned char>(f)) {
        src.unget(c);
        return converted;
      }
      continue;
    }
    ++i;
    if (i >= fmt.size()) break;
    bool suppress = false;
    if (fmt[i] == '*') suppress = true, ++i;
    size_t maxWidth = 0;
    while (i < fmt.size() && fmt[i] >= '0' && fmt[i] <= '9')
      maxWidth = maxWidth * 10 + static_cast<size_t>(fmt[i++] - '0');
    if (i >= fmt.size()) break;
    char conv = static_cast<char>(fmt[i] >= 'A' && fmt[i] <= 'Z' ? fmt[i] - 'A' + 'a' : fmt[i]);
    if (conv == '%') {
      int c = skipSpace(src);
      if (c < 0) return anyInput || converted ? converted : FileTable::kEof;
      anyInput = true;
      if (c != '%') {
        src.unget(c);
        return converted;
      }
      continue;
    }
    uint32_t destWidth = dest < widths.size() ? widths[dest] : 32;
    ScanItem it;
    it.conv = conv;
    if (conv == 'm') {  // the hierarchical name: consumes nothing (the caller fills it in)
      if (!suppress) items.push_back(it), ++dest, ++converted;
      continue;
    }
    if (conv == 'c') {
      int c = src.get();
      if (c < 0) return anyInput || converted ? converted : FileTable::kEof;
      anyInput = true;
      it.value = LogicVec(8, static_cast<uint64_t>(c));
      if (!suppress) items.push_back(std::move(it)), ++dest, ++converted;
      continue;
    }
    if (conv == 'u' || conv == 'z') {  // raw binary, 2-state (%u) or 4-state (%z), little end first
      uint32_t w = destWidth ? destWidth : 32;
      uint32_t words = (w + 31) / 32;
      LogicVec v(w);
      bool any = false;
      for (uint32_t k = 0; k < words; ++k) {
        uint32_t aw = 0, bw = 0;
        bool ok = true;
        for (int b = 0; b < 4 && ok; ++b) {
          int c = src.get();
          if (c < 0)
            ok = false;
          else
            aw |= uint32_t(c) << (8 * b);
        }
        if (conv == 'z')
          for (int b = 0; b < 4 && ok; ++b) {
            int c = src.get();
            if (c < 0)
              ok = false;
            else
              bw |= uint32_t(c) << (8 * b);
          }
        if (!ok) break;
        any = true;
        for (uint32_t bit = 0; bit < 32 && k * 32 + bit < w; ++bit) {
          uint32_t av = aw >> bit & 1, bv = bw >> bit & 1;
          v.setBit(k * 32 + bit, static_cast<Bit>(av | bv << 1));
        }
      }
      if (!any) return anyInput || converted ? converted : FileTable::kEof;
      anyInput = true;
      it.value = std::move(v);
      if (!suppress) items.push_back(std::move(it)), ++dest, ++converted;
      continue;
    }
    int c = skipSpace(src);
    if (c < 0) return anyInput || converted ? converted : FileTable::kEof;
    anyInput = true;
    size_t limit = maxWidth ? maxWidth : SIZE_MAX;
    std::string text;
    if (conv == 's') {
      while (c >= 0 && !isSpace(c) && text.size() < limit) text += static_cast<char>(c), c = src.get();
      if (c >= 0) src.unget(c);
      it.value = LogicVec::fromString(text);
      if (!suppress) items.push_back(std::move(it)), ++dest, ++converted;
      continue;
    }
    if (conv == 'e' || conv == 'f' || conv == 'g' || conv == 't') {
      auto accept = [&](auto pred) {
        while (c >= 0 && text.size() < limit && pred(c)) text += static_cast<char>(c), c = src.get();
      };
      if (c == '+' || c == '-') text += static_cast<char>(c), c = src.get();
      accept([](int ch) { return ch >= '0' && ch <= '9'; });
      if (c == '.' && text.size() < limit)
        text += '.', c = src.get(), accept([](int ch) { return ch >= '0' && ch <= '9'; });
      const bool mantissa = std::ranges::any_of(text, [](char ch) { return ch >= '0' && ch <= '9'; });
      if (mantissa && (c == 'e' || c == 'E') && text.size() < limit) {
        text += 'e';
        c = src.get();
        if (c == '+' || c == '-') text += static_cast<char>(c), c = src.get();
        accept([](int ch) { return ch >= '0' && ch <= '9'; });
      }
      if (c >= 0) src.unget(c);
      if (!mantissa) return converted;
      it.isReal = true;
      it.real = std::strtod(text.c_str(), nullptr);
      if (!suppress) items.push_back(std::move(it)), ++dest, ++converted;
      continue;
    }
    if (conv == 'v') {  // three characters, as %v writes them: the value they stand for (17.2.4.3)
      while (c >= 0 && !isSpace(c) && text.size() < std::min<size_t>(limit, 3))
        text += static_cast<char>(c), c = src.get();
      if (c >= 0) src.unget(c);
      if (text.size() != 3) return converted;
      it.value = LogicVec::fromBit(text[2] == '0'   ? Bit::Zero
                                   : text[2] == '1' ? Bit::One
                                   : text[2] == 'Z' ? Bit::Z
                                                    : Bit::X);
      if (!suppress) items.push_back(std::move(it)), ++dest, ++converted;
      continue;
    }
    unsigned base = conv == 'b' ? 2 : conv == 'o' ? 8 : conv == 'h' || conv == 'x' ? 16 : conv == 'd' ? 10 : 0;
    if (base == 0) {  // an unknown conversion: the scan stops
      src.unget(c);
      return converted;
    }
    size_t used = 0;  // characters of the field: a sign and `_` count (17.2.4.3, maximum field width)
    bool negative = false;
    if (base == 10 && (c == '-' || c == '+')) {
      negative = c == '-';
      ++used;
      c = src.get();
    }
    auto isUnknown = [](int ch) {
      return ch == 'x' || ch == 'X' || ch == 'z' || ch == 'Z' || ch == '?';
    };
    std::string digits;
    for (; c >= 0 && used < limit; c = src.get(), ++used) {
      if (c == '_') continue;
      const bool unknown = isUnknown(c);
      if (digitValue(c, base) < 0 && !unknown) break;
      if (base == 10 && !digits.empty() && (unknown || isUnknown(digits[0]))) break;  // digits, or a single x or z
      digits += static_cast<char>(c);
    }
    if (c >= 0) src.unget(c);
    if (digits.empty()) return converted;
    if (base == 10) {
      it.value = signedDecimal(digits, negative, destWidth);
    } else {
      char bad = 0;
      lv::parseDigits(digits, base, it.value, bad);
    }
    if (!suppress) items.push_back(std::move(it)), ++dest, ++converted;
  }
  return converted;
}

}  // namespace vams::sim
