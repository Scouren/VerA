// Value change dump files (IEEE 1364-2005 clause 18.2): the four-state format.
//
// The writer knows nothing about the design: the client declares scopes and variables
// (in the order they are to appear), ends the definitions, and then reports values. A
// value is written only when it differs from the last one written for that variable
// (or always, inside a $dumpvars / $dumpall / $dumpon section).
#pragma once
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "vams/base/logic.h"

namespace vams::sim {

class VcdWriter {
 public:
  enum class Kind : uint8_t { Vector, Real, Event };
  ~VcdWriter() { close(); }
  bool open(const std::string& path);
  bool isOpen() const { return f_ != nullptr; }
  void close();
  void flush();

  // ---- the header (18.2.3) ----
  void header(std::string_view date, std::string_view version, std::string_view timescale);
  void scope(std::string_view type, std::string_view name);   // module task function begin fork
  void upscope();
  uint32_t var(std::string_view type, uint32_t width, std::string_view name, std::string_view range, Kind kind);
  void endDefinitions();

  // ---- value changes (18.2.1) ----
  void time(uint64_t t);                          // `#t`, written before the next value of a new time
  void beginSection(std::string_view keyword);    // $dumpvars, $dumpall, $dumpoff, $dumpon
  void endSection();
  void value(uint32_t var, const LogicVec& v);    // vector or scalar
  void real(uint32_t var, double r);
  void event(uint32_t var);
  void unknown(uint32_t var);                      // x (in a $dumpoff section)
  void comment(std::string_view text);

  // $dumplimit: the file stops growing at `bytes`; a comment says so (18.1.5).
  void limit(uint64_t bytes) { limit_ = bytes; }
  bool stopped() const { return stopped_; }
  uint64_t size() const { return size_; }

  // `b<bits>` without the leading characters the reader restores (Table 18-2): a leading 0
  // before 0 or 1, a leading x before x, a leading z before z.
  static std::string vectorText(const LogicVec& v);
  // %.16g (18.2.1).
  static std::string realText(double r);

 private:
  struct Var {
    std::string code;
    uint32_t width = 1;
    Kind kind = Kind::Vector;
    bool written = false;
    LogicVec last;
    double lastReal = 0.0;
  };
  void put(std::string_view s);
  void line(const std::string& s);
  void stamp();
  std::string codeFor(uint32_t n) const;
  std::FILE* f_ = nullptr;
  std::vector<Var> vars_;
  std::string text_;   // of the line at work
  uint64_t size_ = 0, limit_ = 0;
  uint64_t pendingTime_ = 0;
  bool timePending_ = false, inSection_ = false, stopped_ = false, anyTime_ = false;
  uint64_t lastTime_ = 0;
};

}  // namespace vams::sim
