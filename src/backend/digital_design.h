// What the kernels of clocked logic know of a design (digital_cycle.cpp: many equal parts side by
// side; digital_flow.cpp: the rest, one after the other): which variables the clocked processes
// own, which nets are functions of them, and the shape of a component.
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "digital_gen.h"
#include "llvm_unit.h"
#include "vams/dig/canon.h"
#include "vams/dig/trial.h"

namespace vams::be::cyc {

using namespace dig;

inline uint64_t ones(uint32_t w) {
  return w >= 64 ? ~uint64_t(0) : (uint64_t(1) << w) - 1;
}

struct Refuse {  // thrown: the design keeps running event by event
  std::string why;
  uint32_t process = kNone32;  // it is this one that cannot be in a kernel
  bool loop = false;   // the logic goes round: a flow that settles it as the sweep does can have it (Design::settles)
  bool large = false;  // LLVM would take minutes for it, in any form
};

struct Ref {
  uint32_t obj, elem;  // elem kNone32: a memory, all of it
  auto operator<=>(const Ref&) const = default;
};
enum class Class : uint8_t { State, Net, Ext, Local };

// What the analysis knows of the whole design.
struct Design {
  const Kernel& k;
  const Plan& p;
  std::vector<Class> cls;                            // per object
  std::vector<uint8_t> memory;                       // per object: an array some statement indexes with a variable
  std::vector<uint8_t> rom;                          // ... that no component writes
  std::vector<std::vector<uint32_t>> drivers;        // per object: the units that drive it
  std::map<uint32_t, Code> flat;                     // per code: its loops written out
  std::vector<std::pair<uint32_t, uint32_t>> procs;  // (process, group)
  std::vector<uint32_t> place;                       // per process: its index in Plan::members
  std::vector<uint8_t> leads;                        // per object: a unit evaluated by events reads it
  std::vector<uint8_t> noisy;                        // per object: an `always` the components do not run writes it
  std::vector<uint32_t> clocks;                      // the objects whose edges wake a group
  const std::map<uint32_t, std::string>& out;        // the processes that are not to be in a component, and why

  Design(const Kernel& kernel, const std::map<uint32_t, std::string>& refused)
      : k(kernel), p(kernel.plan), out(refused) {}

