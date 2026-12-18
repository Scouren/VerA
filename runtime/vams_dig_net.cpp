// assign/force, bidirectional switches and specify blocks of compiled digital Verilog:
// the run-time halves of src/run/digital_force.cpp, digital_switch.cpp and
// digital_specify.cpp (the reference simulator). Keep them in step.
#include <algorithm>

#include "vams_dig.h"

namespace vams::vd {


bool Rt::variableHeld(uint32_t obj, uint32_t elem) const {
  auto it = objOverrides.find(obj);
  if (it == objOverrides.end()) return false;
  for (uint32_t id : it->second)
    if (overrides[id].live && overrides[id].elem == elem) return true;
  return false;
}

void Rt::startOverride(const Instr& in, bool force) {
  std::vector<ResolvedLval> parts;
  resolveLval(in.a, parts);
  uint32_t total = 0;
  for (const ResolvedLval& r : parts) total += r.width;
  int64_t pos = total;   // the rightmost part takes the least significant bits
  for (const ResolvedLval& r : parts) {
    pos -= r.width;
    if (!r.valid) continue;
    uint32_t obj = rep(r.obj);
    bool net = objects[obj].kind == ObjKind::Net;
    // A new assign replaces the variable's assign; a new force the force on the same bits.
    std::vector<uint32_t>& list = objOverrides[obj];
    for (uint32_t id : list) {
      OverrideRt& o = overrides[id];
      if (o.live && o.force == force && o.elem == r.elem && o.lo == r.lo && o.width == r.width) o.live = false;
    }
    OverrideRt ov;
    ov.obj = obj, ov.elem = r.elem, ov.lo = r.lo, ov.width = r.width;
    ov.expr = in.b, ov.offset = static_cast<uint32_t>(pos), ov.scope = in.scope;
    ov.force = force, ov.net = net, ov.isReal = r.isReal, ov.live = true;
    uint32_t id = static_cast<uint32_t>(overrides.size());
    overrides.push_back(ov);
    list.push_back(id);
    std::vector<uint32_t> reads;
    collectReads(in.b, reads);
    for (uint32_t o : reads) watch(o, Watch{Watch::Override, id, 0});
    applyOverride(id);
  }
}

// Evaluates an active override and puts its value on its target.
void Rt::applyOverride(uint32_t id) {
  OverrideRt& ov = overrides[id];
  ov.pending = false;
  if (!ov.live) return;
  uint32_t savedScope = curScope;
  curScope = ov.scope;
  std::vector<std::shared_ptr<Frame>>* savedFrames = curFrames;
  curFrames = nullptr;
  Value v = eval(ov.expr);
  curFrames = savedFrames;
  curScope = savedScope;
  if (ov.isReal) {
    ov.real = v.isReal ? v.r : lv::toReal(v.v, true);
  } else {
    LogicVec whole = v.isReal ? lv::fromReal(v.r, exprs[ov.expr].width) : v.v;
    ov.value = lv::select(whole, ov.offset, ov.width);
  }
  if (ov.net) {
    resolveNet(ov.obj, ov.elem);
    return;
  }
  // A variable: a force wins over an assign (9.3.2).
  if (!ov.force)
    for (uint32_t other : objOverrides[ov.obj])
      if (overrides[other].live && overrides[other].force && overrides[other].elem == ov.elem) return;
  overrideWriting = true;
  if (ov.isReal) writeReal(ov.obj, ov.elem, ov.real);
  else writeBits(ov.obj, ov.elem, ov.lo, ov.value, true);
  overrideWriting = false;
}

void Rt::endOverride(const Instr& in, bool force) {
  std::vector<ResolvedLval> parts;
  resolveLval(in.a, parts);
  for (const ResolvedLval& r : parts) {
    if (!r.valid) continue;
    uint32_t obj = rep(r.obj);
    auto it = objOverrides.find(obj);
    if (it == objOverrides.end()) continue;
    bool any = false;
    for (uint32_t id : it->second) {
      OverrideRt& o = overrides[id];
      if (!o.live || o.force != force || o.elem != r.elem) continue;
      // A release of a select ends the force on those bits.
      if (o.net && !(o.lo < r.lo + int64_t(r.width) && r.lo < o.lo + int64_t(o.width))) continue;
      o.live = false;
      any = true;
    }
    if (!any) continue;
    if (objects[obj].kind == ObjKind::Net) {
      resolveNet(obj, r.elem);   // the drivers' value returns at once (9.3.2)
    } else if (force) {
      // A released variable keeps its value, unless an assign is active: that takes over.
      for (uint32_t id : it->second)
        if (overrides[id].live && !overrides[id].force && overrides[id].elem == r.elem) applyOverride(id);
    }
  }
}

// The forced bits of a net, over what its drivers give.
void Rt::applyNetForces(uint32_t obj, uint32_t elem, LogicVec& value) {
  auto it = objOverrides.find(obj);
  if (it == objOverrides.end()) return;
  for (uint32_t id : it->second) {
    const OverrideRt& o = overrides[id];
    if (o.live && o.force && o.elem == elem && o.value.width() == o.width) lv::assignPart(value, o.lo, o.value);
  }
}




namespace {
// Table 7-14: the strength a resistive device passes.
int8_t reduce(int8_t s) {
  int a = s < 0 ? -s : s, r;
  switch (a) {
    case 7: r = 5; break;   // supply -> pull
    case 6: r = 5; break;   // strong -> pull
    case 5: r = 3; break;   // pull -> weak
    case 4: r = 2; break;   // large -> medium
    case 3: r = 2; break;   // weak -> medium
    case 2: r = 1; break;   // medium -> small
    case 1: r = 1; break;   // small -> small
    default: r = 0; break;
  }
  return static_cast<int8_t>(s < 0 ? -r : r);
}
sim::SRange passThrough(sim::SRange r, bool resistive, bool maybeOff) {
  auto unsupply = [](int8_t s) -> int8_t { return s == 7 ? 6 : s == -7 ? -6 : s; };   // 7.11: supply becomes strong
  if (resistive) r = sim::SRange{reduce(r.lo), reduce(r.hi)};
  else r = sim::SRange{unsupply(r.lo), unsupply(r.hi)};
  if (maybeOff) r = sim::SRange{std::min<int8_t>(r.lo, 0), std::max<int8_t>(r.hi, 0)};
  return r;
}
}  // namespace

void Rt::switchControl(uint32_t id) {
  SwitchRt& sw = switches[id];
  curScope = sw.scope;
  curFrames = nullptr;
  Bit c = evalVec(sw.ctl).bit(0);
  uint8_t state = c == Bit::X || c == Bit::Z ? 2 : ((c == Bit::One) == sw.activeHigh ? 1 : 0);
  if (state == sw.pendingState && sw.hasPending) return;
  if (sw.delays == 0) {
    applySwitchState(id, state);
    return;
  }
  // Turn-on and turn-off delays (7.14): the first is for a switch that starts conducting.
  uint64_t d = delayOf(sw.delay[state == 0 && sw.delays > 1 ? 1 : 0], sw.scope);
  if (sw.delays > 1 && state == 2) d = std::min(delayOf(sw.delay[0], sw.scope), delayOf(sw.delay[1], sw.scope));
  sw.pendingState = state;
  sw.hasPending = true;
  Event ev;
  ev.kind = Event::SwitchState;
  ev.a = id;
  ev.b = state;
  ev.gen = ++sw.generation;
  schedule(now + d, std::move(ev), 0);
}

void Rt::applySwitchState(uint32_t id, uint8_t state) {
  SwitchRt& sw = switches[id];
  sw.hasPending = false;
  if (sw.state == state) return;
  sw.state = state;
  resolveNet(sw.a.obj, sw.a.elem);
}

// Resolves every net bit joined to (obj, elem) through switches.
void Rt::solveSwitchGroup(uint32_t obj0, uint32_t elem0) {
  // The vectors of the group: found through every switch (conducting or not, so that a
  // switch turning off also gives each side its own value back).
  struct Vec {
    uint32_t obj, elem;
    std::vector<sim::SRange> own, val;
  };
  std::vector<Vec> vecs;
  auto indexOf = [&](uint32_t o, uint32_t e) -> size_t {
    for (size_t i = 0; i < vecs.size(); ++i)
      if (vecs[i].obj == o && vecs[i].elem == e) return i;
    return SIZE_MAX;
  };
  std::vector<uint32_t> sws;
  vecs.push_back(Vec{rep(obj0), elem0, {}, {}});
  for (size_t q = 0; q < vecs.size(); ++q) {
    uint32_t o = vecs[q].obj;
    if (o >= objSwitches.size()) continue;
    for (uint32_t s : objSwitches[o]) {
      if (std::find(sws.begin(), sws.end(), s) != sws.end()) continue;
      const SwitchRt& sw = switches[s];
      Terminal a{rep(sw.a.obj), sw.a.elem, sw.a.lo}, b{rep(sw.b.obj), sw.b.elem, sw.b.lo};
      if (!((a.obj == o && a.elem == vecs[q].elem) || (b.obj == o && b.elem == vecs[q].elem))) continue;
      sws.push_back(s);
      for (const Terminal& t : {a, b})
        if (indexOf(t.obj, t.elem) == SIZE_MAX) vecs.push_back(Vec{t.obj, t.elem, {}, {}});
    }
  }
  for (Vec& v : vecs) {
    v.own = ownRanges(v.obj, v.elem);
    v.val = v.own;
  }
  // Relaxation: a value through a conducting switch joins the other side's.
  for (int round = 0; round < 64; ++round) {
    bool changed = false;
    for (uint32_t s : sws) {
      const SwitchRt& sw = switches[s];
      if (sw.enable && sw.state == 0) continue;
      bool maybe = sw.enable && sw.state == 2;
      size_t ia = indexOf(rep(sw.a.obj), sw.a.elem), ib = indexOf(rep(sw.b.obj), sw.b.elem);
      if (ia == SIZE_MAX || ib == SIZE_MAX) continue;
      int64_t pa = sw.a.lo, pb = sw.b.lo;
      if (pa < 0 || pb < 0 || pa >= int64_t(vecs[ia].val.size()) || pb >= int64_t(vecs[ib].val.size())) continue;
      sim::SRange fa = vecs[ia].val[pa], fb = vecs[ib].val[pb];
      sim::SRange nb = sim::combine(vecs[ib].val[pb], passThrough(fa, sw.resistive, maybe), sim::NetKind::Wire);
      sim::SRange na = sim::combine(vecs[ia].val[pa], passThrough(fb, sw.resistive, maybe), sim::NetKind::Wire);
      if (!(nb == vecs[ib].val[pb])) vecs[ib].val[pb] = nb, changed = true;
      if (!(na == vecs[ia].val[pa])) vecs[ia].val[pa] = na, changed = true;
    }
    if (!changed) break;
  }
  for (Vec& v : vecs) {
    const Object& o = objects[v.obj];
    LogicVec nv = LogicVec::filled(o.width, Bit::Z);
    std::vector<uint8_t> packed(o.width);
    const LogicVec& old = objVal(v.obj, v.elem);
    for (uint32_t i = 0; i < o.width && i < v.val.size(); ++i) {
      sim::SRange r = v.val[i];
      if (o.net == NetType::Trireg && r.lo == 0 && r.hi == 0) r = sim::resolveBit({}, sim::NetKind::Trireg, old.bit(i), o.chargeStrength);
      nv.setBit(i, sim::valueOf(r));
      packed[i] = sim::packRange(r);
    }
    if (!objOverrides.empty()) applyNetForces(v.obj, v.elem, nv);
    uint64_t key = (uint64_t(v.obj) << 32) | v.elem;
    auto it = netStrength.find(key);
    bool strengthOnly = it == netStrength.end() || it->second != packed;
    netStrength[key] = std::move(packed);
    LogicVec& cur = objVal(v.obj, v.elem);
    if (cur == nv) {
      if (strengthOnly) strengthChanged(v.obj);
      continue;
    }
    cur = std::move(nv);
    changed(v.obj);
  }
}


void Rt::pathSourceChanged(uint32_t id) {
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
bool Rt::pathDelay(uint32_t port, const LogicVec& from, const LogicVec& to, uint64_t& at) {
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
    if (p.cond != kNone) {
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
    best = std::min(best, p.delay[slot]);
  }
  if (best == UINT64_MAX) return false;
  if (!seen) base = now;
  at = std::max(now, base + best);
  return true;
}


bool Rt::timingCondTrue(const TimingCond& c) {
  if (c.full == kNone) return true;
  if (c.sig != kNone) {
    Bit s = evalVec(c.sig).bit(0);
    if (s == Bit::X || s == Bit::Z) return c.nondeterministic;
  }
  if (exprs[c.full].isReal()) return evalReal(c.full) != 0.0;
  return evalVec(c.full).bit(0) == Bit::One;
}


void Rt::timingEvent(uint32_t id) {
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
  if (t.dataExpr != kNone && transition(t.dataExpr, t.lastData, t.seenData, from, to)) {
    bool c = cond(t.dataCond) && cond(t.stampCond);
    violation = t.check.data(now, from, to, c) || violation;
  }
  if (violation) timingViolation(id);
  armTimingTimer(id);
  curScope = savedScope;
}

void Rt::armTimingTimer(uint32_t id) {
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

void Rt::timingTimer(uint32_t id, uint64_t gen) {
  TimingCheckRt& t = timingChecks[id];
  if (gen != t.timerGen) return;
  t.timerAt = sim::TimingCheck::kNever;
  if (t.check.expire(now)) timingViolation(id);
  armTimingTimer(id);
}

void Rt::timingViolation(uint32_t id) {
  TimingCheckRt& t = timingChecks[id];
  runTimeWarning(t.node, "timing violation of `" + t.name + "` in " + scopes[t.scope].path + " at time " + std::to_string(now));
  if (t.notifier == kNone) return;
  // The notifier toggles (15.5, Table 15-13).
  std::vector<ResolvedLval> r;
  resolveLval(t.notifier, r);
  if (r.empty() || !r[0].valid) return;
  Bit cur = objVal(r[0].obj, r[0].elem).bit(static_cast<uint32_t>(r[0].lo));
  Value v;
  v.v = LogicVec::fromBit(sim::notifierToggle(cur));
  assign(t.notifier, v);
}


}  // namespace vams::vd
