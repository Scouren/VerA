// The digital simulator: specify blocks (IEEE 1364-2005 clauses 14 and 15). System timing
// checks are bound here and run on the state machines of sim/timing_check.h: the
// simulator feeds them the transitions of their signals and toggles the notifier on a
// violation (15.5); the violation itself is reported on standard error.
#include "digital_sim.h"

namespace vams::dig {

namespace {
struct CheckForm {
  std::string_view name;
  sim::TimingCheckKind kind;
  uint8_t minArgs, maxArgs;
  bool hasData;        // the second argument is a data event
  uint8_t limits;      // how many limits follow the events
  bool signedLimits;   // limits may be negative ($setuphold, $recrem: 15.5.1)
};
constexpr CheckForm kForms[] = {
    {"$setup", sim::TimingCheckKind::Setup, 3, 4, true, 1, false},
    {"$hold", sim::TimingCheckKind::Hold, 3, 4, true, 1, false},
    {"$setuphold", sim::TimingCheckKind::Setuphold, 4, 9, true, 2, true},
    {"$recovery", sim::TimingCheckKind::Recovery, 3, 4, true, 1, false},
    {"$removal", sim::TimingCheckKind::Removal, 3, 4, true, 1, false},
    {"$recrem", sim::TimingCheckKind::Recrem, 4, 9, true, 2, true},
    {"$skew", sim::TimingCheckKind::Skew, 3, 4, true, 1, false},
    {"$timeskew", sim::TimingCheckKind::Timeskew, 3, 6, true, 1, false},
    {"$fullskew", sim::TimingCheckKind::Fullskew, 4, 7, true, 2, false},
    {"$period", sim::TimingCheckKind::Period, 2, 3, false, 1, false},
    {"$width", sim::TimingCheckKind::Width, 2, 4, false, 1, false},
    {"$nochange", sim::TimingCheckKind::Nochange, 4, 5, true, 2, false},
};
}  // namespace

void Sim::bindSpecify(uint32_t scope, uint32_t node) {
  if (scopes[scope].kind != ScopeKind::Module) {
    err(DiagId::DigNotAllowed, node).arg("a specify block").arg("inside a generate block (IEEE 1364-2005 14.1)");
    return;
  }
  size_t firstPath = paths.size(), firstCheck = timingChecks.size();
  for (uint32_t child : ast.list(NodeId(node))) {
    uint32_t c = unwrap(child);
    if (kind(c) == NodeKind::TimingCheck) bindTimingCheck(scope, c);
    else if (kind(c) == NodeKind::PathDecl) bindPath(scope, c, 0, false);
    else if (kind(c) == NodeKind::PathCond) bindPath(scope, unwrap(ast.rhs(NodeId(c))), ast.lhs(NodeId(c)), ast.lhs(NodeId(c)) == 0);
  }
  pathPulseLimits(scope, node, firstPath);
  if (options.negativeTiming) negativeTimingDelays(firstCheck);
  // 14.2.4.4: an ifnone path and an unconditional path for the same module path is illegal.
  for (size_t i = firstPath; i < paths.size(); ++i)
    for (size_t k = firstPath; k < paths.size(); ++k)
      if (paths[i].ifnone && paths[k].cond == kNone32 && !paths[k].ifnone && !paths[k].edgeSensitive && paths[i].dst == paths[k].dst && paths[i].srcs == paths[k].srcs)
        err(DiagId::DigNotAllowed, paths[i].scope == scope ? node : node).arg("an ifnone path").arg("beside an unconditional path for the same module path (IEEE 1364-2005 14.2.4.4)");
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
        if (k == TK::KwPulsestyleOnevent) ps.onDetect = false;
        else if (k == TK::KwPulsestyleOndetect) ps.onDetect = true;
        else if (k == TK::KwShowcancelled) ps.showCancelled = true;
        else if (k == TK::KwNoshowcancelled) ps.showCancelled = false;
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
    if (best) p.hasLimits = true, p.reject = best->reject, p.error = std::max(best->reject, best->error);
  }
}

// Table 14-1: the operators of a state-dependent path condition.
void Sim::checkPathCondition(uint32_t n) {
  n = unwrap(n);
  switch (kind(n)) {
    case NodeKind::Unary: {
      TK op = tokKind(ast.mainToken(NodeId(n)));
      if (op != TK::Tilde && op != TK::Bang && op != TK::Amp && op != TK::TildeAmp && op != TK::Pipe && op != TK::TildePipe && op != TK::Caret &&
          op != TK::TildeCaret && op != TK::CaretTilde) {
        err(DiagId::DigNotAllowed, n).arg("the operator `" + std::string(tokText(ast.mainToken(NodeId(n)))) + "`").arg("in a module path condition (IEEE 1364-2005 Table 14-1)");
        return;
      }
      checkPathCondition(ast.lhs(NodeId(n)));
      return;
    }
    case NodeKind::Binary: {
      TK op = tokKind(ast.mainToken(NodeId(n)));
      if (op != TK::Amp && op != TK::Pipe && op != TK::Caret && op != TK::TildeCaret && op != TK::CaretTilde && op != TK::EqEq && op != TK::NotEq &&
          op != TK::CaseEq && op != TK::CaseNe && op != TK::AndAnd && op != TK::OrOr) {
        err(DiagId::DigNotAllowed, n).arg("the operator `" + std::string(tokText(ast.mainToken(NodeId(n)))) + "`").arg("in a module path condition (IEEE 1364-2005 Table 14-1)");
        return;
      }
      checkPathCondition(ast.lhs(NodeId(n)));
      checkPathCondition(ast.rhs(NodeId(n)));
      return;
    }
    default:
      return;
  }
}

