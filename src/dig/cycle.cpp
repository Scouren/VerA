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
#include <cstdlib>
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
// Of more than 64 bits (a `flow` has them): whole words, in one lane.
bool wide(const vd_field& f) { return f.width > 64; }
uint8_t* widePlace(uint8_t* tile, const vd_field& f, uint32_t row) { return tile + f.offset + size_t(row) * f.bytes; }
uint32_t tilesOf(const vd_component& c) { return (c.lanes + c.tileLanes - 1) / c.tileLanes; }

}  // namespace

namespace {
Kernel* running = nullptr;   // whose kernels run (a program has one)
}

void Kernel::startCycles() {
  cycle = CycleRun();
  running = this;
  if (!plan.on || !program || !program->numComponents) return;
  const char* e = std::getenv("VAMSC_DIG_CYCLES");
  if (e && e[0] == '0') return;
  if (const char* t = std::getenv("VAMSC_DIG_THREADS")) cycle.threads = static_cast<uint32_t>(std::clamp(std::atoi(t), 1, 256));
  for (uint32_t i = 0; i < program->numComponents; ++i) {
    const vd_component& c = program->components[i];
    CycleRun::Component x;
    x.at = cycle.bytes;
    for (uint32_t k = 0; k < c.numFields; ++k)
      if (const uint8_t kind = c.fields[k].kind; kind == vd_field::Unknown) x.memories = true;
      else if (kind == vd_field::ExtRun || kind == vd_field::ExtNet) x.ext[kind == vd_field::ExtNet].push_back(k);
    cycle.comps.push_back(x);
    cycle.bytes += size_t(c.tileBytes) * tilesOf(c);
  }
  for (uint32_t i = 0; i < program->numLeads; ++i) cycle.comps[program->leads[3 * size_t(i)]].leads = true;
  cycle.store.assign(cycle.bytes + 128, 0);   // eight bytes can be read at any of them
  cycle.state = cycle.store.data() + (64 - reinterpret_cast<uintptr_t>(cycle.store.data()) % 64) % 64;
  cycle.uniformStore.assign(2 * size_t(program->numUniforms) + 1, 0);
  cycle.uniforms = cycle.uniformStore.data() + program->numUniforms;
  cycle.captured.assign(objects.size(), 0);
  for (uint32_t i = 0; i < program->numCaptured; ++i) cycle.captured[program->captured[2 * size_t(i)]] = program->captured[2 * size_t(i) + 1] + 1;
  cycle.member.assign(plan.members.size(), 0);
  for (uint32_t i = 0; i < program->numMembers; ++i) cycle.member[program->members[2 * size_t(i)]] = program->members[2 * size_t(i) + 1] + 1;
  if (program->numSays) {
    cycle.says.assign(plan.members.size() + 1, 0);
    for (uint32_t i = 0; i < program->numSays; ++i) ++cycle.says[program->says[i].member + 1];
    for (size_t m = 1; m < cycle.says.size(); ++m) cycle.says[m] += cycle.says[m - 1];
  }
  bool own = false;
  for (uint32_t i = 0; i < program->numComponents; ++i) own = own || program->components[i].edges;
  cycle.delay = plan.reach(own), cycle.mayEarly = !program->numLeads && cycle.delay != ~uint64_t(0);
  cycle.named = namedByShort(), cycle.listed = std::ranges::contains(cycle.named, uint8_t(1));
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
  cycle.outOf.assign(vals.size(), 0);
  for (uint32_t i = 0; i < program->numComponents; ++i) {
    const vd_component& c = program->components[i];
    for (uint32_t k = 0; k < c.numFields; ++k)
      if (const vd_field& f = c.fields[k]; f.kind == vd_field::Held) cycle.held[f.objs[0]].push_back({i, k});
      else if (f.kind == vd_field::Out)
        for (uint32_t l = 0; l < c.lanes; ++l) {
          cycle.outs.push_back({i, k, l, static_cast<uint32_t>(cycle.viewed.size()) + f.depth * tilesOf(c) + l / c.tileLanes});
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
    if (u.net == 2) {   // for the views: without them for as long as it has unknown bits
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
      if (const vd_component& other = program->components[o]; o != i && cycle.comps[o].pending && std::find(other.uniforms, other.uniforms + other.numUniforms, n) != other.uniforms + other.numUniforms) return false;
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
      if (!compare) writeElem(tile, f, c.tileLanes, 0, l % c.tileLanes, v.a()[0]);
      else if (readElem(tile, f, c.tileLanes, 0, l % c.tileLanes) != v.a()[0]) return false;
    }
  }
  return true;
}

// Whether the `always` blocks that have not run yet can be left as they are while components are in: none of these evaluates
// one, or writes what one hangs on. Then a write from outside is all that can run them, and it is seen (`mark`).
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
      for (const std::vector<uint32_t>& ds : eventControls[codes[processes[un.id].first].ins[0].a].deps) objs.insert(objs.end(), ds.begin(), ds.end());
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
  for (uint32_t u : first) eachDriven(u, [&](uint32_t o, uint32_t) { c.derived[o] = 0; });   // vals has it (Kernel::touch)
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
    if (plan.units[u].id != kNone32 && plan.units[u].proc) eachDriven(u, [&](uint32_t o, uint32_t) { c.derived[o] = 2; });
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
  if (hot.sweepDirty || planRun.sweepQueued) return cycle.afterSweep = true, false;   // (planEvent: a bench that writes the inputs right after the clock)
  if ((dump.requested && plan.shows) || !objOverrides.empty() || !afterForce_.empty()) return false;
  // A write of one of their variables that is still to come would make it leave at once, and what its
  // groups write too late: after that write, not beside it.
  if (sched.anyNba([&](const Event& ev) { return ev.kind == Event::Nba && cycle.captured[rep(ev.a)]; })) return cycle.afterSweep = true, false;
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
      copyBits(cycle.state + x.at + f.offset, 0, reinterpret_cast<const uint8_t*>(vals[f.slots[0]].a()), f.depth, f.width);
      copyBits(cycle.state + x.at + c.fields[k + 1].offset, 0, reinterpret_cast<const uint8_t*>(vals[f.slots[0]].b()), f.depth, f.width);
    }
  if (c.wokenAt) std::memset(cycle.state + x.at + c.wokenAt, 0, 8 * ((plan.groups.size() - 31 + 63) / 64));
  if (cycle.listed && c.edges) c.edges(cycle.state + x.at, cycle.uniforms, 1, 2, 0);   // what the lists name now: the next value is a change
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
void Kernel::settleLane(uint32_t comp, uint32_t field, uint32_t lane, bool tell) {
  const vd_component& c = program->components[comp];
  const vd_field& f = c.fields[field];
  const vd_field* unknown = (f.kind == vd_field::Memory && cycle.comps[comp].unknown) || (f.kind == vd_field::Reg && c.flow) ? &f + 1 : nullptr;
  const uint8_t* tile = cycle.state + cycle.comps[comp].at + size_t(lane / c.tileLanes) * c.tileBytes;
  if (f.kind == vd_field::Bits) {
    const uint64_t v = readElem(tile, f, c.tileLanes, 0, lane % c.tileLanes);
    for (uint32_t b = 0; b < f.depth; ++b) {
      LogicVec& cell = vals[f.slots[size_t(lane) * f.depth + b]];
      if (cell.a()[0] == (v >> b & 1) && !cell.b()[0]) continue;
      cell.a()[0] = v >> b & 1;
      cell.b()[0] = 0;
      if (tell) markReaders(f.objs[size_t(lane) * f.depth + b], 0, 1);
    }
    return;
  }
  for (uint32_t r = 0; wide(f) && r < f.depth; ++r) {
    LogicVec& cell = vals[f.slots[lane] + r];
    const uint8_t *a = widePlace(const_cast<uint8_t*>(tile), f, r), *b = widePlace(const_cast<uint8_t*>(tile), *unknown, r);
    if (!std::memcmp(cell.a(), a, f.bytes) && !std::memcmp(cell.b(), b, f.bytes)) continue;
    std::memcpy(cell.a(), a, f.bytes);
    std::memcpy(cell.b(), b, f.bytes);
    if (tell) markReaders(f.objs[lane], f.slots[lane] + r - staticSlot_[f.objs[lane]], ~uint64_t(0));
  }
  for (uint32_t r = 0; !wide(f) && r < f.depth; ++r) {
    uint64_t a = readElem(tile, f, c.tileLanes, r, lane % c.tileLanes), b = unknown ? readElem(tile, *unknown, c.tileLanes, r, lane % c.tileLanes) : 0;
    LogicVec& cell = vals[f.slots[lane] + r];
    uint64_t diff = (cell.a()[0] ^ a) | (cell.b()[0] ^ b);
    if (!diff) continue;
    cell.a()[0] = a;
    cell.b()[0] = b;
    if (tell) markReaders(f.objs[lane], f.slots[lane] + r - staticSlot_[f.objs[lane]], diff);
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
    copyBits(reinterpret_cast<uint8_t*>(cell.b()), f->depth, cycle.state + cycle.comps[i].at + f[1].offset, 0, f->width);
  }
}

