// The digital simulator: specify blocks and their module paths (IEEE 1364-2005 clause 14). Timing checks:
// digital_timing_checks.cpp.
#include <utility>

#include "digital_sim.h"

namespace vams::dig {

bool Sim::hasModulePath(uint32_t specify) const {
  for (uint32_t child : ast.list(NodeId(specify)))
    if (NodeKind k = kind(unwrap(child)); k == NodeKind::PathDecl || k == NodeKind::PathCond) return true;
  return false;
}

void Sim::bindSpecify(uint32_t scope, uint32_t node) {
  if (scopes[scope].kind != ScopeKind::Module) {
    err(DiagId::DigNotAllowed, node).arg("a specify block").arg("inside a generate block (IEEE 1364-2005 14.1)");
    return;
  }
  size_t firstPath = paths.size(), firstCheck = timingChecks.size();
  for (uint32_t child : ast.list(NodeId(node))) {
    uint32_t c = unwrap(child);
    if (kind(c) == NodeKind::TimingCheck)
      bindTimingCheck(scope, c);
    else if (kind(c) == NodeKind::PathDecl)
      bindPath(scope, c, 0, false);
    else if (kind(c) == NodeKind::PathCond)
      bindPath(scope, unwrap(ast.rhs(NodeId(c))), ast.lhs(NodeId(c)), ast.lhs(NodeId(c)) == 0);
  }
  pathPulseLimits(scope, node, firstPath);
  negativeTiming = options.negativeTiming;
  if (negativeTiming) negativeTimingDelays(firstCheck, timingChecks.size());
  // 14.2.4.4: an ifnone path and an unconditional path for the same module path is illegal.
  for (size_t i = firstPath; i < paths.size(); ++i)
    for (size_t k = firstPath; k < paths.size(); ++k)
      if (paths[i].ifnone && paths[k].cond == kNone32 && !paths[k].ifnone && !paths[k].edgeSensitive &&
          paths[i].sameTerminals(paths[k]))
        err(DiagId::DigNotAllowed, node)
            .arg("an ifnone path")
            .arg("beside an unconditional path for the same module path (IEEE 1364-2005 14.2.4.4)");
}

// 14.6.1: PATHPULSE$ = (reject [, error]) for every path of the module,
// PATHPULSE$in$out for one; 14.6.4: pulsestyle_onevent / _ondetect, (no)showcancelled.
void Sim::pathPulseLimits(uint32_t scope, uint32_t specifyNode, size_t firstPath) {
  struct Limit {
    std::string in, out;
    uint64_t reject = 0, error = 0;
  };
  std::vector<Limit> limits;
  auto scan = [&](uint32_t group) {
    for (uint32_t c : ast.list(NodeId(group))) {
      if (kind(c) != NodeKind::ParamDecl) continue;
      std::string name(identName(tokText(ast.mainToken(NodeId(c)))));
      uint32_t value = unwrap(ast.lhs(NodeId(c)));
      if (name.compare(0, 10, "PATHPULSE$") != 0 || kind(value) != NodeKind::Delay) continue;
      std::span<const uint32_t> vals = ast.list(NodeId(value));
      if (vals.empty()) continue;
      auto ticks = [&](uint32_t n) -> uint64_t {
        Value v;
        if (!constValue(scope, n, v, true)) return 0;
        return delayTicks(v.isReal ? v.r : lv::toReal(v.v, false), scope);
      };
      Limit l;
      l.reject = ticks(vals[0]);
      l.error = vals.size() > 1 ? ticks(vals[1]) : l.reject;
      std::string rest = name.substr(10);
      size_t d = rest.find('$');
      if (!rest.empty()) {
        l.in = rest.substr(0, d);
        l.out = d == std::string::npos ? std::string() : rest.substr(d + 1);
      }
      limits.push_back(std::move(l));
    }
  };
  for (uint32_t child : ast.list(NodeId(specifyNode))) {
    uint32_t c = unwrap(child);
    if (kind(c) == NodeKind::ParamGroup) scan(c);
    if (kind(c) == NodeKind::PulseControl) {
      TK k = tokKind(ast.mainToken(NodeId(c)));
      for (uint32_t t : ast.list(NodeId(c))) {
        uint32_t n = unwrap(t);
        if (kind(n) != NodeKind::Ident) continue;
        auto it = scopes[scope].names.find(tokSym(ast.mainToken(NodeId(n))).v);
        if (it == scopes[scope].names.end() || it->second.kind != Entity::Object) continue;
        PulseStyle& ps = pulseStyles[it->second.id];
        if (k == TK::KwPulsestyleOnevent)
          ps.onDetect = false;
        else if (k == TK::KwPulsestyleOndetect)
          ps.onDetect = true;
        else if (k == TK::KwShowcancelled)
          ps.showCancelled = true;
        else if (k == TK::KwNoshowcancelled)
          ps.showCancelled = false;
      }
    }
  }
  for (uint32_t child : ast.list(NodeId(scopes[scope].defNode))) {
    uint32_t c = unwrap(child);
    if (kind(c) == NodeKind::ParamGroup && tokKind(ast.mainToken(NodeId(c))) == TK::KwSpecparam) scan(c);
  }
  for (size_t i = firstPath; i < paths.size(); ++i) {
    PathRt& p = paths[i];
    const Limit* best = nullptr;
    for (const Limit& l : limits) {
      if (l.in.empty()) {
        if (!best) best = &l;
        continue;
      }
      bool inMatch = false;
      for (uint32_t s : p.srcs) inMatch = inMatch || symText(objects[s].name) == l.in;
      if (inMatch && symText(objects[p.dst].name) == l.out) best = &l;
    }
    if (best) setPathLimits(p, best->reject, std::max(best->reject, best->error));
  }
}

// Table 14-1: the operators of a state-dependent path condition.
void Sim::checkPathCondition(uint32_t n) {
  n = unwrap(n);
  switch (kind(n)) {
    case NodeKind::Unary: {
      TK op = tokKind(ast.mainToken(NodeId(n)));
      if (op != TK::Tilde && op != TK::Bang && op != TK::Amp && op != TK::TildeAmp && op != TK::Pipe &&
          op != TK::TildePipe && op != TK::Caret && op != TK::TildeCaret && op != TK::CaretTilde) {
        err(DiagId::DigNotAllowed, n)
            .arg("the operator `" + std::string(tokText(ast.mainToken(NodeId(n)))) + "`")
            .arg("in a module path condition (IEEE 1364-2005 Table 14-1)");
        return;
      }
      checkPathCondition(ast.lhs(NodeId(n)));
      return;
    }
    case NodeKind::Binary: {
      TK op = tokKind(ast.mainToken(NodeId(n)));
      if (op != TK::Amp && op != TK::Pipe && op != TK::Caret && op != TK::TildeCaret && op != TK::CaretTilde &&
          op != TK::EqEq && op != TK::NotEq && op != TK::CaseEq && op != TK::CaseNe && op != TK::AndAnd &&
          op != TK::OrOr) {
        err(DiagId::DigNotAllowed, n)
            .arg("the operator `" + std::string(tokText(ast.mainToken(NodeId(n)))) + "`")
            .arg("in a module path condition (IEEE 1364-2005 Table 14-1)");
        return;
      }
      checkPathCondition(ast.lhs(NodeId(n)));
      checkPathCondition(ast.rhs(NodeId(n)));
      return;
    }
    default: return;
  }
}

// A condition without blanks and parentheses: how an SDF COND is compared with it (16.2.1).
std::string Sim::conditionText(uint32_t node) const {
  std::string s;
  for (uint32_t t = ast.firstToken(NodeId(node)); t <= ast.lastToken(NodeId(node)); ++t)
    if (std::string_view x = tokText(t); x != "(" && x != ")")
      for (char c : x)
        if (c != '\\' && !std::isspace(static_cast<unsigned char>(c))) s += c;
  return normalCondition(s);
}

// A module path as written (A.7.2): its two lists of terminals, its delays, and what makes it edge-sensitive. False: it
// is none, or reported.
bool Sim::readPath(uint32_t node, PathSyntax& w) {
  if (kind(node) != NodeKind::PathDecl) return false;
  w.node = node;
  w.full = tokKind(ast.mainToken(NodeId(node))) == TK::StarGt;
  std::vector<uint32_t> terms;
  uint32_t polarityBefore = 0;
  for (uint32_t c : ast.list(NodeId(node))) {
    switch (kind(c)) {
      case NodeKind::PathTerms: terms.push_back(c); break;
      case NodeKind::Modifier: {
        TK m = tokKind(ast.mainToken(NodeId(c)));
        if (m == TK::KwPosedge || m == TK::KwNegedge)
          w.edge = m == TK::KwPosedge ? 1 : 2;
        else if (terms.size() < 2)
          polarityBefore = c;
        break;
      }
      case NodeKind::Delay: w.delays = c; break;
      default:
        if (terms.size() == 2) w.dataSource = c;
        break;
    }
  }
  if (terms.size() != 2 || !w.delays) return false;
  w.sources = ast.list(NodeId(terms[0]));
  w.destinations = ast.list(NodeId(terms[1]));
  if (w.dataSource && polarityBefore) {
    err(DiagId::DigNotAllowed, polarityBefore)
        .arg("a polarity before the arrow")
        .arg("in an edge-sensitive path: it follows the destination (IEEE 1364-2005 14.2.3)");
    return false;
  }
  if (!w.full && (w.sources.size() != 1 || w.destinations.size() != 1)) {
    err(DiagId::DigNotAllowed, node)
        .arg("a list of terminals")
        .arg("in a parallel path: it connects one source to one destination (IEEE 1364-2005 14.2.2)");
    return false;
  }
  const size_t n = ast.list(NodeId(w.delays)).size();
  if (n != 1 && n != 2 && n != 3 && n != 6 && n != 12) {
    err(DiagId::DigNotAllowed, w.delays)
        .arg(std::to_string(n) + " delay values")
        .arg("on a module path: it takes 1, 2, 3, 6 or 12 (IEEE 1364-2005 14.3.1)");
    return false;
  }
  return true;
}

// A terminal: bits of a port of the module, an input (or inout) as a source, an output (or inout) as a destination
// (14.2.1). False: reported.
bool Sim::pathTerminal(uint32_t scope, uint32_t node, bool source, PathTerminal& t) {
  std::vector<PathComp> comps;
  flattenPath(unwrap(kind(unwrap(node)) == NodeKind::RangeSelect ? ast.lhs(NodeId(unwrap(node))) : node), comps);
  if (comps.empty() || comps[0].isIndex) return false;
  Entity e = lookupLexical(scope, tokSym(comps[0].tok), nullptr);
  const bool port = e.kind == Entity::Object && objects[e.id].isPort;
  if (!port || objects[e.id].dir == (source ? PortDir::Output : PortDir::Input)) {
    std::string why = source ? "as a module path source: it is an input or inout port"
                             : "as a module path destination: it is an output or inout port";
    if (port) why += source ? ", not an output" : ", not an input";
    err(DiagId::DigNotAllowed, node)
        .arg("`" + std::string(tokText(comps[0].tok)) + "`")
        .arg(why + " (IEEE 1364-2005 14.2.1)");
    return false;
  }
  t.port = e.id;
  uint32_t x = bindSelf(scope, node, false);
  t.width = exprs[x].width;
  if (exprs[x].op == EOp::PartSel)  // a select has constant bounds (A.7.3)
    t.low = static_cast<uint32_t>(std::max<int32_t>(static_cast<int32_t>(exprs[x].b), 0));
  t.expr = exprs[x].isReal() ? x : finish(x);
  return true;
}

// The delay values as constant expressions, their parameter reads recorded (an SDF LABEL changes them, 16.2.4).
bool Sim::bindPathDelays(PathRt& p) {
  const uint32_t errorsBefore = sink().errorCount();
  const bool saved = std::exchange(constantContext, true);
  paramConstsOut = &paramConsts;
  for (uint32_t d : ast.list(NodeId(p.delayNode))) {
    uint32_t e = unwrap(d);
    if (kind(e) == NodeKind::MinTypMax) e = ast.extra[ast.rhs(NodeId(e))];
    p.delayExprs.push_back(bindExpr(p.scope, e, 0, true));
  }
  paramConstsOut = nullptr;
  constantContext = saved;
  return sink().errorCount() == errorsBefore && pathDelayValues(p);
}

// 14.2.4.3: state-dependent paths between the same ports reference them in the same way.
bool Sim::samePortReferences(const PathSyntax& w, const std::vector<PathTerminal>& sources,
                             const std::vector<PathTerminal>& destinations) {
  std::string ports, form;
  auto add = [&](std::span<const uint32_t> nodes, const std::vector<PathTerminal>& terminals) {
    for (size_t i = 0; i < nodes.size(); ++i) {
      ports += std::to_string(terminals[i].port) + ",";
      for (uint32_t k = ast.firstToken(NodeId(nodes[i])); k <= ast.lastToken(NodeId(nodes[i])); ++k) form += tokText(k);
      form += ",";
    }
    ports += ">";
  };
  add(w.sources, sources);
  add(w.destinations, destinations);
  auto [ref, inserted] = pathPortRefs.emplace(ports, form);
  if (inserted || ref->second == form) return true;
  err(DiagId::DigNotAllowed, w.node)
      .arg("this state-dependent path")
      .arg("(IEEE 1364-2005 14.2.4.3: the paths between the same ports reference them in the same way)");
  return false;
}

void Sim::bindPath(uint32_t scope, uint32_t node, uint32_t cond, bool ifnone) {
  PathSyntax w;
  if (!readPath(node, w)) return;
  if (ifnone && (w.edge || w.dataSource)) {
    err(DiagId::DigNotAllowed, node)
        .arg("ifnone")
        .arg("on an edge-sensitive path: it names a simple module path (IEEE 1364-2005 14.2.4.4)");
    return;
  }
  if (cond) checkPathCondition(cond);
  std::vector<PathTerminal> sources(w.sources.size()), destinations(w.destinations.size());
  for (size_t i = 0; i < sources.size(); ++i)
    if (!pathTerminal(scope, w.sources[i], true, sources[i])) return;
  for (size_t i = 0; i < destinations.size(); ++i)
    if (!pathTerminal(scope, w.destinations[i], false, destinations[i])) return;
  if (!w.full && sources[0].width != destinations[0].width) {
    err(DiagId::DigNotAllowed, node)
        .arg("a parallel path between terminals of different sizes")
        .arg("(IEEE 1364-2005 14.2.2: they have the same number of bits)");
    return;
  }
  if (w.dataSource && !w.full && destinations[0].width != 1 && w.edge) {
    // `(posedge clk => (q : data))`: q is a vector, a full connection is needed.
    err(DiagId::DigNotAllowed, node)
        .arg("a vector destination")
        .arg("in a parallel edge-sensitive path (IEEE 1364-2005 14.2.3)");
    return;
  }
  PathRt p;
  p.scope = scope;
  p.ifnone = ifnone;
  p.edge = w.edge;
  p.edgeSensitive = w.edge || w.dataSource;
  p.full = w.full;
  p.delayNode = w.delays;
  p.node = node;  // VPI hook (digital_vpi_specify.cpp: module path objects)
  p.condNode = cond;
  for (const PathTerminal& t : sources) {
    p.srcs.push_back(t.port);
    p.srcLo.push_back(t.low);
    p.srcWidth.push_back(t.width);
    p.srcExprs.push_back(t.expr);
  }
  p.srcLast.resize(sources.size());
  if (!bindPathDelays(p)) return;
  if (cond) {
    p.cond = bindCondition(scope, cond);
    p.condText = conditionText(cond);
    if (!samePortReferences(w, sources, destinations)) return;
  }
  if (delayModeDropsPaths(scope)) return;  // checked, then ignored (Annex D.3, D.5, D.6)
  for (const PathTerminal& t : destinations) {
    PathRt q = p;
    q.dst = t.port;
    q.dstLo = t.low;
    q.dstWidth = t.width;
    q.srcTime.assign(!w.full && !w.edge ? t.width : 1, PathRt::kNever);
    uint32_t id = static_cast<uint32_t>(paths.size());
    paths.push_back(std::move(q));
    portPaths[t.port].push_back(id);
    for (const PathTerminal& source : sources) watch(source.port, Watch{Watch::PathSource, id, 0});
  }
}

}  // namespace vams::dig
