// Display formatting (see sim/format.h). The rules, with the clause each comes from:
//
//   * 1364 17.1.1.3: a decimal value is right-justified in a field as wide as the largest
//     value of the operand's type needs (11 columns for a 32-bit signed integer); in the
//     other radices leading zeros are shown; `%0d`, `%0h`, ... print the minimum.
//   * LRM 9.4.3, table 9-23: the real conversions have "the full formatting capabilities
//     available in the C language": flags, width and precision as in C's printf. The
//     integer conversions accept the same prefix.
//   * LRM 9.4.3: %m, %l and %% take no argument; every other conversion takes one.
//   * LRM 9.4.1: a null argument prints one space; an argument without a conversion is
//     printed in the default format (decimal for integers, %g for reals).
#include "vams/sim/format.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace vams {
namespace {

bool isDigit(char c) {
  return c >= '0' && c <= '9';
}

// printf with a result of any length.
template <class... A>
void appendPrintf(std::string& out, const char* spec, A... args) {
  int n = std::snprintf(nullptr, 0, spec, args...);
  if (n <= 0) return;
  size_t at = out.size();
  out.resize(at + static_cast<size_t>(n) + 1);
  std::snprintf(out.data() + at, static_cast<size_t>(n) + 1, spec, args...);
  out.resize(at + static_cast<size_t>(n));
}

void pad(std::string& out, const std::string& body, const FormatSpec& s, char fill = ' ') {
  size_t width = s.hasWidth ? s.width : 0;
  if (body.size() >= width) {
    out += body;
    return;
  }
  if (s.minus) {
    out += body;
    out.append(width - body.size(), ' ');
  } else {
    out.append(width - body.size(), fill);
    out += body;
  }
}

uint64_t maskTo(int64_t v, unsigned bits) {
  return bits >= 64 ? static_cast<uint64_t>(v) : static_cast<uint64_t>(v) & ((uint64_t(1) << bits) - 1);
}

// Number of decimal digits of the largest magnitude a `bits`-wide operand can hold.
unsigned decimalDigits(unsigned bits, bool isSigned) {
  unsigned valueBits = isSigned && bits > 1 ? bits - 1 : bits;
  long double max = std::pow(2.0L, static_cast<long double>(valueBits)) - 1.0L;
  unsigned digits = 1;
  while (max >= 10.0L) {
    max /= 10.0L;
    ++digits;
  }
  return digits;
}

int64_t integerOf(const FormatArg& a) {
  switch (a.kind) {
    case FormatArg::Integer: return a.i;
    case FormatArg::Real: return std::isfinite(a.r) ? static_cast<int64_t>(std::llround(a.r)) : 0;
    case FormatArg::String: {  // a string is the vector of its characters (1364 3.6)
      uint64_t v = 0;
      for (char c : a.s) v = (v << 8) | static_cast<uint8_t>(c);
      return static_cast<int64_t>(v);
    }
    case FormatArg::Null: return 0;
  }
  return 0;
}
double realOf(const FormatArg& a) {
  return a.kind == FormatArg::Real ? a.r : static_cast<double>(integerOf(a));
}

void decimal(const FormatArg& a, const FormatSpec& s, std::string& out) {
  int64_t v = integerOf(a);
  bool isSigned = a.kind != FormatArg::Integer || a.isSigned;
  unsigned bits = a.kind == FormatArg::Integer ? a.bits : 32;
  bool negative = isSigned && v < 0;
  uint64_t magnitude = negative   ? uint64_t(0) - static_cast<uint64_t>(v)
                       : isSigned ? static_cast<uint64_t>(v)
                                  : maskTo(v, bits);
  std::string digits = std::to_string(magnitude);
  std::string sign = negative ? "-" : s.plus ? "+" : s.space ? " " : "";
  if (s.hasPrecision && digits.size() < s.precision) digits.insert(0, s.precision - digits.size(), '0');
  if (s.plain()) {  // automatic field: the widest value of the type, sign column included
    size_t field = decimalDigits(bits, isSigned) + (isSigned && bits > 1 ? 1 : 0);
    std::string body = sign + digits;
    if (body.size() < field) out.append(field - body.size(), ' ');
    out += body;
    return;
  }
  if (s.zero && s.hasWidth && !s.minus && !s.hasPrecision) {  // C: zeros go after the sign
    size_t width = s.width;
    out += sign;
    if (sign.size() + digits.size() < width) out.append(width - sign.size() - digits.size(), '0');
    out += digits;
    return;
  }
  pad(out, sign + digits, s);
}

void radix(const FormatArg& a, const FormatSpec& s, unsigned bitsPerDigit, std::string& out) {
  unsigned bits = a.kind == FormatArg::Integer  ? a.bits
                  : a.kind == FormatArg::String ? static_cast<unsigned>(std::min<size_t>(a.s.size() * 8, 64))
                                                : 32;
  if (bits == 0) bits = 1;
  uint64_t v = maskTo(integerOf(a), bits);
  static const char kLower[] = "0123456789abcdef", kUpper[] = "0123456789ABCDEF";
  const char* alphabet = s.upper && bitsPerDigit == 4 ? kUpper : kLower;
  unsigned full = (bits + bitsPerDigit - 1) / bitsPerDigit;
  std::string digits;
  for (unsigned d = 0; d < full; ++d)
    digits.insert(digits.begin(), alphabet[(v >> (d * bitsPerDigit)) & ((1u << bitsPerDigit) - 1)]);
  bool minimal = s.zero && !s.hasWidth;  // %0h
  if (minimal || s.hasWidth) {
    size_t first = digits.find_first_not_of('0');
    digits = first == std::string::npos ? "0" : digits.substr(first);
  }
  if (s.hasWidth)
    pad(out, digits, s, s.zero && !s.minus ? '0' : ' ');
  else
    out += digits;
}

void real(const FormatArg& a, const FormatSpec& s, std::string& out) {
  std::string spec = "%";
  if (s.minus) spec += '-';
  if (s.plus) spec += '+';
  if (s.space) spec += ' ';
  if (s.hash) spec += '#';
  if (s.zero) spec += '0';
  spec += "*.*";
  spec += s.upper ? static_cast<char>(s.conversion - 'a' + 'A') : s.conversion;
  int width = s.hasWidth ? static_cast<int>(std::min<uint32_t>(s.width, 1u << 20)) : 0;
  appendPrintf(out, spec.c_str(), width, s.givenPrecision(), realOf(a));
}

void text(std::string_view body, const FormatSpec& s, std::string& out) {
  std::string b(s.hasPrecision ? body.substr(0, s.precision) : body);
  pad(out, b, s);
}

void defaultFormat(const FormatArg& a, const FormatOptions& o, std::string& out) {
  FormatSpec plain;
  switch (a.kind) {
    case FormatArg::Null: out += ' '; return;
    case FormatArg::String: out += a.s; return;
    case FormatArg::Real:
      plain.conversion = 'g';
      real(a, plain, out);
      return;
    case FormatArg::Integer:
      if (o.radix == 'b')
        radix(a, plain, 1, out);
      else if (o.radix == 'o')
        radix(a, plain, 3, out);
      else if (o.radix == 'h')
        radix(a, plain, 4, out);
      else
        decimal(a, plain, out);
      return;
  }
}

void issue(std::vector<FormatIssue>* issues, FormatIssue::Kind kind, char conversion, size_t argument) {
  if (issues) issues->push_back(FormatIssue{kind, conversion, argument});
}

// Applies one conversion to its operand.
void convert(const FormatSpec& s, const FormatArg& a, size_t argIndex, const FormatOptions&, std::string& out,
             std::vector<FormatIssue>* issues) {
  bool mismatch = (s.isReal() && a.kind == FormatArg::String) ||
                  (s.isIntegral() && s.conversion != 'c' && a.kind == FormatArg::Real) || a.kind == FormatArg::Null;
  if (mismatch) issue(issues, FormatIssue::TypeMismatch, s.conversion, argIndex);
  switch (s.conversion) {
    case 'd': decimal(a, s, out); return;
    case 'h': radix(a, s, 4, out); return;
    case 'o': radix(a, s, 3, out); return;
    case 'b': radix(a, s, 1, out); return;
    case 'c': text(std::string(1, static_cast<char>(integerOf(a) & 0xff)), s, out); return;
    case 's':
      if (a.kind == FormatArg::String) {
        text(a.s, s, out);
      } else if (a.kind == FormatArg::Real) {
        FormatSpec g = s;
        g.conversion = 'g';
        real(a, g, out);
      } else {  // an integral value as a string: one character per byte, leading NULs dropped
        unsigned bytes = (a.kind == FormatArg::Integer ? a.bits + 7u : 32u) / 8;
        uint64_t v = static_cast<uint64_t>(integerOf(a));
        std::string chars;
        for (unsigned b = bytes; b-- > 0;) {
          char c = static_cast<char>((v >> (8 * b)) & 0xff);
          if (c != 0 || !chars.empty()) chars += c;
        }
        text(chars, s, out);
      }
      return;
    case 'e':
    case 'f':
    case 'g': real(a, s, out); return;
    case 'r': pad(out, formatEngineering(realOf(a), s.givenPrecision()), s); return;
    default: return;
  }
}

// Formats one run: `format` with operands taken from args[next...]. Returns the index of
// the first argument it did not consume.
size_t run(std::string_view format, std::span<const FormatArg> args, size_t next, const FormatOptions& o,
           std::string& out, std::vector<FormatIssue>* issues) {
  std::vector<FormatSpec> specs = parseFormat(format);
  size_t at = 0;
  for (const FormatSpec& s : specs) {
    out += format.substr(at, s.begin - at);
    at = s.end;
    switch (s.conversion) {
      case 0:  // not a conversion: the text is printed as written
        out += format.substr(s.begin, s.end - s.begin);
        issue(issues, FormatIssue::UnknownConversion, s.end > s.begin ? format[s.end - 1] : '%', next);
        break;
      case '%': out += '%'; break;
      case 'm': text(o.hierName, s, out); break;
      case 'l': text(o.libraryCell, s, out); break;
      default:
        if (next >= args.size()) {
          issue(issues, FormatIssue::MissingArgument, s.conversion, next);
          break;
        }
        convert(s, args[next], next, o, out, issues);
        ++next;
        break;
    }
  }
  out += format.substr(at);
  return next;
}

}  // namespace

