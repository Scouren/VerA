// Making the netlist of the event queue (dig/netlist.h) from the kernel's tables: elements and their numbers, who
// reads which bits, where the drivers put their values.
#include "vams/dig/netlist.h"

#include <algorithm>
#include <bit>
#include <span>

#include "vams/dig/kernel.h"

namespace vams::dig {
namespace {

bool wireLike(NetType t) {  // drivers alone decide (4.6.1)
  return t == NetType::Wire || t == NetType::Tri || t == NetType::Uwire || t == NetType::None;
}

struct NetlistMaker {
  Kernel& k;
  Netlist& n;
  const bool general;  // everything by the general way: something looks at drivers (Verilog-AMS 9.22), or writes nets
  const std::vector<FanOut> was = {};  // of the netlist before, if there was one: what is static stays so

  // The form of an element beside those of `make`: of an assignment of the static schedule, whose outputs are known.
  static void makeElement(Kernel& k, uint32_t number) { NetlistMaker(k, k.netlist.exact).makeElement(number); }
  static void findCalm(Kernel& k, uint32_t number) { NetlistMaker(k, true).findCalm(number); }
  static bool wantedByPlan(Kernel& k, uint32_t obj) { return NetlistMaker(k, true).wantedByPlan(obj); }
  NetlistMaker(Kernel& kernel, bool exact) : k(kernel), n(kernel.netlist), general(!exact) {}

  explicit NetlistMaker(Kernel& kernel)
      : k(kernel),
        n(kernel.netlist),
        general(kernel.vpiOn || std::ranges::any_of(kernel.connectScope, [](uint8_t c) { return c != 0; })),
        was(std::move(kernel.netlist.fans)) {}

  uint32_t objects() const { return static_cast<uint32_t>(k.objects.size()); }

  void make() {
    n.exact = !general;
    n.elements.clear(), n.primitives.clear(), n.inputs.clear(), n.tables.clear();
    n.waitPlaces = {};
    for (const EventControl& ec : k.eventControls) {
      n.waitPlaces.start.push_back(static_cast<uint32_t>(n.waitPlaces.list.size()));
      n.waitPlaces.list.resize(n.waitPlaces.list.size() + ec.items.size());
    }
    n.ofAssign.assign(k.assigns.size(), kNone32);
    n.ofGate.assign(k.gates.size(), kNone32);
    const bool some = anyElement();
    if (some) number();
    addUnits();
    placeOutputs();
    if (some) {
      findSpecialNets();
      makeOutputs();
      for (uint32_t e = 0; e < n.units; ++e) makeElement(e);
    }
    listCalls();
    if (some || k.plan.queuedUnits) listReaders();
    n.calm.assign(n.elements.size());
    for (uint32_t e = 0; e < n.units; ++e) findCalm(e);
    n.made = true;
  }
  void addUnits() {
    // No event is for an element and a unit: they are not neighbours, nor in one word of 64.
    if (!n.elements.empty()) n.elements.resize((n.elements.size() / 64 + 1) * 64, Element{.id = kNone32});
    n.units = static_cast<uint32_t>(n.elements.size());
    if (k.plan.on) {
      n.elements.resize(n.units + k.plan.units.size());
      Element* const e = n.elements.data() + n.units;
      for (size_t u = 0; u < k.plan.units.size(); ++u) e[u].id = k.plan.units[u].proc ? kNone32 : k.plan.units[u].id;
    }
    if (n.made) return;  // (the elements have the numbers they had, and what waits for them stands)
    n.woken.assign(n.elements.size());
    n.stale.assign(n.elements.size());
  }

