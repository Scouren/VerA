// The planner (planner.h): the design's text rewritten before the plan is made of it (`rewrite` first): calls and loops
// written out (rewrite.h), a vector in pieces that each have one clock, a net for the value of an edge's expression,
// user-defined primitives (udp_plan.cpp), and what nobody can see left out (`dropDead`).
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <map>
#include <ranges>

#include "planner.h"

namespace vams::dig::planning {

uint8_t Planner::dumped() const {
  if (std::ranges::none_of(k.codes, [](const Code& c) { return std::ranges::any_of(c.ins, dumps); })) return 0;
  std::vector<uint8_t> starts(k.codes.size(), 0);
  for (uint32_t i = 0; i < k.processes.size(); ++i)
    starts[k.processes[i].first] = !(i < k.processIsAlways.size() && k.processIsAlways[i]);
  uint8_t is = 0;
  for (uint32_t c = 0; c < k.codes.size(); ++c) {
    bool waits = !starts[c];
    for (uint32_t pc = 0; pc < k.codes[c].ins.size(); ++pc) {
      const Instr& in = k.codes[c].ins[pc];
      waits = waits || in.op == SOp::Delay || in.op == SOp::WaitEvent || in.op == SOp::WaitCond || in.op == SOp::Fork ||
              in.op == SOp::CallTask;
      if (!dumps(in) || static_cast<Sys>(in.a) != Sys::Dumpvars) continue;
      const bool again = std::any_of(k.codes[c].ins.begin() + pc, k.codes[c].ins.end(),
                                     [&](const Instr& j) { return j.op == SOp::Jump && j.a <= pc; });
      is = std::max(is, waits || again ? uint8_t(2) : uint8_t(1));
    }
  }
  return is;
}

void Planner::findDumped() {
  std::vector<std::pair<uint32_t, int64_t>> from;
  std::vector<uint32_t> objs;
  for (const Code& c : k.codes)
    for (const Instr& in : c.ins) {
      if (!dumps(in) || static_cast<Sys>(in.a) != Sys::Dumpvars) continue;
      const uint32_t n = k.extra[in.b], *args = &k.extra[in.b + 1];
      int64_t levels = 0;
      if (n && k.exprs[args[0]].op == EOp::Const && !lv::toInt64(k.consts[k.exprs[args[0]].a], false, levels))
        levels = 0;
      if (n <= 1)
        for (uint32_t t : k.topScopes) from.emplace_back(t, levels);
      for (uint32_t i = 1; i < n; ++i)
        if (const Expr& e = k.exprs[args[i]]; e.op == EOp::Scope)
          from.emplace_back(e.a, levels);
        else if (e.op == EOp::Read)
          objs.push_back(e.a);
    }
  if (from.empty() && objs.empty()) return;
  p.dumped.assign(k.objects.size(), 0);
  const std::vector<uint8_t> selected = k.dumpSelects(from, objs);
  for (uint32_t o = 0; o < selected.size() && o < p.madeObjects; ++o)
    if (selected[o] && k.objects[o].dims.empty()) p.dumped[k.rep(o)] = 1;
  p.shows = std::ranges::any_of(k.codes, [&](const Code& c) {
    return std::ranges::any_of(
        c.ins, [&](const Instr& in) { return in.op == SOp::Show && p.dumped[k.rep(k.lvals[in.a].obj)]; });
  });
}

void Planner::spell(const Rewriter& w, uint32_t id, std::vector<uint32_t>& to) const {
  const Expr& e = k.exprs[id];
  to.insert(to.end(), {static_cast<uint32_t>(e.op), e.width, e.flags});
  if (e.op == EOp::Const) {
    const LogicVec& v = k.consts[e.a];
    for (uint32_t i = 0; i < v.words(); ++i)
      to.insert(to.end(), {static_cast<uint32_t>(v.a()[i]), static_cast<uint32_t>(v.a()[i] >> 32),
                           static_cast<uint32_t>(v.b()[i]), static_cast<uint32_t>(v.b()[i] >> 32)});
    return;
  }
  if (e.op == EOp::Read || e.op == EOp::ReadElem) to.push_back(k.rep(e.a));
  if (e.op == EOp::PartSel) to.push_back(e.b);
  if (e.op == EOp::Pow || (e.op >= EOp::Lt && e.op <= EOp::CaseNe)) to.push_back(e.c);
  if (e.op == EOp::IdxPartSel) to.push_back(k.extra[e.c + 4]);  // (the range is that of the variable)
  w.children(e, [&](uint32_t c) { spell(w, c, to); });
}

bool Planner::draws(const Rewriter& w, uint32_t id) const {
  const Expr& e = k.exprs[id];
  if (e.op == EOp::Call || (e.op == EOp::SysCall && !pure(static_cast<Sys>(e.a)))) return true;
  bool some = false;
  w.children(e, [&](uint32_t c) { some = some || draws(w, c); });
  return some;
}

void Planner::see(const Rewriter& w, uint32_t id, uint64_t bits, Seen& s) {
  if (!bits) return;
  const Expr e = k.exprs[id];
  const auto width = [&](uint32_t c) {
    return k.exprs[c].width;
  };
  const auto all = [&](uint32_t c) {
    see(w, c, ~uint64_t(0), s);
  };
  const auto look = [&](uint32_t o1, uint64_t m) {
    const uint32_t o = k.rep(o1);
    if (const uint32_t of = k.objects[o].width; of <= 64) m &= maskOf(of);
    if (m & ~s.live[o]) {
      s.live[o] |= m;
      s.todo.push_back(o);
    }
  };
  const bool some = e.width <= 64 && !e.isReal();
  if (some)
    bits &= maskOf(e.width);
  else
    bits = ~uint64_t(0);
  switch (e.op) {
    case EOp::Read: return look(e.a, some ? bits : ~uint64_t(0));
    case EOp::ReadElem:
      look(e.a, some ? bits : ~uint64_t(0));
      for (uint32_t i = 0; i < k.extra[e.b]; ++i) all(k.extra[e.b + 1 + i]);
      return;
    case EOp::PartSel: {
      const int64_t lo = static_cast<int32_t>(e.b);
      return width(e.a) > 64 || lo >= 64 || lo <= -64 ? all(e.a) : see(w, e.a, lo >= 0 ? bits << lo : bits >> -lo, s);
    }
    case EOp::BitSel: {
      elab::I128 v = 0;
      bool constant = false;
      const bool good = constIndex(e.b, v, constant);
      if (!constant || width(e.a) > 64) return all(e.a), all(e.b);
      const int64_t at = good ? elab::dimAt(k.extra, e.c).offset(v) : -1;
      return at >= 0 && at < 64 ? see(w, e.a, uint64_t(1) << at, s) : void();
    }
    case EOp::Concat: {
      uint64_t at = e.width;
      for (uint32_t i = 0; i < k.extra[e.a]; ++i) {
        const uint32_t c = k.extra[e.a + 1 + i];
        at -= width(c);
        if (some)
          see(w, c, bits >> at & maskOf(width(c)), s);
        else
          all(c);
      }
      return;
    }
    case EOp::BitAnd:
    case EOp::BitOr:
    case EOp::BitXor:
    case EOp::BitXnor: return see(w, e.a, bits, s), see(w, e.b, bits, s);
    case EOp::BitNot: return see(w, e.a, bits, s);
    case EOp::Cond: return all(e.a), see(w, e.b, bits, s), see(w, e.c, bits, s);
    case EOp::Resize:
      if (!some || width(e.a) > 64 || k.exprs[e.a].isReal()) return all(e.a);
      return see(w, e.a,
                 (bits & maskOf(width(e.a))) | (bits & ~maskOf(width(e.a)) ? uint64_t(1) << (width(e.a) - 1) : 0), s);
    default: break;  // (one unknown bit of an operand makes all of a sum unknown)
  }
  w.children(e, all);
}

void Planner::dropDead(Rewriter& w) {
  if (!k.closed || k.vpiWatching || !k.timingChecks.empty() || !k.paths.empty() ||
      std::ranges::any_of(k.codes, [](const Code& c) { return std::ranges::any_of(c.ins, dumps); }))
    return;  // (vpiWatching: a trial run, whose prints are gone: digital_trial.cpp)
  Seen s;
  s.live.assign(k.objects.size(), 0), s.last.assign(k.objects.size(), kNone32),
      s.given.reserve(k.assigns.size() + k.processes.size());
  const auto all = [&](uint32_t e) {
    see(w, e, ~uint64_t(0), s);
  };
  std::vector<uint8_t> plain(k.codes.size(),
                             0);  // (an `always` block: what it computes matters as much as what it writes)
  for (uint32_t i = 0; i < k.processes.size(); ++i) {
    const Code& c = k.codes[k.processes[i].first];
    plain[k.processes[i].first] = i < k.processIsAlways.size() && k.processIsAlways[i] && !c.ins.empty() &&
                                  c.ins[0].op == SOp::WaitEvent && runsThrough(c);
  }
  auto give = [&](auto&& self, uint32_t lval, uint32_t e, uint32_t at) -> void {
    const LVal& l = k.lvals[lval];
    if (l.op == LOp::Concat) {
      uint32_t from = at + l.width;
      for (uint32_t i = 0; i < k.extra[l.a]; ++i)
        from -= k.lvals[k.extra[l.a + 1 + i]].width, self(self, k.extra[l.a + 1 + i], e, from);
      return;
    }
    if (l.obj != kNone32) s.give(k.rep(l.obj), e, l.op == LOp::Whole || l.op == LOp::Elem ? at : kNone32, l.width);
  };
  const bool some =
      std::ranges::any_of(k.exprs, [&](const Expr& e) { return e.op == EOp::Call || e.op == EOp::SysCall; });
  const auto writes = [&](uint32_t c, const Instr& in) {
    return plain[c] && (in.op == SOp::Assign || in.op == SOp::AssignNB) && !k.exprs[in.b].isReal() &&
           !(some && draws(w, in.b));
  };
  for (uint32_t c = 0; c < k.codes.size(); ++c)
    for (const Instr& in : k.codes[c].ins) {
      const Args kinds = argsOf(in.op);
      const uint32_t ids[] = {in.a, in.b, in.c};
      const bool own = writes(c, in);
      for (int j = 0; j < 3; ++j) {
        if (kinds[j] == Arg::Expr && !(own && j == 1)) all(ids[j]);
        if (kinds[j] == Arg::Exprs || kinds[j] == Arg::Items)
          for (uint32_t n = 0; n < k.extra[ids[j]]; n += kinds[j] == Arg::Items ? 2 : 1) all(k.extra[ids[j] + 1 + n]);
        if (kinds[j] == Arg::Call)
          for (uint32_t n = 0; n < k.extra[ids[j]]; ++n) all(k.extra[ids[j] + 2 + 2 * n]);
        if (kinds[j] == Arg::Timing && ids[j] != kNone32) {
          if (k.extra[ids[j] + 1] == 1) all(k.extra[ids[j] + 2]);  // (else an event control: below)
          if (k.extra[ids[j] + 3] != kNone32) all(k.extra[ids[j] + 3]);
        }
        if (kinds[j] != Arg::LVal) continue;
        if (own) give(give, ids[j], in.b, 0);
        if (k.lvals[ids[j]].op == LOp::Whole) continue;
        w.eachTarget(ids[j], [&](uint32_t t) {
          const LVal& l = k.lvals[t];
          for (uint32_t i = 0; l.index != kNone32 && i < k.extra[l.index]; ++i) all(k.extra[l.index + 1 + i]);
          if (l.op == LOp::Bit || l.op == LOp::IdxPart) all(l.a);
        });
      }
    }
  for (const EventControl& ec : k.eventControls)
    for (const EventItem& it : ec.items) all(it.expr);
  for (uint32_t o = 0; o < k.watchers.size(); ++o)
    if (std::ranges::any_of(k.watchers[o],
                            [](const Watch& x) { return x.kind != Watch::Assign && x.kind != Watch::Gate; }))
      s.live[k.rep(o)] = ~uint64_t(0), s.todo.push_back(k.rep(o));
  for (uint32_t o = 0; o < k.objSwitches.size(); ++o)  // joined with another net
    if (!k.objSwitches[o].empty()) s.live[k.rep(o)] = ~uint64_t(0), s.todo.push_back(k.rep(o));
  for (const Gate& g : k.gates) {
    for (uint32_t d : g.outDrivers)
      if (k.drivers[d].obj != kNone32)
        for (uint32_t e : g.inputs) s.give(k.rep(k.drivers[d].obj), e, kNone32, 1);
    for (uint32_t e : g.delay)
      if (e != kNone32) all(e);
  }
  for (const ContAssign& a : k.assigns) {
    give(give, a.lval, a.expr, 0);
    for (uint32_t e : a.delay)
      if (e != kNone32) all(e);
  }
  while (!s.todo.empty()) {
    const uint32_t o = s.todo.back();
    s.todo.pop_back();
    for (uint32_t i = s.last[o]; i != kNone32; i = s.given[i].next) {
      const auto [e, at, width, before] = s.given[i];
      see(w, e,
          at == kNone32 || k.exprs[e].width > 64 || k.objects[o].width > 64 ? ~uint64_t(0)
                                                                            : (s.live[o] & maskOf(width)) << at,
          s);
    }
  }
  std::map<uint32_t, uint32_t> zeros;  // by width
  const auto zero = [&](uint32_t width) {
    const auto [it, isNew] = zeros.try_emplace(width, 0);
    if (isNew) it->second = w.constant(LogicVec(width, 0));
    return it->second;
  };
  for (uint32_t c = 0; c < k.codes.size(); ++c)
    for (uint32_t pc = 0; pc < k.codes[c].ins.size(); ++pc) {
      Instr& in = k.codes[c].ins[pc];
      if (!plain[c] || (in.op != SOp::Assign && in.op != SOp::AssignNB)) continue;
      if (const LVal& l = k.lvals[in.a]; l.obj != kNone32 && s.live[k.rep(l.obj)] == ~uint64_t(0)) continue;
      if (!writes(c, in)) continue;
      bool some = false;
      w.eachTarget(in.a,
                   [&](uint32_t t) { some = some || k.lvals[t].obj == kNone32 || s.live[k.rep(k.lvals[t].obj)]; });
      if (!some) {
        in.op = SOp::Jump, in.a = pc + 1, in.b = in.c = 0, in.flags = 0;
        continue;
      }
      const LVal l = k.lvals[in.a];
      if ((l.op != LOp::Whole && l.op != LOp::Elem) || l.width > 64 || k.exprs[in.b].width != l.width) continue;
      const uint64_t live = s.live[k.rep(l.obj)] & maskOf(l.width);
      if (live == maskOf(l.width)) continue;
      if (const Expr& value = k.exprs[in.b]; value.op == EOp::Const) {
        LogicVec v = k.consts[value.a];
        v.a()[0] &= live, v.b()[0] &= live;
        in.b = w.constant(std::move(v));
        continue;
      }
      // The live runs of its bits, zeros between them (`& mask` would make an x of a z).
      std::vector<uint32_t> parts;
      for (uint32_t end = l.width; end;) {  // from the top
        const bool on = live >> (end - 1) & 1;
        uint32_t lo = end - 1;
        while (lo && (live >> (lo - 1) & 1) == on) --lo;
        Expr e;
        e.op = EOp::PartSel, e.a = in.b, e.b = lo, e.width = end - lo, e.node = in.node;
        parts.push_back(on ? w.add(e) : zero(end - lo));
        end = lo;
      }
      if (parts.size() > 16) continue;
      Expr e;
      e.op = EOp::Concat, e.a = static_cast<uint32_t>(k.extra.size()), e.width = l.width, e.node = in.node;
      k.extra.push_back(static_cast<uint32_t>(parts.size()));
      k.extra.append(parts.begin(), parts.end());
      in.b = w.add(e);
    }
  std::vector<uint8_t> gone(k.gates.size(), 0);
  for (uint32_t i = 0; i < gone.size(); ++i)
    gone[i] = std::ranges::none_of(k.gates[i].outDrivers, [&](uint32_t d) {
      return k.drivers[d].obj == kNone32 || s.live[k.rep(k.drivers[d].obj)];
    });
  dropGates(gone);
  for (uint32_t o = 0; o < k.objects.size(); ++o) {
    const Object& d = k.objects[o];
    const uint64_t all1 = d.width > 64 ? ~uint64_t(0) : maskOf(d.width);
    if (d.kind == ObjKind::Var && !d.isAuto && k.rep(o) == o &&
        (d.width > 64 ? !s.live[o] : (s.live[o] & all1) != all1))
      p.unseen.emplace_back(o, ~s.live[o] & all1);
  }
  known.resize(k.exprs.size(), -1);
}

void Planner::splitVectors(Rewriter& w) {
  if (!k.closed || dumped()) return;
  for (uint32_t r = 0; r < k.routines.size(); ++r)
    if (!k.rrt(r).compiled) return;  // (it may name one, later)
  struct Vector {
    bool good = true;
    std::map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>>
        by;                            // `always` process -> the bits [first, end) that it writes
    std::vector<uint32_t> ends, vars;  // the pieces: where each ends, and what it is now
  };
  std::map<uint32_t, Vector> all;
  auto bitsOf = [&](const LVal& l, uint32_t& lo) {  // of a place that a constant gives
    const Object& d = k.objects[l.obj];
    elab::I128 v = 0;
    bool constant = false;
    if (l.index != kNone32) return false;
    if (l.op == LOp::Whole) return lo = 0, true;
    if (l.op == LOp::Part) return lo = l.a, static_cast<int32_t>(l.a) >= 0 && uint64_t(lo) + l.width <= d.width;
    if (l.op != LOp::Bit || !constIndex(l.a, v, constant)) return false;
    const int64_t at = d.range.offset(v);
    return lo = static_cast<uint32_t>(at), at >= 0 && at < int64_t(d.width);
  };
  for (uint32_t i = 0; i < p.made; ++i)
    if (i < k.processIsAlways.size() && k.processIsAlways[i])
      for (const Instr& in : k.codes[k.processes[i].first].ins)
        if ((in.op == SOp::AssignNB || in.op == SOp::Assign) && k.lvals[in.a].op != LOp::Whole)
          w.eachTarget(in.a, [&](uint32_t id) {
            const LVal l = k.lvals[id];
            if (l.op == LOp::Whole || l.obj == kNone32 || !w.plainObject(l.obj) || k.objects[l.obj].isAuto ||
                k.objects[l.obj].width > 64)
              return;
            uint32_t lo = 0;
            Vector& v = all[l.obj];
            v.good = v.good && bitsOf(l, lo), v.by[i].emplace_back(lo, lo + l.width);
          });
  auto events = [&](uint32_t i) {  // what a clocked process waits for
    std::vector<uint32_t> text;
    const Instr& in = k.codes[k.processes[i].first].ins[0];
    if (in.op == SOp::WaitEvent)
      for (const EventItem& it : k.eventControls[in.a].items) {
        if (it.edge != 1 && it.edge != 2) return std::vector<uint32_t>();
        text.push_back(it.edge), spell(w, it.expr, text);
      }
    return text;
  };
  std::erase_if(all, [&](const auto& x) {
    const Vector& v = x.second;
    if (!v.good || v.by.size() < 2 || k.rep(x.first) != x.first || k.accessVarWatch.contains(x.first)) return true;
    bool differ = false;
    uint64_t taken = 0;
    for (auto& [i, bits] : v.by) {
      uint64_t mine = 0;
      for (auto& [lo, end] : bits) mine |= maskOf(end - lo) << lo;
      if (events(i).empty() || (taken & mine)) return true;
      taken |= mine, differ = differ || events(i) != events(v.by.begin()->first);
    }
    return !differ;
  });
  if (all.empty()) return;
  // Who else names it: only whole or at constant places, and nobody who wants the variable itself.
  auto refuse = [&](uint32_t e) {
    if (k.exprs[e].op == EOp::Read || k.exprs[e].op == EOp::ReadElem) all.erase(k.exprs[e].a);
  };
  for (uint32_t o = 0; o < k.objects.size(); ++o)
    if (k.rep(o) != o) all.erase(k.rep(o));
  for (uint32_t o = 0; o < k.watchers.size(); ++o)
    if (all.contains(o) && std::ranges::any_of(k.watchers[o], [](const Watch& x) { return x.kind != Watch::Assign; }))
      all.erase(o);
  for (const Expr& e : k.exprs)
    if (e.op == EOp::SysCall && static_cast<Sys>(e.a) != Sys::Signed && static_cast<Sys>(e.a) != Sys::Unsigned)
      for (uint32_t i = 0; i < k.extra[e.b]; ++i) refuse(k.extra[e.b + 1 + i]);
  for (const Code& c : k.codes)
    for (const Instr& in : c.ins) {
      if (in.op == SOp::SysTask) {
        const Sys s = static_cast<Sys>(in.a);
        const bool prints = !(in.a & kUserSys) &&
                            ((s >= Sys::Display && s <= Sys::Monitorh) || (s >= Sys::Fdisplay && s <= Sys::Fmonitorh));
        for (uint32_t i = 0; i < k.extra[in.b] && !prints; ++i) refuse(k.extra[in.b + 1 + i]);
      } else if (writesTo(in.op) && in.op != SOp::Assign && in.op != SOp::AssignNB && in.op != SOp::AssignTemp) {
        w.eachTarget(in.a, [&](uint32_t id) { all.erase(k.lvals[id].obj); });
      }
    }
  for (const LVal& l : k.lvals)
    if (uint32_t lo; l.op != LOp::Concat && all.contains(l.obj) && !bitsOf(l, lo)) all.erase(l.obj);
  if (all.empty()) return;
  for (auto& [o, v] : all) {
    std::set<uint32_t> ends{k.objects[o].width};
    for (auto& [i, bits] : v.by)
      for (auto& [lo, end] : bits) ends.insert(lo), ends.insert(end);
    ends.erase(0);
    for (uint32_t end : ends)
      v.vars.push_back(w.object(o, end - (v.ends.empty() ? 0 : v.ends.back()))), v.ends.push_back(end);
  }
  // The pieces of bits [lo, lo + width), from the highest down: (variable, first bit in it, bits).
  auto pieces = [&](const Vector& v, uint32_t lo, uint32_t width) {
    std::vector<std::array<uint32_t, 3>> out;
    for (size_t i = v.ends.size(); i-- > 0;) {
      const uint32_t from = std::max(lo, i ? v.ends[i - 1] : 0), to = std::min(lo + width, v.ends[i]);
      if (from < to) out.push_back({v.vars[i], from - (i ? v.ends[i - 1] : 0), to - from});
    }
    return out;
  };
  auto list = [&](const std::vector<uint32_t>& ids) {
    const uint32_t at = static_cast<uint32_t>(k.extra.size());
    k.extra.push_back(static_cast<uint32_t>(ids.size()));
    for (uint32_t id : ids) k.extra.push_back(id);
    return at;
  };
  auto value = [&](const Vector& v, uint32_t lo, Expr like) {  // in place of `like`, which reads these bits
    std::vector<uint32_t> ids;
    for (auto& [var, from, bits] : pieces(v, lo, like.width)) {
      ids.push_back(w.read(var, 0, like.node));
      if (bits == k.objects[var].width) continue;
      Expr e;
      e.op = EOp::PartSel, e.a = ids.back(), e.b = from, e.width = bits, e.node = like.node;
      ids.back() = w.add(e);
    }
    Expr e;
    if (ids.size() == 1)
      e = k.exprs[ids[0]];
    else
      e.op = EOp::Concat, e.a = list(ids), e.width = like.width;
    e.flags = like.flags, e.node = like.node;
    return e;
  };
  auto of = [&](uint32_t id) {
    return k.exprs[id].op == EOp::Read ? all.find(k.exprs[id].a) : all.end();
  };
  std::set<uint32_t> waits;
  for (uint32_t c = 0; c < k.eventControls.size(); ++c) {
    EventControl ec = k.eventControls[c], now;
    bool some = false;
    for (size_t n = 0; n < ec.items.size(); ++n) {
      some = some || std::ranges::any_of(ec.deps[n], [&](uint32_t o) { return all.contains(k.rep(o)); });
      auto it = of(ec.items[n].expr);
      if (it == all.end()) {
        now.items.push_back(ec.items[n]), now.deps.push_back(ec.deps[n]);
        continue;
      }
      for (uint32_t var : it->second.vars) {  // (an edge is one of the lowest bit)
        now.items.push_back({w.read(var, 0, k.exprs[ec.items[n].expr].node), ec.items[n].edge}),
            now.deps.push_back({var});
        if (ec.items[n].edge == 1 || ec.items[n].edge == 2) break;
      }
    }
    if (some) waits.insert(c), k.eventControls[c] = std::move(now);
  }
  const uint32_t exprs = static_cast<uint32_t>(k.exprs.size()), lvals = static_cast<uint32_t>(k.lvals.size());
  for (uint32_t id = 0; id < exprs; ++id) {
    const Expr e = k.exprs[id];
    if (e.op != EOp::BitSel && e.op != EOp::PartSel) continue;
    auto it = of(e.a);
    if (it == all.end()) continue;
    int64_t lo = static_cast<int32_t>(e.b);
    elab::I128 v = 0;
    if (bool constant = false; e.op == EOp::BitSel)
      lo = constIndex(e.b, v, constant) ? elab::dimAt(k.extra, e.c).offset(v) : -1;
    if (lo >= 0 && lo + int64_t(e.width) <= int64_t(k.objects[it->first].width)) {
      const Expr made = value(it->second, static_cast<uint32_t>(lo), e);
      k.exprs[id] = made;
    }
  }
  for (uint32_t id = 0; id < exprs; ++id)
    if (auto it = of(id); it != all.end()) {
      const Expr made = value(it->second, 0, k.exprs[id]);
      k.exprs[id] = made;
    }
  for (uint32_t id = 0; id < lvals; ++id) {
    const LVal l = k.lvals[id];
    auto it = l.op == LOp::Concat ? all.end() : all.find(l.obj);
    uint32_t lo = 0;
    if (it == all.end() || !bitsOf(l, lo)) continue;
    std::vector<uint32_t> ids;
    LVal made;
    for (auto& [var, from, bits] : pieces(it->second, lo, l.width)) {
      made = LVal();
      made.obj = var, made.width = bits, made.node = l.node;
      if (bits != k.objects[var].width) made.op = LOp::Part, made.a = from;
      ids.push_back(static_cast<uint32_t>(k.lvals.size()));
      k.lvals.push_back(made);
    }
    if (ids.size() > 1)
      made = LVal(), made.op = LOp::Concat, made.obj = kNone32, made.width = l.width, made.node = l.node,
      made.a = list(ids);
    k.lvals[id] = made;
  }
  k.watchers.resize(k.objects.size());
  std::set<uint32_t> assigns;
  for (auto& [o, v] : all) {
    for (const Watch& x : k.watchers[o]) assigns.insert(x.id);
    k.watchers[o].clear();
  }
  auto now = [&](uint32_t expr) {
    std::vector<uint32_t> objs;
    k.collectReads(expr, objs);
    std::ranges::sort(objs);
    objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
    return objs;
  };
  for (uint32_t a : assigns)
    for (uint32_t o : now(k.assigns[a].expr))
      if (o >= p.madeObjects) k.watch(o, Watch{Watch::Assign, a});
  for (uint32_t c : waits)
    for (size_t n = 0; n < k.eventControls[c].items.size(); ++n)
      if (std::ranges::any_of(k.eventControls[c].deps[n], [&](uint32_t o) { return all.contains(k.rep(o)); }))
        k.eventControls[c].deps[n] = now(k.eventControls[c].items[n].expr);
  known.assign(k.exprs.size(), -1);
}

bool Planner::pulses(const Rewriter& w, std::vector<uint32_t> objs) const {
  for (uint32_t& o : objs) o = k.rep(o);
  const auto writes = [&](const Instr& in, bool nba) {
    if (nba ? in.op != SOp::AssignNB : !writesTo(in.op) || in.op == SOp::AssignNB) return false;
    bool is = false;
    w.eachTarget(in.a, [&](uint32_t t) {
      is = is || (k.lvals[t].obj != kNone32 && std::ranges::contains(objs, k.rep(k.lvals[t].obj)));
    });
    return is;
  };
  std::vector<uint8_t> always(k.codes.size(), 0), process(k.codes.size(), 0);
  for (uint32_t i = 0; i < k.processes.size(); ++i) {
    const uint32_t c = k.processes[i].first;
    process[c] = 1, always[c] = !k.codes[c].ins.empty() && k.codes[c].ins[0].op == SOp::WaitEvent;
  }
  for (const bool nba : {false, true}) {
    uint32_t many = 0;
    for (uint32_t c = 0; c < k.codes.size(); ++c) {
      const std::vector<Instr>& ins = k.codes[c].ins;
      std::vector<uint32_t> todo;
      for (uint32_t pc = 0; pc < ins.size(); ++pc)
        if (writes(ins[pc], nba)) todo.push_back(pc + 1);
      if (todo.empty()) continue;
      if (!process[c] || ((always[c] || nba) && ++many > 1)) return true;
      std::vector<uint8_t> seen(ins.size(), 0);
      while (!todo.empty()) {
        const uint32_t pc = todo.back();
        todo.pop_back();
        if (pc >= ins.size() || std::exchange(seen[pc], 1)) continue;
        const Instr& in = ins[pc];
        if (writes(in, nba)) return true;
        if (in.op == SOp::Delay || in.op == SOp::WaitEvent || in.op == SOp::WaitCond) continue;
        if (in.op == SOp::Jump || in.op == SOp::JumpIfNot || in.op == SOp::RepeatTest) todo.push_back(in.a);
        if (in.op == SOp::ScopeEnter) todo.push_back(in.b);
        if (in.op == SOp::Case) {
          for (uint32_t i = 0; i < k.extra[in.b]; i += 2) todo.push_back(k.extra[in.b + 2 + i]);
          todo.push_back(in.c);
        } else if (in.op != SOp::Jump) {
          todo.push_back(pc + 1);
        }
      }
    }
  }
  return false;
}

void Planner::edgeNets(Rewriter& w) {
  std::map<std::vector<uint32_t>, uint32_t> have;  // expression -> its net
  for (uint32_t i = 0; i < p.made; ++i) {
    if (!(i < k.processIsAlways.size() && k.processIsAlways[i])) continue;
    const Code& c = k.codes[k.processes[i].first];
    if (c.ins.size() < 2 || c.ins[0].op != SOp::WaitEvent || c.ins.back().op != SOp::Jump || c.ins.back().a != 0 ||
        !runsThrough(c))
      continue;
    if (std::ranges::all_of(k.eventControls[c.ins[0].a].items,
                            [&](const EventItem& it) { return k.exprs[it.expr].op == EOp::Read; }))
      continue;
    EventControl ec = k.eventControls[c.ins[0].a];
    bool some = false, good = true;
    for (const EventItem& it : ec.items) {
      const bool own = k.exprs[it.expr].op != EOp::Read;
      some = some || own;
      good = good && (!own || ((it.edge == 1 || it.edge == 2) && fusable(it.expr)));
    }
    if (!some || !good) continue;
    for (size_t n = 0; n < ec.items.size(); ++n) {
      const uint32_t expr = ec.items[n].expr;
      if (k.exprs[expr].op == EOp::Read) continue;
      std::vector<uint32_t> text;
      spell(w, expr, text);
      auto [it, isNew] = have.try_emplace(std::move(text), kNone32);
      if (isNew) {
        std::vector<uint32_t> objs;
        k.collectReads(expr, objs);
        if (objs.empty() || pulses(w, objs)) {  // (without one: it never changes)
          have.erase(it), good = false;
          break;
        }
        const uint32_t net = it->second = w.object(k.rep(objs[0]), 1);
        k.objects[net].kind = ObjKind::Net, k.objects[net].net = NetType::Wire;
        LVal l;
        l.obj = net, l.width = 1, l.node = k.exprs[expr].node;
        k.lvals.push_back(l);
        Driver dr;
        dr.obj = net, dr.width = 1, dr.value = LogicVec::filled(1, Bit::Z), dr.scope = k.processes[i].second;
        ContAssign a;
        a.lval = static_cast<uint32_t>(k.lvals.size() - 1), a.expr = expr, a.scope = k.processes[i].second,
        a.node = l.node;
        a.drivers.push_back(static_cast<uint32_t>(k.drivers.size()));
        k.objDrivers.resize(k.objects.size());
        k.objDrivers[net].push_back(a.drivers[0]);
        k.drivers.push_back(std::move(dr));
        k.watchers.resize(k.objects.size());
        std::sort(objs.begin(), objs.end());
        objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
        for (uint32_t o : objs) k.watch(o, Watch{Watch::Assign, static_cast<uint32_t>(k.assigns.size())});
        k.assigns.push_back(std::move(a));
      }
      ec.items[n].expr = w.read(it->second, 0, k.exprs[expr].node), ec.deps[n] = {it->second};
    }
    if (good) k.eventControls[c.ins[0].a] = std::move(ec);
  }
  known.resize(k.exprs.size(), -1);
}

void Planner::keepShown(Rewriter& w) {
  std::map<uint32_t, uint32_t> by;  // variable -> the code that shows it, kNone32: somebody else writes it
  for (uint32_t c = 0; c < k.codes.size(); ++c)
    for (const Instr& in : k.codes[c].ins)
      if (in.op == SOp::Show)
        if (auto [it, isNew] = by.try_emplace(k.lvals[in.a].obj, c); !isNew && it->second != c) it->second = kNone32;
  if (by.empty()) return;
  for (const Code& c : k.codes)
    for (const Instr& in : c.ins) {
      if (writesTo(in.op) && in.op != SOp::Show)
        w.eachTarget(in.a, [&](uint32_t t) {
          if (auto it = by.find(k.lvals[t].obj); it != by.end()) it->second = kNone32;
        });
      if (in.op == SOp::CallTask || in.op == SOp::SysTask) {  // (as an argument that it writes)
        std::vector<uint32_t> objs;
        w.eachExpr(
            Code{{in}, {}, {}}, [&](uint32_t e) { k.collectReads(e, objs); }, [&](uint32_t l) { w.lvalObjs(l, objs); });
        for (uint32_t o : objs)
          if (auto it = by.find(o); it != by.end()) it->second = kNone32;
      }
    }
  for (uint32_t i = 0; i < k.processes.size(); ++i) {
    const uint32_t at = k.processes[i].first;
    if (!(i < k.processIsAlways.size() && k.processIsAlways[i]) || k.codes[at].ins[0].op != SOp::WaitEvent) continue;
    Code c = k.codes[at];
    std::set<uint32_t> mine;
    for (Instr& in : c.ins)
      if (in.op == SOp::Show && by.at(k.lvals[in.a].obj) == at) in.op = SOp::Assign, mine.insert(k.lvals[in.a].obj);
    if (mine.empty()) continue;
    if (!std::ranges::all_of(k.eventControls[c.ins[0].a].items,
                             [](const EventItem& it) { return it.edge == 1 || it.edge == 2; })) {
      Code f;
      Body b;
      known.resize(k.exprs.size(), -1);
      bool good = unrollLoops(k, c, f) && body(f, b);
      for (uint32_t o : mine) {
        bool latch = false;
        good = good && writesFirst(f, b, o, &latch) && !latch;
      }
      if (!good) continue;
    }
    k.codes[at] = std::move(c);
  }
}

void Planner::rewrite() {
  p.made = static_cast<uint32_t>(k.processes.size()), p.madeObjects = static_cast<uint32_t>(k.objects.size());
  Rewriter w(k);
  if (const uint8_t d = dumped(); d == 2)
    return;
  else
    w.shows = d == 1;
  w.closed = [&](const Code& c, uint32_t result) {
    Code f;
    Body b;
    bool latch = false;
    known.resize(k.exprs.size(), -1);
    if (!unrollLoops(k, c, f) || !body(f, b)) return false;
    std::erase_if(b.writes, [&](const Write& x) {
      return !w.localOf.contains(x.to.obj);
    });  // (of the module: judged where the caller's body is)
    if (result == kNone32) return writesFirst(f, b);
    return std::any_of(b.writes.begin(), b.writes.end(), [&](const Write& x) { return x.to.obj == result; }) &&
           writesFirst(f, b, result, &latch) && !latch;
  };
  const bool routines = w.look();
  if (k.closed) w.dropBlocks();
  for (uint32_t i = 0; i < p.made; ++i) {
    if (!(i < k.processIsAlways.size() && k.processIsAlways[i])) continue;
    const uint32_t at = k.processes[i].first;
    if (const Code& c = k.codes[at];
        c.ins.size() < 2 || c.ins[0].op != SOp::WaitEvent || c.ins.back().op != SOp::Jump || c.ins.back().a != 0 ||
        (!routines && !Rewriter::loops(c) &&
         std::ranges::none_of(c.ins, [](const Instr& in) { return in.op == SOp::Disable; })))
      continue;
    Code c = k.codes[at];
    bool some = std::ranges::any_of(c.ins, [](const Instr& in) { return in.op == SOp::Disable; });
    const bool leaves = some;
    if (leaves && !Rewriter::leaveBlocks(c)) continue;
    if (routines && !w.inlineCalls(c, some)) {
      if (leaves) continue;
      c = k.codes[at], some = false;
    }
    bool jumps = false;
    for (uint32_t pc = 1; pc < c.ins.size(); ++pc)
      jumps = jumps || c.ins[pc].op == SOp::WaitEvent || c.ins[pc].op == SOp::Delay || c.ins[pc].op == SOp::WaitCond;
    if (jumps || !runsThrough(c))
      continue;  // a thread, whatever is written out (and a `disable` or `fork` keeps its targets)
    if (Rewriter::loops(c))
      if (Code e = c; w.expand(e)) c = std::move(e), some = true;
    if (leaves && Rewriter::counts(c)) continue;
    if (some) k.codes[at] = std::move(c);
  }
  for (uint32_t i = 0; i < p.made && routines && k.closed; ++i) {
    Code& c = k.codes[k.processes[i].first];
    if (std::ranges::any_of(c.ins, [](const Instr& in) { return in.op == SOp::CallTask; })) w.inlineTasks(c);
    const bool runs = i < k.processIsAlways.size() && k.processIsAlways[i] && !c.ins.empty() &&
                      c.ins[0].op == SOp::WaitEvent && runsThrough(c);
    if (!runs) w.inlineFunctions(c);  // (else above: all of its calls, or none)
  }
  known.resize(k.exprs.size(), -1);
  splitVectors(w);
  edgeNets(w);
  p.cells = static_cast<uint32_t>(k.objects.size());
  dropGates(lowerUdps(k, w));
  p.cellsEnd = static_cast<uint32_t>(k.objects.size());
  known.resize(k.exprs.size(), -1);
  const size_t assigns = routines ? k.assigns.size() : 0;
  for (uint32_t i = 0; i < assigns; ++i) {
    const uint32_t old = k.assigns[i].expr, scope = k.assigns[i].scope, node = k.assigns[i].node,
                   width = k.exprs[old].width;
    if (k.assigns[i].collapsed || k.exprs[old].isReal() || width > kWidest || !w.hasCall(old) || !w.callsGood(old))
      continue;
    std::vector<uint32_t> objs;
    k.collectReads(old, objs);
    for (uint32_t& o : objs) o = k.rep(o);
    std::sort(objs.begin(), objs.end());
    objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
    if (objs.empty()) continue;
    const uint32_t made =
        w.object(k.rep(k.drivers[k.assigns[i].drivers.empty() ? 0 : k.assigns[i].drivers[0]].obj), width);
    k.assigns[i].expr = w.read(made, k.exprs[old].flags, node);
    known.resize(k.exprs.size(), -1);
    if (!assignOk(i)) {
      k.assigns[i].expr = old;
      continue;
    }
    Code c;
    EventControl ec;
    for (uint32_t o : objs) ec.items.push_back(EventItem{w.read(o, 0, node), 4}), ec.deps.push_back({o});
    Instr wait, back;
    wait.op = SOp::WaitEvent, wait.a = static_cast<uint32_t>(k.eventControls.size()), wait.scope = scope,
    wait.node = node;
    back.op = SOp::Jump, back.scope = scope, back.node = node;
    c.ins.push_back(wait);
    const uint32_t value = w.written(old, c, scope);
    c.ins.push_back(w.assign(made, value, scope, node));
    c.ins.push_back(back);
    bool some = false;
    Body b;
    Code f;
    const bool good = w.inlineCalls(c, some) && (!Rewriter::loops(c) || w.expand(c));
    known.resize(k.exprs.size(), -1);
    // What its functions read of the module does not wake it (Plan::Keep::Listed).
    auto outside = [&](const Bits& x) {
      return !std::binary_search(objs.begin(), objs.end(), x.obj) &&
             std::ranges::none_of(b.writes, [&](const Write& v) { return v.to.obj == x.obj; });
    };
    if (!good || !unrollLoops(k, c, f) || !body(f, b) || !writesFirst(f, b) ||
        (std::ranges::any_of(b.reads, [&](const auto& x) { return outside(x.second); }) &&
         (std::ranges::any_of(b.reads,
                              [&](const auto& x) { return outside(x.second) && k.objects[x.second.obj].count > 1; }) ||
          std::ranges::any_of(objs, [&](uint32_t o) { return k.objects[o].count > 1; })))) {
      k.assigns[i].expr = old;
      continue;
    }
    k.eventControls.push_back(std::move(ec));
    k.codes.push_back(std::move(c));
    k.processes.emplace_back(static_cast<uint32_t>(k.codes.size() - 1), scope);
    k.processIsAlways.resize(k.processes.size(), 0);
    k.processIsAlways.back() = 1;
    k.watchers.resize(k.objects.size());
    k.watch(made, Watch{Watch::Assign, i});
  }
  if (routines) w.dropUnused();
  if (w.shows) keepShown(w);
  dropDead(w);
  if (const char* tell = std::getenv("VERA_DIG_STATS"); tell && tell[0] == '3')  // what became of the processes
    for (uint32_t i = 0; i < k.processes.size(); ++i) {
      std::fprintf(stderr, "vera digital: process %u%s:", i, i >= p.made ? " (made)" : "");
      for (const Instr& in : k.codes[k.processes[i].first].ins)
        std::fprintf(stderr, " %d(%u,%u)", static_cast<int>(in.op), in.a, in.b);
      std::fputc('\n', stderr);
    }
}

void Planner::simplify() {
  const uint32_t n = static_cast<uint32_t>(k.exprs.size());
  Rewriter w(k);
  auto wide = [&](uint32_t e) {
    return k.exprs[e].width < 64 ? uint64_t(1) << k.exprs[e].width : ~uint64_t(0);
  };
  for (uint32_t id = 0; id < n; ++id) {
    if (k.exprs[id].op != EOp::Concat && k.exprs[id].op != EOp::Pow) continue;
    const Expr e = k.exprs[id];
    if (e.op == EOp::Concat) {
      if (std::ranges::none_of(std::views::iota(0u, k.extra[e.a]),
                               [&](uint32_t i) { return !k.exprs[k.extra[e.a + 1 + i]].width; }))
        continue;
      std::vector<uint32_t> parts(k.extra.begin() + e.a + 1, k.extra.begin() + e.a + 1 + k.extra[e.a]);
      if (!std::erase_if(parts, [&](uint32_t x) { return !k.exprs[x].width && !draws(w, x); })) continue;
      k.exprs[id].a = static_cast<uint32_t>(k.extra.size());
      k.extra.push_back(static_cast<uint32_t>(parts.size()));
      k.extra.append(parts.begin(), parts.end());
    } else if (e.op == EOp::Pow && !e.isReal() && !k.exprs[e.a].isReal() && !k.exprs[e.b].isReal()) {
      const Expr x = k.exprs[e.a], y = k.exprs[e.b];  // (copies: the table grows)
      if (uint64_t v = 0; x.op == EOp::Const && known1(e.a, v) && v == 2 && e.width > 2 &&
                          (!e.c || wide(e.b) / 2 >= e.width)) {  // (a negative exponent shifts everything out: 0)
        const uint32_t one = w.constant(LogicVec(e.width, 1));
        k.exprs[one].flags = x.flags, k.exprs[one].node = x.node;
        k.exprs[id].op = EOp::Shl, k.exprs[id].a = one, k.exprs[id].c = 0;
      } else if (uint64_t by = 0; y.op == EOp::Const && known1(e.b, by) && by >= 2 && by <= 16 && x.op == EOp::Read &&
                                  (!e.c || by < wide(e.b) / 2)) {
        auto times = [&](uint32_t a, uint32_t b) {
          Expr m = e;
          m.op = EOp::Mul, m.a = a, m.b = b, m.c = 0;
          return m;
        };
        uint32_t base = e.a, all = kNone32;
        for (uint64_t left = by; left; left >>= 1) {
          if (left & 1) all = all == kNone32 ? base : w.add(times(all, base));
          if (left > 1) base = w.add(times(base, base));
        }
        k.exprs[id] = k.exprs[all];
      }
    }
  }
  known.assign(k.exprs.size(), -1);
}

bool Planner::known1(uint32_t id, uint64_t& v) const {
  const LogicVec& c = k.consts[k.exprs[id].a];
  v = c.a()[0];
  for (uint32_t i = 1; i < c.words(); ++i)
    if (c.a()[i]) return false;
  return !c.hasUnknown();
}

}  // namespace vams::dig::planning
