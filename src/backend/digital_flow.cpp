// The kernel of a component that has no equals (digital_cycle.cpp has those with many): its
// clocked processes and the logic they read as one program (digital_flow_body.h makes the code
// of each). The registers stay in memory, each at its place: a processor has too few of its own,
// and moving values between them costs more than the loads.
//
// A small one is a single function per cycle. A process writes a register where the statement
// stands; who reads it later in the same cycle has loaded it before (`old`).
//
// A large one, or one with several clocks, is cut into *parts*: the processes of a module instance
// with one edge list, or logic that several of them read. A part is a function that writes its
// registers in place and marks who reads what has changed. A part that is not marked would compute
// what it did before: it is passed over, and most of a large design is, in most cycles. What is
// read under a condition alone (the data beside a `valid`) marks only those that came there
// the last time they ran.
//
// All parts of a cycle have to see the registers as they were. So who reads a register runs before
// who writes it (`arrange`): against the flow of a pipeline. Where the parts go round in a circle some
// register's new value waits beside it (`shadows`) until all have run (`commit`).
//
// Clocks that the design makes itself (a divider, a gate) are followed here too: after a cycle
// `edges` says which groups they wake, and those run next, as in the event queue: with the
// logic settled, all on the same state.
//
// Of the two versions of the code the fast one runs while no register has an unknown bit; when it
// gives up, the slow one does that cycle. In a component of one part `tick` chooses, and stays with the
// slow one longer each time. Of several parts each has its own choice (`dimAt`): the slow version as
// long as something it reads or writes is unknown, so an x that never goes away costs its readers alone.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <numeric>

#include "digital_flow.h"
#include "vams/base/stages.h"

namespace vams::be::cyc {

uint32_t Flow::cost(uint32_t id) const {
  const Expr& e = k.exprs[id];
  const uint32_t own = e.width > 64 ? wordsOf(e.width) : 1;
  auto list = [&](uint32_t at) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < k.extra[at]; ++i) n += cost(k.extra[at + 1 + i]) + own;
    return n;
  };
  switch (e.op) {
    case EOp::Const: return 0;
    case EOp::Read: return 1;
    case EOp::ReadElem: return 4;
    case EOp::Concat:
    case EOp::Resolve: return list(e.a);
    case EOp::SysCall: return list(e.b);
    case EOp::Repl: return cost(e.b) + own;
    case EOp::Neg:
    case EOp::BitNot:
    case EOp::LogNot:
    case EOp::RedAnd:
    case EOp::RedNand:
    case EOp::RedOr:
    case EOp::RedNor:
    case EOp::RedXor:
    case EOp::RedXnor:
    case EOp::Resize:
    case EOp::PartSel: return cost(e.a) + own;
    case EOp::Cond: return cost(e.a) + cost(e.b) + cost(e.c) + own;
    case EOp::Div:
    case EOp::Mod:
    case EOp::Pow: return cost(e.a) + cost(e.b) + 25 * own;
    default: return cost(e.a) + cost(e.b) + own;
  }
}

uint32_t Flow::cost(const Code& code) const {
  uint32_t all = 0;
  for (const Instr& in : code.ins) {
    if (in.op == SOp::Assign || in.op == SOp::AssignNB) all += cost(in.b) + 1;
    if (in.op == SOp::JumpIfNot) all += cost(in.b) + 1;
    if (in.op == SOp::Case) all += cost(in.a) + code.caseTables[in.b][0] / 2;
  }
  return all;
}

uint32_t Flow::unitCost(uint32_t u) const {
  const Plan::Unit& un = k.plan.units[u];
  return un.proc ? cost(d.codeOf(un.id)) : cost(k.assigns[un.id].expr);
}

