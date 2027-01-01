// Token kinds and every table derived from defs/tokens.def and defs/operators.def.
// All of it is built by consteval functions; the lexer only indexes into the results.
#pragma once
#include <array>
#include <initializer_list>
#include <string_view>

#include "vams/base/config.h"
#include "vams/base/language.h"

namespace vams {

enum class TokenKind : uint8_t {
#define TOKEN(name, desc) name,
#define PUNCT(name, spelling) name,
#define KEYWORD(name, spelling, langs) Kw##name,
#include "vams/defs/tokens.def"
  Count_
};
constexpr size_t kNumTokens = static_cast<size_t>(TokenKind::Count_);
static_assert(kNumTokens <= 256, "TokenKind must stay one byte: it is a SoA column");

enum class TokenClass : uint8_t { Variable, Punct, Keyword };
struct TokenInfo {
  std::string_view name;      // enumerator name, for dumps
  std::string_view spelling;  // empty for variable-spelling tokens
  std::string_view description;
  TokenClass cls;
  uint8_t langs;  // languages in which a keyword is reserved
};
inline constexpr TokenInfo kTokenInfo[] = {
#define TOKEN(name, desc) {#name, "", desc, TokenClass::Variable, lang::All},
#define PUNCT(name, spelling) {#name, spelling, spelling, TokenClass::Punct, lang::All},
#define KEYWORD(name, spelling, langs) {"Kw" #name, spelling, spelling, TokenClass::Keyword, langs},
#include "vams/defs/tokens.def"
};
constexpr const TokenInfo& info(TokenKind k) {
  return kTokenInfo[idx(k)];
}
constexpr bool isKeyword(TokenKind k) {
  return info(k).cls == TokenClass::Keyword;
}

// (Keywords and punctuation by their spelling: lex/token_tables.h.)

// ---- operators -------------------------------------------------------------------------------
// The precedence of each binary operator; 0 = not a binary operator.
consteval std::array<uint8_t, kNumTokens> makeBinaryPrecedence() {
  std::array<uint8_t, kNumTokens> t{};
#define BINOP(tok, prec, rassoc, hop)                                           \
  if (rassoc) throw "operators.def: the parser has left-associative operators"; \
  t[idx(TokenKind::tok)] = prec;
#include "vams/defs/operators.def"
  return t;
}
inline constexpr auto kBinaryPrecedence = makeBinaryPrecedence();
consteval std::array<bool, kNumTokens> makePrefixOps() {
  std::array<bool, kNumTokens> t{};
  t[idx(TokenKind::Plus)] = true;
#define UNOP(tok, hop) t[idx(TokenKind::tok)] = true;
#include "vams/defs/operators.def"
  return t;
}
inline constexpr auto kPrefixOps = makePrefixOps();

// ---- compiler directives -----------------------------------------------------------------------
enum class Directive : uint8_t {
#define DIRECTIVE(name, spelling) name,
#include "vams/defs/tokens.def"
  Count_
};
inline constexpr std::string_view kDirectives[] = {
#define DIRECTIVE(name, spelling) spelling,
#include "vams/defs/tokens.def"
};
constexpr size_t kNumDirectives = static_cast<size_t>(Directive::Count_);
// A bit set of token kinds for parser follow/synchronisation sets. The constructor is
// consteval: every set, even one written inline at a call site, is built by the compiler.
struct TokenSet {
  uint64_t w[4] = {0, 0, 0, 0};
  consteval TokenSet(std::initializer_list<TokenKind> kinds) {
    for (TokenKind k : kinds) w[static_cast<size_t>(k) >> 6] |= uint64_t(1) << (static_cast<size_t>(k) & 63);
  }
  consteval TokenSet without(TokenKind k) const {
    TokenSet s = *this;
    s.w[static_cast<size_t>(k) >> 6] &= ~(uint64_t(1) << (static_cast<size_t>(k) & 63));
    return s;
  }
  constexpr bool has(TokenKind k) const {
    return (w[static_cast<size_t>(k) >> 6] >> (static_cast<size_t>(k) & 63)) & 1;
  }
};

}  // namespace vams
