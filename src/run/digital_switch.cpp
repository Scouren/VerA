// The digital simulator: bidirectional pass switches (IEEE 1364-2005 7.6, 7.7, 7.12, 7.13).
//
// tran, rtran, tranif0/1 and rtranif0/1 join net bits into one node while they conduct.
// The nets a conducting switch joins are resolved together (switch processing, 11.6.4):
// each bit starts with what its own drivers and its net type give it, then the values
// flow through the switches until nothing changes (a resistive switch lowers the
// strength it passes, 7.12; a switch whose control is x or z passes a value that may
// also be high impedance, 7.13).
#include <algorithm>

#include "digital_sim.h"

namespace vams::dig {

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

void Sim::bindSwitch(uint32_t scope, uint32_t node, TK kw) {
  bool enable = kw == TK::KwTranif0 || kw == TK::KwTranif1 || kw == TK::KwRtranif0 || kw == TK::KwRtranif1;
  bool resistive = kw == TK::KwRtran || kw == TK::KwRtranif0 || kw == TK::KwRtranif1;
  bool activeHigh = kw == TK::KwTranif1 || kw == TK::KwRtranif1;
  std::string kwText(tokText(ast.mainToken(NodeId(node))));
  uint32_t delay[3] = {kNone32, kNone32, kNone32};
  uint8_t nDelays = 0;
  bool saved = implicitNetsAllowed;
  implicitNetsAllowed = true;
  for (uint32_t c : ast.list(NodeId(node))) {
    if (kind(c) == NodeKind::Strength) {
      err(DiagId::DigNotAllowed, c).arg("a drive strength").arg("on `" + kwText + "`: a pass switch has none (IEEE 1364-2005 7.1)");
      continue;
    }
    if (kind(c) == NodeKind::Delay) {
      if (!enable) {
        err(DiagId::DigNotAllowed, c).arg("a delay").arg("on `" + kwText + "`: tran and rtran take no delay (IEEE 1364-2005 7.14)");
        continue;
      }
      nDelays = static_cast<uint8_t>(delayExprs(scope, c, delay));
      if (nDelays > 2) err(DiagId::DigNotAllowed, c).arg("a third delay").arg("on `" + kwText + "`: it takes turn-on and turn-off delays (IEEE 1364-2005 7.14)");
      continue;
    }
    if (kind(c) != NodeKind::InstanceBody) continue;
    std::vector<uint32_t> terms;
    uint32_t rangeNode = 0;
    for (uint32_t t : ast.list(NodeId(c))) {
      if (kind(t) == NodeKind::Range) rangeNode = t;
      else terms.push_back(t);
    }
    size_t want = enable ? 3 : 2;
    bool blank = false;
    for (uint32_t t : terms) blank = blank || kind(t) == NodeKind::EmptyArg || kind(t) == NodeKind::PortConn;
    if (terms.size() != want || blank) {
      err(DiagId::DigInstanceRule, c).arg(kwText).arg("`" + kwText + "` has " + std::to_string(want) + " terminals, connected by position (IEEE 1364-2005 7.6, 7.7)");
      continue;
    }
    uint32_t count = 1;
    if (rangeNode) {
      Dim r;
      if (!evalRange(scope, rangeNode, r)) continue;
      count = r.size();
    }
    uint32_t la = bindLval(scope, terms[0], true, false), lb = bindLval(scope, terms[1], true, false);
    if (lvals[la].obj == kNone32 || lvals[lb].obj == kNone32) continue;
    uint32_t ctl = kNone32;
    if (enable) {
      uint32_t e = bindSelf(scope, terms[2], false);
      if (exprs[e].isReal()) {
        err(DiagId::DigRealOperand, terms[2]).arg(kwText).label("a switch terminal cannot be a real");
        continue;
      }
      ctl = finish(e);
    }
    std::vector<ResolvedLval> ra, rb;
    resolveLval(la, ra);
    resolveLval(lb, rb);
    if (ra.size() != 1 || rb.size() != 1 || !ra[0].valid || !rb[0].valid) {
      err(DiagId::DigInstanceRule, c).arg(kwText).arg("the inout terminals of a pass switch are nets or constant selects of nets (IEEE 1364-2005 A.3.3)");
      continue;
    }
    uint32_t wa = ra[0].width, wb = rb[0].width;
    if (count == 1 && (wa != 1 || wb != 1) && wa != wb) {
      err(DiagId::DigInstanceRule, c).arg(kwText).arg("the two inout terminals have different widths");
      continue;
    }
    uint32_t bits = count > 1 ? count : std::max(wa, wb);
    for (uint32_t k = 0; k < bits; ++k) {
      SwitchRt sw;
      sw.scope = scope;
      sw.node = c;
      sw.resistive = resistive;
      sw.enable = enable;
      sw.activeHigh = activeHigh;
      sw.a = Terminal{ra[0].obj, ra[0].elem, ra[0].lo + (wa > 1 ? k : 0)};
      sw.b = Terminal{rb[0].obj, rb[0].elem, rb[0].lo + (wb > 1 ? k : 0)};
      if (ctl != kNone32) {
        uint32_t e = ctl;
        if (exprs[ctl].width > 1) {   // an array of switches takes its bit of the control
          Expr part;
          part.op = EOp::PartSel;
          part.width = 1;
          part.a = ctl;
          part.b = count > 1 && exprs[ctl].width == count ? k : 0;
          part.node = terms[2];
          e = addExpr(part);
        }
        sw.ctl = e;
        sw.delays = nDelays;
        for (int i = 0; i < 3; ++i) sw.delay[i] = delay[i];
      }
      uint32_t id = static_cast<uint32_t>(switches.size());
      switches.push_back(sw);
      for (uint32_t o : {sw.a.obj, sw.b.obj}) {
        if (objSwitches.size() <= o) objSwitches.resize(objects.size());
        objSwitches[o].push_back(id);
      }
      if (sw.ctl != kNone32) {
        std::vector<uint32_t> objs;
        collectReads(sw.ctl, objs);
        std::sort(objs.begin(), objs.end());
        objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
        for (uint32_t o : objs) watch(o, Watch{Watch::Switch, id});
      }
    }
  }
  implicitNetsAllowed = saved;
}

// The control of a tranif changed: its conduction state follows, after its delay.
void Sim::switchControl(uint32_t id) {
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

void Sim::applySwitchState(uint32_t id, uint8_t state) {
  SwitchRt& sw = switches[id];
  sw.hasPending = false;
  if (sw.state == state) return;
  sw.state = state;
  resolveNet(sw.a.obj, sw.a.elem);
}

// Resolves every net bit joined to (obj, elem) through switches.
void Sim::solveSwitchGroup(uint32_t obj0, uint32_t elem0) {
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
      bool mayB = !chargePass || floating[ib][pb], mayA = !chargePass || floating[ia][pa];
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

}  // namespace vams::dig
