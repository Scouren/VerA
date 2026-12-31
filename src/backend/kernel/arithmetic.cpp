// Arithmetic in LLVM IR with the bits of the interpreter: reals, 32-bit and 64-bit integers (base/int_semantics.h), and the pure
// built-ins with their partial derivatives (sema/builtins.h).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>

#include "vams_gm.h"
#include "emitter.h"

namespace vams::be {

// C's `v != 0.0`; a 64-bit integer's bits not all 0
LLVMValueRef KernelEmitter::truth(uint32_t user, uint32_t id) {
  if (storedBit(id)) return cachedBit(plan->slot[id]);
  if (isLong(id)) return LLVMBuildICmp(b, LLVMIntNE, longOf(value(user, id)), x.ci64(0), "");
  if (id < flag_.size() && flag_[id] && !spilled_[id]) return flag_[id];  // the i1 the 0.0/1.0 was made from
  return LLVMBuildFCmp(b, LLVMRealUNE, value(user, id), zero, "");
}

// gm_ir.cpp
LLVMValueRef KernelEmitter::libm(const char* name, LLVMValueRef a, LLVMValueRef c) {
  if (LLVMBool lost = 0; W_ && !lanes_ && !(c && LLVMIsAConstantFP(c) && LLVMConstRealGetDouble(c, &lost) == 2.0))
    if (LLVMValueRef call = keptMath(x, name, a, c)) return call;
  return callMath(x, name, a, c, 1);
}

// The remainder of two 32-bit integers. By a literal it is an integer remainder, which LLVM turns into
// shifts and multiplications. NaN (an earlier modulus by 0) stays; an integer has no -0, which fmod gives.
LLVMValueRef KernelEmitter::intModulus(LLVMValueRef a, LLVMValueRef y) {
  LLVMBool lost = 0;
  const double d =
      LLVMIsAConstantFP(y) ? std::fabs(LLVMConstRealGetDouble(y, &lost)) : 0.0;  // the divisor's sign does not matter
  if (!(d >= 1.0 && d < 2147483648.0)) return LLVMBuildFAdd(b, libm("fmod", a, y), zero, "");
  LLVMValueRef number = LLVMBuildFCmp(b, LLVMRealORD, a, a, "");
  LLVMValueRef n = LLVMBuildFPToSI(b, LLVMBuildSelect(b, number, a, zero, ""), x.i32, "");
  LLVMValueRef rest = LLVMBuildSIToFP(b, LLVMBuildSRem(b, n, x.ci32(static_cast<uint64_t>(d)), ""), x.f64, "");
  return LLVMBuildSelect(b, number, rest, a, "");
}

LLVMValueRef KernelEmitter::intrinsic(const char* name, LLVMValueRef v) {
  return x.fp(x.intrinsic(name, {v}));
}

LLVMValueRef KernelEmitter::select(LLVMValueRef c, LLVMValueRef a, LLVMValueRef e) {
  if (a == e) return a;
  if (LLVMIsAConstantInt(c)) return LLVMConstIntGetZExtValue(c) != 0 ? a : e;
  return LLVMBuildSelect(b, c, a, e, "");
}

// wrapInt32 (base/int_semantics.h): the low 32 bits of an integral value as a signed
// number; not finite or beyond 64 bits: 0.
LLVMValueRef KernelEmitter::wrap32(LLVMValueRef v) {
  LLVMValueRef fits = LLVMBuildFCmp(b, LLVMRealOLT, intrinsic("llvm.fabs", v), c(9.2e18), "");
  LLVMValueRef w =
      LLVMBuildSIToFP(b, LLVMBuildTrunc(b, LLVMBuildFPToSI(b, select(fits, v, zero), x.i64, ""), x.i32, ""), x.f64, "");
  return select(fits, w, zero);
}

// The i32 that v, a double, was made of, or is.
LLVMValueRef KernelEmitter::int32(LLVMValueRef v) {
  if (LLVMIsAInstruction(v) && LLVMGetInstructionOpcode(v) == LLVMSIToFP && LLVMTypeOf(LLVMGetOperand(v, 0)) == x.i32)
    return LLVMGetOperand(v, 0);
  return LLVMBuildFPToSI(b, v, x.i32, "");
}

// bitsOperand of evalArith: NaN gives 0, values beyond 64 bits saturate.
LLVMValueRef KernelEmitter::bits(LLVMValueRef v) {
  return saturated(v, x.i64);
}

// Rounded to 0; NaN gives 0, and what does not fit the end of the type.
LLVMValueRef KernelEmitter::saturated(LLVMValueRef v, LLVMTypeRef to) {
  LLVMTypeRef types[2] = {to, x.f64};
  const char* name = "llvm.fptosi.sat";
  LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(name, std::strlen(name)), types, 2);
  LLVMTypeRef param = x.f64;
  return LLVMBuildCall2(b, LLVMFunctionType(to, &param, 1, 0), f, &v, 1, "");
}

