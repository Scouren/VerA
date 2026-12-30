// Running the netlist (dig/netlist.h): a change wakes elements, an element that has its turn is evaluated, its value
// goes to the net at once or after its delay, and the net's change wakes others.
#include <algorithm>
#include <bit>

#include "vams/dig/kernel.h"

namespace vams::dig {
namespace {

uint64_t lowBits(uint32_t width) {
  return width >= 64 ? ~uint64_t(0) : (uint64_t(1) << width) - 1;
}
uint64_t shiftedBy(uint64_t v, int32_t by) {
  return by >= 0 ? v << by : v >> -by;
}

// `width` bits of a plane of a net, from bit `lo` on, replaced by `value`: which of them were different.
uint64_t exchangeBits(uint64_t* words, uint32_t lo, uint32_t width, uint64_t value) {
  uint64_t* w = words + lo / 64;
  const uint32_t at = lo % 64, first = std::min(width, 64 - at);
  const uint64_t mask = lowBits(first) << at, next = value << at & mask, diff = (*w ^ next) & mask;
  *w ^= diff;
  if (first == width) return diff >> at;
  const uint64_t rest = lowBits(width - first), diff2 = (w[1] ^ value >> first) & rest;
  w[1] ^= diff2;
  return diff >> at | diff2 << first;
}

}  // namespace

// ---- waking ---------------------------------------------------------------------------------------------
// Elements [first, first + count) get a turn each, unless they have one: all of them behind what waits now.
void Kernel::wakeElements(uint32_t first, uint32_t count, bool stale) {
  uint64_t *const woken = netlist.woken.words.data(), *const read = netlist.stale.words.data();
  if (count == 1) {
    const uint64_t bit = uint64_t(1) << first % 64;
    if (stale) read[first / 64] |= bit;
    if (woken[first / 64] & bit) return;
    woken[first / 64] |= bit;
    schedule(now, {.kind = Event::Evaluate, .a = first, .b = 1});
    return;
  }
  uint32_t from = first, length = 0;  // those that get a turn, not in the queue yet
  auto flush = [&] {
    if (length) schedule(now, {.kind = Event::Evaluate, .a = from, .b = length});
    length = 0;
  };
  const uint32_t end = first + count;
  for (uint32_t at = first; at < end;) {
    const uint32_t w = at / 64, stop = std::min(end, (w + 1) * 64);
    const uint64_t range = lowBits(stop - at) << at % 64;
    if (stale) read[w] |= range;
    uint64_t fresh = range & ~woken[w];
    woken[w] |= range;
    while (fresh) {
      const uint32_t bit = static_cast<uint32_t>(std::countr_zero(fresh));
      const uint32_t n = static_cast<uint32_t>(std::countr_one(fresh >> bit));
      if (!length || from + length != w * 64 + bit) flush(), from = w * 64 + bit;
      length += n;
      fresh &= ~(lowBits(n) << bit);
    }
    at = stop;
  }
  flush();
}

// Bits of an object have changed: marks the elements that read them.
void Kernel::markStale(const FanOut& f, const Change& c) {
  Netlist& n = netlist;
  auto markRow = [&](uint32_t row) {
    for (uint32_t i = n.readers.start[row], end = n.readers.start[row + 1]; i < end; ++i)
      n.stale.set(n.readers.list[i]);
  };
  const uint32_t base = f.row + c.elem * f.rowsPerElem;
  for (uint64_t mask = c.mask; mask;) {
    const uint32_t row = (c.lo + static_cast<uint32_t>(std::countr_zero(mask))) >> f.shift;
    markRow(base + row);
    const uint64_t behind = ((uint64_t(row) + 1) << f.shift) - c.lo;  // the first bit of the next row
    mask = behind >= 64 ? 0 : mask & ~lowBits(static_cast<uint32_t>(behind));
  }
}

// Tells what the netlist knows to hang on the object, in the order of its list.
void Kernel::wakeReaders(uint32_t obj, const Change& c) {
  const FanOut f = netlist.fans[obj];
  if (!f.count) return;
  const bool exact = f.row != kNone32 && c.elem != kNone32 && c.mask;
  if (exact) {
    markStale(f, c);
    const uint32_t anyBit = f.row + objects[obj].count * f.rowsPerElem;
    for (const uint32_t *r = netlist.readers.begin(anyBit), *end = netlist.readers.end(anyBit); r != end; ++r)
      netlist.stale.set(*r);
  }
  for (uint32_t i = f.first; i < f.first + f.count; ++i) {
    const Call call = netlist.calls[i];
    switch (call.kind) {
      case Call::Wake: wakeElements(call.first, call.count, !exact); break;
      case Call::Input: udpInputs(gates[call.first]); break;
      case Call::Timing:
        if (!settled_) timingEvent(call.first);
        break;
      case Call::Path:
        if (!settled_) pathSourceChanged(call.first);
        break;
      case Call::Switch: switchControl(call.first); break;
    }
  }
}

// ---- evaluating -----------------------------------------------------------------------------------------
// The turn of elements [first, first + count), one after the other: what one of them sets off finds those behind it
// still waiting, and those before it not.
void Kernel::evaluate(uint32_t first, uint32_t count) {
  Netlist& n = netlist;
  const uint32_t end = first + count;
  for (uint32_t at = first; at < end;) {
    const uint32_t w = at / 64, stop = std::min(end, (w + 1) * 64);
    uint64_t range = lowBits(stop - at) << at % 64;
    while (const uint64_t due = n.stale.words[w] & range) {
      const uint32_t bit = static_cast<uint32_t>(std::countr_zero(due));
      const uint64_t done = range & lowBits(bit + 1);
      n.woken.words[w] &= ~done;
      n.stale.words[w] &= ~(uint64_t(1) << bit);
      range &= ~done;
      evalElement(w * 64 + bit);
      if (finished) return;
    }
    n.woken.words[w] &= ~range;
    at = stop;
  }
}

Planes Kernel::narrowValue(const Element& e) {
  if (hot.lazy) [[unlikely]] {  // the components are ahead of what it reads: by the way that asks them
    const LogicVec v = e.gate ? LogicVec::fromBit(gateValue(gates[e.id])) : evalNarrow(assigns[e.id].expr);
    return {v.inlineA(), v.inlineB()};
  }
  if (e.form == Element::Flat) return evalFlat(e.ops);
  const ContAssign& a = assigns[e.id];
  curScope = a.scope;
  curFrames = nullptr;
  hot.xid = a.expr;
  uint64_t v[2];
  e.fn(&hot, v);
  return {v[0], v[1]};
}

void Kernel::evalElement(uint32_t number) {
  const Element& e = netlist.elements[number];
  if (e.form == Element::General) return e.gate ? evalGate(e.id) : evalAssign(e.id);
  const Planes v = narrowValue(e);
  if (!e.delayed) return driveElement(e, v);
  Pending& p = netlist.pending[number];
  if (p.any && p.value == v) return;  // on its way, or there
  // Which delay (6.1.3): of a vector, to 0 from anything else is a fall, all z a turn-off, the rest a rise.
  uint32_t to = static_cast<uint32_t>((v.a & 1) | (v.b & 1) << 1);
  if (e.vector) to = !v.a && v.b == lowBits(e.width) ? 2 : (v.a | v.b) ? 1 : 0;
  p.value = v;
  p.any = true;
  schedule(now + e.delay[to], {.kind = Event::Drive, .a = number, .x = ++p.generation});
}

// The delayed value of an element arrives, unless another one has overtaken it.
void Kernel::driveArrived(const Event& ev) {
  const Element& e = netlist.elements[ev.a];
  if (e.form != Element::General) {
    const Pending& p = netlist.pending[ev.a];
    if (p.generation == ev.x) driveElement(e, p.value);
  } else if (e.gate) {  // (an annotation has made it so in the meantime)
    if (gates[e.id].generation == ev.x) driveGate(e.id, gates[e.id].state);
  } else {
    if (assigns[e.id].generation == ev.x) driveAssign(e.id, assigns[e.id].last);
  }
}

// ---- driving --------------------------------------------------------------------------------------------
void Kernel::driveElement(const Element& e, const Planes& v) {
  if (e.driver != kNone32) return drive(e.driver, v);
  if (e.gate) {  // every output the same
    for (uint32_t d : gates[e.id].outDrivers)
      if (drivers[d].obj != kNone32) drive(d, v);
    return;
  }
  // (No two drivers are on one net: NetlistMaker::markTwice.)
  const std::vector<uint32_t>& list = assigns[e.id].drivers;
  uint32_t lo = e.width;
  for (uint32_t d : list) {
    lo -= drivers[d].width;
    if (drivers[d].obj == kNone32) continue;
    const uint64_t mask = lowBits(drivers[d].width);
    drive(d, Planes{v.a >> lo & mask, v.b >> lo & mask});
  }
}

// Driver `d`, of at most 64 bits, gives its net a value.
void Kernel::drive(uint32_t d, const Planes& v) {
  Output& out = netlist.outputs[d];
  switch (out.mode) {
    case Output::Alone: return writeNet(out, v);
    case Output::Shared:
      if (out.value == v) return;
      out.value = v;
      return writeNet(out, resolved(out));
    case Output::General: {
      const LogicVec whole(drivers[d].width, v.a, v.b);
      if (whole == drivers[d].value) return;
      drivers[d].value = whole;
      return resolveNet(drivers[d].obj, drivers[d].elem);
    }
  }
}

// ... of any width.
void Kernel::drive(uint32_t d, const LogicVec& v) {
  Output& out = netlist.outputs[d];
  if (out.mode == Output::General) {
    if (v == drivers[d].value) return;
    drivers[d].value = v;
    return resolveNet(drivers[d].obj, drivers[d].elem);
  }
  if (out.width) return drive(d, Planes{v.inlineA(), v.inlineB()});
  LogicVec& cur = objVal(out.net, out.elem);
  LogicVec next = cur;
  lv::assignPart(next, out.lo, v);
  if (next == cur) return;
  cur.swap(next);
  changed(out.net, Change{.elem = out.elem, .element = true});
}

// What a driver gives its net.
LogicVec Kernel::driven(uint32_t d) {
  const Output* out = netlist.made ? &netlist.outputs[d] : nullptr;
  if (!out || out->mode == Output::General) return drivers[d].value;
  if (out->mode == Output::Alone) return lv::select(objVal(out->net, out->elem), out->lo, drivers[d].width);
  return LogicVec(drivers[d].width, out->value.a, out->value.b);
}

// Several strong drivers of the bits of `out` (4.6.1): equal values stand, different ones are x, z yields.
Planes Kernel::resolved(const Output& out) const {
  uint64_t one = out.value.a & ~out.value.b, zero = ~out.value.a & ~out.value.b & lowBits(out.width);
  uint64_t x = out.value.a & out.value.b;
  for (uint32_t i = out.firstOther; i < out.firstOther + out.others; ++i) {
    const Overlap& o = netlist.overlaps[i];
    const Output& other = netlist.outputs[o.driver];
    const uint64_t a = other.value.a, b = other.value.b;
    one |= shiftedBy(a & ~b, o.shift);
    zero |= shiftedBy(~a & ~b & lowBits(other.width), o.shift);
    x |= shiftedBy(a & b, o.shift);
  }
  const uint64_t mask = lowBits(out.width);
  x = (x | (one & zero)) & mask;
  return {(one & mask) | x, x | (~(one | zero) & mask)};
}

void Kernel::writeNet(const Output& out, const Planes& v) {
  if (hot.lazy) [[unlikely]]
    touch(out.net, out.elem);
  LogicVec& cur = vals[out.cell];
  uint64_t diff;
  if (cur.isInline()) {
    const uint64_t mask = lowBits(out.width);
    diff = ((cur.inlineA() >> out.lo ^ v.a) | (cur.inlineB() >> out.lo ^ v.b)) & mask;
    if (!diff) return;
    cur.inlineA() = (cur.inlineA() & ~(mask << out.lo)) | v.a << out.lo;
    cur.inlineB() = (cur.inlineB() & ~(mask << out.lo)) | v.b << out.lo;
  } else {
    diff = exchangeBits(cur.a(), out.lo, out.width, v.a);
    diff |= exchangeBits(cur.b(), out.lo, out.width, v.b);
    if (!diff) return;
  }
  changed(out.net, Change{out.elem, out.lo, diff, true});
}

// ---- forces ---------------------------------------------------------------------------------------------
// A force begins on a net: from here on its drivers keep their values, for Kernel::resolveNet to lay the force over.
void Kernel::holdNet(uint32_t obj) {
  if (!netlist.made || obj >= objDrivers.size()) return;
  for (uint32_t d : objDrivers[obj]) {
    if (netlist.outputs[d].mode == Output::General) continue;
    drivers[d].value = driven(d);
    netlist.outputs[d].mode = Output::General;
  }
}
// The last force on it has ended, and the net has the value of its drivers.
void Kernel::freeNet(uint32_t obj) {
  if (!netlist.made || obj >= objDrivers.size()) return;
  for (uint32_t d : objDrivers[obj]) {
    Output& out = netlist.outputs[d];
    out.mode = out.free;
    if (out.mode == Output::Shared) out.value = {drivers[d].value.inlineA(), drivers[d].value.inlineB()};
  }
}

}  // namespace vams::dig
