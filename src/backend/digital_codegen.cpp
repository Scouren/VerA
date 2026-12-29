// Machine code for a compiled digital design (runtime/vams_dig.h describes the run time).
//
// Every body (a process, a task, a function) becomes `int32 vd_code_<k>(vd_hot*, Thread*)`:
// a state machine with one block per instruction of the reference simulator's code
// (src/run/digital_sim.h, SOp), entered through a switch on Thread::pc, so a suspended
// process resumes where it stopped with nothing else to restore (its live values are in
// storage and in the thread's own stacks, which the kernel keeps). Jumps, conditional
// jumps and blocking assignments are compiled; the other instructions (timing controls,
// task calls, system tasks, fork, disable, ...) call `vd_step`, the kernel's instruction
// interpreter, which keeps them one implementation with `vamsc --run`.
//
// Expressions of at most 64 bits are compiled on two 64-bit planes per value (base/logic.h:
// a = value, b = unknown), every operator exactly as lv:: computes it: a value with no x or
// z bit costs one test more than two-state code. What is not compiled (wider values, reals,
// function calls and system functions, memories, automatic variables) is evaluated by the
// kernel (`vd_eval`): the reference simulator's ExprEval over the same storage.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <bit>
#include <functional>
#include <format>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>

#include "digital_gen.h"
#include "llvm_unit.h"
#include "vams/dig/canon.h"
#include "vams/dig/fuse.h"
#include "vams/dig/operands.h"
#include "vams/dig/step_order.h"

namespace vams::be {
namespace {

using dig::Canon;
using dig::EOp;
using dig::Expr;

struct Val {
  LLVMValueRef a, b;
};

// Where a LogicVec of at most 64 bits keeps its two planes (base/logic.h: inline words).
size_t planeOffset() {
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
  LLVMTypeRef fromRealTy, timeTy, realtimeTy, delayTy, delayRealTy, nbaBitsTy, nbaRealTy;
  LLVMValueRef fromRealFn, timeFn, realtimeFn, delayFn, delayRealFn, nbaBitsFn, nbaRealFn;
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
    nbaRealFn = decl("vd_nba_real", x.voidTy, {x.ptr, x.i32, x.f64}, nbaRealTy);
  }

  LLVMBuilderRef B() const { return x.b; }
  LLVMValueRef c64(uint64_t v) const { return LLVMConstInt(x.i64, v, 0); }
  // Values: one i64 (a process of one instance), or one per lane (the two-state batch, lanes
  // = instances: digital_batch). cv is a value constant of that type; c64 stays an address.
  unsigned lanes = 0;
  LLVMTypeRef vt = nullptr;
  LLVMValueRef cv(uint64_t v) const {
    if (!lanes) return c64(v);
    std::vector<LLVMValueRef> e(lanes, c64(v));
    return LLVMConstVector(e.data(), lanes);
  }
  // The batch: an object's state word, or kNone32 when the batch cannot hold it.
  std::function<uint32_t(uint32_t)> batchWord;
  std::function<Val(uint32_t)> batchLoad;
  static uint64_t maskOf(uint32_t w) { return w >= 64 ? ~uint64_t(0) : (uint64_t(1) << w) - 1; }
  LLVMValueRef at(LLVMValueRef base, size_t off) const {
    LLVMValueRef idx = c64(off);
    return LLVMBuildGEP2(B(), x.i8, base, &idx, 1, "");
  }
  LLVMValueRef hotField(size_t off) const { return at(h, off); }
  LLVMBasicBlockRef block(const char* name) const { return LLVMAppendBasicBlockInContext(x.c, fn, name); }

  uint32_t rep(uint32_t obj) const { return img.rep(obj); }

  // A function shared by several bodies: ids come from its table (Canon::table), else constants.
  const Canon* rel = nullptr;
  LLVMValueRef tab = nullptr;
  LLVMValueRef relLoad(uint32_t index) {
    LLVMValueRef idx = c64(index);
    return LLVMBuildLoad2(B(), x.i32, LLVMBuildGEP2(B(), x.i32, tab, &idx, 1, ""), "");
  }
  LLVMValueRef idOf(const Canon::Names& m, size_t base, uint32_t id) {
    if (!rel) return x.ci32(id);
    const uint32_t* n = m.find(id);
    if (!n) {
      std::fprintf(stderr, "vamsc: internal error: digital codegen: an id outside the shared body's table\n");
      std::abort();
    }
    return relLoad(static_cast<uint32_t>(base + *n));
  }
  LLVMValueRef objId(uint32_t o) { return idOf(rel ? rel->objN : noIds, rel ? rel->objs.size() : 0, o); }
  LLVMValueRef lvalId(uint32_t l) { return idOf(rel ? rel->lvalN : noIds, rel ? 2 * rel->objs.size() : 0, l); }
  LLVMValueRef exprId(uint32_t e) {
    return idOf(rel ? rel->exprN : noIds, rel ? 2 * rel->objs.size() + rel->lvals.size() : 0, e);
  }
  LLVMValueRef scopeId(uint32_t sc) {
    return idOf(rel ? rel->scopeN : noIds, rel ? 2 * rel->objs.size() + rel->lvals.size() + rel->exprs.size() : 0, sc);
  }
  // The byte offset of an object's first cell (sizeof(LogicVec) or 8 per slot) plus `extra`.
  LLVMValueRef slotBytes(uint32_t o, size_t cell, size_t extra) {
    if (!rel) return c64(size_t(img.objRt[o].slot) * cell + extra);
    LLVMValueRef sl = LLVMBuildZExt(B(), idOf(rel->objN, 0, o), x.i64, "");
    return LLVMBuildAdd(B(), LLVMBuildMul(B(), sl, c64(cell), ""), c64(extra), "");
  }
  LLVMValueRef cellAt(LLVMValueRef base, uint32_t o, size_t cell, size_t extra) {
    LLVMValueRef off = slotBytes(o, cell, extra);
    return LLVMBuildGEP2(B(), x.i8, base, &off, 1, "");
  }
  Canon::Names noIds;

  // ---- which expressions are compiled ----
  bool narrow(uint32_t id) const {
    const Expr& e = img.exprs[id];
    return !e.isReal() && e.width >= 1 && e.width <= 64;
  }
  bool compiled(uint32_t id) {
    if (ok[id] >= 0) return ok[id];
    ok[id] = 0;
    bool r = decide(id);
    ok[id] = r;
    return r;
  }
  bool decide(uint32_t id) {
    const Expr& e = img.exprs[id];
    if (!narrow(id)) return false;
    if (lanes) {  // the batch: no storage but its state words, no call into the kernel, no reals
      switch (e.op) {
        case EOp::Read: return batchWord(rep(e.a)) != kNone32 && img.objects[rep(e.a)].width == e.width;
        case EOp::ReadElem:
        case EOp::ToVec: return false;
        case EOp::SysCall:
          if (static_cast<dig::Sys>(e.a) != dig::Sys::Signed && static_cast<dig::Sys>(e.a) != dig::Sys::Unsigned)
            return false;
          break;
        case EOp::Lt:
        case EOp::Le:
        case EOp::Gt:
        case EOp::Ge:
        case EOp::Eq:
        case EOp::Ne:
        case EOp::CaseEq:
        case EOp::CaseNe:
          if (e.c == 2) return false;
          break;
        default: break;
      }
    }
    auto same = [&](uint32_t c) {
      return compiled(c) && img.exprs[c].width == e.width;
    };
    switch (e.op) {
      case EOp::Const: return img.consts[e.a].width() == e.width;
      case EOp::Read: {
        uint32_t o = rep(e.a);
        const elab::Decl& d = img.objects[o];
        return !d.isAuto && d.kind != elab::ObjKind::Real && img.objRt[o].slot != kNone32 && d.width == e.width;
      }
      case EOp::Resize: return compiled(e.a);
      case EOp::BitNot:
      case EOp::Neg: return same(e.a);
      case EOp::Add:
      case EOp::Sub:
      case EOp::Mul:
      case EOp::BitAnd:
      case EOp::BitOr:
      case EOp::BitXor:
      case EOp::BitXnor:
      case EOp::Div:
      case EOp::Mod: return same(e.a) && same(e.b);
      case EOp::Lt:
      case EOp::Le:
      case EOp::Gt:
      case EOp::Ge:
      case EOp::Eq:
      case EOp::Ne:
      case EOp::CaseEq:
      case EOp::CaseNe:
        if (e.c == 2)
          return e.width == 1 && e.op != EOp::CaseEq && e.op != EOp::CaseNe && realCompiled(e.a) && realCompiled(e.b);
        return e.width == 1 && compiled(e.a) && compiled(e.b) && img.exprs[e.a].width == img.exprs[e.b].width;
      case EOp::LogNot: return e.width == 1 && condCompiled(e.a);
      case EOp::RedAnd:
      case EOp::RedNand:
      case EOp::RedOr:
      case EOp::RedNor:
      case EOp::RedXor:
      case EOp::RedXnor: return e.width == 1 && compiled(e.a);
      case EOp::LogAnd:
      case EOp::LogOr: return e.width == 1 && condCompiled(e.a) && condCompiled(e.b);
      case EOp::Cond: return condCompiled(e.a) && same(e.b) && same(e.c);
      case EOp::ReadElem: {
        uint32_t o = rep(e.a);
        const elab::Decl& d = img.objects[o];
        if (d.isAuto || d.kind == elab::ObjKind::Real || img.objRt[o].slot == kNone32 || d.width != e.width)
          return false;
        uint32_t n = img.extra[e.b];
        if (n != d.dims.size()) return false;
        for (uint32_t k = 0; k < n; ++k)
          if (!indexCompiled(img.extra[e.b + 1 + k])) return false;
        return true;
      }
      case EOp::IdxPartSel: return compiled(e.a) && indexCompiled(e.b);
      case EOp::ToVec: return realCompiled(e.a);
      case EOp::SysCall: {
        auto sys = static_cast<dig::Sys>(e.a);
        uint32_t n = img.extra[e.b];
        if (sys == dig::Sys::Time) return e.width == 64 && !e.isSigned();
        if (sys == dig::Sys::Stime) return e.width == 32 && !e.isSigned();
        if ((sys == dig::Sys::Signed || sys == dig::Sys::Unsigned) && n == 1) {
          uint32_t a = img.extra[e.b + 1];
          return img.exprs[a].op != EOp::Empty && compiled(a);
        }
        return draws.count(id) != 0;
      }
      case EOp::Shl:
      case EOp::Shr:
      case EOp::AShl:
      case EOp::AShr: return same(e.a) && compiled(e.b);
      case EOp::PartSel: return compiled(e.a);
      case EOp::BitSel: {
        if (e.width != 1 || !compiled(e.a) || !compiled(e.b)) return false;
        const Expr& i = img.exprs[e.b];
        return i.isSigned() || i.width < 64;
      }
      case EOp::Concat: {
        uint32_t n = img.extra[e.a], total = 0;
        for (uint32_t k = 0; k < n; ++k) {
          uint32_t p = img.extra[e.a + 1 + k];
          if (!compiled(p)) return false;
          total += img.exprs[p].width;
        }
        return total == e.width;
      }
      case EOp::Resolve:
        for (uint32_t i = 0; i < img.extra[e.a]; ++i)
          if (const uint32_t p = img.extra[e.a + 1 + i]; img.exprs[p].op != EOp::Empty && !compiled(p)) return false;
        return true;
      case EOp::Repl: return compiled(e.b) && uint64_t(img.exprs[e.b].width) * e.a == e.width;
      default: return false;
    }
  }

  // `$random` and `$random(seed)`, where code that evaluates every operand once, the parts of a
  // concatenation in their order, draws the numbers that the kernel would: expression -> the
  // variable of the seed, or kNone32.
  std::map<uint32_t, uint32_t> draws;
  void findDraws() {
    bool some = false;
    for (const Expr& e : img.exprs)
      some = some || (e.op == EOp::SysCall && e.a == static_cast<uint32_t>(dig::Sys::Random));
    if (!some) return;
    for (uint32_t c = 0; c < img.codes.size(); ++c)
      for (const dig::Instr& in : img.codes[c].ins) {
        if (in.op != dig::SOp::Assign) continue;
        std::map<uint32_t, uint32_t> here;
        if (scanDraws(in.b, here)) draws.insert(here.begin(), here.end());
      }
  }
  bool scanDraws(uint32_t id, std::map<uint32_t, uint32_t>& here) const {
    const Expr& e = img.exprs[id];
    auto pair = [&](uint32_t p, uint32_t q) {  // C++ does not say which the kernel evaluates first: one draws, and the
                                               // other does not read its seed
      std::map<uint32_t, uint32_t> a, b;
      if (!scanDraws(p, a) || !scanDraws(q, b) || (!a.empty() && !b.empty())) return false;
      const uint32_t other = a.empty() ? p : q;
      for (const std::map<uint32_t, uint32_t>* m : {&a, &b})
        for (auto& [d1, seed] : *m) {
          bool reads = false;
          dig::eachRead(img, other, [&](uint32_t o, uint32_t) { reads = reads || o == seed; }, [](const Expr&) {});
          if (reads) return false;
          here[d1] = seed;
        }
      return true;
    };
    auto none = [&](uint32_t c) {
      std::map<uint32_t, uint32_t> m;
      return scanDraws(c, m) && m.empty();
    };
    switch (e.op) {
      case EOp::Const:
      case EOp::Read: return true;
      case EOp::Resize:
      case EOp::BitNot:
      case EOp::Neg:
      case EOp::LogNot:
      case EOp::PartSel:
      case EOp::RedAnd:
      case EOp::RedNand:
      case EOp::RedOr:
      case EOp::RedNor:
      case EOp::RedXor:
      case EOp::RedXnor: return scanDraws(e.a, here);
      case EOp::Repl: return scanDraws(e.b, here);
      case EOp::Add:
      case EOp::Sub:
      case EOp::Mul:
      case EOp::Div:
      case EOp::Mod:
      case EOp::BitAnd:
      case EOp::BitOr:
      case EOp::BitXor:
      case EOp::BitXnor:
      case EOp::Lt:
      case EOp::Le:
      case EOp::Gt:
      case EOp::Ge:
      case EOp::Eq:
      case EOp::Ne:
      case EOp::CaseEq:
      case EOp::CaseNe:
      case EOp::Shl:
      case EOp::Shr:
      case EOp::AShl:
      case EOp::AShr:
      case EOp::BitSel:
      case EOp::IdxPartSel: return pair(e.a, e.b);
      case EOp::Cond: return none(e.a) && none(e.b) && none(e.c);
      case EOp::LogAnd:
      case EOp::LogOr: return none(e.a) && none(e.b);
      case EOp::ReadElem:
        for (uint32_t i = 0; i < img.extra[e.b]; ++i)
          if (!none(img.extra[e.b + 1 + i])) return false;
        return true;
      case EOp::Resolve:
        for (uint32_t i = 0; i < img.extra[e.a]; ++i)
          if (!none(img.extra[e.a + 1 + i])) return false;
        return true;
      case EOp::Concat:
        for (uint32_t i = 0; i < img.extra[e.a]; ++i) {
          std::map<uint32_t, uint32_t> m;
          if (!scanDraws(img.extra[e.a + 1 + i], m)) return false;
          for (auto& [d1, seed] : here)
            dig::eachRead(
                img, img.extra[e.a + 1 + i],
                [&, s = seed](uint32_t o, uint32_t) {
                  if (o == s) m[kNone32] = 0;
                },
                [](const Expr&) {});
          if (m.count(kNone32)) return false;  // (a seed drawn from twice: left to the kernel)
          here.insert(m.begin(), m.end());
        }
        return true;
      case EOp::SysCall: {
        const auto sys = static_cast<dig::Sys>(e.a);
        const uint32_t n = img.extra[e.b];
        if (sys == dig::Sys::Signed || sys == dig::Sys::Unsigned) return n == 1 && scanDraws(img.extra[e.b + 1], here);
        if (sys != dig::Sys::Random) return sys == dig::Sys::Time || sys == dig::Sys::Stime;
        if (e.width != 32 || n > 1) return false;
        uint32_t seed = kNone32;
        if (n == 1 && img.exprs[img.extra[e.b + 1]].op != EOp::Empty) {
          const Expr& s = img.exprs[img.extra[e.b + 1]];
          if (s.op != EOp::Read || s.width != 32) return false;
          seed = rep(s.a);
        }
        here[id] = seed;
        return true;
      }
      default: return false;
    }
  }
  // The draw itself in an express loop: vams::dist::random.
  LLVMValueRef drawn(uint32_t seedObj) {
    LLVMValueRef hidden =
        seedObj == kNone32 ? get(x.ptr, at(get(x.ptr, xp->e), offsetof(dig::vd_loop, seed))) : nullptr;
    LLVMValueRef s = hidden ? get(x.i32, hidden) : LLVMBuildTrunc(B(), get(x.i64, xp->vars.at(seedObj).a), x.i32, "");
    s = sel(LLVMBuildICmp(B(), LLVMIntEQ, s, x.ci32(0), ""), x.ci32(259341593), s);
    s = LLVMBuildAdd(B(), LLVMBuildMul(B(), s, x.ci32(69069), ""), x.ci32(1), "");
    if (hidden)
      set(hidden, s);
    else
      writeExpress(seedObj, Val{LLVMBuildZExt(B(), s, x.i64, ""), c64(0)}, 32, xp->at, xpBack);
    auto f = [&](double v) {
      return LLVMConstReal(x.f64, v);
    };
    LLVMValueRef bits = LLVMBuildOr(B(), LLVMBuildLShr(B(), s, x.ci32(9), ""), x.ci32(0x3f800000u), "");
    LLVMValueRef c = LLVMBuildFPExt(B(), LLVMBuildBitCast(B(), bits, LLVMFloatTypeInContext(x.c), ""), x.f64, "");
    c = LLVMBuildFAdd(B(), c, LLVMBuildFMul(B(), c, f(0.00000011920928955078125), ""), "");
    c = LLVMBuildFAdd(B(), LLVMBuildFMul(B(), f(4294967295.0), LLVMBuildFSub(B(), c, f(1.0), ""), ""), f(-2147483648.0),
                      "");
    c = LLVMBuildFDiv(B(), LLVMBuildFAdd(B(), c, f(2147483648.0), ""), f(4294967295.0), "");
    c = LLVMBuildFSub(B(), LLVMBuildFMul(B(), c, f(4294967296.0), ""), f(2147483648.0), "");
    c = LLVMBuildSelect(B(), LLVMBuildFCmp(B(), LLVMRealOGE, c, f(0.0), ""), c, LLVMBuildFSub(B(), c, f(1.0), ""), "");
    return And(LLVMBuildFPToSI(B(), c, x.i64, ""), c64(0xFFFFFFFFu));
  }
  // An index (evalInt / evalIndex): a compiled vector whose value fits a signed 64-bit integer.
  bool indexCompiled(uint32_t id) {
    if (!narrow(id) || !compiled(id)) return false;
    const Expr& i = img.exprs[id];
    return i.isSigned() || i.width < 64;
  }
  // A condition (evalCond): a compiled vector or real.
  bool condCompiled(uint32_t id) { return img.exprs[id].isReal() ? realCompiled(id) : compiled(id); }
  std::vector<int8_t> rok;
  bool realCompiled(uint32_t id) {
    if (rok.empty()) rok.assign(img.exprs.size(), -1);
    if (rok[id] >= 0) return rok[id];
    rok[id] = 0;
    const Expr& e = img.exprs[id];
    bool r = false;
    if (e.isReal() && !lanes) switch (e.op) {
        case EOp::RealConst: r = true; break;
        case EOp::Read: {
          uint32_t o = rep(e.a);
          const elab::Decl& d = img.objects[o];
          r = !d.isAuto && d.kind == elab::ObjKind::Real && img.objRt[o].slot != kNone32;
          break;
        }
        case EOp::ToReal: r = narrow(e.a) && compiled(e.a); break;
        case EOp::Neg: r = realCompiled(e.a); break;
        case EOp::Add:
        case EOp::Sub:
        case EOp::Mul:
        case EOp::Div: r = realCompiled(e.a) && realCompiled(e.b); break;
        case EOp::Cond: r = condCompiled(e.a) && realCompiled(e.b) && realCompiled(e.c); break;
        case EOp::SysCall: r = static_cast<dig::Sys>(e.a) == dig::Sys::Realtime; break;
        default: break;
      }
    rok[id] = r;
    return r;
  }

