// The kernels of a compiled program's clocked logic (vd_component; src/dig/cycle.cpp and steps.cpp run them): which
// processes form components, which of these are equal, in which form each becomes a kernel, and the tables that tell
// the run time about them.
//
// A *component* is a set of clocked processes that share variables, with the combinational logic (units of the plan's
// sweep, dig/plan.h) that computes what they read. Its kernel is either one of *lanes* (digital_lanes.h: components of
// one shape side by side, every statement carried out) or a *flow* (digital_flow.h: a program, in parts that run when
// something they read has changed).
//
// Start at `emitCycles`. What both forms know of a design: digital_design.h.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <numeric>
#include <set>

#include "digital_design.h"
#include "digital_lanes.h"
#include "vams/base/stages.h"

namespace vams::be {
namespace {

using namespace cyc;
using lanes::Emitter;

// The nets that somebody other than the kernels reads (Kernel::touch), as far as one lane has all
// they come from: Shape::outs. Of the others, what their logic reads. The lanes of a kind get
// the same ones, or none.
// Logic that may keep its value is no function of the state: with registers that may be unknown (a flow's)
// one of the flows has to evaluate it in every cycle, if a thread can come to read it.
bool keptNowhere(Design& d, const std::vector<std::unique_ptr<FlowKernel>>& flows) {
  const Kernel& k = d.k;
  std::set<uint32_t> kept, seen;
  bool some = false;
  for (const auto& f : flows) {
    some = some || f || d.settles;
    if (f) kept.insert(f->kept.begin(), f->kept.end());
  }
  std::vector<uint32_t> todo;
  auto read = [&](uint32_t o) {
    if (seen.insert(k.rep(o)).second) todo.push_back(k.rep(o));
  };
  for (uint32_t o = 0; some && o < k.objects.size(); ++o)
    if (d.isRead(o)) read(o);
  while (!todo.empty()) {
    const uint32_t o = todo.back();
    todo.pop_back();
    for (uint32_t u : d.drivers[o]) {
      if ((d.holds(u) || d.sticks(u)) && !kept.count(u)) return true;
      d.eachNeeded(u, read);
    }
  }
  return false;
}

void findOuts(Design& d, const std::vector<std::vector<Shape*>>& kinds) {
  const Kernel& k = d.k;
  std::map<uint32_t, Shape*> holder;  // variable -> its lane
  for (const std::vector<Shape*>& lanes : kinds)
    for (Shape* s : lanes)
      for (const Ref& r : s->refs)
        if (d.cls[r.obj] == Class::State && !d.rom[r.obj]) holder[r.obj] = s;
  std::vector<Ref> todo;
  std::set<Ref> seen;
  auto want = [&](uint32_t o, uint32_t elem) {
    if (d.cls[o] != Class::Net || k.objects[o].width > 64 || k.objects[o].kind == elab::ObjKind::Real) return;
    const uint32_t from = elem == kNone32 ? 0 : elem,
                   to = elem == kNone32 ? k.objects[o].count : std::min(elem + 1, k.objects[o].count);
    for (uint32_t i = from; i < to; ++i)
      if (seen.insert(Ref{o, i}).second) todo.push_back(Ref{o, i});
  };
  for (uint32_t o = 0; o < k.objects.size(); ++o)
    if (d.isRead(o)) want(o, kNone32);
  std::map<Shape*, std::map<std::string, std::vector<Ref>>>
      found;  // by what it computes from which of the lane's variables
  size_t work = 0;
  while (!todo.empty() && work < 4'000'000) {
    const Ref r = todo.back();
    todo.pop_back();
    Shape cone(d, std::vector<std::pair<uint32_t, uint32_t>>());
    Shape* lane = nullptr;
    bool good = true;
    try {
      cone.netOf(r.obj, r.elem, 0, k.objects[r.obj].width);
    } catch (const Refuse&) {
      good = false;
    }
    work += cone.refs.size() + d.drivers[r.obj].size();
    for (const Ref& x : cone.refs) {
      if (!good) break;
      if (d.cls[x.obj] == Class::Local) good = false;
      if (d.cls[x.obj] != Class::State || d.rom[x.obj]) continue;
      auto it = holder.find(x.obj);
      good = it != holder.end() && (!lane || lane == it->second);
      if (good) lane = it->second;
    }
    good = good && lane;
    for (const Ref& x : cone.refs) {
      if (!good) break;
      if (d.cls[x.obj] == Class::Net) continue;
      if (d.cls[x.obj] == Class::Ext) {  // an input: the same one for every lane
        good = k.objects[x.obj].width <= 64 && k.objects[x.obj].kind != elab::ObjKind::Real &&
               !k.objects[x.obj].isAuto && k.objRt[x.obj].slot != kNone32 && x.elem != kNone32;
        cone.u32(0xFFFF0020u), cone.u32(x.obj), cone.u32(x.elem);
        continue;
      }
      auto it = lane->refN.find(x);  // no variable the cycle does not load
      good = it != lane->refN.end();
      if (good) cone.u32(it->second);
    }
    if (good) {
      found[lane][cone.key].push_back(r);
      continue;
    }
    for (uint32_t u : d.drivers[r.obj]) {
      const Plan::Unit& un = k.plan.units[u];
      if (un.proc) {
        for (const std::vector<uint32_t>& ds : k.eventControls[k.codes[k.processes[un.id].first].ins[0].a].deps)
          for (uint32_t o : ds) want(k.rep(o), kNone32);
      } else if (cone.drives(u, r.obj, r.elem, 0, k.objects[r.obj].width)) {
        eachRead(k, k.assigns[un.id].expr, want, [](const Expr&) {});
      }
    }
  }
  for (const std::vector<Shape*>& lanes : kinds) {
    std::map<std::string, size_t> every;  // what each lane has: how many of it
    for (size_t l = 0; l < lanes.size(); ++l) {
      const auto& mine = found[lanes[l]];
      if (l == 0)
        for (auto& [key, cells] : mine) every[key] = cells.size();
      else
        std::erase_if(every, [&](auto& e) {
          auto it = mine.find(e.first);
          if (it != mine.end()) e.second = std::min(e.second, it->second.size());
          return it == mine.end();
        });
    }
    if (every.empty()) continue;
    std::vector<std::vector<Ref>> cells(lanes.size());
    for (size_t l = 0; l < lanes.size(); ++l)
      for (auto& [key, n] : every)
        cells[l].insert(cells[l].end(), found[lanes[l]][key].begin(),
                        found[lanes[l]][key].begin() + static_cast<std::ptrdiff_t>(n));
    bool same = true;
    std::vector<Shape> shown;  // the lanes with these nets
    for (size_t l = 0; l < lanes.size(); ++l) {
      Shape& s = shown.emplace_back(*lanes[l]);
      s.ownRefs = static_cast<uint32_t>(s.refs.size());
      for (const Ref& r : cells[l]) {
        s.netOf(r.obj, r.elem, 0, k.objects[r.obj].width);
        s.outs.push_back(s.refN.at(r));
      }
      same = same && s.key == shown[0].key && s.outs == shown[0].outs;
    }
    for (size_t l = 0; l < lanes.size() && same; ++l)  // (else as if they had never been asked for)
      std::destroy_at(lanes[l]), std::construct_at(lanes[l], std::move(shown[l]));
  }
}

constexpr size_t kCompact =
    900;  // expressions of a component that is not worth a program of its own, where no trial run tells (Kernel::seen)

constexpr double kFlowCall = 60;  // to come to a component and to leave it

// What the kernels run of a design they never let go of: each a `flow` (which takes x and z), nobody else writes what
// they hold, and no two clocks wake them. Outside them it runs until the design has settled for the first time: the
// interpreter does, and it gets no machine code. All other code keeps its own, and so does the logic of nets no view
// gives.
void idle(const Design& d, const std::map<uint32_t, uint32_t>& captured, const std::deque<std::vector<Shape*>>& kinds,
          CycleTables& out) {
  const Kernel& k = d.k;
  std::vector<uint8_t> mine(k.codes.size(), 0), swept(k.assigns.size(), 0);
  for (const auto& [pi, g] : d.procs) mine[k.processes[pi].first] = 1;
  for (uint32_t i = 0; i < k.plan.mode.size(); ++i)
    if (!Plan::runs(k.plan.mode[i])) mine[k.processes[i].first] = 1;
  for (uint32_t u = k.plan.queuedUnits; u < k.plan.units.size(); ++u) {
    const Plan::Unit& un = k.plan.units[u];
    if (un.id != kNone32) (un.proc ? mine[k.processes[un.id].first] : swept[un.id]) = 1;
  }
  // Who else writes. (An `initial` that never waits has done so before the first clock.)
  bool alone = !k.vpiOn;
  auto written = [&](uint32_t lval) {
    d.leaves(lval, [&](const LVal& l) { alone = alone && (l.obj == kNone32 || !captured.count(k.rep(l.obj))); });
  };
  const auto leaves = [&](const Instr& in) {
    return dumps(in) && (k.plan.shows || static_cast<Sys>(in.a) >= Sys::Dumpports);
  };  // a dump that the kernels do not go on under (Kernel::enterCycles)
  std::vector<uint8_t> thread(k.codes.size(), 0);  // it is a process, not a task's body
  for (const auto& [code, scope] : k.processes) thread[code] = 1;
  for (uint32_t c = 0; c < k.codes.size() && alone; ++c) {
    if (mine[c]) continue;
    const std::vector<Instr>& ins = k.codes[c].ins;
    if (std::ranges::any_of(ins, [&](const Instr& in) {
          return in.op == SOp::Force || in.op == SOp::ProcAssign || in.op == SOp::Deassign || in.op == SOp::Release ||
                 leaves(in);
        }))
      alone = false;
    const bool waits = std::ranges::any_of(ins, [](const Instr& in) {
      return in.op == SOp::Delay || in.op == SOp::WaitEvent || in.op == SOp::WaitCond || in.op == SOp::CallTask ||
             in.op == SOp::Fork || (in.op == SOp::AssignNB && in.c != kNone32);
    });
    if (thread[c] && !waits) continue;
    for (const Instr& in : ins) {
      if (in.op == SOp::Assign || in.op == SOp::AssignNB || in.op == SOp::AssignTemp || in.op == SOp::Trigger)
        written(in.a);
      if (in.op == SOp::CallTask)
        for (uint32_t at = in.b + 1 + 2 * k.extra[in.b], i = 0; i < k.extra[at]; ++i) written(k.extra[at + 2 + 2 * i]);
      if (in.op == SOp::SysTask) {
        std::vector<uint32_t> objs;
        for (uint32_t i = 0; i < k.extra[in.b]; ++i) k.collectReads(k.extra[in.b + 1 + i], objs);
        const bool prints = !(in.a & kUserSys) && in.a <= static_cast<uint32_t>(Sys::Strobeh);
        for (uint32_t o : objs) alone = alone && (prints || !captured.count(k.rep(o)));
      }
    }
  }
  // Two clocks at one time, and a write between: the second group would find other inputs than the first.
  std::set<uint32_t> clocks, groups;
  for (uint32_t o : d.clocks)
    for (const Plan::Sense* s = k.plan.senses.begin(o); s != k.plan.senses.end(o); ++s)
      if (s->target < k.plan.groups.size() && d.cls[o] == Class::Ext) clocks.insert(o), groups.insert(s->target);
  alone = alone && (clocks.size() < 2 || groups.size() < 2) && !k.plan.apart;
  for (const CycleComponent& c : out.comps) alone = alone && c.clockInputs.empty();
  // Logic that no change ever runs (nothing it reads is ever written) keeps the design out.
  for (uint32_t u = k.plan.queuedUnits; u < k.plan.units.size() && alone; ++u) {
    const Plan::Unit& un = k.plan.units[u];
    if (un.id == kNone32 || !un.proc) continue;
    std::set<uint32_t> seen;
    bool moves = false;
    auto from = [&](uint32_t o, auto&& self) -> void {
      if (moves || !seen.insert(o).second) return;
      if (captured.count(o)) {
        moves = !d.rom[o];
        return;
      }
      for (uint32_t v : d.drivers[o]) {
        const Plan::Unit& un1 = k.plan.units[v];
        if (un1.proc) {
          for (const std::vector<uint32_t>& ds : k.eventControls[k.codes[k.processes[un1.id].first].ins[0].a].deps)
            for (uint32_t r : ds) self(k.rep(r), self);
        } else {
          eachRead(k, k.assigns[un1.id].expr, [&](uint32_t r, uint32_t) { self(k.rep(r), self); }, [](const Expr&) {});
        }
      }
    };
    for (const std::vector<uint32_t>& ds : k.eventControls[k.codes[k.processes[un.id].first].ins[0].a].deps)
      for (uint32_t r : ds) from(k.rep(r), from);
    alone = moves;
  }
  if (!alone) return;
  // The nets that threads read and no view gives: somebody works them out from the registers (src/dig/ondemand.cpp).
  std::set<uint32_t> viewed, seen;
  for (const std::vector<Shape*>& lanes : kinds)
    for (const Shape* s : lanes)
      for (uint32_t r : s->outs) viewed.insert(s->refs[r].obj);
  auto keep = [&](uint32_t o, auto&& self) -> void {
    if (captured.count(o) || !seen.insert(o).second) return;
    for (uint32_t v : d.drivers[o]) {
      const Plan::Unit& un = k.plan.units[v];
      if (un.proc) {
        mine[k.processes[un.id].first] = 0;
        for (const std::vector<uint32_t>& ds : k.eventControls[k.codes[k.processes[un.id].first].ins[0].a].deps)
          for (uint32_t r : ds) self(k.rep(r), self);
      } else {
        swept[un.id] = 0;
        eachRead(k, k.assigns[un.id].expr, [&](uint32_t r, uint32_t) { self(k.rep(r), self); }, [](const Expr&) {});
      }
    }
  };
  for (uint32_t o = 0; o < k.objects.size(); ++o)
    if (d.isRead(o) && d.cls[o] == Class::Net && !viewed.count(o)) keep(o, keep);
  out.idleCode = std::move(mine), out.idleAssign = std::move(swept);
  out.note += " idle";
}

// Which processes form components, which of these are equal, and in which form each becomes a kernel. What the kernels
// cannot do takes the process it is in out of them: it goes on running by itself on vals, and what it writes is outside
// input to the others. Found one after the other: every round starts over with those of the last one out.
struct Components {
  Unit& x;
  const dig::Kernel& k;
  // For tests, VERA_DIG_FLOW: 0 lanes alone, 2 no lanes; 3, 4: digital_flow.h.
  const char test = testSwitch("VERA_DIG_FLOW");
  const bool mayFlow = test != '0', onlyFlow = test >= '2';
  const bool tell = std::getenv("VERA_DIG_STATS");

