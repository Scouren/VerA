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
    cycle.at.push_back(cycle.bytes);
    cycle.bytes += size_t(c.tileBytes) * tilesOf(c);
  }
  cycle.store.assign(cycle.bytes + 64, 0);
  cycle.state = cycle.store.data() + (64 - reinterpret_cast<uintptr_t>(cycle.store.data()) % 64) % 64;
  cycle.uniforms.assign(size_t(program->numUniforms) + 1, 0);
  cycle.captured.assign(objects.size(), 0);
  for (uint32_t i = 0; i < program->numCaptured; ++i) cycle.captured[program->captured[i]] = 1;
  cycle.member.assign(plan.members.size(), 0);
  for (uint32_t i = 0; i < program->numMembers; ++i) cycle.member[program->members[i]] = 1;
}

// What the components read from outside, from vals: for the processes, or (net) for the
// combinational logic they contain. `compare`: only looks whether it is what was loaded.
bool Kernel::loadExternal(bool net, bool compare) {
  for (uint32_t i = 0; i < program->numUniforms; ++i) {
    const vd_uniform& u = program->uniforms[i];
    if ((u.net != 0) != net) continue;
    const LogicVec& v = vals[u.slot];
    if (v.b()[0]) return false;
    if (compare && cycle.uniforms[i] != v.a()[0]) return false;
    cycle.uniforms[i] = v.a()[0];
  }
  for (uint32_t i = 0; i < program->numComponents; ++i) {
    const vd_component& c = program->components[i];
    for (uint32_t k = 0; k < c.numFields; ++k) {
      const vd_field& f = c.fields[k];
      if (f.kind != (net ? vd_field::ExtNet : vd_field::ExtRun)) continue;
      for (uint32_t l = 0; l < c.lanes; ++l) {
        const LogicVec& v = vals[f.slots[l]];
        uint8_t* tile = cycle.state + cycle.at[i] + size_t(l / c.tileLanes) * c.tileBytes;
        if (v.b()[0]) return false;
        if (compare) {
          if (readElem(tile, f, c.tileLanes, 0, l % c.tileLanes) != v.a()[0]) return false;
        } else {
          writeElem(tile, f, c.tileLanes, 0, l % c.tileLanes, v.a()[0]);
        }
      }
    }
  }
  return true;
}

// The groups' variables from vals into the tiles: only while nothing waits to change them, and
// only if none has an x or z bit.
bool Kernel::enterCycles() {
  if (planRun.unarmed || hot.sweepDirty || planRun.sweepQueued || !loadExternal(true, false)) return false;
  cycle.unknown = false;
  for (uint32_t i = 0; i < program->numComponents; ++i) {
    const vd_component& c = program->components[i];
    for (uint32_t k = 0; k < c.numFields; ++k) {
      const vd_field& f = c.fields[k];
      if (f.kind > vd_field::Const) continue;
      for (uint32_t l = 0; l < c.lanes; ++l) {
        uint8_t* tile = cycle.state + cycle.at[i] + size_t(l / c.tileLanes) * c.tileBytes;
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
            if (f.kind == vd_field::Unknown && v) cycle.unknown = true;
            if (f.kind == vd_field::Reg && cell.b()[0]) return false;
          }
          writeElem(tile, f, c.tileLanes, r, l % c.tileLanes, v);
        }
      }
    }
  }
  cycle.on = true;
  ++cycle.entered;
  cycle.stale = cycle.pending = false;
  cycle.runs = cycle.settles = 0;
  return true;
}

// One lane of a register or a memory into vals; what reads it is marked.
void Kernel::settleLane(const vd_component& c, size_t at, uint32_t field, uint32_t lane) {
  const vd_field& f = c.fields[field];
  const vd_field* unknown = f.kind == vd_field::Memory && cycle.unknown ? &f + 1 : nullptr;
  const uint8_t* tile = cycle.state + at + size_t(lane / c.tileLanes) * c.tileBytes;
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
    settleLane(program->components[l[0]], cycle.at[l[0]], l[1], l[2]);
  }
}

// vals takes the components' values; what reads them in the sweep is marked.
void Kernel::settleCycles() {
  if (!cycle.stale) return;
  cycle.stale = false;
  ++cycle.settles;
  for (uint32_t i = 0; i < program->numComponents; ++i) {
    const vd_component& c = program->components[i];
    for (uint32_t k = 0; k < c.numFields; ++k)
      if (c.fields[k].kind <= vd_field::Bits)
        for (uint32_t l = 0; l < c.lanes; ++l) settleLane(c, cycle.at[i], k, l);
  }
}

// ... and the logic that reads them, at once. (While something else waits for a sweep vals is
// not behind: whoever changed it had it settled first, and a cycle after that settles itself.)
void Kernel::settleForReaders() {
  if (!cycle.stale) return;
  const bool queued = std::exchange(planRun.sweepQueued, true);   // no event for it
  settleCycles();
  if (hot.sweepDirty) runSweep();
  planRun.sweepQueued = queued;
}

