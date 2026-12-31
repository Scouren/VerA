// Display formatting of four-state values (see sim/logic_format.h): LogicFormat reads the formats of a call, its Writer
// appends one piece.
#include "vams/sim/logic_format.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "vams/base/digits.h"
#include "vams/sim/format.h"

namespace vams {
namespace {

constexpr uint32_t kFill = digits::kSlack;  // characters of a field that are filled in one step

LogicVec vectorOf(const LogicArg& a) {
  LogicVec v(a.width);
  std::copy_n(a.a, v.words(), v.a());
  std::copy_n(a.b, v.words(), v.b());
  return v;
}

double realOf(const LogicArg& a, bool isSigned) {
  return a.kind == LogicArg::Real ? a.real : a.kind == LogicArg::Vector ? lv::toReal(vectorOf(a), isSigned) : 0.0;
}

}  // namespace

void TextBuffer::grow(size_t n) {
  capacity_ = std::max(2 * capacity_, used_ + n);
  std::unique_ptr<char[]> more = std::make_unique_for_overwrite<char[]>(capacity_);
  std::memcpy(more.get(), text_.get(), used_);
  text_ = std::move(more);
}

// ---- to print ----------------------------------------------------------------------------------------
class LogicFormat::Writer {
 public:
  Writer(const LogicFormatContext& ctx, TextBuffer& out) : ctx_(ctx), out_(out) {}

  // A piece that needs no FormatSpec.
  void quick(const Piece& p, const LogicArg& a) {
    switch (p.kind) {
      case Piece::Power2: power2(p, a); break;
      case Piece::Decimal: decimal(p, a); break;
      case Piece::Characters: characters(p, a); break;
      default: break;
    }
  }

  void general(const FormatSpec& s, const LogicArg& a) {
    std::string text;
    switch (s.conversion) {
      case 'd':
      case 'b':
      case 'o':
      case 'h':
      case 'x':
      case 's': return asVector(s, a);
      case 'c': text = character(a); break;
      case 'e':
      case 'f':
      case 'g': appendReal(text, realOf(a, a.isSigned), s); break;
      case 't': time(text, a, s); break;
      case 'r':  // Verilog-AMS 9.4.7: engineering notation, the scale factors of 2.6.2
        appendField(text, formatEngineering(realOf(a, a.isSigned), s.givenPrecision()), s.hasWidth ? s.width : 0,
                    s.minus);
        break;
      case 'v': text = strength(a); break;
      default:
        if (a.kind == LogicArg::Vector) rawData(text, a, s.conversion == 'z');
        break;
    }
    out_.append(text);
  }

 private:
  // n characters in the field of p; `write` puts them, and up to kSlack more, where it is told.
  template <class Write>
  void field(const Piece& p, uint32_t n, Write&& write) {
    const uint32_t blank = p.width > n ? p.width - n : 0;
    char* const to = out_.room(size_t(blank) + n + kFill);
    write(p.left ? to : fill(to, blank, p.zeros ? '0' : ' '));
    if (p.left) fill(to + n, blank, ' ');
    out_.add(size_t(blank) + n);
  }
  static char* fill(char* to, uint32_t n, char c) {
    std::memset(to, c, kFill);
    if (n > kFill) std::memset(to, c, n);
    return to + n;
  }

  void power2(const Piece& p, const LogicArg& v) {
    const uint32_t bits = p.strip ? std::max(1u, digits::significant(v.a, v.b, (v.width + 63) / 64)) : v.width,
                   n = p.each == 1   ? bits
                       : p.each == 4 ? (bits + 3) / 4
                                     : (bits + 2) / 3;
    field(p, n, [&](char* to) { digits::power2(to, v.a, v.b, v.width, p.each, n); });
  }

