// Display formatting of four-state values: the text `$display`, `$write`, `$strobe`,
// `$monitor`, `$fdisplay`, `$sformat`, `$swrite` produce for Verilog operands
// (IEEE 1364-2005 17.1.1, 17.2.3, 17.3.2).
//
// It takes arguments that are already evaluated and knows nothing about how they were
// computed, so the reference simulator and compiled code call the same function. The
// analog engine in sim/format.h covers two-state integers, reals and strings; this one
// adds what a digital operand needs: vectors of any width with x and z digits, the
// automatic field sizes of 17.1.1.3, strengths (%v) and scaled times (%t).
//
// A call is read once (LogicFormat): its format strings become a list of pieces, and to print is to append
// them one after the other to a text that keeps its room.
#pragma once
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vams/base/digits.h"
#include "vams/base/logic.h"
#include "vams/sim/format.h"

namespace vams {

struct LogicArg {
  enum Kind : uint8_t {
    Null,    // an omitted argument (`,,`): one space
    Vector,  // a four-state value: two bit-planes (base/logic.h), which must outlive the call
    Real,
    Literal,  // a string literal: a format string for the arguments after it
  };
  Kind kind = Null;
  bool isSigned = false;
  bool verbatim = false;  // Literal: a value (of type string, Verilog-AMS 3.3; a name), never a format
  bool constant = false;  // the same every time
  uint32_t width = 0;
  const uint64_t *a = nullptr, *b = nullptr;
  double real = 0.0;
  std::string_view text;  // Literal: its characters, escapes already replaced
  std::string_view
      whole;  // ... and with the NUL characters that `text` lacks: what a conversion takes. Empty: there is none
  // %v: one strength range per bit, packed as (lo + 7) | (hi + 7) << 4 on the scale
  // -7 (supply 0) ... 0 (high impedance) ... +7 (supply 1); null: a strong drive of the value.
  const uint8_t* strength = nullptr;

  static LogicArg vector(const LogicVec& v, bool isSigned) {
    LogicArg a;
    a.kind = Vector, a.isSigned = isSigned, a.width = v.width(), a.a = v.a(), a.b = v.b();
    return a;
  }
  static LogicArg realValue(double r) {
    LogicArg a;
    a.kind = Real, a.real = r;
    return a;
  }
  static LogicArg literal(std::string_view s) {
    LogicArg a;
    a.kind = Literal, a.text = s;
    return a;
  }
};

struct LogicFormatContext {
  char radix = 'd';              // an operand with no conversion: d, b, o or h ($display, $displayb, ...)
  std::string_view hierName;     // %m
  std::string_view libraryCell;  // %l
  bool engineering = false;      // %r: a real in engineering notation (Verilog-AMS 9.4.7; not IEEE 1364)
  // %t (17.3.2): the operand is a time in the caller's unit; with no $timeformat it is
  // shown in steps of the simulation precision, at least 20 characters wide.
  int timeUnit = 0;            // of the calling scope, a power of ten (seconds)
  int precision = 0;           // of the simulation
  bool timeFormatSet = false;  // $timeformat was called
  int tfUnit = 0, tfPrecision = 0, tfWidth = 20;
  std::string_view tfSuffix;
};

// A text that is made again and again in one place.
class TextBuffer {
 public:
  // Where n more characters can be written; add() says how many were.
  char* room(size_t n) {
    if (capacity_ - used_ < n) [[unlikely]]
      grow(n);
    return text_.get() + used_;
  }
  void add(size_t n) { used_ += n; }
  void append(std::string_view s) {
    std::memcpy(room(s.size()), s.data(), s.size());
    add(s.size());
  }
  // ... that has digits::kSlack characters behind it.
  void appendPadded(const char* s, size_t n) {
    char* const to = room(n + digits::kSlack);
    std::memcpy(to, s, digits::kSlack);
    if (n > digits::kSlack) std::memcpy(to, s, n);
    add(n);
  }
  void clear() { used_ = 0; }
  std::string_view view() const { return {text_.get(), used_}; }

 private:
  void grow(size_t n);
  std::unique_ptr<char[]> text_ = std::make_unique_for_overwrite<char[]>(256);
  size_t used_ = 0, capacity_ = 256;
};

// A call of a display task, read. The arguments of each append() are of the kinds, widths and signs that they had when
// it was read; what a Literal says belongs to the format, unless it is `verbatim`, and so does what is `constant`.
class LogicFormat {
 public:
  // The display family: every Literal that no conversion consumed is a format string for
  // the arguments after it; any other argument is shown in the default format of its type.
  // No separator and no newline are added.
  static LogicFormat ofDisplay(std::span<const LogicArg> args, const LogicFormatContext& ctx);
  // `$sformat`: `format` is the one format string, `args` are only operands.
  static LogicFormat ofString(std::string_view format, std::span<const LogicArg> args, const LogicFormatContext& ctx);
  void text(std::string_view s);  // one more piece at the end

  void append(std::span<const LogicArg> args, const LogicFormatContext& ctx, TextBuffer& out) const;
  // Whether it shows the strength of an operand (%v), or a time ($timeformat's part of the context counts).
  bool strengths = false, times = false;
  // One line per problem (a conversion with no argument, an unknown conversion); none is fatal.
  std::vector<std::string> issues;

 private:
  struct Piece {
    enum Kind : uint8_t { Text, Power2, Decimal, Characters, General } kind = Text;
    uint8_t each = 0;       // Power2: the bits of a digit
    bool isSigned = false;  // Decimal
    bool strip = false;     // Power2: without the zeros at the front
    bool left = false;      // at the left end of its field
    bool zeros = false;     // 0 fills the field, not blanks
    uint32_t arg = 0;       // what it shows; Text: its place in texts_
    uint32_t width = 0;     // of its field, at least; Text: its length
    uint32_t spec = 0;      // General: in specs_
  };
  class Writer;
  static bool simple(const FormatSpec& s, const LogicArg& a, Piece& p);
  void read(std::string_view format, std::span<const LogicArg> args, size_t& next, const LogicFormatContext& ctx);
  void add(const FormatSpec& s, std::span<const LogicArg> args, size_t arg, const LogicFormatContext& ctx);
  std::vector<Piece> pieces_;
  std::string texts_ = std::string(digits::kSlack, '\0');  // with room behind them, to copy more than there is
  std::vector<FormatSpec> specs_;
};

// Parts used on their own.
// "St1", "Pu0", "HiZ", "StX", "65X", "StL": one bit and its strength range (17.1.1.5).
std::string strengthText(int lo, int hi);
// A time for %t.
void appendTime(std::string& out, double value, const LogicFormatContext& ctx, bool hasWidth, uint32_t width);

}  // namespace vams
