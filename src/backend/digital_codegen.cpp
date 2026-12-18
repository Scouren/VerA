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
#include <cstring>
#include <format>

#include "digital_gen.h"
#include "llvm_unit.h"

namespace vams::be {
namespace {

using vd::EOp;
using vd::Expr;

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
  const vd::Image& img;
  LLVMValueRef h = nullptr, th = nullptr;   // the current function's parameters
  LLVMValueRef fn = nullptr;
  std::vector<int8_t> ok;   // per expression: compiled natively (1), not (0), unknown (-1)
  LLVMTypeRef stepTy, doneTy, evalTy, evalRealTy, condTy, assignBitsTy, assignRealTy, assignExprTy, changedTy, overridesTy, caseTy;
  LLVMValueRef stepFn, doneFn, evalFn, evalRealFn, condFn, assignBitsFn, assignRealFn, assignExprFn, changedFn, overridesFn, caseFn;
  uint32_t compiledCodes = 0, compiledInstrs = 0, steppedInstrs = 0, compiledExprs = 0;

  Gen(Unit& u, const vd::Image& i) : x(u), img(i), ok(i.exprs.size(), -1) {
    auto decl = [&](const char* name, LLVMTypeRef ret, std::initializer_list<LLVMTypeRef> params, LLVMTypeRef& ty) {
      std::vector<LLVMTypeRef> p(params);
      ty = LLVMFunctionType(ret, p.data(), static_cast<unsigned>(p.size()), 0);
      LLVMValueRef f = LLVMAddFunction(x.mod, name, ty);
      x.attr(f, LLVMAttributeFunctionIndex, "nounwind");
      return f;
    };
    stepFn = decl("vd_step", x.i32, {x.ptr, x.ptr}, stepTy);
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
  }

  LLVMBuilderRef B() const { return x.b; }
  LLVMValueRef c64(uint64_t v) const { return LLVMConstInt(x.i64, v, 0); }
  static uint64_t maskOf(uint32_t w) { return w >= 64 ? ~uint64_t(0) : (uint64_t(1) << w) - 1; }
  LLVMValueRef at(LLVMValueRef base, size_t off) const {
    LLVMValueRef idx = c64(off);
    return LLVMBuildGEP2(B(), x.i8, base, &idx, 1, "");
  }
  LLVMValueRef hotField(size_t off) const { return at(h, off); }
  LLVMBasicBlockRef block(const char* name) const { return LLVMAppendBasicBlockInContext(x.c, fn, name); }

  uint32_t rep(uint32_t obj) const {
    while (obj < img.alias.size() && img.alias[obj] != vd::kNone) obj = img.alias[obj];
    return obj;
  }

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
    auto same = [&](uint32_t c) { return compiled(c) && img.exprs[c].width == e.width; };
    switch (e.op) {
      case EOp::Const: return img.consts[e.a].width() == e.width;
      case EOp::Read: {
        uint32_t o = rep(e.a);
        const vd::Decl& d = img.objects[o];
        return !d.isAuto && d.kind != vd::ObjKind::Real && img.slot[o] != vd::kNone && d.width == e.width;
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
      case EOp::BitXnor: return same(e.a) && same(e.b);
      case EOp::Lt:
      case EOp::Le:
      case EOp::Gt:
      case EOp::Ge:
      case EOp::Eq:
      case EOp::Ne:
      case EOp::CaseEq:
      case EOp::CaseNe:
        return e.c != 2 && e.width == 1 && compiled(e.a) && compiled(e.b) && img.exprs[e.a].width == img.exprs[e.b].width;
      case EOp::LogNot:
      case EOp::RedAnd:
      case EOp::RedNand:
      case EOp::RedOr:
      case EOp::RedNor:
      case EOp::RedXor:
      case EOp::RedXnor: return e.width == 1 && compiled(e.a);
      case EOp::LogAnd:
      case EOp::LogOr: return e.width == 1 && compiled(e.a) && compiled(e.b);
      case EOp::Cond: return compiled(e.a) && same(e.b) && same(e.c);
      case EOp::Shl:
      case EOp::Shr:
      case EOp::AShl:
      case EOp::AShr: return same(e.a) && compiled(e.b);
      case EOp::PartSel: {
        if (!compiled(e.a)) return false;
        int64_t lo = static_cast<int32_t>(e.b);
        return lo >= 0 && lo + int64_t(e.width) <= int64_t(img.exprs[e.a].width);
      }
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
      case EOp::Repl: return compiled(e.b) && uint64_t(img.exprs[e.b].width) * e.a == e.width;
      default: return false;
    }
  }