std::vector<FormatSpec> parseFormat(std::string_view f) {
  std::vector<FormatSpec> specs;
  for (size_t i = 0; i < f.size(); ++i) {
    if (f[i] != '%') continue;
    FormatSpec s;
    s.begin = i;
    size_t j = i + 1;
    for (; j < f.size(); ++j) {
      if (f[j] == '-')
        s.minus = true;
      else if (f[j] == '+')
        s.plus = true;
      else if (f[j] == ' ')
        s.space = true;
      else if (f[j] == '#')
        s.hash = true;
      else if (f[j] == '0')
        s.zero = true;
      else
        break;
    }
    if (j < f.size() && isDigit(f[j])) {
      s.hasWidth = true;
      s.width = fieldWidth(f, j);
    }
    if (j < f.size() && f[j] == '.') {
      s.hasPrecision = true;
      s.precision = fieldWidth(f, ++j);
    }
    if (j >= f.size()) {  // a lone `%` at the end
      s.end = f.size();
      specs.push_back(s);
      break;
    }
    char c = f[j];
    char lower = c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    s.upper = lower != c;
    switch (lower) {
      case 'd':
      case 'h':
      case 'o':
      case 'b':
      case 'c':
      case 's':
      case 'e':
      case 'f':
      case 'g':
      case 'r':
      case 'm':
      case 'l':
      case 't':
      case 'v': s.conversion = lower; break;
      case 'x':  // 1364 17.1.1.2: %x is a synonym of %h
        s.conversion = 'h';
        break;
      case '%':
        s.conversion = '%';
        s.upper = false;
        break;
      default: s.conversion = 0; break;
    }
    s.end = j + 1;
    specs.push_back(s);
    i = j;
  }
  return specs;
}

