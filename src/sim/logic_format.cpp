// Display formatting of four-state values (see sim/logic_format.h).
#include "vams/sim/logic_format.h"
#include "vams/sim/format.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>

namespace vams {
namespace {

struct Spec {
  char conv = 0;
  bool minus = false, zero = false, plus = false, space = false, alt = false;
  bool hasWidth = false, hasPrecision = false;
  uint32_t width = 0, precision = 0;
};

// Parses the specification that starts after the `%` at fmt[i]; i is left on the
// conversion letter. Returns false at the end of the string.
bool parseSpec(std::string_view fmt, size_t& i, Spec& s) {
  for (; i < fmt.size(); ++i) {
    char c = fmt[i];
    if (c == '-')
      s.minus = true;
    else if (c == '+')
      s.plus = true;
    else if (c == ' ')
      s.space = true;
    else if (c == '#')
      s.alt = true;
    else if (c == '0' && !s.hasWidth)
      s.zero = true;
    else
      break;
  }
  const size_t from = i;
  s.width = fieldWidth(fmt, i);
  s.hasWidth = i > from;
  if (i < fmt.size() && fmt[i] == '.') {
    s.hasPrecision = true;
    s.precision = fieldWidth(fmt, ++i);
  }
  if (i >= fmt.size()) return false;
  s.conv = fmt[i];
  return true;
}

void pad(std::string& out, std::string_view text, uint32_t width, bool left, char fill = ' ') {
  if (text.size() >= width) {
    out += text;
    return;
  }
  if (left) {
    out += text;
    out.append(width - text.size(), ' ');
  } else {
    out.append(width - text.size(), fill);
    out += text;
  }
}

std::string stripZeros(std::string digits) {
  size_t k = 0;
  while (k + 1 < digits.size() && digits[k] == '0') ++k;
  return digits.substr(k);
}

// The characters of a vector: 8 bits each, leading NUL characters dropped, a NUL that
// remains shown as a space.
std::string charsOf(const LogicVec& v, bool keepLeading) {
  std::string s = lv::toChars(v);
  size_t k = 0;
  if (!keepLeading)
    while (k < s.size() && s[k] == '\0') ++k;
  s = s.substr(k);
  for (char& c : s)
    if (c == '\0') c = ' ';
  return s;
}

LogicVec vecOfReal(double r) {
  return lv::fromReal(r, 64);
}

struct Formatter {
  const LogicFormatContext& ctx;
  std::string& out;
  std::vector<std::string>* issues;

  void issue(std::string text) {
    if (issues) issues->push_back(std::move(text));
  }

  // The common value: at most 64 bits, none of them x or z, in its own width or (`%0d`) in as many digits as it has.
  bool known(const LogicVec& v, char conv, bool isSigned, const Spec& s) {
    if (s.hasWidth || s.minus || v.width() > 64 || v.width() == 0 || v.b()[0]) return false;
    uint64_t bits = v.a()[0];
    char text[88];
    if (conv == 'd') {
      const bool below = isSigned && bits >> (v.width() - 1) & 1;
      if (below) bits = (0 - bits) & (v.width() == 64 ? ~uint64_t(0) : (uint64_t(1) << v.width()) - 1);
      char* p = text;
      if (below) *p++ = '-';
      p = std::to_chars(p, text + sizeof text, bits).ptr;
      const size_t n = static_cast<size_t>(p - text), w = s.zero ? 0 : decimalFieldWidth(v.width(), isSigned);
      if (n < w) out.append(w - n, ' ');
      out.append(text, n);
      return true;
    }
    const uint32_t each = conv == 'b' ? 1 : conv == 'o' ? 3 : 4, n = (v.width() + each - 1) / each;
    for (uint32_t i = 0; i < n; ++i) text[n - 1 - i] = "0123456789abcdef"[bits >> (i * each) & ((1u << each) - 1)];
    uint32_t from = 0;
    while (s.zero && from + 1 < n && text[from] == '0') ++from;
    out.append(text + from, n - from);
    return true;
  }