// Logic that keeps its value until what it names changes (Plan::shortList) has it, however the rest moves until the caller puts back what
// this returns: that rest is brought up to date, and does not change now.
std::vector<uint64_t> Kernel::keepShort() {
  if (!cycle.listed) return {};
  std::vector<uint64_t> armed = planRun.armed;
  for (uint32_t u = plan.queuedUnits; u < plan.units.size(); ++u)
    if (plan.units[u].id != kNone32 && plan.shortUnit(u)) planRun.armed[u >> 6] &= ~(uint64_t(1) << (u & 63));
  planRun.kept = true;
  return armed;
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
  const bool queued = std::exchange(planRun.sweepQueued, true);
  const std::vector<uint64_t> armed = keepShort();
  for (uint32_t i = 0; i < program->numComponents; ++i) settleAll(i);
  for (auto& [o, at] : cycle.held) loadHeld(o);
  cycle.stale = false;
  for (uint32_t u = plan.queuedUnits; u < plan.units.size(); ++u)
    if (plan.units[u].id != kNone32 && planRun.ran[u] && !plan.shortUnit(u)) mark(u);
  if (hot.sweepDirty) runSweep();
  if (cycle.listed) planRun.armed = armed, planRun.kept = false;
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
    x.in = false;   // first: a process that writes a variable of the component with `=` would make it leave again
    --cycle.active;
    if (x.pending) runPendingInCells(j);
    x.pending = false;
    x.wait = x.backoff;
    x.backoff = std::min<uint64_t>(x.backoff * 2, 1024);
  }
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
      if (const vd_uniform& u = program->uniforms[c.uniforms[j]]; u.net == uint32_t(net)) put(u.slot, cycle.uniforms[c.uniforms[j]], cycle.uniforms[-1 - static_cast<ptrdiff_t>(c.uniforms[j])], u.word);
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
  auto sweepAll = [&] {   // there and back: nobody's clock moves
    const bool still = std::exchange(cycle.still, true);
    const bool queued = std::exchange(planRun.sweepQueued, true);
    std::vector<uint64_t> armed = keepShort();
    for (uint32_t u = plan.queuedUnits; u < plan.units.size(); ++u)
      if (plan.units[u].id != kNone32 && planRun.ran[u] && !plan.shortUnit(u)) mark(u);
    runSweep();
    if (cycle.listed) planRun.armed = std::move(armed), planRun.kept = false;
    planRun.sweepQueued = queued;
    cycle.still = still;
  };
  std::vector<std::pair<uint32_t, LogicVec>> later;   // (what does not follow from the inputs alone: Plan::shortList)
  if (cycle.netLater) {   // the logic has settled on newer inputs since they ran: back to theirs for a moment
    for (auto& [o, at] : cycle.held) {
      for (uint32_t e = 0; e < objects[o].count; ++e) later.emplace_back(staticSlot_[o] + e, vals[staticSlot_[o] + e]);
      loadHeld(o);
    }
    outside(true);
    sweepAll();
    restore();
  }
  outside(false);
  x.pending = false;
  const uint64_t savedNow = std::exchange(now, x.firedAt);   // what they write comes so long after that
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
  for (auto& [slot, v] : later) vals[slot] = std::move(v);
  sweepAll();
  for (uint32_t o = 0; o < objects.size(); ++o)   // a clock that a change still to be told of moved: the sweeps here were silent
    if (plan.senses.begin(o) != plan.senses.end(o) && staticSlot_[o] != kNone32 && planRun.last[o] != static_cast<uint8_t>(vals[staticSlot_[o]].bit(0))) notify(o, 0, 0);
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