// A module path (14.2): ( [edge] inputs [polarity] =>|*> outputs ) = delays.
// The 12 transition delays (Table 14-2, 14-3) from 1, 2, 3, 6 or 12 values.
void Sim::spreadDelays(const std::vector<uint64_t>& v, uint64_t out[12]) {
  size_t n = v.size();
  uint64_t t01, t10, t0z, tz1, t1z, tz0;
  switch (n) {
    case 1: t01 = t10 = t0z = tz1 = t1z = tz0 = v[0]; break;
    case 2: t01 = t0z = tz1 = v[0], t10 = t1z = tz0 = v[1]; break;
    case 3: t01 = tz1 = v[0], t10 = tz0 = v[1], t0z = t1z = v[2]; break;
    default: t01 = v[0], t10 = v[1], t0z = v[2], tz1 = v[3], t1z = v[4], tz0 = v[5]; break;
  }
  uint64_t d12[12] = {t01, t10, t0z, tz1, t1z, tz0, std::min(t01, t0z), std::max(t01, tz1), std::min(t10, t1z), std::max(t10, tz0), std::max(t1z, t0z), std::min(tz1, tz0)};
  if (n == 12)
    for (int i = 0; i < 12; ++i) d12[i] = v[i];
  for (int i = 0; i < 12; ++i) out[i] = d12[i];
}

// A module path's delays from its Delay node, evaluated now (a LABEL of SDF re-evaluates them).
bool Sim::pathDelayValues(uint32_t scope, uint32_t delayNode, uint64_t out[12]) {
  std::vector<uint64_t> v;
  for (uint32_t d : ast.list(NodeId(delayNode))) {
    Value cv;
    uint32_t e = unwrap(d);
    if (kind(e) == NodeKind::MinTypMax) e = ast.extra[ast.rhs(NodeId(e))];
    if (!constValue(scope, e, cv)) return false;
    double x = cv.isReal ? cv.r : lv::toReal(cv.v, false);
    v.push_back(delayTicks(x, scope));
  }
  if (v.empty()) return false;
  spreadDelays(v, out);
  return true;
}