  void radix(const LogicArg& a, char conv, const Spec& s) {
    LogicVec tmp;
    const LogicVec* v = a.vec;
    if (a.kind == LogicArg::Real) {
      tmp = vecOfReal(a.real);
      v = &tmp;
    }
    if (a.kind == LogicArg::Literal) {
      tmp = LogicVec::fromString(a.text);
      v = &tmp;
    }
    if (!v) {
      out += ' ';
      return;
    }
    bool isSigned = a.isSigned || a.kind == LogicArg::Real;
    if (known(*v, conv, isSigned, s)) return;
    if (conv == 'd') {
      std::string digits = lv::toDecimal(*v, isSigned);
      if (s.hasWidth) {
        if (s.zero && !s.minus) {
          // Zero fill goes between the sign and the digits.
          bool neg = !digits.empty() && digits[0] == '-';
          std::string body = neg ? digits.substr(1) : digits;
          uint32_t w = s.width > (neg ? 1u : 0u) ? s.width - (neg ? 1 : 0) : 0;
          if (neg) out += '-';
          pad(out, body, w, false, '0');
        } else {
          pad(out, digits, s.width, s.minus);
        }
      } else if (s.zero) {
        out += digits;
      } else {
        pad(out, digits, decimalFieldWidth(v->width(), isSigned), s.minus);
      }
      return;
    }
    std::string digits = conv == 'b' ? lv::toBinary(*v) : conv == 'o' ? lv::toOctal(*v) : lv::toHex(*v);
    if (s.hasWidth) {
      if (s.minus)
        pad(out, s.zero ? stripZeros(digits) : digits, s.width, true);
      else
        pad(out, digits, s.width, false, s.zero ? '0' : ' ');
    } else if (s.zero) {
      out += stripZeros(digits);
    } else {
      out += digits;
    }
  }

  void text(const LogicArg& a, const Spec& s) {
    std::string chars;
    uint32_t natural = 0;
    if (a.kind == LogicArg::Literal) {
      chars = std::string(a.text);
      natural = static_cast<uint32_t>(chars.size());
    } else if (a.kind == LogicArg::Vector) {
      chars = charsOf(*a.vec, false);
      natural = (a.vec->width() + 7) / 8;
    } else if (a.kind == LogicArg::Real) {
      LogicVec v = vecOfReal(a.real);
      chars = charsOf(v, false);
      natural = 8;
    } else {
      chars = " ";
      natural = 1;
    }
    uint32_t width = s.hasWidth ? s.width : s.zero ? 0 : natural;
    pad(out, chars, width, s.minus);
  }

  void real(const LogicArg& a, const Spec& s) {
    double r = a.kind == LogicArg::Real ? a.real : a.kind == LogicArg::Vector ? lv::toReal(*a.vec, a.isSigned) : 0.0;
    char fmt[32];
    size_t n = 0;
    fmt[n++] = '%';
    if (s.minus) fmt[n++] = '-';
    if (s.plus) fmt[n++] = '+';
    if (s.space) fmt[n++] = ' ';
    if (s.alt) fmt[n++] = '#';
    if (s.zero && s.hasWidth) fmt[n++] = '0';
    fmt[n++] = '*';
    fmt[n++] = '.';
    fmt[n++] = '*';
    fmt[n++] = s.conv;
    fmt[n] = 0;
    int w = s.hasWidth ? static_cast<int>(std::min<uint32_t>(s.width, 1u << 20)) : 0;
    int p = s.hasPrecision ? static_cast<int>(std::min<uint32_t>(s.precision, 1u << 20)) : 6;
    int len = std::snprintf(nullptr, 0, fmt, w, p, r);
    if (len > 0) {
      std::string buf(static_cast<size_t>(len) + 1, '\0');
      std::snprintf(buf.data(), buf.size(), fmt, w, p, r);
      out.append(buf.data(), static_cast<size_t>(len));
    }
  }

