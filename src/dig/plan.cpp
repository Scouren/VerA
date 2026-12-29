// The static schedule (dig/plan.h): Kernel::buildPlan decides which processes and
// continuous assignments need no thread, waiter or event of their own, and in which order
// the combinational ones are evaluated.
//
// The conditions are the ones under which nobody can tell the plan from the event queue
// (every one is checked here, on the bound tables, before anything runs):
//
//   assignment in the sweep   no delay, plain net, one strong driver per bit, no real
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
  if (a.collapsed || a.delays || a.sdfDelay || a.isReal ||
      (a.pathOut != kNone32 && !a.pathInside && !k.portPaths.empty()))
    return false;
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

void Planner::markReads(const Code& c, std::vector<uint8_t>& read, bool skip) {
  if (skip) return;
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

bool Planner::atOnce(uint32_t i, uint32_t j, const Senses& sense, bool mayPrint) const {
  return p.mode[i] == Plan::Mode::Group && p.mode[j] == Plan::Mode::Group && sense[i] == sense[j] &&
         bodies[i].delay == bodies[j].delay && !bodies[i].says && (mayPrint || !bodies[j].says);
}

bool Planner::inTurn(uint32_t i, uint32_t j, uint32_t obj, const Senses& sense) const {
  auto wakes = [&](uint32_t q) {
    return std::ranges::any_of(bodies[q].writes, [&](const Write& w) { return p.observed[w.to.obj] == 1; });
  };
  return atOnce(i, j, sense) && wakes(i) == wakes(j) &&
         std::ranges::none_of(bodies[j].writes, [&](const Write& w) { return w.to.obj == obj && !w.nba; });
}

bool Planner::twoClocks(uint32_t i, uint32_t j, uint32_t obj, const Senses& sense) const {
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

bool Planner::sameEdge(uint32_t i, uint32_t j, const Senses& sense) const {
  return std::ranges::any_of(sense[i], [&](const auto& s) {
    return std::ranges::any_of(sense[j], [&](const auto& t) {
      return s.first == t.first && (s.second == t.second || !s.second || !t.second);
    });
  });
}

std::set<uint32_t> Planner::behind(uint32_t r, const Lists<std::pair<uint32_t, Bits>>& writers,
                                   const Senses* sense) const {
  std::set<uint32_t> found, seen;
  std::vector<uint32_t> todo;
  for (const auto& [pc, b] : bodies[r].reads) todo.push_back(b.obj);
  if (sense)
    for (const auto& [o, e] : (*sense)[r]) todo.push_back(o);
  while (!todo.empty()) {
    const uint32_t o = todo.back();
    todo.pop_back();
    if (!seen.insert(o).second) continue;
    for (const auto& [who, bits] : writers[o])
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

bool Planner::unseen(uint32_t obj, uint32_t by, const Senses& sense, const Lists<uint32_t>& readers,
                     const Lists<std::pair<uint32_t, Bits>>& writers) {
  std::vector<uint32_t> todo{obj};
  std::set<uint32_t> seen{obj};
  Pairs with;
  const auto other = [&](uint32_t r) {  // of other edges, at another time
    if (p.mode[r] != Plan::Mode::Group || bodies[r].delay || bodies[by].delay || bodies[r].says || bodies[by].says ||
        sameEdge(by, r, sense))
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
    for (uint32_t r : readers[o]) {
      if (r == kOther) return false;
      if (r >= kLogic) {
        for (const Bits& w : assignWrites[r - kLogic]) reach(w.obj);
      } else if (p.mode[r] == Plan::Mode::Sweep) {
        for (const Write& w : bodies[r].writes) reach(w.to.obj);
      } else if (r != by && (!atOnce(by, r, sense, true) || o == obj) && !other(r)) {
        return false;
      }
    }
  }
  const auto wakes = [&](uint32_t r) {
    return std::ranges::any_of(sense[r], [&](const auto& s) { return seen.contains(s.first); });
  };
  if (std::ranges::none_of(seen, [&](uint32_t o) { return p.observed[o]; })) return apart.merge(with), true;
  for (uint32_t r = 0; r < p.mode.size(); ++r) {
    if (p.mode[r] != Plan::Mode::Group || !wakes(r)) continue;
    if (r == by || !other(r)) return false;
    for (uint32_t w : behind(r, writers)) {
      const bool own = sense[w] == sense[r];
      if (own || std::ranges::none_of(bodies[w].writes, [](const Write& x) { return x.nba; })) continue;
      if (p.mode[w] != Plan::Mode::Group || w == by || sameEdge(by, w, sense)) return false;
      with.emplace(by, w);
    }
    // What a `<=` of that edge wakes comes after r; the kernels run them together.
    for (uint32_t e = 0; e < p.mode.size(); ++e)
      if (p.mode[e] == Plan::Mode::Group && e != r && sense[e] != sense[r] && own1(e, sense, writers) &&
          behind(e, writers, &sense).contains(r))
        return false;
  }
  for (auto& [i, j] : with)  // two that the design itself wakes may come together at any time
    if (own1(i, sense, writers) && own1(j, sense, writers)) return false;
  apart.merge(with);
  return true;
}

bool Planner::own1(uint32_t i, const Senses& sense, const Lists<std::pair<uint32_t, Bits>>& writers) const {
  return std::ranges::any_of(sense[i], [&](const auto& s) {
    return writers.last(s.first) ||
           (s.first < k.objDrivers.size() && std::ranges::any_of(k.objDrivers[s.first], [&](uint32_t d) {
              return ownerOf[d] != kNone32 && p.swept[ownerOf[d]];
            }));
  });
}

bool Planner::staysLate(uint32_t i, const Senses& sense, const Lists<uint32_t>& readers) const {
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
    for (uint32_t r : readers[o]) {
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

void Planner::join(Senses& sense, const std::vector<uint8_t>& isProcCode, const std::vector<uint8_t>& threadReads) {
  std::map<uint32_t, std::vector<uint32_t>>
      users;  // variables written with `=` by a clocked process -> all that name them
  for (uint32_t i = 0; i < p.mode.size(); ++i)
    if (p.mode[i] == Plan::Mode::Group)
      for (const Write& w : bodies[i].writes)
        if (!w.nba) users[w.to.obj];
  if (users.empty()) return;
  observe(sense, isProcCode);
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
        !std::ranges::all_of(who, [&](uint32_t i) { return atOnce(who[0], i, sense); }))
      continue;
    // The loop variable that each of them sets before it reads it is none of that, unless a dump shows what the last
    // one left.
    if (!threadReads[o] && !(o < p.dumped.size() && p.dumped[o]) && std::ranges::all_of(who, [&](uint32_t i) {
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

void Planner::build() {
  p = Plan();
  if (!possible()) return;
  k.watchers.resize(k.objects.size());
  simplify();
  rewrite();
  const uint32_t nProc = static_cast<uint32_t>(k.processes.size());
  k.watchers.resize(k.objects.size());
  lowerGates();
  lowerTristates();
  const uint32_t nObj = static_cast<uint32_t>(k.objects.size());
  k.watchers.resize(nObj);
  known.assign(k.exprs.size(), -1);
  // Assignments: every driver of a net they drive is one of them (the kernels take an array as a whole), no bit
  // twice.
  p.swept.assign(k.assigns.size(), 0);
  assignReads.resize(k.assigns.size()), assignWrites.resize(k.assigns.size());
  ownerOf.assign(k.drivers.size(), kNone32);
  for (uint32_t i = 0; i < k.assigns.size(); ++i) {
    for (uint32_t d : k.assigns[i].drivers) ownerOf[d] = i;
    p.swept[i] = assignOk(i);
  }
  for (bool again = true; again;) {
    again = false;
    for (uint32_t o = 0; o < nObj && o < k.objDrivers.size(); ++o) {
      const std::vector<uint32_t>& ds = k.objDrivers[o];
      if (ds.empty()) continue;
      std::map<uint32_t, std::pair<std::vector<uint64_t>, bool>> elems;  // element -> bits driven, all well
      for (uint32_t d : ds) {
        const Driver& dr = k.drivers[d];
        auto [it, isNew] = elems.try_emplace(dr.elem, std::vector<uint64_t>(), true);
        auto& [driven, good] = it->second;
        good = good && ownerOf[d] != kNone32 && p.swept[ownerOf[d]];
        if (!good) continue;
        driven.resize((k.objects[o].width + 63) / 64, 0);
        for (uint32_t b = static_cast<uint32_t>(dr.lo), left = dr.width; left;) {
          const uint32_t n = std::min(left, 64 - b % 64);
          const uint64_t m = maskOf(n) << b % 64;
          good = good && !(driven[b / 64] & m);
          driven[b / 64] |= m;
          b += n, left -= n;
        }
      }
      if (std::ranges::all_of(elems, [](const auto& e) { return e.second.second; })) continue;
      for (uint32_t d : ds)
        if (ownerOf[d] != kNone32 && p.swept[ownerOf[d]]) p.swept[ownerOf[d]] = 0, again = true;
    }
  }
  if (const char* tell = std::getenv("VAMSC_DIG_STATS"); tell && tell[0] == '3') {
    for (uint32_t i = 0; i < k.assigns.size(); ++i)
      if (!p.swept[i] && !k.assigns[i].collapsed && !k.assigns[i].drivers.empty())
        std::fprintf(stderr, "vamsc digital: an assignment to `%s` is one of the event queue%s%s\n",
                     std::string(k.symText(k.objects[k.drivers[k.assigns[i].drivers[0]].obj].name)).c_str(),
                     k.assigns[i].isPort ? " (a port)" : "", fusable(k.assigns[i].expr) ? "" : ": an operator");
    for (const Gate& g : k.gates)
      if (!g.outDrivers.empty())
        std::fprintf(stderr, "vamsc digital: a gate that drives `%s` is one of the event queue\n",
                     std::string(k.symText(k.objects[k.drivers[g.outDrivers[0]].obj].name)).c_str());
  }
  for (uint32_t i = 0; i < k.assigns.size(); ++i) {
    if (!p.swept[i]) continue;
    const ContAssign& a = k.assigns[i];
    reads(a.expr, whole(k.exprs[a.expr].width), assignReads[i]);
    for (uint32_t d : a.drivers) {
      const Driver& dr = k.drivers[d];
      assignWrites[i].push_back(Bits{k.rep(dr.obj), dr.elem,
                                     touches(k.objects[k.rep(dr.obj)].width, static_cast<uint64_t>(dr.lo), dr.width),
                                     static_cast<uint32_t>(dr.lo), dr.width});
    }
  }

  // Processes: what their form allows; then what the rest of the design leaves of it.
  p.mode.assign(nProc, Plan::Mode::Thread);
  bodies.resize(nProc), flat.resize(nProc), keeps.assign(nProc, Plan::Keep::Nothing), why.assign(nProc, ""),
      late.assign(nProc, 0);
  std::vector<std::vector<std::pair<uint32_t, uint8_t>>> sense(nProc);  // (object, edge)
  for (uint32_t i = 0; i < nProc; ++i) {
    if (!(i < k.processIsAlways.size() && k.processIsAlways[i])) continue;
    const Code& c = k.codes[k.processes[i].first];
    why[i] = "no event control at its head";
    if (c.ins.size() < 2 || c.ins[0].op != SOp::WaitEvent || c.ins.back().op != SOp::Jump || c.ins.back().a != 0)
      continue;
    const EventControl& ec = k.eventControls[c.ins[0].a];
    bool whole = !ec.items.empty(), edges = true, levels = true;
    for (const EventItem& it : ec.items) {
      const Expr& x = k.exprs[it.expr];
      if (x.op != EOp::Read) {
        whole = false;
        break;
      }
      uint32_t o = k.rep(x.a);
      const Object& d = k.objects[o];
      if (d.isAuto || (it.edge != 4 && (!d.dims.empty() || d.kind == ObjKind::Real))) whole = false;
      bool edge = it.edge == 1 || it.edge == 2;
      edges = edges && edge, levels = levels && !edge;
      std::pair<uint32_t, uint8_t> s{o, edge ? it.edge : uint8_t(0)};
      if (std::find(sense[i].begin(), sense[i].end(), s) == sense[i].end()) sense[i].push_back(s);
    }
    why[i] = !whole ? "it waits for an expression, or for part of a variable"
                    : "it waits in its body, or has a statement of the event queue";
    if (!whole || !runsThrough(c)) continue;
    p.mode[i] = Plan::Mode::Exact;
    why[i] = "neither clocked nor logic";
    if (!unrollLoops(k, c, flat[i]) || !body(flat[i], bodies[i])) {
      why[i] = "a statement or a loop";
      bodies[i] = Body();
      continue;
    }
    if (edges) {
      p.mode[i] = bodies[i].writes.empty() && !bodies[i].says && k.closed
                      ? Plan::Mode::Never
                      : Plan::Mode::Group;  // (Never: what it writes, nobody sees)
    } else if (levels) {
      bool latch = false, fits = writesFirst(flat[i], bodies[i], kNone32, &latch);
      if (latch) {
        bool really = false;
        writesFirst(flat[i], bodies[i], kNone32, &really, true);
        keeps[i] = really ? Plan::Keep::Latch : Plan::Keep::Selector;
      }
      if (!fits) why[i] = "it reads what it writes later";
      if (std::ranges::any_of(bodies[i].writes, [](const Write& w) { return w.nba; })) {
        late[i] = !latch && !bodies[i].delay && std::ranges::all_of(bodies[i].writes, [&](const Write& w) {
          return w.nba &&
                 std::ranges::none_of(bodies[i].reads, [&](const auto& x) { return x.second.obj == w.to.obj; });
        });
        if (!late[i]) fits = false, why[i] = "logic that writes with <=";
      }
      if (bodies[i].says) fits = false, why[i] = "logic that prints";  // as often as it is evaluated
      for (auto& [pc, r] : bodies[i].reads) {                          // the list names everything it reads
        bool named = false;
        for (auto& [o, e] : sense[i]) named = named || o == r.obj;
        for (const Write& w : bodies[i].writes) named = named || w.to.obj == r.obj;
        if (named) continue;
        auto plain = [&](uint32_t o) {
          return k.objects[o].count == 1;
        };
        if (late[i] || !plain(r.obj) || !std::ranges::all_of(sense[i], [&](const auto& s) { return plain(s.first); }) ||
            !std::ranges::all_of(bodies[i].writes, [&](const Write& w) { return plain(w.to.obj); }))
          fits = false, why[i] = "it reads what it does not wait for";
        else
          keeps[i] = Plan::Keep::Listed;
      }
      if (fits) p.mode[i] = Plan::Mode::Sweep;
    }
  }
  if (k.closed) never(sense);
  // What the remaining threads, tasks and functions wait for, write and read.
  std::vector<uint8_t> threadWrites(nObj, 0);
  std::vector<uint32_t> written;
  std::vector<uint8_t> isProcCode(k.codes.size(), 0);
  for (auto& pr : k.processes) isProcCode[pr.first] = 1;
  auto writesOf = [&](uint32_t lval, auto&& self) -> void {
    const LVal& l = k.lvals[lval];
    if (l.op == LOp::Concat) {
      for (uint32_t i = 0; i < k.extra[l.a]; ++i) self(k.extra[l.a + 1 + i], self);
    } else if (l.obj != kNone32) {
      written.push_back(k.rep(l.obj));
    }
  };
  auto scanWrites = [&](const Code& c) {
    for (const Instr& in : c.ins) {
      if (writesTo(in.op)) writesOf(in.a, writesOf);
      if (in.op == SOp::CallTask) {
        uint32_t nIn = k.extra[in.b], at = in.b + 1 + 2 * nIn;
        for (uint32_t i = 0; i < k.extra[at]; ++i) writesOf(k.extra[at + 2 + 2 * i], writesOf);
      }
      if (in.op == SOp::SysTask) {  // an output argument
        std::vector<uint32_t> objs;
        for (uint32_t i = 0; i < k.extra[in.b]; ++i) k.collectReads(k.extra[in.b + 1 + i], objs);
        for (uint32_t o : objs) written.push_back(k.rep(o));
      }
    }
  };
  for (uint32_t c = 0; c < k.codes.size(); ++c)
    if (!isProcCode[c]) scanWrites(k.codes[c]);
  for (uint32_t i = 0; i < nProc; ++i)
    if (p.mode[i] == Plan::Mode::Thread) scanWrites(k.codes[k.processes[i].first]);
  std::vector<uint8_t>& threadReads = p.threadReads;
  threadReads.assign(nObj, 0), p.midReads.assign(nObj, 0);
  // Whether a thread can go on in a time step after clocked processes have run in it: not if it only ever waits for a
  // time to come.
  auto comesBack = [&](const Code& c) {
    return std::ranges::any_of(c.ins, [&](const Instr& in) {
      if (in.op == SOp::Delay)
        return k.exprs[in.b].op != EOp::Const || k.exprs[in.b].isReal() || k.delayOf(in.b, in.scope) == 0;
      return in.op == SOp::WaitEvent || in.op == SOp::WaitCond || in.op == SOp::Fork || in.op == SOp::Disable;
    });
  };
  bool someBack = false;
  for (uint32_t c = 0; c < k.codes.size(); ++c) someBack = someBack || (!isProcCode[c] && comesBack(k.codes[c]));
  for (uint32_t i = 0; i < nProc; ++i)
    someBack = someBack || (p.mode[i] == Plan::Mode::Thread && comesBack(k.codes[k.processes[i].first]));
  for (uint32_t c = 0; c < k.codes.size(); ++c) markReads(k.codes[c], p.midReads, isProcCode[c] || !someBack);
  for (uint32_t i = 0; i < nProc; ++i)
    if (const Code& c = k.codes[k.processes[i].first]; p.mode[i] == Plan::Mode::Thread)
      markReads(c, p.midReads, !comesBack(c));
  for (const TimingCheckRt& t : k.timingChecks)  // a violation toggles its notifier (15.5)
    if (t.notifier != kNone32)
      writesOf(t.notifier, writesOf), threadReads[written.back()] = p.midReads[written.back()] = 1;
  for (uint32_t o : written) threadWrites[o] = 1;
  // ... or write: what a clocked process has given a variable with `=` is not in vals yet. (Not what it does before
  // it first waits.)
  auto midWrites = [&](const Code& c, bool routine) {
    size_t from = 0;
    auto waits = [&](const Instr& in) {
      return in.op == SOp::Delay || in.op == SOp::WaitEvent || in.op == SOp::WaitCond || in.op == SOp::CallTask ||
             in.op == SOp::Fork;
    };
    if (!routine) {
      from = static_cast<size_t>(std::ranges::find_if(c.ins, waits) - c.ins.begin());
      for (size_t pc = c.ins.size(); pc-- > from;)
        if (const Instr& in = c.ins[pc]; (in.op == SOp::Jump || in.op == SOp::JumpIfNot) && in.a < from) from = in.a;
    }
    Code after;
    after.ins.assign(c.ins.begin() + static_cast<std::ptrdiff_t>(from), c.ins.end());
    written.clear(), scanWrites(after);
    for (uint32_t o : written) p.midReads[o] = 1;
  };
  for (uint32_t c = 0; c < k.codes.size(); ++c)
    if (!isProcCode[c] && someBack) midWrites(k.codes[c], true);
  for (uint32_t i = 0; i < nProc; ++i)
    if (const Code& c = k.codes[k.processes[i].first]; p.mode[i] == Plan::Mode::Thread && comesBack(c))
      midWrites(c, false);
  for (uint32_t c = 0; c < k.codes.size(); ++c) markReads(k.codes[c], threadReads, isProcCode[c]);
  for (uint32_t i = 0; i < nProc; ++i)
    if (p.mode[i] == Plan::Mode::Thread)
      markReads(k.codes[k.processes[i].first], threadReads, false);
    else if (bodies[i].says)  // $strobe reads them at the end of the time step
      for (const Instr& in : k.codes[k.processes[i].first].ins)
        if (in.op == SOp::SysTask &&
            ((in.a >= static_cast<uint32_t>(Sys::Strobe) && in.a <= static_cast<uint32_t>(Sys::Strobeh)) ||
             (in.a >= static_cast<uint32_t>(Sys::Fstrobe) && in.a <= static_cast<uint32_t>(Sys::Fstrobeh)))) {
          std::vector<uint32_t> objs;
          for (uint32_t j = 0; j < k.extra[in.b]; ++j) k.collectReads(k.extra[in.b + 1 + j], objs);
          for (uint32_t o : objs) threadReads[k.rep(o)] = 1;
        }
  findDumped();

  // A variable that only such threads write as go on when time does: they do before anything that is scheduled in the
  // time step itself.
  earlyClock.assign(nObj, 1);
  auto notEarly = [&](const Code& c) {
    written.clear();
    scanWrites(c);
    for (uint32_t o : written) earlyClock[o] = 0;
  };
  for (uint32_t c = 0; c < k.codes.size(); ++c)
    if (!isProcCode[c]) notEarly(k.codes[c]);
  for (uint32_t i = 0; i < nProc; ++i)
    if (const Code& c = k.codes[k.processes[i].first]; p.mode[i] != Plan::Mode::Thread || comesBack(c))
      notEarly(c);
    else
      for (const Instr& in : c.ins)
        if (in.op == SOp::AssignNB) {
          written.clear(), writesOf(in.a, writesOf);
          for (uint32_t o : written) earlyClock[o] = 0;
        }
  join(sense, isProcCode, threadReads);
  for (bool again = true; again;) {
    again = false;
    apart.clear();
    observe(sense, isProcCode);
    // Who writes and who reads each variable, among the processes the plan would run.
    Lists<std::pair<uint32_t, Bits>> writers(nObj);
    Lists<uint32_t> readers(nObj);  // processes, or kOther
    auto reads1 = [&](uint32_t o, uint32_t who) {
      if (const uint32_t* was = readers.last(o); !was || *was != who) readers.add(o, who);
    };
    std::vector<uint32_t> objs;
    auto readsExpr = [&](uint32_t e) {
      objs.clear();
      k.collectReads(e, objs);
      for (uint32_t o : objs) reads1(k.rep(o), kOther);
    };
    auto readsCode = [&](const Code& c) {
      for (const Instr& in : c.ins) {
        switch (in.op) {
          case SOp::Case:
            readsExpr(in.a);
            for (uint32_t i = 0; i < k.extra[in.b]; i += 2) readsExpr(k.extra[in.b + 1 + i]);
            break;
          case SOp::Assign:
          case SOp::AssignNB:
          case SOp::Eval:
          case SOp::JumpIfNot:
          case SOp::RepeatBegin: readsExpr(in.b); break;
          case SOp::SysTask:
            for (uint32_t i = 0; i < k.extra[in.b]; ++i) readsExpr(k.extra[in.b + 1 + i]);
            break;
          default: break;
        }
      }
    };
    for (uint32_t c = 0; c < k.codes.size(); ++c)
      if (!isProcCode[c]) readsCode(k.codes[c]);  // tasks and functions
    for (uint32_t i = 0; i < k.assigns.size(); ++i)
      if (!k.assigns[i].collapsed && !p.swept[i])
        readsExpr(k.assigns[i].expr);
      else if (p.swept[i])
        for (const Bits& r : assignReads[i]) reads1(r.obj, kLogic | i);
    for (const Gate& g : k.gates)
      for (uint32_t e : g.inputs) readsExpr(e);
    for (uint32_t i = 0; i < nProc; ++i) {
      if (p.mode[i] == Plan::Mode::Exact) {
        const Code& c = k.codes[k.processes[i].first];
        readsCode(c);
        written.clear();
        scanWrites(c);
        for (uint32_t o : written) writers.add(o, {i, Bits{o, kAny, ~uint64_t(0)}});
      }
      if (p.mode[i] != Plan::Mode::Group && p.mode[i] != Plan::Mode::Sweep) continue;
      for (auto& [pc, r] : bodies[i].reads) reads1(r.obj, i);
      for (const Write& w : bodies[i].writes) writers.add(w.to.obj, {i, w.to});
    }
    // Logic that keeps its value until what it names changes (it calls a function that reads more) sees a register
    // change and change back.
    for (uint32_t i = 0; i < nProc; ++i)
      if (keeps[i] == Plan::Keep::Listed && p.mode[i] == Plan::Mode::Sweep &&
          std::ranges::any_of(sense[i], [&](const auto& s) {
            return std::ranges::any_of(writers[s.first], [&](const auto& w) {
              return (p.mode[w.first] == Plan::Mode::Group || p.mode[w.first] == Plan::Mode::Sweep) &&
                     twice(flat[w.first], bodies[w.first], s.first);
            });
          }))
        p.mode[i] = Plan::Mode::Exact, again = true,
        why[i] = "it does not wait for all it reads, and what it waits for may change twice";
    for (uint32_t i = 0; i < nProc; ++i) {
      if (p.mode[i] != Plan::Mode::Group && p.mode[i] != Plan::Mode::Sweep) continue;
      const Code& c = flat[i];
      const Body& b = bodies[i];
      bool sweep = p.mode[i] == Plan::Mode::Sweep, ok = onceInOrder(c, b);
      // A variable written before it is read by everyone who reads it (the loop variable two
      // blocks share) carries nothing from one to the other.
      auto scratch = [&](uint32_t o) {
        if (threadReads[o] || p.observed[o]) return false;
        for (uint32_t r : readers[o]) {
          if (r >= kLogic || (p.mode[r] != Plan::Mode::Group && p.mode[r] != Plan::Mode::Sweep)) return false;
          if (!writesFirst(flat[r], bodies[r], o)) return false;
          bool own = false;
          for (const Write& w : bodies[r].writes) own = own || (w.to.obj == o && !w.nba);
          if (!own) return false;
        }
        for (auto& [who, bits] : writers[o])
          if (p.mode[who] == Plan::Mode::Exact) return false;
        return true;
      };
      for (const Write& w : b.writes)
        if (p.observed[w.to.obj] == 1 && b.says) ok = false;  // it would come before the others that print
      for (const Write& w : b.writes) {
        bool shared = false, alone = true;
        for (auto& [who, bits] : writers[w.to.obj])
          shared = shared || (who != i && overlap(bits, w.to) &&
                              !(w.nba && (inTurn(i, who, w.to.obj, sense) || twoClocks(i, who, w.to.obj, sense))));
        for (uint32_t r : readers[w.to.obj]) alone = alone && r == i;
        if (!sweep && !w.nba && !shared && !alone) alone = unseen(w.to.obj, i, sense, readers, writers);
        if (!w.nba && (shared || (!sweep && !alone)) && scratch(w.to.obj)) continue;
        ok = ok && !shared;
        if (sweep) {
          // woken by its own output: only its own writes may change it (they do not wake it)
          for (auto& [o, e] : sense[i]) ok = ok && !(o == w.to.obj && threadWrites[o]);
        } else if (!w.nba) {
          ok = ok && p.observed[w.to.obj] != 1 &&
               (!p.observed[w.to.obj] || unseen(w.to.obj, i, sense, readers, writers)) && alone;
          for (const Write& v : b.writes) ok = ok && !(v.nba && v.to.obj == w.to.obj);  // = and <= of one variable
        }
      }
      if (!ok)
        p.mode[i] = Plan::Mode::Exact, again = true, why[i] = "others write or read what it writes with =";
      else if (late[i] && !staysLate(i, sense, readers))
        p.mode[i] = Plan::Mode::Exact, again = true,
        why[i] = "logic that writes with <=, and somebody could tell that from =";
    }
  }
  if (const char* tell = std::getenv("VAMSC_DIG_STATS"); tell && tell[0] == '3')
    for (uint32_t i = 0; i < nProc; ++i)
      if (p.mode[i] == Plan::Mode::Exact || (p.mode[i] == Plan::Mode::Thread && *why[i])) {
        const uint32_t at = k.codes[k.processes[i].first].ins[0].node;
        std::fprintf(stderr, "vamsc digital: process %u%s in `%s` runs by events: %s (syntax node %u)\n", i,
                     i >= p.made ? " (made)" : "", k.scopes[k.processes[i].second].path.c_str(), why[i], at);
      }
  for (uint32_t i = 0; i < nProc; ++i) {
    if (p.mode[i] != Plan::Mode::Sweep || !late[i]) continue;
    p.late = true;
    for (Code* c : {&k.codes[k.processes[i].first], &flat[i]})
      for (Instr& in : c->ins)
        if (in.op == SOp::AssignNB) in.op = SOp::Assign, in.c = 0;
    for (Write& w : bodies[i].writes) w.nba = false;
  }
  for (uint32_t i = p.made; i < nProc; ++i)
    p.shorts = p.shorts || (keeps[i] == Plan::Keep::Listed && p.mode[i] == Plan::Mode::Sweep);
  p.on = true;
  order(sense);
  groups(sense);
  std::vector<uint32_t> groupOf(p.members.size());
  for (uint32_t g = 0; g < p.groups.size(); ++g)
    for (const Plan::Batch& b : p.groups[g].batches)
      for (uint32_t m = b.first; m < b.first + b.count; ++m) groupOf[m] = g;
  for (auto& [i, j] : apart) p.apart |= 1u << p.bitOf(groupOf[p.placeOf[i]]) | 1u << p.bitOf(groupOf[p.placeOf[j]]);
  for (uint32_t i = 0; i < nProc; ++i)
    if (p.mode[i] == Plan::Mode::Thread) clocks(k.processes[i].first);
}

void Planner::never(const std::vector<std::vector<std::pair<uint32_t, uint8_t>>>& sense) {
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
  std::vector<uint8_t> quiet(p.mode.size(), 0), isProcCode(k.codes.size(), 0);
  for (uint32_t i = 0; i < p.mode.size(); ++i) {
    isProcCode[k.processes[i].first] = 1;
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

void Planner::observe(const std::vector<std::vector<std::pair<uint32_t, uint8_t>>>& sense,
                      const std::vector<uint8_t>& isProcCode) {
  const uint32_t nObj = static_cast<uint32_t>(k.objects.size());
  p.observed.assign(nObj, 0);
  for (uint32_t o = 0; o < nObj && o < k.watchers.size(); ++o)
    for (const Watch& w : k.watchers[o])
      if (w.kind != Watch::Assign || !p.swept[w.id]) {
        p.observed[k.rep(o)] = 1;
      }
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
      if (p.mode[i] == Plan::Mode::Exact || (p.mode[i] == Plan::Mode::Group && !p.observed[o]))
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
