// LRM 5.6.1: "There shall be no contributions to an implicit net; contributions shall be done
// only on analog nets declared with a continuous discipline." Discipline resolution (7.4)
// gives such a net a discipline for the rest of the design, but not for this: the rule is
// checked on the source as written, before anything resolves a discipline. (The flattener
// also sees nets named through paramsets or upward: Flattener::checkBehaviouralNet.)
#include <algorithm>
#include <functional>
#include <map>
#include <set>

#include "mixed_impl.h"
#include "vams/driver/compilation.h"
#include "vams/mixed/mixed.h"

namespace vams::mixed {

namespace {
// Whether every contribution names nets that its module's own items declare with a
// discipline, or branches between such nets: nearly every source, and then there is nothing
// to look into. Reads the module items and the contributions only, and builds no strings.
bool allDeclared(const Compilation& c) {
  const Ast& ast = c.ast;
  std::vector<uint32_t> contributions;
  std::span<const NodeKind> kinds = ast.nodes.column<Ast::Kind>();
  for (uint32_t i = 1; i < kinds.size(); ++i)
    if (kinds[i] == NodeKind::Contribution) contributions.push_back(i);
  if (contributions.empty()) return true;
  auto view = [&](uint32_t tok) { return tokenText(c.tokens, c.sm, tok); };
  std::vector<std::string_view> names;
  size_t next = 0;
  for (uint32_t top : ast.list(NodeId(0))) {
    NodeId module(top);
    while (ast.kind(module) == NodeKind::Attributed) module = ast.rhsNode(module);
    if (ast.kind(module) != NodeKind::Module) continue;
    const uint32_t from = ast.firstToken(module), to = ast.lastToken(module);
    if (next < contributions.size() && ast.mainToken(NodeId(contributions[next])) < from) return false;   // not in source order
    if (next == contributions.size() || ast.mainToken(NodeId(contributions[next])) > to) continue;
    names.clear();
    auto declares = [&](NodeId n) {
      bool discipline = ast.kind(n) == NodeKind::NetDecl && c.tokens.kind(ast.mainToken(n)) != TokenKind::KwGround;
      for (uint32_t ch : ast.list(n)) discipline |= ast.kind(NodeId(ch)) == NodeKind::Modifier && c.tokens.kind(ast.mainToken(NodeId(ch))) == TokenKind::Identifier;
      if (!discipline) return;
      for (uint32_t ch : ast.list(n))
        if (ast.kind(NodeId(ch)) == NodeKind::Ident || ast.kind(NodeId(ch)) == NodeKind::Declarator) names.push_back(view(ast.mainToken(NodeId(ch))));
    };
    auto known = [&](NodeId n) {
      while (n.valid() && ast.kind(n) == NodeKind::Index) n = ast.lhsNode(n);
      return n.valid() && ast.kind(n) == NodeKind::Ident && std::ranges::find(names, view(ast.mainToken(n))) != names.end();
    };
    for (uint32_t item : ast.list(module)) {
      const NodeKind k = ast.kind(NodeId(item));
      if (k == NodeKind::PortList) {
        for (uint32_t port : ast.list(NodeId(item)))
          if (ast.kind(NodeId(port)) == NodeKind::PortDecl) declares(NodeId(port));
      } else if (k == NodeKind::NetDecl || k == NodeKind::PortDecl || k == NodeKind::WireDecl) {
        declares(NodeId(item));
      }
    }
    for (uint32_t item : ast.list(module))
      if (NodeId b(item); ast.kind(b) == NodeKind::BranchDecl && known(ast.lhsNode(b)) && (!ast.rhsNode(b).valid() || known(ast.rhsNode(b)))) names.push_back(view(ast.mainToken(b)));
    for (; next < contributions.size() && ast.mainToken(NodeId(contributions[next])) <= to; ++next) {
      NodeId target = ast.lhsNode(NodeId(contributions[next]));
      if (ast.kind(target) != NodeKind::Call) return false;
      for (uint32_t a : ast.list(target))
        if (!known(NodeId(a))) return false;
    }
  }
  return next == contributions.size();
}
}  // namespace

void checkContributionNets(Compilation& c) {
  const Ast& ast = c.ast;
  if (c.language == Language::Verilog || !ast.mayHave(NodeKind::Contribution) || allDeclared(c)) return;
  using TK = TokenKind;
  auto text = [&](uint32_t tok) { return std::string(identName(tokenText(c.tokens, c.sm, tok))); };
  auto isName = [&](NodeId n) { return ast.kind(n) == NodeKind::Ident || ast.kind(n) == NodeKind::Declarator; };
  // `electrical top.u.x;` gives a net of another module its discipline (3.10).
  std::set<std::string> elsewhere;
  for (uint32_t i = 1; i < ast.size(); ++i)
    if (ast.kind(NodeId(i)) == NodeKind::NetDecl)
      for (uint32_t ch : ast.list(NodeId(i))) {
        NodeId n(ch);
        if (ast.kind(n) == NodeKind::Declarator && !ast.list(n).empty()) n = NodeId(ast.list(n)[0]);
        if (ast.kind(n) == NodeKind::Member) elsewhere.insert(text(ast.mainToken(n)));
      }
  struct Module {
    std::set<std::string> disciplined, connected;
    std::map<std::string, uint32_t> bare;                                // a net or port declared without a discipline -> its token
    std::map<std::string, std::vector<NodeId>> branches;                 // -> the terminals
    std::set<std::string> other;                                         // names of anything else
    std::map<std::string, std::string> instances;                        // -> the module
    std::vector<NodeId> targets;
    std::set<std::string> reported;
  };
  std::map<std::string, Module> modules;
  for (uint32_t top : ast.list(NodeId(0))) {
    NodeId module(top);
    while (ast.kind(module) == NodeKind::Attributed) module = ast.rhsNode(module);
    if (ast.kind(module) != NodeKind::Module) continue;
    Module& m = modules[text(ast.mainToken(module))];
    std::function<void(NodeId)> walk = [&](NodeId n) {
      const NodeKind k = ast.kind(n);
      if (k == NodeKind::NetDecl || k == NodeKind::WireDecl || k == NodeKind::PortDecl) {
        const bool ground = k == NodeKind::NetDecl && c.tokens.kind(ast.mainToken(n)) == TK::KwGround;
        bool discipline = k == NodeKind::NetDecl && !ground;
        for (uint32_t ch : ast.list(n))
          if (ast.kind(NodeId(ch)) == NodeKind::Modifier && c.tokens.kind(ast.mainToken(NodeId(ch))) == TK::Identifier) discipline = true;
        for (uint32_t ch : ast.list(n))
          if (isName(NodeId(ch))) {
            const uint32_t tok = ast.mainToken(NodeId(ch));
            if (discipline) m.disciplined.insert(text(tok));
            else m.bare.emplace(text(tok), tok);
          }
        return;
      }
      if (k == NodeKind::BranchDecl) {
        m.branches[text(ast.mainToken(n))] = {ast.lhsNode(n), ast.rhsNode(n)};
        return;
      }
      if (k == NodeKind::VarDecl || k == NodeKind::ParamGroup) {
        for (uint32_t ch : ast.list(n))
          if (isName(NodeId(ch)) || ast.kind(NodeId(ch)) == NodeKind::ParamDecl) m.other.insert(text(ast.mainToken(NodeId(ch))));
        return;
      }
      if (k == NodeKind::Instance) {
        const std::string of = text(ast.mainToken(n));
        std::function<void(NodeId)> bodies = [&](NodeId x) {
          if (ast.kind(x) == NodeKind::InstanceBody) m.instances[text(ast.mainToken(x))] = of;
          else if (ast.kind(x) == NodeKind::InstanceBodies) ast.forEachChild(x, bodies);
        };
        ast.forEachChild(n, bodies);
      }
      if (k == NodeKind::PortConn || k == NodeKind::InstanceBody) {
        std::function<void(NodeId)> names = [&](NodeId x) {
          if (ast.kind(x) == NodeKind::Ident) m.connected.insert(text(ast.mainToken(x)));
          ast.forEachChild(x, names);
        };
        ast.forEachChild(n, names);
        return;
      }
      if (k == NodeKind::Contribution) m.targets.push_back(ast.lhsNode(n));
      ast.forEachChild(n, walk);
    };
    ast.forEachChild(module, walk);
  }
  for (auto& [moduleName, own] : modules) {
    std::function<void(Module&, NodeId, NodeId, int)> net = [&](Module& m, NodeId n, NodeId at, int depth) {
      while (n.valid() && (ast.kind(n) == NodeKind::Index || ast.kind(n) == NodeKind::RangeSelect)) n = ast.lhsNode(n);
      if (!n.valid()) return;
      if (ast.kind(n) == NodeKind::Member && depth == 0) {   // `u.v.x`: x of the module that u.v is an instance of
        std::vector<std::string> path;
        for (NodeId x = ast.lhsNode(n); x.valid();) {
          if (ast.kind(x) == NodeKind::Index) x = ast.lhsNode(x);
          if (ast.kind(x) != NodeKind::Member && ast.kind(x) != NodeKind::Ident) return;
          path.insert(path.begin(), text(ast.mainToken(x)));
          if (ast.kind(x) == NodeKind::Ident) break;
          x = ast.lhsNode(x);
        }
        Module* in = &m;
        for (const std::string& step : path) {
          auto inst = in->instances.find(step);
          auto to = inst == in->instances.end() ? modules.end() : modules.find(inst->second);
          if (to == modules.end()) return;
          in = &to->second;
        }
        return net(*in, n, at, 2);
      }
      if (ast.kind(n) != NodeKind::Ident && depth != 2) return;
      const std::string name = text(ast.mainToken(n));
      if (auto b = m.branches.find(name); b != m.branches.end() && depth != 1) {
        for (NodeId t : b->second) net(m, t, at, 1);
        return;
      }
      if (m.disciplined.contains(name) || elsewhere.contains(name) || m.other.contains(name)) return;
      auto declared = m.bare.find(name);
      if (declared == m.bare.end() && !m.connected.contains(name)) return;   // no net at all: sema says so
      if (!m.reported.insert(name).second) return;
      auto r = c.diags.report(DiagId::ContributionNet, DiagSpan::token(ast.mainToken(n)));
      r.arg(name).label("a contribution needs a net declared with a continuous discipline (LRM 5.6.1)").help("declare it, e.g. `electrical " + name + ";`");
      if (declared != m.bare.end()) r.secondary(DiagSpan::token(declared->second), "declared without a discipline");
      else r.note("it is an implicit net: discipline resolution (LRM 3.6.5, 7.4) lets it join ports and be probed, but not contributed to");
      if (depth == 1) r.secondary(DiagSpan::token(ast.mainToken(at)), "through this branch");
    };
    for (NodeId t : own.targets)
      if (ast.kind(t) == NodeKind::Call)
        for (uint32_t a : ast.list(t)) net(own, NodeId(a), NodeId(a), 0);
  }
}

}  // namespace vams::mixed
