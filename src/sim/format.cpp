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

#include "vams/base/digits.h"
#include "vams/base/wide_ops.h"
#include "vams_sim.h"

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

// The body in the field of its specification, if it has one.
void pad(std::string& out, std::string_view body, const FormatSpec& s, char fill = ' ') {
  appendField(out, body, s.hasWidth ? s.width : 0, s.minus, s.minus ? ' ' : fill);
}

uint64_t maskTo(int64_t v, unsigned bits) {
  return bits >= 64 ? static_cast<uint64_t>(v) : static_cast<uint64_t>(v) & ((uint64_t(1) << bits) - 1);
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
bool isWide(const FormatArg& a) {
  return a.kind == FormatArg::Integer && a.bits > 64;
}
// An integer of more than 64 bits as its words, the bits beyond its width 0.
std::vector<uint64_t> wordsOf(const FormatArg& a) {
  std::vector<uint64_t> words((a.bits + 63u) / 64, a.isSigned && a.i < 0 ? ~uint64_t(0) : 0);
  words[0] = static_cast<uint64_t>(a.i);
  for (size_t k = 1; a.more && k < words.size(); ++k) words[k] = static_cast<uint64_t>(a.more[k - 1].integer);
  if (a.bits % 64) words.back() &= (uint64_t(1) << a.bits % 64) - 1;
  return words;
}

double realOf(const FormatArg& a) {
  if (!isWide(a)) {
    const bool huge = a.kind == FormatArg::Integer && a.bits == 64 && !a.isSigned;
    return a.kind == FormatArg::Real ? a.r
           : huge                    ? static_cast<double>(static_cast<uint64_t>(a.i))
                                     : static_cast<double>(integerOf(a));
  }
  NumberOps numbers;
  WideOps<NumberOps> w(numbers);
  std::vector<uint64_t> pieces;
  for (uint64_t word : wordsOf(a)) pieces.push_back(static_cast<uint32_t>(word)), pieces.push_back(word >> 32);
  return w.toReal(w.cut(pieces, a.bits), a.bits, a.isSigned);
}

// The decimal digits of the magnitude of such an integer; `negative`: whether it is.
std::string wideDigits(const FormatArg& a, bool& negative) {
  std::vector<uint64_t> words = wordsOf(a);
  negative = a.isSigned && (words.back() >> (a.bits - 1) % 64 & 1) != 0;
  if (negative) {
    uint64_t carry = 1;
    for (uint64_t& w : words) w = ~w + carry, carry = carry && w == 0;
    if (a.bits % 64) words.back() &= (uint64_t(1) << a.bits % 64) - 1;
  }
  std::string room(digits::decimalRoom(a.bits), '0');
  char* const end = room.data() + room.size();
  return std::string(digits::decimal(end, words.data(), static_cast<uint32_t>(words.size())), end);
}

void decimal(const FormatArg& a, const FormatSpec& s, std::string& out) {
  int64_t v = integerOf(a);
  bool isSigned = a.kind != FormatArg::Integer || a.isSigned;
  unsigned bits = a.kind == FormatArg::Integer ? a.bits : 32;
  bool negative = isSigned && v < 0;
  uint64_t magnitude = negative   ? uint64_t(0) - static_cast<uint64_t>(v)
                       : isSigned ? static_cast<uint64_t>(v)
                                  : maskTo(v, bits);
  char text[digits::kDecimal];
  char* const end = text + sizeof text;
  std::string digits = isWide(a) ? wideDigits(a, negative) : std::string(digits::decimal(end, magnitude), end);
  std::string sign = negative ? "-" : s.plus ? "+" : s.space ? " " : "";
  if (s.hasPrecision && digits.size() < s.precision) digits.insert(0, s.precision - digits.size(), '0');
  if (s.plain()) {  // automatic field: the widest value of the type, sign column included
    return appendField(out, sign + digits, decimalFieldWidth(bits, isSigned), false);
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
  const uint64_t v = maskTo(integerOf(a), bits), none = 0;
  unsigned full = (bits + bitsPerDigit - 1) / bitsPerDigit;
  std::string digits(full + digits::kSlack, '0');
  if (isWide(a)) {
    const std::vector<uint64_t> words = wordsOf(a), zeros(words.size(), 0);
    digits::power2(digits.data(), words.data(), zeros.data(), bits, bitsPerDigit, full);
  } else {
    digits::power2(digits.data(), &v, &none, bits, bitsPerDigit, full);
  }
  digits.resize(full);
  if (s.upper && bitsPerDigit == 4)
    for (char& c : digits) c = static_cast<char>(std::toupper(c));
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
      appendReal(out, realOf(a), plain);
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
        appendReal(out, realOf(a), g);
      } else {  // an integral value as a string: one character per byte, leading NULs dropped
        unsigned bytes = (a.kind == FormatArg::Integer ? a.bits + 7u : 32u) / 8;
        const std::vector<uint64_t> words = isWide(a) ? wordsOf(a) : std::vector<uint64_t>();
        const uint64_t v = static_cast<uint64_t>(integerOf(a));
        std::string chars;
        for (unsigned b = bytes; b-- > 0;) {
          char c = static_cast<char>((words.empty() ? v >> (8 * b) : words[b / 8] >> (8 * (b % 8))) & 0xff);
          if (c != 0 || !chars.empty()) chars += c;
        }
        text(chars, s, out);
      }
      return;
    case 'e':
    case 'f':
    case 'g': appendReal(out, realOf(a), s); return;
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

uint32_t decimalFieldWidth(uint32_t width, bool isSigned) {
  if (width == 0) return 1;
  // The number of digits of 2**n - 1 (and of 2**n) is floor(n * log10(2)) + 1.
  auto digits = [](uint32_t n) {
    return static_cast<uint32_t>(std::floor(n * 0.30102999566398119521)) + 1;
  };
  if (!isSigned) return digits(width);
  return digits(width - 1) + 1;
}

void appendField(std::string& out, std::string_view body, size_t width, bool left, char fill) {
  const size_t blank = width > body.size() ? width - body.size() : 0;
  if (!left) out.append(blank, fill);
  out += body;
  if (left) out.append(blank, ' ');
}

void appendReal(std::string& out, double value, const FormatSpec& s) {
  std::string spec = "%";
  if (s.minus) spec += '-';
  if (s.plus) spec += '+';
  if (s.space) spec += ' ';
  if (s.hash) spec += '#';
  if (s.zero) spec += '0';
  spec += "*.*";
  spec += s.upper ? static_cast<char>(s.conversion - 'a' + 'A') : s.conversion;
  const int width = s.hasWidth ? static_cast<int>(std::min(s.width, kMaxFieldWidth)) : 0;
  appendPrintf(out, spec.c_str(), width, s.givenPrecision(), printable(value));
}

FormatSpec readSpec(std::string_view f, size_t at) {
  FormatSpec s;
  s.begin = at++;
  for (; at < f.size(); ++at) {
    if (f[at] == '-')
      s.minus = true;
    else if (f[at] == '+')
      s.plus = true;
    else if (f[at] == ' ')
      s.space = true;
    else if (f[at] == '#')
      s.hash = true;
    else if (f[at] == '0')
      s.zero = true;
    else
      break;
  }
  if (at < f.size() && isDigit(f[at])) {
    s.hasWidth = true;
    s.width = fieldWidth(f, at);
  }
  if (at < f.size() && f[at] == '.') {
    s.hasPrecision = true;
    s.precision = fieldWidth(f, ++at);
  }
  s.end = std::min(at + 1, f.size());
  if (at < f.size()) {
    s.upper = f[at] >= 'A' && f[at] <= 'Z';
    s.conversion = s.upper ? static_cast<char>(f[at] - 'A' + 'a') : f[at];
  }
  return s;
}

std::vector<FormatSpec> parseFormat(std::string_view f) {
  std::vector<FormatSpec> specs;
  for (size_t i = f.find('%'); i < f.size(); i = f.find('%', specs.back().end)) {
    FormatSpec s = readSpec(f, i);
    if (s.conversion == 'x') s.conversion = 'h';  // 1364 17.1.1.2: %x is a synonym of %h
    if (std::string_view("dhobcsefgrmltv%").find(s.conversion) == std::string_view::npos) s.conversion = 0;
    specs.push_back(s);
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

// ---- scanning -------------------------------------------------------------------------------------------------------
namespace {

// How much of the front of `s` is a number as %f, %e and %g read it (17.2.4.3): sign, digits with a point,
// exponent. (strtod would take `inf`, `nan` and hexadecimal numbers, too.)
size_t decimalNumber(std::string_view s) {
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

int digitOf(char c) {  // 16: none
  if (isDigit(c)) return c - '0';
  const char lower = static_cast<char>(c | 0x20);
  return lower >= 'a' && lower <= 'f' ? lower - 'a' + 10 : 16;
}

// The power of ten of a scale factor of LRM 2.6.2; 1: the letter is none.
double scaleOf(char letter) {
  switch (letter) {
    case 'T': return 1e12;
    case 'G': return 1e9;
    case 'M': return 1e6;
    case 'K':
    case 'k': return 1e3;
    case 'm': return 1e-3;
    case 'u': return 1e-6;
    case 'n': return 1e-9;
    case 'p': return 1e-12;
    case 'f': return 1e-15;
    case 'a': return 1e-18;
    default: return 1.0;
  }
}

struct Scanner {
  std::string_view in;
  bool nulIsSpace;
  size_t at = 0;

  bool space(char c) const { return std::isspace(static_cast<unsigned char>(c)) || (nulIsSpace && c == '\0'); }
  void skipSpace() {
    while (at < in.size() && space(in[at])) ++at;
  }
  bool literal(char c) {
    if (at >= in.size() || in[at] != c) return false;
    ++at;
    return true;
  }
  // The field of a conversion: at most `limit` characters from `at` on. False, with nothing read: it is none.
  bool integer(int base, size_t limit, ScanItem& item) {
    const size_t start = at;
    bool negative = false;
    if (at < limit && (in[at] == '-' || in[at] == '+')) negative = in[at++] == '-';
    const size_t first = at;
    uint64_t v = 0;
    for (; at < limit; ++at) {
      if (in[at] == '_' && at > first) continue;
      const int d = digitOf(in[at]);
      if (d >= base) break;
      v = v * static_cast<uint64_t>(base) + static_cast<uint64_t>(d);
    }
    if (at == first) return at = start, false;
    item.kind = ScanItem::Integer;
    item.i = static_cast<int32_t>(static_cast<uint32_t>(negative ? 0 - v : v));  // an `integer` has 32 bits (LRM 3.2)
    return true;
  }
  bool real(bool scaled, size_t limit, ScanItem& item) {
    const std::string text(in.substr(at, decimalNumber(in.substr(at, limit - at))));
    if (text.empty()) return false;
    at += text.size();
    item.kind = ScanItem::Real;
    item.r = std::strtod(text.c_str(), nullptr);
    if (const double scale = scaled && at < limit ? scaleOf(in[at]) : 1.0; scale != 1.0) item.r *= scale, ++at;
    return true;
  }
  bool characters(size_t limit, ScanItem& item) {
    const size_t start = at;
    while (at < limit && !space(in[at])) ++at;
    item.kind = ScanItem::String;
    item.s = std::string(in.substr(start, at - start));
    return at > start;
  }
  bool character(ScanItem& item) {
    if (at >= in.size()) return false;
    item.kind = ScanItem::Integer;
    item.i = static_cast<unsigned char>(in[at++]);
    return true;
  }
  bool convert(char conversion, size_t width, ScanItem& item) {
    if (conversion == '\0') return false;  // the format ends here
    if (conversion == 'c') return character(item);
    skipSpace();  // "for all descriptors except c, white space leading an input field is ignored"
    const size_t limit = width ? std::min(in.size(), at + width) : in.size();
    switch (conversion) {
      case 'd': return integer(10, limit, item);
      case 'h':
      case 'x': return integer(16, limit, item);
      case 'o': return integer(8, limit, item);
      case 'b': return integer(2, limit, item);
      case 'e':
      case 'f':
      case 'g': return real(false, limit, item);
      case 'r': return real(true, limit, item);
      case 's': return characters(limit, item);
      default: return false;
    }
  }
};

}  // namespace

std::vector<ScanItem> scanFormat(std::string_view in, std::string_view f, size_t* consumed, std::string_view hierName,
                                 bool nulIsSpace, bool* ended) {
  std::vector<ScanItem> items;
  Scanner scanner{in, nulIsSpace};
  bool converted = false;  // a conversion was made (assigned or not)
  bool good = true;
  for (size_t i = 0; good && i < f.size(); ++i) {
    if (scanner.space(f[i])) {
      scanner.skipSpace();
      continue;
    }
    if (f[i] != '%') {
      good = scanner.literal(f[i]);
      continue;
    }
    const bool suppress = i + 1 < f.size() && f[i + 1] == '*';
    i += suppress ? 2 : 1;
    const size_t width = fieldWidth(f, i);
    const char conversion = i < f.size() && f[i] >= 'A' && f[i] <= 'Z' ? static_cast<char>(f[i] | 0x20)
                            : i < f.size()                             ? f[i]
                                                                       : '\0';
    if (conversion == '%') {
      scanner.skipSpace();
      good = scanner.literal('%');
      continue;
    }
    ScanItem item;
    if (conversion == 'm') {  // the hierarchical name; no input is read (9.5.4.2)
      item.kind = ScanItem::String;
      item.s = std::string(hierName);
    } else {
      good = scanner.convert(conversion, width, item);
    }
    if (!good) break;
    if (!suppress) items.push_back(std::move(item));
    converted = true;
  }
  if (consumed) *consumed = scanner.at;
  if (ended) *ended = !good && !converted && scanner.at >= in.size();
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
    appendPrintf(out, "%.*g", precision, printable(value));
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
