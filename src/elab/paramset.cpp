// Paramsets (Verilog-AMS LRM 6.4): selection and elaboration, as instances of the
// language-neutral elaborator's design (see elab/paramset_elab.h).
#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <tuple>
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

// The `aliasparam`s of a paramset (LRM 3.4.7). Without a target: the alias of a system parameter
// (`aliasparam m = $mfactor;`), which is the instance's own (systemAssigns).
std::vector<ParamsetElab::Alias> ParamsetElab::aliasesOf(uint32_t paramset) const {
  std::vector<Alias> out;
  for (uint32_t it : ast.list(NodeId(paramset))) {
    uint32_t a = unwrap(it);
    if (kind(a) != NodeKind::AliasParam) continue;
    uint32_t of = ast.lhs(NodeId(a));
    out.push_back(
        {tokSym(ast.mainToken(NodeId(a))), kind(of) == NodeKind::Ident ? tokSym(ast.mainToken(NodeId(of))) : Symbol()});
  }
  return out;
}

// The overrides, by name or in order (LRM 6.4.2). False: reported.
bool ParamsetElab::readOverrides(Use& u) {
  if (!u.overrides || kind(u.overrides) != NodeKind::ParamAssigns) return true;
  for (uint32_t o : ast.list(NodeId(u.overrides))) {
    uint32_t on = unwrap(o);
    if (kind(on) != NodeKind::ParamAssign) {
      u.ordered.push_back(on);
      continue;
    }
    uint32_t nameTok = ast.mainToken(NodeId(on));
    u.allNamed.emplace_back(tokSym(nameTok), on);
    if (tokKind(nameTok) != TK::SystemIdentifier) u.named.emplace_back(tokSym(nameTok), on);
  }
  if (u.named.empty() || u.ordered.empty()) return true;
  err(DiagId::DigParamRule, u.overrides)
      .arg(symText(u.instance))
      .arg("ordered and named parameter overrides cannot be mixed (IEEE 1364-2005 12.2.2)");
  return false;
}

// The named overrides as `paramset` sees them: one through an alias sets the alias's parameter.
ParamsetElab::Overrides ParamsetElab::throughAliases(const Use& u, const std::vector<Alias>& aliases) {
  Overrides named = u.named;
  for (const Alias& a : aliases)
    if (!a.target.valid()) std::erase_if(named, [&](const auto& o) { return o.first == a.name; });
  for (const Alias& a : aliases) {
    if (!a.target.valid()) continue;
    bool direct = std::ranges::any_of(named, [&](const auto& o) { return o.first == a.target; });
    for (auto& [name, node] : named) {
      if (name != a.name || ast.lhs(NodeId(node)) == 0) continue;  // `.a()` overrides nothing
      if (direct)
        err(DiagId::DigParamRule, node)
            .arg(symText(a.name))
            .arg("parameter `" + std::string(symText(a.target)) +
                 "` is overridden both directly and through its alias (Verilog-AMS 3.4.7)");
      name = a.target;
    }
  }
  return named;
}

// Whether the connections of an instance name or reach only ports of the module (LRM 6.4.2, rule 3).
bool ParamsetElab::portsFit(uint32_t body, const std::vector<Symbol>& ports) const {
  size_t position = 0;
  for (uint32_t c : ast.list(NodeId(body))) {
    if (kind(c) == NodeKind::Range) continue;
    if (kind(c) == NodeKind::PortConn) {
      if (!std::ranges::contains(ports, tokSym(ast.mainToken(NodeId(c))))) return false;
    } else if (++position > ports.size() && kind(c) != NodeKind::EmptyArg) {
      return false;
    }
  }
  return true;
}