  const Code& codeOf(uint32_t proc) {
    const uint32_t c = k.processes[proc].first;
    auto it = flat.find(c);
    if (it == flat.end()) {
      it = flat.emplace(c, Code()).first;
      if (!unrollLoops(k, k.codes[c], it->second)) throw Refuse{"a loop"};
    }
    return it->second;
  }
  const std::vector<EventItem>& itemsOf(uint32_t proc) const {
    return k.eventControls[k.codes[k.processes[proc].first].ins[0].a].items;
  }
  // After a trial run: the steps of it in which something woke the group.
  const std::vector<uint64_t>& wokenIn(uint32_t group) {
    if (woken_.empty()) {
      woken_.assign(p.groups.size(), std::vector<uint64_t>(k.seen->words));
      for (uint32_t o : clocks)
        for (const Plan::Sense* s = p.senses.begin(o); s != p.senses.end(o); ++s) {
          if (s->target >= p.groups.size()) continue;
          const std::vector<uint64_t> e = k.seen->edges(o, s->edge);
          for (uint32_t w = 0; w < e.size(); ++w) woken_[s->target][w] |= e[w];
        }
    }
    return woken_[group];
  }
  // The units that may drive bits [lo, lo + w) of an element of `o`: `drivers`, or those of them that drive this element
  // of an array, or this one bit of a net put together from many pieces (Shape::drives has the last word).
  std::span<const uint32_t> driversOf(uint32_t o, uint32_t elem, int64_t lo, uint32_t w) {
    constexpr size_t kMany = 8;
    const std::vector<uint32_t>& all = drivers[o];
    const bool array = k.objects[o].count != 1;
    const uint32_t places = array ? k.objects[o].count : k.objects[o].width;
    const int64_t place = array ? elem : lo;
    if (all.size() <= kMany || (!array && w != 1) || place < 0 || place >= int64_t(places)) return all;
    auto [it, isNew] = driversAt_.try_emplace(o);
    std::vector<std::vector<uint32_t>>& at = it->second;
    if (isNew && std::ranges::none_of(all, [&](uint32_t u) { return p.units[u].proc; })) {
      at.resize(places);
      for (uint32_t u : all)
        for (uint32_t x : k.assigns[p.units[u].id].drivers) {
          const Driver& r = k.drivers[x];
          if (k.rep(r.obj) != o) continue;
          const int64_t from = array ? r.elem : r.lo, to = from + (array ? 1 : int64_t(r.width));
          for (int64_t i = std::max<int64_t>(from, 0); i < std::min<int64_t>(to, places); ++i)
            if (std::vector<uint32_t>& us = at[static_cast<size_t>(i)]; us.empty() || us.back() != u) us.push_back(u);
        }
    }
    return at.empty() ? all : at[static_cast<size_t>(place)];
  }
  bool isDumped(uint32_t o) const { return o < p.dumped.size() && p.dumped[o]; }
  bool isRead(uint32_t o) const { return p.threadReads[o] || isDumped(o); }  // by others than the kernels
  bool holds(uint32_t u) const { return p.keep(u) != Plan::Keep::Nothing; }
  // Logic whose value hangs on what it was: latches, and loops. Of a component that has any (all there is, then:
  // digital_cycle.cpp) the shared logic is evaluated whenever something it reads has changed, as in the sweep and in
  // its order.
  bool settles = false;
  bool latch(uint32_t u) const { return p.keep(u) == Plan::Keep::Latch || listed(u); }
  bool listed(uint32_t u) const { return p.keep(u) == Plan::Keep::Listed; }
  bool sticks(uint32_t u) const { return latch(u) || (settles && u < p.loops.size() && p.loops[u]); }
  // What wakes a unit of the logic: each object once. Found at the first call: every part asks for all of the logic below it.
  const std::vector<uint32_t>& inputsOf(uint32_t u) const {
    if (inputs_.empty()) inputs_.resize(p.units.size());
    std::optional<std::vector<uint32_t>>& is = inputs_[u];
    if (is) return *is;
    is.emplace();
    std::set<uint32_t> had;
    auto add = [&](uint32_t o) {
      if (had.insert(k.rep(o)).second) is->push_back(k.rep(o));
    };
    const Plan::Unit& un = p.units[u];
    if (!un.proc) {
      eachRead(k, k.assigns[un.id].expr, [&](uint32_t o, uint32_t) { add(o); }, [](const Expr&) {});
    } else {
      for (const std::vector<uint32_t>& ds : k.eventControls[k.codes[k.processes[un.id].first].ins[0].a].deps)
        for (uint32_t o : ds) add(o);
    }
    return *is;
  }
  template <class Fn>
  void eachInput(uint32_t u, Fn&& fn) const {
    for (uint32_t o : inputsOf(u)) fn(o);
  }
  // ... and what it reads without waiting for it (Keep::Listed; of any such unit: a few too many).
  template <class Fn>
  void eachNeeded(uint32_t u, Fn&& fn) const {
    eachInput(u, fn);
    for (uint32_t o = 0; listed(u) && o < p.unnamed.size(); ++o)
      if (p.unnamed[o]) fn(o);
  }
  // The elements an lvalue may write (not a concatenation).
  template <class Fn>
  void eachElement(const LVal& l, Fn&& fn) const {
    const uint32_t o = k.rep(l.obj);
    uint32_t elem = 0;
    if (l.index == kNone32) return fn(0u);
    if (!element(o, l.index, elem))
      for (uint32_t i = 0; i < k.objects[o].count; ++i) fn(i);
    else if (elem < k.objects[o].count)
      fn(elem);
  }
  // The variables, element by element, that an `always` block of the logic writes.
  std::map<uint32_t, std::set<Ref>> written;
  const std::set<Ref>& writtenBy(uint32_t proc) {
    auto [it, isNew] = written.try_emplace(proc);
    if (isNew)
      for (const Instr& in : codeOf(proc).ins)
        if (in.op == SOp::Assign)
          leaves(in.a,
                 [&](const LVal& l) { eachElement(l, [&](uint32_t e) { it->second.insert(Ref{k.rep(l.obj), e}); }); });
    return it->second;
  }
  // What a unit of the logic drives, piece by piece.
  std::vector<Driver> drivenBy(uint32_t u) {
    const Plan::Unit& un = p.units[u];
    std::vector<Driver> out1;
    if (!un.proc) {
      for (uint32_t x : k.assigns[un.id].drivers) out1.push_back(k.drivers[x]);
      return out1;
    }
    for (const Ref& w : writtenBy(un.id)) {
      Driver r;
      r.obj = w.obj, r.elem = w.elem, r.lo = 0, r.width = k.objects[w.obj].width;
      out1.push_back(r);
    }
    return out1;
  }
  // Whether an expression reads a variable or a net. (The same ones are asked about again and again.)
  bool reads(uint32_t e) const {
    if (e >= reads_.size()) reads_.resize(k.exprs.size(), Reads::NotAsked);
    if (reads_[e] == Reads::NotAsked) {
      std::vector<uint32_t> objs;
      k.collectReads(e, objs);
      reads_[e] = objs.empty() ? Reads::Nothing : Reads::Something;
    }
    return reads_[e] == Reads::Something;
  }
  // Constants whose value is another one in each of several equal parts (Flow::Twins): while the function of all of them is made, nobody
  // knows it.
  std::set<uint32_t> loose;
  bool constant(uint32_t e, int64_t& v) const {
    if (reads(e) || loose.contains(e)) return false;
    elab::I128 i = 0;
    if (!const_cast<Kernel&>(k).evalIndex(e, i) || i > INT32_MAX || i < INT32_MIN) {
      v = INT64_MIN;  // no such element
      return true;
    }
    v = static_cast<int64_t>(i);
    return true;
  }
  // The value of an expression that reads nothing and has no x or z bit.
  bool value(uint32_t e, uint64_t& v) const {
    const Expr& x = k.exprs[e];
    if (x.isReal() || x.width > 64 || loose.contains(e)) return false;
    if (x.op != EOp::Const && reads(e)) return false;
    LogicVec r = x.op == EOp::Const ? k.consts[x.a] : const_cast<Kernel&>(k).evalVec(e);
    if (r.hasUnknown()) return false;
    v = r.a()[0];
    return true;
  }
  // The element a list of constant indices selects. false: some index varies.
  bool element(uint32_t o, uint32_t list, uint32_t& elem) const {
    for (uint32_t i = 0; i < k.extra[list]; ++i)
      if (reads(k.extra[list + 1 + i])) return false;
    if (!const_cast<Kernel&>(k).elemIndex(k.objects[o], list, elem)) elem = kNone32 - 1;  // none
    return true;
  }
  // An array of nets, or of variables that a process writes with `=`, read (or written) with an index that varies: the
  // kernels have every element, and choose.
  static constexpr uint32_t kMostNets = 256, kMostOwn = 64;
  bool varies(uint32_t o, uint32_t list) const {
    uint32_t elem;
    if (memory[o] || cls[o] == Class::Ext || element(o, list, elem)) return false;
    if (k.objects[o].count > kMostNets) throw Refuse{"a long net array read with a variable index"};
    return true;
  }
  void scanExpr(uint32_t id) {  // which arrays are indexed by a variable
    const Expr& e = k.exprs[id];
    auto list = [&](uint32_t at) {
      for (uint32_t i = 0; i < k.extra[at]; ++i) scanExpr(k.extra[at + 1 + i]);
    };
    switch (e.op) {
      case EOp::Const:
      case EOp::Read:
      case EOp::Scope:
      case EOp::Empty: return;
      case EOp::ReadElem: {
        uint32_t elem;
        if (!element(k.rep(e.a), e.b, elem)) memory[k.rep(e.a)] = 1;
        list(e.b);
        return;
      }
      case EOp::Concat:
      case EOp::Resolve: return list(e.a);
      case EOp::SysCall: return list(e.b);
      case EOp::Repl: return scanExpr(e.b);
      case EOp::PartSel:
      case EOp::Neg:
      case EOp::BitNot:
      case EOp::LogNot:
      case EOp::RedAnd:
      case EOp::RedNand:
      case EOp::RedOr:
      case EOp::RedNor:
      case EOp::RedXor:
      case EOp::RedXnor:
      case EOp::Resize: return scanExpr(e.a);
      case EOp::Cond: scanExpr(e.c); [[fallthrough]];
      default: scanExpr(e.a), scanExpr(e.b);
    }
  }
  template <class Fn>
  void leaves(uint32_t lval, Fn&& fn) const {
    const LVal& l = k.lvals[lval];
    if (l.op == LOp::Concat) {
      for (uint32_t i = 0; i < k.extra[l.a]; ++i) leaves(k.extra[l.a + 1 + i], fn);
    } else {
      fn(l);
    }
  }
  void scanCode(const Code& c) {
    for (const Instr& in : c.ins) {
      if (in.op == SOp::Assign || in.op == SOp::AssignNB) {
        scanExpr(in.b);
        leaves(in.a, [&](const LVal& l) {
          uint32_t elem;
          if (l.index != kNone32 && !element(k.rep(l.obj), l.index, elem)) memory[k.rep(l.obj)] = 1;
        });
      }
      if (in.op == SOp::JumpIfNot) scanExpr(in.b);
      if (in.op == SOp::Case) {
        scanExpr(in.a);
        for (uint32_t i = 0; i < c.caseTables[in.b][0]; i += 2) scanExpr(c.caseTables[in.b][1 + i]);
      }
    }
  }

