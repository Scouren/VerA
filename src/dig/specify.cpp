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
  uint64_t d12[12] = {t01,
                      t10,
                      t0z,
                      tz1,
                      t1z,
                      tz0,
                      std::min(t01, t0z),
                      std::max(t01, tz1),
                      std::min(t10, t1z),
                      std::max(t10, tz0),
                      std::max(t1z, t0z),
                      std::min(tz1, tz0)};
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
    if (e.op == EOp::RealConst)
      realConsts[e.a] = pr.isReal ? pr.real : lv::toReal(pr.value, pr.isSigned);
    else if (e.op == EOp::Const)
      consts[e.a] = pr.isReal ? lv::fromReal(pr.real, consts[e.a].width())
                              : lv::resize(pr.value, consts[e.a].width(), pr.isSigned);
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
  movedAt_ = now;
  curFrames = nullptr;
  p.srcPlaces.resize(p.srcExprs.size());
  for (size_t i = 0; i < p.srcExprs.size(); ++i) {
    const LogicVec v = evalPlaced(p.srcExprs[i], p.srcPlaces[i]), old = std::exchange(p.srcLast[i], v);
    const bool first = old.width() == 0;
    if (!first && v == old) continue;
    // of a vector: its least significant bit (14.2.3)
    if (p.edge && !isEdge(p.edge, first ? Bit::X : old.bit(0), v.bit(0))) continue;
    if (!p.full && !p.edge && p.srcTime.size() > 1) {
      for (uint32_t b = 0; b < p.srcTime.size(); ++b)
        if (first || v.bit(b) != old.bit(b)) p.srcTime[b] = now;
    } else {
      std::fill(p.srcTime.begin(), p.srcTime.end(), now);
    }
  }
}

// 14.2.4: the paths to `port` whose condition holds (x and z count as true), and an ifnone path
// when no conditional path between the same terminals is among them.
void Kernel::activePaths(uint32_t port, std::vector<uint32_t>& active) {
  const std::vector<uint32_t>& all = portPaths.at(port);
  active.reserve(all.size());
  uint32_t savedScope = curScope;
  size_t conditional = 0;  // the first `conditional` ones
  for (uint32_t id : all) {
    const PathRt& p = paths[id];
    if (p.ifnone || p.cond == kNone32) continue;
    curScope = p.scope;
    if (evalVec(p.cond).bit(0) != Bit::Zero) active.push_back(id), ++conditional;
  }
  for (uint32_t id : all) {
    const PathRt& p = paths[id];
    if (p.cond != kNone32 && !p.ifnone) continue;
    auto same = [&](uint32_t c) {
      return paths[c].sameTerminals(p);
    };
    if (p.ifnone && std::any_of(active.begin(), active.begin() + static_cast<ptrdiff_t>(conditional), same)) continue;
    active.push_back(id);
  }
  curScope = savedScope;
}

// The place of a transition among the 12 delays (Table 14-2, 14-3); -1: none.
static int transitionSlot(Bit from, Bit to) {
  auto idx = [](Bit b) {
    return b == Bit::Zero ? 0 : b == Bit::One ? 1 : b == Bit::Z ? 2 : 3;
  };
  static const int kSlot[4][4] = {
      // to: 0  1  z  x
      {-1, 0, 2, 6},   // from 0
      {1, -1, 4, 8},   // from 1
      {5, 3, -1, 11},  // from z
      {9, 7, 10, -1},  // from x
  };
  return kSlot[idx(from)][idx(to)];
}

// 14.3.3: of the active paths to a bit of an output, those whose source changed most recently
// count, and of them the one with the smallest delay for the transition. The change reaches the
// outside at the later of now and (that source change + the delay) (14.4).
bool Kernel::pathDelay(const std::vector<uint32_t>& active, uint32_t bit, Bit from, Bit to, uint64_t& at,
                       uint32_t& chosen, uint64_t& delay) {
  int slot = transitionSlot(from, to);
  if (slot < 0) return false;
  auto leads = [&](const PathRt& p) {
    return bit >= p.dstLo && bit - p.dstLo < p.dstWidth;
  };
  auto time = [&](const PathRt& p) {
    return p.srcTime.size() > 1 ? p.srcTime[bit - p.dstLo] : p.srcTime[0];
  };
  uint64_t latest = PathRt::kNever;
  for (uint32_t id : active)
    if (const PathRt& p = paths[id]; leads(p) && time(p) != PathRt::kNever)
      latest = latest == PathRt::kNever ? time(p) : std::max(latest, time(p));
  delay = UINT64_MAX;
  if (latest == PathRt::kNever) return false;  // no source has changed yet: no path is active, the change is not theirs
  for (uint32_t id : active) {
    const PathRt& p = paths[id];
    if (!leads(p) || time(p) != latest || p.delay[slot] >= delay) continue;
    delay = p.delay[slot];
    chosen = id;
  }
  if (delay == UINT64_MAX) return false;
  at = std::max(now, latest + delay);
  return true;
}

