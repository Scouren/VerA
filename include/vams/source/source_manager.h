// SourceManager: owns all source text and turns 4-byte SourceLocs back into
// file/line/column. Every file lives in one 31-bit address space, so a location is a
// single u32. The top bit marks an *expansion location*: an index into a table that
// records where a macro-produced token was spelled and where the macro was invoked.
// Line/column are never computed while lexing; they are derived lazily (binary search
// in a per-file line table) only when a diagnostic is actually rendered.
#pragma once
#include <algorithm>
#include <atomic>
#include <deque>
#include <mutex>
#include <expected>
#include <string>
#include <string_view>
#include <vector>

#include "vams/base/ids.h"

namespace vams {

struct SourceLoc {
  uint32_t raw = 0;  // 0 = invalid
  constexpr bool valid() const { return raw != 0; }
  constexpr bool isExpansion() const { return (raw & 0x80000000u) != 0; }
  friend constexpr bool operator==(SourceLoc a, SourceLoc b) { return a.raw == b.raw; }
  friend constexpr bool operator!=(SourceLoc a, SourceLoc b) { return a.raw != b.raw; }
};
struct SourceRange {
  SourceLoc begin, end;  // half-open
};
struct LineCol {
  uint32_t line = 0, col = 0;  // 1-based
};
// Provenance of one token that came out of a macro.
struct ExpansionInfo {
  SourceLoc spelling;            // where the characters are (inside the `define body or an argument)
  SourceLoc callBegin, callEnd;  // the macro invocation; may itself be an expansion location
  SourceLoc macroName;           // the name in the `define
};

// Every source text is followed by this many NUL bytes. Scanners may therefore read (not
// interpret) a whole SIMD register or machine word starting at any valid offset.
constexpr size_t kSourcePadding = 64;

class SourceManager {
 public:
  // Registers in-memory text under `path`. Always creates a new file.
  FileId addVirtualFile(std::string path, std::string text);
  // Loads from disk (or returns the FileId `path` already has). The error is the reason
  // the file could not be read.
  std::expected<FileId, std::string> loadFile(const std::string& path);
  FileId findFile(const std::string& path) const;
  // Replaces a file's text (incremental sessions). Old locations stay decodable.
  void setText(FileId file, std::string text);

  std::string_view text(FileId file) const;
  const std::string& path(FileId file) const { return files_[file.v].path; }
  uint64_t contentHash(FileId file) const { return files_[file.v].hash; }
  uint32_t fileCount() const { return static_cast<uint32_t>(files_.size()); }
  SourceLoc loc(FileId file, uint32_t offset) const;

  // Decoding. Each accepts file and expansion locations alike.
  SourceLoc spelling(SourceLoc loc) const {  // (that of an expansion is a file location: makeExpansion)
    return loc.isExpansion() ? expansions_[loc.raw & 0x7FFFFFFFu].spelling : loc;
  }
  const ExpansionInfo* expansion(SourceLoc loc) const;
  FileId fileOf(SourceLoc loc) const;
  uint32_t offsetOf(SourceLoc loc) const;
  const char* ptr(SourceLoc loc) const {
    const uint32_t raw = spelling(loc).raw;
    const Segment& seg = segmentOf(raw);
    return seg.text.data() + std::min(raw - seg.base, seg.size);
  }
  // The contiguous run of file locations around `loc` (which must not be an expansion
  // location): raw location r in [base, base + size] is the character data[r - base].
  // Lets a loop over a token column decode locations with a subtract and a compare.
  struct TextSpan {
    uint32_t base = 1, size = 0;
    const char* data = nullptr;
    bool contains(uint32_t raw) const { return raw - base <= size && data != nullptr; }
  };
  TextSpan textSpan(SourceLoc loc) const;
  LineCol lineCol(SourceLoc loc) const;
  std::string_view lineText(SourceLoc loc) const;

  SourceLoc makeExpansion(SourceLoc spelling, SourceRange call, SourceLoc macroName);

  // Text decrypted from a protected envelope (IEEE 1364-2005 clause 28, src/pp/protect.cpp).
  // protectedEnvelope: the outermost envelope (its begin_protected) whose cleartext holds
  // the text at `loc` or one of the macro calls that produced it; invalid for clear text.
  void markProtected(FileId file, SourceLoc envelope);
  SourceLoc protectedEnvelope(SourceLoc loc) const;
  bool hasProtectedText() const { return hasProtected_; }
  // 28.4.32: the access a viewport of the envelope gives to `object` ("" when none does).
  void addViewport(FileId file, std::string object, std::string access) {
    files_[file.v].viewports.emplace_back(std::move(object), std::move(access));
  }
  std::string_view viewportAccess(SourceLoc loc, std::string_view object) const;

  // `line (IEEE 1364-2005 19.7): the lines after line `at` of the file count from `number`, in
  // the file `name`. presumed(): the file and line a location has by them (26.3.3).
  void addLineDirective(FileId file, uint32_t at, uint64_t number, std::string name);
  std::pair<std::string_view, uint64_t> presumed(FileId file, uint32_t line) const;

  void setIncludedFrom(FileId file, SourceLoc where) { files_[file.v].includedFrom = where; }
  SourceLoc includedFrom(FileId file) const { return files_[file.v].includedFrom; }

 private:
  struct Segment {  // one version of one file's text
    uint32_t base = 0, size = 0;
    FileId file;
    std::string text;
    mutable std::vector<uint32_t> lineStarts;  // built on first use
  };
  struct File {
    std::string path;
    uint32_t segment = 0;
    uint64_t hash = 0;
    SourceLoc includedFrom;
    SourceLoc envelope;  // valid: the text was decrypted from the envelope there
    std::vector<std::pair<std::string, std::string>> viewports;
    struct LineDirective {
      uint32_t at;
      uint64_t number;
      std::string name;
    };
    std::vector<LineDirective> lines;  // in source order
  };
  const Segment& segmentOf(uint32_t raw) const {
    const Segment* last = lastSegment_.load(std::memory_order_relaxed);
    return last != nullptr && raw - last->base <= last->size ? *last : findSegment(raw);
  }
  const Segment& findSegment(uint32_t raw) const;
  const std::vector<uint32_t>& lineStarts(const Segment& seg) const;
  uint32_t newSegment(FileId file, std::string text);

  std::deque<Segment> segments_;  // ordered by base; deque keeps text pointers stable
  std::vector<File> files_;
  std::vector<ExpansionInfo> expansions_;
  uint32_t nextBase_ = 1;
  bool hasProtected_ = false;
  // One-entry cache, null before the first lookup: lookups cluster in one file. Atomic because decoding is
  // done from several threads at once (parallel sema); a stale value only costs a binary search.
  mutable std::atomic<const Segment*> lastSegment_{nullptr};
  mutable std::mutex lineTableMutex_;  // guards the lazy construction of Segment::lineStarts
};

}  // namespace vams