// The scope of a candidate with its parameters evaluated under the overrides and the defparams of the instance. The
// defparams stay unused: only those of the selected paramset are taken (takeDefparams).
uint32_t ParamsetElab::candidateScope(const Use& u, uint32_t paramset, const std::vector<Alias>& aliases,
                                      const Overrides& named) {
  uint32_t scope = newScope(ScopeKind::Module, u.instance, u.parent, paramset);
  applyTimescale(scope, paramset);  // 19.8 holds for it as for a module: every scope has one, or none
  scopes[scope].unconnectedDrive = 0;
  scopes[u.parent].children.pop_back();  // not an instance of the parent: only its module is
  psPath[scope] = u.path + "$ps" + std::to_string(u.depth);
  scopes[scope].moduleName = tokSym(ast.mainToken(NodeId(paramset)));
  scopes[scope].routine = kNone32;
  scopes[scope].automatic = false;
  if (u.overrides) {
    OverrideSet os;
    os.scope = u.overrideScope;
    os.node = u.overrides;
    os.named = named;
    os.ordered = u.ordered;
    os.namedUsed.assign(named.size(), 0);
    os.sortNames();
    overrideSets[scope] = std::move(os);
  }
  std::vector<uint32_t> groups;
  for (uint32_t it : ast.list(NodeId(paramset)))
    if (uint32_t g = unwrap(it); kind(g) == NodeKind::ParamGroup) groups.push_back(g);
  std::vector<std::pair<std::string, std::optional<DefparamValue>>> undo;
  auto remember = [&](Symbol param) {
    std::string full = u.pathOf(symText(param));
    auto d = paramOverrides.find(full);
    undo.emplace_back(std::move(full), d == paramOverrides.end() ? std::nullopt : std::optional(d->second));
  };
  if (!paramOverrides.empty()) {
    for (const Alias& a : aliases)
      if (a.target.valid()) remember(a.target);
    for (uint32_t g : groups)
      for (uint32_t pd : ast.list(NodeId(g)))
        if (kind(pd) == NodeKind::ParamDecl) remember(tokSym(ast.mainToken(NodeId(pd))));
  }
  // A defparam of `inst.alias` sets the alias's parameter (LRM 3.4.7, 6.4.3).
  for (const Alias& a : aliases) {
    if (!a.target.valid()) continue;
    if (const DefparamValue* d = pendingDefparam(u.pathOf(symText(a.name))))
      if (!pendingDefparam(u.pathOf(symText(a.target))))
        paramOverrides[u.pathOf(symText(a.target))] = DefparamValue(*d);
  }
  for (uint32_t g : groups) declareParams(scope, g, false);
  for (auto& [full, was] : undo)
    if (was)
      paramOverrides[full] = *was;
    else
      paramOverrides.erase(full);
  return scope;
}

const Elaborator::DefparamValue* ParamsetElab::pendingDefparam(const std::string& full) const {
  auto d = paramOverrides.find(full);
  return d == paramOverrides.end() || !d->second.pending() ? nullptr : &d->second;
}

// What paramset `paramset` declares: read once, thousands of instances may ask.
const ParamsetElab::Declared& ParamsetElab::declared(uint32_t paramset) {
  auto [at, fresh] = declared_.try_emplace(paramset);
  Declared& d = at->second;
  if (!fresh) return d;
  for (uint32_t it : ast.list(NodeId(paramset))) {
    uint32_t g = unwrap(it);
    if (kind(g) != NodeKind::ParamGroup || tokKind(ast.mainToken(NodeId(g))) != TK::KwParameter) continue;
    for (uint32_t pd : ast.list(NodeId(g)))
      if (kind(pd) == NodeKind::ParamDecl) {
        d.own.insert(tokSym(ast.mainToken(NodeId(pd))).v);
        ++d.count;
      }
  }
  d.aliases = aliasesOf(paramset);
  for (const Alias& a : d.aliases) d.aliased.insert(a.name.v);
  return d;
}