  // The leading registers a process writes, in the order it writes them. A path that writes one
  // twice, or two in another order: its events cannot be told from the values after the cycle.
  std::vector<Ref> leadsOf(uint32_t proc) {
    const Code& c = codeOf(proc);
    std::vector<Ref> rank;
    std::vector<uint32_t> done(c.ins.size(), 0);
    bool loops = false;
    for (uint32_t pc = 1; pc + 1 < c.ins.size(); ++pc) loops = loops || backJump(c, pc);
    auto refs = [&](const Instr& in, auto&& fn) {
      if (in.op != SOp::AssignNB && in.op != SOp::Assign) return;
      std::vector<LVal> ls;
      leaves(in.a, [&](const LVal& l) { ls.push_back(l); });
      for (size_t i = ls.size(); i-- > 0;) {  // the rightmost first (Kernel::scheduleNba)
        const uint32_t o = k.rep(ls[i].obj);
        if (!leads[o]) continue;
        if (loops) throw Refuse{"a loop, and what leads to a watched variable"};
        uint32_t elem = 0;
        if (ls[i].index != kNone32 && (memory[o] || !element(o, ls[i].index, elem)))
          throw Refuse{"a memory that leads to a watched variable"};
        if (in.op == SOp::Assign) throw Refuse{"a blocking assignment that leads to a watched variable"};
        fn(Ref{o, elem});
      }
    };
    for (const Instr& in : c.ins)
      refs(in, [&](Ref r) {
        if (std::find(rank.begin(), rank.end(), r) == rank.end()) rank.push_back(r);
      });
    if (rank.empty()) return rank;
    for (uint32_t pc = 1; pc + 1 < c.ins.size(); ++pc) {
      const Instr& in = c.ins[pc];
      refs(in, [&](Ref r) {
        const uint32_t n = static_cast<uint32_t>(std::find(rank.begin(), rank.end(), r) - rank.begin()) + 1;
        // (Twice in a row: who waits for the register itself sees both. A net that hangs on it is evaluated after them,
        // once.)
        if (n < done[pc] || (n == done[pc] && k.plan.observed[r.obj] == 1))
          throw Refuse{"several assignments a cycle to what leads to a watched variable"};
        done[pc] = n;
      });
      auto to = [&](uint32_t t) {
        done[t] = std::max(done[t], done[pc]);
      };
      if (in.op == SOp::Jump)
        to(in.a);
      else if (in.op == SOp::Case) {
        for (uint32_t i = 0; i < c.caseTables[in.b][0]; i += 2) to(c.caseTables[in.b][2 + i]);
        to(in.c);
      } else {
        to(pc + 1);
        if (in.op == SOp::JumpIfNot) to(in.a);
      }
    }
    return rank;
  }