  // ---- numbers ----
  // Those of the elements that watch one object follow each other, in the order in which they are told; an element that
  // watches several counts with the one that most watch.
  uint32_t staticWatches(uint32_t obj) const {
    return was.empty() ? static_cast<uint32_t>(k.watchers[obj].size()) : was[obj].dynamic;
  }
  template <class Fn>
  void eachElementAt(uint32_t obj, Fn&& fn) const {
    for (uint32_t i = 0; i < staticWatches(obj); ++i) {
      const Watch& w = k.watchers[obj][i];
      if (w.kind == Watch::Assign) fn(w.id, false);
      if (w.kind == Watch::Gate) fn(w.id, true);
    }
  }
  bool anyElement() const {
    for (uint32_t i = 0; i < k.assigns.size(); ++i)
      if (isElement(i)) return true;
    return !k.gates.empty();
  }
  bool isElement(uint32_t assign) const { return !k.assigns[assign].collapsed && !(k.plan.on && k.plan.swept[assign]); }
  void number() {
    const uint32_t assigns = static_cast<uint32_t>(k.assigns.size());
    std::vector<uint32_t> readersOf(objects(), 0), most(assigns + k.gates.size(), 0), home(most.size(), kNone32);
    for (uint32_t o = 0; o < objects(); ++o) eachElementAt(o, [&](uint32_t, bool) { ++readersOf[o]; });
    for (uint32_t o = 0; o < objects(); ++o)
      eachElementAt(o, [&](uint32_t id, bool gate) {
        const uint32_t i = gate ? assigns + id : id;
        if (readersOf[o] > most[i]) most[i] = readersOf[o], home[i] = o;
      });
    auto add = [&](uint32_t id, bool gate) {
      uint32_t& number = (gate ? n.ofGate : n.ofAssign)[id];
      if (number != kNone32 || (!gate && !isElement(id))) return;
      number = static_cast<uint32_t>(n.elements.size());
      Element& e = n.elements.emplace_back();
      e.id = id, e.gate = gate;
    };
    for (uint32_t o = 0; o < objects(); ++o)
      eachElementAt(o, [&](uint32_t id, bool gate) {
        if (home[gate ? assigns + id : id] == o) add(id, gate);
      });
    for (uint32_t i = 0; i < assigns; ++i) add(i, false);
    for (uint32_t i = 0; i < k.gates.size(); ++i) add(i, true);
  }

  // ---- where values go ----
  std::vector<uint8_t> special;  // per object: a net whose drivers have strengths, or that is more than they give

  static bool changesStrength(GateKind g) { return g >= GateKind::Bufif0 && g <= GateKind::Rcmos; }
  void findSpecialNets() {
    special.assign(objects(), general);
    if (general) return;
    for (uint32_t o = 0; o < objects(); ++o)
      special[o] = k.objects[o].kind != ObjKind::Net || !wireLike(k.objects[o].net) || k.netDelays.contains(o) ||
                   (o < k.objSwitches.size() && !k.objSwitches[o].empty()) || k.objOverrides.contains(o);
    for (const Driver& d : k.drivers) {
      if (d.obj == kNone32) continue;
      const uint32_t o = k.rep(d.obj);
      if (d.str0 != 6 || d.str1 != 6 || !d.strength.empty() || d.lo < 0 || d.lo + d.width > k.objects[o].width)
        special[o] = 1;
    }
    for (const Gate& g : k.gates)
      if (changesStrength(g.kind)) markNets(g.outDrivers);
    for (const Gate& g : k.gates) markTwice(g.outDrivers);
    for (const ContAssign& a : k.assigns) markTwice(a.drivers);
    // A port connection hands the strengths of what it reads on (12.3.9.2).
    std::vector<uint32_t> open;
    for (uint32_t o = 0; o < objects(); ++o)
      if (special[o]) open.push_back(o);
    while (!open.empty()) {
      const uint32_t o = open.back();
      open.pop_back();
      eachElementAt(o, [&](uint32_t id, bool gate) {
        if (gate || !k.assigns[id].isPort || k.objects[o].kind != ObjKind::Net) return;
        for (uint32_t d : k.assigns[id].drivers)
          if (const uint32_t to = k.drivers[d].obj; to != kNone32 && !std::exchange(special[k.rep(to)], 1))
            open.push_back(k.rep(to));
      });
    }
  }
  void markNets(const std::vector<uint32_t>& drivers) {
    for (uint32_t d : drivers)
      if (k.drivers[d].obj != kNone32) special[k.rep(k.drivers[d].obj)] = 1;
  }
  // `assign {y[0], y[7]} = ...`: one change of the net, not two.
  void markTwice(const std::vector<uint32_t>& drivers) {
    for (size_t i = 1; i < drivers.size(); ++i)
      for (size_t j = 0; j < i; ++j)
        if (const uint32_t o = k.drivers[drivers[i]].obj; o != kNone32 && o == k.drivers[drivers[j]].obj)
          special[o] = 1;
  }