void formatString(std::string_view format, std::span<const FormatArg> args, const FormatOptions& options,
                  std::string& out, std::vector<FormatIssue>* issues) {
  size_t next = run(format, args, 0, options, out, issues);
  if (next < args.size()) issue(issues, FormatIssue::ExtraArgument, 0, next);
}

void formatDisplay(std::span<const FormatArg> args, const FormatOptions& options, std::string& out,
                   std::vector<FormatIssue>* issues) {
  for (size_t i = 0; i < args.size();) {
    const FormatArg& a = args[i];
    if (a.kind == FormatArg::String && a.literal)
      i = run(a.s, args, i + 1, options, out, issues);
    else
      defaultFormat(args[i++], options, out);
  }
}

std::string unescapeString(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] != '\\' || i + 1 >= s.size()) {
      out += s[i];
      continue;
    }
    char c = s[++i];
    switch (c) {
      case 'n': out += '\n'; break;
      case 't': out += '\t'; break;
      case 'v': out += '\v'; break;
      case 'f': out += '\f'; break;
      case 'a': out += '\a'; break;
      case '\\': out += '\\'; break;
      case '"': out += '"'; break;
      case '\r':  // before a line end: the same
        if (i + 1 < s.size() && s[i + 1] == '\n')
          ++i;
        else
          out += c;
        break;
      case '\n': break;  // a backslash-newline continues the literal
      case 'x': {
        unsigned v = 0, n = 0;
        while (n < 2 && i + 1 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1]))) {
          char h = s[++i];
          v = v * 16 + static_cast<unsigned>(isDigit(h) ? h - '0' : (h | 0x20) - 'a' + 10);
          ++n;
        }
        if (n == 0)
          out += 'x';
        else
          out += static_cast<char>(v);
        break;
      }
      default:
        if (c >= '0' && c <= '7') {
          unsigned v = static_cast<unsigned>(c - '0'), n = 1;
          while (n < 3 && i + 1 < s.size() && s[i + 1] >= '0' && s[i + 1] <= '7') {
            v = v * 8 + static_cast<unsigned>(s[++i] - '0');
            ++n;
          }
          out += static_cast<char>(v & 0xff);
        } else {
          out += c;  // an unknown escape denotes the character itself
        }
        break;
    }
  }
  return out;
}

