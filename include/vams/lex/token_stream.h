// TokenStream: the preprocessed token sequence of one compilation unit, which is what
// the parser consumes. Still 5 bytes per token: {kind u8, SourceLoc u32}. A location is
// either a position in a file or an expansion location (SourceManager) carrying the
// macro provenance, so no extra per-token data is needed for diagnostics.
#pragma once
#include <string>
#include <vector>

#include "vams/lex/lexer.h"

namespace vams {

struct TokenStream {
  enum : size_t { Kind, Loc };
  MultiArray<TokenKind, uint32_t> toks;  // always ends with Eof
  std::vector<FileId> files;             // every file that contributed, root first
  // The compiler directives later stages need (IEEE 1364-2005 clause 19): each one holds
  // from the token with index `token` on, until the next mark of its kind or a Resetall.
  struct Mark {
    enum Kind : uint8_t {
      Timescale,
      Resetall,
      DefaultNettype,
      Celldefine,
      EndCelldefine,
      UnconnectedDrive,
      NoUnconnectedDrive,
      DefaultTransition,
      DefaultDiscipline,
      KeywordSet,
      DecayTime,
      TriregStrength,
      DelayMode
    } kind;          // IEEE 1364-2005 Annex D
    uint32_t token;  // index of the first token it applies to
    int32_t a,
        b;  // Timescale: time unit and precision as powers of ten (1ns/10ps: -9, -11). DefaultNettype / UnconnectedDrive: the TokenKind of the operand. DefaultTransition: the time in seconds, a double as (low, high) 32-bit halves. DefaultDiscipline: indexes into markTexts of the discipline and the qualifier (-1: none; a = -1: the bare directive, which clears every default). KeywordSet (`begin_keywords/`end_keywords): a = the set in force (keywordSetNumber, base/language.h): 0 an IEEE 1364 set, else one that reserves Verilog-AMS words. DecayTime: a double as DefaultTransition, negative for `infinite`. TriregStrength: 0 to 250. DelayMode: 1 path, 2 distributed, 3 unit, 4 zero
  };
  std::vector<Mark> marks;
  std::vector<std::string> markTexts;  // the names a mark carries (`default_discipline)
  // The `default_nettype in force at token `tok` (19.2): the net type's keyword (KwWire when
  // no directive holds), or TokenKind::Identifier for `default_nettype none.
  TokenKind defaultNettype(uint32_t tok) const {
    TokenKind k = TokenKind::KwWire;
    for (const Mark& m : marks) {
      if (m.token > tok) break;
      if (m.kind == Mark::Resetall)
        k = TokenKind::KwWire;
      else if (m.kind == Mark::DefaultNettype)
        k = static_cast<TokenKind>(m.a);
    }
    return k;
  }
  bool defaultNettypeNone(uint32_t tok) const { return defaultNettype(tok) == TokenKind::Identifier; }
  uint32_t size() const { return toks.size(); }
  TokenKind kind(uint32_t i) const { return toks.at<Kind>(i); }
  SourceLoc loc(uint32_t i) const { return SourceLoc{toks.at<Loc>(i)}; }
};

std::string_view tokenText(const TokenStream& ts, const SourceManager& sm, uint32_t tok);
// `default_discipline (Verilog-AMS 10.2) in force at token `tok` for a net of net type
// `netType` ("wire", "tri", ...; empty: declared without one): the default qualified by that
// net type, else the unqualified one; "" if none. The bare directive and `resetall clear all.
inline std::string defaultDisciplineAt(const TokenStream& ts, uint32_t tok, std::string_view netType) {
  std::string unqualified, qualified;
  std::vector<std::pair<std::string, std::string>> byType;
  for (const TokenStream::Mark& mk : ts.marks) {
    if (mk.token > tok) break;
    if (mk.kind == TokenStream::Mark::Resetall || (mk.kind == TokenStream::Mark::DefaultDiscipline && mk.a < 0)) {
      unqualified.clear();
      byType.clear();
    } else if (mk.kind == TokenStream::Mark::DefaultDiscipline && static_cast<size_t>(mk.a) < ts.markTexts.size()) {
      if (mk.b < 0)
        unqualified = ts.markTexts[static_cast<size_t>(mk.a)];
      else if (static_cast<size_t>(mk.b) < ts.markTexts.size())
        byType.emplace_back(ts.markTexts[static_cast<size_t>(mk.b)], ts.markTexts[static_cast<size_t>(mk.a)]);
    }
  }
  for (const auto& [type, disc] : byType)
    if (type == (netType.empty() ? std::string_view("wire") : netType)) qualified = disc;
  if (netType.empty()) return unqualified.empty() ? qualified : unqualified;
  return qualified.empty() ? unqualified : qualified;
}
// `content`: per token, a hash of its kind and text, for fingerprints of a part of the stream.
uint64_t fingerprint(const TokenStream& ts, const SourceManager& sm, std::vector<uint32_t>* content = nullptr);
void dumpTokenStream(const TokenStream& ts, const SourceManager& sm, std::string& out);

}  // namespace vams