  std::span<const uint32_t> driversOf(const Element& e) const {
    if (e.id == kNone32) return {};
    return e.gate ? k.gates[e.id].outDrivers : k.assigns[e.id].drivers;
  }
  void placeOutputs() {
    n.placeOf.assign(k.drivers.size(), kNone32);
    const uint32_t elements = static_cast<uint32_t>(n.elements.size());
    for (uint32_t i = 0; i < elements; ++i)
      if (const std::span<const uint32_t> d = driversOf(n.elements[i]); d.size() == 1 && k.drivers[d[0]].obj != kNone32)
        n.placeOf[d[0]] = i;
    uint32_t places = elements;
    for (uint32_t& place : n.placeOf)
      if (place == kNone32) place = places++;
    n.outputs.assign(places, {});
    for (uint32_t i = 0; i < elements; ++i)
      n.outputs[i].mode = Output::Several;  // ... but for those that are a driver's:
    for (const uint32_t place : n.placeOf) n.outputs[place].mode = Output::General;
  }
  static void placeOutput(Output& out, uint32_t net, uint32_t cell, const Driver& d, bool narrow) {
    out.net = net, out.elem = d.elem, out.cell = cell;
    out.lo = static_cast<uint32_t>(d.lo);
    out.width = static_cast<uint8_t>(d.width <= 64 ? d.width : 0);
    out.mask = narrow ? lowBits(d.width) << out.lo : 0;
  }

  static uint32_t knownOrX(Bit b) { return b == Bit::Z ? 3 : static_cast<uint32_t>(b); }

  void makeOutputs() {
    n.overlaps.clear();
    std::vector<uint8_t> ofElement(objects(), 0);  // (the sweep has the others)
    auto drives = [&](const std::vector<uint32_t>& drivers) {
      for (uint32_t d : drivers)
        if (k.drivers[d].obj != kNone32) ofElement[k.rep(k.drivers[d].obj)] = 1;
    };
    for (uint32_t i = 0; i < k.assigns.size(); ++i)
      if (isElement(i)) drives(k.assigns[i].drivers);
    for (const Gate& g : k.gates) drives(g.outDrivers);
    for (uint32_t o = 0; o < objects() && o < k.objDrivers.size(); ++o) {
      if (!ofElement[o] || special[o] || k.objDrivers[o].empty() || k.staticSlot_[o] == kNone32) continue;
      std::vector<uint32_t> list = k.objDrivers[o];
      std::ranges::stable_sort(list, {}, [&](uint32_t d) { return std::pair(k.drivers[d].elem, k.drivers[d].lo); });
      for (size_t i = 0, end; i < list.size(); i = end) end = outputsFrom(o, list, i);
    }
  }
  // The drivers from list[i] on that reach into one another's bits; the place behind them.
  size_t outputsFrom(uint32_t obj, const std::vector<uint32_t>& list, size_t i) {
    const uint32_t elem = k.drivers[list[i]].elem;
    int64_t reach = 0;
    bool narrow = true;
    size_t end = i;
    for (; end < list.size() && k.drivers[list[end]].elem == elem; ++end) {
      const Driver& d = k.drivers[list[end]];
      if (end > i && d.lo >= reach) break;
      reach = std::max<int64_t>(reach, int64_t(d.lo) + d.width);
      narrow = narrow && d.width <= 64;
    }
    constexpr size_t kManyDrivers = 64;
    if (elem >= k.objects[obj].count || (end - i > 1 && (!narrow || end - i > kManyDrivers))) return end;
    for (size_t at = i; at < end; ++at) {
      const Driver& d = k.drivers[list[at]];
      Output& out = n.outputOf(list[at]);
      placeOutput(out, obj, k.staticSlot_[obj] + elem, d, k.objects[obj].width <= 64);
      out.mode = out.free = end - i > 1 ? Output::Shared : Output::Alone;
      if (out.mode == Output::Alone) continue;
      out.value = {d.value.inlineA(), d.value.inlineB()};
      out.firstOther = static_cast<uint32_t>(n.overlaps.size());
      for (size_t j = i; j < end; ++j) {
        const Driver& other = k.drivers[list[j]];
        if (j != at && other.lo < d.lo + int64_t(d.width) && d.lo < other.lo + int64_t(other.width))
          n.overlaps.push_back({n.placeOf[list[j]], other.lo - d.lo});
      }
      out.others = static_cast<uint32_t>(n.overlaps.size()) - out.firstOther;
    }
    return end;
  }

