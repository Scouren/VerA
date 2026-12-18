// The point kernel: <name>_eval_point. One evaluation of one instance at one point,
// compiled from the module's AMIR as it is (the control-flow graph, not the if-converted
// form), with the meaning the reference interpreter gives it (AmirMachine::Impl::run in
// src/ir/amir_eval.cpp). The two are written to agree bit for bit: the same operations
// in the same order, for the values and for the derivatives.
//
// What it computes: the residual of every unknown (net potentials, then branch flows) and
// the dense Jacobian d residual / d unknown "for this dt": a ddt() is a backward-Euler
// difference against the last accepted point, and reads as zero in a static solve
// (dt = 0). Derivatives are not taken from the autodiff pass (which knows neither branch
// flows nor memory variables): like the interpreter, the kernel carries one tangent per
// unknown along with every value (forward mode). A tangent that is a compile-time zero
// is still multiplied (0 * inf is NaN in the interpreter too); only adding it to an
// accumulator is skipped, which cannot change the sum.
//
// Control flow is real: an AMIR block is an LLVM block, a phi is a phi (one for the
// value, one per unknown for its tangent), a loop is a loop.
//
// What the instance keeps between calls is one array of doubles, `state`, laid out by
// pointLayout() and published in the descriptor (runtime/vams_model.h, vams_point_layout;
// the helpers vams_point_reset / _accept / _eval there are the interpreter's reset,
// accept and eval).
//
// EXTEND(amir-op): a new op needs its case in PointFn::inst, mirroring the interpreter.
// Ops that need the run-time library (callop, systask, the context-dependent calln) are
// named by pointKernelGap until that library exists.
#include <cmath>

#include "llvm_unit.h"

namespace vams {
namespace be {

// A calln the kernel can compute from its arguments and the point alone.
static bool pointCallN(Builtin b) {
  if (isPureMath(b)) return true;
  switch (b) {
    case Builtin::Vt:
    case Builtin::Temperature:
    case Builtin::Abstime:
    case Builtin::Realtime:
    case Builtin::Mfactor:
    case Builtin::Hflip:
    case Builtin::Vflip:
    case Builtin::Xposition:
    case Builtin::Yposition:
    case Builtin::Angle:
    case Builtin::AcStim:
    case Builtin::WhiteNoise:
    case Builtin::FlickerNoise: return true;
    default: return false;
  }
}

namespace {

constexpr double kBoltzmann = 1.380649e-23, kCharge = 1.602176634e-19;

class PointFn {
 public:
  PointFn(Unit& unit, const AmirModule& module, const PointLayout& layout, const std::string& name)
      : x(unit), b(unit.b), m(module), body(module.body), L(layout), U(layout.numUnknowns) {
    std::array<LLVMTypeRef, 9> params{x.ptr, x.ptr, x.f64, x.f64, x.f64, x.i32, x.ptr, x.ptr, x.ptr};
    fn = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.i32, params.data(), static_cast<unsigned>(params.size()), 0));
    x.exported(fn);
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    X = LLVMGetParam(fn, 0);
    P = LLVMGetParam(fn, 1);
    temperature = LLVMGetParam(fn, 2);
    abstime = LLVMGetParam(fn, 3);
    dt = LLVMGetParam(fn, 4);
    state = LLVMGetParam(fn, 6);
    residual = LLVMGetParam(fn, 7);
    jacobian = LLVMGetParam(fn, 8);
    zero = LLVMConstReal(x.f64, 0.0);
    one = LLVMConstReal(x.f64, 1.0);
    for (const ir::Inst& inst : body.insts)   // the probed branches, in the interpreter's order
      if (static_cast<AOp>(inst.op) == AOp::FlowProbe && probeOf(inst.a, inst.b) == kNone32) probes_.push_back({inst.a, inst.b});
  }

