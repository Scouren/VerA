// The planner (planner.h): gates and nets with several drivers become assignments, where nobody can tell: a gate
// is the function that it computes, after the same delay (7.2, 7.3); `en ? d : 'bz` beside others, pulls and wired nets are
// one EOp::Resolve per net (4.6, 7.10).
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <map>
#include <ranges>

#include "planner.h"

namespace vams::dig::planning {

void Planner::lowerGates() {
  std::vector<uint32_t> now(k.gates.size(), kNone32);
  uint32_t kept = 0;
  auto add = [&](EOp op, uint32_t a, uint32_t b, uint32_t node) {
    Expr e;
    e.op = op, e.width = 1, e.a = a, e.b = b, e.node = node;
    k.exprs.push_back(e);
    return static_cast<uint32_t>(k.exprs.size() - 1);
  };
  std::vector<Gate> rest;
  for (uint32_t i = 0; i < k.gates.size(); ++i) {
    Gate& g = k.gates[i];
    bool logic = g.kind <= GateKind::Not && g.str0 == 6 && g.str1 == 6 && g.outputs.size() == g.outDrivers.size() &&
                 !g.inputs.empty();
    for (uint32_t e : g.inputs) logic = logic && k.exprs[e].width == 1;
    if (!logic) {
      now[i] = kept++;
      rest.push_back(std::move(g));
      continue;
    }
    bool one = g.kind == GateKind::Buf || g.kind == GateKind::Not;
    EOp op = g.kind == GateKind::And || g.kind == GateKind::Nand ? EOp::BitAnd
             : g.kind == GateKind::Or || g.kind == GateKind::Nor ? EOp::BitOr
                                                                 : EOp::BitXor;
    bool inverted =
        g.kind == GateKind::Nand || g.kind == GateKind::Nor || g.kind == GateKind::Xnor || g.kind == GateKind::Not;
    uint32_t e = g.inputs[0];
    for (size_t n = 1; n < g.inputs.size() && !one; ++n) e = add(op, e, g.inputs[n], g.node);
    if (inverted)
      e = add(EOp::BitNot, e, 0, g.node);
    else if (one || g.inputs.size() == 1)
      e = add(EOp::BitNot, add(EOp::BitNot, e, 0, g.node), 0, g.node);
    for (size_t o = 0; o < g.outputs.size(); ++o) {
      ContAssign a;
      a.lval = g.outputs[o], a.expr = e, a.scope = g.scope, a.node = g.node;
      std::copy(std::begin(g.delay), std::end(g.delay), a.delay), a.delays = g.delays;
      a.drivers.push_back(g.outDrivers[o]);
      const uint32_t id = static_cast<uint32_t>(k.assigns.size());
      k.assigns.push_back(std::move(a));
      std::vector<uint32_t> objs;
      k.collectReads(e, objs);
      std::sort(objs.begin(), objs.end());
      objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
      for (uint32_t r : objs) k.watch(r, Watch{Watch::Assign, id});
    }
  }
  const bool all = rest.size() == k.gates.size();
  k.gates = std::move(rest);
  if (all) return;
  for (std::vector<Watch>& ws : k.watchers) {
    std::erase_if(ws, [&](const Watch& w) { return w.kind == Watch::Gate && now[w.id] == kNone32; });
    for (Watch& w : ws)
      if (w.kind == Watch::Gate) w.id = now[w.id];
  }
}

bool Planner::plainNet(NetType t) {
  return t == NetType::Wire || t == NetType::Tri || t == NetType::Uwire || t == NetType::None;
}

bool Planner::sharesNets() const {
  if (std::ranges::any_of(k.gates,
                          [](const Gate& g) {
                            return (g.kind >= GateKind::Bufif0 && g.kind <= GateKind::Notif1) ||
                                   g.kind == GateKind::Pullup || g.kind == GateKind::Pulldown;
                          }) ||
      std::ranges::any_of(k.drivers, [](const Driver& d) { return d.str0 != 6 || d.str1 != 6; }) ||
      std::ranges::any_of(k.objects, [](const Object& o) { return o.kind == ObjKind::Net && !plainNet(o.net); }))
    return true;
  for (const std::vector<uint32_t>& ds : k.objDrivers)
    for (size_t i = 1; i < ds.size(); ++i) {
      const Driver &p = k.drivers[ds[i - 1]], &q = k.drivers[ds[i]];
      if (p.elem > q.elem || (p.elem == q.elem && p.lo >= q.lo))
        return true;  // (in rising order no two are of the same bits)
    }
  return false;
}

// Places of one bit side by side whose gates are switched by the same signals, `bufif1 g[7:0](bus, data, on)`, are one
// place: its drivers then have a value of many bits. The drivers of each place, bit by bit from the lowest.
std::vector<Planner::Shared> Planner::sideBySide(const Rewriter& w, const Places& places,
                                                 const std::vector<uint32_t>& gateOf,
                                                 const std::vector<uint8_t>& pull) const {
  auto switched = [&](const std::vector<uint32_t>& drivers) {
    std::vector<uint32_t> text;
    for (uint32_t d : drivers) {
      if (gateOf[d] == kNone32) return std::vector<uint32_t>();
      const Gate& g = k.gates[gateOf[d]];
      text.push_back(static_cast<uint32_t>(g.kind)), spell(w, g.inputs[1], text);
    }
    return text;
  };
  std::vector<Shared> all;
  std::vector<uint32_t> last;
  for (auto& [at, drivers] : places) {
    const auto [elem, lo, width] = at;
    std::vector<uint32_t> text = width == 1 ? switched(drivers) : std::vector<uint32_t>();
    if (!text.empty() && text == last && all.back().elem == elem && all.back().width < 64 &&
        all.back().lo + static_cast<int32_t>(all.back().width) == lo &&
        pull[static_cast<uint32_t>(lo)] == pull[static_cast<uint32_t>(all.back().lo)])
      ++all.back().width, all.back().drivers.push_back(drivers);
    else
      all.push_back({elem, lo, width, {drivers}});
    last = std::move(text);
  }
  return all;
}

// The values of one bit that gates drive on bits side by side, the lowest first, as one.
uint32_t Planner::joined(Rewriter& w, const std::vector<uint32_t>& bits) {
  if (bits.size() == 1) return bits[0];
  Expr all = k.exprs[bits[0]];  // bits of one variable one after the other are a part of it
  uint32_t of = kNone32;
  int64_t from = 0;
  for (size_t i = 0; i < bits.size(); ++i) {
    const Expr& e = k.exprs[bits[i]];
    elab::I128 v = 0;
    bool constant = false;
    const bool part = e.op == EOp::PartSel || (e.op == EOp::BitSel && constIndex(e.b, v, constant));
    const int64_t at = !part                  ? -1
                       : e.op == EOp::PartSel ? static_cast<int32_t>(e.b)
                                              : elab::dimAt(k.extra, e.c).offset(v);
    if (at < 0 || k.exprs[e.a].op != EOp::Read || (i && (k.exprs[e.a].a != of || at != from + int64_t(i)))) {
      of = kNone32;
      break;
    }
    if (!i) of = k.exprs[e.a].a, from = at;
  }
  if (of != kNone32 && uint64_t(from) + bits.size() <= k.objects[of].width) {
    all.op = EOp::PartSel, all.b = static_cast<uint32_t>(from), all.c = 0;
  } else {
    all.op = EOp::Concat, all.a = static_cast<uint32_t>(k.extra.size()), all.b = all.c = 0;
    k.extra.push_back(static_cast<uint32_t>(bits.size()));
    for (size_t i = bits.size(); i-- > 0;) k.extra.push_back(bits[i]);
  }
  all.width = static_cast<uint32_t>(bits.size()), all.flags = 0;
  return w.add(all);
}

void Planner::lowerTristates() {
  ranged.assign(k.objects.size(), 0), resolved.assign(k.objects.size(), 0);
  if (!sharesNets()) return;
  for (const Code& c : k.codes)
    for (const Instr& in : c.ins)
      if (in.op == SOp::SysTask && !(in.a & kUserSys)) {
        for (uint32_t i = 0; i < k.extra[in.b]; ++i)
          if (const Expr& e = k.exprs[k.extra[in.b + 1 + i]]; e.op == EOp::Const && (e.flags & elab::EF_String)) {
            std::string t = lv::toChars(k.consts[e.a]);
            for (size_t at = t.find('%'); at != std::string::npos; at = t.find('%', at + 1)) {
              size_t j = at + 1;
              while (j < t.size() && (t[j] == '-' || (t[j] >= '0' && t[j] <= '9'))) ++j;
              if (j < t.size() && (t[j] == 'v' || t[j] == 'V')) return;
              at = std::max(at, j - 1) + (j < t.size() && t[j] == '%');
            }
          }
      }
  findWeak();
  std::vector<uint32_t> ownerOf(k.drivers.size(), kNone32), gateOf(k.drivers.size(), kNone32);
  for (uint32_t i = 0; i < k.assigns.size(); ++i)
    for (uint32_t d : k.assigns[i].drivers) ownerOf[d] = i;
  for (uint32_t i = 0; i < k.gates.size(); ++i)
    for (uint32_t d : k.gates[i].outDrivers) gateOf[d] = i;
  std::vector<uint8_t> gone(k.gates.size(), 0);
  known.assign(k.exprs.size(), -1);
  // One gate has one output: a gate is replaced with its net or not at all.
  auto good = [&](uint32_t d, uint32_t o) {
    const Driver& dr = k.drivers[d];
    if (dr.str0 != 6 || dr.str1 != 6 || !dr.strength.empty() || dr.lo < 0 ||
        uint64_t(dr.lo) + dr.width > k.objects[o].width || dr.width > kWidest)
      return false;
    if (gateOf[d] != kNone32) {
      const Gate& g = k.gates[gateOf[d]];
      return g.kind >= GateKind::Bufif0 && g.kind <= GateKind::Notif1 && g.delays == 0 && g.str0 == 6 && g.str1 == 6 &&
             g.outDrivers.size() == 1 && g.inputs.size() == 2 && k.exprs[g.inputs[0]].width == 1 &&
             k.exprs[g.inputs[1]].width == 1 && fusable(g.inputs[0]) && fusable(g.inputs[1]);
    }
    if (ownerOf[d] == kNone32) return false;
    const ContAssign& a = k.assigns[ownerOf[d]];
    return !a.collapsed && !a.delays && !a.sdfDelay && !a.isReal && a.str0 == 6 && a.str1 == 6 &&
           !(a.isPort && readsWeak(a.expr)) && (a.pathOut == kNone32 || a.pathInside || k.portPaths.empty()) &&
           fusable(a.expr);
  };
  const uint32_t nObj = static_cast<uint32_t>(std::min(k.objects.size(), k.objDrivers.size()));
  Rewriter w(k);
  // A port that passes the net on to one with other drivers: these would tell 0 or nothing from x.
  std::vector<uint8_t> passed(k.objects.size(), 0);
  for (const Gate& g : k.gates) {  // ... and so does a switch, strengths and all (7.10)
    if (g.kind < GateKind::Nmos || g.kind > GateKind::Rcmos || g.inputs.empty()) continue;
    std::vector<uint32_t> objs;
    k.collectReads(g.inputs[0], objs);
    for (uint32_t o : objs) passed[k.rep(o)] = 1;
  }
  for (bool more = true; more;) {
    more = false;
    for (const ContAssign& a : k.assigns) {
      if (!a.isPort || a.collapsed) continue;
      bool shared = false;
      for (uint32_t d : a.drivers)
        if (const uint32_t t = k.drivers[d].obj; t != kNone32)
          shared = shared || passed[k.rep(t)] ||
                   (k.rep(t) < k.objDrivers.size() && k.objDrivers[k.rep(t)].size() > a.drivers.size());
      if (!shared) continue;
      std::vector<uint32_t> objs;
      k.collectReads(a.expr, objs);
      for (uint32_t o : objs)
        if (!std::exchange(passed[k.rep(o)], 1)) more = true;
    }
  }
  for (uint32_t o = 0; o < nObj; ++o) {
    if (const std::vector<uint32_t>& one = k.objDrivers[o];
        plainNet(k.objects[o].net) && (one.empty() || (one.size() == 1 && gateOf[one[0]] == kNone32 &&
                                                       k.drivers[one[0]].str0 == 6 && k.drivers[one[0]].str1 == 6)))
      continue;  // nothing shared
    const Object t = k.objects[o];
    std::vector<uint32_t> ds = k.objDrivers[o];
    const bool plain = plainNet(t.net);
    const uint32_t wired = t.net == NetType::Wand || t.net == NetType::Triand ? 3
                           : t.net == NetType::Wor || t.net == NetType::Trior ? 4
                                                                              : 0;
    if (ds.empty() || k.rep(o) != o || t.kind != ObjKind::Net ||
        (!plain && !wired && t.net != NetType::Tri0 && t.net != NetType::Tri1) || !cell(o) || k.netDelays.count(o) ||
        (o < k.objSwitches.size() && !k.objSwitches[o].empty()))
      continue;
    Places places;
    bool all = true, some = !plain;
    // What pulls it, bit by bit: 1 to 1, 2 to 0.
    std::vector<uint8_t> pull(t.width, t.net == NetType::Tri1 ? 1 : t.net == NetType::Tri0 ? 2 : 0);
    std::vector<uint32_t> weaker;
    std::erase_if(ds, [&](uint32_t d) {
      const int8_t to = pulls(d, gateOf, ownerOf);
      if (!to) return false;
      const Driver& dr = k.drivers[d];
      weaker.push_back(d), some = true;
      all = all && t.count == 1 && dr.lo >= 0 && uint64_t(dr.lo) + dr.width <= t.width && !wired;
      for (uint32_t i = 0; i < dr.width && all; ++i) {
        const uint8_t mine = to > 0 ? to : pullOf(d, ownerOf, i);  // (a constant of many bits)
        uint8_t& was = pull[static_cast<uint32_t>(dr.lo) + i];
        all = mine && (!was || was == mine), was = mine;
      }
      return true;
    });
    const bool pulled = std::ranges::any_of(pull, [](uint8_t v) { return v != 0; });
    if (ds.empty() || (t.count > 1 && !plain)) continue;
    for (uint32_t d : ds) {
      const Driver& dr = k.drivers[d];
      std::vector<uint32_t>& same = places[{dr.elem, dr.lo, dr.width}];
      same.push_back(d);
      some = some || same.size() > 1 || gateOf[d] != kNone32;
      all = all && dr.elem < t.count;
    }
    if (!some || !all) continue;
    std::tuple<uint32_t, int64_t> end{0, 0};
    for (auto& [at, same] : places) {  // no two that overlap in part
      const auto [elem, lo, width] = at;
      all = all && !(std::get<0>(end) == elem && lo < std::get<1>(end));
      end = {elem, int64_t(lo) + width};
      if (same.size() > 1 || gateOf[same[0]] != kNone32 || pulled || wired)
        for (uint32_t d : same) all = all && good(d, o);
      for (uint32_t i = 1; i < width && all; ++i)
        all = pull[static_cast<uint32_t>(lo) + i] == pull[static_cast<uint32_t>(lo)];
    }
    const bool gated = std::any_of(ds.begin(), ds.end(), [&](uint32_t d) { return gateOf[d] != kNone32; });
    if (!all || ((gated || pulled || wired) && passed[o])) continue;
    if (pulled) {  // the bits that nothing else drives
      std::vector<uint8_t> driven(t.width, 0);
      for (auto& [at, same] : places) std::fill_n(driven.begin() + std::get<1>(at), std::get<2>(at), 1);
      for (uint32_t b = 0; b < t.width; ++b)
        if (!driven[b] && pull[b]) places[{0, static_cast<int32_t>(b), 1}];
    }
    ranged[o] = gated || pulled || wired, resolved[o] = pulled || wired;
    for (uint32_t d : weaker) {
      std::erase(k.objDrivers[o], d);
      if (gateOf[d] != kNone32)
        gone[gateOf[d]] = 1;
      else
        k.assigns[ownerOf[d]].collapsed = true, k.assigns[ownerOf[d]].drivers.clear();
      k.drivers[d].obj = kNone32;
    }
    for (const Shared& at : sideBySide(w, places, gateOf, pull)) {
      const auto& [elem, lo, width, drivers] = at;
      const std::vector<uint32_t>& same = drivers[0];
      if (same.size() == 1 && gateOf[same[0]] == kNone32 && !pulled && !wired) continue;
      std::vector<uint32_t> list, reads;
      uint32_t scope = t.scope, node = 0;
      for (size_t i = 0; i < same.size(); ++i) {
        const uint32_t d = same[i];
        if (gateOf[d] != kNone32) {
          const Gate gate = k.gates[gateOf[d]];
          auto inverted = [&](uint32_t e) {
            Expr n;
            n.op = EOp::BitNot, n.width = k.exprs[e].width, n.a = e, n.node = gate.node;
            return w.add(n);
          };
          std::vector<uint32_t> values;
          for (const std::vector<uint32_t>& bit : drivers)
            values.push_back(k.gates[gateOf[bit[i]]].inputs[0]), gone[gateOf[bit[i]]] = 1;
          const bool inv = gate.kind == GateKind::Notif0 || gate.kind == GateKind::Notif1,
                     low = gate.kind == GateKind::Bufif0 || gate.kind == GateKind::Notif0;
          const uint32_t v = joined(w, values), en = gate.inputs[1];
          list.push_back(inv ? inverted(v) : v), list.push_back(low ? inverted(en) : en);
          scope = gate.scope, node = gate.node;
          continue;
        }
        const ContAssign& a = k.assigns[ownerOf[d]];
        scope = a.scope, node = a.node;
        const uint32_t own = w.object(o, width);
        k.objects[own].kind = ObjKind::Net, k.objects[own].net = NetType::Wire;
        k.drivers[d].obj = own, k.drivers[d].elem = 0, k.drivers[d].lo = 0;
        k.objDrivers.resize(k.objects.size());
        k.objDrivers[own].push_back(d);
        std::erase(k.objDrivers[o], d);
        Expr none;
        none.op = EOp::Empty;
        list.push_back(w.read(own, 0, node)), list.push_back(w.add(none));
      }
      for (const std::vector<uint32_t>& bit : drivers)
        for (uint32_t d : bit)
          if (gateOf[d] != kNone32) std::erase(k.objDrivers[o], d);
      Expr r;
      r.op = EOp::Resolve, r.width = width, r.a = static_cast<uint32_t>(k.extra.size()), r.node = node,
      r.c = wired ? wired : pull[static_cast<uint32_t>(lo)];
      k.extra.push_back(static_cast<uint32_t>(list.size()));
      k.extra.append(list.begin(), list.end());
      ContAssign a;
      a.expr = w.add(r), a.scope = scope, a.node = node;
      LVal l;
      l.op = LOp::Part, l.obj = o, l.width = width, l.a = static_cast<uint32_t>(lo), l.node = node;
      k.lvals.push_back(l);
      a.lval = static_cast<uint32_t>(k.lvals.size() - 1);
      Driver dr;
      dr.obj = o, dr.elem = elem, dr.lo = lo, dr.width = width, dr.value = LogicVec::filled(width, Bit::Z),
      dr.scope = scope;
      a.drivers.push_back(static_cast<uint32_t>(k.drivers.size()));
      k.objDrivers[o].push_back(a.drivers[0]);
      k.drivers.push_back(std::move(dr));
      ownerOf.push_back(static_cast<uint32_t>(k.assigns.size())), gateOf.push_back(kNone32);
      const uint32_t id = static_cast<uint32_t>(k.assigns.size()), expr = a.expr;
      k.assigns.push_back(std::move(a));
      k.collectReads(expr, reads);
      for (uint32_t& x : reads) x = k.rep(x);
      std::sort(reads.begin(), reads.end());
      reads.erase(std::unique(reads.begin(), reads.end()), reads.end());
      k.watchers.resize(k.objects.size());
      for (uint32_t x : reads) k.watch(x, Watch{Watch::Assign, id});
      known.resize(k.exprs.size(), -1);
    }
  }
  dropGates(gone);
  ranged.resize(k.objects.size(), 0), resolved.resize(k.objects.size(), 0);
  weak.clear();  // (found again)
}

int8_t Planner::pulls(uint32_t d, const std::vector<uint32_t>& gateOf, const std::vector<uint32_t>& ownerOf) {
  const Driver& dr = k.drivers[d];
  if (dr.str0 >= 6 || dr.str1 >= 6 || !dr.strength.empty()) return 0;
  if (gateOf[d] != kNone32) {
    const Gate& g = k.gates[gateOf[d]];
    return g.outDrivers.size() != 1                  ? 0
           : g.kind == GateKind::Pullup && dr.str1   ? 1
           : g.kind == GateKind::Pulldown && dr.str0 ? 2
                                                     : 0;
  }
  if (ownerOf[d] == kNone32 || !dr.str0 || !dr.str1) return 0;
  const ContAssign& a = k.assigns[ownerOf[d]];
  std::vector<uint32_t> objs;
  k.collectReads(a.expr, objs);
  if (!objs.empty() || a.collapsed || a.delays || a.sdfDelay || a.isReal || a.isPort || a.drivers.size() != 1 ||
      !fusable(a.expr) || k.evalVec(a.expr).hasUnknown())
    return 0;
  return -1;
}

uint8_t Planner::pullOf(uint32_t d, const std::vector<uint32_t>& ownerOf, uint32_t bit) {
  const LogicVec v = k.evalVec(k.assigns[ownerOf[d]].expr);
  return bit < v.width() && v.bit(bit) == Bit::One ? 1 : 2;
}

void Planner::dropGates(const std::vector<uint8_t>& gone) {
  if (std::find(gone.begin(), gone.end(), 1) == gone.end()) return;
  std::vector<uint32_t> now(k.gates.size(), kNone32);
  std::vector<Gate> rest;
  for (uint32_t i = 0; i < k.gates.size(); ++i)
    if (!gone[i]) now[i] = static_cast<uint32_t>(rest.size()), rest.push_back(std::move(k.gates[i]));
  k.gates = std::move(rest);
  for (std::vector<Watch>& ws : k.watchers) {
    std::erase_if(ws, [&](const Watch& w) { return w.kind == Watch::Gate && now[w.id] == kNone32; });
    for (Watch& w : ws)
      if (w.kind == Watch::Gate) w.id = now[w.id];
  }
}

uint8_t Planner::readsWeak(uint32_t expr) {
  if (weak.empty()) findWeak();
  std::vector<uint32_t> objs;
  k.collectReads(expr, objs);
  uint8_t is = 0;
  for (uint32_t o : objs)
    if (const uint8_t v = weak[k.rep(o)]; v && is != 1) is = v;
  return is;
}

void Planner::findWeak() {
  weak.assign(k.objects.size(), 0);
  for (uint32_t o = 0; o < weak.size(); ++o) {
    const Object& t = k.objects[o];
    const bool plain = plainNet(t.net);
    weak[o] = t.kind == ObjKind::Net && ((!plain && !(o < resolved.size() && resolved[o])) ||
                                         (o < k.objSwitches.size() && !k.objSwitches[o].empty()));
  }
  auto mark = [&](const Driver& d) {
    if (d.obj != kNone32) weak[k.rep(d.obj)] = 1;
  };
  for (const Driver& d : k.drivers)
    if (d.str0 != 6 || d.str1 != 6 || !d.strength.empty()) mark(d);
  for (uint32_t o = 0; o < ranged.size();
       ++o)  // (its value is x where a bufif may drive or not: nobody but another resolution can tell)
    if (ranged[o] && !weak[o]) weak[o] = 2;
  for (const Gate& g : k.gates)
    if ((g.kind >= GateKind::Bufif0 && g.kind <= GateKind::Rcmos) || g.kind == GateKind::Pullup ||
        g.kind == GateKind::Pulldown)
      for (uint32_t d : g.outDrivers) mark(k.drivers[d]);
  for (bool more = std::any_of(weak.begin(), weak.end(), [](uint8_t v) { return v != 0; }); more;) {
    more = false;
    for (const ContAssign& a : k.assigns) {
      if (!a.isPort || a.collapsed || a.isReal) continue;
      const uint8_t from = readsWeak(a.expr);
      for (uint32_t d : a.drivers) {
        if (!from || k.drivers[d].obj == kNone32) continue;
        uint8_t& to = weak[k.rep(k.drivers[d].obj)];
        if (to == 0 || (to == 2 && from == 1)) to = from, more = true;
      }
    }
  }
}

}  // namespace vams::dig::planning
