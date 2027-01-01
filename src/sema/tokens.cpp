// What the tokens of a unit mean, read once for every later stage: names, numbers and strings as ids.
#include <array>
#include <cstring>
#include <limits>

#include "vams/base/static_table.h"
#include "vams/base/thread_pool.h"
#include "vams/lex/lexer.h"
#include "vams/lex/token_tables.h"
#include "vams/sema/builtins.h"
#include "vams/sema/sema.h"
#include "vams/sim/format.h"

namespace vams {

TokenValues::NameInfo TokenValues::nameInfo(std::string_view t) {
  NameInfo r;
  if (uint32_t b = findBuiltin(t); b != kNone32) r.builtin = static_cast<uint8_t>(b);
  if (uint32_t b = findMathAlias(t); b != kNone32) r.mathAlias = static_cast<uint8_t>(b);
  r.newKeyword = t == "expm1" || t == "ln1p";
  r.reserved = t == "wreal" || t == "break" || t == "continue" || t == "return" ||
               (r.builtin != NameInfo::kNoBuiltin && t.find('$') == std::string_view::npos);
  return r;
}

namespace {
// nameInfo of every name of the unit: the names the compiler knows are few, so they are
// looked up among the names of the unit, not the other way round.
void fillNames(const StringInterner& strings, std::vector<TokenValues::NameInfo>& names) {
  names.assign(strings.size(), {});
  auto known = [&](std::string_view t) {
    if (Symbol s = strings.find(t); s.valid()) names[s.v] = TokenValues::nameInfo(t);
  };
  for (std::string_view t : {"wreal", "break", "continue", "return", "$log10"}) known(t);
  char alias[64] = "$";
  static_assert(kNumBuiltins < TokenValues::NameInfo::kNoBuiltin);
  for (const BuiltinInfo& b : kBuiltins) {
    known(b.spelling);
    if ((b.cls != BuiltinClass::Math && b.cls != BuiltinClass::MathN) || b.spelling[0] == '$' ||
        b.spelling.size() + 1 > sizeof(alias))
      continue;
    std::memcpy(alias + 1, b.spelling.data(), b.spelling.size());
    known(std::string_view(alias, b.spelling.size() + 1));
  }
}
}  // namespace

// EXTEND(token): a new token kind whose meaning sema needs as a Symbol or a constant.
//
// The loop is data-oriented: it walks the kind and location columns, decodes a location
// with a subtract (SourceManager::TextSpan), and resolves most tokens through a small
// direct-mapped cache keyed by the token's text as two machine words (ShortKey). Source
// code repeats the same few names and numbers constantly, so the string interner, the
// number parser and the intern pool are only reached on a cache miss.
//
// With several threads the tokens are cut into runs. Each run is resolved on its own to
// numbers of a list it keeps of the different texts it met, in the order it met them;
// then the lists are interned one after the other, and the runs' numbers replaced by the
// results. A text is therefore interned when the first run that has it gets its turn, at
// its first place in that run: in the order of a single pass, so every id is the same for
// any number of threads.
namespace {
enum : uint8_t { kSkipToken = 0, kKeywordToken = 1, kTextToken = 2, kAttributeToken = 3 };
constexpr auto kTokenUse = [] {
  std::array<uint8_t, kNumTokens> t{};
  for (size_t k = 0; k < kNumTokens; ++k) t[k] = isKeyword(static_cast<TokenKind>(k)) ? kKeywordToken : kSkipToken;
  for (TokenKind k : {TokenKind::Identifier, TokenKind::SystemIdentifier, TokenKind::TickIdentifier,
                      TokenKind::IntLiteral, TokenKind::RealLiteral, TokenKind::StringLiteral})
    t[idx(k)] = kTextToken;
  t[idx(TokenKind::AttrOpen)] = kAttributeToken;
  return t;
}();

struct TokenText {
  TokenKind kind;
  std::string_view text;
};

// Calls resolve(kind, text) for the first token of each text, more or less (the cache
// forgets), and stores what it returns for every token with that text.
template <class Resolve>
bool resolveRun(const TokenStream& ts, const SourceManager& sm, uint32_t begin, uint32_t end,
                const uint32_t* keywordSymbol, uint32_t* values, Resolve&& resolve) {
  struct CacheEntry {
    ShortKey key;  // key.len == 0 marks an empty entry
    TokenKind kind = TokenKind::Eof;
    uint32_t value = 0;
  };
  constexpr size_t kCacheBits = 12;
  static thread_local std::vector<CacheEntry> cache;
  cache.assign(size_t(1) << kCacheBits, CacheEntry{});
  const TokenKind* kinds = ts.toks.col<TokenStream::Kind>();
  const uint32_t* locs = ts.toks.col<TokenStream::Loc>();
  SourceManager::TextSpan span;
  bool attributes = false;
  for (uint32_t i = begin; i < end; ++i) {
    TokenKind k = kinds[i];
    const uint8_t use = kTokenUse[idx(k)];
    if (use != kTextToken) {  // punctuation and keywords: nothing to read
      values[i] = keywordSymbol[idx(k)];
      attributes |= use == kAttributeToken;
      continue;
    }
    const char* p;
    uint32_t raw = locs[i];
    if (span.contains(raw)) [[likely]] {
      p = span.data + (raw - span.base);
    } else if (SourceLoc{raw}.isExpansion()) {
      p = sm.ptr(SourceLoc{raw});  // a token that came out of a macro
    } else {
      span = sm.textSpan(SourceLoc{raw});
      p = span.data + (raw - span.base);
    }
    // A name or a plain number is a run of identifier characters (its first may be `$`).
    const bool run =
        k == TokenKind::Identifier ? *p != '\\' : k == TokenKind::IntLiteral || k == TokenKind::SystemIdentifier;
    size_t len = run ? identLength(p) : tokenLength(k, p);
    if (len == 0 || len > 16) {  // the cache key covers 16 bytes
      values[i] = resolve(k, std::string_view(p, len));
      continue;
    }
    ShortKey key = shortKeyAt(p, len);  // the text is padded, so the 8-byte loads are safe
    CacheEntry& e = cache[(shortKeyHash(key, idx(k)) >> (64 - kCacheBits))];
    if (e.key != key || e.kind != k) [[unlikely]]
      e = CacheEntry{key, k, resolve(k, std::string_view(p, len))};
    values[i] = e.value;
  }
  return attributes;
}
}  // namespace

void resolveTokens(const TokenStream& ts, const SourceManager& sm, StringInterner& strings, InternPool& pool,
                   TokenValues& out, ThreadPool* threads) {
  const uint32_t n = ts.size();
  out.value.resize(n);
  out.inf = pool.getReal(std::numeric_limits<double>::infinity());
  out.attributes = false;
  out.escaped = false;
  // Keywords have a fixed spelling: one Symbol per kind, looked up by kind (0: no keyword).
  std::array<uint32_t, kNumTokens> keywordSymbol{};
  for (size_t k = kFirstKeyword; k < kNumTokens; ++k) keywordSymbol[k] = strings.intern(kTokenInfo[k].spelling).v;

  auto meaning = [&](TokenKind k, std::string_view text) -> uint32_t {
    switch (k) {
      case TokenKind::IntLiteral: {  // exact up to 64 bits (digits and `_`); beyond that the double, saturated
        uint64_t v = 0;
        bool exact = !text.empty();
        for (char ch : text) {
          if (ch == '_') continue;
          if (ch < '0' || ch > '9' || v > (UINT64_MAX - 9) / 10) {
            exact = false;
            break;
          }
          v = v * 10 + static_cast<uint64_t>(ch - '0');
        }
        if (exact && v <= static_cast<uint64_t>(INT64_MAX)) return pool.getInt(static_cast<int64_t>(v)).v;
        double d = parseNumber(text);
        return pool.getInt(d >= 9.2e18 ? INT64_MAX : static_cast<int64_t>(d)).v;
      }
      case TokenKind::RealLiteral: return pool.getReal(parseNumber(text)).v;
      case TokenKind::
          StringLiteral:  // the value of a literal is the characters it denotes: escapes are resolved here, once
        return pool
            .getString(strings.intern(unescapeString(
                text.substr(1, text.size() >= 2 && text.back() == '"' ? text.size() - 2 : text.size() - 1))))
            .v;
      default:  // Identifier (an escaped one without its backslash), SystemIdentifier, TickIdentifier
        out.escaped |= text.starts_with('\\');
        return strings.intern(identName(text)).v;
    }
  };

  constexpr uint32_t kRun = 16384;  // tokens
  if (threads == nullptr || threads->size() < 2 || n < 2 * kRun) {
    out.attributes = resolveRun(ts, sm, 0, n, keywordSymbol.data(), out.value.data(), meaning);
  } else {
    struct Run {
      std::vector<TokenText> texts;
      std::vector<uint32_t> values;  // of texts
      bool attributes = false;
    };
    // A text's number in its run's list carries this bit, which no id has, until the ids are known.
    constexpr uint32_t kPending = 0x80000000u;
    std::vector<Run> runs((n + kRun - 1) / kRun);
    threads->parallelFor(
        runs.size(),
        [&](size_t r) {
          Run& run = runs[r];
          uint32_t begin = static_cast<uint32_t>(r) * kRun;
          run.attributes = resolveRun(ts, sm, begin, std::min(n, begin + kRun), keywordSymbol.data(), out.value.data(),
                                      [&](TokenKind k, std::string_view text) {
                                        run.texts.push_back(TokenText{k, text});
                                        return kPending | static_cast<uint32_t>(run.texts.size() - 1);
                                      });
        },
        1);
    for (Run& run : runs) {
      run.values.reserve(run.texts.size());
      for (const TokenText& t : run.texts) run.values.push_back(meaning(t.kind, t.text));
      out.attributes |= run.attributes;
    }
    threads->parallelFor(
        runs.size(),
        [&](size_t r) {
          const Run& run = runs[r];
          if (run.values.empty()) return;
          const uint32_t begin = static_cast<uint32_t>(r) * kRun, end = std::min(n, begin + kRun);
          const uint32_t last = static_cast<uint32_t>(run.values.size()) - 1;
          for (uint32_t i = begin; i < end; ++i) {
            const uint32_t v = out.value[i], id = run.values[std::min(v & ~kPending, last)];
            out.value[i] = v & kPending ? id : v;
          }
        },
        1);
  }
  fillNames(strings, out.names);
}

}  // namespace vams
