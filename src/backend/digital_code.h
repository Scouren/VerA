// Machine code for the text of a digital design (digital_codegen.cpp says how it looks): expressions, statements and
// bodies, for the parts of digital_code_*.cpp:
//   expr    which expressions are compiled, and their values on two planes of 64 bits
//   loops   a loop of a bench with the kernels in it (Express)
//   body    writes, statements, a body as a state machine, the function of an expression
#pragma once
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "digital_gen.h"
#include "llvm_unit.h"
#include "vams/dig/canon.h"
#include "vams/dig/fuse.h"
#include "vams/dig/operands.h"
#include "vams/dig/step_order.h"

namespace vams::be::digital {

using dig::Canon;
using dig::EOp;
using dig::Expr;

struct Val {
  LLVMValueRef a, b;
};

// Where a LogicVec of at most 64 bits keeps its two planes (base/logic.h: inline words).
inline size_t planeOffset() {
  static const size_t off = [] {
    LogicVec v(64, 0x0123456789abcdefull);
    const unsigned char* p = reinterpret_cast<const unsigned char*>(&v);
    for (size_t o = 0; o + 8 <= sizeof v; o += 8) {
      uint64_t w;
      std::memcpy(&w, p + o, 8);
      if (w == 0x0123456789abcdefull) return o;
    }
    return size_t(8);
  }();
  return off;
}

struct Gen {
  Unit& x;
  const dig::Kernel& img;                  // the bound design: its expressions, instructions, storage slots
  LLVMValueRef h = nullptr, th = nullptr;  // the current function's parameters
  LLVMValueRef fn = nullptr;
  std::vector<int8_t> ok;  // per expression: compiled natively (1), not (0), unknown (-1)
  LLVMTypeRef fromRealTy, timeTy, realtimeTy, delayTy, delayRealTy, nbaBitsTy, nbaRealTy, showTy, showAtTy;
  LLVMValueRef fromRealFn, timeFn, realtimeFn, delayFn, delayRealFn, nbaBitsFn, nbaRealFn, showFn, showAtFn;
  LLVMTypeRef stepTy, windowTy, waitTy, repeatTy, touchTy, doneTy, evalTy, evalRealTy, condTy, assignBitsTy,
      assignRealTy, assignExprTy, changedTy, overridesTy, caseTy;
  LLVMValueRef stepFn, windowFn, waitFn, repeatFn, touchFn, doneFn, evalFn, evalRealFn, condFn, assignBitsFn,
      assignRealFn, assignExprFn, changedFn, overridesFn, caseFn;
  std::vector<uint8_t> staticCode;  // per code: a process the kernel runs without a thread (dig/plan.h): its event
                                    // control is the end of a run
  uint32_t steppedOps[32] = {};
  uint32_t compiledCodes = 0, compiledInstrs = 0, steppedInstrs = 0, compiledExprs = 0, evaluatedExprs = 0;

