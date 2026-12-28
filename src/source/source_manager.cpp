#include "vams/source/source_manager.h"

#include <algorithm>

#include "vams/base/hash.h"
#include "vams/simd/kernels.h"
#include "vams/source/file_table.h"

namespace vams {

constexpr uint32_t kAddressSpace = 0x7FFFFFF0u;  // the locations below the bit that marks an expansion

uint32_t SourceManager::newSegment(FileId file, std::string text) {
  if (text.size() >= kAddressSpace - nextBase_) ice("source address space (2 GiB) exhausted");
  Segment seg;
  seg.base = nextBase_;
  seg.size = static_cast<uint32_t>(text.size());
  seg.file = file;
  seg.text = std::move(text);
  seg.text.append(kSourcePadding, '\0');
  nextBase_ += seg.size + 1;  // +1: the end-of-file position is addressable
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
  auto text = readSource(path);
  if (!text) return std::unexpected(text.error());
  if (text->size() >= kAddressSpace - nextBase_)
    return std::unexpected(std::string("the source texts take more than 2 GiB"));
  return addVirtualFile(path, std::move(*text));
}

void SourceManager::setText(FileId file, std::string text) {
  File& f = files_[file.v];
  f.hash = hashString(text);
  f.lines.clear();
  Segment& seg = segments_[f.segment];
  if (text.size() == seg.size) {  // same length: reuse the address range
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
    if (segments_[mid].base <= raw)
      lo = mid;
    else
      hi = mid;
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

// Where the lines of a text start: built on the first diagnostic of a file, with the SIMD newline kernels.
const std::vector<uint32_t>& SourceManager::lineStarts(const Segment& seg) const {
  std::lock_guard<std::mutex> lock(lineTableMutex_);
  if (seg.lineStarts.empty()) {
    const simd::Kernels& k = simd::kernels();
    seg.lineStarts.resize(k.countByte(seg.text.data(), seg.size, '\n') + 1);
    seg.lineStarts[0] = 0;
    k.lineStarts(seg.text.data(), seg.size, seg.lineStarts.data() + 1);
  }
  return seg.lineStarts;
}

LineCol SourceManager::lineCol(SourceLoc loc) const {
  loc = spelling(loc);
  if (!loc.valid()) return LineCol{};
  const Segment& seg = segmentOf(loc.raw);
  const std::vector<uint32_t>& starts = lineStarts(seg);
  const uint32_t off = std::min(loc.raw - seg.base, seg.size);
  const auto line = static_cast<uint32_t>(std::ranges::upper_bound(starts, off) - starts.begin());
  return LineCol{line, off - starts[line - 1] + 1};
}

std::string_view SourceManager::lineText(SourceLoc loc) const {
  const uint32_t line = lineCol(loc).line;
  if (line == 0) return {};
  const Segment& seg = segmentOf(spelling(loc).raw);
  const std::vector<uint32_t>& starts = lineStarts(seg);
  const uint32_t from = starts[line - 1], to = line < starts.size() ? starts[line] - 1 : seg.size;
  std::string_view text(seg.text.data() + from, to - from);
  if (text.ends_with('\r')) text.remove_suffix(1);
  return text;
}

void SourceManager::addLineDirective(FileId file, uint32_t at, uint64_t number, std::string name) {
  std::vector<File::LineDirective>& lines = files_[file.v].lines;
  while (!lines.empty() && lines.back().at >= at)
    lines.pop_back();  // the file is read again: included twice, or in a session
  lines.push_back({at, number, std::move(name)});
}

std::pair<std::string_view, uint64_t> SourceManager::presumed(FileId file, uint32_t line) const {
  const File& f = files_[file.v];
  std::pair<std::string_view, uint64_t> r{f.path, line};
  for (const File::LineDirective& d : f.lines)
    if (d.at < line) r = {d.name, d.number + (line - d.at - 1)};
  return r;
}

}  // namespace vams
