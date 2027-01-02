// Running the netlist (dig/netlist.h): a change wakes elements, an element that has its turn is evaluated, its value
// goes to the net at once or after its delay, and the net's change wakes others.
#include <algorithm>
#include <bit>

#include "vams/dig/kernel.h"

namespace vams::dig {
namespace {

uint64_t shiftedBy(uint64_t v, int32_t by) {
  return by >= 0 ? v << by : v >> -by;
}

// The way of a value from element to element. A design with delays is little else, so the common case of each step is
// inline, in registers, and what is rare is a function of its own (VAMS_RARE), which keeps the registers free here.
#define VAMS_OFTEN [[gnu::always_inline]]
#define VAMS_RARE [[gnu::noinline]]
// `Sweeps`: the sweep evaluates, and Kernel::changed says who is told, if anybody.
template <bool Sweeps>
struct ElementRunOf {
  using Events = EventQueue<Event>::List;
  Kernel& k;
  const bool ofPlan = false;  // it is units of the static schedule that run
  // Elements that follow each other and are to have a turn, for they read what has changed: they are collected, and get
  // it before anything else is scheduled (`flush`).
  struct Range {
    uint32_t first = 0, count = 0;
  } woken;
  // The last event for values that arrive later, while no other can have come behind it.
  Event* sent = nullptr;
  Events* arrivals = nullptr;  // the events of `arrivalTime`
  uint64_t arrivalTime = 0;

  explicit ElementRunOf(Kernel& kernel, uint32_t element = 0)
      : k(kernel), ofPlan(Sweeps || element >= kernel.netlist.units) {}
  ElementRunOf(const ElementRunOf&) = delete;
  VAMS_OFTEN ~ElementRunOf() { flush(); }

  VAMS_OFTEN void flush() {
    if (woken.count) flushWoken();
    sent = nullptr;
  }
  VAMS_RARE void flushWoken() {
    const uint32_t count = std::exchange(woken.count, 0);
    count == 1 ? wakeOne(woken.first) : wakeRange(woken.first, count, All);
  }

  // Elements [first, first + count) follow those of the last event there, if it is of the same kind: it is for them,
  // too.
  static bool extends(const Event* last, Event::Kind kind, uint32_t first) {
    return last && last->kind == kind && last->a + last->b == first;
  }
  static Event& append(Events& to, Event::Kind kind, uint32_t first, uint32_t count) {
    if (Event* last = to.last(); extends(last, kind, first)) {
      last->b += count;
      return *last;
    }
    Event& e = to.push();
    e = {.kind = kind, .a = first, .b = count};
    return e;
  }
  Events& now() { return k.eventsAt(k.now); }
  // The elements of word `w` whose bits are set in `some` get their turn, from the lowest on.
  void appendTurns(uint32_t w, uint64_t some) {
    const uint32_t lowest = static_cast<uint32_t>(std::countr_zero(some));
    if (const uint64_t from = some >> lowest; !(from & (from + 1))) {  // neighbours
      append(now(), Event::Evaluate, w * 64 + lowest, static_cast<uint32_t>(std::bit_width(from)));
      return;
    }
    Events& active = now();
    if (Event* last = active.last();
        last && last->kind == Event::EvaluateSome && last->a == w * 64 && last->x < (some & (0 - some))) {
      last->x |= some;  // all of them come behind those that the last event is for
      return;
    }
    active.push() = {.kind = Event::EvaluateSome, .a = w * 64, .x = some};
  }

  // ---- waking ----
  VAMS_OFTEN void wake(uint32_t first, uint32_t count) {
    if (woken.first + woken.count == first && woken.count) {
      woken.count += count;
      return;
    }
    if (woken.count) flushWoken();
    woken = {first, count};
  }
  void wakeOne(uint32_t element) {
    Netlist& n = k.netlist;
    const uint64_t bit = uint64_t(1) << element % 64;
    uint64_t& turns = n.woken.words[element / 64];
    n.stale.words[element / 64] |= bit;
    if (turns & bit) return;
    turns |= bit;
    append(now(), Event::Evaluate, element, 1);
  }
  // Elements [first, first + count) get a turn each, unless they have one: all of them behind what waits now.
  enum Whom : uint8_t {
    All,   // and they are evaluated
    Turns  // ... if they are stale
  };
  VAMS_RARE void wakeRange(uint32_t first, uint32_t count, Whom whom) {
    Netlist& n = k.netlist;
    const uint32_t end = first + count;
    for (uint32_t at = first; at < end;) {
      const uint32_t w = at / 64, stop = std::min(end, (w + 1) * 64);
      const uint64_t range = lowBits(stop - at) << at % 64;
      if (whom == All) n.stale.words[w] |= range;
      const uint64_t fresh = range & ~n.woken.words[w];
      n.woken.words[w] |= range;
      if (fresh) appendTurns(w, fresh);
      at = stop;
    }
  }

