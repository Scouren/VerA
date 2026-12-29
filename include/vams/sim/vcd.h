// Value change dump files (IEEE 1364-2005 clause 18.2): the four-state format.
//
// The writer knows nothing about the design: the client declares scopes and variables
// (in the order they are to appear), ends the definitions, and then reports values. A
// value is written only when it differs from the last one written for that variable
// (or always, inside a $dumpvars / $dumpall / $dumpon section).
#pragma once
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "vams/base/logic.h"

namespace vams::sim {

// The file of a dump, plain or extended (evcd.h): its size limit, its header.
class DumpFile {
 public:
  ~DumpFile() { close(); }
  bool isOpen() const { return f_ != nullptr; }
  void close();
  void flush();
  void header(std::string_view date, std::string_view version, std::string_view timescale);   // 18.2.3
  void upscope();
  void endDefinitions();
  void time(uint64_t t);                          // `#t`, written before the next value of a new time
  void beginSection(std::string_view keyword);    // $dumpvars, $dumpall, $dumpoff, $dumpon, $dumpports*
  void endSection();
  // $dumplimit, $dumpportslimit: the file stops growing at `bytes`; a comment says so (18.1.5, 18.3.4).
  void limit(uint64_t bytes) { limit_ = bytes; }
  bool stopped() const { return stopped_; }

 protected:
  bool open(const std::string& path);
  void put(std::string_view s);
  void line(const std::string& s);
  void stamp();
  void write();                                   // what `buffer_` holds, to the file
  std::FILE* f_ = nullptr;
  static constexpr size_t kBuffer = 1 << 16;
  std::unique_ptr<char[]> buffer_;                // of an open file
  size_t used_ = 0;                               // ... of it
  uint64_t size_ = 0, limit_ = 0, pendingTime_ = 0, lastTime_ = 0;
  bool timePending_ = false, inSection_ = false, stopped_ = false, anyTime_ = false;
};

class VcdWriter : public DumpFile {
 public:
  enum class Kind : uint8_t { Vector, Real, Event };
  bool open(const std::string& path);

  // ---- the header (18.2.3) ----
  void scope(std::string_view type, std::string_view name);   // module task function begin fork
  static constexpr uint32_t kNew = 0xFFFFFFFF;
  // `as`: another name of that variable, under its code (18.2.3.7: names that are interconnected may share one).
  uint32_t var(std::string_view type, uint32_t width, std::string_view name, std::string_view range, Kind kind, uint32_t as = kNew);

  // ---- value changes (18.2.1) ----
  void value(uint32_t var, const LogicVec& v) {   // vector or scalar
    if (inSection_ || !vars_[var].written || !(vars_[var].last == v)) change(vars_[var], v);
  }
  void bits(uint32_t var, uint64_t a, uint64_t b) {   // ... of at most 64 bits
    if (Var& v = vars_[var]; inSection_ || !v.written || ((v.last.a()[0] ^ a) | (v.last.b()[0] ^ b))) changeBits(v, a, b);
  }
  void real(uint32_t var, double r);
  void event(uint32_t var);
  void unknown(uint32_t var);                      // x (in a $dumpoff section)
  void comment(std::string_view text);

  uint64_t size() const { return size_; }

  // %.16g (18.2.1).
  static std::string realText(double r);

 private:
  struct Var;
  void change(Var& var, const LogicVec& v);
  void changeBits(Var& var, uint64_t a, uint64_t b);
  [[gnu::noinline]] void changeSlowly(Var& var, uint64_t a, uint64_t b);
  struct Var {
    std::string code;
    char tail[8] = {};   // the code and the end of the line
    uint8_t tailSize = 0;
    uint32_t width = 1;
    Kind kind = Kind::Vector;
    bool written = false;
    LogicVec last;
    double lastReal = 0.0;
  };
  std::string codeFor(uint32_t n) const;
  std::vector<Var> vars_;
  std::string text_;   // of the line at work
};

}  // namespace vams::sim
