// The lexer: the text of one file -> RawTokens.
//
// Stage 1 (SIMD, simd/kernels.h): one pass turns the text into a structural index, a bitmap of
// the positions where a token can start, plus bitmaps for the ends of identifiers, lines and
// block comments. Stage 2 (Lexer::run) visits tokens by iterating the set bits. The position of
// the next token does not depend on having scanned the previous one, so the CPU works on several
// tokens at once, and white space is never looked at.
//
// Start reading at lex(), at the end. Where a token of each kind ends: scanners.cpp.
#include "vams/lex/lexer.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>

#include "vams/base/thread_pool.h"
#include "vams/lex/token_tables.h"
#include "vams/pp/protect.h"
#include "vams/simd/kernels.h"

namespace vams {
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

std::string_view between(const char* from, const char* to) {
  return {from, static_cast<size_t>(to - from)};
}

// An operator goes on with characters that start one. (The macro text forms begin with a backtick: directiveOrMacro.)
static_assert(std::ranges::all_of(kTokenInfo, [](const TokenInfo& t) {
  return t.cls != TokenClass::Punct || t.spelling[0] == '`' || std::ranges::all_of(t.spelling.substr(1), [](char c) {
           return kCharClass[static_cast<uint8_t>(c)] == CC_Punct;
         });
}));
// Maximal munch: the row of kPunctTable for the operator at p, kNone32 for a character that only starts
// a longer one. The candidates for a first character stand with the longest first; the next four
// bytes are one word (the padding makes the read safe), so each try is a mask and a compare. Before
// a name, a number or a blank only the last one can match, that of one character.
inline uint32_t operatorAt(const char* p) {
  uint32_t next;
  std::memcpy(&next, p, 4);
  if constexpr (std::endian::native != std::endian::little) next = std::byteswap(next);
  const uint8_t c = static_cast<uint8_t>(*p);
  const uint32_t first = kPunctTable.first[c], last = first + kPunctTable.count[c];
  for (uint32_t i = kCharClass[static_cast<uint8_t>(p[1])] == CC_Punct ? first : last - 1; i < last; ++i)
    if ((next & kPunctTable.mask[i]) == kPunctTable.value[i]) return i;
  return kNone32;
}

// Lexes the tokens that start in one span of a text. Between two tokens, outside a state table,
// an edge list and the text of a macro, it remembers nothing but the position: that is what lets a
// text be lexed in parts (lexInParts).
class Lexer {
 public:
  // The tokens go to `kinds` and `offsets`. `whole`: their table, for a lexer that has the text to
  // itself; without it (a part) the lexer gives up where it would need more than its share.
  Lexer(const SourceManager& sm, FileId file, std::string_view text, const simd::CharBitmaps& index, DiagSink& diags,
        TokenKind* kinds, uint32_t* offsets, RawTokens* whole)
      : sm_(sm),
        file_(file),
        base_(text.data()),
        end_(text.data() + text.size()),
        index_(index),
        diags_(diags),
        whole_(whole),
        rows_{kinds, offsets} {}

  // Lexes [from, to). Returns the end of the last token or comment, which can be behind `to`.
  size_t run(size_t from, size_t to);
  uint32_t count() const { return rows_.count; }
  bool gaveUp() const { return gaveUp_; }

 private:
  struct Rows {
    TokenKind* kinds;
    uint32_t* offsets;
    uint32_t count = 0;
    void add(TokenKind k, uint32_t offset) {
      kinds[count] = k;
      offsets[count++] = offset;
    }
  };
  void add(TokenKind k, const char* start) { rows_.add(k, offset(start)); }
  uint32_t offset(const char* p) const { return static_cast<uint32_t>(p - base_); }
  const char* identEnd(const char* p) const { return base_ + simd::nextZero(index_.ident, offset(p)); }
  const char* lineEnd(const char* p) const { return base_ + simd::nextOne(index_.newline, offset(p), offset(end_)); }
  DiagSpan span(const char* from, const char* to) const {
    return DiagSpan::source(SourceRange{sm_.loc(file_, offset(from)), sm_.loc(file_, offset(to))});
  }