void Sim::bindPath(uint32_t scope, uint32_t node, uint32_t cond, bool ifnone) {
  if (kind(node) != NodeKind::PathDecl) return;
  bool full = tokKind(ast.mainToken(NodeId(node))) == TK::StarGt;
  std::vector<uint32_t> terms;
  uint32_t edge = 0, polarityBefore = 0, dataSource = 0, delayNode = 0;
  bool seenOutputs = false;
  for (uint32_t c : ast.list(NodeId(node))) {
    switch (kind(c)) {
      case NodeKind::PathTerms: terms.push_back(c); seenOutputs = terms.size() == 2; break;
      case NodeKind::Modifier: {
        TK m = tokKind(ast.mainToken(NodeId(c)));
        if (m == TK::KwPosedge || m == TK::KwNegedge) edge = m == TK::KwPosedge ? 1 : 2;
        else if (!seenOutputs) polarityBefore = c;
        break;
      }
      case NodeKind::Delay: delayNode = c; break;
      default:
        if (terms.size() == 2) dataSource = c;
        break;
    }
  }
  if (terms.size() != 2 || !delayNode) return;
  if (dataSource && polarityBefore) {
    err(DiagId::DigNotAllowed, polarityBefore).arg("a polarity before the arrow").arg("in an edge-sensitive path: it follows the destination (IEEE 1364-2005 14.2.3)");
    return;
  }
  if (ifnone && (edge || dataSource)) {
    err(DiagId::DigNotAllowed, node).arg("ifnone").arg("on an edge-sensitive path: it names a simple module path (IEEE 1364-2005 14.2.4.4)");
    return;
  }
  if (cond) checkPathCondition(cond);
  std::span<const uint32_t> ins = ast.list(NodeId(terms[0])), outs = ast.list(NodeId(terms[1]));
  if (!full && (ins.size() != 1 || outs.size() != 1)) {
    err(DiagId::DigNotAllowed, node).arg("a list of terminals").arg("in a parallel path: it connects one source to one destination (IEEE 1364-2005 14.2.2)");
    return;
  }
  // Terminals: ports of the module, inputs (or inouts) as sources, outputs (or inouts) as destinations (14.2.1).
  auto terminal = [&](uint32_t t, bool source, uint32_t& obj, uint32_t& width) -> bool {
    std::vector<PathComp> comps;
    flattenPath(unwrap(kind(unwrap(t)) == NodeKind::RangeSelect ? ast.lhs(NodeId(unwrap(t))) : t), comps);
    if (comps.empty() || comps[0].isIndex) return false;
    Entity e = lookupLexical(scope, tokSym(comps[0].tok), nullptr);
    if (e.kind != Entity::Object || !objects[e.id].isPort) {
      err(DiagId::DigNotAllowed, t).arg("`" + std::string(tokText(comps[0].tok)) + "`").arg(source ? "as a module path source: it is an input or inout port (IEEE 1364-2005 14.2.1)" : "as a module path destination: it is an output or inout port (IEEE 1364-2005 14.2.1)");
      return false;
    }
    PortDir d = objects[e.id].dir;
    if (source ? d == PortDir::Output : d == PortDir::Input) {
      err(DiagId::DigNotAllowed, t).arg("`" + std::string(tokText(comps[0].tok)) + "`").arg(source ? "as a module path source: it is an input or inout port, not an output (IEEE 1364-2005 14.2.1)" : "as a module path destination: it is an output or inout port, not an input (IEEE 1364-2005 14.2.1)");
      return false;
    }
    obj = e.id;
    uint32_t ex = bindSelf(scope, t, false);
    width = exprs[ex].width;
    return true;
  };
  PathRt p;
  p.scope = scope;
  p.ifnone = ifnone;
  p.edge = static_cast<uint8_t>(edge);
  std::vector<uint32_t> inW, outW, outObjs;
  for (uint32_t t : ins) {
    uint32_t o = 0, w = 0;
    if (!terminal(t, true, o, w)) return;
    p.srcs.push_back(o);
    uint32_t ex = bindSelf(scope, t, false);
    p.srcExprs.push_back(exprs[ex].isReal() ? ex : finish(ex));
    inW.push_back(w);
  }
  for (uint32_t t : outs) {
    uint32_t o = 0, w = 0;
    if (!terminal(t, false, o, w)) return;
    outObjs.push_back(o);
    outW.push_back(w);
  }
  if (!full && inW[0] != outW[0]) {
    err(DiagId::DigNotAllowed, node).arg("a parallel path between terminals of different sizes").arg("(IEEE 1364-2005 14.2.2: they have the same number of bits)");
    return;
  }
  if (dataSource && !full && outW[0] != 1 && edge) {
    // `(posedge clk => (q : data))`: q is a vector, a full connection is needed.
    err(DiagId::DigNotAllowed, node).arg("a vector destination").arg("in a parallel edge-sensitive path (IEEE 1364-2005 14.2.3)");
    return;
  }
  // The delays: 1, 2, 3, 6 or 12 constant values (14.3.1).
  std::span<const uint32_t> ds = ast.list(NodeId(delayNode));
  size_t n = ds.size();
  if (n != 1 && n != 2 && n != 3 && n != 6 && n != 12) {
    err(DiagId::DigNotAllowed, delayNode).arg(std::to_string(n) + " delay values").arg("on a module path: it takes 1, 2, 3, 6 or 12 (IEEE 1364-2005 14.3.1)");
    return;
  }
  p.delayNode = delayNode;
  p.node = node;   // VPI hook (src/run/digital_vpi.cpp: module path objects)
  p.condNode = cond;
  if (!pathDelayValues(scope, delayNode, p.delay)) return;
  if (cond) p.cond = bindCondition(scope, cond);
  p.edgeSensitive = edge || dataSource;
  // 14.2.4.3: state-dependent paths between the same ports reference them in the same way.
  if (cond) {
    auto text = [&](uint32_t t) {
      std::string s;
      for (uint32_t k = ast.firstToken(NodeId(t)); k <= ast.lastToken(NodeId(t)); ++k) s += tokText(k);
      return s;
    };
    std::string key, form;
    for (uint32_t i = 0; i < ins.size(); ++i) key += std::to_string(p.srcs[i]) + ",", form += text(ins[i]) + ",";
    key += ">";
    for (uint32_t i = 0; i < outs.size(); ++i) key += std::to_string(outObjs[i]) + ",", form += text(outs[i]) + ",";
    auto [ref, inserted] = pathPortRefs.emplace(key, form);
    if (!inserted && ref->second != form) {
      err(DiagId::DigNotAllowed, node).arg("this state-dependent path").arg("(IEEE 1364-2005 14.2.4.3: the paths between the same ports reference them in the same way)");
      return;
    }
  }
  for (uint32_t o : outObjs) {
    PathRt q = p;
    q.dst = o;
    q.srcLast.resize(q.srcExprs.size());
    uint32_t id = static_cast<uint32_t>(paths.size());
    paths.push_back(q);
    portPaths[o].push_back(id);
    for (uint32_t s : q.srcs) watch(s, Watch{Watch::PathSource, id, 0});
  }
}

