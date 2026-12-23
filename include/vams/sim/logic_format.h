// Display formatting of four-state values: the text `$display`, `$write`, `$strobe`,
// `$monitor`, `$fdisplay`, `$sformat`, `$swrite` produce for Verilog operands
// (IEEE 1364-2005 17.1.1, 17.2.3, 17.3.2).
//
// It takes arguments that are already evaluated and knows nothing about how they were
// computed, so the reference simulator and compiled code call the same function. The
// analog engine in sim/format.h covers two-state integers, reals and strings; this one
// adds what a digital operand needs: vectors of any width with x and z digits, the
// automatic field sizes of 17.1.1.3, strengths (%v) and scaled times (%t).
#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vams/base/logic.h"

namespace vams {

struct LogicArg {
  enum Kind : uint8_t {
    Null,      // an omitted argument (`,,`): one space
    Vector,    // a four-state value; `vec` must outlive the call
    Real,
    Literal,   // a string literal: a format string for the arguments after it
  };
  Kind kind = Null;
  bool isSigned = false;
  bool verbatim = false;             // Literal: a value of type string (Verilog-AMS 3.3), never a format
  bool isString = false;             // a vector that holds characters (a string parameter): printed as text by default
  const LogicVec* vec = nullptr;
  double real = 0.0;
  std::string_view text;             // Literal: its characters, escapes already replaced
  // %v: one strength range per bit, packed as (lo + 7) | (hi + 7) << 4 on the scale
  // -7 (supply 0) ... 0 (high impedance) ... +7 (supply 1); null: strong drive of `vec`.
  const uint8_t* strength = nullptr;

  static LogicArg vector(const LogicVec& v, bool isSigned, bool isString = false) {
    LogicArg a;
    a.kind = Vector, a.vec = &v, a.isSigned = isSigned, a.isString = isString;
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
  char radix = 'd';                // an operand with no conversion: d, b, o or h ($display, $displayb, ...)
  std::string_view hierName;       // %m
  std::string_view libraryCell;    // %l
  bool engineering = false;        // %r: a real in engineering notation (Verilog-AMS 9.4.7; not IEEE 1364)
  // %t (17.3.2): the operand is a time in the caller's unit; with no $timeformat it is
  // shown in steps of the simulation precision, at least 20 characters wide.
  int timeUnit = 0;                // of the calling scope, a power of ten (seconds)
  int precision = 0;               // of the simulation
  bool timeFormatSet = false;      // $timeformat was called
  int tfUnit = 0, tfPrecision = 0, tfWidth = 20;
  std::string_view tfSuffix;
};

// The display family: every Literal that no conversion consumed is a format string for
// the arguments after it; any other argument is shown in the default format of its type.
// No separator and no newline are added. `issues` receives one line per problem (a
// conversion with no argument, an unknown conversion); none is fatal.
void formatLogic(std::span<const LogicArg> args, const LogicFormatContext& ctx, std::string& out, std::vector<std::string>* issues = nullptr);

// `$sformat`: `format` is the one format string, `args` are only operands.
void formatLogicString(std::string_view format, std::span<const LogicArg> args, const LogicFormatContext& ctx, std::string& out,
                       std::vector<std::string>* issues = nullptr);

// Parts used on their own.
// A decimal field as wide as the largest value of `width` bits needs (17.1.1.3).
uint32_t decimalFieldWidth(uint32_t width, bool isSigned);
// "St1", "Pu0", "HiZ", "StX", "65X", "StL": one bit and its strength range (17.1.1.5).
std::string strengthText(int lo, int hi);
// A time for %t.
std::string formatTime(double value, const LogicFormatContext& ctx, bool hasWidth, uint32_t width);
// The characters a string literal denotes (1364 3.6.2): \n \t \\ \" \ddd, and a `%%`
// left as it is for the formatter.
std::string unescapeVerilogString(std::string_view literal);

}  // namespace vams
