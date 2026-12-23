// The kernel of a component that has no equals (digital_cycle.cpp has those with many): its
// clocked processes and the logic they read as one program (digital_flow_body.h makes the code
// of each). The registers stay in memory, each at its place: a processor has too few of its own,
// and moving values between them costs more than the loads.
//
// A small one is a single function per cycle. A process writes a register where the statement
// stands; who reads it later in the same cycle has loaded it before (`old`).
//
// A large one, or one with several clocks, is cut into *parts*: the processes of a module instance
// with one edge list, or logic that several of them read. A part has a function that computes
// from the registers `cur` the registers `next`; when all have run, what changed is copied, and
// whoever reads it is marked. A part that is not marked would compute what it did before: it
// is passed over, and most of a large design is, in most cycles.
//
// Clocks that the design makes itself (a divider, a gate) are followed here too: after a cycle
// `edges` says which groups they wake, and those run next, as in the event queue: with the
// logic settled, all on the same state.
//
// `tick` chooses between the two versions of the code: the fast one while no register has an
// unknown bit; when it gives up, the slow one does that cycle, and more of them each time.
#include "digital_flow_body.h"

namespace vams::be::cyc {
namespace {

using Bits = std::vector<uint64_t>;   // of parts
void setBit(Bits& b, uint32_t i) {
  if (b.size() <= i / 64) b.resize(i / 64 + 1, 0);
  b[i / 64] |= uint64_t(1) << i % 64;
}

struct Part {
  uint32_t group = kNone32;           // of its processes; kNone32: logic
  uint32_t scope = 0, cost = 0;
  std::vector<uint32_t> procs, units, regs;
  uint32_t from = 0, to = 0;          // its registers' bytes
  struct Log {                        // a write of a memory word, until all parts have run
    uint32_t mem, on, at, a, b, bits;
  };
  std::vector<Log> log;
  FlowBody::Reads reads;              // of both versions
  LLVMValueRef fast = nullptr, slow = nullptr;
};

struct Flow : FlowBody {
  using FlowBody::FlowBody;
  static constexpr uint32_t kWhole = 1200;   // a component that costs more is cut into parts
  std::string name;
  const char test = std::getenv("VAMSC_DIG_FLOW") ? std::getenv("VAMSC_DIG_FLOW")[0] : 0;   // 3: the slow version alone; 4: everything in parts
  bool split = false;
  std::vector<Part> parts;            // the logic first, in the order of evaluation
  uint32_t numLogic = 0;

  // ---- what there is to do ----
  uint32_t cost(uint32_t id) const {   // of an expression, in instructions, roughly
    const Expr& e = k.exprs[id];
    const uint32_t own = e.width > 64 ? wordsOf(e.width) : 1;
    auto list = [&](uint32_t at) {
      uint32_t n = 0;
      for (uint32_t i = 0; i < k.extra[at]; ++i) n += cost(k.extra[at + 1 + i]) + own;
      return n;
    };
    switch (e.op) {
      case EOp::Const: return 0;
      case EOp::Read: return 1;
      case EOp::ReadElem: return 4;
      case EOp::Concat: return list(e.a);
      case EOp::SysCall: return list(e.b);
      case EOp::Repl: return cost(e.b) + own;
      case EOp::Neg: case EOp::BitNot: case EOp::LogNot: case EOp::RedAnd: case EOp::RedNand: case EOp::RedOr: case EOp::RedNor:
      case EOp::RedXor: case EOp::RedXnor: case EOp::Resize: case EOp::PartSel: return cost(e.a) + own;
      case EOp::Cond: return cost(e.a) + cost(e.b) + cost(e.c) + own;
      case EOp::Div: case EOp::Mod: return cost(e.a) + cost(e.b) + 25 * own;
      default: return cost(e.a) + cost(e.b) + own;
    }
  }
  uint32_t cost(const Code& code) const {
    uint32_t all = 0;
    for (const Instr& in : code.ins) {
      if (in.op == SOp::Assign || in.op == SOp::AssignNB) all += cost(in.b) + 1;
      if (in.op == SOp::JumpIfNot) all += cost(in.b) + 1;
      if (in.op == SOp::Case) all += cost(in.a) + code.caseTables[in.b][0] / 2;
    }
    return all;
  }
  uint32_t unitCost(uint32_t u) const {
    const Plan::Unit& un = k.plan.units[u];
    return un.proc ? cost(d.codeOf(un.id)) : cost(k.assigns[un.id].expr);
  }

  // ---- clocks of the design's own ----
  struct Clock {
    uint32_t obj = 0;
    bool net = false, outside = false;                 // outside: hangs on inputs
    uint32_t last = 0;                                 // where the state keeps what it was
    std::vector<std::pair<uint32_t, uint8_t>> senses;  // (group, edge)
  };
  std::vector<Clock> clocks;
  uint32_t influences = 0;                             // the groups after which a clock can have changed
  void findClocks() {
    std::map<uint32_t, uint32_t> writer;               // object -> the groups that write it
    for (auto& [pi, g] : c.procs)
      for (const Instr& in : d.codeOf(pi).ins)
        if (in.op == SOp::AssignNB || in.op == SOp::Assign) d.leaves(in.a, [&](const LVal& l) { writer[k.rep(l.obj)] |= 1u << g; });
    for (uint32_t o = 0; o < k.objects.size(); ++o) {
      if (d.cls[o] != Class::State && d.cls[o] != Class::Net) continue;
      Clock x1;
      x1.obj = o, x1.net = d.cls[o] == Class::Net;
      for (const Plan::Sense* s = k.plan.senses.begin(o); s != k.plan.senses.end(o); ++s)
        if (s->target < 32) x1.senses.emplace_back(s->target, s->edge);
      if (x1.senses.empty()) continue;
      if (k.objects[o].count != 1) throw Refuse{"a clock that is an array"};
      std::set<uint32_t> seen;
      auto from = [&](uint32_t obj, auto&& self) -> void {
        if (!seen.insert(obj).second) return;
        if (auto it = writer.find(obj); it != writer.end()) influences |= it->second;
        if (d.cls[obj] == Class::Ext) x1.outside = true, (x1.net ? void(out.clockInputs.insert(obj)) : void());
        for (uint32_t u : d.drivers[obj]) {
          if (d.cls[obj] != Class::Net) break;
          const Plan::Unit& un = k.plan.units[u];
          auto reads1 = [&](uint32_t r, uint32_t) { self(k.rep(r), self); };
          if (un.proc) {
            for (const std::vector<uint32_t>& ds : k.eventControls[k.codes[k.processes[un.id].first].ins[0].a].deps)
              for (uint32_t r : ds) self(k.rep(r), self);
          } else {
            eachRead(k, k.assigns[un.id].expr, reads1, [](const Expr&) {});
          }
        }
      };
      from(o, from);
      clocks.push_back(std::move(x1));
    }
    // A group that can wake itself, at once or through others: that could go on for ever.
    std::vector<uint32_t> wakes(32, 0);
    for (const Clock& x1 : clocks) {
      uint32_t by = 0;
      std::set<uint32_t> seen;
      auto from = [&](uint32_t obj, auto&& self) -> void {
        if (!seen.insert(obj).second) return;
        if (auto it = writer.find(obj); it != writer.end()) by |= it->second;
        if (d.cls[obj] != Class::Net) return;
        for (uint32_t u : d.drivers[obj]) {
          const Plan::Unit& un = k.plan.units[u];
          if (un.proc) {
            for (const std::vector<uint32_t>& ds : k.eventControls[k.codes[k.processes[un.id].first].ins[0].a].deps)
              for (uint32_t r : ds) self(k.rep(r), self);
          } else {
            eachRead(k, k.assigns[un.id].expr, [&](uint32_t r, uint32_t) { self(k.rep(r), self); }, [](const Expr&) {});
          }
        }
      };
      from(x1.obj, from);
      for (uint32_t g = 0; g < 32; ++g)
        if (by >> g & 1)
          for (auto& [to1, edge] : x1.senses) wakes[g] |= 1u << to1;
    }
    for (uint32_t round = 0; round < 32; ++round)
      for (uint32_t g = 0; g < 32; ++g)
        for (uint32_t h = 0; h < 32; ++h)
          if (wakes[g] >> h & 1) wakes[g] |= wakes[h];
    for (uint32_t g = 0; g < 32; ++g)
      if (wakes[g] >> g & 1) throw Refuse{"a clock that wakes the processes that make it"};
  }