  // ---- values ----
  Val load(uint32_t obj) {
    LLVMValueRef vals = LLVMBuildLoad2(B(), x.ptr, hotField(offsetof(vd::vd_hot, vals)), "vals");
    LLVMValueRef cell = at(vals, size_t(img.slot[obj]) * sizeof(LogicVec) + planeOffset());
    return Val{LLVMBuildLoad2(B(), x.i64, cell, "a"), LLVMBuildLoad2(B(), x.i64, at(cell, 8), "b")};
  }
  LLVMValueRef sext(LLVMValueRef v, uint32_t w) {
    if (w >= 64) return v;
    LLVMValueRef s = c64(64 - w);
    return LLVMBuildAShr(B(), LLVMBuildShl(B(), v, s, ""), s, "");
  }
  LLVMValueRef sel(LLVMValueRef c, LLVMValueRef t, LLVMValueRef f) { return LLVMBuildSelect(B(), c, t, f, ""); }
  LLVMValueRef ne0(LLVMValueRef v) { return LLVMBuildICmp(B(), LLVMIntNE, v, c64(0), ""); }
  LLVMValueRef eq0(LLVMValueRef v) { return LLVMBuildICmp(B(), LLVMIntEQ, v, c64(0), ""); }
  LLVMValueRef And(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildAnd(B(), p, q, ""); }
  LLVMValueRef Or(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildOr(B(), p, q, ""); }
  LLVMValueRef Xor(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildXor(B(), p, q, ""); }
  LLVMValueRef Not(LLVMValueRef p) { return LLVMBuildNot(B(), p, ""); }
  LLVMValueRef zext(LLVMValueRef i1v) { return LLVMBuildZExt(B(), i1v, x.i64, ""); }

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
  Val allX(uint32_t w) { return Val{c64(maskOf(w)), c64(maskOf(w))}; }
  Val arith(LLVMValueRef unk, LLVMValueRef r, uint32_t w) {
    LLVMValueRef m = c64(maskOf(w));
    return Val{sel(unk, m, And(r, m)), sel(unk, m, c64(0))};
  }

