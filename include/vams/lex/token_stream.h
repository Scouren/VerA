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
      Timescale,  // a, b: time unit and precision as powers of ten (1ns/10ps: -9, -11)
      Resetall,
      DefaultNettype,  // a: the TokenKind of the net type; Identifier for `none`
      Celldefine,
      EndCelldefine,
      UnconnectedDrive,  // a: TokenKind::KwPull0 or KwPull1
      NoUnconnectedDrive,
      DefaultTransition,  // the time in seconds, a double: a its low half, b its high half
      FlatTransition,     // the same for the `transition` at `token` in a flattened module (hier/flatten.h)
      DefaultDiscipline,  // a, b: indexes into markTexts of the discipline and the qualifier (-1: none);
                          // a = -1: the bare directive, which clears every default
      KeywordSet,         // a: the set in force (keywordSetNumber, base/language.h)
      DecayTime,          // Annex D.1: a double as DefaultTransition, negative for `infinite`
      TriregStrength,     // Annex D.2; a: 0 to 250
      DelayMode,          // Annex D.3 to D.6; a: 1 path, 2 distributed, 3 unit, 4 zero
    } kind;
    uint32_t token;  // index of the first token it applies to
    int32_t a, b;
  };
  std::vector<Mark> marks;
  std::vector<std::string> markTexts;

  uint32_t size() const { return toks.size(); }
  TokenKind kind(uint32_t i) const { return toks.at<Kind>(i); }
  SourceLoc loc(uint32_t i) const { return SourceLoc{toks.at<Loc>(i)}; }

  // The `default_nettype in force at token `tok` (19.2): the net type's keyword (KwWire when
  // no directive holds), or TokenKind::Identifier for `default_nettype none.
  TokenKind defaultNettype(uint32_t tok) const;
  bool defaultNettypeNone(uint32_t tok) const { return defaultNettype(tok) == TokenKind::Identifier; }
  // The `begin_keywords set in force at token `tok` (keywordSetNumber).
  int keywordSetAt(uint32_t tok) const;
};

std::string_view tokenText(const TokenStream& ts, const SourceManager& sm, uint32_t tok);
// `default_discipline (Verilog-AMS 10.2) in force at token `tok` for a net of net type
// `netType` ("wire", "tri", ...; empty: declared without one): the default qualified by that
// net type, else the unqualified one; "" if none.
std::string defaultDisciplineAt(const TokenStream& ts, uint32_t tok, std::string_view netType);
// `content`: per token, a hash of its kind and text, for fingerprints of a part of the stream.
uint64_t fingerprint(const TokenStream& ts, const SourceManager& sm, std::vector<uint32_t>* content = nullptr);
void dumpTokenStream(const TokenStream& ts, const SourceManager& sm, std::string& out);

}  // namespace vams