Flow::Below Flow::below(const std::vector<std::set<uint32_t>>& objs) {
  Below is{{}, std::vector<uint64_t>(k.seen->words), std::vector<uint64_t>(k.seen->words)};
  std::vector<uint32_t> todo;
  for (uint32_t which = 0; which < 2; ++which)
    for (uint32_t o : objs[which]) {
      k.seen->add(is.all, o);
      if (!which) k.seen->add(is.first, o);
      todo.push_back(o);
    }
  Bits done(k.objects.size() / 64 + 1), units(k.plan.units.size() / 64 + 1);
  while (!todo.empty()) {
    const uint32_t o = todo.back();
    todo.pop_back();
    if (!addBit(done, o) || d.cls[o] != Class::Net) continue;
    for (uint32_t u : d.drivers[o])
      if (addBit(units, u))
        d.eachInput(u, [&](uint32_t r) {
          if (!hasBit(done, r)) todo.push_back(r);
        });
  }
  for (uint32_t w = 0; w < units.size(); ++w)
    for (uint64_t left = units[w]; left; left &= left - 1)
      is.units.push_back(64 * w + static_cast<uint32_t>(std::countr_zero(left)));
  return is;
}

std::vector<Flow::Load> Flow::loadsOf(const std::vector<const Part*>& ps, double* common) {
  std::vector<Load> loads(ps.size());
  std::vector<Below> belows;
  std::vector<double> often(ps.size(), 0);
  struct Logic {
    uint32_t unit = 0, readers = 0;  // of `ps`
    Weight own;                      // what its only reader pays for it
  };
  std::vector<Logic> logic;                                // the units below any of them
  std::vector<uint32_t> at(k.plan.units.size(), kNone32);  // ... where a unit is in it
  for (size_t i = 0; i < ps.size(); ++i) {
    std::vector<std::set<uint32_t>> objs(2);
    auto from = [&](uint32_t expr, uint32_t which) {
      eachRead(k, expr, [&](uint32_t o, uint32_t) { objs[which].insert(k.rep(o)); }, [](const Expr&) {});
    };
    for (uint32_t pi : ps[i]->procs) {
      const Weight w = weigh(
          d.codeOf(pi), [&](const Instr& in, double share) { from(in.op == SOp::Case ? in.a : in.b, share < 0.97); });
      loads[i].cost += w.cost, loads[i].missed += w.missed, often[i] = std::max(often[i], w.often);
    }
    belows.push_back(below(objs));
    for (uint32_t u : belows.back().units) {
      if (at[u] == kNone32) at[u] = static_cast<uint32_t>(logic.size()), logic.push_back({u, 0, {}});
      ++logic[at[u]].readers;
    }
  }
  if (common) {  // (its total is made in the order of the units)
    std::ranges::sort(logic, {}, &Logic::unit);
    for (uint32_t i = 0; i < logic.size(); ++i) at[logic[i].unit] = i;
  }
  for (Logic& l : logic) {
    if (l.readers > 1 && !common) continue;
    const Plan::Unit& un = k.plan.units[l.unit];
    if (un.proc)
      l.own = weigh(d.codeOf(un.id), [](const Instr&, double) {});
    else
      l.own.cost = unitCost(l.unit);
    if (l.readers == 1) continue;
    *common += l.own.cost + kMissed * l.own.missed;
    l.own = Weight();
  }
  for (size_t i = 0; i < ps.size(); ++i) {
    Load& l = loads[i];
    for (uint32_t u : belows[i].units) {
      const Weight& w = logic[at[u]].own;
      l.cost += w.cost, l.missed += w.missed;
    }
    l.units = std::move(belows[i].units);
    const std::vector<uint64_t>& edges = d.wokenIn(ps[i]->group);
    const auto [n, with] = k.seen->share(edges, belows[i].all);
    const auto [n1, with1] = k.seen->share(edges, belows[i].first);
    if (n >= 8) l.share = std::min(double(with) / n, double(with1) / n + often[i]);
  }
  return loads;
}