// realToInt32: rounded half away from zero, saturating, NaN 0 (as a double). An integer has no -0, which -0.3 rounds to.
LLVMValueRef KernelEmitter::realToInt32(LLVMValueRef v) {
  LLVMValueRef r = LLVMBuildFAdd(b, intrinsic("llvm.round", v), zero, "");
  r = select(LLVMBuildFCmp(b, LLVMRealUNO, r, r, ""), zero, r);
  return select(less(r, c(-2147483648.0)), c(-2147483648.0), select(greater(r, c(2147483647.0)), c(2147483647.0), r));
}

// Type::Long arithmetic, comparison, logic (evalLong, base/int_semantics.h): i64 operations
// on the bits of the slots, wrapping; a comparison or logic op gives Long 0 or 1. False:
// not such an op (it moves the slot: const, param, select, phi, arg, load).
bool KernelEmitter::longArith(uint32_t i, const ir::Inst& in) {
  const AOp op = static_cast<AOp>(in.op);
  auto A = [&] {
    return longOf(value(i, in.a));
  };
  auto Y = [&] {
    return longOf(value(i, in.b));
  };
  auto cmp = [&](LLVMIntPredicate p) {
    return longFlag(LLVMBuildICmp(b, p, A(), Y(), ""));
  };
  LLVMValueRef zero64 = x.ci64(0), one64 = x.ci64(1), r = nullptr;
  switch (op) {
    case AOp::Neg: r = LLVMBuildSub(b, zero64, A(), ""); break;
    case AOp::LogNot: return val_[i] = longFlag(LLVMBuildICmp(b, LLVMIntEQ, A(), zero64, "")), true;
    case AOp::BitNot: r = LLVMBuildNot(b, A(), ""); break;
    case AOp::Add: r = LLVMBuildAdd(b, A(), Y(), ""); break;
    case AOp::Sub: r = LLVMBuildSub(b, A(), Y(), ""); break;
    case AOp::Mul: r = LLVMBuildMul(b, A(), Y(), ""); break;
    case AOp::Div:
    case AOp::Mod: {  // by 0: 0; by -1: 0 - x (div), 0 (mod); no trap
      LLVMValueRef a = A(), y = Y();
      LLVMValueRef special = LLVMBuildOr(b, LLVMBuildICmp(b, LLVMIntEQ, y, zero64, ""),
                                         LLVMBuildICmp(b, LLVMIntEQ, y, x.ci64(~uint64_t(0)), ""), "");
      LLVMValueRef safe = LLVMBuildSelect(b, special, one64, y, "");
      LLVMValueRef q = op == AOp::Div ? LLVMBuildSDiv(b, a, safe, "") : LLVMBuildSRem(b, a, safe, "");
      LLVMValueRef alt = op == AOp::Div ? LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntEQ, y, zero64, ""), zero64,
                                                          LLVMBuildSub(b, zero64, a, ""), "")
                                        : zero64;
      r = LLVMBuildSelect(b, special, alt, q, "");
      break;
    }
    case AOp::UDiv:
    case AOp::UMod: {  // by 0: 0; no trap
      LLVMValueRef a = A(), y = Y(), none = LLVMBuildICmp(b, LLVMIntEQ, y, zero64, "");
      LLVMValueRef safe = LLVMBuildSelect(b, none, one64, y, "");
      r = LLVMBuildSelect(b, none, zero64,
                          op == AOp::UDiv ? LLVMBuildUDiv(b, a, safe, "") : LLVMBuildURem(b, a, safe, ""), "");
      break;
    }
    case AOp::Pow:
      r = LLVMBuildCall2(b, powInt64Type(), powInt64(), std::array<LLVMValueRef, 2>{A(), Y()}.data(), 2, "");
      break;
    case AOp::CmpLt: return val_[i] = cmp(LLVMIntSLT), true;
    case AOp::CmpLe: return val_[i] = cmp(LLVMIntSLE), true;
    case AOp::CmpGt: return val_[i] = cmp(LLVMIntSGT), true;
    case AOp::CmpGe: return val_[i] = cmp(LLVMIntSGE), true;
    case AOp::CmpEq: return val_[i] = cmp(LLVMIntEQ), true;
    case AOp::CmpNe: return val_[i] = cmp(LLVMIntNE), true;
    case AOp::LogAnd: return val_[i] = longFlag(LLVMBuildAnd(b, truth(i, in.a), truth(i, in.b), "")), true;
    case AOp::LogOr: return val_[i] = longFlag(LLVMBuildOr(b, truth(i, in.a), truth(i, in.b), "")), true;
    case AOp::BitAnd: r = LLVMBuildAnd(b, A(), Y(), ""); break;
    case AOp::BitOr: r = LLVMBuildOr(b, A(), Y(), ""); break;
    case AOp::BitXor: r = LLVMBuildXor(b, A(), Y(), ""); break;
    case AOp::Shl:
    case AOp::LShr:
    case AOp::AShr: {  // the count unsigned; 64 or more vacates every bit (ashr: the sign)
      LLVMValueRef a = A(), n = Y();
      LLVMValueRef wide = LLVMBuildICmp(b, LLVMIntUGE, n, x.ci64(64), "");
      LLVMValueRef k = LLVMBuildAnd(b, n, x.ci64(63), "");
      LLVMValueRef s = op == AOp::Shl    ? LLVMBuildShl(b, a, k, "")
                       : op == AOp::LShr ? LLVMBuildLShr(b, a, k, "")
                                         : LLVMBuildAShr(b, a, k, "");
      LLVMValueRef vacated = op == AOp::AShr ? LLVMBuildAShr(b, a, x.ci64(63), "") : zero64;
      r = LLVMBuildSelect(b, wide, vacated, s, "");
      break;
    }
    default: return false;
  }
  val_[i] = longSlot(r);
  return true;
}