// How much of the front of `s` is a number as %f, %e and %g read it (17.2.4.3): sign, digits with a point,
// exponent. (strtod would take `inf`, `nan` and hexadecimal numbers, too.)
static size_t decimalNumber(std::string_view s) {
  size_t at = 0;
  auto digits = [&] {
    const size_t from = at;
    while (at < s.size() && isDigit(s[at])) ++at;
    return at - from;
  };
  auto sign = [&] {
    if (at < s.size() && (s[at] == '+' || s[at] == '-')) ++at;
  };
  sign();
  size_t mantissa = digits();
  if (at < s.size() && s[at] == '.') ++at, mantissa += digits();
  if (mantissa == 0) return 0;
  const size_t end = at;
  if (at < s.size() && (s[at] == 'e' || s[at] == 'E')) {
    ++at;
    sign();
    if (digits() > 0) return at;
  }
  return end;
}

std::vector<ScanItem> scanFormat(std::string_view in, std::string_view f, size_t* consumed, std::string_view hierName,
                                 bool nulIsSpace, bool* ended) {
  std::vector<ScanItem> items;
  size_t at = 0;
  bool converted = false;  // a conversion was made (assigned or not)
  auto space = [nulIsSpace](char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f' || (nulIsSpace && c == '\0');
  };
  auto skipSpace = [&] {
    while (at < in.size() && space(in[at])) ++at;
  };
  auto done = [&] {
    if (consumed) *consumed = at;
    if (ended) *ended = !converted && at >= in.size();
    return items;
  };
  for (size_t i = 0; i < f.size(); ++i) {
    char c = f[i];
    if (space(c)) {
      skipSpace();
      continue;
    }
    if (c != '%') {
      if (at >= in.size() || in[at] != c) return done();
      ++at;
      continue;
    }
    if (++i >= f.size()) return done();
    bool suppress = f[i] == '*';
    if (suppress && ++i >= f.size()) return done();
    size_t width = 0;
    while (i < f.size() && isDigit(f[i])) width = width * 10 + static_cast<size_t>(f[i++] - '0');
    if (i >= f.size()) return done();
    char conv = f[i] >= 'A' && f[i] <= 'Z' ? static_cast<char>(f[i] - 'A' + 'a') : f[i];
    if (conv == '%') {
      skipSpace();
      if (at >= in.size() || in[at] != '%') return done();
      ++at;
      continue;
    }
    if (conv == 'm') {  // the hierarchical name; no input is read (9.5.4.2)
      ScanItem item;
      item.kind = ScanItem::String;
      item.s = std::string(hierName);
      if (!suppress) items.push_back(std::move(item));
      converted = true;
      continue;
    }
    if (conv != 'c') skipSpace();  // "for all descriptors except c, white space leading an input field is ignored"
    size_t limit = width ? std::min(in.size(), at + width) : in.size();
    ScanItem item;
    size_t start = at;
    switch (conv) {
      case 'd':
      case 'h':
      case 'x':
      case 'o':
      case 'b': {
        int base = conv == 'd' ? 10 : conv == 'o' ? 8 : conv == 'b' ? 2 : 16;
        bool negative = false;
        if (at < limit && (in[at] == '-' || in[at] == '+')) negative = in[at++] == '-';
        size_t digits = at;
        uint64_t v = 0;
        for (; at < limit; ++at) {
          char ch = in[at];
          int d = isDigit(ch)                                ? ch - '0'
                  : (ch | 0x20) >= 'a' && (ch | 0x20) <= 'f' ? (ch | 0x20) - 'a' + 10
                  : ch == '_'                                ? -2
                                                             : -1;
          if (d == -2 && at > digits) continue;
          if (d < 0 || d >= base) break;
          v = v * static_cast<uint64_t>(base) + static_cast<uint64_t>(d);
        }
        if (at == digits) {
          at = start;
          return done();
        }
        item.kind = ScanItem::Integer;
        // an `integer` has 32 bits (LRM 3.2)
        item.i = static_cast<int32_t>(static_cast<uint32_t>(negative ? 0 - v : v));
        break;
      }
      case 'f':
      case 'e':
      case 'g':
      case 'r': {
        const std::string text(in.substr(at, decimalNumber(in.substr(at, limit - at))));
        if (text.empty()) return done();
        double v = std::strtod(text.c_str(), nullptr);
        at += text.size();
        if (conv == 'r' && at < limit) {  // a scale factor of LRM 2.6.2
          static const struct {
            char letter;
            double scale;
          } kScale[] = {{'T', 1e12}, {'G', 1e9},  {'M', 1e6},   {'K', 1e3},   {'k', 1e3},  {'m', 1e-3},
                        {'u', 1e-6}, {'n', 1e-9}, {'p', 1e-12}, {'f', 1e-15}, {'a', 1e-18}};
          for (const auto& sc : kScale)
            if (in[at] == sc.letter) {
              v *= sc.scale;
              ++at;
              break;
            }
        }
        item.kind = ScanItem::Real;
        item.r = v;
        break;
      }
      case 's':
        while (at < limit && !space(in[at])) ++at;
        if (at == start) return done();
        item.kind = ScanItem::String;
        item.s = std::string(in.substr(start, at - start));
        break;
      case 'c':
        if (at >= in.size()) return done();
        item.kind = ScanItem::Integer;
        item.i = static_cast<unsigned char>(in[at++]);
        break;
      default: return done();
    }
    if (!suppress) items.push_back(std::move(item));
    converted = true;
  }
  if (consumed) *consumed = at;  // the format is exhausted: no failure
  if (ended) *ended = false;
  return items;
}