void Flow::eachBits(uint32_t id, const std::function<void(uint32_t, uint32_t, uint32_t)>& fn) const {
  const Expr& e = k.exprs[id];
  if (e.op == EOp::Read || e.op == EOp::ReadElem) fn(k.rep(e.a), 0, k.objects[k.rep(e.a)].width);
  int64_t lo = static_cast<int32_t>(e.b);
  uint64_t v = 0;
  if (e.op == EOp::BitSel) lo = d.value(e.b, v) ? elab::dimAt(k.extra, e.c).offset(static_cast<int64_t>(v)) : -1;
  if ((e.op == EOp::BitSel || e.op == EOp::PartSel) && k.exprs[e.a].op == EOp::Read && lo >= 0 &&
      lo + int64_t(e.width) <= int64_t(k.exprs[e.a].width))
    return fn(k.rep(k.exprs[e.a].a), static_cast<uint32_t>(lo), e.width);
  dig::children(k, e, [&](uint32_t c1) { eachBits(c1, fn); });
}

void Flow::findClocks() {
  std::map<uint32_t, uint32_t> writer;  // object -> the groups that write it
  std::map<uint32_t, std::set<uint32_t>> writers;
  for (auto& [pi, g] : c.procs)
    for (const Instr& in : d.codeOf(pi).ins)
      if (in.op == SOp::AssignNB || in.op == SOp::Assign)
        d.leaves(in.a, [&](const LVal& l) { writer[k.rep(l.obj)] |= 1u << bitOf(g), writers[k.rep(l.obj)].insert(g); });
  for (uint32_t o : d.clocks) {
    if (d.cls[o] != Class::State && d.cls[o] != Class::Net) continue;
    Clock x1;
    x1.obj = o, x1.net = d.cls[o] == Class::Net;
    for (const Plan::Sense* s = k.plan.senses.begin(o); s != k.plan.senses.end(o); ++s)
      if (s->target < k.plan.groups.size()) x1.senses.emplace_back(s->target, s->edge);
    if (k.objects[o].count != 1) throw Refuse{"a clock that is an array"};
    behind(o, [&](uint32_t obj) {
      if (auto it = writer.find(obj); it != writer.end()) influences |= it->second;
      if (d.cls[obj] == Class::Ext) x1.outside = true, (x1.net ? void(out.clockInputs.insert(obj)) : void());
    });
    clocks.push_back(std::move(x1));
  }
  // A group that can wake itself, at once or through others: that could go on for ever.
  std::map<uint32_t, std::set<uint32_t>> wakes;
  for (const Clock& x1 : clocks) {
    std::set<uint32_t> by;
    behind(x1.obj, [&](uint32_t obj) {
      if (auto it = writers.find(obj); it != writers.end()) by.insert(it->second.begin(), it->second.end());
    });
    for (uint32_t g : by)
      for (auto& [to1, edge] : x1.senses) wakes[g].insert(to1);
  }
  std::map<uint32_t, uint8_t> state;  // 1: on the way, 2: done
  auto follow = [&](uint32_t g, auto&& self) -> void {
    if (state[g] == 1) throw Refuse{"a clock that wakes the processes that make it"};
    if (std::exchange(state[g], 1) == 2) return void(state[g] = 2);
    if (auto it = wakes.find(g); it != wakes.end())
      for (uint32_t h : it->second) self(h, self);
    state[g] = 2;
  };
  for (auto& [g, to1] : wakes) follow(g, follow);
}