  Gen(Unit& u, const dig::Kernel& k) : x(u), img(k), ok(k.exprs.size(), -1) {
    vt = x.i64;
    staticCode.assign(k.codes.size(), 0);
    if (k.plan.on)
      for (uint32_t i = 0; i < k.processes.size(); ++i)
        staticCode[k.processes[i].first] = k.plan.mode[i] != dig::Plan::Mode::Thread;
    for (const dig::Code& c : k.codes)
      for (const dig::Instr& in : c.ins)
        dumps = dumps || (in.op == dig::SOp::SysTask && in.a == static_cast<uint32_t>(elab::Sys::Dumpvars));
    auto decl = [&](const char* name, LLVMTypeRef ret, std::initializer_list<LLVMTypeRef> params, LLVMTypeRef& ty) {
      std::vector<LLVMTypeRef> p(params);
      ty = LLVMFunctionType(ret, p.data(), static_cast<unsigned>(p.size()), 0);
      if (LLVMValueRef f = LLVMGetNamedFunction(x.mod, name)) return f;  // a second generator in the same module
      LLVMValueRef f = LLVMAddFunction(x.mod, name, ty);
      x.attr(f, LLVMAttributeFunctionIndex, "nounwind");
      return f;
    };
    stepFn = decl("vd_step", x.i32, {x.ptr, x.ptr}, stepTy);
    touchFn = decl("vd_touch", x.voidTy, {x.ptr, x.i32, x.i64}, touchTy);
    windowFn = decl("vd_window", x.i32, {x.ptr, x.ptr}, windowTy);
    repeatFn = decl("vd_repeat", x.i32, {x.ptr, x.ptr}, repeatTy);
    waitFn = decl("vd_wait", x.i32, {x.ptr, x.ptr, x.i64, x.i32}, waitTy);
    doneFn = decl("vd_done", x.voidTy, {x.ptr, x.ptr}, doneTy);
    evalFn = decl("vd_eval", x.voidTy, {x.ptr, x.i32, x.ptr}, evalTy);
    evalRealFn = decl("vd_eval_real", x.f64, {x.ptr, x.i32}, evalRealTy);
    condFn = decl("vd_cond", x.i32, {x.ptr, x.i32}, condTy);
    assignBitsFn = decl("vd_assign_bits", x.voidTy, {x.ptr, x.i32, x.i64, x.i64, x.i32}, assignBitsTy);
    assignRealFn = decl("vd_assign_real", x.voidTy, {x.ptr, x.i32, x.f64}, assignRealTy);
    assignExprFn = decl("vd_assign_expr", x.voidTy, {x.ptr, x.i32, x.i32}, assignExprTy);
    changedFn = decl("vd_changed", x.voidTy, {x.ptr, x.i32}, changedTy);
    overridesFn = decl("vd_overrides", x.i32, {x.ptr}, overridesTy);
    caseFn = decl("vd_case_match", x.i32, {x.i64, x.i64, x.i64, x.i64, x.i32}, caseTy);
    fromRealFn = decl("vd_from_real", x.voidTy, {x.f64, x.i32, x.ptr}, fromRealTy);
    timeFn = decl("vd_time", x.i64, {x.ptr}, timeTy);
    realtimeFn = decl("vd_realtime", x.f64, {x.ptr}, realtimeTy);
    delayFn = decl("vd_delay", x.voidTy, {x.ptr, x.ptr, x.i64, x.i64, x.i32, x.i32, x.i32, x.i32}, delayTy);
    delayRealFn = decl("vd_delay_real", x.voidTy, {x.ptr, x.ptr, x.f64, x.i32, x.i32}, delayRealTy);
    nbaBitsFn = decl("vd_nba_bits", x.voidTy, {x.ptr, x.i32, x.i64, x.i64, x.i32, x.i32, x.i64}, nbaBitsTy);
    showFn = decl("vd_show", x.voidTy, {x.ptr, x.i32, x.i32, x.i64, x.ptr}, showTy);
    showAtFn = decl("vd_show_at", x.voidTy, {x.ptr, x.i32, x.i32, x.i64, x.ptr, x.i64}, showAtTy);
    nbaRealFn = decl("vd_nba_real", x.voidTy, {x.ptr, x.i32, x.f64}, nbaRealTy);
  }

  LLVMBuilderRef B() const { return x.b; }
  LLVMValueRef c64(uint64_t v) const { return LLVMConstInt(x.i64, v, 0); }
  // Values: one i64 (a process of one instance), or one per lane (the two-state batch, lanes
  // = instances: digital_batch). cv is a value constant of that type; c64 stays an address.
  unsigned lanes = 0;
  LLVMTypeRef vt = nullptr;
  LLVMValueRef cv(uint64_t v) const;
  // The batch: an object's state word, or kNone32 when the batch cannot hold it.
  std::function<uint32_t(uint32_t)> batchWord;
  std::function<Val(uint32_t)> batchLoad;
  static uint64_t maskOf(uint32_t w) { return w >= 64 ? ~uint64_t(0) : (uint64_t(1) << w) - 1; }
  LLVMValueRef at(LLVMValueRef base, size_t off) const;
  LLVMValueRef hotField(size_t off) const { return at(h, off); }
  LLVMBasicBlockRef block(const char* name) const { return LLVMAppendBasicBlockInContext(x.c, fn, name); }

