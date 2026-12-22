// Kernels for the clocked logic of a compiled program (vd_component, src/dig/cycle.cpp runs them).
//
// A *component* is a set of clocked processes that share variables, with the combinational
// logic (units of the plan's sweep, dig/plan.h) that computes what they read. Components of one
// shape, whatever constants they contain, are the *lanes* of one kernel:
//
//   for each tile of W lanes: load its state; for each cycle: compute; store its state
//
// so a variable is a vector of W elements of the narrowest type that holds the component's
// data (one bit: a bit of a word), values live in registers from one cycle to the next, and
// `if` and `case` become selects. What the logic computes for others only (an output nobody in
// the component reads) is not computed here: the kernel (src/dig) evaluates it when somebody looks.
//
// Exact two-state: a value here is a plane `a` and a plane `b` of unknown bits (base/logic.h)
// that is null while no bit can be unknown. No variable of a component holds an x or z when a
// cycle starts; the operations that can make one (division by zero, a select out of range, an
// x literal, a memory word never written) carry their plane `b` like the four-state code
// does, and a cycle that would write an unknown bit stops before it writes anything.
#include <algorithm>
#include <bit>
#include <cstring>
#include <map>
#include <memory>
#include <set>

#include "digital_gen.h"
#include "llvm_unit.h"
#include "vams/dig/canon.h"

namespace vams::be {
namespace {

using namespace dig;

uint64_t ones(uint32_t w) { return w >= 64 ? ~uint64_t(0) : (uint64_t(1) << w) - 1; }

struct Refuse {   // thrown: the design keeps running event by event
  std::string why;
};

struct Ref {
  uint32_t obj, elem;   // elem kNone32: a memory, all of it
  auto operator<=>(const Ref&) const = default;
};
enum class Class : uint8_t { State, Net, Ext, Local };

// What the analysis knows of the whole design.
struct Design {
  const Kernel& k;
  const Plan& p;
  std::vector<Class> cls;                        // per object
  std::vector<uint8_t> memory;                   // per object: an array some statement indexes with a variable
  std::vector<uint8_t> rom;                      // ... that no component writes
  std::vector<std::vector<uint32_t>> drivers;    // per object: the units that drive it
  std::map<uint32_t, Code> flat;                 // per code: its loops written out
  std::vector<std::pair<uint32_t, uint32_t>> procs;   // (process, group)
  std::vector<uint32_t> place;                   // per process: its index in Plan::members
  std::vector<uint8_t> leads;                    // per object: a unit evaluated by events reads it
  std::vector<uint8_t> noisy;                    // per object: an `always` the components do not run writes it
  const std::map<uint32_t, std::string>& out;    // the processes that are not to be in a component, and why

  Design(const Kernel& kernel, const std::map<uint32_t, std::string>& refused) : k(kernel), p(kernel.plan), out(refused) {}

