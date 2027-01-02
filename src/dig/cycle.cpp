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
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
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
// Of more than 64 bits (a `flow` has them): whole words, in one lane.
bool wide(const vd_field& f) {
  return f.width > 64;
}
uint8_t* widePlace(uint8_t* tile, const vd_field& f, uint32_t row) {
  return tile + f.offset + size_t(row) * f.bytes;
}
uint32_t tilesOf(const vd_component& c) {
  return (c.lanes + c.tileLanes - 1) / c.tileLanes;
}

}  // namespace

namespace {
thread_local Kernel* running = nullptr;  // whose code runs on this thread (a library has several), for vd_stuck
}

void Kernel::runsHere() {
  running = this;
}

void Kernel::startCycles() {
  cycle = CycleRun();
  runsHere();
  if (!plan.on || !program || !program->numComponents) return;
  const char* e = std::getenv("VERA_DIG_CYCLES");
  if (e && e[0] == '0') return;
  if (const char* t = std::getenv("VERA_DIG_THREADS"))
    cycle.threads = static_cast<uint32_t>(std::clamp(std::atoi(t), 1, 256));
  for (uint32_t i = 0; i < program->numComponents; ++i) {
    const vd_component& c = program->components[i];
    CycleRun::Component x;
    x.at = cycle.bytes;
    for (uint32_t k = 0; k < c.numFields; ++k)
      if (const uint8_t kind = c.fields[k].kind; kind == vd_field::Unknown)
        x.memories = true;
      else if (kind == vd_field::ExtRun || kind == vd_field::ExtNet)
        x.ext[kind == vd_field::ExtNet].push_back(k);
    cycle.comps.push_back(x);
    cycle.bytes += size_t(c.tileBytes) * tilesOf(c);
  }
  for (uint32_t i = 0; i < program->numLeads; ++i) cycle.comps[program->leads[3 * size_t(i)]].leads = true;
  cycle.store.assign(cycle.bytes + 128, 0);  // eight bytes can be read at any of them
  cycle.state = cycle.store.data() + (64 - reinterpret_cast<uintptr_t>(cycle.store.data()) % 64) % 64;
  cycle.uniformStore.assign(2 * size_t(program->numUniforms) + 1, 0);
  cycle.uniforms = cycle.uniformStore.data() + program->numUniforms;
  cycle.captured.assign(objects.size(), 0);
  for (uint32_t i = 0; i < program->numCaptured; ++i)
    cycle.captured[program->captured[2 * size_t(i)]] = program->captured[2 * size_t(i) + 1] + 1;
  cycle.member.assign(plan.members.size(), 0);
  for (uint32_t i = 0; i < program->numMembers; ++i)
    cycle.member[program->members[2 * size_t(i)]] = program->members[2 * size_t(i) + 1] + 1;
  if (program->numSays) {
    cycle.says.assign(plan.members.size() + 1, 0);
    for (uint32_t i = 0; i < program->numSays; ++i) ++cycle.says[program->says[i].member + 1];
    for (size_t m = 1; m < cycle.says.size(); ++m) cycle.says[m] += cycle.says[m - 1];
  }
  bool own = false;
  for (uint32_t i = 0; i < program->numComponents; ++i) own = own || program->components[i].edges;
  cycle.delay = plan.reach(own), cycle.mayEarly = !program->numLeads && cycle.delay != ~uint64_t(0);
  cycle.listed = !plan.naming.empty();
  cycle.touched.assign(vals.size(), 0), cycle.beforeAt.assign(vals.size(), 0);
  cycle.derived.assign(objects.size(), 0);
  cycle.place.assign(objects.size(), {});
  for (uint32_t i = 0; i < program->numComponents; ++i) {
    const vd_component& c = program->components[i];
    for (uint32_t k = c.numFields; k-- > 0;) {  // the first field of an object is the one that stays
      const vd_field& f = c.fields[k];
      if (f.kind > vd_field::Bits) continue;
      const uint32_t per = f.kind == vd_field::Bits ? f.depth : 1;
      for (uint32_t l = 0; l < c.lanes * per; ++l)
        cycle.derived[f.objs[l]] = 1, cycle.place[f.objs[l]] = {i, k, l / per};
    }
  }
  cycle.outOf.assign(vals.size(), 0);
  for (uint32_t i = 0; i < program->numComponents; ++i) {
    const vd_component& c = program->components[i];
    for (uint32_t k = 0; k < c.numFields; ++k)
      if (const vd_field& f = c.fields[k]; f.kind == vd_field::Held)
        cycle.held[f.objs[0]].push_back({i, k});
      else if (f.kind == vd_field::Out)
        for (uint32_t l = 0; l < c.lanes; ++l) {
          cycle.outs.push_back(
              {i, k, l, static_cast<uint32_t>(cycle.viewed.size()) + f.depth * tilesOf(c) + l / c.tileLanes});
          cycle.outOf[f.slots[l]] = static_cast<uint32_t>(cycle.outs.size());
        }
    cycle.viewed.resize(cycle.viewed.size() + c.numViews * tilesOf(c), 0);
  }
  for (uint32_t u = plan.queuedUnits; u < plan.units.size(); ++u)
    if (plan.units[u].id != kNone32) eachDriven(u, [&](uint32_t o, uint32_t) { cycle.derived[o] = 2; });
  if (program->numSays) {
    std::vector<uint8_t> own(plan.groups.size(), 0);
    for (uint32_t o = 0; o < objects.size(); ++o)
      for (const Plan::Sense *s = plan.senses.begin(o), *e = plan.senses.end(o); s != e; ++s)
        if (s->target < own.size() && cycle.derived[o]) own[s->target] = 1;
    for (uint32_t g = 0; g < plan.groups.size(); ++g)
      for (const Plan::Batch& b : plan.groups[g].batches)
        for (uint32_t m = b.first; own[g] && m < b.first + b.count; ++m)
          if (cycle.member[m] && cycle.says[m + 1] != cycle.says[m]) cycle.comps[cycle.member[m] - 1].asksLate = true;
  }
  cycle.recipeOf.assign(vals.size(), 0);
  cycle.knot.assign(objects.size(), kNone32);
  cycle.apart.assign(plan.groups.size(), 0);
  for (uint32_t g = 0; g < plan.groups.size(); ++g)
    for (const Plan::Batch& b : plan.groups[g].batches)
      for (uint32_t m = b.first; m < b.first + b.count; ++m) cycle.apart[g] |= !cycle.member[m];
  for (uint32_t g = 0; g < 32 && g < plan.groups.size() && program->numMembers == plan.members.size(); ++g) {
    if (plan.wide() && g == 31) break;  // (the bit of all the others)
    bool quick = true;
    for (uint32_t i = 0; i < cycle.comps.size(); ++i)
      quick = quick && !((program->components[i].groups >> g & 1) && cycle.comps[i].asksLate);
    cycle.quick |= uint32_t(quick) << g;
  }
  findPlain();
}

