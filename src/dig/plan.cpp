// The static schedule (dig/plan.h): Kernel::buildPlan decides which processes and
// continuous assignments need no thread, waiter or event of their own, and in which order
// the combinational ones are evaluated.
//
// The conditions are the ones under which nobody can tell the plan from the event queue
// (every one is checked here, on the bound tables, before anything runs):
//
//   assignment in the sweep   no delay (but: plan_delays.cpp), plain net, one strong driver per bit, no real
//   `always` in the sweep     woken by any change of everything it reads; forward jumps only; blocking
//                             writes of variables that nothing else writes, none read before it is
//                             written: running it once more or once less cannot show
//   `always` in a group       woken by edges of whole variables; forward jumps only; non-blocking writes
//                             of variables no other such process writes the same bits of, blocking ones
//                             only of variables nothing else reads
//   both                      a variable whose every change somebody waits for is written at most once per
//                             run (r <= 0; r <= 1 is two changes to `@(r)`)
//   exact                     any other `always @(...)` on whole variables that cannot suspend
//
// Designs with SDF annotation, $dumpports, driver access functions or a VPI application (they look
// at drivers and threads) have no plan.
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <map>
#include <ranges>

#include "planner.h"

namespace vams::dig::planning {

bool Planner::possible() {
  const char *e = std::getenv("VAMSC_DIG_PLAN"), *tell = std::getenv("VAMSC_DIG_STATS");
  if (e && e[0] == '0') return false;
  const bool is = mayPlan();
  if (!is && tell && tell[0] == '3')
    std::fprintf(stderr,
                 "vamsc digital: no static schedule: a VPI application, driver access, SDF annotation or $dumpports\n");
  return is;
}

bool Planner::mayPlan() {
  if (k.vpiOn || !k.driverUpdates.empty() || !k.segregated.empty() || !k.accessNet.empty()) return false;
  for (uint8_t c : k.connectScope)
    if (c) return false;
  for (const Code& c : k.codes)
    for (const Instr& in : c.ins) {
      if (in.op == SOp::SysTask && !(in.a & kUserSys) &&
          (static_cast<Sys>(in.a) == Sys::SdfAnnotate || static_cast<Sys>(in.a) == Sys::Dumpports))
        return false;
    }
  for (const Expr& x : k.exprs)
    if (x.op == EOp::SysCall && ((x.a & kUserSys) || (x.a >= static_cast<uint32_t>(Sys::DriverCount) &&
                                                      x.a < static_cast<uint32_t>(Sys::Count))))
      return false;
  return true;
}

bool Planner::assignOk(uint32_t id) {
  const ContAssign& a = k.assigns[id];
  if (a.collapsed || a.sdfDelay || a.isReal || (hasDelay(a) && !(delays && delayFits(a)))) return false;
  if (k.lvals[a.lval].width > kWidest || !fusable(a.expr)) return false;
  if (a.isPort && readsWeak(a.expr) == 1) return false;  // it has strengths to pass on
  for (uint32_t d : a.drivers) {
    const Driver& dr = k.drivers[d];
    if (dr.obj == kNone32 || dr.str0 != 6 || dr.str1 != 6 || !dr.strength.empty() || dr.lo < 0) return false;
    uint32_t o = k.rep(dr.obj);
    const Object& t = k.objects[o];
    bool plain = plainNet(t.net);
    if (t.kind != ObjKind::Net || (!plain && !(o < resolved.size() && resolved[o])) || !cell(o) || dr.elem >= t.count ||
        uint64_t(dr.lo) + dr.width > t.width || k.netDelays.count(o))
      return false;
    if (o < k.objSwitches.size() && !k.objSwitches[o].empty()) return false;
  }
  return true;
}

void Planner::markReads(const Code& c, std::vector<uint8_t>& read) const {
  std::vector<uint32_t> objs;
  for (const Instr& in : c.ins) {
    switch (in.op) {
      case SOp::Case:
        k.collectReads(in.a, objs);
        for (uint32_t i = 0; i < k.extra[in.b]; i += 2) k.collectReads(k.extra[in.b + 1 + i], objs);
        break;
      case SOp::Assign:
      case SOp::AssignNB:
      case SOp::Eval:
      case SOp::JumpIfNot:
      case SOp::RepeatBegin:
      case SOp::Delay:
      case SOp::WaitCond:
      case SOp::Force:
      case SOp::ProcAssign: k.collectReads(in.b, objs); break;
      case SOp::SysTask:
        for (uint32_t i = 0; i < k.extra[in.b]; ++i) k.collectReads(k.extra[in.b + 1 + i], objs);
        break;
      case SOp::CallTask:
        for (uint32_t i = 0; i < k.extra[in.b]; ++i) k.collectReads(k.extra[in.b + 2 + 2 * i], objs);
        break;
      default: break;
    }
  }
  for (uint32_t o : objs) read[k.rep(o)] = 1;
}

bool Planner::atOnce(uint32_t i, uint32_t j, bool mayPrint) const {
  return p.mode[i] == Plan::Mode::Group && p.mode[j] == Plan::Mode::Group && sense[i] == sense[j] &&
         bodies[i].delay == bodies[j].delay && !bodies[i].says && (mayPrint || !bodies[j].says);
}

bool Planner::inTurn(uint32_t i, uint32_t j, uint32_t obj) const {
  auto wakes = [&](uint32_t q) {
    return std::ranges::any_of(bodies[q].writes, [&](const Write& w) { return p.observed[w.to.obj] == 1; });
  };
  return atOnce(i, j) && wakes(i) == wakes(j) &&
         std::ranges::none_of(bodies[j].writes, [&](const Write& w) { return w.to.obj == obj && !w.nba; });
}

bool Planner::twoClocks(uint32_t i, uint32_t j, uint32_t obj) const {
  auto may = [&](uint32_t q) {
    return p.mode[q] == Plan::Mode::Group && !bodies[q].says &&
           std::ranges::none_of(bodies[q].writes, [&](const Write& w) {
             return p.observed[w.to.obj] == 1 || (w.to.obj == obj && !w.nba);
           });
  };
  return k.objects[obj].count > 1 && may(i) && may(j) && bodies[i].delay == bodies[j].delay &&
         std::ranges::none_of(sense[i], [&](const auto& s) {
           return std::ranges::any_of(sense[j], [&](const auto& t) { return s.first == t.first; });
         });
}

bool Planner::sameEdge(uint32_t i, uint32_t j) const {
  return std::ranges::any_of(sense[i], [&](const auto& s) {
    return std::ranges::any_of(sense[j], [&](const auto& t) {
      return s.first == t.first && (s.second == t.second || !s.second || !t.second);
    });
  });
}

std::set<uint32_t> Planner::behind(uint32_t r, const Users& users, bool clocksToo) const {
  std::set<uint32_t> found, seen;
  std::vector<uint32_t> todo;
  for (const auto& [pc, b] : bodies[r].reads) todo.push_back(b.obj);
  if (clocksToo)
    for (const auto& [o, e] : sense[r]) todo.push_back(o);
  while (!todo.empty()) {
    const uint32_t o = todo.back();
    todo.pop_back();
    if (!seen.insert(o).second) continue;
    for (const auto& [who, bits] : users.writers[o])
      if (p.mode[who] != Plan::Mode::Sweep)
        found.insert(who);
      else
        for (const auto& [pc, b] : bodies[who].reads) todo.push_back(b.obj);
    for (uint32_t d : o < k.objDrivers.size() ? k.objDrivers[o] : std::vector<uint32_t>())
      if (ownerOf[d] != kNone32)
        for (const Bits& b : assignReads[ownerOf[d]]) todo.push_back(b.obj);
  }
  return found;
}

bool Planner::unseen(uint32_t obj, uint32_t by, const Users& users) {
  std::vector<uint32_t> todo{obj};
  std::set<uint32_t> seen{obj};
  Pairs with;
  const auto other = [&](uint32_t r) {  // of other edges, at another time
    if (p.mode[r] != Plan::Mode::Group || bodies[r].delay || bodies[by].delay || bodies[r].says || bodies[by].says ||
        sameEdge(by, r))
      return false;
    with.emplace(by, r);
    return true;
  };
  auto reach = [&](uint32_t o) {
    if (seen.insert(o).second) todo.push_back(o);
  };
  while (!todo.empty()) {
    const uint32_t o = todo.back();
    todo.pop_back();
    if (p.observed[o] == 1 || p.midReads[o] || seen.size() > 2000) return false;
    for (uint32_t r : users.readers[o]) {
      if (r == kOther) return false;
      if (r >= kLogic) {
        for (const Bits& w : assignWrites[r - kLogic]) reach(w.obj);
      } else if (p.mode[r] == Plan::Mode::Sweep) {
        for (const Write& w : bodies[r].writes) reach(w.to.obj);
      } else if (r != by && (!atOnce(by, r, true) || o == obj) && !other(r)) {
        return false;
      }
    }
  }
  const auto wakes = [&](uint32_t r) {
    return std::ranges::any_of(sense[r], [&](const auto& s) { return seen.contains(s.first); });
  };
  if (std::ranges::none_of(seen, [&](uint32_t o) { return p.observed[o] == 2; })) return apart.merge(with), true;
  for (uint32_t r = 0; r < p.mode.size(); ++r) {
    if (p.mode[r] != Plan::Mode::Group || !wakes(r)) continue;
    if (r == by || !other(r)) return false;
    for (uint32_t w : behind(r, users)) {
      const bool own = sense[w] == sense[r];
      if (own || std::ranges::none_of(bodies[w].writes, [](const Write& x) { return x.nba; })) continue;
      if (p.mode[w] != Plan::Mode::Group || w == by || sameEdge(by, w)) return false;
      with.emplace(by, w);
    }
    // What a `<=` of that edge wakes comes after r; the kernels run them together.
    for (uint32_t e = 0; e < p.mode.size(); ++e)
      if (p.mode[e] == Plan::Mode::Group && e != r && sense[e] != sense[r] && own1(e, users) &&
          behind(e, users, true).contains(r))
        return false;
  }
  for (auto& [i, j] : with)  // two that the design itself wakes may come together at any time
    if (own1(i, users) && own1(j, users)) return false;
  apart.merge(with);
  return true;
}

bool Planner::own1(uint32_t i, const Users& users) const {
  return std::ranges::any_of(sense[i], [&](const auto& s) {
    return users.writers.last(s.first) ||
           (s.first < k.objDrivers.size() && std::ranges::any_of(k.objDrivers[s.first], [&](uint32_t d) {
              return ownerOf[d] != kNone32 && p.swept[ownerOf[d]];
            }));
  });
}

bool Planner::staysLate(uint32_t i, const Users& users) const {
  std::vector<uint32_t> todo;
  std::set<uint32_t> seen;
  auto reach = [&](uint32_t o) {
    if (seen.insert(o).second) todo.push_back(o);
  };
  for (const Write& w : bodies[i].writes) reach(w.to.obj);
  while (!todo.empty()) {
    const uint32_t o = todo.back();
    todo.pop_back();
    if (p.observed[o] || p.midReads[o] || seen.size() > 20000) return false;
    for (uint32_t r : users.readers[o]) {
      if (r == kOther) return false;
      if (r >= kLogic) {
        for (const Bits& w : assignWrites[r - kLogic]) reach(w.obj);
      } else if (p.mode[r] == Plan::Mode::Sweep) {
        if (keeps[r] != Plan::Keep::Nothing)
          return false;  // what it keeps hangs on whether this value came before the others or after them
        for (const Write& w : bodies[r].writes) reach(w.to.obj);
      } else if (p.mode[r] != Plan::Mode::Group || !std::ranges::all_of(sense[r], [&](const auto& s) {
                   return k.objects[s.first].kind == ObjKind::Var && earlyClock[s.first];
                 })) {
        return false;
      }
    }
  }
  return true;
}

void Planner::join() {
  std::map<uint32_t, std::vector<uint32_t>>
      users;  // variables written with `=` by a clocked process -> all that name them
  for (uint32_t i = 0; i < p.mode.size(); ++i)
    if (p.mode[i] == Plan::Mode::Group)
      for (const Write& w : bodies[i].writes)
        if (!w.nba) users[w.to.obj];
  if (users.empty()) return;
  observe();
  std::set<uint32_t> others;  // ... of which somebody else names them
  auto use = [&](uint32_t o, uint32_t i) {
    auto it = users.find(o);
    if (it == users.end()) return;
    if (p.mode[i] != Plan::Mode::Group)
      others.insert(o);
    else if (it->second.empty() || it->second.back() != i)
      it->second.push_back(i);
  };
  for (uint32_t i = 0; i < p.mode.size(); ++i) {
    for (auto& [pc, r] : bodies[i].reads) use(r.obj, i);
    for (const Write& w : bodies[i].writes) use(w.to.obj, i);
  }
  std::vector<uint32_t> root(p.mode.size());
  for (uint32_t i = 0; i < root.size(); ++i) root[i] = i;
  auto find = [&](uint32_t i) {
    while (root[i] != i) i = root[i] = root[root[i]];
    return i;
  };
  bool some = false;
  for (auto& [o, who] : users) {
    if (who.size() < 2 || p.observed[o] || p.midReads[o] || others.count(o) ||
        !std::ranges::all_of(who, [&](uint32_t i) { return atOnce(who[0], i); }))
      continue;
    // The loop variable that each of them sets before it reads it is none of that, unless a dump shows what the last
    // one left.
    if (!p.threadReads[o] && !(o < p.dumped.size() && p.dumped[o]) && std::ranges::all_of(who, [&](uint32_t i) {
          return writesFirst(flat[i], bodies[i], o) &&
                 std::ranges::any_of(bodies[i].writes, [&](const Write& w) { return w.to.obj == o && !w.nba; });
        }))
      continue;
    for (uint32_t i : who) root[std::max(find(who[0]), find(i))] = std::min(find(who[0]), find(i)), some = true;
  }
  if (!some) return;
  std::map<uint32_t, std::vector<uint32_t>> sets;
  for (uint32_t i = 0; i < root.size(); ++i)
    if (p.mode[i] == Plan::Mode::Group) sets[find(i)].push_back(i);
  for (auto& [first, all] : sets) {
    if (all.size() < 2) continue;
    Code c;
    c.ins.push_back(k.codes[k.processes[first].first].ins[0]);
    size_t size = 0;
    for (uint32_t i : all) size += k.codes[k.processes[i].first].ins.size();
    if (size > 20000) continue;
    for (uint32_t i : all) {  // its statements 1 .. last - 1; the end is the next one's beginning
      const Code from = k.codes[k.processes[i].first];
      const uint32_t base = static_cast<uint32_t>(c.ins.size()) - 1;
      for (uint32_t pc = 1; pc + 1 < from.ins.size(); ++pc) {
        Instr in = from.ins[pc];
        if (in.op == SOp::Jump || in.op == SOp::JumpIfNot || in.op == SOp::RepeatTest) in.a += base;
        if (in.op == SOp::ScopeEnter) in.b += base;
        if (in.op == SOp::Case) {
          in.c += base;
          std::vector<uint32_t> t(k.extra.begin() + in.b, k.extra.begin() + in.b + 1 + k.extra[in.b]);
          for (uint32_t n = 0; n < t[0]; n += 2) t[2 + n] += base;
          in.b = static_cast<uint32_t>(k.extra.size());
          k.extra.append(t.begin(), t.end());
        }
        c.ins.push_back(in);
      }
    }
    c.ins.push_back(k.codes[k.processes[first].first].ins.back());
    Code f;
    Body b;
    if (!unrollLoops(k, c, f) || !body(f, b)) continue;
    for (uint32_t i : all) {
      Code& old = k.codes[k.processes[i].first];
      if (i != first)
        old.ins = {old.ins.front(), old.ins.back()}, p.mode[i] = Plan::Mode::Joined, bodies[i] = Body(),
        flat[i] = Code();
    }
    k.codes[k.processes[first].first] = std::move(c), flat[first] = std::move(f), bodies[first] = std::move(b);
  }
}

// What runs in which way, and in which order.
void Planner::schedule() {
  chooseModes();
  p.on = true;
  order();
  groups();
}

void Planner::build() {
  p = Plan();
  if (!possible()) return;
  // The text, and what is left of gates and of nets with several drivers.
  simplify();
  rewrite();
  lowerGates();
  lowerTristates();
  k.watchers.resize(k.objects.size());
  known.assign(k.exprs.size(), -1);
  delays = someDelay();
  if (delays) {
    const auto text = k.codes;
    const Plan before = p;
    schedule();
    if (const char* why = takeDelays()) {
      if (const char* tell = std::getenv("VAMSC_DIG_STATS"); tell && tell[0] == '3')
        std::fprintf(stderr, "vamsc digital: the design's delays are left to the event queue: %s\n", why);
      k.codes = text, p = before, delays = false;
    }
  }
  if (!delays) schedule();
  std::vector<uint32_t> groupOf(p.members.size());
  for (uint32_t g = 0; g < p.groups.size(); ++g)
    for (const Plan::Batch& b : p.groups[g].batches)
      for (uint32_t m = b.first; m < b.first + b.count; ++m) groupOf[m] = g;
  for (const auto& [i, j] : apart)
    p.apart |= 1u << p.bitOf(groupOf[p.placeOf[i]]) | 1u << p.bitOf(groupOf[p.placeOf[j]]);
  for (uint32_t i = 0; i < p.mode.size(); ++i)
    if (p.mode[i] == Plan::Mode::Thread) clocks(k.processes[i].first);
}

void Planner::never() {
  std::vector<uint8_t> moves(k.objects.size(), 0);
  auto move = [&](uint32_t o) {
    return o != kNone32 && !std::exchange(moves[k.rep(o)], 1);
  };
  auto target = [&](uint32_t lval, auto&& self) -> bool {
    const LVal& l = k.lvals[lval];
    if (l.op != LOp::Concat) return move(l.obj);
    bool some = false;
    for (uint32_t i = 0; i < k.extra[l.a]; ++i) some = self(k.extra[l.a + 1 + i], self) || some;
    return some;
  };
  std::vector<uint32_t> objs;
  auto given = [&](uint32_t list) {  // to a system task or function: it may write them
    objs.clear();
    for (uint32_t i = 0; i < k.extra[list]; ++i) k.collectReads(k.extra[list + 1 + i], objs);
    bool some = false;
    for (uint32_t o : objs) some = move(o) || some;
    return some;
  };
  auto writes = [&](const Code& c) {
    bool some = false;
    for (const Instr& in : c.ins) {
      if (writesTo(in.op)) some = target(in.a, target) || some;
      if (in.op == SOp::CallTask)
        for (uint32_t at = in.b + 1 + 2 * k.extra[in.b], i = 0; i < k.extra[at]; ++i)
          some = target(k.extra[at + 2 + 2 * i], target) || some;
      if (in.op == SOp::SysTask) some = given(in.b) || some;
    }
    return some;
  };
  for (const Expr& e : k.exprs)
    if (e.op == EOp::SysCall && static_cast<Sys>(e.a) != Sys::Signed && static_cast<Sys>(e.a) != Sys::Unsigned)
      given(e.b);
  std::set<uint32_t> routines;
  for (const elab::Routine& r : k.routines) routines.insert(r.scope);
  for (uint32_t o = 0; o < moves.size() && !routines.empty();
       ++o)  // what a routine declares: its calls write the arguments
    for (uint32_t s = k.objects[o].scope; s != kNone32 && !moves[k.rep(o)]; s = k.scopes[s].parent)
      if (routines.contains(s)) move(o);
  for (const TimingCheckRt& t : k.timingChecks)
    if (t.notifier != kNone32) target(t.notifier, target);
  std::vector<uint8_t> quiet(p.mode.size(), 0);
  for (uint32_t i = 0; i < p.mode.size(); ++i) {
    quiet[i] = p.mode[i] != Plan::Mode::Thread && !sense[i].empty() &&
               (i < p.made ||
                p.mode[i] == Plan::Mode::Sweep);  // (a clocked one of the plan's own runs at time 0: udp_plan.cpp)
    if (!quiet[i]) writes(k.codes[k.processes[i].first]);
  }
  for (uint32_t c = 0; c < k.codes.size(); ++c)
    if (!isProcCode[c]) writes(k.codes[c]);
  std::vector<uint8_t> mine(k.drivers.size(), 0), settled(k.assigns.size(), 0);
  for (uint32_t i = 0; i < k.assigns.size(); ++i)
    if (settled[i] = p.swept[i]; settled[i])
      for (uint32_t d : k.assigns[i].drivers) mine[d] = 1;
  for (uint32_t d = 0; d < k.drivers.size(); ++d)
    if (!mine[d]) move(k.drivers[d].obj);
  for (uint32_t o = 0; o < moves.size() && o < k.objSwitches.size(); ++o)
    if (!k.objSwitches[o].empty()) move(o);
  for (bool again = true; again;) {
    again = false;
    for (uint32_t i = 0; i < k.assigns.size(); ++i) {
      if (!settled[i]) continue;
      objs.clear();
      k.collectReads(k.assigns[i].expr, objs);
      if (std::none_of(objs.begin(), objs.end(), [&](uint32_t o) { return moves[k.rep(o)] != 0; })) continue;
      settled[i] = 0, again = true;
      for (uint32_t d : k.assigns[i].drivers) move(k.drivers[d].obj);
    }
    for (uint32_t i = 0; i < p.mode.size(); ++i) {
      if (!quiet[i] ||
          std::none_of(sense[i].begin(), sense[i].end(), [&](const auto& s) { return moves[s.first] != 0; }))
        continue;
      quiet[i] = 0, again = true;
      writes(k.codes[k.processes[i].first]);
    }
  }
  for (uint32_t i = 0; i < p.mode.size() && i < p.made; ++i)
    if (quiet[i]) p.mode[i] = Plan::Mode::Never, bodies[i] = Body();
}

void Planner::observe() {
  const uint32_t nObj = static_cast<uint32_t>(k.objects.size());
  p.observed.assign(nObj, 0);
  for (uint32_t o = 0; o < nObj && o < k.watchers.size(); ++o)
    for (const Watch& w : k.watchers[o])
      if (delays && (w.kind == Watch::PathSource || w.kind == Watch::Timing))
        p.observed[k.rep(o)] = p.observed[k.rep(o)] == 1 ? 1 : 3;
      else if (w.kind != Watch::Assign || !p.swept[w.id])
        p.observed[k.rep(o)] = 1;
  std::vector<uint32_t> objs;
  auto scan = [&](const Code& c) {
    for (const Instr& in : c.ins) {
      auto control = [&](uint32_t ec) {
        for (const std::vector<uint32_t>& ds : k.eventControls[ec].deps)
          for (uint32_t o : ds) p.observed[k.rep(o)] = 1;
      };
      objs.clear();
      if (in.op == SOp::WaitEvent)
        control(in.a);
      else if (in.op == SOp::AssignNB && in.c != kNone32 && k.extra[in.c + 1] != 1)
        control(k.extra[in.c + 2]);
      else if (in.op == SOp::WaitCond)
        k.collectReads(in.b, objs);
      else if (in.op == SOp::SysTask)  // a monitor, a logic array: they watch their arguments
        for (uint32_t i = 0; i < k.extra[in.b]; ++i) k.collectReads(k.extra[in.b + 1 + i], objs);
      for (uint32_t o : objs) p.observed[k.rep(o)] = 1;
    }
  };
  // $display and its kin read their arguments once; what stays registered is watched.
  auto quiet = [&](const Instr& in) {
    auto s = static_cast<Sys>(in.a);
    bool monitor = (s >= Sys::Monitor && s <= Sys::Monitoroff) || (s >= Sys::Fmonitor && s <= Sys::Fmonitorh);
    bool pla = s >= Sys::PlaSyncAndArray && s <= Sys::PlaAsyncNorPlane;
    return !(in.a & kUserSys) && !monitor && !pla;
  };
  Code one;
  for (uint32_t c = 0; c < k.codes.size(); ++c) {
    if (isProcCode[c]) continue;
    one.ins.clear();
    for (const Instr& in : k.codes[c].ins)
      if (in.op != SOp::SysTask || !quiet(in)) one.ins.push_back(in);
    scan(one);
  }
  for (uint32_t i = 0; i < k.processes.size(); ++i) {
    if (p.mode[i] == Plan::Mode::Sweep || !Plan::runs(p.mode[i])) continue;
    for (auto& [o, e] : sense[i])
      if (p.mode[i] == Plan::Mode::Exact || (p.mode[i] == Plan::Mode::Group && p.observed[o] != 1))
        p.observed[o] = p.mode[i] == Plan::Mode::Exact ? 1 : 2;
    if (p.mode[i] == Plan::Mode::Group) continue;
    one.ins.clear();
    for (const Instr& in : k.codes[k.processes[i].first].ins)
      if (in.op != SOp::SysTask || !quiet(in)) one.ins.push_back(in);
    scan(one);
  }
}

}  // namespace vams::dig::planning

namespace vams::dig {

bool prints(const Instr& in) {
  if (in.op != SOp::SysTask || (in.a & kUserSys)) return false;
  const Sys s = static_cast<Sys>(in.a);
  return (s >= Sys::Display && s <= Sys::Strobeh) || (s >= Sys::Fclose && s <= Sys::Fstrobeh) || s == Sys::Finish ||
         s == Sys::Stop || s == Sys::Printtimescale || s == Sys::Timeformat;
}

bool dumps(const Instr& in) {
  return in.op == SOp::SysTask && !(in.a & kUserSys) && in.a >= static_cast<uint32_t>(Sys::Dumpfile) &&
         in.a <= static_cast<uint32_t>(Sys::Dumpportslimit);
}

void Kernel::buildPlan() {
  planning::Planner(*this).build();
  for (uint32_t i = plan.made; i < plan.mode.size(); ++i)
    if (plan.mode[i] == Plan::Mode::Thread) {
      std::fprintf(stderr,
                   "vamsc: internal error: digital plan: an assignment's function is not evaluated with the logic\n");
      std::abort();
    }
  if (verifier) verifier(*this);
}

}  // namespace vams::dig