void Flow::joinBusy(std::vector<Part>& ps, bool must) {
  std::map<uint32_t, uint32_t> into;  // group -> its busy part
  std::vector<const Part*> each;
  for (const Part& p : ps) each.push_back(&p);
  const std::vector<Load> loads = loadsOf(each);
  // What it costs to let a part run only when it must.
  auto costApart = [](const Load& l) {
    return l.share * (l.cost + kPart) + 2 + std::min(l.share, 1 - l.share) * kMissed;
  };
  // Logic that parts read which do not run together is kept and compared, unit by unit.
  double saved = 0, price = kSplit;
  constexpr uint32_t kSeveral = kNone32 - 1;
  std::vector<uint32_t> reader(k.plan.units.size(), kNone32);  // the part, or the group of those that are one
  for (uint32_t i = 0; i < ps.size(); ++i) {
    const bool apart = loads[i].cost > costApart(loads[i]);
    if (apart) saved += loads[i].cost - costApart(loads[i]);
    const uint32_t by = apart ? static_cast<uint32_t>(k.plan.groups.size()) + i : ps[i].group;
    for (uint32_t u : loads[i].units) {
      if (reader[u] == kNone32) reader[u] = by;
      if (reader[u] != by && reader[u] != kSeveral) reader[u] = kSeveral, price += kWire;
    }
  }
  const bool one = !must && saved < price;
  std::vector<Part> left;
  const bool tell = testSwitch("VERA_DIG_STATS") == '4';
  for (size_t i = 0; i < ps.size(); ++i) {
    Part& p = ps[i];
    const Load& l = loads[i];
    const double apart = one ? HUGE_VAL : costApart(l);
    if (tell)
      std::fprintf(stderr, "  part of %u (%zu processes): cost %.0f, missed %.2f, runs in %.2f%s\n", p.cost,
                   p.procs.size(), l.cost, l.missed, l.share, l.cost <= apart ? ": busy" : "");
    if (l.cost > apart) {
      left.push_back(std::move(p));
      continue;
    }
    auto [it, isNew] = into.try_emplace(p.group, static_cast<uint32_t>(left.size()));
    if (isNew || left[it->second].cost + p.cost > mostJoined) {
      it->second = static_cast<uint32_t>(left.size());
      left.push_back(std::move(p));
      continue;
    }
    Part& q = left[it->second];
    q.procs.insert(q.procs.end(), p.procs.begin(), p.procs.end());
    q.cost += p.cost;
  }
  ps = std::move(left);
}

std::pair<double, double> Flow::costs() {
  uint32_t text = 0;
  forgetNeeds();
  Part whole;
  whole.group = c.procs[0].second;
  for (auto& [pi, g] : c.procs) text += cost(d.codeOf(pi)), needProcess(pi), whole.procs.push_back(pi);
  for (uint32_t u : inputsFirst) text += unitCost(u);
  const Load one = loadsOf({&whole})[0];
  double best = one.cost + kMissed * one.missed, apart = 0;
  cut();
  if (split) {
    std::vector<const Part*> each;
    for (const Part& p : parts)
      if (!p.procs.empty()) each.push_back(&p);
    for (const Load& l : loadsOf(each, &apart))
      apart += 2 + l.share * (l.cost + kPart + kMissed * l.missed) + std::min(l.share, 1 - l.share) * kMissed;
    best = std::min(best, apart);
  }
  return {
      best + kMemory,
      kChosen * text};  // (its registers go from one cycle to the next through memory, a lane's stay in the processor)
}

