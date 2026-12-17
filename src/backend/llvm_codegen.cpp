// AMIR -> LLVM IR -> object code, in memory. See vams/backend/codegen.h for the shape of
// what is emitted and runtime/vams_model.h for the ABI.
//
// One emitter serves all three kernels of a module. A value has `W` lanes: 1 in setup
// and eval, the target's vector width in eval_batch, where lane = instance. Every AMIR
// arithmetic op maps to an LLVM instruction that works on scalars and vectors alike, so
// the batch kernel is the scalar kernel with a different lane count. Inside the scalar
// eval kernel, the packs chosen by planPacks() are emitted as vector instructions.
#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <mutex>

#include "vams/backend/codegen.h"
#include "vams/backend/llvm_c.h"
#include "vams/sema/builtins.h"

namespace vams {
namespace {

void initLlvm() {
  static std::once_flag once;
  std::call_once(once, [] {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
    LLVMInitializeX86TargetInfo();
    LLVMInitializeX86Target();
    LLVMInitializeX86TargetMC();
    LLVMInitializeX86AsmPrinter();
#elif defined(__aarch64__)
    LLVMInitializeAArch64TargetInfo();
    LLVMInitializeAArch64Target();
    LLVMInitializeAArch64TargetMC();
    LLVMInitializeAArch64AsmPrinter();
#else
#error "EXTEND(target): initialise the LLVM target for this host architecture"
#endif
  });
}

std::string takeMessage(char* message) {
  std::string s = message ? message : "";
  if (message) LLVMDisposeMessage(message);
  return s;
}

// EXTEND(builtin): how a Math built-in is computed. `libm` functions have vector
// versions in libmvec (_ZGV<isa>N<lanes>v_<name>); `intrinsic` ones are single machine
// instructions at any width. Min and Max are a compare and a select (below).
struct MathFn {
  const char* libm = nullptr;
  const char* intrinsic = nullptr;
};
MathFn mathFn(Builtin b) {
  switch (b) {
    case Builtin::Sin: return {"sin", nullptr};
    case Builtin::Cos: return {"cos", nullptr};
    case Builtin::Tan: return {"tan", nullptr};
    case Builtin::Tanh: return {"tanh", nullptr};
    case Builtin::Atan: return {"atan", nullptr};
    case Builtin::Exp:
    case Builtin::Limexp: return {"exp", nullptr};
    case Builtin::Ln: return {"log", nullptr};
    case Builtin::Log: return {"log10", nullptr};
    case Builtin::Pow: return {"pow", nullptr};
    case Builtin::Sqrt: return {nullptr, "llvm.sqrt"};
    case Builtin::Abs: return {nullptr, "llvm.fabs"};
    case Builtin::Min:
    case Builtin::Max:
    case Builtin::Ddt:
    case Builtin::Idt:
    case Builtin::Temperature:
    case Builtin::Vt:
    case Builtin::Abstime:
    case Builtin::Count_: return {};
  }
  return {};
}

// ---- one LLVM module ------------------------------------------------------------------------
struct Unit {
  const CodegenOptions& opt;
  const TargetInfo& target;
  LLVMContextRef c = LLVMContextCreate();
  LLVMModuleRef mod = LLVMModuleCreateWithNameInContext("vamsc", c);
  LLVMBuilderRef b = LLVMCreateBuilderInContext(c);
  LLVMTypeRef f64 = LLVMDoubleTypeInContext(c), i1 = LLVMInt1TypeInContext(c), i8 = LLVMInt8TypeInContext(c), i32 = LLVMInt32TypeInContext(c),
              i64 = LLVMInt64TypeInContext(c), ptr = LLVMPointerTypeInContext(c, 0), voidTy = LLVMVoidTypeInContext(c);

  Unit(const CodegenOptions& o, const TargetInfo& t) : opt(o), target(t) { LLVMSetTarget(mod, t.triple.c_str()); }
  ~Unit() {
    LLVMDisposeBuilder(b);
    LLVMDisposeModule(mod);
    LLVMContextDispose(c);
  }
  Unit(const Unit&) = delete;

  LLVMTypeRef vec(unsigned lanes) const { return lanes == 1 ? f64 : LLVMVectorType(f64, lanes); }
  LLVMValueRef ci32(uint64_t v) const { return LLVMConstInt(i32, v, 0); }
  LLVMValueRef ci64(uint64_t v) const { return LLVMConstInt(i64, v, 0); }
  LLVMValueRef constF(double v, unsigned lanes) const {
    LLVMValueRef s = LLVMConstReal(f64, v);
    if (lanes == 1) return s;
    std::array<LLVMValueRef, 8> e;
    e.fill(s);
    return LLVMConstVector(e.data(), lanes);
  }
  LLVMValueRef fp(LLVMValueRef v) const {   // --fast-math: mark every floating-point instruction
    if (opt.fastMath && LLVMCanValueUseFastMathFlags(v)) LLVMSetFastMathFlags(v, LLVMFastMathAll);
    return v;
  }
  LLVMValueRef splat(LLVMValueRef scalar, unsigned lanes) const {
    if (lanes == 1) return scalar;
    LLVMValueRef v = LLVMBuildInsertElement(b, LLVMGetPoison(vec(lanes)), scalar, ci32(0), "");
    return LLVMBuildShuffleVector(b, v, LLVMGetPoison(vec(lanes)), LLVMConstNull(LLVMVectorType(i32, lanes)), "");
  }
  void attr(LLVMValueRef fn, unsigned index, std::string_view name, uint64_t value = 0) const {
    LLVMAddAttributeAtIndex(fn, index, LLVMCreateEnumAttribute(c, LLVMGetEnumAttributeKindForName(name.data(), name.size()), value));
  }
  void attr(LLVMValueRef fn, std::string_view key, std::string_view value) const {
    LLVMAddAttributeAtIndex(fn, LLVMAttributeFunctionIndex,
                            LLVMCreateStringAttribute(c, key.data(), static_cast<unsigned>(key.size()), value.data(), static_cast<unsigned>(value.size())));
  }
  // A pure external math function: double(double[, double]) or its vector form.
  LLVMValueRef mathDecl(const std::string& name, LLVMTypeRef ty, unsigned args, LLVMTypeRef* fnTyOut) const {
    std::array<LLVMTypeRef, 2> params{ty, ty};
    *fnTyOut = LLVMFunctionType(ty, params.data(), args, 0);
    LLVMValueRef fn = LLVMGetNamedFunction(mod, name.c_str());
    if (fn) return fn;
    fn = LLVMAddFunction(mod, name.c_str(), *fnTyOut);
    attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    attr(fn, LLVMAttributeFunctionIndex, "willreturn");
    attr(fn, LLVMAttributeFunctionIndex, "memory", 0);   // memory(none): no reads, no writes
    return fn;
  }

  // The value of a Math built-in on `lanes` lanes.
  LLVMValueRef callMath(Builtin bi, LLVMValueRef x, LLVMValueRef y, unsigned lanes) const {
    if (bi == Builtin::Min || bi == Builtin::Max)   // x < y ? x : y, the interpreter's definition; one min/max instruction
      return LLVMBuildSelect(b, fp(LLVMBuildFCmp(b, bi == Builtin::Min ? LLVMRealOLT : LLVMRealOGT, x, y, "")), x, y, "");
    MathFn m = mathFn(bi);
    LLVMTypeRef ty = vec(lanes), fnTy;
    std::array<LLVMValueRef, 2> args{x, y};
    unsigned n = y ? 2 : 1;
    if (m.intrinsic) {
      LLVMValueRef fn = LLVMGetIntrinsicDeclaration(mod, LLVMLookupIntrinsicID(m.intrinsic, std::strlen(m.intrinsic)), &ty, 1);
      std::array<LLVMTypeRef, 2> params{ty, ty};
      return fp(LLVMBuildCall2(b, LLVMFunctionType(ty, params.data(), n, 0), fn, args.data(), n, ""));
    }
    if (!m.libm) ice("codegen: built-in without a math implementation");
    if (lanes == 1) {
      LLVMValueRef fn = mathDecl(m.libm, f64, n, &fnTy);
      return fp(LLVMBuildCall2(b, fnTy, fn, args.data(), n, ""));
    }
    if (hasVectorMath(target, bi, lanes)) {
      // The x86-64 vector function ABI name: _ZGV <isa> N <lanes> v... _ <scalar name>.
      char isa = lanes == 2 ? 'b' : lanes == 4 ? 'd' : 'e';
      std::string name = std::format("_ZGV{}N{}{}_{}", isa, lanes, n == 2 ? "vv" : "v", m.libm);
      LLVMValueRef fn = mathDecl(name, ty, n, &fnTy);
      return fp(LLVMBuildCall2(b, fnTy, fn, args.data(), n, ""));
    }
    // No vector version on this target: one scalar call per lane.
    LLVMValueRef fn = mathDecl(m.libm, f64, n, &fnTy), result = LLVMGetPoison(ty);
    for (unsigned l = 0; l < lanes; ++l) {
      std::array<LLVMValueRef, 2> lane{LLVMBuildExtractElement(b, x, ci32(l), ""), y ? LLVMBuildExtractElement(b, y, ci32(l), "") : nullptr};
      result = LLVMBuildInsertElement(b, result, fp(LLVMBuildCall2(b, fnTy, fn, lane.data(), n, "")), ci32(l), "");
    }
    return result;
  }

