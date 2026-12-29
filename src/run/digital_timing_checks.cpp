// The digital simulator: system timing checks (IEEE 1364-2005 clause 15). They are bound here and run on the state
// machines of sim/timing_check.h: the simulator feeds them the transitions of their signals and toggles the notifier
// on a violation (15.5); the violation itself is reported on standard error.
#include <cmath>
#include <utility>

#include "digital_sim.h"

namespace vams::dig {

const Sim::CheckForm* Sim::checkForm(std::string_view name) {
  using K = sim::TimingCheckKind;
  static constexpr CheckForm kForms[] = {
      {"$setup", K::Setup, 3, 4, true, 1, false},        {"$hold", K::Hold, 3, 4, true, 1, false},
      {"$setuphold", K::Setuphold, 4, 9, true, 2, true}, {"$recovery", K::Recovery, 3, 4, true, 1, false},
      {"$removal", K::Removal, 3, 4, true, 1, false},    {"$recrem", K::Recrem, 4, 9, true, 2, true},
      {"$skew", K::Skew, 3, 4, true, 1, false},          {"$timeskew", K::Timeskew, 3, 6, true, 1, false},
      {"$fullskew", K::Fullskew, 4, 7, true, 2, false},  {"$period", K::Period, 2, 3, false, 1, false},
      {"$width", K::Width, 2, 4, false, 1, false},       {"$nochange", K::Nochange, 4, 5, true, 2, false},
  };
  auto f = std::ranges::find(kForms, name, &CheckForm::name);
  return f == std::end(kForms) ? nullptr : f;
}

// A condition of 15.6: `sig`, `~sig`, `sig op constant` with op one of == != === !==, or any
// expression (its least significant bit).
TimingCond Sim::timingCondition(uint32_t scope, uint32_t node) {
  TimingCond c;
  c.text = conditionText(node);
  c.full = bindCondition(scope, node);
  uint32_t n = unwrap(node);
  uint32_t sigNode = n;
  if (kind(n) == NodeKind::Unary &&
      (tokKind(ast.mainToken(NodeId(n))) == TK::Tilde || tokKind(ast.mainToken(NodeId(n))) == TK::Bang))
    sigNode = ast.lhs(NodeId(n));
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

// `edge [01, 0x]`: the transitions it lists (15.4). False: reported.
bool Sim::edgeList(uint32_t node, sim::EdgeSet& edges) {
  edges = 0;
  std::string pair;
  for (uint32_t t = ast.lhs(NodeId(node)); t <= ast.rhs(NodeId(node)); ++t) {
    if (tokText(t) == ",") {
      pair.clear();
      continue;
    }
    pair += tokText(t);
    if (pair.size() < 2) continue;
    sim::EdgeSet e = pair.size() == 2 ? sim::edgeDescriptor(pair[0], pair[1]) : 0;
    if (!e) {
      err(DiagId::DigNotAllowed, node)
          .arg("the edge descriptor `" + pair + "`")
          .arg(pair.size() == 2
                   ? "in a timing check: a descriptor is two different values of 0, 1, x and z (IEEE 1364-2005 15.4)"
                   : "in a timing check: a descriptor is two characters (IEEE 1364-2005 15.4)");
      return false;
    }
    edges |= e;
  }
  return true;
}

// One terminal of a timing check: its expression, edges and `&&&` condition.
bool Sim::timingTerminal(uint32_t scope, uint32_t node, uint32_t& expr, sim::EdgeSet& edges, TimingCond& cond,
                         bool& edged) {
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
        if (m == TK::KwPosedge)
          edges = sim::kPosedge;
        else if (m == TK::KwNegedge)
          edges = sim::kNegedge;
        else
          edges = sim::kAnyEdge;  // `edge` alone: every transition; refined by its list
      } else if (k == NodeKind::EdgeList) {
        if (!edgeList(c, edges)) return false;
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

// A limit, threshold or offset: a constant expression in the module's time unit. False: reported.
bool Sim::timingLimit(uint32_t scope, uint32_t node, std::string_view check, const std::string& what,
                      bool allowNegative, int64_t& ticks) {
  auto refuse = [&](const char* why) {
    err(DiagId::DigBadCall, node).arg(check).arg(what + why);
    return false;
  };
  uint32_t v = unwrap(node);
  if (kind(v) == NodeKind::EmptyArg) return refuse(" is missing (IEEE 1364-2005 15.2, 15.3)");
  if (kind(v) == NodeKind::TimingEvent) return refuse(" is a constant expression, not an event (IEEE 1364-2005 15.1)");
  if (kind(v) == NodeKind::MinTypMax && tokKind(ast.firstToken(NodeId(v)) - 1) != TK::LParen)
    return refuse(": a min:typ:max expression is written in parentheses (IEEE 1364-2005 A.8.3)");
  Value cv;
  bool isSigned = false;
  if (!constValue(scope, v, cv, false, &isSigned)) return false;
  double d = cv.r;
  if (!cv.isReal) {
    int64_t i = 0;
    if (!lv::toInt64(cv.v, isSigned, i)) return refuse(" has no known value");
    d = static_cast<double>(i);
  }
  if (d < 0 && !allowNegative) return refuse(" cannot be negative (IEEE 1364-2005 15.2)");
  const int64_t size = static_cast<int64_t>(delayTicks(std::abs(d), scope));
  ticks = d < 0 ? -size : size;
  return true;
}

// The limits, which follow the events: args[at] is the first; afterwards the notifier. False: reported.
bool Sim::timingLimits(const CheckForm& form, const std::vector<uint32_t>& args, size_t& at, TimingCheckRt& rt,
                       sim::TimingCheckSpec& spec) {
  auto limit = [&](const char* what, bool allowNegative, int64_t& ticks) {
    return timingLimit(rt.scope, args[at], form.name, what, allowNegative, ticks);
  };
  auto clamped = [](int64_t v) {  // without negative timing checks a negative limit is taken as 0 (15.5.1)
    return static_cast<uint64_t>(std::max<int64_t>(v, 0));
  };
  if (form.kind == sim::TimingCheckKind::Nochange) {
    if (!limit("the start edge offset", true, rt.rawLimit)) return false;
    ++at;
    if (!limit("the end edge offset", true, rt.rawLimit2)) return false;
    ++at;
    spec.startOffset = rt.rawLimit;
    spec.endOffset = rt.rawLimit2;
    return true;
  }
  if (!limit(form.limits == 2 ? "the first limit" : "the limit", form.signedLimits, rt.rawLimit)) return false;
  spec.limit = clamped(rt.rawLimit);
  ++at;
  if (form.limits == 2) {
    if (!limit("the second limit", form.signedLimits, rt.rawLimit2)) return false;
    spec.limit2 = clamped(rt.rawLimit2);
    ++at;
  }
  rt.hasSigned = form.signedLimits;
  if (form.kind != sim::TimingCheckKind::Width) return true;
  const bool given = at < args.size() && kind(unwrap(args[at])) != NodeKind::EmptyArg;
  if (!given && at + 1 < args.size()) {
    err(DiagId::DigBadCall, args[at])
        .arg(form.name)
        .arg("the threshold cannot be left out when a notifier follows (IEEE 1364-2005 15.3.4)");
    return false;
  }
  int64_t threshold = 0;
  if (given && !limit("the threshold", false, threshold)) return false;
  spec.threshold = clamped(threshold);
  ++at;
  return true;
}

// The notifier: a variable (15.5). False: reported.
bool Sim::timingNotifier(uint32_t node, std::string_view check, TimingCheckRt& rt) {
  uint32_t n = unwrap(node);
  std::vector<PathComp> comps;
  flattenPath(n, comps);
  size_t used = 0;
  Entity ent = comps.empty() ? Entity{} : resolvePath(rt.scope, comps, used, nullptr);
  const bool name = kind(n) == NodeKind::Ident || kind(n) == NodeKind::Index || kind(n) == NodeKind::Member;
  if (!name || ent.kind != Entity::Object || objects[ent.id].kind != ObjKind::Var) {
    err(DiagId::DigBadCall, n)
        .arg(check)
        .arg(name ? "the notifier is a reg (IEEE 1364-2005 15.5)"
                  : "the notifier is a reg, not an expression (IEEE 1364-2005 15.5)");
    return false;
  }
  rt.notifier = bindLval(rt.scope, n, false, true);
  return true;
}

// What follows the notifier from args[at]: the flags of $timeskew and $fullskew, the conditions and the delayed
// signals of $setuphold and $recrem.
void Sim::timingOptions(const CheckForm& form, const std::vector<uint32_t>& args, size_t at, TimingCheckRt& rt,
                        sim::TimingCheckSpec& spec) {
  auto given = [&](size_t i) {
    return i < args.size() && kind(unwrap(args[i])) != NodeKind::EmptyArg;
  };
  if (form.kind == sim::TimingCheckKind::Timeskew || form.kind == sim::TimingCheckKind::Fullskew) {
    int64_t v = 0;
    if (given(at) && constInt(rt.scope, args[at], v, "the event_based_flag")) spec.eventBased = v != 0;
    if (given(at + 1) && constInt(rt.scope, args[at + 1], v, "the remain_active_flag")) spec.remainActive = v != 0;
    return;
  }
  if (!form.signedLimits) return;
  if (given(at)) rt.stampCond = timingCondition(rt.scope, args[at]);
  if (given(at + 1)) rt.checkCond = timingCondition(rt.scope, args[at + 1]);
  // Without negative timing checks the delayed copies follow the signals themselves (15.5.1).
  for (size_t k = 0; k < 2; ++k) {
    if (!given(at + 2 + k)) continue;
    const uint32_t arg = args[at + 2 + k], source = k == 0 ? rt.refExpr : rt.dataExpr;
    const bool saved = std::exchange(implicitNetsAllowed, true);
    uint32_t copy = bindLval(rt.scope, unwrap(arg), true, false);
    implicitNetsAllowed = saved;
    if (lvals[copy].obj == kNone32) continue;
    makeContAssign(rt.scope, copy, fixWidth(source, std::max(lvals[copy].width, exprs[source].width), false), arg);
  }
}

// The reference and the data event, and what the check asks of their edges. False: reported.
bool Sim::timingEvents(const CheckForm& form, const std::vector<uint32_t>& args, TimingCheckRt& rt,
                       sim::TimingCheckSpec& spec) {
  using K = sim::TimingCheckKind;
  auto event = [&](uint32_t arg, const char* missing, uint32_t& expr, sim::EdgeSet& edges, TimingCond& cond,
                   bool& edged) {
    if (kind(arg) != NodeKind::EmptyArg) return timingTerminal(rt.scope, arg, expr, edges, cond, edged);
    err(DiagId::DigBadCall, rt.node).arg(form.name).arg(missing);
    return false;
  };
  // $setup names the data event first (15.2.1); every other check the reference event.
  const size_t ref = form.kind == K::Setup ? 1 : 0;
  bool edged = false, dataEdged = false;
  if (!event(args[ref], "the reference event is missing (IEEE 1364-2005 15.2)", rt.refExpr, spec.refEdges, rt.refCond,
             edged))
    return false;
  if (form.hasData && !event(args[1 - ref], "the data event is missing (IEEE 1364-2005 15.2)", rt.dataExpr,
                             spec.dataEdges, rt.dataCond, dataEdged))
    return false;
  if ((form.kind == K::Period || form.kind == K::Width) && !edged) {
    err(DiagId::DigNotAllowed, args[0])
        .arg("a reference event without an edge")
        .arg("in `" + std::string(form.name) + "`: it is edge-triggered (IEEE 1364-2005 15.3.4, 15.3.5)");
    return false;
  }
  if (form.kind == K::Nochange && spec.refEdges != sim::kPosedge && spec.refEdges != sim::kNegedge) {
    err(DiagId::DigNotAllowed, args[0])
        .arg("this reference event")
        .arg("in `$nochange`: it is a posedge or a negedge (IEEE 1364-2005 15.3.6)");
    return false;
  }
  return true;
}

void Sim::bindTimingCheck(uint32_t scope, uint32_t node) {
  std::string name(tokText(ast.mainToken(NodeId(node))));
  const CheckForm* form = checkForm(name);
  if (!form) {
    err(DiagId::DigNotAllowed, node)
        .arg("`" + name + "`")
        .arg("in a specify block: it is not a timing check (IEEE 1364-2005 15.1)");
    return;
  }
  std::vector<uint32_t> args(ast.list(NodeId(node)).begin(), ast.list(NodeId(node)).end());
  // Trailing blank arguments are omitted ones.
  while (args.size() > form->minArgs && kind(args.back()) == NodeKind::EmptyArg) args.pop_back();
  if (args.size() < form->minArgs || args.size() > form->maxArgs) {
    err(DiagId::DigBadCall, node)
        .arg(name)
        .arg("it takes " + std::to_string(form->minArgs) + " to " + std::to_string(form->maxArgs) +
             " arguments (IEEE 1364-2005 15.2, 15.3)");
    return;
  }
  TimingCheckRt rt;
  rt.scope = scope;
  rt.node = node;
  rt.name = name;
  sim::TimingCheckSpec spec;
  spec.kind = form->kind;
  if (!timingEvents(*form, args, rt, spec)) return;
  size_t at = form->hasData ? 2 : 1;
  if (!timingLimits(*form, args, at, rt, spec)) return;
  if (at < args.size() && kind(unwrap(args[at])) != NodeKind::EmptyArg && !timingNotifier(args[at], name, rt)) return;
  timingOptions(*form, args, at + 1, rt, spec);
  if (delayModeDropsChecks(scope)) return;  // Annex D.5, D.6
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

}  // namespace vams::dig