  const Code& codeOf(uint32_t proc) {
    const uint32_t c = k.processes[proc].first;
    auto it = flat.find(c);
    if (it == flat.end()) {
      it = flat.emplace(c, Code()).first;
      if (!unrollLoops(k, k.codes[c], it->second)) throw Refuse{"a loop"};
    }
    return it->second;
  }
  static bool constant(const Kernel& k, uint32_t e, int64_t& v) {
    std::vector<uint32_t> objs;
    k.collectReads(e, objs);
    if (!objs.empty()) return false;
    elab::I128 i = 0;
    if (!const_cast<Kernel&>(k).evalIndex(e, i) || i > INT32_MAX || i < INT32_MIN) {
      v = INT64_MIN;   // no such element
      return true;
    }
    v = static_cast<int64_t>(i);
    return true;
  }
  // The value of an expression that reads nothing and has no x or z bit.
  static bool value(const Kernel& k, uint32_t e, uint64_t& v) {
    const Expr& x = k.exprs[e];
    if (x.isReal() || x.width > 64) return false;
    if (x.op != EOp::Const) {
      std::vector<uint32_t> objs;
      k.collectReads(e, objs);
      if (!objs.empty()) return false;
    }
    LogicVec r = x.op == EOp::Const ? k.consts[x.a] : const_cast<Kernel&>(k).evalVec(e);
    if (r.hasUnknown()) return false;
    v = r.a()[0];
    return true;
  }
  // The element a list of constant indices selects. false: some index varies.
  bool element(uint32_t o, uint32_t list, uint32_t& elem) const {
    std::vector<uint32_t> objs;
    for (uint32_t i = 0; i < k.extra[list]; ++i) k.collectReads(k.extra[list + 1 + i], objs);
    if (!objs.empty()) return false;
    if (!const_cast<Kernel&>(k).elemIndex(k.objects[o], list, elem)) elem = kNone32 - 1;   // none
    return true;
  }
  void scanExpr(uint32_t id) {   // which arrays are indexed by a variable
    const Expr& e = k.exprs[id];
    auto list = [&](uint32_t at) {
      for (uint32_t i = 0; i < k.extra[at]; ++i) scanExpr(k.extra[at + 1 + i]);
    };
    switch (e.op) {
      case EOp::Const: case EOp::Read: case EOp::Scope: case EOp::Empty: return;
      case EOp::ReadElem: {
        uint32_t elem;
        if (!element(k.rep(e.a), e.b, elem)) memory[k.rep(e.a)] = 1;
        list(e.b);
        return;
      }
      case EOp::Concat: return list(e.a);
      case EOp::SysCall: return list(e.b);
      case EOp::Repl: return scanExpr(e.b);
      case EOp::PartSel: case EOp::Neg: case EOp::BitNot: case EOp::LogNot: case EOp::RedAnd: case EOp::RedNand: case EOp::RedOr: case EOp::RedNor:
      case EOp::RedXor: case EOp::RedXnor: case EOp::Resize: return scanExpr(e.a);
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
    auto refs = [&](const Instr& in, auto&& fn) {
      if (in.op != SOp::AssignNB && in.op != SOp::Assign) return;
      std::vector<LVal> ls;
      leaves(in.a, [&](const LVal& l) { ls.push_back(l); });
      for (size_t i = ls.size(); i-- > 0;) {   // the rightmost first (Kernel::scheduleNba)
        const uint32_t o = k.rep(ls[i].obj);
        if (!leads[o]) continue;
        uint32_t elem = 0;
        if (ls[i].index != kNone32 && (memory[o] || !element(o, ls[i].index, elem))) throw Refuse{"a memory that leads to a watched variable"};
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
        if (n <= done[pc]) throw Refuse{"several assignments a cycle to what leads to a watched variable"};
        done[pc] = n;
      });
      auto to = [&](uint32_t t) { done[t] = std::max(done[t], done[pc]); };
      if (in.op == SOp::Jump) to(in.a);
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
    for (uint32_t o = 0; o < n; ++o) {
      for (const Plan::Fan* f = p.objFan.begin(o); f != p.objFan.end(o); ++f) leads[o] = leads[o] || f->unit < p.queuedUnits;
      if (o < p.cellBase.size() && p.cellBase[o] != kNone32)
        for (uint32_t e = 0; e < k.objects[o].count; ++e)
          for (const Plan::Fan* f = p.cellFan.begin(p.cellBase[o] + e); f != p.cellFan.end(p.cellBase[o] + e); ++f) leads[o] = leads[o] || f->unit < p.queuedUnits;
    }
    if (p.groups.size() > 32) throw Refuse{"more than 32 edge lists"};
    for (const Code& c : k.codes)
      for (const Instr& in : c.ins)
        if (in.op == SOp::SysTask && !(in.a & kUserSys) && in.a >= static_cast<uint32_t>(Sys::Dumpfile) && in.a <= static_cast<uint32_t>(Sys::Dumpportslimit))
          throw Refuse{"a value change dump"};
    place.assign(k.processes.size(), kNone32);
    cls.assign(n, Class::Ext), memory.assign(n, 0), rom.assign(n, 0), drivers.resize(n);
    for (uint32_t u = 0; u < p.units.size(); ++u) {
      const Plan::Unit& unit = p.units[u];
      if (unit.id == kNone32) continue;
      bool constantUnit = false;
      if (u < p.queuedUnits)
        for (const Plan::Batch& b : p.batches) constantUnit = constantUnit || (b.constant && u >= b.first && u < b.first + b.count);
      std::set<uint32_t> outs;
      if (unit.proc) {
        const Code& c = codeOf(unit.id);
        for (const Instr& in : c.ins)
          if (in.op == SOp::Assign) leaves(in.a, [&](const LVal& l) { outs.insert(k.rep(l.obj)); });
      } else {
        for (uint32_t d : k.assigns[unit.id].drivers) outs.insert(k.rep(k.drivers[d].obj));
      }
      for (uint32_t o : outs) {
        if (u >= p.queuedUnits || constantUnit) cls[o] = Class::Net;
        drivers[o].push_back(u >= p.queuedUnits || constantUnit ? u : kNone32);
      }
    }
    for (uint32_t o = 0; o < n; ++o)
      if (std::find(drivers[o].begin(), drivers[o].end(), kNone32) != drivers[o].end()) cls[o] = Class::Ext, drivers[o].clear();   // its value is evaluated by events
    for (uint32_t g = 0; g < p.groups.size(); ++g)
      for (const Plan::Batch& b : p.groups[g].batches)
        for (uint32_t m = b.first; m < b.first + b.count && !b.alone; ++m)
          if (!out.count(p.members[m])) procs.emplace_back(p.members[m], g), place[p.members[m]] = m;
    if (procs.empty()) throw Refuse{out.empty() ? "no clocked process the plan can run" : ""};
    std::sort(procs.begin(), procs.end());
    noisy.assign(n, 0);
    for (uint32_t i = 0; i < k.processes.size(); ++i) {
      if (p.mode[i] == Plan::Mode::Thread || p.mode[i] == Plan::Mode::Sweep || place[i] != kNone32) continue;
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
    // A blocking-assigned variable: a local one when several blocks use it (each writes it first) or nobody reads it later.
    for (uint32_t o = 0; o < n; ++o)
      if (writers[o]) cls[o] = writers[o] > 1 || noisy[o] ? Class::Local : Class::State;
    for (uint32_t u = p.queuedUnits; u < p.units.size(); ++u) {
      if (p.units[u].id == kNone32) continue;
      if (p.units[u].proc) scanCode(codeOf(p.units[u].id));
      else scanExpr(k.assigns[p.units[u].id].expr);
    }
    for (uint32_t o = 0; o < n; ++o) {
      if (!memory[o]) continue;
      if (cls[o] == Class::Ext) rom[o] = 1, cls[o] = Class::State;
    }
  }
};

// One component, walked in the order the code generator walks it: `key` is its shape, the lists
// hold what may differ between components of that shape.
struct Shape {
  Design& d;
  const Kernel& k;
  std::vector<std::pair<uint32_t, uint32_t>> procs;   // (process, group)
  std::string key;
  std::vector<Ref> refs;
  std::map<Ref, uint32_t> refN;
  std::vector<uint64_t> consts;
  std::map<uint32_t, uint32_t> constN, exprN, unitN;
  uint32_t groups = 0;
  std::vector<uint32_t> outs;   // refs: nets that somebody outside reads, computed on demand (Emitter::view)

  Shape(Design& design, std::vector<std::pair<uint32_t, uint32_t>> ps) : d(design), k(design.k), procs(std::move(ps)) {
    for (auto& [pi, g] : procs) {
      u32(g);
      groups |= 1u << g;
      code(d.codeOf(pi));
    }
  }
  void u32(uint32_t v) { key.append(reinterpret_cast<const char*>(&v), 4); }
  void u64(uint64_t v) { key.append(reinterpret_cast<const char*>(&v), 8); }

  void ref(uint32_t o, uint32_t elem) {
    auto [it, isNew] = refN.try_emplace(Ref{o, elem}, static_cast<uint32_t>(refs.size()));
    if (isNew) refs.push_back(Ref{o, elem});
    u32(it->second);
    if (!isNew) return;
    if (d.rom[o] && d.noisy[o]) throw Refuse{"a memory another kind of process writes"};
    const Object& x = k.objects[o];
    u32(static_cast<uint32_t>(d.cls[o]) | uint32_t(d.memory[o]) << 8 | uint32_t(d.rom[o]) << 9);
    u32(x.width);
    if (d.memory[o]) {
      u32(x.count);
      for (const Dim& m : x.dims) u64(static_cast<uint64_t>(m.left)), u64(static_cast<uint64_t>(m.right));
    }
  }
  // Bits [lo, lo + w) of a net: the units that drive them.
  void net(uint32_t o, uint32_t elem, int64_t lo, uint32_t w) {
    if (d.memory[o]) throw Refuse{"a net array read with a variable index"};
    netOf(o, elem, lo, w);
  }
  void netOf(uint32_t o, uint32_t elem, int64_t lo, uint32_t w) {
    ref(o, elem);
    u64(static_cast<uint64_t>(lo)), u32(w);
    for (uint32_t u : d.drivers[o]) {
      if (!drives(u, o, elem, lo, w)) continue;
      auto [it, isNew] = unitN.try_emplace(u, static_cast<uint32_t>(unitN.size()));
      u32(0xFFFF0010u), u32(it->second);
      if (!isNew) continue;
      const Plan::Unit& unit = k.plan.units[u];
      if (unit.proc) {
        code(d.codeOf(unit.id));
        continue;
      }
      const ContAssign& a = k.assigns[unit.id];
      u32(k.lvals[a.lval].width);
      for (uint32_t x : a.drivers) ref(k.rep(k.drivers[x].obj), k.drivers[x].elem), u32(static_cast<uint32_t>(k.drivers[x].lo)), u32(k.drivers[x].width);
      expr(a.expr);
    }
  }
  bool drives(uint32_t u, uint32_t o, uint32_t elem, int64_t lo, uint32_t w) const {
    const Plan::Unit& unit = k.plan.units[u];
    if (unit.proc) return true;
    for (uint32_t x : k.assigns[unit.id].drivers) {
      const Driver& r = k.drivers[x];
      if (k.rep(r.obj) == o && r.elem == elem && r.lo < lo + int64_t(w) && lo < int64_t(r.lo) + int64_t(r.width)) return true;
    }
    return false;
  }
  void read(uint32_t o, uint32_t elem, int64_t lo, uint32_t w) {
    if (d.cls[o] == Class::Net) net(o, elem, lo, w);
    else ref(o, elem);
  }
  void list(uint32_t at) {
    u32(k.extra[at]);
    for (uint32_t i = 0; i < k.extra[at]; ++i) expr(k.extra[at + 1 + i]);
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
  void expr(uint32_t id) {
    auto [it, isNew] = exprN.try_emplace(id, static_cast<uint32_t>(exprN.size()));
    if (!isNew) return u32(it->second);
    const Expr& e = k.exprs[id];
    u32(0xFFFF0002u);
    u32(e.width);
    uint64_t known;
    if (Design::value(k, id, known)) {   // a constant expression: its value may differ
      u32(0xFFFF0012u);
      constN[id] = static_cast<uint32_t>(consts.size());
      consts.push_back(known);
      return;
    }
    u32(static_cast<uint32_t>(e.op) | uint32_t(e.flags) << 8);
    uint32_t o, elem;
    switch (e.op) {
      case EOp::Const: {
        const LogicVec& c = k.consts[e.a];
        u64(c.a()[0]), u64(c.b()[0]);
        return;
      }
      case EOp::Read: return read(k.rep(e.a), 0, 0, e.width);
      case EOp::ReadElem: {
        o = k.rep(e.a);
        if (d.memory[o]) {
          if (d.cls[o] == Class::Net) throw Refuse{"a net array read with a variable index"};
          return ref(o, kNone32), list(e.b);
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
        if (direct(e.a, o, elem) && d.cls[o] == Class::Net && Design::constant(k, e.b, at)) {
          int64_t lo = at == INT64_MIN ? -1 : elab::dimAt(k.extra, e.c).offset(at);
          return read(o, elem, lo, 1);
        }
        return expr(e.a), expr(e.b);
      }
      case EOp::IdxPartSel: return dim(e.c), u32(k.extra[e.c + 4]), expr(e.a), expr(e.b);
      case EOp::Concat: return list(e.a);
      case EOp::SysCall: return u32(e.a), list(e.b);
      case EOp::Repl: return u32(e.a), expr(e.b);
      case EOp::Neg: case EOp::BitNot: case EOp::LogNot: case EOp::RedAnd: case EOp::RedNand: case EOp::RedOr: case EOp::RedNor:
      case EOp::RedXor: case EOp::RedXnor: case EOp::Resize: return expr(e.a);
      case EOp::Cond: return expr(e.a), expr(e.b), expr(e.c);
      default: return u32(e.c), expr(e.a), expr(e.b);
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
    if (d.memory[o]) ref(o, kNone32), list(l.index);
    else {
      if (l.index != kNone32) d.element(o, l.index, elem);
      ref(o, elem);
    }
    switch (l.op) {
      case LOp::Bit: expr(l.a); break;
      case LOp::Part: u32(l.a); break;
      case LOp::IdxPart: expr(l.a), u32(l.b); break;
      default: break;
    }
  }
  void code(const Code& c) {
    u32(0xFFFF0006u), u32(static_cast<uint32_t>(c.ins.size()));
    for (size_t pc = 1; pc + 1 < c.ins.size(); ++pc) {
      const Instr& in = c.ins[pc];
      u32(static_cast<uint32_t>(in.op) | uint32_t(in.flags) << 8);
      switch (in.op) {
        case SOp::Assign:
        case SOp::AssignNB: lval(in.a), expr(in.b); break;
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
        default: break;
      }
    }
  }
};

struct V {   // a value: one bit (a word with a bit per lane) or `w` bits in a lane element
  LLVMValueRef a = nullptr, b = nullptr;   // b null: every bit known
  uint32_t w = 1;
};

struct Uniforms {   // of all components
  std::vector<std::array<uint32_t, 4>> list;   // slot, object, width, net
  uint32_t of(uint32_t slot, uint32_t obj, uint32_t width, bool net) {
    std::array<uint32_t, 4> u{slot, obj, width, net};
    for (uint32_t i = 0; i < list.size(); ++i)
      if (list[i] == u) return i;
    list.push_back(u);
    return static_cast<uint32_t>(list.size() - 1);
  }
};

// The kernel of the components `lanes` (one shape; the first one is the text the code is made from).
struct Emitter {
  Unit& x;
  const Kernel& k;
  Design& d;
  const std::vector<Shape*>& lanes;
  const Shape& c;
  Uniforms& uniforms;
  std::set<uint32_t> reads;       // the uniforms it uses
  const uint32_t n;
  unsigned W = 1, T = 64;
  LLVMTypeRef elemTy = nullptr, laneTy = nullptr, bitTy = nullptr, boolTy = nullptr;
  uint32_t widest = 1;            // the widest value made so far: what a lane element must hold
  uint32_t laneRegs = 0;
  static constexpr uint32_t kRows = 16;   // a memory of at most this many words is as many registers

  struct Field {
    uint32_t kind, offset, bytes, width, depth;
    uint32_t ref = kNone32, row = 0;
    std::array<uint32_t, 3> constant{};
    bool ofViews = false;   // a constant only the views use
  };
  std::vector<Field> fields;
  std::vector<uint32_t> regField, memField, extField[2];   // per ref: its field, or kNone32
  std::map<std::array<uint32_t, 3>, V> constants;          // (constant, low bit, width) that differ between the lanes: found by the trial run, loaded per tile
  // The nets others read (Shape::outs), computed when somebody looks: a function per `part` of
  // them, from the state as it is. Their values may be wider than the cycle's: `wide` bits.
  struct Out {
    uint32_t ref, part;
    bool mayX = false;
    bool partly = false;    // some of its bits can be unknown in a way only the four-state code gives
    uint32_t field = kNone32, plane = kNone32;
  };
  std::vector<Out> outs;
  uint32_t parts = 0;
  unsigned narrow = 64, wide = 64;
  std::map<std::array<uint32_t, 3>, V> viewConstants;
  bool measuring = false;
  uint32_t tileBytes = 0;

  Emitter(Unit& unit, Design& design, const std::vector<Shape*>& ls, Uniforms& u) : x(unit), k(design.k), d(design), lanes(ls), c(*ls[0]), uniforms(u), n(static_cast<uint32_t>(ls.size())) {}

  LLVMBuilderRef B() const { return x.b; }
  void setLanes(unsigned w, unsigned t) {
    W = w, T = t;
    elemTy = LLVMIntTypeInContext(x.c, t);
    laneTy = w > 1 ? LLVMVectorType(elemTy, w) : elemTy;
    boolTy = w > 1 ? LLVMVectorType(x.i1, w) : x.i1;
    bitTy = w > 64 ? LLVMVectorType(x.i64, w / 64) : LLVMIntTypeInContext(x.c, w);
  }

  // ---- words of one bit per lane, folded where a side is known ----
  LLVMValueRef none() const { return LLVMConstNull(bitTy); }
  LLVMValueRef all() const { return LLVMConstAllOnes(bitTy); }
  static bool zero(LLVMValueRef v) { return LLVMIsConstant(v) && LLVMIsNull(v); }
  static bool full(LLVMValueRef v) { return LLVMIsConstant(v) && v == LLVMConstAllOnes(LLVMTypeOf(v)); }
  std::map<LLVMValueRef, LLVMValueRef> inverse;
  std::map<LLVMValueRef, std::pair<LLVMValueRef, LLVMValueRef>> factors;   // of a conjunction
  LLVMValueRef And(LLVMValueRef p, LLVMValueRef q) {
    if (p == q || full(q) || zero(p)) return p;
    if (full(p) || zero(q)) return q;
    LLVMValueRef r = LLVMBuildAnd(B(), p, q, "");
    factors[r] = {p, q};
    return r;
  }
  bool opposite(LLVMValueRef p, LLVMValueRef q) const {
    auto it = inverse.find(p);
    return it != inverse.end() && it->second == q;
  }
  LLVMValueRef Or(LLVMValueRef p, LLVMValueRef q) {
    if (!p) return q;
    if (!q || p == q || zero(q) || full(p)) return p;
    if (zero(p) || full(q)) return q;
    if (opposite(p, q)) return LLVMConstAllOnes(LLVMTypeOf(p));
    // The two sides of a branch meet: m & c | m & ~c is m.
    if (auto f = factors.find(p), g = factors.find(q); f != factors.end() && g != factors.end() && f->second.first == g->second.first && opposite(f->second.second, g->second.second))
      return f->second.first;
    return LLVMBuildOr(B(), p, q, "");
  }
  LLVMValueRef Xor(LLVMValueRef p, LLVMValueRef q) {
    if (zero(q)) return p;
    if (zero(p)) return q;
    return LLVMBuildXor(B(), p, q, "");
  }
  LLVMValueRef Not(LLVMValueRef p) {
    if (auto it = inverse.find(p); it != inverse.end()) return it->second;
    LLVMValueRef r = LLVMBuildNot(B(), p, "");
    inverse[p] = r, inverse[r] = p;
    return r;
  }
  // (LLVM does not fold a bit cast of a constant vector here, and the trial run has none to fold.)
  LLVMValueRef toBool(LLVMValueRef bits) {
    if (W == 1) return bits;
    return zero(bits) ? LLVMConstNull(boolTy) : full(bits) ? LLVMConstAllOnes(boolTy) : LLVMBuildBitCast(B(), bits, boolTy, "");
  }
  LLVMValueRef fromBool(LLVMValueRef v) {
    if (W == 1) return v;
    return zero(v) ? none() : full(v) ? all() : LLVMBuildBitCast(B(), v, bitTy, "");
  }
  LLVMValueRef any(LLVMValueRef bits) {   // as an i1
    if (W == 1) return bits;
    if (W <= 64) return LLVMBuildICmp(B(), LLVMIntNE, bits, none(), "");
    const char* name = "llvm.vector.reduce.or";
    LLVMTypeRef ty = bitTy;
    LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(name, std::strlen(name)), &ty, 1), args[] = {bits};
    return LLVMBuildICmp(B(), LLVMIntNE, LLVMBuildCall2(B(), LLVMFunctionType(x.i64, &ty, 1, 0), f, args, 1, ""), x.ci64(0), "");
  }
  // ---- lane elements ----
  LLVMValueRef lane(uint64_t v) const {
    LLVMValueRef e = LLVMConstInt(elemTy, v & ones(T), 0);
    if (W == 1) return e;
    std::vector<LLVMValueRef> es(W, e);
    return LLVMConstVector(es.data(), W);
  }
  void note(uint32_t w) {
    if (w > 1) widest = std::max(widest, w);
  }
  LLVMValueRef cmp(LLVMIntPredicate p, LLVMValueRef a, LLVMValueRef b) { return fromBool(LLVMBuildICmp(B(), p, a, b, "")); }
  LLVMValueRef splat(LLVMValueRef v, LLVMTypeRef vecTy, unsigned count) {
    LLVMValueRef u = LLVMGetPoison(vecTy);
    u = LLVMBuildInsertElement(B(), u, v, x.ci32(0), "");
    return LLVMBuildShuffleVector(B(), u, LLVMGetPoison(vecTy), LLVMConstNull(LLVMVectorType(x.i32, count)), "");
  }

  // ---- values ----
  LLVMValueRef plane(uint64_t v, uint32_t w) { return w == 1 ? (v & 1 ? all() : none()) : lane(v & ones(w)); }
  V lit(uint64_t a, uint64_t b, uint32_t w) {
    note(w);
    return V{plane(a, w), b & ones(w) ? plane(b, w) : nullptr, w};
  }
  V unknown(uint32_t w) { return lit(~uint64_t(0), ~uint64_t(0), w); }
  // A plane of width w as one of width to: zero-extended or cut.
  LLVMValueRef sized(LLVMValueRef p, uint32_t w, uint32_t to) {
    if (!p || w == to) return p;
    if (w == 1) return LLVMBuildZExt(B(), toBool(p), laneTy, "");
    if (to == 1) return fromBool(LLVMBuildTrunc(B(), p, boolTy, ""));
    return to > w ? p : LLVMBuildAnd(B(), p, lane(ones(to)), "");
  }
  V resized(V v, uint32_t to) {
    note(to);
    return V{sized(v.a, v.w, to), sized(v.b, v.w, to), to};
  }
  LLVMValueRef signedPlane(LLVMValueRef p, uint32_t w) {   // sign-extended to the whole element
    LLVMValueRef v = sized(p, w, std::max(w, 2u));
    if (w >= T) return v;
    LLVMValueRef s = lane(T - w);
    return LLVMBuildAShr(B(), LLVMBuildShl(B(), v, s, ""), s, "");
  }
  V extended(V v, uint32_t to, bool sgn) {
    if (!sgn || to <= v.w) return resized(v, to);
    note(to);
    auto ext = [&](LLVMValueRef p) -> LLVMValueRef { return p ? LLVMBuildAnd(B(), signedPlane(p, v.w), lane(ones(to)), "") : nullptr; };
    return V{ext(v.a), ext(v.b), to};
  }
  LLVMValueRef shifted(LLVMValueRef p, uint32_t left) { return left ? LLVMBuildShl(B(), p, lane(left), "") : p; }
  V concat(V hi, V lo) {
    const uint32_t w = hi.w + lo.w;
    note(w);
    auto join = [&](LLVMValueRef h, LLVMValueRef l) -> LLVMValueRef {
      if (!h && !l) return nullptr;
      LLVMValueRef r = l ? sized(l, lo.w, w) : lane(0);
      return h ? Or(shifted(sized(h, hi.w, w), lo.w), r) : r;
    };
    return V{join(hi.a, lo.a), join(hi.b, lo.b), w};
  }
  V part(V v, uint32_t lo, uint32_t w) {   // inside v
    if (lo == 0) return resized(v, w);
    auto cut = [&](LLVMValueRef p) -> LLVMValueRef { return p ? sized(LLVMBuildLShr(B(), p, lane(lo), ""), v.w - lo > 1 ? v.w - lo : 2, w) : nullptr; };
    note(w);
    return V{cut(v.a), cut(v.b), w};
  }
  LLVMValueRef nonzero(LLVMValueRef p, uint32_t w) { return !p ? none() : w == 1 ? p : cmp(LLVMIntNE, p, lane(0)); }
  LLVMValueRef selPlane(LLVMValueRef m, LLVMValueRef t, LLVMValueRef f, uint32_t w) {   // null: all 0
    if (!t && !f) return nullptr;
    if (t == f || full(m)) return t;
    if (zero(m)) return f;
    if (!t) t = plane(0, w);
    if (!f) f = plane(0, w);
    if (w == 1) {
      if (W == 1) return LLVMBuildSelect(B(), m, t, f, "");
      return Or(And(t, m), And(f, Not(m)));
    }
    return LLVMBuildSelect(B(), toBool(m), t, f, "");
  }
  V select(LLVMValueRef m, V t, V f) { return V{selPlane(m, t.a, f.a, t.w), selPlane(m, t.b, f.b, t.w), t.w}; }
  V bit3(LLVMValueRef one, LLVMValueRef zeroBit) {   // neither: x
    LLVMValueRef nz = Not(zeroBit), unk = And(nz, Not(one));
    return V{nz, zero(unk) ? nullptr : unk, 1};
  }
  void truth(V v, LLVMValueRef& one, LLVMValueRef& zeroBit) {
    if (!v.b) {
      one = nonzero(v.a, v.w), zeroBit = Not(one);
      return;
    }
    LLVMValueRef known = LLVMBuildAnd(B(), v.a, LLVMBuildNot(B(), v.b, ""), "");
    one = nonzero(known, v.w);
    zeroBit = Not(nonzero(LLVMBuildOr(B(), v.a, v.b, ""), v.w));
  }
  V boolean(LLVMValueRef one, LLVMValueRef unk) {   // a known truth value, x where `unk`
    if (!unk || zero(unk)) return V{one, nullptr, 1};
    return V{Or(one, unk), unk, 1};
  }
  V arith(LLVMValueRef r, LLVMValueRef unk, uint32_t w) {   // x where `unk`, else r cut to w bits (more than one)
    note(w);
    LLVMValueRef a = w < T ? LLVMBuildAnd(B(), r, lane(ones(w)), "") : r;
    if (!unk || zero(unk)) return V{a, nullptr, w};
    return V{selPlane(unk, lane(ones(w)), a, w), selPlane(unk, lane(ones(w)), lane(0), w), w};
  }
  LLVMValueRef unknownIn(V p, V q) {
    if (!p.b && !q.b) return nullptr;
    return Or(p.b ? nonzero(p.b, p.w) : nullptr, q.b ? nonzero(q.b, q.w) : nullptr);
  }

  // ---- reading ----
  enum Context { InProcess = 0, InNet = 1 };
  struct Def {
    V v;
    LLVMValueRef lanes;   // where it has been given a value
  };
  using Env = std::map<Ref, Def>;
  struct Scope {   // a body being generated
    Context where = InProcess;
    Env* env = nullptr;   // what it has assigned so far (blocking)
  };
  Scope scope;
  std::vector<V> cur;                       // per ref: a register's value at the start of the cycle
  std::map<std::pair<uint32_t, uint32_t>, V> rows;   // (ref, row): of a small memory
  std::vector<V> ext[2];                    // per ref
  struct Seg {
    uint32_t lo;
    V v;
  };
  std::map<Ref, std::vector<Seg>> nets;
  std::set<uint32_t> evaluated, evaluating;
  LLVMValueRef tile = nullptr;              // the current tile
  bool unknownWords = false;                // the memories' unknown planes are looked at
  LLVMValueRef forced = nullptr;            // lanes that must not do this cycle whatever it writes
  std::map<uint32_t, uint32_t> conditions;  // uniform one-bit inputs by how often a process tests one
  std::map<uint32_t, bool> assumed;         // ... their value in this version (by ref)

  uint32_t refOf(uint32_t o, uint32_t elem) const { return c.refN.at(Ref{o, elem}); }
  bool uniform(uint32_t ref) const {
    for (const Shape* s : lanes)
      if (s->refs[ref] != c.refs[ref]) return false;
    return true;
  }
  bool small(uint32_t o) const { return n > 1 && k.objects[o].count <= kRows; }

  V readRef(uint32_t o, uint32_t elem, int64_t lo, uint32_t w) {
    const Class cl = d.cls[o];
    if (scope.env)
      if (auto it = scope.env->find(Ref{o, elem}); it != scope.env->end()) return bitsOf(it->second.v, lo, w);
    if (cl == Class::Net) return netBits(o, elem, lo, w);
    if (cl == Class::Local) return unknown(w);
    const uint32_t r = refOf(o, elem);
    V v = cl == Class::State ? cur[r] : ext[scope.where][r];
    if (cl == Class::Ext && scope.where == InProcess)
      if (auto it = assumed.find(r); it != assumed.end()) v = lit(it->second, 0, 1);
    return bitsOf(v, lo, w);
  }
  V bitsOf(V v, int64_t lo, uint32_t w) {   // bits outside are x
    if (lo >= 0 && lo + int64_t(w) <= int64_t(v.w)) return part(v, static_cast<uint32_t>(lo), w);
    if (lo >= int64_t(v.w) || lo + int64_t(w) <= 0) return unknown(w);
    V r;
    bool have = false;
    auto push = [&](V piece) { r = have ? concat(piece, r) : piece, have = true; };
    if (lo < 0) push(unknown(static_cast<uint32_t>(-lo)));
    int64_t from = std::max<int64_t>(lo, 0), to = std::min<int64_t>(lo + w, v.w);
    push(part(v, static_cast<uint32_t>(from), static_cast<uint32_t>(to - from)));
    if (lo + int64_t(w) > int64_t(v.w)) push(unknown(static_cast<uint32_t>(lo + w - v.w)));
    return r;
  }
  V netBits(uint32_t o, uint32_t elem, int64_t lo, uint32_t w) {
    if (lo < 0 || lo + int64_t(w) > int64_t(k.objects[o].width)) return bitsOf(netBits(o, elem, 0, k.objects[o].width), lo, w);
    for (uint32_t u : d.drivers[o])
      if (c.drives(u, o, elem, lo, w)) unit(u);
    std::vector<Seg> parts;
    for (const Seg& s : nets[Ref{o, elem}])
      if (s.lo < lo + w && lo < int64_t(s.lo) + s.v.w) parts.push_back(s);
    std::sort(parts.begin(), parts.end(), [](const Seg& p, const Seg& q) { return p.lo < q.lo; });
    V r;
    bool have = false;
    uint32_t at = static_cast<uint32_t>(lo);
    const uint32_t end = at + w;
    auto push = [&](V piece) { r = have ? concat(piece, r) : piece, have = true, at += piece.w; };
    for (const Seg& s : parts) {
      if (s.lo > at) push(lit(0, ~uint64_t(0), s.lo - at));   // undriven: z
      const uint32_t to = std::min(end, s.lo + s.v.w);
      if (to > at) push(part(s.v, at - s.lo, to - at));
    }
    if (at < end) push(lit(0, ~uint64_t(0), end - at));
    return r;
  }
  void unit(uint32_t u) {
    if (evaluated.count(u)) return;
    if (!evaluating.insert(u).second) throw Refuse{"a loop of combinational logic"};
    Scope saved = scope;
    scope = Scope{InNet, nullptr};
    const Plan::Unit& un = k.plan.units[u];
    if (un.proc) {
      Env env;
      scope.env = &env;
      body(d.codeOf(un.id), all(), env, nullptr);
      for (auto& [r, def] : env) nets[r].push_back(Seg{0, def.v});
    } else {
      const ContAssign& a = k.assigns[un.id];
      uint32_t pos = k.lvals[a.lval].width;
      V v = resized(ex(a.expr, std::min(pos, k.exprs[a.expr].width)), pos);
      for (uint32_t x1 : a.drivers) {
        const Driver& r = k.drivers[x1];
        pos -= r.width;
        nets[Ref{k.rep(r.obj), r.elem}].push_back(Seg{static_cast<uint32_t>(r.lo), part(v, pos, r.width)});
      }
    }
    scope = saved;
    evaluated.insert(u);
  }

  // Bits [lo, lo + w) of constant i.
  V constPart(uint32_t i, uint32_t lo, uint32_t w) {
    bool same = true;
    const uint64_t first = c.consts[i] >> lo & ones(w);
    for (const Shape* s : lanes) same = same && (s->consts[i] >> lo & ones(w)) == first;
    if (same) return lit(first, 0, w);
    note(w);
    if (measuring) {   // a stand-in: loaded from anywhere
      constants.try_emplace({i, lo, w}, V{});
      V v{LLVMBuildLoad2(B(), laneTy, tile, ""), nullptr, 64};
      v.a = w == 1 ? fromBool(LLVMBuildTrunc(B(), v.a, boolTy, "")) : v.a;
      return V{v.a, nullptr, w};
    }
    auto it = constants.find({i, lo, w});
    if (it == constants.end()) throw Refuse{"a constant the trial run did not meet"};
    return it->second;
  }
  // The constant behind an expression, if it is one: a literal, or a net tied to one.
  const uint32_t* constantOf(uint32_t id) const {
    if (auto it = c.constN.find(id); it != c.constN.end()) return &it->second;
    uint32_t o, elem;
    if (!c.direct(id, o, elem) || d.cls[o] != Class::Net || d.drivers[o].size() != 1 || k.objects[o].count != 1) return nullptr;
    const Plan::Unit& u = k.plan.units[d.drivers[o][0]];
    if (u.proc) return nullptr;
    const ContAssign& a = k.assigns[u.id];
    if (a.drivers.size() != 1 || k.drivers[a.drivers[0]].lo != 0 || k.drivers[a.drivers[0]].width != k.objects[o].width || k.exprs[a.expr].width < k.objects[o].width) return nullptr;
    auto it = c.constN.find(a.expr);
    return it != c.constN.end() ? &it->second : nullptr;
  }
  bool fixedValue(V v, uint64_t& out) const {   // the same known value in every lane
    if (v.b || !LLVMIsConstant(v.a)) return false;
    if (v.w == 1) {
      if (!zero(v.a) && !full(v.a)) return false;
      return out = full(v.a), true;
    }
    LLVMValueRef e = W == 1 ? v.a : LLVMGetAggregateElement(v.a, 0);
    if (!e || !LLVMIsAConstantInt(e)) return false;
    return out = LLVMConstIntGetZExtValue(e), true;
  }

  // An index list as a word number; `good`: the lanes where every index is known and in range.
  LLVMValueRef word(uint32_t o, uint32_t list, LLVMValueRef& good) {
    const Object& x1 = k.objects[o];
    good = all();
    LLVMValueRef at = nullptr;
    note(static_cast<uint32_t>(std::bit_width(uint64_t(x1.count))) + 1);
    for (uint32_t i = 0; i < k.extra[list]; ++i) {
      const Dim& m = x1.dims[i];
      const uint32_t e = k.extra[list + 1 + i];
      LLVMValueRef off = offset(e, m, 1, m.left >= m.right, good, true);
      at = at ? LLVMBuildAdd(B(), LLVMBuildMul(B(), at, lane(m.size()), ""), off, "") : off;
    }
    return full(good) ? at : selPlane(good, at, lane(0), T);
  }
  // Index expression e against a range: its distance from the end the count starts at. For a
  // word (`fromLeft`) the left bound is word 0; for a bit the right bound is bit 0.
  LLVMValueRef offset(uint32_t e, const Dim& m, uint32_t width, bool down, LLVMValueRef& good, bool words) {
    const Expr& i = k.exprs[e];
    V v = ex(e, i.width);
    if (v.b) good = And(good, Not(nonzero(v.b, v.w)));
    const int64_t lo = std::min(m.left, m.right), hi = std::max(m.left, m.right);
    if (lo < INT32_MIN || hi > INT32_MAX) throw Refuse{"a range past 32 bits"};
    if (uint64_t known; fixedValue(v, known)) {   // a loop variable, mostly
      int64_t at = static_cast<int64_t>(known);
      if (i.isSigned() && i.width < 64 && (known >> (i.width - 1) & 1)) at -= int64_t(1) << i.width;
      if (at < lo || at > hi + 1 - int64_t(width)) return good = none(), lane(0);
      const int64_t off = words ? (down ? m.left - at : at - m.left) : down ? at - m.right : m.right + 1 - int64_t(width) - at;
      note(std::max<uint32_t>(2, static_cast<uint32_t>(std::bit_width(static_cast<uint64_t>(off)))));
      return lane(static_cast<uint64_t>(off));
    }
    const bool simple = !i.isSigned() && lo == 0 && i.width <= 31 && ones(i.width) <= uint64_t(hi) + 1 - width;
    LLVMValueRef p = sized(v.a, v.w, std::max(v.w, 2u));
    note(std::max<uint32_t>(2, static_cast<uint32_t>(std::bit_width(static_cast<uint64_t>(std::max(std::abs(lo), std::abs(hi))))) + 1));
    if (!simple) {
      const int64_t last = hi + 1 - int64_t(width);
      if (i.isSigned()) {
        note(std::min(64u, i.width + 1));
        p = signedPlane(v.a, v.w);
        good = And(good, And(cmp(LLVMIntSGE, p, lane(static_cast<uint64_t>(lo))), cmp(LLVMIntSLE, p, lane(static_cast<uint64_t>(last)))));
      } else {
        if (lo < 0 || last < 0) throw Refuse{"an unsigned index into a range with negative bounds"};
        if (lo > 0) good = And(good, cmp(LLVMIntUGE, p, lane(static_cast<uint64_t>(lo))));
        good = And(good, cmp(LLVMIntULE, p, lane(static_cast<uint64_t>(last))));
      }
    }
    if (words) return down ? LLVMBuildSub(B(), lane(static_cast<uint64_t>(m.left)), p, "") : lo ? LLVMBuildSub(B(), p, lane(static_cast<uint64_t>(m.left)), "") : p;
    return down ? (m.right ? LLVMBuildSub(B(), p, lane(static_cast<uint64_t>(m.right)), "") : p)
                : LLVMBuildSub(B(), lane(static_cast<uint64_t>(m.right) + 1 - width), p, "");
  }
  LLVMValueRef wordPtr(const Field& f, LLVMValueRef at) {   // per lane: the element of word `at`
    LLVMTypeRef ty = f.bytes ? LLVMIntTypeInContext(x.c, f.bytes * 8) : elemTy;
    LLVMValueRef base = bytePtr(tile, f.offset);
    LLVMTypeRef idxTy = W > 1 ? LLVMVectorType(x.i64, W) : x.i64;
    LLVMValueRef i = T == 64 ? at : LLVMBuildZExt(B(), at, idxTy, "");
    if (W > 1) {
      std::vector<LLVMValueRef> num, w;
      for (unsigned l = 0; l < W; ++l) num.push_back(x.ci64(l)), w.push_back(x.ci64(W));
      i = LLVMBuildAdd(B(), LLVMBuildMul(B(), i, LLVMConstVector(w.data(), W), ""), LLVMConstVector(num.data(), W), "");
    }
    return LLVMBuildGEP2(B(), ty, base, &i, 1, "");
  }
  LLVMValueRef bytePtr(LLVMValueRef p, uint64_t off) {
    LLVMValueRef i = x.ci64(off);
    return LLVMBuildGEP2(B(), x.i8, p, &i, 1, "");
  }
  LLVMValueRef gather(const Field& f, LLVMValueRef at) {
    LLVMValueRef p = wordPtr(f, at);
    if (f.bytes * 8 != T) {   // a view's elements are wider
      LLVMTypeRef have = LLVMIntTypeInContext(x.c, f.bytes * 8), all1 = W > 1 ? LLVMVectorType(have, W) : have;
      std::swap(elemTy, have), std::swap(laneTy, all1);
      const unsigned t = std::exchange(T, f.bytes * 8);
      LLVMValueRef v = gather(f, p, true);
      std::swap(elemTy, have), std::swap(laneTy, all1), T = t;
      return LLVMBuildZExt(B(), v, laneTy, "");
    }
    return gather(f, p, true);
  }
  LLVMValueRef gather(const Field&, LLVMValueRef p, bool) {
    if (W == 1) return LLVMBuildLoad2(B(), elemTy, p, "");
    const char* name = "llvm.masked.gather";
    LLVMTypeRef over[] = {laneTy, LLVMTypeOf(p)};
    LLVMValueRef fn = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(name, std::strlen(name)), over, 2);
    LLVMTypeRef params[] = {over[1], x.i32, boolTy, laneTy};
    LLVMValueRef args[] = {p, x.ci32(T / 8), LLVMConstAllOnes(boolTy), LLVMConstNull(laneTy)};
    return LLVMBuildCall2(B(), LLVMFunctionType(laneTy, params, 4, 0), fn, args, 4, "");
  }
  void scatter(const Field& f, LLVMValueRef at, LLVMValueRef v, LLVMValueRef mask) {
    LLVMValueRef p = wordPtr(f, at);
    if (W == 1) {
      LLVMValueRef fn = LLVMGetBasicBlockParent(LLVMGetInsertBlock(B()));
      LLVMBasicBlockRef then = LLVMAppendBasicBlockInContext(x.c, fn, "write"), after = LLVMAppendBasicBlockInContext(x.c, fn, "written");
      LLVMBuildCondBr(B(), mask, then, after);
      LLVMPositionBuilderAtEnd(B(), then);
      LLVMBuildStore(B(), v, p);
      LLVMBuildBr(B(), after);
      LLVMPositionBuilderAtEnd(B(), after);
      return;
    }
    const char* name = "llvm.masked.scatter";
    LLVMTypeRef over[] = {laneTy, LLVMTypeOf(p)};
    LLVMValueRef fn = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(name, std::strlen(name)), over, 2);
    LLVMTypeRef params[] = {laneTy, over[1], x.i32, boolTy};
    LLVMValueRef args[] = {v, p, x.ci32(T / 8), toBool(mask)};
    LLVMBuildCall2(B(), LLVMFunctionType(x.voidTy, params, 4, 0), fn, args, 4, "");
  }
  V readWord(uint32_t o, uint32_t list) {
    const uint32_t w = k.objects[o].width, r = refOf(o, kNone32);
    LLVMValueRef good;
    LLVMValueRef at = word(o, list, good);
    V v;
    if (small(o)) {
      v = rows.at({r, 0});
      for (uint32_t i = 1; i < k.objects[o].count; ++i) v = select(cmp(LLVMIntEQ, at, lane(i)), rows.at({r, i}), v);
    } else {
      note(w), note(2);
      const Field& f = fields[memField[r]];
      v = V{sized(gather(f, at), 2, std::max(w, 2u)), nullptr, std::max(w, 2u)};
      if (unknownWords) v.b = sized(gather(fields[memField[r] + 1], at), 2, std::max(w, 2u));
      if (w == 1) v = resized(v, 1);
    }
    return full(good) ? v : select(good, v, unknown(w));
  }

  // ---- expressions: the low `need` bits of the value ----
  // No bit above `need` of the value can be x: arithmetic may then ignore them.
  bool clean(uint32_t id, uint32_t need) const {
    const Expr& e = k.exprs[id];
    if (e.width <= need) return true;
    switch (e.op) {
      case EOp::Const: return k.consts[e.a].b()[0] == 0;
      case EOp::Resize: return !e.isSigned() && k.exprs[e.a].width <= need ? true : clean(e.a, need);
      case EOp::Read: return d.cls[k.rep(e.a)] == Class::State || d.cls[k.rep(e.a)] == Class::Ext;
      case EOp::Add: case EOp::Sub: case EOp::Mul: case EOp::BitAnd: case EOp::BitOr: case EOp::BitXor: return clean(e.a, need) && clean(e.b, need);
      default: return false;
    }
  }
  V ex(uint32_t id, uint32_t need) {
    const Expr& e = k.exprs[id];
    const uint32_t w = e.width;
    need = std::min(need, w);
    uint32_t o, elem;
    if (const uint32_t* i = constantOf(id)) return constPart(*i, 0, need);
    switch (e.op) {
      case EOp::Const: {
        const LogicVec& v = k.consts[e.a];
        return lit(v.a()[0], v.b()[0], need);
      }
      case EOp::Read: return readRef(k.rep(e.a), 0, 0, need);
      case EOp::ReadElem:
        o = k.rep(e.a);
        if (d.memory[o]) return resized(readWord(o, e.b), need);
        d.element(o, e.b, elem);
        if (elem >= k.objects[o].count) return unknown(need);
        return readRef(o, elem, 0, need);
      case EOp::PartSel: {
        const int64_t lo = static_cast<int32_t>(e.b);
        if (const uint32_t* i = constantOf(e.a); i && lo >= 0 && lo + int64_t(need) <= int64_t(k.exprs[e.a].width)) return constPart(*i, static_cast<uint32_t>(lo), need);
        if (c.direct(e.a, o, elem)) return readRef(o, elem, lo, need);
        const uint32_t wa = k.exprs[e.a].width;
        if (lo >= 0 && lo + int64_t(need) <= int64_t(wa)) return part(ex(e.a, static_cast<uint32_t>(lo) + need), static_cast<uint32_t>(lo), need);
        return bitsOf(ex(e.a, wa), lo, need);
      }
      case EOp::BitSel: {
        int64_t at;
        const Dim m = elab::dimAt(k.extra, e.c);
        const bool fixed = Design::constant(k, e.b, at) && !variesIn(e.b);
        if (fixed) {
          const int64_t lo = at == INT64_MIN ? -1 : m.offset(at);
          if (const uint32_t* i = constantOf(e.a); i && lo >= 0) return constPart(*i, static_cast<uint32_t>(lo), 1);
          if (c.direct(e.a, o, elem)) return readRef(o, elem, lo, 1);
          return bitsOf(ex(e.a, k.exprs[e.a].width), lo, 1);
        }
        V v = ex(e.a, k.exprs[e.a].width);
        LLVMValueRef good = all(), off = offset(e.b, m, 1, m.left >= m.right, good, false);
        return selectBits(v, off, 1, good);
      }
      case EOp::IdxPartSel: {
        const Dim m = elab::dimAt(k.extra, e.c);
        const bool down = k.extra[e.c + 4] != 0;
        int64_t at;
        V v = ex(e.a, k.exprs[e.a].width);
        if (Design::constant(k, e.b, at) && !variesIn(e.b)) return at == INT64_MIN ? unknown(need) : resized(bitsOf(v, m.indexedLow(at, w, down), w), need);
        // The lowest index of the part: the base (+:), or w - 1 below it (-:).
        Dim base = m;
        const int64_t s = down ? int64_t(w) - 1 : 0;
        base.left += s, base.right += s;
        if (w > m.size()) throw Refuse{"a part select wider than its vector"};
        LLVMValueRef in = all(), off = offset(e.b, base, w, m.left >= m.right, in, false);
        if (!full(in)) forced = Or(forced, Not(in));   // partly outside its vector only some bits are x: the four-state code does that cycle
        return resized(selectBits(v, off, w, in), need);
      }
      case EOp::Concat: {
        if (need == 1) return ex(k.extra[e.a + k.extra[e.a]], 1);
        note(need);
        LLVMValueRef a = lane(0), unk = nullptr;
        uint32_t pos = 0;
        for (uint32_t i = k.extra[e.a]; i-- > 0 && pos < need;) {
          const uint32_t p = k.extra[e.a + 1 + i], wp = std::min(k.exprs[p].width, need - pos);
          LLVMValueRef bit = wp == 1 ? laneBit(p) : nullptr;
          if (bit) {
            a = Or(a, shifted(bit, pos));
          } else {
            V v = ex(p, wp);
            a = Or(a, shifted(sized(v.a, wp, need), pos));
            if (v.b) unk = Or(unk, shifted(sized(v.b, wp, need), pos));
          }
          pos += wp;
        }
        return V{a, unk, need};
      }
      case EOp::Repl: {
        V v = ex(e.b, std::min(k.exprs[e.b].width, need));
        if (v.w == 1) {   // sign-extension by hand, mostly
          note(need);
          auto spread = [&](LLVMValueRef p) -> LLVMValueRef { return p ? LLVMBuildAnd(B(), LLVMBuildSExt(B(), toBool(p), laneTy, ""), lane(ones(need)), "") : nullptr; };
          return need == 1 ? v : V{spread(v.a), spread(v.b), need};
        }
        V r = v;
        while (r.w < need) r = concat(resized(v, std::min(v.w, need - r.w)), r);
        return r;
      }
      case EOp::Resize: {
        const uint32_t from = k.exprs[e.a].width;
        if (need <= from) return ex(e.a, need);
        return extended(ex(e.a, from), need, e.isSigned());
      }
      case EOp::SysCall: {   // $signed, $unsigned
        const uint32_t a = k.extra[e.b + 1], from = k.exprs[a].width;
        if (need <= from) return ex(a, need);
        return extended(ex(a, from), need, e.isSigned());
      }
      case EOp::BitNot: {
        V v = ex(e.a, need);
        LLVMValueRef r = need == 1 ? Not(v.a) : LLVMBuildXor(B(), v.a, lane(ones(need)), "");
        return V{v.b ? LLVMBuildOr(B(), r, v.b, "") : r, v.b, need};
      }
      case EOp::BitAnd: case EOp::BitOr: case EOp::BitXor: case EOp::BitXnor: return bitwise(e.op, ex(e.a, need), ex(e.b, need));
      case EOp::Neg: {
        if (!clean(e.a, need)) return resized(negate(ex(e.a, w)), need);
        return negate(ex(e.a, need));
      }
      case EOp::Add: case EOp::Sub: case EOp::Mul: {
        const uint32_t m = clean(e.a, need) && clean(e.b, need) ? need : w;
        V p = ex(e.a, m), q = ex(e.b, m);
        if (m == 1) return resized(boolean1(e.op == EOp::Mul ? And(p.a, q.a) : Xor(p.a, q.a), unknownIn(p, q)), need);
        LLVMValueRef r = e.op == EOp::Add ? LLVMBuildAdd(B(), p.a, q.a, "") : e.op == EOp::Sub ? LLVMBuildSub(B(), p.a, q.a, "") : LLVMBuildMul(B(), p.a, q.a, "");
        return resized(arith(r, unknownIn(p, q), m), need);
      }
      case EOp::Div: case EOp::Mod: {   // lv::divmod: magnitudes, then the signs; by 0: x
        V p = ex(e.a, w), q = ex(e.b, w);
        LLVMValueRef unk = Or(unknownIn(p, q), Not(nonzero(q.a, w)));
        if (w == 1) return boolean1(e.op == EOp::Div ? p.a : none(), unk);
        const bool sgn = e.isSigned();
        LLVMValueRef pn = sgn ? nonzero(LLVMBuildAnd(B(), p.a, lane(uint64_t(1) << (w - 1)), ""), w) : nullptr, qn = sgn ? nonzero(LLVMBuildAnd(B(), q.a, lane(uint64_t(1) << (w - 1)), ""), w) : nullptr;
        auto magnitude = [&](V v, LLVMValueRef neg) { return sgn ? selPlane(neg, LLVMBuildAnd(B(), LLVMBuildNeg(B(), v.a, ""), lane(ones(w)), ""), v.a, w) : v.a; };
        LLVMValueRef mp = magnitude(p, pn), mq = selPlane(unk, lane(1), magnitude(q, qn), w);
        LLVMValueRef r = e.op == EOp::Div ? LLVMBuildUDiv(B(), mp, mq, "") : LLVMBuildURem(B(), mp, mq, "");
        if (sgn) r = selPlane(e.op == EOp::Div ? Xor(pn, qn) : pn, LLVMBuildNeg(B(), r, ""), r, w);
        return resized(arith(r, unk, w), need);
      }
      case EOp::Lt: case EOp::Le: case EOp::Gt: case EOp::Ge: {
        const uint32_t wo = sameWidth(e);
        V p = ex(e.a, wo), q = ex(e.b, wo);
        note(std::max(wo, 2u));
        const bool sgn = e.c == 1;
        LLVMValueRef pa = sgn ? signedPlane(p.a, wo) : sized(p.a, wo, std::max(wo, 2u)), qa = sgn ? signedPlane(q.a, wo) : sized(q.a, wo, std::max(wo, 2u));
        LLVMIntPredicate pr = e.op == EOp::Lt ? (sgn ? LLVMIntSLT : LLVMIntULT) : e.op == EOp::Le ? (sgn ? LLVMIntSLE : LLVMIntULE)
                              : e.op == EOp::Gt                   ? (sgn ? LLVMIntSGT : LLVMIntUGT)
                                                                  : (sgn ? LLVMIntSGE : LLVMIntUGE);
        return boolean(cmp(pr, pa, qa), unknownIn(p, q));
      }
      case EOp::Eq: case EOp::Ne: case EOp::CaseEq: case EOp::CaseNe: {
        const uint32_t wo = sameWidth(e);
        V p = ex(e.a, wo), q = ex(e.b, wo);
        const bool caseOp = e.op == EOp::CaseEq || e.op == EOp::CaseNe, ne = e.op == EOp::Ne || e.op == EOp::CaseNe;
        if (caseOp || (!p.b && !q.b)) {
          LLVMValueRef diff = differ(p, q);
          return V{ne ? diff : Not(diff), nullptr, 1};
        }
        LLVMValueRef unk = LLVMBuildOr(B(), p.b ? p.b : plane(0, wo), q.b ? q.b : plane(0, wo), "");
        LLVMValueRef d1 = nonzero(LLVMBuildAnd(B(), LLVMBuildXor(B(), p.a, q.a, ""), LLVMBuildNot(B(), unk, ""), ""), wo);
        LLVMValueRef same = And(Not(d1), Not(nonzero(unk, wo)));
        return ne ? bit3(d1, same) : bit3(same, d1);
      }
      case EOp::LogNot: {
        LLVMValueRef one, z;
        truth(ex(e.a, k.exprs[e.a].width), one, z);
        return bit3(z, one);
      }
      case EOp::LogAnd: case EOp::LogOr: {
        LLVMValueRef p1, p0, q1, q0;
        V p = ex(e.a, k.exprs[e.a].width), q = ex(e.b, k.exprs[e.b].width);
        truth(p, p1, p0), truth(q, q1, q0);
        if (!p.b && !q.b) return V{e.op == EOp::LogAnd ? And(p1, q1) : Or(p1, q1), nullptr, 1};
        return e.op == EOp::LogAnd ? bit3(And(p1, q1), Or(p0, q0)) : bit3(Or(p1, q1), And(p0, q0));
      }
      case EOp::RedAnd: case EOp::RedNand: case EOp::RedOr: case EOp::RedNor: case EOp::RedXor: case EOp::RedXnor: {
        const uint32_t wo = k.exprs[e.a].width;
        V v = ex(e.a, wo);
        const bool inv = e.op == EOp::RedNand || e.op == EOp::RedNor || e.op == EOp::RedXnor;
        LLVMValueRef one, z;
        if (e.op == EOp::RedAnd || e.op == EOp::RedNand) {
          LLVMValueRef zeros = wo == 1 ? Not(v.a) : LLVMBuildXor(B(), v.a, lane(ones(wo)), "");
          if (v.b) zeros = LLVMBuildAnd(B(), zeros, LLVMBuildNot(B(), v.b, ""), "");
          z = nonzero(zeros, wo);
          one = v.b ? And(Not(z), Not(nonzero(v.b, wo))) : Not(z);
        } else if (e.op == EOp::RedOr || e.op == EOp::RedNor) {
          truth(v, one, z);
        } else {
          LLVMValueRef odd = v.a;
          if (wo > 1) {
            LLVMTypeRef ty = laneTy;
            LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID("llvm.ctpop", 10), &ty, 1), args[] = {v.a};
            odd = fromBool(LLVMBuildTrunc(B(), LLVMBuildCall2(B(), LLVMFunctionType(ty, &ty, 1, 0), f, args, 1, ""), boolTy, ""));
          }
          LLVMValueRef unk = v.b ? nonzero(v.b, wo) : nullptr;
          return boolean1(inv ? Not(odd) : odd, unk);
        }
        if (!v.b) return V{inv ? z : one, nullptr, 1};
        return inv ? bit3(z, one) : bit3(one, z);
      }
      case EOp::Cond: {
        LLVMValueRef c1, c0;
        V cv = ex(e.a, k.exprs[e.a].width);
        truth(cv, c1, c0);
        if (full(c1)) return ex(e.b, need);
        if (full(c0)) return ex(e.c, need);
        V t = ex(e.b, need), f = ex(e.c, need);
        if (!cv.b) return select(c1, t, f);
        LLVMValueRef tb = t.b ? t.b : plane(0, need), fb = f.b ? f.b : plane(0, need);
        LLVMValueRef unk = LLVMBuildOr(B(), LLVMBuildOr(B(), tb, fb, ""), LLVMBuildXor(B(), t.a, f.a, ""), "");
        V merged{LLVMBuildOr(B(), t.a, unk, ""), unk, need};
        return select(c1, t, select(c0, f, merged));
      }
      case EOp::Shl: case EOp::AShl: case EOp::Shr: case EOp::AShr: {
        const bool left = e.op == EOp::Shl || e.op == EOp::AShl, arithmetic = e.op == EOp::AShr && e.isSigned();
        const uint32_t wn = k.exprs[e.b].width;
        const uint32_t m = left ? need : w;
        V v = ex(e.a, m), s = ex(e.b, wn);
        if (w == 1 && arithmetic) return s.b ? select(nonzero(s.b, wn), unknown(1), v) : v;
        if (m == 1) v = resized(v, 2);
        note(std::max(2u, static_cast<uint32_t>(std::bit_width(uint64_t(w)))));
        LLVMValueRef amount = sized(s.a, wn, std::max(wn, 2u));
        // Counts of the element's width and more: LLVM leaves them open, here they give 0 (or the sign).
        const bool fits = wn < 32 && ones(wn) < T;
        LLVMValueRef big = fits ? none() : cmp(LLVMIntUGE, amount, lane(T));
        if (!fits) amount = arithmetic ? selPlane(big, lane(T - 1), amount, T) : selPlane(big, lane(0), amount, T);
        auto move = [&](LLVMValueRef p) -> LLVMValueRef {
          if (!p) return nullptr;
          if (arithmetic) return LLVMBuildAShr(B(), signedPlane(p, v.w), amount, "");
          LLVMValueRef r = left ? LLVMBuildShl(B(), p, amount, "") : LLVMBuildLShr(B(), p, amount, "");
          return selPlane(big, lane(0), r, T);
        };
        V r{move(v.a), move(v.b), std::max(v.w, 2u)};
        auto cut = [&](LLVMValueRef p) -> LLVMValueRef { return p ? LLVMBuildAnd(B(), p, lane(ones(r.w)), "") : nullptr; };
        r = resized(V{cut(r.a), cut(r.b), r.w}, need);
        return s.b ? select(nonzero(s.b, wn), unknown(need), r) : r;
      }
      default: throw Refuse{"an operator the kernels do not have"};
    }
  }
  // A one-bit value that is a bit, or an exclusive or of bits, of lane elements, as an element that
  // is 0 or 1: no trip through a mask. Null: it is something else.
  LLVMValueRef laneBit(uint32_t id) {
    std::map<LLVMValueRef, uint64_t> bits;   // element -> the bits of it that are exclusive-ored
    std::vector<uint32_t> todo{id};
    bool inverted = false;
    while (!todo.empty()) {
      const Expr& e = k.exprs[todo.back()];
      todo.pop_back();
      if (e.width != 1 || constantOf(static_cast<uint32_t>(&e - k.exprs.data()))) return nullptr;
      if (e.op == EOp::BitXor || e.op == EOp::BitXnor) {
        inverted ^= e.op == EOp::BitXnor;
        todo.push_back(e.a), todo.push_back(e.b);
        continue;
      }
      if (e.op == EOp::BitNot) {
        inverted = !inverted;
        todo.push_back(e.a);
        continue;
      }
      uint32_t o, elem;
      int64_t at;
      if ((e.op != EOp::BitSel && e.op != EOp::PartSel) || !c.direct(e.a, o, elem) || d.cls[o] == Class::Net || k.objects[o].width < 2 || constantOf(e.a)) return nullptr;
      if (e.op == EOp::PartSel) at = static_cast<int32_t>(e.b);
      else if (!Design::constant(k, e.b, at) || variesIn(e.b) || at == INT64_MIN) return nullptr;
      else at = elab::dimAt(k.extra, e.c).offset(at);
      V v = readRef(o, elem, 0, k.objects[o].width);
      if (at < 0 || at >= int64_t(v.w) || v.b) return nullptr;
      bits[v.a] ^= uint64_t(1) << at;
    }
    LLVMValueRef r = lane(inverted);
    for (auto& [v, m] : bits) {
      LLVMValueRef x1;
      if (std::popcount(m) >= 3) {
        LLVMTypeRef ty = laneTy;
        LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID("llvm.ctpop", 10), &ty, 1), args[] = {LLVMBuildAnd(B(), v, lane(m), "")};
        x1 = LLVMBuildCall2(B(), LLVMFunctionType(ty, &ty, 1, 0), f, args, 1, "");
      } else {
        x1 = lane(0);
        for (uint64_t left = m; left; left &= left - 1) x1 = Xor(x1, LLVMBuildLShr(B(), v, lane(static_cast<uint64_t>(std::countr_zero(left))), ""));
      }
      r = Xor(r, x1);
    }
    return LLVMBuildAnd(B(), r, lane(1), "");
  }
  bool variesIn(uint32_t id) const {   // a constant expression whose value differs between the lanes
    auto it = c.constN.find(id);
    if (it == c.constN.end()) return false;   // an x: the text is the same in all
    for (const Shape* s : lanes)
      if (s->consts[it->second] != c.consts[it->second]) return true;
    return false;
  }
  uint32_t sameWidth(const Expr& e) const {
    if (k.exprs[e.a].width != k.exprs[e.b].width) throw Refuse{"a comparison of different widths"};
    return k.exprs[e.a].width;
  }
  V boolean1(LLVMValueRef v, LLVMValueRef unk) { return boolean(unk && !zero(unk) ? And(v, Not(unk)) : v, unk); }
  V negate(V v) {
    if (v.w == 1) return v.b ? boolean1(v.a, v.b) : v;
    return arith(LLVMBuildNeg(B(), v.a, ""), v.b ? nonzero(v.b, v.w) : nullptr, v.w);
  }
  LLVMValueRef differ(V p, V q) {   // case inequality
    LLVMValueRef dx = LLVMBuildXor(B(), p.a, q.a, "");
    if (p.b || q.b) dx = LLVMBuildOr(B(), dx, LLVMBuildXor(B(), p.b ? p.b : plane(0, p.w), q.b ? q.b : plane(0, p.w), ""), "");
    return nonzero(dx, p.w);
  }
  V bitwise(EOp op, V p, V q) {
    const uint32_t w = p.w;
    LLVMValueRef m = plane(~uint64_t(0), w);
    auto N = [&](LLVMValueRef v) { return w == 1 ? Not(v) : LLVMBuildXor(B(), v, m, ""); };
    if (!p.b && !q.b) {
      switch (op) {
        case EOp::BitAnd: return V{And(p.a, q.a), nullptr, w};
        case EOp::BitOr: return V{Or(p.a, q.a), nullptr, w};
        case EOp::BitXor: return V{Xor(p.a, q.a), nullptr, w};
        default: return V{N(Xor(p.a, q.a)), nullptr, w};
      }
    }
    LLVMValueRef pb = p.b ? p.b : plane(0, w), qb = q.b ? q.b : plane(0, w);
    if (op == EOp::BitXor || op == EOp::BitXnor) {
      LLVMValueRef unk = Or(pb, qb), v = Xor(p.a, q.a);
      if (op == EOp::BitXnor) v = N(v);
      return V{Or(v, unk), unk, w};
    }
    LLVMValueRef p1 = And(p.a, N(pb)), q1 = And(q.a, N(qb)), p0 = And(N(p.a), N(pb)), q0 = And(N(q.a), N(qb));
    LLVMValueRef one = op == EOp::BitAnd ? And(p1, q1) : Or(p1, q1), z = op == EOp::BitAnd ? Or(p0, q0) : And(p0, q0);
    LLVMValueRef unk = N(Or(one, z));
    return V{Or(one, unk), unk, w};
  }
  // w bits of v from bit `off` on, in the lanes `good`; x in the others.
  V selectBits(V v, LLVMValueRef off, uint32_t w, LLVMValueRef good) {
    if (!full(good)) off = selPlane(good, off, lane(0), T);
    auto cut = [&](LLVMValueRef p) -> LLVMValueRef {
      if (!p) return nullptr;
      LLVMValueRef r = LLVMBuildLShr(B(), sized(p, v.w, std::max(v.w, 2u)), off, "");
      return w == 1 ? fromBool(LLVMBuildTrunc(B(), r, boolTy, "")) : LLVMBuildAnd(B(), r, lane(ones(w)), "");
    };
    note(w), note(std::max(v.w, 2u));
    V r{cut(v.a), cut(v.b), w};
    return full(good) ? r : select(good, r, unknown(w));
  }

