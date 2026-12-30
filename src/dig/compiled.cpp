// The functions generated code calls (`vd_*`, extern "C"; their declarations in the code
// generator: src/backend/digital_codegen.cpp). Each is the kernel doing what `step` does
// for the instruction the generated code compiled the rest of.
#include <cmath>
#include <utility>

#include "vams/dig/kernel.h"

using namespace vams;
using namespace vams::dig;

namespace vams::dig {
template <uint64_t Layout>
const char ProgramAbi<Layout>::tag = 1;
template struct ProgramAbi<programLayout()>;
}  // namespace vams::dig

extern "C" {

// The instruction at th->pc, interpreted (Kernel::step). 1: go on at th->code/th->pc.
int32_t vd_step(vd_hot* h, Thread* th) {
  h->kernel->endQuiet();
  return h->kernel->step(*th, th->tid) ? 1 : 0;
}
// The head (th->pc) of a loop that only drives a clock (Plan::Clock). 1: the thread waits,
// cycles later (Kernel::clockWindow).
int32_t vd_window(vd_hot* h, Thread* th) {
  return h->kernel->cycle.active && h->kernel->clockWindow(*th, th->code) ? 1 : 0;
}
// A task that prints at once, with the values of its arguments `given` (Kernel::Given).
void vd_show(vd_hot* h, uint32_t code, uint32_t pc, uint64_t given, const uint64_t* values) {
  if (h->kernel->cycle.told) return;  // (it has been: Kernel::step)
  h->kernel->given_ = {given, values};
  h->kernel->displayTask(h->kernel->codes[code].ins[pc]);
}
// ... in a loop that has the kernels in it: the time is `now`.
void vd_show_at(vd_hot* h, uint32_t code, uint32_t pc, uint64_t given, const uint64_t* values, uint64_t now) {
  const uint64_t was = std::exchange(h->kernel->now, now);
  vd_show(h, code, pc, given, values);
  h->kernel->now = was;
}
// A cell the components may be ahead of is about to be read (vd_hot::lazy).
void vd_touch(vd_hot* h, uint32_t obj, uint64_t elem) {
  h->kernel->touch(obj, static_cast<uint32_t>(elem));
}
// The head of a `repeat`: 1 while there is another turn to do (Kernel::step, SOp::RepeatTest).
int32_t vd_repeat(vd_hot*, Thread* th) {
  if (!th->loops.empty() && th->loops.back() > 0) {
    --th->loops.back();
    return 1;
  }
  if (!th->loops.empty()) th->loops.pop_back();
  return 0;
}
// `repeat (n)`: Kernel::step, SOp::RepeatBegin, its count evaluated.
void vd_repeat_begin(vd_hot*, Thread* th, uint64_t a, uint64_t b) {
  th->loops.push_back(b || static_cast<int64_t>(a) < 0 ? 0 : static_cast<int64_t>(a));
}
// Kernel::loopEnter: null while the loop must go on statement by statement.
vd_loop* vd_loop_enter(vd_hot* h, const uint32_t* objs, uint32_t inputs, uint32_t count) {
  Kernel& k = *h->kernel;
  return k.quiet_ && k.cycle.hide ? k.loopEnter(objs, inputs, count) : nullptr;
}
// The end of a time step of such a loop, if vd_loop::dumps. What the loop has written is in vals; `moved`: a kernel or the
// logic may have run in this step.
void vd_dump(vd_hot* h, uint64_t now, uint32_t moved) {
  Kernel& k = *h->kernel;
  const uint64_t was = std::exchange(k.now, now);
  k.cycle.epoch += moved != 0;
  k.dumpStep();
  k.now = was;
}
void vd_loop_leave(vd_hot* h) {
  h->kernel->loopLeave();
}
// The end of a body (a pc past its last instruction).
void vd_done(vd_hot*, Thread* th) {
  th->state = ThreadState::Done;
}

// An expression the compiler did not compile, at most 64 bits: its two planes.
void vd_eval(vd_hot* h, uint32_t expr, uint64_t* out) {
  LogicVec v = h->kernel->evalVec(expr);
  out[0] = v.width() ? v.a()[0] : 0;
  out[1] = v.width() ? v.b()[0] : 0;
}
double vd_eval_real(vd_hot* h, uint32_t expr) {
  return h->kernel->evalReal(expr);
}
// The truth of a condition (9.4): 1 only for a known nonzero value.
uint32_t vd_cond(vd_hot* h, uint32_t expr) {
  return h->kernel->evalCond(expr) == Bit::One ? 1 : 0;
}

// lval = value
void vd_assign_bits(vd_hot* h, uint32_t lval, uint64_t a, uint64_t b, uint32_t width) {
  Value v;
  v.v = LogicVec(width);
  if (width) {
    v.v.a()[0] = a;
    v.v.b()[0] = b;
  }
  h->kernel->assign(lval, v);
}
void vd_assign_real(vd_hot* h, uint32_t lval, double r) {
  Value v;
  v.isReal = true;
  v.r = r;
  h->kernel->assign(lval, v);
}
void vd_assign_expr(vd_hot* h, uint32_t lval, uint32_t expr) {
  Kernel& rt = *h->kernel;
  Value v = rt.eval(expr);
  rt.assign(lval, v);
}
// A whole non-automatic vector variable of at most 64 bits, written with a new value:
// the compiled code stored it, the kernel tells whoever waits on it.
void vd_changed(vd_hot* h, uint32_t obj) {
  h->kernel->changed(obj);
}
// Writes the generated code may not do itself: a variable held by assign/force exists.
uint32_t vd_overrides(vd_hot* h) {
  return h->kernel->objOverrides.empty() ? 0 : 1;
}

// lv::fromReal of at most 64 bits.
void vd_from_real(double r, uint32_t width, uint64_t* out) {
  LogicVec v = lv::fromReal(r, width);
  out[0] = v.a()[0];
  out[1] = v.b()[0];
}
// $time and $realtime in the unit of the executing statement's scope.
uint64_t vd_time(vd_hot* h) {
  return static_cast<uint64_t>(std::llround(h->kernel->scaledTime(h->curScope)));
}
double vd_realtime(vd_hot* h) {
  return h->kernel->scaledTime(h->curScope);
}
// #d (Kernel::step, SOp::Delay) of a compiled delay value: the thread waits; it resumes at nextPc.
void vd_delay(vd_hot* h, Thread* th, uint64_t a, uint64_t b, uint32_t width, uint32_t sgn, uint32_t scope,
              uint32_t nextPc) {
  Kernel& k = *h->kernel;
  LogicVec v(width);
  if (width) v.a()[0] = a, v.b()[0] = b;
  v.normalize();
  k.delayThread(*th, th->tid, k.vecDelayTicks(v, sgn != 0, scope), nextPc);
}
// #d of a constant number of ticks. 1: they have passed, the thread goes on at nextPc.
int32_t vd_wait(vd_hot* h, Thread* th, uint64_t ticks, uint32_t nextPc) {
  Kernel& k = *h->kernel;
  if (k.quietWait(ticks)) return 1;
  k.delayThread(*th, th->tid, ticks, nextPc);
  return 0;
}
void vd_delay_real(vd_hot* h, Thread* th, double amount, uint32_t scope, uint32_t nextPc) {
  Kernel& k = *h->kernel;
  k.delayThread(*th, th->tid, k.delayTicks(amount, scope), nextPc);
}
// lval <= value (Sim::step, SOp::AssignNB without a timing control).
static void nba(Kernel& rt, uint32_t lval, const LogicVec& bits, double real, uint64_t ticks = 0) {
  const LVal& l = rt.lvals[lval];
  if (l.op == LOp::Whole && l.index == kNone32 &&
      l.obj != kNone32) {  // a whole variable: one update, nothing to resolve
    const uint32_t obj = rt.rep(l.obj);
    if (l.isReal)
      rt.schedule(rt.now + ticks, Event::writeReal(obj, 0, real), sim::Region::Nba);
    else
      rt.scheduleWrite(rt.now + ticks, obj, 0, 0, bits.width() == l.width ? bits : lv::select(bits, 0, l.width),
                       sim::Region::Nba);
    return;
  }
  std::vector<Kernel::ResolvedLval> resolved;
  rt.resolveLval(lval, resolved);
  std::vector<Thread::NbaPart> parts;
  for (const Kernel::ResolvedLval& r : resolved)
    parts.push_back(Thread::NbaPart{r.obj, r.elem, r.lo, r.width, r.valid, r.isReal});
  rt.scheduleNba(parts, bits, real, rt.now + ticks);
}
void vd_nba_bits(vd_hot* h, uint32_t lval, uint64_t a, uint64_t b, uint32_t width, uint32_t sgn,
                 uint64_t ticks) {  // `lval <= #ticks value`
  Kernel& k = *h->kernel;
  const LVal& l = k.lvals[lval];
  LogicVec v(width);
  v.inlineA() = a, v.inlineB() = b;
  bool real =
      l.isReal || l.op == LOp::Concat || (l.obj != kNone32 && k.objects[k.rep(l.obj)].kind == elab::ObjKind::Real);
  if (!real && l.op == LOp::Whole && l.index == kNone32 && l.obj != kNone32 && width == l.width)
    return k.scheduleWrite(k.now + ticks, k.rep(l.obj), 0, 0, v, sim::Region::Nba);
  nba(k, lval, v, real ? lv::toReal(v, sgn != 0) : 0.0, ticks);  // the real value only for a real target
}
void vd_nba_real(vd_hot* h, uint32_t lval, double r) {
  nba(*h->kernel, lval, lv::fromReal(r, h->kernel->lvals[lval].width), r);
}

// casez (flags 1) / casex (2) of two values of at most 64 bits (lv::caseMatch).
uint32_t vd_case_match(uint64_t xa, uint64_t xb, uint64_t ya, uint64_t yb, uint32_t flags) {
  LogicVec x(64), y(64);
  x.a()[0] = xa, x.b()[0] = xb, y.a()[0] = ya, y.b()[0] = yb;
  return lv::caseMatch(x, y, true, flags == 2) ? 1 : 0;
}

}  // extern "C"
