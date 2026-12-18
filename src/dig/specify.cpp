// Specify blocks at run time (IEEE 1364-2005 clauses 14 and 15): module path delays and
// the system timing checks on the state machines of sim/timing_check.h. Binding is in
// src/run/digital_specify.cpp.
#include <algorithm>

#include "vams/dig/kernel.h"

namespace vams::dig {

// A module path (14.2): ( [edge] inputs [polarity] =>|*> outputs ) = delays.
// The 12 transition delays (Table 14-2, 14-3) from 1, 2, 3, 6 or 12 values.
void Kernel::spreadDelays(const std::vector<uint64_t>& v, uint64_t out[12]) {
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

// A module path's delays from its delay expressions, evaluated now: the parameters they
// read as they are now (an SDF LABEL changes a specparam, 16.2.4).
bool Kernel::pathDelayValues(PathRt& p) {
  for (auto [expr, param] : paramConsts) {
    const Param& pr = params[param];
    const Expr& e = exprs[expr];
    if (e.op == EOp::RealConst) realConsts[e.a] = pr.isReal ? pr.real : lv::toReal(pr.value, pr.isSigned);
    else if (e.op == EOp::Const) consts[e.a] = pr.isReal ? lv::fromReal(pr.real, consts[e.a].width()) : lv::resize(pr.value, consts[e.a].width(), pr.isSigned);
  }
  std::vector<uint64_t> v;
  for (uint32_t e : p.delayExprs) {
    Value cv = eval(e);
    if (!cv.isReal && cv.v.hasUnknown()) return false;
    double x = cv.isReal ? cv.r : lv::toReal(cv.v, false);
    v.push_back(delayTicks(x, p.scope));
  }
  if (v.empty()) return false;
  spreadDelays(v, p.delay);
  return true;
}

void Kernel::pathSourceChanged(uint32_t id) {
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
bool Kernel::pathDelay(uint32_t port, const LogicVec& from, const LogicVec& to, uint64_t& at, uint32_t* chosen, uint64_t* delay) {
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

bool Kernel::timingCondTrue(const TimingCond& c) {
  if (c.full == kNone32) return true;
  if (c.sig != kNone32) {
    Bit s = evalVec(c.sig).bit(0);
    if (s == Bit::X || s == Bit::Z) return c.nondeterministic;
  }
  if (exprs[c.full].isReal()) return evalReal(c.full) != 0.0;
  return evalVec(c.full).bit(0) == Bit::One;
}

// A signal of a timing check changed: tell the check about the transition.
void Kernel::timingEvent(uint32_t id) {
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

void Kernel::timingTransition(uint32_t id, bool data, Bit from, Bit to, bool cond) {
  TimingCheckRt& t = timingChecks[id];
  uint32_t savedScope = curScope;
  curScope = t.scope;
  bool violation = data ? t.check.data(now, from, to, cond) : t.check.reference(now, from, to, cond);
  if (violation) timingViolation(id);
  armTimingTimer(id);
  curScope = savedScope;
}

void Kernel::armTimingTimer(uint32_t id) {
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

void Kernel::timingTimer(uint32_t id, uint64_t gen) {
  TimingCheckRt& t = timingChecks[id];
  if (gen != t.timerGen) return;
  t.timerAt = sim::TimingCheck::kNever;
  if (t.check.expire(now)) timingViolation(id);
  armTimingTimer(id);
}

void Kernel::timingViolation(uint32_t id) {
  TimingCheckRt& t = timingChecks[id];
  if (vpiOn) vpiTchkViolation(id);
  runTimeWarning(t.node, "timing violation of `" + t.name + "` in " + scopes[t.scope].path + " at time " + std::to_string(now));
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