  LLVMValueRef privateConstant(LLVMValueRef init, const char* name) const {
    LLVMValueRef g = LLVMAddGlobal(mod, LLVMTypeOf(init), name);
    LLVMSetInitializer(g, init);
    LLVMSetGlobalConstant(g, 1);
    LLVMSetLinkage(g, LLVMPrivateLinkage);
    LLVMSetUnnamedAddress(g, LLVMGlobalUnnamedAddr);
    return g;
  }
  LLVMValueRef cstring(std::string_view s) const {
    return privateConstant(LLVMConstStringInContext(c, s.data(), static_cast<unsigned>(s.size()), 0), ".str");
  }
};

// ---- per-module layout shared by the three kernels -------------------------------------------
struct Layout {
  uint32_t numNets = 0, numContribs = 0, numCache = 0;
  std::vector<uint32_t> ordinal;     // contribution instruction -> index into C
  std::vector<uint32_t> cacheSlot;   // setup-time value -> index into cache, or kNone32
};

bool isLeaf(AOp op) { return op == AOp::Const || op == AOp::Param || op == AOp::SysQuery; }
bool isSetupTime(BindingTime t) { return t == BindingTime::Param || t == BindingTime::Temp; }

Layout makeLayout(const KernelPlan& k) {
  const ir::Body& body = k.m.body;
  Layout L;
  L.numNets = static_cast<uint32_t>(k.m.nets.size());
  L.ordinal.assign(body.insts.size(), kNone32);
  L.cacheSlot.assign(body.insts.size(), kNone32);
  for (uint32_t i = 0; i < body.insts.size(); ++i) {
    const ir::Inst& in = body.insts[i];
    const ir::OpInfo& oi = kAmirOps[in.op];
    AOp op = static_cast<AOp>(in.op);
    if (op == AOp::ContribFlow || op == AOp::ContribPotential) L.ordinal[i] = L.numContribs++;
    // A value computed in setup and read per iteration (by an effect or a Bias value)
    // crosses from setup to eval through the cache. Leaves are read directly instead.
    bool perIteration = !(oi.flags & ir::Pure) || k.bt[i] == BindingTime::Bias;
    if (!perIteration) continue;
    auto use = [&](ir::Operand kind, uint32_t v) {
      if ((kind != ir::Operand::V && kind != ir::Operand::O) || v == kNone32) return;
      if (isSetupTime(k.bt[v]) && !isLeaf(static_cast<AOp>(body.insts[v].op)) && L.cacheSlot[v] == kNone32) L.cacheSlot[v] = L.numCache++;
    };
    use(oi.a, in.a);
    use(oi.b, in.b);
    use(oi.c, in.c);
  }
  return L;
}

// ---- one kernel function ---------------------------------------------------------------------
enum class Kernel : uint8_t { Setup, Eval, Batch };

class KernelFn {
 public:
  KernelFn(Unit& unit, const KernelPlan& plan, const Layout& layout, Kernel kind, const std::string& name)
      : x(unit), b(unit.b), k(plan), body(plan.m.body), L(layout), kind_(kind), W(kind == Kernel::Batch ? unit.target.vectorWidth : 1) {
    num_.assign(body.insts.size(), nullptr);
    bool_.assign(body.insts.size(), nullptr);
    packVal_.assign(plan.packs.packs.size(), nullptr);
    std::vector<LLVMTypeRef> params;
    if (kind == Kernel::Setup) params = {x.ptr, x.f64, x.ptr};
    else {
      if (kind == Kernel::Batch) params = {x.i64, x.i64};
      params.insert(params.end(), {x.ptr, x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr});
    }
    fn = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.voidTy, params.data(), static_cast<unsigned>(params.size()), 0));
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    for (unsigned i = 0; i < params.size(); ++i)
      if (params[i] == x.ptr) x.attr(fn, i + 1, "noalias");   // the ABI forbids overlapping arrays
    if (W == 8) {   // let 512-bit vectors use 512-bit registers even where the CPU's default tuning prefers 256
      x.attr(fn, "min-legal-vector-width", "512");
      x.attr(fn, "prefer-vector-width", "512");
    }
    unsigned p = 0;
    if (kind == Kernel::Setup) {
      P = LLVMGetParam(fn, 0);
      temperature = LLVMGetParam(fn, 1);
      cache = LLVMGetParam(fn, 2);
    } else {
      if (kind == Kernel::Batch) {
        count = LLVMGetParam(fn, p++);
        stride = LLVMGetParam(fn, p++);
      }
      V = LLVMGetParam(fn, p++);
      P = LLVMGetParam(fn, p++);
      cache = LLVMGetParam(fn, p++);
      DDT = LLVMGetParam(fn, p++);
      temperature = LLVMGetParam(fn, p++);
      abstime = LLVMGetParam(fn, p++);
      Q = LLVMGetParam(fn, p++);
      C = LLVMGetParam(fn, p++);
      JR = LLVMGetParam(fn, p++);
      JQ = LLVMGetParam(fn, p++);
    }
  }

