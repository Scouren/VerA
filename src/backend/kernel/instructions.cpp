// One AMIR instruction (inst), as AmirMachine::Impl::run has it, and what is not arithmetic or a call: comparisons, ddt().
#include <algorithm>
#include <bit>
#include <string_view>

#include "../../../runtime/vams_device.h"
#include "../../../runtime/vams_model.h"
#include "emitter.h"

namespace vams::be {

void KernelEmitter::inst(uint32_t i, const ir::Inst& in) {
  const AOp op = static_cast<AOp>(in.op);
  if (in.type == Type::Long && longArith(i, in)) return;
  if (noise_ &&
      noise_->keyOf[i] != kNone32) {  // eval_noise: what the contributions to each generator's branch add up to
    LLVMValueRef ptr = atDynamic(noiseSums_, x.ci64(noise_->keyOf[i]));
    store(fadd(load(ptr), value(i, in.c)), ptr);
    if (D.probes.empty()) return;  // no flow is read back: the sum is all the contribution is for
  }
  switch (op) {
    case AOp::Phi:
    case AOp::Br:
    case AOp::CondBr:
    case AOp::Ret: return;  // emit()
    case AOp::Const: return constant(i, in);
    case AOp::Param: val_[i] = in.type == Type::String ? paramText(in.a) : loadAt(P, in.a); return;
    case AOp::Potential: {  // V(pos) - V(neg); ground is 0
      LLVMValueRef pos = in.a == kNone32 ? zero : loadAt(X, in.a), neg = in.b == kNone32 ? zero : loadAt(X, in.b);
      val_[i] = fsub(pos, neg);
      return potentialTangents(i, in);
    }
    case AOp::SysQuery: val_[i] = sysQuery(static_cast<Builtin>(in.a)); return;
    case AOp::Ddt: return ddt(i, in);
    case AOp::Select: return choose(i, in);
    case AOp::Call: return call(i, in);
    case AOp::CallN:
      callN(i, in);
      if (noise_ && noise_->sourceOf[i] != kNone32) noiseSite(i, in);
      return;
    case AOp::Arg:
      if (in.a != kNone32) return copyOf(i, in.a);
      val_[i] = zero;  // an omitted argument
      return;
    case AOp::FlowUnknown:
      val_[i] = loadAt(X, D.nets + in.a);
      tangents(i, [&](uint32_t) { return one; });  // its dependence set is the flow itself
      return;
    case AOp::FlowProbeKeyed:
    case AOp::FlowProbe: return flowProbe(i, in);
    case AOp::Load: return loadVariable(i, in);
    case AOp::Store: return storeVariable(i, in);
    case AOp::ContribFlow:
    case AOp::ContribPotential: return contribute(in, op == AOp::ContribFlow);
    case AOp::ContribKeyed: return contributeKeyed(in);
    case AOp::JacResist:
    case AOp::JacReact: return;  // the autodiff pass's view of the derivative; this kernel has its own
    case AOp::Neg: return negate(i, in);
    case AOp::IntToReal: return copyOf(i, in.a);
    case AOp::Add:
    case AOp::Sub:
    case AOp::Mul:
    case AOp::Div:
    case AOp::Mod:
    case AOp::Pow: return arithmetic(i, in);
    // ---- piecewise constant: no derivative ---------------------------------------------------
    case AOp::LogNot:
      val_[i] = flagNumber(i, flag_[in.a] && !spilled_[in.a] ? LLVMBuildNot(b, flag_[in.a], "")
                                                             : LLVMBuildFCmp(b, LLVMRealOEQ, value(i, in.a), zero, ""));
      return;
    case AOp::BitNot: val_[i] = LLVMBuildSIToFP(b, LLVMBuildNot(b, bits(value(i, in.a)), ""), x.f64, ""); return;
    case AOp::RealToInt:  // integer: rounded, saturating, NaN 0 (realToInt32)
      val_[i] = in.type == Type::Integer ? realToInt32(value(i, in.a)) : intrinsic("llvm.round", value(i, in.a));
      return;
    case AOp::CmpLt: return compare(i, in, LLVMRealOLT);
    case AOp::CmpLe: return compare(i, in, LLVMRealOLE);
    case AOp::CmpGt: return compare(i, in, LLVMRealOGT);
    case AOp::CmpGe: return compare(i, in, LLVMRealOGE);
    case AOp::CmpEq:
      if (body.insts[in.a].type == Type::String) return stringsEqual(i, in, false);
      return compare(i, in, LLVMRealOEQ);
    case AOp::CmpNe:
      if (body.insts[in.a].type == Type::String) return stringsEqual(i, in, true);
      return compare(i, in, LLVMRealUNE);
    case AOp::LogAnd: val_[i] = flagNumber(i, LLVMBuildAnd(b, truth(i, in.a), truth(i, in.b), "")); return;
    case AOp::LogOr: val_[i] = flagNumber(i, LLVMBuildOr(b, truth(i, in.a), truth(i, in.b), "")); return;
    case AOp::BitAnd:
      val_[i] = LLVMBuildSIToFP(b, LLVMBuildAnd(b, bits(value(i, in.a)), bits(value(i, in.b)), ""), x.f64, "");
      return;
    case AOp::BitOr:
      val_[i] = LLVMBuildSIToFP(b, LLVMBuildOr(b, bits(value(i, in.a)), bits(value(i, in.b)), ""), x.f64, "");
      return;
    case AOp::BitXor:
      val_[i] = LLVMBuildSIToFP(b, LLVMBuildXor(b, bits(value(i, in.a)), bits(value(i, in.b)), ""), x.f64, "");
      return;
    // What needs the run-time library: cfgKernelGap keeps such a module out. A system
    // task that got here was let in on purpose (CodegenOptions::skipSysTasks).
    case AOp::CallOp: return callOp(i, in);
    case AOp::SysTask:
      if (!x.opt.skipSysTasks) sysTask(in);
      return;
    // Parameter set-up code (AmirModule::setup; Variant::Setup), as the interpreter runs it.
    case AOp::ParamIn:
    case AOp::ParamSet:
    case AOp::ParamCheck: return setUpParameter(i, in);
    case AOp::ContribIndirect: return contributeIndirect(in);
    case AOp::Shl:  // of Type::Long only: longArith
    case AOp::LShr:
    case AOp::AShr:
    case AOp::UDiv:
    case AOp::UMod: return fail("a shift or an unsigned division of a value that is no 64-bit integer");
    case AOp::Cvt: val_[i] = converted(value(i, in.a), body.insts[in.a].type, in.type); return;
    case AOp::Bitcast: val_[i] = value(i, in.a); return;  // Real <-> Long: the same 64 bits
    case AOp::Same: return same(i, in);
    case AOp::Turn: val_[i] = zero; return tangents(i, [&](uint32_t) { return tangent(in.a, in.b); });
    case AOp::Count_:
    case AOp::None_: return;
  }
}

void KernelEmitter::constant(uint32_t i, const ir::Inst& in) {
  const double v = m.consts[in.a];
  if (in.type == Type::String)
    val_[i] = stringConstant(m.strings[static_cast<size_t>(v)]);
  else if (in.type == Type::Long)  // the bits, exactly (a NaN pattern stays itself)
    val_[i] = LLVMConstBitCast(LLVMConstInt(x.i64, std::bit_cast<uint64_t>(v), 0), x.f64);
  else
    val_[i] = c(v);
}

LLVMValueRef KernelEmitter::sysQuery(Builtin what) {
  switch (what) {
    case Builtin::Temperature: return temperature;
    case Builtin::Vt: return fdiv(fmul(c(kBoltzmann), temperature), c(kCharge));
    case Builtin::Abstime: return abstime;
    default: return zero;
  }
}

void KernelEmitter::copyOf(uint32_t i, uint32_t a) {
  val_[i] = value(i, a);
  follow(i, a);
}

// Per instruction, whether it is an integer that may be NaN (a modulus by 0) or beyond 32 bits (`floor` of a real), so that
// its conversion to an i32 is not defined. All other operations wrap or saturate, and `set` lets no such number into a card.
std::vector<uint8_t> KernelEmitter::wildIntegers(const AmirModule& of, const std::vector<AmirModule>& setUp) {
  const std::vector<ir::Inst>& insts = of.body.insts;
  bool card = false;  // a default that the set-up computes is one
  for (const AmirModule& setup : setUp) {
    const std::vector<uint8_t> there = wildIntegers(setup, {});
    for (const ir::Inst& in : setup.body.insts)
      card |= static_cast<AOp>(in.op) == AOp::ParamSet && in.b != kNone32 && there[in.b];
  }
  std::vector<uint8_t> wild(insts.size(), 0), variable(of.memory.size(), 0);
  auto from = [&](uint32_t v) {
    return v != kNone32 && wild[v];
  };
  auto isWild = [&](const ir::Inst& in) -> bool {
    switch (static_cast<AOp>(in.op)) {
      case AOp::Mod: return static_cast<AOp>(insts[in.b].op) != AOp::Const || of.consts[insts[in.b].a] == 0.0;
      case AOp::Call:
      case AOp::CallN:
      case AOp::CallOp:
      case AOp::SysQuery:
      case AOp::Cvt:
      case AOp::Bitcast: return true;
      case AOp::Param: return card;
      case AOp::Phi: return from(in.a) || from(in.b);
      case AOp::Select: return from(in.b) || from(in.c);
      case AOp::Arg: return from(in.a);
      case AOp::Load: return variable[in.a];
      default: return false;
    }
  };
  for (bool more = true; more;) {  // (a mark is never taken back: at most one round per value)
    more = false;
    for (uint32_t i = 0; i < insts.size(); ++i) {
      const ir::Inst& in = insts[i];
      uint8_t* mark = nullptr;
      if (static_cast<AOp>(in.op) == AOp::Store) {
        if (from(in.c)) mark = &variable[in.a];
      } else if (in.type == Type::Integer && isWild(in)) {
        mark = &wild[i];
      }
      if (mark && !*mark) *mark = 1, more = true;
    }
  }
  return wild;
}

void KernelEmitter::readIntegers() {
  if (!x.core) return;
  wild_ = wildIntegers(m, whole ? whole->setup : m.setup);  // (a part of a module has no set-up)
  findElementRuns();
}

void KernelEmitter::findElementRuns() {
  const std::vector<ir::Inst>& insts = body.insts;
  runs_.assign(insts.size(), {});
  auto is = [&](uint32_t v, AOp op) {
    return v < insts.size() && static_cast<AOp>(insts[v].op) == op;
  };
  for (uint32_t i = 0; i < insts.size(); ++i) {
    const ir::Inst& in = insts[i];
    if (static_cast<AOp>(in.op) != AOp::Select || in.type == Type::String || !is(in.b, AOp::Param)) continue;
    ElementRun run{.param = insts[in.b].a, .count = 1, .rest = in.c};
    if (is(in.a, AOp::LogNot)) {  // `i == 0`
      run.index = insts[in.a].a;
    } else if (is(in.a, AOp::CmpEq) && is(insts[in.a].b, AOp::Const)) {
      const double number = m.consts[insts[insts[in.a].b].a];
      if (!(number >= 0.0 && number < 65536.0) || number != std::floor(number)) continue;
      run.index = insts[in.a].a, run.number = static_cast<uint32_t>(number);
    } else {
      continue;
    }
    if (insts[run.index].type != Type::Integer || wild_[run.index]) continue;
    if (in.c < i)
      if (const ElementRun& next = runs_[in.c];
          next.count != 0 && next.index == run.index && next.number == run.number + 1 && next.param == run.param + 1)
        run.count += next.count, run.rest = next.rest;
    runs_[i] = run;
  }
}

void KernelEmitter::choose(uint32_t i, const ir::Inst& in) {
  if (isRun(i)) {  // side by side in the card: one load
    const ElementRun& run = runs_[i];
    LLVMValueRef index = LLVMBuildSExt(b, int32(value(i, run.index)), x.i64, ""),
                 place = LLVMBuildSub(b, index, x.ci64(run.number), ""),
                 inside = LLVMBuildICmp(b, LLVMIntULT, place, x.ci64(run.count), ""),
                 at = LLVMBuildSelect(b, inside, place, x.ci64(0), "");
    val_[i] = select(inside, load(element(P, run.param, at)), value(i, run.rest));
    return;
  }
  LLVMValueRef cond = truth(i, in.a);
  val_[i] = select(cond, value(i, in.b), value(i, in.c));
  if (!W_) return tangents(i, [&](uint32_t u) { return select(cond, tangent(in.b, u), tangent(in.c, u)); });
  vectors(i, [&](uint32_t g) {
    LLVMValueRef t = vectorOf(in.b, g), f = vectorOf(in.c, g);
    return t || f ? select(cond, orZeros(t), orZeros(f)) : nullptr;
  });
}

// A pure function of one or two arguments.
void KernelEmitter::call(uint32_t i, const ir::Inst& in) {
  const Builtin f = static_cast<Builtin>(in.a);
  const bool two = in.c != kNone32, differentiated = in.type == Type::Real && tanNeeded_[i];
  if (!(in.flags & ir::kTangent)) domain(f, value(i, in.b), two ? value(i, in.c) : zero);
  const Math r = math(f, value(i, in.b), two ? value(i, in.c) : zero, differentiated, two && !deps(in.c).empty(),
                      range(in.b) == Range::Positive);
  val_[i] = in.type == Type::Integer ? wrap32(intrinsic("llvm.trunc", r.v)) : r.v;
  if (!differentiated) return;
  const bool finite = finiteSlope(f, in.b, in.c);
  if (two)
    lin(i, in.b, r.dx ? r.dx : zero, finite, in.c, r.dy ? r.dy : zero, finite);
  else
    lin(i, in.b, r.dx ? r.dx : zero, finite);
}

void KernelEmitter::negate(uint32_t i, const ir::Inst& in) {
  val_[i] = fneg(value(i, in.a));
  if (in.type == Type::Integer) val_[i] = wrap32(val_[i]);
  if (in.type != Type::Real) return;
  if (W_)
    vectors(i, [&](uint32_t g) { return addVector(nullptr, vectorOf(in.a, g), true); });
  else
    tangents(i, [&](uint32_t u) { return fmul(c(-1.0), tangent(in.a, u)); });
}

// evalConvert
LLVMValueRef KernelEmitter::converted(LLVMValueRef v, Type from, Type to) {
  if (from == to) return v;
  if (to == Type::Long) return longSlot(from == Type::Real ? realToInt64(v) : LLVMBuildFPToSI(b, wrap32(v), x.i64, ""));
  if (to == Type::Integer && from == Type::Long)
    return LLVMBuildSIToFP(b, LLVMBuildTrunc(b, longOf(v), x.i32, ""), x.f64, "");
  if (to == Type::Integer) return realToInt32(v);
  if (to == Type::Real && from == Type::Long) return LLVMBuildSIToFP(b, longOf(v), x.f64, "");
  return v;
}

// What only parameter set-up code has: a value of the card, the value of a parameter, whether it is refused.
void KernelEmitter::setUpParameter(uint32_t i, const ir::Inst& in) {
  if (!setup()) return fail("a parameter set-up op in a main body");
  switch (static_cast<AOp>(in.op)) {
    case AOp::ParamIn: val_[i] = in.type == Type::String ? textOf(paramInText_, in.a) : loadAt(paramIn_, in.a); return;
    case AOp::ParamSet: {
      if (body.insts[in.b].type != Type::String) return storeAt(value(i, in.b), P, in.a);
      // A text that ends with a NUL: a constant, a card's text, another parameter's.
      LLVMValueRef ptr = LLVMBuildExtractValue(b, value(i, in.b), 0, ""), index = x.ci64(in.a);
      LLVMSetAlignment(LLVMBuildStore(b, ptr, LLVMBuildGEP2(b, x.ptr, paramText_, &index, 1, "")), 8);
      return;
    }
    default: {
      LLVMValueRef bad = LLVMBuildZExt(b, LLVMBuildNot(b, truth(i, in.b), ""), x.i8, "");
      LLVMSetAlignment(LLVMBuildStore(b, bad, bytes(refused_, in.a)), 1);
    }
  }
}

// The flow of a branch that is no unknown: what the previous pass contributed to it, or this one where nothing comes after.
void KernelEmitter::flowProbe(uint32_t i, const ir::Inst& in) {
  bool reversed = false;
  uint32_t k = static_cast<AOp>(in.op) == AOp::FlowProbeKeyed ? D.probeOfKey(in.a) : D.probeOf(in.a, in.b, &reversed);
  if (k == kNone32) {
    val_[i] = zero;
    return;
  }
  const bool late = D.late[k];  // what this pass contributed, which is all there will be
  const Sum& pr = late ? sum_[k] : probe_[k];
  LLVMValueRef v = load(pr.value);
  val_[i] = reversed ? fmul(c(-1.0), v) : v;  // the interpreter's `sign * value`
  if (late && W_) {
    vectors(
        i, [&](uint32_t g) { return pr.groups[g] ? addVector(nullptr, loadVector(pr.groups[g]), reversed) : nullptr; });
    return;
  }
  LLVMValueRef known = late ? LLVMConstInt(x.i1, 1, 0) : LLVMBuildFCmp(b, LLVMRealUNE, load(pr.ok), zero, "");
  const Set& own = D.probeDep[k];
  tangents(i, [&](uint32_t u) {
    size_t at = static_cast<size_t>(std::ranges::lower_bound(own, u) - own.begin());
    LLVMValueRef t = load(pr.tangent[at]);
    return select(known, reversed ? fmul(c(-1.0), t) : t, zero);
  });
  return;
}

void KernelEmitter::loadVariable(uint32_t i, const ir::Inst& in) {
  Cell cell = memoryCell(i, in);
  if (m.memory[in.a].type == Type::String) {
    LLVMValueRef cellPtr = cell.dynamic ? atDynamic(memory, LLVMBuildAdd(b, x.ci64(cell.fixed), cell.dynamic, ""))
                                        : at(memory, cell.fixed);
    LLVMValueRef v = loadString(cellPtr, lengthCell(in.a, cell));
    val_[i] = cell.dynamic ? LLVMBuildSelect(b, cell.inBounds, v, stringConstant(""), "") : v;
    return;
  }
  if (!cell.dynamic) {
    val_[i] = loadAt(memory, cell.fixed);
    loadTangents(i, in.a, cell);
    return;
  }
  LLVMValueRef v = load(atDynamic(memory, LLVMBuildAdd(b, x.ci64(cell.fixed), cell.dynamic, "")));
  val_[i] = select(cell.inBounds, v, zero);
  loadTangents(i, in.a, cell);
  return;
}

void KernelEmitter::storeVariable(uint32_t i, const ir::Inst& in) {
  Cell cell = memoryCell(i, in);
  const MemVar& mv = mem_[in.a];
  const Set& own = D.memDep[in.a];
  if (m.memory[in.a].type == Type::String) {
    LLVMValueRef cellPtr = cell.dynamic ? atDynamic(memory, LLVMBuildAdd(b, x.ci64(cell.fixed), cell.dynamic, ""))
                                        : at(memory, cell.fixed);
    LLVMValueRef lenPtr = lengthCell(in.a, cell);
    LLVMValueRef v = value(i, in.c);
    if (cell.dynamic) v = LLVMBuildSelect(b, cell.inBounds, v, loadString(cellPtr, lenPtr), "");  // outside: unchanged
    storeString(v, cellPtr, lenPtr);
    return;
  }
  if (!cell.dynamic) {
    storeAt(value(i, in.c), memory, cell.fixed);
    for (uint32_t k = 0; k < mv.deps; ++k)
      LLVMBuildStore(b, W_ ? orZeros(vectorOf(in.c, mv.groups[k])) : tangent(in.c, own[k]), memTangent(in.a, cell, k));
    return;
  }
  // Outside the variable nothing is stored: the cell gets back what it holds.
  LLVMValueRef ptr = atDynamic(memory, LLVMBuildAdd(b, x.ci64(cell.fixed), cell.dynamic, ""));
  store(select(cell.inBounds, value(i, in.c), load(ptr)), ptr);
  for (uint32_t k = 0; k < mv.deps; ++k) {
    LLVMValueRef t = memTangent(in.a, cell, k);
    if (W_)
      LLVMBuildStore(b, select(cell.inBounds, orZeros(vectorOf(in.c, mv.groups[k])), loadVector(t)), t);
    else
      store(select(cell.inBounds, tangent(in.c, own[k]), load(t)), t);
  }
  return;
}

// + - * / % **: evalArith for the value, the interpreter's rule for the derivative.
void KernelEmitter::arithmetic(uint32_t i, const ir::Inst& in) {
  const AOp op = static_cast<AOp>(in.op);
  const bool real = in.type == Type::Real;
  LLVMValueRef a = value(i, in.a), y = value(i, in.b), v = nullptr;
  if (op == AOp::Mod && !(in.flags & ir::kTangent))
    domainCall(VAMS_DOMAIN_MOD, a, y);  // not what autodiff added for a derivative:
  if (op == AOp::Pow && !(in.flags & ir::kTangent)) domain(Builtin::Pow, a, y);  // the interpreter never runs that

  const bool integer = in.type == Type::Integer;  // 32-bit two's complement (evalArith, base/int_semantics.h)
  if (integer && isInt32(in.a) && isInt32(in.b) && (op == AOp::Add || op == AOp::Sub || op == AOp::Mul)) {
    LLVMValueRef p = int32(a), q = int32(y);
    val_[i] = ofInt32(op == AOp::Add   ? LLVMBuildAdd(b, p, q, "")
                      : op == AOp::Sub ? LLVMBuildSub(b, p, q, "")
                                       : LLVMBuildMul(b, p, q, ""));
    return;
  }
  switch (op) {
    case AOp::Add: v = integer ? wrap32(fadd(a, y)) : fadd(a, y); break;
    case AOp::Sub: v = integer ? wrap32(fsub(a, y)) : fsub(a, y); break;
    case AOp::Mul:
      if (integer) {
        LLVMValueRef p = LLVMBuildMul(b, LLVMBuildFPToSI(b, a, x.i64, ""), LLVMBuildFPToSI(b, y, x.i64, ""), "");
        v = LLVMBuildSIToFP(b, LLVMBuildTrunc(b, p, x.i32, ""), x.f64, "");
      } else {
        v = fmul(a, y);
      }
      break;
    case AOp::Div:
      v = integer
              ? select(LLVMBuildFCmp(b, LLVMRealOEQ, y, zero, ""), zero, wrap32(intrinsic("llvm.trunc", fdiv(a, y))))
              : fdiv(a, y);
      break;
    case AOp::Mod: v = integer ? intModulus(a, y) : libm("fmod", a, y); break;
    default:
      v = !integer ? libm("pow", a, y) : x.target.gpu ? powInt32(a, y) : runtime("vams_dev_pow_int32", x.f64, {a, y});
      break;
  }
  if (op == AOp::Div && real && x.opt.fastMath && plan && v_ != Variant::Cache &&
      plan->reciprocalOf(in.b) != kNone32) {  // --fast-math: the last bit may differ
    const auto [base, element] = cellOf(plan->reciprocalOf(in.b));
    v = fmul(a, loadAt(base, element));
  }
  val_[i] = v;
  if (!real || !tanNeeded_[i]) return;
  switch (op) {
    case AOp::Add: sum(i, in.a, in.b, false); break;
    case AOp::Sub: sum(i, in.a, in.b, true); break;
    case AOp::Mul: lin(i, in.a, y, true, in.b, a, true); break;
    case AOp::Div: quotient(i, in.a, in.b, v, y); break;
    case AOp::Mod: lin(i, in.a, one, true, in.b, fneg(intrinsic("llvm.trunc", fdiv(a, y))), true); break;
    default:
      lin(i, in.a, finiteOrZero(Builtin::Pow, powSlope(a, y, v)), finiteSlope(Builtin::Pow, in.a, in.b), in.b,
          deps(in.b).empty() ? zero : select(greater(a, zero), fmul(v, libm("log", a)), zero));
      break;
  }
  return;
}

// 1 where the operands are the same bits, derivatives included.
void KernelEmitter::same(uint32_t i, const ir::Inst& in) {
  LLVMValueRef all = LLVMBuildICmp(b, LLVMIntEQ, longOf(value(i, in.a)), longOf(value(i, in.b)), "");
  auto also = [&](LLVMValueRef equal) {
    all = LLVMBuildAnd(b, all, equal, "");
  };
  const Set &da = D.dep[in.a], &db = D.dep[in.b];
  if (W_) {
    LLVMTypeRef longs = LLVMVectorType(x.i64, W_), mask = LLVMIntTypeInContext(x.c, W_);
    for (uint32_t g = 0; g < groups_; ++g) {
      LLVMValueRef s = vectorOf(in.a, g), t = vectorOf(in.b, g);
      if (!s && !t) continue;
      LLVMValueRef changed = LLVMBuildICmp(b, LLVMIntNE, LLVMBuildBitCast(b, orZeros(s), longs, ""),
                                           LLVMBuildBitCast(b, orZeros(t), longs, ""), "");
      also(LLVMBuildICmp(b, LLVMIntEQ, LLVMBuildBitCast(b, changed, mask, ""), LLVMConstNull(mask), ""));
    }
  } else {
    Set columns = da;
    unite(columns, db);
    for (uint32_t u : columns)
      also(LLVMBuildICmp(b, LLVMIntEQ, longOf(tangent(in.a, u)), longOf(tangent(in.b, u)), ""));
  }
  val_[i] = flagNumber(i, all);
}

void KernelEmitter::compare(uint32_t i, const ir::Inst& in, LLVMRealPredicate p) {
  if (body.insts[in.a].type == Type::String) {  // by their characters (std::string_view::compare)
    LLVMValueRef sa = value(i, in.a), sb = value(i, in.b);
    LLVMValueRef order = runtime("vams_dev_strcmp", x.i32,
                                 {LLVMBuildExtractValue(b, sa, 0, ""), LLVMBuildExtractValue(b, sa, 1, ""),
                                  LLVMBuildExtractValue(b, sb, 0, ""), LLVMBuildExtractValue(b, sb, 1, "")});
    LLVMIntPredicate q = p == LLVMRealOLT   ? LLVMIntSLT
                         : p == LLVMRealOLE ? LLVMIntSLE
                         : p == LLVMRealOGT ? LLVMIntSGT
                                            : LLVMIntSGE;
    val_[i] = number(LLVMBuildICmp(b, q, order, x.ci32(0), ""));
    return;
  }
  if (isInt32(in.a) && isInt32(in.b)) {
    const LLVMIntPredicate q = p == LLVMRealOLT   ? LLVMIntSLT
                               : p == LLVMRealOLE ? LLVMIntSLE
                               : p == LLVMRealOGT ? LLVMIntSGT
                               : p == LLVMRealOGE ? LLVMIntSGE
                               : p == LLVMRealOEQ ? LLVMIntEQ
                                                  : LLVMIntNE;
    val_[i] = flagNumber(i, LLVMBuildICmp(b, q, int32(value(i, in.a)), int32(value(i, in.b)), ""));
    return;
  }
  // An integer against a constant, as a `case` is made of: of such comparisons LLVM makes a table of jumps, of numbers not.
  // Saturated, NaN is 0 and what is out of range an end: against those three the numbers are compared.
  const ir::Inst &counted = body.insts[in.a], &other = body.insts[in.b];
  if (x.core && (p == LLVMRealOEQ || p == LLVMRealUNE) && counted.type == Type::Integer &&
      other.type == Type::Integer && static_cast<AOp>(other.op) == AOp::Const) {
    const double k = m.consts[other.a];
    const bool wild = wild_[in.a];
    if (k == std::floor(k) && std::fabs(k) < 2147483647.0 && !(wild && k == 0.0)) {
      LLVMValueRef whole = wild ? saturated(value(i, in.a), x.i32) : LLVMBuildFPToSI(b, value(i, in.a), x.i32, "");
      val_[i] =
          flagNumber(i, LLVMBuildICmp(b, p == LLVMRealOEQ ? LLVMIntEQ : LLVMIntNE, whole,
                                      LLVMConstInt(x.i32, static_cast<uint64_t>(static_cast<int64_t>(k)), 1), ""));
      return;
    }
  }
  val_[i] = flagNumber(i, LLVMBuildFCmp(b, p, value(i, in.a), value(i, in.b), ""));
}

void KernelEmitter::ddt(uint32_t i, const ir::Inst& in) {
  if (!point() && in.b < D.folded.size() && D.folded[in.b]) {  // a charge of the nets it is contributed to (stamp)
    val_[i] = zero;
    return;
  }
  if (!point()) {  // node form: the implicit unknown; its row gets the quantity as its charge
    uint32_t k = in.b < D.implicitOf.size() ? D.implicitOf[in.b] : kNone32;
    if (k == kNone32) {
      fail("a ddt without an implicit unknown");
      val_[i] = zero;
      return;
    }
    const uint32_t row = D.nets + D.flows + k;
    val_[i] = loadAt(X, row);
    tangents(i, [&](uint32_t) { return one; });
    if (reactive()) {
      storeAt(value(i, in.a), CHG, row);
      if (limQ_) storeAt(zero, limQ_, row);
      for (uint32_t u : D.chargeDep[k]) {
        if (D.isAux(u)) {  // a $limit under the ddt: its share of the reactive limiting right-hand side
          if (limQ_ && D.auxCol(u).kind == CfgDeps::Aux::Limit)
            add(at(limQ_, row), fmul(tangent(in.a, u), load(delta_[D.auxCol(u).index])), false);
          continue;
        }
        if (W_) continue;
        uint32_t e = entryOf(row, u);
        if (e == kNone32)
          fail("no reactive entry for a ddt");
        else
          storeAt(fadd(zero, tangent(in.a, u)), JQ, T_->reactAt(e));  // (a zero is +0, as in a sum)
      }
      for (uint32_t g = 0; g < groups_ && W_; ++g)
        LLVMBuildStore(b, fadd(zeros(), orZeros(vectorOf(in.a, g))), rowQ_[size_t(row) * groups_ + g]);
    }
    return;
  }
  if (noise_) {  // eval_noise: at an operating point (the runner's dt is 0), no history read or written
    val_[i] = zero;
    return;
  }
  if (ss()) {  // j omega times the operand (nothing in the static part): no value, no history
    val_[i] = zero;
    acGain(i, in.a, zero, select(LLVMBuildICmp(b, LLVMIntEQ, mode_, x.ci32(1), ""), dt, zero));
    return;
  }
  // Backward Euler from the last accepted point; nothing in a static solve.
  LLVMValueRef q = value(i, in.a);
  storeAt(q, next, H_ + in.b);
  LLVMValueRef stepping =
      LLVMBuildAnd(b, greater(dt, zero), LLVMBuildFCmp(b, LLVMRealUNE, loadAt(prev, H_ + m.numStates), zero, ""), "");
  val_[i] = select(stepping, fdiv(fsub(q, loadAt(prev, H_ + in.b)), dt), zero);
  LLVMValueRef k = fdiv(one, dt);
  tangents(i, [&](uint32_t u) { return select(stepping, fmul(k, tangent(in.a, u)), zero); });
}

}  // namespace vams::be