// Whether the instance can use `paramset` (LRM 6.4.2, rules 1 to 3), which leads to `module`; if so, what ranks it.
std::optional<ParamsetElab::Candidate> ParamsetElab::candidate(const Use& u, uint32_t paramset, uint32_t module) {
  // Rule 1: every overridden parameter is a parameter (not a localparam) of the paramset.
  const auto& [own, aliased, count, aliases] = declared(paramset);
  const Overrides named = throughAliases(u, aliases);
  if (u.ordered.size() > count) return std::nullopt;
  for (const auto& [n, node] : named)
    if (!own.count(n.v) && !(ast.lhs(NodeId(node)) == 0 && aliased.count(n.v))) return std::nullopt;
  const std::vector<Symbol> ports = portNames(*this, module);
  if (!portsFit(u.body, ports)) return std::nullopt;

  // Rule 2: the values, overridden or not, are in the paramset's ranges.
  Candidate c{.paramset = paramset, .firstParam = params.size()};
  ++quiet;
  c.scope = candidateScope(u, paramset, aliases, named);
  --quiet;
  c.endParam = params.size();
  uint32_t given = 0;
  for (size_t p = c.firstParam; p < c.endParam; ++p) {
    if (params[p].scope != c.scope) continue;
    if (!inRange(c.scope, Param(params[p]))) return std::nullopt;
    if (params[p].isLocal)
      c.rangedLocals += ast.rhs(NodeId(params[p].node)) != 0;
    else if (params[p].source != Param::Default)  // `.a()` keeps the default: not given
      ++given;
  }
  c.unoverridden = count - given;
  size_t connected = std::ranges::count_if(ast.list(NodeId(u.body)), [&](uint32_t cn) {
    return kind(cn) != NodeKind::Range && kind(cn) != NodeKind::EmptyArg &&
           !(kind(cn) == NodeKind::PortConn && ast.lhs(NodeId(cn)) == 0);
  });
  c.openPorts = ports.size() > connected ? static_cast<uint32_t>(ports.size() - connected) : 0;
  return c;
}

// LRM 6.4.2: the best of the paramsets the instance can use; none, or two equally good, are reported.
std::optional<ParamsetElab::Candidate> ParamsetElab::select(const Use& u, const std::vector<uint32_t>& paramsets) {
  const uint32_t where = u.depth == 0 ? u.instanceNode : u.overrides;
  const std::string named = "named `" + std::string(symText(u.name)) + "`";
  std::vector<Candidate> ok;
  bool anyTarget = false;
  for (uint32_t ps : paramsets) {
    uint32_t module = moduleOf(tokSym(ast.mainToken(NodeId(ast.list(NodeId(ps))[0]))), 0);
    if (!module) continue;
    anyTarget = true;
    if (std::optional<Candidate> c = candidate(u, ps, module)) ok.push_back(*c);
  }
  if (ok.empty()) {
    err(DiagId::HierRule, where)
        .arg("no paramset " + named +
             (anyTarget ? " accepts the parameters of this instance (LRM 6.4.2)" : " leads to a module (LRM 6.4)"));
    return std::nullopt;
  }
  // In order: the fewest parameters left at their defaults, the most local parameters with ranges, the fewest ports
  // left open; a tie after them is ambiguous.
  auto rank = [](const Candidate& c) {
    return std::tuple(c.unoverridden, ~c.rangedLocals, c.openPorts);
  };
  std::ranges::stable_sort(ok, {}, rank);
  if (ok.size() > 1 && rank(ok[0]) == rank(ok[1])) {
    err(DiagId::HierRule, where)
        .arg("the paramsets " + named +
             " that accept this instance are equally good: the choice is ambiguous (LRM 6.4.2)")
        .secondary(span(ok[0].paramset), "this one")
        .secondary(span(ok[1].paramset), "and this one");
    return std::nullopt;
  }
  return ok[0];
}