  void emit() {
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(x.c, fn, "entry");
    LLVMPositionBuilderAtEnd(b, entry);
    if (kind_ != Kernel::Batch) {
      emitStraightLine();
      LLVMBuildRetVoid(b);
      return;
    }
    // for (i = 0; i < n; i += W) { one group of W instances }
    LLVMBasicBlockRef header = LLVMAppendBasicBlockInContext(x.c, fn, "group"), loop = LLVMAppendBasicBlockInContext(x.c, fn, "kernel"),
                      done = LLVMAppendBasicBlockInContext(x.c, fn, "done");
    LLVMBuildBr(b, header);
    LLVMPositionBuilderAtEnd(b, header);
    index = LLVMBuildPhi(b, x.i64, "i");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, index, count, ""), loop, done);
    LLVMPositionBuilderAtEnd(b, loop);
    emitStraightLine();
    LLVMValueRef next = LLVMBuildAdd(b, index, x.ci64(W), "");
    LLVMValueRef zero = x.ci64(0);
    LLVMAddIncoming(index, &zero, &entry, 1);
    LLVMAddIncoming(index, &next, &loop, 1);
    LLVMBuildBr(b, header);
    LLVMPositionBuilderAtEnd(b, done);
    LLVMBuildRetVoid(b);
  }

 private:
  // ---- memory: element k of an array (of this instance group, in batch mode) -----------------
  LLVMValueRef slot(LLVMValueRef base, uint64_t element) {
    LLVMValueRef at = x.ci64(element);
    if (kind_ == Kernel::Batch) at = LLVMBuildAdd(b, LLVMBuildMul(b, at, stride, ""), index, "");   // struct of arrays: X[k * stride + i]
    return LLVMBuildGEP2(b, x.f64, base, &at, 1, "");
  }
  LLVMValueRef load(LLVMValueRef base, uint64_t element) {
    LLVMValueRef v = LLVMBuildLoad2(b, x.vec(W), slot(base, element), "");
    LLVMSetAlignment(v, 8);
    return v;
  }
  void store(LLVMValueRef value, LLVMValueRef base, uint64_t element) { LLVMSetAlignment(LLVMBuildStore(b, value, slot(base, element)), 8); }

  // ---- values ---------------------------------------------------------------------------------
  // Comparisons and logic produce i1 (or a vector of i1) and are only widened to 0.0/1.0
  // when something uses them as a number.
  LLVMValueRef num(uint32_t id) {
    if (num_[id]) return num_[id];
    if (bool_[id]) return num_[id] = LLVMBuildUIToFP(b, bool_[id], x.vec(W), "");
    const ir::Inst& in = body.insts[id];
    switch (static_cast<AOp>(in.op)) {
      case AOp::Const: return num_[id] = x.constF(k.m.consts[in.a], W);
      case AOp::Param: return num_[id] = load(P, in.a);
      case AOp::SysQuery: {
        Builtin q = static_cast<Builtin>(in.a);
        LLVMValueRef v = q == Builtin::Abstime ? abstime : temperature;
        if (q == Builtin::Vt)   // k T / q, in the interpreter's order of operations
          v = x.fp(LLVMBuildFDiv(b, x.fp(LLVMBuildFMul(b, LLVMConstReal(x.f64, 1.380649e-23), v, "")), LLVMConstReal(x.f64, 1.602176634e-19), ""));
        return num_[id] = x.splat(v, W);
      }
      default: break;
    }
    if (kind_ != Kernel::Setup && L.cacheSlot[id] != kNone32) return num_[id] = load(cache, L.cacheSlot[id]);
    uint32_t pack = kind_ == Kernel::Eval ? k.packs.packOf[id] : kNone32;
    if (pack != kNone32 && packVal_[pack]) return num_[id] = LLVMBuildExtractElement(b, packVal_[pack], x.ci32(k.packs.laneOf[id]), "");
    ice("codegen: an AMIR value is used before it was emitted");
  }
  LLVMValueRef cond(uint32_t id) {
    if (bool_[id]) return bool_[id];
    return bool_[id] = x.fp(LLVMBuildFCmp(b, LLVMRealUNE, num(id), x.constF(0.0, W), ""));   // C's `x != 0.0`
  }
  LLVMValueRef intrinsic(const char* name, LLVMValueRef v) {
    LLVMTypeRef ty = x.vec(W);
    LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(name, std::strlen(name)), &ty, 1);
    return x.fp(LLVMBuildCall2(b, LLVMFunctionType(ty, &ty, 1, 0), f, &v, 1, ""));
  }
  void accumulate(std::vector<LLVMValueRef>& sums, size_t at, LLVMValueRef v) { sums[at] = sums[at] ? x.fp(LLVMBuildFAdd(b, sums[at], v, "")) : v; }

  // EXTEND(amir-op): LLVM IR for a new op. The same code serves 1 lane and W lanes.
  void inst(uint32_t id) {
    const ir::Inst& in = body.insts[id];
    using Build = LLVMValueRef (*)(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char*);
    auto arith = [&](Build build) { num_[id] = x.fp(build(b, num(in.a), num(in.b), "")); };
    auto compare = [&](LLVMRealPredicate p) { bool_[id] = x.fp(LLVMBuildFCmp(b, p, num(in.a), num(in.b), "")); };
    LLVMTypeRef intTy = W == 1 ? x.i64 : LLVMVectorType(x.i64, W);
    auto bitwise = [&](Build build) {
      LLVMValueRef r = build(b, LLVMBuildFPToSI(b, num(in.a), intTy, ""), LLVMBuildFPToSI(b, num(in.b), intTy, ""), "");
      num_[id] = LLVMBuildSIToFP(b, r, x.vec(W), "");
    };
    switch (static_cast<AOp>(in.op)) {
      case AOp::Phi: ice("codegen: phi in an if-converted body");
      case AOp::Br:
      case AOp::CondBr:
      case AOp::Ret: return;
      case AOp::Const:
      case AOp::Param:
      case AOp::SysQuery: num(id); return;
      case AOp::Potential: {
        LLVMValueRef pos = in.a == kNone32 ? x.constF(0.0, W) : load(V, in.a);
        num_[id] = in.b == kNone32 ? pos : x.fp(LLVMBuildFSub(b, pos, load(V, in.b), ""));
        return;
      }
      case AOp::Ddt:   // the simulator differentiates: hand it the quantity, read back the derivative
        store(num(in.a), Q, in.b);
        num_[id] = load(DDT, in.b);
        return;
      case AOp::Neg: num_[id] = x.fp(LLVMBuildFNeg(b, num(in.a), "")); return;
      case AOp::LogNot: bool_[id] = x.fp(LLVMBuildFCmp(b, LLVMRealOEQ, num(in.a), x.constF(0.0, W), "")); return;
      case AOp::BitNot: num_[id] = LLVMBuildSIToFP(b, LLVMBuildNot(b, LLVMBuildFPToSI(b, num(in.a), intTy, ""), ""), x.vec(W), ""); return;
      case AOp::IntToReal: num_[id] = num(in.a); return;
      case AOp::RealToInt: num_[id] = intrinsic("llvm.round", num(in.a)); return;
      case AOp::Add: arith(LLVMBuildFAdd); return;
      case AOp::Sub: arith(LLVMBuildFSub); return;
      case AOp::Mul: arith(LLVMBuildFMul); return;
      case AOp::Div:
        arith(LLVMBuildFDiv);
        if (in.type == Type::Integer) num_[id] = intrinsic("llvm.trunc", num_[id]);
        return;
      case AOp::Mod: arith(LLVMBuildFRem); return;
      case AOp::Pow: num_[id] = x.callMath(Builtin::Pow, num(in.a), num(in.b), W); return;
      case AOp::CmpLt: compare(LLVMRealOLT); return;
      case AOp::CmpLe: compare(LLVMRealOLE); return;
      case AOp::CmpGt: compare(LLVMRealOGT); return;
      case AOp::CmpGe: compare(LLVMRealOGE); return;
      case AOp::CmpEq: compare(LLVMRealOEQ); return;
      case AOp::CmpNe: compare(LLVMRealUNE); return;
      case AOp::LogAnd: bool_[id] = LLVMBuildAnd(b, cond(in.a), cond(in.b), ""); return;
      case AOp::LogOr: bool_[id] = LLVMBuildOr(b, cond(in.a), cond(in.b), ""); return;
      case AOp::BitAnd: bitwise(LLVMBuildAnd); return;
      case AOp::BitOr: bitwise(LLVMBuildOr); return;
      case AOp::BitXor: bitwise(LLVMBuildXor); return;
      case AOp::Select: num_[id] = LLVMBuildSelect(b, cond(in.a), num(in.b), num(in.c), ""); return;
      case AOp::Call: num_[id] = x.callMath(static_cast<Builtin>(in.a), num(in.b), in.c == kNone32 ? nullptr : num(in.c), W); return;
      case AOp::ContribFlow:
      case AOp::ContribPotential: accumulate(sumC_, L.ordinal[id], num(in.c)); return;
      case AOp::JacResist: accumulate(sumJR_, size_t(L.ordinal[in.a]) * L.numNets + in.b, num(in.c)); return;
      case AOp::JacReact: accumulate(sumJQ_, size_t(L.ordinal[in.a]) * L.numNets + in.b, num(in.c)); return;
      // Interpreter-only ops: compileModels refuses a module that has one (amirKernelGap).
      case AOp::FlowUnknown:
      case AOp::FlowProbe:
      case AOp::Arg:
      case AOp::SysTask: ice("codegen: an AMIR op that is not implemented in the back end");
      case AOp::Count_:
      case AOp::None_: return;
    }
  }

  // ---- packs: several scalar instructions of one instance as one vector instruction ----------
  // An operand vector is free when the lanes read one value (splat), constants, or the
  // lanes of one earlier pack in order; a shuffle when they read one pack out of order;
  // otherwise it is assembled lane by lane.
  LLVMValueRef gather(std::span<const uint32_t> ids) {
    const unsigned lanes = static_cast<unsigned>(ids.size());
    const PackPlan& pp = k.packs;
    bool same = true, allConst = true, onePack = pp.packOf[ids[0]] != kNone32 && packVal_[pp.packOf[ids[0]]], inOrder = true;
    for (unsigned l = 0; l < lanes; ++l) {
      same = same && ids[l] == ids[0];
      allConst = allConst && static_cast<AOp>(body.insts[ids[l]].op) == AOp::Const;
      onePack = onePack && pp.packOf[ids[l]] == pp.packOf[ids[0]];
      inOrder = inOrder && pp.laneOf[ids[l]] == l;
    }
    if (same) return x.splat(num(ids[0]), lanes);
    std::array<LLVMValueRef, 8> e{};
    if (allConst) {
      for (unsigned l = 0; l < lanes; ++l) e[l] = LLVMConstReal(x.f64, k.m.consts[body.insts[ids[l]].a]);
      return LLVMConstVector(e.data(), lanes);
    }
    if (onePack) {
      uint32_t source = pp.packOf[ids[0]];
      if (inOrder && pp.packs[source].lanes == lanes) return packVal_[source];
      for (unsigned l = 0; l < lanes; ++l) e[l] = x.ci32(pp.laneOf[ids[l]]);
      return LLVMBuildShuffleVector(b, packVal_[source], LLVMGetPoison(LLVMTypeOf(packVal_[source])), LLVMConstVector(e.data(), lanes), "");
    }
    LLVMValueRef v = LLVMGetPoison(x.vec(lanes));
    for (unsigned l = 0; l < lanes; ++l) v = LLVMBuildInsertElement(b, v, num(ids[l]), x.ci32(l), "");
    return v;
  }
  void pack(uint32_t p) {
    const PackPlan::Pack& pk = k.packs.packs[p];
    std::span<const uint32_t> ids(&k.packs.members[pk.first], pk.lanes);
    const ir::Inst& head = body.insts[ids[0]];
    AOp op = static_cast<AOp>(head.op);
    auto operand = [&](int which) -> LLVMValueRef {
      std::array<uint32_t, 8> src{};
      for (unsigned l = 0; l < pk.lanes; ++l) {
        const ir::Inst& in = body.insts[ids[l]];
        src[l] = op == AOp::Call ? (which == 0 ? in.b : in.c) : (which == 0 ? in.a : in.b);
      }
      bool unary = op == AOp::Neg || (op == AOp::Call && head.c == kNone32);
      return which == 1 && unary ? nullptr : gather(std::span<const uint32_t>(src.data(), pk.lanes));
    };
    LLVMValueRef a = operand(0), c = operand(1), r = nullptr;
    switch (op) {   // EXTEND(amir-op): keep in step with packable() in ir/codegen_prep.cpp
      case AOp::Add: r = x.fp(LLVMBuildFAdd(b, a, c, "")); break;
      case AOp::Sub: r = x.fp(LLVMBuildFSub(b, a, c, "")); break;
      case AOp::Mul: r = x.fp(LLVMBuildFMul(b, a, c, "")); break;
      case AOp::Div: r = x.fp(LLVMBuildFDiv(b, a, c, "")); break;
      case AOp::Neg: r = x.fp(LLVMBuildFNeg(b, a, "")); break;
      case AOp::Call: r = x.callMath(static_cast<Builtin>(head.a), a, c, pk.lanes); break;
      default: ice("codegen: this op cannot be packed");
    }
    packVal_[p] = r;
  }

  void emitStraightLine() {
    if (body.blocks.size() != 1) ice("codegen: the body was not if-converted");
    const uint32_t n = static_cast<uint32_t>(body.insts.size());
    auto pure = [&](uint32_t i) { return (kAmirOps[body.insts[i].op].flags & ir::Pure) != 0; };
    if (kind_ == Kernel::Setup) {
      for (uint32_t i = 0; i < n; ++i)
        if (pure(i) && isSetupTime(k.bt[i]) && !isLeaf(static_cast<AOp>(body.insts[i].op))) inst(i);
      for (uint32_t i = 0; i < n; ++i)
        if (L.cacheSlot[i] != kNone32) store(num(i), cache, L.cacheSlot[i]);
      return;
    }
    sumC_.assign(L.numContribs, nullptr);
    sumJR_.assign(size_t(L.numContribs) * L.numNets, nullptr);
    sumJQ_.assign(size_t(L.numContribs) * L.numNets, nullptr);
    std::vector<uint32_t> order;
    for (uint32_t i = 0; i < n; ++i)
      if (pure(i) && k.bt[i] == BindingTime::Bias) order.push_back(i);
    // Packs join instructions from different places, so the kernel is emitted level by
    // level: every operand is on a lower level than its user, whatever was packed.
    if (kind_ == Kernel::Eval && !k.packs.packs.empty())
      std::ranges::stable_sort(order, {}, [&](uint32_t i) { return k.packs.depth[i]; });
    for (uint32_t i : order) {
      uint32_t p = kind_ == Kernel::Eval ? k.packs.packOf[i] : kNone32;
      if (p == kNone32) inst(i);
      else if (!packVal_[p]) pack(p);
    }
    for (uint32_t i = 0; i < n; ++i)
      if (!pure(i)) inst(i);
    LLVMValueRef zero = x.constF(0.0, W);
    for (uint32_t i = 0; i < L.numContribs; ++i) store(sumC_[i] ? sumC_[i] : zero, C, i);
    for (size_t i = 0; i < sumJR_.size(); ++i) {
      store(sumJR_[i] ? sumJR_[i] : zero, JR, i);
      store(sumJQ_[i] ? sumJQ_[i] : zero, JQ, i);
    }
  }

  Unit& x;
  LLVMBuilderRef b;
  const KernelPlan& k;
  const ir::Body& body;
  const Layout& L;
  Kernel kind_;
  unsigned W;
  std::vector<LLVMValueRef> num_, bool_, packVal_, sumC_, sumJR_, sumJQ_;
  LLVMValueRef V = nullptr, P = nullptr, cache = nullptr, DDT = nullptr, temperature = nullptr, abstime = nullptr, Q = nullptr, C = nullptr,
               JR = nullptr, JQ = nullptr, count = nullptr, stride = nullptr, index = nullptr;

 public:
  LLVMValueRef fn = nullptr;
};