  // In a body the components do not run: what they or the sweep compute is brought up to date
  // before it is read (Kernel::touch), and what the sweep reads is written by the kernel.
  const std::vector<uint8_t>* derived = nullptr;
  bool inBody = false;
  void touch(uint32_t o, LLVMValueRef elem) {
    if (xp) return;
    if (!inBody || !derived || derived->empty() || !((*derived)[o] & 1)) return;
    LLVMBasicBlockRef look = block("touch"), on = block("fresh");
    LLVMValueRef lazy = LLVMBuildLoad2(B(), x.i32, hotField(offsetof(dig::vd_hot, lazy)), "lazy");
    LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntNE, lazy, x.ci32(0), ""), look, on);
    LLVMPositionBuilderAtEnd(B(), look);
    LLVMValueRef args[] = {h, objId(o), elem};
    LLVMBuildCall2(B(), touchTy, touchFn, args, 3, "");
    LLVMBuildBr(B(), on);
    LLVMPositionBuilderAtEnd(B(), on);
  }
  // ---- loops with the kernels in them ----
  // A loop of a bench's thread is written a second time, for when the thread is all there is and
  // every component is in its kernel (Kernel::loopEnter): a delay runs the kernels of the
  // edges before it, and a net or a variable of the design is read where the components have
  // it, or computed from there; the variables the loop writes are values from one statement
  // to the next. What it cannot do (an x that reaches an input, a statement of another kind,
  // an event of somebody else in the way) it leaves to the ordinary body, at that statement.
  const CycleTables* cycles = nullptr;
  struct Express {
    uint32_t first = 0, last = 0;  // the statements it has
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
    std::map<std::pair<uint32_t, uint32_t>, LLVMValueRef>
        viewed;  // (component, view) -> alloca: the tile it was last run for since the state changed, + 1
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
  bool canRead(uint32_t o, uint32_t elem) {
    if (!isDerived(o)) return true;
    auto [it, isNew] = readable.try_emplace({o, elem}, 2);
    if (!isNew) return it->second == 1;
    bool good = true;
    if (elem == kNone32) {
      const uint32_t n = img.objects[o].count;
      auto first = cycles->places.find({o, 0});
      good = n <= 4096 && first != cycles->places.end();
      for (uint32_t i = 1; i < n && good; ++i) {
        auto p = cycles->places.find({o, i});
        good = p != cycles->places.end() && p->second.comp == first->second.comp &&
               p->second.view == first->second.view && p->second.bytes == first->second.bytes &&
               p->second.width == first->second.width &&
               p->second.plane - p->second.offset == first->second.plane - first->second.offset;
      }
      if (!good && n <= 64) {  // each by itself, then one is chosen
        good = true;
        for (uint32_t i = 0; i < n && good; ++i) good = canRead(o, i);
        if (good) apart.insert(o);
      }
    } else if (!cycles->places.count({o, elem})) {
      if (netUnits.empty()) {
        netUnits.resize(img.objects.size());
        for (uint32_t u = 0; u < img.plan.units.size(); ++u)
          if (const dig::Plan::Unit& un = img.plan.units[u]; un.id != kNone32 && !un.proc) {
            for (uint32_t d : img.assigns[un.id].drivers)
              if (std::vector<uint32_t>& us = netUnits[rep(img.drivers[d].obj)]; us.empty() || us.back() != u)
                us.push_back(u);
          } else if (un.id != kNone32) {
            for (const dig::Instr& in : img.codes[img.processes[un.id].first].ins)
              if (in.op == dig::SOp::Assign) eachTarget(in.a, [&](uint32_t t) { netUnits[t].push_back(kNone32); });
          }
      }
      good = img.objects[o].width <= 64;
      for (uint32_t u : netUnits[o]) {
        good = good && u != kNone32 && u >= img.plan.queuedUnits;
        if (!good) break;
        if (drives(u, o, elem)) good = canExpress(img.assigns[img.plan.units[u].id].expr);
      }
    }
    readable[{o, elem}] = good;
    return good;
  }
  template <class Fn>
  void eachTarget(uint32_t lval, Fn&& f) const {
    const dig::LVal& l = img.lvals[lval];
    if (l.op != dig::LOp::Concat) {
      if (l.obj != kNone32) f(rep(l.obj));
      return;
    }
    for (uint32_t i = 0; i < img.extra[l.a]; ++i) eachTarget(img.extra[l.a + 1 + i], f);
  }
  bool drives(uint32_t u, uint32_t o, uint32_t elem) const {
    for (uint32_t d : img.assigns[img.plan.units[u].id].drivers)
      if (rep(img.drivers[d].obj) == o && img.drivers[d].elem == elem) return true;
    return false;
  }
  bool canExpress(uint32_t id) {
    if (!narrow(id) || !compiled(id)) return false;
    bool good = true;
    dig::eachRead(
        img, id, [&](uint32_t o, uint32_t elem) { good = good && canRead(o, elem); },
        [&](const Expr& e) {
          good = good && e.op == EOp::SysCall &&
                 (static_cast<dig::Sys>(e.a) == dig::Sys::Signed || static_cast<dig::Sys>(e.a) == dig::Sys::Unsigned ||
                  static_cast<dig::Sys>(e.a) == dig::Sys::Random);
        });
    if (good) eachSeed(id, [&](uint32_t o) { good = good && canWrite(o); });
    return good;
  }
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
  bool canWrite(const dig::LVal& l) const {
    if (l.op != dig::LOp::Whole || l.isReal || l.obj == kNone32 || l.index != kNone32) return false;
    return img.objects[rep(l.obj)].width == l.width && canWrite(rep(l.obj));
  }
  bool fused = false;   // the threads are one function: no loops of their own
  bool fusing = false;  // digital_fuse.h: the processes of Plan::exact are in the function too
  bool canWrite(uint32_t o) const {
    const elab::Decl& d = img.objects[o];
    if (d.isAuto || (d.kind != elab::ObjKind::Var && !(fusing && d.kind == elab::ObjKind::Event)) || d.width > 64 ||
        d.count != 1 || img.objRt[o].slot == kNone32 || isDerived(o) || cycles->perLane[o] ||
        img.accessVarWatch.contains(o))
      return false;
    for (const dig::Plan::Sense* s = img.plan.senses.begin(o); s != img.plan.senses.end(o); ++s)
      if (s->target >= img.plan.groups.size() ? !fusing : s->target >= (img.plan.wide() ? 31u : 32u)) return false;
    for (const dig::Plan::Fan* f = img.plan.objFan.begin(o); f != img.plan.objFan.end(o); ++f)
      if (f->unit < img.plan.queuedUnits) return false;
    return img.plan.cellBase[o] == kNone32;
  }
  bool canDo(uint32_t code, uint32_t pc) {
    const dig::Instr& in = img.codes[code].ins[pc];
    switch (in.op) {
      case dig::SOp::Delay:
        return img.exprs[in.b].op == EOp::Const &&
               const_cast<dig::Kernel&>(img).delayOf(in.b, in.scope) >
                   reach();  // (what a cycle writes with `<= #d` is written in that time)
      case dig::SOp::Assign: return canWrite(img.lvals[in.a]) && canExpress(in.b);
      case dig::SOp::Show:
        return true;  // (nobody dumps while the threads are one function, or a loop has the kernels in it)
      case dig::SOp::Jump: return !(in.flags & 1);
      case dig::SOp::JumpIfNot: return canExpress(in.b);
      case dig::SOp::RepeatBegin: return canExpress(in.b);
      case dig::SOp::RepeatTest: return !clockHead(code, pc);
      case dig::SOp::Case: {
        if (!canExpress(in.a)) return false;
        for (uint32_t k = 0; k < img.extra[in.b]; k += 2)
          if (const uint32_t item = img.extra[in.b + 1 + k];
              !canExpress(item) || img.exprs[item].width != img.exprs[in.a].width)
            return false;
        return true;
      }
      default: return false;
    }
  }
  uint64_t reach() const {
    return img.plan.reach(
        cycles && std::ranges::any_of(cycles->comps, [](const CycleComponent& c) { return c.edges != nullptr; }));
  }
  // The outermost loops of a thread that wait and can be expressed, as [first, last] statements.
  std::vector<Express> findExpress(uint32_t code) {
    std::vector<Express> all;
    if (!cycles || !cycles->closed || fused) return all;
    bool thread = false;
    for (uint32_t i = 0; i < img.processes.size(); ++i)
      thread = thread || (img.processes[i].first == code && img.plan.mode[i] == dig::Plan::Mode::Thread);
    if (!thread) return all;
    const std::vector<dig::Instr>& ins = img.codes[code].ins;
    std::vector<std::pair<uint32_t, uint32_t>> loops;
    for (uint32_t pc = 0; pc < ins.size(); ++pc)
      if (ins[pc].op == dig::SOp::Jump && ins[pc].a <= pc) loops.emplace_back(ins[pc].a, pc);
    std::sort(loops.begin(), loops.end());
    for (auto [from, to] : loops) {
      if (!all.empty() && from <= all.back().last) {
        all.back().last = std::max(all.back().last, to);
        continue;
      }
      Express e;
      e.first = from, e.last = to;
      all.push_back(std::move(e));
    }
    const bool tell = std::getenv("VAMSC_DIG_STATS");
    std::erase_if(all, [&](Express& e) {
      uint32_t waits = 0, others = 0;
      std::set<uint32_t> written;
      for (uint32_t pc = e.first; pc <= e.last; ++pc) {
        if (!canDo(code, pc)) {
          ++others;
          if (tell)
            std::fprintf(stderr, "vamsc digital: loop %u..%u of body %u: statement %u (op %d) is left to the body\n",
                         e.first, e.last, code, pc, static_cast<int>(ins[pc].op));
          continue;
        }
        waits += ins[pc].op == dig::SOp::Delay;
        if (ins[pc].op == dig::SOp::Assign) {
          written.insert(rep(img.lvals[ins[pc].a].obj));
          eachSeed(ins[pc].b, [&](uint32_t o) { written.insert(o); });
        }
      }
      if (!waits || others > (e.last - e.first + 1) / 2) return true;
      std::set<uint32_t> read;
      for (const auto& u : cycles->uniformList) read.insert(u[1]);
      for (uint32_t o : written)
        if (img.plan.toLogic(o) || read.count(o)) e.vars[o].input = e.inputs++, e.objs.push_back(o);
      for (uint32_t o : written) {
        if (!e.vars.count(o)) e.vars[o], e.objs.push_back(o);
        for (const dig::Plan::Sense* s = img.plan.senses.begin(o); s != img.plan.senses.end(o); ++s)
          e.fires |= 1u << s->target;
      }
      if (tell)
        std::fprintf(
            stderr,
            "vamsc digital: loop %u..%u of body %u: %u waits, %u statements left to the body, %u inputs, wakes %x\n",
            e.first, e.last, code, waits, others, e.inputs, e.fires);
      bool way = false;  // a head where it can be entered
      for (auto [from, to] : loops) way = way || (from >= e.first && to <= e.last && !clockHead(code, from));
      for (const CycleComponent& c : cycles->comps)
        for (uint32_t o : c.clockInputs)
          if (auto v = e.vars.find(o); v != e.vars.end() && v->second.input < 32)
            e.clockInputs |= 1u << v->second.input;
      for (const CycleComponent& c : cycles->comps)
        way = way && !(c.ordered & e.fires);  // (`pending` does not say who came first)
      return !way || e.inputs > 32 || !(e.fires || e.clockInputs);
    });
    return all;
  }

  LLVMValueRef slotOf(LLVMTypeRef ty, const char* name) {
    LLVMBuilderRef eb = LLVMCreateBuilderInContext(x.c);
    LLVMBasicBlockRef entry = LLVMGetEntryBasicBlock(fn);
    if (LLVMValueRef first = LLVMGetFirstInstruction(entry))
      LLVMPositionBuilderBefore(eb, first);
    else
      LLVMPositionBuilderAtEnd(eb, entry);
    LLVMValueRef v = LLVMBuildAlloca(eb, ty, name);
    LLVMDisposeBuilder(eb);
    return v;
  }
  LLVMValueRef get(LLVMTypeRef ty, LLVMValueRef p) { return LLVMBuildLoad2(B(), ty, p, ""); }
  void set(LLVMValueRef p, LLVMValueRef v) { LLVMBuildStore(B(), v, p); }
  // The element that a list of index expressions names, 0 if there is none, and whether there is one.
  std::pair<LLVMValueRef, LLVMValueRef> element(uint32_t o, uint32_t list) {
    const elab::Decl& d = img.objects[o];
    LLVMValueRef elem = c64(0), good = LLVMConstInt(x.i1, 1, 0);
    for (uint32_t k = 0; k < img.extra[list]; ++k) {
      LLVMValueRef known;
      LLVMValueRef i = index(img.extra[list + 1 + k], known);
      const elab::Dim& dim = d.dims[k];
      const int64_t lo = std::min(dim.left, dim.right), hi = std::max(dim.left, dim.right);
      LLVMValueRef in = LLVMBuildAnd(B(), LLVMBuildICmp(B(), LLVMIntSGE, i, c64(static_cast<uint64_t>(lo)), ""),
                                     LLVMBuildICmp(B(), LLVMIntSLE, i, c64(static_cast<uint64_t>(hi)), ""), "");
      good = LLVMBuildAnd(B(), good, LLVMBuildAnd(B(), known, in, ""), "");
      // Elements in declaration order: the left bound first (ExprEval::elemIndex).
      LLVMValueRef pos = dim.left >= dim.right ? LLVMBuildSub(B(), c64(static_cast<uint64_t>(dim.left)), i, "")
                                               : LLVMBuildSub(B(), i, c64(static_cast<uint64_t>(dim.left)), "");
      elem = LLVMBuildAdd(B(), LLVMBuildMul(B(), elem, c64(dim.size()), ""), pos, "");
    }
    return {LLVMBuildSelect(B(), good, elem, c64(0), ""), good};
  }
  LLVMValueRef elementCell(uint32_t o, LLVMValueRef elem) {
    LLVMValueRef byte = LLVMBuildMul(B(), elem, c64(sizeof(LogicVec)), ""), base = cellOf(o);
    return LLVMBuildGEP2(B(), x.i8, base, &byte, 1, "");
  }
  LLVMValueRef cellOf(uint32_t o) {
    LLVMValueRef vals = LLVMBuildLoad2(B(), x.ptr, hotField(offsetof(dig::vd_hot, vals)), "vals");
    return cellAt(vals, o, sizeof(LogicVec), planeOffset());
  }
  // The blocks and variables of an express loop, and the way into it (the builder is lost).
  void openExpress(Express& e) {
    const uint32_t n = fusing ? 0 : e.last - e.first + 1;
    e.bb.resize(n), e.out.assign(n, nullptr);
    for (uint32_t i = 0; i < n; ++i) e.bb[i] = block(std::format("x{}", e.first + i).c_str());
    e.e = slotOf(x.ptr, "loop"), e.state = slotOf(x.ptr, "tiles"), e.uniforms = slotOf(x.ptr, "uniforms"),
    e.until = slotOf(x.i64, "until");
    e.now = slotOf(x.i64, "now"), e.count = slotOf(x.i64, "cycles"), e.steps = slotOf(x.i64, "steps");
    e.looked = slotOf(x.i32, "looked");
    e.pending = slotOf(x.i32, "pending"), e.unsettled = slotOf(x.i32, "unsettled"),
    e.netFirst = slotOf(x.i32, "netfirst");
    for (auto& [o, v] : e.vars) {
      v.a = slotOf(x.i64, "a"), v.b = slotOf(x.i64, "b");
      if (v.input != kNone32) v.sa = slotOf(x.i64, "sa"), v.sb = slotOf(x.i64, "sb");
    }
    for (uint32_t c = 0; c < cycles->comps.size(); ++c)
      for (uint32_t v = 0; v < cycles->comps[c].views.size(); ++v) e.viewed[{c, v}] = slotOf(x.i32, "viewed");
  }
  // In the body, before a loop's head: into the express loop if it may run now.
  void tryExpress(Express& e, uint32_t pc) {
    LLVMTypeRef params[] = {x.ptr, x.ptr, x.i32, x.i32};
    LLVMTypeRef ty = LLVMFunctionType(x.ptr, params, 4, 0);
    LLVMValueRef f = LLVMGetNamedFunction(x.mod, "vd_loop_enter");
    if (!f) f = LLVMAddFunction(x.mod, "vd_loop_enter", ty);
    std::vector<LLVMValueRef> ids;
    for (uint32_t o : e.objs) ids.push_back(x.ci32(o));
    LLVMValueRef args[] = {h, x.privateConstant(LLVMConstArray2(x.i32, ids.data(), ids.size()), ".written"),
                           x.ci32(e.inputs), x.ci32(static_cast<uint32_t>(ids.size()))};
    LLVMValueRef p = LLVMBuildCall2(B(), ty, f, args, 4, "loop");
    LLVMBasicBlockRef go = block("express"), stay = block("body");
    LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntEQ, p, LLVMConstNull(x.ptr), ""), stay, go);
    LLVMPositionBuilderAtEnd(B(), go);
    set(e.e, p);
    set(e.state, get(x.ptr, at(p, offsetof(dig::vd_loop, state))));
    set(e.uniforms, get(x.ptr, at(p, offsetof(dig::vd_loop, uniforms))));
    set(e.until, get(x.i64, at(p, offsetof(dig::vd_loop, until))));
    set(e.now, get(x.i64, at(p, offsetof(dig::vd_loop, now))));
    set(e.count, c64(0)), set(e.steps, c64(0));
    set(e.pending, get(x.i32, at(p, offsetof(dig::vd_loop, pending)))),
        set(e.unsettled, get(x.i32, at(p, offsetof(dig::vd_loop, unsettled))));
    set(e.netFirst, get(x.i32, at(p, offsetof(dig::vd_loop, netFirst)))), set(e.looked, x.ci32(1));
    for (auto& [o, v] : e.vars) {
      LLVMValueRef cell = cellOf(o), a = get(x.i64, cell), b = get(x.i64, at(cell, 8));
      set(v.a, a), set(v.b, b);
      if (!v.sa) continue;
      const size_t was = offsetof(dig::vd_loop, before) + 16 * size_t(v.input);
      set(v.sa, get(x.i64, at(p, was))), set(v.sb, get(x.i64, at(p, was + 8)));
    }
    forgetViews(e);
    LLVMBuildBr(B(), e.bb[pc - e.first]);
    LLVMPositionBuilderAtEnd(B(), stay);
  }
  void forgetViews(Express& e) {
    for (auto& [cv1, p] : e.viewed) set(p, x.ci32(0));
  }
  // The block that leaves the express loop for the body's statement `pc`.
  LLVMBasicBlockRef leaveAt(uint32_t pc, const std::vector<LLVMBasicBlockRef>& back) {
    Express& e = *xp;
    if (e.leave) return e.leave(pc);
    LLVMBasicBlockRef fresh = nullptr, &b = pc >= e.first && pc <= e.last ? e.out[pc - e.first] : fresh;
    if (b) return b;
    b = block("leave");
    LLVMBasicBlockRef here = LLVMGetInsertBlock(B());
    LLVMPositionBuilderAtEnd(B(), b);
    LLVMValueRef p = get(x.ptr, e.e);
    set(at(p, offsetof(dig::vd_loop, now)), get(x.i64, e.now));
    set(at(p, offsetof(dig::vd_loop, cycles)), get(x.i64, e.count));
    set(at(p, offsetof(dig::vd_loop, steps)), get(x.i64, e.steps));
    set(at(p, offsetof(dig::vd_loop, pending)), get(x.i32, e.pending));
    set(at(p, offsetof(dig::vd_loop, unsettled)), get(x.i32, e.unsettled));
    set(at(p, offsetof(dig::vd_loop, netFirst)), get(x.i32, e.netFirst));
    for (auto& [o, v] : e.vars) {
      LLVMValueRef cell = cellOf(o);
      set(cell, get(x.i64, v.a)), set(at(cell, 8), get(x.i64, v.b));
    }
    for (auto& [o, v] : e.vars)
      if (v.sa) {
        set(at(p, offsetof(dig::vd_loop, before) + 16 * size_t(v.input)), get(x.i64, v.sa));
        set(at(p, offsetof(dig::vd_loop, before) + 16 * size_t(v.input) + 8), get(x.i64, v.sb));
      }
    LLVMTypeRef ty = LLVMFunctionType(x.voidTy, &x.ptr, 1, 0);
    LLVMValueRef f = LLVMGetNamedFunction(x.mod, "vd_loop_leave");
    if (!f) f = LLVMAddFunction(x.mod, "vd_loop_leave", ty);
    LLVMBuildCall2(B(), ty, f, &h, 1, "");
    LLVMBuildBr(B(), back[pc]);
    LLVMPositionBuilderAtEnd(B(), here);
    return b;
  }
  // Goes on only where `good`; else out of the loop, to do statement `pc` in the body.
  void unless(LLVMValueRef good, uint32_t pc, const std::vector<LLVMBasicBlockRef>& back) {
    LLVMBasicBlockRef go = block("go"), leave = leaveAt(pc, back);
    LLVMBuildCondBr(B(), good, go, leave);
    LLVMPositionBuilderAtEnd(B(), go);
  }
  void writeExpress(uint32_t o, Val v, uint32_t vw, uint32_t pc,
                    const std::vector<LLVMBasicBlockRef>* back) {  // back: null where e.write does it
    Express& e = *xp;
    if (e.write) return e.write(o, v, vw);
    const Express::Var& var = e.vars.at(o);
    const uint32_t w = img.objects[o].width;
    if (vw > w) v = Val{And(v.a, c64(maskOf(w))), And(v.b, c64(maskOf(w)))};
    const dig::Plan::Sense *s = img.plan.senses.begin(o), *end = img.plan.senses.end(o);
    if (s != end) unless(eq0(And(v.b, c64(1))), pc, *back);
    LLVMValueRef oa = get(x.i64, var.a), ob = get(x.i64, var.b);
    LLVMValueRef changed = ne0(Or(Xor(oa, v.a), Xor(ob, v.b)));
    if (var.input != kNone32 && img.plan.names(o))
      unless(LLVMBuildNot(B(),
                          LLVMBuildAnd(B(), changed,
                                       ne0(LLVMBuildZExt(
                                           B(), LLVMBuildAnd(B(), get(x.i32, e.unsettled), x.ci32(1u << var.input), ""),
                                           x.i64, "")),
                                       ""),
                          ""),
             pc, *back);
    LLVMValueRef woken = nullptr;
    if (s != end) {
      uint32_t masks[3] = {0, 0, 0};
      for (; s != end; ++s) masks[s->edge] |= 1u << s->target;
      LLVMValueRef from = ne0(And(oa, c64(1))), to = ne0(And(v.a, c64(1)));
      woken = x.ci32(0);
      LLVMValueRef when[3] = {changed, LLVMBuildAnd(B(), LLVMBuildNot(B(), from, ""), to, ""),
                              LLVMBuildAnd(B(), from, LLVMBuildNot(B(), to, ""), "")};
      for (int i = 0; i < 3; ++i)
        if (masks[i])
          woken = LLVMBuildOr(B(), woken, LLVMBuildSelect(B(), when[i], x.ci32(masks[i]), x.ci32(0), ""), "");
      LLVMValueRef p = get(x.i32, e.pending);
      uint32_t nets = 0;
      for (auto& [o1, v1] : e.vars)
        if (v1.input != kNone32 && img.plan.toLogic(o1)) nets |= 1u << v1.input;
      if (nets && !img.plan.late) {  // one group, then the logic, then another group: `netFirst` knows two orders only
        LLVMValueRef between =
            ne0(LLVMBuildZExt(B(), LLVMBuildAnd(B(), get(x.i32, e.unsettled), x.ci32(nets), ""), x.i64, ""));
        LLVMValueRef more = ne0(LLVMBuildZExt(B(), LLVMBuildAnd(B(), woken, LLVMBuildNot(B(), p, ""), ""), x.i64, ""));
        LLVMValueRef late = LLVMBuildAnd(B(), ne0(LLVMBuildZExt(B(), p, x.i64, "")),
                                         LLVMBuildICmp(B(), LLVMIntEQ, get(x.i32, e.netFirst), x.ci32(0), ""), "");
        unless(LLVMBuildNot(B(), LLVMBuildAnd(B(), LLVMBuildAnd(B(), between, more, ""), late, ""), ""), pc, *back);
      }
    }
    if (var.input != kNone32 && img.plan.toLogic(o)) {
      LLVMValueRef first =
          LLVMBuildAnd(B(), changed, LLVMBuildICmp(B(), LLVMIntEQ, get(x.i32, e.pending), x.ci32(0), ""), "");
      if (!img.plan.late)
        set(e.netFirst, LLVMBuildOr(B(), get(x.i32, e.netFirst), LLVMBuildZExt(B(), first, x.i32, ""), ""));
    }
    if (var.input != kNone32)
      set(e.unsettled, LLVMBuildOr(B(), get(x.i32, e.unsettled),
                                   LLVMBuildSelect(B(), changed, x.ci32(1u << var.input), x.ci32(0), ""), ""));
    if (woken) set(e.pending, LLVMBuildOr(B(), get(x.i32, e.pending), woken, ""));
    set(var.a, v.a), set(var.b, v.b);  // (vals: when the loop is left)
  }
  // The inputs as they are now, for the logic (net) or for what the processes read themselves.
  void takeInputs(Express& e, bool net) {
    LLVMValueRef us = get(x.ptr, e.uniforms);
    for (uint32_t u = 0; u < cycles->uniformList.size(); ++u) {
      auto it = e.vars.find(cycles->uniformList[u][1]);
      if (it != e.vars.end() && (cycles->uniformList[u][3] != 0) == net)
        set(at(us, 8 * size_t(u)), get(x.i64, it->second.a));
    }
    set(e.looked, x.ci32(1));
  }
  // The steps of step_order.h for a thread that is all there is: nothing else wakes, so no cycle is ever queued, and
  // what it has woken is known when it waits.
  struct ExpressStep {
    Gen& g;
    Express& e;
    LLVMValueRef written = nullptr;  // the inputs written since the logic settled
    using Bool = LLVMValueRef;
    LLVMBuilderRef B() const { return g.B(); }
    LLVMValueRef c32(uint32_t v) const { return g.x.ci32(v); }
    LLVMValueRef nonzero(LLVMValueRef v) const { return LLVMBuildICmp(B(), LLVMIntNE, v, c32(0), ""); }
    LLVMValueRef both(LLVMValueRef p, LLVMValueRef q) const { return LLVMBuildAnd(B(), p, q, ""); }
    LLVMValueRef pending() const { return g.get(g.x.i32, e.pending); }
    LLVMValueRef call(const CycleComponent& c, LLVMValueRef f, std::vector<LLVMValueRef> more) const {
      std::vector<LLVMValueRef> args{g.at(g.get(g.x.ptr, e.state), c.at), g.get(g.x.ptr, e.uniforms)};
      args.insert(args.end(), more.begin(), more.end());
      return LLVMBuildCall2(B(), LLVMGlobalGetValueType(f), f, args.data(), static_cast<unsigned>(args.size()), "");
    }
    template <class Fn>
    void when(Bool c, Fn&& then) {
      if (LLVMIsAConstantInt(c)) {
        if (LLVMConstIntGetZExtValue(c)) then();
        return;
      }
      LLVMBasicBlockRef yes = g.block("when"), after = g.block("after");
      LLVMBuildCondBr(B(), c, yes, after);
      LLVMPositionBuilderAtEnd(B(), yes);
      then();
      LLVMBuildBr(B(), after);
      LLVMPositionBuilderAtEnd(B(), after);
    }
    template <class Then, class Else>
    void either(Bool c, Then&&, Else&& other) {  // (cycleIsToCome)
      (void)c;
      other();
    }
    Bool no(Bool c) { return LLVMBuildNot(B(), c, ""); }

    Bool cycleIsToCome() { return LLVMConstNull(g.x.i1); }
    void keepOlderNets() {}
    void takeNets() {
      written = g.get(g.x.i32, e.unsettled);
      g.takeInputs(e, true);
    }
    void settle() {
      for (auto& [o, v] : e.vars)
        if (v.sa) g.set(v.sa, g.get(g.x.i64, v.a)), g.set(v.sb, g.get(g.x.i64, v.b));
      g.set(e.unsettled, c32(0)), g.set(e.netFirst, c32(0));
      g.forgetViews(e);
    }
    void fireOwnClocks(dig::OwnClocks which) {
      if (which != dig::kNets || !e.clockInputs)
        return;  // (those that a cycle moves: CycleComponent::step has gone on with them)
      when(nonzero(both(written, c32(e.clockInputs))), [&] {
        for (const CycleComponent& c : g.cycles->comps)
          if (!c.clockInputs.empty())
            g.set(e.pending,
                  LLVMBuildOr(B(), pending(),
                              LLVMBuildTrunc(B(), call(c, c.edges, {g.c64(1), g.c64(dig::kNets), c32(0)}), g.x.i32, ""),
                              ""));
      });
    }

    template <class Fn>
    void eachFired(LLVMValueRef groups, Fn&& fn) {  // the components with one of these groups
      for (const CycleComponent& c : g.cycles->comps) {
        if (!(c.groups & e.fires) && c.clockInputs.empty()) continue;
        LLVMValueRef fired = both(groups, c32(c.groups));
        when(nonzero(fired), [&] { fn(c, fired); });
      }
    }
    Bool nothingElse() { return LLVMConstInt(g.x.i1, 1, 0); }
    void runKernels(Bool) {
      LLVMValueRef p = pending();
      when(nonzero(g.get(g.x.i32, e.looked)), [&] {
        for (const CycleComponent& c : g.cycles->comps)
          if (c.wake) call(c, c.wake, {});
        g.set(e.looked, c32(0));
      });
      eachFired(p, [&](const CycleComponent& c, LLVMValueRef fired) {
        if (c.step)
          call(c, c.step, {fired});
        else
          call(c, c.run, {g.c64(c.tiles), g.c64(1), fired});
      });
      g.set(e.count, LLVMBuildAdd(B(), g.get(g.x.i64, e.count), g.c64(1), ""));
      g.set(e.pending, c32(0));
      g.forgetViews(e);
    }
    void tellWaiters() {}
    Bool keptOlderNets() { return LLVMConstNull(g.x.i1); }
    void takeSettledNets() {}
    void queueLogicForNets() {}
  };
  // `#ticks`: what the thread has woken since it last waited runs, then time passes.
  void waitExpress(uint64_t ticks, uint32_t pc, const std::vector<LLVMBasicBlockRef>& back) {
    Express& e = *xp;
    ExpressStep step{*this, e};
    LLVMValueRef now = get(x.i64, e.now);
    LLVMValueRef good = LLVMBuildICmp(B(), LLVMIntULT, c64(ticks), LLVMBuildSub(B(), get(x.i64, e.until), now, ""), "");
    for (auto& [o, v] : e.vars)
      if (v.sa) good = LLVMBuildAnd(B(), good, eq0(get(x.i64, v.b)), "");
    unless(good, pc, back);
    if (e.inputs) {
      LLVMValueRef us = get(x.i32, e.unsettled), none = LLVMBuildNot(B(), step.nonzero(step.pending()), "");
      LLVMValueRef before = LLVMBuildOr(B(), step.nonzero(get(x.i32, e.netFirst)), none,
                                        "");  // the logic settles before the groups that were woken run
      if (e.clockInputs)                      // else: a clock would move while they have run and not written yet
        unless(LLVMBuildOr(B(), before, LLVMBuildNot(B(), step.nonzero(step.both(us, x.ci32(e.clockInputs))), ""), ""),
               pc, back);
      step.when(step.nonzero(us), [&] { takeInputs(e, false); });
      step.when(step.both(step.nonzero(us), before), [&] { dig::logicSettles(step); });
    }
    LLVMValueRef p = step.pending();
    if (img.plan.apart & e.fires) {  // (clashes: no two of them; the `ordered` ones are not here at all: findExpress)
      LLVMValueRef two = step.both(p, x.ci32(img.plan.apart));
      unless(LLVMBuildICmp(B(), LLVMIntULE, step.both(two, LLVMBuildSub(B(), two, x.ci32(1), "")), x.ci32(0), ""), pc,
             back);
    }
    step.when(step.nonzero(p), [&] {
      step.eachFired(p, [&](const CycleComponent& c, LLVMValueRef fired) {
        if (c.check)
          unless(LLVMBuildICmp(B(), LLVMIntEQ, step.call(c, c.check, {c64(c.tiles), c64(1), fired}), c64(1), ""), pc,
                 back);
      });
      dig::cycleRuns(step);
    });
    if (e.inputs) step.when(step.nonzero(get(x.i32, e.unsettled)), [&] { dig::logicSettles(step); });
    set(e.now, LLVMBuildAdd(B(), now, c64(ticks), ""));
    set(e.steps, c64(0));
  }
  void viewExpress(const CyclePlace& p, LLVMValueRef tile) {
    if (p.view == ~0u) return;
    const CycleComponent& c = cycles->comps[p.comp];
    LLVMValueRef mark = xp->viewed.at({p.comp, p.view}), number = LLVMBuildAdd(B(), tile, x.ci32(1), "");
    LLVMBasicBlockRef run = block("view"), have = block("viewed");
    LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntEQ, get(x.i32, mark), number, ""), have, run);
    LLVMPositionBuilderAtEnd(B(), run);
    LLVMTypeRef params[] = {x.ptr, x.ptr, x.i64, x.i64, x.i32};
    LLVMValueRef off =
        LLVMBuildAdd(B(), LLVMBuildMul(B(), LLVMBuildZExt(B(), tile, x.i64, ""), c64(c.tileBytes), ""), c64(c.at), "");
    LLVMValueRef args[] = {LLVMBuildGEP2(B(), x.i8, get(x.ptr, xp->state), &off, 1, ""), get(x.ptr, xp->uniforms),
                           c64(1), c64(1), x.ci32(0)};
    LLVMBuildCall2(B(), LLVMFunctionType(x.i64, params, 5, 0), c.views[p.view], args, 5, "");
    set(mark, number);
    LLVMBuildBr(B(), have);
    LLVMPositionBuilderAtEnd(B(), have);
  }
  Val loadPlace(const CyclePlace& p, LLVMValueRef offset, LLVMValueRef shift) {
    auto one = [&](LLVMValueRef off) {
      LLVMTypeRef ty = p.bytes ? LLVMIntTypeInContext(x.c, p.bytes * 8) : x.i8;
      LLVMValueRef v = LLVMBuildLoad2(B(), ty, LLVMBuildGEP2(B(), x.i8, get(x.ptr, xp->state), &off, 1, ""), "");
      LLVMSetAlignment(v, 1);
      return And(LLVMBuildLShr(B(), LLVMBuildZExt(B(), v, x.i64, ""), shift, ""), c64(maskOf(p.width)));
    };
    return Val{one(offset), p.plane ? one(LLVMBuildAdd(B(), offset, c64(p.plane - p.offset), "")) : c64(0)};
  }
  // A cell of the design in an express loop.
  Val readExpress(uint32_t o, uint32_t elem) {
    if (auto it = cycles->places.find({o, elem}); it != cycles->places.end()) {
      viewExpress(it->second, x.ci32(it->second.tile));
      return loadPlace(it->second, c64(it->second.offset), c64(it->second.shift));
    }
    const bool saved = std::exchange(settledReads, true);
    LLVMValueRef off = c64((size_t(img.objRt[o].slot) + elem) * sizeof(LogicVec) + planeOffset());
    LLVMValueRef cell = LLVMBuildGEP2(
        B(), x.i8, LLVMBuildLoad2(B(), x.ptr, hotField(offsetof(dig::vd_hot, vals)), "vals"), &off, 1, "");
    uint64_t driven = 0;
    LLVMValueRef a = c64(0), b = c64(0);
    for (uint32_t u : netUnits[o]) {
      if (!drives(u, o, elem)) continue;
      const dig::ContAssign& as = img.assigns[img.plan.units[u].id];
      Val v = ex(as.expr);
      uint32_t pos = img.lvals[as.lval].width;
      for (uint32_t d : as.drivers) {
        const dig::Driver& dr = img.drivers[d];
        pos -= dr.width;
        if (rep(dr.obj) != o || dr.elem != elem) continue;
        const uint64_t m = maskOf(dr.width);
        auto piece = [&](LLVMValueRef p) {
          return LLVMBuildShl(B(), And(pos ? LLVMBuildLShr(B(), p, c64(pos), "") : p, c64(m)),
                              c64(static_cast<uint64_t>(dr.lo)), "");
        };
        a = Or(a, piece(v.a)), b = Or(b, piece(v.b));
        driven |= m << dr.lo;
      }
    }
    settledReads = saved;
    if (const uint64_t rest = maskOf(img.objects[o].width) & ~driven) {  // what nobody drives stays as it is
      a = Or(a, And(get(x.i64, cell), c64(rest)));
      b = Or(b, And(get(x.i64, at(cell, 8)), c64(rest)));
    }
    return Val{a, b};
  }
  Val readExpress(uint32_t o, LLVMValueRef elem) {  // elem: in range
    const uint32_t n = img.objects[o].count;
    if (apart.count(o)) {
      Val r = readExpress(o, uint32_t(0));
      for (uint32_t i = 1; i < n; ++i) {
        const Val one = readExpress(o, i);
        LLVMValueRef hit = LLVMBuildICmp(B(), LLVMIntEQ, elem, c64(i), "");
        r = Val{sel(hit, one.a, r.a), sel(hit, one.b, r.b)};
      }
      return r;
    }
    const CyclePlace& p0 = cycles->places.at({o, 0});
    std::vector<LLVMValueRef> offs, tiles, shifts;
    for (uint32_t i = 0; i < n; ++i) {
      const CyclePlace& p = cycles->places.at({o, i});
      offs.push_back(c64(p.offset)), tiles.push_back(x.ci32(p.tile)), shifts.push_back(LLVMConstInt(x.i8, p.shift, 0));
    }
    auto pick = [&](std::vector<LLVMValueRef>& v, LLVMTypeRef ty) {
      return LLVMBuildLoad2(
          B(), ty,
          LLVMBuildGEP2(B(), ty, x.privateConstant(LLVMConstArray2(ty, v.data(), v.size()), ".places"), &elem, 1, ""),
          "");
    };
    if (p0.view != ~0u) viewExpress(p0, pick(tiles, x.i32));
    return loadPlace(p0, pick(offs, x.i64), LLVMBuildZExt(B(), pick(shifts, x.i8), x.i64, ""));
  }

  // ---- values ----
  Val load(uint32_t obj) {
    if (lanes) return batchLoad(obj);
    if (xp) {
      if (auto it = xp->vars.find(obj); it != xp->vars.end()) {
        const bool was = settledReads && it->second.sa;
        return Val{get(x.i64, was ? it->second.sa : it->second.a), get(x.i64, was ? it->second.sb : it->second.b)};
      }
      if (isDerived(obj)) return readExpress(obj, uint32_t(0));
    }
    touch(obj, c64(0));
    LLVMValueRef vals = LLVMBuildLoad2(B(), x.ptr, hotField(offsetof(dig::vd_hot, vals)), "vals");
    LLVMValueRef cell = cellAt(vals, obj, sizeof(LogicVec), planeOffset());
    return Val{LLVMBuildLoad2(B(), x.i64, cell, "a"), LLVMBuildLoad2(B(), x.i64, at(cell, 8), "b")};
  }
  LLVMValueRef sext(LLVMValueRef v, uint32_t w) {
    if (w >= 64) return v;
    LLVMValueRef s = cv(64 - w);
    return LLVMBuildAShr(B(), LLVMBuildShl(B(), v, s, ""), s, "");
  }
  LLVMValueRef sel(LLVMValueRef c, LLVMValueRef t, LLVMValueRef f) { return LLVMBuildSelect(B(), c, t, f, ""); }
  LLVMValueRef ne0(LLVMValueRef v) { return LLVMBuildICmp(B(), LLVMIntNE, v, cv(0), ""); }
  LLVMValueRef eq0(LLVMValueRef v) { return LLVMBuildICmp(B(), LLVMIntEQ, v, cv(0), ""); }
  LLVMValueRef And(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildAnd(B(), p, q, ""); }
  LLVMValueRef Or(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildOr(B(), p, q, ""); }
  LLVMValueRef Xor(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildXor(B(), p, q, ""); }
  LLVMValueRef Not(LLVMValueRef p) { return LLVMBuildNot(B(), p, ""); }
  LLVMValueRef zext(LLVMValueRef i1v) { return LLVMBuildZExt(B(), i1v, vt, ""); }

  // A one-bit result from (is one, is zero); neither: x.
  Val bit3(LLVMValueRef one, LLVMValueRef zero) {
    LLVMValueRef nz = LLVMBuildNot(B(), zero, "");
    LLVMValueRef unk = LLVMBuildAnd(B(), nz, LLVMBuildNot(B(), one, ""), "");
    return Val{zext(nz), zext(unk)};
  }
  // lv::truth (redOr): one when a bit is a known 1, zero when every bit is a known 0.
  void truth(Val v, LLVMValueRef& one, LLVMValueRef& zero) {
    one = ne0(And(v.a, Not(v.b)));
    zero = eq0(Or(v.a, v.b));
  }
  // The truth of a vector or real operand (ExprEval::evalCond): (is one, is zero).
  void truthOf(uint32_t id, LLVMValueRef& one, LLVMValueRef& zero) {
    if (img.exprs[id].isReal()) {
      one = LLVMBuildFCmp(B(), LLVMRealUNE, rex(id), LLVMConstReal(x.f64, 0.0), "");
      zero = Not(one);
      return;
    }
    truth(ex(id), one, zero);
  }
  // lv::toReal of a value of width w.
  LLVMValueRef toReal(Val v, uint32_t w, bool sgn) {
    LLVMValueRef known = And(v.a, Not(v.b));
    if (!sgn) return LLVMBuildUIToFP(B(), known, x.f64, "");
    LLVMValueRef neg = ne0(And(known, cv(uint64_t(1) << (w - 1))));
    LLVMValueRef mag = sel(neg, And(LLVMBuildNeg(B(), known, ""), cv(maskOf(w))), known);
    LLVMValueRef r = LLVMBuildUIToFP(B(), mag, x.f64, "");
    return sel(neg, LLVMBuildFNeg(B(), r, ""), r);
  }
  // lv::select(v, off, w) of a value of width wb: bits outside it are x.
  Val select(Val v, LLVMValueRef off, uint32_t w, uint32_t wb) {
    LLVMValueRef m = cv(maskOf(w));
    auto dynMask = [&](LLVMValueRef n) {  // the n low bits, n in [0, 64]
      LLVMValueRef big = LLVMBuildICmp(B(), LLVMIntUGE, n, cv(64), "");
      LLVMValueRef sh = LLVMBuildShl(B(), cv(1), sel(big, cv(0), n), "");
      return sel(big, cv(~uint64_t(0)), LLVMBuildSub(B(), sh, cv(1), ""));
    };
    auto clamp = [&](LLVMValueRef n) {  // into [0, 64]
      LLVMValueRef lo = sel(LLVMBuildICmp(B(), LLVMIntSLT, n, cv(0), ""), cv(0), n);
      return sel(LLVMBuildICmp(B(), LLVMIntSGT, lo, cv(64), ""), cv(64), lo);
    };
    LLVMValueRef neg = LLVMBuildICmp(B(), LLVMIntSLT, off, cv(0), "");
    LLVMValueRef negOff = LLVMBuildNeg(B(), off, "");
    LLVMValueRef hiIn = clamp(LLVMBuildSub(B(), cv(wb), off, ""));  // result bits below wb - off come from v ...
    LLVMValueRef loOut = clamp(negOff);                             // ... and not those below -off
    LLVMValueRef inside = And(And(dynMask(hiIn), Not(dynMask(loOut))), m);
    auto shift = [&](LLVMValueRef p) {
      LLVMValueRef right =
          sel(LLVMBuildICmp(B(), LLVMIntUGE, off, cv(64), ""), cv(0), LLVMBuildLShr(B(), p, And(off, cv(63)), ""));
      LLVMValueRef left =
          sel(LLVMBuildICmp(B(), LLVMIntUGE, negOff, cv(64), ""), cv(0), LLVMBuildShl(B(), p, And(negOff, cv(63)), ""));
      return sel(neg, left, right);
    };
    LLVMValueRef outside = And(Not(inside), m);
    return Val{Or(And(shift(v.a), inside), outside), Or(And(shift(v.b), inside), outside)};
  }
  // An index as ExprEval::evalInt reads it: its value, and whether it is known.
  LLVMValueRef index(uint32_t id, LLVMValueRef& known) {
    Val v = ex(id);
    known = eq0(v.b);
    const Expr& e = img.exprs[id];
    return e.isSigned() ? sext(v.a, e.width) : v.a;
  }
  LLVMValueRef alloca2() {  // two words in the entry block
    LLVMBasicBlockRef entry = LLVMGetEntryBasicBlock(fn);
    LLVMBuilderRef eb = LLVMCreateBuilderInContext(x.c);
    LLVMValueRef first = LLVMGetFirstInstruction(entry);
    if (first)
      LLVMPositionBuilderBefore(eb, first);
    else
      LLVMPositionBuilderAtEnd(eb, entry);
    LLVMValueRef buf = LLVMBuildAlloca(eb, LLVMArrayType2(x.i64, 2), "planes");
    LLVMDisposeBuilder(eb);
    return buf;
  }
  Val allX(uint32_t w) { return Val{cv(maskOf(w)), cv(maskOf(w))}; }
  Val arith(LLVMValueRef unk, LLVMValueRef r, uint32_t w) {
    LLVMValueRef m = cv(maskOf(w));
    return Val{sel(unk, m, And(r, m)), sel(unk, m, cv(0))};
  }

  Val ex(uint32_t id) {
    if (!compiled(id)) return fallback(id);
    const Expr& e = img.exprs[id];
    uint32_t w = e.width;
    LLVMValueRef m = cv(maskOf(w));
    switch (e.op) {
      case EOp::Const: {
        const LogicVec& c = img.consts[e.a];
        return Val{cv(c.a()[0]), cv(c.b()[0])};
      }
      case EOp::Read: return load(rep(e.a));
      case EOp::Resize: {
        Val v = ex(e.a);
        uint32_t wo = img.exprs[e.a].width;
        if (w <= wo) return Val{And(v.a, m), And(v.b, m)};
        if (e.isSigned()) return Val{And(sext(v.a, wo), m), And(sext(v.b, wo), m)};
        return v;
      }
      case EOp::BitNot: {
        Val v = ex(e.a);
        return Val{And(Or(Not(v.a), v.b), m), v.b};
      }
      case EOp::BitAnd:
      case EOp::BitOr: {
        Val p = ex(e.a), q = ex(e.b);
        LLVMValueRef p1 = And(p.a, Not(p.b)), q1 = And(q.a, Not(q.b));
        LLVMValueRef p0 = And(Not(p.a), Not(p.b)), q0 = And(Not(q.a), Not(q.b));
        LLVMValueRef one = e.op == EOp::BitAnd ? And(p1, q1) : Or(p1, q1);
        LLVMValueRef zero = e.op == EOp::BitAnd ? Or(p0, q0) : And(p0, q0);
        LLVMValueRef unk = And(Not(Or(one, zero)), m);
        return Val{And(Or(one, unk), m), unk};
      }
      case EOp::BitXor:
      case EOp::BitXnor: {
        Val p = ex(e.a), q = ex(e.b);
        LLVMValueRef unk = Or(p.b, q.b);
        LLVMValueRef v = Xor(p.a, q.a);
        if (e.op == EOp::BitXnor) v = Not(v);
        return Val{And(Or(v, unk), m), unk};
      }
      case EOp::Neg: {
        Val v = ex(e.a);
        return arith(ne0(v.b), LLVMBuildNeg(B(), v.a, ""), w);
      }
      case EOp::Add:
      case EOp::Sub:
      case EOp::Mul: {
        Val p = ex(e.a), q = ex(e.b);
        LLVMValueRef r = e.op == EOp::Add   ? LLVMBuildAdd(B(), p.a, q.a, "")
                         : e.op == EOp::Sub ? LLVMBuildSub(B(), p.a, q.a, "")
                                            : LLVMBuildMul(B(), p.a, q.a, "");
        return arith(ne0(Or(p.b, q.b)), r, w);
      }
      case EOp::Div:
      case EOp::Mod: {  // lv::divmod: magnitudes divided, signs after (toward zero; the remainder takes the
                        // dividend's); by 0: x
        Val p = ex(e.a), q = ex(e.b);
        bool sgn = e.isSigned();
        LLVMValueRef top = cv(uint64_t(1) << (w - 1));
        LLVMValueRef nx = sgn ? ne0(And(p.a, top)) : nullptr, ny = sgn ? ne0(And(q.a, top)) : nullptr;
        LLVMValueRef mx = sgn ? sel(nx, And(LLVMBuildNeg(B(), p.a, ""), m), p.a) : p.a;
        LLVMValueRef my = sgn ? sel(ny, And(LLVMBuildNeg(B(), q.a, ""), m), q.a) : q.a;
        LLVMValueRef zero = eq0(my);
        LLVMValueRef safe = sel(zero, cv(1), my);
        LLVMValueRef r;
        if (e.op == EOp::Div) {
          r = LLVMBuildUDiv(B(), mx, safe, "");
          if (sgn) r = sel(Xor(nx, ny), LLVMBuildNeg(B(), r, ""), r);
        } else {
          r = LLVMBuildURem(B(), mx, safe, "");
          if (sgn) r = sel(nx, LLVMBuildNeg(B(), r, ""), r);
        }
        return arith(Or(ne0(Or(p.b, q.b)), zero), r, w);
      }
      case EOp::Lt:
      case EOp::Le:
      case EOp::Gt:
      case EOp::Ge: {
        if (e.c == 2) {
          LLVMValueRef p = rex(e.a), q = rex(e.b);
          LLVMRealPredicate pred = e.op == EOp::Lt   ? LLVMRealOLT
                                   : e.op == EOp::Le ? LLVMRealOLE
                                   : e.op == EOp::Gt ? LLVMRealOGT
                                                     : LLVMRealOGE;
          return Val{zext(LLVMBuildFCmp(B(), pred, p, q, "")), cv(0)};
        }
        Val p = ex(e.a), q = ex(e.b);
        uint32_t wo = img.exprs[e.a].width;
        bool sgn = e.c == 1;
        LLVMValueRef pa = sgn ? sext(p.a, wo) : p.a, qa = sgn ? sext(q.a, wo) : q.a;
        LLVMIntPredicate pred = e.op == EOp::Lt   ? (sgn ? LLVMIntSLT : LLVMIntULT)
                                : e.op == EOp::Le ? (sgn ? LLVMIntSLE : LLVMIntULE)
                                : e.op == EOp::Gt ? (sgn ? LLVMIntSGT : LLVMIntUGT)
                                                  : (sgn ? LLVMIntSGE : LLVMIntUGE);
        LLVMValueRef r = zext(LLVMBuildICmp(B(), pred, pa, qa, ""));
        LLVMValueRef unk = ne0(Or(p.b, q.b));
        return Val{sel(unk, cv(1), r), sel(unk, cv(1), cv(0))};
      }
      case EOp::Eq:
      case EOp::Ne: {
        if (e.c == 2) {
          LLVMValueRef r = LLVMBuildFCmp(B(), e.op == EOp::Eq ? LLVMRealOEQ : LLVMRealUNE, rex(e.a), rex(e.b), "");
          return Val{zext(r), cv(0)};
        }
        Val p = ex(e.a), q = ex(e.b);
        LLVMValueRef unk = Or(p.b, q.b);
        LLVMValueRef differ = ne0(And(Xor(p.a, q.a), Not(unk)));
        LLVMValueRef anyUnk = ne0(unk);
        // eq: 0 when two known bits differ, else x when a bit is unknown, else 1.
        LLVMValueRef isX = And(Not(differ), anyUnk);
        LLVMValueRef eqOne = And(Not(differ), Not(anyUnk));
        LLVMValueRef one = e.op == EOp::Eq ? eqOne : differ;
        LLVMValueRef zero = e.op == EOp::Eq ? differ : eqOne;
        (void)isX;
        return bit3(one, zero);
      }
      case EOp::CaseEq:
      case EOp::CaseNe: {
        Val p = ex(e.a), q = ex(e.b);
        LLVMValueRef same =
            And(LLVMBuildICmp(B(), LLVMIntEQ, p.a, q.a, ""), LLVMBuildICmp(B(), LLVMIntEQ, p.b, q.b, ""));
        if (e.op == EOp::CaseNe) same = Not(same);
        return Val{zext(same), cv(0)};
      }
      case EOp::LogNot: {
        LLVMValueRef one, zero;
        truthOf(e.a, one, zero);
        return bit3(zero, one);
      }
      case EOp::LogAnd:
      case EOp::LogOr: {
        LLVMValueRef p1, p0, q1, q0;
        truthOf(e.a, p1, p0);
        truthOf(e.b, q1, q0);
        if (e.op == EOp::LogAnd) return bit3(And(p1, q1), Or(p0, q0));
        return bit3(Or(p1, q1), And(p0, q0));
      }
      case EOp::RedAnd:
      case EOp::RedNand:
      case EOp::RedOr:
      case EOp::RedNor:
      case EOp::RedXor:
      case EOp::RedXnor: {
        Val v = ex(e.a);
        uint64_t mo = maskOf(img.exprs[e.a].width);
        LLVMValueRef one, zero;
        if (e.op == EOp::RedAnd || e.op == EOp::RedNand) {
          zero = ne0(And(And(Not(v.a), Not(v.b)), cv(mo)));
          one = And(Not(zero), eq0(v.b));
        } else if (e.op == EOp::RedOr || e.op == EOp::RedNor) {
          truth(v, one, zero);
        } else {
          LLVMValueRef known = eq0(v.b);
          LLVMTypeRef ty = vt;
          LLVMValueRef ctpop = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID("llvm.ctpop", 10), &ty, 1);
          LLVMValueRef args[] = {v.a};
          LLVMValueRef pop = LLVMBuildCall2(B(), LLVMFunctionType(x.i64, &ty, 1, 0), ctpop, args, 1, "");
          LLVMValueRef odd = ne0(And(pop, cv(1)));
          one = And(known, odd);
          zero = And(known, Not(odd));
        }
        bool inv = e.op == EOp::RedNand || e.op == EOp::RedNor || e.op == EOp::RedXnor;
        return inv ? bit3(zero, one) : bit3(one, zero);
      }
      case EOp::Cond: {
        LLVMValueRef c1, c0;
        truthOf(e.a, c1, c0);
        Val t = ex(e.b), f = ex(e.c);
        LLVMValueRef unk = And(Or(Or(t.b, f.b), Xor(t.a, f.a)), m);
        Val merged{Or(t.a, unk), unk};
        return Val{sel(c1, t.a, sel(c0, f.a, merged.a)), sel(c1, t.b, sel(c0, f.b, merged.b))};
      }
      case EOp::Shl:
      case EOp::AShl:
      case EOp::Shr:
      case EOp::AShr: {
        Val v = ex(e.a), n = ex(e.b);
        LLVMValueRef unk = ne0(n.b);
        LLVMValueRef big = LLVMBuildICmp(B(), LLVMIntUGE, n.a, cv(w), "");
        LLVMValueRef amt = sel(LLVMBuildICmp(B(), LLVMIntUGT, n.a, cv(63), ""), cv(63), n.a);
        Val r;
        if (e.op == EOp::Shl || e.op == EOp::AShl) {
          r = Val{sel(big, cv(0), And(LLVMBuildShl(B(), v.a, amt, ""), m)),
                  sel(big, cv(0), And(LLVMBuildShl(B(), v.b, amt, ""), m))};
        } else if (e.op == EOp::AShr && e.isSigned()) {
          r = Val{And(LLVMBuildAShr(B(), sext(v.a, w), amt, ""), m), And(LLVMBuildAShr(B(), sext(v.b, w), amt, ""), m)};
        } else {
          r = Val{sel(big, cv(0), LLVMBuildLShr(B(), v.a, amt, "")), sel(big, cv(0), LLVMBuildLShr(B(), v.b, amt, ""))};
        }
        return Val{sel(unk, m, r.a), sel(unk, m, r.b)};
      }
      case EOp::PartSel: {
        Val v = ex(e.a);
        int64_t lo = static_cast<int32_t>(e.b);
        uint32_t wb = img.exprs[e.a].width;
        if (lo >= 0 && lo + int64_t(w) <= int64_t(wb)) {
          LLVMValueRef s = cv(static_cast<uint64_t>(lo));
          return Val{And(LLVMBuildLShr(B(), v.a, s, ""), m), And(LLVMBuildLShr(B(), v.b, s, ""), m)};
        }
        return select(v, cv(static_cast<uint64_t>(lo)), w, wb);
      }
      case EOp::IdxPartSel: {
        Val v = ex(e.a);
        LLVMValueRef known;
        LLVMValueRef i = index(e.b, known);
        elab::Dim d = elab::dimAt(img.extra, e.c);
        bool down = img.extra[e.c + 4] != 0;
        LLVMValueRef low = down ? LLVMBuildSub(B(), i, cv(w - 1), "") : i;
        LLVMValueRef off = d.left >= d.right ? LLVMBuildSub(B(), low, cv(static_cast<uint64_t>(d.right)), "")
                                             : LLVMBuildSub(B(), cv(static_cast<uint64_t>(d.right)),
                                                            LLVMBuildAdd(B(), low, cv(w - 1), ""), "");
        Val r = select(v, off, w, img.exprs[e.a].width);
        return Val{sel(known, r.a, m), sel(known, r.b, m)};
      }
      case EOp::ReadElem: {
        uint32_t o = rep(e.a);
        const elab::Decl& d = img.objects[o];
        auto [elem, good] = element(o, e.b);
        if (xp && isDerived(o)) {
          if (uint32_t fixed; dig::constantElement(img, o, e.b, fixed))
            return fixed < d.count ? readExpress(o, fixed) : Val{m, m};
          Val v = readExpress(o, elem);
          return Val{sel(good, v.a, m), sel(good, v.b, m)};
        }
        if (!lanes) touch(o, elem);
        LLVMValueRef cell = elementCell(o, elem);
        LLVMValueRef ca = LLVMBuildLoad2(B(), x.i64, cell, ""), cb = LLVMBuildLoad2(B(), x.i64, at(cell, 8), "");
        return Val{sel(good, ca, m), sel(good, cb, m)};
      }
      case EOp::ToVec: {
        LLVMValueRef r = rex(e.a);
        LLVMValueRef buf = alloca2();
        LLVMValueRef args[] = {r, x.ci32(w), buf};
        LLVMBuildCall2(B(), fromRealTy, fromRealFn, args, 3, "");
        return Val{LLVMBuildLoad2(B(), x.i64, buf, ""), LLVMBuildLoad2(B(), x.i64, at(buf, 8), "")};
      }
      case EOp::SysCall: {
        auto sys = static_cast<dig::Sys>(e.a);
        if (sys == dig::Sys::Time || sys == dig::Sys::Stime) {
          LLVMValueRef args[] = {h};
          LLVMValueRef t = LLVMBuildCall2(B(), timeTy, timeFn, args, 1, "");
          return Val{And(t, m), cv(0)};
        }
        if (sys == dig::Sys::Random) {
          if (xp) return Val{drawn(draws.at(id)), c64(0)};
          LLVMValueRef buf = alloca2(), args[] = {h, exprId(id), buf};
          LLVMBuildCall2(B(), evalTy, evalFn, args, 3, "");
          return Val{LLVMBuildLoad2(B(), x.i64, buf, ""), LLVMBuildLoad2(B(), x.i64, at(buf, 8), "")};
        }
        // $signed / $unsigned: the operand's bits, sized as the call (ExprEval::evalVec).
        uint32_t a = img.extra[e.b + 1];
        Val v = ex(a);
        uint32_t wo = img.exprs[a].width;
        if (w <= wo) return Val{And(v.a, m), And(v.b, m)};
        if (e.isSigned()) return Val{And(sext(v.a, wo), m), And(sext(v.b, wo), m)};
        return v;
      }
      case EOp::BitSel: {
        Val v = ex(e.a), i = ex(e.b);
        const Expr& ie = img.exprs[e.b];
        elab::Dim d = elab::dimAt(img.extra, e.c);
        LLVMValueRef idx = ie.isSigned() ? sext(i.a, ie.width) : i.a;
        int64_t lo = std::min(d.left, d.right), hi = std::max(d.left, d.right);
        LLVMValueRef inRange = And(LLVMBuildICmp(B(), LLVMIntSGE, idx, cv(static_cast<uint64_t>(lo)), ""),
                                   LLVMBuildICmp(B(), LLVMIntSLE, idx, cv(static_cast<uint64_t>(hi)), ""));
        LLVMValueRef off = d.left >= d.right ? LLVMBuildSub(B(), idx, cv(static_cast<uint64_t>(d.right)), "")
                                             : LLVMBuildSub(B(), cv(static_cast<uint64_t>(d.right)), idx, "");
        LLVMValueRef safe = sel(inRange, And(off, cv(63)), cv(0));
        LLVMValueRef bitA = And(LLVMBuildLShr(B(), v.a, safe, ""), cv(1)),
                     bitB = And(LLVMBuildLShr(B(), v.b, safe, ""), cv(1));
        LLVMValueRef good = And(inRange, eq0(i.b));
        return Val{sel(good, bitA, cv(1)), sel(good, bitB, cv(1))};
      }
      case EOp::Concat: {
        LLVMValueRef a = cv(0), b = cv(0);
        uint32_t n = img.extra[e.a];
        for (uint32_t k = 0; k < n; ++k) {
          uint32_t p = img.extra[e.a + 1 + k];
          uint32_t wp = img.exprs[p].width;
          Val v = ex(p);
          if (k) {
            a = LLVMBuildShl(B(), a, cv(wp), "");
            b = LLVMBuildShl(B(), b, cv(wp), "");
          }
          a = Or(a, v.a);
          b = Or(b, v.b);
        }
        return Val{a, b};
      }
      case EOp::Resolve: {  // (as elab::ExprEval::evalVec)
        const LLVMValueRef all = cv(e.width >= 64 ? ~uint64_t(0) : (uint64_t(1) << e.width) - 1), zero = cv(0);
        LLVMValueRef s0 = zero, s1 = zero, p0 = zero, p1 = zero;
        auto Not1 = [&](LLVMValueRef v) {
          return LLVMBuildXor(B(), v, all, "");
        };
        for (uint32_t i = 0; i < img.extra[e.a]; i += 2) {
          const uint32_t en = img.extra[e.a + 2 + i];
          const Val v = ex(img.extra[e.a + 1 + i]);
          LLVMValueRef one = And(v.a, Not1(v.b)), nil = Not1(Or(v.a, v.b)), x1 = And(v.a, v.b);
          if (img.exprs[en].op == EOp::Empty) {
            s1 = Or(s1, one), s0 = Or(s0, nil), p0 = Or(p0, x1), p1 = Or(p1, x1);
            continue;
          }
          const Val g = ex(en);  // (one bit)
          LLVMValueRef on = And(g.a, LLVMBuildXor(B(), g.b, cv(1), "")), dim = g.b;
          s1 = Or(s1, And(on, one)), s0 = Or(s0, And(on, nil));
          p1 = Or(p1, Or(And(on, v.b), And(dim, Not1(nil)))), p0 = Or(p0, Or(And(on, v.b), And(dim, Not1(one))));
        }
        LLVMValueRef one = And(s1, Not1(Or(s0, p0))), nil = And(s0, Not1(Or(s1, p1))),
                     none = Not1(Or(Or(s0, s1), Or(p0, p1)));
        if (e.c == 1) one = Not1(Or(s0, p0)), none = zero;
        if (e.c == 2) nil = Not1(Or(s1, p1)), none = zero;
        if (e.c == 3) nil = s0;
        if (e.c == 4) one = s1;
        LLVMValueRef x1 = Not1(Or(Or(one, nil), none));
        return Val{Or(one, x1), Or(none, x1)};
      }
      case EOp::Repl: {
        Val v = ex(e.b);
        uint32_t wi = img.exprs[e.b].width;
        LLVMValueRef a = cv(0), b = cv(0);
        for (uint32_t k = 0; k < e.a; ++k) {
          if (k) {
            a = LLVMBuildShl(B(), a, cv(wi), "");
            b = LLVMBuildShl(B(), b, cv(wi), "");
          }
          a = Or(a, v.a);
          b = Or(b, v.b);
        }
        return Val{a, b};
      }
      default: return fallback(id);
    }
  }

  // A real expression: compiled, or the kernel's ExprEval::evalReal.
  LLVMValueRef rex(uint32_t id) {
    const Expr& e = img.exprs[id];
    if (!realCompiled(id)) {
      LLVMValueRef args[] = {h, exprId(id)};
      ++evaluatedExprs;
      return LLVMBuildCall2(B(), evalRealTy, evalRealFn, args, 2, "");
    }
    switch (e.op) {
      case EOp::RealConst: return LLVMConstReal(x.f64, img.realConsts[e.a]);
      case EOp::Read: {
        LLVMValueRef reals = LLVMBuildLoad2(B(), x.ptr, hotField(offsetof(dig::vd_hot, reals)), "reals");
        return LLVMBuildLoad2(B(), x.f64, cellAt(reals, rep(e.a), 8, 0), "");
      }
      case EOp::ToReal: return toReal(ex(e.a), img.exprs[e.a].width, img.exprs[e.a].isSigned());
      case EOp::Neg: return LLVMBuildFNeg(B(), rex(e.a), "");
      case EOp::Add: return LLVMBuildFAdd(B(), rex(e.a), rex(e.b), "");
      case EOp::Sub: return LLVMBuildFSub(B(), rex(e.a), rex(e.b), "");
      case EOp::Mul: return LLVMBuildFMul(B(), rex(e.a), rex(e.b), "");
      case EOp::Div: return LLVMBuildFDiv(B(), rex(e.a), rex(e.b), "");
      case EOp::Cond: {
        LLVMValueRef c1, c0;
        truthOf(e.a, c1, c0);
        LLVMValueRef t = rex(e.b), f = rex(e.c);
        return sel(c1, t, sel(c0, f, LLVMConstReal(x.f64, 0.0)));
      }
      default: {  // $realtime
        LLVMValueRef args[] = {h};
        return LLVMBuildCall2(B(), realtimeTy, realtimeFn, args, 1, "");
      }
    }
  }

  // The kernel evaluates it (ExprEval over the same storage).
  Val fallback(uint32_t id) {
    ++evaluatedExprs;
    LLVMValueRef buf = alloca2();
    LLVMValueRef args[] = {h, exprId(id), buf};
    LLVMBuildCall2(B(), evalTy, evalFn, args, 3, "");
    return Val{LLVMBuildLoad2(B(), x.i64, buf, "a"), LLVMBuildLoad2(B(), x.i64, at(buf, 8), "b")};
  }

  // The truth of a condition (9.4): known nonzero.
  LLVMValueRef cond(uint32_t id) {
    if (condCompiled(id)) {
      LLVMValueRef one, zero;
      truthOf(id, one, zero);
      return one;
    }
    LLVMValueRef args[] = {h, exprId(id)};
    return LLVMBuildICmp(B(), LLVMIntNE, LLVMBuildCall2(B(), condTy, condFn, args, 2, ""), x.ci32(0), "");
  }

  // ---- writes ----
  // A whole vector variable of at most 64 bits in static storage: the compiled code writes
  // it (Rt::writeBits), unless an assign or force may hold something.
  bool directTarget(const dig::LVal& l) const {
    if (l.op != dig::LOp::Whole || l.isReal || l.obj == kNone32 || l.index != kNone32) return false;
    uint32_t o = rep(l.obj);
    const elab::Decl& d = img.objects[o];
    return !d.isAuto && d.kind == elab::ObjKind::Var && d.width <= 64 && d.width == l.width &&
           img.objRt[o].slot != kNone32 && (!derived || derived->empty() || !(*derived)[o]) &&
           !img.accessVarWatch.contains(
               o);  // Verilog-AMS 9.22.5: every write to it is a driver update (src/dig/driver_access.cpp)
  }
  bool quietPart(const dig::LVal& l, int64_t& lo) const {  // bits of such a one, at a place known here
    if ((l.op != dig::LOp::Bit && l.op != dig::LOp::Part) || l.isReal || l.obj == kNone32 || l.index != kNone32 ||
        !img.plan.quiet(rep(l.obj)))
      return false;
    const elab::Decl& d = img.objects[rep(l.obj)];
    if (d.isAuto || d.kind != elab::ObjKind::Var || d.width > 64 || img.objRt[rep(l.obj)].slot == kNone32 ||
        (derived && !derived->empty() && (*derived)[rep(l.obj)]))
      return false;
    lo = static_cast<int32_t>(l.a);
    if (l.op == dig::LOp::Bit) {
      const Expr& i = img.exprs[l.a];
      if (i.op != EOp::Const || i.width > 63 || img.consts[i.a].b()[0]) return false;
      int64_t v = static_cast<int64_t>(img.consts[i.a].a()[0]);
      if (i.isSigned() && v >> (i.width - 1) & 1) v -= int64_t(1) << i.width;
      lo = d.range.offset(v);
    }
    return lo >= 0 && lo + int64_t(l.width) <= int64_t(d.width);
  }
  void storePart(uint32_t o, uint32_t lo, uint32_t w, Val v) {
    LLVMValueRef cell = cellAt(LLVMBuildLoad2(B(), x.ptr, hotField(offsetof(dig::vd_hot, vals)), "vals"), o,
                               sizeof(LogicVec), planeOffset());
    auto put = [&](LLVMValueRef p, LLVMValueRef bits) {
      LLVMValueRef was = LLVMBuildLoad2(B(), x.i64, p, "");
      LLVMBuildStore(
          B(), Or(And(was, c64(~(maskOf(w) << lo))), LLVMBuildShl(B(), And(bits, c64(maskOf(w))), c64(lo), "")), p);
    };
    put(cell, v.a), put(at(cell, 8), v.b);
  }
  void storeWhole(const dig::LVal& l, Val v, uint32_t vw, uint32_t lval) {
    uint32_t o = rep(l.obj), w = l.width;
    if (vw > w) v = Val{And(v.a, c64(maskOf(w))), And(v.b, c64(maskOf(w)))};
    if (img.plan.quiet(o)) {
      LLVMValueRef cell = cellAt(LLVMBuildLoad2(B(), x.ptr, hotField(offsetof(dig::vd_hot, vals)), "vals"), o,
                                 sizeof(LogicVec), planeOffset());
      LLVMBuildStore(B(), v.a, cell);
      LLVMBuildStore(B(), v.b, at(cell, 8));
      return;
    }
    LLVMBasicBlockRef held = block("held"), fast = block("fast"), write = block("write"), done = block("written");
    LLVMValueRef hArgs[] = {h};
    LLVMValueRef any = LLVMBuildCall2(B(), overridesTy, overridesFn, hArgs, 1, "");
    LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntNE, any, x.ci32(0), ""), held, fast);
    LLVMPositionBuilderAtEnd(B(), held);
    LLVMValueRef args[] = {h, lvalId(lval), v.a, v.b, x.ci32(vw > w ? w : vw)};
    LLVMBuildCall2(B(), assignBitsTy, assignBitsFn, args, 5, "");
    LLVMBuildBr(B(), done);
    LLVMPositionBuilderAtEnd(B(), fast);
    LLVMValueRef vals = LLVMBuildLoad2(B(), x.ptr, hotField(offsetof(dig::vd_hot, vals)), "vals");
    LLVMValueRef cell = cellAt(vals, o, sizeof(LogicVec), planeOffset());
    LLVMValueRef ca = LLVMBuildLoad2(B(), x.i64, cell, ""), cb = LLVMBuildLoad2(B(), x.i64, at(cell, 8), "");
    LLVMValueRef same = And(LLVMBuildICmp(B(), LLVMIntEQ, ca, v.a, ""), LLVMBuildICmp(B(), LLVMIntEQ, cb, v.b, ""));
    LLVMBuildCondBr(B(), same, done, write);
    LLVMPositionBuilderAtEnd(B(), write);
    LLVMBuildStore(B(), v.a, cell);
    LLVMBuildStore(B(), v.b, at(cell, 8));
    LLVMValueRef cArgs[] = {h, objId(o)};
    LLVMBuildCall2(B(), changedTy, changedFn, cArgs, 2, "");
    LLVMBuildBr(B(), done);
    LLVMPositionBuilderAtEnd(B(), done);
  }

  // ---- bodies ----
  LLVMValueRef caseHit(uint8_t kind, Val s,
                       Val v) {  // lv::caseMatch: casex (2) ignores x and z bits of either side, casez (1) z bits
    if (kind == 0) return And(LLVMBuildICmp(B(), LLVMIntEQ, s.a, v.a, ""), LLVMBuildICmp(B(), LLVMIntEQ, s.b, v.b, ""));
    LLVMValueRef dont = kind == 2 ? Or(s.b, v.b) : Or(And(Not(s.a), s.b), And(Not(v.a), v.b));
    return eq0(And(Or(Xor(s.a, v.a), Xor(s.b, v.b)), Not(dont)));
  }
  void storePc(uint32_t pc) { LLVMBuildStore(B(), x.ci32(pc), at(th, offsetof(dig::Thread, pc))); }
  void ret(int32_t v) { LLVMBuildRet(B(), x.ci32(static_cast<uint32_t>(v))); }
  void count() {
    if (xp) return;
    LLVMValueRef p = hotField(offsetof(dig::vd_hot, statements));
    LLVMBuildStore(B(), LLVMBuildAdd(B(), LLVMBuildLoad2(B(), x.i64, p, ""), c64(1), ""), p);
  }
  void setScope(uint32_t scope) {
    if (xp) return;
    LLVMBuildStore(B(), scopeId(scope), hotField(offsetof(dig::vd_hot, curScope)));
  }
  LLVMValueRef overBudget() {
    LLVMValueRef s = LLVMBuildLoad2(B(), x.i64, hotField(offsetof(dig::vd_hot, statements)), "");
    LLVMValueRef b = LLVMBuildLoad2(B(), x.i64, hotField(offsetof(dig::vd_hot, stepBudget)), "");
    return LLVMBuildICmp(B(), LLVMIntUGT, s, b, "");
  }
  // After an instruction that went on to `pc` (Sim::step returned true; `checkFinished`:
  // it returned !finished; `back`: to an earlier statement): stop when the run is over, report a runaway, else go on.
  void cont(uint32_t pc, LLVMBasicBlockRef target, bool checkFinished, bool back) {
    if (xp) {  // nothing it does ends the run; a loop that never waits goes back to the body, which counts
      if (pc <= xp->at) {
        LLVMValueRef s = LLVMBuildAdd(B(), get(x.i64, xp->steps), c64(xp->at - pc + 1), "");
        set(xp->steps, s);
        LLVMBasicBlockRef go = block("again");
        LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntULT, s, c64(100000), ""), go, leaveAt(pc, *xpBack));
        LLVMPositionBuilderAtEnd(B(), go);
      }
      LLVMBuildBr(B(), target);
      return;
    }
    if (checkFinished) {
      LLVMValueRef f = LLVMBuildLoad2(B(), x.i8, hotField(offsetof(dig::vd_hot, finished)), "");
      LLVMBasicBlockRef stop = block("stop"), go = block("go");
      LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntNE, f, LLVMConstInt(x.i8, 0, 0), ""), stop, go);
      LLVMPositionBuilderAtEnd(B(), stop);
      storePc(pc);
      ret(0);
      LLVMPositionBuilderAtEnd(B(), go);
    }
    if (!back) {  // (no runaway without a way back)
      LLVMBuildBr(B(), target);
      return;
    }
    LLVMBasicBlockRef spent = block("spent");
    LLVMBuildCondBr(B(), overBudget(), spent, target);
    LLVMPositionBuilderAtEnd(B(), spent);
    storePc(pc);
    ret(2);
  }
  // Whether evaluating it can end the run: a function it calls, or an error at run time.
  bool mayFinish(uint32_t id) const {
    bool some = false;
    dig::eachRead(
        img, id, [](uint32_t, uint32_t) {},
        [&](const Expr& e) { some = some || e.op == EOp::Call || e.op == EOp::SysCall || e.op == EOp::Mod; });
    return some;
  }
  std::map<uint32_t, std::set<uint32_t>> comesBack;  // per code: where the fused benches leave it (digital_fuse.h)

  const std::vector<LLVMBasicBlockRef>* xpBack = nullptr;  // the body's statements, for an express loop to leave to
  bool clocks = false;  // the program has components, whose cycles a clock's thread can run (Kernel::clockWindow)
  bool clockHead(uint32_t code, uint32_t pc) const {
    if (clocks)
      for (const dig::Plan::Clock& c : img.plan.clocks)
        if (c.code == code && c.head == pc) return true;
    return false;
  }
  LLVMValueRef relData = nullptr, relCode = nullptr, relExpr = nullptr;  // the tables of shared functions
  LLVMValueRef body(uint32_t k, const Canon* shared = nullptr) {
    const dig::Code& code = img.codes[k];
    LLVMTypeRef params[] = {x.ptr, x.ptr};
    fn = LLVMAddFunction(x.mod, std::format("vd_code_{}{}", shared ? "shared_" : "", k).c_str(),
                         LLVMFunctionType(x.i32, params, 2, 0));
    LLVMSetLinkage(fn, LLVMInternalLinkage);
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    h = LLVMGetParam(fn, 0);
    th = LLVMGetParam(fn, 1);
    LLVMBasicBlockRef entry = block("entry"), dispatch = block("dispatch"), end = block("end");
    LLVMPositionBuilderAtEnd(B(), entry);
    // The code this thread runs (a shared body serves several): its table, and what a step compares.
    LLVMValueRef codeId = LLVMBuildLoad2(B(), x.i32, at(th, offsetof(dig::Thread, code)), "code");
    rel = shared;
    tab = nullptr;
    if (shared) {
      LLVMValueRef ci = LLVMBuildZExt(B(), codeId, x.i64, "");
      LLVMValueRef off = LLVMBuildLoad2(B(), x.i32, LLVMBuildGEP2(B(), x.i32, relCode, &ci, 1, ""), "");
      LLVMValueRef o64 = LLVMBuildZExt(B(), off, x.i64, "");
      tab = LLVMBuildGEP2(B(), x.i32, relData, &o64, 1, "tab");
    }
    LLVMBuildBr(B(), dispatch);
    inBody = true;
    size_t n = code.ins.size();
    std::vector<LLVMBasicBlockRef> bb(n);
    for (size_t i = 0; i < n; ++i) bb[i] = block(std::format("i{}", i).c_str());
    // The loops with the kernels in them: written after the body, statement by statement, by the
    // same code. `inner[pc]`: where they come back to (past the way in, which is at a loop's head).
    std::vector<Express> express;
    if (!shared) express = findExpress(k);
    std::vector<LLVMBasicBlockRef> inner = bb;
    inner.push_back(end);
    auto expressAt = [&](uint32_t pc) -> Express* {
      for (Express& e : express)
        if (pc >= e.first && pc <= e.last) return &e;
      return nullptr;
    };
    auto target = [&](uint32_t pc) {
      if (xp) return pc >= xp->first && pc <= xp->last ? xp->bb[pc - xp->first] : leaveAt(pc, inner);
      return pc < n ? bb[pc] : end;
    };
    LLVMPositionBuilderAtEnd(B(), dispatch);
    LLVMValueRef pc = LLVMBuildLoad2(B(), x.i32, at(th, offsetof(dig::Thread, pc)), "pc");
    // Where it can come in: at its start, and where something stopped it or did a statement for it. (Every statement as
    // a place to come in keeps LLVM from taking any two together.) Elsewhere the interpreter goes on until it is at
    // one.
    LLVMBasicBlockRef between = block("between");
    LLVMValueRef sw = LLVMBuildSwitch(B(), pc, between, 16);
    std::vector<uint8_t> comesIn(n + 1, 0);
    auto comeIn = [&](uint32_t i) {
      if (i < n && !std::exchange(comesIn[i], 1)) LLVMAddCase(sw, x.ci32(i), bb[i]);
    };
    comeIn(0), comeIn(1);
    if (auto it = comesBack.find(k); it != comesBack.end())
      for (uint32_t i : it->second) comeIn(i);
    LLVMPositionBuilderAtEnd(B(), between);
    LLVMBasicBlockRef past = block("strange");
    LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntUGE, pc, x.ci32(static_cast<uint32_t>(n)), ""), end, past);
    LLVMPositionBuilderAtEnd(B(), end);  // past the last instruction: the body is done (Sim::step)
    LLVMValueRef dargs[] = {h, th};
    LLVMBuildCall2(B(), doneTy, doneFn, dargs, 2, "");
    ret(0);

    auto stepNow = [&] {  // ... at the thread's pc, and on from where that leaves it
      LLVMValueRef args[] = {h, th};
      LLVMValueRef r = LLVMBuildCall2(B(), stepTy, stepFn, args, 2, "");
      LLVMBasicBlockRef stopped = block("stopped"), went = block("went"), spent = block("spent"), same = block("same"),
                        other = block("other");
      LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntEQ, r, x.ci32(0), ""), stopped, went);
      LLVMPositionBuilderAtEnd(B(), stopped);
      ret(0);
      LLVMPositionBuilderAtEnd(B(), went);
      LLVMBuildCondBr(B(), overBudget(), spent, same);
      LLVMPositionBuilderAtEnd(B(), spent);
      ret(2);
      LLVMPositionBuilderAtEnd(B(), same);
      LLVMValueRef codeNow = LLVMBuildLoad2(B(), x.i32, at(th, offsetof(dig::Thread, code)), "");
      LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntEQ, codeNow, codeId, ""), dispatch, other);
      LLVMPositionBuilderAtEnd(B(), other);
      ret(1);
    };
    LLVMPositionBuilderAtEnd(B(), past);
    stepNow();
    // The kernel's interpreter takes the instruction at pc i (Sim::step).
    auto stepAt = [&](uint32_t i, bool counted = true) {
      if (counted) {
        ++steppedInstrs;
        ++steppedOps[static_cast<size_t>(code.ins[i].op)];
      }
      const dig::Instr& in = code.ins[i];
      comeIn(i + 1);
      if (in.op == dig::SOp::Jump || in.op == dig::SOp::JumpIfNot || in.op == dig::SOp::RepeatTest) comeIn(in.a);
      if (in.op == dig::SOp::Fork || in.op == dig::SOp::ScopeEnter) comeIn(in.b);
      if (in.op == dig::SOp::Case) {
        comeIn(in.c);
        for (uint32_t j = 0; j < img.extra[in.b]; j += 2) comeIn(img.extra[in.b + 2 + j]);
      }
      storePc(i);
      stepNow();
    };
    std::vector<uint8_t> head(n, 0);
    for (uint32_t i = 0; i < n; ++i)
      if (code.ins[i].op == dig::SOp::Jump && code.ins[i].a <= i) head[code.ins[i].a] = 1;
    for (Express& e : express) openExpress(e);
    std::vector<std::pair<Express*, uint32_t>> todo;
    for (uint32_t i = 0; i < n; ++i) todo.emplace_back(nullptr, i);
    for (Express& e : express)
      for (uint32_t i = e.first; i <= e.last; ++i) todo.emplace_back(&e, i);
    struct Done {
      Gen& g;
      ~Done() { g.xp = nullptr, g.xpBack = nullptr; }
    } doneExpress{*this};
    for (auto [express1, i] : todo) {
      const dig::Instr& in = code.ins[i];
      xp = express1, xpBack = &inner;
      LLVMPositionBuilderAtEnd(B(), xp ? xp->bb[i - xp->first] : bb[i]);
      if (xp) {
        xp->at = i;
        if (!canDo(k, i)) {
          LLVMBuildBr(B(), leaveAt(i, inner));
          continue;
        }
        if (in.op == dig::SOp::Delay) {
          waitExpress(const_cast<dig::Kernel&>(img).delayOf(in.b, in.scope), i, inner);
          LLVMBuildBr(B(), target(i + 1));
          continue;
        }
        if (in.op == dig::SOp::Assign) {
          eachSeed(in.b, [&](uint32_t o) { unless(eq0(get(x.i64, xp->vars.at(o).b)), i, inner); });
          writeExpress(rep(img.lvals[in.a].obj), ex(in.b), img.exprs[in.b].width, i, &inner);
          LLVMBuildBr(B(), target(i + 1));
          continue;
        }
      } else if (head[i]) {
        if (Express* e = expressAt(i); e && !clockHead(k, i)) {
          tryExpress(*e, i);
          inner[i] = LLVMGetInsertBlock(B());
        }
      }
      if (i == 0 && staticCode[k]) {
        storePc(0);
        ret(0);
        continue;
      }
      if (std::ranges::contains(code.starts, i,
                                &std::pair<uint32_t, uint32_t>::first)) {  // with VPI applications: a statement, which
                                                                           // a cbStmt may ask for
        LLVMValueRef told = LLVMBuildLoad2(B(), x.i8, hotField(offsetof(dig::vd_hot, stepping)), "");
        LLVMBasicBlockRef interpreted = block("interpreted"), go = block("go");
        LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntNE, told, LLVMConstInt(x.i8, 0, 0), ""), interpreted, go);
        LLVMPositionBuilderAtEnd(B(), interpreted);
        storePc(i);
        ret(1);
        LLVMPositionBuilderAtEnd(B(), go);
      }
      if (clockHead(k, i)) {
        comeIn(i);
        storePc(i);
        LLVMValueRef args[] = {h, th};
        LLVMValueRef r = LLVMBuildCall2(B(), windowTy, windowFn, args, 2, "");
        LLVMBasicBlockRef slept = block("slept"), awake = block("awake");
        LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntNE, r, x.ci32(0), ""), slept, awake);
        LLVMPositionBuilderAtEnd(B(), slept);
        ret(0);
        LLVMPositionBuilderAtEnd(B(), awake);
      }
      switch (in.op) {
        case dig::SOp::Delay: {
          const Expr& d = img.exprs[in.b];
          comeIn(i + 1);
          bool real = d.isReal() && realCompiled(in.b), vec = !d.isReal() && narrow(in.b) && compiled(in.b);
          if (!real && !vec) break;
          // A delay in a function body is an error the kernel reports.
          LLVMBasicBlockRef inFn = block("infunction"), go = block("delay");
          LLVMValueRef tid = LLVMBuildLoad2(B(), x.i32, at(th, offsetof(dig::Thread, tid)), "");
          LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntEQ, tid, x.ci32(kNone32), ""), inFn, go);
          LLVMPositionBuilderAtEnd(B(), inFn);
          stepAt(i, false);
          LLVMPositionBuilderAtEnd(B(), go);
          count();
          setScope(in.scope);
          if (d.op == EOp::Const && !shared) {  // a number of ticks known here
            LLVMValueRef args[] = {h, th, c64(const_cast<dig::Kernel&>(img).delayOf(in.b, in.scope)), x.ci32(i + 1)};
            LLVMValueRef r = LLVMBuildCall2(B(), waitTy, waitFn, args, 4, "");
            LLVMBasicBlockRef slept = block("slept");
            LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntNE, r, x.ci32(0), ""), target(i + 1), slept);
            LLVMPositionBuilderAtEnd(B(), slept);
            ret(0);
            ++compiledInstrs;
            continue;
          }
          if (real) {  // Kernel::delayOf, from the value
            LLVMValueRef args[] = {h, th, rex(in.b), scopeId(in.scope), x.ci32(i + 1)};
            LLVMBuildCall2(B(), delayRealTy, delayRealFn, args, 5, "");
          } else {
            Val v = ex(in.b);
            LLVMValueRef args[] = {
                h, th, v.a, v.b, x.ci32(d.width), x.ci32(d.isSigned() ? 1 : 0), scopeId(in.scope), x.ci32(i + 1)};
            LLVMBuildCall2(B(), delayTy, delayFn, args, 8, "");
          }
          ret(0);
          ++compiledInstrs;
          continue;
        }
        case dig::SOp::AssignNB: {
          const Expr& v = img.exprs[in.b];
          uint64_t ticks = 0;
          if (in.c != kNone32) {  // a delay that is known here
            const uint32_t d = img.extra[in.c + 2];
            if (img.extra[in.c + 1] != 1 || img.exprs[d].op != EOp::Const || shared || v.isReal()) break;
            ticks = const_cast<dig::Kernel&>(img).delayOf(d, in.scope);
          }
          if (v.isReal() ? !realCompiled(in.b) : !(narrow(in.b) && compiled(in.b))) break;
          count();
          setScope(in.scope);
          if (v.isReal()) {
            LLVMValueRef args[] = {h, lvalId(in.a), rex(in.b)};
            LLVMBuildCall2(B(), nbaRealTy, nbaRealFn, args, 3, "");
          } else {
            Val val = ex(in.b);
            LLVMValueRef args[] = {h,         lvalId(in.a), val.a, val.b, x.ci32(v.width), x.ci32(v.isSigned() ? 1 : 0),
                                   c64(ticks)};
            LLVMBuildCall2(B(), nbaBitsTy, nbaBitsFn, args, 7, "");
          }
          cont(i + 1, target(i + 1), false, false);
          ++compiledInstrs;
          continue;
        }
        case dig::SOp::Jump:
          if (in.flags & 1) break;
          count();
          cont(in.a, target(in.a), false, in.a <= i);
          ++compiledInstrs;
          continue;
        case dig::SOp::RepeatBegin: {
          if (!narrow(in.b) || !compiled(in.b)) break;
          count();
          setScope(in.scope);
          Val v = ex(in.b);
          LLVMTypeRef params2[] = {x.ptr, x.ptr, x.i64, x.i64}, ty = LLVMFunctionType(x.voidTy, params2, 4, 0);
          LLVMValueRef f = LLVMGetNamedFunction(x.mod, "vd_repeat_begin");
          if (!f) f = LLVMAddFunction(x.mod, "vd_repeat_begin", ty);
          LLVMValueRef n = v.a;
          if (img.exprs[in.b].isSigned())
            n = sext(v.a, img.exprs[in.b].width);
          else if (img.exprs[in.b].width == 64)
            n = sel(LLVMBuildICmp(B(), LLVMIntSLT, n, c64(0), ""), c64(INT64_MAX), n);  // as evalInt
          LLVMValueRef args[] = {h, th, n, v.b};
          LLVMBuildCall2(B(), ty, f, args, 4, "");
          cont(i + 1, target(i + 1), false, false);
          ++compiledInstrs;
          continue;
        }
        case dig::SOp::RepeatTest: {
          count();
          setScope(in.scope);
          LLVMValueRef args[] = {h, th};
          LLVMValueRef more =
              LLVMBuildICmp(B(), LLVMIntNE, LLVMBuildCall2(B(), repeatTy, repeatFn, args, 2, ""), x.ci32(0), "");
          LLVMBasicBlockRef t = block("turn"), f = block("leave");
          LLVMBuildCondBr(B(), more, t, f);
          LLVMPositionBuilderAtEnd(B(), t);
          cont(i + 1, target(i + 1), false, false);
          LLVMPositionBuilderAtEnd(B(), f);
          cont(in.a, target(in.a), false, in.a <= i);
          ++compiledInstrs;
          continue;
        }
        case dig::SOp::JumpIfNot: {
          count();
          setScope(in.scope);
          LLVMValueRef c = cond(in.b);
          LLVMBasicBlockRef t = block("then"), f = block("else");
          LLVMBuildCondBr(B(), c, t, f);
          LLVMPositionBuilderAtEnd(B(), t);
          cont(i + 1, target(i + 1), mayFinish(in.b), false);
          LLVMPositionBuilderAtEnd(B(), f);
          cont(in.a, target(in.a), mayFinish(in.b), in.a <= i);
          ++compiledInstrs;
          continue;
        }
        case dig::SOp::Show:
        case dig::SOp::Assign: {
          count();
          setScope(in.scope);
          const dig::LVal& l = img.lvals[in.a];
          if (int64_t lo; quietPart(l, lo) && narrow(in.b)) {
            storePart(rep(l.obj), static_cast<uint32_t>(lo), l.width, ex(in.b));
          } else if (directTarget(l) && narrow(in.b)) {
            storeWhole(l, ex(in.b), img.exprs[in.b].width, in.a);
          } else if (!l.isReal && narrow(in.b)) {
            Val v = ex(in.b);
            LLVMValueRef args[] = {h, lvalId(in.a), v.a, v.b, x.ci32(img.exprs[in.b].width)};
            LLVMBuildCall2(B(), assignBitsTy, assignBitsFn, args, 5, "");
          } else {
            LLVMValueRef args[] = {h, lvalId(in.a), exprId(in.b)};
            LLVMBuildCall2(B(), assignExprTy, assignExprFn, args, 3, "");
          }
          cont(i + 1, target(i + 1),
               mayFinish(in.b) || l.isReal || !narrow(in.b) || (l.op == dig::LOp::Concat) || (l.index != kNone32) ||
                   ((l.op == dig::LOp::Bit || l.op == dig::LOp::IdxPart) && mayFinish(l.a)),
               false);
          ++compiledInstrs;
          continue;
        }
        case dig::SOp::Case: {
          if (!narrow(in.a) || !compiled(in.a)) break;
          uint32_t nItems = img.extra[in.b];
          bool all = true;
          for (uint32_t k = 0; k < nItems; k += 2)
            all = all && narrow(img.extra[in.b + 1 + k]) && compiled(img.extra[in.b + 1 + k]) &&
                  img.exprs[img.extra[in.b + 1 + k]].width == img.exprs[in.a].width;
          if (!all) break;
          count();
          setScope(in.scope);
          Val sv = ex(in.a);
          for (uint32_t k = 0; k < nItems; k += 2) {
            Val iv = ex(img.extra[in.b + 1 + k]);
            LLVMValueRef match = caseHit(in.flags, sv, iv);
            uint32_t tpc = img.extra[in.b + 2 + k];
            LLVMBasicBlockRef hit = block("hit"), next = block("next");
            LLVMBuildCondBr(B(), match, hit, next);
            LLVMPositionBuilderAtEnd(B(), hit);
            cont(tpc, target(tpc), true, tpc <= i);
            LLVMPositionBuilderAtEnd(B(), next);
          }
          cont(in.c, target(in.c), true, in.c <= i);
          ++compiledInstrs;
          continue;
        }
        default: break;
      }
      stepAt(i);
    }
    ++compiledCodes;
    rel = nullptr;
    inBody = false;
    return fn;
  }

  // A narrow expression the kernel evaluates on its own: `void vd_x_<id>(vd_hot*, uint64_t out[2])`.
  LLVMValueRef exprFn(uint32_t id, const Canon* shared = nullptr) {
    LLVMTypeRef params[] = {x.ptr, x.ptr};
    fn = LLVMAddFunction(x.mod, std::format("vd_x_{}{}", shared ? "shared_" : "", id).c_str(),
                         LLVMFunctionType(x.voidTy, params, 2, 0));
    LLVMSetLinkage(fn, LLVMInternalLinkage);
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    h = LLVMGetParam(fn, 0);
    th = nullptr;
    LLVMValueRef out = LLVMGetParam(fn, 1);
    LLVMPositionBuilderAtEnd(B(), block("entry"));
    rel = shared;
    tab = nullptr;
    if (shared) {  // the expression the kernel calls it for: vd_hot::xid
      LLVMValueRef xi =
          LLVMBuildZExt(B(), LLVMBuildLoad2(B(), x.i32, hotField(offsetof(dig::vd_hot, xid)), "xid"), x.i64, "");
      LLVMValueRef off = LLVMBuildLoad2(B(), x.i32, LLVMBuildGEP2(B(), x.i32, relExpr, &xi, 1, ""), "");
      LLVMValueRef o64 = LLVMBuildZExt(B(), off, x.i64, "");
      tab = LLVMBuildGEP2(B(), x.i32, relData, &o64, 1, "tab");
    }
    Val v = ex(id);
    rel = nullptr;
    LLVMBuildStore(B(), v.a, out);
    LLVMBuildStore(B(), v.b, at(out, 8));
    LLVMBuildRetVoid(B());
    ++compiledExprs;
    return fn;
  }
};