// powInt32: the low 32 bits of powInt64 (a GPU has no run-time library to call).
LLVMValueRef KernelEmitter::powInt32(LLVMValueRef a, LLVMValueRef y) {
  std::array<LLVMValueRef, 2> args{bits(a), bits(y)};
  LLVMValueRef r = LLVMBuildCall2(b, powInt64Type(), powInt64(), args.data(), 2, "");
  return LLVMBuildSIToFP(b, LLVMBuildTrunc(b, r, x.i32, ""), x.f64, "");
}

// powInt64 (base/int_semantics.h) as a function of the unit: square and multiply.
LLVMTypeRef KernelEmitter::powInt64Type() {
  std::array<LLVMTypeRef, 2> p{x.i64, x.i64};
  return LLVMFunctionType(x.i64, p.data(), 2, 0);
}

LLVMValueRef KernelEmitter::powInt64() {
  if (LLVMValueRef f = LLVMGetNamedFunction(x.mod, "vamsc_pow_i64")) return f;
  LLVMValueRef f = LLVMAddFunction(x.mod, "vamsc_pow_i64", powInt64Type());
  LLVMSetLinkage(f, LLVMInternalLinkage);
  x.attr(f, LLVMAttributeFunctionIndex, "nounwind");
  LLVMBuilderRef fb = LLVMCreateBuilderInContext(x.c);
  LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(x.c, f, "entry"),
                    neg = LLVMAppendBasicBlockInContext(x.c, f, "negative"),
                    loop = LLVMAppendBasicBlockInContext(x.c, f, "loop"),
                    done = LLVMAppendBasicBlockInContext(x.c, f, "done");
  LLVMValueRef X = LLVMGetParam(f, 0), Y = LLVMGetParam(f, 1), zero64 = x.ci64(0), one64 = x.ci64(1);
  LLVMPositionBuilderAtEnd(fb, entry);
  LLVMBuildCondBr(fb, LLVMBuildICmp(fb, LLVMIntSLT, Y, zero64, ""), neg, loop);
  LLVMPositionBuilderAtEnd(fb, neg);  // 1 ** y = 1; -1 ** y = +-1; else 0
  LLVMValueRef odd = LLVMBuildICmp(fb, LLVMIntNE, LLVMBuildAnd(fb, Y, one64, ""), zero64, "");
  LLVMValueRef minus = LLVMBuildSelect(fb, odd, x.ci64(~uint64_t(0)), one64, "");
  LLVMBuildRet(
      fb, LLVMBuildSelect(
              fb, LLVMBuildICmp(fb, LLVMIntEQ, X, one64, ""), one64,
              LLVMBuildSelect(fb, LLVMBuildICmp(fb, LLVMIntEQ, X, x.ci64(~uint64_t(0)), ""), minus, zero64, ""), ""));
  LLVMPositionBuilderAtEnd(fb, loop);
  LLVMValueRef result = LLVMBuildPhi(fb, x.i64, "result"), base = LLVMBuildPhi(fb, x.i64, "base"),
               e = LLVMBuildPhi(fb, x.i64, "e");
  LLVMValueRef bit = LLVMBuildICmp(fb, LLVMIntNE, LLVMBuildAnd(fb, e, one64, ""), zero64, "");
  LLVMValueRef nextResult = LLVMBuildSelect(fb, bit, LLVMBuildMul(fb, result, base, ""), result, "");
  LLVMValueRef nextBase = LLVMBuildMul(fb, base, base, ""), nextE = LLVMBuildLShr(fb, e, one64, "");
  LLVMValueRef r0 = one64;
  LLVMAddIncoming(result, &r0, &entry, 1);
  LLVMAddIncoming(result, &nextResult, &loop, 1);
  LLVMAddIncoming(base, &X, &entry, 1);
  LLVMAddIncoming(base, &nextBase, &loop, 1);
  LLVMAddIncoming(e, &Y, &entry, 1);
  LLVMAddIncoming(e, &nextE, &loop, 1);
  LLVMBuildCondBr(fb, LLVMBuildICmp(fb, LLVMIntNE, nextE, zero64, ""), loop, done);
  LLVMPositionBuilderAtEnd(fb, done);
  LLVMValueRef out = LLVMBuildPhi(fb, x.i64, "pow");
  LLVMAddIncoming(out, &nextResult, &loop, 1);
  LLVMBuildRet(fb, out);
  LLVMDisposeBuilder(fb);
  return f;
}

