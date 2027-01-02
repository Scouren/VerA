// While every component is in its kernel (CycleRun::hide): what a bench's thread does between two
// waits, without events.
//
// Cells on demand: vals is behind, and a cell that somebody reads is brought up to date first,
// from the component's tile or by evaluating the logic behind it (`touch`). The third time a cell
// is asked for, the way to it is written down (`Recipe`): which places of the tiles to load and
// which compiled expressions to call, in order.
//
// The quiet stretch: the thread is all there is until `quietUntil_`. A delay then moves `now`, a
// write of a clock leaves its groups in `direct_`, and the next delay runs them
// (`quickCycle`): the queue hears of it when somebody schedules something (`endQuiet`).
#include <algorithm>
#include <cstring>
#include <set>
#include <unordered_set>
#include <utility>

#include "vams/dig/kernel.h"

namespace vams::dig {
namespace {

uint64_t load64(const uint8_t* p) {
  uint64_t v;
  std::memcpy(&v, p, 8);
  return v;
}

}  // namespace

// Where a cell of a component's variable lies.
Kernel::CycleRun::Cell Kernel::cellPlace(uint32_t obj, uint32_t elem) const {
  const CycleRun::Place& p = cycle.place[obj];
  const vd_component& c = program->components[p.comp];
  const uint8_t* tile = cycle.state + cycle.comps[p.comp].at + size_t(p.lane / c.tileLanes) * c.tileBytes;
  const uint32_t lane = p.lane % c.tileLanes;
  const vd_field* f = c.fields + p.field;
  uint32_t row = elem;
  CycleRun::Cell r;
  if (f->kind == vd_field::Bits) {
    while (f->objs[size_t(p.lane) * f->depth + r.shift] != obj) ++r.shift;
    row = 0;
  } else if (f->depth == 1 &&
             objects[obj].count >
                 1) {  // an array is one field of `depth` words, or a field per element, which lie together
    const uint32_t slot = staticSlot_[obj] + elem;
    const vd_field* end = c.fields + c.numFields;
    while (f != end && (f->kind != vd_field::Reg || f->slots[p.lane] != slot)) ++f;
    if (f == end) return r;  // no process writes it, or reads it: it has no place, and vals is right
    row = 0;
  }
  const uint32_t shift = r.shift;
  r = elementAt(tile, *f, c.tileLanes, row, lane);
  if (f->kind == vd_field::Bits) r.shift += shift, r.mask = 1;
  if (f->kind == vd_field::Memory || c.flow) r.unknown = elementAt(tile, f[1], c.tileLanes, row, lane).at;
  return r;
}
Kernel::CycleRun::Cell Kernel::elementAt(const uint8_t* tile, const vd_field& f, uint32_t lanes, uint32_t row,
                                         uint32_t lane) {
  CycleRun::Cell r;
  r.at = f.bytes ? tile + f.offset + (size_t(row) * lanes + lane) * f.bytes : tile + f.offset + lane / 8;
  r.shift = f.bytes ? 0 : lane % 8;
  r.mask = f.bytes ? lowBits(f.bytes * 8) : 1;
  return r;
}
Kernel::CycleRun::Cell Kernel::outPlace(const CycleRun::Net& n) const {
  const vd_component& c = program->components[n.comp];
  const vd_field* f = c.fields + n.field;
  const uint8_t* tile = cycle.state + cycle.comps[n.comp].at + size_t(n.lane / c.tileLanes) * c.tileBytes;
  CycleRun::Cell r = elementAt(tile, *f, c.tileLanes, 0, n.lane % c.tileLanes);
  if (n.field + 1 < c.numFields && f[1].kind == vd_field::OutX)
    r.unknown = elementAt(tile, f[1], c.tileLanes, 0, n.lane % c.tileLanes).at;
  return r;
}
// The nets of the view that `n` is in, for its tile, as the state is now.
void Kernel::view(const CycleRun::Net& n) {
  if (std::exchange(cycle.viewed[n.viewed], cycle.epoch) == cycle.epoch) return;
  const vd_component& c = program->components[n.comp];
  if (c.needs) return viewBehind(n);
  const CycleRun::Component& x = cycle.comps[n.comp];
  c.views[c.fields[n.field].depth][x.unknown](cycle.state + x.at + size_t(n.lane / c.tileLanes) * c.tileBytes,
                                              cycle.uniforms, 1, 1, 0);
}
// ... of a `flow`, which has one tile: what it needs first.
void Kernel::viewBehind(const CycleRun::Net& n) {
  const vd_component& c = program->components[n.comp];
  const CycleRun::Component& x = cycle.comps[n.comp];
  const uint32_t number = c.fields[n.field].depth;
  auto run = [&](uint32_t v) {
    c.views[v][x.unknown](cycle.state + x.at, cycle.uniforms, 1, 1, 0);
  };
  eachNeeded(
      c, number,
      [&](uint32_t v) { return std::exchange(cycle.viewed[n.viewed + v - number], cycle.epoch) != cycle.epoch; }, run);
  run(number);
}

// ---- which logic is behind a net ----
// Per object, and per cell, the units that drive it: made when the first net is asked for.
void Kernel::findDrivers() {
  auto rows = [&](Rows<uint32_t>& r, size_t n, auto&& each) {  // in the order of the sweep, each unit once
    std::vector<std::pair<uint32_t, uint32_t>> found;          // (row, unit)
    std::vector<uint32_t> at(n, kNone32);                      // the last unit of a row, then where its next one goes
    r.start.assign(n + 1, 0);
    for (uint32_t u = plan.queuedUnits; u < plan.units.size(); ++u)
      if (plan.units[u].id != kNone32)
        each(u, [&](uint32_t row) {
          if (std::exchange(at[row], u) != u) found.emplace_back(row, u), ++r.start[row + 1];
        });
    for (size_t i = 0; i < n; ++i) at[i] = r.start[i], r.start[i + 1] += r.start[i];
    r.list.resize(found.size());
    for (const auto& [row, u] : found) r.list[at[row]++] = u;
  };
  rows(cycle.driven, objects.size(),
       [&](uint32_t u, auto&& put) { eachDriven(u, [&](uint32_t o, uint32_t) { put(o); }); });
  rows(cycle.cellUnits, vals.size(), [&](uint32_t u, auto&& put) {
    eachDriven(u, [&](uint32_t o, uint32_t e) {
      if (staticSlot_[o] == kNone32) return;
      for (uint32_t i = e == kNone32 ? 0 : e, n = e == kNone32 ? objects[o].count : e + 1; i < n; ++i)
        put(staticSlot_[o] + i);
    });
  });
  cycle.seen.assign(objects.size(), 0);
  cycle.low.assign(objects.size(), 0);
  cycle.nets.start.assign(1, 0), cycle.units.start.assign(1, 0);
}

// The nets of the sweep by their dependence on one another (Tarjan's components, without
// recursion): a net alone is evaluated from what it reads; nets in a knot together. Found for
// a net, and all it depends on, when it is first asked for.
void Kernel::tieKnots(uint32_t root) {
  CycleRun& c = cycle;
  if (c.driven.start.empty()) findDrivers();
  struct Node {
    uint32_t net;
    size_t at = 0;
    std::vector<uint32_t> reads;  // the nets its logic reads
  };
  std::vector<Node> path;
  std::vector<uint32_t> stack, objs;
  auto enter = [&](uint32_t o) {
    Node n{o, 0, {}};
    for (const uint32_t *u = c.driven.begin(o), *e = c.driven.end(o); u != e; ++u) {
      objs.clear();
      const Plan::Unit& un = plan.units[*u];
      if (un.proc) {
        for (const std::vector<uint32_t>& ds : eventControls[codes[processes[un.id].first].ins[0].a].deps)
          objs.insert(objs.end(), ds.begin(), ds.end());
      } else {
        collectReads(assigns[un.id].expr, objs);
      }
      for (uint32_t r : objs)
        if (c.derived[rep(r)] == 2) n.reads.push_back(rep(r));
    }
    c.seen[o] = c.low[o] = ++c.seenCount;
    stack.push_back(o);
    path.push_back(std::move(n));
  };
  enter(root);
  while (!path.empty()) {
    Node& n = path.back();
    if (n.at < n.reads.size()) {
      const uint32_t r = n.reads[n.at++];
      if (!c.seen[r])
        enter(r);
      else if (c.knot[r] == kNone32)
        c.low[n.net] = std::min(c.low[n.net], c.seen[r]);  // on the stack
      continue;
    }
    const uint32_t o = n.net;
    path.pop_back();
    if (!path.empty()) c.low[path.back().net] = std::min(c.low[path.back().net], c.low[o]);
    if (c.low[o] != c.seen[o]) continue;
    const uint32_t number = static_cast<uint32_t>(c.nets.start.size() - 1);
    objs.clear();
    for (uint32_t m = kNone32; m != o;) {
      m = stack.back();
      stack.pop_back();
      c.knot[m] = number;
      c.nets.list.push_back(m);
      objs.insert(objs.end(), c.driven.begin(m), c.driven.end(m));
    }
    std::sort(objs.begin(), objs.end());
    objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
    c.units.list.insert(c.units.list.end(), objs.begin(), objs.end());
    c.nets.start.push_back(static_cast<uint32_t>(c.nets.list.size()));
    c.units.start.push_back(static_cast<uint32_t>(c.units.list.size()));
  }
}

// ---- while every component is in: cells on demand ----
// Object `obj` of a component, or a net of the sweep, in vals: from its tile, or computed now, from
// what its logic reads (which is touched in turn). The logic is what it was when it last settled:
// what the running thread has written since is put back meanwhile (`before`).
void Kernel::touch(uint32_t obj, uint32_t elem) {
  if (obj >= cycle.derived.size() || !cycle.derived[obj]) return;
  const uint32_t slot = staticSlot_[obj] + elem;
  uint32_t& at = cycle.touched[slot];
  if (at == cycle.epoch) return;
  if (cycle.dry) {  // Kernel::sayOnly: the logic goes by what was there before the process's writes, and its own stay:
                    // it is of this epoch
    cycle.dry = false;
    for (size_t i = cycle.dryWrites.size(); i-- > 0;)
      std::swap(vals[cycle.dryWrites[i].slot], cycle.dryWrites[i].value);
    touch(obj, elem);
    for (CycleRun::Written& w : cycle.dryWrites) std::swap(vals[w.slot], w.value);
    cycle.dry = true;
    return;
  }
  at = cycle.epoch;
  const Whole whole{finished};
  if (cycle.before.empty() && !cycle.touching && !cycle.netLater && !cycle.blind) {
    uint32_t& recipe = cycle.recipeOf[slot];
    if (recipe < 2)
      ++recipe;
    else if (recipe == 2)
      recipe = makeRecipe(obj, elem);  // the third time
    if (recipe > 3) return runRecipe(recipe - 4);
  }
  uint32_t out = cycle.netLater
                     ? 0
                     : cycle.outOf[slot];  // (netLater: the kernels do not have the inputs that the logic goes by yet)
  if (out && cycle.comps[cycle.outs[out - 1].comp].blind) out = 0;
  if (cycle.derived[obj] == 1 || out) {
    if (out) view(cycle.outs[out - 1]);
    const CycleRun::Cell c = out ? outPlace(cycle.outs[out - 1]) : cellPlace(obj, elem);
    if (!c.at) return;
    LogicVec& cell = vals[slot];
    if (!cell.isInline()) {  // whole words
      std::memcpy(cell.a(), c.at, 8 * size_t(cell.words()));
      std::memcpy(cell.b(), c.unknown, 8 * size_t(cell.words()));
      return;
    }
    cell.a()[0] = load64(c.at) >> c.shift & c.mask;
    cell.b()[0] = c.unknown ? load64(c.unknown) >> c.shift & c.mask : 0;
    return;
  }
  const bool outer = !std::exchange(cycle.touching, true);
  if (outer)
    for (CycleRun::Before& b : cycle.before) std::swap(vals[b.slot], b.value);
  std::vector<std::shared_ptr<Frame>>* savedFrames = curFrames;
  const uint32_t savedScope = curScope;
  if (cycle.knot[obj] == kNone32) tieKnots(obj);
  const uint32_t knot = cycle.knot[obj];
  const bool alone = aloneIn(knot, obj);
  if (!alone)
    for (const uint32_t *o = cycle.nets.begin(knot), *e = cycle.nets.end(knot); o != e; ++o)
      for (uint32_t i = 0; i < objects[*o].count; ++i) cycle.touched[staticSlot_[*o] + i] = cycle.epoch;
  if (!alone && !cycle.held.empty())  // latches: what they were, before any of the others looks
    for (size_t i = cycle.nets.start[knot], e = cycle.nets.start[knot + 1]; i < e; ++i)
      if (cycle.held.contains(cycle.nets.list[i])) loadHeld(cycle.nets.list[i]);
  if (alone)
    for (const uint32_t *u = cycle.cellUnits.begin(slot), *e = cycle.cellUnits.end(slot); u != e; ++u)
      touchUnit(*u, obj, elem);
  else
    for (size_t i = cycle.units.start[knot], e = cycle.units.start[knot + 1]; i < e; ++i)
      touchUnit(cycle.units.list[i], kNone32, 0);  // (which may tie more knots: the list moves)
  curFrames = savedFrames, curScope = savedScope;
  if (!outer) return;
  for (CycleRun::Before& b : cycle.before) std::swap(vals[b.slot], b.value);
  cycle.touching = false;
}

// Whether a cell of net `obj` can be evaluated by itself: no other net hangs together with it, and of an array the
// units that drive it are assignments (an `always` block writes all its elements at once).
bool Kernel::aloneIn(uint32_t knot, uint32_t obj) const {
  const uint32_t *u = cycle.units.begin(knot), *e = cycle.units.end(knot);
  return cycle.nets.end(knot) - cycle.nets.begin(knot) == 1 &&
         (objects[obj].count == 1 || (e - u > 1 && std::none_of(u, e, [&](uint32_t i) { return plan.units[i].proc; })));
}

void Kernel::touchUnit(uint32_t unit, uint32_t obj, uint32_t elem) {
  const Plan::Unit& u = plan.units[unit];
  if (u.proc) {
    Thread& th = *planRun.thread;
    const uint32_t code = th.code, pc = th.pc, tid = th.tid;
    const ThreadState state = th.state;
    // All that the block writes is made by this run of it: a read of its own variables on the way must not run it once
    // more, in the middle.
    eachDriven(unit, [&](uint32_t o, uint32_t e) {
      if (staticSlot_[o] == kNone32 ||
          (e == kNone32 && objects[o].count > 1 && cycle.driven.end(o) - cycle.driven.begin(o) > 1))
        return;
      for (uint32_t i = e == kNone32 ? 0 : e, n = e == kNone32 ? objects[o].count : e + 1; i < n; ++i)
        cycle.touched[staticSlot_[o] + i] = cycle.epoch;
    });
    const Wanted how = whenWanted(unit);
    if (how == Wanted::Leave) return;
    if (how == Wanted::Recall)
      return eachDriven(unit, [&](uint32_t o, uint32_t) {
        if (cycle.held.contains(o)) loadHeld(o);
      });
    if (!cycle.held.empty())
      for (const Instr& in : codes[processes[u.id].first].ins)
        if (in.op == SOp::Assign && lvals[in.a].obj != kNone32 && cycle.held.contains(rep(lvals[in.a].obj)))
          loadHeld(rep(lvals[in.a].obj));
    runBody(processes[u.id].first, true);
    th.code = code, th.pc = pc, th.tid = tid, th.state = state;
    return;
  }
  const ContAssign& a = assigns[u.id];
  curScope = a.scope;
  curFrames = nullptr;
  const LogicVec v = evalVec(a.expr);  // reads through objVal
  bool narrow = lvals[a.lval].width <= 64;
  for (uint32_t d : a.drivers) narrow = narrow && objects[rep(drivers[d].obj)].width <= 64;
  if (!narrow) return driveWide(a, v, obj, elem, false);
  const uint64_t va = v.a()[0], vb = v.b()[0];
  uint32_t pos = lvals[a.lval].width;
  for (uint32_t d : a.drivers) {
    const Driver& dr = drivers[d];
    pos -= dr.width;
    if (obj != kNone32 && (rep(dr.obj) != obj || dr.elem != elem)) continue;
    const uint64_t m = dr.width >= 64 ? ~uint64_t(0) : (uint64_t(1) << dr.width) - 1;
    LogicVec& cur = vals[staticSlot_[rep(dr.obj)] + dr.elem];
    cur.a()[0] = (cur.a()[0] & ~(m << dr.lo)) | ((va >> pos & m) << dr.lo);
    cur.b()[0] = (cur.b()[0] & ~(m << dr.lo)) | ((vb >> pos & m) << dr.lo);
  }
}

// The steps that bring a cell up to date, or 3: too many, or something only `touch` can do.
uint32_t Kernel::makeRecipe(uint32_t obj, uint32_t elem) {
  constexpr size_t kMost = 8192;
  using Step = CycleRun::Step;
  std::vector<Step> steps;
  std::unordered_set<uint32_t> seen;
  bool good = true;
  auto reads = [&](auto&& self, uint32_t expr, auto&& cell) -> void {  // the cells an expression reads
    const Expr& e = exprs[expr];
    auto list = [&](uint32_t from) {
      for (uint32_t i = 0; i < extra[from]; ++i) self(self, extra[from + 1 + i], cell);
    };
    switch (e.op) {
      case EOp::Const: return;
      case EOp::Read: return cell(rep(e.a), 0);
      case EOp::ReadElem: {
        const uint32_t o = rep(e.a);
        bool constant = true;
        for (uint32_t i = 0; i < extra[e.b]; ++i) constant = constant && exprs[extra[e.b + 1 + i]].op == EOp::Const;
        list(e.b);
        if (uint32_t at; constant) {
          if (elemIndex(objects[o], e.b, at)) cell(o, at);
          return;
        }
        if (!cycle.derived[o]) return;
        Step s;
        s.kind = Step::Pick;
        s.id = o;
        s.expr = e.b;
        // one dimension, indexed by a whole variable: no expression to evaluate
        uint32_t ix = extra[e.b + 1];
        while (exprs[ix].op == EOp::Resize && !exprs[ix].isSigned() && exprs[ix].width >= exprs[exprs[ix].a].width)
          ix = exprs[ix].a;
        if (const Expr& v = exprs[ix]; extra[e.b] == 1 && v.op == EOp::Read && !v.isSigned() && v.width < 64 &&
                                       objects[rep(v.a)].width == v.width && staticSlot_[rep(v.a)] != kNone32)
          s.cell = vals[staticSlot_[rep(v.a)]].a();
        steps.push_back(s);
        return;
      }
      case EOp::Concat:
      case EOp::Resolve: return list(e.a);
      case EOp::Repl: return self(self, e.b, cell);
      case EOp::BitSel:
      case EOp::IdxPartSel: self(self, e.a, cell), self(self, e.b, cell); return;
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
      case EOp::Resize: return self(self, e.a, cell);
      case EOp::Cond: self(self, e.a, cell), self(self, e.b, cell), self(self, e.c, cell); return;
      case EOp::Add:
      case EOp::Sub:
      case EOp::Mul:
      case EOp::Div:
      case EOp::Mod:
      case EOp::BitAnd:
      case EOp::BitOr:
      case EOp::BitXor:
      case EOp::BitXnor:
      case EOp::LogAnd:
      case EOp::LogOr:
      case EOp::Eq:
      case EOp::Ne:
      case EOp::CaseEq:
      case EOp::CaseNe:
      case EOp::Lt:
      case EOp::Le:
      case EOp::Gt:
      case EOp::Ge:
      case EOp::Shl:
      case EOp::Shr:
      case EOp::AShl:
      case EOp::AShr: self(self, e.a, cell), self(self, e.b, cell); return;
      default: good = false;
    }
  };
  auto need = [&](auto&& self, uint32_t o, uint32_t at) -> void {
    if (!good || !cycle.derived[o]) return;
    const uint32_t slot = staticSlot_[o] + at;
    if (!seen.insert(slot).second) return;
    good = steps.size() < kMost && vals[slot].isInline();
    if (!good) return;
    Step s;
    s.slot = slot;
    s.cell = vals[slot].a();
    const uint32_t out = cycle.outOf[slot];
    if (cycle.derived[o] == 1 || out) {
      if (out) {
        s.kind = Step::View;
        s.id = out - 1;
        steps.push_back(s);
      }
      const CycleRun::Cell c = out ? outPlace(cycle.outs[out - 1]) : cellPlace(o, at);
      if (!c.at) return;
      s.kind = Step::Load;
      s.from = c.at;
      s.plane = c.unknown;
      s.pos = c.shift;
      s.mask = c.mask;
      steps.push_back(s);
      return;
    }
    if (cycle.knot[o] == kNone32) tieKnots(o);
    const uint32_t knot = cycle.knot[o];
    const bool alone = aloneIn(knot, o);
    if (!alone)
      for (const uint32_t *n = cycle.nets.begin(knot), *e = cycle.nets.end(knot); n != e; ++n)
        for (uint32_t i = 0; i < objects[*n].count; ++i) seen.insert(staticSlot_[*n] + i);
    auto held = [&](uint32_t net) {
      auto it = cycle.held.find(net);
      if (it == cycle.held.end()) return;
      const auto [comp, field] = it->second[0];
      const vd_field* f = program->components[comp].fields + field;
      const uint8_t* at0 = cycle.state + cycle.comps[comp].at;
      good = good && it->second.size() == 1 && f->width == objects[net].width && objects[net].count == 1;
      s = Step();
      s.slot = staticSlot_[net], s.cell = vals[s.slot].a();
      s.kind = Step::Load;
      s.from = at0 + f->offset, s.plane = at0 + f[1].offset;
      s.pos = 0, s.mask = lowBits(f->bytes * 8);
      good = good && vals[s.slot].isInline();
      steps.push_back(s);
    };
    if (!alone)
      for (const uint32_t *n = cycle.nets.begin(knot), *e = cycle.nets.end(knot); n != e; ++n) held(*n);
    const Rows<uint32_t>& from = alone ? cycle.cellUnits : cycle.units;
    const uint32_t row = alone ? slot : knot;
    auto cell = [&](uint32_t obj2, uint32_t at2) {
      self(self, obj2, at2);
    };
    for (size_t i = from.start[row], e = from.start[row + 1]; i < e && good;
         ++i) {  // (what it reads may tie more knots: the list moves)
      const Plan::Unit& un = plan.units[from.list[i]];
      if (un.proc) {
        const Wanted how = whenWanted(from.list[i]);  // (as in touchUnit)
        if (how == Wanted::Leave) continue;
        std::set<uint32_t> outs;  // (it may keep more than the one that is asked for)
        eachDriven(from.list[i], [&](uint32_t out1, uint32_t) { outs.insert(out1); });
        if (how == Wanted::Recall) {
          for (uint32_t net : outs) held(net);
          continue;
        }
        const uint32_t code = processes[un.id].first;
        good = program && code < program->numCodes && program->codes[code];
        for (const std::vector<uint32_t>& ds : eventControls[codes[code].ins[0].a].deps)
          for (uint32_t r : ds) {
            if (!cycle.derived[rep(r)]) continue;
            good = good && objects[rep(r)].count == 1;
            if (good) cell(rep(r), 0);
          }
        for (uint32_t net : outs) held(net);
        s = Step();
        s.kind = Step::Run;
        s.id = code;
        steps.push_back(s);
        continue;
      }
      const ContAssign& a = assigns[un.id];
      reads(reads, a.expr, cell);
      good = good && a.expr < program->numExprs && program->exprs[a.expr];
      if (!good) return;
      s = Step();
      s.kind = Step::Eval;
      s.id = a.scope;
      s.expr = a.expr;
      s.fn = program->exprs[a.expr];
      steps.push_back(s);
      uint32_t pos = lvals[a.lval].width;
      for (uint32_t d : a.drivers) {
        const Driver& dr = drivers[d];
        pos -= dr.width;
        if (alone && (rep(dr.obj) != o || dr.elem != at)) continue;
        s = Step();
        s.kind = Step::Store;
        s.slot = staticSlot_[rep(dr.obj)] + dr.elem;
        good = good && vals[s.slot].isInline();  // (another net of the knot may be wide: touchUnit writes that)
        s.cell = vals[s.slot].a();
        s.pos = pos;
        s.lo = dr.lo;
        s.mask = lowBits(dr.width);
        steps.push_back(s);
      }
    }
  };
  need(need, obj, elem);
  if (!good) return 3;
  cycle.recipes.push_back(std::move(steps));
  return static_cast<uint32_t>(cycle.recipes.size() + 3);
}

void Kernel::runRecipe(uint32_t number) {
  using Step = CycleRun::Step;
  const uint32_t savedScope = curScope;
  uint64_t v[2] = {0, 0};
  const std::vector<Step>& steps = cycle.recipes[number];
  for (const Step *s = steps.data(), *e = s + steps.size(); s != e;
       ++s) {  // a nested touch may add recipes: this one's steps stay where they are
    switch (s->kind) {
      case Step::Load:
        s->cell[0] = load64(s->from) >> s->pos & s->mask;
        s->cell[1] = s->plane ? load64(s->plane) >> s->pos & s->mask : 0;
        break;
      case Step::View: view(cycle.outs[s->id]); break;
      case Step::Eval:
        hot.xid = s->expr;
        curScope = s->id;
        s->fn(&hot, v);
        break;
      case Step::Store:
        s->cell[0] = (s->cell[0] & ~(s->mask << s->lo)) | (v[0] >> s->pos & s->mask) << s->lo;
        s->cell[1] = (s->cell[1] & ~(s->mask << s->lo)) | (v[1] >> s->pos & s->mask) << s->lo;
        break;
      case Step::Pick: {
        uint32_t elem = 0;
        if (s->cell) {
          const elab::Dim& d = objects[s->id].dims[0];
          const int64_t i = static_cast<int64_t>(s->cell[0]);
          if (s->cell[1] || i < std::min(d.left, d.right) || i > std::max(d.left, d.right)) break;
          elem = static_cast<uint32_t>(d.left >= d.right ? d.left - i : i - d.left);
        } else if (!elemIndex(objects[s->id], s->expr, elem)) {
          break;
        }
        touch(s->id, elem);
        break;
      }
      case Step::Run: {
        std::vector<std::shared_ptr<Frame>>* savedFrames = curFrames;
        const Thread& th = *planRun.thread;
        const uint32_t code = th.code, pc = th.pc, tid = th.tid;
        const ThreadState state = th.state;
        cycle.touching = true;                             // its writes tell nobody
        const uint32_t lazy = std::exchange(hot.lazy, 0);  // what it reads is there
        runBody(s->id);
        hot.lazy = lazy;
        cycle.touching = false;
        Thread& back = *planRun.thread;
        back.code = code, back.pc = pc, back.tid = tid, back.state = state;
        curFrames = savedFrames;
        break;
      }
    }
  }
  curScope = savedScope;
}

// Something that the logic reads is about to change.
void Kernel::keepForLogic(uint32_t obj, uint32_t elem) {
  if (cycle.dry) return void(cycle.dryWrites.push_back({staticSlot_[obj] + elem, vals[staticSlot_[obj] + elem]}));
  if (cycle.touching || !plan.goesBy(obj)) return;
  const uint32_t slot = staticSlot_[obj] + elem;
  for (const CycleRun::Before& b : cycle.before)
    if (b.slot == slot) {
      if (plan.names(obj)) leaveAll();
      return;
    }
  cycle.before.push_back({obj, elem, slot, vals[slot]});
}

// Something else is scheduled after what the running thread woke: events after all, in their order.
void Kernel::flushDirect() {
  std::vector<uint32_t> woken;
  woken.swap(direct_);
  for (uint32_t g : woken)
    if (g == kNone32)
      sched.schedule(now, {.kind = Event::Sweep});
    else
      sched.schedule(now, {.kind = Event::RunGroup, .a = g});
}

// The thread has stopped, and nothing but what it woke is waiting.
void Kernel::runDirect() {
  if (settled_) {
    if (settledStep()) return;
    leaveAll();
  }
  std::vector<uint32_t> woken;
  woken.swap(direct_);
  if (plan.late)
    std::ranges::stable_partition(
        woken, [&](uint32_t g) { return g != kNone32 && !plan.groups[g].derived; });  // the sweep last
  for (size_t i = 0; i < woken.size() && !finished; ++i) {  // the logic may wake more: the clocks it makes
    const uint32_t g = woken[i];
    if (g == kNone32)
      sweepEvent(&woken);
    else
      groupEvent(g, &woken);
  }
  if (cycle.queued && !cycle.waits && !finished) cycleEvent();
}

// ---- the quiet stretch ----
// Per object: a write concerns nobody but the groups its edges wake.
void Kernel::findPlain() {
  cycle.plain.assign(objects.size(), 0);
  std::vector<uint8_t> outside(objects.size(), 0);
  for (uint32_t i = 0; i < program->numUniforms; ++i) outside[program->uniforms[i].obj] = 1;
  for (uint32_t i = 0; i < program->numComponents; ++i) {
    const vd_component& c = program->components[i];
    for (uint32_t k = 0; k < c.numFields; ++k)
      if (const vd_field& f = c.fields[k]; f.kind == vd_field::ExtRun || f.kind == vd_field::ExtNet)
        for (uint32_t l = 0; l < c.lanes; ++l) outside[f.objs[l]] = 1;
  }
  for (uint32_t o = 0; o < objects.size(); ++o) {
    bool plain = rep(o) == o && !objects[o].isAuto && !outside[o] && !cycle.derived[o] && !cycle.captured[o] &&
                 plan.objFan.begin(o) == plan.objFan.end(o) &&
                 (o >= plan.cellBase.size() || plan.cellBase[o] == kNone32);
    for (const Plan::Sense *s = plan.senses.begin(o), *e = plan.senses.end(o); s != e; ++s)
      plain = plain && !program->numLeads && objects[o].kind != ObjKind::Real && s->target < plan.groups.size() &&
              !cycle.apart[s->target];
    cycle.plain[o] = plain;
  }
}

// Kernel::notify of a plain variable: false when somebody else waits for it.
bool Kernel::notifyPlain(uint32_t obj) {
  if (!cycle.plain[obj] || !watchers[obj].empty() || cycle.touching) return false;
  const Plan::Sense *s = plan.senses.begin(obj), *e = plan.senses.end(obj);
  if (s == e) return true;
  const Bit from = static_cast<Bit>(planRun.last[obj]), to = vals[staticSlot_[obj]].bit(0);
  if (from > Bit::One || to > Bit::One) return false;
  planRun.last[obj] = static_cast<uint8_t>(to);
  for (; s != e; ++s) {
    if (s->edge && (from == to || (s->edge == 1) != (to == Bit::One))) continue;
    if (!std::exchange(planRun.queued[s->target], uint8_t(1))) direct_.push_back(s->target);
  }
  return true;
}

// Until when nothing is scheduled, now that the running thread goes on at `now`.
void Kernel::beginQuiet() {
  quiet_ = cycle.hide && !vpiOn && free_ && dumpsInPassing();
  if (quiet_ && !sched.nextAfterNow(quietUntil_)) quietUntil_ = UINT64_MAX;
}

// `#ticks` in a quiet stretch, all of it: the thread goes on. False: Kernel::delayThread.
bool Kernel::quietWait(uint64_t ticks) {
  if (!quiet_ || finished || ticks == 0 || ticks >= quietUntil_ - now) return false;
  if (cycle.delay && (ticks <= cycle.delay || !cycle.mayEarly) && !direct_.empty())
    return false;  // (Kernel::cycleWaits: with the thread's next event in the queue)
  if (program->fusion && ++quietWaits_ % 4096 == 0)
    return false;  // the bench may have come to where it can be one function (fuse)
  if (!direct_.empty() && !(direct_.size() == 1 && direct_[0] != kNone32 && quickCycle(direct_[0]))) {
    segment_ = false;
    runDirect();
    segment_ = true;
    if (!quiet_ || finished || planRun.sweepQueued || !direct_.empty()) return false;
  }
  dumpStep();
  now += ticks;
  statements = 0;
  return true;
}

// The one group that was woken, whose components read outside what they read the last time.
bool Kernel::quickCycle(uint32_t group) {
  CycleRun& c = cycle;
  if (c.queued || group >= 32 || !(c.fresh & c.quick & 1u << group)) return false;
  const uint32_t fired = 1u << group;
  const uint32_t n = static_cast<uint32_t>(c.comps.size());
  for (uint32_t i = 0; i < n; ++i)
    if ((program->components[i].groups & fired) && cycleAllowed(i, fired) != 1) return false;
  for (uint32_t i = 0; i < n; ++i) {
    if (!(program->components[i].groups & fired)) continue;
    runCycles(i, 1, fired);
    if (++c.comps[i].runs % 64 == 0) lookForUnknown(i);
  }
  direct_.clear();
  planRun.queued[group] = 0;
  planRun.serial[group] = ++waiterSerial;
  c.stale = true;
  ++c.epoch;
  ++c.single;
  return true;
}

// ---- loops with the kernels in them (vd_loop) ----
// The thread may have written inputs and woken groups since it last waited (Kernel::direct_): the
// loop goes on with those.
vd_loop* Kernel::loopEnter(const uint32_t* objs, uint32_t inputs, uint32_t count) {
  if (loopWait_) return --loopWait_, nullptr;
  CycleRun& c = cycle;
  vd_loop& l = loop_;
  bool good = !finished && !c.queued && objOverrides.empty() && !c.blind;
  if (planRun.unran)  // a write there does not say so (Kernel::mark)
    for (uint32_t i = 0; i < count; ++i) good = good && !c.wakesBy[objs[i]];
  l.pending = l.unsettled = l.netFirst = 0;
  bool sweep = false;
  for (uint32_t g : direct_) {
    if (g == kNone32)
      sweep = true, l.netFirst = l.pending == 0 && !plan.late;
    else if (g < (plan.wide() ? 31u : 32u) && (!sweep || l.netFirst || plan.late))
      l.pending |= 1u << g;
    else
      good = false;  // (also a group, the logic, another group: that order has no name here)
  }
  good = good && sweep == planRun.sweepQueued;
  for (uint32_t i = 0; i < inputs && good; ++i) {
    const LogicVec& v = vals[staticSlot_[objs[i]]];
    l.before[2 * i] = v.a()[0], l.before[2 * i + 1] = v.b()[0];
  }
  for (const CycleRun::Before& b : c.before) {
    const uint32_t* at = std::find(objs, objs + inputs, b.obj);
    good = good && at != objs + inputs;
    if (!good) break;
    const size_t i = static_cast<size_t>(at - objs);
    l.before[2 * i] = b.value.a()[0], l.before[2 * i + 1] = b.value.b()[0];
    l.unsettled |= 1u << i;
  }
  // What the logic has not settled on yet is loaded as the logic knows it: the loop takes the rest when it waits. All else is as it
  // is now: an input that a block reads and does not wait for is in no list (Plan::goesBy).
  for (CycleRun::Before& b : c.before) std::swap(vals[b.slot], b.value);
  for (uint32_t i = 0; i < c.comps.size() && good; ++i) good = loadExternal(i, true, false);
  for (CycleRun::Before& b : c.before) std::swap(vals[b.slot], b.value);
  for (uint32_t i = 0; i < c.comps.size() && good; ++i) {
    if (c.comps[i].unknown) lookForUnknown(i);
    good =
        (!c.comps[i].unknown || program->components[i].flow) &&
        ((c.fresh & program->components[i].groups) == program->components[i].groups || loadExternal(i, false, false));
  }
  good = good && !c.blind && !c.dim;
  for (uint32_t i = 0; i < count && good; ++i) {
    good = watchers[objs[i]].empty();
    if (i < inputs || plan.senses.begin(objs[i]) != plan.senses.end(objs[i]))
      good = good && !vals[staticSlot_[objs[i]]].b()[0];
  }
  if (!good) {
    loopWait_ = loopBackoff_;
    loopBackoff_ = std::min(loopBackoff_ * 2, 1024u);
    return nullptr;
  }
  for (uint32_t g : direct_)
    if (g != kNone32) planRun.queued[g] = 0;
  direct_.clear();
  c.before.clear();
  planRun.sweepQueued = false;
  l.state = c.state;
  l.uniforms = c.uniforms;
  l.now = now, l.until = quietUntil_;
  l.cycles = l.steps = 0;
  l.dumps = dumping();
  l.seed = &hiddenSeed;
  l.objs = objs, l.inputs = inputs, l.count = count;
  return &l;
}

// The thread goes on statement by statement, from a point where it may have written things and
// woken groups since it last waited.
void Kernel::loopLeave() {
  const vd_loop& l = loop_;
  CycleRun& c = cycle;
  if (l.cycles >= 8) {
    loopBackoff_ = 1;
  } else {
    loopWait_ = loopBackoff_;
    loopBackoff_ = std::min(loopBackoff_ * 2, 1024u);
  }
  now = l.now;
  statements = l.steps;
  c.single += l.cycles;
  if (l.cycles) c.stale = true;
  ++c.epoch;
  for (uint32_t i = 0; i < l.count; ++i)
    if (const uint32_t o = l.objs[i]; plan.senses.begin(o) != plan.senses.end(o))
      planRun.last[o] = static_cast<uint8_t>(vals[staticSlot_[o]].bit(0));
  bool sweep = false;
  for (uint32_t i = 0; i < l.inputs; ++i) {
    if (!(l.unsettled >> i & 1)) continue;
    c.fresh = 0;
    const uint32_t o = l.objs[i];
    if (!plan.goesBy(o)) continue;
    LogicVec was(objects[o].width);
    was.a()[0] = l.before[2 * i], was.b()[0] = l.before[2 * i + 1];
    c.before.push_back({o, 0, staticSlot_[o], std::move(was)});
    sweep = true;
  }
  if (sweep) planRun.sweepQueued = true;
  if (sweep && l.netFirst) direct_.push_back(kNone32);
  const uint32_t pending = plan.wide() ? l.pending & ~(1u << 31) : l.pending;
  for (uint32_t g = 0; g < plan.groups.size() && g < 32; ++g)
    if (pending >> g & 1) planRun.queued[g] = 1, direct_.push_back(g);
  if (pending != l.pending) {
    std::vector<uint32_t> woken;
    std::vector<uint32_t>* was = std::exchange(woken_, &woken);
    fireWoken(1u << 31);
    woken_ = was;
    direct_.insert(direct_.end(), woken.begin(), woken.end());
  }
  if (sweep && !l.netFirst) direct_.push_back(kNone32);
}

}  // namespace vams::dig