std::string formatEngineering(double value, int precision) {
  static constexpr struct {
    double unit;
    const char* symbol;
  } kScale[] = {{1e12, "T"}, {1e9, "G"},  {1e6, "M"},   {1e3, "K"},   {1.0, ""},   {1e-3, "m"},
                {1e-6, "u"}, {1e-9, "n"}, {1e-12, "p"}, {1e-15, "f"}, {1e-18, "a"}};
  constexpr size_t kLast = std::size(kScale) - 1;
  std::string out;
  const double magnitude = std::fabs(value);
  if (!(magnitude >= 1e-21 && magnitude < 1e15)) {  // zero, no number, or outside the table: plain notation
    appendPrintf(out, "%.*g", precision, value);
    return out;
  }
  // The largest scale factor that leaves a mantissa of at least 1 (the smallest one otherwise).
  size_t at = 0;
  while (at < kLast && magnitude < kScale[at].unit * (1.0 - 1e-12)) ++at;
  for (;; --at) {
    const double mantissa = value / kScale[at].unit, size = std::fabs(mantissa);
    // digits before the point: %g would write fewer with an exponent
    const int whole = size >= 100.0 ? 3 : size >= 10.0 ? 2 : 1;
    out.clear();
    appendPrintf(out, "%.*g", precision < 0 ? precision : std::max(precision, whole), mantissa);
    // else it was rounded up to the next factor
    if (at == 0 || std::fabs(std::strtod(out.c_str(), nullptr)) < 1000.0) break;
  }
  return out + kScale[at].symbol;
}

}  // namespace vams