// The defparams the selected paramset takes are used (LRM 6.4.3). A parameter is set by its name or by an alias, not
// both, whatever the mechanisms (LRM 3.4.7).
void ParamsetElab::takeDefparams(const Use& u, const Candidate& c) {
  if (paramOverrides.empty()) return;
  for (const Alias& a : aliasesOf(c.paramset)) {
    if (!a.target.valid()) continue;
    const std::string target(symText(a.target)), viaAlias = u.pathOf(symText(a.name)), direct = u.pathOf(target);
    for (const auto& [n, node] : u.named) {
      if (ast.lhs(NodeId(node)) == 0 || (n != a.target && n != a.name)) continue;
      const Symbol other = n == a.target ? a.name : a.target;
      if (const DefparamValue* d = pendingDefparam(u.pathOf(symText(other))))
        err(DiagId::DigParamRule, d->assign)
            .arg(symText(other))
            .arg("parameter `" + target + "` is overridden both by the instance (as `" + std::string(symText(n)) +
                 "`) and by a defparam (as `" + std::string(symText(other)) + "`) (Verilog-AMS 3.4.7)");
    }
    const DefparamValue* d = pendingDefparam(viaAlias);
    if (!d) continue;
    if (const DefparamValue* t = pendingDefparam(direct); !t)
      paramOverrides[direct] = DefparamValue(*d);
    else if (t->assign != d->assign)
      err(DiagId::DigParamRule, d->assign)
          .arg(symText(a.name))
          .arg("parameter `" + direct + "` is set by defparam both directly and through its alias (Verilog-AMS 3.4.7)");
    paramOverrides[viaAlias].used = true;
  }
  for (size_t k = c.firstParam; k < c.endParam; ++k) {
    const Param& p = params[k];
    if (p.scope != c.scope) continue;
    auto d = paramOverrides.find(u.pathOf(symText(p.name)));
    if (d == paramOverrides.end() || !d->second.pending()) continue;
    if (p.isLocal)
      err(DiagId::HierRule, d->second.assign)
          .arg("`" + std::string(symText(p.name)) + "` is a localparam of the paramset `" +
               std::string(symText(u.name)) + "` and cannot be overridden (LRM 6.4.3)");
    d->second.used = true;
  }
}

// The range of a paramset parameter is written low bound first (LRM 3.4.2).
void ParamsetElab::checkRanges(const Candidate& c) {
  for (size_t k = c.firstParam; k < c.endParam; ++k) {
    if (params[k].scope != c.scope) continue;
    const Symbol name = params[k].name;
    const uint32_t range = ast.rhs(NodeId(params[k].node));
    if (range == 0 || kind(range) != NodeKind::ParamRange) continue;
    double lo = 0, hi = 0;
    if (boundValue(c.scope, ast.pairFirst(ast.lhs(NodeId(range))).v, lo) &&
        boundValue(c.scope, ast.pairSecond(ast.lhs(NodeId(range))).v, hi) && lo > hi)
      err(DiagId::HierRule, range)
          .arg("the range of `" + std::string(symText(name)) +
               "` has its first bound larger than its second (LRM 3.4.2)");
  }
}

// What a paramset instantiates has no defparam in or below it (LRM 6.4.3).
void ParamsetElab::refuseDefparams(uint32_t scope) {
  std::function<void(uint32_t)> inTree = [&](uint32_t node) {
    if (kind(node) == NodeKind::Defparam)
      err(DiagId::HierRule, node)
          .arg("a module instantiated through a paramset, or below one, cannot contain a defparam (LRM 6.4.3)");
    else
      ast.forEachChild(NodeId(node), [&](NodeId child) { inTree(child.v); });
  };
  if (scopes[scope].kind == ScopeKind::Module) inTree(scopes[scope].defNode);
  for (uint32_t child : scopes[scope].children) refuseDefparams(child);
}