  void time(const LogicArg& a, const Spec& s) {
    if (a.kind == LogicArg::Vector && a.vec && a.vec->hasUnknown()) {  // no time: one letter in the field, as %d
      bool allX = true, allZ = true, anyX = false;
      for (uint32_t i = 0; i < a.vec->width(); ++i) {
        Bit b = a.vec->bit(i);
        allX = allX && b == Bit::X, allZ = allZ && b == Bit::Z, anyX = anyX || b == Bit::X;
      }
      pad(out,
          std::string(1, allX   ? 'x'
                         : allZ ? 'z'
                         : anyX ? 'X'
                                : 'Z'),
          s.hasWidth          ? s.width
          : s.zero            ? 0
          : ctx.timeFormatSet ? static_cast<size_t>(std::max(ctx.tfWidth, 0))
                              : 20,
          false);
      return;
    }
    double t = a.kind == LogicArg::Real ? a.real : a.kind == LogicArg::Vector ? lv::toReal(*a.vec, false) : 0.0;
    bool hasWidth = s.hasWidth || s.zero;
    out += formatTime(t, ctx, hasWidth, s.hasWidth ? s.width : 0);
  }

  void strength(const LogicArg& a) {
    if (a.kind != LogicArg::Vector || !a.vec || a.vec->width() == 0) {
      out += "StX";
      return;
    }
    if (a.strength) {
      int lo = int(a.strength[0] & 15) - 7, hi = int(a.strength[0] >> 4) - 7;
      out += strengthText(lo, hi);
      return;
    }
    switch (a.vec->bit(0)) {
      case Bit::Zero: out += "St0"; break;
      case Bit::One: out += "St1"; break;
      case Bit::Z: out += "HiZ"; break;
      case Bit::X: out += "StX"; break;
    }
  }

  void plain(const LogicArg& a) {
    Spec s;
    switch (a.kind) {
      case LogicArg::Null: out += ' '; return;
      case LogicArg::Real:
        s.conv = 'g';
        real(a, s);
        return;
      case LogicArg::Vector:
        if (a.isString) {
          out += charsOf(*a.vec, false);
          return;
        }
        radix(a, ctx.radix, s);
        return;
      case LogicArg::Literal: return;  // handled by the caller
    }
  }

