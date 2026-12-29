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
#include <set>

#include "digital_design.h"
#include "digital_lanes.h"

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
    Shape cone(d, {});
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
    const size_t refs = lanes[0]->refs.size(), consts = lanes[0]->consts.size();
    for (size_t l = 0; l < lanes.size(); ++l) {
      Shape& s = *lanes[l];
      s.ownRefs = static_cast<uint32_t>(s.refs.size());
      for (const Ref& r : cells[l]) {
        s.netOf(r.obj, r.elem, 0, k.objects[r.obj].width);
        s.outs.push_back(s.refN.at(r));
      }
      same = same && s.key == lanes[0]->key && s.outs == lanes[0]->outs;
    }
    if (!same)
      for (Shape* s : lanes)
        s->outs.clear(), s->refs.resize(refs), s->consts.resize(consts);  // as if they had never been asked for
  }
}

constexpr size_t kCompact =
    900;  // expressions of a component that is not worth a program of its own, where no trial run tells (Kernel::seen)

constexpr double kFlowCall = 60;  // to come to a component and to leave it

LLVMValueRef u32Table(Unit& x, const std::vector<uint32_t>& v, const char* name) {
  if (v.empty()) return LLVMConstNull(x.ptr);
  std::vector<LLVMValueRef> e;
  for (uint32_t i : v) e.push_back(x.ci32(i));
  return x.privateConstant(LLVMConstArray2(x.i32, e.data(), e.size()), name);
}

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
    const bool thread = std::ranges::any_of(k.processes, [&](const auto& p) { return p.first == c; });
    if (thread && !waits) continue;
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
  for (uint32_t o = 0; o < k.objects.size(); ++o)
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

}  // namespace