#include "digital_fuse.h"

static constexpr size_t kMostBody =
    12000;  // instructions of a function with many branches that is compiled as well as LLVM can

// ---- the two-state batch: N copies of the design, one per SIMD lane -----------------------------------
// vams_digital.batch_init / batch_eval (runtime/vams_model.h): word k of copy i at
// state[k * stride + i], one uint64 per signal. The design is run the way a cycle-based
// simulator runs it, as straight-line vector code with masks: the continuous assignments
// and `always @*` blocks settle in dependency order; then every clock edge since the last
// call is found (bit 0 of each event-control item against the previous value), the
// processes it triggers run under the mask of the lanes where it occurred (an `if` or `case`
// splits the mask, both sides run), the non-blocking writes are committed, and again until
// no edge is left. Values are two-state: a bit that would be x or z is stored as 0. Only a
// design whose result cannot depend on the order of processes is taken (one writer per
// signal, blocking writes of a clocked process read by that process only); anything else
// (delays, system tasks, memories, reals, primitives, loops, ...) leaves the batch out and
// `why` says what.
struct BatchGen {
  Unit& x;
  const dig::Kernel& img;
  Gen g;
  unsigned W;
  std::string why;
  std::vector<uint32_t> word;  // per object: its state word, or kNone32
  uint32_t words = 0;
  struct Trig {
    uint32_t expr, prevWord;
    uint8_t edge;
  };
  struct Proc {
    uint32_t code = 0, first = 0, last = 0;  // body pcs [first, last)
    enum Kind { Edge, Comb, Init } kind = Edge;
    std::vector<Trig> trigs;
  };
  std::vector<Proc> procs;
  struct Ent {  // something that settles: a continuous assignment or an `always @*`
    bool assign;
    uint32_t id;
  };
  std::vector<Ent> combs;
  std::vector<uint32_t> combWritten;  // what they write
  bool acyclic = true;
  LLVMValueRef state = nullptr, stride = nullptr, idx = nullptr;

