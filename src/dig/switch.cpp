// The digital simulator: bidirectional pass switches (IEEE 1364-2005 7.6, 7.7, 7.12, 7.13).
//
// tran, rtran, tranif0/1 and rtranif0/1 join net bits into one node while they conduct.
// The nets a conducting switch joins are resolved together (switch processing, 11.6.4):
// each bit starts with what its own drivers and its net type give it, then the values
// flow through the switches until nothing changes (a resistive switch lowers the
// strength it passes, 7.12; a switch whose control is x or z passes a value that may
// also be high impedance, 7.13).
#include <algorithm>

#include "vams/dig/kernel.h"

namespace vams::dig {

namespace {
// Table 7-14: the strength a resistive device passes.
int8_t reduce(int8_t s) {
  int a = s < 0 ? -s : s, r;
  switch (a) {
    case 7: r = 5; break;  // supply -> pull
    case 6: r = 5; break;  // strong -> pull
    case 5: r = 3; break;  // pull -> weak
    case 4: r = 2; break;  // large -> medium
    case 3: r = 2; break;  // weak -> medium
    case 2: r = 1; break;  // medium -> small
    case 1: r = 1; break;  // small -> small
    default: r = 0; break;
  }
  return static_cast<int8_t>(s < 0 ? -r : r);
}
sim::SRange passThrough(sim::SRange r, bool resistive, bool maybeOff) {
  auto unsupply = [](int8_t s) -> int8_t {
    return s == 7 ? 6 : s == -7 ? -6 : s;
  };  // 7.11: supply becomes strong
  if (resistive)
    r = sim::SRange{reduce(r.lo), reduce(r.hi)};
  else
    r = sim::SRange{unsupply(r.lo), unsupply(r.hi)};
  if (maybeOff) r = sim::SRange{std::min<int8_t>(r.lo, 0), std::max<int8_t>(r.hi, 0)};
  return r;
}
}  // namespace

// The control of a tranif changed: its conduction state follows, after its delay.
void Kernel::switchControl(uint32_t id) {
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
  schedule(now + d, {.kind = Event::SwitchState, .a = id, .b = state, .x = ++sw.generation});
}

void Kernel::applySwitchState(uint32_t id, uint8_t state) {
  SwitchRt& sw = switches[id];
  sw.hasPending = false;
  if (sw.state == state) return;
  sw.state = state;
  resolveNet(sw.a.obj, sw.a.elem);
}

// Resolves every net bit joined to (obj, elem) through switches.
void Kernel::solveSwitchGroup(uint32_t obj0, uint32_t elem0) {
  // The vectors of the group: found through every switch (conducting or not, so that a
  // switch turning off also gives each side its own value back).
  struct Vec {
    uint32_t obj, elem;
    std::vector<sim::SRange> own, val;
    std::vector<uint8_t> forced;  // per bit, where the net has a force: it keeps that value, and passes it on (9.3.2)
  };
  std::vector<Vec> vecs;
  auto indexOf = [&](uint32_t o, uint32_t e) -> size_t {
    for (size_t i = 0; i < vecs.size(); ++i)
      if (vecs[i].obj == o && vecs[i].elem == e) return i;
    return SIZE_MAX;
  };
  std::vector<uint32_t> sws;
  vecs.push_back(Vec{rep(obj0), elem0, {}, {}, {}});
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
        if (indexOf(t.obj, t.elem) == SIZE_MAX) vecs.push_back(Vec{t.obj, t.elem, {}, {}, {}});
    }
  }
  for (Vec& v : vecs) {
    v.own = ownRanges(v.obj, v.elem);
    if (const auto it = objOverrides.find(v.obj); it != objOverrides.end()) {
      v.forced.resize(v.own.size());
      for (uint32_t id : it->second)
        if (const OverrideRt& f = overrides[id]; f.force && f.elem == v.elem && f.value.width() == f.width)
          for (uint32_t i = 0; i < f.width; ++i)
            v.own[f.lo + i] = sim::rangeOf(f.value.bit(i), 6, 6), v.forced[f.lo + i] = 1;
    }
    v.val = v.own;
  }
  // An inout port and the net it is connected to are one net: a force of either is one of both.
  for (bool more = !objOverrides.empty(); more;) {
    more = false;
    for (uint32_t s : sws) {
      const SwitchRt& sw = switches[s];
      if (!sw.isPort || sw.a.lo < 0 || sw.b.lo < 0) continue;
      Vec &a = vecs[indexOf(rep(sw.a.obj), sw.a.elem)], &b = vecs[indexOf(rep(sw.b.obj), sw.b.elem)];
      const size_t i = static_cast<size_t>(sw.a.lo), j = static_cast<size_t>(sw.b.lo);
      if (i >= a.own.size() || j >= b.own.size()) continue;
      const auto spread = [&](Vec& from, size_t f, Vec& to, size_t t) {
        if (from.forced.empty() || !from.forced[f] || (!to.forced.empty() && to.forced[t])) return;
        to.forced.resize(to.own.size());
        to.own[t] = to.val[t] = from.own[f], to.forced[t] = 1;
        more = true;
      };
      spread(a, i, b, j), spread(b, j, a, i);
    }
  }
  // Relaxation: a value through a conducting switch joins the other side's. A second pass
  // shares the charge of trireg nets among the bits no driver reaches (7.13.2): only those
  // bits change in it.
  std::vector<std::vector<uint8_t>> floating(vecs.size());
  auto relax = [&](bool chargePass) {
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
        const auto open = [&](size_t v, int64_t bit) {
          return (!chargePass || floating[v][bit]) && (vecs[v].forced.empty() || !vecs[v].forced[bit]);
        };
        const bool mayB = open(ib, pb), mayA = open(ia, pa);
        if (mayB && !(nb == vecs[ib].val[pb])) vecs[ib].val[pb] = nb, changed = true;
        if (mayA && !(na == vecs[ia].val[pa])) vecs[ia].val[pa] = na, changed = true;
      }
      if (!changed) break;
    }
  };
  relax(false);
  bool anyCharge = false;
  for (size_t k = 0; k < vecs.size(); ++k) {
    const Object& o = objects[vecs[k].obj];
    floating[k].assign(vecs[k].val.size(), 0);
    const LogicVec& old = objVal(vecs[k].obj, vecs[k].elem);
    for (size_t i = 0; i < vecs[k].val.size(); ++i) {
      if (vecs[k].val[i].lo != 0 || vecs[k].val[i].hi != 0) continue;
      floating[k][i] = 1;
      if (o.net == NetType::Trireg && i < old.width()) {
        vecs[k].val[i] = sim::resolveBit({}, sim::NetKind::Trireg, old.bit(static_cast<uint32_t>(i)), o.chargeStrength);
        anyCharge = true;
      }
    }
  }
  if (anyCharge) relax(true);
  const uint64_t mine = ++switchSolves_;
  for (Vec& v : vecs) {
    // A net that has changed may have turned a switch, and that has solved a group itself, this one perhaps: what is left here is old.
    if (switchSolves_ != mine) return solveSwitchGroup(obj0, elem0);
    const Object& o = objects[v.obj];
    LogicVec nv = LogicVec::filled(o.width, Bit::Z);
    std::vector<uint8_t> packed(o.width);
    const LogicVec& old = objVal(v.obj, v.elem);
    const uint64_t key = (uint64_t(v.obj) << 32) | v.elem;
    const auto before = netStrength.find(key);
    for (uint32_t i = 0; i < o.width && i < v.val.size(); ++i) {
      sim::SRange r = v.val[i];
      if (o.net == NetType::Trireg)
        r = sim::withCharge(r,
                            before != netStrength.end() && i < before->second.size()
                                ? sim::unpackRange(before->second[i])
                                : sim::rangeOf(old.bit(i), o.chargeStrength, o.chargeStrength),
                            o.chargeStrength);
      if (o.net == NetType::Trireg && r.lo == 0 && r.hi == 0)
        r = sim::resolveBit({}, sim::NetKind::Trireg, old.bit(i), o.chargeStrength);
      nv.setBit(i, sim::valueOf(r));
      packed[i] = sim::packRange(r);
    }
    if (!objOverrides.empty()) applyNetForces(v.obj, v.elem, nv);
    auto it = netStrength.find(key);
    bool strengthOnly = it == netStrength.end() || it->second != packed;
    netStrength[key] = std::move(packed);
    LogicVec& cur = objVal(v.obj, v.elem);
    if (cur == nv) {
      if (strengthOnly) strengthChanged(v.obj);
      continue;
    }
    netMoves(v.obj, v.elem);
    cur = std::move(nv);
    changed(v.obj);
  }
}
}  // namespace vams::dig