uint32_t Kernel::groupBit(uint32_t i, uint32_t group) {
  if (!plan.wide() || group < 31) return 1u << group;
  uint64_t w;
  uint8_t* p = cycle.state + cycle.comps[i].at + program->components[i].wokenAt + 8 * size_t((group - 31) / 64);
  std::memcpy(&w, p, 8);
  w |= uint64_t(1) << (group - 31) % 64;
  std::memcpy(p, &w, 8);
  return 1u << 31;
}
bool Kernel::dropBit(uint32_t i, uint32_t group) {
  if (!plan.wide() || group < 31) return false;
  uint8_t* p = cycle.state + cycle.comps[i].at + program->components[i].wokenAt;
  bool some = false;
  for (uint32_t n = 31; n < plan.groups.size(); n += 64, p += 8) {
    uint64_t w;
    std::memcpy(&w, p, 8);
    if (group >= n && group < n + 64) w &= ~(uint64_t(1) << (group - n));
    std::memcpy(p, &w, 8);
    some = some || w;
  }
  return some;
}
void Kernel::fireWoken(uint32_t mask) {
  for (uint32_t m = plan.wide() ? mask & ~(1u << 31) : mask; m; m &= m - 1) fire(static_cast<uint32_t>(std::countr_zero(m)));
  if (!plan.wide() || !(mask >> 31)) return;
  std::vector<uint32_t> woken;
  for (uint32_t i = 0; i < cycle.comps.size(); ++i) {
    if (!program->components[i].wokenAt) continue;
    uint8_t* p = cycle.state + cycle.comps[i].at + program->components[i].wokenAt;
    for (uint32_t n = 31; n < plan.groups.size(); n += 64, p += 8) {
      uint64_t w;
      std::memcpy(&w, p, 8);
      std::memset(p, 0, 8);
      for (; w; w &= w - 1) woken.push_back(n + static_cast<uint32_t>(std::countr_zero(w)));
    }
  }
  for (uint32_t g : woken) fire(g);
}