  std::map<uint32_t, std::string> refused;  // process -> why it is out
  std::string none;                         // why there are no kernels at all
  std::unique_ptr<Design> design;
  std::vector<std::vector<Ref>> leads;  // per process of the design (Design::procs)
  std::vector<std::unique_ptr<Shape>> shapes;
  Uniforms uniforms;
  // Per kind: its lanes, one component each (the emitters refer to them), and its kernel, where that is a program of
  // its own.
  std::deque<std::vector<Shape*>> kinds;
  std::vector<std::unique_ptr<Emitter>> emitters;
  std::vector<std::unique_ptr<FlowKernel>> flows;

  bool again = false;  // this round has put a process out: another one
  bool loops = false;  // some logic goes round in a circle
  bool ownClocks =
      false;  // the design makes clocks itself, or has latches: what they wake and what makes them run in one program
  std::vector<uint32_t> root;  // per process of the design: another one of its component

  Components(Unit& unit, const dig::Kernel& kernel) : x(unit), k(kernel) {}
  void choose() {
    do round();
    while (again && none.empty());
    if (none.empty() && keptNowhere(*design, flows)) none = "a value that logic keeps, and only others read";
    if (x.opt.verify && none.empty()) verify();
  }
  std::string reasons() const {
    std::map<std::string, uint32_t> count;
    for (const auto& [process, why] : refused) ++count[why];
    std::string text;
    for (const auto& [why, n] : count) text += std::format(" ({} process{}: {})", n, n == 1 ? "" : "es", why);
    return text;
  }