// d pow(x, y) / dx where v = pow(x, y): powSlope of sema/builtins.h, without a branch.
LLVMValueRef KernelEmitter::powSlope(LLVMValueRef a, LLVMValueRef y, LLVMValueRef v) {
  LLVMValueRef quotient = fdiv(fmul(y, v), a);
  LLVMValueRef below = LLVMBuildAnd(b, less(y, one), LLVMBuildFCmp(b, LLVMRealUNE, y, zero, ""), "");
  LLVMValueRef atZero = select(LLVMBuildFCmp(b, LLVMRealOEQ, y, one, ""), one,
                               select(below, c(std::numeric_limits<double>::infinity()), zero));
  LLVMValueRef slope = select(LLVMBuildFCmp(b, LLVMRealUNE, a, zero, ""), quotient, atZero);
  return select(LLVMBuildFCmp(b, LLVMRealOEQ, y, c(2.0), ""), fmul(y, a), slope);
}

// A function that is a number at an end of its domain where its slope is none. A circuit starts at 0 V, where `sqrt(V(a))` is: in a
// device of --emit=core the slope is 0 there, as in ir/autodiff.cpp.
bool KernelEmitter::endOfDomain(Builtin bi) const {
  return x.core && (bi == Builtin::Sqrt || bi == Builtin::Pow || bi == Builtin::Asin || bi == Builtin::Acos ||
                    bi == Builtin::Acosh || bi == Builtin::Atan2);
}