  // ---- statements ----
  struct Writes {   // of the clocked processes, non-blocking
    std::map<std::pair<uint32_t, uint32_t>, V> regs;   // (ref, row): the value after the cycle
    struct Word {
      uint32_t ref;
      LLVMValueRef at, mask;
      V value, field;   // field: which bits (known), as a value of the word's width
      bool whole;
    };
    std::vector<Word> words;
    LLVMValueRef partial = nullptr;   // lanes where a part is written partly outside its variable: that cycle is not done here
  };
  static constexpr uint32_t kNoRow = kNone32;

  // `old` with `v` in the bits an lvalue names (l.op), in the lanes of `mask`.
  V merge(const LVal& l, uint32_t o, V old, V v, LLVMValueRef mask, V* field, LLVMValueRef& valid, Writes* nba) {
    const Object& x1 = k.objects[o];
    const uint32_t full1 = x1.width;
    valid = all();
    if (l.op == LOp::Whole || l.op == LOp::Elem) {
      if (field) *field = lit(~uint64_t(0), 0, full1);
      return select(mask, v, old);
    }
    int64_t at = static_cast<int32_t>(l.a);
    bool fixed = l.op == LOp::Part;
    if (!fixed && Design::constant(k, l.a, at) && !variesIn(l.a)) {
      at = at == INT64_MIN ? -1 : l.op == LOp::Bit ? x1.range.offset(at) : x1.range.indexedLow(at, l.width, l.b != 0);
      fixed = true;
    }
    if (fixed) {
      if (at < 0 || at + int64_t(l.width) > int64_t(full1)) throw Refuse{"a write outside its variable"};
      const uint32_t lo = static_cast<uint32_t>(at);
      if (lo == 0 && l.width == full1) {
        if (field) *field = lit(~uint64_t(0), 0, full1);
        return select(mask, v, old);
      }
      const uint64_t bits = ones(l.width) << lo;
      if (field) *field = lit(bits, 0, full1);
      auto put = [&](LLVMValueRef p, LLVMValueRef was) -> LLVMValueRef {
        if (!p && !was) return nullptr;
        LLVMValueRef keep = was ? LLVMBuildAnd(B(), was, lane(ones(full1) & ~bits), "") : lane(0);
        return p ? Or(keep, shifted(sized(p, l.width, full1), lo)) : keep;
      };
      return select(mask, V{put(v.a, old.a), put(v.b, old.b), full1}, old);
    }
    Dim base = x1.range;
    const uint32_t w = l.width;
    if (l.op == LOp::IdxPart) {
      if (w > full1) throw Refuse{"a part select wider than its vector"};
      if (l.b) base.left += int64_t(w) - 1, base.right += int64_t(w) - 1;
    }
    LLVMValueRef off = offset(l.a, base, w, x1.range.left >= x1.range.right, valid, false);
    if (w > 1 && !full(valid) && nba) nba->partial = Or(nba->partial, And(mask, Not(valid)));   // x, outside, or partly outside: the four-state code decides
    if (!full(valid)) off = selPlane(valid, off, lane(0), T);
    if (full1 == 1) return select(And(mask, valid), v, old);
    note(full1);
    LLVMValueRef bits = LLVMBuildShl(B(), lane(ones(w)), off, "");
    if (field) *field = V{bits, nullptr, full1};
    auto put = [&](LLVMValueRef p, LLVMValueRef was) -> LLVMValueRef {
      if (!p && !was) return nullptr;
      LLVMValueRef keep = was ? LLVMBuildAnd(B(), was, LLVMBuildNot(B(), bits, ""), "") : lane(0);
      return p ? Or(keep, LLVMBuildShl(B(), sized(p, w, full1), off, "")) : keep;
    };
    return select(And(mask, valid), V{put(v.a, old.a), put(v.b, old.b), full1}, old);
  }
  void write(uint32_t lval, V v, LLVMValueRef mask, Env& env, Writes* nba) {   // nba null: blocking
    const LVal& l = k.lvals[lval];
    if (l.op == LOp::Concat) {
      uint32_t pos = 0;
      v = resized(v, l.width);
      for (uint32_t i = k.extra[l.a]; i-- > 0;) {
        const uint32_t p = k.extra[l.a + 1 + i], w = k.lvals[p].width;
        write(p, part(v, pos, w), mask, env, nba);
        pos += w;
      }
      return;
    }
    v = resized(v, l.width);
    const uint32_t o = k.rep(l.obj);
    LLVMValueRef valid;
    if (d.memory[o]) {
      const uint32_t r = refOf(o, kNone32), count = k.objects[o].count, w = k.objects[o].width;
      LLVMValueRef good, at = word(o, l.index, good);
      mask = And(mask, good);
      if (small(o)) {
        for (uint32_t i = 0; i < count; ++i) {
          auto it = nba->regs.try_emplace({r, i}, rows.at({r, i})).first;
          it->second = merge(l, o, it->second, v, And(mask, cmp(LLVMIntEQ, at, lane(i))), nullptr, valid, nba);
        }
        return;
      }
      V field;
      V value = merge(l, o, lit(0, 0, w), v, all(), &field, valid, nba);
      nba->words.push_back({r, at, And(mask, valid), value, field, l.op == LOp::Whole || l.op == LOp::Elem});
      return;
    }
    uint32_t elem = 0;
    if (l.index != kNone32) d.element(o, l.index, elem);
    const Ref ref{o, elem};
    if (nba) {
      const uint32_t r = refOf(o, elem);
      auto it = nba->regs.try_emplace({r, kNoRow}, cur[r]).first;
      it->second = merge(l, o, it->second, v, mask, nullptr, valid, nba);
      return;
    }
    auto it = env.find(ref);
    if (it == env.end()) {
      if (d.cls[o] == Class::State) it = env.emplace(ref, Def{cur[refOf(o, elem)], all()}).first;
      else if (l.op != LOp::Whole) it = env.emplace(ref, Def{unknown(k.objects[o].width), none()}).first;
    }
    if (it == env.end() || (l.op == LOp::Whole && it->second.lanes == mask)) {   // nobody reads it in the lanes that do not write it
      env[ref] = Def{v, mask};
      return;
    }
    it->second.v = merge(l, o, it->second.v, v, mask, nullptr, valid, nullptr);
    it->second.lanes = Or(it->second.lanes, mask);
  }
  // Instructions in order, each under the lanes that reach it.
  void body(const Code& code, LLVMValueRef entry, Env& env, Writes* nba) {
    std::vector<std::vector<LLVMValueRef>> m(code.ins.size());   // who arrives, by the way it comes
    m[1].push_back(entry);
    for (uint32_t pc = 1; pc + 1 < code.ins.size(); ++pc) {
      LLVMValueRef mk = nullptr;
      for (size_t i = m[pc].size(); i-- > 0;) mk = Or(mk, m[pc][i]);   // the last first: the arms of a `case` fold into what came before them
      if (!mk || zero(mk)) continue;
      const Instr& in = code.ins[pc];
      auto go = [&](uint32_t to, LLVMValueRef who) {
        if (!zero(who)) m[to].push_back(who);
      };
      switch (in.op) {
        case SOp::Assign: write(in.a, ex(in.b, std::min(k.exprs[in.b].width, k.lvals[in.a].width)), mk, env, nullptr), go(pc + 1, mk); break;
        case SOp::AssignNB: write(in.a, ex(in.b, std::min(k.exprs[in.b].width, k.lvals[in.a].width)), mk, env, nba), go(pc + 1, mk); break;
        case SOp::Jump: go(in.a, mk); break;
        case SOp::JumpIfNot: {
          if (nba) countCondition(in.b);
          LLVMValueRef one, z;
          truth(ex(in.b, k.exprs[in.b].width), one, z);
          go(pc + 1, And(mk, one)), go(in.a, And(mk, Not(one)));
          break;
        }
        case SOp::Case: {
          V s = ex(in.a, k.exprs[in.a].width);
          LLVMValueRef left = mk;
          const std::vector<uint32_t>& t = code.caseTables[in.b];
          for (uint32_t i = 0; i < t[0]; i += 2) {
            V v = ex(t[1 + i], k.exprs[t[1 + i]].width);
            LLVMValueRef hit;
            if (in.flags == 0 || (!s.b && !v.b)) {
              hit = Not(differ(s, v));
            } else {   // lv::caseMatch: casez ignores z bits of either side, casex x and z
              const uint32_t w = s.w;
              LLVMValueRef m1 = plane(~uint64_t(0), w), sb = s.b ? s.b : plane(0, w), vb = v.b ? v.b : plane(0, w);
              auto z = [&](LLVMValueRef a, LLVMValueRef b) { return LLVMBuildAnd(B(), LLVMBuildXor(B(), a, m1, ""), b, ""); };
              LLVMValueRef dont = in.flags == 2 ? LLVMBuildOr(B(), sb, vb, "") : LLVMBuildOr(B(), z(s.a, sb), z(v.a, vb), "");
              LLVMValueRef dx = LLVMBuildOr(B(), LLVMBuildXor(B(), s.a, v.a, ""), LLVMBuildXor(B(), sb, vb, ""), "");
              hit = Not(nonzero(LLVMBuildAnd(B(), dx, LLVMBuildXor(B(), dont, m1, ""), ""), w));
            }
            go(t[2 + i], And(left, hit));
            left = And(left, Not(hit));
          }
          go(in.c, left);
          break;
        }
        default: go(pc + 1, mk); break;
      }
    }
  }
  void countCondition(uint32_t id) {
    const Expr* e = &k.exprs[id];
    while (e->op == EOp::LogNot || e->op == EOp::BitNot || (e->op == EOp::Resize && k.exprs[e->a].width == 1)) e = &k.exprs[e->a];
    if (e->op != EOp::Read || e->width != 1) return;
    const uint32_t o = k.rep(e->a);
    if (d.cls[o] == Class::Ext && uniform(refOf(o, 0))) ++conditions[refOf(o, 0)];
  }