  void classify() {
    const uint32_t n = static_cast<uint32_t>(k.objects.size());
    leads.assign(n, 0);
    bool some = false;  // such logic reads what it does not wait for as well
    for (uint32_t u = 0; u < p.queuedUnits; ++u) some = some || (p.units[u].id != kNone32 && listed(u));
    if (some) std::copy(p.unnamed.begin(), p.unnamed.end(), leads.begin());
    for (uint32_t o = 0; o < n; ++o) {
      for (const Plan::Fan* f = p.objFan.begin(o); f != p.objFan.end(o); ++f)
        leads[o] = leads[o] || f->unit < p.queuedUnits;
      if (o < p.cellBase.size() && p.cellBase[o] != kNone32)
        for (uint32_t e = 0; e < k.objects[o].count; ++e)
          for (const Plan::Fan* f = p.cellFan.begin(p.cellBase[o] + e); f != p.cellFan.end(p.cellBase[o] + e); ++f)
            leads[o] = leads[o] || f->unit < p.queuedUnits;
      if (std::any_of(p.senses.begin(o), p.senses.end(o),
                      [&](const Plan::Sense& s) { return s.target < p.groups.size(); }))
        clocks.push_back(o);
    }
    std::vector<uint8_t> constantUnit(p.queuedUnits, 0);
    for (const Plan::Batch& b : p.batches)
      for (uint32_t u = b.first; b.constant && u < std::min(b.first + b.count, p.queuedUnits); ++u) constantUnit[u] = 1;
    place.assign(k.processes.size(), kNone32);
    cls.assign(n, Class::Ext), memory.assign(n, 0), rom.assign(n, 0), drivers.resize(n);
    for (uint32_t u = 0; u < p.units.size(); ++u) {
      const Plan::Unit& unit = p.units[u];
      if (unit.id == kNone32) continue;
      const bool isNet = u >= p.queuedUnits || constantUnit[u];
      std::set<uint32_t> outs;
      if (unit.proc) {
        const Code& c = codeOf(unit.id);
        for (const Instr& in : c.ins)
          if (in.op == SOp::Assign) leaves(in.a, [&](const LVal& l) { outs.insert(k.rep(l.obj)); });
      } else {
        for (uint32_t d : k.assigns[unit.id].drivers) outs.insert(k.rep(k.drivers[d].obj));
      }
      for (uint32_t o : outs) {
        if (isNet) cls[o] = Class::Net;
        drivers[o].push_back(isNet ? u : kNone32);
      }
    }
    for (uint32_t o = 0; o < n; ++o)
      if (std::find(drivers[o].begin(), drivers[o].end(), kNone32) != drivers[o].end())
        cls[o] = Class::Ext, drivers[o].clear();  // its value is evaluated by events
    for (uint32_t g = 0; g < p.groups.size(); ++g)
      for (const Plan::Batch& b : p.groups[g].batches)
        for (uint32_t m = b.first; m < b.first + b.count && !b.alone; ++m)
          if (!out.count(p.members[m])) procs.emplace_back(p.members[m], g), place[p.members[m]] = m;
    if (procs.empty()) throw Refuse{out.empty() ? "no clocked process the plan can run" : ""};
    std::sort(procs.begin(), procs.end());
    noisy.assign(n, 0);
    for (uint32_t i = 0; i < k.processes.size(); ++i) {
      if (p.mode[i] == Plan::Mode::Thread || p.mode[i] == Plan::Mode::Sweep || !Plan::runs(p.mode[i]) ||
          place[i] != kNone32)
        continue;
      for (const Instr& in : k.codes[k.processes[i].first].ins)
        if (in.op == SOp::Assign || in.op == SOp::AssignNB || in.op == SOp::AssignTemp || in.op == SOp::Trigger)
          leaves(in.a, [&](const LVal& l) {
            if (l.obj != kNone32) noisy[k.rep(l.obj)] = 1;
          });
    }
    std::vector<uint32_t> writers(n, 0);
    for (auto& [pi, g] : procs) {
      const Code& c = codeOf(pi);
      scanCode(c);
      std::set<uint32_t> own;
      for (const Instr& in : c.ins) {
        if (in.op == SOp::AssignNB) leaves(in.a, [&](const LVal& l) { cls[k.rep(l.obj)] = Class::State; });
        if (in.op == SOp::Assign) leaves(in.a, [&](const LVal& l) { own.insert(k.rep(l.obj)); });
      }
      for (uint32_t o : own) ++writers[o];
    }
    // A blocking-assigned variable: a local one when several blocks use it (each writes it first) or nobody reads it
    // later.
    for (uint32_t o = 0; o < n; ++o)
      if (writers[o] && memory[o] && k.objects[o].count <= kMostOwn) memory[o] = 0;  // (varies)
    for (uint32_t o = 0; o < n; ++o)
      if (writers[o])
        cls[o] = writers[o] > 1 || noisy[o] || o >= p.madeObjects || cls[o] == Class::Net
                     ? Class::Local
                     : Class::State;  // (or the logic uses it too)
    for (uint32_t u = p.queuedUnits; u < p.units.size(); ++u) {
      if (p.units[u].id == kNone32) continue;
      if (p.units[u].proc)
        scanCode(codeOf(p.units[u].id));
      else
        scanExpr(k.assigns[p.units[u].id].expr);
    }
    for (uint32_t o = 0; o < n; ++o) {
      if (!memory[o]) continue;
      if (cls[o] == Class::Net) memory[o] = 0;  // (varies)
      if (cls[o] == Class::Ext) rom[o] = 1, cls[o] = Class::State;
    }
  }