  void decimal(const Piece& p, const LogicArg& v) {
    if (v.width > 64 || v.b[0]) return longDecimal(p, v);
    const bool negative = p.isSigned && v.a[0] >> (v.width - 1);
    char text[2 * kFill] = {};
    char* const end = text + kFill;
    char* const at = digits::decimal(end, negative ? (0 - v.a[0]) << (64 - v.width) >> (64 - v.width) : v.a[0]);
    static_assert(digits::kDecimal + 1 <= kFill);
    number(p, negative, at, end, [&](char* to, const char* from) { std::memcpy(to, from, kFill); });
  }
  // Of more than 64 bits (up to 4,096 of them on the stack), or unknown.
  void longDecimal(const Piece& p, const LogicArg& v) {
    if (const char c = digits::unknown(v.a, v.b, v.width)) return field(p, 1, [&](char* to) { *to = c; });
    constexpr uint32_t kWords = 64;
    uint64_t some[kWords];
    char text[digits::decimalRoom(64 * kWords) + 1];
    const uint32_t n = (v.width + 63) / 64, room = digits::decimalRoom(v.width) + 1;
    std::vector<uint64_t> more(n > kWords ? n : 0);
    std::vector<char> moreText(n > kWords ? room : 0);
    uint64_t* const words = n > kWords ? more.data() : some;
    char* const end = (n > kWords ? moreText.data() : text) + room;
    const bool negative = p.isSigned && v.a[n - 1] >> (v.width - 1) % 64;
    uint64_t carry = negative;
    for (uint32_t i = 0; i < n; ++i) {
      words[i] = (negative ? ~v.a[i] : v.a[i]) + carry;
      carry = carry && !words[i];
    }
    if (v.width % 64) words[n - 1] &= (uint64_t(1) << v.width % 64) - 1;
    char* const at = digits::decimal(end, words, n);
    number(p, negative, at, end,
           [&](char* to, const char* from) { std::memcpy(to, from, static_cast<size_t>(end - from)); });
  }
  // The digits [at, end), and room for a sign before them. Zeros that fill the field go between the two.
  template <class Copy>
  void number(Piece p, bool negative, char* at, const char* end, Copy&& copy) {
    if (negative) *--at = '-';
    if (negative && p.zeros) {
      out_.append({at++, 1});
      if (p.width) --p.width;
    }
    field(p, static_cast<uint32_t>(end - at), [&](char* to) { copy(to, at); });
  }

  // The characters of a vector: 8 bits each, unknown bits 0, leading NUL characters dropped, a NUL that remains shown as
  // a blank; or those of a string.
  void characters(const Piece& p, const LogicArg& a) {
    if (a.kind == LogicArg::Literal) {
      const auto n = static_cast<uint32_t>(a.text.size());
      return field(p, n, [&](char* to) { std::memcpy(to, a.text.data(), n); });
    }
    auto at = [&](uint32_t i) {
      return static_cast<char>((a.a[i / 8] & ~a.b[i / 8]) >> 8 * (i % 8));
    };
    uint32_t n = (a.width + 7) / 8;
    while (n && !at(n - 1)) --n;
    field(p, n, [&](char* to) {
      for (uint32_t i = n; i-- > 0;) *to++ = at(i) ? at(i) : ' ';
    });
  }

  // What is no vector as one: a real is rounded to 64 bits, a string is the vector of its characters.
  void asVector(const FormatSpec& s, const LogicArg& a) {
    if (a.kind == LogicArg::Null) {
      std::string blank;
      appendField(blank, " ", s.conversion == 's' && s.hasWidth ? s.width : 0, s.minus);
      return out_.append(blank);
    }
    const LogicVec v = a.kind == LogicArg::Real      ? lv::fromReal(a.real, 64)
                       : a.kind == LogicArg::Literal ? LogicVec::fromString(a.text)
                                                     : vectorOf(a);
    const LogicArg vector = LogicArg::vector(v, a.isSigned || a.kind == LogicArg::Real);
    if (Piece p; simple(s, vector, p))
      quick(p, vector);
    else if (s.conversion != 's')
      out_.append("0");  // of no bits
  }

  static char character(const LogicArg& a) {
    switch (a.kind) {
      case LogicArg::Vector: return a.width ? static_cast<char>(a.a[0] & ~a.b[0]) : '\0';
      case LogicArg::Literal: return a.text.empty() ? '\0' : a.text.back();
      case LogicArg::Real: return static_cast<char>(static_cast<long long>(a.real));
      default: return '\0';
    }
  }

  void time(std::string& out, const LogicArg& a, const FormatSpec& s) {
    const char c = a.kind == LogicArg::Vector ? digits::unknown(a.a, a.b, a.width) : '\0';
    if (!c) return appendTime(out, realOf(a, false), ctx_, s.hasWidth || s.zero, s.hasWidth ? s.width : 0);
    const int natural = ctx_.timeFormatSet ? std::max(ctx_.tfWidth, 0) : 20;  // no time: one letter in the field, as %d
    appendField(out, {&c, 1}, s.hasWidth ? s.width : s.zero ? 0 : static_cast<size_t>(natural), false);
  }