// ---- digital: a compiled, cycle-based model (the Verilator approach) ---------------------------
// A digital module is not turned into a netlist with an event queue. Its processes are
// classified and ordered at compile time and become one straight-line `eval`:
//
//   repeat
//     settle     combinational processes (assign, always @*), in dependency order
//     detect     which clocked processes saw their edge (current vs previous clock value)
//     run        those processes; `=` writes the state, `<=` writes a shadow slot
//     commit     shadow slots -> state; remember the clock values
//   while a clocked process ran (a register may itself be a clock)
//
// The state is data-oriented: one flat byte array, signal i at byte i, then the private
// slots. Control flow inside a process becomes masks (the same if-conversion as on the
// analog side), so the code is branch-free and one emitter serves a single instance and
// W instances per SIMD step. Values are two-state 32-bit integers; a write keeps bit 0
// (signals are one bit wide until vectors exist in the front end).
struct DigitalLayout {
  uint32_t numSignals = 0, stateBytes = 0;
  std::vector<uint32_t> prevSlot, nbaValue, nbaPending;   // per signal: private slot, or kNone32
  std::vector<uint32_t> comb, clocked, initial;           // process indices; comb in evaluation order
  bool cyclic = false;                                    // combinational processes feed each other in a loop
  std::string error;
};

bool isClocked(const DmirProcess& p) {
  return p.kind == ProcessKind::Always && std::ranges::any_of(p.events, [](const HEvent& e) { return e.edge != Edge::Any; });
}

