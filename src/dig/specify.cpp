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
    bool first = p.srcLast[i].width() == 0;
    p.srcLast[i] = v;
    if (p.edge) {   // of a vector: its least significant bit (14.2.3)
      Bit f = old.bit(0), t = v.bit(0);
      bool pos = (f == Bit::Zero && t != Bit::Zero) || (f != Bit::One && t == Bit::One);
      bool neg = (f == Bit::One && t != Bit::One) || (f != Bit::Zero && t == Bit::Zero);
      if (!(p.edge == 1 ? pos : neg)) continue;
    }
    if (!p.full && !p.edge && p.srcTime.size() > 1) {
      for (uint32_t b = 0; b < p.srcTime.size(); ++b)
        if (first || v.bit(b) != old.bit(b)) p.srcTime[b] = now;
    } else {
      std::fill(p.srcTime.begin(), p.srcTime.end(), now);
    }
    p.srcSeen = true;
  }
}

// 14.2.4: the paths to `port` whose condition holds (x and z count as true), and an ifnone path
// when no conditional path between the same terminals is among them.
void Kernel::activePaths(uint32_t port, std::vector<uint32_t>& active) {
  const std::vector<uint32_t>& all = portPaths.at(port);
  uint32_t savedScope = curScope;
  size_t conditional = 0;   // the first `conditional` ones
  for (uint32_t id : all) {
    const PathRt& p = paths[id];
    if (p.ifnone || p.cond == kNone32) continue;
    curScope = p.scope;
    if (evalVec(p.cond).bit(0) != Bit::Zero) active.push_back(id), ++conditional;
  }
  for (uint32_t id : all) {
    const PathRt& p = paths[id];
    if (p.cond != kNone32 && !p.ifnone) continue;
    auto same = [&](uint32_t c) { return paths[c].dstLo == p.dstLo && paths[c].dstWidth == p.dstWidth && paths[c].srcs == p.srcs; };
    if (p.ifnone && std::any_of(active.begin(), active.begin() + static_cast<ptrdiff_t>(conditional), same)) continue;
    active.push_back(id);
  }
  curScope = savedScope;
}

// 14.3.3: of the active paths to a bit of an output, those whose source changed most recently
// count, and of them the one with the smallest delay for the transition. The change reaches the
// outside at the later of now and (that source change + the delay) (14.4).
bool Kernel::pathDelay(const std::vector<uint32_t>& active, uint32_t bit, Bit from, Bit to, uint64_t& at, uint32_t& chosen, uint64_t& delay) {
  auto idx = [](Bit b) { return b == Bit::Zero ? 0 : b == Bit::One ? 1 : b == Bit::Z ? 2 : 3; };
  static const int kSlot[4][4] = {
      // to: 0  1  z  x
      {-1, 0, 2, 6},    // from 0
      {1, -1, 4, 8},    // from 1
      {5, 3, -1, 11},   // from z
      {9, 7, 10, -1},   // from x
  };
  int slot = kSlot[idx(from)][idx(to)];
  if (slot < 0) return false;
  auto leads = [&](const PathRt& p) { return bit >= p.dstLo && bit - p.dstLo < p.dstWidth; };
  auto time = [&](const PathRt& p) { return p.srcTime.size() > 1 ? p.srcTime[bit - p.dstLo] : p.srcTime[0]; };
  uint64_t latest = PathRt::kNever;
  for (uint32_t id : active)
    if (const PathRt& p = paths[id]; leads(p) && time(p) != PathRt::kNever) latest = latest == PathRt::kNever ? time(p) : std::max(latest, time(p));
  delay = UINT64_MAX;
  for (uint32_t id : active) {
    const PathRt& p = paths[id];
    if (!leads(p) || time(p) != latest || p.delay[slot] >= delay) continue;
    delay = p.delay[slot];
    chosen = id;
  }
  if (delay == UINT64_MAX) return false;
  at = std::max(now, (latest == PathRt::kNever ? now : latest) + delay);
  return true;
}