  // ---- what is evaluated ----
  void makeElement(uint32_t number) {
    Element& e = n.elements[number];
    if (general || e.id == kNone32) return;
    if (e.gate)
      gateForm(e, k.gates[e.id]);
    else
      assignForm(e, k.assigns[e.id]);
  }
  void gateForm(Element& e, const Gate& g) {
    if (!constantDelays(e, g.delay, g.delays, g.scope)) return;
    if (g.kind == GateKind::Udp) return tableForm(e, g);
    flatForm(e, k.flat.compileGate(k, e.id));
  }
  void tableForm(Element& e, const Gate& g) {
    Primitive p;
    p.firstInput = static_cast<uint32_t>(n.inputs.size());
    if (g.inputs.size() > UdpAnswers::kInputs) return;
    for (uint32_t in : g.inputs) {
      Operand o;
      if (k.exprs[in].width != 1 || !operandOf(k, in, o)) return n.inputs.resize(p.firstInput);
      n.inputs.push_back(o);
    }
    p.inputs = static_cast<uint8_t>(g.inputs.size());
    p.sequential = k.udps[g.udp].table.sequential();
    const auto at = std::ranges::find(n.tables, g.udp, &UdpAnswers::udp);
    p.table = static_cast<uint32_t>(at - n.tables.begin());
    if (at == n.tables.end())
      n.tables.push_back({g.udp, std::vector<uint8_t>(size_t(1) << (2 * p.inputs + (p.sequential ? 7 : 0)), 0xFF)});
    p.state = static_cast<uint8_t>(g.udpState);
    for (size_t i = 0; i < g.lastInputs.size(); ++i) p.seen |= knownOrX(g.lastInputs[i]) << 2 * i;
    e.form = Element::Table;
    e.x.cell = static_cast<uint32_t>(n.primitives.size());
    // A flip-flop from a library gives its new value after what its clock has woken with it: whoever takes the value at
    // the same clock takes the old one, in whatever order they stand (11.4.2 leaves it open).
    e.delayed = e.delayed || p.sequential;
    n.primitives.push_back(p);
  }
  void assignForm(Element& e, const ContAssign& a) {
    const uint32_t width = k.lvals[a.lval].width;
    if (a.isReal || a.sdfDelay || k.pathDelayed(a) || width > 64 || k.exprs[a.expr].width != width) return;
    if (a.isPort && std::ranges::any_of(a.drivers, [&](uint32_t d) { return n.outputOf(d).mode == Output::General; }))
      return;  // it may hand on strengths
    if (!constantDelays(e, a.delay, a.delays, a.scope)) return;
    e.width = static_cast<uint8_t>(width);
    e.vector = width > 1;
    if (flatForm(e, k.flat.compile(k, a.expr))) return;
    if (k.program && a.expr < k.program->numExprs && k.program->exprs[a.expr]) {
      e.form = Element::Compiled;
      e.fn = k.program->exprs[a.expr];
    }
  }
  bool flatForm(Element& e, uint32_t operations) {
    if (operations == kNone32) return false;
    e.form = k.flat.direct(operations, e) ? Element::Direct : Element::Flat;
    if (e.form == Element::Flat) e.x.cell = operations;
    if (e.form == Element::Direct && e.width == 1) bitForm(e);
    return true;
  }
  void bitForm(Element& e) {
    uint32_t truth = 0;
    for (uint32_t i = 0; i < 16; ++i) {
      const Planes v = combined(e, {i & 1, i >> 1 & 1}, {i >> 2 & 1, i >> 3});
      truth |= static_cast<uint32_t>(v.a | v.b << 16) << i;
    }
    e.form = Element::Bit, e.two = e.op >= FlatOp::And, e.truth = truth;
  }
  // Netlist::calm. (What the static schedule wants to hear of may wake anything, and evaluate it, too.)
  void findCalm(uint32_t number) {
    const Element& e = n.elements[number];
    if (e.form == Element::General || e.form == Element::Compiled) return;
    if (!e.delayed) {
      const Output& out = n.outputs[number];
      if (out.mode != Output::Alone && out.mode != Output::Shared) return;
      const FanOut& f = n.fans[out.net];
      if (f.planned) return;
      for (uint32_t i = f.first; i < f.first + f.count; ++i) {
        const Call& c = n.calls[i];
        if (c.kind > Call::Units || (c.first / 64 <= number / 64 && number / 64 <= (c.first + c.count - 1) / 64))
          return;
      }
    }
    n.calm.set(number);
  }
  // 6.1.3, 7.14: a delay by what the value becomes; false: it is not known before.
  bool constantDelays(Element& e, const uint32_t (&delay)[3], uint8_t count, uint32_t scope) {
    if (!count) return true;
    uint64_t d[3];
    std::vector<ReadBits> reads;
    for (uint8_t i = 0; i < count; ++i) {
      if (!readBits(k, delay[i], reads) || !reads.empty()) return false;
      d[i] = k.delayOf(delay[i], scope);
    }
    if (count < 2) d[1] = d[0];
    if (count < 3) d[2] = std::min(d[0], d[1]);
    if (std::max({d[0], d[1], d[2]}) > UINT32_MAX) return false;
    e.delayed = true;
    const uint64_t by[4] = {d[1], d[0], d[2], std::min({d[0], d[1], d[2]})};
    for (size_t i = 0; i < 4; ++i) e.delay[i] = static_cast<uint32_t>(by[i]);
    return true;
  }