DigitalLayout makeDigitalLayout(const DmirModule& m) {
  DigitalLayout L;
  L.numSignals = static_cast<uint32_t>(m.signals.size());
  uint32_t next = L.numSignals;
  L.prevSlot.assign(L.numSignals, kNone32);
  L.nbaValue.assign(L.numSignals, kNone32);
  L.nbaPending.assign(L.numSignals, kNone32);
  const uint32_t n = static_cast<uint32_t>(m.processes.size());
  std::vector<std::vector<uint32_t>> reads(n), writersOf(L.numSignals);
  for (uint32_t p = 0; p < n; ++p) {
    const DmirProcess& proc = m.processes[p];
    bool clocked = isClocked(proc);
    (proc.kind == ProcessKind::Initial ? L.initial : clocked ? L.clocked : L.comb).push_back(p);
    if (clocked)
      for (const HEvent& e : proc.events)
        if (L.prevSlot[e.net.v] == kNone32) L.prevSlot[e.net.v] = next++;
    for (uint32_t b = 0; b < proc.body.blocks.size(); ++b)
      for (uint32_t pred : proc.body.blocks[b].pred)
        if (pred != kNone32 && pred >= b) L.error = "code generation for a loop in a digital process";
    for (const ir::Inst& in : proc.body.insts) {
      DOp op = static_cast<DOp>(in.op);
      if (op == DOp::ReadSig && proc.kind != ProcessKind::Initial && !clocked) reads[p].push_back(in.a);
      if ((op == DOp::WriteBlocking || op == DOp::WriteNonBlocking) && proc.kind != ProcessKind::Initial && !clocked) writersOf[in.a].push_back(p);
      if (op == DOp::WriteNonBlocking && L.nbaValue[in.a] == kNone32) {
        L.nbaValue[in.a] = next++;
        L.nbaPending[in.a] = next++;
      }
    }
  }
  L.stateBytes = next;
  // Order the combinational processes so that whoever computes a signal runs before
  // whoever reads it (Kahn's algorithm). What is left over is a combinational loop: it
  // is evaluated in source order and iterated until nothing changes.
  std::vector<std::vector<uint32_t>> users(n);
  std::vector<uint32_t> waiting(n, 0);
  for (uint32_t r : L.comb)
    for (uint32_t signal : reads[r])
      for (uint32_t w : writersOf[signal])
        if (w != r && std::ranges::find(users[w], r) == users[w].end()) {
          users[w].push_back(r);
          ++waiting[r];
        }
  std::vector<uint32_t> order, ready;
  for (uint32_t p : L.comb)
    if (waiting[p] == 0) ready.push_back(p);
  for (size_t i = 0; i < ready.size(); ++i) {
    order.push_back(ready[i]);
    for (uint32_t r : users[ready[i]])
      if (--waiting[r] == 0) ready.push_back(r);
  }
  for (uint32_t p : L.comb)
    if (waiting[p] != 0) {
      order.push_back(p);
      L.cyclic = true;
    }
  L.comb = order;
  return L;
}

