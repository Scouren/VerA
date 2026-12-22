// The components of a compiled program (vd_program::components, src/backend/digital_cycle.cpp)
// at run time. A component holds the variables of the clocked processes it is made of, for all
// its instances, packed as its kernel wants them: `lanes` instances to a tile. While
// `cycle.on`, that is where those variables live; `vals` is brought up to date (`settleCycles`)
// before anything else runs that could read it.
//
// The kernels are two-state and exact: they start only when no variable they read has an x or z
// bit (a memory may have such words: it says which), and a cycle that would write one is not
// done. Then, and whenever a thread writes one of their variables, the groups go back to running
// on `vals` with the four-state code (`leaveCycles`), for a while.
//
// Event by event: a group that is woken takes a copy of what it reads from outside (RunGroup,
// active region) and computes and writes in the Nba region (Cycle). Nothing else can write the
// components' variables, so what is computed then is what would have been computed at once.
// The clock's own thread can do without events: `clockWindow` runs as many cycles as nobody
// can observe in one call.
#include <algorithm>
#include <cstring>
#include <utility>

#include "vams/dig/kernel.h"

namespace vams::dig {
namespace {

uint64_t readElem(const uint8_t* tile, const vd_field& f, uint32_t lanes, uint32_t row, uint32_t lane) {
  if (f.bytes == 0) return tile[f.offset + lane / 8] >> (lane % 8) & 1;
  uint64_t v = 0;
  std::memcpy(&v, tile + f.offset + (size_t(row) * lanes + lane) * f.bytes, f.bytes);
  return v;
}
void writeElem(uint8_t* tile, const vd_field& f, uint32_t lanes, uint32_t row, uint32_t lane, uint64_t v) {
  if (f.bytes == 0) {
    uint8_t& b = tile[f.offset + lane / 8];
    b = static_cast<uint8_t>((b & ~(1u << (lane % 8))) | (v & 1) << (lane % 8));
    return;
  }
  std::memcpy(tile + f.offset + (size_t(row) * lanes + lane) * f.bytes, &v, f.bytes);
}
uint32_t tilesOf(const vd_component& c) { return (c.lanes + c.tileLanes - 1) / c.tileLanes; }

}  // namespace

void Kernel::startCycles() {
  cycle = CycleRun();
  if (!plan.on || !program || !program->numComponents) return;
  const char* e = std::getenv("VAMSC_DIG_CYCLES");
  if (e && e[0] == '0') return;
  for (uint32_t i = 0; i < program->numComponents; ++i) {
    const vd_component& c = program->components[i];
    CycleRun::Component x;
    x.at = cycle.bytes;
    for (uint32_t k = 0; k < c.numFields; ++k) x.memories = x.memories || c.fields[k].kind == vd_field::Unknown;
    cycle.comps.push_back(x);
    cycle.bytes += size_t(c.tileBytes) * tilesOf(c);
  }
  for (uint32_t i = 0; i < program->numLeads; ++i) cycle.comps[program->leads[3 * size_t(i)]].leads = true;
  cycle.store.assign(cycle.bytes + 64, 0);
  cycle.state = cycle.store.data() + (64 - reinterpret_cast<uintptr_t>(cycle.store.data()) % 64) % 64;
  cycle.uniforms.assign(size_t(program->numUniforms) + 1, 0);
  cycle.captured.assign(objects.size(), 0);
  for (uint32_t i = 0; i < program->numCaptured; ++i) cycle.captured[program->captured[2 * size_t(i)]] = program->captured[2 * size_t(i) + 1] + 1;
  cycle.member.assign(plan.members.size(), 0);
  for (uint32_t i = 0; i < program->numMembers; ++i) cycle.member[program->members[2 * size_t(i)]] = program->members[2 * size_t(i) + 1] + 1;
  cycle.touched.assign(vals.size(), 0);
  cycle.derived.assign(objects.size(), 0);
  cycle.place.assign(objects.size(), {});
  for (uint32_t i = 0; i < program->numComponents; ++i) {
    const vd_component& c = program->components[i];
    for (uint32_t k = c.numFields; k-- > 0;) {   // the first field of an object is the one that stays
      const vd_field& f = c.fields[k];
      if (f.kind > vd_field::Bits) continue;
      const uint32_t per = f.kind == vd_field::Bits ? f.depth : 1;
      for (uint32_t l = 0; l < c.lanes * per; ++l) cycle.derived[f.objs[l]] = 1, cycle.place[f.objs[l]] = {i, k, l / per};
    }
  }
  std::vector<std::pair<uint32_t, uint32_t>> drives;   // (object, unit)
  for (uint32_t u = 0; u < plan.units.size(); ++u) {
    const Plan::Unit& un = plan.units[u];
    if (un.id == kNone32 || u < plan.queuedUnits) continue;
    if (!un.proc) {
      for (uint32_t d : assigns[un.id].drivers) drives.emplace_back(rep(drivers[d].obj), u);
      continue;
    }
    std::vector<uint32_t> stack;
    for (const Instr& in : codes[processes[un.id].first].ins)
      if (in.op == SOp::Assign) stack.push_back(in.a);
    while (!stack.empty()) {
      const LVal& l = lvals[stack.back()];
      stack.pop_back();
      if (l.op == LOp::Concat)
        for (uint32_t i = 0; i < extra[l.a]; ++i) stack.push_back(extra[l.a + 1 + i]);
      else drives.emplace_back(rep(l.obj), u);
    }
  }
  std::sort(drives.begin(), drives.end());
  drives.erase(std::unique(drives.begin(), drives.end()), drives.end());
  for (auto& [o, u] : drives) cycle.derived[o] = 2;
  tieKnots(drives);
  cycle.apart.assign(plan.groups.size(), 0);
  for (uint32_t g = 0; g < plan.groups.size(); ++g)
    for (const Plan::Batch& b : plan.groups[g].batches)
      for (uint32_t m = b.first; m < b.first + b.count; ++m) cycle.apart[g] |= !cycle.member[m];
}

// The nets of the sweep by their dependence on one another (Tarjan's components, without
// recursion): a net alone is evaluated from what it reads; nets in a knot together.
void Kernel::tieKnots(const std::vector<std::pair<uint32_t, uint32_t>>& drives) {
  const uint32_t n = static_cast<uint32_t>(objects.size());
  auto unitsOf = [&](uint32_t o) {
    return std::equal_range(drives.begin(), drives.end(), std::make_pair(o, 0u), [](const auto& x, const auto& y) { return x.first < y.first; });
  };
  std::vector<std::vector<uint32_t>> reads(n);   // net -> the nets its logic reads
  std::vector<uint32_t> objs;
  for (auto& [o, u] : drives) {
    objs.clear();
    const Plan::Unit& un = plan.units[u];
    if (un.proc) {
      for (const std::vector<uint32_t>& ds : eventControls[codes[processes[un.id].first].ins[0].a].deps) objs.insert(objs.end(), ds.begin(), ds.end());
    } else {
      collectReads(assigns[un.id].expr, objs);
    }
    for (uint32_t r : objs)
      if (cycle.derived[rep(r)] == 2) reads[o].push_back(rep(r));
  }
  cycle.knot.assign(n, kNone32);
  std::vector<uint32_t> index(n, 0), low(n, 0), stack, at(n, 0);
  std::vector<uint8_t> on(n, 0);
  std::vector<std::vector<uint32_t>> knots;
  uint32_t next = 0;
  for (uint32_t root = 0; root < n; ++root) {
    if (cycle.derived[root] != 2 || index[root]) continue;
    std::vector<uint32_t> path{root};
    while (!path.empty()) {
      const uint32_t o = path.back();
      if (!index[o]) index[o] = low[o] = ++next, on[o] = 1, stack.push_back(o);
      if (at[o] < reads[o].size()) {
        const uint32_t r = reads[o][at[o]++];
        if (!index[r]) path.push_back(r);
        else if (on[r]) low[o] = std::min(low[o], index[r]);
        continue;
      }
      path.pop_back();
      if (!path.empty()) low[path.back()] = std::min(low[path.back()], low[o]);
      if (low[o] != index[o]) continue;
      knots.emplace_back();
      for (uint32_t m = kNone32; m != o;) {
        m = stack.back();
        stack.pop_back();
        on[m] = 0;
        cycle.knot[m] = static_cast<uint32_t>(knots.size() - 1);
        knots.back().push_back(m);
      }
    }
  }
  cycle.nets.start.assign(1, 0), cycle.units.start.assign(1, 0);
  for (const std::vector<uint32_t>& k : knots) {
    std::vector<uint32_t> us;
    for (uint32_t o : k)
      for (auto [i, e] = unitsOf(o); i != e; ++i) us.push_back(i->second);
    std::sort(us.begin(), us.end());
    us.erase(std::unique(us.begin(), us.end()), us.end());
    cycle.nets.list.insert(cycle.nets.list.end(), k.begin(), k.end());
    cycle.units.list.insert(cycle.units.list.end(), us.begin(), us.end());
    cycle.nets.start.push_back(static_cast<uint32_t>(cycle.nets.list.size()));
    cycle.units.start.push_back(static_cast<uint32_t>(cycle.units.list.size()));
  }
}

// What component i reads from outside, from vals: for its processes, or (net) for the
// combinational logic it contains. `compare`: only looks whether it is what was loaded.
// False: it is not, or it has an x or z bit.
bool Kernel::loadExternal(uint32_t i, bool net, bool compare) {
  const vd_component& c = program->components[i];
  for (uint32_t j = 0; j < c.numUniforms; ++j) {
    const uint32_t n = c.uniforms[j];
    const vd_uniform& u = program->uniforms[n];
    if ((u.net != 0) != net) continue;
    const LogicVec& v = vals[u.slot];
    if (v.b()[0] || (compare && cycle.uniforms[n] != v.a()[0])) return false;
    cycle.uniforms[n] = v.a()[0];
  }
  for (uint32_t k = 0; k < c.numFields; ++k) {
    const vd_field& f = c.fields[k];
    if (f.kind != (net ? vd_field::ExtNet : vd_field::ExtRun)) continue;
    for (uint32_t l = 0; l < c.lanes; ++l) {
      const LogicVec& v = vals[f.slots[l]];
      uint8_t* tile = cycle.state + cycle.comps[i].at + size_t(l / c.tileLanes) * c.tileBytes;
      if (v.b()[0]) return false;
      if (!compare) writeElem(tile, f, c.tileLanes, 0, l % c.tileLanes, v.a()[0]);
      else if (readElem(tile, f, c.tileLanes, 0, l % c.tileLanes) != v.a()[0]) return false;
    }
  }
  return true;
}

// Component i's variables from vals into its tiles: only while nothing waits to change them, and
// only if none has an x or z bit. (An `always @*` that has never run, because nothing it reads
// has changed since it began to wait, does not show the value its text would give.)
bool Kernel::enterCycles(uint32_t i) {
  if (planRun.unarmed || planRun.unran || hot.sweepDirty || planRun.sweepQueued || !loadExternal(i, true, false)) return false;
  const vd_component& c = program->components[i];
  CycleRun::Component& x = cycle.comps[i];
  x.unknown = false;
  for (uint32_t k = 0; k < c.numFields; ++k) {
    const vd_field& f = c.fields[k];
    if (f.kind > vd_field::Const) continue;
    for (uint32_t l = 0; l < c.lanes; ++l) {
      uint8_t* tile = cycle.state + x.at + size_t(l / c.tileLanes) * c.tileBytes;
      if (f.kind == vd_field::Bits) {
        uint64_t v = 0;
        for (uint32_t b = 0; b < f.depth; ++b) {
          const LogicVec& cell = vals[f.slots[size_t(l) * f.depth + b]];
          if (cell.b()[0]) return false;
          v |= cell.a()[0] << b;
        }
        writeElem(tile, f, c.tileLanes, 0, l % c.tileLanes, v);
        continue;
      }
      for (uint32_t r = 0; r < f.depth; ++r) {
        uint64_t v;
        if (f.kind == vd_field::Const) {
          v = f.consts[l];
        } else {
          const LogicVec& cell = vals[f.slots[l] + r];
          v = f.kind == vd_field::Unknown ? cell.b()[0] : cell.a()[0];
          if (f.kind == vd_field::Unknown && v) x.unknown = true;
          if (f.kind == vd_field::Reg && cell.b()[0]) return false;
        }
        writeElem(tile, f, c.tileLanes, r, l % c.tileLanes, v);
      }
    }
  }
  x.in = true;
  x.pending = false;
  ++cycle.entered;
  hot.lazy = cycle.hide = ++cycle.active == cycle.comps.size();
  if (cycle.hide) {   // vals is right as it is
    ++cycle.epoch;
    std::fill(cycle.touched.begin(), cycle.touched.end(), cycle.epoch);
  }
  return true;
}

// One lane of a register or a memory into vals; what reads it is marked.
void Kernel::settleLane(uint32_t comp, uint32_t field, uint32_t lane) {
  const vd_component& c = program->components[comp];
  const vd_field& f = c.fields[field];
  const vd_field* unknown = f.kind == vd_field::Memory && cycle.comps[comp].unknown ? &f + 1 : nullptr;
  const uint8_t* tile = cycle.state + cycle.comps[comp].at + size_t(lane / c.tileLanes) * c.tileBytes;
  if (f.kind == vd_field::Bits) {
    const uint64_t v = readElem(tile, f, c.tileLanes, 0, lane % c.tileLanes);
    for (uint32_t b = 0; b < f.depth; ++b) {
      LogicVec& cell = vals[f.slots[size_t(lane) * f.depth + b]];
      if (cell.a()[0] == (v >> b & 1) && !cell.b()[0]) continue;
      cell.a()[0] = v >> b & 1;
      cell.b()[0] = 0;
      markReaders(f.objs[size_t(lane) * f.depth + b], 0, 1);
    }
    return;
  }
  for (uint32_t r = 0; r < f.depth; ++r) {
    uint64_t a = readElem(tile, f, c.tileLanes, r, lane % c.tileLanes), b = unknown ? readElem(tile, *unknown, c.tileLanes, r, lane % c.tileLanes) : 0;
    LogicVec& cell = vals[f.slots[lane] + r];
    uint64_t diff = (cell.a()[0] ^ a) | (cell.b()[0] ^ b);
    if (!diff) continue;
    cell.a()[0] = a;
    cell.b()[0] = b;
    markReaders(f.objs[lane], f.slots[lane] + r - staticSlot_[f.objs[lane]], diff);
  }
}

// The registers that lead to a variable somebody waits for, in the order their processes' non-
// blocking writes would have been made.
void Kernel::settleLeads() {
  for (uint32_t i = 0; i < program->numLeads; ++i) {
    const uint32_t* l = program->leads + 3 * size_t(i);
    if (cycle.comps[l[0]].in) settleLane(l[0], l[1], l[2]);
  }
}

void Kernel::settleAll(uint32_t i) {
  const vd_component& c = program->components[i];
  for (uint32_t k = 0; k < c.numFields; ++k)
    if (c.fields[k].kind <= vd_field::Bits)
      for (uint32_t l = 0; l < c.lanes; ++l) settleLane(i, k, l);
}

// vals takes the components' values; what reads them in the sweep is marked.
void Kernel::settleCycles() {
  if (!cycle.stale) return;
  cycle.stale = false;
  for (uint32_t i = 0; i < program->numComponents; ++i)
    if (cycle.comps[i].in) settleAll(i);
}

// A component is about to leave: vals and the whole sweep as if none had been in.
void Kernel::unhide() {
  if (!cycle.hide) return;
  cycle.hide = false;
  hot.lazy = 0;
  std::vector<CycleRun::Before> before;
  before.swap(cycle.before);
  for (CycleRun::Before& b : before) std::swap(vals[b.slot], b.value);
  const bool queued = std::exchange(planRun.sweepQueued, true);
  for (uint32_t i = 0; i < program->numComponents; ++i) settleAll(i);
  cycle.stale = false;
  for (uint32_t u = plan.queuedUnits; u < plan.units.size(); ++u)
    if (plan.units[u].id != kNone32) mark(u);
  if (hot.sweepDirty) runSweep();
  planRun.sweepQueued = queued;
  for (CycleRun::Before& b : before) {   // ... and what was written since is still to come
    std::swap(vals[b.slot], b.value);
    markReaders(b.obj, b.elem, ~uint64_t(0));
  }
}

// ... and the logic that reads them, at once. (While something else waits for a sweep vals is
// not behind: whoever changed it had it settled first, and a cycle after that settles itself.)
void Kernel::settleForReaders() {
  if (!cycle.stale || cycle.hide) return;
  const bool queued = std::exchange(planRun.sweepQueued, true);   // no event for it
  settleCycles();
  if (hot.sweepDirty) runSweep();
  planRun.sweepQueued = queued;
}

// Component i goes back to vals, for `wait` runs of its groups and twice as long the next time.
// Those that lead to watched variables go together: the order of their events is one.
void Kernel::leaveCycles(uint32_t i) {
  unhide();
  settleForReaders();
  for (uint32_t j = 0; j < cycle.comps.size(); ++j) {
    CycleRun::Component& x = cycle.comps[j];
    if (!x.in || (j != i && !(x.leads && cycle.comps[i].leads))) continue;
    if (x.pending) runPendingInCells(j);
    x.in = x.pending = false;
    --cycle.active;
    x.wait = x.backoff;
    x.backoff = std::min<uint64_t>(x.backoff * 2, 1024);
  }
}

// The groups that ran, but whose cycle is still to come, on vals after all: with what component i
// read from outside when they ran.
void Kernel::runPendingInCells(uint32_t i) {
  std::vector<std::pair<uint32_t, LogicVec>> saved;
  auto put = [&](uint32_t slot, uint64_t a, uint64_t b) {
    LogicVec& cell = vals[slot];
    if (cell.a()[0] == a && cell.b()[0] == b) return;
    saved.emplace_back(slot, cell);
    cell.a()[0] = a;
    cell.b()[0] = b;
  };
  const vd_component& c = program->components[i];
  CycleRun::Component& x = cycle.comps[i];
  auto outside = [&](bool net) {
    for (uint32_t j = 0; j < c.numUniforms; ++j)
      if (const vd_uniform& u = program->uniforms[c.uniforms[j]]; (u.net != 0) == net) put(u.slot, cycle.uniforms[c.uniforms[j]], 0);
    for (uint32_t k = 0; k < c.numFields; ++k) {
      const vd_field& f = c.fields[k];
      if (f.kind != (net ? vd_field::ExtNet : vd_field::ExtRun)) continue;
      for (uint32_t l = 0; l < c.lanes; ++l) put(f.slots[l], readElem(cycle.state + x.at + size_t(l / c.tileLanes) * c.tileBytes, f, c.tileLanes, 0, l % c.tileLanes), 0);
    }
  };
  auto restore = [&] {
    for (size_t n = saved.size(); n-- > 0;) vals[saved[n].first] = std::move(saved[n].second);
    saved.clear();
  };
  auto sweepAll = [&] {
    const bool queued = std::exchange(planRun.sweepQueued, true);
    for (uint32_t u = plan.queuedUnits; u < plan.units.size(); ++u)
      if (plan.units[u].id != kNone32) mark(u);
    runSweep();
    planRun.sweepQueued = queued;
  };
  if (cycle.netLater) {   // the logic has settled on newer inputs since they ran: back to theirs for a moment
    outside(true);
    sweepAll();
    restore();
  }
  outside(false);
  x.pending = false;
  std::vector<std::shared_ptr<Frame>>* savedFrames = curFrames;
  const uint32_t savedThread = curThread, savedScope = curScope;
  for (uint32_t g = 0; g < plan.groups.size(); ++g)
    if (x.fired >> g & 1)
      for (const Plan::Batch& b : plan.groups[g].batches)
        for (uint32_t m = b.first; m < b.first + b.count && !finished; ++m)
          if (cycle.member[m] == i + 1) runBody(processes[plan.members[m]].first);
  curFrames = savedFrames, curThread = savedThread, curScope = savedScope;
  restore();
  if (cycle.netLater) sweepAll();
}

// Whether a memory still has a word with x or z bits: the kernel then looks at two planes.
void Kernel::lookForUnknown(uint32_t i) {
  CycleRun::Component& x = cycle.comps[i];
  if (!x.unknown) return;
  const vd_component& c = program->components[i];
  for (uint32_t k = 0; k < c.numFields; ++k) {
    const vd_field& f = c.fields[k];
    if (f.kind != vd_field::Unknown) continue;
    const size_t n = size_t(c.tileLanes) * f.depth * f.bytes;
    for (size_t t = 0; t < tilesOf(c); ++t) {
      const uint8_t* p = cycle.state + x.at + t * c.tileBytes + f.offset;
      if (std::any_of(p, p + n, [](uint8_t b) { return b != 0; })) return;
    }
  }
  x.unknown = false;
}

// A group ran. The components that take their processes in it compute their cycle in the Nba
// region; the processes of the others (Component::in false) run on vals now.
void Kernel::cycleGroup(uint32_t group, bool direct) {
  if (cycle.comps.empty()) return;
  bool any = false;
  for (uint32_t i = 0; i < cycle.comps.size(); ++i) {
    CycleRun::Component& x = cycle.comps[i];
    if (!(program->components[i].groups >> group & 1)) continue;
    if (!x.in) {
      if (x.wait) {
        --x.wait;
        continue;
      }
      if (!enterCycles(i)) {
        x.wait = x.backoff;
        x.backoff = std::min<uint64_t>(x.backoff * 2, 1024);
        continue;
      }
    }
    const uint32_t fired = (x.pending ? x.fired : 0) | 1u << group;
    const bool loaded = loadExternal(i, false, x.pending);
    if (!loaded || !cycleAllowed(i, fired)) {   // an x, or other values than the groups that already ran have seen: vals is right for those that still run
      cycle.stopped += loaded;
      leaveCycles(i);
      continue;
    }
    x.fired = fired;
    x.pending = any = true;
    if (++x.runs % 64 == 0) {
      x.backoff = 1;
      lookForUnknown(i);
    }
  }
  if (program->numLeads) {   // all that lead to watched variables, or none
    uint32_t in = kNone32;
    bool out = false;
    for (uint32_t i = 0; i < cycle.comps.size(); ++i)
      if (cycle.comps[i].leads) cycle.comps[i].in ? void(in = i) : void(out = true);
    if (out && in != kNone32) {
      for (uint32_t i = 0; i < cycle.comps.size(); ++i)
        if (cycle.comps[i].leads && cycle.comps[i].in) cycle.comps[i].fired &= ~(1u << group);   // this group runs on vals: it is about to
      leaveCycles(in);
    }
  }
  if (!any || cycle.queued) return;
  cycle.queued = true;
  if (direct) return;
  Event ev;
  ev.kind = Event::Cycle;
  schedule(now, std::move(ev), 2);
}

// Whether the next cycle of component i in the `fired` groups writes no x or z bit.
bool Kernel::cycleAllowed(uint32_t i, uint32_t fired) {
  const vd_component& c = program->components[i];
  if (!c.mayStop) return true;
  const vd_cycle_fn check = cycle.comps[i].unknown && c.checkUnknown ? c.checkUnknown : c.check;
  return check(cycle.state + cycle.comps[i].at, cycle.uniforms.data(), tilesOf(c), 1, fired) != 0;
}

// Up to `cycles` cycles of component i; how many were done (the state is the one after that
// many). The first one is known to be allowed.
uint64_t Kernel::runCycles(uint32_t i, uint64_t cycles, uint32_t fired) {
  const vd_component& c = program->components[i];
  CycleRun::Component& x = cycle.comps[i];
  uint8_t* tiles = cycle.state + x.at;
  const size_t bytes = size_t(c.tileBytes) * tilesOf(c);
  const vd_cycle_fn run = x.unknown && c.runUnknown ? c.runUnknown : c.run;
  const bool keep = c.mayStop && cycles > 1;
  if (keep) {
    if (cycle.saved.size() < cycle.bytes) cycle.saved.resize(cycle.bytes);
    std::memcpy(cycle.saved.data() + x.at, tiles, bytes);
  }
  for (uint64_t n = cycles;;) {
    uint64_t done = run(tiles, cycle.uniforms.data(), tilesOf(c), n, fired);
    if (done == n) return n;
    std::memcpy(tiles, cycle.saved.data() + x.at, bytes);   // some tile stopped: all of them to that cycle
    n = done;
  }
}

void Kernel::cycleEvent() {
  CycleRun& c = cycle;
  c.queued = false;
  bool any = false;
  for (const CycleRun::Component& x : c.comps) any = any || x.pending;
  if (!any) return;
  // Who runs before the next sweep would see the state of before this cycle, and the logic after it: not later than now.
  const bool watched = !sched.idleNow();
  if (c.stale && watched && !c.hide) settleForReaders();
  ++c.single;
  for (uint32_t i = 0; i < c.comps.size(); ++i)
    if (c.comps[i].pending) {
      runCycles(i, 1, c.comps[i].fired);
      c.comps[i].pending = false;
    }
  c.stale = true;
  ++c.epoch;
  settleLeads();
  if (watched && !c.hide) settleCycles();
  if (std::exchange(c.netLater, false)) loadNets();
}

// The combinational logic has settled: what it read from outside, for the kernels.
void Kernel::loadNets() {
  for (uint32_t i = 0; i < cycle.comps.size(); ++i)
    if (cycle.comps[i].in && !loadExternal(i, true, false)) leaveCycles(i);
}

// A thread has written a variable that a component holds: the component leaves its kernel with
// the variable as it was (its processes may have run already), then the new value stands.
void Kernel::capturedWrite(uint32_t obj, uint32_t elem) {
  const uint32_t holder = cycle.captured[obj] - 1u;   // or kNone32 - 1: a memory they only read
  const uint32_t first = staticSlot_[obj] + (elem == kNone32 ? 0 : elem), n = elem == kNone32 ? objects[obj].count : 1;
  std::vector<LogicVec> written(vals.begin() + first, vals.begin() + first + n);
  for (uint32_t i = 0; i < cycle.comps.size(); ++i)
    if (cycle.comps[i].in && (i == holder || holder >= cycle.comps.size())) {
      settleAll(i);
      leaveCycles(i);
    }
  for (uint32_t i = 0; i < n; ++i) vals[first + i] = std::move(written[i]);
}

// ---- while every component is in: cells on demand ----
// Object `obj` of a component, or a net of the sweep, in vals: from its tile, or computed now, from
// what its logic reads (which is touched in turn). The logic is what it was when it last settled:
// what the running thread has written since is put back meanwhile (`before`).
void Kernel::touch(uint32_t obj, uint32_t elem) {
  if (obj >= cycle.derived.size() || !cycle.derived[obj]) return;
  uint32_t& at = cycle.touched[staticSlot_[obj] + elem];
  if (at == cycle.epoch) return;
  at = cycle.epoch;
  if (cycle.derived[obj] == 1) {
    const CycleRun::Place& p = cycle.place[obj];
    const vd_component& c = program->components[p.comp];
    const uint8_t* tile = cycle.state + cycle.comps[p.comp].at + size_t(p.lane / c.tileLanes) * c.tileBytes;
    const uint32_t lane = p.lane % c.tileLanes;
    LogicVec& cell = vals[staticSlot_[obj] + elem];
    // an array is one field of `depth` words, or a field per element
    const vd_field* f = c.fields + p.field;
    uint32_t row = elem;
    if (f->kind == vd_field::Bits) {
      uint32_t b = 0;
      while (f->objs[size_t(p.lane) * f->depth + b] != obj) ++b;
      cell.a()[0] = readElem(tile, *f, c.tileLanes, 0, lane) >> b & 1;
      cell.b()[0] = 0;
      return;
    }
    if (f->depth == 1 && objects[obj].count > 1) {
      const uint32_t slot = staticSlot_[obj] + elem;
      while (f->kind != vd_field::Reg || f->slots[p.lane] != slot) ++f;   // the elements it holds lie together
      row = 0;
    }
    cell.a()[0] = readElem(tile, *f, c.tileLanes, row, lane);
    cell.b()[0] = f->kind == vd_field::Memory && cycle.comps[p.comp].unknown ? readElem(tile, f[1], c.tileLanes, row, lane) : 0;
    return;
  }
  const bool outer = !std::exchange(cycle.touching, true);
  if (outer)
    for (CycleRun::Before& b : cycle.before) std::swap(vals[b.slot], b.value);
  std::vector<std::shared_ptr<Frame>>* savedFrames = curFrames;
  const uint32_t savedScope = curScope;
  const uint32_t knot = cycle.knot[obj];
  const bool alone = cycle.nets.end(knot) - cycle.nets.begin(knot) == 1 && (objects[obj].count == 1 || cycle.units.end(knot) - cycle.units.begin(knot) > 1);
  if (!alone)
    for (const uint32_t *o = cycle.nets.begin(knot), *e = cycle.nets.end(knot); o != e; ++o)
      for (uint32_t i = 0; i < objects[*o].count; ++i) cycle.touched[staticSlot_[*o] + i] = cycle.epoch;
  for (const uint32_t *u = cycle.units.begin(knot), *e = cycle.units.end(knot); u != e; ++u) touchUnit(*u, alone ? obj : kNone32, elem);
  curFrames = savedFrames, curScope = savedScope;
  if (!outer) return;
  for (CycleRun::Before& b : cycle.before) std::swap(vals[b.slot], b.value);
  cycle.touching = false;
}

void Kernel::touchUnit(uint32_t unit, uint32_t obj, uint32_t elem) {
  const Plan::Unit& u = plan.units[unit];
  if (u.proc) {
    Thread& th = *planRun.thread;
    const uint32_t code = th.code, pc = th.pc, tid = th.tid;
    const ThreadState state = th.state;
    runBody(processes[u.id].first, true);
    th.code = code, th.pc = pc, th.tid = tid, th.state = state;
    return;
  }
  const ContAssign& a = assigns[u.id];
  bool mine = false;
  for (uint32_t d : a.drivers) mine = mine || obj == kNone32 || (rep(drivers[d].obj) == obj && drivers[d].elem == elem);
  if (!mine) return;
  curScope = a.scope;
  curFrames = nullptr;
  const LogicVec v = evalVec(a.expr);   // reads through objVal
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

// The running thread is about to write something the logic reads.
void Kernel::keepForLogic(uint32_t obj, uint32_t elem) {
  if (cycle.touching || (plan.objFan.begin(obj) == plan.objFan.end(obj) && plan.cellBase[obj] == kNone32)) return;
  const uint32_t slot = staticSlot_[obj] + elem;
  for (const CycleRun::Before& b : cycle.before)
    if (b.slot == slot) return;
  cycle.before.push_back({obj, elem, slot, vals[slot]});
}

// Something else is scheduled after what the running thread woke: events after all, in their order.
void Kernel::flushDirect() {
  std::vector<uint32_t> woken;
  woken.swap(direct_);
  for (uint32_t g : woken) {
    Event ev;
    ev.kind = g == kNone32 ? Event::Sweep : Event::RunGroup;
    ev.a = g == kNone32 ? 0 : g;
    sched.schedule(now, std::move(ev), sim::Region::Active);
  }
}

// The thread has stopped, and nothing but what it woke is waiting.
void Kernel::runDirect() {
  std::vector<uint32_t> woken;
  woken.swap(direct_);
  for (uint32_t g : woken) {
    if (g == kNone32) {
      planEvent(sweepEvent_);
      continue;
    }
    cycleGroup(g, true);
    if (!cycle.hide)
      for (const Plan::Batch& b : plan.groups[g].batches)
        for (uint32_t m = b.first; m < b.first + b.count && !finished; ++m)
          if (!cycleTook(m)) runBody(processes[plan.members[m]].first);
    planRun.queued[g] = 0;
    planRun.serial[g] = ++waiterSerial;
  }
  if (cycle.queued) cycleEvent();
}

// `repeat (n) begin #5 clk = 1; #5 clk = 0; end`: at the head of the loop, with nothing else to
// do before `limit`, the next cycles are the components' alone. The thread sleeps through them.
bool Kernel::clockWindow(Thread& th, uint32_t code) {
  const CycleRun& c = cycle;
  if (c.active != c.comps.size() || c.queued || program->numMembers != plan.members.size() || program->numLeads || !segment_ || !sched.idleNow() || monitor.active || !fmonitors.empty() || finished ||
      th.tid == kNone32)
    return false;
  const Plan::Clock* clock = nullptr;
  for (const Plan::Clock& x : plan.clocks)
    if (x.code == code && x.head == th.pc) clock = &x;
  if (!clock || !watchers[clock->obj].empty() || hot.sweepDirty) return false;
  uint64_t period = 0;
  Bit from = objVal(clock->obj, 0).bit(0);
  const Bit start = from;
  bool lastFires = false;
  std::vector<uint32_t> fired;
  for (const Plan::Clock::Step& s : clock->steps) {
    period += delayOf(s.delay, clock->scope);
    Bit to = s.value == 2 ? lv::invert(from) : static_cast<Bit>(s.value);
    if (from > Bit::One || to > Bit::One) return false;
    uint32_t mask = 0;
    if (from != to)
      for (const Plan::Sense* x = plan.senses.begin(clock->obj); x != plan.senses.end(clock->obj); ++x)
        if (x->edge == (to == Bit::One ? 1 : 2)) mask |= 1u << x->target;
    if (mask) fired.push_back(mask);
    lastFires = mask != 0;
    from = to;
  }
  if (from != start || fired.empty() || delayOf(clock->steps[0].delay, clock->scope) == 0) return false;
  if (!direct_.empty()) {   // what the thread changed on the way here settles before the first edge
    if (direct_.size() != 1 || direct_[0] != kNone32) return false;
    direct_.clear();
    planEvent(sweepEvent_);
    if (!cycle.hide) return false;
  }
  uint64_t n = clock->counted ? static_cast<uint64_t>(std::max<int64_t>(th.loops.back(), 0)) : uint64_t(1) << 20;
  // After the last turn the thread goes on in the same instant: with an edge at its end the
  // groups would run only once the thread has stopped, on what it has written by then.
  if (clock->counted && lastFires && n) --n;
  if (uint64_t next; sched.nextAfterNow(next)) n = std::min(n, (next - now - 1) / period);
  n = std::min(n, (UINT64_MAX / 2 - now) / period);
  if (n < 2) return false;
  // A component with one active edge runs its cycles in one call; else edge by edge.
  std::vector<uint32_t> once(c.comps.size(), 0);
  for (uint32_t i = 0; i < c.comps.size(); ++i) {
    for (uint32_t f : fired)
      if (uint32_t mine = f & program->components[i].groups) {
        if (once[i] && program->components[i].mayStop) return false;   // it could stop between the edges of a cycle
        once[i] = once[i] ? kNone32 : mine;
      }
    if (!once[i]) continue;
    if (!loadExternal(i, false, false) || (once[i] != kNone32 && !cycleAllowed(i, once[i]))) return false;
    lookForUnknown(i);
    if (c.comps[i].unknown) n = std::min(n, cycle.span *= 2);
  }
  // All of them do the same number of cycles: the first to stop says how many.
  std::vector<uint32_t> order;
  for (uint32_t i = 0; i < c.comps.size(); ++i)
    if (once[i] && once[i] != kNone32 && program->components[i].mayStop) order.push_back(i);
  for (size_t at = 0; at < order.size(); ++at) {
    const uint64_t done = runCycles(order[at], n, once[order[at]]);
    if (done == n) continue;
    n = done;
    for (size_t before = 0; before < at; ++before) {   // again, from their copies, not so far
      const uint32_t i = order[before];
      std::memcpy(cycle.state + c.comps[i].at, cycle.saved.data() + c.comps[i].at, size_t(program->components[i].tileBytes) * tilesOf(program->components[i]));
      runCycles(i, n, once[i]);
    }
  }
  for (uint32_t i = 0; i < c.comps.size(); ++i) {
    if (!once[i] || (once[i] != kNone32 && program->components[i].mayStop)) continue;
    if (once[i] != kNone32) runCycles(i, n, once[i]);
    else
      for (uint64_t k = 0; k < n; ++k)
        for (uint32_t f : fired)
          if (uint32_t mine = f & program->components[i].groups) runCycles(i, 1, mine);
  }
  cycle.windowed += n;
  cycle.stale = true;
  ++cycle.epoch;
  if (clock->counted) th.loops.back() -= static_cast<int64_t>(n);
  delayThread(th, th.tid, n * period, clock->head);
  return true;
}

}  // namespace vams::dig