void Flow::cut() {
  uint32_t all = 0;
  forgetNeeds();
  for (auto& [pi, g] : c.procs) all += cost(d.codeOf(pi)), needProcess(pi);
  for (uint32_t u : inputsFirst) all += unitCost(u);
  bool holds = false;
  for (uint32_t u : inputsFirst) holds = holds || d.holds(u);
  const std::vector<uint32_t> units = inputsFirst;
  findViewed();
  holds = holds || !viewed.empty();
  findWholes(units);
  const bool must = std::popcount(c.groups) > 1 || test == '4' || holds || d.settles || k.plan.wide();
  split = must || !wholes.empty() ||
          (test != '5' && (k.seen || all > kWhole));  // (after a trial run: joinBusy has the last word)
  if (!split) {
    parts.resize(1);
    parts[0].group = static_cast<uint32_t>(std::countr_zero(c.groups));
    for (auto& [pi, g] : c.procs) parts[0].procs.push_back(pi);
    return;
  }
  // The processes of one instance (with those below it, if `wholes` says so) with one edge list; those that write one variable together.
  std::map<std::pair<uint32_t, uint32_t>, uint32_t> at;     // (group, scope) -> part
  std::map<std::pair<uint32_t, uint32_t>, uint32_t> owner;  // variable (a memory: for each group) -> part
  std::vector<uint32_t> root;
  auto find = [&](uint32_t i) {
    while (root[i] != i) i = root[i] = root[root[i]];
    return i;
  };
  std::vector<uint32_t> partOf(c.procs.size());
  for (uint32_t i = 0; i < c.procs.size(); ++i) {
    auto [pi, g] = c.procs[i];
    const Code& code = d.codeOf(pi);
    const uint32_t scope = wholes.empty() ? k.processes[pi].second : wholes[k.processes[pi].second];
    auto [it, isNew] = at.try_emplace({g, scope}, static_cast<uint32_t>(root.size()));
    if (isNew) root.push_back(it->second);
    partOf[i] = it->second;
    for (const Instr& in : code.ins)
      if (in.op == SOp::AssignNB || in.op == SOp::Assign)
        d.leaves(in.a, [&](const LVal& l) {
          const uint32_t o = k.rep(l.obj);
          if (d.cls[o] != Class::State) return;
          auto [w, first1] = owner.try_emplace({o, d.memory[o] ? g : kNone32}, it->second);
          if (!first1) root[std::max(find(w->second), find(it->second))] = std::min(find(w->second), find(it->second));
        });
  }
  std::map<uint32_t, uint32_t> number;
  std::vector<Part> ps;
  for (uint32_t i = 0; i < c.procs.size(); ++i) {
    auto [pi, g] = c.procs[i];
    auto [it, isNew] = number.try_emplace(find(partOf[i]), static_cast<uint32_t>(ps.size()));
    if (isNew)
      ps.emplace_back(), ps.back().group = g,
                         ps.back().scope = wholes.empty() ? k.processes[pi].second : wholes[k.processes[pi].second];
    Part& p = ps[it->second];
    if (p.group != g) throw Refuse{"a variable that two clocks write"};
    p.procs.push_back(pi);
    p.cost += cost(d.codeOf(pi));
  }
  if (k.seen && wholes.empty() && test != '4' && test != '5') joinBusy(ps, must);
  if (ps.size() == 1 && !must) split = false, wholes.clear();
  std::stable_sort(ps.begin(), ps.end(), [](const Part& p, const Part& q) { return p.group < q.group; });
  if (!split) {
    parts = std::move(ps);
    return;
  }
  for (Part& p : ps) {  // small neighbours together: a mark and a call each cost something too
    if (wholes.empty() && !parts.empty() && parts.back().group == p.group && parts.back().cost + p.cost < 30) {
      parts.back().procs.insert(parts.back().procs.end(), p.procs.begin(), p.procs.end());
      parts.back().cost += p.cost;
    } else {
      parts.push_back(std::move(p));
    }
  }
  findShared();
  findTwins();
}