void Kernel::leaveCycles() {
  settleForReaders();
  cycle.on = cycle.pending = false;
  cycle.wait = cycle.backoff;
  cycle.backoff = std::min<uint64_t>(cycle.backoff * 2, 1024);
}

// The groups that ran, but whose cycle is still to come, on vals after all: with what they read
// from outside when they ran, and with `obj`[`elem`], which a thread has just written, as it was.
void Kernel::runPendingInCells(uint32_t obj, uint32_t elem) {
  std::vector<std::pair<uint32_t, LogicVec>> saved;
  auto put = [&](uint32_t slot, uint64_t a, uint64_t b) {
    LogicVec& cell = vals[slot];
    if (cell.a()[0] == a && cell.b()[0] == b) return;
    saved.emplace_back(slot, cell);
    cell.a()[0] = a;
    cell.b()[0] = b;
  };
  for (uint32_t i = 0; i < program->numUniforms; ++i)
    if (!program->uniforms[i].net) put(program->uniforms[i].slot, cycle.uniforms[i], 0);
  for (uint32_t i = 0; i < program->numComponents; ++i) {
    const vd_component& c = program->components[i];
    for (uint32_t k = 0; k < c.numFields; ++k) {
      const vd_field& f = c.fields[k];
      const bool state = f.kind <= vd_field::Bits;
      if (f.kind != vd_field::ExtRun && !(state && obj != kNone32)) continue;
      for (uint32_t l = 0; l < c.lanes; ++l) {
        const uint8_t* tile = cycle.state + cycle.at[i] + size_t(l / c.tileLanes) * c.tileBytes;
        if (!state) {
          put(f.slots[l], readElem(tile, f, c.tileLanes, 0, l % c.tileLanes), 0);
          continue;
        }
        if (f.kind == vd_field::Bits) {
          for (uint32_t b = 0; b < f.depth; ++b)
            if (f.objs[size_t(l) * f.depth + b] == obj) put(f.slots[size_t(l) * f.depth + b], readElem(tile, f, c.tileLanes, 0, l % c.tileLanes) >> b & 1, 0);
          continue;
        }
        if (f.objs[l] != obj) continue;
        for (uint32_t r = 0; r < f.depth; ++r)
          if (elem == kNone32 || f.slots[l] + r == staticSlot_[obj] + elem)
            put(f.slots[l] + r, readElem(tile, f, c.tileLanes, r, l % c.tileLanes),
                f.kind == vd_field::Memory && cycle.unknown ? readElem(tile, *(&f + 1), c.tileLanes, r, l % c.tileLanes) : 0);
      }
    }
  }
  const uint32_t fired = cycle.fired;
  cycle.on = cycle.pending = false;
  std::vector<std::shared_ptr<Frame>>* savedFrames = curFrames;
  const uint32_t savedThread = curThread, savedScope = curScope;
  for (uint32_t g = 0; g < plan.groups.size(); ++g)
    if (fired >> g & 1)
      for (const Plan::Batch& b : plan.groups[g].batches)
        for (uint32_t m = b.first; m < b.first + b.count && !finished; ++m)
          if (cycle.member[m]) runBody(processes[plan.members[m]].first);
  curFrames = savedFrames, curThread = savedThread, curScope = savedScope;
  for (auto& [slot, v] : saved) vals[slot] = std::move(v);
  cycle.netLater = false;
}

// Whether a memory still has a word with x or z bits: the kernels then look at two planes.
void Kernel::lookForUnknown() {
  if (!cycle.unknown) return;
  for (uint32_t i = 0; i < program->numComponents; ++i) {
    const vd_component& c = program->components[i];
    for (uint32_t k = 0; k < c.numFields; ++k) {
      const vd_field& f = c.fields[k];
      if (f.kind != vd_field::Unknown) continue;
      const size_t n = size_t(c.tileLanes) * f.depth * f.bytes;
      for (size_t t = 0; t < tilesOf(c); ++t) {
        const uint8_t* p = cycle.state + cycle.at[i] + t * c.tileBytes + f.offset;
        if (std::any_of(p, p + n, [](uint8_t x) { return x != 0; })) return;
      }
    }
  }
  cycle.unknown = false;
}

bool Kernel::cycleGroup(uint32_t group) {
  CycleRun& c = cycle;
  if (c.at.empty()) return false;
  if (!c.on) {
    if (c.wait) {
      --c.wait;
      return false;
    }
    if (!enterCycles()) {
      c.wait = c.backoff;
      c.backoff = std::min<uint64_t>(c.backoff * 2, 1024);
      return false;
    }
  }
  const uint32_t fired = (c.pending ? c.fired : 0) | 1u << group;
  const bool loaded = loadExternal(false, c.pending);
  if (!loaded || !cycleAllowed(fired)) {   // an x, or other values than the groups that already ran have seen: vals is right for those that still run
    c.stopped += loaded;
    settleForReaders();
    if (c.pending) runPendingInCells(kNone32, 0);
    leaveCycles();
    return false;
  }
  c.fired = fired;
  if (c.pending) return true;
  // Something looks at the state after nearly every cycle: vals is the better place for it.
  if (++c.runs == 64) {
    if (c.settles > 48) {
      leaveCycles();
      c.wait = c.backoff = 1024;
      return false;
    }
    c.runs = c.settles = 0;
    c.backoff = 1;
    lookForUnknown();
  }
  c.pending = true;
  Event ev;
  ev.kind = Event::Cycle;
  ev.gen = ++c.generation;
  schedule(now, std::move(ev), 2);
  return true;
}