  // ---- one-bit registers as words ----
  // `q[i+1] <= en ? q[i] ^ k[i] : q[i+1]`, one flip-flop module per bit: processes of one shape in
  // one lane, each with a one-bit register. Their registers are the bits of one element, and
  // their logic is done on the whole of it where the bits have the same operations on operands
  // that lie in step (found by following each bit back to where it comes from); a few bits
  // that differ are done apart and put in. Not worth it, or an x in sight: PackFail, and they stay
  // registers of their own.
  struct PackFail {
    uint32_t pack;
    const char* why;
  };
  struct Pack {
    std::vector<uint32_t> refs, procs;   // per bit: its register; its process (index in c.procs)
    uint32_t group = 0;
    LLVMValueRef word = nullptr;         // its value at the start of the cycle
  };
  std::vector<Pack> packs;
  std::set<uint32_t> noPack;             // first registers of packs that failed
  std::vector<std::pair<uint32_t, uint32_t>> packOf;   // per ref: (pack, bit), or (kNone32, 0)
  std::vector<uint8_t> packedProc;       // per process of c
  bool mayPack = true;
  std::vector<LLVMValueRef> packNext;    // per pack: its value after the cycle

  void findPacks() {
    packs.clear();
    packOf.assign(c.refs.size(), {kNone32, 0});
    packedProc.assign(c.procs.size(), 0);
    if (!mayPack) return;
    std::map<std::pair<uint32_t, uint32_t>, std::vector<std::pair<uint32_t, uint32_t>>> alike;   // (group, batch) -> (process, register)
    for (uint32_t i = 0; i < c.procs.size(); ++i) {
      auto [pi, g] = c.procs[i];
      const Code& code = d.codeOf(pi);
      uint32_t target = kNone32;
      bool fits = true;
      for (size_t pc = 1; pc + 1 < code.ins.size(); ++pc) {
        const Instr& in = code.ins[pc];
        if (in.op == SOp::Assign || in.op == SOp::Case) fits = false;
        if (in.op != SOp::AssignNB) continue;
        const LVal& l = k.lvals[in.a];
        fits = fits && l.op == LOp::Whole && l.width == 1 && l.index == kNone32;
        if (!fits) break;
        const uint32_t o = k.rep(l.obj);
        fits = (target == kNone32 || target == o) && !d.leads[o] && k.objects[o].dims.empty();
        target = o;
      }
      if (!fits || target == kNone32) continue;
      const auto& batches = k.plan.groups[g].batches;
      uint32_t b = 0;
      while (d.place[pi] >= batches[b].first + batches[b].count) ++b;
      alike[{g, b}].emplace_back(i, refOf(target, 0));
    }
    for (auto& [at, list] : alike)
      for (size_t from = 0; from + 2 < list.size(); from += 64) {
        const size_t to = std::min(list.size(), from + 64);
        if (to - from < 3 || noPack.count(list[from].second)) continue;
        Pack p;
        p.group = at.first;
        for (size_t i = from; i < to; ++i) {
          packOf[list[i].second] = {static_cast<uint32_t>(packs.size()), static_cast<uint32_t>(i - from)};
          packedProc[list[i].first] = 1;
          p.procs.push_back(list[i].first), p.refs.push_back(list[i].second);
        }
        packs.push_back(std::move(p));
      }
  }