// A group ran. The components that take their processes in it compute their cycle in the Nba
// region; the processes of the others (Component::in false) run on vals now.
void Kernel::cycleGroup(uint32_t group, bool direct) {
  if (cycle.comps.empty()) return;
  bool any = false;
  if (cycle.waits) {   // a cycle still waits for its delay, and this one would see its registers as they are, or go together with it
    for (uint32_t i = 0; i < cycle.comps.size(); ++i)
      if (cycle.comps[i].pending) leaveCycles(i);
    cycle.waits = 0, cycle.queued = false;
    if (std::exchange(cycle.netLater, false) && cycle.active) loadNets();
  }
  for (uint32_t i = 0; i < cycle.comps.size(); ++i) {
    CycleRun::Component& x = cycle.comps[i];
    if (!(program->components[i].groups >> plan.bitOf(group) & 1)) continue;
    if (!x.in) {
      if (std::exchange(x.tried, now + 1) == now + 1) continue;   // once a time step, before one of its groups has run on vals
      if (x.wait) {
        --x.wait;
        continue;
      }
      if (!enterCycles(i)) {
        if (cycle.afterSweep) continue;
        x.wait = x.backoff;
        x.backoff = std::min<uint64_t>(x.backoff * 2, 1024);
        continue;
      }
    }
    const uint32_t bit = groupBit(i, group), before = x.pending ? x.fired : 0, fired = before | bit, ordered = program->components[i].ordered;
    const bool late = ((bit & ordered) && (before & ordered) > bit) ||   // the memory that they write takes the writes as the clocks came
                      ((bit & plan.apart) && (before & plan.apart & ~bit));
    // The logic has settled anew while the cycle of a group that ran before waits: this one goes by it.
    const bool loaded = (!cycle.netLater || loadExternal(i, true, x.pending)) && loadExternal(i, false, x.pending);
    if (late || !loaded || !cycleAllowed(i, asks(i) ? bit : fired)) {   // an x, or other values than the groups that already ran have seen: vals is right for those that still run
      cycle.stopped += loaded;
      dropBit(i, group);
      leaveCycles(i);
      continue;
    }
    x.fired = fired;
    if (!x.pending) x.firedAt = now;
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
        if (cycle.comps[i].leads && cycle.comps[i].in && !dropBit(i, group)) cycle.comps[i].fired &= ~(1u << plan.bitOf(group));   // this group runs on vals: it is about to
      leaveCycles(in);
    }
  }
  if (cycle.hide) cycle.fresh |= 1u << plan.bitOf(group);
  if (any && !cycle.queued && !direct) cycle.due = true;   // (Kernel::runMembers: the processes whose writes wake somebody come before)
  if (any) cycle.queued = true;
}