// The value behind an output port changed: every bit takes its own delay to the outside.
// 14.6: a transition that arrives while the previous one is still in flight makes a pulse:
// shorter than the reject limit it vanishes; shorter than the error limit the output shows x
// (from the leading edge's time, or at once under pulsestyle_ondetect); else both edges pass.
// A trailing edge due no later than the leading one cancels it; with showcancelled the output
// is x from the earlier to the later of the two (14.6.4.2).
void Kernel::evalPath(uint32_t id, const LogicVec& v) {
  ContAssign& a = assigns[id];
  const uint32_t w = v.width();
  if (a.hasLast && a.last == v) return;
  if (!a.hasLast) {
    a.last = a.driven = LogicVec::filled(w, Bit::X);
    a.pathBits.assign(w, PathBit{});
    a.hasLast = true;
  }
  const uint64_t gen = ++a.generation;
  std::vector<uint32_t> active;
  activePaths(a.pathOut, active);
  PulseStyle ps;
  if (auto it = pulseStyles.find(a.pathOut); it != pulseStyles.end()) ps = it->second;
  struct Group {   // the bits that change together
    uint64_t at;
    LogicVec value;   // w bits, then the mask
  };
  std::vector<Group> groups;
  auto emit = [&](uint64_t when, uint32_t bit, Bit b) {
    auto it = std::find_if(groups.begin(), groups.end(), [&](const Group& g) { return g.at == when; });
    if (it == groups.end()) it = groups.insert(it, Group{when, LogicVec::filled(2 * w, Bit::Zero)});
    it->value.setBit(bit, b);
    it->value.setBit(w + bit, Bit::One);
  };
  for (uint32_t i = 0; i < w; ++i) {
    Bit from = a.last.bit(i), to = v.bit(i);
    if (from == to) continue;
    PathBit& p = a.pathBits[i];
    uint64_t at = now, delay = 0;
    uint32_t chosen = kNone32;
    if (!pathDelay(active, i, from, to, at, chosen, delay)) at = now;
    bool inFlight = p.active && p.at > now;
    p.active = false;
    if (at == now) {
      p.alive = gen;
      emit(now, i, to);
      continue;
    }
    auto settle = [&](uint64_t when) {   // `to` arrives, unless the output has the value and keeps it
      if (a.driven.bit(i) == to && p.alive == gen) return;
      p.active = true, p.at = when, p.src = now;
      emit(when, i, to);
    };
    if (!inFlight) {
      settle(at);
      continue;
    }
    uint64_t pulse = now - p.src, reject = delay, error = delay;
    if (paths[chosen].hasLimits) reject = paths[chosen].reject, error = paths[chosen].error;
    if (at <= p.at) {
      p.alive = gen;
      if (!ps.showCancelled) {
        settle(at);   // both edges vanish
        continue;
      }
      if (ps.onDetect) emit(now, i, Bit::X);
      else if (at < p.at) emit(at, i, Bit::X);
      p.active = true, p.at = std::max(at, p.at), p.src = now;
      emit(p.at, i, to);
    } else if (pulse < reject) {
      p.alive = gen;
      settle(at);
    } else {
      if (pulse < error) {
        p.alive = gen;
        emit(ps.onDetect ? now : p.at, i, Bit::X);
      }   // else wide enough: the leading edge stays scheduled
      p.active = true, p.at = at, p.src = now;
      emit(at, i, to);
    }
  }
  a.last = v;
  for (Group& g : groups) {
    Event ev;
    ev.kind = Event::DrivePath;
    ev.a = id;
    ev.gen = gen;
    ev.value = std::move(g.value);
    if (g.at == now) drivePath(ev);
    else schedule(g.at, std::move(ev), 0);
  }
}

void Kernel::drivePath(const Event& ev) {
  ContAssign& a = assigns[ev.a];
  const uint32_t w = ev.value.width() / 2;
  LogicVec v = a.driven;
  for (uint32_t i = 0; i < w; ++i)
    if (ev.value.bit(w + i) == Bit::One && ev.gen >= a.pathBits[i].alive) {
      v.setBit(i, ev.value.bit(i));
      if (a.pathBits[i].at <= now) a.pathBits[i].active = false;
    }
  a.driven = v;
  driveAssign(ev.a, v);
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