  // ---- who is told ----
  void listCalls() {
    n.fans.assign(objects(), {});
    n.calls.clear();
    for (uint32_t o = 0; o < objects(); ++o) {
      FanOut& f = n.fans[o];
      f.first = static_cast<uint32_t>(n.calls.size());
      f.dynamic = staticWatches(o);
      f.units = onlyTurns(o);
      if (f.units)
        for (const Plan::Fan *u = k.plan.objFan.begin(o), *e = k.plan.objFan.end(o); u != e; ++u)
          addWake(f, n.units + u->unit, k.objects[o].width <= 64 ? Call::Units : Call::Wake);
      for (uint32_t i = 0; i < f.dynamic; ++i) addCall(f, k.watchers[o][i]);
      f.count = static_cast<uint32_t>(n.calls.size()) - f.first;
      if (f.count == 1) f.only = n.calls.back();
      f.one = f.count == 1 && f.only.kind <= Call::Units && f.only.count == 1;
      f.waited = k.watchers[o].size() > f.dynamic;
      if (!k.plan.on) continue;
      f.marks = !f.units && marksUnits(o);
      f.sensed = k.plan.senses.begin(o) != k.plan.senses.end(o);
      f.planned = (n.units || k.plan.queuedUnits) && wantedByPlan(o);
    }
  }
  // All that the static schedule has for a net or variable is turns for assignments: then they are among its calls.
  bool onlyTurns(uint32_t o) const {
    const Plan& p = k.plan;
    if (!p.queuedUnits) return false;
    const bool isArray = k.objects[o].count != 1 || (o < p.cellBase.size() && p.cellBase[o] != kNone32);
    return p.on && n.exact && !isArray && p.senses.begin(o) == p.senses.end(o) &&
           !(o < p.unnamed.size() && p.unnamed[o]) && !(o < k.cycle.captured.size() && k.cycle.captured[o]) &&
           p.objFan.begin(o) != p.objFan.end(o) &&
           std::all_of(p.objFan.begin(o), p.objFan.end(o),
                       [&](const Plan::Fan& f) { return f.unit < p.queuedUnits && !p.units[f.unit].proc; });
  }
  bool marksUnits(uint32_t o) const {
    const Plan& p = k.plan;
    return p.objFan.begin(o) != p.objFan.end(o) || (o < p.cellBase.size() && p.cellBase[o] != kNone32) ||
           (o < p.unnamed.size() && p.unnamed[o]);
  }
  bool wantedByPlan(uint32_t o) const {
    const FanOut& f = n.fans[o];
    return !f.units && (f.marks || f.sensed || (o < k.cycle.captured.size() && k.cycle.captured[o]));
  }
  void addCall(const FanOut& f, const Watch& w) {
    switch (w.kind) {
      case Watch::Assign:
        if (n.ofAssign[w.id] != kNone32) addWake(f, n.ofAssign[w.id], Call::Wake);
        return;
      case Watch::Gate:
        if (k.gates[w.id].kind == GateKind::Udp && k.udps[k.gates[w.id].udp].table.sequential())
          n.calls.push_back({n.ofGate[w.id], 1, Call::Input});
        addWake(f, n.ofGate[w.id], Call::Wake);
        return;
      case Watch::Timing: n.calls.push_back({w.id, 1, Call::Timing}); return;
      case Watch::PathSource: n.calls.push_back({w.id, 1, Call::Path}); return;
      case Watch::Switch: n.calls.push_back({w.id, 1, Call::Switch}); return;
      default: return;  // (begins to watch during the run)
    }
  }
  void addWake(const FanOut& f, uint32_t element, Call::Kind kind) {
    if (n.calls.size() > f.first)
      if (Call& last = n.calls.back(); last.kind == kind && last.first + last.count == element) {
        ++last.count;
        return;
      }
    n.calls.push_back({element, 1, kind});
  }

