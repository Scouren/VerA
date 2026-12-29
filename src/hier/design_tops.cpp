// Which modules are the top level of a design (LRM 6.2.1), and whether it needs flattening (hier/flatten.h).
#include <cstring>
#include <functional>

#include "vams/driver/compilation.h"
#include "vams/hier/flatten.h"
#include "vams/sim/testbench.h"
#include "source_facts.h"
#include "spice.h"

namespace vams::hier {

using TK = TokenKind;

bool runsDesign(const Compilation& c) {
  return (c.options.run || c.options.emit == EmitKind::Executable || c.options.codegen.testbenchDevice) &&
         c.root.valid();
}

std::unordered_set<uint32_t> designTops(const Compilation& c) {
  const Ast& ast = c.ast;
  auto text = [&](uint32_t tok) {
    return std::string(identName(tokenText(c.tokens, c.sm, tok)));
  };
  std::unordered_set<std::string> used;
  if (ast.mayHave(NodeKind::Instance) || ast.mayHave(NodeKind::Paramset))
    for (uint32_t i = 1; i < ast.size(); ++i) {
      if (ast.kind(NodeId(i)) == NodeKind::Instance)
        used.insert(text(ast.mainToken(NodeId(i))));
      else if (ast.kind(NodeId(i)) == NodeKind::Paramset && !ast.list(NodeId(i)).empty())
        // the module a paramset leads to is a device of a library, no top
        used.insert(text(ast.mainToken(NodeId(ast.list(NodeId(i))[0]))));
    }
  std::unordered_set<uint32_t> tops;
  for (uint32_t child : ast.list(NodeId(0))) {
    NodeId n(child);
    while (ast.kind(n) == NodeKind::Attributed) n = ast.rhsNode(n);
    if (ast.kind(n) != NodeKind::Module) continue;
    // placed by insertion only (7.6)
    if (const uint32_t t = ast.mainToken(n); t > 0 && c.tokens.kind(t - 1) == TK::KwConnectmodule) continue;
    const std::string name = text(ast.mainToken(n));
    if (!c.options.top.empty() ? name == c.options.top : !used.count(name)) tops.insert(n.v);
  }
  return tops;
}

uint32_t testbenchTop(const Compilation& c) {
  const Ast& ast = c.ast;
  const std::unordered_set<uint32_t> tops = designTops(c);
  if (tops.empty()) return 0;
  auto text = [&](uint32_t tok) {
    return std::string(identName(tokenText(c.tokens, c.sm, tok)));
  };
  std::unordered_map<std::string, uint32_t> modules;
  std::vector<uint32_t> order;  // the tops, as written
  for (uint32_t child : ast.list(NodeId(0))) {
    NodeId n(child);
    while (ast.kind(n) == NodeKind::Attributed) n = ast.rhsNode(n);
    if (ast.kind(n) != NodeKind::Module) continue;
    modules[text(ast.mainToken(n))] = n.v;
    if (tops.contains(n.v)) order.push_back(n.v);
  }
  if (order.size() == 1) return order[0];
  // Analog behaviour, its own or of what it instantiates.
  std::unordered_map<uint32_t, bool> analog;
  std::function<bool(uint32_t)> hasAnalog = [&](uint32_t module) {
    auto [it, fresh] = analog.try_emplace(module, false);
    if (!fresh) return it->second;
    bool found = false;
    std::function<void(NodeId)> look = [&](NodeId n) {
      if (found) return;
      if (ast.kind(n) == NodeKind::AnalogBlock)
        found = true;
      else if (ast.kind(n) == NodeKind::Instance) {
        auto m = modules.find(text(ast.mainToken(n)));
        found = m == modules.end() || hasAnalog(m->second);  // a paramset or a SPICE name: analog
      } else
        ast.forEachChild(n, look);
    };
    ast.forEachChild(NodeId(module), look);
    return analog[module] = found;
  };
  const auto tb = parseTestbench(c.sm.text(c.root));
  auto namesFit =
      [&](uint32_t
              module) {  // it has the nets that `bias`, `sweep` and `wave` name (one that is defined but used by a SPICE name only has not, E.2.1)
        if (!tb) return true;
        std::unordered_set<std::string> names;
        std::function<void(NodeId)> look = [&](NodeId n) {
          if (const NodeKind k = ast.kind(n);
              k == NodeKind::Ident || k == NodeKind::Declarator || k == NodeKind::PortConn)
            names.insert(text(ast.mainToken(n)));
          ast.forEachChild(n, look);
        };
        look(NodeId(module));
        auto has = [&](const std::string& n) {
          return n.empty() || n == "gnd" || (n.front() == '<' && n.back() == '>') ||
                 names.contains(n.substr(0, n.find_first_of(".["))) || names.contains(n) ||
                 modules.contains(n.substr(0, n.find('.')));
        };
        for (const auto* list : {&tb->biases, &tb->sweeps, &tb->waves})
          for (const TbBinding& b : *list)
            if (b.unknown.kind != TbUnknown::PortFlow && (!has(b.unknown.a) || !has(b.unknown.b))) return false;
        return true;
      };
  for (const bool fit : {true, false})
    for (size_t i = order.size(); i-- > 0;)
      if (hasAnalog(order[i]) && (!fit || namesFit(order[i]))) return order[i];
  return order.back();
}

bool needsFlattening(const Compilation& c) {
  // one system of all of them (6.2.1)
  if (c.language != Language::Verilog && runsDesign(c) && designTops(c).size() > 1) return true;
  return needsFlattening(c.language, c.ast, c.tokens, c.sm, c.root.valid() ? c.sm.text(c.root) : std::string_view());
}
bool needsFlattening(Language language, const Ast& ast, const TokenStream& tokens, const SourceManager& sm,
                     std::string_view source) {
  if (language == Language::Verilog) return false;
  if (hasSpiceNetlist(source)) return true;
  for (NodeKind k : {NodeKind::Instance, NodeKind::GenerateRegion, NodeKind::GenFor, NodeKind::GenIf, NodeKind::GenCase,
                     NodeKind::GenvarDecl, NodeKind::Defparam, NodeKind::Paramset, NodeKind::ParamPortList})
    if (ast.mayHave(k)) {  // (a tree whose kinds are not known is searched)
      const std::span<const NodeKind> kinds = ast.nodes.column<Ast::Kind>();
      if (std::ranges::contains(kinds, k)) return true;
    }
  // A name of another top-level module (LRM 6.2.1): `$root.supply.vdd`, `supply.vdd`.
  if (ast.mayHave(NodeKind::Member)) {
    std::unordered_set<std::string_view> modules;
    for (uint32_t it : ast.list(NodeId(0))) {
      NodeId n(it);
      while (ast.kind(n) == NodeKind::Attributed) n = ast.rhsNode(n);
      if (ast.kind(n) == NodeKind::Module) modules.insert(tokenText(tokens, sm, ast.mainToken(n)));
    }
    if (modules.size() > 1)
      for (uint32_t i = 1; i < ast.size(); ++i)
        if (ast.kind(NodeId(i)) == NodeKind::Member && ast.lhs(NodeId(i)) &&
            ast.kind(ast.lhsNode(NodeId(i))) == NodeKind::Ident)
          if (std::string_view t = tokenText(tokens, sm, ast.mainToken(ast.lhsNode(NodeId(i))));
              t == "$root" || modules.contains(t))
            return true;
  }
  // f(index) for every row of this kind until one says true
  auto eachOf = [](const auto* column, size_t n, auto kind, auto&& f) {
    static_assert(sizeof(kind) == 1);
    for (const auto *p = column, *end = column + n;
         (p = static_cast<decltype(p)>(std::memchr(p, static_cast<int>(kind), static_cast<size_t>(end - p)))) !=
         nullptr;
         ++p)
      if (f(static_cast<uint32_t>(p - column))) return true;
    return false;
  };
  // `%m` in a named block: the block's name (LRM 9.4.4).
  if (ast.mayHave(NodeKind::Label) && eachOf(tokens.toks.col<TokenStream::Kind>(), tokens.size(), TK::StringLiteral,
                                             [&](uint32_t t) { return showsScope(tokenText(tokens, sm, t)); }))
    return true;
  // Ports declared in the module header.
  if (ast.mayHave(NodeKind::PortDecl) && ast.mayHave(NodeKind::PortList) &&
      eachOf(ast.nodes.col<Ast::Kind>(), ast.size(), NodeKind::PortList, [&](uint32_t i) {
        return std::ranges::any_of(ast.list(NodeId(i)),
                                   [&](uint32_t p) { return ast.kind(NodeId(p)) == NodeKind::PortDecl; });
      }))
    return true;
  // Bits of a vector in the port list (`module m(p[1:0], p[N]);`): the flat module's list has their numbers.
  if (ast.mayHave(NodeKind::PortList) && (ast.mayHave(NodeKind::Index) || ast.mayHave(NodeKind::RangeSelect)) &&
      eachOf(ast.nodes.col<Ast::Kind>(), ast.size(), NodeKind::PortList, [&](uint32_t i) {
        std::function<bool(NodeId)> bits = [&](NodeId n) {
          if (!n.valid() || !n.v) return false;
          const NodeKind k = ast.kind(n);
          if (k == NodeKind::Index || k == NodeKind::RangeSelect) return true;
          if (k == NodeKind::NamedPort) return ast.lhs(n) != 0 && bits(ast.lhsNode(n));
          return k == NodeKind::Concat &&
                 std::ranges::any_of(ast.list(n), [&](uint32_t ch) { return bits(NodeId(ch)); });
        };
        return std::ranges::any_of(ast.list(NodeId(i)), [&](uint32_t p) { return bits(NodeId(p)); });
      }))
    return true;
  // $mfactor: looked for among the system names first, of which there are few.
  bool named = eachOf(tokens.toks.col<TokenStream::Kind>(), tokens.size(), TK::SystemIdentifier,
                      [&](uint32_t t) { return tokenText(tokens, sm, t) == "$mfactor"; });
  if (!named) return false;
  for (uint32_t i = 1; i < ast.size(); ++i)
    if (ast.kind(NodeId(i)) == NodeKind::Call && tokens.kind(ast.mainToken(NodeId(i))) == TK::SystemIdentifier &&
        tokenText(tokens, sm, ast.mainToken(NodeId(i))) == "$mfactor")
      return true;
  return false;
}

}  // namespace vams::hier
