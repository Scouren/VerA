// A bench as one function (digital_fuse.h) around a design with delays of its own (Plan::delays, src/dig/settled.cpp).
//
// What the threads change and wake at one time is only noted. The design does it all at once when nothing is left at
// that time and the next thread sleeps long enough (Gen::settleExpress); until then a thread that looks at the design
// sees what was there before, as it would with the delays. But what has no delay is there at once, and somebody might
// look at that: then, and when the time is too short, the function is left, and Kernel::fuse goes on with the events
// from what is noted here.
#include <algorithm>

#include "digital_fuse.h"

namespace vams::be::digital {

// Whether a task that something written with `<=` wakes, itself or over others, looks at the design: at registers that
// have their new values by then.
bool Fuse::looksAfterUpdates() {
  std::set<uint32_t> moved(nbaVars.begin(), nbaVars.end());
  std::vector<uint8_t> later(tasks.size(), 0);
  auto wakes = [&](uint32_t t) {
    if (tasks[t].target != kNone32)
      return std::ranges::any_of(moved, [&](uint32_t o) {
        return std::any_of(img.plan.senses.begin(o), img.plan.senses.end(o),
                           [&](const dig::Plan::Sense& s) { return s.target == tasks[t].target; });
      });
    return std::ranges::any_of(tasks[t].points, [&](uint32_t pc) {
      if (pc & kCond) {
        const std::vector<uint32_t> objs = readsOf(img.codes[tasks[t].code].ins[pc & ~kCond].b);
        return std::ranges::any_of(objs, [&](uint32_t o) { return moved.contains(o); });
      }
      const dig::Instr& in = img.codes[tasks[t].code].ins[pc - 1];
      return in.op != SOp::WaitEvent ? in.op != SOp::Delay
                                     : std::ranges::any_of(img.eventControls[in.a].items, [&](const dig::EventItem& i) {
                                         return moved.contains(g.rep(img.exprs[i.expr].a));
                                       });
    });
  };
  for (bool more = true; more;) {
    more = false;
    for (uint32_t t = 0; t < tasks.size(); ++t) {
      if (later[t] || !wakes(t)) continue;
      later[t] = 1, more = true;
      std::vector<uint8_t> reads(img.objects.size(), 0);
      for (const dig::Instr& in : img.codes[tasks[t].code].ins) {
        std::vector<uint32_t> objs;
        const dig::Args kinds = dig::argsOf(in.op);
        const uint32_t ids[] = {in.a, in.b, in.c};
        for (int j = 0; j < 3; ++j) {
          if (kinds[j] == dig::Arg::Expr) img.collectReads(ids[j], objs);
          if (kinds[j] == dig::Arg::Exprs || kinds[j] == dig::Arg::Items)
            for (uint32_t n = 0; n < img.extra[ids[j]]; n += kinds[j] == dig::Arg::Items ? 2 : 1)
              img.collectReads(img.extra[ids[j] + 1 + n], objs);
          if (kinds[j] == dig::Arg::LVal)
            places(ids[j], objs), g.eachTarget(ids[j], [&](uint32_t o) { moved.insert(o); });
        }
        if (std::ranges::any_of(objs, [&](uint32_t o) { return g.isDerived(g.rep(o)); })) return true;
      }
    }
  }
  return false;
}

// The event of the logic, or a thread that finds it settled.
void Fuse::logicPasses() {
  when(nz(get(x.i32, sweepQueued)), [&] {
    set(sweepQueued, i32(0)), set(passed, i32(1));
    set(e.netFirst, sel(eq(get(x.i32, e.pending), i32(0)), i32(1), get(x.i32, e.netFirst)));
  });
}

void Fuse::groupIsWoken(uint32_t k) {
  takeInputs(k);
  eachMember(k, [&](uint32_t t, bool) { runMember(k, t); });
  waitAgain(k);
}

// What was written with `<=` is about to be there, and with it the registers of the groups that were woken.
void Fuse::beforeUpdates() {
  if (looksAfterUpdates()) unless(eq(get(x.i32, e.pending), i32(0)), quit);
}

// So long after it has gone on at `pc` a task moves no clock, and nobody whom it wakes does.
uint64_t Fuse::stillAfter(const Task& t, uint32_t pc) {
  if (clocksByEvent < 0) {
    clocksByEvent = 0;
    for (const Task& u : tasks) {
      auto soon = [&](uint32_t at) {
        return g.untilClock(u.code, at) <= img.plan.delays.reach;
      };
      if (u.target != kNone32 ? soon(1) : std::ranges::any_of(u.points, [&](uint32_t p) {
            const uint32_t at = p & ~kCond;
            const bool slept = !(p & kCond) && at && img.codes[u.code].ins[at - 1].op == SOp::Delay;
            return !slept && soon(at);
          }))
        clocksByEvent = 1;
    }
  }
  return clocksByEvent ? 0 : std::min(g.untilClock(t.code, pc), uint64_t(1) << 62);
}

// The design, before time goes on to `first`: long enough for what the bench looks at, and no clock moves before all
// is over.
void Fuse::settleBefore(LLVMValueRef first) {
  when(nz(Or(get(x.i32, e.unsettled), get(x.i32, e.pending))), [&] {
    LLVMValueRef now = get(x.i64, e.now);
    auto later = [&](LLVMValueRef time, uint64_t by) {
      return LLVMBuildICmp(B(), LLVMIntUGT, LLVMBuildSub(B(), time, now, ""), c64(by), "");
    };
    LLVMValueRef good = later(first, img.plan.delays.looks);
    for (const Task& t : tasks)
      if (t.delays) {
        LLVMValueRef time = get(x.i64, t.time), never = eq(time, c64(UINT64_MAX));
        good = And(good, Or(never, later(add(time, get(x.i64, t.clear)), img.plan.delays.reach)));
      }
    unless(good, quit);
    known(quit);
    e.leave = [&](uint32_t) {
      return quit;
    };
    g.xp = &e;
    g.settleExpress(0, {}, runDirty);
    e.leave = nullptr;
    set(sweepQueued, i32(0));
  });
  set(passed, i32(0));
}

}  // namespace vams::be::digital