 private:
  enum class Reads : uint8_t { NotAsked, Nothing, Something };
  mutable std::vector<Reads> reads_;          // per expression
  mutable std::vector<std::optional<std::vector<uint32_t>>> inputs_;  // per unit: inputsOf
  std::vector<std::vector<uint64_t>> woken_;  // per group: wokenIn, all of them made at the first call
  std::map<uint32_t, std::vector<std::vector<uint32_t>>> driversAt_;  // driversOf; empty: a process drives it
};

// One component, walked in the order the code generator walks it: `key` is its shape, the lists
// hold what may differ between components of that shape.
struct Shape {
  Design& d;
  const Kernel& k;
  std::vector<std::pair<uint32_t, uint32_t>> procs;  // (process, group)
  std::string key;
  std::vector<Ref> refs;
  std::map<Ref, uint32_t> refN;
  std::vector<uint64_t> consts;
  std::vector<uint8_t>
      plain;  // per constant: it is a value and nothing else, wherever it stands (no index, count or label)
  std::map<uint32_t, uint32_t> constN, exprN, unitN;
  uint32_t groups = 0;
  uint32_t ownRefs = kNone32;  // refs from here on: views alone read them
  std::vector<uint32_t> outs;  // refs: nets that somebody outside reads, computed on demand (Emitter::view)

  Shape(Design& design, std::vector<std::pair<uint32_t, uint32_t>> ps) : d(design), k(design.k), procs(std::move(ps)) {
    for (auto& [pi, g] : procs) {
      u32(g);
      groups |= 1u << k.plan.bitOf(g);
      code(d.codeOf(pi));
    }
  }
  // A part of a component: its units with a place in the state (`closed`) are read there, not evaluated.
  const std::vector<uint8_t>* closed = nullptr;
  std::vector<uint32_t> units;  // `closed`: all that it comes to, in the order of `unitN`
  Shape(Design& design, const std::vector<uint8_t>* places) : d(design), k(design.k), closed(places) {}
  std::function<bool(const Ref&)> lent;  // a net that is read from a place, whoever drives it
  void u32(uint32_t v) { key.append(reinterpret_cast<const char*>(&v), 4); }
  void u64(uint64_t v) { key.append(reinterpret_cast<const char*>(&v), 8); }

