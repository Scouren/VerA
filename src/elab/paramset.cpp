// Paramsets (Verilog-AMS LRM 6.4): selection and elaboration, as instances of the
// language-neutral elaborator's design (see elab/paramset_elab.h).
#include <span>
#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <optional>
#include <unordered_set>

#include "vams/ast/ast_views.h"
#include "vams/elab/paramset_elab.h"

namespace vams::elab {

using TK = TokenKind;

void ParamsetElab::collectParamsets(bool rules) {
  // Access functions: what a paramset statement must not call (LRM 6.4.1).
  std::unordered_set<uint32_t> access;
  for (uint32_t child : ast.list(NodeId(0))) {
    uint32_t n = unwrap(child);
    if (kind(n) != NodeKind::NatureDecl) continue;
    for (uint32_t a : ast.list(NodeId(n)))
      if (kind(a) == NodeKind::NatureAttr && tokKind(ast.mainToken(NodeId(a))) == TK::KwAccess && ast.lhs(NodeId(a)) &&
          kind(ast.lhs(NodeId(a))) == NodeKind::Ident)
        access.insert(tokSym(ast.mainToken(ast.lhsNode(NodeId(a)))).v);
  }
  std::function<void(uint32_t)> statementRules = [&](uint32_t node) {
    if (node == 0) return;
    NodeId n(node);
    switch (kind(node)) {
      case NodeKind::EventStmt:
      case NodeKind::EventControl:
        err(DiagId::HierRule, node).arg("a paramset statement cannot have an event control (LRM 6.4.1)");
        return;
      case NodeKind::Block:
      case NodeKind::ParBlock:
        if (!ast.list(n).empty() && kind(ast.list(n)[0]) == NodeKind::Label)
          err(DiagId::HierRule, ast.list(n)[0]).arg("a paramset statement cannot be a named block (LRM 6.4.1)");
        break;
      case NodeKind::Contribution:
        err(DiagId::HierRule, node).arg("a paramset statement cannot be a contribution (LRM 6.4.1)");
        return;
      case NodeKind::Call:
        if (tokKind(ast.mainToken(n)) == TK::Identifier && access.count(tokSym(ast.mainToken(n)).v)) {
          err(DiagId::HierRule, node)
              .arg("a paramset statement cannot use the access function `" + std::string(tokText(ast.mainToken(n))) +
                   "` (LRM 6.4.1)");
          return;
        }
        break;
      default: break;
    }
    ast.forEachChild(n, [&](NodeId ch) { statementRules(ch.v); });
  };
  for (uint32_t child : ast.list(NodeId(0))) {
    uint32_t n = unwrap(child);
    if (kind(n) != NodeKind::Paramset) continue;
    paramsets[tokSym(ast.mainToken(NodeId(n))).v].push_back(n);
    if (!rules) continue;
    std::span<const uint32_t> items = ast.list(NodeId(n));
    bool anyDecl = false;
    for (size_t i = 2; i < items.size(); ++i) {
      uint32_t it = unwrap(items[i]);
      NodeKind k = kind(it);
      if (k == NodeKind::ParamGroup || k == NodeKind::VarDecl ||
          k == NodeKind::AliasParam) {  // A.1.9 paramset_item_declaration
        anyDecl = true;
        continue;
      }
      statementRules(it);
    }
    // A range written with literal bounds: the first bound is not the larger (LRM 3.4.2).
    auto literal = [&](uint32_t b, double& v) {
      b = unwrap(b);
      bool neg = false;
      if (kind(b) == NodeKind::Unary && tokKind(ast.mainToken(NodeId(b))) == TK::Minus)
        neg = true, b = ast.lhs(NodeId(b));
      if (kind(b) != NodeKind::IntLit && kind(b) != NodeKind::RealLit) return false;
      v = parseNumber(tokText(ast.mainToken(NodeId(b))));
      if (neg) v = -v;
      return true;
    };
    for (size_t i = 2; i < items.size(); ++i) {
      uint32_t g = unwrap(items[i]);
      if (kind(g) != NodeKind::ParamGroup) continue;
      for (uint32_t pd : ast.list(NodeId(g))) {
        if (kind(pd) != NodeKind::ParamDecl || ast.rhs(NodeId(pd)) == 0) continue;
        uint32_t range = ast.rhs(NodeId(pd));
        double lo = 0, hi = 0;
        if (literal(ast.pairFirst(ast.lhs(NodeId(range))).v, lo) &&
            literal(ast.pairSecond(ast.lhs(NodeId(range))).v, hi) && lo > hi)
          err(DiagId::HierRule, range)
              .arg("the range of `" + std::string(tokText(ast.mainToken(NodeId(pd)))) +
                   "` has its first bound larger than its second (LRM 3.4.2)");
      }
    }
    if (!anyDecl)
      err(DiagId::HierRule, n).arg("a paramset declares at least one parameter or variable (LRM 6.4, A.1.9)");
    for (uint32_t a : ast.list(NodeId(items[1]))) statementRules(ast.lhs(NodeId(unwrap(a))));
  }
}

bool ParamsetElab::boundValue(uint32_t scope, uint32_t node, double& out) {
  node = unwrap(node);
  if (kind(node) == NodeKind::InfLit) {
    out = std::numeric_limits<double>::infinity();
    return true;
  }
  if (kind(node) == NodeKind::Unary && kind(ast.lhs(NodeId(node))) == NodeKind::InfLit) {
    out = tokKind(ast.mainToken(NodeId(node))) == TK::Minus ? -std::numeric_limits<double>::infinity()
                                                            : std::numeric_limits<double>::infinity();
    return true;
  }
  Value v;
  if (!constValue(scope, node, v, true)) return false;
  out = v.isReal ? v.r : lv::toReal(v.v, true);
  return true;
}

bool ParamsetElab::inRange(uint32_t scope, const Param& p) {
  // The value-range clauses (LRM 3.4.2): inside one `from` (interval or string set), if
  // any, and inside no `exclude`.
  uint32_t spec = ast.rhs(NodeId(p.node));
  if (spec == 0) return true;
  if (p.fromSimulator) {  // which paramset applies is decided before the run (LRM 6.4.2)
    err(DiagId::ConstNotConstant, p.node)
        .arg("the parameter `" + std::string(symText(p.name)) +
             "`, whose range selects among paramsets and whose value comes from `$simparam`,");
    return false;
  }
  std::vector<uint32_t> clauses;
  if (kind(spec) == NodeKind::ParamSpec)
    clauses.assign(ast.list(NodeId(spec)).begin(), ast.list(NodeId(spec)).end());
  else
    clauses.push_back(spec);
  auto strip = [](std::string t) {
    t.erase(0, t.find_first_not_of('\0') == std::string::npos ? t.size() : t.find_first_not_of('\0'));
    return t;
  };
  double v = p.isReal ? p.real : lv::toReal(p.value, p.isSigned);
  bool anyFrom = false, inFrom = false, excluded = false;
  for (uint32_t cl : clauses) {
    bool exclude = tokKind(ast.mainToken(NodeId(cl))) == TK::KwExclude;
    if (kind(cl) == NodeKind::ParamRange) {
      double lo = 0, hi = 0;
      if (!boundValue(scope, ast.pairFirst(ast.lhs(NodeId(cl))).v, lo) ||
          !boundValue(scope, ast.pairSecond(ast.lhs(NodeId(cl))).v, hi))
        continue;
      uint32_t flags = ast.rhs(NodeId(cl));
      bool in = ((flags & 1) ? v >= lo : v > lo) && ((flags & 2) ? v <= hi : v < hi);
      if (exclude)
        excluded = excluded || in;
      else
        anyFrom = true, inFrom = inFrom || in;
      continue;
    }
    if (kind(cl) != NodeKind::ParamValueSet) continue;
    uint32_t what = unwrap(ast.lhs(NodeId(cl)));
    std::vector<uint32_t> values;
    if (kind(what) == NodeKind::AssignPattern)
      values.assign(ast.list(NodeId(what)).begin(), ast.list(NodeId(what)).end());
    else
      values.push_back(what);
    bool in = false;
    for (uint32_t e : values) {
      Value ev;
      if (!constValue(scope, unwrap(e), ev, true)) continue;
      if (p.isString)
        in = in || (!ev.isReal && strip(lv::toChars(ev.v)) == strip(lv::toChars(p.value)));
      else
        in = in || (ev.isReal ? ev.r : lv::toReal(ev.v, true)) == v;
    }
    if (exclude)
      excluded = excluded || in;
    else
      anyFrom = true, inFrom = inFrom || in;
  }
  return (!anyFrom || inFrom) && !excluded;
}

uint32_t ParamsetElab::moduleOf(Symbol name, int depth) {
  if (auto it = moduleDefs.find(name.v); it != moduleDefs.end()) return it->second;
  if (depth > 32) return 0;
  if (auto it = paramsets.find(name.v); it != paramsets.end())
    for (uint32_t p : it->second)
      if (uint32_t m = moduleOf(tokSym(ast.mainToken(NodeId(ast.list(NodeId(p))[0]))), depth + 1)) return m;
  return 0;
}

namespace {
// The names of a module's ports, as its header lists them.
std::vector<Symbol> portNames(const ParamsetElab& el, uint32_t moduleNode) {
  std::vector<Symbol> out;
  ModuleView mv{el.ast, NodeId(moduleNode)};
  if (!mv.portList().valid()) return out;
  for (uint32_t p : el.ast.list(mv.portList())) {
    NodeId n(p);
    switch (el.ast.kind(n)) {
      case NodeKind::Ident:
      case NodeKind::NamedPort: out.push_back(el.tokSym(el.ast.mainToken(n))); break;
      case NodeKind::PortDecl:
        for (uint32_t c : el.ast.list(n))
          if (el.ast.kind(NodeId(c)) == NodeKind::Ident || el.ast.kind(NodeId(c)) == NodeKind::Declarator)
            out.push_back(el.tokSym(el.ast.mainToken(NodeId(c))));
        break;
      default: break;
    }
  }
  return out;
}
}  // namespace

uint32_t ParamsetElab::instantiateParamset(Symbol name, const std::vector<uint32_t>& candidates, uint32_t ovNode,
                                           uint32_t ovScope, uint32_t parent, Symbol instName, uint32_t body,
                                           uint32_t instanceNode, std::vector<uint32_t>& chain, int depth) {
  uint32_t where = depth == 0 ? instanceNode : ovNode;
  if (depth > 32) {
    err(DiagId::HierRule, where).arg("the paramsets named `" + std::string(symText(name)) + "` form a cycle");
    return kNone32;
  }
  // The overrides: by name only (LRM 6.4.2 selects by the names of the overridden parameters).
  std::vector<std::pair<Symbol, uint32_t>> named, allNamed;  // allNamed: with the system parameters
  std::vector<uint32_t> ordered;
  if (ovNode && kind(ovNode) == NodeKind::ParamAssigns)
    for (uint32_t o : ast.list(NodeId(ovNode))) {
      uint32_t on = unwrap(o);
      if (kind(on) != NodeKind::ParamAssign) {
        ordered.push_back(on);
        continue;
      }
      allNamed.emplace_back(tokSym(ast.mainToken(NodeId(on))), on);
      if (tokKind(ast.mainToken(NodeId(on))) == TK::SystemIdentifier)
        continue;  // $mfactor, ...: the instance's own (systemAssigns)
      named.emplace_back(tokSym(ast.mainToken(NodeId(on))), on);
    }
  if (!named.empty() && !ordered.empty()) {
    err(DiagId::DigParamRule, ovNode)
        .arg(symText(instName))
        .arg("ordered and named parameter overrides cannot be mixed (IEEE 1364-2005 12.2.2)");
    return kNone32;
  }
  std::string instPath = scopes[parent].path.empty() ? std::string(symText(instName))
                                                     : scopes[parent].path + "." + std::string(symText(instName));
  // Ports connected by name must exist on the module the paramset leads to.
  std::vector<Symbol> connected;
  for (uint32_t c : ast.list(NodeId(body)))
    if (kind(c) == NodeKind::PortConn) connected.push_back(tokSym(ast.mainToken(NodeId(c))));

  std::vector<Candidate> ok;
  bool anyTarget = false;
  for (uint32_t ps : candidates) {
    std::span<const uint32_t> items = ast.list(NodeId(ps));
    Symbol target = tokSym(ast.mainToken(NodeId(items[0])));
    uint32_t module = moduleOf(target, 0);
    if (!module) continue;
    anyTarget = true;
    // Rule 1: every overridden parameter is a parameter (not a localparam) of the paramset.
    std::unordered_set<uint32_t> own;
    uint32_t count = 0;
    for (uint32_t it : items) {
      uint32_t g = unwrap(it);
      if (kind(g) != NodeKind::ParamGroup || tokKind(ast.mainToken(NodeId(g))) != TK::KwParameter) continue;
      for (uint32_t pd : ast.list(NodeId(g)))
        if (kind(pd) == NodeKind::ParamDecl) {
          own.insert(tokSym(ast.mainToken(NodeId(pd))).v);
          ++count;
        }
    }
    // The paramset's own aliases (LRM 3.4.7): an override through one sets its parameter;
    // an alias of a system parameter (`aliasparam m = $mfactor;`) names the instance's own.
    std::vector<std::pair<Symbol, uint32_t>> cnamed = named;
    for (uint32_t it : items) {  // an alias of a system parameter: the instance's own (systemAssigns)
      uint32_t u = unwrap(it);
      if (kind(u) != NodeKind::AliasParam || kind(ast.lhs(NodeId(u))) != NodeKind::Call) continue;
      Symbol alias = tokSym(ast.mainToken(NodeId(u)));
      std::erase_if(cnamed, [&](const auto& nn) { return nn.first == alias; });
    }
    for (uint32_t it : items) {
      uint32_t u = unwrap(it);
      if (kind(u) != NodeKind::AliasParam || kind(ast.lhs(NodeId(u))) != NodeKind::Ident) continue;
      Symbol alias = tokSym(ast.mainToken(NodeId(u))), tgt = tokSym(ast.mainToken(NodeId(ast.lhs(NodeId(u)))));
      bool direct = std::ranges::any_of(cnamed, [&](const auto& nn) { return nn.first == tgt; });
      for (auto& nn : cnamed)
        if (nn.first == alias && ast.lhs(NodeId(nn.second)) != 0) {  // `.a()` overrides nothing
          if (direct)
            err(DiagId::DigParamRule, nn.second)
                .arg(symText(alias))
                .arg("parameter `" + std::string(symText(tgt)) +
                     "` is overridden both directly and through its alias (Verilog-AMS 3.4.7)");
          nn.first = tgt;
        }
    }
    bool fits = ordered.size() <= count;
    std::unordered_set<uint32_t>
        aliases;  // `.a()` through an alias names the paramset's parameter, and overrides nothing
    for (uint32_t it : items)
      if (uint32_t u = unwrap(it); kind(u) == NodeKind::AliasParam) aliases.insert(tokSym(ast.mainToken(NodeId(u))).v);
    for (const auto& [n, node] : cnamed)
      fits = fits && (own.count(n.v) || (ast.lhs(NodeId(node)) == 0 && aliases.count(n.v)));
    if (!fits) continue;
    // Rule 3: the ports connected by name.
    std::vector<Symbol> ports = portNames(*this, module);
    for (Symbol c : connected) fits = fits && std::ranges::contains(ports, c);
    size_t position = 0;  // and the ports connected by order
    for (uint32_t cn : ast.list(NodeId(body))) {
      if (kind(cn) == NodeKind::Range || kind(cn) == NodeKind::PortConn) continue;
      ++position;
      if (kind(cn) != NodeKind::EmptyArg) fits = fits && position <= ports.size();
    }
    if (!fits) continue;
    // Rule 2: the values, overridden or not, are in the paramset's ranges.
    ++quiet;
    uint32_t scope = newScope(ScopeKind::Module, instName, parent, ps);
    applyTimescale(scope, ps);  // 19.8 holds for it as for a module: every scope has one, or none
    scopes[scope].unconnectedDrive = 0;
    scopes[parent].children.pop_back();  // not an instance of the parent: only its module is
    psPath[scope] = instPath + "$ps" + std::to_string(depth);
    scopes[scope].moduleName = tokSym(ast.mainToken(NodeId(ps)));
    scopes[scope].routine = kNone32;
    scopes[scope].automatic = false;
    if (ovNode) {
      OverrideSet os;
      os.scope = ovScope;
      os.node = ovNode;
      os.named = cnamed;
      os.ordered = ordered;
      os.namedUsed.assign(cnamed.size(), 0);
      overrideSets[scope] = std::move(os);
    }
    // A candidate that is not selected uses no defparam: what its parameters may change is put
    // back afterwards.
    std::vector<std::pair<std::string, std::optional<DefparamValue>>> undo;
    auto remember = [&](Symbol param) {
      std::string full = instPath + "." + std::string(symText(param));
      auto d = paramOverrides.find(full);
      undo.emplace_back(std::move(full), d == paramOverrides.end() ? std::nullopt : std::optional(d->second));
    };
    if (!paramOverrides.empty())
      for (uint32_t it : items) {
        uint32_t u = unwrap(it);
        if (kind(u) == NodeKind::AliasParam && kind(ast.lhs(NodeId(u))) == NodeKind::Ident)
          remember(tokSym(ast.mainToken(NodeId(ast.lhs(NodeId(u))))));
        if (kind(u) != NodeKind::ParamGroup) continue;
        for (uint32_t pd : ast.list(NodeId(u)))
          if (kind(pd) == NodeKind::ParamDecl) remember(tokSym(ast.mainToken(NodeId(pd))));
      }
    // A defparam of `inst.alias` (an `aliasparam` of this paramset) sets its parameter (LRM
    // 3.4.7, 6.4.3), before the selection looks at the values.
    for (uint32_t it : items) {
      uint32_t u = unwrap(it);
      if (kind(u) != NodeKind::AliasParam || kind(ast.lhs(NodeId(u))) != NodeKind::Ident) continue;
      auto a = paramOverrides.find(instPath + "." + std::string(symText(tokSym(ast.mainToken(NodeId(u))))));
      if (a == paramOverrides.end() || !a->second.pending()) continue;
      std::string target = instPath + "." + std::string(symText(tokSym(ast.mainToken(NodeId(ast.lhs(NodeId(u)))))));
      if (auto t = paramOverrides.find(target); t == paramOverrides.end() || !t->second.pending())
        paramOverrides[target] = a->second;
    }
    size_t firstParam = params.size();
    for (uint32_t it : items) {
      uint32_t g = unwrap(it);
      if (kind(g) == NodeKind::ParamGroup) declareParams(scope, g, false);
    }
    for (auto& [full, was] : undo)
      if (was)
        paramOverrides[full] = *was;
      else
        paramOverrides.erase(full);
    --quiet;
    for (size_t p = firstParam; p < params.size() && fits; ++p)
      if (params[p].scope == scope) fits = inRange(scope, params[p]);
    if (!fits) continue;
    uint32_t given = 0, rangedLocals = 0;
    for (size_t p = firstParam; p < params.size(); ++p) {
      if (params[p].scope != scope) continue;
      if (params[p].isLocal) {
        rangedLocals += ast.rhs(NodeId(params[p].node)) != 0;
        continue;
      }
      if (params[p].source != Param::Default) ++given;  // `.a()` keeps the default: not given
    }
    // Ports of the module the instance leaves open: fewer is better (a tie-break, 6.4.2).
    uint32_t connectedCount = 0;
    for (uint32_t cn : ast.list(NodeId(body)))
      if (kind(cn) != NodeKind::Range && !(kind(cn) == NodeKind::PortConn && ast.lhs(NodeId(cn)) == 0) &&
          kind(cn) != NodeKind::EmptyArg)
        ++connectedCount;
    uint32_t open = ports.size() > connectedCount ? static_cast<uint32_t>(ports.size()) - connectedCount : 0;
    ok.push_back(Candidate{ps, scope, count - given, open, rangedLocals, firstParam, params.size()});
  }
  if (ok.empty()) {
    if (!anyTarget)
      err(DiagId::HierRule, where)
          .arg("no paramset named `" + std::string(symText(name)) + "` leads to a module (LRM 6.4)");
    else
      err(DiagId::HierRule, where)
          .arg("no paramset named `" + std::string(symText(name)) +
               "` accepts the parameters of this instance (LRM 6.4.2)");
    return kNone32;
  }
  // 6.4.2:7-10, in order: the fewest parameters left at their defaults, the most local
  // parameters with ranges, the fewest ports left open; a tie after them is ambiguous.
  std::ranges::stable_sort(ok, [](const Candidate& a, const Candidate& b) {
    if (a.unoverridden != b.unoverridden) return a.unoverridden < b.unoverridden;
    if (a.rangedLocals != b.rangedLocals) return a.rangedLocals > b.rangedLocals;
    return a.openPorts < b.openPorts;
  });
  if (ok.size() > 1 && ok[0].unoverridden == ok[1].unoverridden && ok[0].rangedLocals == ok[1].rangedLocals &&
      ok[0].openPorts == ok[1].openPorts) {
    err(DiagId::HierRule, where)
        .arg("the paramsets named `" + std::string(symText(name)) +
             "` that accept this instance are equally good: the choice is ambiguous (LRM 6.4.2)")
        .secondary(span(ok[0].paramset), "this one")
        .secondary(span(ok[1].paramset), "and this one");
    return kNone32;
  }
  const Candidate& c = ok[0];
  std::span<const uint32_t> items = ast.list(NodeId(c.paramset));
  // The defparams the selected paramset took are used; one that names a localparam is an error.
  for (uint32_t it : items) {  // through an alias: the alias's defparam is used too
    uint32_t u = unwrap(it);
    if (kind(u) != NodeKind::AliasParam || kind(ast.lhs(NodeId(u))) != NodeKind::Ident) continue;
    Symbol aliasSym = tokSym(ast.mainToken(NodeId(u))), targetSym = tokSym(ast.mainToken(NodeId(ast.lhs(NodeId(u)))));
    // 3.4.7: a parameter is overridden by its name or by an alias, not both, whatever the
    // mechanisms (an instance's `#()` and a defparam).
    for (const auto& [n, node] : named) {
      if (ast.lhs(NodeId(node)) == 0) continue;
      Symbol other = n == targetSym ? aliasSym : n == aliasSym ? targetSym : Symbol();
      if (!other.valid()) continue;
      if (auto dp = paramOverrides.find(instPath + "." + std::string(symText(other)));
          dp != paramOverrides.end() && dp->second.pending())
        err(DiagId::DigParamRule, dp->second.assign)
            .arg(symText(other))
            .arg("parameter `" + std::string(symText(targetSym)) + "` is overridden both by the instance (as `" +
                 std::string(symText(n)) + "`) and by a defparam (as `" + std::string(symText(other)) +
                 "`) (Verilog-AMS 3.4.7)");
    }
    auto a = paramOverrides.find(instPath + "." + std::string(symText(aliasSym)));
    if (a == paramOverrides.end() || !a->second.pending()) continue;
    std::string target = instPath + "." + std::string(symText(tokSym(ast.mainToken(NodeId(ast.lhs(NodeId(u)))))));
    if (auto t = paramOverrides.find(target);
        t != paramOverrides.end() && t->second.pending() && t->second.assign != a->second.assign)
      err(DiagId::DigParamRule, a->second.assign)
          .arg(symText(tokSym(ast.mainToken(NodeId(u)))))
          .arg("parameter `" + target + "` is set by defparam both directly and through its alias (Verilog-AMS 3.4.7)");
    else if (t == paramOverrides.end() || !t->second.pending())
      paramOverrides[target] = a->second;
    a->second.used = true;
  }
  for (size_t k = c.firstParam; k < c.endParam; ++k) {
    const Param& p = params[k];
    if (p.scope != c.scope) continue;
    auto d = paramOverrides.find(instPath + "." + std::string(symText(p.name)));
    if (d == paramOverrides.end() || !d->second.pending()) continue;
    if (p.isLocal)
      err(DiagId::HierRule, d->second.assign)
          .arg("`" + std::string(symText(p.name)) + "` is a localparam of the paramset `" + std::string(symText(name)) +
               "` and cannot be overridden (LRM 6.4.3)");
    d->second.used = true;
  }
  // The range of a paramset parameter is written low bound first (LRM 3.4.2).
  for (size_t k = c.firstParam; k < c.endParam; ++k) {
    const Param& p = params[k];
    if (p.scope != c.scope) continue;
    uint32_t range = ast.rhs(NodeId(p.node));
    if (range == 0 || kind(range) != NodeKind::ParamRange) continue;
    double lo = 0, hi = 0;
    if (boundValue(c.scope, ast.pairFirst(ast.lhs(NodeId(range))).v, lo) &&
        boundValue(c.scope, ast.pairSecond(ast.lhs(NodeId(range))).v, hi) && lo > hi)
      err(DiagId::HierRule, range)
          .arg("the range of `" + std::string(symText(p.name)) +
               "` has its first bound larger than its second (LRM 3.4.2)");
  }
  for (uint32_t it : items) {  // its variables
    uint32_t v = unwrap(it);
    if (kind(v) == NodeKind::VarDecl) declareData(c.scope, v);
  }
  // The system parameters this level gives (LRM 6.3.6): the instance's `#(...)` and its
  // defparams (the first level), or the statements of the paramset above.
  systemAssigns(c.scope, items, allNamed, ovScope, instPath, depth == 0, nullptr);
  chain.push_back(c.scope);
  uint32_t assigns = items.size() > 1 ? items[1] : 0;
  Symbol target = tokSym(ast.mainToken(NodeId(items[0])));
  if (auto md = moduleDefs.find(target.v); md != moduleDefs.end()) {
    // The `.name = value;` statements, without the system parameters, override the module.
    const size_t before = params.size();
    uint32_t child = instantiateModule(md->second, instName, parent, body,
                                       assigns && !ast.list(NodeId(assigns)).empty() ? assigns : 0, c.scope);
    for (const Param& p : std::span(params).subspan(before))
      if (p.scope == child && p.source == Param::Defparam)
        err(DiagId::HierRule, p.valueNode)
            .arg("`" + std::string(symText(p.name)) +
                 "` is a parameter of the module behind a paramset, which only the paramset sets (LRM 6.4.3)");
    // No defparam in the hierarchy a paramset instantiates (LRM 6.4.3).
    std::function<void(uint32_t)> noDefparam = [&](uint32_t node) {
      if (kind(node) == NodeKind::Defparam) {
        err(DiagId::HierRule, node)
            .arg("a module instantiated through a paramset, or below one, cannot contain a defparam (LRM 6.4.3)");
        return;
      }
      ast.forEachChild(NodeId(node), [&](NodeId ch) { noDefparam(ch.v); });
    };
    std::function<void(uint32_t)> walk = [&](uint32_t s) {
      if (scopes[s].kind == ScopeKind::Module) noDefparam(scopes[s].defNode);
      for (uint32_t ch : scopes[s].children) walk(ch);
    };
    if (ast.mayHave(NodeKind::Defparam)) walk(child);
    return child;
  }
  auto next = paramsets.find(target.v);
  if (next == paramsets.end()) return kNone32;
  return instantiateParamset(target, next->second, assigns, c.scope, parent, instName, body, instanceNode, chain,
                             depth + 1);
}

bool ParamsetElab::externalInstance(uint32_t scope, uint32_t node) {
  if (paramsets.empty() && ast.mayHave(NodeKind::Paramset)) collectParamsets(false);
  Symbol name = tokSym(ast.mainToken(NodeId(node)));
  auto it = paramsets.find(name.v);
  if (it == paramsets.end()) return false;
  uint32_t overrides = ast.lhs(NodeId(node));
  if (overrides && kind(overrides) != NodeKind::ParamAssigns) overrides = 0;
  uint32_t body = ast.rhs(NodeId(node));
  std::vector<uint32_t> bodies;
  if (kind(body) == NodeKind::InstanceBodies)
    for (uint32_t b : ast.list(NodeId(body))) bodies.push_back(b);
  else
    bodies.push_back(body);
  for (uint32_t b : bodies) {
    if (kind(b) != NodeKind::InstanceBody) continue;
    uint32_t nameTok = ast.mainToken(NodeId(b));
    if (tokKind(nameTok) != TK::Identifier) {
      err(DiagId::DigInstanceRule, b).arg(symText(name)).arg("an instance needs a name");
      continue;
    }
    std::span<const uint32_t> conns = ast.list(NodeId(b));
    auto made = [&](uint32_t child, const std::vector<uint32_t>& chain) {
      scopes[child].instanceOf = node;
      addItem(Item::ModuleInstance, scope, b, child);
      paramsetChain[child] = chain;
      // A paramset's variables are output variables of the instance, and hide the module's
      // of the same name (LRM 6.4.1).
      for (uint32_t ps : chain)
        for (const auto& [sym, ent] : scopes[ps].names)
          if (ent.kind == Entity::Object) scopes[child].names[sym] = ent;
    };
    if (!conns.empty() && kind(conns[0]) == NodeKind::Range) {
      // An array of instances (IEEE 1364 7.1.5, 12.1.2): name[i] for every index, each one
      // selecting its own paramset (LRM 6.4.2) under its own defparams.
      Dim range;
      if (!evalRange(scope, conns[0], range)) continue;
      uint32_t n = range.size();
      for (uint32_t k = 0; k < n; ++k) {
        int64_t index = range.left >= range.right ? int64_t(range.left) - k : int64_t(range.left) + k;
        Symbol elemName = strings.intern(std::string(symText(tokSym(nameTok))) + "[" + std::to_string(index) + "]");
        if (scopes[scope].names.count(elemName.v)) {
          errTok(DiagId::SemaRedefinition, nameTok)
              .arg("instance")
              .arg(symText(elemName))
              .label("already declared in this scope");
          continue;
        }
        std::vector<uint32_t> chain;
        pendingArrayCount = n;
        uint32_t child = instantiateParamset(name, it->second, overrides, scope, scope, elemName, b, node, chain, 0);
        pendingArrayCount = 0;
        if (child == kNone32) continue;
        scopes[child].arrayIndex = index;
        scopes[child].arrayCount = n;
        scopes[child].arrayPos = k;
        made(child, chain);
      }
      continue;
    }
    Symbol instName = tokSym(nameTok);
    if (scopes[scope].names.count(instName.v)) {
      errTok(DiagId::SemaRedefinition, nameTok)
          .arg("instance")
          .arg(symText(instName))
          .label("already declared in this scope");
      continue;
    }
    std::vector<uint32_t> chain;
    uint32_t child = instantiateParamset(name, it->second, overrides, scope, scope, instName, b, node, chain, 0);
    if (child == kNone32) continue;
    made(child, chain);
  }
  return true;
}

}  // namespace vams::elab