// What component i reads from outside, from vals: for its processes, or (net) for the
// combinational logic it contains. `compare`: only looks whether it is what was loaded.
// False: it is not, or it has an x or z bit.
bool Kernel::loadExternal(uint32_t i, bool net, bool compare) {
  const vd_component& c = program->components[i];
  CycleRun::Component& mine = cycle.comps[i];
  if (net && !compare && mine.blind) mine.blind = false, --cycle.blind;
  uint64_t dim = 0;
  for (uint32_t j = 0; j < c.numUniforms; ++j) {
    const uint32_t n = c.uniforms[j];
    const vd_uniform& u = program->uniforms[n];
    if ((u.net != 0) != net) continue;
    const LogicVec& v = vals[u.slot];
    uint64_t& unknown = cycle.uniforms[-1 - static_cast<ptrdiff_t>(n)];
    const uint64_t b = v.b()[u.word];
    if (u.net == 2) {  // for the views: without them for as long as it has unknown bits
      if (compare) continue;
      if (c.flow) {
        dim |= unknown = b;
        cycle.uniforms[n] = v.a()[u.word];
        continue;
      }
      if (v.b()[u.word] && !mine.blind) mine.blind = true, ++cycle.blind;
      cycle.uniforms[n] = v.a()[u.word];
      continue;
    }
    if (b && !c.flow) return false;
    dim |= b;
    if (cycle.uniforms[n] == v.a()[u.word] && unknown == b) continue;
    if (compare) return false;
    // Another component's cycle is still to come, with the value as it was when its group ran.
    for (uint32_t o = 0; o < program->numComponents; ++o)
      if (const vd_component& other = program->components[o];
          o != i && cycle.comps[o].pending &&
          std::find(other.uniforms, other.uniforms + other.numUniforms, n) != other.uniforms + other.numUniforms)
        return false;
    cycle.uniforms[n] = v.a()[u.word];
    unknown = b;
  }
  if (c.flow && !compare && mine.unknownInputs[net] != (dim != 0)) {
    const bool was = mine.unknownInputs[0] || mine.unknownInputs[1];
    mine.unknownInputs[net] = dim != 0;
    const uint64_t is = mine.unknownInputs[0] || mine.unknownInputs[1];
    cycle.dim += static_cast<uint32_t>(is) - static_cast<uint32_t>(was);
    std::memcpy(cycle.state + mine.at + vd_component::kUnknownInputs, &is, 8);
  }
  for (const uint32_t k : mine.ext[net]) {
    const vd_field& f = c.fields[k];
    for (uint32_t l = 0; l < c.lanes; ++l) {
      const LogicVec& v = vals[f.slots[l]];
      uint8_t* tile = cycle.state + cycle.comps[i].at + size_t(l / c.tileLanes) * c.tileBytes;
      if (v.b()[0]) return false;
      if (!compare)
        writeElem(tile, f, c.tileLanes, 0, l % c.tileLanes, v.a()[0]);
      else if (readElem(tile, f, c.tileLanes, 0, l % c.tileLanes) != v.a()[0])
        return false;
    }
  }
  return true;
}

// Whether the `always` blocks that have not run yet can be left as they are while components are in: none of these
// evaluates one, or writes what one hangs on. Then a write from outside is all that can run them, and it is seen
// (`mark`).
bool Kernel::mayEnter() {
  PlanRun& r = planRun;
  CycleRun& c = cycle;
  if (!r.unran) return true;
  if (c.unranSeen == r.unran) return c.unranApart;
  c.unranSeen = r.unran;
  c.unranApart = false;
  if (c.evaluated.empty()) {
    c.evaluated.assign(plan.units.size(), 0);
    for (uint32_t i = 0; i < program->numEvaluated; ++i) c.evaluated[program->evaluated[i]] = 1;
  }
  if (c.driven.start.empty()) findDrivers();
  c.wakes.assign(plan.units.size(), 0), c.wakesBy.assign(objects.size(), 0);
  std::vector<uint32_t> todo, objs;
  for (uint32_t u = plan.queuedUnits; u < plan.units.size(); ++u)
    if (!r.ran[u]) {
      if (c.evaluated[u]) return false;
      c.wakes[u] = 1;
      todo.push_back(u);
    }
  const std::vector<uint32_t> first = todo;
  while (!todo.empty()) {
    const Plan::Unit& un = plan.units[todo.back()];
    todo.pop_back();
    objs.clear();
    if (un.proc) {
      for (const std::vector<uint32_t>& ds : eventControls[codes[processes[un.id].first].ins[0].a].deps)
        objs.insert(objs.end(), ds.begin(), ds.end());
    } else {
      collectReads(assigns[un.id].expr, objs);
    }
    for (uint32_t o : objs) {
      o = rep(o);
      if (std::exchange(c.wakesBy[o], 1)) continue;
      if (c.captured[o]) return false;
      for (const uint32_t *u = c.driven.begin(o), *e = c.driven.end(o); u != e; ++u)
        if (!std::exchange(c.wakes[*u], 1)) todo.push_back(*u);
    }
  }
  for (uint32_t u : first)
    eachDriven(u, [&](uint32_t o, uint32_t) { c.derived[o] = 0; });  // vals has it (Kernel::touch)
  dumpWatch.made = false;                                            // (a dump looks for it elsewhere)
  return c.unranApart = true;
}