class DigitalFn {
 public:
  DigitalFn(Unit& unit, const DmirModule& module, const DigitalLayout& layout, bool batch, const std::string& name)
      : x(unit), b(unit.b), m(module), L(layout), batch_(batch), W(batch ? unit.target.vectorWidth * 2 : 1) {
    auto lanes = [&](LLVMTypeRef t) { return W == 1 ? t : LLVMVectorType(t, W); };
    byteTy = lanes(x.i8);
    laneTy = lanes(x.i32);
    wideTy = lanes(x.i64);
    maskTy = lanes(x.i1);
    std::vector<LLVMTypeRef> params = batch ? std::vector<LLVMTypeRef>{x.i64, x.i64, x.ptr} : std::vector<LLVMTypeRef>{x.ptr};
    fn = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.voidTy, params.data(), static_cast<unsigned>(params.size()), 0));
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    if (W == 16) {
      x.attr(fn, "min-legal-vector-width", "512");
      x.attr(fn, "prefer-vector-width", "512");
    }
    if (batch) {
      count = LLVMGetParam(fn, 0);
      stride = LLVMGetParam(fn, 1);
    }
    state = LLVMGetParam(fn, batch ? 2 : 0);
  }

  // <name>_dinit: everything zero, then the `initial` processes in source order.
  void emitInit() {
    LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
    LLVMBuildMemSet(b, state, LLVMConstInt(x.i8, 0, 0), x.ci64(L.stateBytes), 1);
    for (uint32_t p : L.initial) {
      process(p, nullptr);
      commit(nbaTargets({p}));
    }
    LLVMBuildRetVoid(b);
  }

  void emitEval() {
    LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(x.c, fn, "entry"), step = LLVMAppendBasicBlockInContext(x.c, fn, "step"),
                      done = LLVMAppendBasicBlockInContext(x.c, fn, "done");
    LLVMBasicBlockRef header = nullptr, latch = nullptr;
    LLVMPositionBuilderAtEnd(b, entry);
    LLVMValueRef zero64 = x.ci64(0);
    if (batch_) {   // for (i = 0; i < n; i += W) { one group of W instances }
      header = LLVMAppendBasicBlockInContext(x.c, fn, "group");
      latch = LLVMAppendBasicBlockInContext(x.c, fn, "next");
      LLVMBuildBr(b, header);
      LLVMPositionBuilderAtEnd(b, header);
      index = LLVMBuildPhi(b, x.i64, "i");
      LLVMAddIncoming(index, &zero64, &entry, 1);
      LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, index, count, ""), step, done);
    } else {
      LLVMBuildBr(b, step);
    }
    // One pass of the schedule; repeated while a clocked process ran.
    LLVMPositionBuilderAtEnd(b, step);
    LLVMValueRef pass = LLVMBuildPhi(b, x.i32, "pass");
    LLVMValueRef zero32 = x.ci32(0);
    LLVMBasicBlockRef from = batch_ ? header : entry;
    LLVMAddIncoming(pass, &zero32, &from, 1);
    changed_ = L.cyclic ? constMask(false) : nullptr;
    for (uint32_t p : L.comb) {
      process(p, nullptr);
      commit(nbaTargets({p}));   // `<=` in a combinational process takes effect when the process ends
    }
    LLVMValueRef combChanged = changed_;
    changed_ = nullptr;
    // Edge detection against the clock values remembered by the previous pass.
    std::vector<LLVMValueRef> current(L.numSignals, nullptr), trigger;
    LLVMValueRef any = constMask(false);
    for (uint32_t p : L.clocked) {
      LLVMValueRef t = constMask(false);
      for (const HEvent& e : m.processes[p].events) {
        uint32_t s = e.net.v;
        if (!current[s]) current[s] = loadBit(s);
        LLVMValueRef cur = current[s], prev = loadBit(L.prevSlot[s]), one = c32(1), edge;
        if (e.edge == Edge::Pos) edge = LLVMBuildAnd(b, cur, LLVMBuildXor(b, prev, one, ""), "");
        else if (e.edge == Edge::Neg) edge = LLVMBuildAnd(b, prev, LLVMBuildXor(b, cur, one, ""), "");
        else edge = LLVMBuildXor(b, cur, prev, "");
        t = LLVMBuildOr(b, t, truth(edge), "");
      }
      trigger.push_back(t);
      any = LLVMBuildOr(b, any, t, "");
    }
    for (size_t i = 0; i < L.clocked.size(); ++i) process(L.clocked[i], trigger[i]);
    commit(nbaTargets(L.clocked));
    for (uint32_t s = 0; s < L.numSignals; ++s)
      if (current[s]) storeBit(L.prevSlot[s], current[s]);
    LLVMValueRef again = anyLane(combChanged ? LLVMBuildOr(b, any, combChanged, "") : any);
    LLVMValueRef nextPass = LLVMBuildAdd(b, pass, x.ci32(1), "");
    LLVMAddIncoming(pass, &nextPass, &step, 1);
    // A design that never settles (an oscillating loop) stops after 100 passes.
    again = LLVMBuildAnd(b, again, LLVMBuildICmp(b, LLVMIntULT, nextPass, x.ci32(100), ""), "");
    LLVMBuildCondBr(b, again, step, batch_ ? latch : done);
    if (batch_) {
      LLVMPositionBuilderAtEnd(b, latch);
      LLVMValueRef next = LLVMBuildAdd(b, index, x.ci64(W), "");
      LLVMAddIncoming(index, &next, &latch, 1);
      LLVMBuildBr(b, header);
    }
    LLVMPositionBuilderAtEnd(b, done);
    LLVMBuildRetVoid(b);
  }

  LLVMValueRef fn = nullptr;

 private:
  // ---- lanes -------------------------------------------------------------------------------
  LLVMValueRef splat(LLVMValueRef scalar) const {
    if (W == 1) return scalar;
    std::array<LLVMValueRef, 16> e;
    e.fill(scalar);
    return LLVMConstVector(e.data(), W);
  }
  LLVMValueRef c32(uint64_t v) const { return splat(LLVMConstInt(x.i32, v, 0)); }
  LLVMValueRef constMask(bool v) const { return splat(LLVMConstInt(x.i1, v, 0)); }
  LLVMValueRef truth(LLVMValueRef v) { return LLVMBuildICmp(b, LLVMIntNE, v, c32(0), ""); }
  LLVMValueRef anyLane(LLVMValueRef mask) {   // does any instance of the group need another pass?
    if (W == 1) return mask;
    const char* name = "llvm.vector.reduce.or";
    LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(name, std::strlen(name)), &maskTy, 1);
    return LLVMBuildCall2(b, LLVMFunctionType(x.i1, &maskTy, 1, 0), f, &mask, 1, "");
  }

  // ---- state: byte `slot` of this instance (of this group of instances, in batch mode) ---------
  LLVMValueRef slotPtr(uint32_t slot) {
    LLVMValueRef at = x.ci64(slot);
    if (batch_) at = LLVMBuildAdd(b, LLVMBuildMul(b, at, stride, ""), index, "");   // struct of arrays: state[slot * stride + i]
    return LLVMBuildGEP2(b, x.i8, state, &at, 1, "");
  }
  LLVMValueRef loadBit(uint32_t slot) {
    LLVMValueRef v = LLVMBuildLoad2(b, byteTy, slotPtr(slot), "");
    LLVMSetAlignment(v, 1);
    return LLVMBuildZExt(b, v, laneTy, "");
  }
  void storeBit(uint32_t slot, LLVMValueRef value) { LLVMSetAlignment(LLVMBuildStore(b, LLVMBuildTrunc(b, value, byteTy, ""), slotPtr(slot)), 1); }

  // `=`: the signal changes now, in the instances where `mask` holds (null = all).
  void write(uint32_t signal, LLVMValueRef value, LLVMValueRef mask) {
    LLVMValueRef bit = LLVMBuildAnd(b, value, c32(1), "");
    if (mask || changed_) {
      LLVMValueRef old = loadBit(signal);
      if (mask) bit = LLVMBuildSelect(b, mask, bit, old, "");
      if (changed_) changed_ = LLVMBuildOr(b, changed_, LLVMBuildICmp(b, LLVMIntNE, bit, old, ""), "");
    }
    storeBit(signal, bit);
  }
  // `<=`: the value waits in a shadow slot until commit().
  void writeLater(uint32_t signal, LLVMValueRef value, LLVMValueRef mask) {
    LLVMValueRef bit = LLVMBuildAnd(b, value, c32(1), "");
    uint32_t shadow = L.nbaValue[signal], pending = L.nbaPending[signal];
    if (!mask) {
      storeBit(shadow, bit);
      storeBit(pending, c32(1));
      return;
    }
    storeBit(shadow, LLVMBuildSelect(b, mask, bit, loadBit(shadow), ""));
    storeBit(pending, LLVMBuildOr(b, loadBit(pending), LLVMBuildZExt(b, mask, laneTy, ""), ""));
  }
  std::vector<uint32_t> nbaTargets(const std::vector<uint32_t>& processes) const {
    std::vector<uint32_t> signals;
    for (uint32_t p : processes)
      for (const ir::Inst& in : m.processes[p].body.insts)
        if (static_cast<DOp>(in.op) == DOp::WriteNonBlocking && std::ranges::find(signals, in.a) == signals.end()) signals.push_back(in.a);
    return signals;
  }
  void commit(const std::vector<uint32_t>& signals) {
    for (uint32_t s : signals) {
      LLVMValueRef pending = truth(loadBit(L.nbaPending[s])), old = loadBit(s);
      LLVMValueRef value = LLVMBuildSelect(b, pending, loadBit(L.nbaValue[s]), old, "");
      if (changed_) changed_ = LLVMBuildOr(b, changed_, LLVMBuildICmp(b, LLVMIntNE, value, old, ""), "");
      storeBit(s, value);
      storeBit(L.nbaPending[s], c32(0));
    }
  }

  // One process, branch-free: every block gets the mask of the instances in which it
  // runs (`active` for the entry block; null = all), a phi becomes a select, and writes
  // are masked. EXTEND(dmir-op): LLVM IR for a new op.
  void process(uint32_t p, LLVMValueRef active) {
    const ir::Body& body = m.processes[p].body;
    std::vector<LLVMValueRef> val(body.insts.size(), nullptr), mask(body.blocks.size(), nullptr), cond(body.blocks.size(), nullptr);
    mask[0] = active;
    auto both = [&](LLVMValueRef a, LLVMValueRef c) { return !a ? c : !c ? a : LLVMBuildAnd(b, a, c, ""); };
    auto edge = [&](uint32_t from, uint32_t to) -> LLVMValueRef {
      const ir::Block& fb = body.blocks[from];
      const ir::Inst& term = body.insts[fb.first + fb.count - 1];
      if (term.op != ir::kOpCondBr) return mask[from];
      return both(mask[from], term.b == to ? cond[from] : LLVMBuildNot(b, cond[from], ""));
    };
    using Build = LLVMValueRef (*)(LLVMBuilderRef, LLVMValueRef, LLVMValueRef, const char*);
    for (uint32_t bi = 0; bi < body.blocks.size(); ++bi) {
      const ir::Block& blk = body.blocks[bi];
      LLVMValueRef first = nullptr;
      if (bi != 0) {
        if (blk.pred[0] == kNone32) {
          mask[bi] = constMask(false);   // unreachable
        } else {
          first = edge(blk.pred[0], bi);
          LLVMValueRef second = blk.pred[1] == kNone32 ? nullptr : edge(blk.pred[1], bi);
          mask[bi] = blk.pred[1] == kNone32 ? first : (first && second) ? LLVMBuildOr(b, first, second, "") : nullptr;
        }
      }
      for (uint32_t i = blk.first; i < blk.first + blk.count; ++i) {
        const ir::Inst& in = body.insts[i];
        auto arith = [&](Build build) { val[i] = build(b, val[in.a], val[in.b], ""); };
        auto compare = [&](LLVMIntPredicate pred) { val[i] = LLVMBuildZExt(b, LLVMBuildICmp(b, pred, val[in.a], val[in.b], ""), laneTy, ""); };
        // Division in 64 bits (so INT_MIN / -1 cannot trap); a zero divisor gives 0.
        auto divide = [&](Build build) {
          LLVMValueRef nonZero = truth(val[in.b]);
          LLVMValueRef den = LLVMBuildSExt(b, LLVMBuildSelect(b, nonZero, val[in.b], c32(1), ""), wideTy, "");
          LLVMValueRef q = LLVMBuildTrunc(b, build(b, LLVMBuildSExt(b, val[in.a], wideTy, ""), den, ""), laneTy, "");
          val[i] = LLVMBuildSelect(b, nonZero, q, c32(0), "");
        };
        switch (static_cast<DOp>(in.op)) {
          case DOp::Phi: val[i] = first ? LLVMBuildSelect(b, first, val[in.a], val[in.b], "") : val[in.a]; break;
          case DOp::Br:
          case DOp::Ret: break;
          case DOp::CondBr: cond[bi] = truth(val[in.a]); break;
          case DOp::Const: val[i] = c32(in.a); break;
          case DOp::ReadSig: val[i] = loadBit(in.a); break;
          case DOp::Neg: val[i] = LLVMBuildSub(b, c32(0), val[in.a], ""); break;
          case DOp::LogNot: val[i] = LLVMBuildZExt(b, LLVMBuildICmp(b, LLVMIntEQ, val[in.a], c32(0), ""), laneTy, ""); break;
          case DOp::BitNot: val[i] = LLVMBuildNot(b, val[in.a], ""); break;
          case DOp::Add: arith(LLVMBuildAdd); break;
          case DOp::Sub: arith(LLVMBuildSub); break;
          case DOp::Mul: arith(LLVMBuildMul); break;
          case DOp::Div: divide(LLVMBuildSDiv); break;
          case DOp::Mod: divide(LLVMBuildSRem); break;
          case DOp::CmpLt: compare(LLVMIntSLT); break;
          case DOp::CmpLe: compare(LLVMIntSLE); break;
          case DOp::CmpGt: compare(LLVMIntSGT); break;
          case DOp::CmpGe: compare(LLVMIntSGE); break;
          case DOp::CmpEq: compare(LLVMIntEQ); break;
          case DOp::CmpNe: compare(LLVMIntNE); break;
          case DOp::LogAnd: val[i] = LLVMBuildZExt(b, LLVMBuildAnd(b, truth(val[in.a]), truth(val[in.b]), ""), laneTy, ""); break;
          case DOp::LogOr: val[i] = LLVMBuildZExt(b, LLVMBuildOr(b, truth(val[in.a]), truth(val[in.b]), ""), laneTy, ""); break;
          case DOp::BitAnd: arith(LLVMBuildAnd); break;
          case DOp::BitOr: arith(LLVMBuildOr); break;
          case DOp::BitXor: arith(LLVMBuildXor); break;
          case DOp::Select: val[i] = LLVMBuildSelect(b, truth(val[in.a]), val[in.b], val[in.c], ""); break;
          case DOp::WriteBlocking: write(in.a, val[in.b], mask[bi]); break;
          case DOp::WriteNonBlocking: writeLater(in.a, val[in.b], mask[bi]); break;
          case DOp::Count_:
          case DOp::None_: break;
        }
      }
    }
  }

  Unit& x;
  LLVMBuilderRef b;
  const DmirModule& m;
  const DigitalLayout& L;
  bool batch_;
  unsigned W;
  LLVMTypeRef byteTy, laneTy, wideTy, maskTy;
  LLVMValueRef state = nullptr, count = nullptr, stride = nullptr, index = nullptr;
  LLVMValueRef changed_ = nullptr;   // while settling a combinational loop: did any signal change?
};