bool Flow::known(uint32_t id) const {
  auto can = [&](uint32_t e1, auto&& self) -> bool {
    const Expr& e = k.exprs[e1];
    if (e.isReal() || e.width < 1 || e.width > 4096) return false;
    auto index = [&](uint32_t i) {
      return k.exprs[i].width <= 64 && self(i, self);
    };
    auto list = [&](uint32_t at, bool ix) {
      for (uint32_t i = 0; i < k.extra[at]; ++i)
        if (!(ix ? index(k.extra[at + 1 + i]) : self(k.extra[at + 1 + i], self))) return false;
      return true;
    };
    switch (e.op) {
      case EOp::Const: return true;
      case EOp::Read:
        return k.objects[k.rep(e.a)].width == e.width && k.objects[k.rep(e.a)].kind != elab::ObjKind::Real &&
               !k.objects[k.rep(e.a)].isAuto;
      case EOp::ReadElem: {
        const uint32_t o = k.rep(e.a);
        uint32_t elem;
        if (d.cls[o] == Class::Ext && !d.memory[o] && !d.element(o, e.b, elem)) return false;
        return k.objects[o].width == e.width && k.objects[o].kind != elab::ObjKind::Real && !k.objects[o].isAuto &&
               list(e.b, true);
      }
      case EOp::PartSel:
      case EOp::Neg:
      case EOp::BitNot:
      case EOp::LogNot:
      case EOp::RedAnd:
      case EOp::RedNand:
      case EOp::RedOr:
      case EOp::RedNor:
      case EOp::RedXor:
      case EOp::RedXnor:
      case EOp::Resize: return self(e.a, self);
      case EOp::BitSel: return self(e.a, self) && index(e.b);
      case EOp::IdxPartSel: return e.width <= k.exprs[e.a].width && self(e.a, self) && index(e.b);
      case EOp::Concat: return list(e.a, false);
      case EOp::Repl: return self(e.b, self);
      case EOp::SysCall:
        return !(e.a & kUserSys) &&
               (static_cast<Sys>(e.a) == Sys::Signed || static_cast<Sys>(e.a) == Sys::Unsigned ||
                static_cast<Sys>(e.a) == Sys::Clog2) &&
               k.extra[e.b] == 1 && self(k.extra[e.b + 1], self);
      case EOp::Cond: return self(e.a, self) && self(e.b, self) && self(e.c, self);
      case EOp::Lt:
      case EOp::Le:
      case EOp::Gt:
      case EOp::Ge:
      case EOp::Eq:
      case EOp::Ne:
      case EOp::CaseEq:
      case EOp::CaseNe:
        return e.c != 2 && k.exprs[e.a].width == k.exprs[e.b].width && self(e.a, self) && self(e.b, self);
      case EOp::Div:
      case EOp::Mod: return e.width <= 128 && self(e.a, self) && self(e.b, self);
      case EOp::Add:
      case EOp::Sub:
      case EOp::Mul:
      case EOp::BitAnd:
      case EOp::BitOr:
      case EOp::BitXor:
      case EOp::BitXnor:
      case EOp::LogAnd:
      case EOp::LogOr:
      case EOp::Pow:
      case EOp::Shl:
      case EOp::Shr:
      case EOp::AShl:
      case EOp::AShr: return self(e.a, self) && self(e.b, self);
      default: return false;
    }
  };
  if (!can(id, can)) return false;
  Shape cone(d, std::vector<std::pair<uint32_t, uint32_t>>());
  try {
    cone.expr(id);
  } catch (const Refuse&) {
    return false;
  }
  for (const Ref& r : cone.refs)
    if (d.cls[r.obj] == Class::Net ? false : d.cls[r.obj] != Class::Ext && !c.refN.count(r)) return false;
  for (auto& [u, n] : cone.unitN)
    if (d.holds(u) || (k.plan.units[u].proc && !c.unitN.count(u))) return false;
  return true;
}

