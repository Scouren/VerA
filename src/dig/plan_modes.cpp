// The planner (planner.h): which way every process and assignment runs. First by its own text (`sweepAssigns`,
// `classify`), then by what the rest of the design does with its variables: what waits, reads and writes beside the
// plan (`findThreads`, `findEarly`), and who shares variables with whom, until nothing changes any more
// (`settleModes`). What does not fit runs by events: always right.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <map>

#include "planner.h"

namespace vams::dig::planning {

using Mode = Plan::Mode;
using Keep = Plan::Keep;

namespace {
bool tells() {  // VAMSC_DIG_STATS=3: why something runs by events
  const char* tell = std::getenv("VAMSC_DIG_STATS");
  return tell && tell[0] == '3';
}
bool strobes(const Instr& in) {
  auto between = [&](Sys first, Sys last) {
    return in.a >= static_cast<uint32_t>(first) && in.a <= static_cast<uint32_t>(last);
  };
  return in.op == SOp::SysTask && (between(Sys::Strobe, Sys::Strobeh) || between(Sys::Fstrobe, Sys::Fstrobeh));
}
}  // namespace

// ---- assignments ----
// The bits of net `o` that its drivers give, element by element: each driver an assignment of the sweep, no bit twice.
bool Planner::drivenOnce(uint32_t o) const {
  std::map<uint32_t, std::vector<uint64_t>> elems;  // element -> bits driven
  for (uint32_t d : k.objDrivers[o]) {
    if (ownerOf[d] == kNone32 || !p.swept[ownerOf[d]]) return false;
    const Driver& dr = k.drivers[d];
    std::vector<uint64_t>& driven = elems[dr.elem];
    driven.resize((k.objects[o].width + 63) / 64, 0);
    for (uint32_t b = static_cast<uint32_t>(dr.lo), left = dr.width; left;) {
      const uint32_t n = std::min(left, 64 - b % 64);
      const uint64_t m = maskOf(n) << b % 64;
      if (driven[b / 64] & m) return false;
      driven[b / 64] |= m;
      b += n;
      left -= n;
    }
  }
  return true;
}
// Every driver of a net that they drive is one of them (the kernels take an array as a whole).
void Planner::sweepAssigns() {
  p.swept.assign(k.assigns.size(), 0);
  ownerOf.assign(k.drivers.size(), kNone32);
  for (uint32_t i = 0; i < k.assigns.size(); ++i) {
    for (uint32_t d : k.assigns[i].drivers) ownerOf[d] = i;
    p.swept[i] = assignOk(i);
  }
  for (bool again = true; again;) {
    again = false;
    for (uint32_t o = 0; o < k.objects.size() && o < k.objDrivers.size(); ++o) {
      if (drivenOnce(o)) continue;
      for (uint32_t d : k.objDrivers[o])
        if (ownerOf[d] != kNone32 && std::exchange(p.swept[ownerOf[d]], 0)) again = true;
    }
  }
  assignReads.assign(k.assigns.size(), {});
  assignWrites.assign(k.assigns.size(), {});
  for (uint32_t i = 0; i < k.assigns.size(); ++i) {
    if (!p.swept[i]) continue;
    const ContAssign& a = k.assigns[i];
    reads(a.expr, whole(k.exprs[a.expr].width), assignReads[i]);
    for (uint32_t d : a.drivers) {
      const Driver& dr = k.drivers[d];
      const uint32_t o = k.rep(dr.obj), lo = static_cast<uint32_t>(dr.lo);
      assignWrites[i].push_back(Bits{o, dr.elem, touches(k.objects[o].width, lo, dr.width), lo, dr.width});
    }
  }
}
void Planner::tellAssigns() {
  auto nameOf = [&](uint32_t driver) {
    return std::string(k.symText(k.objects[k.drivers[driver].obj].name));
  };
  for (uint32_t i = 0; i < k.assigns.size(); ++i) {
    const ContAssign& a = k.assigns[i];
    if (p.swept[i] || a.collapsed || a.drivers.empty()) continue;
    std::fprintf(stderr, "vamsc digital: an assignment to `%s` is one of the event queue%s%s\n",
                 nameOf(a.drivers[0]).c_str(), a.isPort ? " (a port)" : "", fusable(a.expr) ? "" : ": an operator");
  }
  for (const Gate& g : k.gates)
    if (!g.outDrivers.empty())
      std::fprintf(stderr, "vamsc digital: a gate that drives `%s` is one of the event queue\n",
                   nameOf(g.outDrivers[0]).c_str());
}

// ---- processes: what their form allows ----
void Planner::classify(uint32_t i) {
  if (!(i < k.processIsAlways.size() && k.processIsAlways[i])) return;
  const Code& c = k.codes[k.processes[i].first];
  why[i] = "no event control at its head";
  if (c.ins.size() < 2 || c.ins[0].op != SOp::WaitEvent || c.ins.back().op != SOp::Jump || c.ins.back().a != 0) return;
  const EventControl& ec = k.eventControls[c.ins[0].a];
  bool variables = !ec.items.empty(), edges = true,
       levels = true;  // it waits for whole variables, for edges alone, for changes alone
  for (const EventItem& it : ec.items) {
    const Expr& x = k.exprs[it.expr];
    if (x.op != EOp::Read) {
      variables = false;
      break;
    }
    const uint32_t o = k.rep(x.a);
    const Object& d = k.objects[o];
    if (d.isAuto || (it.edge != 4 && (!d.dims.empty() || d.kind == ObjKind::Real))) variables = false;
    const bool edge = it.edge == 1 || it.edge == 2;
    edges = edges && edge;
    levels = levels && !edge;
    const std::pair<uint32_t, uint8_t> s{edge && delays ? k.passedOn(ownerOf, o) : o, edge ? it.edge : uint8_t(0)};
    if (!std::ranges::contains(sense[i], s)) sense[i].push_back(s);
  }
  why[i] = !variables ? "it waits for an expression, or for part of a variable"
                      : "it waits in its body, or has a statement of the event queue";
  if (!variables || !runsThrough(c)) return;
  p.mode[i] = Mode::Exact;
  why[i] = "neither clocked nor logic";
  if (!unrollLoops(k, c, flat[i]) || !body(flat[i], bodies[i])) {
    why[i] = "a statement or a loop";
    bodies[i] = Body();
  } else if (edges) {
    const bool idle = bodies[i].writes.empty() && !bodies[i].says && k.closed;  // what it writes, nobody sees
    p.mode[i] = idle ? Mode::Never : Mode::Group;
  } else if (levels && isLogic(i)) {
    p.mode[i] = Mode::Sweep;
  }
}
// A process that waits for changes alone: whether its text is logic, and what it keeps (`keeps`), whether it writes
// with `<=` (`late`).
bool Planner::isLogic(uint32_t i) {
  const Body& b = bodies[i];
  bool latch = false, fits = writesFirst(flat[i], b, kNone32, &latch);
  if (latch) {
    bool really = false;
    writesFirst(flat[i], b, kNone32, &really, true);
    keeps[i] = really ? Keep::Latch : Keep::Selector;
  }
  if (!fits) why[i] = "it reads what it writes later";
  if (std::ranges::any_of(b.writes, &Write::nba)) {
    late[i] = !latch && !b.delay && std::ranges::all_of(b.writes, [&](const Write& w) {
      return w.nba && std::ranges::none_of(b.reads, [&](const auto& x) { return x.second.obj == w.to.obj; });
    });
    if (!late[i]) fits = false, why[i] = "logic that writes with <=";
  }
  if (b.says) fits = false, why[i] = "logic that prints";  // as often as it is evaluated
  auto plain = [&](uint32_t o) {
    return k.objects[o].count == 1;
  };
  for (const auto& [pc, r] : b.reads) {  // the list names everything that it reads
    const uint32_t o = r.obj;
    if (std::ranges::any_of(sense[i], [&](const auto& s) { return s.first == o; }) ||
        std::ranges::any_of(b.writes, [&](const Write& w) { return w.to.obj == o; }))
      continue;
    if (!late[i] && plain(o) && std::ranges::all_of(sense[i], [&](const auto& s) { return plain(s.first); }) &&
        std::ranges::all_of(b.writes, [&](const Write& w) { return plain(w.to.obj); }))
      keeps[i] = Keep::Listed;
    else
      fits = false, why[i] = "it reads what it does not wait for";
  }
  return fits;
}

// ---- what runs beside the plan: threads, tasks, functions ----
void Planner::targets(uint32_t lval, std::vector<uint32_t>& out) const {
  const LVal& l = k.lvals[lval];
  if (l.op == LOp::Concat) {
    for (uint32_t i = 0; i < k.extra[l.a]; ++i) targets(k.extra[l.a + 1 + i], out);
  } else if (l.obj != kNone32) {
    out.push_back(k.rep(l.obj));
  }
}
// The variables that the statements from `first` on may write.
std::vector<uint32_t> Planner::written(const Code& c, size_t first) const {
  std::vector<uint32_t> out, objs;
  for (size_t pc = first; pc < c.ins.size(); ++pc) {
    const Instr& in = c.ins[pc];
    if (writesTo(in.op)) targets(in.a, out);
    if (in.op == SOp::CallTask)
      for (uint32_t at = in.b + 1 + 2 * k.extra[in.b], i = 0; i < k.extra[at]; ++i)
        targets(k.extra[at + 2 + 2 * i], out);
    if (in.op != SOp::SysTask) continue;
    objs.clear();  // an output argument
    for (uint32_t i = 0; i < k.extra[in.b]; ++i) k.collectReads(k.extra[in.b + 1 + i], objs);
    for (uint32_t o : objs) out.push_back(k.rep(o));
  }
  return out;
}
// Whether a thread can go on in a time step after clocked processes have run in it: not if it only ever waits for a
// time to come.
bool Planner::comesBack(const Code& c) const {
  return std::ranges::any_of(c.ins, [&](const Instr& in) {
    if (in.op == SOp::Delay)
      return k.exprs[in.b].op != EOp::Const || k.exprs[in.b].isReal() || k.delayOf(in.b, in.scope) == 0;
    return in.op == SOp::WaitEvent || in.op == SOp::WaitCond || in.op == SOp::Fork || in.op == SOp::Disable;
  });
}
// The first statement that a thread can come to after it has waited.
size_t Planner::afterWait(const Code& c) const {
  auto waits = [](const Instr& in) {
    return in.op == SOp::Delay || in.op == SOp::WaitEvent || in.op == SOp::WaitCond || in.op == SOp::CallTask ||
           in.op == SOp::Fork;
  };
  size_t from = static_cast<size_t>(std::ranges::find_if(c.ins, waits) - c.ins.begin());
  for (size_t pc = c.ins.size(); pc-- > from;)
    if (const Instr& in = c.ins[pc]; (in.op == SOp::Jump || in.op == SOp::JumpIfNot) && in.a < from) from = in.a;
  return from;
}
template <class Fn>
void Planner::eachBeside(Fn&& fn) const {  // fn(code, whether it is a routine: a task or a function)
  for (uint32_t c = 0; c < k.codes.size(); ++c)
    if (!isProcCode[c]) fn(k.codes[c], true);
  for (uint32_t i = 0; i < p.mode.size(); ++i)
    if (p.mode[i] == Mode::Thread) fn(k.codes[k.processes[i].first], false);
}
// Plan::threadReads and midReads, and threadWrites.
void Planner::findThreads() {
  const size_t nObj = k.objects.size();
  threadWrites.assign(nObj, 0), writtenLater.assign(nObj, 0);
  p.threadReads.assign(nObj, 0);
  p.midReads.assign(nObj, 0);
  bool someBack = false;
  eachBeside([&](const Code& c, bool) { someBack = someBack || comesBack(c); });
  eachBeside([&](const Code& c, bool routine) {
    for (uint32_t o : written(c)) threadWrites[o] = 1;
    for (uint32_t o : written(c, routine ? 0 : afterWait(c))) writtenLater[o] = 1;
    markReads(c, p.threadReads);
    if (!(routine ? someBack : comesBack(c))) return;
    markReads(c, p.midReads);
    // ... or write: what a clocked process has given a variable with `=` is not in vals yet. (Not what it does before
    // it first waits.)
    for (uint32_t o : written(c, routine ? 0 : afterWait(c))) p.midReads[o] = 1;
  });
  std::vector<uint32_t> objs;
  for (const TimingCheckRt& t : k.timingChecks)  // a violation toggles its notifier (15.5)
    if (t.notifier != kNone32) targets(t.notifier, objs);
  for (uint32_t o : objs) threadWrites[o] = writtenLater[o] = p.threadReads[o] = p.midReads[o] = 1;
  objs.clear();
  for (uint32_t i = 0; i < p.mode.size(); ++i)  // $strobe reads its arguments at the end of the time step
    if (p.mode[i] != Mode::Thread && bodies[i].says)
      for (const Instr& in : k.codes[k.processes[i].first].ins)
        for (uint32_t j = 0; strobes(in) && j < k.extra[in.b]; ++j) k.collectReads(k.extra[in.b + 1 + j], objs);
  for (uint32_t o : objs) p.threadReads[k.rep(o)] = 1;
}
// Variables that only such threads write with `=` as go on when time does: they do before anything that is scheduled in
// the time step.
void Planner::findEarly() {
  earlyClock.assign(k.objects.size(), 1);
  auto notEarly = [&](const std::vector<uint32_t>& objs) {
    for (uint32_t o : objs) earlyClock[o] = 0;
  };
  for (uint32_t c = 0; c < k.codes.size(); ++c)
    if (!isProcCode[c]) notEarly(written(k.codes[c]));
  for (uint32_t i = 0; i < p.mode.size(); ++i) {
    const Code& c = k.codes[k.processes[i].first];
    if (p.mode[i] != Mode::Thread || comesBack(c)) {
      notEarly(written(c));
      continue;
    }
    std::vector<uint32_t> objs;
    for (const Instr& in : c.ins)
      if (in.op == SOp::AssignNB) targets(in.a, objs);
    notEarly(objs);
  }
}

// ---- who shares variables with whom ----
Planner::Users::Users(size_t objects) : writers(objects), readers(objects) {}
void Planner::Users::read(uint32_t o, uint32_t who) {
  if (const uint32_t* was = readers.last(o); !was || *was != who) readers.add(o, who);
}
Planner::Users Planner::findUsers() const {
  Users users(k.objects.size());
  std::vector<uint32_t> objs;
  auto expr = [&](uint32_t e) {
    objs.clear();
    k.collectReads(e, objs);
    for (uint32_t o : objs) users.read(k.rep(o), kOther);
  };
  auto code = [&](const Code& c) {
    for (const Instr& in : c.ins) {
      switch (in.op) {
        case SOp::Case:
          expr(in.a);
          for (uint32_t i = 0; i < k.extra[in.b]; i += 2) expr(k.extra[in.b + 1 + i]);
          break;
        case SOp::Assign:
        case SOp::AssignNB:
        case SOp::Eval:
        case SOp::JumpIfNot:
        case SOp::RepeatBegin: expr(in.b); break;
        case SOp::SysTask:
          for (uint32_t i = 0; i < k.extra[in.b]; ++i) expr(k.extra[in.b + 1 + i]);
          break;
        default: break;
      }
    }
  };
  for (uint32_t c = 0; c < k.codes.size(); ++c)
    if (!isProcCode[c]) code(k.codes[c]);
  for (uint32_t i = 0; i < k.assigns.size(); ++i) {
    if (!p.swept[i] && !k.assigns[i].collapsed) expr(k.assigns[i].expr);
    for (uint32_t n = 0; p.swept[i] && n < assignReads[i].size(); ++n) users.read(assignReads[i][n].obj, kLogic | i);
  }
  for (const Gate& g : k.gates)
    for (uint32_t e : g.inputs) expr(e);
  for (uint32_t i = 0; i < p.mode.size(); ++i) {
    if (p.mode[i] == Mode::Exact) {
      const Code& c = k.codes[k.processes[i].first];
      code(c);
      for (uint32_t o : written(c)) users.writers.add(o, {i, Bits{o, kAny, ~uint64_t(0)}});
    }
    if (!inPlan(i)) continue;
    for (const auto& [pc, r] : bodies[i].reads) users.read(r.obj, i);
    for (const Write& w : bodies[i].writes) users.writers.add(w.to.obj, {i, w.to});
  }
  return users;
}
// Logic that keeps its value until what it names changes sees a register change and change back.
bool Planner::seesTwice(uint32_t i, const Users& users) {
  return std::ranges::any_of(sense[i], [&](const auto& s) {
    return std::ranges::any_of(users.writers[s.first], [&](const auto& w) {
      return inPlan(w.first) && twice(flat[w.first], bodies[w.first], s.first);
    });
  });
}
// A variable that everyone who reads it has written before (the loop variable that two blocks share) carries nothing
// from one to the other.
bool Planner::scratch(uint32_t o, const Users& users) {
  if (p.threadReads[o] || p.observed[o]) return false;
  for (uint32_t r : users.readers[o]) {
    if (r >= kLogic || !inPlan(r) || !writesFirst(flat[r], bodies[r], o)) return false;
    if (std::ranges::none_of(bodies[r].writes, [&](const Write& w) { return w.to.obj == o && !w.nba; })) return false;
  }
  return std::ranges::none_of(users.writers[o], [&](const auto& w) { return p.mode[w.first] == Mode::Exact; });
}
// Whether nobody can tell process i, in a group or in the sweep, from one that runs by events, going by what it writes.
bool Planner::fits(uint32_t i, const Users& users) {
  const Body& b = bodies[i];
  const bool sweep = p.mode[i] == Mode::Sweep;
  if (!onceInOrder(flat[i], b)) return false;
  if (b.says && std::ranges::any_of(b.writes, [&](const Write& w) { return p.observed[w.to.obj] == 1; }))
    return false;  // it would come before the others that print
  for (const Write& w : b.writes) {
    const uint32_t o = w.to.obj;
    const bool shared = std::ranges::any_of(users.writers[o], [&](const auto& v) {
      const auto& [who, bits] = v;
      return who != i && overlap(bits, w.to) && !(w.nba && (inTurn(i, who, o) || twoClocks(i, who, o)));
    });
    bool alone = std::ranges::all_of(users.readers[o], [&](uint32_t r) { return r == i; });
    if (!sweep && !w.nba && !shared && !alone) alone = unseen(o, i, users);
    if (!w.nba && (shared || (!sweep && !alone)) && scratch(o, users)) continue;
    if (shared) return false;
    if (sweep) {  // woken by its own output: only its own writes may change it (they do not wake it)
      if (threadWrites[o] && std::ranges::any_of(sense[i], [&](const auto& s) { return s.first == o; })) return false;
    } else if (!w.nba) {
      if (!alone || p.observed[o] == 1 || (p.observed[o] && !unseen(o, i, users))) return false;
      if (std::ranges::any_of(b.writes, [&](const Write& v) { return v.nba && v.to.obj == o; }))
        return false;  // = and <= of one variable
    }
  }
  return true;
}
// A process that does not fit runs by events, which may keep others from fitting: until none is left.
void Planner::settleModes() {
  for (bool again = true; again;) {
    again = false;
    auto byEvents = [&](uint32_t i, const char* reason) {
      p.mode[i] = Mode::Exact;
      why[i] = reason;
      again = true;
    };
    apart.clear();
    observe();
    const Users users = findUsers();
    for (uint32_t i = 0; i < p.mode.size(); ++i)
      if (p.mode[i] == Mode::Sweep && keeps[i] == Keep::Listed && seesTwice(i, users))
        byEvents(i, "it does not wait for all it reads, and what it waits for may change twice");
    for (uint32_t i = 0; i < p.mode.size(); ++i) {
      if (!inPlan(i)) continue;
      if (!fits(i, users))
        byEvents(i, "others write or read what it writes with =");
      else if (late[i] && !staysLate(i, users))
        byEvents(i, "logic that writes with <=, and somebody could tell that from =");
    }
  }
}
void Planner::tellModes() const {
  for (uint32_t i = 0; i < p.mode.size(); ++i) {
    if (p.mode[i] != Mode::Exact && !(p.mode[i] == Mode::Thread && *why[i])) continue;
    const uint32_t at = k.codes[k.processes[i].first].ins[0].node;
    std::fprintf(stderr, "vamsc digital: process %u%s in `%s` runs by events: %s (syntax node %u)\n", i,
                 i >= p.made ? " (made)" : "", k.scopes[k.processes[i].second].path.c_str(), why[i], at);
  }
}
// Logic that writes with `<=` is swept like the rest, as if it wrote with `=` (Plan::late: the groups that are woken go
// first).
void Planner::sweepLate() {
  for (uint32_t i = 0; i < p.mode.size(); ++i) {
    if (p.mode[i] != Mode::Sweep || !late[i]) continue;
    p.late = true;
    for (Code* c : {&k.codes[k.processes[i].first], &flat[i]})
      for (Instr& in : c->ins)
        if (in.op == SOp::AssignNB) in.op = SOp::Assign, in.c = 0;
    for (Write& w : bodies[i].writes) w.nba = false;
  }
}

void Planner::chooseModes() {
  sweepAssigns();
  if (tells()) tellAssigns();
  const size_t n = k.processes.size();
  p.mode.assign(n, Mode::Thread);
  bodies.assign(n, {});
  flat.assign(n, {});
  sense.assign(n, {});
  keeps.assign(n, Keep::Nothing);
  why.assign(n, "");
  late.assign(n, 0);
  isProcCode.assign(k.codes.size(), 0);
  for (const auto& [code, scope] : k.processes) isProcCode[code] = 1;
  for (uint32_t i = 0; i < n; ++i) classify(i);
  if (k.closed) never();
  findThreads();
  findDumped();
  findEarly();
  join();
  settleModes();
  if (tells()) tellModes();
  sweepLate();
  for (uint32_t i = p.made; i < n; ++i) p.shorts = p.shorts || (keeps[i] == Keep::Listed && p.mode[i] == Mode::Sweep);
}

}  // namespace vams::dig::planning