  // ---- parts ----
  void cut() {
    uint32_t all = 0;
    siteOf.clear(), numSites = 0;
    for (auto& [pi, g] : c.procs) all += cost(d.codeOf(pi)), needBody(d.codeOf(pi));
    for (auto& [u, site] : siteOf) all += unitCost(u);
    split = std::popcount(c.groups) > 1 || all > kWhole || test == '4';
    if (!split) {
      parts.resize(1);
      parts[0].group = static_cast<uint32_t>(std::countr_zero(c.groups));
      for (auto& [pi, g] : c.procs) parts[0].procs.push_back(pi);
      return;
    }
    // The processes of one instance with one edge list; those that write one variable together.
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> at;   // (group, scope) -> part
    std::map<uint32_t, uint32_t> owner;                     // variable -> part
    std::vector<uint32_t> root;
    auto find = [&](uint32_t i) {
      while (root[i] != i) i = root[i] = root[root[i]];
      return i;
    };
    std::vector<uint32_t> partOf(c.procs.size());
    for (uint32_t i = 0; i < c.procs.size(); ++i) {
      auto [pi, g] = c.procs[i];
      const Code& code = d.codeOf(pi);
      const uint32_t scope = k.processes[pi].second;
      auto [it, isNew] = at.try_emplace({g, scope}, static_cast<uint32_t>(root.size()));
      if (isNew) root.push_back(it->second);
      partOf[i] = it->second;
      for (const Instr& in : code.ins)
        if (in.op == SOp::AssignNB || in.op == SOp::Assign)
          d.leaves(in.a, [&](const LVal& l) {
            const uint32_t o = k.rep(l.obj);
            if (d.cls[o] != Class::State) return;
            auto [w, first1] = owner.try_emplace(o, it->second);
            if (!first1) root[std::max(find(w->second), find(it->second))] = std::min(find(w->second), find(it->second));
          });
    }
    std::map<uint32_t, uint32_t> number;
    std::vector<Part> ps;
    for (uint32_t i = 0; i < c.procs.size(); ++i) {
      auto [pi, g] = c.procs[i];
      auto [it, isNew] = number.try_emplace(find(partOf[i]), static_cast<uint32_t>(ps.size()));
      if (isNew) ps.emplace_back(), ps.back().group = g, ps.back().scope = k.processes[pi].second;
      Part& p = ps[it->second];
      if (p.group != g) throw Refuse{"a variable that two clocks write"};
      p.procs.push_back(pi);
      p.cost += cost(d.codeOf(pi));
    }
    std::stable_sort(ps.begin(), ps.end(), [](const Part& p, const Part& q) { return p.group < q.group; });
    for (Part& p : ps) {   // small neighbours together: a mark and a call each cost something too
      if (!parts.empty() && parts.back().group == p.group && parts.back().cost + p.cost < 30) {
        parts.back().procs.insert(parts.back().procs.end(), p.procs.begin(), p.procs.end());
        parts.back().cost += p.cost;
      } else {
        parts.push_back(std::move(p));
      }
    }
    findShared();
  }
  // Logic that several parts read: evaluated once, if it is worth a place in the state.
  void findShared() {
    std::map<uint32_t, uint32_t> user;   // unit -> the part that reads it, or kShared
    for (uint32_t i = 0; i < parts.size(); ++i) {
      siteOf.clear(), numSites = 0;
      for (uint32_t pi : parts[i].procs) needBody(d.codeOf(pi));
      for (auto& [u, site] : siteOf) {
        auto [it, isNew] = user.try_emplace(u, i);
        if (!isNew && it->second != i) it->second = kShared;
      }
    }
    std::map<uint32_t, uint32_t> weight;   // of what is evaluated in place
    std::vector<uint32_t> chosen;
    for (auto& [u, who] : user) {   // in the order of evaluation
      uint32_t n = unitCost(u);
      std::set<uint32_t> below;
      auto add = [&](uint32_t v, uint32_t, uint32_t) { below.insert(v); };
      const Plan::Unit& un = k.plan.units[u];
      bool may = who == kShared && !un.proc;
      if (un.proc) {
        const Code& code = d.codeOf(un.id);
        for (uint32_t pc = 1; pc + 1 < code.ins.size(); ++pc) demandInstr(code, code.ins[pc], add);
      } else {
        demand(k.assigns[un.id].expr, add);
      }
      for (uint32_t v : below)
        if (v != u) n += weight.count(v) ? weight[v] : 0;
      weight[u] = std::min(n, 1u << 20);
      if (may && n > 10 && steady(u)) chosen.push_back(u), weight[u] = 1;
    }
    std::vector<Part> logic;
    for (uint32_t u : chosen) {
      if (logic.empty() || logic.back().cost > 100) logic.emplace_back();
      logic.back().units.push_back(u);
      logic.back().cost += unitCost(u) + 1;
    }
    numLogic = static_cast<uint32_t>(logic.size());
    parts.insert(parts.begin(), std::make_move_iterator(logic.begin()), std::make_move_iterator(logic.end()));
  }
  // The fast version always knows its value: nothing in it can be unknown when no register is.
  std::map<uint32_t, bool> steadyUnit;
  bool steady(uint32_t u) {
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
        case EOp::Read: case EOp::PartSel: break;
        case EOp::ReadElem: {
          uint32_t elem;
          good = good && !d.memory[k.rep(e.a)] && d.element(k.rep(e.a), e.b, elem) && elem < k.objects[k.rep(e.a)].count;
          break;
        }
        case EOp::BitSel: case EOp::IdxPartSel: {
          int64_t at;
          good = good && Design::constant(k, e.b, at) && at != INT64_MIN;
          return self(e.a, self);
        }
        case EOp::Div: case EOp::Mod: good = false; return;
        case EOp::Concat: return list(e.a);
        case EOp::SysCall: return list(e.b);
        case EOp::Repl: return self(e.b, self);
        case EOp::Neg: case EOp::BitNot: case EOp::LogNot: case EOp::RedAnd: case EOp::RedNand: case EOp::RedOr: case EOp::RedNor:
        case EOp::RedXor: case EOp::RedXnor: case EOp::Resize: return self(e.a, self);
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
          for (uint32_t dr : k.assigns[k.plan.units[x1].id].drivers) driven += k.rep(k.drivers[dr].obj) == o ? k.drivers[dr].width : 0;
      good = good && v != u && driven == uint64_t(k.objects[o].width) * k.objects[o].count && steady(v);
    });
    return steadyUnit[u] = good;
  }

