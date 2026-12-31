// Processes: what an `always` or `initial` leaves in its variables becomes wires, latches, registers
// with clock, enable and asynchronous controls, memory write ports and initial values (gen.h).
// The statements themselves are executed in stmt.cpp; start with ModuleGen::process.
#include <algorithm>

#include "gen.h"

namespace vams::rtlil {

// ---- initial values ---------------------------------------------------------------------------
void ModuleGen::setInitial(uint32_t node, uint32_t obj, Sig value) {
  if (net.isConst(value))
    initVal[obj] = net.value(value);
  else
    refuse(node, "an initial value of `" + nameOf(obj) + "` that is not a constant");
}

void ModuleGen::initialValue(uint32_t scope, uint32_t node, uint32_t obj) {  // reg r = 1;
  if (decl(obj).kind == ObjKind::Real) return;                               // refused where it is used
  resetState();
  mode = Mode::Initial;
  const uint32_t w = decl(obj).width;
  setInitial(node, obj, net.slice(ev(sim.bindAssignRhs(scope, sim.ast.list(NodeId(node)).back(), w, false)), 0, w));
  resetState();
  mode = Mode::Expression;
}

// ---- a process --------------------------------------------------------------------------------
void ModuleGen::process(uint32_t scope, uint32_t node) {
  resetState();
  const bool failedBefore = failed;  // each process is judged by itself
  failed = false;
  ++processId;
  if (sim.kind(node) == NodeKind::InitialBlock)
    initialProcess(scope, node);
  else
    alwaysProcess(scope, node);
  failed = failed || failedBefore;
  resetState();
  mode = Mode::Expression;
}

void ModuleGen::initialProcess(uint32_t scope, uint32_t node) {
  mode = Mode::Initial;
  execBody(node, compile(scope, sim.ast.lhs(NodeId(node))));
  if (restart) return;
  for (uint32_t obj : changedObjects()) setInitial(node, obj, finalValue(obj));
}

void ModuleGen::alwaysProcess(uint32_t scope, uint32_t node) {
  const uint32_t control = sim.ast.lhs(NodeId(node));
  if (control == 0) return refuse(node, "an `always` without an event control at its start");
  const uint32_t body = compile(scope, sim.ast.rhs(NodeId(node)));
  std::vector<Event> edges;
  const bool starred = sim.ast.list(NodeId(control)).empty();  // @*
  if (!edgesOf(scope, control, edges)) return;
  outsideReads.clear();
  mode = edges.empty() ? Mode::Level : Mode::Clocked;
  execBody(node, body);
  if (restart || failed) return;
  if (!edges.empty()) return finishClocked(node, body, std::move(edges));
  if (!starred) {
    sensitivity(scope, control);
  } else {
    if (outsideReads.empty() && hiddenReads.empty() && !log.empty())
      mismatch(node, "this process reads no signal: a simulation never runs it, the netlist holds what it assigns");
    hidden(node);
  }
  finishLevel(node);
}

void ModuleGen::execBody(uint32_t node, uint32_t body) {
  std::unordered_set<uint32_t> blocking, later, seen;
  assignedIn(body, blocking, later, seen);
  for (uint32_t o : later)
    if (blocking.count(o)) mixed.insert(o);
  net.node = node;
  exec(body);
  net.node = node;
}

// The edges of an event control; none for a list of plain signals.
bool ModuleGen::edgesOf(uint32_t scope, uint32_t control, std::vector<Event>& edges) {
  bool levels = false;
  for (uint32_t e : sim.ast.list(NodeId(control))) {
    const TK k = sim.tokKind(sim.ast.mainToken(NodeId(e)));
    if (k != TK::KwPosedge && k != TK::KwNegedge) {
      levels = true;
      continue;
    }
    mode = Mode::Expression;
    net.node = e;
    const uint32_t x = sim.bindSelf(scope, sim.ast.lhs(NodeId(e)), false);
    if (sim.exprs[x].isReal()) {
      refuse(e, "an edge of a real expression");
      return false;
    }
    const Event event{net.slice(ev(sim.finish(x)), 0, 1), k == TK::KwNegedge, e};  // an edge is one of bit 0 (9.7.2)
    if (std::ranges::none_of(edges, [&](const Event& other) {
          return other.negative == event.negative && net.same(other.sig, event.sig);
        }))
      edges.push_back(event);
  }
  if (levels && !edges.empty()) {
    refuse(control, "an event control that mixes edges with plain signals");
    return false;
  }
  return true;
}

// A list of plain signals is read as `@*`: what is missing from it is worth a warning.
void ModuleGen::sensitivity(uint32_t scope, uint32_t control) {
  std::vector<uint32_t> listed;
  for (uint32_t e : sim.ast.list(NodeId(control)))
    sim.collectReads(sim.bindSelf(scope, sim.ast.lhs(NodeId(e)), false), listed);
  std::vector<uint32_t> reads(outsideReads.begin(), outsideReads.end());
  for (uint32_t o : hiddenReads)
    if (!outsideReads.count(o)) reads.push_back(o);
  std::ranges::sort(reads);
  std::string missing;
  for (uint32_t o : reads)
    if (!std::ranges::contains(listed, o) && !cur[o * 2].width && !cur[o * 2 + 1].width)
      missing += (missing.empty() ? "`" : ", `") + nameOf(o) + "`";
  if (missing.empty()) return;
  mismatch(control,
           "the event list leaves out " + missing +
               ", which the process reads: a simulation keeps the old result when it changes, the netlist follows it");
}

// ---- without a clock: wires and latches -------------------------------------------------------
Net::Hole ModuleGen::ownValue(uint32_t obj) {
  home(obj);
  return {Net::Hole::Home, ob(obj).home, decl(obj).count, decl(obj).width};
}

void ModuleGen::finishLevel(uint32_t node) {
  for (uint32_t obj : changedObjects()) {
    for (const Net::Part& p : net.parts(finalValue(obj), ownValue(obj))) {
      if (net.isFilled(p.en, '0')) continue;
      Driver d;
      d.obj = obj, d.lo = p.lo, d.node = node;
      if (net.isFilled(p.en, '1')) {
        d.val = p.d;
      } else {
        if (net.mayZ(p.d)) refuse(node, "a latch that holds z (`" + nameOf(obj) + "`)");
        Cell c;
        c.op = Op::Dlatch;
        c.y = net.slice(home(obj), p.lo, p.width);
        c.in[0] = p.en, c.in[1] = p.d;
        d.kind = Driver::Latch;
        d.val = c.y;
        d.cell = net.addCell(c);
      }
      drive(std::move(d));
    }
  }
}

// ---- with a clock: registers and write ports --------------------------------------------------
void ModuleGen::finishClocked(uint32_t node, uint32_t body, std::vector<Event> edges) {
  const std::vector<uint32_t> changed = changedObjects();
  std::vector<Sig> finals;
  for (uint32_t o : changed) finals.push_back(finalValue(o));
  if (changed.empty() && memWrites.empty()) return;
  Clocked p;
  p.node = node;
  std::vector<Sig> assigned;
  for (size_t i = 0; i < changed.size(); ++i)
    for (const Net::Part& run : assignedRuns(changed[i], finals[i])) assigned.push_back(run.d);
  if (!splitEdges(p, body, std::move(edges), assigned)) return;
  for (size_t i = 0; i < changed.size(); ++i) registers(p, changed[i], finals[i]);
  if (!writePorts(p)) return;
  for (const auto* reads : {&outsideReads, &hiddenReads})
    for (uint32_t o : *reads) clockedReads.emplace_back(o, processId);
}

// The bits of a variable's new value that are not simply what it had there: another process may assign those,
// or be clocked by them.
std::vector<Net::Part> ModuleGen::assignedRuns(uint32_t obj, Sig value) {
  const Net::Hole own = ownValue(obj);
  std::vector<Net::Part> out;
  uint32_t pos = 0;
  for (const Chunk& c : std::vector<Chunk>(net.of(value).begin(), net.of(value).end())) {
    if (!net.isHole(c, pos, own)) {
      if (!out.empty() && out.back().lo + out.back().width == pos)
        out.back().width += c.width;
      else
        out.push_back({pos, c.width, {}, {}});
    }
    pos += c.width;
  }
  for (Net::Part& run : out) run.d = net.slice(value, run.lo, run.width);
  return out;
}

// The conditions of the first `if` of the process and of those directly in its `else`, on the
// values before the process ran.
std::vector<Sig> ModuleGen::firstConditions(uint32_t body) {
  std::vector<Sig> tests;
  for (uint32_t s = body; s;) {
    if (stmts[s].kind == Stmt::Block && list[stmts[s].a] == 1) {
      s = list[stmts[s].a + 1];
      continue;
    }
    if (stmts[s].kind != Stmt::If) break;
    const std::vector<Sig> state = cur;
    for (const Undo& u : log)
      if (u.key < cur.size()) cur[u.key] = Sig{};
    tests.push_back(condition(stmts[s].a));
    cur = state;
    s = stmts[s].c;
  }
  return tests;
}

// Which edge is the clock: the one whose signal the statements do not look at (IEEE 1364.1 5.2.2).
bool ModuleGen::splitEdges(Clocked& p, uint32_t body, std::vector<Event> edges, const std::vector<Sig>& finals) {
  auto isWire = [&](Sig s) {
    return s.n == 1 && net.of(s)[0].wire != kConstWire;
  };
  size_t clock = 0;
  if (edges.size() > 1) {
    std::vector<Sig> looked = firstConditions(body);
    looked.insert(looked.end(), finals.begin(), finals.end());
    for (const MemWrite& w : memWrites) looked.insert(looked.end(), {cur[w.key], cur[w.key + 1], cur[w.key + 2]});
    std::vector<size_t> unread;
    for (size_t i = 0; i < edges.size(); ++i) {
      std::unordered_map<uint32_t, bool> memo;
      const Chunk c = net.of(edges[i].sig)[0];
      if (!isWire(edges[i].sig) ||
          std::ranges::none_of(looked, [&](Sig s) { return net.dependsOn(s, c.wire, c.lo, memo); }))
        unread.push_back(i);
    }
    if (unread.empty())
      refuse(p.node, "a process that looks at every signal it is clocked by", "one of the edges has to be a clock");
    else if (unread.size() > 1)
      refuse(p.node, "a process with more than one clock",
             "an edge of an asynchronous set or reset is one whose signal the first `if` of the process tests");
    if (unread.size() != 1) return false;
    clock = unread[0];
  }
  p.clock = edges[clock];
  edges.erase(edges.begin() + static_cast<ptrdiff_t>(clock));
  p.controls = std::move(edges);
  for (size_t i = 0; i < p.controls.size(); ++i)
    for (size_t k = i + 1; k < p.controls.size(); ++k)
      if (net.same(p.controls[i].sig, p.controls[k].sig)) {
        refuse(p.node, "a process that runs at both edges of a signal");
        return false;
      }
  if (net.isConst(p.clock.sig)) {
    refuse(p.clock.node, "a clock that is a constant");
    return false;
  }
  auto level = [&](const Event& e, bool active) {  // its signal with the value of one side of the edge
    const Chunk c = net.of(e.sig)[0];
    return Net::Cofactor{c.wire, c.lo, active != e.negative ? '1' : '0', {}};
  };
  if (isWire(p.clock.sig)) p.atEdge = level(p.clock, true);
  for (const Event& e : p.controls) p.active.push_back(level(e, true)), p.inactive.push_back(level(e, false));
  return true;
}

Sig ModuleGen::atClockEdge(Clocked& p, Sig s) {
  return p.atEdge ? net.cofactor(s, *p.atEdge) : s;
}

// The value while each asynchronous control is active, the one with priority first; `value` becomes
// what is loaded at the clock edge.
bool ModuleGen::asyncValues(Clocked& p, uint32_t obj, Sig& value, std::vector<AsyncValue>& out) {
  std::vector<size_t> left(p.controls.size());
  for (size_t i = 0; i < left.size(); ++i) left[i] = i;
  Sig before = net.bit(true);  // no control of higher priority is active
  while (!left.empty()) {
    // A control has priority over those its value does not depend on.
    size_t first = 0;
    Sig there;
    for (; first < left.size(); ++first) {
      there = net.cofactor(value, p.active[left[first]]);
      const bool alone = std::ranges::none_of(left, [&](size_t other) {
        std::unordered_map<uint32_t, bool> memo;
        return other != left[first] && net.dependsOn(there, p.active[other].wire, p.active[other].bit, memo);
      });
      if (alone) break;
    }
    if (first == left.size()) {
      refuse(p.node, "the asynchronous controls of `" + nameOf(obj) + "`", "which of them has priority cannot be told");
      return false;
    }
    const size_t event = left[first];
    const Event& e = p.controls[event];
    const Sig on = e.negative ? net.bitNot(e.sig) : e.sig;
    out.push_back({net.andBit(before, on), event, there, net.parts(there, ownValue(obj))});
    before = net.andBit(before, net.bitNot(on));
    value = net.cofactor(value, p.inactive[event]);
    left.erase(left.begin() + static_cast<ptrdiff_t>(first));
  }
  return true;
}

namespace {
const Net::Part& partAt(const std::vector<Net::Part>& parts, uint32_t bit) {
  size_t i = 0;
  while (parts[i].lo + parts[i].width <= bit) ++i;
  return parts[i];
}
}  // namespace

// The registers of a variable: runs of bits with one enable and one kind of asynchronous value.
void ModuleGen::registers(Clocked& p, uint32_t obj, Sig value) {
  home(obj);
  if (net.mayZ(value))
    return refuse(p.node, "a register that holds z (`" + nameOf(obj) + "`)", "assign the z where the register is read");
  std::vector<uint32_t> cuts;
  const std::vector<Net::Part> assigned = assignedRuns(obj, value);
  for (const Net::Part& run : assigned) cuts.push_back(run.lo), cuts.push_back(run.lo + run.width);
  std::vector<AsyncValue> controls;
  if (!asyncValues(p, obj, value, controls)) return;
  Next next{atClockEdge(p, value), {}, {}};
  if (!net.picksConstants(next.value, ownValue(obj))) {
    const Sig rest = controls.empty() ? net.withoutResets(next.value, ownValue(obj), next.resets) : next.value;
    next.parts = net.parts(rest, ownValue(obj));
    for (const Net::Part& s : next.parts) cuts.push_back(s.lo);
    for (const Net::Reset& r : next.resets) cuts.push_back(r.lo), cuts.push_back(r.lo + r.width);
  }
  const auto cutAtChunks = [&](Sig s) {
    uint32_t pos = 0;
    for (const Chunk& x : net.of(s)) cuts.push_back(pos), pos += x.width;
  };
  for (const AsyncValue& c : controls) {
    for (const Net::Part& a : c.parts) cuts.push_back(a.lo);
    cutAtChunks(c.value);  // constants apart from signals
  }
  std::ranges::sort(cuts);
  cuts.erase(std::unique(cuts.begin(), cuts.end()), cuts.end());

  std::vector<Cell> cells;
  std::vector<uint32_t> los;
  auto run = assigned.begin();
  for (size_t i = 0; i + 1 < cuts.size(); ++i) {
    while (run != assigned.end() && run->lo + run->width <= cuts[i]) ++run;
    if (run == assigned.end() || cuts[i] < run->lo) continue;
    Cell c;
    if (!registerRun(p, obj, next, controls, cuts[i], cuts[i + 1] - cuts[i], c)) continue;
    if (!cells.empty() && los.back() + cells.back().y.width == cuts[i] && joinRegister(cells.back(), c)) {
      cells.back().y = net.slice(home(obj), los.back(), cells.back().y.width + c.y.width);
      continue;
    }
    cells.push_back(c);
    los.push_back(cuts[i]);
  }
  for (const Cell& c : cells) {
    if (c.op == Op::Aldff)
      mismatch(p.node, "`" + nameOf(obj) +
                           "` is loaded asynchronously with a value that is not constant: the netlist follows the "
                           "value while the control is active, a simulation takes it at the edge");
    if (c.op == Op::Dffsr)
      mismatch(p.node, "`" + nameOf(obj) +
                           "` has an asynchronous set and an asynchronous reset: where one ends while the other is "
                           "still active, a simulation waits for the next edge, the netlist does not");
  }
  for (size_t i = 0; i < cells.size(); ++i) {
    Driver d;
    d.kind = Driver::Register;
    d.obj = obj, d.lo = los[i], d.val = cells[i].y, d.node = p.node;
    cells[i].node = p.node;
    d.cell = net.addCell(cells[i]);
    drive(std::move(d));
  }
}

// The flip-flops of bits [lo, lo + width), on which nothing changes from bit to bit; false: they
// are assigned nothing but themselves. A register that takes only constants may be the state of a machine: it
// has neither enable nor synchronous reset, for Yosys looks for those in $dff and $adff alone (fsm_detect).
bool ModuleGen::registerRun(const Clocked& p, uint32_t obj, const Next& next, const std::vector<AsyncValue>& controls,
                            uint32_t lo, uint32_t width, Cell& c) {
  struct Load {  // what a control puts into these bits
    const AsyncValue* control;
    Sig value;
  };
  std::vector<Load> loads;
  const Sig q = net.slice(home(obj), lo, width);
  Sig d = net.slice(next.value, lo, width), en = net.bit(true);
  if (!next.parts.empty()) {
    const Net::Part& s = partAt(next.parts, lo);
    en = s.en;
    if (!net.isFilled(en, '0')) d = net.slice(s.d, lo - s.lo, width);
  }
  for (const AsyncValue& control : controls) {
    const Net::Part& a = partAt(control.parts, lo);
    if (net.isFilled(a.en, '0')) {  // not affected: they keep their value while the control is active
      if (next.parts.empty())
        d = net.mux(control.on, d, q);
      else
        en = net.andBit(en, net.bitNot(control.on));
      continue;
    }
    if (!net.isFilled(a.en, '1')) {
      refuse(p.node, "an asynchronous set or reset of `" + nameOf(obj) + "` that depends on another condition");
      break;
    }
    loads.push_back({&control, net.slice(a.d, lo - a.lo, width)});
  }
  c.flags = p.clock.negative ? F_ClkLow : 0;
  c.y = q;
  if (loads.empty()) {
    const auto reset =
        std::ranges::find_if(next.resets, [&](const Net::Reset& r) { return r.lo <= lo && lo < r.lo + r.width; });
    const bool resets = reset != next.resets.end();
    if (net.same(d, q) || (net.isFilled(en, '0') && !resets)) return false;
    c.op = resets && !net.isFilled(en, '0') ? Op::Sdff : Op::Dff;
    if (c.op == Op::Sdff) {
      c.in[3] = reset->on, c.in[4] = net.slice(reset->value, lo - reset->lo, width);
      if (const Cell* n = net.driver(net.of(reset->on)[0].wire); n && n->op == Op::Not) {
        c.in[3] = net.bitNot(reset->on);
        c.flags |= F_AsyncLow;
      }
    }
  } else if (std::ranges::all_of(loads, [&](const Load& l) { return net.isConst(l.value); })) {
    const bool oneValue = std::ranges::all_of(loads, [&](const Load& l) { return net.same(l.value, loads[0].value); });
    c.op = oneValue ? Op::Adff : Op::Dffsr;
    if (oneValue) c.in[4] = loads[0].value;
  } else {
    c.op = Op::Aldff;
    c.in[4] = loads[0].value;
    for (size_t k = loads.size(); k-- > 0;) c.in[4] = net.mux(loads[k].control->on, c.in[4], loads[k].value);
  }
  if (c.op == Op::Dffsr) {
    std::vector<Sig> set(width, net.bit(false)), clear(width, net.bit(false));
    for (const Load& l : loads)
      for (uint32_t b = 0; b < width; ++b) {
        Sig& to = net.bitAt(l.value, b) == '1' ? set[b] : clear[b];
        to = net.orBit(to, l.control->on);
      }
    c.in[3] = net.concat(set), c.in[4] = net.concat(clear);
  } else if (loads.size() == 1 && loads[0].control == &controls[0]) {  // the signal itself, with its polarity
    const Event& e = p.controls[controls[0].event];
    c.in[3] = e.sig;
    if (e.negative) c.flags |= F_AsyncLow;
  } else if (!loads.empty()) {
    c.in[3] = net.bit(false);
    for (const Load& l : loads) c.in[3] = net.orBit(c.in[3], l.control->on);
  }
  c.in[0] = p.clock.sig;
  c.in[1] = net.isFilled(en, '0') && !loads.empty() ? q : d;
  if (!net.isFilled(en, '1') && !net.isFilled(en, '0')) c.in[2] = en;
  return true;
}

// Widens `a` by its upper neighbour `b` if the same signals control both; the caller widens the output.
bool ModuleGen::joinRegister(Cell& a, const Cell& b) {
  auto same = [&](int port) {
    return a.in[port].width == b.in[port].width && net.same(a.in[port], b.in[port]);
  };
  const bool controlPerBit = a.op == Op::Dffsr;
  if (a.op != b.op || a.flags != b.flags || !same(2) || (!controlPerBit && !same(3))) return false;
  a.in[1] = net.concat({a.in[1], b.in[1]});
  if (controlPerBit) a.in[3] = net.concat({a.in[3], b.in[3]});
  if (a.in[4].width) a.in[4] = net.concat({a.in[4], b.in[4]});
  return true;
}

// Write ports, in the order of the statements: a later one wins where two hit one word.
bool ModuleGen::writePorts(Clocked& p) {
  for (const MemWrite& w : memWrites) {
    Sig en = cur[w.key].width ? cur[w.key] : net.filled(decl(w.obj).width, '0');
    for (Net::Cofactor& active : p.active)
      if (!net.isFilled(net.cofactor(en, active), '0')) {
        toRegisters(w.obj, w.node, "is written by an asynchronous set or reset");
        return false;
      }
    en = atClockEdge(p, en);
    if (net.isFilled(en, '0') || !cur[w.key].width) continue;
    Cell c;
    c.op = Op::Memwr;
    c.flags = p.clock.negative ? F_ClkLow : 0;
    c.node = w.node;
    c.aux = w.obj;
    c.in[0] = p.clock.sig, c.in[1] = en;
    c.in[2] = atClockEdge(p, cur[w.key + 1]), c.in[3] = atClockEdge(p, cur[w.key + 2]);
    net.addCell(c);
    ob(w.obj).written = true;
  }
  return true;
}

}  // namespace vams::rtlil