  // Marks the elements that read bits which have changed.
  void markStale(uint32_t obj, const FanOut& f, const Change& c) {
    Netlist& n = k.netlist;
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
    markRow(f.row + k.objects[obj].count * f.rowsPerElem);  // (those that read much of it)
  }

  // Tells what the netlist knows to hang on the object, in the order of its list.
  VAMS_OFTEN void wakeReaders(uint32_t obj, const FanOut& f, Change c) {
    f.one ? wake(f.only.first, 1) : wakeAll(obj, f, c);
  }
  VAMS_RARE void wakeAll(uint32_t obj, const FanOut& f, Change c) {
    if (f.row != kNone32 && c.elem != kNone32 && c.mask) return wakeByRows(obj, f, c);
    for (uint32_t i = f.first; i < f.first + f.count; ++i) {
      const Call call = k.netlist.calls[i];
      if (call.kind == Call::Wake || call.kind == Call::Units) {
        wake(call.first, call.count);
        continue;
      }
      flush();
      tell(call);
    }
  }
  // ... when it is known which elements read the changed bits. The others get their turn, too, in the order of the list.
  void wakeByRows(uint32_t obj, const FanOut& f, const Change& c) {
    Netlist& n = k.netlist;
    markStale(obj, f, c);
    flush();
    for (uint32_t i = f.only.first, end = i + f.only.count; i < end; ++i) {
      const TurnWord t = n.turns[i];
      if (!t.some) {
        tell(n.calls[t.word]);
        flush();
        continue;
      }
      uint64_t& have = n.woken.words[t.word];
      const uint64_t get = t.units && !c.element ? t.some & n.stale.words[t.word] : t.some, fresh = get & ~have;
      have |= get;
      if (fresh) appendTurns(t.word, fresh);
    }
  }
  VAMS_RARE void tell(Call call) {
    if (call.kind == Call::Input) inputChanged(k.netlist.elements[call.first]);
    if (call.kind == Call::Switch) k.switchControl(call.first);
    if (k.settled_) return;
    if (call.kind == Call::Timing) k.timingEvent(call.first);
    if (call.kind == Call::Path) k.pathSourceChanged(call.first);
  }

  // ---- evaluating ----
  // The turn of elements [first, first + count), one after the other: what one of them sets off finds those behind it
  // still waiting, and those before it not.
  VAMS_OFTEN void evaluate(uint32_t first, uint32_t count) {
    const uint32_t end = first + count;
    for (uint32_t at = first; at < end && !k.finished;) {
      const uint32_t w = at / 64, stop = std::min(end, (w + 1) * 64);
      evaluateWord(w, lowBits(stop - at) << at % 64);
      at = stop;
    }
  }
  // ... of those of word `w` whose bits are set in `range`.
  VAMS_OFTEN void evaluateWord(uint32_t w, uint64_t range) {
    Netlist& n = k.netlist;
    const uint64_t due = n.stale.words[w] & range;
    if ((due & ~n.calm.words[w]) || k.hot.lazy) return evaluateInTurn(w, range);
    n.woken.words[w] &= ~range;
    n.stale.words[w] &= ~range;
    for (uint64_t left = due; left; left &= left - 1) evaluate(w * 64 + static_cast<uint32_t>(std::countr_zero(left)));
    if (woken.count) flushWoken();  // (some may be in the next word)
  }
  VAMS_RARE void evaluateInTurn(uint32_t w, uint64_t range) {
    Netlist& n = k.netlist;
    flush();
    while (const uint64_t due = n.stale.words[w] & range) {
      const uint64_t lowest = due & (0 - due), done = range & (lowest | (lowest - 1));
      n.woken.words[w] &= ~done;
      n.stale.words[w] &= ~lowest;
      range &= ~done;
      evaluateNow(w * 64 + static_cast<uint32_t>(std::countr_zero(due)));
      flush();
      if (k.finished) return;
    }
    n.woken.words[w] &= ~range;
  }

