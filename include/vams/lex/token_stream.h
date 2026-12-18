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
  MultiArray<TokenKind, uint32_t> toks;   // always ends with Eof
  std::vector<FileId> files;              // every file that contributed, root first
  // The compiler directives later stages need (IEEE 1364-2005 clause 19): each one holds
  // from the token with index `token` on, until the next mark of its kind or a Resetall.
  struct Mark {
    enum Kind : uint8_t { Timescale, Resetall, DefaultNettype, Celldefine, EndCelldefine, UnconnectedDrive, NoUnconnectedDrive, DefaultTransition, DefaultDiscipline, KeywordSet } kind;
    uint32_t token;   // index of the first token it applies to
    int32_t a, b;     // Timescale: time unit and precision as powers of ten (1ns/10ps: -9, -11). DefaultNettype / UnconnectedDrive: the TokenKind of the operand. DefaultTransition: the time in seconds, a double as (low, high) 32-bit halves. DefaultDiscipline: indexes into markTexts of the discipline and the qualifier (-1: none; a = -1: the bare directive, which clears every default). KeywordSet (`begin_keywords/`end_keywords): a = 1 if the set in force reserves the Verilog-AMS words, 0 for an IEEE 1364 set
  };
  std::vector<Mark> marks;
  std::vector<std::string> markTexts;   // the names a mark carries (`default_discipline)
  // The `default_nettype in force at token `tok` (19.2): the net type's keyword (KwWire when
  // no directive holds), or TokenKind::Identifier for `default_nettype none.
  TokenKind defaultNettype(uint32_t tok) const {
    TokenKind k = TokenKind::KwWire;
    for (const Mark& m : marks) {
      if (m.token > tok) break;
      if (m.kind == Mark::Resetall) k = TokenKind::KwWire;
      else if (m.kind == Mark::DefaultNettype) k = static_cast<TokenKind>(m.a);
    }
    return k;
  }
  bool defaultNettypeNone(uint32_t tok) const { return defaultNettype(tok) == TokenKind::Identifier; }
  uint32_t size() const { return toks.size(); }
  TokenKind kind(uint32_t i) const { return toks.at<Kind>(i); }
  SourceLoc loc(uint32_t i) const { return SourceLoc{toks.at<Loc>(i)}; }
};

std::string_view tokenText(const TokenStream& ts, const SourceManager& sm, uint32_t tok);
uint64_t fingerprint(const TokenStream& ts, const SourceManager& sm);
void dumpTokenStream(const TokenStream& ts, const SourceManager& sm, std::string& out);

}  // namespace vams
