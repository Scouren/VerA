// The tokens of an expression (token_extent.h).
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
  return e;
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

}  // namespace vams::hier