  uint32_t rep(uint32_t obj) const { return img.rep(obj); }

  // A function shared by several bodies: ids come from its table (Canon::table), else constants.
  const Canon* rel = nullptr;
  LLVMValueRef tab = nullptr;
  LLVMValueRef relLoad(uint32_t index);
  LLVMValueRef idOf(const Canon::Names& m, size_t base, uint32_t id);
  LLVMValueRef objId(uint32_t o) { return idOf(rel ? rel->objN : noIds, rel ? rel->objs.size() : 0, o); }
  LLVMValueRef lvalId(uint32_t l) { return idOf(rel ? rel->lvalN : noIds, rel ? 2 * rel->objs.size() : 0, l); }
  LLVMValueRef exprId(uint32_t e);
  LLVMValueRef scopeId(uint32_t sc);
  // The byte offset of an object's first cell (sizeof(LogicVec) or 8 per slot) plus `extra`.
  LLVMValueRef slotBytes(uint32_t o, size_t cell, size_t extra);
  LLVMValueRef cellAt(LLVMValueRef base, uint32_t o, size_t cell, size_t extra);
  Canon::Names noIds;

  // ---- which expressions are compiled ----
  bool narrow(uint32_t id) const;
  bool compiled(uint32_t id);
  bool decide(uint32_t id);

  // `$random` and `$random(seed)`, where code that evaluates every operand once, the parts of a
  // concatenation in their order, draws the numbers that the kernel would: expression -> the
  // variable of the seed, or kNone32.
  std::map<uint32_t, uint32_t> draws;
  void findDraws();
  bool scanDraws(uint32_t id, std::map<uint32_t, uint32_t>& here) const;
  // The draw itself in an express loop: vams::dist::random.
  LLVMValueRef drawn(uint32_t seedObj);
  // An index (evalInt / evalIndex): a compiled vector whose value fits a signed 64-bit integer.
  bool indexCompiled(uint32_t id);
  // A condition (evalCond): a compiled vector or real.
  bool condCompiled(uint32_t id) { return img.exprs[id].isReal() ? realCompiled(id) : compiled(id); }
  std::vector<int8_t> rok;
  bool realCompiled(uint32_t id);

