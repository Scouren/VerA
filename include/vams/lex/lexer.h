// Lexer. Produces `RawTokens` for one file: a SoA of {kind u8, byte offset u32}, i.e.
// 5 bytes per token. Token length and text are not stored; they are recomputed from the
// source on demand (tokenLength), which is cheap and keeps the hot arrays small.
#pragma once
#include <string>
#include <vector>

#include "vams/base/soa.h"
#include "vams/diag/diagnostic.h"
#include "vams/lex/token.h"

namespace vams {

// ---- character classes: one 256-entry table, built at compile time -------------------------
enum CharClass : uint8_t { CC_Invalid, CC_Space, CC_Alpha, CC_Digit, CC_Punct, CC_Quote, CC_Tick, CC_Dollar, CC_Backslash, CC_Nul };
consteval std::array<uint8_t, 256> makeCharTable() {
  std::array<uint8_t, 256> t{};
  for (size_t i = 0; i < 256; ++i) t[i] = CC_Invalid;
  for (char c : {' ', '\t', '\r', '\n', '\f', '\v'}) t[static_cast<uint8_t>(c)] = CC_Space;
  for (size_t c = 'a'; c <= 'z'; ++c) t[c] = CC_Alpha;
  for (size_t c = 'A'; c <= 'Z'; ++c) t[c] = CC_Alpha;
  t['_'] = CC_Alpha;
  for (size_t c = '0'; c <= '9'; ++c) t[c] = CC_Digit;
  for (size_t c = 1; c < 256; ++c)   // every character that starts a PUNCT in tokens.def
    if (kPunctTable.count[c] != 0) t[c] = CC_Punct;
  t['"'] = CC_Quote;
  t['`'] = CC_Tick;
  t['$'] = CC_Dollar;
  t['\\'] = CC_Backslash;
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
};
StringScan scanString(const char* p);   // p points at the opening quote

// Length in bytes of the token of kind `k` whose first character is at `p`.
uint32_t tokenLength(TokenKind k, const char* p);

// Numeric value of an IntLiteral/RealLiteral spelling, SI scale factor included.
double parseNumber(std::string_view text);

struct RawTokens {
  enum : size_t { Kind, Offset };
  FileId file;
  MultiArray<TokenKind, uint32_t> toks;   // always ends with Eof
  std::vector<uint32_t> trivia;           // side table: [begin, end) offsets of comments (only with keepTrivia)
  uint32_t size() const { return toks.size(); }
};
static_assert(decltype(RawTokens::toks)::kBytesPerRow == 5, "a token is 5 bytes");

struct LexOptions {
  bool keepTrivia = false;   // record comments for formatters / language servers
};

void lex(const SourceManager& sm, FileId file, const LexOptions& options, DiagSink& diags, RawTokens& out);
uint64_t fingerprint(const RawTokens& toks, std::string_view text);
void dumpRawTokens(const RawTokens& toks, const SourceManager& sm, std::string& out);

}  // namespace vams