// An `always` block of the sweep runs for the first time: from now on its variables are functions of what it reads.
void Kernel::firstRun(uint32_t unit) {
  planRun.ran[unit] = 1;
  --planRun.unran;
  CycleRun& c = cycle;
  if (!c.unranSeen) return;
  c.unranSeen = 0;
  if (!c.unranApart) return;
  for (uint32_t u = plan.queuedUnits; u < plan.units.size(); ++u)
    if (plan.units[u].id != kNone32 && plan.units[u].proc)
      eachDriven(u, [&](uint32_t o, uint32_t) { c.derived[o] = 2; });
  dumpWatch.made = false;
  // What was found of the logic without them.
  c.recipes.clear();
  std::fill(c.recipeOf.begin(), c.recipeOf.end(), 0);
  std::fill(c.knot.begin(), c.knot.end(), kNone32);
  std::fill(c.seen.begin(), c.seen.end(), 0), std::fill(c.low.begin(), c.low.end(), 0);
  c.seenCount = 0;
  c.nets.start.assign(1, 0), c.units.start.assign(1, 0);
  c.nets.list.clear(), c.units.list.clear();
}

// `width` bits from bit `from` of `src` to bit `to` of `dst`.
static void copyBits(uint8_t* dst, uint32_t to, const uint8_t* src, uint32_t from, uint32_t width) {
  while (width) {
    if (to % 8 == 0 && from % 8 == 0 && width >= 8) {
      const uint32_t bytes = width / 8;
      std::memcpy(dst + to / 8, src + from / 8, bytes);
      to += 8 * bytes, from += 8 * bytes, width -= 8 * bytes;
      continue;
    }
    const uint8_t bit = static_cast<uint8_t>(1u << to % 8);
    dst[to / 8] = static_cast<uint8_t>(src[from / 8] >> from % 8 & 1 ? dst[to / 8] | bit : dst[to / 8] & ~bit);
    ++to, ++from, --width;
  }
}

// Component i's variables from vals into its tiles: only while nothing waits to change them, and
// only if none has an x or z bit.
bool Kernel::enterCycles(uint32_t i) {
  if (planRun.unarmed || !mayEnter()) return false;
  if (planRun.sweepDirty || planRun.sweepQueued)
    return cycle.afterSweep = true, false;  // (planEvent: a bench that writes the inputs right after the clock)
  if ((dump.requested && plan.shows) || !objOverrides.empty() || !afterForce_.empty()) return false;
  // A write of one of their variables that is still to come would make it leave at once, and what its
  // groups write too late: after that write, not beside it.
  if (sched.anyNba([&](const Event& ev) { return ev.kind == Event::Nba && cycle.captured[rep(ev.a)]; }))
    return cycle.afterSweep = true, false;
  if (!loadExternal(i, true, false)) return false;
  const vd_component& c = program->components[i];
  CycleRun::Component& x = cycle.comps[i];
  x.unknown = c.flow;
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
        if (wide(f)) {
          const LogicVec& cell = vals[f.slots[l] + r];
          std::memcpy(widePlace(tile, f, r), f.kind == vd_field::Unknown ? cell.b() : cell.a(), f.bytes);
          continue;
        }
        if (f.kind == vd_field::Const) {
          v = f.consts[l];
        } else {
          const LogicVec& cell = vals[f.slots[l] + r];
          v = f.kind == vd_field::Unknown ? cell.b()[0] : cell.a()[0];
          if (f.kind == vd_field::Unknown && v) x.unknown = true;
          if (f.kind == vd_field::Reg && cell.b()[0] && !c.flow) return false;
        }
        writeElem(tile, f, c.tileLanes, r, l % c.tileLanes, v);
      }
    }
  }
  for (uint32_t k = 0; k < c.numFields; ++k)
    if (const vd_field& f = c.fields[k]; f.kind == vd_field::Last) {
      cycle.state[x.at + f.offset] = planRun.last[f.objs[0]];
    } else if (f.kind == vd_field::Held) {
      copyBits(cycle.state + x.at + f.offset, 0, reinterpret_cast<const uint8_t*>(vals[f.slots[0]].a()), f.depth,
               f.width);
      copyBits(cycle.state + x.at + c.fields[k + 1].offset, 0, reinterpret_cast<const uint8_t*>(vals[f.slots[0]].b()),
               f.depth, f.width);
    }
  if (c.wokenAt) std::memset(cycle.state + x.at + c.wokenAt, 0, 8 * ((plan.groups.size() - 31 + 63) / 64));
  if (cycle.listed && c.edges)
    c.edges(cycle.state + x.at, cycle.uniforms, 1, 2, 0);  // what the lists name now: the next value is a change
  x.in = true;
  x.pending = false;
  ++cycle.entered;
  hot.lazy = cycle.hide = ++cycle.active == cycle.comps.size();
  if (cycle.hide) {  // vals is right as it is
    ++cycle.epoch;
    std::fill(cycle.touched.begin(), cycle.touched.end(), cycle.epoch);
  }
  return true;
}