  // One token or comment each, from its first character on; they return its end.
  const char* other(uint8_t cls, const char* p);
  const char* symbols(const char* p);  // nullptr: the state table or edge list ends before p
  const char* number(const char* p);
  const char* string(const char* p);
  const char* systemName(const char* p);
  const char* directiveOrMacro(const char* p);
  const char* backslash(const char* p);
  const char* based(const char* p);
  const char* punctuation(const char* p);
  const char* invalid(const char* p);

  void symbolsAfter(TokenKind kind, const char* end);
  void enterSymbols(const char* at, uint32_t edgeList);
  bool inMacroText(const char* backslash);

  const SourceManager& sm_;
  const FileId file_;
  const char* const base_;
  const char* const end_;
  const simd::CharBitmaps index_;
  DiagSink& diags_;
  RawTokens* const whole_;

  Rows rows_;
  bool gaveUp_ = false;
  // The class table in use, and in an edge list the first token not yet known to be before its
  // `]` (kNone32: in a state table).
  const std::array<uint8_t, 256>* classes_ = &kCharClass;
  uint32_t edgeList_ = kNone32;
  bool perCharacterBound_ = false;   // the table has a row for every remaining byte
  const char* macroText_ = nullptr;  // a place in the text of the last `define or `pragma
};

size_t Lexer::run(size_t from, size_t to) {
  const size_t lastWord = to >> 6;
  auto startsOf = [&](size_t word) {  // the bits of a word of the index, those before `to`
    return word < lastWord ? index_.starts[word] : index_.starts[word] & ((1ull << (to & 63)) - 1);
  };
  size_t tokenEnd = from;
  size_t w = from >> 6;
  uint64_t bits = startsOf(w) & (~0ull << (from & 63));
  Rows rows = rows_;  // a local copy, which the compiler can keep in registers; steps that add rows work on rows_
  for (;;) {
    while (bits == 0 && w < lastWord) bits = startsOf(++w);
    if (bits == 0) break;
    const size_t off = (w << 6) + static_cast<size_t>(std::countr_zero(bits));
    const uint64_t here = bits & -bits;
    bits ^= here;
    if (off < tokenEnd) {          // inside the previous token: `<+`, 1.5e-3, "a string", a comment
      if (tokenEnd - off >= 64) {  // a long one: jump instead of visiting every bit
        w = tokenEnd >> 6;
        bits = w <= lastWord ? startsOf(w) & (~0ull << (tokenEnd & 63)) : 0;
      }
      continue;
    }
    // The commonest: a character that stands alone, a word, a line comment, an operator, a short number.
    const char* const p = base_ + off;
    const uint8_t c = static_cast<uint8_t>(*p);
    if (kSingle[c] != TokenKind::Eof) {
      rows.add(kSingle[c], static_cast<uint32_t>(off));
      tokenEnd = off + 1;
      continue;
    }
    const uint8_t cls = (*classes_)[c];
    if (cls == CC_Alpha) {
      const char* const end = identEnd(p);
      const TokenKind kind = keywordAt(p, static_cast<size_t>(end - p));
      rows.add(kind, static_cast<uint32_t>(off));
      tokenEnd = offset(end);
      if (kind != TokenKind::KwTable && kind != TokenKind::KwEdge) [[likely]]
        continue;
      rows_ = rows;
      symbolsAfter(kind, end);
      rows = rows_;
      if (gaveUp_) break;
      continue;
    }
    if (c == '/' && p[1] == '/') {
      tokenEnd = offset(lineEnd(p));
      continue;
    }
    if (cls == CC_Punct && c != '/') {
      if (const uint32_t i = operatorAt(p); i != kNone32) {
        rows.add(kPunctTable.kinds[i], static_cast<uint32_t>(off));
        tokenEnd = off + kPunctTable.length[i];
        continue;
      }
    }
    if (cls == CC_Digit && (off == 0 || p[-1] != '.')) {
      const char* const end = identEnd(p);
      if (*end != '.' && end - p <= 8 && allDigits(p, static_cast<size_t>(end - p))) {
        rows.add(TokenKind::IntLiteral, static_cast<uint32_t>(off));
        tokenEnd = offset(end);
        continue;
      }
    }
    rows_ = rows;
    const char* const end = other(cls, p);
    rows = rows_;
    if (end != nullptr)
      tokenEnd = offset(end);
    else
      bits |= here;  // this one again, as an ordinary token
  }
  rows_ = rows;
  return tokenEnd;
}

const char* Lexer::other(uint8_t cls, const char* p) {
  switch (cls) {
    case CC_Digit: return number(p);
    case CC_Punct: return punctuation(p);
    case CC_Quote: return string(p);
    case CC_Dollar: return systemName(p);
    case CC_Tick: return directiveOrMacro(p);
    case CC_Backslash: return backslash(p);
    case CC_Apos: return based(p);
    case CC_Symbols: return symbols(p);
    default: return invalid(p);  // (a NUL inside the text too; white space has no bit)
  }
}

// ---- names and symbols -----------------------------------------------------------------------------
// After `table` or `edge`, which ends at `end`: does a state table or an edge list follow?
void Lexer::symbolsAfter(TokenKind kind, const char* end) {
  const char* q = end;
  while (kCharClass[static_cast<uint8_t>(*q)] == CC_Space) ++q;
  if (kind == TokenKind::KwEdge && *q == '[') enterSymbols(end, rows_.count);
  if (kind == TokenKind::KwTable && *q != ';') enterSymbols(end, kNone32);  // `real table;` is a misused keyword
}

// Lexes with kSymbolClass from `at` on. There a run of characters is more than one token: the
// first time, the table gets a row for every remaining byte (rare: no scan of the whole text up
// front). A part has no table of its own to widen, and gives up.
void Lexer::enterSymbols(const char* at, uint32_t edgeList) {
  if (whole_ == nullptr) {
    gaveUp_ = true;
    return;
  }
  classes_ = &kSymbolClass;
  edgeList_ = edgeList;
  if (perCharacterBound_) return;
  perCharacterBound_ = true;
  whole_->toks.grow(rows_.count);  // keep the rows written so far across the reallocation
  whole_->toks.reserve(rows_.count + static_cast<uint32_t>(end_ - at) + 2);
  whole_->toks.clear();
  rows_.kinds = whole_->toks.col<RawTokens::Kind>();
  rows_.offsets = whole_->toks.col<RawTokens::Offset>();
}

const char* Lexer::symbols(const char* p) {
  const char* const end = identEnd(p);
  while (edgeList_ < rows_.count && rows_.kinds[edgeList_] != TokenKind::RBracket) ++edgeList_;
  const bool listEnds = edgeList_ < rows_.count;
  const bool tableEnds = edgeList_ == kNone32 && keywordAt(p, static_cast<size_t>(end - p)) == TokenKind::KwEndtable;
  if (listEnds || tableEnds) {
    classes_ = &kCharClass;
    return nullptr;
  }
  for (; p < end; ++p) add(TokenKind::UdpSymbol, p);
  return end;
}

const char* Lexer::systemName(const char* p) {
  if (!isIdentChar(p[1])) return invalid(p);
  add(TokenKind::SystemIdentifier, p);  // $1st too (A.9.3)
  return identEnd(p + 1);
}

const char* Lexer::directiveOrMacro(const char* p) {
  if (kCharClass[static_cast<uint8_t>(p[1])] == CC_Alpha) {
    add(TokenKind::TickIdentifier, p);
    const char* const end = identEnd(p + 1);
    const std::string_view name = between(p + 1, end);
    if (name == "define" || name == "pragma") macroText_ = end;
    // The operand of `timescale (1ns/1ps) is no expression: the preprocessor reads it from the text.
    if (name == "timescale") return scanTimescale(end).end;
    // The encoded lines after `pragma protect data_block (key_block, ...) are not source
    // text (IEEE 1364-2005 28.4.15): the preprocessor reads that line and them as text.
    if (name == "pragma")
      if (const size_t resume = protect::encodedDataEnd(between(base_, end_), offset(end))) return base_ + resume;
    return end;
  }
  // The macro text forms `" `\`" `` (IEEE 1800-2017 22.5.1; src/pp/macros.cpp)
  if (p[1] == '"') return add(TokenKind::MacroQuote, p), p + 2;
  if (p[1] == '`') return add(TokenKind::MacroPaste, p), p + 2;
  if (p[1] == '\\' && p[2] == '`' && p[3] == '"') return add(TokenKind::MacroEscQuote, p), p + 4;
  // `\name: a macro named by an escaped identifier (text_macro_identifier ::= identifier,
  // IEEE 1364-2005 19.3.1, A.9.3); the name ends at white space (3.7.1).
  if (p[1] == '\\' && startsEscapedName(p + 1)) return add(TokenKind::TickIdentifier, p), scanEscaped(p + 1);
  return invalid(p);
}

const char* Lexer::backslash(const char* p) {
  if (startsEscapedName(p)) return add(TokenKind::Identifier, p), scanEscaped(p);  // \bus+index
  if (p[1] == '\n' && inMacroText(p)) return p + 2;
  if (p[1] == '\r' && p[2] == '\n' && inMacroText(p)) return p + 3;
  return invalid(p);
}

// The text of a `define or `pragma goes on in the next line after a backslash (19.3.1); any
// other text does not.
bool Lexer::inMacroText(const char* backslash) {
  if (macroText_ == nullptr) return false;
  for (const char* line = lineEnd(macroText_); line < backslash; line = lineEnd(line + 1))
    if (line[-1] != '\\' && !(line[-1] == '\r' && line[-2] == '\\')) return false;
  macroText_ = backslash;
  return true;
}

// ---- numbers and strings ---------------------------------------------------------------------------
const char* Lexer::number(const char* p) {
  if (rows_.count > 0 && p[-1] == '.' && rows_.offsets[rows_.count - 1] + 1 == offset(p)) [[unlikely]] {
    // `.2e-7`: one malformed number, not a point and a number (LRM 2.6.2)
    --rows_.count;
    --p;
    const char* const end = scanNumber(p).end;
    const std::string_view text = between(p, end);
    diags_.report(DiagId::LexBadNumber, span(p, end))
        .arg(text)
        .label("no digit before the decimal point")
        .help("write `0" + std::string(text) + "`");
    add(TokenKind::RealLiteral, p);
    return end;
  }
  const NumberScan n = scanNumber(p);
  add(n.isReal ? TokenKind::RealLiteral : TokenKind::IntLiteral, p);
  if (!n.ok) [[unlikely]] {
    const std::string_view text = between(p, n.end);
    const bool point = n.isReal && text.contains('.');
    diags_.report(DiagId::LexBadNumber, span(p, n.end))
        .arg(text)
        .label(point ? "a decimal point needs a digit on each side" : "not a valid number")
        .help(
            "a number is digits, an optional fraction and exponent, and an optional scale factor "
            "(T G M K k m u n p f a), e.g. `4.7k` or `1e-12`");
  }
  return n.end;
}

// `'` [s] base digits; else an operator that starts with an apostrophe (`'{`).
const char* Lexer::based(const char* p) {
  const BasedScan scan = scanBased(p);
  if (scan.end == nullptr) return punctuation(p);
  add(scan.digits ? TokenKind::BasedLiteral : TokenKind::NumberBase, p);
  const char* const rest = scan.end;
  if (!isIdentChar(*rest) || !isIdentChar(rest[-1])) return rest;
  // The digits end inside a run of identifier characters (`'b12`, `'hFG`). The rest of that
  // run has no bit in the index, so it is lexed here.
  if (kCharClass[static_cast<uint8_t>(*rest)] != CC_Digit) {
    const char* const end = identEnd(rest);
    add(keywordAt(rest, static_cast<size_t>(end - rest)), rest);
    return end;
  }
  // `'dz1`, `'b12`: no digit follows a number but its own (3.5.1).
  const char* const end = scanNumber(rest).end;
  const bool decimal = (p[1] | 0x20) == 'd' || (p[2] | 0x20) == 'd';
  diags_.report(DiagId::LexBadNumber, span(p, end))
      .arg(between(p, end))
      .label(decimal ? "a decimal number is digits, or one x or z digit" : "a digit that the base does not have");
  return end;
}

const char* Lexer::string(const char* p) {
  const StringScan s = scanString(p);
  add(TokenKind::StringLiteral, p);
  if (!s.terminated) [[unlikely]]
    diags_.report(DiagId::LexUnterminatedString, span(p, s.end))
        .label("this string is never closed")
        .help("add a closing `\"` before the end of the line");
  else if (s.continued) [[unlikely]]
    diags_.report(DiagId::LexContinuedString, span(s.continued, s.continued + 1))
        .label("the string goes on in the next line")
        .note(
            "a string is contained on a single line (LRM 2.6, IEEE 1364-2005 3.6); the backslash and the line end are "
            "left out, as in IEEE 1800");
  return s.end;
}

// ---- operators, comments and the rest ----------------------------------------------------------------
const char* Lexer::punctuation(const char* p) {
  if (p[0] == '/' && p[1] == '*') {
    const char* const close = base_ + simd::nextOne(index_.starSlash, offset(p) + 2, offset(end_));
    if (close < end_) return close + 2;
    diags_.report(DiagId::LexUnterminatedComment, span(p, p + 2))
        .label("comment starts here and runs to the end of the file")
        .help("close it with `*/`");
    return end_;
  }
  const uint32_t i = operatorAt(p);
  if (i == kNone32) return invalid(p);
  add(kPunctTable.kinds[i], p);
  return p + kPunctTable.length[i];
}

// Reports once per run of bytes (keeps UTF-8 sequences in one diagnostic).
const char* Lexer::invalid(const char* p) {
  const uint8_t c = static_cast<uint8_t>(*p);
  const char* end = p + 1;
  while (end < end_ && (static_cast<uint8_t>(*end) & 0xC0) == 0x80) ++end;
  char hex[16];
  std::snprintf(hex, sizeof(hex), "0x%02X", static_cast<unsigned>(c));
  const bool printable = c >= 0x20 && c < 0x7F;
  diags_.report(DiagId::LexInvalidChar, span(p, end))
      .arg(printable ? "`" + std::string(1, *p) + "`" : std::string(hex))
      .label(c == '\v' ? "a vertical tab is no white space (IEEE 1364-2005 3.2, LRM A.9.4)" : "not valid here");
  add(TokenKind::Invalid, p);
  return end;
}

// ---- in parts ------------------------------------------------------------------------------------------
// The most tokens that start in words [from, to] of the index.
uint32_t startBits(const simd::CharBitmaps& index, size_t from, size_t to) {
  size_t bits = 0;
  for (size_t i = from; i <= to; ++i) bits += static_cast<size_t>(std::popcount(index.starts[i]));
  return static_cast<uint32_t>(bits);
}

// Lexes the text in parts, one task each. The cuts are line starts before a `module`, and
// each part is lexed as if nothing of an earlier token, comment or mode reached into it.
// The parts before it tell whether that was so; if it was not, or if anything is to be
// reported, the answer is no, and the text is lexed in one go. So the tokens are the
// same for any number of threads.
bool lexInParts(const SourceManager& sm, FileId file, std::string_view text, const simd::CharBitmaps& index,
                ThreadPool& threads, RawTokens& out) {
  constexpr size_t kMinPart = 64 * 1024;  // bytes: some 100 us of work
  const size_t n = text.size(), target = std::max(kMinPart, n / (threads.size() * 4));
  struct Part {
    size_t from = 0, to = 0;
    uint32_t first = 0, bound = 0;  // its rows of the table: at most one token per set bit
    uint32_t count = 0;
    bool clean = false;
  };
  std::vector<Part> parts;
  for (size_t from = 0; from < n;) {
    size_t to = n;
    if (n - from > target + target / 2)
      if (size_t at = text.find("\nmodule ", from + target); at != std::string_view::npos) to = at + 1;
    parts.push_back(Part{.from = from, .to = to});
    from = to;
  }
  if (parts.size() < 2) return false;
  // (A word of the index that two parts share counts for both.)
  threads.parallelFor(
      parts.size(), [&](size_t k) { parts[k].bound = startBits(index, parts[k].from >> 6, parts[k].to >> 6); }, 1);
  uint32_t rows = 0;
  for (Part& p : parts) {
    p.first = rows;
    rows += p.bound;
  }
  out.toks.reserve(rows + 1);  // + Eof
  TokenKind* const kinds = out.toks.col<RawTokens::Kind>();
  uint32_t* const offsets = out.toks.col<RawTokens::Offset>();
  threads.parallelFor(
      parts.size(),
      [&](size_t k) {
        Part& p = parts[k];
        DiagSink sink;
        Lexer lexer(sm, file, text, index, sink, kinds + p.first, offsets + p.first, nullptr);
        const size_t end = lexer.run(p.from, p.to);
        p.count = lexer.count();
        p.clean = !lexer.gaveUp() && sink.all().empty() && end <= p.to;
      },
      1);
  if (!std::ranges::all_of(parts, &Part::clean)) return false;
  uint32_t count = 0;
  for (const Part& p : parts) {  // close the gaps between the parts
    std::memmove(kinds + count, kinds + p.first, p.count * sizeof(TokenKind));
    std::memmove(offsets + count, offsets + p.first, p.count * sizeof(uint32_t));
    count += p.count;
  }
  out.toks.grow(count);
  return true;
}
}  // namespace