// vams_model_<name>: see runtime/vams_model.h. EXTEND(abi). Either part may be absent.
struct AnalogPart {
  const KernelPlan* k = nullptr;
  const Layout* L = nullptr;
  LLVMValueRef setup = nullptr, eval = nullptr, batch = nullptr;
};
struct DigitalPart {
  const DmirModule* m = nullptr;
  const DigitalLayout* L = nullptr;
  LLVMValueRef init = nullptr, eval = nullptr, batch = nullptr;
};
void emitDescriptor(Unit& x, const std::string& name, const StringInterner& strings, const AnalogPart& a, const DigitalPart& d) {
  LLVMValueRef null = LLVMConstNull(x.ptr);
  auto fnOrNull = [&](LLVMValueRef f) { return f ? f : null; };
  auto stringTable = [&](const std::vector<Symbol>& names, const char* label) -> LLVMValueRef {
    if (names.empty()) return null;
    std::vector<LLVMValueRef> e;
    for (Symbol s : names) e.push_back(x.cstring(strings.str(s)));
    return x.privateConstant(LLVMConstArray2(x.ptr, e.data(), e.size()), label);
  };
  LLVMValueRef defaults = null, contribs = null, signalFlags = null;
  if (a.k && !a.k->m.paramDefaults.empty()) {
    std::vector<LLVMValueRef> e;
    for (double v : a.k->m.paramDefaults) e.push_back(LLVMConstReal(x.f64, v));
    defaults = x.privateConstant(LLVMConstArray2(x.f64, e.data(), e.size()), ".defaults");
  }
  if (a.k && a.L->numContribs != 0) {
    std::array<LLVMTypeRef, 3> fields{x.i32, x.i32, x.i32};
    LLVMTypeRef contribTy = LLVMStructTypeInContext(x.c, fields.data(), 3, 0);
    std::vector<LLVMValueRef> e;
    for (const ir::Inst& in : a.k->m.body.insts) {
      AOp op = static_cast<AOp>(in.op);
      if (op != AOp::ContribFlow && op != AOp::ContribPotential) continue;
      std::array<LLVMValueRef, 3> v{x.ci32(op == AOp::ContribFlow), x.ci32(in.a), x.ci32(in.b)};   // kNone32 is -1: ground
      e.push_back(LLVMConstStructInContext(x.c, v.data(), 3, 0));
    }
    contribs = x.privateConstant(LLVMConstArray2(contribTy, e.data(), e.size()), ".contribs");
  }
  if (d.m && !d.m->signals.empty()) {
    std::vector<LLVMValueRef> e;
    for (size_t i = 0; i < d.m->signals.size(); ++i) {
      PortDir dir = d.m->dir[i];
      unsigned flags = (d.m->isReg[i] ? 1u : 0u) | ((dir == PortDir::Input || dir == PortDir::Inout) ? 2u : 0u) |
                       ((dir == PortDir::Output || dir == PortDir::Inout) ? 4u : 0u);   // VAMS_SIGNAL_*
      e.push_back(LLVMConstInt(x.i8, flags, 0));
    }
    signalFlags = x.privateConstant(LLVMConstArray2(x.i8, e.data(), e.size()), ".signal_flags");
  }
  static const std::vector<Symbol> kNoNames;
  std::array<LLVMValueRef, 25> fields{
      x.ci32(2),   // VAMS_ABI_VERSION
      x.ci32(x.target.vectorWidth),
      x.cstring(name),
      x.ci32(a.k ? a.L->numNets : 0),
      x.ci32(a.k ? a.k->m.params.size() : 0),
      x.ci32(a.k ? a.k->m.numStates : 0),
      x.ci32(a.k ? a.L->numContribs : 0),
      x.ci32(a.k ? a.L->numCache : 0),
      x.ci32(x.opt.freezeParams ? 1 : 0),
      stringTable(a.k ? a.k->m.nets : kNoNames, ".nets"),
      stringTable(a.k ? a.k->m.params : kNoNames, ".params"),
      defaults,
      contribs,
      fnOrNull(a.setup),
      fnOrNull(a.eval),
      fnOrNull(a.batch),
      x.ci32(d.m ? d.L->numSignals : 0),
      x.ci32(d.m ? d.L->stateBytes : 0),
      x.ci32(x.target.vectorWidth * 2),
      x.ci32(0),
      stringTable(d.m ? d.m->signals : kNoNames, ".signals"),
      signalFlags,
      fnOrNull(d.init),
      fnOrNull(d.eval),
      fnOrNull(d.batch)};
  LLVMValueRef init = LLVMConstStructInContext(x.c, fields.data(), static_cast<unsigned>(fields.size()), 0);
  LLVMValueRef g = LLVMAddGlobal(x.mod, LLVMTypeOf(init), ("vams_model_" + name).c_str());
  LLVMSetInitializer(g, init);
  LLVMSetGlobalConstant(g, 1);
}

// Verification, LLVM's optimisation pipeline, machine code.
ObjectCode finish(Unit& x, IrDump dump, bool wantObject) {
  ObjectCode out;
  auto print = [&] {
    char* text = LLVMPrintModuleToString(x.mod);
    out.ir = text;
    LLVMDisposeMessage(text);
  };
  LLVMCodeGenOptLevel level = x.opt.optLevel <= 0 ? LLVMCodeGenLevelNone : x.opt.optLevel == 1 ? LLVMCodeGenLevelLess
                              : x.opt.optLevel == 2 ? LLVMCodeGenLevelDefault : LLVMCodeGenLevelAggressive;
  LLVMTargetRef target = nullptr;
  char* message = nullptr;
  if (LLVMGetTargetFromTriple(x.target.triple.c_str(), &target, &message)) {
    out.error = "LLVM has no target for `" + x.target.triple + "`: " + takeMessage(message);
    return out;
  }
  LLVMTargetMachineRef tm = LLVMCreateTargetMachine(target, x.target.triple.c_str(), x.target.cpu.c_str(), x.target.features.c_str(), level,
                                                    LLVMRelocPIC, LLVMCodeModelDefault);
  LLVMTargetDataRef layout = LLVMCreateTargetDataLayout(tm);
  LLVMSetModuleDataLayout(x.mod, layout);
  LLVMDisposeTargetData(layout);
  if (dump == IrDump::Emitted) print();
  if (LLVMVerifyModule(x.mod, LLVMReturnStatusAction, &message)) {
    out.error = "the generated LLVM IR is invalid (a compiler bug): " + takeMessage(message);
    LLVMDisposeTargetMachine(tm);
    return out;
  }
  LLVMDisposeMessage(message);
  if (x.opt.optLevel > 0) {
    LLVMPassBuilderOptionsRef pbo = LLVMCreatePassBuilderOptions();
    std::string pipeline = std::format("default<O{}>", std::min(x.opt.optLevel, 3));
    if (LLVMErrorRef err = LLVMRunPasses(x.mod, pipeline.c_str(), tm, pbo)) {
      char* text = LLVMGetErrorMessage(err);
      out.error = std::string("LLVM optimisation failed: ") + text;
      LLVMDisposeErrorMessage(text);
    }
    LLVMDisposePassBuilderOptions(pbo);
  }
  if (dump == IrDump::Optimized) print();
  if (wantObject && out.error.empty()) {
    LLVMMemoryBufferRef buffer = nullptr;
    if (LLVMTargetMachineEmitToMemoryBuffer(tm, x.mod, LLVMObjectFile, &message, &buffer)) out.error = "LLVM code generation failed: " + takeMessage(message);
    else {
      out.object.assign(LLVMGetBufferStart(buffer), LLVMGetBufferSize(buffer));
      LLVMDisposeMemoryBuffer(buffer);
    }
  }
  LLVMDisposeTargetMachine(tm);
  return out;
}

}  // namespace