// One lane of a register or a memory into vals; what reads it is marked.
void Kernel::settleLane(uint32_t comp, uint32_t field, uint32_t lane, bool tell) {
  const vd_component& c = program->components[comp];
  const vd_field& f = c.fields[field];
  const vd_field* unknown =
      (f.kind == vd_field::Memory && cycle.comps[comp].unknown) || (f.kind == vd_field::Reg && c.flow) ? &f + 1
                                                                                                       : nullptr;
  const uint8_t* tile = cycle.state + cycle.comps[comp].at + size_t(lane / c.tileLanes) * c.tileBytes;
  const auto told = [&](uint32_t obj, const Change& change) {
    if (!tell) return;
    if (plan.ofCell(obj)) planRun.cellsMoved = true;
    markReaders(obj, change);
  };
  if (f.kind == vd_field::Bits) {
    const uint64_t v = readElem(tile, f, c.tileLanes, 0, lane % c.tileLanes);
    for (uint32_t b = 0; b < f.depth; ++b) {
      LogicVec& cell = vals[f.slots[size_t(lane) * f.depth + b]];
      if (cell.a()[0] == (v >> b & 1) && !cell.b()[0]) continue;
      cell.a()[0] = v >> b & 1;
      cell.b()[0] = 0;
      told(f.objs[size_t(lane) * f.depth + b], {0, 0, 1});
    }
    return;
  }
  for (uint32_t r = 0; wide(f) && r < f.depth; ++r) {
    LogicVec& cell = vals[f.slots[lane] + r];
    const uint8_t *a = widePlace(const_cast<uint8_t*>(tile), f, r),
                  *b = widePlace(const_cast<uint8_t*>(tile), *unknown, r);
    if (!std::memcmp(cell.a(), a, f.bytes) && !std::memcmp(cell.b(), b, f.bytes)) continue;
    std::memcpy(cell.a(), a, f.bytes);
    std::memcpy(cell.b(), b, f.bytes);
    told(f.objs[lane], {f.slots[lane] + r - staticSlot_[f.objs[lane]]});
  }
  for (uint32_t r = 0; !wide(f) && r < f.depth; ++r) {
    uint64_t a = readElem(tile, f, c.tileLanes, r, lane % c.tileLanes),
             b = unknown ? readElem(tile, *unknown, c.tileLanes, r, lane % c.tileLanes) : 0;
    LogicVec& cell = vals[f.slots[lane] + r];
    uint64_t diff = (cell.a()[0] ^ a) | (cell.b()[0] ^ b);
    if (!diff) continue;
    cell.a()[0] = a;
    cell.b()[0] = b;
    told(f.objs[lane], {f.slots[lane] + r - staticSlot_[f.objs[lane]], 0, diff});
  }
}

// The registers that lead to a variable somebody waits for, in the order their processes' non-
// blocking writes would have been made.
void Kernel::settleLeads(bool tell) {
  for (uint32_t i = 0; i < program->numLeads; ++i) {
    const uint32_t* l = program->leads + 3 * size_t(i);
    if (cycle.comps[l[0]].in) settleLane(l[0], l[1], l[2], tell);
  }
}

void Kernel::settleAll(uint32_t i) {
  const vd_component& c = program->components[i];
  for (uint32_t k = 0; k < c.numFields; ++k)
    if (c.fields[k].kind <= vd_field::Bits)
      for (uint32_t l = 0; l < c.lanes; ++l) settleLane(i, k, l);
    else if (c.fields[k].kind == vd_field::Last)
      planRun.last[c.fields[k].objs[0]] = cycle.state[cycle.comps[i].at + c.fields[k].offset];
}

// vals takes the components' values; what reads them in the sweep is marked.
void Kernel::settleCycles() {
  if (!cycle.stale) return;
  cycle.stale = false;
  for (uint32_t i = 0; i < program->numComponents; ++i)
    if (cycle.comps[i].in) settleAll(i);
}

void Kernel::loadHeld(uint32_t obj) {
  for (const auto& [i, k] : cycle.held.at(obj)) {
    const vd_field* f = program->components[i].fields + k;
    LogicVec& cell = vals[f->slots[0]];
    copyBits(reinterpret_cast<uint8_t*>(cell.a()), f->depth, cycle.state + cycle.comps[i].at + f->offset, 0, f->width);
    copyBits(reinterpret_cast<uint8_t*>(cell.b()), f->depth, cycle.state + cycle.comps[i].at + f[1].offset, 0,
             f->width);
  }
}

// All the logic that may be evaluated now (whenWanted), from what vals has when `load` has filled it, without an event.
// The rest keeps its value, however the variables that it waits for move on the way: they are brought up to date, and
// do not change now.
template <class Fn>
void Kernel::sweepAnew(Fn&& load) {
  PlanRun& r = planRun;
  const bool queued = std::exchange(r.sweepQueued, true);
  const std::vector<uint64_t> armed = r.armed;
  for (uint32_t u = plan.queuedUnits; u < plan.units.size(); ++u)
    if (plan.units[u].id != kNone32 && whenWanted(u) != Wanted::Evaluate) r.armed[u >> 6] &= ~(uint64_t(1) << (u & 63));
  load();
  VAMS_DASSERT(!cycle.hide);  // (then nothing would be marked: Kernel::mark)
  for (size_t w = plan.queuedUnits / 64; w < r.armed.size(); ++w)
    r.dirty[w] |= r.armed[w], r.sweepDirty |= r.armed[w] != 0;
  if (r.sweepDirty) runSweep();
  r.armed = armed, r.sweepQueued = queued;
}

// A component is about to leave: vals and the whole sweep as if none had been in.
void Kernel::unhide() {
  cycle.fresh = 0;
  if (!cycle.hide) return;
  endQuiet();
  cycle.hide = false;
  hot.lazy = 0;
  std::vector<CycleRun::Before> before;
  before.swap(cycle.before);
  for (CycleRun::Before& b : before) std::swap(vals[b.slot], b.value);
  sweepAnew([&] {
    for (uint32_t i = 0; i < program->numComponents; ++i) settleAll(i);
    for (auto& [o, at] : cycle.held) loadHeld(o);
    cycle.stale = false;
  });
  if (settled_) unsettle();
  for (CycleRun::Before& b : before) {  // ... and what was written since is still to come
    std::swap(vals[b.slot], b.value);
    markReaders(b.obj, {b.elem}, true);
  }
}

// ... and the logic that reads them, at once. (While something else waits for a sweep vals is
// not behind: whoever changed it had it settled first, and a cycle after that settles itself.)
void Kernel::settleForReaders() {
  if (!cycle.stale || cycle.hide) return;
  runsHere();
  const Whole whole{finished};
  const bool queued = std::exchange(planRun.sweepQueued, true);  // no event for it
  settleCycles();
  if (planRun.sweepDirty) runSweep();
  planRun.sweepQueued = queued;
}