void Sim::pathSourceChanged(uint32_t id) {
  PathRt& p = paths[id];
  curFrames = nullptr;
  for (size_t i = 0; i < p.srcExprs.size(); ++i) {
    LogicVec v = evalVec(p.srcExprs[i]);
    LogicVec old = p.srcLast[i].width() ? p.srcLast[i] : LogicVec::filled(v.width(), Bit::X);
    if (p.srcLast[i].width() && v == old) continue;
    p.srcLast[i] = v;
    if (p.edge) {
      Bit f = old.bit(0), t = v.bit(0);
      bool pos = (f == Bit::Zero && t != Bit::Zero) || (f != Bit::One && t == Bit::One);
      bool neg = (f == Bit::One && t != Bit::One) || (f != Bit::Zero && t == Bit::Zero);
      if (!(p.edge == 1 ? pos : neg)) continue;
    }
    p.srcTime = now;
    p.srcSeen = true;
  }
}

// 14.3.3: the active paths to `port` are those whose condition holds (an ifnone path
// only when no conditional path does) and whose source changed most recently; of them
// the smallest delay for this transition is taken. The change reaches the outside at
// the later of now and (that source change + the delay) (14.4).
bool Sim::pathDelay(uint32_t port, const LogicVec& from, const LogicVec& to, uint64_t& at, uint32_t* chosen, uint64_t* delay) {
  auto it = portPaths.find(port);
  if (it == portPaths.end()) return false;
  auto idx = [](Bit b) { return b == Bit::Zero ? 0 : b == Bit::One ? 1 : b == Bit::Z ? 2 : 3; };
  // The transition: of the least significant bit that changes.
  Bit f = Bit::X, t = Bit::X;
  for (uint32_t i = 0; i < to.width(); ++i)
    if (from.bit(i) != to.bit(i)) {
      f = from.bit(i), t = to.bit(i);
      break;
    }
  static const int kSlot[4][4] = {
      // to: 0  1  z  x
      {-1, 0, 2, 6},    // from 0
      {1, -1, 4, 8},    // from 1
      {5, 3, -1, 11},   // from z
      {9, 7, 10, -1},   // from x
  };
  int slot = kSlot[idx(f)][idx(t)];
  if (slot < 0) return false;
  std::vector<uint32_t> active;
  bool anyConditional = false;
  for (uint32_t id : it->second) {
    const PathRt& p = paths[id];
    if (p.ifnone) continue;
    if (p.cond != kNone32) {
      curScope = p.scope;
      Bit c = evalVec(p.cond).bit(0);
      if (c == Bit::Zero) continue;
      anyConditional = true;
    }
    active.push_back(id);
  }
  if (!anyConditional)
    for (uint32_t id : it->second)
      if (paths[id].ifnone) active.push_back(id);
  if (active.empty()) return false;
  uint64_t latest = 0;
  bool seen = false;
  for (uint32_t id : active)
    if (paths[id].srcSeen) latest = std::max(latest, paths[id].srcTime), seen = true;
  uint64_t best = UINT64_MAX, base = latest;
  for (uint32_t id : active) {
    const PathRt& p = paths[id];
    if (seen && (!p.srcSeen || p.srcTime != latest)) continue;
    if (p.delay[slot] < best && chosen) *chosen = id;
    best = std::min(best, p.delay[slot]);
  }
  if (best == UINT64_MAX) return false;
  if (delay) *delay = best;
  if (!seen) base = now;
  at = std::max(now, base + best);
  return true;
}

// One terminal of a timing check: its expression, edges and `&&&` condition.
// A condition of 15.6: `sig`, `~sig`, `sig op constant` with op one of == != === !==, or any
// expression (its least significant bit).
TimingCond Sim::timingCondition(uint32_t scope, uint32_t node) {
  TimingCond c;
  c.full = bindCondition(scope, node);
  uint32_t n = unwrap(node);
  uint32_t sigNode = n;
  if (kind(n) == NodeKind::Unary && (tokKind(ast.mainToken(NodeId(n))) == TK::Tilde || tokKind(ast.mainToken(NodeId(n))) == TK::Bang)) sigNode = ast.lhs(NodeId(n));
  else if (kind(n) == NodeKind::Binary) {
    TK op = tokKind(ast.mainToken(NodeId(n)));
    if (op == TK::EqEq || op == TK::NotEq || op == TK::CaseEq || op == TK::CaseNe) {
      sigNode = ast.lhs(NodeId(n));
      c.nondeterministic = op == TK::EqEq || op == TK::NotEq;
    }
  }
  uint32_t e = bindSelf(scope, sigNode, false);
  c.sig = exprs[e].isReal() ? kNone32 : finish(e);
  return c;
}

bool Sim::timingCondTrue(const TimingCond& c) {
  if (c.full == kNone32) return true;
  if (c.sig != kNone32) {
    Bit s = evalVec(c.sig).bit(0);
    if (s == Bit::X || s == Bit::Z) return c.nondeterministic;
  }
  if (exprs[c.full].isReal()) return evalReal(c.full) != 0.0;
  return evalVec(c.full).bit(0) == Bit::One;
}