  VAMS_OFTEN Planes value(const Element& e) {
    if (k.hot.lazy) [[unlikely]]
      return lazyValue(e);
    return e.form == Element::Bit ? bitValue(e) : otherValue(e);
  }
  VAMS_OFTEN Planes bitValue(const Element& e) const {
    const Planes x = k.bitAt(e.x);
    uint64_t planes = x.a | x.b << 1;
    if (e.two) {
      const Planes y = k.bitAt(e.y);
      planes |= y.a << 2 | y.b << 3;
    }
    const uint32_t value = e.truth >> planes;
    return {value & 1, value >> 16 & 1};
  }
  // The components are ahead of what it reads: by the way that asks them.
  VAMS_RARE Planes lazyValue(const Element& e) {
    if (e.form == Element::Table) return tabled(e);
    const LogicVec v = e.gate ? LogicVec::fromBit(k.gateValue(k.gates[e.id])) : k.evalNarrow(k.assigns[e.id].expr);
    return {v.inlineA(), v.inlineB()};
  }
  VAMS_RARE Planes otherValue(const Element& e) {
    if (e.form == Element::Direct) {
      const Planes x = k.valueAt(e.x, e.width);
      return combined(e, x, e.op >= FlatOp::And ? k.valueAt(e.y, e.width) : x);
    }
    if (e.form == Element::Flat) return k.evalFlat(e.x.cell);
    if (e.form == Element::Table) return tabled(e);
    const ContAssign& a = k.assigns[e.id];
    k.curScope = a.scope;
    k.curFrames = nullptr;
    k.hot.xid = a.expr;
    uint64_t v[2];
    e.fn(&k.hot, v);
    return {v[0], v[1]};
  }

  // ---- primitives ----
  uint32_t inputsNow(const Element& e, const Primitive& p) const {
    uint32_t v = 0;
    for (uint32_t i = 0; i < p.inputs; ++i) {
      if (k.hot.lazy) [[unlikely]]
        k.evalVec(k.gates[e.id].inputs[i]);  // (brings the cell up to date)
      const Planes bit = k.valueAt(k.netlist.inputs[p.firstInput + i], 1);
      v |= static_cast<uint32_t>(bit.a | bit.b | bit.b << 1) << 2 * i;
    }
    return v;
  }
  // The table's answer for these inputs; of a sequential one, when input `changed` was `from` before (8.4).
  uint8_t answer(const Primitive& p, uint32_t inputs, uint32_t changed = 0, uint32_t from = 0) {
    UdpAnswers& t = k.netlist.tables[p.table];
    const uint32_t state = p.sequential ? p.state : 0;
    uint8_t& known = t.next[inputs | (state | changed << 2 | from << 5) << 2 * p.inputs];
    if (known != UdpAnswers::kNotAsked) return known;
    std::array<Bit, UdpAnswers::kInputs> in{};
    for (uint32_t i = 0; i < p.inputs; ++i) in[i] = static_cast<Bit>(inputs >> 2 * i & 3);
    const std::span<const Bit> values(in.data(), p.inputs);
    const sim::UdpTable& table = k.udps[t.udp].table;
    known = static_cast<uint8_t>(p.sequential ? table.evalSeq(values, static_cast<Bit>(p.state),
                                                              static_cast<int>(changed), static_cast<Bit>(from))
                                              : table.evalComb(values));
    return known;
  }
  // A sequential primitive goes from one input change to the next, each from the state that the last one left (8.4): it
  // looks at every change of an input, and takes those that one write makes together in the order of its terminals.
  void inputChanged(const Element& e) {
    if (e.form != Element::Table) return k.udpInputs(k.gates[e.id]);
    Primitive& p = k.netlist.primitives[e.x.cell];
    const uint32_t now = inputsNow(e, p);
    for (uint32_t i = 0; i < p.inputs && p.seen != now; ++i) {
      const uint32_t mask = 3u << 2 * i, from = (p.seen & mask) >> 2 * i;
      if (!((p.seen ^ now) & mask)) continue;
      p.seen = (p.seen & ~mask) | (now & mask);
      p.state = answer(p, p.seen, i, from);
    }
  }
  Planes tabled(const Element& e) {
    Primitive& p = k.netlist.primitives[e.x.cell];
    if (p.sequential)
      inputChanged(e);
    else
      p.state = answer(p, inputsNow(e, p));
    return {uint64_t(p.state) & 1, uint64_t(p.state) >> 1};
  }