void Kernel::queueCycle() {
  if (!std::exchange(cycle.due, false)) return;
  Event ev;
  ev.kind = Event::Cycle;
  schedule(now, std::move(ev), 2);
}

// Whether the next cycle of component i in the `fired` groups writes no x or z bit (0: it does), and comes to no system task (2: it does).
uint64_t Kernel::cycleAllowed(uint32_t i, uint32_t fired) {
  const vd_component& c = program->components[i];
  if (!c.mayStop) return true;
  const vd_cycle_fn check = cycle.comps[i].unknown && c.checkUnknown ? c.checkUnknown : c.check;
  return check(cycle.state + cycle.comps[i].at, cycle.uniforms, tilesOf(c), 1, fired);
}

// `cycles` cycles of all the tiles of a component. The tiles know nothing of one another, so a
// long run is shared out among VAMSC_DIG_THREADS threads (default: one, and no others are made).
uint64_t Kernel::runTiles(const vd_component& c, vd_cycle_fn run, uint8_t* tiles, uint64_t cycles, uint32_t fired) {
  const uint64_t count = tilesOf(c);
  if (cycle.threads < 2 || count < 2 || double(cycles) * double(count) * c.tileBytes < 4e6) return run(tiles, cycle.uniforms, count, cycles, fired);
  if (!cycle.workers) cycle.workers = std::make_shared<Workers>(cycle.threads);
  const uint64_t parts = cycle.workers->size();
  std::vector<uint64_t> done(parts, cycles);   // how far each got: all do as many as the first to stop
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
    std::memcpy(tiles, cycle.saved.data() + x.at, bytes);   // some tile stopped: all of them to that cycle
    n = done;
  }
}

// The groups that the design's own clocks wake now, by their variables (1), nets (2) or both.
uint32_t Kernel::ownEdges(uint32_t which) {
  uint32_t woken = 0;
  for (uint32_t i = 0; i < cycle.comps.size(); ++i)
    if (const vd_component& c = program->components[i]; cycle.comps[i].in && c.edges) woken |= static_cast<uint32_t>(c.edges(cycle.state + cycle.comps[i].at, cycle.uniforms, 1, which, 0));
  return woken;
}

// Whether the cycle has to wait for the delay of what it writes: something happens before that. (Components whose groups have different
// delays leave then.)
bool Kernel::cycleWaits() {
  CycleRun& c = cycle;
  uint64_t least = UINT64_MAX, most = 0, next;
  auto delays = [&](const CycleRun::Component& x, uint64_t& low, uint64_t& high) {
    for (uint32_t g = 0; g < plan.groups.size(); ++g)
      if (x.fired >> plan.bitOf(g) & 1) low = std::min(low, plan.groups[g].delay), high = std::max(high, plan.groups[g].delay);
  };
  for (const CycleRun::Component& x : c.comps)
    if (x.pending) delays(x, least, most);
  if (!most || (c.mayEarly && sched.idleNow() && (!sched.nextAfterNow(next) || next > now + c.delay) && (!sleep_ || sleep_ > c.delay))) return false;   // (sleep_: the thread that has just stopped goes on then)
  if (least != most) {   // those without a delay go on
    for (uint32_t i = 0; i < c.comps.size(); ++i) {
      uint64_t low = UINT64_MAX, high = 0;
      if (c.comps[i].pending) delays(c.comps[i], low, high);
      if (high) leaveCycles(i);
    }
    return false;
  }
  c.waits = ++c.waitSerial ? c.waitSerial : ++c.waitSerial;
  Event ev;
  ev.kind = Event::Cycle, ev.b = c.waits;
  schedule(now + most, std::move(ev), 2);
  return true;
}

