// The tokens of expressions, statements and module items (token_extent.h).
#include "token_extent.h"

#include <algorithm>

namespace vams::hier {

TokenExtent TokenExtents::subtree(uint32_t node) const {
  if (subtrees_.empty()) subtrees_.resize(ast_.size());
  if (subtrees_[node].first != UINT32_MAX) return subtrees_[node];
  const NodeId n(node);
  TokenExtent e{ast_.mainToken(n), ast_.mainToken(n)};
  ast_.forEachChild(n, [&](NodeId child) {
    const TokenExtent x = subtree(child.v);
    e.first = std::min(e.first, x.first);
    e.last = std::max(e.last, x.last);
  });
  if (ast_.kind(n) == NodeKind::SizedLit) e.first = ast_.lhs(n);  // `8'hFF`: the size token comes first
  return subtrees_[node] = e;
}

TokenExtent TokenExtents::expression(uint32_t node) const {
  if (expressions_.empty()) expressions_.resize(ast_.size());
  if (expressions_[node].first != UINT32_MAX) return expressions_[node];
  TokenExtent e = subtree(node);
  int depth = 0, lowest = 0;
  for (uint32_t t = e.first; t <= e.last; ++t) {
    if (opens(ts_.kind(t)))
      ++depth;
    else if (closes(ts_.kind(t)))
      lowest = std::min(lowest, --depth);
  }
  for (int missing = -lowest; missing > 0 && e.first > 0;) {
    --e.first;
    if (opens(ts_.kind(e.first)))
      --missing;
    else if (closes(ts_.kind(e.first)))
      ++missing;
  }
  e.last = closedEnd(e.first, e.last);
  return expressions_[node] = e;
}

uint32_t TokenExtents::closedEnd(uint32_t first, uint32_t last) const {
  int depth = 0;
  for (uint32_t t = first; t < ts_.size(); ++t) {
    if (opens(ts_.kind(t)))
      ++depth;
    else if (closes(ts_.kind(t)))
      --depth;
    if (t >= last && depth <= 0) return t;
  }
  return last;
}

uint32_t TokenExtents::operandEnd(uint32_t first) const {
  int depth = 0;
  for (uint32_t t = first; t + 1 < ts_.size(); ++t) {
    const TokenKind k = ts_.kind(t);
    if (opens(k))
      ++depth;
    else if (closes(k) && depth-- == 0)
      return t - 1;
    else if (depth == 0 && (k == TokenKind::Comma || k == TokenKind::Semi))
      return t - 1;
  }
  return ts_.size() - 1;
}

uint32_t TokenExtents::matching(uint32_t open) const {
  int depth = 0;
  for (uint32_t t = open; t + 1 < ts_.size(); ++t) {
    if (opens(ts_.kind(t)))
      ++depth;
    else if (closes(ts_.kind(t)) && --depth == 0)
      return t;
  }
  return ts_.size() - 1;
}

uint32_t TokenExtents::matching(uint32_t t, TokenKind open, TokenKind close) const {  // t is at `open`
  int depth = 0;
  for (; t + 1 < ts_.size(); ++t) {
    if (ts_.kind(t) == open)
      ++depth;
    else if (ts_.kind(t) == close && --depth == 0)
      return t;
  }
  return t;
}

uint32_t TokenExtents::forward(uint32_t t, TokenKind k) const {
  while (t + 1 < ts_.size() && ts_.kind(t) != k) ++t;
  return t;
}

uint32_t TokenExtents::backward(uint32_t t, TokenKind k) const {
  while (t > 0 && ts_.kind(t) != k) --t;
  return t;
}

uint32_t TokenExtents::caseEnd(uint32_t t) const {
  int depth = 0;
  for (; t + 1 < ts_.size(); ++t) {
    TokenKind k = ts_.kind(t);
    if (k == TokenKind::KwCase || k == TokenKind::KwCasex || k == TokenKind::KwCasez)
      ++depth;
    else if (k == TokenKind::KwEndcase && --depth == 0)
      return t;
  }
  return t;
}

uint32_t TokenExtents::statementEnd(uint32_t node) const {
  if (node == 0) return 0;
  NodeId n(node);
  switch (ast_.kind(n)) {
    case NodeKind::Block:
    case NodeKind::ParBlock: {
      uint32_t m = ast_.mainToken(n);
      if (ts_.kind(m) == TokenKind::Semi) return m;
      if (ast_.kind(n) == NodeKind::ParBlock) return forward(m, TokenKind::KwJoin);
      return beginEnd(m);
    }
    case NodeKind::If: return statementEnd(ast_.rhs(n));
    case NodeKind::IfElse: return statementEnd(ast_.pairSecond(ast_.rhs(n)).v);
    case NodeKind::Case: return caseEnd(ast_.mainToken(n));
    case NodeKind::For: return statementEnd(ast_.list(n).back());
    case NodeKind::While:
    case NodeKind::Repeat:
    case NodeKind::DelayStmt:
    case NodeKind::Wait:
    case NodeKind::EventStmt:
    case NodeKind::Attributed:
      if (ast_.rhs(n) == 0) return forward(subtree(n.v).last, TokenKind::Semi);
      return statementEnd(ast_.rhs(n));
    case NodeKind::Forever: return statementEnd(ast_.lhs(n));
    default: return forward(subtree(n.v).last, TokenKind::Semi);
  }
}

uint32_t TokenExtents::itemEnd(uint32_t node) const {
  NodeId n(node);
  switch (ast_.kind(n)) {
    case NodeKind::Attributed: return itemEnd(ast_.rhs(n));
    case NodeKind::FunctionDecl: return forward(ast_.mainToken(n), TokenKind::KwEndfunction);
    case NodeKind::TaskDecl: return forward(ast_.mainToken(n), TokenKind::KwEndtask);
    case NodeKind::AnalogBlock:
    case NodeKind::InitialBlock: return statementEnd(ast_.lhs(n));
    case NodeKind::AlwaysBlock: return statementEnd(ast_.rhs(n));
    case NodeKind::GenerateRegion: return forward(subtree(n.v).last, TokenKind::KwEndgenerate);
    case NodeKind::GenBlock: {
      uint32_t m = ast_.mainToken(n);
      if (ts_.kind(m) == TokenKind::Semi) return m;
      return beginEnd(m);
    }
    case NodeKind::GenFor: return itemEnd(ast_.list(n).back());
    case NodeKind::GenIf: {
      uint32_t e = ast_.pairSecond(ast_.rhs(n)).v;
      return itemEnd(e ? e : ast_.pairFirst(ast_.rhs(n)).v);
    }
    case NodeKind::GenCase: return caseEnd(ast_.mainToken(n));
    default: return forward(subtree(n.v).last, TokenKind::Semi);
  }
}

uint32_t TokenExtents::itemStart(uint32_t node) const {
  NodeId n(node);
  uint32_t first = subtree(n.v).first;
  switch (ast_.kind(n)) {
    case NodeKind::BranchDecl:
    case NodeKind::BranchArray: return backward(first, TokenKind::KwBranch);
    case NodeKind::FunctionDecl: {
      if (ts_.kind(first) == TokenKind::KwAnalog || ts_.kind(first) == TokenKind::KwFunction) return first;
      uint32_t f = backward(first, TokenKind::KwFunction);
      return f > 0 && ts_.kind(f - 1) == TokenKind::KwAnalog ? f - 1 : f;
    }
    case NodeKind::AnalogBlock: return backward(first, TokenKind::KwAnalog);
    case NodeKind::AliasParam: return backward(first, TokenKind::KwAliasparam);
    case NodeKind::InitialBlock: return backward(first, TokenKind::KwInitial);
    case NodeKind::AlwaysBlock: return backward(first, TokenKind::KwAlways);
    case NodeKind::ContinuousAssign:
    case NodeKind::AssignGroup: return backward(first, TokenKind::KwAssign);
    default: return std::min(first, ast_.mainToken(n));
  }
}

}  // namespace vams::hier