// The groups of a component that has left have run on vals after all, and what they have written with `<=` stands at the end
// of the queue, from `first` on. It gets the place of the cycle that it is instead of: ahead of what others have scheduled
// behind that. (A clock of the design's own is among it, and who it wakes comes before who they wake.) Where the cycle has its turn
// just now, it goes before all that is left of the region: what others write there may wake a process that reads it.
void Kernel::takeCyclePlace(uint32_t first) {
  EventQueue<Event>::List &later = sched.list(now, sim::Region::Nba), &due = sched.list(now);
  const uint32_t n = later.size - first;
  if (!n) return;
  const auto isIt = [&](const Event& ev) {
    return ev.kind == Event::Cycle && ev.b == cycle.waits;
  };
  if (Event* const at = std::find_if(later.items + later.head, later.items + first, isIt); at != later.items + first)
    return void(std::rotate(at, later.items + first, later.items + later.size));
  const uint32_t at =
      cycle.hasTurn ? due.head
                    : static_cast<uint32_t>(std::find_if(due.items + due.head, due.items + due.size, isIt) - due.items);
  if (at == due.size) return;  // (it has no event, or is for a later time; or nothing is left)
  const uint32_t ahead = at - due.head;  // (the list may move its events to make room)
  for (uint32_t i = first; i < first + n; ++i) due.push() = later.items[i];
  std::rotate(due.items + due.head + ahead, due.items + due.size - n, due.items + due.size);
  later.size = first;
}

// What must be true when a component leaves, so that nobody can tell that it has. It may have to at any moment: between two events, in the
// turn of its cycle (cycleWaits), in the middle of a statement (capturedWrite, keepForLogic, $dumpon, `force`).
//
//   1. vals has what the last cycle wrote, and the logic what follows from it: settleForReaders, unhide.
//   2. A group that ran, and whose cycle is still to come, computes with what it read when it ran, older nets too: runPendingInCells.
//   3. What it writes comes once: at the place of the cycle in the queue, or `#d` after the group ran (takeCyclePlace).
//      NOT KEPT in the turn of the cycle, when nothing stands behind it: these writes come after the components that stay have written and
//      woken others. To put them first is not enough, for a latch of the logic then sees the `<=` of one round one after the other. All of
//      them have to be written before anybody hears of one.
//   4. Who waits for a change hears of it once, and before all that came after it: units with events of their own in that moment, the sweep
//      here (unhide). NOT KEPT for every block of the sweep that keeps its value (tests/run/digital_udp_readers.v with VERA_DIG_SHAKE=1).
//   5. A variable of an `always @*` block that somebody else has written keeps that until the block runs again. NOT KEPT: sweepAnew computes
//      it anew, and so do the kernels while the component is in.
//   6. An edge of a clock that the design makes itself counts once: planRun.last. Over a net it may not have been found yet: here, at the end.
//   7. Who stays takes the newer nets at his next edge: netLater (sweepEvent).
//   8. A place in a list of events is counted from its head; the list may move with each push.
//   9. The Cycle event that is left finds nobody who waits for it, and does nothing: cycleEvent.
//
// And when one enters (enterCycles): nothing is to come that writes its variables, the logic has settled, no register has an x, and what the
// event lists name has the value from which the next change counts. VERA_DIG_SHAKE (kernel.cpp) tries all this at moments that it draws.
//
// Component i goes back to vals, for `wait` runs of its groups and twice as long the next time.
// Those that lead to watched variables go together: the order of their events is one. So do all of a design with delays.
void Kernel::leaveCycles(uint32_t i) {
  unhide();
  settleForReaders();
  for (uint32_t j = 0; j < cycle.comps.size(); ++j) {
    CycleRun::Component& x = cycle.comps[j];
    if (!x.in || (j != i && !plan.delays.on && !(x.leads && cycle.comps[i].leads))) continue;
    x.in = false;  // first: a process that writes a variable of the component with `=` would make it leave again
    --cycle.active;
    if (x.pending) {
      const uint32_t first = sched.list(now, sim::Region::Nba).size;
      runPendingInCells(j);
      takeCyclePlace(first);
    }
    x.pending = false;
    x.pause();
  }
  // A clock of the design's own over a net, which has moved since its edges were looked for: the sweeps here were silent.
  for (uint32_t o = 0; o < objects.size(); ++o)
    if (plan.senses.begin(o) != plan.senses.end(o) && staticSlot_[o] != kNone32 &&
        planRun.last[o] != static_cast<uint8_t>(vals[staticSlot_[o]].bit(0)))
      notify(o, {}, false);
}

void Kernel::leaveAll() {
  for (uint32_t i = 0; i < cycle.comps.size(); ++i)
    if (cycle.comps[i].in) leaveCycles(i);
}
void Kernel::mayReturn() {
  for (CycleRun::Component& x : cycle.comps) x.wait = 0, x.backoff = 1;
}