  void emit() {
    const uint32_t n = static_cast<uint32_t>(body.insts.size());
    val_.assign(n, nullptr);
    tan_.assign(size_t(n) * U, nullptr);
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(x.c, fn, "entry");
    std::vector<LLVMBasicBlockRef> first(body.blocks.size());
    for (size_t k = 0; k < body.blocks.size(); ++k) first[k] = LLVMAppendBasicBlockInContext(x.c, fn, "b");
    finish_ = LLVMAppendBasicBlockInContext(x.c, fn, "finish");
    last_.assign(body.blocks.size(), nullptr);

    // What every pass starts from: nothing contributed, the memory variables as the last
    // accepted point left them, their derivatives zero.
    LLVMPositionBuilderAtEnd(b, entry);
    clear(residual, 0, U);
    clear(jacobian, 0, size_t(U) * U);
    if (L.memCells != 0) {
      LLVMBuildMemCpy(b, at(state, L.mem), 8, at(state, L.memAcc), 8, x.ci64(8ull * L.memCells));
      clear(state, L.memTan, size_t(L.memCells) * U);
    }
    clear(state, L.sum, L.numProbes);
    clear(state, L.sumTan, size_t(L.numProbes) * U);
    clear(state, L.branchMode, L.numFlows);
    clear(state, L.branchVal, L.numFlows);
    clear(state, L.branchTan, size_t(L.numFlows) * U);
    store(zero, state, L.status);
    LLVMBuildBr(b, first[0]);

    for (uint32_t k = 0; k < body.blocks.size(); ++k) {
      const ir::Block& blk = body.blocks[k];
      LLVMPositionBuilderAtEnd(b, first[k]);
      bool terminated = false;
      for (uint32_t i = blk.first; i < blk.first + blk.count; ++i) {
        const ir::Inst& in = body.insts[i];
        switch (static_cast<AOp>(in.op)) {
          case AOp::Phi: {
            val_[i] = LLVMBuildPhi(b, x.f64, "");
            for (uint32_t u = 0; u < U; ++u) T(i, u) = LLVMBuildPhi(b, x.f64, "");
            break;
          }
          case AOp::Br:
            last_[k] = LLVMGetInsertBlock(b);
            LLVMBuildBr(b, first[in.a]);
            terminated = true;
            break;
          case AOp::CondBr:
            last_[k] = LLVMGetInsertBlock(b);
            if (in.b == in.c) LLVMBuildBr(b, first[in.b]);   // one edge, so that a phi there has one input from here
            else LLVMBuildCondBr(b, truth(i, in.a), first[in.b], first[in.c]);
            terminated = true;
            break;
          case AOp::Ret:
            last_[k] = LLVMGetInsertBlock(b);
            LLVMBuildBr(b, finish_);
            terminated = true;
            break;
          default: inst(i, in); break;
        }
        if (terminated) break;
      }
      if (!terminated) {   // a block that runs off its end ends the evaluation
        last_[k] = LLVMGetInsertBlock(b);
        LLVMBuildBr(b, finish_);
      }
    }
    // The inputs of the phis, now that every value exists.
    for (uint32_t k = 0; k < body.blocks.size(); ++k) {
      const ir::Block& blk = body.blocks[k];
      for (uint32_t i = blk.first; i < blk.first + blk.count && body.insts[i].op == ir::kOpPhi; ++i) {
        const ir::Inst& in = body.insts[i];
        for (int side = 0; side < 2; ++side) {
          uint32_t pred = blk.pred[side], source = side == 0 ? in.a : in.b;
          if (pred == kNone32 || (side == 1 && pred == blk.pred[0])) continue;
          LLVMBasicBlockRef from = last_[pred];
          LLVMValueRef v = value(i, source);
          LLVMAddIncoming(val_[i], &v, &from, 1);
          for (uint32_t u = 0; u < U; ++u) {
            LLVMValueRef t = tangent(source, u);
            LLVMAddIncoming(T(i, u), &t, &from, 1);
          }
        }
      }
    }
    LLVMPositionBuilderAtEnd(b, finish_);
    finish();
  }

  LLVMValueRef fn = nullptr;
  std::string error;   // a shape of AMIR this emitter does not expect (a compiler bug upstream)

 private:
  // ---- memory -----------------------------------------------------------------------------------
  LLVMValueRef at(LLVMValueRef base, uint64_t element) {
    LLVMValueRef index = x.ci64(element);
    return LLVMBuildGEP2(b, x.f64, base, &index, 1, "");
  }
  LLVMValueRef atDynamic(LLVMValueRef base, LLVMValueRef index) { return LLVMBuildGEP2(b, x.f64, base, &index, 1, ""); }
  LLVMValueRef load(LLVMValueRef base, uint64_t element) { return aligned(LLVMBuildLoad2(b, x.f64, at(base, element), "")); }
  void store(LLVMValueRef v, LLVMValueRef base, uint64_t element) { aligned(LLVMBuildStore(b, v, at(base, element))); }
  LLVMValueRef aligned(LLVMValueRef access) {
    LLVMSetAlignment(access, 8);
    return access;
  }
  void clear(LLVMValueRef base, uint64_t element, uint64_t count) {
    if (count != 0) LLVMBuildMemSet(b, at(base, element), LLVMConstInt(x.i8, 0, 0), x.ci64(8 * count), 8);
  }
  // accumulator += v, or -= v (the interpreter's `+= sign * v` with sign = +1 or -1)
  void add(LLVMValueRef base, uint64_t element, LLVMValueRef v, bool negative) {
    LLVMValueRef old = load(base, element);
    store(negative ? LLVMBuildFSub(b, old, v, "") : LLVMBuildFAdd(b, old, v, ""), base, element);
  }
  // Adding a tangent that is the constant zero cannot change an accumulator (they start
  // at +0.0 and a sum is -0.0 only if both terms are), so it is not emitted.
  static bool isZero(LLVMValueRef t) { return LLVMIsNull(t) != 0; }

  // ---- values and tangents ----------------------------------------------------------------------
  LLVMValueRef& T(uint32_t id, uint32_t u) { return tan_[size_t(id) * U + u]; }
  LLVMValueRef value(uint32_t user, uint32_t id) {
    if (id >= val_.size() || !val_[id]) {
      if (error.empty()) error = std::format("%{} uses %{} before it is defined in layout order", user, id);
      return zero;
    }
    return val_[id];
  }
  LLVMValueRef tangent(uint32_t id, uint32_t u) {
    if (id >= val_.size() || !T(id, u)) return zero;
    return T(id, u);
  }
  LLVMValueRef truth(uint32_t user, uint32_t id) { return LLVMBuildFCmp(b, LLVMRealUNE, value(user, id), zero, ""); }   // C's `v != 0.0`
  LLVMValueRef number(LLVMValueRef flag) { return LLVMBuildUIToFP(b, flag, x.f64, ""); }                                // a C comparison as 0.0 / 1.0
  void noTangent(uint32_t i) {
    for (uint32_t u = 0; u < U; ++u) T(i, u) = zero;
  }
  // d(out)/dx = ka * d(a)/dx [+ kb * d(b)/dx]: the interpreter's `lin`.
  void lin(uint32_t i, uint32_t a, LLVMValueRef ka, uint32_t c = kNone32, LLVMValueRef kb = nullptr) {
    for (uint32_t u = 0; u < U; ++u) {
      LLVMValueRef t = LLVMBuildFMul(b, ka, tangent(a, u), "");
      if (c != kNone32) t = LLVMBuildFAdd(b, t, LLVMBuildFMul(b, kb, tangent(c, u), ""), "");
      T(i, u) = t;
    }
  }
  void follow(uint32_t i, uint32_t a) {   // lin(i, a, 1.0): 1.0 * t is t
    for (uint32_t u = 0; u < U; ++u) T(i, u) = tangent(a, u);
  }

