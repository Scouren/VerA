// A component's program (digital_flow.h): which logic is shared, where everything lies in the state, who reads what,
// and the turns of the parts: readers before writers.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <numeric>

#include "digital_flow.h"

namespace vams::be::cyc {

void Flow::findViewed() {
  forgetNeeds();
  for (uint32_t i : c.outs) {
    const auto [obj, elem] = c.refs[i];
    for (uint32_t u : d.driversOf(obj, elem, 0, k.objects[obj].width))
      if (c.drives(u, obj, elem, 0, k.objects[obj].width)) needHere(u);
  }
  for (const Clock& x1 : clocks)
    for (uint32_t u : d.drivers[x1.obj])
      if (x1.net) needHere(u), clocking.insert(u);
  if (!d.settles) clocking.clear();
  for (auto& [u, n] : c.unitN)
    if (d.sticks(u)) needHere(u);
  for (uint32_t u : inputsFirst)
    if (d.holds(u) || d.sticks(u) || clocking.count(u)) viewed.push_back(u);
}

void Flow::findShared() {
  std::map<uint32_t, std::vector<uint32_t>> user;           // unit -> the parts that need it
  std::vector<std::vector<uint32_t>> direct(parts.size());  // part -> the units that its processes read themselves
  collecting = true;
  for (uint32_t i = 0; i < parts.size(); ++i) {
    forgetNeeds();
    for (uint32_t pi : parts[i].procs) {
      needProcess(pi);
      for (const Instr& in : d.codeOf(pi).ins)  // what it prints is read too (findTasks)
        for (uint32_t n = 0; in.op == SOp::SysTask && n < k.extra[in.b]; ++n)
          if (const uint32_t e = k.extra[in.b + 1 + n]; !(k.exprs[e].flags & elab::EF_StrId) && known(e))
            demand(e, [&](uint32_t u, uint32_t o, uint32_t elem) { readOut.insert(Ref{o, elem}), needHere(u); });
    }
    for (uint32_t u : inputsFirst) {
      user[u].push_back(i);
      if (std::ranges::any_of(
              readersOf[u], [&](const Reader& r) { return r.unit == kNone32 && texts[r.place.text].unit == kNone32; }))
        direct[i].push_back(u);
    }
  }
  collecting = false, filtered = true;
  for (uint32_t u : viewed) user.try_emplace(u);
  std::map<uint32_t, uint32_t> weight;           // of what is evaluated in place
  std::map<uint32_t, std::set<uint32_t>> below;  // the units that a unit reads
  std::set<uint32_t> kept1;
  auto lookBelow = [&](uint32_t u) -> std::set<uint32_t>& {
    auto [it, isNew] = below.try_emplace(u);
    if (!isNew) return it->second;
    auto add = [&](uint32_t v, uint32_t, uint32_t) {
      if (v != u) it->second.insert(v);
    };
    const Plan::Unit& un = k.plan.units[u];
    if (un.proc) {
      const Code& code = d.codeOf(un.id);
      for (uint32_t pc = 1; pc + 1 < code.ins.size(); ++pc) demandInstr(code, code.ins[pc], add);
      if (d.listed(u))  // it looks at what it waits for, too
        for (const EventItem& i : d.itemsOf(un.id)) demand(i.expr, add);
    } else {
      demand(k.assigns[un.id].expr, add);
    }
    return it->second;
  };
  for (auto& [u, who] : user) {  // in the order of evaluation
    uint32_t n = unitCost(u);
    std::set<uint32_t>& under = lookBelow(u);
    const Plan::Unit& un = k.plan.units[u];
    for (uint32_t v : under) n += weight.count(v) ? weight[v] : 0;
    weight[u] = n = std::min(n, 1u << 20);
    bool may = false;
    if (d.sticks(u) || clocking.count(u))
      may = true;
    else if (d.holds(u))
      may = hangsOnRegisters(u);
    else if (letsGo(u))
      may = false;  // its z would count as unknown there: with what puts the drivers together
    else if (who.size() > 1)
      may = uint64_t(n) * (who.size() - 1) > 8 + 4 * std::min<size_t>(given(u).size(), 64) + who.size();
    else if (!un.proc && who.size() == 1 && n <= 12)
      may = steady(u) && border(u, parts[who[0]]);  // else a part runs whenever one of the operands changes
    if (may) kept1.insert(u), weight[u] = 1;
  }
  for (std::vector<uint32_t> todo(viewed);
       !todo.empty();) {  // what only views read is in no part: they come to it through these
    const uint32_t u = todo.back();
    todo.pop_back();
    for (uint32_t v : lookBelow(u))
      if (!below.count(v)) todo.push_back(v);
  }
  // What only one of those chosen reads is evaluated there.
  std::map<uint32_t, std::set<uint32_t>>
      evaluators;  // chosen unit -> who evaluates what reads it: units, and (from 1 << 31 on) parts
  auto spread = [&](std::vector<uint32_t> todo, uint32_t who) {
    std::set<uint32_t> seen(todo.begin(), todo.end());
    while (!todo.empty()) {
      const uint32_t u = todo.back();
      todo.pop_back();
      if (kept1.count(u)) {
        evaluators[u].insert(who);
        continue;
      }
      for (uint32_t v : below[u])
        if (seen.insert(v).second) todo.push_back(v);
    }
  };
  for (uint32_t i = 0; i < parts.size(); ++i) spread(direct[i], 1u << 31 | i);
  for (auto it = kept1.rbegin(); it != kept1.rend();) {
    const uint32_t u = *it;
    if (!d.holds(u) && !d.sticks(u) && !clocking.count(u) && user[u].size() > 1 && evaluators[u].size() == 1 &&
        *evaluators[u].begin() < 1u << 31) {
      const uint32_t reader = *evaluators[u].begin();
      it = std::make_reverse_iterator(kept1.erase(std::next(it).base()));
      spread(std::vector<uint32_t>(below[u].begin(), below[u].end()), reader);
      continue;
    }
    spread(std::vector<uint32_t>(below[u].begin(), below[u].end()), u);
    ++it;
  }
  const std::vector<uint32_t> chosen(kept1.begin(), kept1.end());
  auto putFirst = [&](std::vector<Part> logic) {
    numLogic = static_cast<uint32_t>(logic.size());
    madeBy.assign(k.plan.units.size(), kNone32);
    for (uint32_t i = 0; i < numLogic; ++i)
      for (uint32_t u : logic[i].units) madeBy[u] = i;
    parts.insert(parts.begin(), std::make_move_iterator(logic.begin()), std::make_move_iterator(logic.end()));
  };
  if (!wholes.empty()) return putFirst(logicOfWholes(chosen, lookBelow));
  // Single bits that hang on registers alone come first, together by the clocks of those: 64 of
  // them are a word, and most of the time it is what it was (logicFunction).
  std::map<uint32_t, uint32_t> writer;  // variable -> the groups that write it
  for (auto& [pi, g] : c.procs)
    for (const Instr& in : d.codeOf(pi).ins)
      if (in.op == SOp::AssignNB || in.op == SOp::Assign)
        d.leaves(in.a, [&](const LVal& l) { writer[k.rep(l.obj)] |= 1u << bitOf(g); });
  const std::set<uint32_t> kept(chosen.begin(), chosen.end());
  std::map<uint32_t, std::vector<uint32_t>> bits;  // by those groups
  for (uint32_t u : chosen) {
    if (k.plan.units[u].proc || d.sticks(u) || clocking.count(u)) continue;
    if (k.assigns[k.plan.units[u].id].drivers.size() != 1 ||
        k.drivers[k.assigns[k.plan.units[u].id].drivers[0]].width != 1)
      continue;
    uint32_t from = 0;
    bool alone = true;
    std::set<uint32_t> seen;
    auto look = [&](uint32_t v, auto&& self) -> void {
      if (!seen.insert(v).second) return;
      alone = alone && !k.plan.units[v].proc && (v == u || !kept.count(v));
      if (!alone) return;
      eachRead(
          k, k.assigns[k.plan.units[v].id].expr, [&](uint32_t o, uint32_t) { from |= writer.count(o) ? writer[o] : 0; },
          [](const Expr&) {});
      demand(k.assigns[k.plan.units[v].id].expr, [&](uint32_t w, uint32_t, uint32_t) { self(w, self); });
    };
    look(u, look);
    if (alone) bits[from].push_back(u);
  }
  std::vector<Part> logic;
  std::set<uint32_t> packed;
  for (auto& [from, us] : bits)
    for (size_t i = 0; i < us.size(); ++i) {
      if (us.size() < 4) break;
      if (i % 64 == 0) logic.emplace_back(), logic.back().cost = 1u << 20;  // (nothing else joins it)
      logic.back().units.push_back(us[i]), packed.insert(us[i]);
    }
  const size_t words = logic.size();
  for (uint32_t u : chosen) {
    if (packed.count(u)) continue;
    const Enable open = enableOf(u);
    if (Part* q = open.obj == kNone32 ? nullptr : latchesBefore(logic, words, u, open, below, kept)) {
      q->units.push_back(u), q->cost += unitCost(u) + 1;
      continue;
    }
    bool apart = logic.empty() || logic.back().cost > 100 || open.obj != kNone32 || logic.back().open.obj != kNone32;
    const std::vector<uint32_t> with = logic.empty() ? std::vector<uint32_t>() : logic.back().units;
    const bool lists = d.listed(u) || std::ranges::any_of(with, [&](uint32_t v) {
                         return d.listed(v);
                       });                 // it reads what another kept, not what that would be now
    if ((d.settles || lists) && !apart) {  // in the order of the sweep: together only if none reads another, for all
                                           // are evaluated before one is stored
      const std::set<uint32_t> mine = keptBelow(u, below, kept);
      apart =
          std::ranges::any_of(with, [&](uint32_t v) { return mine.count(v) || keptBelow(v, below, kept).count(u); });
    }
    if (apart) logic.emplace_back();
    logic.back().units.push_back(u);
    logic.back().cost += unitCost(u) + 1;
    logic.back().open = open;
  }
  putFirst(std::move(logic));
}

// `always @* if (clk) q = ...`: the clock, if it is one bit, and which way.
Enable Flow::enableOf(uint32_t u) const {
  const Plan::Unit& un = k.plan.units[u];
  if (!un.proc || !d.latch(u) || d.listed(u)) return {};
  const Code& code = d.codeOf(un.id);
  const Instr& in = code.ins[1];
  if (in.op != SOp::JumpIfNot || in.a + 1 != code.ins.size()) return {};
  Enable is{kNone32, true};
  uint32_t id = in.b;
  for (; k.exprs[id].width == 1 && (k.exprs[id].op == EOp::BitNot || k.exprs[id].op == EOp::LogNot); id = k.exprs[id].a)
    is.high = !is.high;
  const Expr& e = k.exprs[id];
  if (e.op == EOp::Read && e.width == 1 && k.objects[k.rep(e.a)].width == 1) is.obj = k.rep(e.a);
  return is;
}

// The part, one of the last few, whose latches are open when latch `u` is, if it may join them: all of a part is
// evaluated before one is stored, and nothing may move past what it reads.
Part* Flow::latchesBefore(std::vector<Part>& logic, size_t from, uint32_t u, const Enable& open,
                          std::map<uint32_t, std::set<uint32_t>>& below, const std::set<uint32_t>& kept) {
  constexpr size_t kBack = 8;
  const std::set<uint32_t> mine = keptBelow(u, below, kept);
  for (size_t i = logic.size(); i-- > from && logic.size() - i <= kBack;) {
    Part& q = logic[i];
    if (std::ranges::any_of(q.units, [&](uint32_t v) { return mine.count(v) || keptBelow(v, below, kept).count(u); }))
      return nullptr;
    if (q.open == open && q.cost <= 100) return &q;
  }
  return nullptr;
}

std::set<uint32_t> Flow::keptBelow(uint32_t u, std::map<uint32_t, std::set<uint32_t>>& below,
                                   const std::set<uint32_t>& kept) {
  std::set<uint32_t> found, seen{u};
  std::vector<uint32_t> todo{u};
  while (!todo.empty()) {
    const uint32_t v = todo.back();
    todo.pop_back();
    for (uint32_t w : below[v])
      if (kept.count(w))
        found.insert(w);
      else if (seen.insert(w).second)
        todo.push_back(w);
  }
  return found;
}

bool Flow::hangsOnRegisters(uint32_t u) {
  std::set<uint32_t> seen{u};
  std::vector<uint32_t> todo{u};
  auto read = [&](uint32_t o) {
    if (d.cls[o] == Class::Ext && !d.drivers[o].empty())
      throw Refuse{"logic that may keep its value and hangs on an input"};
    if (d.cls[o] != Class::Net && d.cls[o] != Class::State)
      throw Refuse{"logic that may keep its value and hangs on an input"};
    for (uint32_t v : d.drivers[o])
      if (d.cls[o] == Class::Net && seen.insert(v).second) todo.push_back(v);
  };
  while (!todo.empty()) {
    const uint32_t v = todo.back();
    todo.pop_back();
    d.eachInput(v, read);
  }
  return true;
}

bool Flow::border(uint32_t u, const Part& p) const {
  const ContAssign& a = k.assigns[k.plan.units[u].id];
  if (a.scope == p.scope || a.drivers.size() != 1 || k.drivers[a.drivers[0]].width != 1) return false;
  std::set<uint32_t> objs;
  eachRead(k, a.expr, [&](uint32_t o, uint32_t) { objs.insert(o); }, [](const Expr&) {});
  return objs.size() > 1;
}

bool Flow::steady(uint32_t u) {
  auto [it, isNew] = steadyUnit.try_emplace(u, false);
  if (!isNew) return it->second;
  const Plan::Unit& un = k.plan.units[u];
  if (un.proc) return false;
  bool good = true;
  auto expr = [&](uint32_t id, auto&& self) -> void {
    const Expr& e = k.exprs[id];
    auto list = [&](uint32_t at) {
      for (uint32_t i = 0; i < k.extra[at]; ++i) self(k.extra[at + 1 + i], self);
    };
    switch (e.op) {
      case EOp::Const: good = good && !k.consts[e.a].hasUnknown(); return;
      case EOp::Read:
      case EOp::PartSel: break;
      case EOp::ReadElem: {
        uint32_t elem;
        good = good && !d.memory[k.rep(e.a)] && d.element(k.rep(e.a), e.b, elem) && elem < k.objects[k.rep(e.a)].count;
        break;
      }
      case EOp::BitSel:
      case EOp::IdxPartSel: {
        int64_t at;
        good = good && d.constant(e.b, at) && at != INT64_MIN;
        return self(e.a, self);
      }
      case EOp::Div:
      case EOp::Mod:
      case EOp::Pow:
      case EOp::Resolve: good = false; return;
      case EOp::Concat: return list(e.a);
      case EOp::SysCall: return list(e.b);
      case EOp::Repl: return self(e.b, self);
      case EOp::Neg:
      case EOp::BitNot:
      case EOp::LogNot:
      case EOp::RedAnd:
      case EOp::RedNand:
      case EOp::RedOr:
      case EOp::RedNor:
      case EOp::RedXor:
      case EOp::RedXnor:
      case EOp::Resize: return self(e.a, self);
      case EOp::Cond: self(e.c, self); [[fallthrough]];
      default: self(e.a, self), self(e.b, self); return;
    }
    if (e.op == EOp::PartSel) {
      const int64_t lo = static_cast<int32_t>(e.b);
      good = good && lo >= 0 && lo + int64_t(e.width) <= int64_t(k.exprs[e.a].width);
      self(e.a, self);
    }
  };
  expr(k.assigns[un.id].expr, expr);
  demand(k.assigns[un.id].expr, [&](uint32_t v, uint32_t o, uint32_t) {
    uint32_t driven = 0;
    for (uint32_t x1 : d.drivers[o])
      if (!k.plan.units[x1].proc)
        for (uint32_t dr : k.assigns[k.plan.units[x1].id].drivers)
          driven += k.rep(k.drivers[dr].obj) == o ? k.drivers[dr].width : 0;
    good = good && v != u && driven == uint64_t(k.objects[o].width) * k.objects[o].count && steady(v);
  });
  return steadyUnit[u] = good;
}

// Where the state keeps what the clocks were: beside each other as their values are, or a byte each from `lasts` on.
void Flow::seatClocks(uint32_t lasts, const std::function<uint32_t(uint64_t)>& room) {
  constexpr uint32_t kWorth = 3, kWidest = 64;  // clocks of a window; bytes
  // Where the value and the unknown bit of a clock lie, if it has a byte of its own that is up to date.
  auto seat = [&](const Clock& x1) -> std::optional<std::pair<uint32_t, uint32_t>> {
    if (k.objects[x1.obj].width != 1) return std::nullopt;
    if (!x1.net) {
      const uint32_t r = regOf[c.refN.at(Ref{x1.obj, 0})];
      return r == kNone32 ? std::nullopt : std::optional(std::pair(regs[r].at, regs[r].plane));
    }
    if (d.drivers[x1.obj].size() != 1 || !clocking.count(d.drivers[x1.obj][0])) return std::nullopt;
    const uint32_t u = d.drivers[x1.obj][0];
    const std::vector<Driver> all = given(u);
    for (size_t i = 0; i < all.size(); ++i)
      if (k.rep(all[i].obj) == x1.obj && all[i].width == 1) return std::pair(wires[u][i], wires[u][i] + wirePlanes);
    return std::nullopt;
  };
  std::map<std::tuple<bool, uint32_t>, std::vector<std::pair<uint32_t, uint32_t>>> near;  // (offset, clock)
  std::vector<uint32_t> plane(clocks.size(), 0);
  for (uint32_t i = 0; i < clocks.size(); ++i) {
    clocks[i].last = lasts + i;
    if (const auto s = seat(clocks[i])) {
      near[{clocks[i].net, s->first / kWidest}].emplace_back(s->first % kWidest, i);
      plane[i] = s->second;
    }
  }
  for (auto& [where, mine] : near) {
    if (mine.size() < kWorth) continue;
    std::ranges::sort(mine);
    ClockWindow w;
    const uint32_t first = mine.front().first, end1 = mine.back().first + 1;
    for (w.bytes = 16; first / w.bytes != (end1 - 1) / w.bytes;) w.bytes *= 2;
    const uint32_t from = first / w.bytes * w.bytes;
    w.net = std::get<0>(where), w.at = std::get<1>(where) * kWidest + from;
    w.plane = plane[mine[0].second] - (first - from), w.last = room(w.bytes);
    for (auto& [at, i] : mine)
      clocks[i].last = w.last + at - from, clocks[i].window = static_cast<uint32_t>(windows.size());
    windows.push_back(w);
  }
}

void Flow::layout() {
  const size_t nr = c.refs.size();
  regOf.assign(nr, kNone32), memOf.assign(nr, kNone32);
  const uint32_t nobody = static_cast<uint32_t>(parts.size());
  std::vector<uint32_t> writer(nr, nobody);  // per ref: the part
  for (uint32_t i = 0; i < parts.size(); ++i)
    for (uint32_t pi : parts[i].procs)
      for (const Instr& in : d.codeOf(pi).ins)
        if (in.op == SOp::AssignNB || in.op == SOp::Assign)
          d.leaves(in.a, [&](const LVal& l) {
            const uint32_t o = k.rep(l.obj);
            if (d.memory[o] || d.cls[o] != Class::State) return;
            d.eachElement(l, [&](uint32_t elem) { writer[refOf(o, elem)] = i; });
          });
  uint32_t at = 64;
  actAt = at, at += (8 * actWords() + 63) / 64 * 64;
  uint64_t end = at;
  const uint32_t base = at;
  std::vector<std::vector<uint32_t>> registersOf(parts.size() + 1);  // per part, and what nobody writes
  for (uint32_t r = 0; r < nr; ++r)
    if (d.cls[c.refs[r].obj] == Class::State && c.refs[r].elem != kNone32) registersOf[writer[r]].push_back(r);
  for (const Twins& t : twins)  // equal parts have them in the same order
    for (uint32_t m = 0; m < t.members.size(); ++m) {
      std::vector<uint32_t>& mine = registersOf[t.members[m]];
      const std::set<uint32_t> all(mine.begin(), mine.end());
      mine.clear();
      for (uint32_t r : t.refs[m])
        if (all.contains(r)) mine.push_back(r);
    }
  for (uint32_t p = 0; p <= nobody; ++p) {
    const bool changes = p != nobody;
    if (changes) parts[p].from = at;
    for (uint32_t bytes : {64u, 8u, 4u, 2u, 1u})  // the wide ones first: all lie at multiples of their size
      for (uint32_t r : registersOf[p]) {
        const Ref& ref = c.refs[r];
        const uint32_t w = k.objects[ref.obj].width, size = cellBytes(w);
        if (bytes == 64 ? size <= 8 : size != bytes) continue;
        if (k.objects[ref.obj].kind == elab::ObjKind::Real) throw Refuse{"a real variable"};
        regOf[r] = static_cast<uint32_t>(regs.size());
        if (changes) parts[p].regs.push_back(regOf[r]);
        regs.push_back(Reg{r, w, at, 0});
        at += size;
      }
    if (changes) parts[p].to = at;
    at = (at + 63) / 64 * 64;
  }
  regBytes = at - base;
  regsAt = base;
  for (Reg& r : regs) {
    r.plane = r.at + regBytes;
    out.fields.push_back(Field{vd_field::Reg, r.at, cellBytes(r.w), r.w, 1, r.ref, 0, {}});
    out.fields.push_back(Field{vd_field::Unknown, r.plane, cellBytes(r.w), r.w, 1, r.ref, 0, {}});
  }
  end = uint64_t(base) + (split ? 2 : 4) * uint64_t(regBytes);
  auto room = [&](uint64_t bytes) {
    const uint64_t was = end;
    end = (end + bytes + 63) / 64 * 64;
    if (end > UINT32_MAX / 2) throw Refuse{"a state of more than 2 GB"};
    return static_cast<uint32_t>(was);
  };
  uint32_t wireBytes = 0;
  for (uint32_t p = 0; p < numLogic; ++p) {
    if (!twins.empty()) wireBytes = (wireBytes + 7) / 8 * 8;
    for (uint32_t u : parts[p].units)
      for (const Driver& x1 : given(u)) {
        const uint32_t size = cellBytes(x1.width), align = std::min(8u, size);
        wireBytes = (wireBytes + align - 1) / align * align;
        wires[u].push_back(static_cast<uint32_t>(end) + wireBytes);
        wireBytes += size;
      }
  }
  wirePlanes = (wireBytes + 63) / 64 * 64;
  room(2 * uint64_t(wirePlanes));
  for (auto& [u, at1] : wires) {
    if (!d.holds(u) && !d.sticks(u)) continue;
    kept[u] = at1, out.kept.insert(u);
    const std::vector<Driver> all = given(u);
    for (size_t i = 0; i < all.size(); ++i) {
      const uint32_t ref = c.refN.at(Ref{k.rep(all[i].obj), all[i].elem}), lo = static_cast<uint32_t>(all[i].lo);
      out.fields.push_back(Field{vd_field::Held, at1[i], cellBytes(all[i].width), all[i].width, lo, ref, 0, {}});
      out.fields.push_back(
          Field{vd_field::HeldX, at1[i] + wirePlanes, cellBytes(all[i].width), all[i].width, lo, ref, 0, {}});
    }
  }
  const uint32_t lasts = clocks.empty() ? 0 : room(clocks.size() + 1);
  movedAt = lasts + static_cast<uint32_t>(clocks.size());
  seatClocks(lasts, room);
  for (const Clock& x1 : clocks) {
    out.fields.push_back(Field{vd_field::Last, x1.last, 1, 2, 1, c.refN.at(Ref{x1.obj, 0}), 0, {}});
  }
  for (uint32_t r = 0; r < nr; ++r) {
    const Ref& ref = c.refs[r];
    if (d.cls[ref.obj] != Class::State || ref.elem != kNone32) continue;
    const Object& o = k.objects[ref.obj];
    Mem m;
    m.ref = r, m.w = o.width, m.stride = cellBytes(o.width), m.depth = o.count;
    m.at = room(uint64_t(m.stride) * m.depth), m.plane = room(uint64_t(m.stride) * m.depth);
    memOf[r] = static_cast<uint32_t>(mems.size());
    mems.push_back(m);
    out.fields.push_back(Field{vd_field::Memory, static_cast<uint32_t>(m.at), m.stride, m.w, m.depth, r, 0, {}});
    out.fields.push_back(Field{vd_field::Unknown, static_cast<uint32_t>(m.plane), m.stride, m.w, m.depth, r, 0, {}});
  }
  layoutViews(room);
  // For Kernel::enterCycles: begin afresh, with the slow version, one cycle at a time.
  for (uint32_t h : {kUnknown, kHold, kFresh}) {
    out.fields.push_back(Field{vd_field::Const, h, 8, 64, 1, kNone32, 0, {}});
    out.fields.back().row = 1;
  }
  stateEnd = end;
}

// The nets of a view lie together, the widest first, and so do their unknown bits: a dump compares all of them at every
// step.
void Flow::layoutViews(const std::function<uint32_t(uint64_t)>& room) {
  cutViews();
  auto width = [&](uint32_t j) {
    return k.objects[c.refs[c.outs[j]].obj].width;
  };
  std::vector<uint32_t> at(c.outs.size());
  uint32_t bytes = 0;
  for (std::vector<uint32_t>& view : views) {
    std::ranges::stable_sort(view, std::greater<>{}, [&](uint32_t j) { return cellBytes(width(j)); });
    for (uint32_t j : view) {
      const uint32_t size = cellBytes(width(j)), align = std::min(size, 64u);
      at[j] = (bytes + align - 1) / align * align, bytes = at[j] + size;
    }
  }
  const uint32_t values = room(bytes), planes = room(bytes);
  for (uint32_t view = 0; view < views.size(); ++view) {
    viewFields.push_back(out.fields.size());
    for (uint32_t j : views[view]) {
      const uint32_t w = width(j);
      out.fields.push_back(Field{vd_field::Out, values + at[j], cellBytes(w), w, 1, c.outs[j], view, {}});
      out.fields.push_back(Field{vd_field::OutX, planes + at[j], cellBytes(w), w, 1, c.outs[j], view, {}});
      if (lends[j]) lent.emplace(c.refs[c.outs[j]], Lent{values + at[j], planes + at[j], view, ranks[view]});
    }
  }
}

// What nobody but somebody outside looks at, a dump for the most part: nets that hang on the same registers and inputs
// are one view, which then rests as long as these do (viewFunction). Under a dump every net is in some view, and the logic
// of one is under many others. What is under a net hangs on no more than the net does: so the views are in an order, by
// how much they hang on, and one reads the nets of those before it instead of computing them again.
void Flow::cutViews() {
  constexpr uint32_t kMostBelow = 256, kMostViews = 1024, kPieces = 16;
  constexpr uint32_t kSmall = 40;  // a view that costs less joins one that hangs on more
  constexpr uint32_t kWorth = 20;  // what costs less is computed again
  using Below = std::vector<uint32_t>;
  std::map<uint32_t, Below> below;  // per unit: what is no net under it; {kNone32}: a lot
  std::map<uint32_t, uint32_t> weight;  // ... its cost with the logic under it, down to what is read from other views
  auto under = [&](uint32_t u, auto&& self) -> const Below& {
    auto [it, isNew] = below.try_emplace(u);
    if (!isNew) return it->second;
    std::set<uint32_t> all;
    uint32_t price = unitCost(u);
    d.eachInput(u, [&](uint32_t o) {
      const bool net = d.cls[o] == Class::Net;
      if (!net || std::ranges::any_of(d.drivers[o], [&](uint32_t v) { return d.sticks(v); })) all.insert(o);
      uint32_t its = 0;
      if (net && all.size() <= kMostBelow)
        for (uint32_t v : d.drivers[o])
          if (v != u) {
            const Below& more = self(v, self);
            all.insert(more.begin(), more.end()), its += weight[v];
          }
      if (its < kWorth) price += its;
    });
    weight[u] = price;
    below[u] = all.size() > kMostBelow || all.contains(kNone32) ? Below{kNone32} : Below(all.begin(), all.end());
    return below[u];
  };
  struct View {
    Below hangsOn;
    uint32_t rank = 0, cost = 0;
    std::vector<uint32_t> outs;
  };
  std::vector<View> found;
  std::map<Below, uint32_t> numberOf;
  auto put = [&](uint32_t view, uint32_t j, uint32_t price) {
    found[view].cost += price, found[view].outs.push_back(j);
  };
  struct Far {                  // a net that hangs on a lot
    uint32_t last, out, price;  // `last`: of the units that drive it, in the order of evaluation
  };
  std::vector<Far> far;
  lends.assign(c.outs.size(), !k.plan.dumped.empty());
  for (uint32_t j = 0; j < c.outs.size(); ++j) {
    const Ref& r = c.refs[c.outs[j]];
    std::set<uint32_t> all;
    uint32_t price = 0, whole1 = 0, last = 0, bits = 0;
    for (uint32_t u : d.driversOf(r.obj, r.elem, 0, k.objects[r.obj].width))
      if (c.drives(u, r.obj, r.elem, 0, k.objects[r.obj].width)) {
        const Below& b = under(u, under);
        all.insert(b.begin(), b.end()), price += unitCost(u), whole1 += weight[u], last = std::max(last, u);
        if (d.holds(u) || d.sticks(u) || d.listed(u) || letsGo(u)) lends[j] = 0;
        if (k.plan.units[u].proc)
          bits = k.objects[r.obj].width;
        else
          for (uint32_t x1 : k.assigns[k.plan.units[u].id].drivers)
            if (const Driver& dr = k.drivers[x1]; k.rep(dr.obj) == r.obj && dr.elem == r.elem) bits += dr.width;
      }
    if (whole1 < kWorth || bits < k.objects[r.obj].width) lends[j] = 0;  // (a bit that nobody drives is unknown)
    Below key(all.begin(), all.end());
    if (key.size() > kMostBelow || all.contains(kNone32) || found.size() >= kMostViews) {
      far.push_back({last, j, price});
      continue;
    }
    const uint32_t rank1 = 1 + static_cast<uint32_t>(key.size());
    auto [it, isNew] = numberOf.try_emplace(std::move(key), static_cast<uint32_t>(found.size()));
    if (isNew) found.push_back({it->first, rank1, 0, {}});
    put(it->second, j, price);
  }
  std::ranges::stable_sort(far, {}, &Far::last);  // (each reads only nets that come before it)
  for (size_t i = 0; i < far.size(); ++i) {
    const uint32_t piece = static_cast<uint32_t>(i * kPieces / far.size());
    if (i == 0 || found.back().rank != 2 + kMostBelow + piece)
      found.push_back({{kNone32}, 2 + kMostBelow + piece, 0, {}});
    put(static_cast<uint32_t>(found.size() - 1), far[i].out, far[i].price);
  }
  for (size_t i = 0; i < found.size(); ++i) {
    if (found[i].cost >= kSmall) continue;
    for (size_t n = 0; n < found.size(); ++n)
      if (n != i && !found[n].outs.empty() && found[n].hangsOn != Below{kNone32} &&
          std::ranges::includes(found[n].hangsOn, found[i].hangsOn)) {
        found[n].cost += found[i].cost;
        found[n].outs.insert(found[n].outs.end(), found[i].outs.begin(), found[i].outs.end());
        found[i].outs.clear();
        break;
      }
  }
  for (View& v : found) {
    if (v.outs.empty()) continue;
    std::ranges::sort(v.outs);  // (what changes together lies together, for the most part)
    views.push_back(std::move(v.outs)), ranks.push_back(v.rank);
    // It is asked for once a cycle at the most, that is every other step.
    bool often = !k.seen || v.hangsOn == Below{kNone32};
    if (!often) {
      std::vector<uint64_t> moved(k.seen->words);
      for (uint32_t o : v.hangsOn) k.seen->add(moved, o);
      uint32_t steps = 0;
      for (uint64_t w : moved) steps += static_cast<uint32_t>(std::popcount(w));
      often = 3 * steps > k.seen->slots;
    }
    rests.push_back(!often);
  }
}

uint32_t Flow::more(uint32_t bytes, uint32_t align) {
  stateEnd = (stateEnd + align - 1) / align * align;
  const uint64_t was = stateEnd;
  stateEnd += bytes;
  if (stateEnd > UINT32_MAX / 2) throw Refuse{"a state of more than 2 GB"};
  return static_cast<uint32_t>(was);
}

void Flow::mark(const Bits& who) {
  for (uint32_t w = 0; w < who.size(); ++w)
    if (who[w]) store(Or(load(x.i64, actPtr(w)), x.ci64(who[w])), actPtr(w));
}

void Flow::findReaders() {
  regReaders.assign(regs.size(), {}), memReaders.assign(mems.size(), {}), wireReaders.clear(), inputReaders.clear();
  for (const Part& p : parts) {
    for (uint32_t r : p.reads.regs) setBit(p.insideRegs.count(r) ? regReaders[r].open : regReaders[r].always, p.place);
    for (uint32_t m : p.reads.mems) setBit(memReaders[m], p.place);
    for (uint32_t u : p.reads.wires)
      setBit(p.insideWires.count(u) ? wireReaders[u].open : wireReaders[u].always, p.place);
    for (uint32_t u : p.reads.inputs) setBit(inputReaders[u], p.place);
  }
  for (uint32_t m = 0; m < mems.size();
       ++m)  // who writes over another's word: that one has it to write again, the same or not
    if (memWriters[m].size() > 1)
      for (uint32_t i : memWriters[m]) setBit(memReaders[m], parts[numLogic + i].place);
}

void Flow::findGuard(Part& p) {
  std::map<uint32_t, std::vector<Reader>> regsAt, wiresAt;
  std::set<uint32_t> fixed;  // registers that a body loads before it begins
  auto reads1 = [&](uint32_t id, Reader by) {
    eachRead(
        k, id,
        [&](uint32_t o, uint32_t elem) {
          if (d.cls[o] != Class::State || d.memory[o]) return;
          for (uint32_t i = elem == kNone32 ? 0 : elem; i < k.objects[o].count && (elem == kNone32 || i == elem); ++i)
            if (c.refN.count(Ref{o, i}) && regOf[refOf(o, i)] != kNone32) regsAt[regOf[refOf(o, i)]].push_back(by);
        },
        [](const Expr&) {});
  };
  auto target = [&](uint32_t id, Reader by, auto&& self) -> void {
    const LVal& l = k.lvals[id];
    if (l.op == LOp::Concat) {
      for (uint32_t i = 0; i < k.extra[l.a]; ++i) self(k.extra[l.a + 1 + i], by, self);
      return;
    }
    if (l.index != kNone32)
      for (uint32_t i = 0; i < k.extra[l.index]; ++i) reads1(k.extra[l.index + 1 + i], by);
    if (l.op == LOp::Bit || l.op == LOp::IdxPart) reads1(l.a, by);
  };
  for (uint32_t t = 1; t < texts.size(); ++t)
    for (uint32_t pc = 1; pc + 1 < texts[t].code->ins.size(); ++pc) {
      const Instr& in = texts[t].code->ins[pc];
      const Reader by{{t, pc}, kNone32};
      if (in.op == SOp::Assign || in.op == SOp::AssignNB) reads1(in.b, by), target(in.a, by, target);
      if (in.op == SOp::Assign)
        d.leaves(in.a, [&](const LVal& l) {
          const uint32_t o = k.rep(l.obj);
          for (uint32_t i = 0; i < k.objects[o].count; ++i)
            if (d.cls[o] == Class::State && c.refN.count(Ref{o, i}) && regOf[refOf(o, i)] != kNone32)
              fixed.insert(regOf[refOf(o, i)]);
        });
      if (in.op == SOp::JumpIfNot) reads1(in.b, by);
      if (in.op == SOp::Case) {
        reads1(in.a, by);
        for (uint32_t i = 0; i < texts[t].code->caseTables[in.b][0]; i += 2)
          reads1(texts[t].code->caseTables[in.b][1 + i], by);
      }
    }
  for (uint32_t u : inputsFirst) {
    if (wires.count(u))
      wiresAt[u].push_back(Reader{{}, u});
    else if (!k.plan.units[u].proc)
      reads1(k.assigns[k.plan.units[u].id].expr, Reader{{}, u});
  }
  struct What {
    Place at;
    uint32_t id;
    bool wire;
    int64_t weight;  // 0: its own
  };
  std::vector<What> all;
  const std::set<uint32_t> own(p.regs.begin(), p.regs.end());
  for (auto& [r, by] : regsAt)
    if (!fixed.count(r))
      all.push_back({outermost(whereRead(by)), r, false, own.count(r) ? 0 : int64_t(cellBytes(regs[r].w))});
  for (auto& [u, by] : wiresAt) all.push_back({outermost(whereRead(by)), u, true, 2});
  std::map<Place, int64_t> gain;  // per statement that not every way through its process passes
  auto above = [&](Place at1, auto&& each) {
    Text& t = texts[at1.text];
    if (!t.code || !at1.pc) return;
    meet(t, 1, 1);
    for (uint32_t pc = at1.pc; pc && pc != kNone32; pc = t.above[pc]) each(Place{at1.text, pc});
  };
  std::map<uint32_t, std::set<uint32_t>> always;  // per text: what every way passes
  for (uint32_t t = 1; t < texts.size(); ++t)
    if (texts[t].unit == kNone32)
      above(Place{t, static_cast<uint32_t>(texts[t].code->ins.size() - 1)}, [&](Place q) { always[t].insert(q.pc); });
  for (const What& w : all)
    above(w.at, [&](Place q) {
      if (!always[q.text].count(q.pc)) gain[q] += w.weight;
    });
  double best = 0;
  for (auto& [at1, g] : gain) {
    if (g <= 0) continue;
    double depth = 0;  // conditions passed on the way: a statement above which another one can follow
    const Text& t = texts[at1.text];
    for (uint32_t pc = at1.pc; pc && pc != kNone32; pc = t.above[pc])
      if (const uint32_t up1 = t.above[pc];
          up1 && up1 != kNone32 && (t.code->ins[up1].op == SOp::JumpIfNot || t.code->ins[up1].op == SOp::Case))
        ++depth;
    const double score = double(g) * (1.0 - std::pow(0.5, depth));
    if (score > best) best = score, p.guard = at1, p.guarded = true;
  }
  if (!p.guarded) return;
  for (const What& w : all)
    above(w.at, [&](Place q) {
      if (q == p.guard) (w.wire ? p.insideWires : p.insideRegs).insert(w.id);
    });
}

void Flow::arrange() {
  const uint32_t n = static_cast<uint32_t>(parts.size()) - numLogic;
  for (uint32_t i = 0; i < numLogic; ++i) parts[i].place = i;
  std::vector<uint32_t> writer(regs.size(), kNone32);
  memWriters.assign(mems.size(), {});
  for (uint32_t i = 0; i < n; ++i) {
    const Part& p = parts[numLogic + i];
    for (uint32_t r : p.regs) writer[r] = i;
    for (uint32_t pi : p.procs)
      for (const Instr& in : d.codeOf(pi).ins)
        if (in.op == SOp::AssignNB || in.op == SOp::Assign)
          d.leaves(in.a, [&](const LVal& l) {
            if (const uint32_t o = k.rep(l.obj); d.memory[o]) memWriters[memOf[refOf(o, kNone32)]].insert(i);
          });
  }
  std::vector<std::map<uint32_t, int64_t>> before(n), after(n);  // reader -> writer, by the bytes read
  auto edge = [&](uint32_t reader, uint32_t w, int64_t bytes) {
    if (w != kNone32 && w != reader) before[reader][w] += bytes, after[w][reader] += bytes;
  };
  for (uint32_t i = 0; i < n; ++i) {
    for (uint32_t r : parts[numLogic + i].reads.regs) edge(i, writer[r], cellBytes(regs[r].w));
    for (uint32_t m : parts[numLogic + i].reads.mems)
      for (uint32_t w : memWriters[m]) edge(i, w, 16);
  }
  std::vector<int64_t> gain(n, 0);
  std::vector<uint32_t> in(n), outs(n);
  for (uint32_t i = 0; i < n; ++i) {
    outs[i] = static_cast<uint32_t>(before[i].size()), in[i] = static_cast<uint32_t>(after[i].size());
    for (auto& [w, b] : before[i]) gain[i] += b;
    for (auto& [r, b] : after[i]) gain[i] -= b;
  }
  std::vector<uint8_t> done(n, 0);
  std::vector<uint32_t> ready[2];  // that nobody left reads (they come first), that read nobody left (last)
  for (uint32_t i = n; i-- > 0;) {
    if (!in[i])
      ready[0].push_back(i);
    else if (!outs[i])
      ready[1].push_back(i);
  }
  std::set<std::pair<int64_t, uint32_t>> best;
  for (uint32_t i = 0; i < n; ++i) best.insert({-gain[i], i});
  uint32_t first = firstPlace(), last = first + n;
  for (uint32_t left = n; left--;) {
    uint32_t i = kNone32;
    bool front = true;
    for (int which = 0; which < 2 && i == kNone32; ++which)
      while (i == kNone32 && !ready[which].empty()) {
        const uint32_t c1 = ready[which].back();
        ready[which].pop_back();
        if (!done[c1]) i = c1, front = which == 0;
      }
    if (i == kNone32) i = best.begin()->second;
    done[i] = 1;
    best.erase({-gain[i], i});
    parts[numLogic + i].place = front ? first++ : --last;
    auto change = [&](uint32_t j, int64_t by) {
      if (done[j]) return;
      best.erase({-gain[j], j});
      gain[j] += by;
      best.insert({-gain[j], j});
    };
    for (auto& [w, b] : before[i]) {
      change(w, b);
      if (!--in[w] && !done[w]) ready[0].push_back(w);
    }
    for (auto& [r, b] : after[i]) {
      change(r, -b);
      if (!--outs[r] && !done[r]) ready[1].push_back(r);
    }
  }
  if (const uint32_t ordered =
          c.ordered()) {  // those that write one memory: in the order of their groups (the parts are in it)
    if (k.plan.wide() || std::ranges::any_of(clocks, [&](const Clock& x1) {
          return std::ranges::any_of(x1.senses, [&](const auto& s) { return ordered >> s.first & 1; });
        }))
      throw Refuse{"a memory that two clocks of the design's own write"};
    std::set<uint32_t> some;
    for (const std::set<uint32_t>& ws : memWriters)
      if (ws.size() > 1) some.insert(ws.begin(), ws.end());
    std::vector<uint32_t> turns;
    for (uint32_t i : some) turns.push_back(parts[numLogic + i].place);
    std::ranges::sort(turns);
    auto turn = turns.begin();
    for (uint32_t i : some) parts[numLogic + i].place = *turn++;
  }
  std::vector<uint32_t> latest(regs.size(), 0), memLatest(mems.size(), 0);
  for (uint32_t i = numLogic; i < parts.size(); ++i) {
    for (uint32_t r : parts[i].reads.regs) latest[r] = std::max(latest[r], parts[i].place);
    for (uint32_t m : parts[i].reads.mems) memLatest[m] = std::max(memLatest[m], parts[i].place);
  }
  for (uint32_t i = numLogic; i < parts.size(); ++i) {
    Part& p = parts[i];
    for (uint32_t r : p.regs)
      if (latest[r] > p.place) p.shadows.push_back(r);
  }
  for (uint32_t m = 0; m < mems.size(); ++m)
    for (uint32_t w : memWriters[m])
      if (memWriters[m].size() > 1 || memLatest[m] > parts[numLogic + w].place) parts[numLogic + w].late.insert(m);
  shareShadows();
  for (uint32_t i = numLogic; i < parts.size(); ++i)
    if (Part& p = parts[i]; !p.shadows.empty()) p.shadowAt = more(2 * span(p), 64);
}

}  // namespace vams::be::cyc