// The groups that ran, but whose cycle is still to come, on vals after all: with what component i
// read from outside when they ran. What they print has been printed (Kernel::say). Of a group whose
// turn it is just now only the processes that came before: the others run after this.
void Kernel::runPendingInCells(uint32_t i) {
  std::vector<std::pair<uint32_t, LogicVec>> saved;
  auto put = [&](uint32_t slot, uint64_t a, uint64_t b, uint32_t word = 0) {
    LogicVec& cell = vals[slot];
    if (cell.a()[word] == a && cell.b()[word] == b) return;
    saved.emplace_back(slot, cell);
    cell.a()[word] = a;
    cell.b()[word] = b;
  };
  const vd_component& c = program->components[i];
  CycleRun::Component& x = cycle.comps[i];
  auto outside = [&](bool net) {
    for (uint32_t j = 0; j < c.numUniforms; ++j)
      if (const vd_uniform& u = program->uniforms[c.uniforms[j]]; u.net == uint32_t(net))
        put(u.slot, cycle.uniforms[c.uniforms[j]], cycle.uniforms[-1 - static_cast<ptrdiff_t>(c.uniforms[j])], u.word);
    for (uint32_t k = 0; k < c.numFields; ++k) {
      const vd_field& f = c.fields[k];
      if (f.kind != (net ? vd_field::ExtNet : vd_field::ExtRun)) continue;
      for (uint32_t l = 0; l < c.lanes; ++l)
        put(f.slots[l],
            readElem(cycle.state + x.at + size_t(l / c.tileLanes) * c.tileBytes, f, c.tileLanes, 0, l % c.tileLanes),
            0);
    }
  };
  auto restore = [&] {
    for (size_t n = saved.size(); n-- > 0;) vals[saved[n].first] = std::move(saved[n].second);
    saved.clear();
  };
  auto silently = [&](auto&& sweep) {  // there and back: nobody's clock moves
    const bool still = std::exchange(cycle.still, true), queued = std::exchange(planRun.sweepQueued, true);
    sweep();
    cycle.still = still, planRun.sweepQueued = queued;
  };
  // The sweeps here are silent, and some blocks are not evaluated in them (whenWanted): one that has never run, or that keeps its value
  // until something it names changes. What such a one waits for, as it is now: if it is another value at the end, the block has to hear.
  std::vector<std::pair<uint32_t, std::vector<LogicVec>>> deaf;
  auto awaited = [&](uint32_t u) {
    std::vector<LogicVec> v;
    for (const std::vector<uint32_t>& ds : eventControls[codes[processes[plan.units[u].id].first].ins[0].a].deps)
      for (uint32_t o : ds)
        if (o = rep(o); staticSlot_[o] != kNone32)
          for (uint32_t e = 0; e < objects[o].count; ++e) v.push_back(vals[staticSlot_[o] + e]);
    return v;
  };
  if (cycle.netLater)
    for (uint32_t u = plan.queuedUnits; u < plan.units.size(); ++u)
      if (plan.units[u].id != kNone32 && plan.units[u].proc && whenWanted(u) != Wanted::Evaluate)
        deaf.emplace_back(u, awaited(u));
  std::vector<std::pair<uint32_t, LogicVec>> later;  // (what does not follow from the inputs alone: Plan::Keep)
  // What waits for the sweep does so still when both are over: a block may wait for a change that they undo and make.
  std::vector<uint64_t> dirty;
  std::vector<std::pair<uint32_t, LogicVec>> logic;  // as it is: what was written since it has settled is still to come
  if (cycle.netLater) {  // the logic has settled on newer inputs since they ran: back to theirs for a moment
    if (std::exchange(planRun.sweepDirty, false)) dirty.assign(planRun.dirty.size(), 0), dirty.swap(planRun.dirty);
    for (auto& [o, at] : cycle.held) {
      for (uint32_t e = 0; e < objects[o].count; ++e) later.emplace_back(staticSlot_[o] + e, vals[staticSlot_[o] + e]);
      loadHeld(o);
    }
    for (uint32_t u = plan.queuedUnits; u < plan.units.size(); ++u)
      if (plan.units[u].id != kNone32)
        eachDriven(u, [&](uint32_t o, uint32_t e) {
          if (staticSlot_[o] == kNone32) return;
          for (uint32_t n = e == kNone32 ? 0 : e, end = e == kNone32 ? objects[o].count : e + 1; n < end; ++n)
            logic.emplace_back(staticSlot_[o] + n, vals[staticSlot_[o] + n]);
        });
    outside(true);
    silently([&] { sweepAnew([] {}); });
    restore();
  }
  outside(false);
  x.pending = false;
  const uint64_t savedNow = std::exchange(now, x.firedAt);  // what they write comes so long after that
  std::vector<std::shared_ptr<Frame>>* savedFrames = curFrames;
  const uint32_t savedThread = curThread, savedScope = curScope;
  auto isWoken = [&](uint32_t g) {
    if (!plan.wide() || g < 31) return true;
    uint64_t w;
    std::memcpy(&w, cycle.state + x.at + c.wokenAt + 8 * size_t((g - 31) / 64), 8);
    return (w >> (g - 31) % 64 & 1) != 0;
  };
  const uint32_t group = std::exchange(cycle.group, kNone32);
  cycle.told = true;
  for (uint32_t g = 0; g < plan.groups.size(); ++g) {
    if (!(x.fired >> plan.bitOf(g) & 1) || !isWoken(g)) continue;
    bool before = true;
    for (const Plan::Batch& b : plan.groups[g].batches)
      for (uint32_t m = b.first; m < b.first + b.count && !finished; ++m) {
        before = before && !(g == group && m == cycle.turn);
        if (before && cycle.member[m] == i + 1) runBody(processes[plan.members[m]].first);
      }
  }
  cycle.told = false, cycle.group = group, now = savedNow;
  curFrames = savedFrames, curThread = savedThread, curScope = savedScope;
  restore();
  if (!cycle.netLater) return;
  for (auto* was : {&logic, &later})
    for (auto& [slot, v] : *was) vals[slot] = std::move(v);
  silently([&] {  // what the processes have written with `=`
    if (planRun.sweepDirty) runSweep();
  });
  for (size_t w = 0; w < dirty.size(); ++w) planRun.dirty[w] |= dirty[w];
  planRun.sweepDirty = planRun.sweepDirty || !dirty.empty();
  for (const auto& [unit, was] : deaf)
    if (awaited(unit) != was) mark(unit);
}