bool Sim::timingTerminal(uint32_t scope, uint32_t node, uint32_t& expr, sim::EdgeSet& edges, TimingCond& cond, bool& edged) {
  edges = sim::kAnyEdge;
  cond = TimingCond{};
  edged = false;
  uint32_t n = unwrap(node);
  uint32_t terminal = n;
  if (kind(n) == NodeKind::TimingEvent) {
    terminal = 0;
    for (uint32_t c : ast.list(NodeId(n))) {
      NodeKind k = kind(c);
      if (k == NodeKind::Modifier) {
        TK m = tokKind(ast.mainToken(NodeId(c)));
        edged = true;
        if (m == TK::KwPosedge) edges = sim::kPosedge;
        else if (m == TK::KwNegedge) edges = sim::kNegedge;
        else edges = sim::kAnyEdge;   // `edge` alone: every transition; refined by its list
      } else if (k == NodeKind::EdgeList) {
        sim::EdgeSet set = 0;
        std::string pair;
        for (uint32_t t = ast.lhs(NodeId(c)); t <= ast.rhs(NodeId(c)); ++t) {
          std::string_view tx = tokText(t);
          if (tx == ",") {
            pair.clear();
            continue;
          }
          pair += tx;
          if (pair.size() == 2) {
            sim::EdgeSet e = sim::edgeDescriptor(pair[0], pair[1]);
            if (!e) {
              err(DiagId::DigNotAllowed, c).arg("the edge descriptor `" + pair + "`").arg("in a timing check: a descriptor is two different values of 0, 1, x and z (IEEE 1364-2005 15.4)");
              return false;
            }
            set |= e;
          } else if (pair.size() > 2) {
            err(DiagId::DigNotAllowed, c).arg("the edge descriptor `" + pair + "`").arg("in a timing check: a descriptor is two characters (IEEE 1364-2005 15.4)");
            return false;
          }
        }
        edges = set;
      } else if (terminal == 0) {
        terminal = c;
      } else {
        cond = timingCondition(scope, c);
      }
    }
  }
  if (terminal == 0) return false;
  uint32_t e = bindSelf(scope, terminal, false);
  if (exprs[e].isReal()) {
    err(DiagId::DigRealOperand, terminal).arg("timing check").label("a timing check terminal cannot be a real");
    return false;
  }
  expr = finish(e);
  return true;
}