  VAMS_RARE void evaluateNow(uint32_t number) {
    if (k.netlist.elements[number].form == Element::General) return evaluateGeneral(number);
    evaluate(number);
  }
  VAMS_OFTEN void evaluate(uint32_t number) {
    const Element& e = k.netlist.elements[number];
    const Planes v = value(e);
    if (!e.delayed) return drive(number, v);
    Pending& p = k.netlist.pending[number];
    if (p.value == v && p.any) return;  // on its way, or there
    // Which delay (6.1.3): of a vector, to 0 from anything else is a fall, all z a turn-off, the rest a rise.
    uint64_t to = v.a | v.b << 1;
    if (e.vector) [[unlikely]]
      to = !v.a && v.b == lowBits(e.width) ? 2 : (v.a | v.b) ? 1 : 0;
    p.value = v;
    p.any = true;
    p.generation = send(number, k.now + e.delay[to]);
  }
  // The value of an element is to arrive at `time`: the generation of the event that brings it.
  VAMS_OFTEN uint64_t send(uint32_t number, uint64_t time) {
    if (!sent || time != arrivalTime || sent->a + sent->b != number) return sendAnew(number, time);
    ++sent->b;
    return sent->x;
  }
  VAMS_RARE uint64_t sendAnew(uint32_t number, uint64_t time) {
    if (time == k.now) flush();
    if (!arrivals || time != arrivalTime) arrivals = &k.eventsAt(time), arrivalTime = time;
    Event& e = append(*arrivals, Event::Drive, number, 1);
    if (e.b == 1) e.x = ++k.netlist.generation;
    sent = time == k.now ? nullptr : &e;  // (what others schedule for now may come behind it)
    return e.x;
  }

  VAMS_RARE void evaluateGeneral(uint32_t number) {
    const Element& e = k.netlist.elements[number];
    if (ofPlan) return k.evalUnit(number - k.netlist.units);
    e.gate ? k.evalGate(e.id) : k.evalAssign(e.id);
  }

  // The delayed values of elements arrive, but for those that others have overtaken.
  VAMS_OFTEN void arrive(const Event ev) {
    for (uint32_t i = ev.a; i < ev.a + ev.b && !k.finished; ++i) {
      const Pending& p = k.netlist.pending[i];
      if (p.generation == ev.x) [[likely]]
        drive(i, p.value);
      else if (const Element& e = k.netlist.elements[i]; e.form == Element::General)
        arriveGeneral(e, ev.x);
    }
  }
  VAMS_RARE void arriveGeneral(const Element& e, uint64_t generation) {  // an annotation has made it so in the meantime
    if (e.gate) {
      if (k.gates[e.id].generation == generation) k.driveGate(e.id, k.gates[e.id].state);
    } else {
      if (k.assigns[e.id].generation == generation) k.driveAssign(e.id, k.assigns[e.id].last);
    }
  }

  // ---- driving ----
  // The value of an element reaches its nets.
  VAMS_OFTEN void drive(uint32_t number, Planes v) {
    const Output& out = k.netlist.outputs[number];
    if (out.mode == Output::Alone)
      write(out, v);
    else
      driveOthers(k.netlist.elements[number], v);
  }
  VAMS_RARE void driveOthers(const Element& e, Planes v) {
    if (e.gate) {  // every output the same
      for (uint32_t d : k.gates[e.id].outDrivers) driveNet(d, v);
      return;
    }
    // (No two drivers are on one net: NetlistMaker::markTwice.)
    uint32_t lo = e.width;
    for (uint32_t d : k.assigns[e.id].drivers) {
      lo -= k.drivers[d].width;
      const uint64_t mask = lowBits(k.drivers[d].width);
      driveNet(d, Planes{v.a >> lo & mask, v.b >> lo & mask});
    }
  }
  // Driver `d`, of at most 64 bits, gives its net a value.
  void driveNet(uint32_t d, Planes v) {
    Driver& dr = k.drivers[d];
    if (dr.obj == kNone32) return;
    Output& out = k.netlist.outputOf(d);
    if (out.mode == Output::Alone) return write(out, v);
    if (out.mode == Output::Shared) {
      if (out.value == v) return;
      out.value = v;
      return write(out, resolved(out));
    }
    const LogicVec whole(dr.width, v.a, v.b);
    if (whole == dr.value) return;
    dr.value = whole;
    flush();
    k.resolveNet(d);
  }