uint32_t ParamsetElab::instantiateParamset(Use u, const std::vector<uint32_t>& candidates,
                                           std::vector<uint32_t>& chain) {
  if (u.depth > 32) {
    err(DiagId::HierRule, u.overrides).arg("the paramsets named `" + std::string(symText(u.name)) + "` form a cycle");
    return kNone32;
  }
  u.path = scopes[u.parent].path.empty() ? std::string(symText(u.instance))
                                         : scopes[u.parent].path + "." + std::string(symText(u.instance));
  if (!readOverrides(u)) return kNone32;
  const std::optional<Candidate> c = select(u, candidates);
  if (!c) return kNone32;
  takeDefparams(u, *c);
  checkRanges(*c);
  std::span<const uint32_t> items = ast.list(NodeId(c->paramset));
  for (uint32_t it : items)
    if (uint32_t v = unwrap(it); kind(v) == NodeKind::VarDecl) declareData(c->scope, v);
  // The system parameters this level gives (LRM 6.3.6): the instance's `#(...)` and its
  // defparams (the first level), or the statements of the paramset above.
  systemAssigns(c->scope, items, u.allNamed, u.overrideScope, u.path, u.depth == 0, nullptr);
  chain.push_back(c->scope);
  uint32_t assigns = items.size() > 1 ? items[1] : 0;
  Symbol target = tokSym(ast.mainToken(NodeId(items[0])));
  if (auto md = moduleDefs.find(target.v); md != moduleDefs.end()) {
    // The `.name = value;` statements, without the system parameters, override the module.
    const size_t before = params.size();
    uint32_t child = instantiateModule(md->second, u.instance, u.parent, u.body,
                                       assigns && !ast.list(NodeId(assigns)).empty() ? assigns : 0, c->scope);
    for (const Param& p : std::span(params).subspan(before))
      if (p.scope == child && p.source == Param::Defparam)
        err(DiagId::HierRule, p.valueNode)
            .arg("`" + std::string(symText(p.name)) +
                 "` is a parameter of the module behind a paramset, which only the paramset sets (LRM 6.4.3)");
    if (child != kNone32 && ast.mayHave(NodeKind::Defparam)) refuseDefparams(child);
    return child;
  }
  auto next = paramsets.find(target.v);
  if (next == paramsets.end()) return kNone32;
  Use below;
  below.name = target;
  below.overrides = assigns;
  below.overrideScope = c->scope;
  below.parent = u.parent;
  below.instance = u.instance;
  below.body = u.body;
  below.instanceNode = u.instanceNode;
  below.depth = u.depth + 1;
  return instantiateParamset(std::move(below), next->second, chain);
}

bool ParamsetElab::externalInstance(uint32_t scope, uint32_t node) {
  if (paramsets.empty() && ast.mayHave(NodeKind::Paramset)) collectParamsets(false);
  Symbol name = tokSym(ast.mainToken(NodeId(node)));
  auto it = paramsets.find(name.v);
  if (it == paramsets.end()) return false;
  uint32_t overrides = ast.lhs(NodeId(node));
  if (overrides && kind(overrides) != NodeKind::ParamAssigns) overrides = 0;
  const uint32_t body = ast.rhs(NodeId(node));
  for (uint32_t b : kind(body) == NodeKind::InstanceBodies ? ast.list(NodeId(body)) : std::span(&body, 1)) {
    if (kind(b) != NodeKind::InstanceBody) continue;
    uint32_t nameTok = ast.mainToken(NodeId(b));
    if (tokKind(nameTok) != TK::Identifier) {
      err(DiagId::DigInstanceRule, b).arg(symText(name)).arg("an instance needs a name");
      continue;
    }
    std::span<const uint32_t> conns = ast.list(NodeId(b));
    Use use;
    use.name = name;
    use.overrides = overrides;
    use.overrideScope = use.parent = scope;
    use.body = b;
    use.instanceNode = node;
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
        use.instance = elemName;
        uint32_t child = instantiateParamset(use, it->second, chain);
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
    use.instance = instName;
    uint32_t child = instantiateParamset(use, it->second, chain);
    if (child == kNone32) continue;
    made(child, chain);
  }
  return true;
}

}  // namespace vams::elab
