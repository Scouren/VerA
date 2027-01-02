// The digital simulator: which variables of a value change dump have changed in a time step, and their lines (IEEE 1364-2005
// 18.2.1). The variables are numbered in the order of the file; sets of them are bits, in blocks of 64.
//
// While every component is in its kernel (CycleRun::hide), the state of the kernels tells: it is compared, eight bytes
// at a time, with what it was at the end of the last step, and the values are taken from there. Otherwise every
// variable is compared with the last value written (VcdWriter::last).
#include <algorithm>
#include <bit>
#include <cstring>
#include <utility>

#include "vams/dig/kernel.h"

namespace vams::dig {

namespace {
constexpr uint8_t kNoneUnknown[8] = {};  // the plane of x and z of a variable that has none

uint64_t bitOf(uint32_t var) {
  return uint64_t(1) << var % 64;
}
const uint8_t* bytesOf(const uint64_t* p) {
  return reinterpret_cast<const uint8_t*>(p);
}
}  // namespace

// Once, when the variables are known.
void Kernel::startDumpWatch() {
  DumpWatch& w = dumpWatch;
  w = {};
  const size_t n = dump.vars.size(), blocks = (n + 63) / 64;
  w.look.assign(blocks, 0), w.others.assign(blocks, 0);
  w.stored.assign(n, {});
  for (uint32_t i = 0; i < n; ++i) {
    const Object& o = objects[dump.vars[i].obj];
    if (o.kind == ObjKind::Event || o.kind == ObjKind::Real || o.width > 64) w.others[i / 64] |= bitOf(i);
  }
}

// `all`: inside a checkpoint. An event has no value to show there; what triggered it in this
// time step is still to be marked at its end, unless dumping starts here (`resume`).
void Kernel::dumpValues(bool all, bool resume) {
  if (cycle.stale && !cycle.hide) settleForReaders();
  DumpWatch& w = dumpWatch;
  if (all)
    w.good = false;
  else if (lookAtState())
    return writeDump(w.held, w.apart, false, false);
  lookAtAll(all);
  writeDump(w.stored, w.others, all, resume);
}

// The lines of the variables in `look`, with their values at `places`; but for those of `apart`, which are asked for.
void Kernel::writeDump(const std::vector<VcdWriter::Place>& places, const std::vector<uint64_t>& apart, bool all,
                       bool resume) {
  DumpWatch& w = dumpWatch;
  for (uint32_t block = 0; block < w.look.size(); ++block) {
    uint64_t bits = std::exchange(w.look[block], 0);
    const VcdWriter::Place* const from = places.data() + 64 * size_t(block);
    for (uint64_t odd = bits & apart[block]; odd; odd &= odd - 1) {
      const uint64_t one = odd & (0 - odd);
      vcd.changes(block, from, bits & (one - 1));
      bits &= ~(one | (one - 1));
      dumpOne(64 * block + static_cast<uint32_t>(std::countr_zero(odd)), all, resume);
    }
    vcd.changes(block, from, bits);
  }
}

void Kernel::dumpOne(uint32_t var, bool all, bool resume) {
  DumpVar& v = dump.vars[var];
  const ObjKind kind = objects[v.obj].kind;
  if (kind == ObjKind::Real) return vcd.real(var, objReal(v.obj, 0));
  if (kind != ObjKind::Event) return vcd.value(var, objVal(v.obj, 0));
  if (all && !resume) return;
  uint64_t count = 0;
  lv::toUint64(objVal(v.obj, 0), count);
  if (count != std::exchange(v.events, count) && !all) vcd.event(var);
}

// ---- by the variables ------------------------------------------------------------------------------------
void Kernel::lookAtAll(bool all) {
  DumpWatch& w = dumpWatch;
  w.look = w.others;
  for (uint32_t i = 0; i < dump.vars.size(); ++i) {
    if (w.others[i / 64] & bitOf(i)) continue;
    const LogicVec& v = objVal(dump.vars[i].obj, 0);
    const simd::DumpLine& last = vcd.last(i);
    w.stored[i] = {bytesOf(v.a()), bytesOf(v.b()), 0};
    w.look[i / 64] |= uint64_t(all || ((v.a()[0] ^ last.a) | (v.b()[0] ^ last.b)) != 0) << i % 64;
  }
}

// ---- by the state of the kernels -------------------------------------------------------------------------
// False: it does not tell. (After a step that was not told so, it is only read, for the next one.)
bool Kernel::lookAtState() {
  DumpWatch& w = dumpWatch;
  if (!cycle.hide || cycle.blind || cycle.netLater || !cycle.before.empty()) return w.good = false;
  if (!std::exchange(w.made, true)) findDumpPlaces(), w.good = false;
  if (const uint32_t was = std::exchange(w.epoch, cycle.epoch); !w.good || was != cycle.epoch) compareState();
  if (!std::exchange(w.good, true)) return false;
  for (uint32_t i : w.outside) {
    uint64_t a, b;
    std::memcpy(&a, w.held[i].a, 8), std::memcpy(&b, w.held[i].b, 8);
    const simd::DumpLine& last = vcd.last(i);
    w.look[i / 64] |= uint64_t(((a ^ last.a) | (b ^ last.b)) != 0) << i % 64;
  }
  for (size_t block = 0; block < w.look.size(); ++block) w.look[block] |= w.always[block];
  return true;
}

// The variables whose bits of the state are others than in `before`, which is the state from here on.
void Kernel::compareState() {
  DumpWatch& w = dumpWatch;
  for (const DumpWatch::View& v : w.views)
    if (std::exchange(cycle.viewed[v.viewed], cycle.epoch) != cycle.epoch)
      v.run[*v.unknown](v.tile, cycle.uniforms, 1, 1, 0);
  const auto differ = simd::kernels().differ;
  const DumpWatch::Part* const parts = w.parts.list.data();
  uint64_t* const look = w.look.data();
  for (const DumpWatch::Run& r : w.runs) {
    uint64_t* const before = w.before.data() + r.first;
    const uint32_t* const start = w.parts.start.data() + r.first;
    differ(before, r.at, r.words, w.changed.data());
    for (uint32_t block = 0; block < (r.words + 63) / 64; ++block)
      for (uint64_t bits = w.changed[block]; bits; bits &= bits - 1) {
        const uint32_t word = 64 * block + static_cast<uint32_t>(std::countr_zero(bits));
        uint64_t is;
        std::memcpy(&is, r.at + 8 * size_t(word), 8);
        const uint64_t other = is ^ std::exchange(before[word], is);
        for (const DumpWatch::Part *p = parts + start[word], *e = parts + start[word + 1]; p != e; ++p)
          look[p->var / 64] |= uint64_t((other & p->mask) != 0) << p->var % 64;
      }
  }
}

// Where variable `obj` lies while every component is in; `inState`: in the state, else in `vals`. No place: only
// objVal knows.
Kernel::CycleRun::Cell Kernel::dumpPlace(uint32_t obj, bool& inState) {
  const uint32_t slot = staticSlot_[obj], out = slot == kNone32 ? 0 : cycle.outOf[slot];
  inState = true;
  if (out) return outPlace(cycle.outs[out - 1]);
  if (cycle.derived[obj] == 1) return cellPlace(obj, 0);
  inState = false;
  CycleRun::Cell c;
  if (slot != kNone32 && !cycle.derived[obj] && objects[obj].width <= 64 && objects[obj].kind != ObjKind::Event)
    c.at = bytesOf(vals[slot].a()), c.unknown = bytesOf(vals[slot].b());
  return c;
}

void Kernel::findDumpPlaces() {
  DumpWatch& w = dumpWatch;
  w.held.assign(dump.vars.size(), {});
  w.always.assign(w.look.size(), 0);
  w.apart = w.others;
  w.outside.clear(), w.views.clear(), w.runs.clear(), w.parts = {};
  std::vector<DumpWatch::Part> parts;
  std::vector<uint8_t> seen(cycle.viewed.size(), 0);
  for (uint32_t i = 0; i < dump.vars.size(); ++i) {
    const uint32_t obj = dump.vars[i].obj, slot = staticSlot_[obj], width = objects[obj].width;
    bool inState;
    const CycleRun::Cell c = dumpPlace(obj, inState);
    if (!c.at) {
      w.always[i / 64] |= bitOf(i), w.apart[i / 64] |= bitOf(i);
      continue;
    }
    w.held[i] = {c.at, c.unknown ? c.unknown : kNoneUnknown, c.shift};
    if (!inState) {
      w.outside.push_back(i);
      continue;
    }
    if (const uint32_t out = slot == kNone32 ? 0 : cycle.outOf[slot];
        out && !std::exchange(seen[cycle.outs[out - 1].viewed], uint8_t(1))) {
      const CycleRun::Net& n = cycle.outs[out - 1];
      const vd_component& c = program->components[n.comp];
      const CycleRun::Component& x = cycle.comps[n.comp];
      const uint32_t number = c.fields[n.field].depth, marks = n.viewed - number;
      auto put = [&](uint32_t v) {
        w.views.push_back(
            {c.views[v], cycle.state + x.at + size_t(n.lane / c.tileLanes) * c.tileBytes, &x.unknown, marks + v});
      };
      if (c.needs) eachNeeded(c, number, [&](uint32_t v) { return !std::exchange(seen[marks + v], uint8_t(1)); }, put);
      put(number);
    }
    for (const uint8_t* plane : {c.at, c.unknown})
      if (plane) addDumpParts(parts, static_cast<uint64_t>(plane - cycle.state) * 8 + c.shift, width, i);
  }
  makeDumpRuns(parts);
}

// The bits [from, from + width) of the state are of variable `var`.
void Kernel::addDumpParts(std::vector<DumpWatch::Part>& parts, uint64_t from, uint32_t width, uint32_t var) {
  for (uint64_t at = from, to = from + width; at < to; at = (at / 64 + 1) * 64) {
    const uint64_t above = ~uint64_t(0) << at % 64,
                   below = to >= (at / 64 + 1) * 64 ? ~uint64_t(0) : (uint64_t(1) << to % 64) - 1;
    parts.push_back({static_cast<uint32_t>(at / 64), var, above & below});
  }
}

// The words of the state that have a variable, in stretches that are compared in one go.
void Kernel::makeDumpRuns(std::vector<DumpWatch::Part>& parts) {
  constexpr uint32_t kGap = 64;  // so many words between two are compared, too
  DumpWatch& w = dumpWatch;
  std::ranges::sort(parts, {}, [](const DumpWatch::Part& p) { return std::pair(p.word, p.var); });
  uint32_t words = 0, longest = 0;
  for (const DumpWatch::Part& p : parts) {
    const uint32_t first = w.runs.empty() ? 0 : static_cast<uint32_t>((w.runs.back().at - cycle.state) / 8);
    if (w.runs.empty() || p.word > first + w.runs.back().words + kGap)
      w.runs.push_back({cycle.state + 8 * size_t(p.word), words, 0});
    DumpWatch::Run& r = w.runs.back();
    r.words = p.word + 1 - static_cast<uint32_t>((r.at - cycle.state) / 8);
    words = r.first + r.words, longest = std::max(longest, r.words);
    while (w.parts.start.size() <= words - 1) w.parts.start.push_back(static_cast<uint32_t>(w.parts.list.size()));
    w.parts.list.push_back(p);
  }
  w.parts.start.push_back(static_cast<uint32_t>(w.parts.list.size()));
  w.before.assign(words, 0), w.changed.assign(longest / 64 + 1, 0);
}

}  // namespace vams::dig