 private:
  void drop(uint32_t process, const std::string& why) { again = refused.emplace(process, why).second || again; }
  uint32_t find(uint32_t i) {
    while (root[i] != i) i = root[i] = root[root[i]];
    return i;
  }
  void unite(uint32_t i, uint32_t j) { root[std::max(find(i), find(j))] = std::min(find(i), find(j)); }

  void round() {
    again = false;
    for (const auto& f : flows)
      for (size_t i = f ? f->made.size() : 0; i-- > 0;) deleteFunction(f->made[i]);
    flows.clear();
    emitters.clear();
    kinds.clear();
    shapes.clear();
    leads.clear();
    uniforms = Uniforms();
    try {
      design = std::make_unique<Design>(k, refused);
      design->classify();
    } catch (const Refuse& r) {
      none = r.why.empty() ? "all refused" : r.why;
      return;
    }
    design->settles = loops;
    for (uint32_t u = k.plan.queuedUnits; u < k.plan.units.size(); ++u)
      design->settles = design->settles || (k.plan.units[u].id != kNone32 && design->latch(u));
    unitProcesses();
    endStage("processes to components");
    refuseLeads();
    if (again) return;
    findOwnClocks();
    if (!none.empty()) return;
    std::vector<std::vector<Shape*>> alike = shapesOf();
    findOuts(*design, alike);
    endStage("shapes");
    for (std::vector<Shape*>& lanes : alike) form(lanes);
    endStage("the components' code");
  }
  // Processes that share a variable are one component.
  void unitProcesses() {
    Design& d = *design;
    root.resize(d.procs.size());
    std::iota(root.begin(), root.end(), 0u);
    leads.resize(d.procs.size());
    std::map<uint32_t, uint32_t> holder;  // variable -> a process that uses it
    // A unit of the logic is looked at once: whoever reads it later uses the variables below it as the first one does.
    struct Below {
      uint32_t first = kNone32;  // the process that came first
      bool some = false;         // there are variables
      std::string why;           // or nobody can have it
    };
    std::map<uint32_t, Below> logic;
    const std::vector<uint8_t> all(k.plan.units.size(), 1);
    auto use = [&](uint32_t i, const Shape& text, auto&& self) -> bool {
      bool some = false;
      for (const Ref& r : text.refs) {
        if (d.cls[r.obj] != Class::State || d.rom[r.obj]) continue;
        some = true;
        if (const auto [it, isNew] = holder.try_emplace(r.obj, i); !isNew) unite(i, it->second);
      }
      for (uint32_t u : text.units) {
        const auto [it, isNew] = logic.try_emplace(u);
        Below& b = it->second;
        if (isNew) {
          b.first = i;
          try {
            Shape body(d, &all);
            body.body(u);
            b.some = self(i, body, self);
          } catch (const Refuse& r) {
            b.why = r.why;
            throw;
          }
        } else if (!b.why.empty()) {
          throw Refuse{b.why};
        } else if (b.some) {
          unite(i, b.first);
        }
        some = some || b.some;
      }
      return some;
    };
    for (uint32_t i = 0; i < d.procs.size(); ++i) {
      try {
        leads[i] = d.leadsOf(d.procs[i].first);
        Shape one(d, &all);
        one.code(d.codeOf(d.procs[i].first));
        use(i, one, use);
        checkWrites(d.procs[i].first, k.plan.groups[d.procs[i].second].delay != 0);
        if (one.refs.empty()) throw Refuse{"a process that does nothing"};
      } catch (const Refuse& r) {
        drop(d.procs[i].first, r.why);
      }
    }
  }
  void checkWrites(uint32_t process, bool waits) {
    Design& d = *design;
    for (const Instr& in : d.codeOf(process).ins) {
      if (in.op != SOp::AssignNB && in.op != SOp::Assign) continue;
      d.leaves(in.a, [&](const LVal& l) {
        const uint32_t o = k.rep(l.obj);
        if (in.op == SOp::AssignNB) {
          if (d.noisy[o]) throw Refuse{"a variable another kind of process writes too"};
          return;
        }
        // (Its new value is there before the non-blocking ones, where a kernel writes all.)
        if (k.plan.midReads[o]) throw Refuse{"a thread uses a variable it assigns (=)"};
        if (o >= k.plan.madeObjects || !d.isDumped(o)) return;
        if (d.cls[o] == Class::Local) throw Refuse{"a dump shows a variable that several blocks assign (=)"};
        if (waits) throw Refuse{"a dump shows at once what it assigns with =, and its cycle waits for a delay (<= #d)"};
      });
    }
  }
  // The events of what leads to watched variables have one order: the components make all of them or none.
  void refuseLeads() {
    Design& d = *design;
    bool some = false;
    for (const auto& [process, why] : refused)
      for (const Instr& in : k.codes[k.processes[process].first].ins)
        if (in.op == SOp::AssignNB || in.op == SOp::Assign)
          d.leaves(in.a, [&](const LVal& l) { some = some || (l.obj != kNone32 && d.leads[k.rep(l.obj)]); });
    for (uint32_t i = 0; i < d.procs.size() && some; ++i)
      if (!leads[i].empty())
        drop(d.procs[i].first, "another process's order of assignments to what leads to a watched variable");
  }
  void findOwnClocks() {
    Design& d = *design;
    ownClocks = d.settles;  // (every change of what a latch reads is looked at, as for such a clock)
    for (uint32_t o : d.clocks)
      for (const Plan::Sense* s = k.plan.senses.begin(o); s != k.plan.senses.end(o); ++s) {
        if (s->target >= k.plan.groups.size()) continue;
        const bool own = d.cls[o] == Class::State || d.cls[o] == Class::Net;
        ownClocks = ownClocks || own;
        if (k.plan.wide() && s->target >= 31 && !own)
          none = "more than 32 edge lists, not all of clocks that the kernels make";
      }
    if (k.plan.wide() && !ownClocks) none = "more than 32 edge lists";
    if (none.empty() && ownClocks && !mayFlow) none = "clocks that the design makes itself";
    for (uint32_t i = 1; i < root.size() && ownClocks; ++i) root[find(i)] = find(0);
  }
  // The components, those of one shape together.
  std::vector<std::vector<Shape*>> shapesOf() {
    std::map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>> parts;
    for (uint32_t i = 0; i < root.size(); ++i) parts[find(i)].push_back(design->procs[i]);
    std::map<std::string, uint32_t> byKey;
    std::vector<std::vector<Shape*>> alike;
    for (auto& [first, procs] : parts) {
      shapes.push_back(std::make_unique<Shape>(*design, procs));
      Shape* const s = shapes.back().get();
      try {
        if (ownClocks) s->clocks();
      } catch (const Refuse& r) {  // (then there is one component)
        none = r.why;
        break;
      }
      const auto [it, isNew] = byKey.try_emplace(s->key, static_cast<uint32_t>(alike.size()));
      if (onlyFlow) it->second = static_cast<uint32_t>(alike.size());
      if (isNew || onlyFlow) alike.emplace_back();
      alike[it->second].push_back(s);
    }
    return alike;
  }