  // One format string; `next` walks the operands it consumes.
  void run(std::string_view fmt, std::span<const LogicArg> args, size_t& next) {
    for (size_t i = 0; i < fmt.size(); ++i) {
      if (fmt[i] != '%') {
        const size_t to = std::min(fmt.find('%', i), fmt.size());
        out.append(fmt, i, to - i);
        i = to - 1;
        continue;
      }
      size_t start = i;
      ++i;
      Spec s;
      if (!parseSpec(fmt, i, s)) {
        out += fmt.substr(start);
        return;
      }
      char conv = s.conv;
      char lower = (conv >= 'A' && conv <= 'Z') ? static_cast<char>(conv - 'A' + 'a') : conv;
      if (lower == '%') {
        out += '%';
        continue;
      }
      if (lower == 'm') {
        pad(out, ctx.hierName, s.hasWidth ? s.width : 0, s.minus);
        continue;
      }
      if (lower == 'l') {
        out += ctx.libraryCell;
        continue;
      }
      bool known = lower == 'd' || lower == 'b' || lower == 'o' || lower == 'h' || lower == 'x' || lower == 'c' ||
                   lower == 's' || lower == 'e' || lower == 'f' || lower == 'g' || lower == 't' || lower == 'v' ||
                   lower == 'u' || lower == 'z' || (lower == 'r' && ctx.engineering);
      if (!known) {
        issue("unknown conversion `" + std::string(fmt.substr(start, i - start + 1)) + "` in a format string");
        out += fmt.substr(start, i - start + 1);
        continue;
      }
      if (next >= args.size()) {
        issue("conversion `" + std::string(fmt.substr(start, i - start + 1)) + "` has no argument to display");
        continue;
      }
      const LogicArg& a = args[next++];
      switch (lower) {
        case 'd': radix(a, 'd', s); break;
        case 'b':
        case 'o': radix(a, lower, s); break;
        case 'h':
        case 'x': radix(a, 'h', s); break;
        case 'c': {
          char ch = 0;
          if (a.kind == LogicArg::Vector) {
            std::string all = lv::toChars(*a.vec);
            ch = all.empty() ? 0 : all.back();
          } else if (a.kind == LogicArg::Literal) {
            ch = a.text.empty() ? 0 : a.text.back();
          } else if (a.kind == LogicArg::Real) {
            ch = static_cast<char>(static_cast<long long>(a.real));
          }
          out += ch;
          break;
        }
        case 's': text(a, s); break;
        case 'e':
        case 'f':
        case 'g':
          s.conv = conv;
          real(a, s);
          break;
        case 't': time(a, s); break;
        case 'r': {  // Verilog-AMS 9.4.7: engineering notation, the scale factors of 2.6.2
          double r = a.kind == LogicArg::Real     ? a.real
                     : a.kind == LogicArg::Vector ? lv::toReal(*a.vec, a.isSigned)
                                                  : 0.0;
          pad(out, formatEngineering(r, s.hasPrecision ? static_cast<int>(std::min(s.precision, kMaxFieldWidth)) : -1),
              s.hasWidth ? s.width : 0, s.minus);
          break;
        }
        case 'v': strength(a); break;
        default:  // %u, %z: unformatted data, 32-bit words from the least significant, each little-endian (17.1.1.2)
          if (a.kind == LogicArg::Vector && a.vec) {
            const LogicVec& v = *a.vec;
            uint32_t words = std::max<uint32_t>(1, (v.width() + 31) / 32);
            for (uint32_t k = 0; k < words; ++k) {
              uint32_t aw = 0, bw = 0;
              for (uint32_t bit = 0; bit < 32 && k * 32 + bit < v.width(); ++bit) {
                uint32_t b = static_cast<uint32_t>(v.bit(k * 32 + bit));
                if (lower == 'u')
                  aw |= (b == 1 ? 1u : 0u) << bit;  // x and z write 0
                else
                  aw |= (b & 1u) << bit, bw |= (b >> 1 & 1u) << bit;
              }
              for (int byte = 0; byte < 4; ++byte) out += static_cast<char>(aw >> (8 * byte) & 0xff);
              if (lower == 'z')
                for (int byte = 0; byte < 4; ++byte) out += static_cast<char>(bw >> (8 * byte) & 0xff);
            }
          }
          break;
      }
    }
  }
};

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

std::string strengthText(int lo, int hi) {
  static const char* const kNames[8] = {"Hi", "Sm", "Me", "We", "La", "Pu", "St", "Su"};
  auto level = [](int v) {
    return v < 0 ? -v : v;
  };
  if (lo > hi) std::swap(lo, hi);
  if (lo == 0 && hi == 0) return "HiZ";
  if (lo == hi) return std::string(kNames[level(lo)]) + (lo < 0 ? "0" : "1");
  if (lo < 0 && hi > 0) {
    if (-lo == hi) return std::string(kNames[hi]) + "X";
    return std::string(1, static_cast<char>('0' + -lo)) + static_cast<char>('0' + hi) + "X";
  }
  if (hi == 0) return std::string(kNames[-lo]) + "L";
  if (lo == 0) return std::string(kNames[hi]) + "H";
  if (hi < 0) return std::string(1, static_cast<char>('0' + -lo)) + static_cast<char>('0' + -hi) + "0";
  return std::string(1, static_cast<char>('0' + hi)) + static_cast<char>('0' + lo) + "1";
}

std::string formatTime(double value, const LogicFormatContext& ctx, bool hasWidth, uint32_t width) {
  int unit = ctx.timeFormatSet ? ctx.tfUnit : ctx.precision;
  int decimals = ctx.timeFormatSet ? ctx.tfPrecision : 0;
  double scaled = ctx.timeUnit == unit ? value : value * std::pow(10.0, ctx.timeUnit - unit);
  int prec = std::max(0, std::min(decimals, 1 << 20));
  // a whole number: its digits
  if (prec == 0 && scaled >= 0 && scaled < 9007199254740992.0 && scaled == std::floor(scaled)) {
    char text[24];
    std::string all(text, std::to_chars(text, text + sizeof text, static_cast<uint64_t>(scaled)).ptr);
    if (ctx.timeFormatSet) all += ctx.tfSuffix;
    std::string out;
    pad(out, all, hasWidth ? width : static_cast<uint32_t>(std::max(0, ctx.timeFormatSet ? ctx.tfWidth : 20)), false);
    return out;
  }
  int len = std::snprintf(nullptr, 0, "%.*f", prec, scaled);
  std::string text;
  if (len > 0) {
    text.assign(static_cast<size_t>(len) + 1, '\0');
    std::snprintf(text.data(), text.size(), "%.*f", prec, scaled);
    text.resize(static_cast<size_t>(len));
  }
  if (ctx.timeFormatSet) text += ctx.tfSuffix;
  uint32_t w = hasWidth ? width : static_cast<uint32_t>(std::max(0, ctx.timeFormatSet ? ctx.tfWidth : 20));
  std::string out;
  pad(out, text, w, false);
  return out;
}

std::string unescapeVerilogString(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    char c = s[i];
    if (c != '\\' || i + 1 >= s.size()) {
      out += c;
      continue;
    }
    char n = s[++i];
    switch (n) {
      case 'n': out += '\n'; break;
      case 't': out += '\t'; break;
      case '\\': out += '\\'; break;
      case '"': out += '"'; break;
      case 'v': out += '\v'; break;
      case 'f': out += '\f'; break;
      case 'a': out += '\a'; break;
      case '\r':
        if (i + 1 < s.size() && s[i + 1] == '\n')
          ++i;
        else
          out += n;
        break;
      case '\n': break;  // a backslash-newline continues the literal
      case 'x': {
        unsigned v = 0, k = 0;
        auto hex = [](char h) {
          return h >= '0' && h <= '9'   ? h - '0'
                 : h >= 'a' && h <= 'f' ? h - 'a' + 10
                 : h >= 'A' && h <= 'F' ? h - 'A' + 10
                                        : -1;
        };
        while (k < 2 && i + 1 < s.size() && hex(s[i + 1]) >= 0) {
          v = v * 16 + static_cast<unsigned>(hex(s[++i]));
          ++k;
        }
        if (k == 0)
          out += 'x';
        else
          out += static_cast<char>(v);
        break;
      }
      default:
        if (n >= '0' && n <= '7') {
          unsigned v = static_cast<unsigned>(n - '0'), k = 1;
          while (k < 3 && i + 1 < s.size() && s[i + 1] >= '0' && s[i + 1] <= '7') {
            v = v * 8 + static_cast<unsigned>(s[++i] - '0');
            ++k;
          }
          out += static_cast<char>(v & 0xff);
        } else {
          out += n;  // any other escaped character stands for itself
        }
    }
  }
  return out;
}

void formatLogic(std::span<const LogicArg> args, const LogicFormatContext& ctx, std::string& out,
                 std::vector<std::string>* issues) {
  Formatter f{ctx, out, issues};
  size_t i = 0;
  while (i < args.size()) {
    const LogicArg& a = args[i++];
    if (a.kind == LogicArg::Literal && a.verbatim)
      out += a.text;
    else if (a.kind == LogicArg::Literal)
      f.run(a.text, args, i);
    else
      f.plain(a);
  }
}

void formatLogicString(std::string_view format, std::span<const LogicArg> args, const LogicFormatContext& ctx,
                       std::string& out, std::vector<std::string>* issues) {
  Formatter f{ctx, out, issues};
  size_t next = 0;
  f.run(format, args, next);
  // 17.2.3: $sformat ignores operands its format does not consume; say so.
  if (next < args.size())
    f.issue(std::to_string(args.size() - next) + " argument(s) more than the format's conversions are ignored");
}

}  // namespace vams
