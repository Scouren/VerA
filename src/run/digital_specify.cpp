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
  for (uint32_t child : ast.list(NodeId(node))) {
    uint32_t c = unwrap(child);
    if (kind(c) == NodeKind::TimingCheck) bindTimingCheck(scope, c);
  }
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
    ++at;
    if (form->limits == 2) {
      if (!limit(args[at], spec.limit2, form->signedLimits, "the second limit")) return;
      ++at;
    }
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
  if (transition(t.refExpr, t.lastRef, t.seenRef, from, to)) {
    bool c = cond(t.refCond) && cond(t.checkCond);
    violation = t.check.reference(now, from, to, c) || violation;
  }
  if (t.dataExpr != kNone32 && transition(t.dataExpr, t.lastData, t.seenData, from, to)) {
    bool c = cond(t.dataCond) && cond(t.stampCond);
    violation = t.check.data(now, from, to, c) || violation;
  }
  if (violation) timingViolation(id);
  armTimingTimer(id);
  curScope = savedScope;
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
