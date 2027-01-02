// Value change dump files (IEEE 1364-2005 clause 18.2): the four-state format.
//
// The writer knows nothing about the design: the client declares scopes and variables
// (in the order they are to appear), ends the definitions, and then reports values. It keeps the
// last value written for each variable; what is reported again is written only inside a
// $dumpvars / $dumpall / $dumpon section.
#pragma once
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "vams/base/logic.h"
#include "vams/sim/fileio.h"
#include "vams/simd/kernels.h"

namespace vams::dig {

// The file of a dump, plain or extended (evcd.h): its size limit, its header.
class DumpFile {
 public:
  ~DumpFile() { close(); }
  bool isOpen() const { return f_ != nullptr; }
  void close();
  void flush();
  void header(std::string_view version, std::string_view timescale);  // 18.2.3
  void upscope();
  void endDefinitions();
  void time(uint64_t t);                        // `#t`, written before the next value of a new time
  void beginSection(std::string_view keyword);  // $dumpvars, $dumpall, $dumpoff, $dumpon, $dumpports*
  void endSection();
  // $dumplimit, $dumpportslimit: the file stops growing at `bytes`; a comment says so (18.1.5, 18.3.4).
  void limit(uint64_t bytes) { limit_ = bytes; }
  bool stopped() const { return stopped_; }
  // For a run that is saved: the file as it is now, and the rest as it is there.
  struct Saved {
    bool isOpen = false;
    sim::FileState file;
    uint64_t size = 0, limit = 0, pendingTime = 0, lastTime = 0;
    bool timePending = false, stopped = false, anyTime = false;
  };
  Saved save();
  bool restore(const Saved& s);  // the file is as it was then (FileTable::restore); false: it cannot be opened

 protected:
  bool open(const std::string& path);
  void put(std::string_view s);
  void line(const std::string& s);
  // Room for n characters (at most kBuffer) that go to the file as they are; wrote() says up to where.
  char* room(size_t n) {
    if (used_ + n > kBuffer) write();
    return buffer_.get() + used_;
  }
  void wrote(const char* end) {
    const size_t n = static_cast<size_t>(end - buffer_.get()) - used_;
    used_ += n, size_ += n;
  }
  void stamp();
  void write();  // what `buffer_` holds, to the file
  std::FILE* f_ = nullptr;
  std::string path_;
  static constexpr size_t kBuffer = 1 << 16;
  std::unique_ptr<char[]> buffer_;  // of an open file
  size_t used_ = 0;                 // ... of it
  uint64_t size_ = 0, limit_ = 0, pendingTime_ = 0, lastTime_ = 0;
  bool timePending_ = false, inSection_ = false, stopped_ = false, anyTime_ = false;
};

class VcdWriter : public DumpFile {
 public:
  enum class Kind : uint8_t { Vector, Real, Event };
  bool open(const std::string& path);

  // ---- the header (18.2.3) ----
  void scope(std::string_view type, std::string_view name);  // module task function begin fork
  static constexpr uint32_t kNew = 0xFFFFFFFF;
  // `as`: another name of that variable, under its code (18.2.3.7: names that are interconnected may share one).
  uint32_t var(std::string_view type, uint32_t width, std::string_view name, std::string_view range, Kind kind,
               uint32_t as = kNew);

  // ---- value changes (18.2.1) ----
  // Variables of at most 64 bits, by blocks of 64: those of `which`, a bit each, have changed (or a section has all), and
  // their values are at `places[0]` and behind it.
  using Place = simd::DumpPlace;
  void changes(uint32_t block, const Place* places, uint64_t which);
  // The last value of such a variable.
  const simd::DumpLine& last(uint32_t var) const { return lines_[var]; }
  void value(uint32_t var, const LogicVec& v);  // of any width
  void real(uint32_t var, double r);
  void event(uint32_t var);
  void unknown(uint32_t var);  // x (in a $dumpoff section)
  template <class Fn>
  void state(Fn&& f) {
    f(lines_, kinds_, wide_);
  }
  bool has(size_t vars) const;  // what has been read is the state of so many variables
  // %.16g (18.2.1).
  static std::string realText(double r);

 private:
  static std::string codeFor(uint32_t n);
  std::string code(uint32_t var) const { return {lines_[var].tail, lines_[var].tailSize - size_t(1)}; }
  using DumpFile::write;
  void write(simd::DumpLine* lines, const Place* places, uint64_t which);
  void writeWide(const simd::DumpLine& var, const LogicVec& v);
  std::vector<simd::DumpLine> lines_;  // of a wider variable, `a` is its place in wide_; of a real, its bits
  std::vector<Kind> kinds_;
  std::vector<LogicVec> wide_;
  std::string text_;  // of the line at work
};

}  // namespace vams::dig