  void ref(uint32_t o, uint32_t elem) {
    auto [it, isNew] = refN.try_emplace(Ref{o, elem}, static_cast<uint32_t>(refs.size()));
    if (isNew) refs.push_back(Ref{o, elem});
    u32(it->second);
    if (!isNew) return;
    if (d.rom[o] && d.noisy[o]) throw Refuse{"a memory another kind of process writes"};
    if (d.memory[o] && d.cls[o] == Class::Local) throw Refuse{"a large array that several processes use"};
    const Object& x = k.objects[o];
    u32(static_cast<uint32_t>(d.cls[o]) | uint32_t(d.memory[o]) << 8 | uint32_t(d.rom[o]) << 9);
    u32(x.width);
    if (d.memory[o]) {
      u32(x.count);
      for (const Dim& m : x.dims) u64(static_cast<uint64_t>(m.left)), u64(static_cast<uint64_t>(m.right));
    }
  }
  // The nets that wake its groups; and all the logic whose value hangs on what it was, whoever reads it.
  void clocks() {
    for (uint32_t u = k.plan.queuedUnits; u < k.plan.units.size() && d.settles; ++u)
      if (k.plan.units[u].id != kNone32 && d.sticks(u))
        for (const Driver& r : d.drivenBy(u))
          if (d.cls[k.rep(r.obj)] == Class::Net) netOf(k.rep(r.obj), r.elem, r.lo, r.width);
    for (uint32_t o : d.clocks)
      if (d.cls[o] == Class::Net) netOf(o, 0, 0, k.objects[o].width);
  }
  // Bits [lo, lo + w) of a net: the units that drive them.
  void net(uint32_t o, uint32_t elem, int64_t lo, uint32_t w) { netOf(o, elem, lo, w); }
  void netOf(uint32_t o, uint32_t elem, int64_t lo, uint32_t w) {
    ref(o, elem);
    u64(static_cast<uint64_t>(lo)), u32(w);
    if (lent && lent(Ref{o, elem})) return u32(0xFFFF0016u);
    if (lo < 0 || lo + int64_t(w) > int64_t(k.objects[o].width))
      lo = 0, w = k.objects[o].width;  // beyond its ends: the emitters take bits of the whole
    for (uint32_t u : d.driversOf(o, elem, lo, w)) {
      if (!drives(u, o, elem, lo, w)) continue;
      auto [it, isNew] = unitN.try_emplace(u, static_cast<uint32_t>(unitN.size()));
      u32(0xFFFF0010u), u32(it->second);
      if (!isNew) continue;
      if (closed) units.push_back(u);
      if (closed && (*closed)[u]) {
        u32(0xFFFF0015u);
        for (const Driver& r : d.drivenBy(u)) ref(k.rep(r.obj), r.elem), u32(static_cast<uint32_t>(r.lo)), u32(r.width);
        continue;
      }
      body(u);
    }
  }
  void body(uint32_t u) {  // of a unit
    const Plan::Unit& unit = k.plan.units[u];
    if (unit.proc) {
      code(d.codeOf(unit.id));
      for (const EventItem& i : d.itemsOf(unit.id))
        if (d.listed(u)) expr(i.expr);
      return;
    }
    const ContAssign& a = k.assigns[unit.id];
    u32(k.lvals[a.lval].width);
    for (uint32_t x : a.drivers)
      ref(k.rep(k.drivers[x].obj), k.drivers[x].elem), u32(static_cast<uint32_t>(k.drivers[x].lo)),
          u32(k.drivers[x].width);
    expr(a.expr, true);
  }
  // The groups that write a memory which others of them write too.
  uint32_t ordered() const {
    std::map<uint32_t, uint32_t> by;
    uint32_t all = 0;
    if (std::popcount(groups) > 1)
      for (auto& [pi, g] : procs)
        for (const Instr& in : d.codeOf(pi).ins)
          if (in.op == SOp::AssignNB)
            d.leaves(in.a, [&](const LVal& l) {
              if (d.memory[k.rep(l.obj)]) by[k.rep(l.obj)] |= 1u << k.plan.bitOf(g);
            });
    for (auto& [o, mask] : by)
      if (std::popcount(mask) > 1) all |= mask;
    return all;
  }
  bool drives(uint32_t u, uint32_t o, uint32_t elem, int64_t lo, uint32_t w) const {
    const Plan::Unit& unit = k.plan.units[u];
    if (unit.proc) return k.objects[o].count == 1 || d.writtenBy(unit.id).contains(Ref{o, elem});
    for (uint32_t x : k.assigns[unit.id].drivers) {
      const Driver& r = k.drivers[x];
      if (k.rep(r.obj) == o && r.elem == elem && r.lo < lo + int64_t(w) && lo < int64_t(r.lo) + int64_t(r.width))
        return true;
    }
    return false;
  }
  void read(uint32_t o, uint32_t elem, int64_t lo, uint32_t w) {
    if (d.cls[o] == Class::Net)
      net(o, elem, lo, w);
    else
      ref(o, elem);
  }
  void list(uint32_t at, bool value = false) {
    u32(k.extra[at]);
    for (uint32_t i = 0; i < k.extra[at]; ++i) expr(k.extra[at + 1 + i], value);
  }
  void dim(uint32_t at) {
    for (uint32_t i = 0; i < 4; ++i) u32(k.extra[at + i]);
  }
  // A whole variable or a constant element: what a select picks bits from.
  bool direct(uint32_t id, uint32_t& o, uint32_t& elem) const {
    const Expr& e = k.exprs[id];
    if (e.op == EOp::Read) return o = k.rep(e.a), elem = 0, true;
    if (e.op != EOp::ReadElem || d.memory[k.rep(e.a)]) return false;
    o = k.rep(e.a);
    return d.element(o, e.b, elem) && elem < k.objects[o].count;
  }
  void expr(uint32_t id, bool value = false) {  // value: a constant here is nothing but that (`plain`)
    auto [it, isNew] = exprN.try_emplace(id, static_cast<uint32_t>(exprN.size()));
    if (!isNew) {
      if (auto was = constN.find(id); was != constN.end() && !value) plain[was->second] = 0;
      return u32(it->second);
    }
    const Expr& e = k.exprs[id];
    u32(0xFFFF0002u);
    u32(e.width);
    uint64_t known;
    if (d.value(id, known)) {  // a constant expression: its value may differ
      u32(0xFFFF0012u);
      constN[id] = static_cast<uint32_t>(consts.size());
      consts.push_back(known), plain.push_back(value);
      return;
    }
    u32(static_cast<uint32_t>(e.op) | uint32_t(e.flags) << 8);
    uint32_t o, elem;
    switch (e.op) {
      case EOp::Const: {
        const LogicVec& c = k.consts[e.a];
        for (uint32_t i = 0; i < c.words(); ++i) u64(c.a()[i]), u64(c.b()[i]);
        return;
      }
      case EOp::Read: return read(k.rep(e.a), 0, 0, e.width);
      case EOp::ReadElem: {
        o = k.rep(e.a);
        if (d.memory[o]) return ref(o, kNone32), list(e.b);
        if (d.varies(o, e.b)) {
          u32(0xFFFF0013u), u32(k.objects[o].count);
          for (const Dim& m : k.objects[o].dims)
            u64(static_cast<uint64_t>(m.left)), u64(static_cast<uint64_t>(m.right));
          for (uint32_t i = 0; i < k.objects[o].count; ++i) read(o, i, 0, e.width);
          return list(e.b);
        }
        d.element(o, e.b, elem);
        if (elem >= k.objects[o].count) return u32(0xFFFF0011u);
        return read(o, elem, 0, e.width);
      }
      case EOp::PartSel:
        u32(e.b);
        if (direct(e.a, o, elem)) return read(o, elem, static_cast<int32_t>(e.b), e.width);
        return expr(e.a);
      case EOp::BitSel: {
        dim(e.c);
        int64_t at;
        if (direct(e.a, o, elem) && d.cls[o] == Class::Net && d.constant(e.b, at)) {
          int64_t lo = at == INT64_MIN ? -1 : elab::dimAt(k.extra, e.c).offset(at);
          return read(o, elem, lo, 1);
        }
        return expr(e.a), expr(e.b);
      }
      case EOp::IdxPartSel: return dim(e.c), u32(k.extra[e.c + 4]), expr(e.a), expr(e.b);
      case EOp::Resolve: return u32(e.c), list(e.a);
      case EOp::Concat: return list(e.a, true);
      case EOp::SysCall: return u32(e.a), list(e.b);
      case EOp::Repl: return u32(e.a), expr(e.b);
      case EOp::Neg:
      case EOp::BitNot:
      case EOp::LogNot:
      case EOp::RedAnd:
      case EOp::RedNand:
      case EOp::RedOr:
      case EOp::RedNor:
      case EOp::RedXor:
      case EOp::RedXnor:
      case EOp::Resize: return expr(e.a);
      case EOp::Cond: return expr(e.a), expr(e.b, true), expr(e.c, true);
      case EOp::Mul:
      case EOp::Div:
      case EOp::Mod:
      case EOp::Pow: return u32(e.c), expr(e.a), expr(e.b);
      case EOp::Shl:
      case EOp::Shr:
      case EOp::AShl:
      case EOp::AShr: return u32(e.c), expr(e.a, true), expr(e.b);
      default: return u32(e.c), expr(e.a, true), expr(e.b, true);
    }
  }
  void lval(uint32_t id) {
    const LVal& l = k.lvals[id];
    u32(static_cast<uint32_t>(l.op));
    u32(l.width);
    if (l.op == LOp::Concat) {
      u32(k.extra[l.a]);
      for (uint32_t i = 0; i < k.extra[l.a]; ++i) lval(k.extra[l.a + 1 + i]);
      return;
    }
    uint32_t o = k.rep(l.obj), elem = 0;
    if (d.memory[o]) {
      ref(o, kNone32), list(l.index);
    } else if (l.index != kNone32 && d.varies(o, l.index)) {
      u32(0xFFFF0014u), u32(k.objects[o].count);
      for (const Dim& m : k.objects[o].dims) u64(static_cast<uint64_t>(m.left)), u64(static_cast<uint64_t>(m.right));
      for (uint32_t i = 0; i < k.objects[o].count; ++i) ref(o, i);
      list(l.index);
    } else {
      if (l.index != kNone32) d.element(o, l.index, elem);
      ref(o, elem);
    }
    switch (l.op) {
      case LOp::Bit: expr(l.a); break;
      case LOp::Part: u32(l.a); break;
      case LOp::IdxPart: expr(l.a), u32(l.b); break;
      default: break;
    }
    if (l.op == LOp::Bit || l.op == LOp::IdxPart)  // where its bits are counted from
      u64(static_cast<uint64_t>(k.objects[o].range.left)), u64(static_cast<uint64_t>(k.objects[o].range.right));
  }
  void code(const Code& c) {
    u32(0xFFFF0006u), u32(static_cast<uint32_t>(c.ins.size()));
    for (size_t pc = 1; pc + 1 < c.ins.size(); ++pc) {
      const Instr& in = c.ins[pc];
      u32(static_cast<uint32_t>(in.op) | uint32_t(in.flags) << 8);
      switch (in.op) {
        case SOp::Assign:
        case SOp::AssignNB: lval(in.a), expr(in.b, true); break;
        case SOp::Jump: u32(in.a); break;
        case SOp::JumpIfNot: u32(in.a), expr(in.b); break;
        case SOp::Case: {
          expr(in.a);
          const std::vector<uint32_t>& t = c.caseTables[in.b];
          u32(t[0]);
          for (uint32_t i = 0; i < t[0]; i += 2) expr(t[1 + i]), u32(t[2 + i]);
          u32(in.c);
          break;
        }
        default: break;  // (of a system task it matters that it is one)
      }
    }
  }
  bool says() const {  // it has system tasks
    for (auto& [pi, g] : procs)
      for (const Instr& in : d.codeOf(pi).ins)
        if (in.op == SOp::SysTask) return true;
    return false;
  }
};

// The components as the emitters take them (digital_verify.cpp; --verify-each): what each reads is
// its own, settled or outside; the lanes of a kind differ in ids and constants only. Empty: all well.
std::string verifyComponents(const Design& d, const std::vector<const std::vector<Shape*>*>& kinds);

struct Uniforms {                                                       // of all components
  std::vector<std::array<uint32_t, 5>> list;                            // slot, object, width, net, word
  uint32_t of(uint32_t slot, uint32_t obj, uint32_t width, bool net) {  // the first of its words
    std::array<uint32_t, 5> u{slot, obj, width, net, 0};
    auto [it, isNew] = index.try_emplace(u, static_cast<uint32_t>(list.size()));
    for (; isNew && u[4] < (width + 63) / 64; ++u[4]) list.push_back(u);
    return it->second;
  }
  std::map<std::array<uint32_t, 5>, uint32_t> index;
  std::set<uint32_t> hard;  // the cycles read them, not views alone (vd_uniform::net 2)
};

struct Field {  // a vd_field, by what the first lane's Shape calls it
  uint32_t kind, offset, bytes, width, depth;
  uint32_t ref = kNone32, row = 0;
  std::array<uint32_t, 3> constant{};
  bool ofViews = false;  // a constant only the views use
};

// ---- one component as a program of its own (digital_flow.cpp) ----
struct FlowKernel {
  std::vector<Field> fields;
  std::set<uint32_t> reads;  // the uniforms it uses
  std::set<uint32_t> kept;   // the units that may keep their value (Plan::Keep) and that it evaluates
  uint32_t bytes = 0;        // of its state
  LLVMValueRef run = nullptr, single = nullptr;  // never stop early; single: without what the design's own clocks wake
  LLVMValueRef window = nullptr, edges = nullptr;  // vd_component's
  LLVMValueRef check = nullptr;                    // vd_component's; null: no system tasks
  struct Say {                                     // a system task of a process (vd_say)
    uint32_t process, on, pc;                      // pc: in its code; kNone32: any of them, the interpreter finds out
    uint64_t given = 0;                            // which of its arguments the state has ...
    std::vector<std::array<uint32_t, 2>> args;     // ... (expression, place of its two planes)
  };
  std::vector<Say> says;
  LLVMValueRef wake = nullptr, step = nullptr, tick = nullptr;  // for a loop that has it inlined (CycleComponent)
  bool clockNets = false;                                       // some of its own clocks are nets
  std::set<uint32_t> clockInputs;                               // the inputs that such nets hang on
  uint32_t wokenAt = 0;                                         // vd_component's
  bool asksLate = false;  // its own clocks wake a process that has a system task: nobody asks before that runs
  uint32_t parts = 0, logic = 0;
  std::vector<LLVMValueRef> views;  // a function per part of Shape::outs
  std::vector<std::set<uint32_t>> needs;  // ... and the views that have to be run before it
  std::vector<LLVMValueRef> made;   // every function, in the order to delete them backwards
};
// What a cycle of a component with one clock costs after a trial run (Kernel::seen), in instructions, roughly: as such
// a program, as one lane.
std::pair<double, double> flowCosts(Unit& x, Design& d, const Shape& c, Uniforms& uniforms);
// Of both generators, which have values V{.w, ...} and the operations part, concat, unknown and zed of their own.
template <class G, class V>
V bitsWithin(G& g, V v, int64_t lo, uint32_t w) {  // bits outside v are x
  if (lo >= 0 && lo + int64_t(w) <= int64_t(v.w)) return g.part(v, static_cast<uint32_t>(lo), w);
  if (lo >= int64_t(v.w) || lo + int64_t(w) <= 0) return g.unknown(w);
  V r;
  bool have = false;
  auto push = [&](V piece) {
    r = have ? g.concat(piece, r) : piece, have = true;
  };
  if (lo < 0) push(g.unknown(static_cast<uint32_t>(-lo)));
  const int64_t from = std::max<int64_t>(lo, 0), to = std::min<int64_t>(lo + w, v.w);
  push(g.part(v, static_cast<uint32_t>(from), static_cast<uint32_t>(to - from)));
  if (lo + int64_t(w) > int64_t(v.w)) push(g.unknown(static_cast<uint32_t>(lo + w - v.w)));
  return r;
}
template <class Seg>
std::vector<Seg> piecesWithin(const std::vector<Seg>& all, int64_t lo, uint32_t w) {  // of a net, in their order
  std::vector<Seg> some;
  for (const Seg& s : all)
    if (s.lo < lo + w && lo < int64_t(s.lo) + s.v.w) some.push_back(s);
  std::sort(some.begin(), some.end(), [](const Seg& p, const Seg& q) { return p.lo < q.lo; });
  return some;
}
template <class G, class Seg>
auto joined(G& g, const std::vector<Seg>& pieces, int64_t lo, uint32_t w) {  // what nobody drives is z
  decltype(Seg::v) r;
  bool have = false;
  uint32_t at = static_cast<uint32_t>(lo);
  const uint32_t end = at + w;
  auto push = [&](decltype(Seg::v) piece) {
    r = have ? g.concat(piece, r) : piece, have = true, at += piece.w;
  };
  for (const Seg& s : pieces) {
    if (s.lo > at) push(g.zed(s.lo - at));
    const uint32_t to = std::min(end, s.lo + s.v.w);
    if (to > at) push(g.part(s.v, at - s.lo, to - at));
  }
  if (at < end) push(g.zed(end - at));
  return r;
}
FlowKernel emitFlow(Unit& x, Design& d, const Shape& c, Uniforms& uniforms, const std::string& name);  // throws Refuse
void deleteFunction(LLVMValueRef f);  // one that is not to be used after all

}  // namespace vams::be::cyc