// The derivative is finite wherever the function is (not: ln, sqrt, pow, asin, ... at the end of their domain).
bool KernelEmitter::finiteSlope(Builtin bi) const {
  if (endOfDomain(bi)) return true;
  switch (bi) {
    case Builtin::Sin:
    case Builtin::Cos:
    case Builtin::Tan:
    case Builtin::Tanh:
    case Builtin::Atan:
    case Builtin::Exp:
    case Builtin::Limexp:
    case Builtin::Abs:
    case Builtin::Min:
    case Builtin::Max:
    case Builtin::Sinh:
    case Builtin::Cosh:
    case Builtin::Hypot:
    case Builtin::Asinh:
    case Builtin::Expm1: return true;
    default: return false;
  }
}

KernelEmitter::Range KernelEmitter::range(uint32_t id, int depth) const {
  if (depth == 0 || id >= body.insts.size() || body.insts[id].type != Type::Real) return Range::Any;
  const ir::Inst& in = body.insts[id];
  const auto of = [&](uint32_t v) {
    return range(v, depth - 1);
  };
  const auto least = [&](uint32_t a, uint32_t c) {
    return std::min(of(a), of(c));
  };
  const auto notNegative = [&](uint32_t a) {
    return std::min(of(a), Range::NotNegative);
  };
  switch (static_cast<AOp>(in.op)) {
    case AOp::Const:
      return m.consts[in.a] >= kLeast ? Range::Positive : m.consts[in.a] >= 0.0 ? Range::NotNegative : Range::Any;
    case AOp::Add: {
      const Range a = of(in.a), c = of(in.b);
      return std::min(a, c) == Range::Any ? Range::Any : std::max(a, c);
    }
    case AOp::Mul: return in.a == in.b ? Range::NotNegative : std::min(notNegative(in.a), notNegative(in.b));
    case AOp::Div: return std::min(notNegative(in.a), notNegative(in.b));
    case AOp::Select: return least(in.b, in.c);
    case AOp::Phi:
      return in.a == kNone32            ? of(in.b)
             : in.b == kNone32          ? of(in.a)
             : in.a >= id || in.b >= id ? Range::Any
                                        : least(in.a, in.b);
    case AOp::Call:
      switch (static_cast<Builtin>(in.a)) {
        case Builtin::Exp:
        case Builtin::Limexp:
        case Builtin::Abs:
        case Builtin::Hypot: return Range::NotNegative;
        case Builtin::Sqrt:
          return of(in.b) == Range::Positive ? Range::Positive : Range::NotNegative;  // sqrt(1e-100) = 1e-50
        case Builtin::Cosh: return Range::Positive;
        case Builtin::Max: return std::max(of(in.b), of(in.c));
        case Builtin::Min: return least(in.b, in.c);
        default: return Range::Any;
      }
    default: return Range::Any;
  }
}

// The same for one call: the argument stays away from where the slope is infinite, as in the logarithms and roots of the smoothing functions.
bool KernelEmitter::finiteSlope(Builtin bi, uint32_t a, uint32_t y) const {
  if (finiteSlope(bi)) return true;
  if (point()) return false;
  switch (bi) {
    case Builtin::Ln:
    case Builtin::Log:
    case Builtin::Sqrt: return range(a) == Range::Positive;
    case Builtin::Pow: {  // a power above 1 overflows, and its slope with it: the zeros of the other columns must stay
      const bool root = y < body.insts.size() && static_cast<AOp>(body.insts[y].op) == AOp::Const &&
                        m.consts[body.insts[y].a] >= 0.0 && m.consts[body.insts[y].a] <= 1.0;
      return root && range(a) == Range::Positive;
    }
    case Builtin::Ln1p: return range(a) != Range::Any;
    default: return false;
  }
}

