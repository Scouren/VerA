// Which tokens an expression, a statement or a module item of the syntax tree is written in: what the rewriters of the token
// stream (hier/flatten.cpp, mixed/split.cpp) copy, replace and drop. The tree has no node for
// parentheses, so the tokens of a subtree alone would cut `(a + b) * c` down to `a + b) * c`.
#pragma once
#include <cstdint>
#include <vector>

#include "vams/ast/ast.h"
#include "vams/lex/token_stream.h"

namespace vams::hier {

struct TokenExtent {  // [first, last]
  uint32_t first = UINT32_MAX, last = 0;
};

class TokenExtents {
 public:
  TokenExtents(const Ast& ast, const TokenStream& tokens) : ast_(ast), ts_(tokens) {}

  // The tokens of a subtree. Remembered per node: every instance of a module asks for the same ones.
  TokenExtent subtree(uint32_t node) const;
  // An expression: its subtree's tokens, widened until every bracket among them has its partner. Parentheses
  // around the whole of it are not part of it. Remembered per node.
  TokenExtent expression(uint32_t node) const;
  // The first token from `last` on by which every bracket opened since `first` is closed.
  uint32_t closedEnd(uint32_t first, uint32_t last) const;
  // From `first` to the last token before the `,`, the `;` or the closing bracket that ends what stands there.
  uint32_t operandEnd(uint32_t first) const;
  // The partner of the opening bracket at `open`.
  uint32_t matching(uint32_t open) const;

  uint32_t matching(uint32_t t, TokenKind open, TokenKind close) const;  // t is at `open`
  uint32_t forward(uint32_t t, TokenKind k) const;                       // the first `k` from t on
  uint32_t backward(uint32_t t, TokenKind k) const;                      // ... and back
  uint32_t statementEnd(uint32_t node) const;                            // the last token of a statement
  // The first and the last token of a module item: declarations end in `;`, blocks in their keyword.
  uint32_t itemStart(uint32_t node) const;
  uint32_t itemEnd(uint32_t node) const;

  static bool opens(TokenKind k) {
    return k == TokenKind::LParen || k == TokenKind::LBracket || k == TokenKind::LBrace || k == TokenKind::AposBrace ||
           k == TokenKind::AttrOpen;
  }
  static bool closes(TokenKind k) {
    return k == TokenKind::RParen || k == TokenKind::RBracket || k == TokenKind::RBrace || k == TokenKind::AttrClose;
  }

 private:
  uint32_t beginEnd(uint32_t t) const {  // from a `begin` to its `end`
    return matching(forward(t, TokenKind::KwBegin), TokenKind::KwBegin, TokenKind::KwEnd);
  }
  uint32_t caseEnd(uint32_t t) const;  // from a `case` to its `endcase`
  const Ast& ast_;
  const TokenStream& ts_;
  mutable std::vector<TokenExtent> subtrees_, expressions_;  // by node; first == UINT32_MAX: not asked for yet
};

}  // namespace vams::hier
