#include "vams/ast/ast.h"

#include <algorithm>

namespace vams {

// The first of the present children, 0 if there is none.
static uint32_t firstChild(const Ast& ast, NodeId n) {
  const NodeInfo& ni = info(ast.kind(n));
  const uint32_t lhs = ast.lhs(n), rhs = ast.rhs(n);
  if (ni.lhs == Slot::RB) return lhs < rhs ? ast.extra[lhs] : 0;
  auto first = [&](Slot s, uint32_t v) {
    if (s == Slot::P) return ast.extra[v] != 0 ? ast.extra[v] : ast.extra[v + 1];
    return s == Slot::N ? v : 0;
  };
  const uint32_t left = first(ni.lhs, lhs);
  return left != 0 ? left : first(ni.rhs, rhs);
}

// The children stand in source order, so only the first one can start before its node (verifyAst checks it).
uint32_t Ast::firstToken(NodeId n) const {
  uint32_t best = mainToken(n);
  for (;;) {
    if (kind(n) == NodeKind::SizedLit) return std::min(best, lhs(n));  // `8'hFF`: the size token comes first
    if (kind(n) == NodeKind::Attributed)  // `a + (* attribute *) b`: they are in the middle
      return std::min({best, firstToken(lhsNode(n)), firstToken(rhsNode(n))});
    n = NodeId(firstChild(*this, n));
    if (n.v == 0) return best;
    best = std::min(best, mainToken(n));
  }
}

uint32_t Ast::lastToken(NodeId n) const {
  uint32_t best = mainToken(n);
  forEachChild(n, [&](NodeId c) {
    uint32_t t = lastToken(c);
    if (t > best) best = t;
  });
  return best;
}

namespace {
void dumpNode(const Ast& ast, const TokenStream& ts, const SourceManager& sm, NodeId n, int depth, std::string& out) {
  const NodeInfo& ni = info(ast.kind(n));
  out.append(static_cast<size_t>(depth) * 2, ' ');
  out += '(';
  out += ni.dumpName;
  if (ni.showToken) {
    out += ' ';
    out += tokenText(ts, sm, ast.mainToken(n));
  }
  auto scalar = [&](Slot s, uint32_t v) {
    if (s == Slot::T) {
      out += ' ';
      out += tokenText(ts, sm, v);
    } else if (s == Slot::U) {
      out += " #" + std::to_string(v);
    }
  };
  scalar(ni.lhs, ast.lhs(n));
  scalar(ni.rhs, ast.rhs(n));
  bool any = false;
  ast.forEachChild(n, [&](NodeId c) {
    out += '\n';
    dumpNode(ast, ts, sm, c, depth + 1, out);
    any = true;
  });
  (void)any;
  out += ')';
}
}  // namespace

void dumpAst(const Ast& ast, const TokenStream& ts, const SourceManager& sm, std::string& out) {
  if (ast.size() == 0) return;
  dumpNode(ast, ts, sm, NodeId(0), 0, out);
  out += '\n';
}

std::expected<void, std::string> verifyAst(const Ast& ast, uint32_t tokenCount) {
  if (ast.size() == 0 || ast.kind(NodeId(0)) != NodeKind::Root) return std::unexpected("node 0 is not the root");
  std::vector<uint8_t> seen(ast.size(), 0);
  auto fail = [&](uint32_t n, const char* what) {
    return std::unexpected("node " + std::to_string(n) + " (" + std::string(info(ast.kind(NodeId(n))).name) +
                           "): " + what);
  };
  for (uint32_t i = 0; i < ast.size(); ++i) {
    NodeId n(i);
    const NodeInfo& ni = info(ast.kind(n));
    if (ast.mainToken(n) >= tokenCount) return fail(i, "main token out of range");
    if (ni.lhs == Slot::RB && (ast.lhs(n) > ast.rhs(n) || ast.rhs(n) > ast.extra.size()))
      return fail(i, "child list out of range");
    for (int side = 0; side < 2; ++side) {
      Slot s = side ? ni.rhs : ni.lhs;
      uint32_t v = side ? ast.rhs(n) : ast.lhs(n);
      if (s == Slot::N && v >= ast.size()) return fail(i, "child index out of range");
      if (s == Slot::T && v >= tokenCount) return fail(i, "token slot out of range");
      if (s == Slot::P && size_t(v) + 2 > ast.extra.size()) return fail(i, "pair out of range");
    }
    bool ok = true;
    ast.forEachChild(n, [&](NodeId c) {
      if (c.v >= ast.size() || c.v == 0 || seen[c.v])
        ok = false;
      else
        seen[c.v] = 1;
    });
    if (!ok) return fail(i, "child is out of range, is the root, or has two parents");
  }
  for (uint32_t i = 0; i < ast.size(); ++i) {
    bool ordered = true;
    ast.forEachChild(NodeId(i), [&](NodeId c) { ordered &= ast.firstToken(NodeId(i)) <= ast.firstToken(c); });
    if (!ordered) return fail(i, "a child starts before the first one");
  }
  return {};
}

}  // namespace vams