// `second`: the second argument has a derivative; else its partial is not wanted (a call of log for a power).
// `positive`: the first is at least kLeast (range).
KernelEmitter::Math KernelEmitter::math(Builtin bi, LLVMValueRef a, LLVMValueRef y, bool derivatives, bool second,
                                        bool positive) {
  Math r = slopes(bi, a, y, derivatives, second, positive);
  if (!positive) r.dx = finiteOrZero(bi, r.dx), r.dy = finiteOrZero(bi, r.dy);
  return r;
}

LLVMValueRef KernelEmitter::finiteOrZero(Builtin bi, LLVMValueRef slope) {
  if (!slope || LLVMIsConstant(slope) || !endOfDomain(bi)) return slope;
  return select(less(intrinsic("llvm.fabs", slope), c(INFINITY)), slope, zero);
}

KernelEmitter::Math KernelEmitter::slopes(Builtin bi, LLVMValueRef a, LLVMValueRef y, bool derivatives, bool second,
                                          bool positive) {
  Math r;
  auto d = [&](auto&& make) {
    if (derivatives) make();
  };
  switch (bi) {
    case Builtin::Sin:
      r.v = libm("sin", a);
      d([&] { r.dx = libm("cos", a); });
      break;
    case Builtin::Cos:
      r.v = libm("cos", a);
      d([&] { r.dx = fneg(libm("sin", a)); });
      break;
    case Builtin::Tan:
      r.v = libm("tan", a);
      d([&] { r.dx = fadd(one, fmul(r.v, r.v)); });
      break;
    case Builtin::Tanh:
      r.v = libm("tanh", a);
      d([&] { r.dx = fsub(one, fmul(r.v, r.v)); });
      break;
    case Builtin::Atan:
      r.v = libm("atan", a);
      d([&] { r.dx = fdiv(one, fadd(one, fmul(a, a))); });
      break;
    case Builtin::Exp:
    case Builtin::Limexp:
      r.v = libm("exp", a);
      r.dx = r.v;
      break;
    case Builtin::Ln:
      r.v = positive && lanes_ && x.target.fma ? callMath(x, kLogPositive, a, nullptr, 1) : libm("log", a);
      d([&] { r.dx = fdiv(one, a); });
      break;
    case Builtin::Log:
      r.v = libm("log10", a);
      d([&] { r.dx = fdiv(one, fmul(a, c(vams_gm_log(10.0)))); });
      break;
    case Builtin::Sqrt:
      r.v = intrinsic("llvm.sqrt", a);
      d([&] { r.dx = fdiv(c(0.5), r.v); });
      break;
    case Builtin::Abs:
      r.v = intrinsic("llvm.fabs", a);
      d([&] { r.dx = select(greater(a, zero), one, c(-1.0)); });
      break;
    case Builtin::Sinh:
      r.v = libm("sinh", a);
      d([&] { r.dx = libm("cosh", a); });
      break;
    case Builtin::Cosh:
      r.v = libm("cosh", a);
      d([&] { r.dx = libm("sinh", a); });
      break;
    case Builtin::Asin:
      r.v = libm("asin", a);
      d([&] { r.dx = fdiv(one, intrinsic("llvm.sqrt", fsub(one, fmul(a, a)))); });
      break;
    case Builtin::Acos:
      r.v = libm("acos", a);
      d([&] { r.dx = fdiv(c(-1.0), intrinsic("llvm.sqrt", fsub(one, fmul(a, a)))); });
      break;
    case Builtin::Asinh:
      r.v = libm("asinh", a);
      d([&] { r.dx = fdiv(one, libm("hypot", a, one)); });
      break;
    case Builtin::Acosh:
      r.v = libm("acosh", a);
      d([&] { r.dx = fdiv(one, fmul(intrinsic("llvm.sqrt", fsub(a, one)), intrinsic("llvm.sqrt", fadd(a, one)))); });
      break;
    case Builtin::Atanh:
      r.v = libm("atanh", a);
      d([&] { r.dx = fdiv(one, fsub(one, fmul(a, a))); });
      break;
    case Builtin::Floor: r.v = intrinsic("llvm.floor", a); break;
    case Builtin::Ceil: r.v = intrinsic("llvm.ceil", a); break;
    case Builtin::Ln1p:
      r.v = libm("log1p", a);
      d([&] { r.dx = fdiv(one, fadd(one, a)); });
      break;
    case Builtin::Expm1:
      r.v = libm("expm1", a);
      d([&] { r.dx = fadd(r.v, one); });
      break;
    case Builtin::Clog2: r.v = clog2(a, y); break;
    case Builtin::Pow:
    case Builtin::Min:
    case Builtin::Max:
    case Builtin::Atan2:
    case Builtin::Hypot: return math2(bi, a, y, derivatives, second);
    case Builtin::Rtoi: r.v = intrinsic("llvm.trunc", a); break;
    case Builtin::KnownBits: r.v = a; break;
    case Builtin::Itor:
      r.v = a;
      r.dx = one;
      break;
    default: r.v = zero; break;  // not a pure function: cfgKernelGap keeps these out
  }
  return r;
}