void Sim::bindTimingCheck(uint32_t scope, uint32_t node) {
  std::string name(tokText(ast.mainToken(NodeId(node))));
  const CheckForm* form = nullptr;
  for (const CheckForm& f : kForms)
    if (f.name == name) form = &f;
  if (!form) {
    err(DiagId::DigNotAllowed, node).arg("`" + name + "`").arg("in a specify block: it is not a timing check (IEEE 1364-2005 15.1)");
    return;
  }
  std::vector<uint32_t> args;
  for (uint32_t c : ast.list(NodeId(node))) args.push_back(c);
  // Trailing blank arguments are omitted ones.
  while (!args.empty() && kind(args.back()) == NodeKind::EmptyArg && args.size() > form->minArgs) args.pop_back();
  if (args.size() < form->minArgs || args.size() > form->maxArgs) {
    err(DiagId::DigBadCall, node).arg(name).arg("it takes " + std::to_string(form->minArgs) + " to " + std::to_string(form->maxArgs) + " arguments (IEEE 1364-2005 15.2, 15.3)");
    return;
  }
  TimingCheckRt rt;
  rt.scope = scope;
  rt.node = node;
  sim::TimingCheckSpec spec;
  spec.kind = form->kind;
  bool edged = false, dataEdged = false;
  uint32_t ref = 0, data = kNone32;
  // $setup names the data event first (15.2.1); every other check the reference event.
  bool swap = form->kind == sim::TimingCheckKind::Setup;
  uint32_t refArg = swap ? args[1] : args[0], dataArg = swap ? args[0] : args[1];
  if (kind(refArg) == NodeKind::EmptyArg || !timingTerminal(scope, refArg, ref, spec.refEdges, rt.refCond, edged)) {
    if (kind(refArg) == NodeKind::EmptyArg) err(DiagId::DigBadCall, node).arg(name).arg("the reference event is missing (IEEE 1364-2005 15.2)");
    return;
  }
  rt.refExpr = ref;
  size_t at = 1;
  if (form->hasData) {
    if (kind(dataArg) == NodeKind::EmptyArg) {
      err(DiagId::DigBadCall, node).arg(name).arg("the data event is missing (IEEE 1364-2005 15.2)");
      return;
    }
    if (!timingTerminal(scope, dataArg, data, spec.dataEdges, rt.dataCond, dataEdged)) return;
    rt.dataExpr = data;
    at = 2;
  }
  if ((form->kind == sim::TimingCheckKind::Period || form->kind == sim::TimingCheckKind::Width) && !edged) {
    err(DiagId::DigNotAllowed, args[0]).arg("a reference event without an edge").arg("in `" + name + "`: it is edge-triggered (IEEE 1364-2005 15.3.4, 15.3.5)");
    return;
  }
  if (form->kind == sim::TimingCheckKind::Nochange && (spec.refEdges != sim::kPosedge && spec.refEdges != sim::kNegedge)) {
    err(DiagId::DigNotAllowed, args[0]).arg("this reference event").arg("in `$nochange`: it is a posedge or a negedge (IEEE 1364-2005 15.3.6)");
    return;
  }
  // The limits: constant expressions in the module's time unit.
  int64_t lastSigned = 0;
  auto limit = [&](uint32_t n, uint64_t& out, bool allowNegative, const char* what) -> bool {
    uint32_t v = unwrap(n);
    if (kind(v) == NodeKind::EmptyArg) {
      err(DiagId::DigBadCall, n).arg(name).arg(std::string(what) + " is missing (IEEE 1364-2005 15.2, 15.3)");
      return false;
    }
    if (kind(v) == NodeKind::TimingEvent) {
      err(DiagId::DigBadCall, n).arg(name).arg(std::string(what) + " is a constant expression, not an event (IEEE 1364-2005 15.1)");
      return false;
    }
    if (kind(v) == NodeKind::MinTypMax && tokKind(ast.firstToken(NodeId(v)) - 1) != TK::LParen) {
      err(DiagId::DigBadCall, n).arg(name).arg(std::string(what) + ": a min:typ:max expression is written in parentheses (IEEE 1364-2005 A.8.3)");
      return false;
    }
    Value cv;
    bool sgn = false;
    if (!constValue(scope, v, cv, false, &sgn)) return false;
    double d = 0;
    if (cv.isReal) {
      d = cv.r;
    } else {
      int64_t i = 0;
      if (!lv::toInt64(cv.v, sgn, i)) {
        err(DiagId::DigBadCall, n).arg(name).arg(std::string(what) + " has no known value");
        return false;
      }
      d = static_cast<double>(i);
    }
    lastSigned = d < 0 ? -static_cast<int64_t>(delayTicks(-d, scope)) : static_cast<int64_t>(delayTicks(d, scope));
    if (d < 0) {
      if (!allowNegative) {
        err(DiagId::DigBadCall, n).arg(name).arg(std::string(what) + " cannot be negative (IEEE 1364-2005 15.2)");
        return false;
      }
      d = 0;   // a negative limit without negative timing checks is taken as 0 (15.5.1)
    }
    out = delayTicks(d, scope);
    return true;
  };
  if (form->kind == sim::TimingCheckKind::Width) {
    if (!limit(args[at], spec.limit, false, "the limit")) return;
    if (at + 1 < args.size()) {
      if (kind(unwrap(args[at + 1])) == NodeKind::EmptyArg) {
        if (at + 2 < args.size()) {
          err(DiagId::DigBadCall, args[at + 1]).arg(name).arg("the threshold cannot be left out when a notifier follows (IEEE 1364-2005 15.3.4)");
          return;
        }
      } else if (!limit(args[at + 1], spec.threshold, false, "the threshold")) {
        return;
      }
    }
    at += 2;
  } else if (form->kind == sim::TimingCheckKind::Nochange) {
    int64_t s = 0, e = 0;
    if (!constInt(scope, args[at], s, "the start edge offset") || !constInt(scope, args[at + 1], e, "the end edge offset")) return;
    spec.startOffset = delayTicks(static_cast<double>(std::max<int64_t>(s, 0)), scope);
    spec.limit2 = delayTicks(static_cast<double>(std::max<int64_t>(e, 0)), scope);
    at += 2;
  } else {
    if (!limit(args[at], spec.limit, form->signedLimits, form->limits == 2 ? "the first limit" : "the limit")) return;
    rt.rawLimit = lastSigned;
    ++at;
    if (form->limits == 2) {
      if (!limit(args[at], spec.limit2, form->signedLimits, "the second limit")) return;
      rt.rawLimit2 = lastSigned;
      ++at;
    }
    rt.hasSigned = form->signedLimits && form->limits == 2;
  }
  // The notifier: a variable (15.5).
  if (at < args.size() && kind(unwrap(args[at])) != NodeKind::EmptyArg) {
    uint32_t n = unwrap(args[at]);
    std::vector<PathComp> comps;
    flattenPath(n, comps);
    size_t used = 0;
    Entity ent = comps.empty() ? Entity{} : resolvePath(scope, comps, used, nullptr);
    if (kind(n) != NodeKind::Ident && kind(n) != NodeKind::Index && kind(n) != NodeKind::Member) {
      err(DiagId::DigBadCall, n).arg(name).arg("the notifier is a reg, not an expression (IEEE 1364-2005 15.5)");
      return;
    }
    if (ent.kind != Entity::Object || objects[ent.id].kind != ObjKind::Var) {
      err(DiagId::DigBadCall, n).arg(name).arg("the notifier is a reg (IEEE 1364-2005 15.5)");
      return;
    }
    rt.notifier = bindLval(scope, n, false, true);
  }
  ++at;
  // $timeskew / $fullskew flags; $setuphold / $recrem conditions and delayed signals.
  if (form->kind == sim::TimingCheckKind::Timeskew || form->kind == sim::TimingCheckKind::Fullskew) {
    int64_t v = 0;
    if (at < args.size() && kind(unwrap(args[at])) != NodeKind::EmptyArg && constInt(scope, args[at], v, "the event_based_flag")) spec.eventBased = v != 0;
    ++at;
    if (at < args.size() && kind(unwrap(args[at])) != NodeKind::EmptyArg && constInt(scope, args[at], v, "the remain_active_flag")) spec.remainActive = v != 0;
  } else if (form->kind == sim::TimingCheckKind::Setuphold || form->kind == sim::TimingCheckKind::Recrem) {
    if (at < args.size() && kind(unwrap(args[at])) != NodeKind::EmptyArg) rt.stampCond = timingCondition(scope, args[at]);
    ++at;
    if (at < args.size() && kind(unwrap(args[at])) != NodeKind::EmptyArg) rt.checkCond = timingCondition(scope, args[at]);
    ++at;
    // Delayed copies of the signals: without negative timing checks they follow the
    // signals themselves (15.5.1).
    for (int k = 0; k < 2; ++k, ++at) {
      if (at >= args.size() || kind(unwrap(args[at])) == NodeKind::EmptyArg) continue;
      uint32_t src = k == 0 ? ref : data;
      bool saved = implicitNetsAllowed;
      implicitNetsAllowed = true;
      uint32_t l = bindLval(scope, unwrap(args[at]), true, false);
      implicitNetsAllowed = saved;
      if (lvals[l].obj == kNone32) continue;
      makeContAssign(scope, l, fixWidth(src, std::max(lvals[l].width, exprs[src].width), false), args[at]);
    }
  }
  rt.check = sim::TimingCheck(spec);
  uint32_t id = static_cast<uint32_t>(timingChecks.size());
  std::vector<uint32_t> refObjs, dataObjs;
  collectReads(rt.refExpr, refObjs);
  if (rt.dataExpr != kNone32) collectReads(rt.dataExpr, dataObjs);
  if (!refObjs.empty()) rt.refSig = refObjs[0];
  if (!dataObjs.empty()) rt.dataSig = dataObjs[0];
  timingChecks.push_back(std::move(rt));
  for (uint32_t o : refObjs) watch(o, Watch{Watch::Timing, id, 0});
  for (uint32_t o : dataObjs) watch(o, Watch{Watch::Timing, id, 1});
}