uint32_t contributionCount(const AmirModule& m) {
  uint32_t n = 0;
  for (const ir::Inst& i : m.body.insts) n += static_cast<AOp>(i.op) == AOp::ContribFlow || static_cast<AOp>(i.op) == AOp::ContribPotential;
  return n;
}

bool hasVectorMath(const TargetInfo& target, Builtin b, unsigned lanes) {
  if (b == Builtin::Min || b == Builtin::Max) return true;
  MathFn m = mathFn(b);
  if (m.intrinsic) return true;
  if (!m.libm || !target.libmvec) return false;
  return lanes == 2 || (lanes == 4 && target.avx2) || (lanes == 8 && target.avx512);
}

std::expected<TargetInfo, std::string> resolveTarget(const CodegenOptions& o) {
  initLlvm();
  TargetInfo t;
  t.triple = takeMessage(LLVMGetDefaultTargetTriple());
  unsigned major = 0, minor = 0, patch = 0;
  LLVMGetVersion(&major, &minor, &patch);
  t.llvmVersion = std::format("{}.{}.{}", major, minor, patch);
  if (o.cpu == "native") {
    t.cpu = takeMessage(LLVMGetHostCPUName());
    t.features = takeMessage(LLVMGetHostCPUFeatures());
    auto has = [&](std::string_view f) { return ("," + t.features + ",").find("," + std::string(f) + ",") != std::string::npos; };
    t.avx2 = has("+avx2");
    t.avx512 = has("+avx512f") && has("+avx512dq") && has("+avx512vl");
  } else {
    t.cpu = o.cpu;   // EXTEND(target): vector capabilities of other named CPUs
    t.avx512 = o.cpu == "x86-64-v4";
    t.avx2 = t.avx512 || o.cpu == "x86-64-v3";
  }
  LLVMTargetRef target = nullptr;
  char* message = nullptr;
  if (LLVMGetTargetFromTriple(t.triple.c_str(), &target, &message)) return std::unexpected("LLVM has no target for `" + t.triple + "`: " + takeMessage(message));
  unsigned widest = t.avx512 ? 8 : t.avx2 ? 4 : 2;
  t.vectorWidth = o.vectorWidth != 0 ? o.vectorWidth : widest;
  if (t.vectorWidth != 2 && t.vectorWidth != 4 && t.vectorWidth != 8) return std::unexpected(std::format("--vector-width must be 2, 4 or 8 (got {})", t.vectorWidth));
#if defined(__x86_64__) && defined(__GLIBC__)
  t.libmvec = o.vectorMath;   // glibc's vector math library
#endif
  return t;
}

KernelPlan prepareKernel(const AmirModule& m, const CodegenOptions& o, const TargetInfo& t) {
  KernelPlan k;
  k.m = m;
  DiagSink scratch(nullptr);
  PassContext ctx{scratch};
  if (o.freezeParams) freezeParams(k.m);
  runIfConvert(k.m, ctx);
  runSimplify(k.m, ctx);   // folds what if-conversion and frozen parameters exposed
  runDce(k.m, ctx);
  if (o.fastMath) {
    reciprocalDivisors(k.m);
    runDce(k.m, ctx);
  }
  if (auto ok = verifyAmir(k.m); !ok) {
    k.error = ok.error();
    return k;
  }
  k.bt = bindingTimes(k.m);
  PackOptions po;
  po.mode = o.pack;
  po.maxLanes = t.vectorWidth;
  po.vectorMath = [&t](Builtin b, unsigned lanes) { return hasVectorMath(t, b, lanes); };
  k.packs = planPacks(k.m, k.bt, po);
  if (auto ok = verifyPackPlan(k.m, k.packs); !ok) k.error = "pack plan: " + ok.error();
  return k;
}

ObjectCode compileModels(std::span<const ModelInput> models, const StringInterner& strings, const CodegenOptions& o, const TargetInfo& t,
                         IrDump dump, bool wantObject) {
  initLlvm();
  Unit x(o, t);
  for (const ModelInput& in : models) {
    std::string name(strings.str(in.name()));
    auto failed = [&](const std::string& why) { return ObjectCode{{}, {}, "module `" + name + "`: " + why, {}}; };
    auto unsupported = [&](const std::string& what) { return ObjectCode{{}, {}, {}, what + " (module `" + name + "`)"}; };
    AnalogPart analog;
    KernelPlan k;
    Layout L;
    if (in.analog) {
      if (std::string gap = amirKernelGap(*in.analog); !gap.empty()) return unsupported("code generation for " + gap);   // not implemented in the back end
      k = prepareKernel(*in.analog, o, t);
      if (!k.error.empty()) return failed(k.error);
      if (k.m.body.blocks.size() != 1) return unsupported("code generation for analog control flow that cannot be if-converted (loops)");
      L = makeLayout(k);
      KernelFn setup(x, k, L, Kernel::Setup, name + "_setup"), eval(x, k, L, Kernel::Eval, name + "_eval"), batch(x, k, L, Kernel::Batch, name + "_eval_batch");
      setup.emit();
      eval.emit();
      batch.emit();
      analog = AnalogPart{&k, &L, setup.fn, eval.fn, batch.fn};
    }
    DigitalPart digital;
    DigitalLayout D;
    if (in.digital) {
      D = makeDigitalLayout(*in.digital);
      if (!D.error.empty()) return unsupported(D.error);
      DigitalFn init(x, *in.digital, D, false, name + "_dinit"), eval(x, *in.digital, D, false, name + "_deval"), batch(x, *in.digital, D, true, name + "_deval_batch");
      init.emitInit();
      eval.emitEval();
      batch.emitEval();
      digital = DigitalPart{in.digital, &D, init.fn, eval.fn, batch.fn};
    }
    emitDescriptor(x, name, strings, analog, digital);
  }
  return finish(x, dump, wantObject);
}

ObjectCode compileRegistry(std::span<const std::string> names, const std::string& top, const CodegenOptions& o, const TargetInfo& t) {
  initLlvm();
  Unit x(o, t);
  std::vector<LLVMValueRef> e;
  LLVMValueRef topModel = nullptr;
  for (const std::string& name : names) {
    e.push_back(LLVMAddGlobal(x.mod, x.i8, ("vams_model_" + name).c_str()));   // defined in another unit
    if (name == top) topModel = e.back();
  }
  auto exported = [&](LLVMValueRef init, const char* name) {
    LLVMValueRef g = LLVMAddGlobal(x.mod, LLVMTypeOf(init), name);
    LLVMSetInitializer(g, init);
    LLVMSetGlobalConstant(g, 1);
  };
  exported(LLVMConstArray2(x.ptr, e.data(), e.size()), "vams_models");
  exported(x.ci32(e.size()), "vams_model_count");
  if (topModel) exported(topModel, "vams_top");
  return finish(x, IrDump::None, true);
}

}  // namespace vams