void Kernel::cycleEvent() {
  CycleRun& c = cycle;
  if (c.delay && !c.waits && cycleWaits()) return;
  c.waits = 0;
  c.queued = false;
  bool any = false;
  for (const CycleRun::Component& x : c.comps) any = any || x.pending;
  if (!any) {   // they left meanwhile
    if (std::exchange(c.netLater, false) && c.active) loadNets();
    return;
  }
  // Who runs before the next sweep would see the state of before this cycle, and the logic after it: not later than now.
  bool watched = !sched.idleNow() || program->numLeads || (c.listed && !c.hide);
  for (uint32_t i = 0; i < c.comps.size(); ++i) watched = watched || c.comps[i].asksLate;   // what its own clocks wake may print
  // The groups that the design's own clocks wake are later than that: what a bench has written since is theirs to see.
  for (uint32_t i = 0; i < c.comps.size() && !watched; ++i)
    if (c.comps[i].pending && (program->components[i].flow & 6)) watched = c.netLater || hot.sweepDirty || !loadExternal(i, false, true);
  const bool whole = program->numMembers == plan.members.size();   // no process of a group runs beside the kernels
  if (c.stale && watched && !c.hide) settleForReaders();
  ++c.single;
  for (uint32_t i = 0; i < c.comps.size(); ++i)
    if (c.comps[i].pending) {
      runCycles(i, 1, c.comps[i].fired, watched || !whole);
      c.comps[i].pending = false;
    }
  c.stale = true;
  ++c.epoch;
  settleLeads();
  if (watched && !c.hide) settleCycles();
  if (std::exchange(c.netLater, false)) loadNets();
  if (!watched && whole) return;
  bool nets = false;
  for (uint32_t i = 0; i < c.comps.size(); ++i) nets = nets || (c.comps[i].in && (program->components[i].flow & 4));
  fireWoken(ownEdges(1));
  if (nets) requestSweep();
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

// `repeat (n) begin #5 clk = 1; #5 clk = 0; end`: at the head of the loop, with nothing else to
// do before `limit`, the next cycles are the components' alone. The thread sleeps through them.
bool Kernel::clockWindow(Thread& th, uint32_t code) {
  const CycleRun& c = cycle;
  if (c.active != c.comps.size() || c.queued || program->numMembers != plan.members.size() || program->numLeads || !segment_ || !sched.idleNow() || monitor.active || !fmonitors.empty() || finished ||
      th.tid == kNone32 || dumping())
    return false;
  const Plan::Clock* clock = nullptr;
  for (const Plan::Clock& x : plan.clocks)
    if (x.code == code && x.head == th.pc) clock = &x;
  if (!clock || !watchers[clock->obj].empty() || hot.sweepDirty) return false;
  uint64_t period = 0;
  Bit from = objVal(clock->obj, 0).bit(0);
  const Bit start = from;
  bool lastFires = false;
  std::vector<uint32_t> fired;    // per step
  std::vector<uint64_t> values;
  bool some = false;
  for (const Plan::Clock::Step& s : clock->steps) {
    period += delayOf(s.delay, clock->scope);
    Bit to = s.value == 2 ? lv::invert(from) : static_cast<Bit>(s.value);
    if (from > Bit::One || to > Bit::One) return false;
    uint32_t mask = 0;
    if (from != to)
      for (const Plan::Sense* x = plan.senses.begin(clock->obj); x != plan.senses.end(clock->obj); ++x)
        if (x->edge == (to == Bit::One ? 1 : 2)) mask |= 1u << x->target;   // (below the bit that stands for the others: Planner::clocks)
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
  if (clock->counted && th.loops.back() < 2) return false;   // (after the last turn it goes on in this same instant)
  if (!direct_.empty()) {   // the thread is about to wait: what it changed on the way here settles, and the groups it woke run
    segment_ = false;
    runDirect();
    segment_ = true;
    if (!cycle.hide || finished || !direct_.empty() || planRun.sweepQueued || c.queued || !sched.idleNow()) return false;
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
  if (plan.toLogic(clock->obj) && (c.comps.size() != 1 || !program->components[0].flow)) return false;   // logic that reads the clock
  for (uint32_t i = 0; i < c.comps.size(); ++i) {
    for (uint32_t f : fired)
      if (uint32_t mine = f & program->components[i].groups) {
        if (once[i] && program->components[i].mayStop) return false;   // it could stop between the edges of a cycle
        once[i] = once[i] ? kNone32 : mine;
      }
    if (program->components[i].flow) once[i] = 0;   // (below)
    if (!once[i]) continue;
    for (uint32_t j = 0; j < program->components[i].numUniforms; ++j)
      if (program->uniforms[program->components[i].uniforms[j]].obj == clock->obj) return false;
    if (!loadExternal(i, false, false) || (once[i] != kNone32 && !cycleAllowed(i, once[i]))) return false;
    lookForUnknown(i);
    if (c.comps[i].unknown && !program->components[i].flow) n = std::min(n, cycle.span *= 2);
  }
  bool say = false;   // some look for system tasks before every cycle
  for (uint32_t i = 0; i < c.comps.size(); ++i) {
    if (program->components[i].flow && !loadExternal(i, false, false)) return false;
    say = say || asks(i);
  }
  if (say) {   // a cycle that comes to one is left to the events: found before any component has done it
    std::vector<uint32_t> mine(c.comps.size(), 0);
    for (uint32_t i = 0; i < c.comps.size(); ++i) {
      const vd_component& f = program->components[i];
      for (uint32_t m : fired)
        if (m & f.groups) {
          if (mine[i]) return false;
          mine[i] = m & f.groups;
        }
      if (f.flow & 6) return false;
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
  for (uint32_t i = 0; i < c.comps.size(); ++i) {
    const vd_component& f = program->components[i];
    if (!f.flow) continue;
    vd_steps w{n, fired.size(), fired.data(), values.data(), program->numUniforms, program->numUniforms};
    for (uint32_t j = 0; j < f.numUniforms; ++j)
      if (const vd_uniform& u = program->uniforms[f.uniforms[j]]; u.obj == clock->obj) (u.net ? w.net : w.run) = f.uniforms[j];
    if (!(f.flow & 4) && w.run == w.net) {   // only the steps that wake somebody
      std::vector<uint32_t> some;
      for (uint32_t m : fired)
        if (m & f.groups) some.push_back(m & f.groups);
      if (some.empty()) continue;
      if (some.size() == 1) {
        f.run(cycle.state + c.comps[i].at, cycle.uniforms, 1, n, some[0]);
        continue;
      }
      w.steps = some.size(), w.fired = some.data();
      f.window(cycle.state + c.comps[i].at, cycle.uniforms, &w);
      continue;
    }
    std::vector<uint32_t> mine(fired);
    for (uint32_t& m : mine) m &= f.groups;
    w.fired = mine.data();
    f.window(cycle.state + c.comps[i].at, cycle.uniforms, &w);
  }
  cycle.windowed += n;
  cycle.stale = true;
  ++cycle.epoch;
  if (clock->counted) th.loops.back() -= static_cast<int64_t>(n);
  delayThread(th, th.tid, n * period, clock->head);
  return true;
}

}  // namespace vams::dig

// A `while` in a kernel (digital_flow_body.h) that has made more turns than a time step may have statements: the run ends as it does
// under `--run`, from where it is.
extern "C" void vd_stuck(uint32_t node) {
  using namespace vams::dig;
  Kernel& k = *running;
  k.reportNoProgress(node);
  k.exitCode = 3;
  k.finished = true;
  k.flushFiles();
  if (k.onStuck) k.onStuck();
  std::_Exit(3);
}