  BatchGen(Unit& u, const dig::Kernel& k) : x(u), img(k), g(u, k), W(std::max(1u, u.target.vectorWidth)) {
    g.lanes = W;
    g.vt = LLVMVectorType(x.i64, W);
    g.batchWord = [this](uint32_t o) {
      return o < word.size() ? word[o] : kNone32;
    };
    g.batchLoad = [this](uint32_t o) {
      return Val{loadWord(word[g.rep(o)]), g.cv(0)};
    };
  }
  bool refuse(std::string w) {
    if (why.empty()) why = std::move(w);
    return false;
  }

  // ---- which designs ----
  // An object the batch can hold, given a word on first use.
  bool hold(uint32_t o) {
    o = g.rep(o);
    if (o < word.size() && word[o] != kNone32) return true;
    const elab::Decl& d = img.objects[o];
    if (d.isAuto || !d.dims.empty() || d.count != 1 || d.width == 0 || d.width > 64 ||
        (d.kind != elab::ObjKind::Net && d.kind != elab::ObjKind::Var))
      return refuse("`" + std::string(img.strings.str(d.name)) +
                    "` (a memory, a real, an event or wider than 64 bits)");
    if (d.kind == elab::ObjKind::Net && d.net != elab::NetType::Wire && d.net != elab::NetType::Tri &&
        d.net != elab::NetType::None && d.net != elab::NetType::Uwire)
      return refuse("the net type of `" + std::string(img.strings.str(d.name)) + "`");
    if (word.size() <= o) word.resize(img.objects.size(), kNone32);
    word[o] = words++;
    return true;
  }
  bool exprOk(uint32_t e, std::vector<uint32_t>& reads) {
    if (!g.narrow(e)) return refuse("an expression wider than 64 bits or real");
    std::vector<uint32_t> objs;
    img.collectReads(e, objs);
    for (uint32_t o : objs) {
      if (!hold(o)) return false;
      reads.push_back(g.rep(o));
    }
    if (!g.compiled(e))
      return refuse(
          "an expression the batch cannot compute (a function call, a system function, a memory read, a real)");
    return true;
  }
  bool lvalOk(uint32_t l, std::vector<uint32_t>& writes) {
    const dig::LVal& lv = img.lvals[l];
    if (lv.op == dig::LOp::Concat) {
      for (uint32_t i = 0; i < img.extra[lv.a]; ++i)
        if (!lvalOk(img.extra[lv.a + 1 + i], writes)) return false;
      return true;
    }
    if (lv.isReal || lv.obj == kNone32 || lv.index != kNone32 || (lv.op != dig::LOp::Whole && lv.op != dig::LOp::Part))
      return refuse("an assignment to a select of a variable index, a memory word or a real");
    if (!hold(lv.obj)) return false;
    uint32_t o = g.rep(lv.obj), w = img.objects[o].width;
    if (lv.op == dig::LOp::Part &&
        (static_cast<int32_t>(lv.a) < 0 || uint64_t(static_cast<int32_t>(lv.a)) + lv.width > w))
      return refuse("a part select outside its variable");
    if (lv.op == dig::LOp::Whole && lv.width != w) return refuse("an assignment narrower than its target");
    writes.push_back(o);
    return true;
  }
  // The body of a process, pcs [first, last): forward jumps only.
  bool bodyOk(uint32_t k, uint32_t first, uint32_t last, std::vector<uint32_t>& reads, std::vector<uint32_t>& blocking,
              std::vector<uint32_t>& nba) {
    const dig::Code& c = img.codes[k];
    for (uint32_t pc = first; pc < last; ++pc) {
      const dig::Instr& in = c.ins[pc];
      switch (in.op) {
        case dig::SOp::Assign:
          if (!exprOk(in.b, reads) || !lvalOk(in.a, blocking)) return false;
          break;
        case dig::SOp::AssignNB:
          if (in.c != kNone32) return refuse("a non-blocking assignment with a timing control");
          if (!exprOk(in.b, reads) || !lvalOk(in.a, nba)) return false;
          break;
        case dig::SOp::JumpIfNot:
          if (in.a <= pc || in.a > last) return refuse("a loop");
          if (!exprOk(in.b, reads)) return false;
          break;
        case dig::SOp::Jump:
          if ((in.flags & 1) || in.a <= pc || in.a > last) return refuse("a loop");
          break;
        case dig::SOp::Case: {
          if (!exprOk(in.a, reads)) return false;
          uint32_t m = img.extra[in.b];
          for (uint32_t i = 0; i < m; i += 2) {
            uint32_t item = img.extra[in.b + 1 + i], to = img.extra[in.b + 2 + i];
            if (!exprOk(item, reads)) return false;
            if (img.exprs[item].width != img.exprs[in.a].width) return refuse("case items of another width");
            if (to <= pc || to > last) return refuse("a loop");
          }
          if (in.c <= pc || in.c > last) return refuse("a loop");
          break;
        }
        case dig::SOp::ScopeEnter:
        case dig::SOp::ScopeLeave: break;
        default:
          return refuse(
              "a statement the batch does not run (a timing control, a task or system task call, fork, disable, force "
              "...)");
      }
    }
    return true;
  }
  bool analyse(const DigitalModelSpec& model) {
    if (!img.gates.empty() || !img.switches.empty() || !img.plas.empty() || !img.timingChecks.empty() ||
        !img.paths.empty() || !img.netDelays.empty())
      return refuse("primitives, switches, logic arrays, specify blocks or net delays");
    for (uint32_t p : model.portDecl)
      if (!hold(p)) return false;
    // Who writes what: one writer per object (initial processes aside).
    std::unordered_map<uint32_t, uint32_t> writer;  // object -> entity (assign id | proc index << 1 | 1)
    std::unordered_map<uint32_t, std::vector<uint32_t>> readsOf, blockingOf;
    auto claim = [&](uint32_t o, uint32_t who) {
      auto [it, isNew] = writer.try_emplace(o, who);
      return isNew || it->second == who
                 ? true
                 : refuse("`" + std::string(img.strings.str(img.objects[o].name)) + "` has more than one writer");
    };
    for (uint32_t i = 0; i < img.assigns.size(); ++i) {
      const dig::ContAssign& a = img.assigns[i];
      if (a.collapsed) continue;
      if (a.delays || a.sdfDelay || a.isReal || a.str0 != 6 || a.str1 != 6)
        return refuse("a continuous assignment with a delay, a strength or a real value");
      std::vector<uint32_t> r, w;
      if (!exprOk(a.expr, r) || !lvalOk(a.lval, w)) return false;
      uint32_t who = i << 1;
      for (uint32_t o : w)
        if (!claim(o, who)) return false;
      combWritten.insert(combWritten.end(), w.begin(), w.end());
      readsOf[who] = r;
      combs.push_back(Ent{true, i});
    }
    for (uint32_t pi = 0; pi < img.processes.size(); ++pi) {
      uint32_t k = img.processes[pi].first;
      const dig::Code& c = img.codes[k];
      Proc p;
      p.code = k;
      bool always = pi < img.processIsAlways.size() && img.processIsAlways[pi];
      if (c.ins.empty()) continue;
      std::vector<uint32_t> r, b, n;
      if (always) {
        if (c.ins.size() < 2 || c.ins[0].op != dig::SOp::WaitEvent || c.ins.back().op != dig::SOp::Jump ||
            c.ins.back().a != 0)
          return refuse("an always construct without an event control at its head");
        const dig::EventControl& ec = img.eventControls[c.ins[0].a];
        bool edges = true, star = true;
        for (const dig::EventItem& it : ec.items)
          edges = edges && (it.edge == 1 || it.edge == 2), star = star && it.edge == 4;
        if (ec.items.empty() || (!edges && !star)) return refuse("an event control other than edges or @*");
        p.kind = edges ? Proc::Edge : Proc::Comb;
        p.first = 1;
        p.last = static_cast<uint32_t>(c.ins.size() - 1);
        if (edges)
          for (const dig::EventItem& it : ec.items) {
            if (!exprOk(it.expr, r)) return false;
            p.trigs.push_back(Trig{it.expr, 0, it.edge});
          }
      } else {
        if (c.ins.back().op != dig::SOp::EndThread) return refuse("an initial construct that does not end");
        p.kind = Proc::Init;
        p.first = 0;
        p.last = static_cast<uint32_t>(c.ins.size() - 1);
      }
      if (!bodyOk(k, p.first, p.last, r, b, n)) return false;
      uint32_t who = static_cast<uint32_t>(procs.size()) << 1 | 1;
      if (p.kind != Proc::Init) {
        if (p.kind == Proc::Comb && !n.empty()) return refuse("a non-blocking assignment in an always @* block");
        for (uint32_t o : b)
          if (!claim(o, who)) return false;
        for (uint32_t o : n)
          if (!claim(o, who)) return false;
        if (p.kind == Proc::Edge) {
          std::sort(b.begin(), b.end());
          for (uint32_t o : n)
            if (std::binary_search(b.begin(), b.end(), o))
              return refuse("blocking and non-blocking assignments to one variable");
          blockingOf[who] = b;
        }
        if (p.kind == Proc::Comb) {
          // An always @* block runs again whenever the batch settles, the event-driven model only
          // when something it reads changes: the same only if it never reads what it writes
          // before writing all of it (its leading whole assignments).
          std::vector<uint32_t> defined;
          for (uint32_t pc = p.first; pc < p.last; ++pc) {
            const dig::Instr& in = c.ins[pc];
            std::vector<uint32_t> rd, wr;
            if (in.op == dig::SOp::Assign) {
              exprOk(in.b, rd);
              for (uint32_t o : rd)
                if (std::find(b.begin(), b.end(), o) != b.end() &&
                    std::find(defined.begin(), defined.end(), o) == defined.end())
                  return refuse("an always @* block that reads `" + std::string(img.strings.str(img.objects[o].name)) +
                                "` before it assigns it");
              const dig::LVal& lv = img.lvals[in.a];
              if (lv.op == dig::LOp::Whole) defined.push_back(g.rep(lv.obj));
              continue;
            }
            for (uint32_t q = pc; q < p.last;
                 ++q) {  // past the leading assignments: every read must be of something defined
              const dig::Instr& j = c.ins[q];
              std::vector<uint32_t> rr;
              if (j.op == dig::SOp::Assign || j.op == dig::SOp::JumpIfNot) exprOk(j.b, rr);
              if (j.op == dig::SOp::Case) {
                exprOk(j.a, rr);
                for (uint32_t i = 0; i < img.extra[j.b]; i += 2) exprOk(img.extra[j.b + 1 + i], rr);
              }
              if (j.op == dig::SOp::Assign && img.lvals[j.a].op != dig::LOp::Whole) {  // a part write reads the rest
                std::vector<uint32_t> w2;
                lvalOk(j.a, w2);
                rr.insert(rr.end(), w2.begin(), w2.end());
              }
              for (uint32_t o : rr)
                if (std::find(b.begin(), b.end(), o) != b.end() &&
                    std::find(defined.begin(), defined.end(), o) == defined.end())
                  return refuse("an always @* block that may read `" +
                                std::string(img.strings.str(img.objects[o].name)) + "` before it assigns it");
            }
            break;
          }
          // Its own outputs are no input of it.
          std::vector<uint32_t> outside;
          for (uint32_t o : r)
            if (std::find(b.begin(), b.end(), o) == b.end()) outside.push_back(o);
          r = std::move(outside);
          combWritten.insert(combWritten.end(), b.begin(), b.end());
          combs.push_back(Ent{false, static_cast<uint32_t>(procs.size())});
        }
        readsOf[who] = r;
      }
      procs.push_back(std::move(p));
    }
    // A clocked process's blocking writes are its own: nothing else reads them.
    for (auto& [who, b] : blockingOf)
      for (auto& [other, r] : readsOf) {
        if (other == who) continue;
        for (uint32_t o : r)
          if (std::binary_search(b.begin(), b.end(), o))
            return refuse("`" + std::string(img.strings.str(img.objects[o].name)) +
                          "`, written by a blocking assignment in a clocked process, is read elsewhere");
      }
    // The settling order: writers before readers when there is no cycle.
    std::vector<uint32_t> key(combs.size());
    std::unordered_map<uint32_t, uint32_t> entOf;
    for (uint32_t i = 0; i < combs.size(); ++i)
      key[i] = combs[i].assign ? combs[i].id << 1 : combs[i].id << 1 | 1, entOf[key[i]] = i;
    std::vector<std::vector<uint32_t>> next(combs.size());
    std::vector<uint32_t> indeg(combs.size(), 0);
    for (uint32_t i = 0; i < combs.size(); ++i)
      for (uint32_t o : readsOf[key[i]]) {
        auto w = writer.find(o);
        if (w == writer.end()) continue;
        auto e = entOf.find(w->second);
        if (e == entOf.end()) continue;
        next[e->second].push_back(i);
        ++indeg[i];
      }
    std::vector<uint32_t> order, ready;
    for (uint32_t i = combs.size(); i-- > 0;)
      if (!indeg[i]) ready.push_back(i);
    while (!ready.empty()) {
      uint32_t i = ready.back();
      ready.pop_back();
      order.push_back(i);
      for (uint32_t j : next[i])
        if (--indeg[j] == 0) ready.push_back(j);
    }
    if (order.size() == combs.size()) {
      std::vector<Ent> sorted;
      for (uint32_t i : order) sorted.push_back(combs[i]);
      combs = std::move(sorted);
    } else {
      acyclic = false;
    }
    for (Proc& p : procs)
      for (Trig& t : p.trigs) t.prevWord = words++;
    return true;
  }