  struct Item {   // a bit of an expression's value
    uint32_t id, bit;
    auto operator<=>(const Item&) const = default;
  };
  struct Leaf {   // where a bit comes from: a literal, or a bit of a variable
    enum What : uint8_t { Zero, One, Register, Input, Constant, Packed, Net } what = Zero;
    uint32_t which = 0, bit = 0;   // ref, constant or pack; Net: ref
    auto operator<=>(const Leaf&) const = default;
  };
  struct Packing {   // the pack at work
    uint32_t number = 0, w = 0, ops = 0;
    Context where = InProcess;   // of the bits being followed: through a net the inputs are the settled ones
    std::map<std::pair<int, std::vector<Item>>, LLVMValueRef> made;
  } pk;
  [[noreturn]] void fail(const char* why = "") { throw PackFail{pk.number, why}; }
  LLVMValueRef onesOf(uint32_t w) const { return lane(ones(w)); }
  LLVMValueRef wAnd(LLVMValueRef p, LLVMValueRef q, uint32_t w) {
    if (p == q || q == onesOf(w) || p == lane(0)) return p;
    if (p == onesOf(w) || q == lane(0)) return q;
    ++pk.ops;
    LLVMValueRef r = LLVMBuildAnd(B(), p, q, "");
    factors[r] = {p, q};
    return r;
  }
  LLVMValueRef wOr(LLVMValueRef p, LLVMValueRef q, uint32_t w) {
    if (!p) return q;
    if (p == q || q == lane(0) || p == onesOf(w)) return p;
    if (p == lane(0) || q == onesOf(w)) return q;
    if (opposite(p, q)) return onesOf(w);
    if (auto f = factors.find(p), g = factors.find(q); f != factors.end() && g != factors.end() && f->second.first == g->second.first && opposite(f->second.second, g->second.second))
      return f->second.first;
    ++pk.ops;
    return LLVMBuildOr(B(), p, q, "");
  }
  LLVMValueRef wNot(LLVMValueRef p, uint32_t w) {
    if (p == lane(0)) return onesOf(w);
    if (p == onesOf(w)) return lane(0);
    if (auto it = inverse.find(p); it != inverse.end()) return it->second;
    ++pk.ops;
    LLVMValueRef r = LLVMBuildXor(B(), p, onesOf(w), "");
    inverse[p] = r, inverse[r] = p;
    return r;
  }
  LLVMValueRef spread(V bit, uint32_t w) {   // one bit in all w
    if (bit.b) fail();
    if (zero(bit.a)) return lane(0);
    if (full(bit.a)) return onesOf(w);
    ++pk.ops;
    return LLVMBuildAnd(B(), LLVMBuildSExt(B(), toBool(bit.a), laneTy, ""), onesOf(w), "");
  }
  V exAs(uint32_t id, uint32_t w) {   // in the context of the bits being followed
    Scope saved = scope;
    scope = Scope{pk.where, nullptr};
    V v = ex(id, w);
    scope = saved;
    return v;
  }
  // Follows a bit through selects, concatenations and nets to an operator (true: `it`) or to
  // where it is stored (`leaf`).
  bool follow(Item& it, Leaf& leaf, Context& where) {
    for (int steps = 0;; ++steps) {
      if (steps > 1000) fail("a loop");
      const Expr& e = k.exprs[it.id];
      if (it.bit >= e.width) fail("past the end");
      if (const uint32_t* i = constantOf(it.id)) {
        bool same = true;
        const uint64_t first = c.consts[*i] >> it.bit & 1;
        for (const Shape* s : lanes) same = same && (s->consts[*i] >> it.bit & 1) == first;
        leaf = same ? Leaf{first ? Leaf::One : Leaf::Zero, 0, 0} : Leaf{Leaf::Constant, *i, it.bit};
        return false;
      }
      uint32_t o = 0, elem = 0, bit = it.bit;
      switch (e.op) {
        case EOp::Read:
        case EOp::ReadElem: {
          if (!c.direct(it.id, o, elem)) return true;
          if (d.cls[o] == Class::Local || elem >= k.objects[o].count) fail("a local");
          const uint32_t r = refOf(o, elem);
          if (d.cls[o] == Class::State) {
            leaf = packOf[r].first != kNone32 ? Leaf{Leaf::Packed, packOf[r].first, packOf[r].second} : Leaf{Leaf::Register, r, bit};
            return false;
          }
          if (d.cls[o] == Class::Ext) {
            leaf = Leaf{Leaf::Input, r, bit};
            return false;
          }
          where = InNet;
          uint32_t from = kNone32;
          for (uint32_t u : d.drivers[o])
            if (c.drives(u, o, elem, bit, 1)) from = u;
          if (from == kNone32) fail("undriven");
          const Plan::Unit& un = k.plan.units[from];
          if (un.proc) {
            leaf = Leaf{Leaf::Net, r, bit};
            return false;
          }
          const ContAssign& a = k.assigns[un.id];
          uint32_t pos = k.lvals[a.lval].width;
          for (uint32_t x1 : a.drivers) {
            const Driver& dr = k.drivers[x1];
            pos -= dr.width;
            if (k.rep(dr.obj) != o || dr.elem != elem || bit < static_cast<uint32_t>(dr.lo) || bit >= static_cast<uint32_t>(dr.lo) + dr.width) continue;
            it = Item{a.expr, bit - static_cast<uint32_t>(dr.lo) + pos};
            break;
          }
          if (it.bit >= k.exprs[it.id].width) {
            leaf = Leaf{};
            return false;
          }
          continue;
        }
        case EOp::PartSel: {
          const int64_t at = int64_t(static_cast<int32_t>(e.b)) + bit;
          if (at < 0 || at >= int64_t(k.exprs[e.a].width)) fail();
          it = Item{e.a, static_cast<uint32_t>(at)};
          continue;
        }
        case EOp::BitSel: {
          int64_t at;
          if (!Design::constant(k, e.b, at) || variesIn(e.b)) return true;
          at = at == INT64_MIN ? -1 : elab::dimAt(k.extra, e.c).offset(at);
          if (at < 0 || at >= int64_t(k.exprs[e.a].width)) fail();
          it = Item{e.a, static_cast<uint32_t>(at)};
          continue;
        }
        case EOp::Concat: {
          for (uint32_t i = k.extra[e.a]; i-- > 0;) {
            const uint32_t p = k.extra[e.a + 1 + i], wp = k.exprs[p].width;
            if (bit < wp) {
              it = Item{p, bit};
              break;
            }
            bit -= wp;
          }
          continue;
        }
        case EOp::Repl: it = Item{e.b, bit % k.exprs[e.b].width}; continue;
        case EOp::Resize: {
          const uint32_t from = k.exprs[e.a].width;
          if (bit >= from && !e.isSigned()) {
            leaf = Leaf{};
            return false;
          }
          it = Item{e.a, std::min(bit, from - 1)};
          continue;
        }
        default: return true;
      }
    }
  }
  LLVMValueRef source(const Leaf& l) {   // the element that holds the bit
    V v;
    switch (l.what) {
      case Leaf::Packed: return packs[l.which].word;
      case Leaf::Register: v = cur[l.which]; break;
      case Leaf::Input: {
        v = ext[pk.where][l.which];
        if (pk.where == InProcess)
          if (auto a = assumed.find(l.which); a != assumed.end()) v = lit(a->second, 0, 1);
        break;
      }
      case Leaf::Net: {
        const Ref& r = c.refs[l.which];
        v = netBits(r.obj, r.elem, 0, k.objects[r.obj].width);
        break;
      }
      default: fail();
    }
    if (v.b) fail();
    return sized(v.a, v.w, std::max(v.w, 2u));
  }
  LLVMValueRef moved(LLVMValueRef v, int64_t by) {   // bits towards the top (by > 0) or the bottom
    if (!by) return v;
    ++pk.ops;
    return by > 0 ? LLVMBuildShl(B(), v, lane(static_cast<uint64_t>(by)), "") : LLVMBuildLShr(B(), v, lane(static_cast<uint64_t>(-by)), "");
  }
  LLVMValueRef gatherBits(const std::vector<Leaf>& leaves) {
    const uint32_t w = static_cast<uint32_t>(leaves.size());
    uint64_t left = ones(w), setBits = 0;
    LLVMValueRef r = lane(0);
    for (uint32_t j = 0; j < w; ++j)
      if (leaves[j].what <= Leaf::One) left &= ~(uint64_t(1) << j), setBits |= uint64_t(leaves[j].what == Leaf::One) << j;
    if (setBits) r = lane(setBits);
    for (uint32_t turns = 0; left; ++turns) {
      if (turns > std::max(3u, w / 6)) fail("scattered bits");
      std::map<std::tuple<uint8_t, uint32_t, int64_t, bool>, uint64_t> runs;   // (source, distance or bit, spread) -> bits
      for (uint64_t m = left; m; m &= m - 1) {
        const uint32_t j = static_cast<uint32_t>(std::countr_zero(m));
        const Leaf& l = leaves[j];
        runs[{l.what, l.which, int64_t(l.bit) - j, false}] |= uint64_t(1) << j;
        runs[{l.what, l.which, l.bit, true}] |= uint64_t(1) << j;
      }
      auto best = runs.begin();
      for (auto i = runs.begin(); i != runs.end(); ++i)
        if (std::popcount(i->second & left) > std::popcount(best->second & left)) best = i;
      const auto [what, which, at, all1] = best->first;
      const uint64_t bits = best->second;
      left &= ~bits;
      LLVMValueRef v;
      if (what == Leaf::Constant) {
        if (all1) {
          v = wAnd(spread(constPart(which, static_cast<uint32_t>(at), 1), w), lane(bits), w);
        } else {   // the bits as they lie in the constant: cut once, for all lanes
          const uint32_t lo = static_cast<uint32_t>(std::countr_zero(bits)), hi = 63 - static_cast<uint32_t>(std::countl_zero(bits));
          V p = constPart(which, static_cast<uint32_t>(lo + at), hi - lo + 1);
          v = wAnd(moved(sized(p.a, p.w, std::max(p.w, 2u)), lo), lane(bits), w);
        }
      } else {
        LLVMValueRef src = source(Leaf{static_cast<Leaf::What>(what), which, 0});
        if (all1) {
          ++pk.ops;
          LLVMValueRef one = LLVMBuildTrunc(B(), moved(src, -at), boolTy, "");
          v = wAnd(LLVMBuildSExt(B(), one, laneTy, ""), lane(bits), w);
        } else {
          v = wAnd(moved(src, -at), lane(bits), 64);
        }
      }
      r = wOr(r, v, w);
    }
    return r;
  }
  LLVMValueRef packed(std::vector<Item> items) {
    const uint32_t w = static_cast<uint32_t>(items.size());
    if (pk.ops > 6 * pk.w + 40) fail("too many operations");
    note(std::max(w, 2u));
    if (std::adjacent_find(items.begin(), items.end(), std::not_equal_to<>()) == items.end()) return spread(part(exAs(items[0].id, items[0].bit + 1), items[0].bit, 1), w);
    auto key = std::make_pair(int(pk.where), items);
    if (auto it = pk.made.find(key); it != pk.made.end()) return it->second;
    // Each bit to its operator or its place; equal kinds side by side together.
    const Context outer = pk.where;
    std::vector<Leaf> leaves(w);
    std::vector<int> kind(w);   // the operator, or -1: stored; + 1000 when behind a net
    for (uint32_t j = 0; j < w; ++j) {
      Context at = outer;
      kind[j] = follow(items[j], leaves[j], at) ? static_cast<int>(k.exprs[items[j].id].op) : -1;
      if (kind[j] >= 0 || leaves[j].what == Leaf::Input) kind[j] += at != outer ? 1000 : 0;
    }
    std::vector<std::pair<uint32_t, uint32_t>> runs;
    for (uint32_t j = 0; j < w;) {
      uint32_t e = j;
      while (e < w && (kind[e] == kind[j] || (kind[j] == -1 && leaves[e].what <= Leaf::One && kind[e] == -1))) ++e;
      runs.emplace_back(j, e), j = e;
    }
    if (runs.size() > std::max<size_t>(3, w / 6)) fail("unlike bits");
    LLVMValueRef r = lane(0);
    for (auto [from, to] : runs) {
      const uint32_t n1 = to - from;
      std::vector<Item> sub(items.begin() + from, items.begin() + to);
      if (kind[from] >= 1000 - 1) pk.where = InNet;
      LLVMValueRef v;
      if (kind[from] % 1000 == 999 || kind[from] == -1) {
        v = gatherBits(std::vector<Leaf>(leaves.begin() + from, leaves.begin() + to));
      } else if (std::adjacent_find(sub.begin(), sub.end(), std::not_equal_to<>()) == sub.end() && n1 > 1) {
        v = spread(part(exAs(sub[0].id, sub[0].bit + 1), sub[0].bit, 1), n1);
      } else if (n1 == 1) {
        V one = part(exAs(sub[0].id, sub[0].bit + 1), sub[0].bit, 1);
        if (one.b) fail();
        v = sized(one.a, 1, 2);
      } else {
        v = operation(static_cast<EOp>(kind[from] % 1000), sub);
      }
      pk.where = outer;
      r = wOr(r, moved(v, from), w);
    }
    return pk.made[key] = r;
  }
  LLVMValueRef operation(EOp op, const std::vector<Item>& items) {
    const uint32_t w = static_cast<uint32_t>(items.size());
    auto side = [&](int which, bool bitZero) {
      std::vector<Item> r;
      for (const Item& i : items) {
        const Expr& e = k.exprs[i.id];
        const uint32_t child = which == 0 ? e.a : which == 1 ? e.b : e.c;
        if (bitZero && (i.bit != 0 || k.exprs[child].width != 1)) fail("a wide operand");
        r.push_back(Item{child, bitZero ? 0 : i.bit});
      }
      return packed(std::move(r));
    };
    switch (op) {
      case EOp::BitAnd: return wAnd(side(0, false), side(1, false), w);
      case EOp::BitOr: return wOr(side(0, false), side(1, false), w);
      case EOp::BitXor: case EOp::BitXnor: {
        LLVMValueRef p = side(0, false), q = side(1, false);
        ++pk.ops;
        LLVMValueRef r = p == lane(0) ? q : q == lane(0) ? p : p == onesOf(w) ? wNot(q, w) : q == onesOf(w) ? wNot(p, w) : LLVMBuildXor(B(), p, q, "");
        return op == EOp::BitXnor ? wNot(r, w) : r;
      }
      case EOp::BitNot: return wNot(side(0, false), w);
      case EOp::LogNot: return wNot(side(0, true), w);
      case EOp::LogAnd: return wAnd(side(0, true), side(1, true), w);
      case EOp::LogOr: return wOr(side(0, true), side(1, true), w);
      case EOp::Cond: {
        for (const Item& i : items)
          if (k.exprs[k.exprs[i.id].a].width != 1) fail();
        std::vector<Item> cs;
        for (const Item& i : items) cs.push_back(Item{k.exprs[i.id].a, 0});
        LLVMValueRef m = packed(std::move(cs));
        if (m == onesOf(w)) return side(1, false);
        if (m == lane(0)) return side(2, false);
        LLVMValueRef t = side(1, false), f = side(2, false);
        return wOr(wAnd(t, m, w), wAnd(f, wNot(m, w), w), w);
      }
      default: fail("an operator");
    }
  }
  // The processes of a pack, all at once: masks and values have a bit for each.
  LLVMValueRef packedCycle(uint32_t number, LLVMValueRef entry) {
    Pack& p = packs[number];
    pk = Packing{};
    pk.number = number;
    const uint32_t w = pk.w = static_cast<uint32_t>(p.refs.size());
    note(w);
    std::vector<const Code*> codes;
    for (uint32_t i : p.procs) codes.push_back(&d.codeOf(c.procs[i].first));
    const Code& code = *codes[0];
    auto items = [&](size_t pc) {
      std::vector<Item> r;
      for (const Code* x1 : codes) r.push_back(Item{x1->ins[pc].b, 0});
      return r;
    };
    LLVMValueRef next = p.word;
    std::vector<std::vector<LLVMValueRef>> m(code.ins.size());
    m[1].push_back(entry);
    for (uint32_t pc = 1; pc + 1 < code.ins.size(); ++pc) {
      LLVMValueRef mk = nullptr;
      for (size_t i = m[pc].size(); i-- > 0;) mk = wOr(mk, m[pc][i], w);
      if (!mk || mk == lane(0)) continue;
      const Instr& in = code.ins[pc];
      auto go = [&](uint32_t to, LLVMValueRef who) {
        if (who != lane(0)) m[to].push_back(who);
      };
      switch (in.op) {
        case SOp::AssignNB: {
          LLVMValueRef v = packed(items(pc));
          next = mk == onesOf(w) ? v : wOr(wAnd(v, mk, w), wAnd(next, wNot(mk, w), w), w);
          go(pc + 1, mk);
          break;
        }
        case SOp::Jump: go(in.a, mk); break;
        case SOp::JumpIfNot: {
          for (const Item& i : items(pc)) countCondition(i.id);
          const std::vector<Item> cond = items(pc);
          LLVMValueRef yes;
          bool same = true, single = true;
          for (const Item& i : cond) same = same && i == cond[0], single = single && k.exprs[i.id].width == 1;
          if (same && !single) {
            LLVMValueRef one, z;
            V v = exAs(cond[0].id, k.exprs[cond[0].id].width);
            truth(v, one, z);
            yes = spread(V{one, v.b, 1}, w);
          } else if (single) {
            yes = packed(cond);
          } else {
            fail();
          }
          go(pc + 1, wAnd(mk, yes, w)), go(in.a, wAnd(mk, wNot(yes, w), w));
          break;
        }
        case SOp::ScopeEnter: case SOp::ScopeLeave: go(pc + 1, mk); break;
        default: fail();
      }
    }
    return next;
  }

