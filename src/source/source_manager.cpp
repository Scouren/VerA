#include "vams/source/source_manager.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "vams/base/hash.h"
#include "vams/simd/kernels.h"

namespace vams {

uint32_t SourceManager::newSegment(FileId file, std::string text) {
  if (text.size() >= 0x7FFFFFF0u - nextBase_) ice("source address space (2 GiB) exhausted");
  Segment seg;
  seg.base = nextBase_;
  seg.size = static_cast<uint32_t>(text.size());
  seg.file = file;
  seg.text = std::move(text);
  seg.text.append(kSourcePadding, '\0');
  nextBase_ += seg.size + 1;   // +1: the end-of-file position is addressable
  segments_.push_back(std::move(seg));
  return static_cast<uint32_t>(segments_.size() - 1);
}

FileId SourceManager::addVirtualFile(std::string path, std::string text) {
  FileId id(static_cast<uint32_t>(files_.size()));
  File f;
  f.path = std::move(path);
  f.hash = hashString(text);
  files_.push_back(std::move(f));
  files_.back().segment = newSegment(id, std::move(text));
  return id;
}

void SourceManager::markProtected(FileId file, SourceLoc envelope) {
  files_[file.v].envelope = envelope;
  files_[file.v].includedFrom = envelope;
  hasProtected_ = true;
}

SourceLoc SourceManager::protectedEnvelope(SourceLoc loc) const {
  if (!hasProtected_) return SourceLoc{};
  for (int guard = 0; loc.valid() && guard < 256; ++guard) {
    SourceLoc found;
    for (SourceLoc at = spelling(loc); at.valid();) {
      const File& f = files_[fileOf(at).v];
      if (!f.envelope.valid()) break;
      found = f.envelope;
      at = f.envelope;
    }
    if (found.valid()) return found;
    const ExpansionInfo* e = expansion(loc);
    if (!e) break;
    loc = e->callBegin;
  }
  return SourceLoc{};
}

std::string_view SourceManager::viewportAccess(SourceLoc loc, std::string_view object) const {
  if (!hasProtected_ || !loc.valid()) return {};
  const File& f = files_[fileOf(loc).v];
  for (const auto& [o, access] : f.viewports)
    if (o == object) return access;
  return {};
}

FileId SourceManager::findFile(const std::string& path) const {
  for (uint32_t i = 0; i < files_.size(); ++i)
    if (files_[i].path == path) return FileId(i);
  return FileId();
}

std::expected<FileId, std::string> SourceManager::loadFile(const std::string& path) {
  FileId existing = findFile(path);
  if (existing.valid()) return existing;
  std::error_code ec;
  if (std::filesystem::is_directory(path, ec)) return std::unexpected(std::string("is a directory"));
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::unexpected(std::string(std::strerror(errno)));
  std::string text;
  uintmax_t size = std::filesystem::file_size(path, ec);
  if (!ec && size < 0x7FFFFFF0u) {   // a regular file: one read straight into the buffer
    text.resize(static_cast<size_t>(size));
    in.read(text.data(), static_cast<std::streamsize>(size));
    text.resize(static_cast<size_t>(in.gcount()));
  } else {   // a pipe or another special file: read until the end
    std::ostringstream ss;
    ss << in.rdbuf();
    text = ss.str();
  }
  return addVirtualFile(path, std::move(text));
}

void SourceManager::setText(FileId file, std::string text) {
  File& f = files_[file.v];
  f.hash = hashString(text);
  Segment& seg = segments_[f.segment];
  if (text.size() == seg.size) {   // same length: reuse the address range
    seg.text = std::move(text);
    seg.text.append(kSourcePadding, '\0');
    seg.lineStarts.clear();
  } else {
    f.segment = newSegment(file, std::move(text));
  }
}

std::string_view SourceManager::text(FileId file) const {
  const Segment& seg = segments_[files_[file.v].segment];
  return std::string_view(seg.text.data(), seg.size);
}

SourceLoc SourceManager::loc(FileId file, uint32_t offset) const {
  const Segment& seg = segments_[files_[file.v].segment];
  return SourceLoc{seg.base + (offset < seg.size ? offset : seg.size)};
}

SourceLoc SourceManager::spelling(SourceLoc loc) const {
  for (int guard = 0; loc.isExpansion() && guard < 64; ++guard) loc = expansions_[loc.raw & 0x7FFFFFFFu].spelling;
  return loc;
}

const ExpansionInfo* SourceManager::expansion(SourceLoc loc) const {
  if (!loc.isExpansion()) return nullptr;
  uint32_t i = loc.raw & 0x7FFFFFFFu;
  return i < expansions_.size() ? &expansions_[i] : nullptr;
}

SourceLoc SourceManager::makeExpansion(SourceLoc spell, SourceRange call, SourceLoc macroName) {
  expansions_.push_back(ExpansionInfo{spelling(spell), call.begin, call.end, macroName});
  return SourceLoc{0x80000000u | static_cast<uint32_t>(expansions_.size() - 1)};
}

const SourceManager::Segment& SourceManager::segmentOf(uint32_t raw) const {
  VAMS_ASSERT(!segments_.empty());
  const Segment& cached = segments_[lastSegment_.load(std::memory_order_relaxed)];
  if (raw >= cached.base && raw <= cached.base + cached.size) return cached;
  size_t lo = 0, hi = segments_.size();
  while (hi - lo > 1) {
    size_t mid = (lo + hi) / 2;
    if (segments_[mid].base <= raw) lo = mid;
    else hi = mid;
  }
  lastSegment_.store(static_cast<uint32_t>(lo), std::memory_order_relaxed);
  return segments_[lo];
}

FileId SourceManager::fileOf(SourceLoc loc) const {
  loc = spelling(loc);
  return loc.valid() ? segmentOf(loc.raw).file : FileId();
}

uint32_t SourceManager::offsetOf(SourceLoc loc) const {
  loc = spelling(loc);
  const Segment& seg = segmentOf(loc.raw);
  uint32_t off = loc.raw - seg.base;
  return off < seg.size ? off : seg.size;
}

const char* SourceManager::ptr(SourceLoc loc) const {
  loc = spelling(loc);
  const Segment& seg = segmentOf(loc.raw);
  uint32_t off = loc.raw - seg.base;
  return seg.text.data() + (off < seg.size ? off : seg.size);
}

SourceManager::TextSpan SourceManager::textSpan(SourceLoc loc) const {
  const Segment& seg = segmentOf(loc.raw);
  return TextSpan{seg.base, seg.size, seg.text.data()};
}

LineCol SourceManager::lineCol(SourceLoc loc) const {
  loc = spelling(loc);
  if (!loc.valid()) return LineCol{};
  const Segment& seg = segmentOf(loc.raw);
  std::lock_guard<std::mutex> lock(lineTableMutex_);
  if (seg.lineStarts.empty()) {
    // Built on the first diagnostic of a file, with the SIMD newline kernels.
    const simd::Kernels& k = simd::kernels();
    seg.lineStarts.resize(k.countByte(seg.text.data(), seg.size, '\n') + 1);
    seg.lineStarts[0] = 0;
    k.lineStarts(seg.text.data(), seg.size, seg.lineStarts.data() + 1);
  }
  uint32_t off = loc.raw - seg.base;
  if (off > seg.size) off = seg.size;
  auto it = std::upper_bound(seg.lineStarts.begin(), seg.lineStarts.end(), off);
  uint32_t line = static_cast<uint32_t>(it - seg.lineStarts.begin());
  return LineCol{line, off - seg.lineStarts[line - 1] + 1};
}

std::string_view SourceManager::lineText(SourceLoc loc) const {
  loc = spelling(loc);
  if (!loc.valid()) return {};
  const Segment& seg = segmentOf(loc.raw);
  uint32_t off = loc.raw - seg.base;
  if (off > seg.size) off = seg.size;
  uint32_t b = off, e = off;
  while (b > 0 && seg.text[b - 1] != '\n') --b;
  while (e < seg.size && seg.text[e] != '\n' && seg.text[e] != '\r') ++e;
  return std::string_view(seg.text.data() + b, e - b);
}

std::pair<std::string_view, uint64_t> SourceManager::presumed(FileId file, uint32_t line) const {
  const File& f = files_[file.v];
  std::pair<std::string_view, uint64_t> r{f.path, line};
  for (const File::LineDirective& d : f.lines)
    if (d.at < line) r = {d.name, d.number + (line - d.at - 1)};
  return r;
}

}  // namespace vams