  // ---- code ----
  LLVMBuilderRef B() const { return x.b; }
  LLVMValueRef wordPtr(uint32_t w) {
    LLVMValueRef at = LLVMBuildAdd(B(), LLVMBuildMul(B(), g.c64(w), stride, ""), idx, "");
    return LLVMBuildGEP2(B(), x.i64, state, &at, 1, "");
  }
  LLVMValueRef loadWord(uint32_t w) {
    LLVMValueRef v = LLVMBuildLoad2(B(), g.vt, wordPtr(w), "");
    LLVMSetAlignment(v, 8);
    return v;
  }
  void storeWord(uint32_t w, LLVMValueRef v) {
    LLVMValueRef st = LLVMBuildStore(B(), v, wordPtr(w));
    LLVMSetAlignment(st, 8);
  }
  LLVMValueRef ones() {
    std::vector<LLVMValueRef> e(W, LLVMConstInt(x.i1, 1, 0));
    return LLVMConstVector(e.data(), W);
  }
  LLVMValueRef orMask(LLVMValueRef a, LLVMValueRef b) { return !a ? b : !b ? a : LLVMBuildOr(B(), a, b, ""); }
  LLVMValueRef any(LLVMValueRef m) {  // some lane of an i1 vector is set
    LLVMTypeRef ty = LLVMTypeOf(m);
    const char* name = "llvm.vector.reduce.or";
    LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(name, std::strlen(name)), &ty, 1);
    LLVMValueRef args[] = {m};
    return LLVMBuildCall2(B(), LLVMFunctionType(x.i1, &ty, 1, 0), f, args, 1, "");
  }
  // Two-state: the bits of a value that are a known 1.
  LLVMValueRef bits(Val v, uint32_t w) { return g.And(g.And(v.a, g.Not(v.b)), g.cv(Gen::maskOf(w))); }
  // The lanes of `mask` (null: all) take `nv`.
  void put(uint32_t o, LLVMValueRef nv, LLVMValueRef mask) {
    uint32_t w = word[o];
    LLVMValueRef old = loadWord(w);
    LLVMValueRef v = mask ? LLVMBuildSelect(B(), mask, nv, old, "") : nv;
    storeWord(w, v);
  }
  // The parts of an lvalue, least significant first: (object, low bit, width).
  void parts(uint32_t l, std::vector<std::array<uint32_t, 3>>& out) {
    const dig::LVal& lv = img.lvals[l];
    if (lv.op == dig::LOp::Concat) {
      for (uint32_t i = img.extra[lv.a]; i-- > 0;) parts(img.extra[lv.a + 1 + i], out);
      return;
    }
    out.push_back({g.rep(lv.obj), lv.op == dig::LOp::Part ? lv.a : 0u, lv.width});
  }
  struct Shadow {
    LLVMValueRef val, bits;
  };
  std::unordered_map<uint32_t, Shadow> shadows;
  std::vector<uint32_t> shadowOrder;
  void write(uint32_t l, LLVMValueRef v, LLVMValueRef mask, bool nba) {
    std::vector<std::array<uint32_t, 3>> ps;
    parts(l, ps);
    uint32_t pos = 0;
    for (auto [o, lo, w] : ps) {
      LLVMValueRef piece = g.And(pos ? LLVMBuildLShr(B(), v, g.cv(pos), "") : v, g.cv(Gen::maskOf(w)));
      pos += w;
      uint64_t field = Gen::maskOf(w) << lo;
      LLVMValueRef sh = lo ? LLVMBuildShl(B(), piece, g.cv(lo), "") : piece;
      if (nba) {
        LLVMValueRef sel = mask ? LLVMBuildSelect(B(), mask, g.cv(field), g.cv(0), "") : g.cv(field);
        auto [it, isNew] = shadows.try_emplace(o, Shadow{g.cv(0), g.cv(0)});
        if (isNew) shadowOrder.push_back(o);
        it->second.val = g.Or(g.And(it->second.val, g.Not(sel)), g.And(sh, sel));
        it->second.bits = g.Or(it->second.bits, sel);
        continue;
      }
      LLVMValueRef nv = sh;
      if (field != Gen::maskOf(img.objects[o].width)) nv = g.Or(g.And(loadWord(word[o]), g.cv(~field)), sh);
      put(o, nv, mask);
    }
  }
  void commit() {
    for (uint32_t o : shadowOrder) {
      Shadow s = shadows[o];
      LLVMValueRef old = loadWord(word[o]);
      storeWord(word[o], g.Or(g.And(old, g.Not(s.bits)), g.And(s.val, s.bits)));
    }
    shadows.clear();
    shadowOrder.clear();
  }
  // A body under `entry` (null: every lane): forward jumps in pc order, each pc under the
  // lanes that reach it.
  void body(const Proc& p, LLVMValueRef entry) {
    const dig::Code& c = img.codes[p.code];
    std::vector<LLVMValueRef> m(p.last + 1, nullptr);
    bool all = entry == nullptr;
    LLVMValueRef everyLane = ones();
    m[p.first] = all ? everyLane : entry;
    for (uint32_t pc = p.first; pc < p.last; ++pc) {
      LLVMValueRef mk = m[pc];
      if (!mk) continue;
      LLVMValueRef wm = mk == everyLane ? nullptr : mk;
      const dig::Instr& in = c.ins[pc];
      auto go = [&](uint32_t to, LLVMValueRef lanes) {
        m[to] = m[to] == everyLane ? everyLane : lanes == everyLane && !m[to] ? everyLane : orMask(m[to], lanes);
      };
      switch (in.op) {
        case dig::SOp::Assign:
        case dig::SOp::AssignNB: {
          Val v = g.ex(in.b);
          write(in.a, bits(v, img.exprs[in.b].width), wm, in.op == dig::SOp::AssignNB);
          go(pc + 1, mk);
          break;
        }
        case dig::SOp::JumpIfNot: {
          LLVMValueRef cnd = g.cond(in.b);
          go(pc + 1, LLVMBuildAnd(B(), mk, cnd, ""));
          go(in.a, LLVMBuildAnd(B(), mk, LLVMBuildNot(B(), cnd, ""), ""));
          break;
        }
        case dig::SOp::Jump: go(in.a, mk); break;
        case dig::SOp::Case: {
          Val sv = g.ex(in.a);
          LLVMValueRef left = mk;
          uint32_t items = img.extra[in.b];
          for (uint32_t k = 0; k < items; k += 2) {
            Val iv = g.ex(img.extra[in.b + 1 + k]);
            LLVMValueRef match;
            if (in.flags == 0) {
              match =
                  g.And(LLVMBuildICmp(B(), LLVMIntEQ, sv.a, iv.a, ""), LLVMBuildICmp(B(), LLVMIntEQ, sv.b, iv.b, ""));
            } else {
              LLVMValueRef dont =
                  in.flags == 2 ? g.Or(sv.b, iv.b) : g.Or(g.And(g.Not(sv.a), sv.b), g.And(g.Not(iv.a), iv.b));
              match = g.eq0(g.And(g.Or(g.Xor(sv.a, iv.a), g.Xor(sv.b, iv.b)), g.Not(dont)));
            }
            go(img.extra[in.b + 2 + k], LLVMBuildAnd(B(), left, match, ""));
            left = LLVMBuildAnd(B(), left, LLVMBuildNot(B(), match, ""), "");
          }
          go(in.c, left);
          break;
        }
        default: go(pc + 1, mk); break;  // ScopeEnter, ScopeLeave
      }
    }
  }
  void settleOnce() {
    for (const Ent& e : combs) {
      if (e.assign) {
        const dig::ContAssign& a = img.assigns[e.id];
        write(a.lval, bits(g.ex(a.expr), img.exprs[a.expr].width), nullptr, false);
      } else {
        body(procs[e.id], nullptr);
      }
    }
  }
  // Settles in the current block; leaves the builder at its end.
  void settle(LLVMValueRef fnv, LLVMValueRef errSlot) {
    if (acyclic) {
      settleOnce();
      return;
    }
    LLVMBasicBlockRef loop = LLVMAppendBasicBlockInContext(x.c, fnv, "settle"),
                      out = LLVMAppendBasicBlockInContext(x.c, fnv, "settled"),
                      again = LLVMAppendBasicBlockInContext(x.c, fnv, "unsettled"),
                      stuck = LLVMAppendBasicBlockInContext(x.c, fnv, "stuck");
    LLVMBasicBlockRef from = LLVMGetInsertBlock(B());
    LLVMBuildBr(B(), loop);
    LLVMPositionBuilderAtEnd(B(), loop);
    LLVMValueRef n = LLVMBuildPhi(B(), x.i32, "passes");
    // A pass changed something when a written word differs from what it was before the pass
    // (not at each write: a block may write a signal twice).
    std::sort(combWritten.begin(), combWritten.end());
    combWritten.erase(std::unique(combWritten.begin(), combWritten.end()), combWritten.end());
    std::vector<LLVMValueRef> before;
    for (uint32_t o : combWritten) before.push_back(loadWord(word[o]));
    settleOnce();
    LLVMValueRef ch = LLVMConstInt(x.i1, 0, 0);
    for (size_t i = 0; i < combWritten.size(); ++i)
      ch = LLVMBuildOr(B(), ch, any(LLVMBuildICmp(B(), LLVMIntNE, loadWord(word[combWritten[i]]), before[i], "")), "");
    LLVMBuildCondBr(B(), ch, again, out);
    LLVMPositionBuilderAtEnd(B(), again);
    LLVMValueRef n1 = LLVMBuildAdd(B(), n, x.ci32(1), "");
    LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntULT, n1, x.ci32(1000), ""), loop, stuck);
    LLVMValueRef in0 = x.ci32(0);
    LLVMAddIncoming(n, &in0, &from, 1);
    LLVMAddIncoming(n, &n1, &again, 1);
    LLVMPositionBuilderAtEnd(B(), stuck);
    LLVMBuildStore(B(), x.ci32(1), errSlot);
    LLVMBuildBr(B(), out);
    LLVMPositionBuilderAtEnd(B(), out);
  }
  // Bit 0 of an event-control item, two-state.
  LLVMValueRef bit0(uint32_t e) { return bits(g.ex(e), 1); }

  // init (eval false) or eval: `uint32_t f(uint64_t n, uint64_t stride, uint64_t* state)`.
  LLVMValueRef function(const std::string& name, bool eval) {
    LLVMTypeRef params[] = {x.i64, x.i64, x.ptr};
    LLVMValueRef fnv = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.i32, params, 3, 0));
    LLVMSetLinkage(fnv, LLVMInternalLinkage);
    x.attr(fnv, LLVMAttributeFunctionIndex, "nounwind");
    g.fn = fnv;
    g.h = nullptr;
    LLVMValueRef n = LLVMGetParam(fnv, 0);
    stride = LLVMGetParam(fnv, 1);
    state = LLVMGetParam(fnv, 2);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(x.c, fnv, "entry"),
                      head = LLVMAppendBasicBlockInContext(x.c, fnv, "group"),
                      bodyBB = LLVMAppendBasicBlockInContext(x.c, fnv, "lanes"),
                      done = LLVMAppendBasicBlockInContext(x.c, fnv, "done");
    LLVMPositionBuilderAtEnd(B(), entry);
    LLVMValueRef err = LLVMBuildAlloca(B(), x.i32, "err");
    LLVMBuildStore(B(), x.ci32(0), err);
    LLVMBuildBr(B(), head);
    LLVMPositionBuilderAtEnd(B(), head);
    idx = LLVMBuildPhi(B(), x.i64, "i");
    LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntULT, idx, n, ""), bodyBB, done);
    LLVMPositionBuilderAtEnd(B(), bodyBB);
    if (!eval) {
      for (uint32_t w = 0; w < words; ++w) storeWord(w, g.cv(0));
      for (const Proc& p : procs)
        if (p.kind == Proc::Init) {
          body(p, nullptr);
          commit();
        }
      settle(fnv, err);
      for (const Proc& p : procs)
        for (const Trig& t : p.trigs) storeWord(t.prevWord, bit0(t.expr));
    } else {
      LLVMBasicBlockRef iter = LLVMAppendBasicBlockInContext(x.c, fnv, "iteration"),
                        run = LLVMAppendBasicBlockInContext(x.c, fnv, "edges"),
                        stuck = LLVMAppendBasicBlockInContext(x.c, fnv, "stuck"),
                        quiet = LLVMAppendBasicBlockInContext(x.c, fnv, "quiet");
      LLVMBasicBlockRef from = LLVMGetInsertBlock(B());
      LLVMBuildBr(B(), iter);
      LLVMPositionBuilderAtEnd(B(), iter);
      LLVMValueRef k = LLVMBuildPhi(B(), x.i32, "k");
      settle(fnv, err);
      // Every edge first (all processes see the values before any of them runs).
      std::vector<LLVMValueRef> fire(procs.size(), nullptr);
      LLVMValueRef anyEdge = nullptr;
      for (size_t pi = 0; pi < procs.size(); ++pi)
        for (const Trig& t : procs[pi].trigs) {
          LLVMValueRef cur = bit0(t.expr), prev = loadWord(t.prevWord);
          LLVMValueRef e = t.edge == 1 ? g.And(g.Not(prev), cur) : g.And(prev, g.Not(cur));
          storeWord(t.prevWord, cur);
          LLVMValueRef f = g.ne0(e);
          fire[pi] = orMask(fire[pi], f);
          anyEdge = orMask(anyEdge, f);
        }
      LLVMBasicBlockRef cur = LLVMGetInsertBlock(B());
      if (anyEdge)
        LLVMBuildCondBr(B(), any(anyEdge), run, quiet);
      else
        LLVMBuildBr(B(), quiet);
      LLVMPositionBuilderAtEnd(B(), run);
      for (size_t pi = 0; pi < procs.size(); ++pi)
        if (fire[pi]) {
          // Skip a process no lane triggered.
          LLVMBasicBlockRef go = LLVMAppendBasicBlockInContext(x.c, fnv, "process"),
                            after = LLVMAppendBasicBlockInContext(x.c, fnv, "next");
          LLVMBuildCondBr(B(), any(fire[pi]), go, after);
          LLVMPositionBuilderAtEnd(B(), go);
          // The shadows of non-blocking writes live across processes: in memory-free SSA
          // they would need phis, so each process commits into allocas of its own targets.
          body(procs[pi], fire[pi]);
          stash(fnv);
          LLVMBuildBr(B(), after);
          LLVMPositionBuilderAtEnd(B(), after);
        }
      flush();
      LLVMValueRef k1 = LLVMBuildAdd(B(), k, x.ci32(1), "");
      LLVMBasicBlockRef last = LLVMGetInsertBlock(B());
      LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntULT, k1, x.ci32(1000), ""), iter, stuck);
      LLVMValueRef k0 = x.ci32(0);
      LLVMAddIncoming(k, &k0, &from, 1);
      LLVMAddIncoming(k, &k1, &last, 1);
      LLVMPositionBuilderAtEnd(B(), stuck);
      LLVMBuildStore(B(), x.ci32(1), err);
      LLVMBuildBr(B(), quiet);
      LLVMPositionBuilderAtEnd(B(), quiet);
      (void)cur;
    }
    LLVMValueRef next = LLVMBuildAdd(B(), idx, g.c64(W), "");
    LLVMBasicBlockRef tail = LLVMGetInsertBlock(B());
    LLVMBuildBr(B(), head);
    LLVMValueRef z = g.c64(0);
    LLVMAddIncoming(idx, &z, &entry, 1);
    LLVMAddIncoming(idx, &next, &tail, 1);
    LLVMPositionBuilderAtEnd(B(), done);
    LLVMBuildRet(B(), LLVMBuildLoad2(B(), x.i32, err, ""));
    return fnv;
  }
  // Non-blocking writes of the processes of one edge: per target, value and written bits in
  // allocas (a process may be skipped), committed together after all of them ran.
  std::unordered_map<uint32_t, std::pair<LLVMValueRef, LLVMValueRef>> slots;
  std::vector<uint32_t> slotOrder;
  LLVMValueRef entryAlloca(LLVMValueRef fnv, const char* name) {
    LLVMBuilderRef eb = LLVMCreateBuilderInContext(x.c);
    LLVMBasicBlockRef e = LLVMGetEntryBasicBlock(fnv);
    LLVMValueRef first = LLVMGetFirstInstruction(e);
    if (first)
      LLVMPositionBuilderBefore(eb, first);
    else
      LLVMPositionBuilderAtEnd(eb, e);
    LLVMValueRef a = LLVMBuildAlloca(eb, g.vt, name);
    LLVMBuildStore(eb, g.cv(0), a);
    LLVMDisposeBuilder(eb);
    return a;
  }
  void stash(LLVMValueRef fnv) {
    for (uint32_t o : shadowOrder) {
      auto [it, isNew] = slots.try_emplace(o);
      if (isNew) {
        it->second = {entryAlloca(fnv, "nba"), entryAlloca(fnv, "nbabits")};
        slotOrder.push_back(o);
      }
      Shadow s = shadows[o];
      LLVMBuildStore(B(), s.val, it->second.first);
      LLVMBuildStore(B(), s.bits, it->second.second);
    }
    shadows.clear();
    shadowOrder.clear();
  }
  // The allocas are cleared before the processes run (stores at the start of each pass).
  void flush() {
    for (uint32_t o : slotOrder) {
      auto [vp, bp] = slots[o];
      LLVMValueRef v = LLVMBuildLoad2(B(), g.vt, vp, ""), b = LLVMBuildLoad2(B(), g.vt, bp, "");
      LLVMValueRef old = loadWord(word[o]);
      storeWord(word[o], g.Or(g.And(old, g.Not(b)), g.And(v, b)));
      LLVMBuildStore(B(), g.cv(0), bp);
    }
  }
};
}  // namespace

