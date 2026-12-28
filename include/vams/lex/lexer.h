// Lexer. Produces `RawTokens` for one file: a SoA of {kind u8, byte offset u32}, i.e.
// 5 bytes per token. Token length and text are not stored; they are recomputed from the
// source on demand (tokenLength), which is cheap and keeps the hot arrays small.
#pragma once
#include <bit>
#include <string>
#include <vector>

#include "vams/base/simd.h"
#include "vams/base/soa.h"
#include "vams/diag/diagnostic.h"
#include "vams/lex/token.h"

namespace vams {

// ---- character classes: one 256-entry table, built at compile time -------------------------
enum CharClass : uint8_t {
  CC_Invalid,
  CC_Space,
  CC_Alpha,
  CC_Digit,
  CC_Punct,
  CC_Quote,
  CC_Tick,
  CC_Dollar,
  CC_Backslash,
  CC_Nul,
  CC_Apos
};
consteval std::array<uint8_t, 256> makeCharTable() {
  std::array<uint8_t, 256> t{};
  for (size_t i = 0; i < 256; ++i) t[i] = CC_Invalid;
  for (char c : {' ', '\t', '\r', '\n', '\f'})
    t[static_cast<uint8_t>(c)] = CC_Space;  // (3.2, A.9.4: not a vertical tab)
  for (size_t c = 'a'; c <= 'z'; ++c) t[c] = CC_Alpha;
  for (size_t c = 'A'; c <= 'Z'; ++c) t[c] = CC_Alpha;
  t['_'] = CC_Alpha;
  for (size_t c = '0'; c <= '9'; ++c) t[c] = CC_Digit;
  for (size_t c = 1; c < 256; ++c)  // every character that starts a PUNCT in tokens.def
    if (kPunctTable.count[c] != 0) t[c] = CC_Punct;
  t['"'] = CC_Quote;
  t['`'] = CC_Tick;
  t['$'] = CC_Dollar;
  t['\\'] = CC_Backslash;
  t['\''] = CC_Apos;  // starts a based literal ('b0, 'sd3); otherwise handled like punctuation
  t[0] = CC_Nul;
  return t;
}
inline constexpr auto kCharClass = makeCharTable();
constexpr bool isIdentChar(char c) {
  uint8_t cc = kCharClass[static_cast<uint8_t>(c)];
  return cc == CC_Alpha || cc == CC_Digit || c == '$';
}

// ---- scanners shared by the lexer and tokenLength (all rely on the NUL after the text) ------
inline const char* scanIdent(const char* p) {
  while (isIdentChar(*p)) ++p;
  return p;
}
struct NumberScan {
  const char* end;
  bool isReal, ok;
};
NumberScan scanNumber(const char* p);
struct StringScan {
  const char* end;
  bool terminated;
  const char* continued = nullptr;  // the first backslash that is followed by a line end
};
StringScan scanString(const char* p);  // p points at the opening quote
// A based literal without its size: `'` [s|S] base-letter, optional blanks, digits of that base
// (IEEE 1364-2005 3.5.1). p points at the apostrophe; `digits` is false when none follow on the
// line: they may still come after a line end or a comment, or from a macro (NumberBase).
struct BasedScan {
  const char* end = nullptr;  // nullptr: no base letter follows
  bool digits = false;
};
BasedScan scanBased(const char* p);
// The operand of `timescale (19.8), 1ns / 100ps, with any white space and comments between its
// parts. p points past the directive's name. If it is malformed, `end` is the end of the line.
struct TimescaleScan {
  const char* end;
  bool ok = false;
  int32_t unit = 0, precision = 0;  // powers of ten of a second
};
TimescaleScan scanTimescale(const char* p);
// An escaped identifier (3.7.1): a backslash, then everything up to white space.
inline const char* scanEscaped(const char* p) {
  ++p;
  while (*p != '\0' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r' && *p != '\f' && *p != '\v') ++p;
  return p;
}
// The name an identifier token denotes: an escaped identifier without its backslash
// (`\cpu3` and `cpu3` are the same name, 3.7.1).
inline std::string_view identName(std::string_view tokenText) {
  return (!tokenText.empty() && tokenText[0] == '\\') ? tokenText.substr(1) : tokenText;
}

// scanIdent for text that is followed by padding (source text is: kSourcePadding), 16
// characters at a time: how many identifier characters stand at p.
inline uint32_t identLength(const char* p) {
  using V = simd::VecN<uint8_t, 16>;
  for (uint32_t n = 0;; n += 16) {
    const V c = simd::load<V>(p + n);
    const auto ident = (((c | uint8_t{0x20}) - uint8_t{'a'}) < uint8_t{26}) || ((c - uint8_t{'0'}) < uint8_t{10}) ||
                       (c == uint8_t{'_'}) || (c == uint8_t{'$'});
    const uint64_t other = ~simd::bits(ident) & 0xFFFF;
    if (other != 0) [[likely]]
      return n + static_cast<uint32_t>(std::countr_zero(other));
  }
}

// Length in bytes of the token of kind `k` whose first character is at `p`.
uint32_t tokenLength(TokenKind k, const char* p);

// Numeric value of an IntLiteral/RealLiteral spelling, SI scale factor included.
double parseNumber(std::string_view text);

struct RawTokens {
  enum : size_t { Kind, Offset };
  FileId file;
  MultiArray<TokenKind, uint32_t> toks;  // always ends with Eof
  std::vector<uint32_t> trivia;          // side table: [begin, end) offsets of comments (only with keepTrivia)
  uint32_t size() const { return toks.size(); }
};
static_assert(decltype(RawTokens::toks)::kBytesPerRow == 5, "a token is 5 bytes");

struct LexOptions {
  bool keepTrivia = false;  // record comments for formatters / language servers
};

class ThreadPool;
void lex(const SourceManager& sm, FileId file, const LexOptions& options, DiagSink& diags, RawTokens& out,
         ThreadPool* threads = nullptr);
uint64_t fingerprint(const RawTokens& toks, std::string_view text);
void dumpRawTokens(const RawTokens& toks, const SourceManager& sm, std::string& out);

}  // namespace vams
