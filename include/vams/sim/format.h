// The text a display task prints: `$display`, `$strobe`, `$write`, `$monitor`, `$debug`,
// `$sformat`, `$swrite`, `$fwrite`, ... (IEEE 1364-2005 17.1.1; LRM VAMS-2023 9.4, 9.5.3).
//
// One engine for every simulator in the tree. It takes arguments that are already
// evaluated, so it knows nothing about AMIR or how a value was computed. The four-state operands of
// digital code have a formatter of their own (sim/logic_format.h), whose field rules differ: `%5h` is
// the shortest number here and all digits there.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <vector>

struct vams_arg;

namespace vams {

struct FormatArg {
  enum Kind : uint8_t {
    Null,  // an omitted argument (`,,`): prints one space (LRM 9.4.1)
    Integer,
    Real,
    String,
  };
  Kind kind = Null;
  // A string *literal* in the argument list of a display task is a format string for the
  // arguments after it; a string variable or a string an earlier conversion consumed is not.
  bool literal = false;
  // Integer operands are displayed in a field sized for their type (1364 17.1.1.3):
  // `bits` wide, signed or not. An `integer` is 32 bits signed; a comparison is 1 bit.
  bool isSigned = true;
  uint16_t bits = 32;
  int64_t i = 0;
  const vams_arg* more =
      nullptr;  // of an integer of more than 64 bits: the arguments with its other words; null: `i` extended
  double r = 0.0;
  std::string_view s;