// The value behind an output port changed: every bit takes its own path to the outside.
void Kernel::evalPath(uint32_t id, const LogicVec& v) {
  const uint32_t port = assigns[id].pathOut;
  const std::vector<uint32_t>& all = portPaths.at(port);
  std::vector<uint32_t> some;
  const bool conditions =
      std::ranges::any_of(all, [&](uint32_t p) { return paths[p].cond != kNone32 || paths[p].ifnone; });
  if (conditions) activePaths(port, some);
  const std::vector<uint32_t>& active = conditions ? some : all;
  PulseStyle ps;
  if (auto it = pulseStyles.find(port); it != pulseStyles.end()) ps = it->second;
  sendDelayed(id, v, ps, [&](uint32_t bit, Bit from, Bit to, uint64_t& at, uint64_t& reject, uint64_t& error) {
    uint32_t chosen = kNone32;
    uint64_t delay = 0;
    if (!pathDelay(active, bit, from, to, at, chosen, delay)) return;
    const std::vector<uint64_t>& l = paths[chosen].limits;
    int slot = transitionSlot(from, to);
    reject = l.empty() ? delay : l[static_cast<size_t>(slot)];
    error = l.empty() ? delay : std::max(reject, l[static_cast<size_t>(slot) + 12]);
  });
}

LoadDelay& Kernel::loadDelay(ContAssign& a, uint32_t src, uint32_t lo, uint32_t width) {
  a.sdfDelay = true;
  for (LoadDelay& l : a.loads)
    if (l.src == src && l.lo == lo && l.width == width) return l;
  LoadDelay l;
  l.src = src, l.lo = lo, l.width = width;
  a.loads.push_back(std::move(l));
  return a.loads.back();
}

// The net an input port is connected to changed, and SDF gives the way into the port a delay
// (16.2.4): that of the output port whose value moved, where the delays tell the sources apart.
void Kernel::evalLoad(uint32_t id, const LogicVec& v) {
  ContAssign& a = assigns[id];
  const Expr& e = exprs[a.expr];
  const uint32_t net = e.op == EOp::Read ? rep(e.a) : kNone32;
  std::vector<uint8_t> moved(a.loads.size(), 0);
  for (size_t i = 0; i < a.loads.size(); ++i) {
    LoadDelay& l = a.loads[i];
    if (l.src == kNone32) continue;
    LogicVec now = objVal(rep(l.src), 0);
    if (rep(l.src) == net)  // the port and the net are one (12.3.10): what this instance drives onto it
      for (uint32_t d : objDrivers[net])
        if (within(drivers[d].scope, objects[l.src].scope)) {
          now = driven(d);
          break;
        }
    moved[i] = l.last.width() != 0 && !(l.last == now);
    l.last = std::move(now);
  }
  sendDelayed(id, v, PulseStyle{},
              [&](uint32_t bit, Bit from, Bit to, uint64_t& at, uint64_t& reject, uint64_t& error) {
                int slot = transitionSlot(from, to);
                int64_t best = -1;
                bool fromMoved = false;
                for (size_t i = 0; i < a.loads.size(); ++i) {
                  const LoadDelay& l = a.loads[i];
                  if (l.width && (bit < l.lo || bit - l.lo >= l.width)) continue;
                  if (fromMoved && !moved[i]) continue;
                  if (moved[i] && !fromMoved) fromMoved = true, best = -1;
                  best = std::max(best, static_cast<int64_t>(l.ticks[slot]));
                }
                if (best < 0) return;
                at = now + static_cast<uint64_t>(best);
                reject = error = static_cast<uint64_t>(best);
              });
}