  Val ex(uint32_t id) {
    if (!compiled(id)) return fallback(id);
    const Expr& e = img.exprs[id];
    uint32_t w = e.width;
    LLVMValueRef m = c64(maskOf(w));
    switch (e.op) {
      case EOp::Const: {
        const LogicVec& c = img.consts[e.a];
        return Val{c64(c.a()[0]), c64(c.b()[0])};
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
        LLVMValueRef r = e.op == EOp::Add ? LLVMBuildAdd(B(), p.a, q.a, "") : e.op == EOp::Sub ? LLVMBuildSub(B(), p.a, q.a, "") : LLVMBuildMul(B(), p.a, q.a, "");
        return arith(ne0(Or(p.b, q.b)), r, w);
      }
      case EOp::Lt:
      case EOp::Le:
      case EOp::Gt:
      case EOp::Ge: {
        Val p = ex(e.a), q = ex(e.b);
        uint32_t wo = img.exprs[e.a].width;
        bool sgn = e.c == 1;
        LLVMValueRef pa = sgn ? sext(p.a, wo) : p.a, qa = sgn ? sext(q.a, wo) : q.a;
        LLVMIntPredicate pred = e.op == EOp::Lt ? (sgn ? LLVMIntSLT : LLVMIntULT) : e.op == EOp::Le ? (sgn ? LLVMIntSLE : LLVMIntULE)
                                : e.op == EOp::Gt                   ? (sgn ? LLVMIntSGT : LLVMIntUGT)
                                                                    : (sgn ? LLVMIntSGE : LLVMIntUGE);
        LLVMValueRef r = zext(LLVMBuildICmp(B(), pred, pa, qa, ""));
        LLVMValueRef unk = ne0(Or(p.b, q.b));
        return Val{sel(unk, c64(1), r), sel(unk, c64(1), c64(0))};
      }
      case EOp::Eq:
      case EOp::Ne: {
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
        LLVMValueRef same = And(LLVMBuildICmp(B(), LLVMIntEQ, p.a, q.a, ""), LLVMBuildICmp(B(), LLVMIntEQ, p.b, q.b, ""));
        if (e.op == EOp::CaseNe) same = Not(same);
        return Val{zext(same), c64(0)};
      }
      case EOp::LogNot: {
        LLVMValueRef one, zero;
        truth(ex(e.a), one, zero);
        return bit3(zero, one);
      }
      case EOp::LogAnd:
      case EOp::LogOr: {
        LLVMValueRef p1, p0, q1, q0;
        truth(ex(e.a), p1, p0);
        truth(ex(e.b), q1, q0);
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
          zero = ne0(And(And(Not(v.a), Not(v.b)), c64(mo)));
          one = And(Not(zero), eq0(v.b));
        } else if (e.op == EOp::RedOr || e.op == EOp::RedNor) {
          truth(v, one, zero);
        } else {
          LLVMValueRef known = eq0(v.b);
          LLVMTypeRef ty = x.i64;
          LLVMValueRef ctpop = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID("llvm.ctpop", 10), &ty, 1);
          LLVMValueRef args[] = {v.a};
          LLVMValueRef pop = LLVMBuildCall2(B(), LLVMFunctionType(x.i64, &ty, 1, 0), ctpop, args, 1, "");
          LLVMValueRef odd = ne0(And(pop, c64(1)));
          one = And(known, odd);
          zero = And(known, Not(odd));
        }
        bool inv = e.op == EOp::RedNand || e.op == EOp::RedNor || e.op == EOp::RedXnor;
        return inv ? bit3(zero, one) : bit3(one, zero);
      }
      case EOp::Cond: {
        LLVMValueRef c1, c0;
        truth(ex(e.a), c1, c0);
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
        LLVMValueRef big = LLVMBuildICmp(B(), LLVMIntUGE, n.a, c64(w), "");
        LLVMValueRef amt = sel(LLVMBuildICmp(B(), LLVMIntUGT, n.a, c64(63), ""), c64(63), n.a);
        Val r;
        if (e.op == EOp::Shl || e.op == EOp::AShl) {
          r = Val{sel(big, c64(0), And(LLVMBuildShl(B(), v.a, amt, ""), m)), sel(big, c64(0), And(LLVMBuildShl(B(), v.b, amt, ""), m))};
        } else if (e.op == EOp::AShr && e.isSigned()) {
          r = Val{And(LLVMBuildAShr(B(), sext(v.a, w), amt, ""), m), And(LLVMBuildAShr(B(), sext(v.b, w), amt, ""), m)};
        } else {
          r = Val{sel(big, c64(0), LLVMBuildLShr(B(), v.a, amt, "")), sel(big, c64(0), LLVMBuildLShr(B(), v.b, amt, ""))};
        }
        return Val{sel(unk, m, r.a), sel(unk, m, r.b)};
      }
      case EOp::PartSel: {
        Val v = ex(e.a);
        LLVMValueRef s = c64(static_cast<uint64_t>(static_cast<int32_t>(e.b)));
        return Val{And(LLVMBuildLShr(B(), v.a, s, ""), m), And(LLVMBuildLShr(B(), v.b, s, ""), m)};
      }
      case EOp::BitSel: {
        Val v = ex(e.a), i = ex(e.b);
        const Expr& ie = img.exprs[e.b];
        elab::Dim d = elab::dimAt(img.extra, e.c);
        LLVMValueRef idx = ie.isSigned() ? sext(i.a, ie.width) : i.a;
        int64_t lo = std::min(d.left, d.right), hi = std::max(d.left, d.right);
        LLVMValueRef inRange = And(LLVMBuildICmp(B(), LLVMIntSGE, idx, c64(static_cast<uint64_t>(lo)), ""), LLVMBuildICmp(B(), LLVMIntSLE, idx, c64(static_cast<uint64_t>(hi)), ""));
        LLVMValueRef off = d.left >= d.right ? LLVMBuildSub(B(), idx, c64(static_cast<uint64_t>(d.right)), "") : LLVMBuildSub(B(), c64(static_cast<uint64_t>(d.right)), idx, "");
        LLVMValueRef safe = sel(inRange, And(off, c64(63)), c64(0));
        LLVMValueRef bitA = And(LLVMBuildLShr(B(), v.a, safe, ""), c64(1)), bitB = And(LLVMBuildLShr(B(), v.b, safe, ""), c64(1));
        LLVMValueRef good = And(inRange, eq0(i.b));
        return Val{sel(good, bitA, c64(1)), sel(good, bitB, c64(1))};
      }
      case EOp::Concat: {
        LLVMValueRef a = c64(0), b = c64(0);
        uint32_t n = img.extra[e.a];
        for (uint32_t k = 0; k < n; ++k) {
          uint32_t p = img.extra[e.a + 1 + k];
          uint32_t wp = img.exprs[p].width;
          Val v = ex(p);
          if (k) {
            a = LLVMBuildShl(B(), a, c64(wp), "");
            b = LLVMBuildShl(B(), b, c64(wp), "");
          }
          a = Or(a, v.a);
          b = Or(b, v.b);
        }
        return Val{a, b};
      }
      case EOp::Repl: {
        Val v = ex(e.b);
        uint32_t wi = img.exprs[e.b].width;
        LLVMValueRef a = c64(0), b = c64(0);
        for (uint32_t k = 0; k < e.a; ++k) {
          if (k) {
            a = LLVMBuildShl(B(), a, c64(wi), "");
            b = LLVMBuildShl(B(), b, c64(wi), "");
          }
          a = Or(a, v.a);
          b = Or(b, v.b);
        }
        return Val{a, b};
      }
      default: return fallback(id);
    }
  }

  // The kernel evaluates it (ExprEval over the same storage).
  Val fallback(uint32_t id) {
    LLVMBasicBlockRef entry = LLVMGetEntryBasicBlock(fn);
    LLVMBuilderRef eb = LLVMCreateBuilderInContext(x.c);
    LLVMValueRef first = LLVMGetFirstInstruction(entry);
    if (first) LLVMPositionBuilderBefore(eb, first);
    else LLVMPositionBuilderAtEnd(eb, entry);
    LLVMValueRef buf = LLVMBuildAlloca(eb, LLVMArrayType2(x.i64, 2), "planes");
    LLVMDisposeBuilder(eb);
    LLVMValueRef args[] = {h, x.ci32(id), buf};
    LLVMBuildCall2(B(), evalTy, evalFn, args, 3, "");
    return Val{LLVMBuildLoad2(B(), x.i64, buf, "a"), LLVMBuildLoad2(B(), x.i64, at(buf, 8), "b")};
  }

  // The truth of a condition (9.4): known nonzero.
  LLVMValueRef cond(uint32_t id) {
    if (narrow(id) && compiled(id)) {
      LLVMValueRef one, zero;
      truth(ex(id), one, zero);
      return one;
    }
    LLVMValueRef args[] = {h, x.ci32(id)};
    return LLVMBuildICmp(B(), LLVMIntNE, LLVMBuildCall2(B(), condTy, condFn, args, 2, ""), x.ci32(0), "");
  }

  // ---- writes ----
  // A whole vector variable of at most 64 bits in static storage: the compiled code writes
  // it (Rt::writeBits), unless an assign or force may hold something.
  bool directTarget(const vd::LVal& l) const {
    if (l.op != vd::LOp::Whole || l.isReal || l.obj == vd::kNone || l.index != vd::kNone) return false;
    uint32_t o = rep(l.obj);
    const vd::Decl& d = img.objects[o];
    return !d.isAuto && d.kind == vd::ObjKind::Var && d.width <= 64 && d.width == l.width && img.slot[o] != vd::kNone;
  }
  void storeWhole(const vd::LVal& l, Val v, uint32_t vw, uint32_t lval) {
    uint32_t o = rep(l.obj), w = l.width;
    if (vw > w) v = Val{And(v.a, c64(maskOf(w))), And(v.b, c64(maskOf(w)))};
    LLVMBasicBlockRef held = block("held"), fast = block("fast"), write = block("write"), done = block("written");
    LLVMValueRef hArgs[] = {h};
    LLVMValueRef any = LLVMBuildCall2(B(), overridesTy, overridesFn, hArgs, 1, "");
    LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntNE, any, x.ci32(0), ""), held, fast);
    LLVMPositionBuilderAtEnd(B(), held);
    LLVMValueRef args[] = {h, x.ci32(lval), v.a, v.b, x.ci32(vw > w ? w : vw)};
    LLVMBuildCall2(B(), assignBitsTy, assignBitsFn, args, 5, "");
    LLVMBuildBr(B(), done);
    LLVMPositionBuilderAtEnd(B(), fast);
    LLVMValueRef vals = LLVMBuildLoad2(B(), x.ptr, hotField(offsetof(vd::vd_hot, vals)), "vals");
    LLVMValueRef cell = at(vals, size_t(img.slot[o]) * sizeof(LogicVec) + planeOffset());
    LLVMValueRef ca = LLVMBuildLoad2(B(), x.i64, cell, ""), cb = LLVMBuildLoad2(B(), x.i64, at(cell, 8), "");
    LLVMValueRef same = And(LLVMBuildICmp(B(), LLVMIntEQ, ca, v.a, ""), LLVMBuildICmp(B(), LLVMIntEQ, cb, v.b, ""));
    LLVMBuildCondBr(B(), same, done, write);
    LLVMPositionBuilderAtEnd(B(), write);
    LLVMBuildStore(B(), v.a, cell);
    LLVMBuildStore(B(), v.b, at(cell, 8));
    LLVMValueRef cArgs[] = {h, x.ci32(o)};
    LLVMBuildCall2(B(), changedTy, changedFn, cArgs, 2, "");
    LLVMBuildBr(B(), done);
    LLVMPositionBuilderAtEnd(B(), done);
  }

  // ---- bodies ----
  void storePc(uint32_t pc) { LLVMBuildStore(B(), x.ci32(pc), th); }
  void ret(int32_t v) { LLVMBuildRet(B(), x.ci32(static_cast<uint32_t>(v))); }
  void count() {
    LLVMValueRef p = hotField(offsetof(vd::vd_hot, statements));
    LLVMBuildStore(B(), LLVMBuildAdd(B(), LLVMBuildLoad2(B(), x.i64, p, ""), c64(1), ""), p);
  }
  void setScope(uint32_t scope) { LLVMBuildStore(B(), x.ci32(scope), hotField(offsetof(vd::vd_hot, curScope))); }
  LLVMValueRef overBudget() {
    LLVMValueRef s = LLVMBuildLoad2(B(), x.i64, hotField(offsetof(vd::vd_hot, statements)), "");
    LLVMValueRef b = LLVMBuildLoad2(B(), x.i64, hotField(offsetof(vd::vd_hot, stepBudget)), "");
    return LLVMBuildICmp(B(), LLVMIntUGT, s, b, "");
  }
  // After an instruction that went on to `pc` (Sim::step returned true; `checkFinished`:
  // it returned !finished): stop when the run is over, report a runaway, else go on.
  void cont(uint32_t pc, LLVMBasicBlockRef target, bool checkFinished) {
    if (checkFinished) {
      LLVMValueRef f = LLVMBuildLoad2(B(), x.i8, hotField(offsetof(vd::vd_hot, finished)), "");
      LLVMBasicBlockRef stop = block("stop"), go = block("go");
      LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntNE, f, LLVMConstInt(x.i8, 0, 0), ""), stop, go);
      LLVMPositionBuilderAtEnd(B(), stop);
      storePc(pc);
      ret(0);
      LLVMPositionBuilderAtEnd(B(), go);
    }
    LLVMBasicBlockRef spent = block("spent");
    LLVMBuildCondBr(B(), overBudget(), spent, target);
    LLVMPositionBuilderAtEnd(B(), spent);
    storePc(pc);
    ret(2);
  }

  LLVMValueRef body(uint32_t k) {
    const vd::Code& code = img.codes[k];
    LLVMTypeRef params[] = {x.ptr, x.ptr};
    fn = LLVMAddFunction(x.mod, std::format("vd_code_{}", k).c_str(), LLVMFunctionType(x.i32, params, 2, 0));
    LLVMSetLinkage(fn, LLVMInternalLinkage);
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    h = LLVMGetParam(fn, 0);
    th = LLVMGetParam(fn, 1);
    LLVMBasicBlockRef entry = block("entry"), dispatch = block("dispatch"), end = block("end");
    LLVMPositionBuilderAtEnd(B(), entry);
    LLVMBuildBr(B(), dispatch);
    size_t n = code.ins.size();
    std::vector<LLVMBasicBlockRef> bb(n);
    for (size_t i = 0; i < n; ++i) bb[i] = block(std::format("i{}", i).c_str());
    auto target = [&](uint32_t pc) { return pc < n ? bb[pc] : end; };
    LLVMPositionBuilderAtEnd(B(), dispatch);
    LLVMValueRef pc = LLVMBuildLoad2(B(), x.i32, th, "pc");
    LLVMValueRef sw = LLVMBuildSwitch(B(), pc, end, static_cast<unsigned>(n));
    for (size_t i = 0; i < n; ++i) LLVMAddCase(sw, x.ci32(static_cast<uint32_t>(i)), bb[i]);
    LLVMPositionBuilderAtEnd(B(), end);   // past the last instruction: the body is done (Sim::step)
    LLVMValueRef dargs[] = {h, th};
    LLVMBuildCall2(B(), doneTy, doneFn, dargs, 2, "");
    ret(0);

    for (uint32_t i = 0; i < n; ++i) {
      const vd::Instr& in = code.ins[i];
      LLVMPositionBuilderAtEnd(B(), bb[i]);
      switch (in.op) {
        case vd::SOp::Jump:
          if (in.flags & 1) break;
          count();
          cont(in.a, target(in.a), false);
          ++compiledInstrs;
          continue;
        case vd::SOp::JumpIfNot: {
          count();
          setScope(in.scope);
          LLVMValueRef c = cond(in.b);
          LLVMBasicBlockRef t = block("then"), f = block("else");
          LLVMBuildCondBr(B(), c, t, f);
          LLVMPositionBuilderAtEnd(B(), t);
          cont(i + 1, target(i + 1), true);
          LLVMPositionBuilderAtEnd(B(), f);
          cont(in.a, target(in.a), true);
          ++compiledInstrs;
          continue;
        }
        case vd::SOp::Assign: {
          count();
          setScope(in.scope);
          const vd::LVal& l = img.lvals[in.a];
          if (directTarget(l) && narrow(in.b)) {
            storeWhole(l, ex(in.b), img.exprs[in.b].width, in.a);
          } else if (!l.isReal && narrow(in.b)) {
            Val v = ex(in.b);
            LLVMValueRef args[] = {h, x.ci32(in.a), v.a, v.b, x.ci32(img.exprs[in.b].width)};
            LLVMBuildCall2(B(), assignBitsTy, assignBitsFn, args, 5, "");
          } else {
            LLVMValueRef args[] = {h, x.ci32(in.a), x.ci32(in.b)};
            LLVMBuildCall2(B(), assignExprTy, assignExprFn, args, 3, "");
          }
          cont(i + 1, target(i + 1), true);
          ++compiledInstrs;
          continue;
        }
        case vd::SOp::Case: {
          if (!narrow(in.a) || !compiled(in.a)) break;
          uint32_t nItems = img.extra[in.b];
          bool all = true;
          for (uint32_t k = 0; k < nItems; k += 2) all = all && narrow(img.extra[in.b + 1 + k]) && compiled(img.extra[in.b + 1 + k]) && img.exprs[img.extra[in.b + 1 + k]].width == img.exprs[in.a].width;
          if (!all) break;
          count();
          setScope(in.scope);
          Val sv = ex(in.a);
          for (uint32_t k = 0; k < nItems; k += 2) {
            Val iv = ex(img.extra[in.b + 1 + k]);
            LLVMValueRef match;
            if (in.flags == 0) {
              match = And(LLVMBuildICmp(B(), LLVMIntEQ, sv.a, iv.a, ""), LLVMBuildICmp(B(), LLVMIntEQ, sv.b, iv.b, ""));
            } else {
              // lv::caseMatch: casex ignores x and z bits of either side, casez z bits.
              LLVMValueRef dont = in.flags == 2 ? Or(sv.b, iv.b) : Or(And(Not(sv.a), sv.b), And(Not(iv.a), iv.b));
              match = eq0(And(Or(Xor(sv.a, iv.a), Xor(sv.b, iv.b)), Not(dont)));
            }
            uint32_t tpc = img.extra[in.b + 2 + k];
            LLVMBasicBlockRef hit = block("hit"), next = block("next");
            LLVMBuildCondBr(B(), match, hit, next);
            LLVMPositionBuilderAtEnd(B(), hit);
            cont(tpc, target(tpc), true);
            LLVMPositionBuilderAtEnd(B(), next);
          }
          cont(in.c, target(in.c), true);
          ++compiledInstrs;
          continue;
        }
        default: break;
      }
      // The kernel's interpreter takes the instruction.
      ++steppedInstrs;
      storePc(i);
      LLVMValueRef args[] = {h, th};
      LLVMValueRef r = LLVMBuildCall2(B(), stepTy, stepFn, args, 2, "");
      LLVMBasicBlockRef stopped = block("stopped"), went = block("went"), spent = block("spent"), same = block("same"), other = block("other");
      LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntEQ, r, x.ci32(0), ""), stopped, went);
      LLVMPositionBuilderAtEnd(B(), stopped);
      ret(0);
      LLVMPositionBuilderAtEnd(B(), went);
      LLVMBuildCondBr(B(), overBudget(), spent, same);
      LLVMPositionBuilderAtEnd(B(), spent);
      ret(2);
      LLVMPositionBuilderAtEnd(B(), same);
      LLVMValueRef codeNow = LLVMBuildLoad2(B(), x.i32, at(th, offsetof(vd::Thread, code)), "");
      LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntEQ, codeNow, x.ci32(k), ""), dispatch, other);
      LLVMPositionBuilderAtEnd(B(), other);
      ret(1);
    }
    ++compiledCodes;
    return fn;
  }

  // A narrow expression the kernel evaluates on its own: `void vd_x_<id>(vd_hot*, uint64_t out[2])`.
  LLVMValueRef exprFn(uint32_t id) {
    LLVMTypeRef params[] = {x.ptr, x.ptr};
    fn = LLVMAddFunction(x.mod, std::format("vd_x_{}", id).c_str(), LLVMFunctionType(x.voidTy, params, 2, 0));
    LLVMSetLinkage(fn, LLVMInternalLinkage);
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    h = LLVMGetParam(fn, 0);
    th = nullptr;
    LLVMValueRef out = LLVMGetParam(fn, 1);
    LLVMPositionBuilderAtEnd(B(), block("entry"));
    Val v = ex(id);
    LLVMBuildStore(B(), v.a, out);
    LLVMBuildStore(B(), v.b, at(out, 8));
    LLVMBuildRetVoid(B());
    ++compiledExprs;
    return fn;
  }
};

}  // namespace