  LLVMValueRef libm(const char* name, LLVMValueRef a, LLVMValueRef c = nullptr) {
    LLVMTypeRef fnTy;
    LLVMValueRef f = x.mathDecl(name, x.f64, c ? 2 : 1, &fnTy);
    std::array<LLVMValueRef, 2> args{a, c};
    return LLVMBuildCall2(b, fnTy, f, args.data(), c ? 2 : 1, "");
  }
  LLVMValueRef intrinsic(const char* name, LLVMValueRef v) {
    LLVMTypeRef ty = x.f64;
    LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(name, std::strlen(name)), &ty, 1);
    return LLVMBuildCall2(b, LLVMFunctionType(ty, &ty, 1, 0), f, &v, 1, "");
  }
  LLVMValueRef fdiv(LLVMValueRef a, LLVMValueRef c) { return LLVMBuildFDiv(b, a, c, ""); }
  LLVMValueRef fmul(LLVMValueRef a, LLVMValueRef c) { return LLVMBuildFMul(b, a, c, ""); }
  LLVMValueRef fadd(LLVMValueRef a, LLVMValueRef c) { return LLVMBuildFAdd(b, a, c, ""); }
  LLVMValueRef fsub(LLVMValueRef a, LLVMValueRef c) { return LLVMBuildFSub(b, a, c, ""); }
  LLVMValueRef fneg(LLVMValueRef a) { return LLVMBuildFNeg(b, a, ""); }
  LLVMValueRef select(LLVMValueRef c, LLVMValueRef a, LLVMValueRef e) { return LLVMBuildSelect(b, c, a, e, ""); }
  LLVMValueRef less(LLVMValueRef a, LLVMValueRef c) { return LLVMBuildFCmp(b, LLVMRealOLT, a, c, ""); }
  LLVMValueRef greater(LLVMValueRef a, LLVMValueRef c) { return LLVMBuildFCmp(b, LLVMRealOGT, a, c, ""); }
  // bitsOperand of evalArith: NaN gives 0, values beyond 64 bits saturate.
  LLVMValueRef bits(LLVMValueRef v) {
    LLVMTypeRef types[2] = {x.i64, x.f64};
    const char* name = "llvm.fptosi.sat";
    LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(name, std::strlen(name)), types, 2);
    LLVMTypeRef param = x.f64;
    return LLVMBuildCall2(b, LLVMFunctionType(x.i64, &param, 1, 0), f, &v, 1, "");
  }

  // The value of a pure built-in (evalBuiltin, evalBuiltinN) and its partial derivatives
  // (builtinPartials), written out operation for operation. EXTEND(builtin).
  struct Math {
    LLVMValueRef v = nullptr, dx = nullptr, dy = nullptr;   // dx, dy null: a constant 0 partial
  };
  Math math(Builtin bi, LLVMValueRef a, LLVMValueRef c, bool derivatives) {
    Math r;
    LLVMValueRef half = LLVMConstReal(x.f64, 0.5);
    auto d = [&](auto&& make) {
      if (derivatives) make();
    };
    switch (bi) {
      case Builtin::Sin: r.v = libm("sin", a); d([&] { r.dx = libm("cos", a); }); break;
      case Builtin::Cos: r.v = libm("cos", a); d([&] { r.dx = fneg(libm("sin", a)); }); break;
      case Builtin::Tan: r.v = libm("tan", a); d([&] { r.dx = fadd(one, fmul(r.v, r.v)); }); break;
      case Builtin::Tanh: r.v = libm("tanh", a); d([&] { r.dx = fsub(one, fmul(r.v, r.v)); }); break;
      case Builtin::Atan: r.v = libm("atan", a); d([&] { r.dx = fdiv(one, fadd(one, fmul(a, a))); }); break;
      case Builtin::Exp:
      case Builtin::Limexp: r.v = libm("exp", a); r.dx = r.v; break;
      case Builtin::Ln: r.v = libm("log", a); d([&] { r.dx = fdiv(one, a); }); break;
      case Builtin::Log: r.v = libm("log10", a); d([&] { r.dx = fdiv(one, fmul(a, LLVMConstReal(x.f64, std::log(10.0)))); }); break;
      case Builtin::Sqrt: r.v = intrinsic("llvm.sqrt", a); d([&] { r.dx = fdiv(half, r.v); }); break;
      case Builtin::Abs: r.v = intrinsic("llvm.fabs", a); d([&] { r.dx = select(less(a, zero), LLVMConstReal(x.f64, -1.0), one); }); break;
      case Builtin::Pow:
        r.v = libm("pow", a, c);
        d([&] {
          r.dx = fmul(c, libm("pow", a, fsub(c, one)));
          r.dy = select(greater(a, zero), fmul(r.v, libm("log", a)), zero);
        });
        break;
      case Builtin::Min:
      case Builtin::Max: {
        LLVMValueRef first = bi == Builtin::Min ? less(a, c) : greater(a, c);
        r.v = select(first, a, c);
        d([&] {
          r.dx = select(first, one, zero);
          r.dy = fsub(one, r.dx);
        });
        break;
      }
      case Builtin::Sinh: r.v = libm("sinh", a); d([&] { r.dx = libm("cosh", a); }); break;
      case Builtin::Cosh: r.v = libm("cosh", a); d([&] { r.dx = libm("sinh", a); }); break;
      case Builtin::Asin: r.v = libm("asin", a); d([&] { r.dx = fdiv(one, intrinsic("llvm.sqrt", fsub(one, fmul(a, a)))); }); break;
      case Builtin::Acos: r.v = libm("acos", a); d([&] { r.dx = fdiv(LLVMConstReal(x.f64, -1.0), intrinsic("llvm.sqrt", fsub(one, fmul(a, a)))); }); break;
      case Builtin::Atan2:
        r.v = libm("atan2", a, c);
        d([&] {
          r.dx = fdiv(c, fadd(fmul(a, a), fmul(c, c)));
          r.dy = fdiv(fneg(a), fadd(fmul(a, a), fmul(c, c)));
        });
        break;
      case Builtin::Hypot:
        r.v = libm("hypot", a, c);
        d([&] {
          LLVMValueRef nonZero = LLVMBuildFCmp(b, LLVMRealUNE, r.v, zero, "");
          r.dx = select(nonZero, fdiv(a, r.v), zero);
          r.dy = select(nonZero, fdiv(c, r.v), zero);
        });
        break;
      case Builtin::Asinh: r.v = libm("asinh", a); d([&] { r.dx = fdiv(one, intrinsic("llvm.sqrt", fadd(fmul(a, a), one))); }); break;
      case Builtin::Acosh: r.v = libm("acosh", a); d([&] { r.dx = fdiv(one, intrinsic("llvm.sqrt", fsub(fmul(a, a), one))); }); break;
      case Builtin::Atanh: r.v = libm("atanh", a); d([&] { r.dx = fdiv(one, fsub(one, fmul(a, a))); }); break;
      case Builtin::Floor: r.v = intrinsic("llvm.floor", a); break;
      case Builtin::Ceil: r.v = intrinsic("llvm.ceil", a); break;
      case Builtin::Ln1p: r.v = libm("log1p", a); d([&] { r.dx = fdiv(one, fadd(one, a)); }); break;
      case Builtin::Expm1: r.v = libm("expm1", a); d([&] { r.dx = fadd(r.v, one); }); break;
      case Builtin::Clog2: {   // ceil(log2(n)) of the argument as an unsigned 32-bit number; 0 for 0 and 1
        LLVMValueRef n = LLVMBuildZExt(b, LLVMBuildTrunc(b, bits(a), x.i32, ""), x.i64, "");
        LLVMValueRef below = LLVMBuildSub(b, n, x.ci64(1), "");
        LLVMTypeRef types[1] = {x.i64};
        const char* name = "llvm.ctlz";
        LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(name, std::strlen(name)), types, 1);
        LLVMTypeRef params[2] = {x.i64, x.i1};
        LLVMValueRef args[2] = {below, LLVMConstInt(x.i1, 0, 0)};
        LLVMValueRef width = LLVMBuildSub(b, x.ci64(64), LLVMBuildCall2(b, LLVMFunctionType(x.i64, params, 2, 0), f, args, 2, ""), "");
        r.v = LLVMBuildUIToFP(b, select(LLVMBuildICmp(b, LLVMIntUGT, n, x.ci64(1), ""), width, x.ci64(0)), x.f64, "");
        break;
      }
      case Builtin::Rtoi: r.v = intrinsic("llvm.trunc", a); break;
      case Builtin::Itor: r.v = a; r.dx = one; break;
      default: r.v = zero; break;   // not a pure function: pointKernelGap keeps these out
    }
    return r;
  }

  uint32_t flowOf(uint32_t pos, uint32_t neg, bool& reversed) const {
    for (uint32_t k = 0; k < m.flows.size(); ++k) {
      if (m.flows[k].pos == pos && m.flows[k].neg == neg) return reversed = false, k;
      if (m.flows[k].pos == neg && m.flows[k].neg == pos) return reversed = true, k;
    }
    return kNone32;
  }
  uint32_t probeOf(uint32_t pos, uint32_t neg, bool* reversed = nullptr) const {
    for (uint32_t k = 0; k < probes_.size(); ++k) {
      if (probes_[k].first == pos && probes_[k].second == neg) return reversed ? (*reversed = false, k) : k;
      if (probes_[k].first == neg && probes_[k].second == pos) return reversed ? (*reversed = true, k) : k;
    }
    return kNone32;
  }

  // The cell a load or a store addresses. Without an index: known here. With one: the
  // index is checked as the interpreter checks it; outside the variable the status says
  // so, a load yields 0 and a store does nothing. `inBounds` is null when there is no check.
  struct Cell {
    uint64_t fixed = 0;
    LLVMValueRef dynamic = nullptr, inBounds = nullptr;
  };
  Cell memoryCell(uint32_t i, const ir::Inst& in) {
    const AmirModule::MemoryVar& mv = m.memory[in.a];
    Cell c;
    c.fixed = mv.first;
    if (in.b == kNone32) return c;
    LLVMValueRef index = value(i, in.b);
    c.inBounds = LLVMBuildAnd(b, LLVMBuildFCmp(b, LLVMRealOGE, index, zero, ""), less(index, LLVMConstReal(x.f64, static_cast<double>(mv.count))), "");
    c.dynamic = LLVMBuildAdd(b, x.ci64(mv.first), LLVMBuildFPToUI(b, select(c.inBounds, index, zero), x.i64, ""), "");
    LLVMValueRef status = load(state, L.status);
    store(select(c.inBounds, status, LLVMConstReal(x.f64, 1.0)), state, L.status);   // VAMS_POINT_INDEX
    return c;
  }

  void inst(uint32_t i, const ir::Inst& in) {
    const AOp op = static_cast<AOp>(in.op);
    const bool real = in.type == Type::Real;
    switch (op) {
      case AOp::Phi:
      case AOp::Br:
      case AOp::CondBr:
      case AOp::Ret: return;   // emit()
      case AOp::Const:
        val_[i] = LLVMConstReal(x.f64, m.consts[in.a]);
        return noTangent(i);
      case AOp::Param:
        val_[i] = load(P, in.a);
        return noTangent(i);
      case AOp::Potential: {   // V(pos) - V(neg); ground is 0
        LLVMValueRef pos = in.a == kNone32 ? zero : load(X, in.a), neg = in.b == kNone32 ? zero : load(X, in.b);
        val_[i] = fsub(pos, neg);
        for (uint32_t u = 0; u < U; ++u) T(i, u) = LLVMConstReal(x.f64, (u == in.a ? 1.0 : 0.0) - (u == in.b ? 1.0 : 0.0));
        return;
      }
      case AOp::SysQuery:
        switch (static_cast<Builtin>(in.a)) {
          case Builtin::Temperature: val_[i] = temperature; break;
          case Builtin::Vt: val_[i] = fdiv(fmul(LLVMConstReal(x.f64, kBoltzmann), temperature), LLVMConstReal(x.f64, kCharge)); break;
          case Builtin::Abstime: val_[i] = abstime; break;
          default: val_[i] = zero; break;
        }
        return noTangent(i);
      case AOp::Ddt: {   // backward Euler from the last accepted point; nothing in a static solve
        LLVMValueRef q = value(i, in.a);
        store(q, state, L.q + in.b);
        LLVMValueRef stepping = LLVMBuildAnd(b, greater(dt, zero), LLVMBuildFCmp(b, LLVMRealUNE, load(state, L.qValid + in.b), zero, ""), "");
        val_[i] = select(stepping, fdiv(fsub(q, load(state, L.qAcc + in.b)), dt), zero);
        LLVMValueRef k = fdiv(one, dt);
        for (uint32_t u = 0; u < U; ++u) T(i, u) = select(stepping, fmul(k, tangent(in.a, u)), zero);
        return;
      }
      case AOp::Select: {
        LLVMValueRef c = truth(i, in.a);
        val_[i] = select(c, value(i, in.b), value(i, in.c));
        for (uint32_t u = 0; u < U; ++u) T(i, u) = select(c, tangent(in.b, u), tangent(in.c, u));
        return;
      }
      case AOp::Call: {
        Math r = math(static_cast<Builtin>(in.a), value(i, in.b), in.c == kNone32 ? zero : value(i, in.c), real);
        val_[i] = in.type == Type::Integer ? intrinsic("llvm.trunc", r.v) : r.v;
        if (!real) return noTangent(i);
        if (in.c == kNone32) lin(i, in.b, r.dx ? r.dx : zero);
        else lin(i, in.b, r.dx ? r.dx : zero, in.c, r.dy ? r.dy : zero);
        return;
      }
      case AOp::CallN: return callN(i, in);
      case AOp::Arg:
        if (in.a == kNone32) {   // an omitted argument
          val_[i] = zero;
          return noTangent(i);
        }
        val_[i] = value(i, in.a);
        return follow(i, in.a);
      case AOp::FlowUnknown:
        val_[i] = load(X, m.nets.size() + in.a);
        for (uint32_t u = 0; u < U; ++u) T(i, u) = u == m.nets.size() + in.a ? one : zero;
        return;
      case AOp::FlowProbe: {   // what the previous pass contributed to the branch
        bool reversed = false;
        uint32_t k = probeOf(in.a, in.b, &reversed);
        LLVMValueRef v = load(state, L.probe + k);
        val_[i] = reversed ? fneg(v) : v;
        LLVMValueRef known = LLVMBuildFCmp(b, LLVMRealUNE, load(state, L.probeOk + k), zero, "");
        for (uint32_t u = 0; u < U; ++u) {
          LLVMValueRef t = load(state, L.probeTan + size_t(k) * U + u);
          T(i, u) = select(known, reversed ? fneg(t) : t, zero);
        }
        return;
      }
      case AOp::Load: {
        Cell c = memoryCell(i, in);
        if (!c.dynamic) {
          val_[i] = load(state, L.mem + c.fixed);
          for (uint32_t u = 0; u < U; ++u) T(i, u) = load(state, L.memTan + c.fixed * U + u);
          return;
        }
        LLVMValueRef v = aligned(LLVMBuildLoad2(b, x.f64, atDynamic(at(state, L.mem), c.dynamic), ""));
        val_[i] = select(c.inBounds, v, zero);
        LLVMValueRef row = LLVMBuildMul(b, c.dynamic, x.ci64(U), "");
        for (uint32_t u = 0; u < U; ++u) {
          LLVMValueRef t = aligned(LLVMBuildLoad2(b, x.f64, atDynamic(at(state, L.memTan + u), row), ""));
          T(i, u) = select(c.inBounds, t, zero);
        }
        return;
      }
      case AOp::Store: {
        Cell c = memoryCell(i, in);
        if (!c.dynamic) {
          store(value(i, in.c), state, L.mem + c.fixed);
          for (uint32_t u = 0; u < U; ++u) store(tangent(in.c, u), state, L.memTan + c.fixed * U + u);
          return;
        }
        // Outside the variable nothing is stored: the cell gets back what it holds.
        LLVMValueRef cell = atDynamic(at(state, L.mem), c.dynamic);
        aligned(LLVMBuildStore(b, select(c.inBounds, value(i, in.c), aligned(LLVMBuildLoad2(b, x.f64, cell, ""))), cell));
        LLVMValueRef row = LLVMBuildMul(b, c.dynamic, x.ci64(U), "");
        for (uint32_t u = 0; u < U; ++u) {
          LLVMValueRef t = atDynamic(at(state, L.memTan + u), row);
          aligned(LLVMBuildStore(b, select(c.inBounds, tangent(in.c, u), aligned(LLVMBuildLoad2(b, x.f64, t, ""))), t));
        }
        return;
      }
      case AOp::ContribFlow:
      case AOp::ContribPotential: return contribute(i, in, op == AOp::ContribFlow);
      case AOp::JacResist:
      case AOp::JacReact: return;   // the autodiff pass's view of the derivative; this kernel has its own
      // ---- arithmetic: evalArith for the value, the interpreter's rule for the derivative ------
      case AOp::Neg:
        val_[i] = fneg(value(i, in.a));
        for (uint32_t u = 0; u < U; ++u) T(i, u) = fmul(LLVMConstReal(x.f64, -1.0), tangent(in.a, u));
        return;
      case AOp::IntToReal:
        val_[i] = value(i, in.a);
        return follow(i, in.a);
      case AOp::Add:
      case AOp::Sub:
      case AOp::Mul:
      case AOp::Div:
      case AOp::Mod:
      case AOp::Pow: {
        LLVMValueRef a = value(i, in.a), c = value(i, in.b), v = nullptr;
        switch (op) {
          case AOp::Add: v = fadd(a, c); break;
          case AOp::Sub: v = fsub(a, c); break;
          case AOp::Mul: v = fmul(a, c); break;
          case AOp::Div: v = in.type == Type::Integer ? intrinsic("llvm.trunc", fdiv(a, c)) : fdiv(a, c); break;
          case AOp::Mod: v = LLVMBuildFRem(b, a, c, ""); break;
          default: v = libm("pow", a, c); break;
        }
        val_[i] = v;
        if (!real) return noTangent(i);
        switch (op) {
          case AOp::Add: lin(i, in.a, one, in.b, one); break;
          case AOp::Sub: lin(i, in.a, one, in.b, LLVMConstReal(x.f64, -1.0)); break;
          case AOp::Mul: lin(i, in.a, c, in.b, a); break;
          case AOp::Div: lin(i, in.a, fdiv(one, c), in.b, fdiv(fneg(v), c)); break;
          case AOp::Mod: lin(i, in.a, one, in.b, fneg(intrinsic("llvm.trunc", fdiv(a, c)))); break;
          default: lin(i, in.a, fmul(c, libm("pow", a, fsub(c, one))), in.b, select(greater(a, zero), fmul(v, libm("log", a)), zero)); break;
        }
        return;
      }
      // ---- piecewise constant: no derivative ---------------------------------------------------
      case AOp::LogNot: val_[i] = number(LLVMBuildFCmp(b, LLVMRealOEQ, value(i, in.a), zero, "")); return noTangent(i);
      case AOp::BitNot: val_[i] = LLVMBuildSIToFP(b, LLVMBuildNot(b, bits(value(i, in.a)), ""), x.f64, ""); return noTangent(i);
      case AOp::RealToInt: val_[i] = intrinsic("llvm.round", value(i, in.a)); return noTangent(i);
      case AOp::CmpLt: return compare(i, in, LLVMRealOLT);
      case AOp::CmpLe: return compare(i, in, LLVMRealOLE);
      case AOp::CmpGt: return compare(i, in, LLVMRealOGT);
      case AOp::CmpGe: return compare(i, in, LLVMRealOGE);
      case AOp::CmpEq: return compare(i, in, LLVMRealOEQ);
      case AOp::CmpNe: return compare(i, in, LLVMRealUNE);
      case AOp::LogAnd: val_[i] = number(LLVMBuildAnd(b, truth(i, in.a), truth(i, in.b), "")); return noTangent(i);
      case AOp::LogOr: val_[i] = number(LLVMBuildOr(b, truth(i, in.a), truth(i, in.b), "")); return noTangent(i);
      case AOp::BitAnd: val_[i] = LLVMBuildSIToFP(b, LLVMBuildAnd(b, bits(value(i, in.a)), bits(value(i, in.b)), ""), x.f64, ""); return noTangent(i);
      case AOp::BitOr: val_[i] = LLVMBuildSIToFP(b, LLVMBuildOr(b, bits(value(i, in.a)), bits(value(i, in.b)), ""), x.f64, ""); return noTangent(i);
      case AOp::BitXor: val_[i] = LLVMBuildSIToFP(b, LLVMBuildXor(b, bits(value(i, in.a)), bits(value(i, in.b)), ""), x.f64, ""); return noTangent(i);
      // Ops that need the run-time library: pointKernelGap keeps such a module out. A
      // system task that got here was allowed in on purpose (CodegenOptions::skipSysTasks).
      case AOp::CallOp:
        val_[i] = zero;
        return noTangent(i);
      case AOp::SysTask:
      case AOp::Count_:
      case AOp::None_: return;
    }
  }

  void compare(uint32_t i, const ir::Inst& in, LLVMRealPredicate p) {
    val_[i] = number(LLVMBuildFCmp(b, p, value(i, in.a), value(i, in.b), ""));
    noTangent(i);
  }

  void callN(uint32_t i, const ir::Inst& in) {
    Builtin bi = static_cast<Builtin>(in.a);
    std::vector<uint32_t> cells;
    for (uint32_t c = in.b; c != kNone32; c = body.insts[c].b) cells.push_back(c);
    auto arg = [&](size_t k) { return k < cells.size() ? value(i, cells[k]) : zero; };
    const bool real = in.type == Type::Real;
    if (isPureMath(bi)) {
      Math r = math(bi, arg(0), arg(1), real);
      val_[i] = in.type == Type::Integer ? intrinsic("llvm.trunc", r.v) : r.v;
      if (!real) return noTangent(i);
      // to[u] += partial[k] * from[u], for the arguments whose partial is not 0.
      for (uint32_t u = 0; u < U; ++u) {
        LLVMValueRef t = zero;
        for (size_t k = 0; k < cells.size() && k < 2; ++k) {
          LLVMValueRef partial = k == 0 ? r.dx : r.dy;
          if (!partial) continue;   // a constant 0: skipped by the interpreter as well
          LLVMValueRef with = fadd(t, fmul(partial, tangent(cells[k], u)));
          t = select(LLVMBuildFCmp(b, LLVMRealOEQ, partial, zero, ""), t, with);
        }
        T(i, u) = t;
      }
      return;
    }
    switch (bi) {
      case Builtin::Vt: val_[i] = fdiv(fmul(LLVMConstReal(x.f64, kBoltzmann), cells.empty() ? temperature : arg(0)), LLVMConstReal(x.f64, kCharge)); break;
      case Builtin::Temperature: val_[i] = temperature; break;
      case Builtin::Abstime:
      case Builtin::Realtime: val_[i] = abstime; break;
      case Builtin::Mfactor:
      case Builtin::Hflip:
      case Builtin::Vflip: val_[i] = one; break;
      default: val_[i] = zero; break;   // positions and angles; small-signal sources in a large-signal evaluation
    }
    noTangent(i);
  }

  // A flow `v` through (pos, neg) leaves pos and enters neg.
  void stamp(uint32_t pos, uint32_t neg, LLVMValueRef v, uint32_t source, int unit = -1) {
    for (int side = 0; side < 2; ++side) {
      uint32_t node = side == 0 ? pos : neg;
      if (node == kNone32 || node >= U) continue;
      add(residual, node, v, side == 1);
      if (unit >= 0) {   // d(flow unknown)/dx: 1 at its own column
        add(jacobian, size_t(node) * U + static_cast<uint32_t>(unit), one, side == 1);
        continue;
      }
      for (uint32_t u = 0; u < U; ++u)
        if (LLVMValueRef t = tangent(source, u); !isZero(t)) add(jacobian, size_t(node) * U + u, t, side == 1);
    }
  }

  void contribute(uint32_t i, const ir::Inst& in, bool flow) {
    LLVMValueRef v = value(i, in.c);
    bool reversed = false;
    if (uint32_t k = flowOf(in.a, in.b, reversed); k != kNone32) {
      // The branch has its flow as an unknown: the contribution goes into its branch
      // equation. Contributions of one kind add up; one of the other kind discards them.
      LLVMValueRef mode = LLVMConstReal(x.f64, flow ? 1.0 : 2.0);
      LLVMBasicBlockRef reset = LLVMAppendBasicBlockInContext(x.c, fn, "other_kind"), go = LLVMAppendBasicBlockInContext(x.c, fn, "contribute");
      LLVMBuildCondBr(b, LLVMBuildFCmp(b, LLVMRealOEQ, load(state, L.branchMode + k), mode, ""), go, reset);
      LLVMPositionBuilderAtEnd(b, reset);
      store(mode, state, L.branchMode + k);
      store(zero, state, L.branchVal + k);
      clear(state, L.branchTan + size_t(k) * U, U);
      LLVMBuildBr(b, go);
      LLVMPositionBuilderAtEnd(b, go);
      add(state, L.branchVal + k, v, reversed);
      for (uint32_t u = 0; u < U; ++u)
        if (LLVMValueRef t = tangent(in.c, u); !isZero(t)) add(state, L.branchTan + size_t(k) * U + u, t, reversed);
      return;
    }
    if (!flow) return;   // lowering gives every potential-contributed branch a flow unknown
    stamp(in.a, in.b, v, in.c);
    if (uint32_t k = probeOf(in.a, in.b, &reversed); k != kNone32) {
      add(state, L.sum + k, v, reversed);
      for (uint32_t u = 0; u < U; ++u)
        if (LLVMValueRef t = tangent(in.c, u); !isZero(t)) add(state, L.sumTan + size_t(k) * U + u, t, reversed);
    }
  }

  // Branches whose flow is an unknown: the flow enters the node equations, and the branch
  // gets its own equation in row nets + k:
  //   potential source   V(pos) - V(neg) - (what was contributed) = 0
  //   flow source        I - (what was contributed) = 0
  //   probe              V(pos) - V(neg) = 0
  void finish() {
    const uint32_t nets = static_cast<uint32_t>(m.nets.size());
    for (uint32_t k = 0; k < m.flows.size(); ++k) {
      const AmirModule::FlowBranch& f = m.flows[k];
      const uint32_t row = nets + k;
      LLVMValueRef flow = load(X, row);
      stamp(f.pos, f.neg, flow, kNone32, static_cast<int>(row));
      LLVMValueRef mode = load(state, L.branchMode + k), contributed = load(state, L.branchVal + k);
      LLVMValueRef potential = LLVMBuildFCmp(b, LLVMRealOEQ, mode, LLVMConstReal(x.f64, 2.0), "");
      if (f.probeOnly) potential = LLVMBuildOr(b, potential, LLVMBuildFCmp(b, LLVMRealOEQ, mode, zero, ""), "");
      LLVMValueRef across = fsub(f.pos == kNone32 ? zero : load(X, f.pos), f.neg == kNone32 ? zero : load(X, f.neg));
      store(select(potential, fsub(across, contributed), fsub(flow, contributed)), residual, row);
      // The derivative of the equation: +1 / -1 at the two potentials, or +1 at the flow.
      if (f.pos != kNone32) add(jacobian, size_t(row) * U + f.pos, select(potential, one, zero), false);
      if (f.neg != kNone32) add(jacobian, size_t(row) * U + f.neg, select(potential, one, zero), true);
      add(jacobian, size_t(row) * U + row, select(potential, zero, one), false);
      for (uint32_t u = 0; u < U; ++u) add(jacobian, size_t(row) * U + u, load(state, L.branchTan + size_t(k) * U + u), true);
    }
    LLVMBuildRet(b, LLVMBuildFPToUI(b, load(state, L.status), x.i32, ""));
  }

  Unit& x;
  LLVMBuilderRef b;
  const AmirModule& m;
  const ir::Body& body;
  const PointLayout& L;
  const uint32_t U;
  std::vector<LLVMValueRef> val_, tan_;
  std::vector<LLVMBasicBlockRef> last_;
  LLVMBasicBlockRef finish_ = nullptr;
  std::vector<std::pair<uint32_t, uint32_t>> probes_;
  LLVMValueRef X = nullptr, P = nullptr, temperature = nullptr, abstime = nullptr, dt = nullptr, state = nullptr, residual = nullptr, jacobian = nullptr,
               zero = nullptr, one = nullptr;
};

}  // namespace