// Schedules the bits of a delayed output that change; `choose` gives a bit's arrival and its pulse
// limits. 14.6: a transition that arrives while the previous one is still in flight makes a pulse:
// shorter than the reject limit it vanishes; shorter than the error limit the output shows x
// (from the leading edge's time, or at once under pulsestyle_ondetect); else both edges pass.
// A trailing edge due no later than the leading one cancels it; with showcancelled the output
// is x from the earlier to the later of the two (14.6.4.2).
template <class Choose>
void Kernel::sendDelayed(uint32_t id, const LogicVec& v, PulseStyle ps, Choose&& choose) {
  ContAssign& a = assigns[id];
  const uint32_t w = v.width();
  if (a.hasLast && a.last == v) return;
  if (!a.hasLast) {
    a.last = a.driven = LogicVec::filled(w, Bit::X);
    a.pathBits.assign(w, PathBit{});
    a.hasLast = true;
  }
  const uint64_t gen = ++a.generation;
  struct Group {  // the bits that change together
    uint64_t at;
    PathMove move;
  };
  std::vector<Group> groups;
  auto emit = [&](uint64_t when, uint32_t bit, Bit b) {
    auto it = std::find_if(groups.begin(), groups.end(), [&](const Group& g) { return g.at == when; });
    if (it == groups.end()) it = groups.insert(it, Group{when, {LogicVec(w), LogicVec(w)}});
    it->move.value.setBit(bit, b);
    it->move.mask.setBit(bit, Bit::One);
  };
  for (uint32_t i = 0; i < w; ++i) {
    Bit from = a.last.bit(i), to = v.bit(i);
    if (from == to) continue;
    PathBit& p = a.pathBits[i];
    uint64_t at = now, reject = 0, error = 0;
    choose(i, from, to, at, reject, error);
    bool inFlight = p.active && p.at > now;
    p.active = false;
    if (at == now) {
      p.alive = gen;
      emit(now, i, to);
      continue;
    }
    auto settle = [&](uint64_t when) {  // `to` arrives, unless the output has the value and keeps it
      if (a.driven.bit(i) == to && p.alive == gen) return;
      p.active = true, p.at = when, p.src = now;
      emit(when, i, to);
    };
    if (!inFlight) {
      settle(at);
      continue;
    }
    uint64_t pulse = now - p.src;
    if (at <= p.at) {
      p.alive = gen;
      if (!ps.showCancelled) {
        settle(at);  // both edges vanish
        continue;
      }
      if (ps.onDetect)
        emit(now, i, Bit::X);
      else if (at < p.at)
        emit(at, i, Bit::X);
      p.active = true, p.at = std::max(at, p.at), p.src = now;
      emit(p.at, i, to);
    } else if (pulse < reject) {
      p.alive = gen;
      settle(at);
    } else {
      if (pulse < error) {
        p.alive = gen;
        emit(ps.onDetect ? now : p.at, i, Bit::X);
      }  // else wide enough: the leading edge stays scheduled
      p.active = true, p.at = at, p.src = now;
      emit(at, i, to);
    }
  }
  a.last = v;
  for (Group& g : groups) {
    if (g.at == now)
      drivePath(id, gen, g.move);
    else
      schedulePath(g.at, id, gen, g.move);
  }
}

// Up to 21 bits lie in the event (both planes of the value, then the mask), more are two wide values.
static constexpr uint32_t kPathBits = 21;
void Kernel::schedulePath(uint64_t time, uint32_t id, uint64_t gen, const PathMove& m) {
  Event ev{.kind = Event::DrivePath, .a = id, .x = gen};
  const uint32_t w = m.value.width();
  if (w <= kPathBits) {
    ev.width = static_cast<uint8_t>(w);
    ev.y = m.value.a()[0] | m.value.b()[0] << kPathBits | m.mask.a()[0] << 2 * kPathBits;
  } else {
    ev.y = wideValues.put(m.value) | uint64_t(wideValues.put(m.mask)) << 32;
  }
  schedule(time, ev);
}

Kernel::PathMove Kernel::pathMove(const Event& ev) const {
  if (!ev.width) return {wideValues.values[ev.y & 0xffffffff], wideValues.values[ev.y >> 32]};
  const uint64_t bits = (uint64_t(1) << ev.width) - 1;
  return {LogicVec(ev.width, ev.y & bits, ev.y >> kPathBits & bits), LogicVec(ev.width, ev.y >> 2 * kPathBits & bits)};
}