// The functions of two arguments.
KernelEmitter::Math KernelEmitter::math2(Builtin bi, LLVMValueRef a, LLVMValueRef y, bool derivatives, bool second) {
  Math r;
  auto d = [&](auto&& make) {
    if (derivatives) make();
  };
  switch (bi) {
    case Builtin::Pow:
      r.v = libm("pow", a, y);
      d([&] {
        r.dx = powSlope(a, y, r.v);
        if (second) r.dy = select(greater(a, zero), fmul(r.v, libm("log", a)), zero);
      });
      break;
    case Builtin::Min:
    case Builtin::Max: {
      LLVMValueRef first = bi == Builtin::Min ? less(a, y) : greater(a, y);
      r.v = select(first, a, y);
      d([&] {
        r.dx = select(first, one, zero);
        r.dy = fsub(one, r.dx);
      });
      break;
    }
    case Builtin::Atan2:
      r.v = libm("atan2", a, y);
      d([&] {
        r.dx = fdiv(y, fadd(fmul(a, a), fmul(y, y)));
        r.dy = fdiv(fneg(a), fadd(fmul(a, a), fmul(y, y)));
      });
      break;
    case Builtin::Hypot:
      r.v = libm("hypot", a, y);
      d([&] {
        LLVMValueRef nonZero = LLVMBuildFCmp(b, LLVMRealUNE, r.v, zero, "");
        r.dx = select(nonZero, fdiv(a, r.v), zero);
        r.dy = select(nonZero, fdiv(y, r.v), zero);
      });
      break;
    default: break;
  }
  return r;
}

// ceil(log2(n)) of an unsigned number of 64 bits, given as two of 32; 0 for 0 and 1.
LLVMValueRef KernelEmitter::clog2(LLVMValueRef low, LLVMValueRef high) {
  auto half = [&](LLVMValueRef v) {
    return LLVMBuildZExt(b, LLVMBuildTrunc(b, bits(v), x.i32, ""), x.i64, "");
  };
  LLVMValueRef n = LLVMBuildOr(b, half(low), LLVMBuildShl(b, half(high), x.ci64(32), ""), "");
  LLVMValueRef below = LLVMBuildSub(b, n, x.ci64(1), "");
  LLVMValueRef width = LLVMBuildSub(b, x.ci64(64), x.intrinsic("llvm.ctlz", {below, LLVMConstInt(x.i1, 0, 0)}), "");
  return LLVMBuildUIToFP(b, select(LLVMBuildICmp(b, LLVMIntUGT, n, x.ci64(1), ""), width, x.ci64(0)), x.f64, "");
}

LLVMValueRef KernelEmitter::flagNumber(uint32_t i, LLVMValueRef flag) {
  flag_[i] = flag;
  return number(flag);
}

}  // namespace vams::be