  // In a body the components do not run: what they or the sweep compute is brought up to date
  // before it is read (Kernel::touch), and what the sweep reads is written by the kernel.
  const std::vector<uint8_t>* derived = nullptr;
  bool inBody = false;
  void touch(uint32_t o, LLVMValueRef elem);
  // ---- loops with the kernels in them ----
  // A loop of a bench's thread is written a second time, for when the thread is all there is and
  // every component is in its kernel (Kernel::loopEnter): a delay runs the kernels of the
  // edges before it, and a net or a variable of the design is read where the components have
  // it, or computed from there; the variables the loop writes are values from one statement
  // to the next. What it cannot do (an x that reaches an input, a statement of another kind,
  // an event of somebody else in the way) it leaves to the ordinary body, at that statement.
  const CycleTables* cycles = nullptr;
  struct Express {
    uint32_t code = 0, first = 0, last = 0;  // the statements it has
    struct Var {
      LLVMValueRef a = nullptr, b = nullptr;    // allocas: the thread's value (in vals when the loop is left)
      LLVMValueRef sa = nullptr, sb = nullptr;  // of an input: the value the logic goes by
      uint32_t input = kNone32;
    };
    std::map<uint32_t, Var> vars;
    std::vector<uint32_t> objs;      // vd_loop::objs
    uint32_t inputs = 0, fires = 0;  // fires: the groups it can wake
    LLVMValueRef e = nullptr, state = nullptr, uniforms = nullptr, until = nullptr;
    LLVMValueRef now = nullptr, count = nullptr, steps = nullptr, pending = nullptr, unsettled = nullptr,
                 netFirst = nullptr;  // allocas
    LLVMValueRef looked =
        nullptr;  // alloca: the inputs written since the kernels last looked at them (CycleComponent::wake)
    uint32_t clockInputs = 0;  // the inputs that clocks made of nets hang on
    std::vector<LLVMValueRef>
        viewed;  // per component an alloca: for each of its views the tile it was last run for since the state changed, + 1
    std::vector<LLVMBasicBlockRef> bb, out;              // per statement: its block; the way out to the body before it
    uint32_t at = 0;                                     // the statement being generated
    std::function<LLVMBasicBlockRef(uint32_t)> leave;    // digital_fuse.h: in place of leaveAt ...
    std::function<void(uint32_t, Val, uint32_t)> write;  // ... and writeExpress
  };
  Express* xp = nullptr;
  bool settledReads = false;                    // the logic reads: the inputs as they were when it settled
  std::vector<std::vector<uint32_t>> netUnits;  // per object: the units of the sweep that drive it
  std::set<uint32_t> apart;                     // arrays whose elements do not lie alike (canRead)
  std::map<std::pair<uint32_t, uint32_t>, int>
      readable;  // (object, element or kNone32) -> 1 yes, 0 no, 2 being looked at

  bool isDerived(uint32_t o) const { return derived && !derived->empty() && ((*derived)[o] & 1); }
  // Whether an express loop can read the cell (elem kNone32: any, by a variable index).
  bool canRead(uint32_t o, uint32_t elem);
  template <class Fn>
  void eachTarget(uint32_t lval, Fn&& f) const {
    const dig::LVal& l = img.lvals[lval];
    if (l.op != dig::LOp::Concat) {
      if (l.obj != kNone32) f(rep(l.obj));
      return;
    }
    for (uint32_t i = 0; i < img.extra[l.a]; ++i) eachTarget(img.extra[l.a + 1 + i], f);
  }
  bool drives(uint32_t u, uint32_t o, uint32_t elem) const;
  bool canExpress(uint32_t id);
  // The variables an expression draws from.
  template <class Fn>
  void eachSeed(uint32_t id, Fn&& f) const {
    if (draws.empty()) return;
    dig::eachRead(
        img, id, [](uint32_t, uint32_t) {},
        [&](const Expr& e) {
          auto it = e.op == EOp::SysCall ? draws.find(static_cast<uint32_t>(&e - img.exprs.data())) : draws.end();
          if (it != draws.end() && it->second != kNone32) f(it->second);
        });
  }
  bool canWrite(const dig::LVal& l) const;
  bool fused = false;   // the threads are one function: no loops of their own
  bool fusing = false;  // digital_fuse.h: the processes of Plan::exact are in the function too
  bool canWrite(uint32_t o) const;
  bool canDo(uint32_t code, uint32_t pc);
  uint64_t reach() const;
  // The outermost loops of a thread that wait and can be expressed, as [first, last] statements.
  std::vector<Express> findExpress(uint32_t code);