void Kernel::drivePath(const Event& ev) {
  drivePath(ev.a, ev.x, pathMove(ev));
  if (ev.width) return;
  wideValues.free.push_back(static_cast<uint32_t>(ev.y));
  wideValues.free.push_back(static_cast<uint32_t>(ev.y >> 32));
}

void Kernel::drivePath(uint32_t id, uint64_t gen, const PathMove& m) {
  ContAssign& a = assigns[id];
  LogicVec v = a.driven;
  for (uint32_t i = 0; i < v.width(); ++i)
    if (m.mask.bit(i) == Bit::One && gen >= a.pathBits[i].alive) {
      v.setBit(i, m.value.bit(i));
      if (a.pathBits[i].at <= now) a.pathBits[i].active = false;
    }
  a.driven = v;
  driveAssign(id, v);
}

// One path of vectors becomes a path for each pair of its bits: SDF gives them delays of their own.
void Kernel::splitPath(uint32_t id) {
  const PathRt whole = paths[id];
  bool first = true;
  auto piece = [&](size_t src, uint32_t bit, bool allBits, uint32_t dstBit) {
    PathRt p = whole;
    p.full = true;
    p.srcPlaces.clear();
    p.dstLo = whole.dstLo + dstBit, p.dstWidth = 1;
    p.srcs = {whole.srcs[src]};
    p.srcTime = {whole.srcTime.size() > 1 ? whole.srcTime[dstBit] : whole.srcTime[0]};
    p.srcExprs = {whole.srcExprs[src]}, p.srcLo = {whole.srcLo[src]}, p.srcWidth = {whole.srcWidth[src]},
    p.srcLast = {whole.srcLast[src]};
    if (!allBits && whole.srcWidth[src] > 1) {
      Expr e;
      e.op = EOp::PartSel;
      e.a = whole.srcExprs[src], e.b = bit;
      e.node = exprs[e.a].node;
      p.srcExprs[0] = static_cast<uint32_t>(exprs.size());
      exprs.push_back(e);
      p.srcLo[0] += bit, p.srcWidth[0] = 1;
      if (p.srcLast[0].width()) p.srcLast[0] = lv::select(whole.srcLast[src], bit, 1);
    }
    if (first) {
      first = false;
      paths[id] = std::move(p);
      return;
    }
    uint32_t added = static_cast<uint32_t>(paths.size());
    watch(p.srcs[0], Watch{Watch::PathSource, added, 0});
    portPaths[p.dst].push_back(added);
    paths.push_back(std::move(p));
  };
  for (uint32_t d = 0; d < whole.dstWidth; ++d) {
    if (!whole.full) {
      piece(0, d, whole.edge != 0, d);
      continue;
    }
    for (size_t s = 0; s < whole.srcs.size(); ++s)
      for (uint32_t b = 0; b < (whole.edge ? 1 : whole.srcWidth[s]); ++b) piece(s, b, whole.edge != 0, d);
  }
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
  movedAt_ = now;
  uint32_t savedScope = curScope;
  curScope = t.scope;
  curFrames = nullptr;
  auto cond = [&](const TimingCond& c) {
    return timingCondTrue(c);
  };
  // The transition of a terminal: a scalar's bit; any change of a vector is one
  // transition (15.7), its edge read from the least significant bit.
  auto transition = [&](uint32_t expr, WaitPlace& place, LogicVec& last, bool& seen, Bit& from, Bit& to) -> bool {
    LogicVec v = evalPlaced(expr, place);
    if (seen && v == last) return false;
    auto norm = [](Bit b) {
      return b == Bit::Z ? Bit::X : b;
    };
    from = norm(seen ? last.bit(0) : Bit::X);
    to = norm(v.bit(0));
    const bool asBefore = !seen && v == LogicVec::filled(v.width(), Bit::X);
    seen = true;
    last = std::move(v);
    if (from != to) return true;
    if (last.width() == 1 || asBefore) return false;
    from = Bit::Zero, to = Bit::One;  // a vector changed in another bit
    return true;
  };
  bool violation = false;
  Bit from, to;
  // The reference and the data signal may be the same ($width, $period): both see it.
  // A negative timing check reads delayed copies of its signals (15.5.1): their
  // transitions reach it later.
  auto later = [&](bool data, Bit f, Bit to2, bool c, uint64_t d) {
    const uint32_t edge = static_cast<uint32_t>(f) * 4 + static_cast<uint32_t>(to2);
    schedule(now + d, {.kind = Event::TimingDelayed, .a = id, .b = data, .lo = static_cast<int32_t>(edge), .x = c});
  };
  if (transition(t.refExpr, t.refPlace, t.lastRef, t.seenRef, from, to)) {
    bool c = cond(t.refCond) && cond(t.checkCond);
    if (t.refDelay)
      later(false, from, to, c, t.refDelay);
    else
      violation = t.check.reference(now, from, to, c) || violation;
  }
  if (t.dataExpr != kNone32 && transition(t.dataExpr, t.dataPlace, t.lastData, t.seenData, from, to)) {
    bool c = cond(t.dataCond) && cond(t.stampCond);
    if (t.dataDelay)
      later(true, from, to, c, t.dataDelay);
    else
      violation = t.check.data(now, from, to, c) || violation;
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
  schedule(d, {.kind = Event::TimingTimer, .a = id, .x = ++t.timerGen});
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
  runTimeWarning(t.node,
                 "timing violation of `" + t.name + "` in " + scopes[t.scope].path + " at time " + std::to_string(now));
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
// 15.5.1: with negative limits, each signal of the module's $setuphold and $recrem checks
// gets one delayed copy, delayed so that every check's limits, adjusted by the delays,
// are not negative. The window around the reference (setup or removal before it, hold or
// recovery after it) is unchanged; only the moment the check sees it moves.
void Kernel::negativeTimingDelays(size_t firstCheck, size_t last) {
  bool any = false;
  for (size_t i = firstCheck; i < last; ++i)
    any = any || (timingChecks[i].hasSigned && (timingChecks[i].rawLimit < 0 || timingChecks[i].rawLimit2 < 0));
  if (!any) return;
  std::unordered_map<uint32_t, int64_t> delay;
  auto before = [](const TimingCheckRt& t) {
    return t.check.spec().kind == sim::TimingCheckKind::Setuphold ? t.rawLimit : t.rawLimit2;
  };
  auto after = [](const TimingCheckRt& t) {
    return t.check.spec().kind == sim::TimingCheckKind::Setuphold ? t.rawLimit2 : t.rawLimit;
  };
  for (int round = 0; round < 64; ++round) {
    bool changed = false;
    for (size_t i = firstCheck; i < last; ++i) {
      const TimingCheckRt& t = timingChecks[i];
      if (!t.hasSigned || t.refSig == kNone32 || t.dataSig == kNone32) continue;
      int64_t& dr = delay[t.refSig];
      int64_t& dd = delay[t.dataSig];
      if (before(t) + dr - dd < 0) dr = dd - before(t), changed = true;
      if (after(t) - dr + dd < 0) dd = dr - after(t), changed = true;
    }
    if (!changed) break;
  }
  for (size_t i = firstCheck; i < last; ++i) {
    TimingCheckRt& t = timingChecks[i];
    if (!t.hasSigned || t.refSig == kNone32 || t.dataSig == kNone32) continue;
    int64_t dr = delay[t.refSig], dd = delay[t.dataSig];
    int64_t b = before(t) + dr - dd, a = after(t) - dr + dd;
    if (b < 0 || a < 0) continue;  // no consistent delays: the limits stay as clamped
    sim::TimingCheckSpec spec = t.check.spec();
    bool setuphold = spec.kind == sim::TimingCheckKind::Setuphold;
    (setuphold ? spec.limit : spec.limit2) = static_cast<uint64_t>(b);
    (setuphold ? spec.limit2 : spec.limit) = static_cast<uint64_t>(a);
    spec.openAtReference = (b == 0 || a == 0) && (dr != 0 || dd != 0);
    t.check.setSpec(spec);
    t.refDelay = static_cast<uint64_t>(std::max<int64_t>(dr, 0));
    t.dataDelay = static_cast<uint64_t>(std::max<int64_t>(dd, 0));
  }
}

}  // namespace vams::dig
