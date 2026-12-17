#include "vams/lex/lexer.h"

#include <charconv>
#include <cmath>

#include "vams/lex/token_stream.h"
#include "vams/simd/kernels.h"

namespace vams {

// ---- scanners ---------------------------------------------------------------------------
static bool isDigit(char c) { return c >= '0' && c <= '9'; }

NumberScan scanNumber(const char* p) {
  NumberScan r{p, false, true};
  while (isDigit(*p) || *p == '_') ++p;
  if (*p == '.' && isDigit(p[1])) {
    r.isReal = true;
    ++p;
    while (isDigit(*p) || *p == '_') ++p;
  }
  if ((*p == 'e' || *p == 'E') && (isDigit(p[1]) || ((p[1] == '+' || p[1] == '-') && isDigit(p[2])))) {
    r.isReal = true;
    p += 2;
    while (isDigit(*p)) ++p;
  } else if (*p != '\0' && std::strchr("TGMKkmunpfa", *p) && !isIdentChar(p[1])) {
    r.isReal = true;   // SI scale factor: 1k, 4.7u, 10f
    ++p;
  }
  if (isIdentChar(*p)) {   // 12abc, 1e, 3.x ...
    r.ok = false;
    while (isIdentChar(*p)) ++p;
  }
  r.end = p;
  return r;
}

StringScan scanString(const char* p) {
  ++p;   // opening quote
  while (*p != '\0' && *p != '"' && *p != '\n') {
    if (*p == '\\' && p[1] != '\0' && p[1] != '\n') ++p;
    ++p;
  }
  if (*p == '"') return StringScan{p + 1, true};
  return StringScan{p, false};
}

uint32_t tokenLength(TokenKind k, const char* p) {
  const TokenInfo& ti = info(k);
  if (!ti.spelling.empty()) return static_cast<uint32_t>(ti.spelling.size());
  switch (k) {
    case TokenKind::Identifier: return static_cast<uint32_t>(scanIdent(p) - p);
    case TokenKind::SystemIdentifier:
    case TokenKind::TickIdentifier: return static_cast<uint32_t>(scanIdent(p + 1) - p);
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
  const char* exponent = "";   // an SI scale factor is applied as a decimal exponent, so 10f is exactly 10e-15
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
void lex(const SourceManager& sm, FileId file, const LexOptions& options, DiagSink& diags, RawTokens& out) {
  std::string_view text = sm.text(file);
  const char* const base = text.data();   // followed by kSourcePadding NUL bytes
  const size_t n = text.size();
  const char* const end = base + n;
  const char* p = base;

  // Stage 1 (SIMD, simd/kernels.h): one pass turns the text into a structural index, a
  // bitmap of the positions where a token can start, plus bitmaps for the ends of
  // identifiers, lines and block comments.
  // Stage 2 (below) visits tokens by iterating the set bits. The position of the next
  // token no longer depends on having scanned the previous one, so the CPU works on
  // several tokens at once, and white space is never looked at. The bitmaps are
  // scratch: one allocation per thread, reused for every file.
  static thread_local std::vector<uint64_t> scratch;
  const size_t words = simd::bitmapWords(n);
  if (scratch.size() < 4 * words) scratch.resize(4 * words);
  const simd::CharBitmaps bm{scratch.data(), scratch.data() + words, scratch.data() + 2 * words, scratch.data() + 3 * words};
  simd::kernels().classify(base, n, bm);
  auto identEnd = [&](const char* q) { return base + simd::nextZero(bm.ident, static_cast<size_t>(q - base)); };
  auto lineEnd = [&](const char* q) { return base + simd::nextOne(bm.newline, static_cast<size_t>(q - base), n); };

  out.file = file;
  out.toks.clear();
  out.trivia.clear();
  // Every token starts at a set bit of the index, so the bit count bounds the token
  // count: reserve once and write the two columns directly, with no capacity check.
  size_t candidates = 1;   // + Eof
  for (size_t i = 0; i <= n / 64; ++i) candidates += static_cast<size_t>(__builtin_popcountll(bm.starts[i]));
  out.toks.reserve(static_cast<uint32_t>(candidates));
  TokenKind* const kinds = out.toks.col<RawTokens::Kind>();
  uint32_t* const offsets = out.toks.col<RawTokens::Offset>();
  uint32_t count = 0;
  auto add = [&](TokenKind k, const char* start) {
    kinds[count] = k;
    offsets[count++] = static_cast<uint32_t>(start - base);
  };
  auto range = [&](const char* b, const char* e) {
    return DiagSpan::source(SourceRange{sm.loc(file, static_cast<uint32_t>(b - base)), sm.loc(file, static_cast<uint32_t>(e - base))});
  };

  const size_t lastWord = n / 64;
  size_t w = 0, tokenEnd = 0;   // tokenEnd: offset just past the previous token (or comment)
  uint64_t m = bm.starts[0];
  for (;;) {
    while (m == 0 && w < lastWord) m = bm.starts[++w];
    if (m == 0) break;
    size_t off = (w << 6) + static_cast<size_t>(__builtin_ctzll(m));
    m &= m - 1;
    if (off < tokenEnd) {   // inside the previous token: `<+`, 1.5e-3, "a string", a comment
      if (tokenEnd - off >= 64) {   // a long one: jump instead of visiting every bit
        w = tokenEnd >> 6;
        m = bm.starts[w] & (~0ull << (tokenEnd & 63));
      }
      continue;
    }
    p = base + off;
    const char* start = p;
    struct AtExit {   // every path below leaves p at the end of what it consumed
      const char*& p;
      const char* base;
      size_t& tokenEnd;
      ~AtExit() { tokenEnd = static_cast<size_t>(p - base); }
    } atExit{p, base, tokenEnd};
    switch (kCharClass[static_cast<uint8_t>(*p)]) {
      case CC_Space:   // never a token start; kept so the switch stays exhaustive
        ++p;
        continue;
      case CC_Alpha:
        p = identEnd(p);
        add(keywordAt(start, static_cast<size_t>(p - start)), start);
        continue;
      case CC_Digit: {
        NumberScan n = scanNumber(p);
        p = n.end;
        if (!n.ok) [[unlikely]]
          diags.report(DiagId::LexBadNumber, range(start, p))
              .arg(std::string_view(start, static_cast<size_t>(p - start)))
              .label("not a valid number")
              .help("a number is digits, an optional fraction and exponent, and an optional scale factor "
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
        add(TokenKind::StringLiteral, start);
        continue;
      }
      case CC_Tick:
      case CC_Dollar:
        if (kCharClass[static_cast<uint8_t>(p[1])] == CC_Alpha) {
          p = identEnd(p + 1);
          add(*start == '`' ? TokenKind::TickIdentifier : TokenKind::SystemIdentifier, start);
          // The operands of `timescale (1ns/1ps) are not expression syntax: skip its line.
          if (std::string_view(start, static_cast<size_t>(p - start)) == "`timescale") p = lineEnd(p);
          continue;
        }
        break;   // lone ` or $: invalid character
      case CC_Backslash:
        if (p[1] == '\n' || (p[1] == '\r' && p[2] == '\n')) {   // line continuation (macro bodies)
          p += p[1] == '\n' ? 2 : 3;
          continue;
        }
        break;
      case CC_Punct: {
        if (*p == '/' && p[1] == '/') {
          p = lineEnd(p);
          if (options.keepTrivia) {
            out.trivia.push_back(static_cast<uint32_t>(start - base));
            out.trivia.push_back(static_cast<uint32_t>(p - base));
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
            out.trivia.push_back(static_cast<uint32_t>(start - base));
            out.trivia.push_back(static_cast<uint32_t>(p - base));
          }
          continue;
        }
        // Maximal munch over the candidates for this first character (tokens.def order-independent).
        // The next four bytes as one word (the padding makes the read safe); a candidate
        // matches when its bytes do, so each try is a mask and a compare.
        uint8_t c = static_cast<uint8_t>(*p);
        uint32_t word = static_cast<uint8_t>(p[0]) | (static_cast<uint32_t>(static_cast<uint8_t>(p[1])) << 8) |
                        (static_cast<uint32_t>(static_cast<uint8_t>(p[2])) << 16) | (static_cast<uint32_t>(static_cast<uint8_t>(p[3])) << 24);
        bool matched = false;
        for (uint32_t i = kPunctTable.first[c], last = i + kPunctTable.count[c]; i < last; ++i)
          if ((word & kPunctTable.mask[i]) == kPunctTable.value[i]) {
            add(kPunctTable.kinds[i], start);
            p += kPunctTable.length[i];
            matched = true;
            break;
          }
        if (!matched) break;   // e.g. a lone character that only starts a longer operator
        continue;
      }
      case CC_Nul:
        break;   // NUL inside the text (the index has no bits at or beyond the end)
      default:
        break;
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
  add(TokenKind::Eof, end);
  out.toks.grow(count);
}

uint64_t fingerprint(const RawTokens& toks, std::string_view text) {
  uint64_t h = toks.toks.hash(toks.file.v);
  const TokenKind* kinds = toks.toks.col<RawTokens::Kind>();
  const uint32_t* offs = toks.toks.col<RawTokens::Offset>();
  for (uint32_t i = 0; i < toks.size(); ++i)   // spelling of variable tokens is part of the identity
    if (info(kinds[i]).spelling.empty()) h = hashBytes(text.data() + offs[i], tokenLength(kinds[i], text.data() + offs[i]), h);
  return h;
}

static void appendEscaped(std::string& out, std::string_view s) {
  for (char c : s) {
    if (c == '\n') out += "\\n";
    else if (c == '\t') out += "\\t";
    else out += c;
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

uint64_t fingerprint(const TokenStream& ts, const SourceManager& sm) {
  uint64_t h = hashBytes(ts.toks.col<TokenStream::Kind>(), ts.size(), ts.size());
  for (uint32_t i = 0; i < ts.size(); ++i) {
    // Positions are hashed relative to their file so that the fingerprint survives a
    // file being moved to a new address range; text is hashed for variable tokens.
    SourceLoc sp = sm.spelling(ts.loc(i));
    h = hashCombine(h, (uint64_t(sm.fileOf(sp).v) << 32) | sm.offsetOf(sp));
    h = hashCombine(h, ts.loc(i).isExpansion());
    if (info(ts.kind(i)).spelling.empty()) h = hashString(tokenText(ts, sm, i), h);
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
