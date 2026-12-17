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
  uint32_t size() const { return toks.size(); }
  TokenKind kind(uint32_t i) const { return toks.at<Kind>(i); }
  SourceLoc loc(uint32_t i) const { return SourceLoc{toks.at<Loc>(i)}; }
};

std::string_view tokenText(const TokenStream& ts, const SourceManager& sm, uint32_t tok);
uint64_t fingerprint(const TokenStream& ts, const SourceManager& sm);
void dumpTokenStream(const TokenStream& ts, const SourceManager& sm, std::string& out);

}  // namespace vams