  // ---- layout ----
  // The state: a header; the registers (`cur`), a part's side by side, whole vectors for each; their
  // unknown bits; the same again: the next values and theirs (in one piece: a copy of the first,
  // for the cycles that give up); shared logic and its unknown bits; logs; the memories.
  enum Header : uint32_t { kUnknown = 0 /* some register has unknown bits */, kHold = 8 /* cycles of the slow version at a time */, kLeft = 16 /* ... still to do */, kTicks = 24, kStopped = 32 /* the tick at which it began */, kFresh = 40 };
  uint32_t regBytes = 0, actAt = 0, inputsAt = 0, outsAt = 0;
  std::vector<Field> views;
  uint32_t actWords() const { return static_cast<uint32_t>(parts.size() + 63) / 64; }
  void layout() {
    const size_t nr = c.refs.size();
    regOf.assign(nr, kNone32), memOf.assign(nr, kNone32);
    std::vector<uint32_t> partOf(nr, 0);   // per ref: who writes it
    std::vector<uint8_t> written(nr, 0);
    for (uint32_t i = 0; i < parts.size(); ++i)
      for (uint32_t pi : parts[i].procs)
        for (const Instr& in : d.codeOf(pi).ins)
          if (in.op == SOp::AssignNB || in.op == SOp::Assign)
            d.leaves(in.a, [&](const LVal& l) {
              const uint32_t o = k.rep(l.obj);
              uint32_t elem = 0;
              if (d.memory[o] || d.cls[o] != Class::State) return;
              if (l.index != kNone32) d.element(o, l.index, elem);
              partOf[refOf(o, elem)] = i, written[refOf(o, elem)] = 1;
            });
    uint32_t at = 64;
    actAt = at, at += (8 * actWords() + 63) / 64 * 64;
    uint64_t end = at;
    const uint32_t base = at;
    auto place = [&](uint32_t p, bool changes) {
      if (changes) parts[p].from = at;
      for (uint32_t bytes : {64u, 8u, 4u, 2u, 1u})   // the wide ones first: all lie at multiples of their size
        for (uint32_t r = 0; r < nr; ++r) {
          const Ref& ref = c.refs[r];
          if (d.cls[ref.obj] != Class::State || ref.elem == kNone32 || (changes ? !written[r] || partOf[r] != p : written[r])) continue;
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
    };
    for (uint32_t p = 0; p < parts.size(); ++p) place(p, true);
    place(0, false);   // what nobody writes
    regBytes = at - base;
    regsAt = base;
    for (Reg& r : regs) {
      r.plane = r.at + regBytes;
      out.fields.push_back(Field{vd_field::Reg, r.at, cellBytes(r.w), r.w, 1, r.ref, 0, {}});
      out.fields.push_back(Field{vd_field::Unknown, r.plane, cellBytes(r.w), r.w, 1, r.ref, 0, {}});
    }
    end = uint64_t(base) + 4 * uint64_t(regBytes);
    auto room = [&](uint64_t bytes) {
      const uint64_t was = end;
      end = (end + bytes + 63) / 64 * 64;
      if (end > UINT32_MAX / 2) throw Refuse{"a state of more than 2 GB"};
      return static_cast<uint32_t>(was);
    };
    uint32_t wireBytes = 0;
    for (uint32_t p = 0; p < numLogic; ++p)
      for (uint32_t u : parts[p].units)
        for (uint32_t x1 : k.assigns[k.plan.units[u].id].drivers) {
          const uint32_t size = cellBytes(k.drivers[x1].width), align = std::min(8u, size);
          wireBytes = (wireBytes + align - 1) / align * align;
          wires[u].push_back(static_cast<uint32_t>(end) + wireBytes);
          wireBytes += size;
        }
    wirePlanes = (wireBytes + 63) / 64 * 64;
    room(2 * uint64_t(wirePlanes));
    for (Clock& x1 : clocks) {
      x1.last = room(1);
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
    for (uint32_t i = 0; i < c.outs.size(); ++i) {
      const uint32_t w = k.objects[c.refs[c.outs[i]].obj].width, part = static_cast<uint32_t>(uint64_t(i) * numViews() / c.outs.size());
      out.fields.push_back(Field{vd_field::Out, room(8 * wordsOf(w)), cellBytes(w), w, 1, c.outs[i], part, {}});
      out.fields.push_back(Field{vd_field::OutX, room(8 * wordsOf(w)), cellBytes(w), w, 1, c.outs[i], part, {}});
    }
    // For Kernel::enterCycles: begin afresh, with the slow version, one cycle at a time.
    for (uint32_t h : {kUnknown, kHold, kFresh}) {
      out.fields.push_back(Field{vd_field::Const, h, 8, 64, 1, kNone32, 0, {}});
      out.fields.back().row = 1;
    }
    stateEnd = end;
  }
  uint32_t numViews() const { return std::min<uint32_t>(static_cast<uint32_t>(c.outs.size()), 16); }
  uint32_t regsAt = 0;
  uint64_t stateEnd = 0;   // (logs and copies of the inputs come after it, found while the code is made)
  uint32_t more(uint32_t bytes, uint32_t align) {
    stateEnd = (stateEnd + align - 1) / align * align;
    const uint64_t was = stateEnd;
    stateEnd += bytes;
    if (stateEnd > UINT32_MAX / 2) throw Refuse{"a state of more than 2 GB"};
    return static_cast<uint32_t>(was);
  }

  // ---- marks ----
  LLVMValueRef actPtr(uint32_t w) { return bytePtr(st, actAt + 8 * uint64_t(w)); }
  void mark(const Bits& who) {
    for (uint32_t w = 0; w < who.size(); ++w)
      if (who[w]) store(Or(load(x.i64, actPtr(w)), x.ci64(who[w])), actPtr(w));
  }
  std::vector<Bits> regReaders, memReaders;
  std::map<uint32_t, Bits> wireReaders, inputReaders;
  void findReaders() {
    regReaders.assign(regs.size(), {}), memReaders.assign(mems.size(), {});
    for (uint32_t i = 0; i < parts.size(); ++i) {
      for (uint32_t r : parts[i].reads.regs) setBit(regReaders[r], i);
      for (uint32_t m : parts[i].reads.mems) setBit(memReaders[m], i);
      for (uint32_t u : parts[i].reads.wires) setBit(wireReaders[u], i);
      for (uint32_t u : parts[i].reads.inputs) setBit(inputReaders[u], i);
    }
  }
  static void join(Bits& to1, const Bits& from) {
    if (to1.size() < from.size()) to1.resize(from.size(), 0);
    for (size_t i = 0; i < from.size(); ++i) to1[i] |= from[i];
  }

  // ---- functions ----
  void places() {   // of the registers, for the function that has begun
    for (uint32_t r = 0; r < regs.size(); ++r) {
      cur[r] = bytePtr(st, regs[r].at);
      if (slow) curB[r] = bytePtr(st, regs[r].plane);
      next[r] = split ? bytePtr(st, regs[r].at + 2 * uint64_t(regBytes)) : cur[r];
      if (slow) nextB[r] = split ? bytePtr(st, regs[r].plane + 2 * uint64_t(regBytes)) : curB[r];
    }
  }
  // What part p computes; false: it met something unknown.
  LLVMValueRef partFunction(Part& p, uint32_t number, bool isSlow, bool isTrial) {
    slow = isSlow, trial = isTrial || split;
    siteOf.clear(), numSites = 0;
    for (uint32_t pi : p.procs) needBody(d.codeOf(pi));
    begin(std::format("{}_{}{}", name, number, isSlow ? "_slow" : ""), x.i1, {});
    places();
    LLVMBasicBlockRef mine = block();
    to(mine);
    bail = cell(x.i1, num(1, 0));
    if (split) {
      uint32_t n = 0;
      siteCells = [&, n](uint32_t mem, bool bits) mutable {
        if (n == p.log.size()) {
          const uint32_t w = mems[mem].w, size = cellBytes(w), align = std::min(8u, size);
          p.log.push_back({mem, more(1, 1), more(8, 8), more(size, align), more(size, align), bits ? more(size, align) : 0});
        }
        const Part::Log& l = p.log[n++];
        return Site{l.mem, bytePtr(st, l.on), bytePtr(st, l.at), bytePtr(st, l.a), bytePtr(st, l.b), l.bits ? bytePtr(st, l.bits) : nullptr};
      };
    }
    for (uint32_t pi : p.procs) {
      try {
        process(pi, nullptr);
      } catch (Refuse& r) {
        r.process = pi;
        throw;
      }
    }
    siteCells = nullptr;
    LLVMBasicBlockRef after = LLVMGetInsertBlock(B());
    to(first);
    if (!split)
      for (const Site& s : sites) storeCell(num(1, 0), s.on, 1);
    LLVMBuildBr(B(), mine);
    to(after);
    check();
    if (!split)
      for (const Site& s : sites) {
        LLVMBasicBlockRef then = block(), done = block();
        LLVMBuildCondBr(B(), loadCell(s.on, 1), then, done);
        to(then);
        put(s);
        LLVMBuildBr(B(), done);
        to(done);
      }
    LLVMBuildRet(B(), num(1, 1));
    return finish(p);
  }
  LLVMValueRef finish(Part& p) {
    p.reads.regs.insert(reads.regs.begin(), reads.regs.end());
    p.reads.mems.insert(reads.mems.begin(), reads.mems.end());
    p.reads.inputs.insert(reads.inputs.begin(), reads.inputs.end());
    p.reads.wires.insert(reads.wires.begin(), reads.wires.end());
    LLVMValueRef f = end();
    x.attr(f, LLVMAttributeFunctionIndex, "noinline");
    if (slow) x.attr(f, LLVMAttributeFunctionIndex, "optsize");
    out.made.push_back(f);
    return f;
  }
  // Shared logic: into its places; who reads what changed is marked (they come later: other logic, or processes).
  LLVMValueRef logicFunction(Part& p, uint32_t number, bool isSlow) {
    slow = isSlow, trial = true;
    const std::map<uint32_t, std::vector<uint32_t>> all = wires;
    for (uint32_t u : p.units) wires.erase(u);
    siteOf.clear(), numSites = 0;
    for (uint32_t u : p.units) need(u, kShared);
    begin(std::format("{}_{}{}", name, number, isSlow ? "_slow" : ""), x.voidTy, {});
    places();
    bail = cell(x.i1, num(1, 0));
    Body mine;
    for (uint32_t u : p.units) {
      const ContAssign& a = k.assigns[k.plan.units[u].id];
      unit(u);
      LLVMValueRef changed = nullptr;
      for (size_t i = 0; i < a.drivers.size(); ++i) {
        const Driver& r = k.drivers[a.drivers[i]];
        for (const Seg& s : nets[Ref{k.rep(r.obj), r.elem}]) {
          if (s.lo != static_cast<uint32_t>(r.lo)) continue;
          if (s.v.u && !zero(s.v.u)) throw Refuse{"shared logic with an unknown value"};
          LLVMValueRef q = bytePtr(st, all.at(u)[i]);
          changed = Or(changed, cmp(LLVMIntNE, loadCell(q, r.width), s.v.a));
          storeCell(s.v.a, q, r.width);
          if (!slow) continue;
          q = bytePtr(st, all.at(u)[i] + wirePlanes);
          LLVMValueRef b = s.v.b ? s.v.b : num(r.width, 0);
          changed = Or(changed, cmp(LLVMIntNE, loadCell(q, r.width), b));
          storeCell(b, q, r.width);
        }
      }
      changes.push_back({u, changed, LLVMGetInsertBlock(B())});
    }
    wires = all;
    for (uint32_t u : reads.wires)
      if (std::none_of(parts.begin(), parts.begin() + number, [&](const Part& q) { return std::find(q.units.begin(), q.units.end(), u) != q.units.end(); })) throw Refuse{"shared logic in a loop"};
    pendingMarks[number].push_back({LLVMGetInsertBlock(B()), std::exchange(changes, {})});
    logicFns.push_back({fn, st, LLVMGetInsertBlock(B())});
    return finish(p);
  }
  struct Change {
    uint32_t unit;
    LLVMValueRef when;
    LLVMBasicBlockRef at;
  };
  std::vector<Change> changes;
  struct Marks {
    LLVMBasicBlockRef end;
    std::vector<Change> changes;
  };
  std::map<uint32_t, std::vector<Marks>> pendingMarks;   // written when all readers are known
  struct LogicFn {
    LLVMValueRef fn, st;
    LLVMBasicBlockRef end;
  };
  std::vector<LogicFn> logicFns;
  void finishLogic() {
    size_t n = 0;
    for (uint32_t version = 0; version < 2; ++version)
      for (uint32_t p = 0; p < numLogic; ++p, ++n) {
        const LogicFn& f = logicFns[n];
        fn = f.fn, st = f.st;
        to(f.end);
        for (const Change& ch : pendingMarks[p][version].changes) {
          auto it = wireReaders.find(ch.unit);
          if (it == wireReaders.end() || !ch.when) continue;
          LLVMBasicBlockRef then = block(), done = block();
          LLVMBuildCondBr(B(), ch.when, then, done);
          to(then);
          mark(it->second);
          LLVMBuildBr(B(), done);
          to(done);
        }
        LLVMBuildRetVoid(B());
      }
    fn = nullptr;
  }

  void copy(uint32_t from, uint32_t to1, uint32_t bytes) { LLVMBuildMemCpy(B(), bytePtr(st, to1), 64, bytePtr(st, from), 64, x.ci64(bytes)); }
  void whole(LLVMValueRef f, std::vector<LLVMValueRef> more1, LLVMValueRef* result = nullptr) {   // a call of one of these functions
    more1.insert(more1.begin(), {st, uni});
    LLVMValueRef r = LLVMBuildCall2(B(), LLVMGlobalGetValueType(f), f, more1.data(), static_cast<unsigned>(more1.size()), "");
    if (result) *result = r;
  }
  LLVMValueRef call(LLVMValueRef f, std::vector<LLVMValueRef> args = {}) {
    LLVMValueRef r;
    whole(f, std::move(args), &r);
    return r;
  }
  // Every part has to run, and `next` is `cur`.
  LLVMValueRef undoFunction() {
    begin(name + "_undo", x.voidTy, {});
    copy(regsAt, regsAt + 2 * regBytes, 2 * regBytes);
    for (const Part& p : parts)
      for (const Part::Log& l : p.log) storeCell(num(1, 0), bytePtr(st, l.on), 1);
    for (uint32_t w = 0; w < actWords(); ++w) store(x.ci64(w + 1 < actWords() || parts.size() % 64 == 0 ? ~uint64_t(0) : ones(static_cast<uint32_t>(parts.size() % 64))), actPtr(w));
    LLVMBuildRetVoid(B());
    LLVMValueRef f = end();
    x.attr(f, LLVMAttributeFunctionIndex, "noinline"), x.attr(f, LLVMAttributeFunctionIndex, "cold");
    out.made.push_back(f);
    return f;
  }
  // What changed of part p's registers goes to `cur`; its memory words are written.
  void commit(const Part& p) {
    const uint32_t most = std::clamp(std::bit_floor(std::max(1u, x.target.vectorWidth) * 8), 16u, 64u);
    for (uint32_t at = p.from; at < p.to;) {
      const uint32_t left = p.to - at, n = left <= 8 ? 8 : left <= 16 ? 16 : left <= 32 ? std::min(32u, most) : most;
      LLVMTypeRef t = n == 8 ? x.i64 : LLVMVectorType(x.i64, n / 8), flagsTy = n == 8 ? x.i1 : LLVMVectorType(x.i1, n / 8);
      auto word = [&](uint64_t where) {
        LLVMValueRef v = load(t, bytePtr(st, where));
        LLVMSetAlignment(v, n);
        return v;
      };
      const uint64_t from = at + 2 * uint64_t(regBytes);
      LLVMValueRef v = word(from), diff = LLVMBuildXor(B(), v, word(at), ""), vb = nullptr;
      if (slow) vb = word(from + regBytes), diff = LLVMBuildOr(B(), diff, LLVMBuildXor(B(), vb, word(uint64_t(at) + regBytes), ""), "");
      LLVMValueRef differ1 = LLVMBuildICmp(B(), LLVMIntNE, diff, LLVMConstNull(t), "");
      if (n > 8) differ1 = LLVMBuildICmp(B(), LLVMIntNE, LLVMBuildBitCast(B(), differ1, intTy(n / 8), ""), LLVMConstNull(intTy(n / 8)), "");
      (void)flagsTy;
      LLVMBasicBlockRef then = block(), done = block();
      LLVMBuildCondBr(B(), differ1, then, done);
      to(then);
      LLVMSetAlignment(LLVMBuildStore(B(), v, bytePtr(st, at)), n);
      if (vb) LLVMSetAlignment(LLVMBuildStore(B(), vb, bytePtr(st, uint64_t(at) + regBytes)), n);
      Bits who;
      for (uint32_t r : p.regs)
        if (regs[r].at < at + n && at < regs[r].at + cellBytes(regs[r].w)) join(who, regReaders[r]);
      mark(who);
      LLVMBuildBr(B(), done);
      to(done);
      at += n;
    }
    for (const Part::Log& l : p.log) {
      LLVMBasicBlockRef then = block(), done = block();
      LLVMValueRef on = bytePtr(st, l.on);
      LLVMBuildCondBr(B(), loadCell(on, 1), then, done);
      to(then);
      storeCell(num(1, 0), on, 1);
      put(Site{l.mem, on, bytePtr(st, l.at), bytePtr(st, l.a), bytePtr(st, l.b), l.bits ? bytePtr(st, l.bits) : nullptr});
      mark(memReaders[l.mem]);
      LLVMBuildBr(B(), done);
      to(done);
    }
  }
  // One cycle of the groups `fired`; false: it is not done, and nothing has changed.
  LLVMValueRef stepFunction(bool isSlow, LLVMValueRef undo) {
    slow = isSlow;
    begin(name + (isSlow ? "_step_slow" : "_step"), x.i1, {x.i32});
    LLVMValueRef fired = LLVMGetParam(fn, 2);
    std::vector<LLVMValueRef> ran(actWords());
    for (LLVMValueRef& r : ran) r = cell(x.i64, x.ci64(0));
    LLVMValueRef good = cell(x.i1, num(1, 1));
    auto maskOf = [&](uint32_t from, uint32_t to1, uint32_t w) {   // the bits of parts [from, to1) in word w
      uint64_t m = 0;
      for (uint32_t i = std::max(from, 64 * w); i < std::min(to1, 64 * (w + 1)); ++i) m |= uint64_t(1) << i % 64;
      return m;
    };
    auto when = [&](LLVMValueRef cond1, auto&& then1) {
      LLVMBasicBlockRef then = block(), done = block();
      LLVMBuildCondBr(B(), cond1, then, done);
      to(then);
      then1();
      LLVMBuildBr(B(), done);
      to(done);
    };
    auto any = [&](LLVMValueRef word, uint64_t m) { return cmp(LLVMIntNE, And(word, x.ci64(m)), x.ci64(0)); };
    for (uint32_t w = 0; w < (numLogic + 63) / 64; ++w)
      when(any(load(x.i64, actPtr(w)), maskOf(0, numLogic, w)), [&] {
        for (uint32_t i = 64 * w; i < std::min(numLogic, 64 * (w + 1)); ++i) {
          const uint64_t bit = uint64_t(1) << i % 64;
          when(any(load(x.i64, actPtr(w)), bit), [&] {
            store(And(load(x.i64, actPtr(w)), x.ci64(~bit)), actPtr(w));
            call(slow ? parts[i].slow : parts[i].fast);
          });
        }
      });
    auto groups = [&](auto&& each) {   // each(group, from, to)
      for (uint32_t from = numLogic; from < parts.size();) {
        uint32_t to1 = from;
        while (to1 < parts.size() && parts[to1].group == parts[from].group) ++to1;
        each(parts[from].group, from, to1);
        from = to1;
      }
    };
    // Eight at a time, then one by one: most are not marked.
    auto each = [&](uint32_t from, uint32_t to1, uint32_t w, LLVMValueRef m, auto&& one) {
      for (uint32_t i = std::max(from, 64 * w); i < std::min(to1, 64 * (w + 1));) {
        const uint32_t end1 = std::min({to1, 64 * (w + 1), (i / 8 + 1) * 8});
        auto run1 = [&, i] {
          for (uint32_t j = i; j < end1; ++j) when(any(m, uint64_t(1) << j % 64), [&] { one(j); });
        };
        if (end1 - i > 2) when(any(m, maskOf(i, end1, w)), run1);
        else run1();
        i = end1;
      }
    };
    groups([&](uint32_t g, uint32_t from, uint32_t to1) {
      when(LLVMBuildTrunc(B(), LLVMBuildLShr(B(), fired, x.ci32(g), ""), x.i1, ""), [&] {
        for (uint32_t w = from / 64; w <= (to1 - 1) / 64; ++w) {
          const uint64_t mine = maskOf(from, to1, w);
          LLVMValueRef all = load(x.i64, actPtr(w)), m = And(all, x.ci64(mine));
          when(cmp(LLVMIntNE, m, x.ci64(0)), [&] {
            store(And(all, x.ci64(~mine)), actPtr(w));
            store(Or(load(x.i64, ran[w]), m), ran[w]);
            each(from, to1, w, m, [&](uint32_t j) {
              LLVMValueRef ok = call(slow ? parts[j].slow : parts[j].fast);
              if (!slow) store(And(load(x.i1, good), ok), good);
            });
          });
        }
      });
    });
    if (!slow) {
      LLVMBasicBlockRef stop = block("stop"), go = block("go");
      LLVMBuildCondBr(B(), load(x.i1, good), go, stop);
      to(stop);
      call(undo);
      LLVMBuildRet(B(), num(1, 0));
      to(go);
    }
    groups([&](uint32_t, uint32_t from, uint32_t to1) {
      for (uint32_t w = from / 64; w <= (to1 - 1) / 64; ++w) {
        LLVMValueRef m = And(load(x.i64, ran[w]), x.ci64(maskOf(from, to1, w)));
        when(cmp(LLVMIntNE, m, x.ci64(0)), [&] { each(from, to1, w, m, [&](uint32_t j) { commit(parts[j]); }); });
      }
    });
    if (slow) lookForUnknown();
    LLVMBuildRet(B(), num(1, 1));
    LLVMValueRef f = end();
    x.attr(f, LLVMAttributeFunctionIndex, "noinline");
    if (slow) x.attr(f, LLVMAttributeFunctionIndex, "optsize");
    out.made.push_back(f);
    return f;
  }
  void lookForUnknown() {   // is anything left that the fast version could not hold?
    LLVMValueRef i0 = cell(x.i64, x.ci64(0)), u = cell(x.i64, x.ci64(0));
    LLVMBasicBlockRef loop = block(), done = block();
    LLVMBuildBr(B(), loop);
    to(loop);
    LLVMValueRef i = load(x.i64, i0), p = bytePtr(st, regsAt + regBytes);
    store(Or(load(x.i64, u), load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, p, &i, 1, ""))), u);
    LLVMValueRef n = LLVMBuildAdd(B(), i, x.ci64(1), "");
    store(n, i0);
    LLVMBuildCondBr(B(), cmp(LLVMIntULT, n, x.ci64(regBytes / 8)), loop, done);
    to(done);
    store(load(x.i64, u), bytePtr(st, kUnknown));
    if (wires.empty()) return;   // else: when no register has an unknown bit, that logic has none either
    LLVMBasicBlockRef clear = block(), after = block();
    LLVMBuildCondBr(B(), cmp(LLVMIntEQ, load(x.i64, u), x.ci64(0)), clear, after);
    to(clear);
    uint32_t from = UINT32_MAX;
    for (auto& [unit1, at] : wires) from = std::min(from, *std::min_element(at.begin(), at.end()));
    LLVMBuildMemSet(B(), bytePtr(st, uint64_t(from) + wirePlanes), LLVMConstInt(x.i8, 0, 0), x.ci64(wirePlanes), 64);
    LLVMBuildBr(B(), after);
    to(after);
  }
  // One cycle of the groups `fired`, by one version or the other.
  LLVMValueRef tickFunction(LLVMValueRef fast, LLVMValueRef other) {
    begin(name + "_tick", x.voidTy, {x.i32});
    LLVMValueRef fired = LLVMGetParam(fn, 2);
    auto head = [&](uint32_t h) { return bytePtr(st, h); };
    LLVMBasicBlockRef quick = block("quick"), stop = block("stop"), by = block("by"), done = block("done");
    LLVMValueRef now = LLVMBuildAdd(B(), load(x.i64, head(kTicks)), x.ci64(1), "");
    store(now, head(kTicks));
    LLVMBuildCondBr(B(), test == '3' ? num(1, 0) : cmp(LLVMIntEQ, Or(load(x.i64, head(kUnknown)), load(x.i64, head(kLeft))), x.ci64(0)), quick, by);
    to(quick);
    // The copy is made here: beside the cycle's code LLVM would take the registers out of the vectors.
    if (!split && fastStops) copy(regsAt, regsAt + 2 * regBytes, regBytes);
    LLVMBuildCondBr(B(), call(fast, split ? std::vector{fired} : std::vector<LLVMValueRef>()), done, stop);
    to(stop);
    if (!split && fastStops) copy(regsAt + 2 * regBytes, regsAt, regBytes);
    LLVMValueRef hold = load(x.i64, head(kHold)), twice = up(hold, 1), ran = LLVMBuildSub(B(), now, load(x.i64, head(kStopped)), "");
    twice = sel(cmp(LLVMIntULT, twice, x.ci64(1024)), twice, x.ci64(1024));
    hold = sel(cmp(LLVMIntULT, ran, up(hold, 2)), twice, x.ci64(1));
    store(hold, head(kHold)), store(hold, head(kLeft)), store(now, head(kStopped));
    LLVMBuildBr(B(), by);
    to(by);
    LLVMValueRef left = load(x.i64, head(kLeft));
    store(sel(cmp(LLVMIntEQ, left, x.ci64(0)), left, LLVMBuildSub(B(), left, x.ci64(1), "")), head(kLeft));
    call(other, split ? std::vector{fired} : std::vector<LLVMValueRef>());
    LLVMBuildBr(B(), done);
    to(done);
    LLVMBuildRetVoid(B());
    LLVMValueRef f = end();
    out.made.push_back(f);
    return f;
  }
  bool fastStops = false;
  // Which groups the design's own clocks wake: what they are against what they were. `which`: 1 the
  // registers, 2 the logic, 3 both.
  LLVMValueRef edgesFunction() {
    slow = true, trial = true;
    siteOf.clear(), numSites = 0;
    std::map<uint32_t, std::vector<uint32_t>> none;
    std::swap(none, wires);   // everything from the registers: the shared logic may be behind
    for (const Clock& x1 : clocks)
      for (uint32_t u : d.drivers[x1.obj])
        if (x1.net) need(u, kShared);
    begin(name + "_edges", x.i64, {x.i64, x.i64, x.i32});
    places();
    LLVMValueRef which = LLVMGetParam(fn, 3), mask = cell(x.i32, x.ci32(0));
    Body mine;
    mine.where = InNet;
    for (const Clock& x1 : clocks) {
      LLVMBasicBlockRef look = block(), moved = block(), done = block();
      LLVMBuildCondBr(B(), nonzero(And(which, x.ci64(x1.net ? 2 : 1))), look, done);
      to(look);
      nets.clear(), evaluated.clear(), evaluating.clear();
      body = &mine;
      V v = readRef(x1.obj, 0, 0, 1);
      body = nullptr;
      LLVMValueRef now = LLVMBuildZExt(B(), v.a, x.i8, ""), was = load(x.i8, bytePtr(st, x1.last));
      if (v.b) now = Or(now, up(LLVMBuildZExt(B(), v.b, x.i8, ""), 1));
      LLVMBuildCondBr(B(), cmp(LLVMIntNE, now, was), moved, done);
      to(moved);
      store(now, bytePtr(st, x1.last));
      auto is = [&](LLVMValueRef p, uint64_t bit) { return cmp(LLVMIntEQ, p, LLVMConstInt(x.i8, bit, 0)); };
      LLVMValueRef both = And(cmp(LLVMIntUGE, now, LLVMConstInt(x.i8, 2, 0)), cmp(LLVMIntUGE, was, LLVMConstInt(x.i8, 2, 0)));   // Table 9-2: x to z is no edge
      LLVMValueRef rises = And(Or(is(was, 0), is(now, 1)), Not(both, 1)), falls = And(Or(is(was, 1), is(now, 0)), Not(both, 1));
      LLVMValueRef m = load(x.i32, mask);
      for (auto& [g, edge] : x1.senses) m = Or(m, sel(edge == 1 ? rises : edge == 2 ? falls : num(1, 1), x.ci32(1u << g), x.ci32(0)));
      store(m, mask);
      LLVMBuildBr(B(), done);
      to(done);
    }
    LLVMBuildRet(B(), LLVMBuildZExt(B(), load(x.i32, mask), x.i64, ""));
    std::swap(none, wires);
    LLVMValueRef f = end();
    out.made.push_back(f);
    return f;
  }
  // The inputs that are not what they were mark who reads them; and the start.
  LLVMValueRef wakeFunction(LLVMValueRef undo) {
    if (!split) return nullptr;
    std::map<uint32_t, uint32_t> seen;
    for (auto& [u, who] : inputReaders) seen[u] = more(8, 8);
    begin(name + "_wake", x.voidTy, {});
    LLVMBasicBlockRef fresh = block(), go = block();
    LLVMBuildCondBr(B(), cmp(LLVMIntNE, load(x.i64, bytePtr(st, kFresh)), x.ci64(0)), fresh, go);
    to(fresh);
    store(x.ci64(0), bytePtr(st, kFresh));
    call(undo);
    LLVMBuildBr(B(), go);
    to(go);
    for (auto& [u, who] : inputReaders) {
      LLVMValueRef i = x.ci64(u), now = load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, uni, &i, 1, "")), p = bytePtr(st, seen[u]);
      LLVMBasicBlockRef then = block(), done = block();
      LLVMBuildCondBr(B(), cmp(LLVMIntNE, now, load(x.i64, p)), then, done);
      to(then);
      store(now, p);
      mark(who);
      LLVMBuildBr(B(), done);
      to(done);
    }
    LLVMBuildRetVoid(B());
    LLVMValueRef f = end();
    out.made.push_back(f);
    return f;
  }
  // The groups the design's own clocks wake after `fired` ran, and those they wake.
  void chain(LLVMValueRef edges, LLVMValueRef tick, LLVMValueRef fired) {
    if (clocks.empty() || !influences) return;
    LLVMBasicBlockRef look = block(), more1 = block(), done = block();
    LLVMValueRef m = cell(x.i32, nullptr);
    LLVMBuildCondBr(B(), nonzero(And(fired, x.ci32(influences))), look, done);
    to(look);
    LLVMValueRef woken = LLVMBuildTrunc(B(), call(edges, {x.ci64(1), x.ci64(3), x.ci32(0)}), x.i32, "");
    store(woken, m);
    LLVMBuildCondBr(B(), nonzero(woken), more1, done);
    to(more1);
    call(tick, {load(x.i32, m)});
    LLVMBuildCondBr(B(), nonzero(And(load(x.i32, m), x.ci32(influences))), look, done);
    to(done);
  }
  // `cycles` cycles of the groups `fired`. `alone`: nothing else is to happen meanwhile, so the
  // groups that the design's own clocks wake run too.
  LLVMValueRef runFunction(const std::string& suffix, bool alone, LLVMValueRef wake, LLVMValueRef tick, LLVMValueRef edges) {
    begin(name + suffix, x.i64, {x.i64, x.i64, x.i32});
    LLVMValueRef cycles = LLVMGetParam(fn, 3), fired = LLVMGetParam(fn, 4), n = cell(x.i64, x.ci64(0));
    if (wake) call(wake);
    LLVMBasicBlockRef loop = block("cycle"), done = block("done");
    LLVMBuildBr(B(), loop);
    to(loop);
    call(tick, {fired});
    if (alone) chain(edges, tick, fired);
    LLVMValueRef n1 = LLVMBuildAdd(B(), load(x.i64, n), x.ci64(1), "");
    store(n1, n);
    LLVMBuildCondBr(B(), cmp(LLVMIntULT, n1, cycles), loop, done);
    to(done);
    LLVMBuildRet(B(), cycles);
    LLVMValueRef f = end();
    out.made.push_back(f);
    return f;
  }
  // One cycle of the groups `fired`, and of those that they wake; the inputs are what they were.
  LLVMValueRef stepOf(LLVMValueRef tick, LLVMValueRef edges) {
    if (clocks.empty() || !influences) return tick;
    begin(name + "_chain", x.voidTy, {x.i32});
    LLVMValueRef fired = LLVMGetParam(fn, 2);
    call(tick, {fired});
    chain(edges, tick, fired);
    LLVMBuildRetVoid(B());
    LLVMValueRef f = end();
    out.made.push_back(f);
    return f;
  }
  // Whole periods of a clock (vd_steps): each step gives it a value, which wakes groups.
  LLVMValueRef windowFunction(LLVMValueRef wake, LLVMValueRef tick, LLVMValueRef edges) {
    begin(name + "_window", x.voidTy, {x.ptr});
    LLVMValueRef w = LLVMGetParam(fn, 2);
    auto field = [&](LLVMTypeRef t, size_t at) { return load(t, bytePtr(w, at)); };
    LLVMValueRef cycles = field(x.i64, offsetof(vd_steps, cycles)), steps = field(x.i64, offsetof(vd_steps, steps)), firedAt = field(x.ptr, offsetof(vd_steps, fired)),
                 values = field(x.ptr, offsetof(vd_steps, values));
    LLVMValueRef at1[] = {field(x.i64, offsetof(vd_steps, run)), field(x.i64, offsetof(vd_steps, net))};
    LLVMValueRef run1 = LLVMBuildInBoundsGEP2(B(), x.i64, uni, &at1[0], 1, ""), net = LLVMBuildInBoundsGEP2(B(), x.i64, uni, &at1[1], 1, "");
    LLVMValueRef n = cell(x.i64, x.ci64(0)), s = cell(x.i64, nullptr);
    bool outside = false;
    for (const Clock& x1 : clocks) outside = outside || (x1.net && x1.outside);
    if (wake) call(wake);
    LLVMBasicBlockRef cycle1 = block("cycle"), step = block("step"), go = block(), next1 = block(), last = block(), done = block("done");
    LLVMBuildBr(B(), cycle1);
    to(cycle1);
    store(x.ci64(0), s);
    LLVMBuildBr(B(), step);
    to(step);
    LLVMValueRef i = load(x.i64, s), v = load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, values, &i, 1, ""));
    store(v, run1), store(v, net);
    if (wake) call(wake);
    LLVMValueRef fired = load(x.i32, LLVMBuildInBoundsGEP2(B(), x.i32, firedAt, &i, 1, ""));
    if (outside) fired = Or(fired, LLVMBuildTrunc(B(), call(edges, {x.ci64(1), x.ci64(2), x.ci32(0)}), x.i32, ""));
    LLVMBuildCondBr(B(), nonzero(fired), go, next1);
    to(go);
    call(tick, {fired});
    chain(edges, tick, fired);
    LLVMBuildBr(B(), next1);
    to(next1);
    LLVMValueRef i1 = LLVMBuildAdd(B(), load(x.i64, s), x.ci64(1), "");
    store(i1, s);
    LLVMBuildCondBr(B(), cmp(LLVMIntULT, i1, steps), step, last);
    to(last);
    LLVMValueRef n1 = LLVMBuildAdd(B(), load(x.i64, n), x.ci64(1), "");
    store(n1, n);
    LLVMBuildCondBr(B(), cmp(LLVMIntULT, n1, cycles), cycle1, done);
    to(done);
    LLVMBuildRetVoid(B());
    LLVMValueRef f = end();
    out.made.push_back(f);
    return f;
  }
  // Nets that others read (Shape::outs), when somebody looks.
  LLVMValueRef viewFunction(uint32_t part) {
    slow = true, trial = true, inView = true;
    siteOf.clear(), numSites = 0;
    std::map<uint32_t, std::vector<uint32_t>> none;
    std::swap(none, wires);
    std::vector<const Field*> mine;
    for (const Field& f : out.fields)
      if (f.kind == vd_field::Out && f.row == part) mine.push_back(&f);
    for (const Field* f : mine)
      for (uint32_t u : d.drivers[c.refs[f->ref].obj])
        if (c.drives(u, c.refs[f->ref].obj, c.refs[f->ref].elem, 0, f->width)) need(u, kShared);
    begin(std::format("{}_view_{}", name, part), x.i64, {x.i64, x.i64, x.i32});
    places();
    // While no register has an unknown bit: without their planes, unless one comes from elsewhere.
    LLVMBasicBlockRef quick = block("quick"), full1 = block("full"), good = block("good");
    LLVMBuildCondBr(B(), cmp(LLVMIntEQ, load(x.i64, bytePtr(st, kUnknown)), x.ci64(0)), quick, full1);
    to(quick);
    slow = false;
    bail = cell(x.i1, num(1, 0));
    LLVMValueRef bad = nullptr;
    std::vector<V> vs;
    for (const Field* f : mine) {
      vs.push_back(netBits(c.refs[f->ref].obj, c.refs[f->ref].elem, 0, f->width));
      bad = Or(bad, vs.back().u);
    }
    bad = Or(bad, load(x.i1, bail));
    slow = true, bail = nullptr;
    LLVMBuildCondBr(B(), bad, full1, good);
    to(good);
    for (size_t i = 0; i < mine.size(); ++i) {
      storeCell(vs[i].a, bytePtr(st, mine[i]->offset), mine[i]->width);
      storeCell(num(mine[i]->width, 0), bytePtr(st, mine[i][1].offset), mine[i]->width);
    }
    LLVMBuildRet(B(), x.ci64(1));
    to(full1);
    nets.clear(), evaluated.clear(), evaluating.clear();
    for (const Field* f : mine) {
      const Ref& r = c.refs[f->ref];
      V v = netBits(r.obj, r.elem, 0, f->width);
      storeCell(v.a, bytePtr(st, f->offset), f->width);
      storeCell(v.b ? v.b : num(f->width, 0), bytePtr(st, f[1].offset), f->width);
    }
    LLVMBuildRet(B(), x.ci64(1));
    std::swap(none, wires);
    inView = false;
    LLVMValueRef f = end();
    x.attr(f, LLVMAttributeFunctionIndex, "optsize");
    out.made.push_back(f);
    return f;
  }

  FlowKernel make(const std::string& prefix) {
    name = prefix;
    findClocks();
    cut();
    layout();
    auto compile = [&](Part& p, uint32_t i, bool isSlow) {
      if (i < numLogic) return logicFunction(p, i, isSlow);
      if (!split) {
        late.assign(regs.size(), 0);
        partFunction(p, i, isSlow, true);
        LLVMDeleteFunction(out.made.back());
        out.made.pop_back();
      } else {
        late.assign(regs.size(), 0);
      }
      LLVMValueRef f = partFunction(p, i, isSlow, false);
      return f;
    };
    for (uint32_t i = 0; i < parts.size(); ++i) parts[i].fast = compile(parts[i], i, false), fastStops = fastStops || stops;
    for (uint32_t i = 0; i < parts.size(); ++i) parts[i].slow = compile(parts[i], i, true);
    LLVMValueRef fast = parts.back().fast, other = parts.back().slow, undo = nullptr;
    if (split) {
      findReaders();
      finishLogic();
      undo = undoFunction();
      fast = stepFunction(false, undo), other = stepFunction(true, undo);
    } else {
      other = wrapSlow(other);
    }
    LLVMValueRef tick = tickFunction(fast, other), edges = clocks.empty() ? nullptr : edgesFunction(), wake = wakeFunction(undo);
    out.run = runFunction("", true, wake, tick, edges);
    out.single = clocks.empty() ? out.run : runFunction("_single", false, wake, tick, edges);
    out.window = windowFunction(wake, tick, edges);
    out.edges = edges;
    for (uint32_t p = 0; p < numViews(); ++p) out.views.push_back(viewFunction(p));
    out.bytes = static_cast<uint32_t>((stateEnd + 63) / 64 * 64);
    out.parts = static_cast<uint32_t>(parts.size()), out.logic = numLogic;
    for (const Clock& x1 : clocks) out.clockNets = out.clockNets || x1.net;
    out.wake = wake, out.tick = tick, out.step = stepOf(tick, edges);
    return std::move(out);
  }
  // The slow version of a component in one part says itself what it left unknown.
  LLVMValueRef wrapSlow(LLVMValueRef f) {
    begin(name + "_rest", x.voidTy, {});
    call(f);
    lookForUnknown();
    LLVMBuildRetVoid(B());
    LLVMValueRef g = end();
    x.attr(g, LLVMAttributeFunctionIndex, "noinline");
    out.made.push_back(g);
    return g;
  }
};

}  // namespace

FlowKernel emitFlow(Unit& x, Design& d, const Shape& c, Uniforms& uniforms, const std::string& name) {
  Flow f(x, d, c, uniforms);
  try {
    return f.make(name);
  } catch (const Refuse&) {
    if (f.fn) LLVMDeleteFunction(f.fn);
    for (size_t i = f.out.made.size(); i-- > 0;) LLVMDeleteFunction(f.out.made[i]);
    throw;
  }
}

}  // namespace vams::be::cyc
