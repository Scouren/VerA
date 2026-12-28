#include "vams/lex/lexer.h"
#include "vams/pp/protect.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstring>
#include <cmath>

#include "vams/base/thread_pool.h"
#include "vams/lex/token_stream.h"
#include "vams/simd/kernels.h"

namespace vams {

// ---- scanners ---------------------------------------------------------------------------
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
  if ((*p == 'e' || *p == 'E') && (isDigit(p[1]) || ((p[1] == '+' || p[1] == '-') && isDigit(p[2])))) {
    r.isReal = true;
    p += 2;
    while (isDigit(*p) || *p == '_') ++p;  // an unsigned_number, as the other two parts (A.8.7)
  } else if (*p != '\0' && std::strchr("TGMKkmunpfa", *p) && !isIdentChar(p[1])) {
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

StringScan scanString(const char* p) {
  ++p;  // opening quote
  const char* continued = nullptr;
  while (*p != '\0' && *p != '"' && *p != '\n') {
    if (*p == '\\') {
      if (p[1] == '\n' || (p[1] == '\r' && p[2] == '\n')) {  // continued on the next line (IEEE 1800 5.9; not LRM 2.6)
        if (!continued) continued = p;
        p += p[1] == '\n' ? 2 : 3;
        continue;
      }
      if (p[1] != '\0') ++p;
    }
    ++p;
  }
  if (*p == '"') return StringScan{p + 1, true, continued};
  return StringScan{p, false, continued};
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
  const TokenInfo& ti = info(k);
  if (!ti.spelling.empty()) return static_cast<uint32_t>(ti.spelling.size());
  switch (k) {
    case TokenKind::Identifier: return static_cast<uint32_t>((*p == '\\' ? scanEscaped(p) : scanIdent(p)) - p);
    case TokenKind::BasedLiteral: return static_cast<uint32_t>(scanBased(p).end - p);
    case TokenKind::NumberBase: return p[1] == 's' || p[1] == 'S' ? 3 : 2;
    case TokenKind::UdpSymbol: return 1;
    case TokenKind::SystemIdentifier: return static_cast<uint32_t>(scanIdent(p + 1) - p);
    case TokenKind::TickIdentifier:
      return static_cast<uint32_t>((p[1] == '\\' ? scanEscaped(p + 1) : scanIdent(p + 1)) - p);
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

// ---- lexer ------------------------------------------------------------------------------
namespace {
// The characters that are a token by themselves whatever follows (`(`, `;`, `,`, ...):
// the token; Eof for every other character.
constexpr auto kSingle = [] {
  std::array<TokenKind, 256> t{};
  t.fill(TokenKind::Eof);
  for (size_t c = 1; c < 256; ++c) {
    const uint32_t i = kPunctTable.first[c];
    if (kCharClass[c] == CC_Punct && kPunctTable.count[c] == 1 && kPunctTable.length[i] == 1 && c != '/')
      t[c] = kPunctTable.kinds[i];
  }
  return t;
}();

// Between `table` and `endtable` (a UDP's state table, IEEE 1364-2005 8.1.6) the characters
// 0 1 x ? b r f p n * - are level and edge symbols, written with or without white space between
// them (`01:x`, `(01) 0`). There every letter and digit is one UdpSymbol token of its own, so `0x`
// is not a malformed number. The same holds for the edge descriptors of a timing check,
// `edge [01, 0x, x1]` (15.4): from an `edge` that is followed by `[` up to the `]`.
// Such a text is lexed with this table of character classes; no other text pays for it.
constexpr uint8_t CC_Symbols = CC_Apos + 1;
constexpr auto kSymbolClass = [] {
  auto t = kCharClass;
  for (auto& c : t)
    if (c == CC_Alpha || c == CC_Digit) c = CC_Symbols;
  return t;
}();

// Are these len <= 8 characters all decimal digits? (Reads 8 bytes: the text is padded.)
bool allDigits(const char* p, size_t len) {
  uint64_t w;
  std::memcpy(&w, p, 8);
  const uint64_t used = len >= 8                                     ? ~0ull
                        : std::endian::native == std::endian::little ? (1ull << (8 * len)) - 1
                                                                     : ~(~0ull >> (8 * len));
  constexpr uint64_t kHigh = 0xF0F0F0F0F0F0F0F0ull, kThrees = 0x3030303030303030ull;
  // 0x30..0x3F by the high half, and still so after adding 6: 0x30..0x39.
  return ((((w & kHigh) ^ kThrees) | (((w + 0x0606060606060606ull) & kHigh) ^ kThrees)) & used) == 0;
}

// Where the lexer is. Between two tokens, outside a state table and an edge list, it
// remembers nothing but the position: that is what lets a text be lexed in parts.
struct LexState {
  TokenKind* kinds = nullptr;
  uint32_t* offsets = nullptr;
  uint32_t count = 0;    // tokens written
  size_t tokenEnd = 0;   // offset just past the previous token (or comment)
  bool givenUp = false;  // a part met something only the whole text can be lexed with
};

// Lexes the tokens that start in [from, to). `whole`: the output of a lexer that has the
// text to itself (nullptr: a part, which gives up where it would need more than its share).
void lexSpan(const SourceManager& sm, FileId file, std::string_view text, const simd::CharBitmaps& bm,
             const LexOptions& options, DiagSink& diags, RawTokens* whole, size_t from, size_t to, LexState& st) {
  const char* const base = text.data();
  const size_t n = text.size();
  const char* const end = base + n;
  auto identEnd = [&](const char* q) {
    return base + simd::nextZero(bm.ident, static_cast<size_t>(q - base));
  };
  auto lineEnd = [&](const char* q) {
    return base + simd::nextOne(bm.newline, static_cast<size_t>(q - base), n);
  };
  TokenKind* kinds = st.kinds;
  uint32_t* offsets = st.offsets;
  uint32_t count = st.count;
  size_t tokenEnd = st.tokenEnd;
  auto add = [&](TokenKind k, const char* start) {
    kinds[count] = k;
    offsets[count++] = static_cast<uint32_t>(start - base);
  };
  // The class table in use, and in an edge list the first token not yet known to be before its
  // `]` (kNone32: in a state table).
  const auto* classes = &kCharClass;
  uint32_t edgeList = kNone32;
  // Enters kSymbolClass after `at`. There a run of characters is more than one token: the
  // first time, the bound becomes one token per remaining byte (rare: no scan of the whole
  // text up front). False in a part, which has no table of its own to widen.
  bool perCharacterBound = false;
  auto symbolsFrom = [&](const char* at, uint32_t list) {
    if (!whole) return !(st.givenUp = true);
    classes = &kSymbolClass;
    edgeList = list;
    if (perCharacterBound) return true;
    perCharacterBound = true;
    whole->toks.grow(count);  // keep the rows written so far across the reallocation
    whole->toks.reserve(static_cast<uint32_t>(count + static_cast<size_t>(end - at) + 2));
    whole->toks.clear();
    kinds = whole->toks.col<RawTokens::Kind>();
    offsets = whole->toks.col<RawTokens::Offset>();
    return true;
  };
  auto range = [&](const char* b, const char* e) {
    return DiagSpan::source(
        SourceRange{sm.loc(file, static_cast<uint32_t>(b - base)), sm.loc(file, static_cast<uint32_t>(e - base))});
  };
  // The text of a `define or `pragma goes on in the next line after a backslash (19.3.1), any other
  // does not. `macroText`: a place in the last such text; `at`: the backslash.
  const char* macroText = nullptr;
  auto inMacroText = [&](const char* at) {
    if (macroText == nullptr) return false;
    for (const char* line = lineEnd(macroText); line < at; line = lineEnd(line + 1))
      if (line[-1] != '\\' && !(line[-1] == '\r' && line[-2] == '\\')) return false;
    macroText = at;
    return true;
  };
  std::vector<uint32_t> noTrivia;
  std::vector<uint32_t>& trivia = whole ? whole->trivia : noTrivia;

  const char* p = base;
  const size_t lastWord = to >> 6;
  auto startsOf = [&](size_t i) {
    return i < lastWord ? bm.starts[i] : bm.starts[i] & ((1ull << (to & 63)) - 1);
  };  // of the word, those before `to`
  size_t w = from >> 6;
  uint64_t m = startsOf(w) & (~0ull << (from & 63));
  for (;;) {
    while (m == 0 && w < lastWord) m = startsOf(++w);
    if (m == 0) break;
    size_t off = (w << 6) + static_cast<size_t>(__builtin_ctzll(m));
    m &= m - 1;
    if (off < tokenEnd) {          // inside the previous token: `<+`, 1.5e-3, "a string", a comment
      if (tokenEnd - off >= 64) {  // a long one: jump instead of visiting every bit
        w = tokenEnd >> 6;
        m = w <= lastWord ? startsOf(w) & (~0ull << (tokenEnd & 63)) : 0;
      }
      continue;
    }
    if (const TokenKind single = kSingle[static_cast<uint8_t>(base[off])]; single != TokenKind::Eof) {
      add(single, base + off);
      tokenEnd = off + 1;
      continue;
    }
    p = base + off;
    const char* start = p;
    struct AtExit {  // every path below leaves p at the end of what it consumed
      const char*& p;
      const char* base;
      size_t& tokenEnd;
      ~AtExit() { tokenEnd = static_cast<size_t>(p - base); }
    } atExit{p, base, tokenEnd};
    switch ((*classes)[static_cast<uint8_t>(*p)]) {
      case CC_Symbols: {
        while (edgeList < count && kinds[edgeList] != TokenKind::RBracket) ++edgeList;
        const char* last = identEnd(p);
        if (edgeList < count ||
            (edgeList == kNone32 && keywordAt(start, static_cast<size_t>(last - start)) == TokenKind::KwEndtable)) {
          classes = &kCharClass;  // the end: this is an ordinary token again
          m |= 1ull << (off & 63);
          continue;
        }
        for (; p < last; ++p) add(TokenKind::UdpSymbol, p);
        continue;
      }
      case CC_Space:  // never a token start; kept so the switch stays exhaustive
        ++p;
        continue;
      case CC_Alpha: {
        p = identEnd(p);
        TokenKind kw = keywordAt(start, static_cast<size_t>(p - start));
        add(kw, start);
        if (kw == TokenKind::KwTable)
            [[unlikely]] {  // `real table;` is a misused keyword: a state table does not start with `;`
          const char* q = p;
          while (q < end && (*q == ' ' || *q == '\t')) ++q;
          if (*q != ';' && !symbolsFrom(p, kNone32)) return;
        } else if (kw == TokenKind::KwEdge) [[unlikely]] {
          const char* q = p;
          while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r') ++q;
          if (*q == '[' && !symbolsFrom(p, count)) return;
        }
        continue;
      }
      case CC_Digit: {
        if (count > 0 && start > base && start[-1] == '.' &&
            offsets[count - 1] + 1 == static_cast<size_t>(start - base)) [[unlikely]] {
          // `.2e-7`: one malformed number, not a point and a number (LRM 2.6.2)
          --start;
          --count;
          p = scanNumber(start).end;
          diags.report(DiagId::LexBadNumber, range(start, p))
              .arg(std::string_view(start, static_cast<size_t>(p - start)))
              .label("no digit before the decimal point")
              .help("write `0" + std::string(start, static_cast<size_t>(p - start)) + "`");
          add(TokenKind::RealLiteral, start);
          continue;
        }
        // Most numbers are a few digits and nothing else.
        if (const char* q = identEnd(p); *q != '.' && q - p <= 8 && allDigits(p, static_cast<size_t>(q - p))) {
          p = q;
          add(TokenKind::IntLiteral, start);
          continue;
        }
        NumberScan n = scanNumber(p);
        p = n.end;
        if (!n.ok) [[unlikely]]
          diags.report(DiagId::LexBadNumber, range(start, p))
              .arg(std::string_view(start, static_cast<size_t>(p - start)))
              .label(n.isReal &&
                             std::string_view(start, static_cast<size_t>(p - start)).find('.') != std::string_view::npos
                         ? "a decimal point needs a digit on each side"
                         : "not a valid number")
              .help(
                  "a number is digits, an optional fraction and exponent, and an optional scale factor "
                  "(T G M K k m u n p f a), e.g. `4.7k` or `1e-12`");
        add(n.isReal ? TokenKind::RealLiteral : TokenKind::IntLiteral, start);
        continue;
      }
      case CC_Quote: {
        StringScan s = scanString(p);
        p = s.end;
        if (!s.terminated) [[unlikely]]
          diags.report(DiagId::LexUnterminatedString, range(start, p))
              .label("this string is never closed")
              .help("add a closing `\"` before the end of the line");
        else if (s.continued) [[unlikely]]
          diags.report(DiagId::LexContinuedString, range(s.continued, s.continued + 1))
              .label("the string goes on in the next line")
              .note(
                  "a string is contained on a single line (LRM 2.6, IEEE 1364-2005 3.6); the backslash and the line "
                  "end are left out, as in IEEE 1800");
        add(TokenKind::StringLiteral, start);
        continue;
      }
      case CC_Tick:
      case CC_Dollar:
        if (*start == '$' && isIdentChar(p[1])) {  // $1st too (A.9.3)
          p = identEnd(p + 1);
          add(TokenKind::SystemIdentifier, start);
          continue;
        }
        if (kCharClass[static_cast<uint8_t>(p[1])] == CC_Alpha) {
          p = identEnd(p + 1);
          add(TokenKind::TickIdentifier, start);
          if (const std::string_view name(start, static_cast<size_t>(p - start));
              name == "`define" || name == "`pragma")
            macroText = p;
          // The operand of `timescale (1ns/1ps) is no expression: the preprocessor reads it from the text.
          if (std::string_view(start, static_cast<size_t>(p - start)) == "`timescale") p = scanTimescale(p).end;
          // The encoded lines after `pragma protect data_block (key_block, ...) are not source
          // text (IEEE 1364-2005 28.4.15): the preprocessor reads that line and them as text.
          else if (std::string_view(start, static_cast<size_t>(p - start)) == "`pragma")
            if (size_t e = protect::encodedDataEnd(text, static_cast<size_t>(p - base))) p = base + e;
          continue;
        }
        if (*start == '`') {  // the macro text forms `" `\`" `` (IEEE 1800-2017 22.5.1; src/pp)
          if (p[1] == '"') {
            p += 2;
            add(TokenKind::MacroQuote, start);
            continue;
          }
          if (p[1] == '`') {
            p += 2;
            add(TokenKind::MacroPaste, start);
            continue;
          }
          if (p[1] == '\\' && p[2] == '`' && p[3] == '"') {
            p += 4;
            add(TokenKind::MacroEscQuote, start);
            continue;
          }
          // `\name: a macro named by an escaped identifier (text_macro_identifier ::= identifier,
          // IEEE 1364-2005 19.3.1, A.9.3); the name ends at white space (3.7.1).
          if (p[1] == '\\' && static_cast<unsigned char>(p[2]) > ' ' && p[2] != 0x7f) {
            p = scanEscaped(p + 1);
            add(TokenKind::TickIdentifier, start);
            continue;
          }
        }
        break;  // lone ` or $: invalid character
      case CC_Backslash:
        if ((p[1] == '\n' || (p[1] == '\r' && p[2] == '\n')) && inMacroText(p)) {
          p += p[1] == '\n' ? 2 : 3;
          continue;
        }
        if (static_cast<uint8_t>(p[1]) > ' ' && static_cast<uint8_t>(p[1]) < 0x7F) {  // escaped identifier: \bus+index
          p = scanEscaped(p);
          add(TokenKind::Identifier, start);
          continue;
        }
        break;
      case CC_Apos:
        if (const BasedScan based = scanBased(p); based.end) {
          p = based.end;
          add(based.digits ? TokenKind::BasedLiteral : TokenKind::NumberBase, start);
          // The digits can end inside a run of identifier characters (`'b12`, `'hFG`). The
          // rest of that run has no bit in the index, so it is lexed here.
          if (isIdentChar(*p) && isIdentChar(p[-1])) {
            const char* rest = p;
            if (kCharClass[static_cast<uint8_t>(*p)] == CC_Digit) {
              NumberScan tail = scanNumber(p);
              p = tail.end;
              // `'dz1`, `'b12`: no digit follows a number but its own (IEEE 1364 3.5.1).
              diags.report(DiagId::LexBadNumber, range(start, p))
                  .arg(std::string_view(start, static_cast<size_t>(p - start)))
                  .label(start[1] == 'd' || start[1] == 'D' || start[2] == 'd' || start[2] == 'D'
                             ? "a decimal number is digits, or one x or z digit"
                             : "a digit that the base does not have");
              continue;
            } else {
              p = identEnd(p);
              add(keywordAt(rest, static_cast<size_t>(p - rest)), rest);
            }
          }
          continue;
        }
        [[fallthrough]];  // e.g. the `'{` of an assignment pattern, if tokens.def has it
      case CC_Punct: {
        if (*p == '/' && p[1] == '/') {
          p = lineEnd(p);
          if (options.keepTrivia) {
            trivia.push_back(static_cast<uint32_t>(start - base));
            trivia.push_back(static_cast<uint32_t>(p - base));
          }
          continue;
        }
        if (*p == '/' && p[1] == '*') {
          size_t close = simd::nextOne(bm.starSlash, static_cast<size_t>(p - base) + 2, n);
          p = close < n ? base + close : end;
          if (p == end) {
            diags.report(DiagId::LexUnterminatedComment, range(start, start + 2))
                .label("comment starts here and runs to the end of the file")
                .help("close it with `*/`");
          } else {
            p += 2;
          }
          if (options.keepTrivia) {
            trivia.push_back(static_cast<uint32_t>(start - base));
            trivia.push_back(static_cast<uint32_t>(p - base));
          }
          continue;
        }
        // Maximal munch over the candidates for this first character (tokens.def order-independent).
        // The next four bytes as one word (the padding makes the read safe); a candidate
        // matches when its bytes do, so each try is a mask and a compare.
        uint8_t c = static_cast<uint8_t>(*p);
        uint32_t word = static_cast<uint8_t>(p[0]) | (static_cast<uint32_t>(static_cast<uint8_t>(p[1])) << 8) |
                        (static_cast<uint32_t>(static_cast<uint8_t>(p[2])) << 16) |
                        (static_cast<uint32_t>(static_cast<uint8_t>(p[3])) << 24);
        bool matched = false;
        for (uint32_t i = kPunctTable.first[c], last = i + kPunctTable.count[c]; i < last; ++i)
          if ((word & kPunctTable.mask[i]) == kPunctTable.value[i]) {
            add(kPunctTable.kinds[i], start);
            p += kPunctTable.length[i];
            matched = true;
            break;
          }
        if (!matched) break;  // e.g. a lone character that only starts a longer operator
        continue;
      }
      case CC_Nul: break;  // NUL inside the text (the index has no bits at or beyond the end)
      default: break;
    }
    // Invalid character: report once per run of bytes (keeps UTF-8 sequences in one diagnostic).
    ++p;
    while (p < end && (static_cast<uint8_t>(*p) & 0xC0) == 0x80) ++p;
    char hex[16];
    std::snprintf(hex, sizeof(hex), "0x%02X", static_cast<unsigned>(static_cast<uint8_t>(*start)));
    std::string shown = (static_cast<uint8_t>(*start) >= 0x20 && static_cast<uint8_t>(*start) < 0x7F)
                            ? "`" + std::string(1, *start) + "`"
                            : std::string(hex);
    diags.report(DiagId::LexInvalidChar, range(start, p)).arg(shown).label("not valid here");
    add(TokenKind::Invalid, start);
  }
  st.count = count;
  st.tokenEnd = tokenEnd;
}

// Lexes the text in parts, one task each. The cuts are line starts before a `module`, and
// each part is lexed as if nothing of an earlier token, comment or mode reached into it.
// The parts before it tell whether that was so; if it was not, or if anything is to be
// reported, the answer is no, and the text is lexed in one go. So the tokens are the
// same for any number of threads.
bool lexInParts(const SourceManager& sm, FileId file, std::string_view text, const simd::CharBitmaps& bm,
                ThreadPool& threads, RawTokens& out) {
  constexpr size_t kMinPart = 64 * 1024;  // bytes: some 100 us of work
  const size_t n = text.size(), target = std::max(kMinPart, n / (threads.size() * 4));
  struct Part {
    size_t from = 0, to = 0;
    uint32_t first = 0, bound = 0;  // its rows of the table: at most one token per set bit
    LexState state;
    bool clean = false;
  };
  std::vector<Part> parts;
  for (size_t from = 0; from < n;) {
    size_t to = n;
    if (n - from > target + target / 2)
      if (size_t at = text.find("\nmodule ", from + target); at != std::string_view::npos) to = at + 1;
    parts.push_back(Part{.from = from, .to = to, .state = {}});
    from = to;
  }
  if (parts.size() < 2) return false;
  threads.parallelFor(
      parts.size(),
      [&](size_t k) {
        Part& p = parts[k];
        const size_t a = p.from >> 6, z = p.to >> 6;
        size_t bits = 0;
        for (size_t i = a; i <= z; ++i)
          bits += static_cast<size_t>(__builtin_popcountll(bm.starts[i]));  // the shared words at both ends count twice
        p.bound = static_cast<uint32_t>(bits);
      },
      1);
  uint32_t rows = 1;  // + Eof
  for (Part& p : parts) {
    p.first = rows - 1;
    rows += p.bound;
  }
  out.toks.reserve(rows);
  TokenKind* kinds = out.toks.col<RawTokens::Kind>();
  uint32_t* offsets = out.toks.col<RawTokens::Offset>();
  threads.parallelFor(
      parts.size(),
      [&](size_t k) {
        Part& p = parts[k];
        DiagSink sink;
        p.state.kinds = kinds + p.first;
        p.state.offsets = offsets + p.first;
        p.state.tokenEnd = p.from;
        lexSpan(sm, file, text, bm, LexOptions{}, sink, nullptr, p.from, p.to, p.state);
        p.clean = !p.state.givenUp && sink.all().empty() && p.state.tokenEnd <= p.to;
      },
      1);
  for (const Part& p : parts)
    if (!p.clean) return false;
  uint32_t count = 0;
  for (const Part& p : parts) {  // close the gaps between the parts
    if (count != p.first) {
      std::memmove(kinds + count, kinds + p.first, p.state.count * sizeof(TokenKind));
      std::memmove(offsets + count, offsets + p.first, p.state.count * sizeof(uint32_t));
    }
    count += p.state.count;
  }
  kinds[count] = TokenKind::Eof;
  offsets[count++] = static_cast<uint32_t>(n);
  out.toks.grow(count);
  return true;
}
}  // namespace

void lex(const SourceManager& sm, FileId file, const LexOptions& options, DiagSink& diags, RawTokens& out,
         ThreadPool* threads) {
  std::string_view text = sm.text(file);
  const char* const base = text.data();  // followed by kSourcePadding NUL bytes
  const size_t n = text.size();

  // Stage 1 (SIMD, simd/kernels.h): one pass turns the text into a structural index, a
  // bitmap of the positions where a token can start, plus bitmaps for the ends of
  // identifiers, lines and block comments.
  // Stage 2 (lexSpan) visits tokens by iterating the set bits. The position of the next
  // token no longer depends on having scanned the previous one, so the CPU works on
  // several tokens at once, and white space is never looked at. The bitmaps are
  // scratch: one allocation per thread, reused for every file.
  static thread_local std::vector<uint64_t> scratch;
  const size_t words = simd::bitmapWords(n);
  if (scratch.size() < 4 * words) scratch.resize(4 * words);
  const simd::CharBitmaps bm{scratch.data(), scratch.data() + words, scratch.data() + 2 * words,
                             scratch.data() + 3 * words};
  simd::kernels().classify(base, n, bm);

  out.file = file;
  out.toks.clear();
  out.trivia.clear();
  constexpr size_t kParallelBytes = 128 * 1024;
  if (threads != nullptr && threads->size() > 1 && n >= kParallelBytes && !options.keepTrivia &&
      lexInParts(sm, file, text, bm, *threads, out))
    return;

  // Every token starts at a set bit of the index, so the bit count bounds the token
  // count: reserve once and write the two columns directly, with no capacity check.
  size_t candidates = 1;  // + Eof
  for (size_t i = 0; i <= n / 64; ++i) candidates += static_cast<size_t>(__builtin_popcountll(bm.starts[i]));
  out.toks.reserve(static_cast<uint32_t>(candidates));
  LexState st;
  st.kinds = out.toks.col<RawTokens::Kind>();
  st.offsets = out.toks.col<RawTokens::Offset>();
  lexSpan(sm, file, text, bm, options, diags, &out, 0, n, st);
  // (lexSpan may have moved the table)
  out.toks.col<RawTokens::Kind>()[st.count] = TokenKind::Eof;
  out.toks.col<RawTokens::Offset>()[st.count] = static_cast<uint32_t>(n);
  out.toks.grow(st.count + 1);
}

uint64_t fingerprint(const RawTokens& toks, std::string_view text) {
  uint64_t h = toks.toks.hash(toks.file.v);
  const TokenKind* kinds = toks.toks.col<RawTokens::Kind>();
  const uint32_t* offs = toks.toks.col<RawTokens::Offset>();
  for (uint32_t i = 0; i < toks.size(); ++i)  // spelling of variable tokens is part of the identity
    if (info(kinds[i]).spelling.empty())
      h = hashBytes(text.data() + offs[i], tokenLength(kinds[i], text.data() + offs[i]), h);
  return h;
}

static void appendEscaped(std::string& out, std::string_view s) {
  for (char c : s) {
    if (c == '\n')
      out += "\\n";
    else if (c == '\t')
      out += "\\t";
    else
      out += c;
  }
}

void dumpRawTokens(const RawTokens& toks, const SourceManager& sm, std::string& out) {
  std::string_view text = sm.text(toks.file);
  for (uint32_t i = 0; i < toks.size(); ++i) {
    TokenKind k = toks.toks.at<RawTokens::Kind>(i);
    uint32_t off = toks.toks.at<RawTokens::Offset>(i);
    LineCol lc = sm.lineCol(sm.loc(toks.file, off));
    out += std::to_string(lc.line) + ":" + std::to_string(lc.col) + " " + std::string(info(k).name);
    uint32_t len = tokenLength(k, text.data() + off);
    if (len) {
      out += " `";
      appendEscaped(out, text.substr(off, len));
      out += "`";
    }
    out += "\n";
  }
}

// ---- TokenStream helpers ----------------------------------------------------------------
std::string_view tokenText(const TokenStream& ts, const SourceManager& sm, uint32_t tok) {
  const char* p = sm.ptr(ts.loc(tok));
  return std::string_view(p, tokenLength(ts.kind(tok), p));
}

uint64_t fingerprint(const TokenStream& ts, const SourceManager& sm, std::vector<uint32_t>* content) {
  if (content) content->resize(ts.size());
  uint64_t h = hashBytes(ts.toks.col<TokenStream::Kind>(), ts.size(), ts.size());
  for (const TokenStream::Mark& m : ts.marks)  // directives are part of what later stages see
    h = hashCombine(hashCombine(h, (uint64_t(m.kind) << 32) | m.token),
                    (uint64_t(static_cast<uint32_t>(m.a)) << 32) | static_cast<uint32_t>(m.b));
  for (uint32_t i = 0; i < ts.size(); ++i) {
    // Positions are hashed relative to their file so that the fingerprint survives a
    // file being moved to a new address range; text is hashed for variable tokens.
    SourceLoc sp = sm.spelling(ts.loc(i));
    h = hashCombine(h, (uint64_t(sm.fileOf(sp).v) << 32) | sm.offsetOf(sp));
    h = hashCombine(h, ts.loc(i).isExpansion());
    uint64_t text = static_cast<uint64_t>(ts.kind(i));
    if (info(ts.kind(i)).spelling.empty()) {
      text = hashString(tokenText(ts, sm, i), text);
      h = hashCombine(h, text);
    }
    if (content) (*content)[i] = static_cast<uint32_t>(text ^ (text >> 32));
  }
  return h;
}

void dumpTokenStream(const TokenStream& ts, const SourceManager& sm, std::string& out) {
  for (uint32_t i = 0; i < ts.size(); ++i) {
    out += std::string(info(ts.kind(i)).name);
    std::string_view text = tokenText(ts, sm, i);
    if (!text.empty()) {
      out += " `";
      appendEscaped(out, text);
      out += "`";
    }
    // Macro provenance, innermost first.
    SourceLoc loc = ts.loc(i);
    for (int depth = 0; depth < 8; ++depth) {
      const ExpansionInfo* e = sm.expansion(loc);
      if (!e) break;
      const char* name = sm.ptr(e->macroName);
      out += depth == 0 ? "  <- " : " <- ";
      out += std::string(name, static_cast<size_t>(scanIdent(name) - name));
      loc = e->callBegin;
    }
    out += "\n";
  }
}

}  // namespace vams
