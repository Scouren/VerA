// From a spelling to its token: keywords, punctuation, compiler directives (defs/tokens.def). The compiler searches for
// the hash of the keywords, which takes it more than a second: for the few files that look spellings up, not for
// lex/token.h, which nearly every file includes.
#pragma once
#include <array>
#include <string_view>

#include "vams/base/static_table.h"
#include "vams/lex/token.h"

namespace vams {

// ---- keywords: a perfect hash computed at compile time -----------------------------------
namespace detail {
consteval size_t countClass(TokenClass c) {
  size_t n = 0;
  for (size_t i = 0; i < kNumTokens; ++i) n += kTokenInfo[i].cls == c;
  return n;
}
consteval size_t firstOfClass(TokenClass c) {
  for (size_t i = 0; i < kNumTokens; ++i)
    if (kTokenInfo[i].cls == c) return i;
  return kNumTokens;
}
}  // namespace detail
constexpr size_t kNumKeywords = detail::countClass(TokenClass::Keyword);
constexpr size_t kFirstKeyword = detail::firstOfClass(TokenClass::Keyword);
constexpr size_t kNumPunct = detail::countClass(TokenClass::Punct);
static_assert(kFirstKeyword + kNumKeywords == kNumTokens, "tokens.def: keywords must be the last, contiguous block");

namespace detail {
consteval std::array<std::string_view, kNumKeywords> keywordSpellings() {
  std::array<std::string_view, kNumKeywords> a{};
  for (size_t i = 0; i < kNumKeywords; ++i) a[i] = kTokenInfo[kFirstKeyword + i].spelling;
  return a;
}
consteval size_t keywordLen(bool wantMax) {
  size_t lo = 999, hi = 0;
  for (size_t i = 0; i < kNumKeywords; ++i) {
    size_t n = kTokenInfo[kFirstKeyword + i].spelling.size();
    lo = n < lo ? n : lo;
    hi = n > hi ? n : hi;
  }
  return wantMax ? hi : lo;
}
}  // namespace detail
// One-level perfect hash: the table has to be sparse for a seed to exist (149 keywords: about
// 1 seed in 15 works at 4096 slots, none in practice at 512).
constexpr size_t kKeywordTableSize = 4096;
inline constexpr auto kKeywordHash = makePerfectHash<kNumKeywords, kKeywordTableSize>(detail::keywordSpellings());
constexpr size_t kMinKeywordLen = detail::keywordLen(false);
constexpr size_t kMaxKeywordLen = detail::keywordLen(true);

// Keyword lookup over the full keyword set, independent of the language mode. Which
// keywords are actually reserved is decided later, in the preprocessor (it knows the
// language and honours `begin_keywords), so raw tokens can be cached across modes.
constexpr TokenKind keywordOrIdentifier(std::string_view s) {
  if (s.size() < kMinKeywordLen || s.size() > kMaxKeywordLen) return TokenKind::Identifier;
  uint32_t slot = kKeywordHash.find(s);
  if (slot == 0) return TokenKind::Identifier;
  size_t k = kFirstKeyword + slot - 1;
  return kTokenInfo[k].spelling == s ? static_cast<TokenKind>(k) : TokenKind::Identifier;
}
// The lexer's version: the candidate is still in the source buffer, so its key is two
// unaligned loads (the buffer is padded) and the comparison is three integer compares.
namespace detail {
consteval std::array<ShortKey, kNumKeywords> keywordKeys() {
  std::array<ShortKey, kNumKeywords> a{};
  for (size_t i = 0; i < kNumKeywords; ++i) a[i] = shortKey(kTokenInfo[kFirstKeyword + i].spelling);
  return a;
}
}  // namespace detail
inline constexpr auto kKeywordKeys = detail::keywordKeys();
inline TokenKind keywordAt(const char* p, size_t len) {
  if (len < kMinKeywordLen || len > kMaxKeywordLen) return TokenKind::Identifier;
  ShortKey key = shortKeyAt(p, len);
  uint32_t slot = kKeywordHash.find(key);
  if (slot == 0 || kKeywordKeys[slot - 1] != key) return TokenKind::Identifier;
  size_t k = kFirstKeyword + slot - 1;
  if (len > 16 && std::memcmp(kTokenInfo[k].spelling.data(), p, len) != 0)
    return TokenKind::Identifier;  // the key covers 16 bytes
  return static_cast<TokenKind>(k);
}

static_assert(keywordOrIdentifier("module") == TokenKind::KwModule &&
                  keywordOrIdentifier("modul") == TokenKind::Identifier,
              "keyword hash self-test");

// ---- punctuation: maximal munch, table-driven ---------------------------------------------
struct PunctTable {
  std::array<TokenKind, kNumPunct> kinds{};  // grouped by first character, longest spelling first
  std::array<uint32_t, kNumPunct> value{};   // the spelling as a little-endian word ...
  std::array<uint32_t, kNumPunct> mask{};    // ... and the bytes of it that count
  std::array<uint8_t, kNumPunct> length{};
  std::array<uint8_t, 256> first{};
  std::array<uint8_t, 256> count{};
};
consteval PunctTable makePunctTable() {
  PunctTable t{};
  size_t n = 0;
  for (size_t c = 1; c < 256; ++c) {
    t.first[c] = static_cast<uint8_t>(n);
    for (size_t len = 4; len >= 1; --len)  // longest first
      for (size_t k = 0; k < kNumTokens; ++k) {
        const TokenInfo& ti = kTokenInfo[k];
        if (ti.cls == TokenClass::Punct && ti.spelling.size() == len && static_cast<uint8_t>(ti.spelling[0]) == c) {
          for (size_t b = 0; b < len; ++b) {
            t.value[n] |= static_cast<uint32_t>(static_cast<uint8_t>(ti.spelling[b])) << (8 * b);
            t.mask[n] |= 0xFFu << (8 * b);
          }
          t.length[n] = static_cast<uint8_t>(len);
          t.kinds[n++] = static_cast<TokenKind>(k);
        }
      }
    t.count[c] = static_cast<uint8_t>(n - t.first[c]);
  }
  return t;
}
inline constexpr PunctTable kPunctTable = makePunctTable();

// ---- compiler directives -----------------------------------------------------------------------
namespace detail {
consteval std::array<StrEntry, kNumDirectives> directiveEntries() {
  std::array<StrEntry, kNumDirectives> a{};
  for (size_t i = 0; i < kNumDirectives; ++i) a[i] = StrEntry{kDirectives[i], static_cast<uint32_t>(i)};
  return a;
}
}  // namespace detail
inline constexpr StaticStringMap<kNumDirectives> kDirectiveMap{detail::directiveEntries()};

}  // namespace vams