  // ---- who reads which bits ----
  struct Use {
    uint32_t row, element;
  };
  std::vector<Use> uses;
  static constexpr uint32_t kFewReaders = 4;  // no rows: it costs less to evaluate them all
  static constexpr uint32_t kManyRows = 4;    // who reads so many counts as a reader of any bit

  void listReaders() {
    n.readers = {};
    n.turns.clear();
    if (!n.exact) return;
    uint32_t rows = 0;
    for (uint32_t o = 0; o < objects(); ++o) rows += giveRows(o, rows);
    if (!rows) return;
    std::vector<ReadBits> reads;
    for (uint32_t e = 0; e < n.units; ++e) {
      if (n.elements[e].id == kNone32) continue;
      reads.clear();
      const bool pure = elementReads(n.elements[e], reads);
      for (const ReadBits& r : reads) addUses(e, r, !pure);
    }
    for (uint32_t o = 0; o < objects(); ++o) addUnitUses(o, reads);
    n.readers.start.assign(rows + 1, 0);
    n.readers.list.resize(uses.size());
    for (const Use& u : uses) ++n.readers.start[u.row + 1];
    for (uint32_t r = 0; r < rows; ++r) n.readers.start[r + 1] += n.readers.start[r];
    std::vector<uint32_t> at(n.readers.start.begin(), n.readers.start.end() - 1);
    for (const Use& u : uses) n.readers.list[at[u.row]++] = u.element;
  }
  // Whether a unit that has its turn from this object only does so for some of the bits.
  bool someBits(uint32_t obj) const {
    const Plan& p = k.plan;
    return n.fans[obj].units && k.objects[obj].width <= 64 &&
           std::any_of(p.objFan.begin(obj), p.objFan.end(obj),
                       [&](const Plan::Fan& f) { return ~f.mask & lowBits(k.objects[obj].width); });
  }
  void addUnitUses(uint32_t obj, std::vector<ReadBits>& reads) {
    const FanOut& f = n.fans[obj];
    if (f.row == kNone32 || !f.units) return;
    for (const Plan::Fan *u = k.plan.objFan.begin(obj), *e = k.plan.objFan.end(obj); u != e; ++u) {
      const uint32_t element = n.units + u->unit;
      if (k.objects[obj].width <= 64) {  // by the bits that the schedule says: they decide on the turns
        for (uint64_t bits = u->mask & lowBits(k.objects[obj].width); bits; bits &= bits - 1)
          uses.push_back({f.row + static_cast<uint32_t>(std::countr_zero(bits)), element});
        continue;
      }
      reads.clear();
      const bool pure = readBits(k, k.assigns[n.elements[element].id].expr, reads);
      for (const ReadBits& r : reads)
        if (r.obj == obj) addUses(element, r, !pure);
    }
  }
  void listTurns(FanOut& f) {
    const uint32_t from = static_cast<uint32_t>(n.turns.size());
    for (uint32_t i = f.first; i < f.first + f.count; ++i) {
      const Call& call = n.calls[i];
      if (call.kind > Call::Units) {
        n.turns.push_back({.word = i});
        continue;
      }
      const bool units = call.kind == Call::Units;
      for (uint32_t at = call.first, end = call.first + call.count; at < end;) {
        const uint32_t w = at / 64, stop = std::min(end, (w + 1) * 64);
        const uint64_t some = lowBits(stop - at) << at % 64;
        if (n.turns.size() > from && n.turns.back().word == w && n.turns.back().units == units && n.turns.back().some &&
            n.turns.back().some < (some & (0 - some)))
          n.turns.back().some |= some;
        else
          n.turns.push_back({some, w, units});
        at = stop;
      }
    }
    f.only = {from, static_cast<uint32_t>(n.turns.size()) - from};
  }
  // The rows of an object that many read, about two a reader; how many.
  uint32_t giveRows(uint32_t obj, uint32_t first) {
    FanOut& f = n.fans[obj];
    const Object& o = k.objects[obj];
    uint32_t readers = 0;
    for (uint32_t i = f.first; i < f.first + f.count; ++i)
      if (n.calls[i].kind <= Call::Units) readers += n.calls[i].count;
    if ((readers <= kFewReaders && !someBits(obj)) || o.kind == ObjKind::Real || o.isAuto ||
        uint64_t(o.count) * o.width < 2)
      return 0;
    uint32_t shift = 0;
    auto perElem = [&] {
      return ((o.width - 1) >> shift) + 1;
    };
    while (uint64_t(o.count) * perElem() > 64 + 2 * uint64_t(readers) && perElem() > 1) ++shift;
    if (uint64_t(o.count) * perElem() > (uint64_t(1) << 28)) return 0;
    f.one = false;
    listTurns(f);
    f.row = first, f.rowsPerElem = perElem(), f.shift = static_cast<uint8_t>(shift);
    return o.count * f.rowsPerElem + 1;
  }
  // False: its value can be another one though none of these bits has changed. That of a MOS switch or of a port goes by
  // strengths too, and of those a net with a delay says nothing.
  bool elementReads(const Element& e, std::vector<ReadBits>& reads) {
    if (!e.gate)
      return readBits(k, k.assigns[e.id].expr, reads) && !(e.form == Element::General && k.assigns[e.id].isPort);
    bool pure = k.gates[e.id].kind < GateKind::Nmos || k.gates[e.id].kind > GateKind::Rcmos;
    for (uint32_t in : k.gates[e.id].inputs) pure = readBits(k, in, reads) && pure;
    return pure;
  }
  void addUses(uint32_t element, const ReadBits& r, bool any) {
    const FanOut& f = n.fans[r.obj];
    if (f.row == kNone32) return;
    const uint32_t last = f.row + k.objects[r.obj].count * f.rowsPerElem;
    if (!any && !r.whole) {
      const uint32_t base = f.row + r.elem * f.rowsPerElem, from = r.lo >> f.shift;
      const uint32_t to = (r.lo + r.width - 1) >> f.shift;
      if (to - from < kManyRows) {
        for (uint32_t i = from; i <= to; ++i) uses.push_back({base + i, element});
        return;
      }
    }
    uses.push_back({last, element});
  }
};

}  // namespace

void Kernel::makeNetlist() {
  NetlistMaker(*this).make();
  netlist.pending.assign(netlist.elements.size(), {});
  for (uint32_t i = 0; i < netlist.units; ++i) takePending(i);
}

// What is on its way from an element, as its assignment or gate says it.
void Kernel::takePending(uint32_t number) {
  const Element& e = netlist.elements[number];
  Pending& p = netlist.pending[number];
  if (e.form == Element::General) return;
  if (e.gate) {
    const Gate& g = gates[e.id];
    const uint64_t v = static_cast<uint64_t>(g.state);
    p = {{v & 1, v >> 1}, g.generation, g.hasLast};
    return;
  }
  const ContAssign& a = assigns[e.id];
  p = {{}, a.generation, a.hasLast};
  if (p.any) p.value = {a.last.inlineA(), a.last.inlineB()};
}

// The assignment of a unit gets a form. False: there is none but the general one, or its value is still on its way.
bool Kernel::giveForm(uint32_t number) {
  Netlist& n = netlist;
  Element& e = n.elements[number];
  const uint32_t id = e.id;
  ContAssign& a = assigns[id];
  for (uint32_t d : a.drivers) {
    const Driver& dr = drivers[d];
    if (dr.obj == kNone32) continue;
    const uint32_t obj = rep(dr.obj);
    if (dr.width > 64 || dr.lo < 0 || dr.lo + dr.width > objects[obj].width || dr.elem >= objects[obj].count ||
        staticSlot_[obj] == kNone32 || n.outputOf(d).free == Output::Shared)
      return false;
    Output& out = n.outputOf(d);
    NetlistMaker::placeOutput(out, obj, staticSlot_[obj] + dr.elem, dr, objects[obj].width <= 64);
    out.free = Output::Alone;  // (the sweep writes its nets, whatever they are)
    out.mode = objOverrides.contains(obj) ? Output::General : Output::Alone;
    n.fans[obj].planned = NetlistMaker::wantedByPlan(*this, obj);
  }
  NetlistMaker::makeElement(*this, number);
  if (e.form == Element::General) return false;
  if (e.delayed && !arrived(a)) {
    e = Element();  // another time
    e.id = id;
    return false;
  }
  ++a.generation;  // (an event that is still there brings what the net has)
  takePending(number);
  n.ofAssign[id] = number;
  NetlistMaker::findCalm(*this, number);
  return true;
}
// The nets have the last value of the assignment.
bool Kernel::arrived(const ContAssign& a) {
  if (!a.hasLast) return false;
  uint32_t lo = a.last.width();
  for (uint32_t d : a.drivers) {
    const Driver& dr = drivers[d];
    lo -= dr.width;
    if (dr.obj != kNone32 &&
        !(lv::select(objVal(rep(dr.obj), dr.elem), dr.lo, dr.width) == lv::select(a.last, lo, dr.width)))
      return false;
  }
  return true;
}

void Kernel::findPlace(uint32_t expr, WaitPlace& p) {
  const Expr& e = exprs[expr];
  if (e.op == EOp::Read && objects[e.a].kind == ObjKind::Event && staticSlot_[rep(e.a)] != kNone32)
    p.bits = {.cell = staticSlot_[rep(e.a)]}, p.width = netlist.exact ? 32 : 0;  // (how often it has been triggered)
  else
    p.width = netlist.exact && operandOf(*this, expr, p.bits) ? static_cast<uint8_t>(e.width) : 0;
}

// The tables that the netlist was made from are about to change (SDF annotation). It is to be made again before anything
// runs.
void Kernel::dissolveNetlist() {
  if (!netlist.made) return;
  tellTables();
  flat = {};
}
void Kernel::tellTables() {
  for (uint32_t d = 0; d < drivers.size(); ++d)
    if (netlist.outputOf(d).mode != Output::General) drivers[d].value = driven(d);
  for (uint32_t i = 0; i < netlist.elements.size(); ++i) {
    const Element& e = netlist.elements[i];
    const Pending& p = netlist.pending[i];
    if (e.form == Element::General) continue;
    if (e.gate) {
      Gate& g = gates[e.id];
      if (e.form == Element::Table) {
        const Primitive& u = netlist.primitives[e.x.cell];
        g.udpState = static_cast<Bit>(u.state);
        for (size_t j = 0; j < g.lastInputs.size(); ++j) g.lastInputs[j] = static_cast<Bit>(u.seen >> 2 * j & 3);
      }
      g.state = static_cast<Bit>(p.value.a | p.value.b << 1), g.hasLast = p.any, g.generation = p.generation;
    } else {
      ContAssign& a = assigns[e.id];
      a.last = LogicVec(e.width, p.value.a, p.value.b);
      a.hasLast = p.any, a.generation = p.generation;
    }
  }
}

}  // namespace vams::dig