  static FormatArg null() { return FormatArg{}; }
  static FormatArg integer(int64_t v, uint16_t bits = 32, bool isSigned = true) {
    FormatArg a;
    a.kind = Integer, a.i = v, a.bits = bits, a.isSigned = isSigned;
    return a;
  }
  static FormatArg real(double v) {
    FormatArg a;
    a.kind = Real, a.r = v;
    return a;
  }
  static FormatArg string(std::string_view v, bool literal = false) {
    FormatArg a;
    a.kind = String, a.s = v, a.literal = literal;
    return a;
  }
};

struct FormatOptions {
  char radix = 'd';              // default conversion of an integer with no specifier: d, b, o or h
  std::string_view hierName;     // %m: hierarchical name of the scope that called the task
  std::string_view libraryCell;  // %l: "library.cell" of that scope
};

// What went wrong while formatting. Never fatal: LRM 9.5.3 asks for a warning and that
// execution continues.
struct FormatIssue {
  enum Kind : uint8_t { MissingArgument, ExtraArgument, UnknownConversion, TypeMismatch } kind;
  char conversion = 0;  // the conversion letter, where one is involved
  size_t argument = 0;  // index into the argument list, where one is involved
};

// The display family ($display, $write, $strobe, $monitor, $debug, $fwrite, $swrite):
// every string literal that no conversion consumed is a format string for the arguments
// that follow it; any other argument is printed in the default format of its type; a
// null argument is one space. No separator and no newline are added.
void formatDisplay(std::span<const FormatArg> args, const FormatOptions& options, std::string& out,
                   std::vector<FormatIssue>* issues = nullptr);

// `$sformat`: `format` is the one format string; `args` are only operands (LRM 9.5.3:
// "No other arguments are interpreted as format strings").
void formatString(std::string_view format, std::span<const FormatArg> args, const FormatOptions& options,
                  std::string& out, std::vector<FormatIssue>* issues = nullptr);

// A width or precision of a format, from f[i] on (i is left behind it). More than kMaxFieldWidth
// is an error in a format literal; at run time it counts as one more than that.
inline constexpr uint32_t kMaxFieldWidth = 1u << 20;
inline uint32_t fieldWidth(std::string_view f, size_t& i) {
  uint32_t w = 0;
  for (; i < f.size() && f[i] >= '0' && f[i] <= '9'; ++i)
    w = std::min(w * 10 + static_cast<uint32_t>(f[i] - '0'), kMaxFieldWidth + 1);
  return w;
}

// One conversion of a format string, for checks made at compile time (argument pairing,
// LRM 9.4.3; operand types; flags).
struct FormatSpec {
  size_t begin = 0, end = 0;  // [begin, end) of the specification in the format, `%` included
  char conversion = 0;        // lower case: d h o b c s e f g r m l t v, `%` for `%%`, 0 = not a conversion
  bool upper = false;
  bool minus = false, plus = false, space = false, zero = false, hash = false;
  bool hasWidth = false, hasPrecision = false;
  uint32_t width = 0, precision = 0;
  // as printf takes one
  int givenPrecision() const { return hasPrecision ? static_cast<int>(std::min(precision, kMaxFieldWidth)) : -1; }
  // Does it take an argument? Every conversion but %m, %l and %% does (LRM 9.4.3).
  bool consumes() const { return conversion != 0 && conversion != 'm' && conversion != 'l' && conversion != '%'; }
  bool isReal() const { return conversion == 'e' || conversion == 'f' || conversion == 'g' || conversion == 'r'; }
  bool isIntegral() const {
    return conversion == 'd' || conversion == 'h' || conversion == 'o' || conversion == 'b' || conversion == 'c';
  }
  bool plain() const { return !minus && !plus && !space && !zero && !hash && !hasWidth && !hasPrecision; }
};
// The specification that begins at f[at], a `%`: its flags, width and precision, and the letter that ends it in lower
// case, whether or not it is a conversion (`upper` tells the case). conversion 0: the format ends before the letter.
FormatSpec readSpec(std::string_view f, size_t at);
// Every `%...` of `format`, in order. A `%` that starts no known conversion is returned
// with conversion == 0.
std::vector<FormatSpec> parseFormat(std::string_view format);

// Parts of a conversion that both formatters have (this one and sim/logic_format.h); so are the digits (base/digits.h).
// A decimal field as wide as the largest value of `width` bits needs, its sign included (1364 17.1.1.3).
uint32_t decimalFieldWidth(uint32_t width, bool isSigned);
// `body` in a field of `width` characters, at its left or right end.
void appendField(std::string& out, std::string_view body, size_t width, bool left, char fill = ' ');
// C's printf of a real: s.conversion is e, f or g.
void appendReal(std::string& out, double value, const FormatSpec& s);
// A NaN is written without a sign: which one it has depends on the instructions that made it, and is no result.
inline double printable(double v) {
  return std::isnan(v) ? std::numeric_limits<double>::quiet_NaN() : v;
}

// A string literal as written between its quotes -> the characters it denotes: the
// escapes \n \t \\ \" \v \f \a, \ddd (octal) and \xhh (1364 3.6.2, LRM 2.7).
std::string unescapeString(std::string_view literal);

// One item read by a scan ($sscanf, $fscanf: LRM 9.5.4.2, IEEE 1364-2005 17.2.4.3).
struct ScanItem {
  enum Kind : uint8_t { Integer, Real, String } kind = Integer;
  int64_t i = 0;
  double r = 0.0;
  std::string s;
};
// Reads `input` as `format` says: white space in the format skips white space, a
// conversion (%d %h %o %b %f %e %g %r %s %c, `%*` to skip one) reads one item, any other
// character must be matched. Stops at the first thing that does not match. Returns the
// items that were assigned, in order; `consumed` is how much of the input was read.
// `hierName` is what %m assigns (it reads no input, LRM 9.5.4.2); `nulIsSpace`: a NUL is
// white space ($sscanf, 9.5.4.2 a). `ended`: the input ended before the first matching
// failure or conversion, which the scan tasks report as EOF.
std::vector<ScanItem> scanFormat(std::string_view input, std::string_view format, size_t* consumed = nullptr,
                                 std::string_view hierName = {}, bool nulIsSpace = false, bool* ended = nullptr);

// "1.5m": a real in engineering notation with the scale factors of LRM 2.6.2 (%r). `precision` is that of %g; -1: none
// given.
std::string formatEngineering(double value, int precision = -1);

}  // namespace vams