  // ---- the form of a kind ----
  void add(std::vector<Shape*> lanes) {
    kinds.push_back(std::move(lanes));
    emitters.push_back(std::make_unique<Emitter>(x, *design, kinds.back(), uniforms));
  }
  void takeBack() { kinds.pop_back(), emitters.pop_back(); }
  // A component as a program of its own. False: it cannot be one; `last`: then its processes are out.
  bool asFlow(Shape* s, bool last) {
    add({s});
    try {
      flows.push_back(
          std::make_unique<FlowKernel>(emitFlow(x, *design, *s, uniforms, std::format("vd_flow_{}", flows.size()))));
      return true;
    } catch (const Refuse& r) {
      if (tell) std::fprintf(stderr, "vera digital: no program of its own: %s\n", r.why.c_str());
      takeBack();
      if (r.loop && !loops && mayFlow) return loops = again = true;  // once more, with a component that can have loops
      if (last && r.process != kNone32) {
        drop(r.process, r.why);
      } else if (last || r.large) {
        for (const auto& [process, g] : s->procs) drop(process, r.why);
      }
      return r.large;  // (once more, without them)
    }
  }
  // A small one fits in the processor's registers: the lanes' code, with one lane, keeps them there. (Not with system
  // tasks: for the lanes every one is a cycle by events.)
  bool isCompact(const std::vector<Shape*>& lanes) {
    if (lanes.size() != 1 || ownClocks || onlyFlow || lanes[0]->says() || lanes[0]->ordered()) return false;
    if (!k.seen) return lanes[0]->exprN.size() < kCompact;
    if (lanes[0]->exprN.size() > 20000) return false;  // (not worth the time to estimate)
    const auto [program, chosen] = flowCosts(x, *design, *lanes[0], uniforms);
    if (tell) std::fprintf(stderr, "vera digital: a cycle costs about %.0f, %.0f as a lane\n", program, chosen);
    return chosen < program;
  }
  // After a trial run: whether as many programs cost less than the lanes that have just been added.
  bool cheaperApart(const std::vector<Shape*>& lanes) {
    if (!k.seen || !mayFlow || ownClocks) return false;
    const double together = emitters.back()->price();
    double apart = 0;
    for (const Shape* s : lanes) apart += kFlowCall + flowCosts(x, *design, *s, uniforms).first;
    if (tell)
      std::fprintf(stderr, "vera digital: %zu lanes cost about %.0f, %.0f as programs\n", lanes.size(), together,
                   apart);
    return apart < together;
  }
  void form(std::vector<Shape*>& lanes) {
    if (tell && lanes.size() == 1)
      std::fprintf(stderr, "vera digital: a component of %zu expressions\n", lanes[0]->exprN.size());
    const bool compact = isCompact(lanes);
    if (mayFlow && lanes.size() == 1 && !compact && asFlow(lanes[0], ownClocks)) return;
    if (again && ownClocks) return;
    auto asLanes = [&] {
      add(lanes);
      flows.emplace_back();
      emitters.back()->measure();
    };
    try {
      asLanes();
      if (!cheaperApart(lanes)) return;
      takeBack(), flows.pop_back();
      if (asFlow(lanes[0], false)) {  // (what one of them can be they all can: they are alike)
        for (size_t i = 1; i < lanes.size() && !again; ++i) asFlow(lanes[i], true);
        return;
      }
      asLanes();
    } catch (const Refuse& r) {
      if (LLVMValueRef f = emitters.back()->making) LLVMDeleteFunction(f);
      takeBack(), flows.pop_back();
      if (tell) std::fprintf(stderr, "vera digital: no lanes for %zu components: %s\n", lanes.size(), r.why.c_str());
      for (Shape* s : lanes) {
        if (mayFlow && (lanes.size() != 1 || compact))
          asFlow(s, true);
        else
          for (const auto& [process, g] : s->procs) drop(process, r.why);
      }
    }
  }
  void verify() const {
    std::vector<const std::vector<Shape*>*> all;
    for (const std::vector<Shape*>& lanes : kinds) all.push_back(&lanes);
    const std::string why = verifyComponents(*design, all);
    if (why.empty()) return;
    std::fprintf(stderr, "vera: internal error: digital components: %s\n", why.c_str());
    std::abort();
  }
};

// What the run time is told of the kernels: vd_program's tables, as constants of the module, and CycleTables for the
// rest of the code generator.
struct Tables {
  Unit& x;
  const dig::Kernel& k;
  Components& from;
  Design& d;
  CycleTables& out;
  LLVMValueRef null = LLVMConstNull(x.ptr);
  std::map<uint32_t, uint32_t> captured;  // object -> component
  std::vector<uint32_t> members;
  std::vector<std::tuple<uint32_t, uint32_t, const FlowKernel::Say*>> says;  // (member, component, which)
  std::map<Ref, std::array<uint32_t, 3>> where;                              // register -> component, field, lane
  std::vector<LLVMValueRef> comps;
  uint64_t bytes = 0;  // of the states so far

