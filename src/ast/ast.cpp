#include "vams/ast/ast.h"

namespace vams {

uint32_t Ast::firstToken(NodeId n) const {
  if (kind(n) == NodeKind::SizedLit) return lhs(n);  // `8'hFF`: the size token comes first
  uint32_t best = mainToken(n);
  forEachChild(n, [&](NodeId c) {
    uint32_t t = firstToken(c);
    if (t < best) best = t;
  });
  return best;
}

uint32_t Ast::lastToken(NodeId n) const {
  uint32_t best = mainToken(n);
  forEachChild(n, [&](NodeId c) {
    uint32_t t = lastToken(c);
    if (t > best) best = t;
  });
  return best;
}

void Ast::serialize(std::string& out) const {
  nodes.serialize(out);
  uint32_t n = static_cast<uint32_t>(extra.size());
  out.append(reinterpret_cast<const char*>(&n), 4);
  out.append(reinterpret_cast<const char*>(extra.data()), size_t(n) * 4);
}

bool Ast::deserialize(std::string_view in) {
  size_t used = nodes.deserialize(in);
  if (used == 0 || in.size() < used + 4) return false;
  uint32_t n = 0;
  std::memcpy(&n, in.data() + used, 4);
  if (in.size() < used + 4 + size_t(n) * 4) return false;
  extra.resize(n);
  if (n) std::memcpy(extra.data(), in.data() + used + 4, size_t(n) * 4);
  noteKinds();
  return true;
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
  return {};
}

}  // namespace vams