void Flow::tellLayout() {
  auto nameOf = [&](uint32_t o) {
    return std::string(k.scopes[k.objects[o].scope].path) + "." + std::string(k.symText(k.objects[o].name));
  };
  for (const Reg& r : regs)
    std::fprintf(stderr, "vera digital: %s[%u] %u bits at %u, unknown at %u\n", nameOf(c.refs[r.ref].obj).c_str(),
                 c.refs[r.ref].elem, r.w, r.at, r.plane);
  for (auto& [u, at] : wires)
    for (size_t i = 0; i < at.size(); ++i)
      if (const Driver r = given(u)[i]; true)
        std::fprintf(stderr, "vera digital: logic %u: %s[%u] %u bits at %u, unknown at %u\n", u,
                     nameOf(k.rep(r.obj)).c_str(), r.elem, r.width, at[i], at[i] + wirePlanes);
  for (size_t i = 0; i < parts.size(); ++i) {
    std::fprintf(stderr, "vera digital: part %zu, cost %u:", i, parts[i].cost);
    for (uint32_t pi : parts[i].procs)
      std::fprintf(stderr, " process %u of %s", pi, std::string(k.scopes[k.processes[pi].second].path).c_str());
    for (uint32_t u : parts[i].units) std::fprintf(stderr, " %u", u);
    std::fputc('\n', stderr);
  }
}

FlowKernel Flow::make(const std::string& prefix) {
  name = prefix;
  endStage("before the program");
  findClocks();
  cut();
  endStage("cut");
  layout();
  endStage("layout");
  auto version = [&](Part& p, uint32_t i, bool isSlow, bool isTrial) {
    late.assign(regs.size(), 0);
    if (!isTrial && i >= numLogic) late = p.again[isSlow];
    LLVMValueRef f = i < numLogic ? logicFunction(p, i, isSlow, isTrial) : partFunction(p, i, isSlow, isTrial);
    if (isTrial) {
      const bool large = !isSlow && instructionCount(f) > kMostCode;
      LLVMDeleteFunction(f), out.made.pop_back();
      if (large) throw Refuse{"a body of more than 100,000 instructions", kNone32, false, true};
    }
    return f;
  };
  if (testSwitch("VERA_DIG_STATS") == '4') tellLayout();
  if (k.plan.wide()) out.wokenAt = more(8 * ((numBeyond() + 63) / 64), 8);
  if (split)
    pendAt = more(8 * actWords(), 64), openAt = more(8 * actWords(), 64), dimAt = more(8 * actWords(), 64),
    murkyAt = more(8 * actWords(), 64);
  for (bool isTrial : {true, false}) {
    for (const bool isSlow : {false, true})
      forParts(isTrial, 0, [&](Part& p, uint32_t i) { (isSlow ? p.slow : p.fast) = version(p, i, isSlow, isTrial); });
    endStage(isTrial ? "parts, tried" : "parts");
    if (!isTrial) break;
    shareTrial();
    if (split) arrange(), findReaders();
    for (Twins& t : twins) seatTwins(t);
    endStage("arrange");
  }
  fastStops = parts.back().stops[0];
  LLVMValueRef fast = parts.back().fast, other = parts.back().slow, undo = nullptr, step = nullptr;
  if (split) {
    forParts(false, numLogic, [&](Part& p, uint32_t i) {
      if (p.shadows.empty() && p.log.empty()) return;
      for (int v = 0; v < 2; ++v) share(shared, false), p.commit[v] = commitFunction(p, i, v);
    });
    for (const Twins& t : twins)
      for (uint32_t m : t.members) {
        const Part& p = parts[t.members[0]];
        parts[m].fast = p.fast, parts[m].slow = p.slow, parts[m].commit[0] = p.commit[0],
        parts[m].commit[1] = p.commit[1];
      }
    undo = undoFunction();
    step = stepFunction(false);
  } else {
    other = wrapSlow(other);
  }
  LLVMValueRef tick = split ? step : tickFunction(fast, other), wake = wakeFunction(undo),
               logic = split && numLogic ? stepFunction(true) : nullptr;
  LLVMValueRef edges = clocks.empty() && !d.settles ? nullptr : edgesFunction(wake, logic);
  for (uint32_t i = numLogic; i < parts.size(); ++i) {
    Part& p = parts[i];
    for (uint32_t pi : p.procs) findTasks(p, pi);
    if (p.says.empty()) continue;
    for (const Clock& x1 : clocks)
      for (auto& [g, edge] : x1.senses) out.asksLate = out.asksLate || g == p.group;
    for (int v = 0; v < 2; ++v) p.ask[v] = askFunction(p, i, v);
  }
  if (!out.says.empty()) out.check = checkFunction(wake, logic);
  out.run = runFunction("", true, wake, tick, edges, out.check);
  out.single = !edges ? out.run : runFunction("_single", false, wake, tick, edges, out.check);
  out.window = windowFunction(wake, tick, edges);
  out.edges = edges;
  findEqualViews();
  out.views.assign(views.size(), nullptr), out.needs.resize(views.size());
  size_t sharedViews = 0;
  for (Twins& t : equalViews)
    if (viewFunctions(t)) sharedViews += t.members.size() - 1;
  for (uint32_t p = 0; p < views.size(); ++p)
    if (!out.views[p]) out.views[p] = viewFunction(p);
  for (uint32_t p = 0; p < views.size(); ++p)
    for (uint32_t before : out.needs[p])
      if (ranks[before] >= ranks[p]) {  // (else there could be a circle, and eachNeeded would not end)
        std::fprintf(stderr, "vera: internal error: digital views: %u reads what %u computes, and that is no lower\n",
                     p, before);
        std::abort();
      }
  if (testSwitch("VERA_DIG_STATS") >= '3' && !views.empty())
    std::fprintf(stderr, "vera digital: %zu views, %zu of them equal to another\n", views.size(), sharedViews);
  out.bytes = static_cast<uint32_t>((stateEnd + 63) / 64 * 64);
  out.parts = static_cast<uint32_t>(parts.size()), out.logic = numLogic;
  for (const Clock& x1 : clocks) out.clockNets = out.clockNets || x1.net;
  out.clockNets = out.clockNets || d.settles;
  out.wake = wake, out.tick = tick, out.step = stepOf(tick, edges);
  return std::move(out);
}