  LLVMValueRef slotOf(LLVMTypeRef ty, const char* name);
  LLVMValueRef get(LLVMTypeRef ty, LLVMValueRef p) { return LLVMBuildLoad2(B(), ty, p, ""); }
  void set(LLVMValueRef p, LLVMValueRef v) { LLVMBuildStore(B(), v, p); }
  // The element that a list of index expressions names, 0 if there is none, and whether there is one.
  std::pair<LLVMValueRef, LLVMValueRef> element(uint32_t o, uint32_t list);
  LLVMValueRef elementCell(uint32_t o, LLVMValueRef elem);
  LLVMValueRef cellOf(uint32_t o);
  // The blocks and variables of an express loop, and the way into it (the builder is lost).
  void openExpress(Express& e);
  // In the body, before a loop's head: into the express loop if it may run now.
  void tryExpress(Express& e, uint32_t pc);
  void forgetViews(Express& e);
  LLVMValueRef viewMark(LLVMValueRef marks, uint32_t view);
  std::map<std::pair<uint32_t, uint32_t>, LLVMValueRef> lookFns;
  LLVMValueRef lookFunction(uint32_t comp, uint32_t view);  // a view behind those that it needs (CycleComponent::needs)
  // The block that leaves the express loop for the body's statement `pc`.
  LLVMBasicBlockRef leaveAt(uint32_t pc, const std::vector<LLVMBasicBlockRef>& back);
  // Goes on only where `good`; else out of the loop, to do statement `pc` in the body.
  void unless(LLVMValueRef good, uint32_t pc, const std::vector<LLVMBasicBlockRef>& back);
  void writeExpress(uint32_t o, Val v, uint32_t vw, uint32_t pc,
                    const std::vector<LLVMBasicBlockRef>* back);  // back: null where e.write does it
  // The inputs as they are now, for the logic (net) or for what the processes read themselves.
  void takeInputs(Express& e, bool net, uint32_t which = ~0u);  // which: inputs, a bit each
  uint64_t untilClock(uint32_t code, uint32_t pc) const;
  uint32_t rootInputs(const Express& e, uint8_t is) const;  // ... those of this kind (Plan::Delays::Root)
  // runDirty: who runs the threads has given the woken groups their inputs; since then (this is not 0) they have changed.
  void settleExpress(uint32_t pc, const std::vector<LLVMBasicBlockRef>& back, LLVMValueRef runDirty = nullptr);
  struct ExpressStep;
  // `#ticks`: what the thread has woken since it last waited runs, then time passes.
  void waitExpress(uint64_t ticks, uint32_t pc, const std::vector<LLVMBasicBlockRef>& back);
  void storeExpress(Express& e);
  bool dumps = false;  // the design has a $dumpvars
  void showDump(Express& e, LLVMValueRef moved);
  void viewExpress(const CyclePlace& p, LLVMValueRef tile);
  Val loadPlace(const CyclePlace& p, LLVMValueRef offset, LLVMValueRef shift);
  // A cell of the design in an express loop.
  Val readExpress(uint32_t o, uint32_t elem);
  Val readExpress(uint32_t o, LLVMValueRef elem);  // elem: in range

  // ---- values ----
  Val load(uint32_t obj);
  LLVMValueRef sext(LLVMValueRef v, uint32_t w);
  LLVMValueRef sel(LLVMValueRef c, LLVMValueRef t, LLVMValueRef f) { return LLVMBuildSelect(B(), c, t, f, ""); }
  LLVMValueRef ne0(LLVMValueRef v) { return LLVMBuildICmp(B(), LLVMIntNE, v, cv(0), ""); }
  LLVMValueRef eq0(LLVMValueRef v) { return LLVMBuildICmp(B(), LLVMIntEQ, v, cv(0), ""); }
  LLVMValueRef And(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildAnd(B(), p, q, ""); }
  LLVMValueRef Or(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildOr(B(), p, q, ""); }
  LLVMValueRef Xor(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildXor(B(), p, q, ""); }
  LLVMValueRef Not(LLVMValueRef p) { return LLVMBuildNot(B(), p, ""); }
  LLVMValueRef zext(LLVMValueRef i1v) { return LLVMBuildZExt(B(), i1v, vt, ""); }