  // One cycle: the values after it in `w`. Returns the lanes that must not do it (null: none can).
  LLVMValueRef cycle(LLVMValueRef fired, Writes& w) {
    nets.clear(), evaluated.clear(), evaluating.clear(), inverse.clear(), factors.clear();
    forced = nullptr;
    packNext.assign(packs.size(), nullptr);
    for (uint32_t i = 0; i < packs.size(); ++i) {
      LLVMValueRef entry = onesOf(static_cast<uint32_t>(packs[i].refs.size()));
      if (std::popcount(c.groups) > 1) {
        LLVMValueRef bit = LLVMBuildTrunc(B(), LLVMBuildLShr(B(), fired, x.ci32(packs[i].group), ""), x.i1, "");
        entry = LLVMBuildSelect(B(), bit, entry, lane(0), "");
      }
      packNext[i] = packedCycle(i, entry);
    }
    for (uint32_t i = 0; i < c.procs.size(); ++i) {
      if (packedProc[i]) continue;
      auto& [pi, g] = c.procs[i];
      LLVMValueRef entry = all();
      if (std::popcount(c.groups) > 1) {
        LLVMValueRef bit = LLVMBuildTrunc(B(), LLVMBuildLShr(B(), fired, x.ci32(g), ""), x.i1, "");
        entry = W == 1 ? bit : LLVMBuildSelect(B(), bit, all(), none(), "");
      }
      Env env;
      scope = Scope{InProcess, &env};
      body(d.codeOf(pi), entry, env, &w);
      for (auto& [r, def] : env)
        if (d.cls[r.obj] == Class::State) w.regs[{refOf(r.obj, r.elem), kNoRow}] = def.v;
      scope = Scope{};
    }
    LLVMValueRef stop = Or(w.partial, forced);
    for (auto& [r, v] : w.regs)
      if (v.b) stop = Or(stop, nonzero(v.b, v.w));
    for (const Writes::Word& s : w.words)
      if (s.value.b) stop = Or(stop, And(s.mask, nonzero(s.value.b, s.value.w)));
    return stop && zero(stop) ? nullptr : stop;
  }

  // ---- layout ----
  void layout() {
    fields.clear();
    const uint32_t bytes = T / 8;
    uint32_t at = 0;
    auto add = [&](uint32_t kind, uint32_t w, uint32_t depth, uint32_t ref, uint32_t row, uint32_t of = 0) {
      const uint32_t b = w == 1 && kind != vd_field::Memory && kind != vd_field::Unknown ? 0 : of ? of : bytes;
      const uint32_t size = b ? W * b * depth : std::max(1u, W / 8);
      const uint32_t align = std::min(64u, std::bit_ceil(size));
      at = (at + align - 1) / align * align;
      fields.push_back(Field{kind, at, b, w, depth, ref, row, {}});
      at += size;
      return static_cast<uint32_t>(fields.size() - 1);
    };
    const size_t nr = c.refs.size();
    regField.assign(nr, kNone32), memField.assign(nr, kNone32), extField[0].assign(nr, kNone32), extField[1].assign(nr, kNone32);
    laneRegs = 0;
    for (uint32_t r = 0; r < nr; ++r) {
      const Ref& ref = c.refs[r];
      if (d.cls[ref.obj] != Class::State) continue;
      const Object& o = k.objects[ref.obj];
      if ((ref.elem == kNone32 && !small(ref.obj)) || packOf[r].first != kNone32) continue;
      const uint32_t rowsN = ref.elem == kNone32 ? o.count : 1;
      regField[r] = add(vd_field::Reg, o.width, 1, r, 0);
      for (uint32_t i = 1; i < rowsN; ++i) add(vd_field::Reg, o.width, 1, r, i);
      laneRegs += o.width > 1 ? rowsN : 0;
    }
    for (uint32_t i = 0; i < packs.size(); ++i) {
      add(vd_field::Bits, static_cast<uint32_t>(packs[i].refs.size()), 1, i, 0);
      ++laneRegs;
    }
    for (auto& [part, v] : constants) {
      add(vd_field::Const, part[2], 1, kNone32, 0);
      fields.back().constant = part;
    }
    for (uint32_t r = 0; r < nr; ++r) {
      const Ref& ref = c.refs[r];
      if (d.cls[ref.obj] != Class::Ext || uniform(r)) continue;
      for (int net = 0; net < 2; ++net) extField[net][r] = add(net ? vd_field::ExtNet : vd_field::ExtRun, k.objects[ref.obj].width, 1, r, 0);
    }
    for (uint32_t r = 0; r < nr; ++r) {
      const Ref& ref = c.refs[r];
      if (d.cls[ref.obj] != Class::State || ref.elem != kNone32 || small(ref.obj)) continue;
      const Object& o = k.objects[ref.obj];
      memField[r] = add(vd_field::Memory, o.width, o.count, r, 0);
      add(vd_field::Unknown, o.width, o.count, r, 0);
    }
    for (auto& [part, v] : viewConstants) {
      add(vd_field::Const, part[2], 1, kNone32, 0, wide / 8);
      fields.back().constant = part;
      fields.back().ofViews = true;
    }
    for (Out& o : outs) {
      const uint32_t w = k.objects[c.refs[o.ref].obj].width;
      o.field = add(vd_field::Out, w, 1, o.ref, o.part, wide / 8);
      o.plane = o.mayX ? add(vd_field::OutX, w, 1, o.ref, o.part, wide / 8) : kNone32;
    }
    tileBytes = (at + 63) / 64 * 64;
  }
  // ---- the function ----
  V loadField(const Field& f, LLVMValueRef base) {
    note(f.width);
    LLVMValueRef p = bytePtr(base, f.offset);
    if (f.bytes) {
      LLVMTypeRef have = LLVMIntTypeInContext(x.c, f.bytes * 8);
      LLVMValueRef v = LLVMBuildLoad2(B(), W > 1 ? LLVMVectorType(have, W) : have, p, "");
      LLVMSetAlignment(v, f.bytes);
      return V{f.bytes * 8 == T ? v : LLVMBuildZExt(B(), v, laneTy, ""), nullptr, f.width};
    }
    if (W < 8) {
      LLVMValueRef v = LLVMBuildLoad2(B(), x.i8, p, "");
      return V{LLVMBuildTrunc(B(), v, bitTy, ""), nullptr, 1};
    }
    LLVMValueRef v = LLVMBuildLoad2(B(), bitTy, p, "");
    LLVMSetAlignment(v, 1);
    return V{v, nullptr, 1};
  }
  void storeField(const Field& f, LLVMValueRef base, LLVMValueRef v) {
    LLVMValueRef p = bytePtr(base, f.offset);
    if (!f.bytes && W < 8) v = LLVMBuildZExt(B(), v, x.i8, "");
    if (f.bytes && f.bytes * 8 != T) {
      LLVMTypeRef have = LLVMIntTypeInContext(x.c, f.bytes * 8);
      v = LLVMBuildTrunc(B(), v, W > 1 ? LLVMVectorType(have, W) : have, "");
    }
    LLVMSetAlignment(LLVMBuildStore(B(), v, p), f.bytes ? f.bytes : 1);
  }
  LLVMTypeRef typeOf(uint32_t w) const { return w == 1 ? bitTy : laneTy; }