  static std::string strength(const LogicArg& a) {
    static constexpr const char* kStrong[] = {"St0", "St1", "HiZ", "StX"};  // by Bit
    if (a.kind != LogicArg::Vector || a.width == 0) return "StX";
    if (a.strength) return strengthText(int(a.strength[0] & 15) - 7, int(a.strength[0] >> 4) - 7);
    return kStrong[(a.a[0] & 1) | (a.b[0] & 1) << 1];
  }

  // %u, %z: unformatted data, 32-bit words from the least significant, each little-endian (17.1.1.2). %u has two
  // states: x and z write 0; %z has a word of `b` bits behind each of `a` bits.
  static void rawData(std::string& out, const LogicArg& v, bool fourState) {
    auto word = [&](uint32_t bits) {
      for (int byte = 0; byte < 4; ++byte) out += static_cast<char>(bits >> (8 * byte) & 0xff);
    };
    const uint32_t words = std::max<uint32_t>(1, (v.width + 31) / 32);
    for (uint32_t k = 0; k < words; ++k) {
      const bool there = k * 32 < v.width;
      const auto a = static_cast<uint32_t>(there ? v.a[k / 2] >> (k % 2 * 32) : 0);
      const auto b = static_cast<uint32_t>(there ? v.b[k / 2] >> (k % 2 * 32) : 0);
      word(fourState ? a : a & ~b);
      if (fourState) word(b);
    }
  }