// A signal of a timing check changed: tell the check about the transition.
void Sim::timingEvent(uint32_t id) {
  TimingCheckRt& t = timingChecks[id];
  uint32_t savedScope = curScope;
  curScope = t.scope;
  curFrames = nullptr;
  auto cond = [&](const TimingCond& c) { return timingCondTrue(c); };
  // The transition of a terminal: a scalar's bit; any change of a vector is one
  // transition (15.7), its edge read from the least significant bit.
  auto transition = [&](uint32_t expr, LogicVec& last, bool& seen, Bit& from, Bit& to) -> bool {
    LogicVec v = evalVec(expr);
    LogicVec old = seen ? last : LogicVec::filled(v.width(), Bit::X);
    if (seen && v == last) return false;
    seen = true;
    last = v;
    auto norm = [](Bit b) { return b == Bit::Z ? Bit::X : b; };
    from = norm(old.bit(0));
    to = norm(v.bit(0));
    if (from != to) return true;
    if (v.width() == 1 || v == old) return false;
    from = Bit::Zero, to = Bit::One;   // a vector changed in another bit
    return true;
  };
  bool violation = false;
  Bit from, to;
  // The reference and the data signal may be the same ($width, $period): both see it.
  // A negative timing check reads delayed copies of its signals (15.5.1): their
  // transitions reach it later.
  auto later = [&](bool data, Bit f, Bit to2, bool c, uint64_t d) {
    Event ev;
    ev.kind = Event::TimingDelayed;
    ev.a = id;
    ev.b = data ? 1 : 0;
    ev.lo = static_cast<int64_t>(static_cast<uint32_t>(f) * 4 + static_cast<uint32_t>(to2));
    ev.width = c ? 1 : 0;
    schedule(now + d, std::move(ev), 0);
  };
  if (transition(t.refExpr, t.lastRef, t.seenRef, from, to)) {
    bool c = cond(t.refCond) && cond(t.checkCond);
    if (t.refDelay) later(false, from, to, c, t.refDelay);
    else violation = t.check.reference(now, from, to, c) || violation;
  }
  if (t.dataExpr != kNone32 && transition(t.dataExpr, t.lastData, t.seenData, from, to)) {
    bool c = cond(t.dataCond) && cond(t.stampCond);
    if (t.dataDelay) later(true, from, to, c, t.dataDelay);
    else violation = t.check.data(now, from, to, c) || violation;
  }
  if (violation) timingViolation(id);
  armTimingTimer(id);
  curScope = savedScope;
}