ObjectCode compileDigitalProgram(const dig::Kernel& image, const std::string& bytes, const CodegenOptions& options,
                                 const TargetInfo& target, IrDump dump, const char* programName,
                                 const DigitalModelSpec* model) {
  initLlvm();
  Unit x(options, target);
  x.tag = model ? model->name : programName ? programName : "program";
  Gen g(x, image);
  g.findDraws();
  CycleTables cycles;
  if (!model && !programName) cycles = emitCycles(x, image);
  g.clocks = cycles.numComponents != 0;
  g.derived = &cycles.derived;
  g.cycles = cycles.numComponents ? &cycles : nullptr;
  if (std::getenv("VAMSC_DIG_STATS") && !model && !programName)
    std::fprintf(stderr, "vamsc digital components:%s\n", cycles.note.c_str());
  // Bodies and expression functions grouped by Canon key: a group of several is one function
  // reading its ids from per-member tables. VAMSC_DIG_SHARE=0: one function each.
  const char* shareEnv = std::getenv("VAMSC_DIG_SHARE");
  bool share = !(shareEnv && shareEnv[0] == '0');
  struct Group {
    std::vector<uint32_t> members;
    std::unique_ptr<Canon> canon;  // the first member's
  };
  std::vector<Group> groups;
  std::unordered_map<std::string, uint32_t> byKey;
  auto classify = [&](uint32_t id, bool isCode) {
    auto c = std::make_unique<Canon>(image);
    if (isCode) c->marks = &cycles.derived;
    bool clock = false;  // a clock's thread is not shared: its code calls the kernel at the loop's head
    for (const dig::Plan::Clock& x : image.plan.clocks) clock = clock || (isCode && x.code == id);
    c->key.push_back(!isCode ? 'X' : g.staticCode[id] ? 'S' : clock ? 'K' : 'C');
    if (isCode)
      c->code(id);
    else
      c->expr(id);
    auto [it, isNew] = byKey.try_emplace(c->key, static_cast<uint32_t>(groups.size()));
    if (isNew) groups.push_back(Group{{}, std::move(c)});
    groups[it->second].members.push_back(id);
    return it->second;
  };
  auto idle = [](const std::vector<uint8_t>& of, size_t i) {
    return i < of.size() && of[i];
  };  // no code: the interpreter does what there is to do outside the kernels
  std::vector<uint32_t> codeGroup(image.codes.size(), kNone32);
  if (share)
    for (uint32_t k = 0; k < image.codes.size(); ++k)
      if (!idle(cycles.idleCode, k)) codeGroup[k] = classify(k, true);
  std::vector<uint8_t> wanted(image.exprs.size(), 0);
  auto want = [&](uint32_t id) {
    if (id < wanted.size() && g.narrow(id) && g.compiled(id)) wanted[id] = 1;
  };
  for (size_t a = 0; a < image.assigns.size(); ++a)
    if (!idle(cycles.idleAssign, a)) want(image.assigns[a].expr);
  for (const dig::EventControl& ec : image.eventControls)
    for (const dig::EventItem& it : ec.items)
      if (it.edge != 4) want(it.expr);
  std::vector<uint32_t> exprGroup(image.exprs.size(), kNone32);
  if (share)
    for (uint32_t id = 0; id < image.exprs.size(); ++id)
      if (wanted[id]) exprGroup[id] = classify(id, false);
  // The tables: per member of a group of several, its ids (Canon::table of its own canon).
  std::vector<uint32_t> data{0}, codeOff(image.codes.size(), 0), exprOff;
  bool anyShared = false, anySharedExpr = false;
  for (const Group& gr : groups) {
    if (gr.members.size() < 2) continue;
    bool isCode = gr.canon->key[0] != 'X';
    if (!isCode && exprOff.empty()) exprOff.assign(image.exprs.size(), 0);
    for (uint32_t m : gr.members) {
      Canon c(image);
      if (isCode) c.marks = &cycles.derived;
      c.key.push_back(gr.canon->key[0]);
      if (isCode)
        c.code(m);
      else
        c.expr(m);
      if (c.key != gr.canon->key) {
        std::fprintf(stderr, "vamsc: internal error: digital codegen: a shared body's key is not reproducible\n");
        std::abort();
      }
      (isCode ? codeOff : exprOff)[m] = static_cast<uint32_t>(data.size());
      c.table(data);
    }
    anyShared = true;
    anySharedExpr = anySharedExpr || !isCode;
  }
  if (anyShared) {
    auto u32s = [&](const std::vector<uint32_t>& v, const char* name) {
      std::vector<LLVMValueRef> e;
      e.reserve(v.size());
      for (uint32_t w : v) e.push_back(x.ci32(w));
      return x.privateConstant(LLVMConstArray2(x.i32, e.data(), e.size()), name);
    };
    g.relData = u32s(data, "vd_rel_data");
    g.relCode = u32s(codeOff, "vd_rel_code");
    if (anySharedExpr) g.relExpr = u32s(exprOff, "vd_rel_expr");
  }
  std::vector<LLVMValueRef> groupFn(groups.size(), nullptr);
  uint32_t sharedCodes = 0, sharedExprs = 0;
  LLVMValueRef fusion = Fuse(g).make();
  g.fused = fusion;
  std::vector<LLVMValueRef> codes;
  for (uint32_t k = 0; k < image.codes.size(); ++k) {
    uint32_t gi = codeGroup[k];
    if (idle(cycles.idleCode, k)) {
      codes.push_back(LLVMConstNull(x.ptr));
      continue;
    }
    if (gi == kNone32 || groups[gi].members.size() < 2) {
      codes.push_back(g.body(k));
      continue;
    }
    if (!groupFn[gi])
      groupFn[gi] = g.body(k, groups[gi].canon.get());
    else
      ++sharedCodes;
    codes.push_back(groupFn[gi]);
  }
  // Continuous assignments and event controls: their expressions as functions of their own.
  std::vector<LLVMValueRef> exprs(image.exprs.size(), LLVMConstNull(x.ptr));
  for (uint32_t id = 0; id < image.exprs.size(); ++id) {
    if (!wanted[id]) continue;
    uint32_t gi = exprGroup[id];
    if (gi == kNone32 || groups[gi].members.size() < 2) {
      exprs[id] = g.exprFn(id);
      continue;
    }
    if (!groupFn[gi])
      groupFn[gi] = g.exprFn(id, groups[gi].canon.get());
    else
      ++sharedExprs;
    exprs[id] = groupFn[gi];
  }

  // LLVM's work on a function grows with its instructions times its blocks (the ranges in which values live): one with
  // the text of many calls, branches and all, is compiled quickly rather than well. (Long runs without branches are
  // cut: llvm_split.cpp.)
  for (LLVMValueRef f = LLVMGetFirstFunction(x.mod); f; f = LLVMGetNextFunction(f)) {
    const bool hot = LLVMGetStringAttributeAtIndex(f, LLVMAttributeFunctionIndex, kCycleFunction.data(),
                                                   static_cast<unsigned>(kCycleFunction.size()));
    if (const size_t size = instructionCount(f);
        !coldFunction(f) && size > kMostBody && size * LLVMCountBasicBlocks(f) > (hot ? 300'000'000 : 40'000'000))
      x.attr(f, kColdFunction, "");
    // The nets of a value change dump are as many as the design has: beside what it costs to write their changes, how
    // they are computed is little.
    size_t length;
    if (!image.plan.dumped.empty() && !coldFunction(f) &&
        std::string_view(LLVMGetValueName2(f, &length)).find("_view_") != std::string_view::npos &&
        instructionCount(f) > kMostBody / 8)
      x.attr(f, kColdFunction, "");
  }

  LLVMValueRef blob = x.privateConstant(
      LLVMConstStringInContext(x.c, bytes.data(), static_cast<unsigned>(bytes.size()), 1), "vd_image");
  LLVMValueRef codeTable = x.privateConstant(LLVMConstArray2(x.ptr, codes.data(), codes.size()), "vd_codes");
  LLVMValueRef exprTable = x.privateConstant(LLVMConstArray2(x.ptr, exprs.data(), exprs.size()), "vd_exprs");
  auto or0 = [&](LLVMValueRef v) {
    return v ? v : LLVMConstNull(x.ptr);
  };
  // The library's tag for this layout, by its mangled name (vams::dig::ProgramAbi<layout>::tag).
  LLVMValueRef tag =
      LLVMAddGlobal(x.mod, x.i8, std::format("_ZN4vams3dig10ProgramAbiILm{}EE3tagE", dig::programLayout()).c_str());
  LLVMValueRef progVals[] = {x.ci64(dig::programLayout()),
                             tag,
                             blob,
                             x.ci64(bytes.size()),
                             x.ci32(static_cast<uint32_t>(codes.size())),
                             codeTable,
                             x.ci32(static_cast<uint32_t>(exprs.size())),
                             exprTable,
                             x.ci32(cycles.numComponents),
                             x.ci32(cycles.numUniforms),
                             x.ci32(cycles.numCaptured),
                             x.ci32(cycles.numLeads),
                             x.ci32(cycles.numMembers),
                             or0(cycles.components),
                             or0(cycles.uniforms),
                             or0(cycles.captured),
                             or0(cycles.leads),
                             or0(cycles.members),
                             x.ci32(cycles.numEvaluated),
                             x.ci32(cycles.numSays),
                             or0(cycles.evaluated),
                             or0(cycles.says),
                             or0(fusion)};
  LLVMValueRef progInit = LLVMConstStructInContext(x.c, progVals, static_cast<unsigned>(std::size(progVals)), 0);
  if (model) {  // a library model: vams_digital and the descriptor vams_model_<name> (ABI 6)
    LLVMValueRef prog = x.privateConstant(progInit, "vd_program");
    std::vector<LLVMValueRef> names, widths, dirs, decls;
    for (size_t i = 0; i < model->portNames.size(); ++i) {
      names.push_back(x.cstring(model->portNames[i]));
      widths.push_back(x.ci32(model->portWidth[i]));
      dirs.push_back(LLVMConstInt(x.i8, model->portDir[i], 0));
      decls.push_back(x.ci32(model->portDecl[i]));
    }
    LLVMValueRef null = LLVMConstNull(x.ptr);
    auto table = [&](LLVMTypeRef ty, std::vector<LLVMValueRef>& e, const char* label) {
      return e.empty() ? null : x.privateConstant(LLVMConstArray2(ty, e.data(), e.size()), label);
    };
    auto fn = [&](const char* name) {  // libvamsdig.a (runtime/vams_dig_lib.cpp); the types do not matter to a pointer
      LLVMValueRef f = LLVMGetNamedFunction(x.mod, name);
      return f ? f : LLVMAddFunction(x.mod, name, LLVMFunctionType(x.voidTy, nullptr, 0, 0));
    };
    std::vector<LLVMValueRef> fields{prog,
                                     LLVMConstReal(x.f64, model->tick),
                                     x.ci32(static_cast<uint32_t>(names.size())),
                                     x.ci32(0),
                                     table(x.ptr, names, ".port_names"),
                                     table(x.i32, widths, ".port_width"),
                                     table(x.i8, dirs, ".port_dir"),
                                     table(x.i32, decls, ".port_decl"),
                                     fn("vd_lib_create"),
                                     fn("vd_lib_destroy"),
                                     fn("vd_lib_set"),
                                     fn("vd_lib_get"),
                                     fn("vd_lib_next_time"),
                                     fn("vd_lib_run_until"),
                                     fn("vd_lib_now"),
                                     fn("vd_lib_finished"),
                                     fn("vd_lib_transcript"),
                                     fn("vd_lib_diagnostics")};
    // ABI 12: the two-state batch, when the design allows it (BatchGen).
    {
      BatchGen bg(x, image);
      const char* off = std::getenv("VAMSC_DIG_BATCH");
      bool ok = !(off && off[0] == '0') && bg.analyse(*model);
      if (!ok && bg.why.empty()) bg.why = "turned off";
      std::vector<LLVMValueRef> portWord;
      if (ok)
        for (uint32_t d : model->portDecl) portWord.push_back(x.ci32(bg.word[image.rep(d)]));
      fields.push_back(x.ci32(ok ? bg.W : 0));
      fields.push_back(x.ci32(ok ? bg.words : 0));
      fields.push_back(ok ? table(x.i32, portWord, ".batch_port_word") : null);
      fields.push_back(ok ? bg.function("vd_batch_init_" + model->name, false) : null);
      fields.push_back(ok ? bg.function("vd_batch_eval_" + model->name, true) : null);
      fields.push_back(ok ? null : x.cstring(bg.why));
      if (std::getenv("VAMSC_DIG_STATS"))
        std::fprintf(stderr, "vamsc digital batch of `%s`: %s\n", model->name.c_str(),
                     ok ? std::format("{} lanes, {} words", bg.W, bg.words).c_str() : bg.why.c_str());
    }
    LLVMValueRef digital = x.privateConstant(
        LLVMConstStructInContext(x.c, fields.data(), static_cast<unsigned>(fields.size()), 0), ".digital");
    if (!model->part) {
      emitDigitalDescriptor(x, model->name, *model->strings, digital);
    } else {
      LLVMSetValueName2(digital, digitalPartSymbol(model->name).c_str(), digitalPartSymbol(model->name).size());
      LLVMSetLinkage(digital, LLVMExternalLinkage);
      LLVMSetVisibility(digital, LLVMHiddenVisibility);
    }
    return finish(x, dump, true);
  }
  if (programName) {  // the digital half of a mixed design: the testbench's vams_mixed refers to it
    LLVMValueRef g = LLVMAddGlobal(x.mod, LLVMTypeOf(progInit), programName);
    LLVMSetInitializer(g, progInit);
    LLVMSetGlobalConstant(g, 1);
    return finish(x, dump, true);
  }
  LLVMValueRef prog = x.privateConstant(progInit, "vd_program");

  // The program's operator new and delete (runtime/vams_dig_program.cpp says what they do).
  auto forward = [&](const char* name, const char* to, LLVMTypeRef result, std::vector<LLVMTypeRef> params,
                     unsigned passed) {
    LLVMValueRef f =
        LLVMAddFunction(x.mod, name, LLVMFunctionType(result, params.data(), static_cast<unsigned>(params.size()), 0));
    LLVMTypeRef ty = LLVMFunctionType(result, params.data(), passed, 0);
    LLVMValueRef callee = LLVMGetNamedFunction(x.mod, to);
    if (!callee) callee = LLVMAddFunction(x.mod, to, ty);
    LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, f, "entry"));
    LLVMValueRef arg = LLVMGetParam(f, 0), r = LLVMBuildCall2(x.b, ty, callee, &arg, 1, "");
    result == x.voidTy ? LLVMBuildRetVoid(x.b) : LLVMBuildRet(x.b, r);
  };
  forward("_Znwm", "vams_dig_new", x.ptr, {x.i64}, 1);
  forward("_ZdlPv", "vams_dig_delete", x.voidTy, {x.ptr}, 1);
  forward("_ZdlPvm", "vams_dig_delete", x.voidTy, {x.ptr, x.i64}, 1);

  LLVMTypeRef mainParams[] = {x.i32, x.ptr};
  LLVMValueRef mainFn = LLVMAddFunction(x.mod, "main", LLVMFunctionType(x.i32, mainParams, 2, 0));
  LLVMTypeRef runParams[] = {x.ptr, x.i32, x.ptr};
  LLVMTypeRef runTy = LLVMFunctionType(x.i32, runParams, 3, 0);
  LLVMValueRef runFn = LLVMAddFunction(x.mod, "vams_dig_main", runTy);
  LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, mainFn, "entry"));
  LLVMValueRef args[] = {prog, LLVMGetParam(mainFn, 0), LLVMGetParam(mainFn, 1)};
  LLVMBuildRet(x.b, LLVMBuildCall2(x.b, runTy, runFn, args, 3, ""));
  if (std::getenv("VAMSC_DIG_STATS"))
    std::fprintf(stderr,
                 "vamsc digital: %u bodies, %u instructions compiled, %u taken by the kernel; %u expression functions; "
                 "%u expressions left to the kernel; %u bodies and %u expressions served by a shared function\n",
                 g.compiledCodes, g.compiledInstrs, g.steppedInstrs, g.compiledExprs, g.evaluatedExprs, sharedCodes,
                 sharedExprs);
  if (std::getenv("VAMSC_DIG_STATS"))
    for (int op = 0; op < 32; ++op)
      if (g.steppedOps[op]) std::fprintf(stderr, "vamsc digital op %d: %u\n", op, g.steppedOps[op]);
  return finish(x, dump, true);
}

}  // namespace vams::be
