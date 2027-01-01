// The spelling of tokens (IEEE 1364-2005 clause 3, Verilog-AMS LRM clause 2): where a number, a
// string or a `timescale operand ends, how long the token of a kind is, what a number's text is
// worth. Everything here relies on the NUL after a source text (kSourcePadding).
#include <charconv>
#include <cstring>
#include <string>

#include "vams/lex/lexer.h"

namespace vams {

static bool isDigit(char c) {
  return c >= '0' && c <= '9';
}

NumberScan scanNumber(const char* p) {
  NumberScan r{p, false, *p != '.'};  // `.5` has no digit before its point
  while (isDigit(*p) || *p == '_') ++p;
  if (*p == '.' && isDigit(p[1])) {
    r.isReal = true;
    ++p;
    while (isDigit(*p) || *p == '_') ++p;
  } else if (*p == '.') {  // 9.  4.E3  34.M: a digit on each side of the point (LRM 2.6.2, IEEE 1364 3.5.2)
    r.isReal = true;
    r.ok = false;
    ++p;
    while (isIdentChar(*p)) ++p;
    r.end = p;
    return r;
  }
  if (!isIdentChar(*p)) [[likely]] {  // no exponent, no scale factor
    r.end = p;
    return r;
  }
  if ((*p == 'e' || *p == 'E') && (isDigit(p[1]) || ((p[1] == '+' || p[1] == '-') && isDigit(p[2])))) {
    r.isReal = true;
    p += 2;
    while (isDigit(*p) || *p == '_') ++p;  // an unsigned_number, as the other two parts (A.8.7)
  } else if (std::strchr("TGMKkmunpfa", *p) && !isIdentChar(p[1])) {
    r.isReal = true;  // SI scale factor: 1k, 4.7u, 10f
    ++p;
  }
  if (isIdentChar(*p)) {  // 12abc, 1e, 3.x ...
    r.ok = false;
    while (isIdentChar(*p)) ++p;
  }
  r.end = p;
  return r;
}

// 16 characters at a time (the text is padded) up to one that means something: a quote, a backslash or an end.
StringScan scanString(const char* p) {
  ++p;  // opening quote
  const char* continued = nullptr;
  for (;;) {
    const Bytes16 c = load16(p);
    const uint32_t stops =
        bits16((c == uint8_t{'"'}) | (c == uint8_t{'\\'}) | (c == uint8_t{'\n'}) | (c == uint8_t{0}));
    if (stops == 0) {
      p += 16;
      continue;
    }
    p += std::countr_zero(stops);
    if (*p != '\\') return StringScan{p + (*p == '"'), *p == '"', continued};
    if (p[1] == '\n' || (p[1] == '\r' && p[2] == '\n')) {  // continued on the next line (IEEE 1800 5.9; not LRM 2.6)
      if (!continued) continued = p;
      p += p[1] == '\n' ? 2 : 3;
    } else {
      p += p[1] != '\0' ? 2 : 1;
    }
  }
}

BasedScan scanBased(const char* p) {
  const char* q = p + 1;
  if (*q == 's' || *q == 'S') ++q;
  if (*q == '\0' || !std::strchr("bBoOdDhH", *q)) return {};
  const char base = static_cast<char>(*q | 0x20);
  ++q;
  const char* digits = q;
  while (*digits == ' ' || *digits == '\t') ++digits;
  // Only the digits of the base belong to the number: `1'b1?a:b` is `1'b1?` then `a`.
  auto unknown = [](char c) {
    return c == 'x' || c == 'X' || c == 'z' || c == 'Z' || c == '?';
  };
  auto digit = [&](char c) {
    if (c == '_') return true;
    switch (base) {
      case 'b': return c == '0' || c == '1' || unknown(c);
      case 'o': return (c >= '0' && c <= '7') || unknown(c);
      case 'd': return isDigit(c);
      default: return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || unknown(c);
    }
  };
  const char* end = digits;
  if (base == 'd' && unknown(*end)) {  // decimal: one x or z digit, then underscores only
    ++end;
    while (*end == '_') ++end;
  } else if (*end != '_') {  // a number does not start with an underscore
    while (digit(*end)) ++end;
  }
  if (end == digits) return {q, false};
  return {end, true};
}

// Past white space and comments; at the text's end when a comment is not closed.
static const char* skipBlanks(const char* p) {
  for (;;) {
    while (kCharClass[static_cast<uint8_t>(*p)] == CC_Space) ++p;
    if (p[0] == '/' && p[1] == '/') {
      while (*p != '\0' && *p != '\n') ++p;
    } else if (p[0] == '/' && p[1] == '*') {
      for (p += 2; *p != '\0' && !(p[0] == '*' && p[1] == '/');) ++p;
      if (*p != '\0') p += 2;
    } else {
      return p;
    }
  }
}

TimescaleScan scanTimescale(const char* p) {
  static constexpr std::pair<std::string_view, int32_t> kUnits[] = {{"s", 0},   {"ms", -3},  {"us", -6},
                                                                    {"ns", -9}, {"ps", -12}, {"fs", -15}};
  const char* const start = p;
  auto quantity = [&](int32_t& exponent) {  // 1, 10 or 100, and a unit
    p = skipBlanks(p);
    if (*p != '1') return false;
    exponent = 0;
    for (++p; *p == '0' && exponent < 2; ++p) ++exponent;
    p = skipBlanks(p);
    const std::string_view name(p, static_cast<size_t>(scanIdent(p) - p));
    for (const auto& [unit, power] : kUnits)
      if (name == unit) {
        exponent += power;
        p += name.size();
        return true;
      }
    return false;
  };
  TimescaleScan r{.end = p};
  if (quantity(r.unit)) {
    p = skipBlanks(p);
    r.ok = *p == '/' && quantity((++p, r.precision));
  }
  if (r.ok)
    r.end = p;
  else
    r.end = start + std::strcspn(start, "\n");
  return r;
}

uint32_t tokenLength(TokenKind k, const char* p) {
  if (k == TokenKind::Identifier) return *p == '\\' ? static_cast<uint32_t>(scanEscaped(p) - p) : identLength(p);
  const TokenInfo& ti = info(k);
  if (!ti.spelling.empty()) return static_cast<uint32_t>(ti.spelling.size());
  switch (k) {
    case TokenKind::BasedLiteral: return static_cast<uint32_t>(scanBased(p).end - p);
    case TokenKind::NumberBase: return p[1] == 's' || p[1] == 'S' ? 3 : 2;
    case TokenKind::UdpSymbol: return 1;
    case TokenKind::SystemIdentifier: return identLength(p);  // the `$` too
    case TokenKind::TickIdentifier:
      return 1 + (p[1] == '\\' ? static_cast<uint32_t>(scanEscaped(p + 1) - (p + 1)) : identLength(p + 1));
    case TokenKind::IntLiteral:
    case TokenKind::RealLiteral: return static_cast<uint32_t>(scanNumber(p).end - p);
    case TokenKind::StringLiteral: return static_cast<uint32_t>(scanString(p).end - p);
    case TokenKind::Eof: return 0;
    default: return *p == '\0' ? 0 : 1;
  }
}

double parseNumber(std::string_view text) {
  // Fast path: plain digits with an optional fraction and exponent, which is nearly
  // every literal. One std::from_chars call, no allocation.
  double fast = 0;
  auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), fast);
  if (ec == std::errc() && ptr == text.data() + text.size()) return fast;
  // Slow path: digit separators (1_000) and SI scale factors (4.7k).
  std::string digits;
  const char* exponent = "";  // an SI scale factor is applied as a decimal exponent, so 10f is exactly 10e-15
  for (size_t i = 0; i < text.size(); ++i) {
    char c = text[i];
    if (c == '_') continue;
    bool last = i + 1 == text.size();
    if (last && !isDigit(c) && c != '.') {
      switch (c) {
        case 'T': exponent = "e12"; break;
        case 'G': exponent = "e9"; break;
        case 'M': exponent = "e6"; break;
        case 'K':
        case 'k': exponent = "e3"; break;
        case 'm': exponent = "e-3"; break;
        case 'u': exponent = "e-6"; break;
        case 'n': exponent = "e-9"; break;
        case 'p': exponent = "e-12"; break;
        case 'f': exponent = "e-15"; break;
        case 'a': exponent = "e-18"; break;
        default: break;
      }
      continue;
    }
    digits += c;
  }
  return std::strtod((digits + exponent).c_str(), nullptr);
}

}  // namespace vams