void Sim::timingTransition(uint32_t id, bool data, Bit from, Bit to, bool cond) {
  TimingCheckRt& t = timingChecks[id];
  uint32_t savedScope = curScope;
  curScope = t.scope;
  bool violation = data ? t.check.data(now, from, to, cond) : t.check.reference(now, from, to, cond);
  if (violation) timingViolation(id);
  armTimingTimer(id);
  curScope = savedScope;
}

// 15.5.1: with negative limits, each signal of the module's $setuphold and $recrem checks
// gets one delayed copy, delayed so that every check's limits, adjusted by the delays,
// are not negative. The window around the reference (setup or removal before it, hold or
// recovery after it) is unchanged; only the moment the check sees it moves.
void Sim::negativeTimingDelays(size_t firstCheck) {
  bool any = false;
  for (size_t i = firstCheck; i < timingChecks.size(); ++i)
    any = any || (timingChecks[i].hasSigned && (timingChecks[i].rawLimit < 0 || timingChecks[i].rawLimit2 < 0));
  if (!any) return;
  std::unordered_map<uint32_t, int64_t> delay;
  auto before = [](const TimingCheckRt& t) { return t.check.spec().kind == sim::TimingCheckKind::Setuphold ? t.rawLimit : t.rawLimit2; };
  auto after = [](const TimingCheckRt& t) { return t.check.spec().kind == sim::TimingCheckKind::Setuphold ? t.rawLimit2 : t.rawLimit; };
  for (int round = 0; round < 64; ++round) {
    bool changed = false;
    for (size_t i = firstCheck; i < timingChecks.size(); ++i) {
      const TimingCheckRt& t = timingChecks[i];
      if (!t.hasSigned || t.refSig == kNone32 || t.dataSig == kNone32) continue;
      int64_t& dr = delay[t.refSig];
      int64_t& dd = delay[t.dataSig];
      if (before(t) + dr - dd < 0) dr = dd - before(t), changed = true;
      if (after(t) - dr + dd < 0) dd = dr - after(t), changed = true;
    }
    if (!changed) break;
  }
  for (size_t i = firstCheck; i < timingChecks.size(); ++i) {
    TimingCheckRt& t = timingChecks[i];
    if (!t.hasSigned || t.refSig == kNone32 || t.dataSig == kNone32) continue;
    int64_t dr = delay[t.refSig], dd = delay[t.dataSig];
    int64_t b = before(t) + dr - dd, a = after(t) - dr + dd;
    if (b < 0 || a < 0) continue;   // no consistent delays: the limits stay as clamped
    sim::TimingCheckSpec spec = t.check.spec();
    bool setuphold = spec.kind == sim::TimingCheckKind::Setuphold;
    (setuphold ? spec.limit : spec.limit2) = static_cast<uint64_t>(b);
    (setuphold ? spec.limit2 : spec.limit) = static_cast<uint64_t>(a);
    spec.openAtReference = (b == 0 || a == 0) && (dr != 0 || dd != 0);
    t.check = sim::TimingCheck(spec);
    t.refDelay = static_cast<uint64_t>(std::max<int64_t>(dr, 0));
    t.dataDelay = static_cast<uint64_t>(std::max<int64_t>(dd, 0));
  }
}

void Sim::armTimingTimer(uint32_t id) {
  TimingCheckRt& t = timingChecks[id];
  uint64_t d = t.check.deadline();
  if (d == sim::TimingCheck::kNever || d == t.timerAt) return;
  t.timerAt = d;
  Event ev;
  ev.kind = Event::TimingTimer;
  ev.a = id;
  ev.gen = ++t.timerGen;
  schedule(d, std::move(ev), 0);
}

void Sim::timingTimer(uint32_t id, uint64_t gen) {
  TimingCheckRt& t = timingChecks[id];
  if (gen != t.timerGen) return;
  t.timerAt = sim::TimingCheck::kNever;
  if (t.check.expire(now)) timingViolation(id);
  armTimingTimer(id);
}

void Sim::timingViolation(uint32_t id) {
  TimingCheckRt& t = timingChecks[id];
  if (vpi) vpiTchkViolation(id);
  runTimeWarning(t.node, "timing violation of `" + std::string(tokText(ast.mainToken(NodeId(t.node)))) + "` in " + scopes[t.scope].path + " at time " + std::to_string(now));
  if (t.notifier == kNone32) return;
  // The notifier toggles (15.5, Table 15-13).
  std::vector<ResolvedLval> r;
  resolveLval(t.notifier, r);
  if (r.empty() || !r[0].valid) return;
  Bit cur = objVal(r[0].obj, r[0].elem).bit(static_cast<uint32_t>(r[0].lo));
  Value v;
  v.v = LogicVec::fromBit(sim::notifierToggle(cur));
  assign(t.notifier, v);
}

}  // namespace vams::dig