LLVMValueRef Flow::wrapSlow(LLVMValueRef f) {
  begin(name + "_rest", x.voidTy, {});
  call(f);
  lookForUnknown();
  LLVMBuildRetVoid(B());
  LLVMValueRef g = end();
  x.attr(g, LLVMAttributeFunctionIndex, "noinline");
  out.made.push_back(g);
  return g;
}

void deleteFunction(LLVMValueRef f) {
  LLVMReplaceAllUsesWith(
      f, LLVMConstNull(LLVMTypeOf(f)));  // (a table of functions may name it: nobody uses that one either)
  LLVMDeleteFunction(f);
}

std::pair<double, double> flowCosts(Unit& x, Design& d, const Shape& c, Uniforms& uniforms) {
  try {
    Flow f(x, d, c, uniforms);
    f.mayShare = false;
    return f.costs();
  } catch (const Refuse&) {  // it cannot be one
    return {HUGE_VAL, 0};
  }
}

FlowKernel emitFlow(Unit& x, Design& d, const Shape& c, Uniforms& uniforms, const std::string& name) {
  bool mayShare = true;
  for (uint32_t joined = Flow::kMostJoined;;) {
    Flow f(x, d, c, uniforms);
    f.mostJoined = joined, f.mayShare = mayShare;
    try {
      return f.make(name);
    } catch (const Refuse& r) {
      d.loose.clear();
      if (f.fn) deleteFunction(f.fn);
      for (size_t i = f.out.made.size(); i-- > 0;) deleteFunction(f.out.made[i]);
      if (!f.wholes.empty() || !f.equalViews.empty()) {  // not with one function for equal parts, then
        if (testSwitch("VERA_DIG_STATS") >= '3')
          std::fprintf(stderr, "vera digital: no equal parts: %s\n", r.why.c_str());
        mayShare = false;
        continue;
      }
      if (!r.large || joined < Flow::kLeastJoined) throw;
      joined /= 4;  // its parts smaller
    }
  }
}

}  // namespace vams::be::cyc