  Tables(Components& c, CycleTables& t) : x(c.x), k(c.k), from(c), d(*c.design), out(t) {}

  LLVMValueRef i32(uint32_t v) const { return x.ci32(v); }
  template <class V>
  static uint32_t sizeOf(const V& v) {
    return static_cast<uint32_t>(v.size());
  }
  LLVMValueRef record(std::vector<LLVMValueRef> fields) const {
    return LLVMConstStructInContext(x.c, fields.data(), sizeOf(fields), 0);
  }
  LLVMValueRef array(const std::vector<LLVMValueRef>& v, const char* name) const {
    return v.empty() ? null
                     : x.privateConstant(
                           LLVMConstArray2(LLVMTypeOf(v[0]), const_cast<LLVMValueRef*>(v.data()), v.size()), name);
  }

  void make() {
    out.perLane.assign(k.objects.size(), 0);
    for (size_t i = 0; i < from.kinds.size(); ++i) component(i);
    leading();
    derived();
    tables();
    systemTasks();
    beside();
  }

  // ---- a component ----
  struct Functions {
    LLVMValueRef run, check, runUnknown, checkUnknown;  // vd_component's
    std::vector<LLVMValueRef> views, both;              // a view, and the pair (known words, unknown ones) of each
  };
  Functions functionsOf(const FlowKernel& f, uint32_t number) {
    Functions r{f.run, f.check ? f.check : null, null, null, f.views, {}};
    for (const FlowKernel::Say& s : f.says) says.emplace_back(d.place[s.process], number, &s);
    for (LLVMValueRef v : f.views) r.both.push_back(LLVMConstArray2(x.ptr, std::array{v, v}.data(), 2));
    return r;
  }
  Functions functionsOf(Emitter& e, uint32_t number) {
    Functions r{null, null, null, null, {}, {}};
    try {
      uint32_t split = kNone32, most = 0;  // the input that most conditions ask for
      for (const auto& [input, times] : e.conditions)
        if (times > most) split = input, most = times;
      const std::string name = std::format("vd_cycle_{}", number);
      const bool memories = std::ranges::any_of(e.fields, [](const Field& f) { return f.kind == vd_field::Memory; });
      r.run = e.function(name, Emitter::Run, false, split);
      if (memories) r.runUnknown = e.function(name + "_unknown", Emitter::Run, true, split);
      if (e.mayStop) r.check = e.function(name + "_check", Emitter::Check, false, split);
      if (e.mayStop && memories) r.checkUnknown = e.function(name + "_check_unknown", Emitter::Check, true, split);
      e.setLanes(e.W, e.wide);
      for (uint32_t p = 0; p < e.parts; ++p) {
        const std::string view = std::format("vd_view_{}_{}", number, p);
        LLVMValueRef known = e.view(view, p, false), unknown = memories ? e.view(view + "_unknown", p, true) : known;
        r.views.push_back(known);
        r.both.push_back(LLVMConstArray2(x.ptr, std::array{known, unknown}.data(), 2));
      }
      e.setLanes(e.W, e.narrow);
    } catch (const Emitter::PackFail&) {  // the trial run accepted it: not expected
      LLVMDeleteFunction(e.making);
      throw Refuse{"a word of registers the trial run accepted"};
    } catch (const Refuse&) {
      LLVMDeleteFunction(e.making);
      throw;
    }
    return r;
  }
  LLVMValueRef field(const Emitter& e, const Field& f, uint32_t number, uint32_t at, bool flow) {
    std::vector<uint32_t> slots, objs;
    std::vector<LLVMValueRef> consts;
    for (uint32_t l = 0; l < e.lanes.size(); ++l) {
      const Shape* s = e.lanes[l];
      auto cell = [&](const Ref& r) {
        slots.push_back(k.objRt[r.obj].slot +
                        (r.elem == kNone32 ? f.row : r.elem));  // (of an out: its row is its view)
        objs.push_back(r.obj);
      };
      if (f.kind == vd_field::Const) {
        consts.push_back(x.ci64(flow ? f.row : s->consts[f.constant[0]] >> f.constant[1] & ones(f.constant[2])));
      } else if (f.kind == vd_field::Bits) {
        for (uint32_t b : e.packs[f.ref].refs) cell(s->refs[b]);
      } else {
        const Ref& r = s->refs[f.ref];
        cell(r);
        if (f.kind == vd_field::Reg && r.elem != kNone32) where[r] = {number, at, l};
      }
    }
    const bool rom = f.kind == vd_field::Memory && d.rom[e.lanes[0]->refs[f.ref].obj];
    const bool ofView = f.kind == vd_field::Out || f.kind == vd_field::OutX;
    return record({i32(rom ? uint32_t(vd_field::Rom) : f.kind), i32(f.offset), i32(f.bytes), i32(f.width),
                   i32(f.kind == vd_field::Bits ? f.width
                       : ofView                 ? f.row
                                                : f.depth),
                   x.table(slots, ".slots", 4), x.table(objs, ".objs", 4), array(consts, ".consts")});
  }
  LLVMValueRef needs(const std::vector<std::set<uint32_t>>& of) {  // vd_component's
    if (std::ranges::all_of(of, [](const std::set<uint32_t>& s) { return s.empty(); })) return null;
    std::vector<uint32_t> all;
    size_t at = of.size() + 1;
    for (const std::set<uint32_t>& s : of) all.push_back(static_cast<uint32_t>(at)), at += s.size();
    all.push_back(static_cast<uint32_t>(at));
    for (const std::set<uint32_t>& s : of) all.insert(all.end(), s.begin(), s.end());
    return x.table(all, ".needs", 4);
  }
  void component(size_t i) {
    Emitter& e = *from.emitters[i];
    const FlowKernel* flow = from.flows[i].get();
    if (flow) e.take(*from.flows[i]);
    const uint32_t number = sizeOf(comps), groups = e.lanes[0]->groups, ordered = e.lanes[0]->ordered();
    const Functions fn = flow ? functionsOf(*flow, number) : functionsOf(e, number);
    std::vector<LLVMValueRef> fields;
    for (const Field& f : e.fields) fields.push_back(field(e, f, number, sizeOf(fields), flow));
    for (const Shape* s : e.lanes) {
      for (const auto& [process, g] : s->procs) members.insert(members.end(), {d.place[process], number});
      for (const Ref& r : s->refs)
        if (d.cls[r.obj] == Class::State)
          captured.emplace(r.obj, d.rom[r.obj] ? kNone32 - 1 : number);  // a memory all may read: of every component
    }
    uint32_t form = 0;  // vd_component::flow
    if (flow) form = vd_component::kFlow;
    if (flow && flow->edges) form |= vd_component::kOwnVariables;
    if (flow && flow->clockNets) form |= vd_component::kOwnNets;
    const std::vector<uint32_t> uniforms(e.reads.begin(), e.reads.end());
    comps.push_back(record({i32(e.n),
                            i32(e.W),
                            i32(e.tileBytes),
                            i32(sizeOf(fields)),
                            i32(groups),
                            i32(fn.check != null),
                            i32(sizeOf(uniforms)),
                            i32(form),
                            i32(flow ? flow->wokenAt : 0),
                            i32(ordered),
                            x.table(uniforms, ".uniforms", 4),
                            array(fields, ".fields"),
                            fn.run,
                            fn.check,
                            fn.runUnknown,
                            fn.checkUnknown,
                            x.ci64(fn.both.size()),
                            array(fn.both, ".views"),
                            flow ? needs(flow->needs) : null,
                            flow ? flow->single : null,
                            flow && flow->edges ? flow->edges : null,
                            flow ? flow->window : null}));
    CycleComponent c;
    c.run = fn.run, c.check = fn.check != null ? fn.check : nullptr, c.views = fn.views;
    c.groups = groups, c.tiles = (e.n + e.W - 1) / e.W, c.tileBytes = e.tileBytes, c.at = bytes, c.ordered = ordered;
    if (flow)
      c.needs = flow->needs, c.step = flow->step, c.tick = flow->tick, c.wake = flow->wake, c.edges = flow->edges,
      c.clockNets = flow->clockNets, c.clockInputs = flow->clockInputs;
    places(e, number, flow);
    bytes += uint64_t(c.tiles) * e.tileBytes;
    out.comps.push_back(std::move(c));
    out.note += std::format(" [{} lanes, {} x i{} a tile, {} bytes, {} fields", e.n, e.W, e.widest == 1 ? 1 : e.T,
                            e.tileBytes, fields.size());
    if (flow)
      out.note += std::format(", a program of {} + {} parts{}", flow->logic, flow->parts - flow->logic,
                              flow->edges ? ", clocks of its own" : "");
    else if (e.mayStop)
      out.note += ", may stop";
    if (!e.outs.empty()) out.note += std::format(", {} nets on demand", e.outs.size());
    out.note += "]";
  }
  // Where the rest of the program finds what the component holds or computes (CyclePlace).
  void places(const Emitter& e, uint32_t number, bool flow) {
    for (size_t at = 0; at < e.fields.size(); ++at) {
      const Field& f = e.fields[at];
      if (f.kind == vd_field::ExtRun || f.kind == vd_field::ExtNet)
        for (const Shape* s : e.lanes) out.perLane[s->refs[f.ref].obj] = 1;
      const bool isOut = f.kind == vd_field::Out, memory = f.kind == vd_field::Memory && f.depth <= 4096;
      if ((f.kind != vd_field::Reg && f.kind != vd_field::Bits && !isOut && !memory) || f.width > 64) continue;
      const bool planes = memory || (flow && f.kind == vd_field::Reg) ||
                          (isOut && at + 1 < e.fields.size() && e.fields[at + 1].kind == vd_field::OutX);
      const uint64_t apart = planes ? e.fields[at + 1].offset - f.offset : 0;
      for (uint32_t l = 0; l < e.n; ++l) {
        const uint32_t in = l % e.W;
        const Shape& s = *e.lanes[l];
        CyclePlace p;
        p.comp = number, p.view = isOut ? f.row : ~0u, p.tile = l / e.W;
        p.bytes = f.bytes, p.shift = f.bytes ? 0 : in % 8, p.width = f.width;
        p.offset = bytes + uint64_t(p.tile) * e.tileBytes + f.offset + (f.bytes ? uint64_t(in) * f.bytes : in / 8);
        if (f.kind == vd_field::Bits) {
          p.width = 1;
          for (p.shift = 0; p.shift < e.packs[f.ref].refs.size(); ++p.shift) {
            const Ref& r = s.refs[e.packs[f.ref].refs[p.shift]];
            out.places[{r.obj, r.elem}] = p;
          }
          continue;
        }
        const Ref& r = s.refs[f.ref];
        if (memory && d.rom[r.obj]) continue;
        for (uint32_t w = 0; w < f.depth; ++w) {
          CyclePlace q = p;
          q.offset += uint64_t(w) * e.W * f.bytes;
          q.plane = planes ? q.offset + apart : 0;
          out.places[{r.obj, r.elem != kNone32 ? r.elem : memory ? w : f.row}] = q;
        }
      }
    }
  }