  // Several strong drivers of the bits of `out` (4.6.1): equal values stand, different ones are x, z yields.
  Planes resolved(const Output& out) const {
    const uint64_t mask = lowBits(out.width);
    uint64_t one = out.value.a & ~out.value.b, zero = ~out.value.a & ~out.value.b & mask, x = out.value.a & out.value.b;
    for (uint32_t i = out.firstOther; i < out.firstOther + out.others; ++i) {
      const Overlap& o = k.netlist.overlaps[i];
      const Output& other = k.netlist.outputs[o.output];
      const uint64_t a = other.value.a, b = other.value.b;
      one |= shiftedBy(a & ~b, o.shift);
      zero |= shiftedBy(~a & ~b & lowBits(other.width), o.shift);
      x |= shiftedBy(a & b, o.shift);
    }
    x = (x | (one & zero)) & mask;
    return {(one & mask) | x, x | (~(one | zero) & mask)};
  }

  VAMS_OFTEN void write(const Output& out, Planes v) {
    if (!out.mask || k.hot.lazy) [[unlikely]]
      return writeWide(out, v);
    LogicVec& cur = k.vals[out.cell];
    const uint64_t a = (v.a << out.lo ^ cur.inlineA()) & out.mask, b = (v.b << out.lo ^ cur.inlineB()) & out.mask;
    if (!(a | b)) return;
    cur.inlineA() ^= a;
    cur.inlineB() ^= b;
    written(out, (a | b) >> out.lo);
  }
  VAMS_RARE void writeWide(const Output& out, Planes v) {
    if (k.hot.lazy) {
      flush();
      k.touch(out.net, out.elem);
    }
    LogicVec& cur = k.vals[out.cell];
    const Planes diff = differing(cur, out.lo, out.width, v);
    if (!(diff.a | diff.b)) return;
    k.netMoves(out.net, out.elem);
    flipBits(cur, out.lo, out.width, diff);
    written(out, diff.a | diff.b);
  }
  VAMS_OFTEN void written(const Output& out, uint64_t diff) {
    if constexpr (Sweeps) return k.changed(out.net, Change{out.elem, out.lo, diff, false});
    const FanOut& f = k.netlist.fans[out.net];
    if (f.planned || f.waited) return tellAll(out, diff);
    k.cycle.fresh = 0;
    if (f.count) wakeReaders(out.net, f, Change{out.elem, out.lo, diff, !ofPlan});
  }
  VAMS_RARE void tellAll(const Output& out, uint64_t diff) {
    flush();
    k.changed(out.net, Change{out.elem, out.lo, diff, !ofPlan});
  }
};
using ElementRun = ElementRunOf<false>;
#undef VAMS_OFTEN
#undef VAMS_RARE

}  // namespace

void Kernel::wakeElements(uint32_t first, uint32_t count, bool stale) {
  ElementRun(*this).wakeRange(first, count, stale ? ElementRun::All : ElementRun::Turns);
}
void Kernel::wakeReaders(uint32_t obj, const Change& c) {
  if (netlist.fans[obj].count) ElementRun(*this).wakeReaders(obj, netlist.fans[obj], c);
}
// Marks what of the static schedule reads a change. An element (dig/netlist.h) gives everything that reads its net a
// turn, whatever bits have changed: a unit with events of its own gets its event, and the sweep comes, though none of its
// units need be dirty.
// `again`: a change of the past, for the sweep alone, that did not hear of it then (Kernel::unhide). The units with events of their own did:
// a block that keeps its value would run twice, and the second time on what has changed since.
void Kernel::markReaders(uint32_t obj, const Change& c, bool again) {
  if (netlist.fans[obj].units) return;  // (they are among the calls: Kernel::wakeReaders)
  const uint64_t mask = c.mask && objects[obj].width <= 64 ? c.mask << c.lo : ~uint64_t(0);
  if (!plan.queuedUnits && !(cycle.hide && planRun.unran)) return markSwept(obj, c, mask);
  const uint32_t turns = c.element ? plan.queuedUnits : 0;
  ElementRun run(*this);
  auto tell = [&](const Plan::Fan* f, const Plan::Fan* end, bool changed) {
    for (; f != end; ++f) {
      const bool reads = changed && f->mask & mask;
      if (!(reads || turns) || !isArmed(f->unit)) continue;
      if (f->unit < plan.queuedUnits) {
        if (!again) run.wake(netlist.units + f->unit, 1);
        continue;
      }
      run.flush();
      reads ? mark(f->unit) : requestSweep();
    }
    run.flush();
  };
  tell(plan.objFan.begin(obj), plan.objFan.end(obj), true);
  if (cycle.active && obj < plan.unnamed.size() && plan.unnamed[obj]) requestSweep();
  if (obj < plan.cellBase.size() && plan.cellBase[obj] != kNone32) {
    const uint32_t base = plan.cellBase[obj], one = base + c.elem;
    const bool all = c.elem == kNone32 || turns;
    for (uint32_t i = all ? base : one, last = all ? base + objects[obj].count - 1 : one; i <= last; ++i)
      tell(plan.cellFan.begin(i), plan.cellFan.end(i), c.elem == kNone32 || i == one);
  }
  if (c.element && !turns && sweepReads(obj)) requestSweep();
}
void Kernel::evaluate(const Event& ev) {
  const bool some = ev.kind == Event::EvaluateSome;
  if ((netlist.evaluated += some ? static_cast<uint32_t>(std::popcount(ev.x)) : ev.b) > eventBudget) [[unlikely]] {
    reportNoProgress(nodeOf(some ? ev.a + static_cast<uint32_t>(std::countr_zero(ev.x)) : ev.a));
    exitCode = 3;
    finished = true;
    return;
  }
  ElementRun run(*this, ev.a);
  some ? run.evaluateWord(ev.a / 64, ev.x) : run.evaluate(ev.a, ev.b);
}
uint32_t Kernel::nodeOf(uint32_t element) const {
  const Element& e = netlist.elements[element];
  if (e.id == kNone32) return codes[processes[plan.units[element - netlist.units].id].first].ins[0].node;
  return e.gate ? gates[e.id].node : assigns[e.id].node;
}
// ... of an assignment of the sweep; with a delay only when the design is not settled in one step (settled.cpp).
void Kernel::evalSwept(uint32_t number) {
  ElementRunOf<true> run(*this);
  const Element& e = netlist.elements[number];
  if (e.delayed && !settled_)
    run.evaluate(number);
  else
    run.drive(number, run.value(e));
}
void Kernel::arrive(const Event& ev) {
  if (plan.delays.on) movedAt_ = now;
  ElementRun(*this, ev.a).arrive(ev);
}

// Driver `d`, of any width, gives its net a value.
void Kernel::drive(uint32_t d, const LogicVec& v) {
  const Output& out = netlist.outputOf(d);
  if (out.mode == Output::General) {
    if (v == drivers[d].value) return;
    drivers[d].value = v;
    return resolveNet(d);
  }
  if (out.width) return ElementRun(*this).driveNet(d, {v.inlineA(), v.inlineB()});
  LogicVec& cur = objVal(out.net, out.elem);
  LogicVec next = cur;
  lv::assignPart(next, out.lo, v);
  if (next == cur) return;
  netMoves(out.net, out.elem);
  cur.swap(next);
  changed(out.net, Change{.elem = out.elem, .element = true});
}

// What a driver gives its net.
LogicVec Kernel::driven(uint32_t d) {
  const Output* out = netlist.made ? &netlist.outputOf(d) : nullptr;
  if (!out || out->mode == Output::General) return drivers[d].value;
  if (out->mode == Output::Alone) return lv::select(objVal(out->net, out->elem), out->lo, drivers[d].width);
  return LogicVec(drivers[d].width, out->value.a, out->value.b);
}

// ---- forces ---------------------------------------------------------------------------------------------
// A force begins on a net: from here on its drivers keep their values, for Kernel::resolveNet to lay the force over.
void Kernel::holdNet(uint32_t obj) {
  if (!netlist.made || obj >= objDrivers.size()) return;
  for (uint32_t d : objDrivers[obj]) {
    Output& out = netlist.outputOf(d);
    if (out.mode == Output::General) continue;
    drivers[d].value = driven(d);
    out.mode = Output::General;
  }
}
// The last force on it has ended, and the net has the value of its drivers.
void Kernel::freeNet(uint32_t obj) {
  if (!netlist.made || obj >= objDrivers.size()) return;
  for (uint32_t d : objDrivers[obj]) {
    Output& out = netlist.outputOf(d);
    out.mode = out.free;
    if (out.mode == Output::Shared) out.value = {drivers[d].value.inlineA(), drivers[d].value.inlineB()};
  }
}

}  // namespace vams::dig