  const LogicFormatContext& ctx_;
  TextBuffer& out_;
};

void LogicFormat::append(std::span<const LogicArg> args, const LogicFormatContext& ctx, TextBuffer& out) const {
  Writer w(ctx, out);
  for (const Piece& p : pieces_) {
    if (p.kind == Piece::Text)
      out.appendPadded(texts_.data() + p.arg, p.width);
    else if (p.kind == Piece::General)
      w.general(specs_[p.spec], args[p.arg]);
    else
      w.quick(p, args[p.arg]);
  }
}

// ---- to read ------------------------------------------------------------------------------------------
void LogicFormat::text(std::string_view s) {
  if (s.empty()) return;
  if (pieces_.empty() || pieces_.back().kind != Piece::Text)
    pieces_.push_back({.kind = Piece::Text, .arg = static_cast<uint32_t>(texts_.size() - digits::kSlack)});
  pieces_.back().width += static_cast<uint32_t>(s.size());
  texts_.insert(texts_.size() - digits::kSlack, s);
}

// A conversion of a vector to digits or characters, or of a string to characters: the piece for it (17.1.1.2, 17.1.1.3).
bool LogicFormat::simple(const FormatSpec& s, const LogicArg& a, Piece& p) {
  const bool isVector = a.kind == LogicArg::Vector;
  if (!(isVector && a.width) && !(a.kind == LogicArg::Literal && s.conversion == 's')) return false;
  p.left = s.minus, p.width = s.hasWidth ? s.width : 0;
  p.zeros = s.zero && s.hasWidth && !s.minus;
  p.isSigned = a.isSigned;
  switch (s.conversion) {
    case 'b': p.each = 1; break;
    case 'o': p.each = 3; break;
    case 'h':
    case 'x': p.each = 4; break;
    case 'd':
      p.kind = Piece::Decimal;
      if (!s.hasWidth && !s.zero) p.width = decimalFieldWidth(a.width, a.isSigned);
      return true;
    case 's':
      p.kind = Piece::Characters, p.zeros = false;
      if (!s.hasWidth && !s.zero && isVector) p.width = (a.width + 7) / 8;
      return true;
    default: return false;
  }
  p.kind = Piece::Power2, p.strip = s.zero && !p.zeros;
  return true;
}

// The conversion s of args[arg].
void LogicFormat::add(const FormatSpec& s, std::span<const LogicArg> args, size_t arg, const LogicFormatContext& ctx) {
  const LogicArg& a = args[arg];
  if (a.kind == LogicArg::Literal && !a.whole.empty()) {  // the vector it is (IEEE 1364-2005 5.2.3)
    const LogicVec v = LogicVec::fromString(a.whole);
    LogicArg vector = LogicArg::vector(v, false);
    vector.constant = true;
    return add(s, {&vector, 1}, 0, ctx);
  }
  strengths = strengths || s.conversion == 'v', times = times || s.conversion == 't';
  const bool fixed = a.constant || a.kind == LogicArg::Null || (a.kind == LogicArg::Literal && !a.verbatim);
  if (fixed && s.conversion != 't') {
    TextBuffer known;
    Writer w(ctx, known);
    if (Piece p; simple(s, a, p))
      w.quick(p, a);
    else
      w.general(s, a);
    return text(known.view());
  }
  Piece p;
  if (!simple(s, a, p)) p = {.kind = Piece::General, .spec = static_cast<uint32_t>(specs_.size())}, specs_.push_back(s);
  p.arg = static_cast<uint32_t>(arg);
  pieces_.push_back(p);
}

// One format string; `next` walks the operands it consumes.
void LogicFormat::read(std::string_view format, std::span<const LogicArg> args, size_t& next,
                       const LogicFormatContext& ctx) {
  auto takesOperand = [&](char c) {
    return std::string_view("dbohxcsefgtvuz").contains(c) || (c == 'r' && ctx.engineering);
  };
  for (size_t at = 0; at < format.size();) {
    const size_t to = std::min(format.find('%', at), format.size());
    text(format.substr(at, to - at));
    if (to == format.size()) return;
    const FormatSpec s = readSpec(format, to);
    const std::string_view written = format.substr(to, s.end - to);
    at = s.end;
    if (s.conversion == 0) {
      text(written);
    } else if (s.conversion == '%') {
      text("%");
    } else if (s.conversion == 'm') {
      std::string name;
      appendField(name, ctx.hierName, s.hasWidth ? s.width : 0, s.minus);
      text(name);
    } else if (s.conversion == 'l') {
      text(ctx.libraryCell);
    } else if (!takesOperand(s.conversion)) {
      issues.push_back("unknown conversion `" + std::string(written) + "` in a format string");
      text(written);
    } else if (next >= args.size()) {
      issues.push_back("conversion `" + std::string(written) + "` has no argument to display");
    } else {
      add(s, args, next++, ctx);
    }
  }
}

LogicFormat LogicFormat::ofDisplay(std::span<const LogicArg> args, const LogicFormatContext& ctx) {
  LogicFormat f;
  for (size_t i = 0; i < args.size();) {
    const LogicArg& a = args[i];
    if (a.kind == LogicArg::Literal && !a.verbatim) {
      f.read(a.text, args, ++i, ctx);
      continue;
    }
    FormatSpec s;  // the default format of its type
    s.conversion = a.kind == LogicArg::Real ? 'g' : a.kind == LogicArg::Vector ? ctx.radix : 's';
    s.hasWidth = s.conversion == 's';
    f.add(s, args, i++, ctx);
  }
  return f;
}

LogicFormat LogicFormat::ofString(std::string_view format, std::span<const LogicArg> args,
                                  const LogicFormatContext& ctx) {
  LogicFormat f;
  size_t next = 0;
  f.read(format, args, next, ctx);
  // 17.2.3: $sformat ignores operands its format does not consume; say so.
  if (next < args.size())
    f.issues.push_back(std::to_string(args.size() - next) +
                       " argument(s) more than the format's conversions are ignored");
  return f;
}

// ---- parts used on their own ------------------------------------------------------------------------------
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

void appendTime(std::string& out, double value, const LogicFormatContext& ctx, bool hasWidth, uint32_t width) {
  const int unit = ctx.timeFormatSet ? ctx.tfUnit : ctx.precision;
  const int precision = ctx.timeFormatSet ? std::clamp(ctx.tfPrecision, 0, 1 << 20) : 0;
  const double scaled = ctx.timeUnit == unit ? value : value * std::pow(10.0, ctx.timeUnit - unit);
  const std::string_view suffix = ctx.timeFormatSet ? ctx.tfSuffix : std::string_view();
  const size_t field = hasWidth ? width : static_cast<size_t>(ctx.timeFormatSet ? std::max(ctx.tfWidth, 0) : 20);
  auto put = [&](std::string_view digits) {
    appendField(out, digits, field > suffix.size() ? field - suffix.size() : 0, false);
    out += suffix;
  };
  if (precision == 0 && scaled >= 0 && scaled < 9007199254740992.0 && scaled == std::floor(scaled)) {
    char text[digits::kDecimal];
    char *const end = text + sizeof text, *const at = digits::decimal(end, static_cast<uint64_t>(scaled));
    return put({at, end});
  }
  const int size = std::snprintf(nullptr, 0, "%.*f", precision, scaled);
  std::string text(static_cast<size_t>(std::max(size, 0)) + 1, '\0');
  std::snprintf(text.data(), text.size(), "%.*f", precision, scaled);
  text.pop_back();
  put(text);
}

}  // namespace vams