ObjectCode compileDigitalProgram(const vd::Image& image, const CodegenOptions& options, const TargetInfo& target, IrDump dump) {
  initLlvm();
  Unit x(options, target);
  Gen g(x, image);
  std::vector<LLVMValueRef> codes;
  for (uint32_t k = 0; k < image.codes.size(); ++k) codes.push_back(g.body(k));
  // Continuous assignments and event controls: their expressions as functions of their own.
  std::vector<LLVMValueRef> exprs(image.exprs.size(), LLVMConstNull(x.ptr));
  auto want = [&](uint32_t id) {
    if (id < exprs.size() && !LLVMIsNull(exprs[id]) ) return;
    if (g.narrow(id) && g.compiled(id)) exprs[id] = g.exprFn(id);
  };
  for (const vd::ContAssign& a : image.assigns) want(a.expr);
  for (const vd::EventControl& ec : image.eventControls)
    for (const vd::EventItem& it : ec.items)
      if (it.edge != 4) want(it.expr);

  std::string bytes = image.serialize();
  LLVMValueRef blob = x.privateConstant(LLVMConstStringInContext(x.c, bytes.data(), static_cast<unsigned>(bytes.size()), 1), "vd_image");
  LLVMValueRef codeTable = x.privateConstant(LLVMConstArray2(x.ptr, codes.data(), codes.size()), "vd_codes");
  LLVMValueRef exprTable = x.privateConstant(LLVMConstArray2(x.ptr, exprs.data(), exprs.size()), "vd_exprs");
  LLVMTypeRef progFields[] = {x.ptr, x.i64, x.i32, x.ptr, x.i32, x.ptr};
  LLVMTypeRef progTy = LLVMStructTypeInContext(x.c, progFields, 6, 0);
  LLVMValueRef progVals[] = {blob, x.ci64(bytes.size()), x.ci32(static_cast<uint32_t>(codes.size())), codeTable, x.ci32(static_cast<uint32_t>(exprs.size())), exprTable};
  LLVMValueRef prog = x.privateConstant(LLVMConstStructInContext(x.c, progVals, 6, 0), "vd_program");

  LLVMTypeRef mainParams[] = {x.i32, x.ptr};
  LLVMValueRef mainFn = LLVMAddFunction(x.mod, "main", LLVMFunctionType(x.i32, mainParams, 2, 0));
  LLVMTypeRef runParams[] = {x.ptr, x.i32, x.ptr};
  LLVMTypeRef runTy = LLVMFunctionType(x.i32, runParams, 3, 0);
  LLVMValueRef runFn = LLVMAddFunction(x.mod, "vams_dig_main", runTy);
  LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, mainFn, "entry"));
  LLVMValueRef args[] = {prog, LLVMGetParam(mainFn, 0), LLVMGetParam(mainFn, 1)};
  LLVMBuildRet(x.b, LLVMBuildCall2(x.b, runTy, runFn, args, 3, ""));
  return finish(x, dump, true);
}

}  // namespace vams::be