  enum Mode { Run, Check };
  bool mayStop = false;
  LLVMValueRef making = nullptr;   // the function being generated
  LLVMValueRef function(const std::string& name, Mode mode, bool unknownPlanes, uint32_t split) {   // split: a ref whose two values get a loop each
    LLVMTypeRef params[] = {x.ptr, x.ptr, x.i64, x.i64, x.i32};
    LLVMValueRef fn = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.i64, params, 5, 0));
    making = fn;
    LLVMSetLinkage(fn, LLVMInternalLinkage);
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    unknownWords = unknownPlanes;
    LLVMValueRef tiles = LLVMGetParam(fn, 0), uni = LLVMGetParam(fn, 1);
    LLVMPositionBuilderAtEnd(B(), LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
    LLVMValueRef which = loadUniforms(uni, 0, split);
    assumed.clear();
    if (which) {
      LLVMBasicBlockRef on = LLVMAppendBasicBlockInContext(x.c, fn, "set"), off = LLVMAppendBasicBlockInContext(x.c, fn, "clear");
      LLVMBuildCondBr(B(), which, on, off);
      LLVMPositionBuilderAtEnd(B(), on);
      assumed[split] = true;
      loops(fn, tiles, mode);
      LLVMPositionBuilderAtEnd(B(), off);
      assumed[split] = false;
      loops(fn, tiles, mode);
      assumed.clear();
    } else {
      loops(fn, tiles, mode);
    }
    return fn;
  }
  // The inputs every lane reads alike: what the processes read (not from 1 on), and the logic.
  LLVMValueRef loadUniforms(LLVMValueRef uni, int from, uint32_t split) {
    const size_t nr = c.refs.size();
    LLVMValueRef which = nullptr;
    ext[0].assign(nr, V{}), ext[1].assign(nr, V{});
    for (uint32_t r = 0; r < nr; ++r) {
      const Ref& ref = c.refs[r];
      if (d.cls[ref.obj] != Class::Ext || !uniform(r)) continue;
      const uint32_t w = k.objects[ref.obj].width;
      note(w);
      for (int net = from; net < 2; ++net) {
        const uint32_t u = uniforms.of(k.objRt[ref.obj].slot + ref.elem, ref.obj, w, net);
        reads.insert(u);
        LLVMValueRef i = x.ci64(u), v = LLVMBuildLoad2(B(), x.i64, LLVMBuildGEP2(B(), x.i64, uni, &i, 1, ""), "");
        if (w == 1) {
          LLVMValueRef bit = LLVMBuildTrunc(B(), v, x.i1, "");
          if (r == split && net == 0) which = bit;
          ext[net][r] = V{W == 1 ? bit : LLVMBuildSelect(B(), bit, all(), none(), ""), nullptr, 1};
        } else {
          LLVMValueRef e = T == 64 ? v : LLVMBuildTrunc(B(), v, elemTy, "");
          ext[net][r] = V{W == 1 ? e : splat(e, laneTy, W), nullptr, w};
        }
      }
    }
    return which;
  }
  // Tiles [0, count): the outs of `part` (kNone32: all, the trial run) as the state and the
  // logic's inputs make them.
  LLVMValueRef view(const std::string& name, uint32_t part, bool unknownPlanes) {
    LLVMTypeRef params[] = {x.ptr, x.ptr, x.i64, x.i64, x.i32};
    LLVMValueRef fn = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.i64, params, 5, 0));
    making = fn;
    LLVMSetLinkage(fn, LLVMInternalLinkage);
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    unknownWords = unknownPlanes;
    std::swap(constants, viewConstants);
    struct Back {
      Emitter& e;
      ~Back() { std::swap(e.constants, e.viewConstants); }
    } back{*this};
    auto block = [&](const char* n1) { return LLVMAppendBasicBlockInContext(x.c, fn, n1); };
    LLVMValueRef tiles = LLVMGetParam(fn, 0), count = LLVMGetParam(fn, 2), zero64 = x.ci64(0);
    LLVMBasicBlockRef entry = block("entry"), head = block("tile"), out = block("out");
    LLVMPositionBuilderAtEnd(B(), entry);
    assumed.clear();
    loadUniforms(LLVMGetParam(fn, 1), 1, kNone32);
    LLVMBuildBr(B(), head);
    LLVMPositionBuilderAtEnd(B(), head);
    LLVMValueRef t = LLVMBuildPhi(B(), x.i64, "t"), off = LLVMBuildMul(B(), t, x.ci64(tileBytes), "");
    tile = LLVMBuildGEP2(B(), x.i8, tiles, &off, 1, "tile");
    std::vector<V> now(fields.size());
    for (size_t i = 0; i < fields.size(); ++i) {
      const Field& f = fields[i];
      if (f.kind == vd_field::Reg || f.kind == vd_field::Bits) now[i] = loadField(f, tile);
      if (f.kind == vd_field::Const && f.ofViews) constants[f.constant] = loadField(f, tile);
      if (f.kind == vd_field::ExtNet) ext[1][f.ref] = loadField(f, tile);
    }
    setState(now);
    nets.clear(), evaluated.clear(), evaluating.clear(), inverse.clear(), factors.clear();
    scope = Scope{InNet, nullptr};
    for (Out& o : outs) {
      if (part != kNone32 && o.part != part) continue;
      const Ref& r = c.refs[o.ref];
      if (measuring) nets.clear(), evaluated.clear(), inverse.clear(), factors.clear();   // each for itself
      forced = nullptr;
      const V v = netBits(r.obj, r.elem, 0, k.objects[r.obj].width);
      if (measuring) {
        o.mayX = o.mayX || v.b;
        o.partly = forced;
        continue;
      }
      if (v.b && !o.mayX) throw Refuse{"an unknown bit the trial run did not meet"};
      storeField(fields[o.field], tile, v.a);
      if (o.mayX) storeField(fields[o.plane], tile, v.b ? v.b : plane(0, v.w));
    }
    scope = Scope{};
    LLVMBasicBlockRef last = LLVMGetInsertBlock(B());
    LLVMValueRef t1 = LLVMBuildAdd(B(), t, x.ci64(1), "");
    LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntULT, t1, count, ""), head, out);
    LLVMAddIncoming(t, &zero64, &entry, 1);
    LLVMAddIncoming(t, &t1, &last, 1);
    LLVMPositionBuilderAtEnd(B(), out);
    LLVMBuildRet(B(), count);
    return fn;
  }
  // The variables of the tile, per field, for what reads them.
  void setState(const std::vector<V>& now) {
    cur.assign(c.refs.size(), V{});
    rows.clear();
    for (size_t i = 0; i < fields.size(); ++i) {
      const Field& f = fields[i];
      if (f.kind == vd_field::Bits) packs[f.ref].word = now[i].a;
      if (f.kind != vd_field::Reg) continue;
      if (c.refs[f.ref].elem == kNone32) rows[{f.ref, f.row}] = now[i];
      else cur[f.ref] = now[i];
    }
    for (uint32_t r = 0; r < c.refs.size(); ++r)
      if (packOf[r].first != kNone32) {
        const Pack& p = packs[packOf[r].first];
        cur[r] = this->part(V{p.word, nullptr, static_cast<uint32_t>(p.refs.size())}, packOf[r].second, 1);
      }
  }
  void loops(LLVMValueRef fn, LLVMValueRef tiles, Mode mode) {
    auto block = [&](const char* name) { return LLVMAppendBasicBlockInContext(x.c, fn, name); };
    LLVMValueRef count = LLVMGetParam(fn, 2), cycles = LLVMGetParam(fn, 3), fired = LLVMGetParam(fn, 4);
    LLVMBasicBlockRef from = LLVMGetInsertBlock(B()), head = block("tile"), loop = block("cycle"), done = block("done"), out = block("out");
    LLVMBuildBr(B(), head);
    LLVMPositionBuilderAtEnd(B(), head);
    LLVMValueRef t = LLVMBuildPhi(B(), x.i64, "t"), zero64 = x.ci64(0);
    LLVMValueRef off = LLVMBuildMul(B(), t, x.ci64(tileBytes), "");
    tile = LLVMBuildGEP2(B(), x.i8, tiles, &off, 1, "tile");
    std::vector<V> start(fields.size());
    for (size_t i = 0; i < fields.size(); ++i) {
      const Field& f = fields[i];
      if (f.kind == vd_field::Reg || f.kind == vd_field::Bits) start[i] = loadField(f, tile);
      if (f.kind == vd_field::Const && !f.ofViews) constants[f.constant] = loadField(f, tile);
      if (f.kind == vd_field::ExtRun) ext[0][f.ref] = loadField(f, tile);
      if (f.kind == vd_field::ExtNet) ext[1][f.ref] = loadField(f, tile);
    }
    LLVMBuildBr(B(), loop);
    LLVMPositionBuilderAtEnd(B(), loop);
    LLVMValueRef n0 = LLVMBuildPhi(B(), x.i64, "k");
    std::vector<LLVMValueRef> phis(fields.size(), nullptr);
    std::vector<V> now(fields.size());
    for (size_t i = 0; i < fields.size(); ++i) {
      const Field& f = fields[i];
      if (f.kind != vd_field::Bits && f.kind != vd_field::Reg) continue;
      phis[i] = LLVMBuildPhi(B(), f.kind == vd_field::Bits ? laneTy : typeOf(f.width), "");
      now[i] = V{phis[i], nullptr, f.width};
    }
    setState(now);
    Writes w;
    LLVMValueRef stop = cycle(fired, w);
    mayStop = mayStop || stop;
    LLVMBasicBlockRef early = nullptr, stopAt = nullptr;
    if (stop) {
      early = block("stop");
      LLVMBasicBlockRef go = block("go");
      stopAt = LLVMGetInsertBlock(B());
      LLVMBuildCondBr(B(), any(stop), early, go);
      LLVMPositionBuilderAtEnd(B(), go);
    }
    if (mode == Run)
      for (const Writes::Word& s : w.words) {
        const Field& f = fields[memField[s.ref]];
        const uint32_t we = std::max(s.value.w, 2u);
        LLVMValueRef v = sized(s.value.a, s.value.w, we), bits = sized(s.field.a, s.field.w, we);
        if (!s.whole) v = Or(LLVMBuildAnd(B(), gather(f, s.at), LLVMBuildNot(B(), bits, ""), ""), v);
        scatter(f, s.at, v, s.mask);
        if (unknownWords) {
          const Field& u = fields[memField[s.ref] + 1];
          scatter(u, s.at, s.whole ? lane(0) : LLVMBuildAnd(B(), gather(u, s.at), LLVMBuildNot(B(), bits, ""), ""), s.mask);
        }
      }
    LLVMValueRef n1 = LLVMBuildAdd(B(), n0, x.ci64(1), "");
    LLVMBasicBlockRef latch = LLVMGetInsertBlock(B());
    if (mode == Check) LLVMBuildBr(B(), done);
    else LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntULT, n1, cycles, ""), loop, done);
    LLVMAddIncoming(n0, &zero64, &head, 1);
    if (mode == Run) LLVMAddIncoming(n0, &n1, &latch, 1);
    std::vector<LLVMValueRef> next(fields.size(), nullptr);
    for (size_t i = 0; i < fields.size(); ++i) {
      const Field& f = fields[i];
      if (f.kind == vd_field::Bits) {
        next[i] = packNext[f.ref];
      } else if (f.kind == vd_field::Reg) {
        auto it = w.regs.find({f.ref, c.refs[f.ref].elem == kNone32 ? f.row : kNoRow});
        next[i] = it != w.regs.end() ? it->second.a : phis[i];
      } else {
        continue;
      }
      LLVMAddIncoming(phis[i], &start[i].a, &head, 1);
      if (mode == Run) LLVMAddIncoming(phis[i], &next[i], &latch, 1);
    }
    LLVMPositionBuilderAtEnd(B(), done);
    if (mode == Run)
      for (size_t i = 0; i < fields.size(); ++i)
        if (next[i] && next[i] != phis[i]) storeField(fields[i], tile, next[i]);
    LLVMValueRef t1 = LLVMBuildAdd(B(), t, x.ci64(1), "");
    LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntULT, t1, count, ""), head, out);
    LLVMAddIncoming(t, &zero64, &from, 1);
    LLVMAddIncoming(t, &t1, &done, 1);
    LLVMPositionBuilderAtEnd(B(), out);
    LLVMBuildRet(B(), mode == Check ? x.ci64(1) : cycles);
    if (early) {
      LLVMPositionBuilderAtEnd(B(), early);
      LLVMValueRef k0 = LLVMBuildPhi(B(), x.i64, "");
      LLVMAddIncoming(k0, &n0, &stopAt, 1);
      LLVMBuildRet(B(), mode == Check ? x.ci64(0) : k0);
    }
  }

  // A trial run of the generator finds the widest value: the element type of the real one.
  void measure() {
    setLanes(1, 64);
    for (;;) {
      findPacks();
      constants.clear();
      outs.clear();
      layout();
      measuring = true;
      widest = 1;
      conditions.clear();
      try {
        function("vd_measure", Run, true, kNone32);
      } catch (const PackFail& f) {
        noPack.insert(packs[f.pack].refs[0]);
        if (std::getenv("VAMSC_DIG_STATS")) std::fprintf(stderr, "vamsc digital: %zu one-bit registers not packed: %s\n", packs[f.pack].refs.size(), f.why);
        LLVMDeleteFunction(making);
        continue;
      }
      break;
    }
    LLVMDeleteFunction(making);
    mayStop = measuring = false;
    auto sizeOf = [](uint32_t w) { return w <= 8 ? 8u : w <= 16 ? 16u : w <= 32 ? 32u : 64u; };
    const unsigned t = sizeOf(widest);
    bool memories = false;
    for (const Ref& r : c.refs) memories = memories || (d.cls[r.obj] == Class::State && r.elem == kNone32 && !small(r.obj));
    const unsigned elem = memories && n > 1 ? std::max(t, 32u) : t;   // there is no gather of bytes
    const unsigned bits = std::max(1u, x.target.vectorWidth) * 64;
    unsigned w = widest == 1 ? bits : bits / elem;
    if (widest > 1 && bits > 64) w *= laneRegs <= 4 ? 4 : laneRegs <= 8 ? 2 : 1;   // several vectors a step hide the latency of a chain
    w = std::min(w, static_cast<unsigned>(std::bit_ceil(n)));
    // The views: the same, apart. What they cannot do nobody misses: src/dig evaluates it.
    wide = elem;
    if (!c.outs.empty()) {
      const uint32_t before = std::exchange(widest, 1);
      parts = std::min<uint32_t>(static_cast<uint32_t>(c.outs.size()), 16);
      for (size_t i = 0; i < c.outs.size(); ++i) outs.push_back(Out{c.outs[i], static_cast<uint32_t>(i * parts / c.outs.size())});
      measuring = true;
      try {
        view("vd_measure", kNone32, true);
        wide = std::max(elem, sizeOf(widest));
        std::erase_if(outs, [](const Out& o) { return o.partly; });
      } catch (const Refuse& r) {
        if (std::getenv("VAMSC_DIG_STATS")) std::fprintf(stderr, "vamsc digital: no views: %s\n", r.why.c_str());
        outs.clear(), viewConstants.clear();
        parts = 0;
      }
      LLVMDeleteFunction(making);
      measuring = false;
      widest = before;
    }
    narrow = elem;
    setLanes(n == 1 ? 1 : w, elem);
    layout();
  }
};

// The nets that somebody other than the kernels reads (Kernel::touch), as far as one lane has all
// they come from: Shape::outs. Of the others, what their logic reads. The lanes of a kind get
// the same ones, or none.
void findOuts(Design& d, const std::vector<std::vector<Shape*>>& kinds) {
  const Kernel& k = d.k;
  std::map<uint32_t, Shape*> holder;   // variable -> its lane
  for (const std::vector<Shape*>& lanes : kinds)
    for (Shape* s : lanes)
      for (const Ref& r : s->refs)
        if (d.cls[r.obj] == Class::State && !d.rom[r.obj]) holder[r.obj] = s;
  std::vector<Ref> todo;
  std::set<Ref> seen;
  auto want = [&](uint32_t o, uint32_t elem) {
    if (d.cls[o] != Class::Net || k.objects[o].width > 64 || k.objects[o].kind == elab::ObjKind::Real) return;
    const uint32_t from = elem == kNone32 ? 0 : elem, to = elem == kNone32 ? k.objects[o].count : std::min(elem + 1, k.objects[o].count);
    for (uint32_t i = from; i < to; ++i)
      if (seen.insert(Ref{o, i}).second) todo.push_back(Ref{o, i});
  };
  for (uint32_t o = 0; o < k.objects.size(); ++o)
    if (k.plan.threadReads[o]) want(o, kNone32);
  std::map<Shape*, std::map<std::string, std::vector<Ref>>> found;   // by what it computes from which of the lane's variables
  size_t work = 0;
  while (!todo.empty() && work < 4'000'000) {
    const Ref r = todo.back();
    todo.pop_back();
    Shape cone(d, {});
    Shape* lane = nullptr;
    bool good = true;
    try {
      cone.netOf(r.obj, r.elem, 0, k.objects[r.obj].width);
    } catch (const Refuse&) {
      good = false;
    }
    work += cone.refs.size() + d.drivers[r.obj].size();
    for (const Ref& x : cone.refs) {
      if (!good) break;
      if (d.cls[x.obj] == Class::Local) good = false;
      if (d.cls[x.obj] != Class::State || d.rom[x.obj]) continue;
      auto it = holder.find(x.obj);
      good = it != holder.end() && (!lane || lane == it->second);
      if (good) lane = it->second;
    }
    good = good && lane;
    for (const Ref& x : cone.refs) {
      if (!good) break;
      if (d.cls[x.obj] == Class::Net) continue;
      auto it = lane->refN.find(x);   // nothing the cycle does not load
      good = it != lane->refN.end();
      if (good) cone.u32(it->second);
    }
    if (good) {
      found[lane][cone.key].push_back(r);
      continue;
    }
    for (uint32_t u : d.drivers[r.obj]) {
      const Plan::Unit& un = k.plan.units[u];
      if (un.proc) {
        for (const std::vector<uint32_t>& ds : k.eventControls[k.codes[k.processes[un.id].first].ins[0].a].deps)
          for (uint32_t o : ds) want(k.rep(o), kNone32);
      } else if (cone.drives(u, r.obj, r.elem, 0, k.objects[r.obj].width)) {
        eachRead(k, k.assigns[un.id].expr, want, [](const Expr&) {});
      }
    }
  }
  for (const std::vector<Shape*>& lanes : kinds) {
    std::map<std::string, size_t> every;   // what each lane has: how many of it
    for (size_t l = 0; l < lanes.size(); ++l) {
      const auto& mine = found[lanes[l]];
      if (l == 0)
        for (auto& [key, cells] : mine) every[key] = cells.size();
      else
        std::erase_if(every, [&](auto& e) {
          auto it = mine.find(e.first);
          if (it != mine.end()) e.second = std::min(e.second, it->second.size());
          return it == mine.end();
        });
    }
    if (every.empty()) continue;
    std::vector<std::vector<Ref>> cells(lanes.size());
    for (size_t l = 0; l < lanes.size(); ++l)
      for (auto& [key, n] : every) cells[l].insert(cells[l].end(), found[lanes[l]][key].begin(), found[lanes[l]][key].begin() + static_cast<std::ptrdiff_t>(n));
    bool same = true;
    const size_t refs = lanes[0]->refs.size(), consts = lanes[0]->consts.size();
    for (size_t l = 0; l < lanes.size(); ++l) {
      Shape& s = *lanes[l];
      for (const Ref& r : cells[l]) {
        s.netOf(r.obj, r.elem, 0, k.objects[r.obj].width);
        s.outs.push_back(s.refN.at(r));
      }
      same = same && s.key == lanes[0]->key && s.outs == lanes[0]->outs;
    }
    if (!same)
      for (Shape* s : lanes) s->outs.clear(), s->refs.resize(refs), s->consts.resize(consts);   // as if they had never been asked for
  }
}