void lex(const SourceManager& sm, FileId file, DiagSink& diags, RawTokens& out, ThreadPool* threads) {
  constexpr size_t kParallelBytes = 128 * 1024;
  const std::string_view text = sm.text(file);
  const size_t n = text.size(), words = simd::bitmapWords(n);
  static thread_local std::vector<uint64_t> scratch;  // the bitmaps: one allocation per thread, reused for every file
  if (scratch.size() < 4 * words) scratch.resize(4 * words);
  uint64_t* const bitmaps = scratch.data();
  const simd::CharBitmaps index{bitmaps, bitmaps + words, bitmaps + 2 * words, bitmaps + 3 * words};
  simd::kernels().classify(text.data(), n, index);

  out.file = file;
  out.toks.clear();
  const bool parallel = threads != nullptr && threads->size() > 1 && n >= kParallelBytes;
  if (!parallel || !lexInParts(sm, file, text, index, *threads, out)) {
    // Every token starts at a set bit of the index, so the bit count bounds the token
    // count: reserve once and write the two columns directly, with no capacity check.
    out.toks.reserve(startBits(index, 0, n / 64) + 1);
    Lexer lexer(sm, file, text, index, diags, out.toks.col<RawTokens::Kind>(), out.toks.col<RawTokens::Offset>(), &out);
    lexer.run(0, n);
    out.toks.grow(lexer.count());
  }
  out.toks.push(TokenKind::Eof, static_cast<uint32_t>(n));
}

}  // namespace vams