// Whether the next cycle of the `fired` groups writes no x or z bit.
bool Kernel::cycleAllowed(uint32_t fired) {
  for (uint32_t i = 0; i < program->numComponents; ++i) {
    const vd_component& c = program->components[i];
    if (!c.mayStop || !(c.groups & fired)) continue;
    const vd_cycle_fn check = cycle.unknown && c.checkUnknown ? c.checkUnknown : c.check;
    if (check(cycle.state + cycle.at[i], cycle.uniforms.data(), tilesOf(c), 1, fired) == 0) return false;
  }
  return true;
}

// Up to `cycles` cycles of the components of the `fired` groups; how many were done by all of
// them (the state is the one after that many). The first one is known to be allowed.
uint64_t Kernel::runCycles(uint64_t cycles, uint32_t fired) {
  bool mayStop = false;
  for (uint32_t i = 0; i < program->numComponents; ++i) mayStop = mayStop || (program->components[i].mayStop && (program->components[i].groups & fired));
  if (mayStop && cycles > 1) {
    if (cycle.saved.size() < cycle.bytes) cycle.saved.resize(cycle.bytes);
    std::memcpy(cycle.saved.data(), cycle.state, cycle.bytes);
  }
  for (uint64_t n = cycles;;) {
    uint64_t done = n;
    for (uint32_t i = 0; i < program->numComponents && done == n; ++i) {
      const vd_component& c = program->components[i];
      if (c.groups & fired) done = (cycle.unknown && c.runUnknown ? c.runUnknown : c.run)(cycle.state + cycle.at[i], cycle.uniforms.data(), tilesOf(c), n, fired);
    }
    if (done == n) return n;
    std::memcpy(cycle.state, cycle.saved.data(), cycle.bytes);   // some tile stopped: all of them to that cycle
    n = done;
  }
}

void Kernel::cycleEvent() {
  CycleRun& c = cycle;
  c.pending = false;
  // Who runs before the next sweep would see the state of before this cycle, and the logic after it: not later than now.
  const bool watched = !sched.idleNow();
  if (c.stale && watched) settleForReaders();
  ++c.single;
  runCycles(1, c.fired);
  c.stale = true;
  settleLeads();
  if (watched) settleCycles();
  if (std::exchange(c.netLater, false) && !loadExternal(true, false)) leaveCycles();
}

// `repeat (n) begin #5 clk = 1; #5 clk = 0; end`: at the head of the loop, with nothing else to
// do before `limit`, the next cycles are the components' alone. The thread sleeps through them.
bool Kernel::clockWindow(Thread& th, uint32_t code) {
  const CycleRun& c = cycle;
  if (!c.on || c.pending || program->numLeads || !sched.idleNow() || monitor.active || !fmonitors.empty() || finished || th.tid == kNone32) return false;
  const Plan::Clock* clock = nullptr;
  for (const Plan::Clock& x : plan.clocks)
    if (x.code == code && x.head == th.pc) clock = &x;
  if (!clock || !watchers[clock->obj].empty() || hot.sweepDirty) return false;
  uint64_t period = 0;
  Bit from = objVal(clock->obj, 0).bit(0);
  const Bit start = from;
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
    from = to;
  }
  if (from != start || period == 0 || fired.empty()) return false;
  uint64_t n = clock->counted ? static_cast<uint64_t>(std::max<int64_t>(th.loops.back(), 0)) : uint64_t(1) << 20;
  if (uint64_t next; sched.nextAfterNow(next)) n = std::min(n, (next - now - 1) / period);
  n = std::min(n, (UINT64_MAX / 2 - now) / period);
  if (n < 2 || !loadExternal(false, false) || !cycleAllowed(fired[0])) return false;
  if (fired.size() > 1)   // (a kernel that may stop could do so between the edges of a cycle)
    for (uint32_t i = 0; i < program->numComponents; ++i)
      if (program->components[i].mayStop) return false;
  if (lookForUnknown(); cycle.unknown) n = std::min(n, cycle.span *= 2);
  uint64_t done = 0;
  if (fired.size() == 1) {
    done = runCycles(n, fired[0]);
  } else {
    for (bool ok = true; ok && done < n; done += ok)
      for (size_t i = 0; i < fired.size() && ok; ++i) {
        ok = runCycles(1, fired[i]) == 1;
      }
  }
  if (!done) return false;
  cycle.windowed += done;
  cycle.stale = true;
  if (clock->counted) th.loops.back() -= static_cast<int64_t>(done);
  delayThread(th, th.tid, done * period, clock->head);
  return true;
}

}  // namespace vams::dig