LLVMValueRef u32Table(Unit& x, const std::vector<uint32_t>& v, const char* name) {
  if (v.empty()) return LLVMConstNull(x.ptr);
  std::vector<LLVMValueRef> e;
  for (uint32_t i : v) e.push_back(x.ci32(i));
  return x.privateConstant(LLVMConstArray2(x.i32, e.data(), e.size()), name);
}

}  // namespace

CycleTables emitCycles(Unit& x, const dig::Kernel& k) {
  CycleTables out;
  if (!k.plan.on) return out;
  LLVMValueRef null = LLVMConstNull(x.ptr);
  // What the kernels cannot do takes the process it is in out of them: it goes on running by
  // itself on vals, and what it writes is outside input to the others. Found one after the
  // other: every round starts over with those of the last one out.
  std::map<uint32_t, std::string> refused;
  std::string none;
  std::unique_ptr<Design> design;
  std::vector<std::vector<Ref>> leads;                   // per process of the design
  std::vector<std::unique_ptr<Shape>> shapes;
  std::vector<std::vector<Shape*>> kinds;                // by shape: the lanes
  Uniforms uniforms;
  std::vector<std::unique_ptr<Emitter>> emitters;
  for (bool again = true; again && none.empty();) {
    again = false;
    emitters.clear(), kinds.clear(), shapes.clear(), leads.clear();
    uniforms = Uniforms();
    auto drop = [&](uint32_t process, const std::string& why) { again = refused.emplace(process, why).second || again; };
    try {
      design = std::make_unique<Design>(k, refused);
      design->classify();
    } catch (const Refuse& r) {
      none = r.why.empty() ? "all refused" : r.why;
      break;
    }
    Design& d = *design;
    const uint32_t n = static_cast<uint32_t>(d.procs.size());
    // Processes that share a variable are one component.
    std::vector<uint32_t> root(n);
    for (uint32_t i = 0; i < n; ++i) root[i] = i;
    auto find = [&](uint32_t i) {
      while (root[i] != i) i = root[i] = root[root[i]];
      return i;
    };
    std::map<uint32_t, uint32_t> holder;   // variable -> a process that uses it
    leads.resize(n);
    for (uint32_t i = 0; i < n; ++i) {
      try {
        leads[i] = d.leadsOf(d.procs[i].first);
        Shape one(d, {d.procs[i]});
        for (const Instr& in : d.codeOf(d.procs[i].first).ins) {
          if (in.op == SOp::AssignNB)
            d.leaves(in.a, [&](const LVal& l) {
              if (d.noisy[k.rep(l.obj)]) throw Refuse{"a variable another kind of process writes too"};
            });
          if (in.op == SOp::Assign)   // its new value is there before the non-blocking ones, where a kernel writes all
            d.leaves(in.a, [&](const LVal& l) {
              if (k.plan.threadReads[k.rep(l.obj)]) throw Refuse{"a thread reads a variable it assigns (=)"};
            });
        }
        for (const Ref& r : one.refs) {
          if (d.cls[r.obj] != Class::State || d.rom[r.obj]) continue;
          auto [it, isNew] = holder.try_emplace(r.obj, i);
          if (!isNew) root[std::max(find(i), find(it->second))] = std::min(find(i), find(it->second));
        }
      } catch (const Refuse& r) {
        drop(d.procs[i].first, r.why);
      }
    }
    // The events of what leads to watched variables have one order: the components make all of them or none.
    bool some = false;
    for (auto& [process, why] : refused)
      for (const Instr& in : k.codes[k.processes[process].first].ins)
        if (in.op == SOp::AssignNB || in.op == SOp::Assign)
          d.leaves(in.a, [&](const LVal& l) { some = some || (l.obj != kNone32 && d.leads[k.rep(l.obj)]); });
    for (uint32_t i = 0; i < n && some; ++i)
      if (!leads[i].empty()) drop(d.procs[i].first, "another process's order of assignments to what leads to a watched variable");
    if (again) continue;
    std::map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>> parts;
    for (uint32_t i = 0; i < n; ++i) parts[find(i)].push_back(d.procs[i]);
    std::map<std::string, uint32_t> byKey;
    for (auto& [first, procs] : parts) {
      shapes.push_back(std::make_unique<Shape>(d, procs));
      auto [it, isNew] = byKey.try_emplace(shapes.back()->key, static_cast<uint32_t>(kinds.size()));
      if (isNew) kinds.emplace_back();
      kinds[it->second].push_back(shapes.back().get());
    }
    findOuts(d, kinds);
    for (const std::vector<Shape*>& lanes : kinds) {
      emitters.push_back(std::make_unique<Emitter>(x, d, lanes, uniforms));
      try {
        emitters.back()->measure();
      } catch (const Refuse& r) {
        LLVMDeleteFunction(emitters.back()->making);
        for (const Shape* s : lanes)
          for (auto& [process, g] : s->procs) drop(process, r.why);
      }
    }
  }
  std::map<std::string, uint32_t> reasons;
  for (auto& [process, why] : refused) ++reasons[why];
  auto tell = [&] {
    for (auto& [why, n] : reasons) out.note += std::format(" ({} process{}: {})", n, n == 1 ? "" : "es", why);
  };
  if (!none.empty()) {
    out.note = " none: " + none;
    tell();
    return out;
  }
  Design& d = *design;
  try {
    std::map<uint32_t, uint32_t> captured;   // object -> component
    std::vector<uint32_t> members;
    std::map<Ref, std::array<uint32_t, 3>> where;   // register -> component, field, lane
    std::vector<LLVMValueRef> comps;
    uint64_t bytes = 0;
    out.perLane.assign(k.objects.size(), 0);
    for (size_t i = 0; i < kinds.size(); ++i) {
      Emitter& e = *emitters[i];
      LLVMValueRef run = null, check = null, runU = null, checkU = null;
      std::vector<LLVMValueRef> views, byView;
      const uint32_t number = static_cast<uint32_t>(comps.size());
      try {
        uint32_t split = kNone32, most = 0;
        for (auto& [r, times] : e.conditions)
          if (times > most) split = r, most = times;
        const std::string name = std::format("vd_cycle_{}", number);
        bool memories = false;
        for (const auto& f : e.fields) memories = memories || f.kind == vd_field::Memory;
        run = e.function(name, Emitter::Run, false, split);
        if (memories) runU = e.function(name + "_unknown", Emitter::Run, true, split);
        if (e.mayStop) {
          check = e.function(name + "_check", Emitter::Check, false, split);
          if (memories) checkU = e.function(name + "_check_unknown", Emitter::Check, true, split);
        }
        e.setLanes(e.W, e.wide);
        for (uint32_t p = 0; p < e.parts; ++p) {
          LLVMValueRef v1 = e.view(std::format("vd_view_{}_{}", number, p), p, false), v2 = memories ? e.view(std::format("vd_view_{}_{}_unknown", number, p), p, true) : v1;
          LLVMValueRef both[] = {v1, v2};
          byView.push_back(v1);
          views.push_back(LLVMConstArray2(x.ptr, both, 2));
        }
        e.setLanes(e.W, e.narrow);
      } catch (const Emitter::PackFail&) {   // the trial run accepted it: not expected
        LLVMDeleteFunction(e.making);
        throw Refuse{"a word of registers the trial run accepted"};
      } catch (const Refuse&) {
        LLVMDeleteFunction(e.making);
        throw;
      }
      std::vector<LLVMValueRef> fs;
      for (const auto& f : e.fields) {
        std::vector<uint32_t> slots, objs;
        std::vector<LLVMValueRef> consts;
        for (uint32_t l = 0; l < kinds[i].size(); ++l) {
          const Shape* s = kinds[i][l];
          if (f.kind == vd_field::Const) {
            consts.push_back(x.ci64(s->consts[f.constant[0]] >> f.constant[1] & ones(f.constant[2])));
            continue;
          }
          if (f.kind == vd_field::Bits) {
            for (uint32_t b : e.packs[f.ref].refs) slots.push_back(k.objRt[s->refs[b].obj].slot + s->refs[b].elem), objs.push_back(s->refs[b].obj);
            continue;
          }
          const Ref& r = s->refs[f.ref];
          slots.push_back(k.objRt[r.obj].slot + (r.elem == kNone32 ? f.row : r.elem));   // (of an out: its row is its view)
          objs.push_back(r.obj);
          if (f.kind == vd_field::Reg && r.elem != kNone32) where[r] = {number, static_cast<uint32_t>(fs.size()), l};
        }
        const uint32_t kind = f.kind == vd_field::Memory && d.rom[kinds[i][0]->refs[f.ref].obj] ? uint32_t(vd_field::Rom) : f.kind;
        LLVMValueRef v[] = {x.ci32(kind), x.ci32(f.offset), x.ci32(f.bytes), x.ci32(f.width), x.ci32(f.kind == vd_field::Bits ? f.width : f.kind == vd_field::Out || f.kind == vd_field::OutX ? f.row : f.depth), u32Table(x, slots, ".slots"), u32Table(x, objs, ".objs"),
                            consts.empty() ? null : x.privateConstant(LLVMConstArray2(x.i64, consts.data(), consts.size()), ".consts")};
        fs.push_back(LLVMConstStructInContext(x.c, v, 8, 0));
      }
      for (const Shape* s : kinds[i]) {
        for (auto& [pi, g] : s->procs) members.push_back(d.place[pi]), members.push_back(number);
        for (const Ref& r : s->refs)
          if (d.cls[r.obj] == Class::State) captured.emplace(r.obj, d.rom[r.obj] ? kNone32 - 1 : number);   // a memory all may read: of every component
      }
      LLVMValueRef v[] = {x.ci32(e.n), x.ci32(e.W), x.ci32(e.tileBytes), x.ci32(static_cast<uint32_t>(fs.size())), x.ci32(kinds[i][0]->groups), x.ci32(e.mayStop), x.ci32(static_cast<uint32_t>(e.reads.size())),
                          u32Table(x, std::vector<uint32_t>(e.reads.begin(), e.reads.end()), ".uniforms"),
                          x.privateConstant(LLVMConstArray2(LLVMTypeOf(fs[0]), fs.data(), fs.size()), ".fields"), run, check, runU, checkU, x.ci64(views.size()),
                          views.empty() ? null : x.privateConstant(LLVMConstArray2(LLVMTypeOf(views[0]), views.data(), views.size()), ".views")};
      comps.push_back(LLVMConstStructInContext(x.c, v, 15, 0));
      const uint32_t tiles = (e.n + e.W - 1) / e.W;
      out.comps.push_back(CycleComponent{run, e.mayStop ? check : nullptr, byView, kinds[i][0]->groups, tiles, e.tileBytes, bytes});
      for (size_t fi = 0; fi < e.fields.size(); ++fi) {
        const auto& f = e.fields[fi];
        if (f.kind == vd_field::ExtRun || f.kind == vd_field::ExtNet)
          for (const Shape* s : kinds[i]) out.perLane[s->refs[f.ref].obj] = 1;
        const bool isOut = f.kind == vd_field::Out, memory = f.kind == vd_field::Memory && f.depth <= 4096;
        if (f.kind != vd_field::Reg && f.kind != vd_field::Bits && !isOut && !memory) continue;
        const bool planes = memory || (isOut && fi + 1 < e.fields.size() && e.fields[fi + 1].kind == vd_field::OutX);
        for (uint32_t l = 0; l < e.n; ++l) {
          const uint32_t in = l % e.W, tile = l / e.W;
          CyclePlace p;
          p.comp = number, p.view = isOut ? f.row : ~0u, p.bytes = f.bytes, p.shift = f.bytes ? 0 : in % 8, p.width = f.width, p.tile = tile;
          p.offset = bytes + uint64_t(tile) * e.tileBytes + f.offset + (f.bytes ? uint64_t(in) * f.bytes : in / 8);
          const Shape& s = *kinds[i][l];
          if (f.kind == vd_field::Bits) {
            for (uint32_t b = 0; b < e.packs[f.ref].refs.size(); ++b) {
              const Ref& r = s.refs[e.packs[f.ref].refs[b]];
              p.shift = b, p.width = 1;
              out.places[{r.obj, r.elem}] = p;
            }
            continue;
          }
          const Ref& r = s.refs[f.ref];
          if (memory && d.rom[r.obj]) continue;
          const uint64_t apart = planes ? e.fields[fi + 1].offset - f.offset : 0;
          for (uint32_t w = 0; w < f.depth; ++w) {
            CyclePlace q = p;
            q.offset += uint64_t(w) * e.W * f.bytes;
            q.plane = planes ? q.offset + apart : 0;
            out.places[{r.obj, r.elem != kNone32 ? r.elem : memory ? w : f.row}] = q;
          }
        }
      }
      bytes += uint64_t(tiles) * e.tileBytes;
      out.note += std::format(" [{} lanes, {} x i{} a tile, {} bytes, {} fields{}{}]", e.n, e.W, e.widest == 1 ? 1 : e.T, e.tileBytes, fs.size(), e.mayStop ? ", may stop" : "", e.outs.empty() ? "" : std::format(", {} nets on demand", e.outs.size()));
    }
    // The leading registers in the order of the processes in their groups.
    std::vector<std::pair<uint32_t, uint32_t>> order;   // (place, index in d.procs)
    for (uint32_t i = 0; i < d.procs.size(); ++i)
      if (!leads[i].empty()) order.emplace_back(d.place[d.procs[i].first], i);
    std::sort(order.begin(), order.end());
    std::vector<uint32_t> leadTable;
    for (auto& [at, i] : order)
      for (const Ref& r : leads[i])
        if (auto it = where.find(r); it != where.end()) leadTable.insert(leadTable.end(), it->second.begin(), it->second.end());
    out.derived.assign(k.objects.size(), 0);   // what the program's other code reads through the kernel (Kernel::touch)
    for (auto& [o, comp] : captured) out.derived[o] = !d.rom[o];
    for (uint32_t u = k.plan.queuedUnits; u < k.plan.units.size(); ++u) {
      const Plan::Unit& un = k.plan.units[u];
      if (un.id == kNone32) continue;
      if (un.proc) {
        for (const Instr& in : k.codes[k.processes[un.id].first].ins)
          if (in.op == SOp::Assign) d.leaves(in.a, [&](const LVal& l) { out.derived[k.rep(l.obj)] = 1; });
      } else {
        for (uint32_t dr : k.assigns[un.id].drivers) out.derived[k.rep(k.drivers[dr].obj)] = 1;
      }
    }
    for (uint32_t o = 0; o < k.objects.size(); ++o) {   // ... or writes through it: the logic reads them
      const bool fan = k.plan.objFan.begin(o) != k.plan.objFan.end(o) || k.plan.cellBase[o] != kNone32;
      if (fan) out.derived[o] |= 2;
    }
    std::vector<LLVMValueRef> us;
    for (auto& u : uniforms.list) {
      LLVMValueRef v[] = {x.ci32(u[0]), x.ci32(u[1]), x.ci32(u[2]), x.ci32(u[3])};
      us.push_back(LLVMConstStructInContext(x.c, v, 4, 0));
    }
    std::vector<uint32_t> cap;
    for (auto& [o, comp] : captured) cap.push_back(o), cap.push_back(comp);
    out.numComponents = static_cast<uint32_t>(comps.size());
    out.components = x.privateConstant(LLVMConstArray2(LLVMTypeOf(comps[0]), comps.data(), comps.size()), "vd_components");
    out.numUniforms = static_cast<uint32_t>(us.size());
    if (!us.empty()) out.uniforms = x.privateConstant(LLVMConstArray2(LLVMTypeOf(us[0]), us.data(), us.size()), "vd_uniforms");
    out.numCaptured = static_cast<uint32_t>(cap.size() / 2);
    out.captured = u32Table(x, cap, "vd_captured");
    out.numLeads = static_cast<uint32_t>(leadTable.size() / 3);
    out.leads = u32Table(x, leadTable, "vd_leads");
    out.numMembers = static_cast<uint32_t>(members.size() / 2);
    out.members = u32Table(x, members, "vd_members");
    out.uniformList = uniforms.list;
    out.closed = !out.numLeads && members.size() / 2 == k.plan.members.size();
    if (out.numLeads) out.note += std::format(" {} registers lead to watched variables", out.numLeads);
  } catch (const Refuse& r) {   // the trial runs found nothing wrong: the design runs without kernels
    out = CycleTables();
    out.note = " none: " + r.why;
  }
  tell();
  return out;
}

}  // namespace vams::be