CycleTables emitCycles(Unit& x, const dig::Kernel& k) {
  CycleTables out;
  if (!k.plan.on) return out;
  LLVMValueRef null = LLVMConstNull(x.ptr);
  // What the kernels cannot do takes the process it is in out of them: it goes on running by
  // itself on vals, and what it writes is outside input to the others. Found one after the
  // other: every round starts over with those of the last one out.
  std::map<uint32_t, std::string> refused;
  std::string none;
  bool loops = false;  // some logic goes round in a circle
  std::unique_ptr<Design> design;
  std::vector<std::vector<Ref>> leads;  // per process of the design
  std::vector<std::unique_ptr<Shape>> shapes;
  std::deque<std::vector<Shape*>> kinds;  // by shape: the lanes (the emitters refer to them)
  Uniforms uniforms;
  std::vector<std::unique_ptr<Emitter>> emitters;
  std::vector<std::unique_ptr<FlowKernel>> flows;  // per kind: its kernel, when it is a program of its own
  const char* flowEnv = std::getenv("VAMSC_DIG_FLOW");
  const bool mayFlow = !(flowEnv && flowEnv[0] == '0'),
             onlyFlow = flowEnv && flowEnv[0] >= '2';  // for tests: 2: no lanes; 3, 4: digital_flow.cpp
  auto forgetFlows = [&] {
    for (auto& f : flows) {
      if (!f) continue;
      for (size_t i = f->made.size(); i-- > 0;) deleteFunction(f->made[i]);
    }
    flows.clear();
  };
  for (bool again = true; again && none.empty();) {
    again = false;
    forgetFlows();
    emitters.clear(), kinds.clear(), shapes.clear(), leads.clear();
    uniforms = Uniforms();
    auto drop = [&](uint32_t process, const std::string& why) {
      again = refused.emplace(process, why).second || again;
    };
    try {
      design = std::make_unique<Design>(k, refused);
      design->classify();
    } catch (const Refuse& r) {
      none = r.why.empty() ? "all refused" : r.why;
      break;
    }
    Design& d = *design;
    d.settles = loops;
    for (uint32_t u = k.plan.queuedUnits; u < k.plan.units.size(); ++u)
      d.settles = d.settles || (k.plan.units[u].id != kNone32 && d.latch(u));
    const uint32_t n = static_cast<uint32_t>(d.procs.size());
    // Processes that share a variable are one component.
    std::vector<uint32_t> root(n);
    for (uint32_t i = 0; i < n; ++i) root[i] = i;
    auto find = [&](uint32_t i) {
      while (root[i] != i) i = root[i] = root[root[i]];
      return i;
    };
    std::map<uint32_t, uint32_t> holder;  // variable -> a process that uses it
    leads.resize(n);
    for (uint32_t i = 0; i < n; ++i) {
      try {
        leads[i] = d.leadsOf(d.procs[i].first);
        Shape one(d, {d.procs[i]});
        for (const Instr& in : d.codeOf(d.procs[i].first).ins) {
          if (in.op == SOp::AssignNB)
            d.leaves(in.a, [&](const LVal& l) {
              if (d.noisy[k.rep(l.obj)]) throw Refuse{"a variable another kind of process writes too"};
            });
          if (in.op == SOp::Assign)  // its new value is there before the non-blocking ones, where a kernel writes all
            d.leaves(in.a, [&](const LVal& l) {
              if (k.plan.midReads[k.rep(l.obj)]) throw Refuse{"a thread uses a variable it assigns (=)"};
              if (const uint32_t o = k.rep(l.obj); o < k.plan.madeObjects && d.cls[o] == Class::Local && d.isDumped(o))
                throw Refuse{"a dump shows a variable that several blocks assign (=)"};
            });
        }
        if (one.refs.empty()) throw Refuse{"a process that does nothing"};
        for (const Ref& r : one.refs) {
          if (d.cls[r.obj] != Class::State || d.rom[r.obj]) continue;
          auto [it, isNew] = holder.try_emplace(r.obj, i);
          if (!isNew) root[std::max(find(i), find(it->second))] = std::min(find(i), find(it->second));
        }
      } catch (const Refuse& r) {
        drop(d.procs[i].first, r.why);
      }
    }
    // The events of what leads to watched variables have one order: the components make all of them or none.
    bool some = false;
    for (auto& [process, why] : refused)
      for (const Instr& in : k.codes[k.processes[process].first].ins)
        if (in.op == SOp::AssignNB || in.op == SOp::Assign)
          d.leaves(in.a, [&](const LVal& l) { some = some || (l.obj != kNone32 && d.leads[k.rep(l.obj)]); });
    for (uint32_t i = 0; i < n && some; ++i)
      if (!leads[i].empty())
        drop(d.procs[i].first, "another process's order of assignments to what leads to a watched variable");
    if (again) continue;
    // A clock that the design makes itself: what it wakes and what makes it run in one program.
    bool ownClocks = d.settles;  // (and latches: every change of what they read is looked at, as for such a clock)
    for (uint32_t o = 0; o < k.objects.size(); ++o)
      for (const Plan::Sense* s = k.plan.senses.begin(o); s != k.plan.senses.end(o); ++s)
        ownClocks =
            ownClocks || (s->target < k.plan.groups.size() && (d.cls[o] == Class::State || d.cls[o] == Class::Net));
    for (uint32_t o = 0; o < k.objects.size() && k.plan.wide(); ++o)
      for (const Plan::Sense* s = k.plan.senses.begin(o); s != k.plan.senses.end(o); ++s)
        if (s->target >= 31 && s->target < k.plan.groups.size() && d.cls[o] != Class::State && d.cls[o] != Class::Net)
          none = "more than 32 edge lists, not all of clocks that the kernels make";
    if (k.plan.wide() && !ownClocks) none = "more than 32 edge lists";
    if (!none.empty()) break;
    if (ownClocks && !mayFlow) {
      none = "clocks that the design makes itself";
      break;
    }
    if (ownClocks)
      for (uint32_t i = 1; i < n; ++i) root[find(i)] = find(0);
    std::map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>> parts;
    for (uint32_t i = 0; i < n; ++i) parts[find(i)].push_back(d.procs[i]);
    std::map<std::string, uint32_t> byKey;
    std::vector<std::vector<Shape*>> alike;
    for (auto& [first, procs] : parts) {
      shapes.push_back(std::make_unique<Shape>(d, procs));
      try {
        if (ownClocks) shapes.back()->clocks();
      } catch (const Refuse& r) {  // (then there is one component)
        none = r.why;
        break;
      }
      auto [it, isNew] = byKey.try_emplace(shapes.back()->key, static_cast<uint32_t>(alike.size()));
      if (onlyFlow) it->second = static_cast<uint32_t>(alike.size());
      if (isNew || onlyFlow) alike.emplace_back();
      alike[it->second].push_back(shapes.back().get());
    }
    findOuts(d, alike);
    const bool tell = std::getenv("VAMSC_DIG_STATS");
    auto asFlow = [&](Shape* s, bool last) {  // false: it cannot be one; `last`: then its processes are out
      kinds.push_back({s});
      emitters.push_back(std::make_unique<Emitter>(x, d, kinds.back(), uniforms));
      try {
        flows.push_back(
            std::make_unique<FlowKernel>(emitFlow(x, d, *s, uniforms, std::format("vd_flow_{}", flows.size()))));
        return true;
      } catch (const Refuse& r) {
        if (tell) std::fprintf(stderr, "vamsc digital: no program of its own: %s\n", r.why.c_str());
        if (r.loop && !loops && mayFlow) {  // once more, with a component that can have loops
          loops = again = true;
          kinds.pop_back(), emitters.pop_back();
          return true;
        }
        if (last && r.process != kNone32)
          drop(r.process, r.why);
        else if (last || r.large)
          for (auto& [process, g] : s->procs) drop(process, r.why);
        kinds.pop_back(), emitters.pop_back();
        return r.large;  // (once more, without them)
      }
    };
    for (std::vector<Shape*>& lanes : alike) {
      if (tell && lanes.size() == 1)
        std::fprintf(stderr, "vamsc digital: a component of %zu expressions\n", lanes[0]->exprN.size());
      // A small one fits in the processor's registers: the lanes' code, with one lane, keeps them there.
      // (Not with system tasks: for the lanes every one is a cycle by events.)
      bool compact = lanes.size() == 1 && !ownClocks && !onlyFlow && !lanes[0]->says() && !lanes[0]->ordered();
      if (compact && k.seen) {
        const auto [program, chosen] = flowCosts(x, d, *lanes[0], uniforms);
        compact = chosen < program;
        if (tell) std::fprintf(stderr, "vamsc digital: a cycle costs about %.0f, %.0f as a lane\n", program, chosen);
      } else {
        compact = compact && lanes[0]->exprN.size() < kCompact;
      }
      if (mayFlow && lanes.size() == 1 && !compact && asFlow(lanes[0], ownClocks)) continue;
      if (again && ownClocks) continue;
      kinds.push_back(lanes);
      emitters.push_back(std::make_unique<Emitter>(x, d, kinds.back(), uniforms));
      flows.emplace_back();
      try {
        emitters.back()->measure();
        if (k.seen && mayFlow && !ownClocks) {
          const double together = emitters.back()->price();
          double apart = 0;
          for (Shape* s : lanes) apart += kFlowCall + flowCosts(x, d, *s, uniforms).first;
          if (tell)
            std::fprintf(stderr, "vamsc digital: %zu lanes cost about %.0f, %.0f as programs\n", lanes.size(), together,
                         apart);
          if (apart < together) {
            kinds.pop_back(), emitters.pop_back(), flows.pop_back();
            if (asFlow(lanes[0], false)) {  // (what one of them can be they all can: they are alike)
              for (size_t i = 1; i < lanes.size() && !again; ++i) asFlow(lanes[i], true);
              continue;
            }
            kinds.push_back(lanes);
            emitters.push_back(std::make_unique<Emitter>(x, d, kinds.back(), uniforms));
            flows.emplace_back();
            emitters.back()->measure();
          }
        }
      } catch (const Refuse& r) {
        if (LLVMValueRef f = emitters.back()->making) LLVMDeleteFunction(f);
        kinds.pop_back(), emitters.pop_back(), flows.pop_back();
        if (tell) std::fprintf(stderr, "vamsc digital: no lanes for %zu components: %s\n", lanes.size(), r.why.c_str());
        if (!mayFlow || (lanes.size() == 1 && !compact)) {
          for (const Shape* s : lanes)
            for (auto& [process, g] : s->procs) drop(process, r.why);
          continue;
        }
        for (Shape* s : lanes) asFlow(s, true);
      }
    }
  }
  if (none.empty() && keptNowhere(*design, flows)) none = "a value that logic keeps, and only others read";
  if (x.opt.verify && none.empty()) {
    std::vector<const std::vector<Shape*>*> all;
    for (const std::vector<Shape*>& lanes : kinds) all.push_back(&lanes);
    if (const std::string why = verifyComponents(*design, all); !why.empty()) {
      std::fprintf(stderr, "vamsc: internal error: digital components: %s\n", why.c_str());
      std::abort();
    }
  }
  std::map<std::string, uint32_t> reasons;
  for (auto& [process, why] : refused) ++reasons[why];
  auto tell = [&] {
    for (auto& [why, n] : reasons) out.note += std::format(" ({} process{}: {})", n, n == 1 ? "" : "es", why);
  };
  if (!none.empty()) {
    out.note = " none: " + none;
    tell();
    return out;
  }
  Design& d = *design;
  try {
    std::map<uint32_t, uint32_t> captured;  // object -> component
    std::vector<uint32_t> members;
    std::vector<std::tuple<uint32_t, uint32_t, const FlowKernel::Say*>> says;  // (member, component, which)
    std::map<Ref, std::array<uint32_t, 3>> where;                              // register -> component, field, lane
    std::vector<LLVMValueRef> comps;
    uint64_t bytes = 0;
    out.perLane.assign(k.objects.size(), 0);
    for (size_t i = 0; i < kinds.size(); ++i) {
      Emitter& e = *emitters[i];
      if (FlowKernel* f = flows[i].get()) e.take(*f);
      LLVMValueRef run = null, check = null, runU = null, checkU = null;
      std::vector<LLVMValueRef> views, byView;
      const uint32_t number = static_cast<uint32_t>(comps.size());
      if (const FlowKernel* f = flows[i].get()) {
        run = f->run;
        if (f->check) check = f->check;
        for (const FlowKernel::Say& s : f->says) says.emplace_back(d.place[s.process], number, &s);
        for (LLVMValueRef v1 : f->views) {
          LLVMValueRef both[] = {v1, v1};
          byView.push_back(v1);
          views.push_back(LLVMConstArray2(x.ptr, both, 2));
        }
      } else
        try {
          uint32_t split = kNone32, most = 0;
          for (auto& [r, times] : e.conditions)
            if (times > most) split = r, most = times;
          const std::string name = std::format("vd_cycle_{}", number);
          bool memories = false;
          for (const auto& f : e.fields) memories = memories || f.kind == vd_field::Memory;
          run = e.function(name, Emitter::Run, false, split);
          if (memories) runU = e.function(name + "_unknown", Emitter::Run, true, split);
          if (e.mayStop) {
            check = e.function(name + "_check", Emitter::Check, false, split);
            if (memories) checkU = e.function(name + "_check_unknown", Emitter::Check, true, split);
          }
          e.setLanes(e.W, e.wide);
          for (uint32_t p = 0; p < e.parts; ++p) {
            LLVMValueRef v1 = e.view(std::format("vd_view_{}_{}", number, p), p, false),
                         v2 = memories ? e.view(std::format("vd_view_{}_{}_unknown", number, p), p, true) : v1;
            LLVMValueRef both[] = {v1, v2};
            byView.push_back(v1);
            views.push_back(LLVMConstArray2(x.ptr, both, 2));
          }
          e.setLanes(e.W, e.narrow);
        } catch (const Emitter::PackFail&) {  // the trial run accepted it: not expected
          LLVMDeleteFunction(e.making);
          throw Refuse{"a word of registers the trial run accepted"};
        } catch (const Refuse&) {
          LLVMDeleteFunction(e.making);
          throw;
        }
      std::vector<LLVMValueRef> fs;
      for (const auto& f : e.fields) {
        std::vector<uint32_t> slots, objs;
        std::vector<LLVMValueRef> consts;
        for (uint32_t l = 0; l < kinds[i].size(); ++l) {
          const Shape* s = kinds[i][l];
          if (f.kind == vd_field::Const && flows[i]) {
            consts.push_back(x.ci64(f.row));
            continue;
          }
          if (f.kind == vd_field::Const) {
            consts.push_back(x.ci64(s->consts[f.constant[0]] >> f.constant[1] & ones(f.constant[2])));
            continue;
          }
          if (f.kind == vd_field::Bits) {
            for (uint32_t b : e.packs[f.ref].refs)
              slots.push_back(k.objRt[s->refs[b].obj].slot + s->refs[b].elem), objs.push_back(s->refs[b].obj);
            continue;
          }
          const Ref& r = s->refs[f.ref];
          slots.push_back(k.objRt[r.obj].slot +
                          (r.elem == kNone32 ? f.row : r.elem));  // (of an out: its row is its view)
          objs.push_back(r.obj);
          if (f.kind == vd_field::Reg && r.elem != kNone32) where[r] = {number, static_cast<uint32_t>(fs.size()), l};
        }
        const uint32_t kind =
            f.kind == vd_field::Memory && d.rom[kinds[i][0]->refs[f.ref].obj] ? uint32_t(vd_field::Rom) : f.kind;
        LLVMValueRef v[] = {
            x.ci32(kind),
            x.ci32(f.offset),
            x.ci32(f.bytes),
            x.ci32(f.width),
            x.ci32(f.kind == vd_field::Bits                              ? f.width
                   : f.kind == vd_field::Out || f.kind == vd_field::OutX ? f.row
                                                                         : f.depth),
            u32Table(x, slots, ".slots"),
            u32Table(x, objs, ".objs"),
            consts.empty() ? null : x.privateConstant(LLVMConstArray2(x.i64, consts.data(), consts.size()), ".consts")};
        fs.push_back(LLVMConstStructInContext(x.c, v, 8, 0));
      }
      for (const Shape* s : kinds[i]) {
        for (auto& [pi, g] : s->procs) members.push_back(d.place[pi]), members.push_back(number);
        for (const Ref& r : s->refs)
          if (d.cls[r.obj] == Class::State)
            captured.emplace(r.obj, d.rom[r.obj] ? kNone32 - 1 : number);  // a memory all may read: of every component
      }
      LLVMValueRef v[] = {
          x.ci32(e.n),
          x.ci32(e.W),
          x.ci32(e.tileBytes),
          x.ci32(static_cast<uint32_t>(fs.size())),
          x.ci32(kinds[i][0]->groups),
          x.ci32(check != null),
          x.ci32(static_cast<uint32_t>(e.reads.size())),
          x.ci32(!flows[i] ? 0 : 1 + (flows[i]->edges ? 2 : 0) + (flows[i]->clockNets ? 4 : 0)),
          x.ci32(flows[i] ? flows[i]->wokenAt : 0),
          x.ci32(kinds[i][0]->ordered()),
          u32Table(x, std::vector<uint32_t>(e.reads.begin(), e.reads.end()), ".uniforms"),
          fs.empty() ? null : x.privateConstant(LLVMConstArray2(LLVMTypeOf(fs[0]), fs.data(), fs.size()), ".fields"),
          run,
          check,
          runU,
          checkU,
          x.ci64(views.size()),
          views.empty()
              ? null
              : x.privateConstant(LLVMConstArray2(LLVMTypeOf(views[0]), views.data(), views.size()), ".views"),
          flows[i] ? flows[i]->single : null,
          flows[i] && flows[i]->edges ? flows[i]->edges : null,
          flows[i] ? flows[i]->window : null};
      comps.push_back(LLVMConstStructInContext(x.c, v, 21, 0));
      const uint32_t tiles = (e.n + e.W - 1) / e.W;
      out.comps.push_back(CycleComponent{run,
                                         check != null ? check : nullptr,
                                         byView,
                                         nullptr,
                                         nullptr,
                                         nullptr,
                                         nullptr,
                                         false,
                                         {},
                                         kinds[i][0]->groups,
                                         tiles,
                                         e.tileBytes,
                                         bytes});
      out.comps.back().ordered = kinds[i][0]->ordered();
      if (const FlowKernel* f = flows[i].get())
        out.comps.back().step = f->step, out.comps.back().tick = f->tick, out.comps.back().clockNets = f->clockNets,
        out.comps.back().wake = f->wake, out.comps.back().edges = f->edges,
        out.comps.back().clockInputs = f->clockInputs;
      for (size_t fi = 0; fi < e.fields.size(); ++fi) {
        const auto& f = e.fields[fi];
        if (f.kind == vd_field::ExtRun || f.kind == vd_field::ExtNet)
          for (const Shape* s : kinds[i]) out.perLane[s->refs[f.ref].obj] = 1;
        const bool isOut = f.kind == vd_field::Out, memory = f.kind == vd_field::Memory && f.depth <= 4096;
        if ((f.kind != vd_field::Reg && f.kind != vd_field::Bits && !isOut && !memory) || f.width > 64) continue;
        const bool planes = memory || (flows[i] && f.kind == vd_field::Reg) ||
                            (isOut && fi + 1 < e.fields.size() && e.fields[fi + 1].kind == vd_field::OutX);
        for (uint32_t l = 0; l < e.n; ++l) {
          const uint32_t in = l % e.W, tile = l / e.W;
          CyclePlace p;
          p.comp = number, p.view = isOut ? f.row : ~0u, p.bytes = f.bytes, p.shift = f.bytes ? 0 : in % 8,
          p.width = f.width, p.tile = tile;
          p.offset = bytes + uint64_t(tile) * e.tileBytes + f.offset + (f.bytes ? uint64_t(in) * f.bytes : in / 8);
          const Shape& s = *kinds[i][l];
          if (f.kind == vd_field::Bits) {
            for (uint32_t b = 0; b < e.packs[f.ref].refs.size(); ++b) {
              const Ref& r = s.refs[e.packs[f.ref].refs[b]];
              p.shift = b, p.width = 1;
              out.places[{r.obj, r.elem}] = p;
            }
            continue;
          }
          const Ref& r = s.refs[f.ref];
          if (memory && d.rom[r.obj]) continue;
          const uint64_t apart = planes ? e.fields[fi + 1].offset - f.offset : 0;
          for (uint32_t w = 0; w < f.depth; ++w) {
            CyclePlace q = p;
            q.offset += uint64_t(w) * e.W * f.bytes;
            q.plane = planes ? q.offset + apart : 0;
            out.places[{r.obj, r.elem != kNone32 ? r.elem : memory ? w : f.row}] = q;
          }
        }
      }
      bytes += uint64_t(tiles) * e.tileBytes;
      out.note += std::format(
          " [{} lanes, {} x i{} a tile, {} bytes, {} fields{}{}]", e.n, e.W, e.widest == 1 ? 1 : e.T, e.tileBytes,
          fs.size(),
          flows[i] ? std::format(", a program of {} + {} parts{}", flows[i]->logic, flows[i]->parts - flows[i]->logic,
                                 flows[i]->edges ? ", clocks of its own" : "")
                   : std::string(e.mayStop ? ", may stop" : ""),
          e.outs.empty() ? "" : std::format(", {} nets on demand", e.outs.size()));
    }
    // The leading registers in the order of the processes in their groups.
    std::vector<std::pair<uint32_t, uint32_t>> order;  // (place, index in d.procs)
    for (uint32_t i = 0; i < d.procs.size(); ++i)
      if (!leads[i].empty()) order.emplace_back(d.place[d.procs[i].first], i);
    std::sort(order.begin(), order.end());
    std::vector<uint32_t> leadTable;
    for (auto& [at, i] : order)
      for (const Ref& r : leads[i])
        if (auto it = where.find(r); it != where.end())
          leadTable.insert(leadTable.end(), it->second.begin(), it->second.end()),
              out.leadList.emplace_back(r.obj, r.elem);
    out.derived.assign(k.objects.size(), 0);  // what the program's other code reads through the kernel (Kernel::touch)
    for (auto& [o, comp] : captured) out.derived[o] = !d.rom[o];
    for (uint32_t u = k.plan.queuedUnits; u < k.plan.units.size(); ++u) {
      const Plan::Unit& un = k.plan.units[u];
      if (un.id == kNone32) continue;
      if (un.proc) {
        for (const Instr& in : k.codes[k.processes[un.id].first].ins)
          if (in.op == SOp::Assign) d.leaves(in.a, [&](const LVal& l) { out.derived[k.rep(l.obj)] = 1; });
      } else {
        for (uint32_t dr : k.assigns[un.id].drivers) out.derived[k.rep(k.drivers[dr].obj)] = 1;
      }
    }
    for (uint32_t o = 0; o < k.objects.size(); ++o) {  // ... or writes through it: the logic reads them
      const bool fan = k.plan.toLogic(o) || k.plan.cellBase[o] != kNone32;
      if (fan) out.derived[o] |= 2;
    }
    std::vector<LLVMValueRef> us;
    for (uint32_t i = 0; i < uniforms.list.size(); ++i) {
      const auto& u = uniforms.list[i];
      LLVMValueRef v[] = {x.ci32(u[0]), x.ci32(u[1]), x.ci32(u[2]), x.ci32(u[3] && !uniforms.hard.count(i) ? 2 : u[3]),
                          x.ci32(u[4])};
      us.push_back(LLVMConstStructInContext(x.c, v, 5, 0));
    }
    std::vector<uint32_t> cap;
    for (auto& [o, comp] : captured) cap.push_back(o), cap.push_back(comp);
    out.numComponents = static_cast<uint32_t>(comps.size());
    out.components =
        x.privateConstant(LLVMConstArray2(LLVMTypeOf(comps[0]), comps.data(), comps.size()), "vd_components");
    out.numUniforms = static_cast<uint32_t>(us.size());
    if (!us.empty())
      out.uniforms = x.privateConstant(LLVMConstArray2(LLVMTypeOf(us[0]), us.data(), us.size()), "vd_uniforms");
    out.numCaptured = static_cast<uint32_t>(cap.size() / 2);
    out.captured = u32Table(x, cap, "vd_captured");
    out.numLeads = static_cast<uint32_t>(leadTable.size() / 3);
    out.leads = u32Table(x, leadTable, "vd_leads");
    out.numMembers = static_cast<uint32_t>(members.size() / 2);
    out.members = u32Table(x, members, "vd_members");
    std::set<uint32_t> evaluated;
    for (const std::vector<Shape*>& lanes : kinds)
      for (const Shape* s : lanes)
        for (auto& [u, n] : s->unitN)
          if (k.plan.units[u].proc) evaluated.insert(u);
    out.numEvaluated = static_cast<uint32_t>(evaluated.size());
    out.evaluated = u32Table(x, std::vector<uint32_t>(evaluated.begin(), evaluated.end()), "vd_evaluated");
    out.uniformList = uniforms.list;
    if (d.settles)  // whatever its logic reads
      for (CycleComponent& c : out.comps)
        for (const auto& u : out.uniformList)
          if (u[3]) c.clockInputs.insert(u[1]);
    std::stable_sort(says.begin(), says.end(),
                     [](const auto& p, const auto& q) { return std::get<0>(p) < std::get<0>(q); });
    std::vector<LLVMValueRef> tasks;
    for (auto& [m, comp, s] : says) {
      std::vector<uint32_t> args;
      for (const auto& a : s->args) args.insert(args.end(), a.begin(), a.end());
      LLVMValueRef v[] = {x.ci32(m),
                          x.ci32(comp),
                          x.ci32(s->on),
                          x.ci32(s->pc),
                          x.ci32(static_cast<uint32_t>(s->args.size())),
                          x.ci32(0),
                          u32Table(x, args, ".args")};
      tasks.push_back(LLVMConstStructInContext(x.c, v, 7, 0));
    }
    out.numSays = static_cast<uint32_t>(tasks.size());
    if (!tasks.empty())
      out.says = x.privateConstant(LLVMConstArray2(LLVMTypeOf(tasks[0]), tasks.data(), tasks.size()), "vd_says");
    const bool chained = std::ranges::any_of(flows, [](const auto& f) { return f && f->asksLate; });
    out.closed = !out.numLeads && members.size() / 2 == k.plan.members.size() && !chained;
    out.nearly = !chained;
    if (out.closed && std::ranges::all_of(flows, [](const auto& f) { return f != nullptr; }))
      idle(d, captured, kinds, out);
    std::set<uint32_t> took;
    for (size_t i = 0; i < members.size(); i += 2) took.insert(members[i]);
    for (uint32_t g = 0; g < k.plan.groups.size(); ++g)
      for (const Plan::Batch& b : k.plan.groups[g].batches)
        for (uint32_t m = b.first; m < b.first + b.count; ++m)
          if (!took.count(m)) out.others.emplace_back(m, g);
    {  // what runs by events
      uint32_t beside = 0, all = 0, drives = 0, assigns = 0;
      for (uint32_t i = 0; i < k.processes.size(); ++i) {
        if (!(i < k.processIsAlways.size() && k.processIsAlways[i]) || !Plan::runs(k.plan.mode[i])) continue;
        ++all;
        beside += k.plan.mode[i] == Plan::Mode::Thread || k.plan.mode[i] == Plan::Mode::Exact ||
                  (k.plan.mode[i] == Plan::Mode::Group && !took.count(k.plan.placeOf[i])) ||
                  (k.plan.mode[i] == Plan::Mode::Sweep && k.plan.placeOf[i] < k.plan.queuedUnits);
      }
      for (uint32_t i = 0; i < k.assigns.size(); ++i)
        if (!k.assigns[i].collapsed && !k.assigns[i].drivers.empty()) ++assigns, drives += !k.plan.swept[i];
      drives += static_cast<uint32_t>(k.gates.size()), assigns += static_cast<uint32_t>(k.gates.size());
      if (beside || drives)
        out.note += std::format(" beside: {} of {} processes, {} of {} assignments", beside, all, drives, assigns);
    }
    if (out.numLeads) out.note += std::format(" {} registers lead to watched variables", out.numLeads);
  } catch (const Refuse& r) {  // the trial runs found nothing wrong: the design runs without kernels
    out = CycleTables();
    out.note = " none: " + r.why;
  }
  tell();
  return out;
}

}  // namespace vams::be