  // A one-bit result from (is one, is zero); neither: x.
  Val bit3(LLVMValueRef one, LLVMValueRef zero);
  // lv::truth (redOr): one when a bit is a known 1, zero when every bit is a known 0.
  void truth(Val v, LLVMValueRef& one, LLVMValueRef& zero);
  // The truth of a vector or real operand (ExprEval::evalCond): (is one, is zero).
  void truthOf(uint32_t id, LLVMValueRef& one, LLVMValueRef& zero);
  // lv::toReal of a value of width w.
  LLVMValueRef toReal(Val v, uint32_t w, bool sgn);
  // lv::select(v, off, w) of a value of width wb: bits outside it are x.
  Val select(Val v, LLVMValueRef off, uint32_t w, uint32_t wb);
  // An index as ExprEval::evalInt reads it: its value, and whether it is known.
  LLVMValueRef index(uint32_t id, LLVMValueRef& known);
  LLVMValueRef alloca2();  // two words in the entry block
  Val allX(uint32_t w) { return Val{cv(maskOf(w)), cv(maskOf(w))}; }
  Val arith(LLVMValueRef unk, LLVMValueRef r, uint32_t w);

  Val ex(uint32_t id);

  // A real expression: compiled, or the kernel's ExprEval::evalReal.
  LLVMValueRef rex(uint32_t id);

  // The kernel evaluates it (ExprEval over the same storage).
  Val fallback(uint32_t id);

  // The truth of a condition (9.4): known nonzero.
  LLVMValueRef cond(uint32_t id);

  // ---- writes ----
  // A whole vector variable of at most 64 bits in static storage: the compiled code writes
  // it (Rt::writeBits), unless an assign or force may hold something.
  bool directTarget(const dig::LVal& l) const;
  bool quietPart(const dig::LVal& l, int64_t& lo) const;  // bits of such a one, at a place known here
  void storePart(uint32_t o, uint32_t lo, uint32_t w, Val v);
  void storeWhole(const dig::LVal& l, Val v, uint32_t vw, uint32_t lval);

  // ---- bodies ----
  LLVMValueRef caseHit(uint8_t kind, Val s,
                       Val v);  // lv::caseMatch: casex (2) ignores x and z bits of either side, casez (1) z bits
  void storePc(uint32_t pc) { LLVMBuildStore(B(), x.ci32(pc), at(th, offsetof(dig::Thread, pc))); }
  void ret(int32_t v) { LLVMBuildRet(B(), x.ci32(static_cast<uint32_t>(v))); }
  void count();
  void setScope(uint32_t scope);
  LLVMValueRef overBudget();
  // After an instruction that went on to `pc` (Sim::step returned true; `checkFinished`:
  // it returned !finished; `back`: to an earlier statement): stop when the run is over, report a runaway, else go on.
  void cont(uint32_t pc, LLVMBasicBlockRef target, bool checkFinished, bool back);
  // $display, $write and their kin: whether the code can evaluate those of its arguments (bit i of `given`: the i-th) that
  // the kernel cannot, which knows no variables in a loop that has the kernels in it; and the code that does so.
  bool canPrint(const dig::Instr& in, bool inLoop, uint64_t& given);
  void print(uint32_t code, uint32_t pc, uint64_t given);
  // Whether evaluating it can end the run: a function it calls, or an error at run time.
  bool mayFinish(uint32_t id) const;
  std::map<uint32_t, std::set<uint32_t>> comesBack;  // per code: where the fused benches leave it (digital_fuse.h)

  const std::vector<LLVMBasicBlockRef>* xpBack = nullptr;  // the body's statements, for an express loop to leave to
  bool clocks = false;  // the program has components, whose cycles a clock's thread can run (Kernel::clockWindow)
  bool clockHead(uint32_t code, uint32_t pc) const;
  LLVMValueRef relData = nullptr, relCode = nullptr, relExpr = nullptr;  // the tables of shared functions
  LLVMValueRef body(uint32_t k, const Canon* shared = nullptr);

  // A narrow expression the kernel evaluates on its own: `void vd_x_<id>(vd_hot*, uint64_t out[2])`.
  LLVMValueRef exprFn(uint32_t id, const Canon* shared = nullptr);
};

}  // namespace vams::be::digital