PointLayout pointLayout(const AmirModule& m) {
  PointLayout L;
  L.numUnknowns = static_cast<uint32_t>(m.nets.size() + m.flows.size());
  L.numFlows = static_cast<uint32_t>(m.flows.size());
  L.numStates = m.numStates;
  L.memCells = m.memoryCells();
  std::vector<std::pair<uint32_t, uint32_t>> probes;
  for (const ir::Inst& inst : m.body.insts) {
    if (static_cast<AOp>(inst.op) != AOp::FlowProbe) continue;
    bool known = false;
    for (const auto& p : probes) known = known || (p.first == inst.a && p.second == inst.b) || (p.first == inst.b && p.second == inst.a);
    if (!known) probes.emplace_back(inst.a, inst.b);
  }
  L.numProbes = static_cast<uint32_t>(probes.size());
  const uint32_t U = L.numUnknowns;
  uint32_t at = 0;
  auto take = [&](uint32_t count) {
    uint32_t first = at;
    at += count;
    return first;
  };
  L.q = take(L.numStates);
  L.qAcc = take(L.numStates);
  L.qValid = take(L.numStates);
  L.memAcc = take(L.memCells);
  L.mem = take(L.memCells);
  L.memTan = take(L.memCells * U);
  L.probe = take(L.numProbes);
  L.probeTan = take(L.numProbes * U);
  L.probeOk = take(L.numProbes);
  L.sum = take(L.numProbes);
  L.sumTan = take(L.numProbes * U);
  L.branchMode = take(L.numFlows);
  L.branchVal = take(L.numFlows);
  L.branchTan = take(L.numFlows * U);
  L.status = take(1);
  L.size = at;
  return L;
}

}  // namespace be

std::string pointKernelGap(const AmirModule& m, bool skipSysTasks) {
  using be::pointCallN;
  for (const ir::Inst& inst : m.body.insts) {
    switch (static_cast<AOp>(inst.op)) {
      case AOp::SysTask:
        if (!skipSysTasks) return "system task `" + std::string(kSysTasks[inst.a].spelling) + "`";
        break;
      case AOp::CallOp: return "`" + std::string(kBuiltins[inst.a].spelling) + "`";
      case AOp::CallN:
        if (!pointCallN(static_cast<Builtin>(inst.a))) return "`" + std::string(kBuiltins[inst.a].spelling) + "`";
        break;
      default: break;
    }
  }
  return {};
}

namespace be {

std::expected<LLVMValueRef, std::string> emitPointKernel(Unit& x, const AmirModule& m, const PointLayout& layout, const std::string& name) {
  PointFn fn(x, m, layout, name);
  fn.emit();
  if (!fn.error.empty()) return std::unexpected(fn.error);
  return fn.fn;
}

}  // namespace be
}  // namespace vams