// Whether a memory still has a word with x or z bits: the kernel then looks at two planes.
void Kernel::lookForUnknown(uint32_t i) {
  CycleRun::Component& x = cycle.comps[i];
  const vd_component& c = program->components[i];
  if (!x.unknown || c.flow) return;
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

// Whether the next cycle of component i in the `fired` groups writes no x or z bit (0: it does), and comes to no system
// task (2: it does).
uint64_t Kernel::cycleAllowed(uint32_t i, uint32_t fired) {
  const vd_component& c = program->components[i];
  if (!c.mayStop) return true;
  const vd_cycle_fn check = cycle.comps[i].unknown && c.checkUnknown ? c.checkUnknown : c.check;
  return check(cycle.state + cycle.comps[i].at, cycle.uniforms, tilesOf(c), 1, fired);
}

// `cycles` cycles of all the tiles of a component. The tiles know nothing of one another, so a
// long run is shared out among VERA_DIG_THREADS threads (default: one, and no others are made).
uint64_t Kernel::runTiles(const vd_component& c, vd_cycle_fn run, uint8_t* tiles, uint64_t cycles, uint32_t fired) {
  const uint64_t count = tilesOf(c);
  if (cycle.threads < 2 || count < 2 || double(cycles) * double(count) * c.tileBytes < 4e6)
    return run(tiles, cycle.uniforms, count, cycles, fired);
  if (!cycle.workers) cycle.workers = std::make_shared<Workers>(cycle.threads);
  const uint64_t parts = cycle.workers->size();
  std::vector<uint64_t> done(parts, cycles);  // how far each got: all do as many as the first to stop
  cycle.workers->run([&](unsigned p) {
    const uint64_t from = count * p / parts, to = count * (p + 1) / parts;
    if (from < to) done[p] = run(tiles + from * c.tileBytes, cycle.uniforms, to - from, cycles, fired);
  });
  return *std::min_element(done.begin(), done.end());
}

// Up to `cycles` cycles of component i; how many were done (the state is the one after that
// many). The first one is known to be allowed.
uint64_t Kernel::runCycles(uint32_t i, uint64_t cycles, uint32_t fired, bool watched) {
  const vd_component& c = program->components[i];
  CycleRun::Component& x = cycle.comps[i];
  uint8_t* tiles = cycle.state + x.at;
  const size_t bytes = size_t(c.tileBytes) * tilesOf(c);
  if (c.flow) return (watched ? c.single : c.run)(tiles, cycle.uniforms, 1, cycles, fired);
  const vd_cycle_fn run = x.unknown && c.runUnknown ? c.runUnknown : c.run;
  const bool keep = c.mayStop && cycles > 1;
  if (keep) {
    if (cycle.saved.size() < cycle.bytes) cycle.saved.resize(cycle.bytes);
    std::memcpy(cycle.saved.data() + x.at, tiles, bytes);
  }
  for (uint64_t n = cycles;;) {
    uint64_t done = runTiles(c, run, tiles, n, fired);
    if (done == n) return n;
    std::memcpy(tiles, cycle.saved.data() + x.at, bytes);  // some tile stopped: all of them to that cycle
    n = done;
  }
}

// A thread has written a variable that a component holds: the component leaves its kernel with
// the variable as it was (its processes may have run already), then the new value stands.
void Kernel::capturedWrite(uint32_t obj, uint32_t elem) {
  const uint32_t holder = cycle.captured[obj] - 1u;  // or kNone32 - 1: a memory they only read
  const uint32_t first = staticSlot_[obj] + (elem == kNone32 ? 0 : elem), n = elem == kNone32 ? objects[obj].count : 1;
  std::vector<LogicVec> written(vals.begin() + first, vals.begin() + first + n);
  for (uint32_t i = 0; i < cycle.comps.size(); ++i)
    if (cycle.comps[i].in && (i == holder || holder >= cycle.comps.size())) {
      settleAll(i);
      leaveCycles(i);
    }
  for (uint32_t i = 0; i < n; ++i) vals[first + i] = std::move(written[i]);
}

// `repeat (n) begin #5 clk = 1; #5 clk = 0; end`: at the head of the loop, with nothing else to
// do before `limit`, the next cycles are the components' alone. The thread sleeps through them.
bool Kernel::clockWindow(Thread& th, uint32_t code) {
  const CycleRun& c = cycle;
  if (c.active != c.comps.size() || c.queued || program->numMembers != plan.members.size() || program->numLeads ||
      !segment_ || !sched.idleNow() || monitor.active || !fmonitors.empty() || finished || th.tid == kNone32 ||
      dumping())
    return false;
  const Plan::Clock* clock = nullptr;
  for (const Plan::Clock& x : plan.clocks)
    if (x.code == code && x.head == th.pc) clock = &x;
  if (!clock || !watchers[clock->obj].empty() || planRun.sweepDirty) return false;
  uint64_t period = 0;
  Bit from = objVal(clock->obj, 0).bit(0);
  const Bit start = from;
  bool lastFires = false;
  std::vector<uint32_t> fired;  // per step
  std::vector<uint64_t> values;
  bool some = false;
  for (const Plan::Clock::Step& s : clock->steps) {
    period += delayOf(s.delay, clock->scope);
    Bit to = s.value == 2 ? lv::invert(from) : static_cast<Bit>(s.value);
    if (from > Bit::One || to > Bit::One) return false;
    uint32_t mask = 0;
    if (from != to)
      for (const Plan::Sense* x = plan.senses.begin(clock->obj); x != plan.senses.end(clock->obj); ++x)
        if (x->edge == (to == Bit::One ? 1 : 2))
          mask |= 1u << x->target;  // (below the bit that stands for the others: Planner::clocks)
    fired.push_back(mask);
    values.push_back(to == Bit::One);
    some = some || mask;
    lastFires = mask != 0 || (from != to && plan.toLogic(clock->obj));
    from = to;
  }
  if (from != start || !some || delayOf(clock->steps[0].delay, clock->scope) == 0) return false;
  if (c.delay)
    for (const Plan::Clock::Step& t : clock->steps)
      if (!c.mayEarly || delayOf(t.delay, clock->scope) <= c.delay) return false;
  if (clock->counted && th.loops.back() < 2) return false;  // (after the last turn it goes on in this same instant)
  if (!direct_.empty()) {  // the thread is about to wait: what it changed on the way here settles, and the groups it
                           // woke run
    segment_ = false;
    runDirect();
    segment_ = true;
    if (!cycle.hide || finished || !direct_.empty() || planRun.sweepQueued || c.queued || !sched.idleNow())
      return false;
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
  if (plan.toLogic(clock->obj) && (c.comps.size() != 1 || !program->components[0].flow))
    return false;  // logic that reads the clock
  for (uint32_t i = 0; i < c.comps.size(); ++i) {
    for (uint32_t f : fired)
      if (uint32_t mine = f & program->components[i].groups) {
        if (once[i] && program->components[i].mayStop) return false;  // it could stop between the edges of a cycle
        once[i] = once[i] ? kNone32 : mine;
      }
    if (program->components[i].flow) once[i] = 0;  // (below)
    if (!once[i]) continue;
    for (uint32_t j = 0; j < program->components[i].numUniforms; ++j)
      if (program->uniforms[program->components[i].uniforms[j]].obj == clock->obj) return false;
    if (!loadExternal(i, false, false) || (once[i] != kNone32 && !cycleAllowed(i, once[i]))) return false;
    lookForUnknown(i);
    if (c.comps[i].unknown && !program->components[i].flow)
      n = std::min(n, cycle.span = std::min(2 * cycle.span, uint64_t(1) << 20));
  }
  bool say = false;  // some look for system tasks before every cycle
  for (uint32_t i = 0; i < c.comps.size(); ++i) {
    if (program->components[i].flow && !loadExternal(i, false, false)) return false;
    say = say || asks(i);
  }
  if (say) {  // a cycle that comes to one is left to the events: found before any component has done it
    std::vector<uint32_t> mine(c.comps.size(), 0);
    for (uint32_t i = 0; i < c.comps.size(); ++i) {
      const vd_component& f = program->components[i];
      for (uint32_t m : fired)
        if (m & f.groups) {
          if (mine[i]) return false;
          mine[i] = m & f.groups;
        }
      if (f.flow & vd_component::kOwnClocks) return false;
      for (uint32_t j = 0; j < f.numUniforms; ++j)
        if (program->uniforms[f.uniforms[j]].obj == clock->obj) return false;
    }
    uint64_t k = 0;
    if (c.comps.size() == 1) {
      if (cycleAllowed(0, mine[0]) != 1) return false;
      k = runCycles(0, n, mine[0]);
    } else {
      auto allowed = [&] {
        for (uint32_t i = 0; i < c.comps.size(); ++i)
          if (mine[i] && cycleAllowed(i, mine[i]) != 1) return false;
        return true;
      };
      for (; k < n && allowed(); ++k)
        for (uint32_t i = 0; i < c.comps.size(); ++i)
          if (mine[i]) runCycles(i, 1, mine[i]);
    }
    if (!k) return false;
    cycle.windowed += k;
    cycle.stale = true;
    ++cycle.epoch;
    if (clock->counted) th.loops.back() -= static_cast<int64_t>(k);
    delayThread(th, th.tid, k * period, clock->head);
    return true;
  }
  // All of them do the same number of cycles: the first to stop says how many.
  std::vector<uint32_t> order;
  for (uint32_t i = 0; i < c.comps.size(); ++i)
    if (once[i] && once[i] != kNone32 && program->components[i].mayStop) order.push_back(i);
  for (size_t at = 0; at < order.size(); ++at) {
    const uint64_t done = runCycles(order[at], n, once[order[at]]);
    if (done == n) continue;
    n = done;
    for (size_t before = 0; before < at; ++before) {  // again, from their copies, not so far
      const uint32_t i = order[before];
      std::memcpy(cycle.state + c.comps[i].at, cycle.saved.data() + c.comps[i].at,
                  size_t(program->components[i].tileBytes) * tilesOf(program->components[i]));
      runCycles(i, n, once[i]);
    }
  }
  for (uint32_t i = 0; i < c.comps.size(); ++i) {
    if (!once[i] || (once[i] != kNone32 && program->components[i].mayStop)) continue;
    if (once[i] != kNone32)
      runCycles(i, n, once[i]);
    else
      for (uint64_t k = 0; k < n; ++k)
        for (uint32_t f : fired)
          if (uint32_t mine = f & program->components[i].groups) runCycles(i, 1, mine);
  }
  auto runFlow = [&](uint32_t i) {
    const vd_component& f = program->components[i];
    vd_steps w{n, fired.size(), fired.data(), values.data(), program->numUniforms, program->numUniforms};
    for (uint32_t j = 0; j < f.numUniforms; ++j)
      if (const vd_uniform& u = program->uniforms[f.uniforms[j]]; u.obj == clock->obj)
        (u.net ? w.net : w.run) = f.uniforms[j];
    if (!(f.flow & vd_component::kOwnNets) && w.run == w.net) {  // only the steps that wake somebody
      std::vector<uint32_t> some;
      for (uint32_t m : fired)
        if (m & f.groups) some.push_back(m & f.groups);
      if (some.empty()) return;
      if (some.size() == 1) return void(f.run(cycle.state + c.comps[i].at, cycle.uniforms, 1, n, some[0]));
      w.steps = some.size(), w.fired = some.data();
      return f.window(cycle.state + c.comps[i].at, cycle.uniforms, &w);
    }
    std::vector<uint32_t> mine(fired);
    for (uint32_t& m : mine) m &= f.groups;
    w.fired = mine.data();
    f.window(cycle.state + c.comps[i].at, cycle.uniforms, &w);
  };
  // Components know nothing of one another: threads share them out. Not those that read the clock, whose value their
  // windows write among the inputs of all.
  std::vector<uint32_t> apart;
  double bytes = 0;
  for (uint32_t i = 0; i < c.comps.size(); ++i) {
    const vd_component& f = program->components[i];
    if (!f.flow) continue;
    const bool clocked = std::any_of(f.uniforms, f.uniforms + f.numUniforms,
                                     [&](uint32_t u) { return program->uniforms[u].obj == clock->obj; });
    if (clocked || cycle.threads < 2)
      runFlow(i);
    else
      apart.push_back(i), bytes += double(f.tileBytes);
  }
  if (apart.size() < 2 || double(n) * bytes < 4e6) {
    for (uint32_t i : apart) runFlow(i);
  } else {
    if (!cycle.workers) cycle.workers = std::make_shared<Workers>(cycle.threads);
    std::atomic<size_t> next = 0;
    cycle.workers->run([&](unsigned) {
      Kernel* const was = std::exchange(running, this);  // (vd_stuck)
      for (size_t at; (at = next++) < apart.size();) runFlow(apart[at]);
      running = was;
    });
  }
  cycle.windowed += n;
  cycle.stale = true;
  ++cycle.epoch;
  if (clock->counted) th.loops.back() -= static_cast<int64_t>(n);
  delayThread(th, th.tid, n * period, clock->head);
  return true;
}

}  // namespace vams::dig

// A `while` in a kernel (digital_flow_body.h) that has made more turns than a time step may have statements: the run
// ends as it does under `--run`, from where it is. A library must not end its host: the kernel goes on behind the loop,
// what it still computes is not looked at, and the host learns it from vd_lib_finished.
extern "C" void vd_stuck(uint32_t node) {
  using namespace vams::dig;
  static std::mutex one;  // (components on several threads)
  const std::lock_guard<std::mutex> hold(one);
  Kernel& k = *running;
  if (k.finished) return;
  k.reportNoProgress(node);
  k.exitCode = 3;
  k.finished = true;
  k.flushFiles();
  if (!k.onStuck) return;
  k.onStuck();
  std::_Exit(3);
}