  // ---- all of them ----
  // The leading registers in the order of the processes in their groups.
  void leading() {
    std::vector<std::pair<uint32_t, uint32_t>> order;  // (place, index in d.procs)
    for (uint32_t i = 0; i < d.procs.size(); ++i)
      if (!from.leads[i].empty()) order.emplace_back(d.place[d.procs[i].first], i);
    std::ranges::sort(order);
    std::vector<uint32_t> table;
    for (const auto& [at, i] : order)
      for (const Ref& r : from.leads[i])
        if (const auto it = where.find(r); it != where.end()) {
          table.insert(table.end(), it->second.begin(), it->second.end());
          out.leadList.emplace_back(r.obj, r.elem);
        }
    out.numLeads = sizeOf(table) / 3;
    out.leads = x.table(table, "vd_leads", 4);
  }
  // CycleTables::derived: what the program's other code reads through the kernel (Kernel::touch), and what it writes
  // through it.
  void derived() {
    out.derived.assign(k.objects.size(), 0);
    for (const auto& [o, comp] : captured) out.derived[o] = !d.rom[o];
    for (uint32_t u = k.plan.queuedUnits; u < k.plan.units.size(); ++u) {
      const Plan::Unit& un = k.plan.units[u];
      if (un.id == kNone32) continue;
      if (!un.proc) {
        for (uint32_t dr : k.assigns[un.id].drivers) out.derived[k.rep(k.drivers[dr].obj)] = 1;
        continue;
      }
      for (const Instr& in : k.codes[k.processes[un.id].first].ins)
        if (in.op == SOp::Assign) d.leaves(in.a, [&](const LVal& l) { out.derived[k.rep(l.obj)] = 1; });
    }
    for (uint32_t o = 0; o < k.objects.size(); ++o)  // the logic reads them
      if (k.plan.toLogic(o) || k.plan.goesBy(o)) out.derived[o] |= 2;
  }
  void tables() {
    const Uniforms& uniforms = from.uniforms;
    std::vector<LLVMValueRef> us;
    for (uint32_t i = 0; i < uniforms.list.size(); ++i) {
      const auto& [slot, obj, width, net, word] = uniforms.list[i];
      us.push_back(record({i32(slot), i32(obj), i32(width), i32(net && !uniforms.hard.count(i) ? 2 : net), i32(word)}));
    }
    std::vector<uint32_t> holders;
    for (const auto& [o, comp] : captured) holders.insert(holders.end(), {o, comp});
    std::set<uint32_t> evaluated;
    for (const std::vector<Shape*>& lanes : from.kinds)
      for (const Shape* s : lanes)
        for (const auto& [u, n] : s->unitN)
          if (k.plan.units[u].proc) evaluated.insert(u);
    out.numComponents = sizeOf(comps);
    out.components = array(comps, "vd_components");
    out.numUniforms = sizeOf(us);
    if (!us.empty()) out.uniforms = array(us, "vd_uniforms");
    out.numCaptured = sizeOf(holders) / 2;
    out.captured = x.table(holders, "vd_captured", 4);
    out.numMembers = sizeOf(members) / 2;
    out.members = x.table(members, "vd_members", 4);
    out.numEvaluated = sizeOf(evaluated);
    out.evaluated = x.table(std::vector<uint32_t>(evaluated.begin(), evaluated.end()), "vd_evaluated", 4);
    out.uniformList = uniforms.list;
    if (!d.settles) return;
    for (CycleComponent& c : out.comps)  // whatever its logic reads
      for (const auto& u : out.uniformList)
        if (u[3]) c.clockInputs.insert(u[1]);
  }
  void systemTasks() {
    std::ranges::stable_sort(says, {}, [](const auto& s) { return std::get<0>(s); });
    std::vector<LLVMValueRef> tasks;
    for (const auto& [member, comp, s] : says) {
      const uint32_t values = s->args.empty() ? 0 : s->args.front()[1];
      tasks.push_back(record({i32(member), i32(comp), i32(s->on), i32(s->pc), i32(values), i32(0), x.ci64(s->given)}));
    }
    out.numSays = sizeOf(tasks);
    if (!tasks.empty()) out.says = array(tasks, "vd_says");
  }
  // What no kernel has, and what that allows (CycleTables::closed, nearly).
  void beside() {
    const Plan& p = k.plan;
    const bool chained = std::ranges::any_of(from.flows, [](const auto& f) { return f && f->asksLate; });
    out.closed = !out.numLeads && out.numMembers == p.members.size() && !chained;
    out.nearly = !chained;
    if (out.closed && std::ranges::none_of(from.flows, [](const auto& f) { return f == nullptr; }))
      idle(d, captured, from.kinds, out);
    std::set<uint32_t> took;
    for (size_t i = 0; i < members.size(); i += 2) took.insert(members[i]);
    for (uint32_t g = 0; g < p.groups.size(); ++g)
      for (const Plan::Batch& b : p.groups[g].batches)
        for (uint32_t m = b.first; m < b.first + b.count; ++m)
          if (!took.count(m)) out.others.emplace_back(m, g);
    uint32_t some = 0, all = 0, drives = sizeOf(k.gates), assigns = sizeOf(k.gates);
    for (uint32_t i = 0; i < k.processes.size(); ++i) {
      if (!(i < k.processIsAlways.size() && k.processIsAlways[i]) || !Plan::runs(p.mode[i])) continue;
      ++all;
      some += p.mode[i] == Plan::Mode::Thread || p.mode[i] == Plan::Mode::Exact ||
              (p.mode[i] == Plan::Mode::Group && !took.count(p.placeOf[i])) ||
              (p.mode[i] == Plan::Mode::Sweep && p.placeOf[i] < p.queuedUnits);
    }
    for (uint32_t i = 0; i < k.assigns.size(); ++i)
      if (!k.assigns[i].collapsed && !k.assigns[i].drivers.empty()) ++assigns, drives += !p.swept[i];
    if (some || drives)
      out.note += std::format(" beside: {} of {} processes, {} of {} assignments", some, all, drives, assigns);
    if (out.numLeads) out.note += std::format(" {} registers lead to watched variables", out.numLeads);
  }
};

}  // namespace

CycleTables emitCycles(Unit& x, const dig::Kernel& k) {
  CycleTables out;
  if (!k.plan.on) return out;
  Components components(x, k);
  components.choose();
  if (components.none.empty()) {
    try {
      Tables(components, out).make();
      endStage("tables");
    } catch (const Refuse& r) {  // the trial runs found nothing wrong: the design runs without kernels
      out = CycleTables();
      components.none = r.why;
    }
  }
  if (!components.none.empty()) out.note = " none: " + components.none;
  out.note += components.reasons();
  return out;
}

}  // namespace vams::be
