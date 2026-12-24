// AMIR -> LLVM IR -> object code, in memory. See vams/backend/codegen.h for the shape of
// what is emitted and runtime/vams_model.h for the ABI.
//
// One emitter serves every kernel of a module. A value has `W` lanes: 1 in setup and
// eval, the target's vector width in eval_batch, where lane = instance. Every AMIR
// arithmetic op maps to an LLVM instruction that works on scalars and vectors alike, so
// the batch kernel is the scalar kernel with a different lane count. Inside the scalar
// eval kernel, the packs chosen by planPacks() are emitted as vector instructions.
// The node-form kernels (eval_nodes, eval_nodes_resist, eval_nodes_batch) are the same
// instruction stream with other outputs: residuals per node and a sparse Jacobian.
// The OSDI interface built on them is in osdi.cpp; what both files share, in llvm_unit.h.
#include <chrono>
#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <mutex>

#include "../../runtime/vams_device.h"
#include "llvm_unit.h"
#include "tangent_pack.h"
#include "reroll.h"

namespace vams {
namespace be {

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
    // $VAMSC_LLVM_ARGS: LLVM's own options, for looking into the back end
    // (VAMSC_LLVM_ARGS="-time-passes"). Not for normal use.
    if (const char* extra = std::getenv("VAMSC_LLVM_ARGS")) {
      static std::vector<std::string> words{"vamsc"};
      std::string w;
      for (const char* c = extra;; ++c) {
        if (*c == ' ' || *c == 0) {
          if (!w.empty()) words.push_back(w), w.clear();
          if (*c == 0) break;
        } else {
          w += *c;
        }
      }
      static std::vector<const char*> argv;
      for (const std::string& s : words) argv.push_back(s.c_str());
      LLVMParseCommandLineOptions(static_cast<int>(argv.size()), argv.data(), nullptr);
    }
  });
}

const char* mathIntrinsic(Builtin b) { return b == Builtin::Sqrt ? "llvm.sqrt" : b == Builtin::Abs ? "llvm.fabs" : nullptr; }

}  // namespace be

using namespace be;

namespace {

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
// Nodes and NodesResist are the node form (NodeForm in codegen.h): residuals per node and
// a sparse Jacobian instead of values per contribution and dense tables. ddt() reads as
// zero there and the quantity under it becomes the charge of the nodes it flows into.
// NodesBatch is to Nodes what Batch is to Eval: n instances, one per SIMD lane.
enum class Kernel : uint8_t { Setup, Eval, Batch, Nodes, NodesResist, NodesBatch, NodesResistBatch };

class KernelFn {
 public:
  // `lane` (Setup, Nodes, NodesResist): one instance of a struct of arrays, as CfgFn's: two more
  // parameters, the instance and the stride; an internal function (a GPU's thread calls it).
  // `part` (NodesBatch, NodesResistBatch): the kernel of a class of components (reroll.h): an
  // internal function that writes only the rows and entries that something is added to.
  KernelFn(Unit& unit, const KernelPlan& plan, const Layout& layout, Kernel kind, const std::string& name, bool lane = false, bool part = false)
      : x(unit), b(unit.b), k(plan), body(plan.m.body), L(layout), kind_(kind), W(kind == Kernel::Batch || kind == Kernel::NodesBatch || kind == Kernel::NodesResistBatch ? unit.target.vectorWidth : 1),
        part_(part) {
    num_.assign(body.insts.size(), nullptr);
    bool_.assign(body.insts.size(), nullptr);
    packVal_.assign(plan.packs.packs.size(), nullptr);
    onDemand_.assign(body.insts.size(), 0);
    std::vector<LLVMTypeRef> params;
    if (kind == Kernel::Setup) params = {x.ptr, x.f64, x.ptr};
    // The node kernels end with the instance state (prev, next) and return a status
    // (ABI 4); a planned kernel has no state and always returns 0.
    else if (kind == Kernel::Nodes) params = {x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
    else if (kind == Kernel::NodesBatch) params = {x.i64, x.i64, x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
    else if (kind == Kernel::NodesResistBatch) params = {x.i64, x.i64, x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
    else if (kind == Kernel::NodesResist) params = {x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
    else {
      if (kind == Kernel::Batch) params = {x.i64, x.i64};
      params.insert(params.end(), {x.ptr, x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr});
    }
    if (lane) params.insert(params.end(), {x.i64, x.i64});
    fn = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(nodeForm() ? x.i32 : x.voidTy, params.data(), static_cast<unsigned>(params.size()), 0));
    if (lane) {
      LLVMSetLinkage(fn, LLVMInternalLinkage);
      x.attr(fn, LLVMAttributeFunctionIndex, "alwaysinline");
      index = LLVMGetParam(fn, static_cast<unsigned>(params.size()) - 2);
      stride = LLVMGetParam(fn, static_cast<unsigned>(params.size()) - 1);
      soa_ = true;
    } else if (part) {
      LLVMSetLinkage(fn, LLVMInternalLinkage);
    } else {
      x.exported(fn);
    }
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
    } else if (nodeForm()) {
      if (batch()) {
        count = LLVMGetParam(fn, p++);
        stride = LLVMGetParam(fn, p++);
      }
      V = LLVMGetParam(fn, p++);
      P = LLVMGetParam(fn, p++);
      cache = LLVMGetParam(fn, p++);
      temperature = LLVMGetParam(fn, p++);
      abstime = LLVMGetParam(fn, p++);
      RES = LLVMGetParam(fn, p++);
      if (reactive()) CHG = LLVMGetParam(fn, p++);
      JR = LLVMGetParam(fn, p++);
      if (reactive()) JQ = LLVMGetParam(fn, p++);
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
    if (!batch()) {
      emitStraightLine();
      ret();
      return;
    }
    // for (i = 0; i < n; i += W) { one group of W instances }
    LLVMBasicBlockRef header = LLVMAppendBasicBlockInContext(x.c, fn, "group"), check = LLVMAppendBasicBlockInContext(x.c, fn, "check"),
                      loop = LLVMAppendBasicBlockInContext(x.c, fn, "kernel"), done = LLVMAppendBasicBlockInContext(x.c, fn, "done");
    LLVMBuildBr(b, header);
    LLVMPositionBuilderAtEnd(b, header);
    index = LLVMBuildPhi(b, x.i64, "i");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, index, count, ""), check, done);
    LLVMPositionBuilderAtEnd(b, loop);
    emitStraightLine();
    LLVMValueRef next = LLVMBuildAdd(b, index, x.ci64(W), "");
    LLVMValueRef zero = x.ci64(0);
    LLVMAddIncoming(index, &zero, &entry, 1);
    LLVMAddIncoming(index, &next, &loop, 1);
    LLVMBuildBr(b, header);
    if (part_) {   // its arrays are a tile of the first-level cache's size
      LLVMPositionBuilderAtEnd(b, check);
      LLVMBuildBr(b, loop);
    } else {
      prefetchColumns(x, fn, index, stride, {check, loop, count, index, stride, [&](unsigned p) { return LLVMGetParam(fn, p); }});
    }
    LLVMPositionBuilderAtEnd(b, done);
    ret();
  }

 private:
  void ret() {
    if (nodeForm()) LLVMBuildRet(b, x.ci32(0));
    else LLVMBuildRetVoid(b);
  }
  // ---- memory: element k of an array (of this instance group, in batch mode) -----------------
  LLVMValueRef slot(LLVMValueRef base, uint64_t element) {
    LLVMValueRef at = x.ci64(element);
    if (batch() || soa_) at = LLVMBuildAdd(b, LLVMBuildMul(b, at, stride, ""), index, "");   // struct of arrays: X[k * stride + i]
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
    uint32_t pack = packed() ? k.packs.packOf[id] : kNone32;
    if (pack != kNone32 && packVal_[pack]) return num_[id] = LLVMBuildExtractElement(b, packVal_[pack], x.ci32(k.packs.laneOf[id]), "");
    // A compile-time value that is not a literal: something the simplifier left alone on
    // purpose (a division or a remainder by a constant zero, and what is computed from
    // it). No kernel schedules it (setup takes Param/Temp values, eval Bias values), so
    // it is emitted where it is first needed; its operands are compile-time values too.
    // LLVM folds it, with IEEE results (inf, NaN) like the interpreter's.
    if (k.bt[id] == BindingTime::Const && (kAmirOps[in.op].flags & ir::Pure) && !onDemand_[id]) {
      onDemand_[id] = 1;   // guards against a cycle in a malformed body
      inst(id);
      if (num_[id]) return num_[id];
      if (bool_[id]) return num_[id] = LLVMBuildUIToFP(b, bool_[id], x.vec(W), "");
    }
    ice("codegen: an AMIR value is used before it was emitted");
  }
  LLVMValueRef cond(uint32_t id) {
    if (bool_[id]) return bool_[id];
    if (!num_[id]) num(id);   // may be a comparison emitted on demand (see num)
    if (bool_[id]) return bool_[id];
    return bool_[id] = x.fp(LLVMBuildFCmp(b, LLVMRealUNE, num(id), x.constF(0.0, W), ""));   // C's `x != 0.0`
  }
  LLVMValueRef intrinsic(const char* name, LLVMValueRef v) {
    LLVMTypeRef ty = x.vec(W);
    LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(name, std::strlen(name)), &ty, 1);
    return x.fp(LLVMBuildCall2(b, LLVMFunctionType(ty, &ty, 1, 0), f, &v, 1, ""));
  }
  // wrapInt32 (base/int_semantics.h) lane by lane: the low 32 bits of an integral value
  // as a signed number; not finite or beyond 64 bits: 0.
  LLVMValueRef wrap32(LLVMValueRef v) {
    LLVMTypeRef i64 = W == 1 ? x.i64 : LLVMVectorType(x.i64, W), i32 = W == 1 ? x.i32 : LLVMVectorType(x.i32, W);
    LLVMValueRef zero = x.constF(0.0, W);
    LLVMValueRef fits = LLVMBuildFCmp(b, LLVMRealOLT, intrinsic("llvm.fabs", v), x.constF(9.2e18, W), "");
    LLVMValueRef w = LLVMBuildSIToFP(b, LLVMBuildTrunc(b, LLVMBuildFPToSI(b, LLVMBuildSelect(b, fits, v, zero, ""), i64, ""), i32, ""), x.vec(W), "");
    return LLVMBuildSelect(b, fits, w, zero, "");
  }
  void accumulate(std::vector<LLVMValueRef>& sums, size_t at, LLVMValueRef v) { sums[at] = sums[at] ? x.fp(LLVMBuildFAdd(b, sums[at], v, "")) : v; }
  bool nodeForm() const { return kind_ == Kernel::Nodes || kind_ == Kernel::NodesResist || kind_ == Kernel::NodesBatch || kind_ == Kernel::NodesResistBatch; }
  bool reactive() const { return kind_ != Kernel::NodesResist && kind_ != Kernel::NodesResistBatch; }                     // also computes charges and dQ/dV
  bool batch() const { return kind_ == Kernel::Batch || kind_ == Kernel::NodesBatch || kind_ == Kernel::NodesResistBatch; }
  bool packed() const { return !batch() && kind_ != Kernel::Setup; }   // kernels that use the pack plan (one instance per call)

  // ---- node form ------------------------------------------------------------------------------
  // `I(pos, neg) <+ v`: +v into the row of pos, -v into the row of neg (ground has no row).
  void stamp(std::vector<LLVMValueRef>& sums, size_t at, LLVMValueRef v, bool negative) {
    if (!sums[at]) sums[at] = negative ? x.fp(LLVMBuildFNeg(b, v, "")) : v;
    else sums[at] = x.fp((negative ? LLVMBuildFSub : LLVMBuildFAdd)(b, sums[at], v, ""));
  }
  // The charge of a value: the Q of  value = R + d/dt(Q)  (R is what the instruction
  // itself computes in a node kernel, where ddt reads as zero). Null when the value has
  // no ddt in it. Mirrors the classification in planNodeForm (ir/codegen_prep.cpp).
  LLVMValueRef charge(uint32_t id) {
    if (k.nodes.ddt[id] != NodeForm::Ddt::Linear) return nullptr;
    if (chg_[id]) return chg_[id];
    const ir::Inst& in = body.insts[id];
    LLVMValueRef q = nullptr;
    switch (static_cast<AOp>(in.op)) {
      case AOp::Ddt: q = num(in.a); break;
      case AOp::Neg: q = x.fp(LLVMBuildFNeg(b, charge(in.a), "")); break;
      case AOp::Add:
      case AOp::Sub: {
        LLVMValueRef qa = charge(in.a), qb = charge(in.b);
        bool sub = static_cast<AOp>(in.op) == AOp::Sub;
        if (qa && qb) q = x.fp((sub ? LLVMBuildFSub : LLVMBuildFAdd)(b, qa, qb, ""));
        else if (qa) q = qa;
        else q = sub ? x.fp(LLVMBuildFNeg(b, qb, "")) : qb;
        break;
      }
      case AOp::Mul: {   // the other factor does not depend on the bias: c * ddt(q) = ddt(c * q)
        bool first = k.nodes.ddt[in.a] == NodeForm::Ddt::Linear;
        LLVMValueRef qa = charge(first ? in.a : in.b), factor = num(first ? in.b : in.a);
        q = first ? x.fp(LLVMBuildFMul(b, qa, factor, "")) : x.fp(LLVMBuildFMul(b, factor, qa, ""));
        break;
      }
      case AOp::Div: {
        LLVMValueRef qa = charge(in.a);
        q = x.fp(LLVMBuildFDiv(b, qa, num(in.b), ""));
        break;
      }
      case AOp::Select: {   // a conditional contribution carries the charge of the branch taken
        LLVMValueRef qb = charge(in.b), qc = charge(in.c), zero = x.constF(0.0, W);
        q = LLVMBuildSelect(b, cond(in.a), qb ? qb : zero, qc ? qc : zero, "");
        break;
      }
      default: ice("codegen: no charge rule for an op that planNodeForm classified as linear in ddt");
    }
    return chg_[id] = q;
  }
  void contributeToNodes(const ir::Inst& in) {
    LLVMValueRef v = num(in.c), q = reactive() ? charge(in.c) : nullptr;
    if (LLVMIsNull(v)) v = nullptr;   // a pure charge (`I(a, b) <+ ddt(q)`): nothing resistive to add
    for (int side = 0; side < 2; ++side) {
      uint32_t node = side == 0 ? in.a : in.b;
      if (node == kNone32) continue;
      if (v) stamp(sumC_, node, v, side == 1);
      if (q) stamp(sumQ_, node, q, side == 1);
    }
  }
  void stampJacobian(const ir::Inst& in, std::vector<LLVMValueRef>& sums) {
    const ir::Inst& contrib = body.insts[in.a];
    LLVMValueRef v = num(in.c);
    for (int side = 0; side < 2; ++side) {
      uint32_t row = side == 0 ? contrib.a : contrib.b;
      if (row == kNone32) continue;
      uint32_t entry = k.nodes.entry(row, in.b);
      if (entry == kNone32) ice("codegen: a Jacobian instruction has no entry in the node form");
      stamp(sums, entry, v, side == 1);
    }
  }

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
        if (nodeForm()) {   // the resistive part; the quantity goes to the nodes as a charge (charge())
          num_[id] = x.constF(0.0, W);
          return;
        }
        store(num(in.a), Q, in.b);
        num_[id] = load(DDT, in.b);
        return;
      case AOp::Neg:
        num_[id] = x.fp(LLVMBuildFNeg(b, num(in.a), ""));
        if (in.type == Type::Integer) num_[id] = wrap32(num_[id]);   // 32-bit two's complement (evalArith)
        return;
      case AOp::LogNot: bool_[id] = x.fp(LLVMBuildFCmp(b, LLVMRealOEQ, num(in.a), x.constF(0.0, W), "")); return;
      case AOp::BitNot: num_[id] = LLVMBuildSIToFP(b, LLVMBuildNot(b, LLVMBuildFPToSI(b, num(in.a), intTy, ""), ""), x.vec(W), ""); return;
      case AOp::IntToReal: num_[id] = num(in.a); return;
      case AOp::RealToInt: {   // rounded; an integer saturates to 32 bits, NaN is 0 (realToInt32)
        LLVMValueRef r = intrinsic("llvm.round", num(in.a));
        if (in.type == Type::Integer) {
          r = LLVMBuildSelect(b, LLVMBuildFCmp(b, LLVMRealUNO, r, r, ""), x.constF(0.0, W), r, "");
          r = LLVMBuildSelect(b, LLVMBuildFCmp(b, LLVMRealOLT, r, x.constF(-2147483648.0, W), ""), x.constF(-2147483648.0, W), r, "");
          r = LLVMBuildSelect(b, LLVMBuildFCmp(b, LLVMRealOGT, r, x.constF(2147483647.0, W), ""), x.constF(2147483647.0, W), r, "");
        }
        num_[id] = r;
        return;
      }
      case AOp::Add:
        arith(LLVMBuildFAdd);
        if (in.type == Type::Integer) num_[id] = wrap32(num_[id]);
        return;
      case AOp::Sub:
        arith(LLVMBuildFSub);
        if (in.type == Type::Integer) num_[id] = wrap32(num_[id]);
        return;
      case AOp::Mul:
        if (in.type == Type::Integer) {   // the 64-bit product's low 32 bits
          LLVMTypeRef i32 = W == 1 ? x.i32 : LLVMVectorType(x.i32, W);
          LLVMValueRef p = LLVMBuildMul(b, LLVMBuildFPToSI(b, num(in.a), intTy, ""), LLVMBuildFPToSI(b, num(in.b), intTy, ""), "");
          num_[id] = LLVMBuildSIToFP(b, LLVMBuildTrunc(b, p, i32, ""), x.vec(W), "");
          return;
        }
        arith(LLVMBuildFMul);
        return;
      case AOp::Div:
        arith(LLVMBuildFDiv);
        if (in.type == Type::Integer)   // by 0: 0
          num_[id] = LLVMBuildSelect(b, LLVMBuildFCmp(b, LLVMRealOEQ, num(in.b), x.constF(0.0, W), ""), x.constF(0.0, W), wrap32(intrinsic("llvm.trunc", num_[id])), "");
        return;
      case AOp::Mod: num_[id] = callMath(x, "fmod", num(in.a), num(in.b), W); return;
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
      case AOp::Call:
        num_[id] = x.callMath(static_cast<Builtin>(in.a), num(in.b), in.c == kNone32 ? nullptr : num(in.c), W);
        if (in.type == Type::Integer) num_[id] = wrap32(intrinsic("llvm.trunc", num_[id]));
        return;
      case AOp::ContribFlow:
      case AOp::ContribPotential:
        if (nodeForm()) contributeToNodes(in);
        else accumulate(sumC_, L.ordinal[id], num(in.c));
        return;
      case AOp::JacResist:
        if (nodeForm()) stampJacobian(in, sumJR_);
        else accumulate(sumJR_, size_t(L.ordinal[in.a]) * L.numNets + in.b, num(in.c));
        return;
      case AOp::JacReact:
        if (nodeForm() && reactive()) stampJacobian(in, sumJQ_);
        else if (!nodeForm()) accumulate(sumJQ_, size_t(L.ordinal[in.a]) * L.numNets + in.b, num(in.c));
        return;
      // Interpreter-only ops: compileModels refuses a module that has one (amirKernelGap).
      case AOp::FlowUnknown:
      case AOp::FlowProbe:
      case AOp::ContribKeyed:
      case AOp::FlowProbeKeyed:
      case AOp::ContribIndirect:
      case AOp::CallN:
      case AOp::CallOp:
      case AOp::Load:
      case AOp::Store:
      case AOp::Arg:
      case AOp::SysTask:
      case AOp::ParamIn:      // set-up code only (AmirModule::setup)
      case AOp::ParamSet:
      case AOp::ParamCheck:
      case AOp::Shl:       // Type::Long (analog3): refused by amirKernelGap
      case AOp::LShr:
      case AOp::AShr:
      case AOp::Cvt:
      case AOp::Bitcast: ice("codegen: an AMIR op that is not implemented in the back end");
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
    if (nodeForm()) {
      emitNodeForm();
      return;
    }
    sumC_.assign(L.numContribs, nullptr);
    sumJR_.assign(size_t(L.numContribs) * L.numNets, nullptr);
    sumJQ_.assign(size_t(L.numContribs) * L.numNets, nullptr);
    emitBiasValues(nullptr);
    for (uint32_t i = 0; i < n; ++i)
      if (!pure(i)) inst(i);
    LLVMValueRef zero = x.constF(0.0, W);
    for (uint32_t i = 0; i < L.numContribs; ++i) store(sumC_[i] ? sumC_[i] : zero, C, i);
    for (size_t i = 0; i < sumJR_.size(); ++i) {
      store(sumJR_[i] ? sumJR_[i] : zero, JR, i);
      store(sumJQ_[i] ? sumJQ_[i] : zero, JQ, i);
    }
  }

  static constexpr size_t kPackSpacing = 200;
  // The per-iteration values, in an order in which every operand precedes its user.
  // `live`: emit only these (null = all).
  void emitBiasValues(const std::vector<uint8_t>* live) {
    const uint32_t n = static_cast<uint32_t>(body.insts.size());
    std::vector<uint32_t> order;
    for (uint32_t i = 0; i < n; ++i)
      if ((kAmirOps[body.insts[i].op].flags & ir::Pure) && k.bt[i] == BindingTime::Bias && (!live || (*live)[i])) order.push_back(i);
    // Packs join instructions from different places, so a kernel with packs is emitted level by level:
    // every operand is on a lower level than its user, whatever was packed. That order keeps values
    // alive for long, and the kernel spills: it pays with a pack for every 200 instructions or so
    // (a quarter to a third faster), and costs a tenth to a fifth where there are fewer. A slice of
    // the body has the packs all of whose values it has.
    std::vector<uint8_t> use(k.packs.packs.size(), 0);
    if (packed()) {
      size_t whole = 0;
      for (size_t p = 0; p < use.size(); ++p) {
        const PackPlan::Pack& pk = k.packs.packs[p];
        use[p] = std::ranges::all_of(std::span(&k.packs.members[pk.first], pk.lanes), [&](uint32_t i) { return (!live || (*live)[i]) && (!tangents_.lanes || tangents_.scalar[i]); });
        whole += use[p];
      }
      if (x.opt.pack != PackMode::All && whole * kPackSpacing < order.size()) use.assign(use.size(), 0), whole = 0;
      if (whole != 0) std::ranges::stable_sort(order, {}, [&](uint32_t i) { return k.packs.depth[i]; });
    }
    const std::vector<std::vector<uint32_t>> ready = vectorsAfter(order);
    if (!ready.empty())
      for (uint32_t v : ready[0]) tangentNode(v);
    for (size_t at = 0; at < order.size(); ++at) {
      const uint32_t i = order[at], p = packed() ? k.packs.packOf[i] : kNone32;
      if (tangents_.lanes && !tangents_.scalar[i]) {}   // only vectors have it
      else if (p == kNone32 || !use[p]) inst(i);
      else if (!packVal_[p]) pack(p);
      if (!ready.empty())
        for (uint32_t v : ready[at + 1]) tangentNode(v);
    }
  }

  // ---- vectors along the tangents (tangent_pack.h) ------------------------------------------------
  // The vector operations to emit after each instruction of `order` (index 0: before the first).
  std::vector<std::vector<uint32_t>> vectorsAfter(const std::vector<uint32_t>& order) {
    if (!tangents_.lanes) return {};
    std::vector<std::vector<uint32_t>> ready(order.size() + 1);
    std::vector<uint32_t> position(body.insts.size(), 0), after(tangents_.nodes.size(), 0);
    for (size_t at = 0; at < order.size(); ++at) position[order[at]] = static_cast<uint32_t>(at + 1);
    for (size_t n = 0; n < tangents_.nodes.size(); ++n) {
      const TangentPlan::Node& node = tangents_.nodes[n];
      for (unsigned l = 0; l < tangents_.lanes; ++l)
        if (node.lane[l] < position.size()) after[n] = std::max(after[n], position[node.lane[l]]);
      if (node.kind == TangentPlan::Kind::Blend) after[n] = std::max(after[node.a], after[node.b]);
      if (node.kind != TangentPlan::Kind::Op) continue;   // put together where it is first used
      if (node.cond != TangentPlan::kHole) after[n] = std::max(after[n], position[node.cond]);
      for (uint32_t operand : {node.a, node.b})
        if (operand != TangentPlan::kHole) after[n] = std::max(after[n], after[operand]);
      ready[after[n]].push_back(static_cast<uint32_t>(n));
    }
    return ready;
  }
  LLVMValueRef laneNumber(uint32_t v) {
    switch (v) {
      case TangentPlan::kOne: return LLVMConstReal(x.f64, 1.0);
      case TangentPlan::kMinusOne: return LLVMConstReal(x.f64, -1.0);
      case TangentPlan::kMinusZero: return LLVMConstReal(x.f64, -0.0);
      case TangentPlan::kHole: return LLVMConstReal(x.f64, 0.0);
      default: return num(v);
    }
  }
  LLVMValueRef tangentNode(uint32_t n) {
    if (tangentVal_[n]) return tangentVal_[n];
    const TangentPlan::Node& node = tangents_.nodes[n];
    const unsigned lanes = tangents_.lanes;
    LLVMValueRef r = nullptr;
    if (node.kind == TangentPlan::Kind::Op) {
      LLVMValueRef a = tangentNode(node.a), c = node.b == TangentPlan::kHole ? nullptr : tangentNode(node.b);
      switch (node.op) {   // keep in step with Planner::vectorOp
        case AOp::Add: r = x.fp(LLVMBuildFAdd(b, a, c, "")); break;
        case AOp::Sub: r = x.fp(LLVMBuildFSub(b, a, c, "")); break;
        case AOp::Mul: r = x.fp(LLVMBuildFMul(b, a, c, "")); break;
        case AOp::Div: r = x.fp(LLVMBuildFDiv(b, a, c, "")); break;
        case AOp::Neg: r = x.fp(LLVMBuildFNeg(b, a, "")); break;
        case AOp::Select: r = LLVMBuildSelect(b, cond(node.cond), a, c, ""); break;
        default: ice("codegen: this op cannot be a vector along the tangents");
      }
      return tangentVal_[n] = r;
    }
    if (node.kind == TangentPlan::Kind::Blend) {
      const TangentPlan::Node& rest = tangents_.nodes[node.b];
      r = tangentNode(node.a);
      if (rest.kind == TangentPlan::Kind::Gather) {   // its values straight into the vector; its constants together
        std::array<LLVMValueRef, 8> with{}, from{};
        bool constants = false;
        auto fixed = [&](uint32_t v) { return v >= TangentPlan::kMinusZero || static_cast<AOp>(body.insts[v].op) == AOp::Const; };
        for (unsigned l = 0; l < lanes; ++l) {
          const bool in = (node.mask >> l & 1) && fixed(node.lane[l]);
          with[l] = in ? laneNumber(node.lane[l]) : LLVMConstReal(x.f64, 0.0);
          from[l] = x.ci32(in ? lanes + l : l);
          constants = constants || in;
        }
        if (constants) r = LLVMBuildShuffleVector(b, r, LLVMConstVector(with.data(), lanes), LLVMConstVector(from.data(), lanes), "");
        for (unsigned l = 0; l < lanes; ++l)
          if ((node.mask >> l & 1) && !fixed(node.lane[l])) r = LLVMBuildInsertElement(b, r, num(node.lane[l]), x.ci32(l), "");
        return tangentVal_[n] = r;
      }
      std::array<LLVMValueRef, 8> from{};
      for (unsigned l = 0; l < lanes; ++l) from[l] = x.ci32(node.mask >> l & 1 ? lanes + l : l);
      return tangentVal_[n] = LLVMBuildShuffleVector(b, r, tangentNode(node.b), LLVMConstVector(from.data(), lanes), "");
    }
    std::array<LLVMValueRef, 8> e{};
    uint32_t single = TangentPlan::kHole;
    bool one = true;
    for (unsigned l = 0; l < lanes; ++l) {
      const uint32_t v = node.lane[l];
      const bool constant = v >= TangentPlan::kMinusZero || static_cast<AOp>(body.insts[v].op) == AOp::Const;
      e[l] = constant ? laneNumber(v) : nullptr;
      if (constant) continue;
      one = one && (single == TangentPlan::kHole || single == v);
      single = v;
    }
    if (single == TangentPlan::kHole) return tangentVal_[n] = LLVMConstVector(e.data(), lanes);
    if (one) {   // one value, beside constants or alone
      r = x.splat(num(single), lanes);
      std::array<LLVMValueRef, 8> from{}, rest{};
      bool mixed = false;
      for (unsigned l = 0; l < lanes; ++l) {
        const bool constant = e[l] && node.lane[l] != TangentPlan::kHole;
        rest[l] = constant ? e[l] : LLVMConstReal(x.f64, 0.0);
        from[l] = x.ci32(constant ? lanes + l : l);
        mixed = mixed || constant;
      }
      if (mixed) r = LLVMBuildShuffleVector(b, r, LLVMConstVector(rest.data(), lanes), LLVMConstVector(from.data(), lanes), "");
      return tangentVal_[n] = r;
    }
    std::array<LLVMValueRef, 8> base{};
    for (unsigned l = 0; l < lanes; ++l) base[l] = e[l] ? e[l] : LLVMConstReal(x.f64, 0.0);
    r = LLVMConstVector(base.data(), lanes);
    for (unsigned l = 0; l < lanes; ++l)
      if (!e[l]) r = LLVMBuildInsertElement(b, r, num(node.lane[l]), x.ci32(l), "");
    return tangentVal_[n] = r;
  }
  // The rows of dI/dV and dQ/dV as `stamp` adds them up, a vector at a time: a lane that only one side has
  // is that side's (v + -0, v - 0 and -0 - v change no bit), and to the entries, neighbours together.
  struct RowSum {
    LLVMValueRef sum = nullptr;
    uint8_t present = 0;
  };
  LLVMValueRef filled(LLVMValueRef v, uint8_t missing, double with) {
    if (!missing) return v;
    const unsigned lanes = tangents_.lanes;
    std::array<LLVMValueRef, 8> from{}, rest{};
    for (unsigned l = 0; l < lanes; ++l) rest[l] = LLVMConstReal(x.f64, with), from[l] = x.ci32(missing >> l & 1 ? lanes + l : l);
    return LLVMBuildShuffleVector(b, v, LLVMConstVector(rest.data(), lanes), LLVMConstVector(from.data(), lanes), "");
  }
  void tangentRows() {
    const NodeForm& nf = k.nodes;
    std::array<std::vector<RowSum>, 2> sums;
    for (auto& s : sums) s.assign(size_t(L.numNets) * tangents_.groups, {});
    for (const TangentPlan::Row& r : tangents_.rows) {
      const ir::Inst& contrib = body.insts[r.contribution];
      LLVMValueRef v = tangentNode(r.node);
      for (int side = 0; side < 2; ++side) {
        const uint32_t row = side == 0 ? contrib.a : contrib.b;
        if (row == kNone32) continue;
        RowSum& s = sums[r.react][size_t(row) * tangents_.groups + r.group];
        const uint8_t only = s.present & static_cast<uint8_t>(~r.present), fresh = r.present & static_cast<uint8_t>(~s.present);
        if (!s.sum) s.sum = side ? x.fp(LLVMBuildFNeg(b, v, "")) : v;
        else s.sum = x.fp((side ? LLVMBuildFSub : LLVMBuildFAdd)(b, filled(s.sum, fresh, -0.0), filled(v, only, side ? 0.0 : -0.0), ""));
        s.present |= r.present;
      }
    }
    const unsigned lanes = tangents_.lanes;
    for (int react = 0; react < (reactive() ? 2 : 1); ++react) {
      LLVMValueRef to = react ? JQ : JR;
      auto wanted = [&](uint32_t e) { return react ? nf.entries[e].react : nf.entries[e].resist; };
      for (uint32_t e = 0, n; e < nf.entries.size(); e += n) {
        n = 1;
        if (!wanted(e)) continue;
        const uint32_t row = nf.entries[e].row, at = tangents_.place[nf.entries[e].col];
        const RowSum* s = at == TangentPlan::kHole ? nullptr : &sums[react][size_t(row) * tangents_.groups + at / lanes];
        if (!s || !s->sum) {
          store(x.constF(0.0, 1), to, e);
          continue;
        }
        while (n < lanes && e + n < nf.entries.size() && nf.entries[e + n].row == row && wanted(e + n) && tangents_.place[nf.entries[e + n].col] != TangentPlan::kHole &&
               tangents_.place[nf.entries[e + n].col] / lanes == at / lanes)
          ++n;
        n = std::bit_floor(n);
        std::array<LLVMValueRef, 8> from{};
        for (uint32_t j = 0; j < n; ++j) {
          const uint32_t l = tangents_.place[nf.entries[e + j].col] % lanes;
          from[j] = x.ci32(s->present >> l & 1 ? l : lanes);   // nothing contributes: 0
        }
        if (n == 1) store((s->present >> (at % lanes) & 1) ? LLVMBuildExtractElement(b, s->sum, x.ci32(at % lanes), "") : x.constF(0.0, 1), to, e);
        else store(LLVMBuildShuffleVector(b, s->sum, LLVMConstNull(x.vec(lanes)), LLVMConstVector(from.data(), n), ""), to, e);
      }
    }
  }

  // Nodes, NodesBatch: RES[net], CHG[net] for every net; JR[k] for every entry with a
  // resistive part, JQ[k] for every entry with a reactive part (other elements are not touched).
  // NodesResist: RES and JR only, and only the values those need (a slice of the body:
  // what feeds a charge or a reactive derivative alone is not computed).
  void emitNodeForm() {
    const uint32_t n = static_cast<uint32_t>(body.insts.size());
    const NodeForm& nf = k.nodes;
    chg_.assign(n, nullptr);
    sumC_.assign(L.numNets, nullptr);   // here: the resistive residual per node
    sumQ_.assign(L.numNets, nullptr);
    sumJR_.assign(nf.entries.size(), nullptr);
    sumJQ_.assign(nf.entries.size(), nullptr);
    std::vector<uint8_t> live;
    if (!reactive()) {   // mark what the resistive roots reach, last to first
      live.assign(n, 0);
      for (uint32_t i = n; i-- > 0;) {
        const ir::Inst& in = body.insts[i];
        const ir::OpInfo& oi = kAmirOps[in.op];
        AOp op = static_cast<AOp>(in.op);
        if (op == AOp::ContribFlow || op == AOp::JacResist) live[in.c] = 1;
        if (!(oi.flags & ir::Pure) || !live[i] || op == AOp::Ddt) continue;   // ddt reads as zero: its operand is not needed
        auto use = [&](ir::Operand kind, uint32_t v) {
          if ((kind == ir::Operand::V || kind == ir::Operand::O) && v != kNone32) live[v] = 1;
        };
        use(oi.a, in.a);
        use(oi.b, in.b);
        use(oi.c, in.c);
      }
    }
    static const bool vectors = !(std::getenv("VAMSC_TANGENT_LANES") && std::getenv("VAMSC_TANGENT_LANES")[0] == '0');   // measurement switch
    if (packed() && !soa_ && !part_ && vectors && x.opt.pack != PackMode::Off && !x.opt.fastMath) tangents_ = planTangents(k, x.target.vectorWidth, reactive());
    tangentVal_.assign(tangents_.nodes.size(), nullptr);
    emitBiasValues(reactive() ? nullptr : &live);
    for (uint32_t i = 0; i < n; ++i) {
      const AOp op = static_cast<AOp>(body.insts[i].op);
      if (tangents_.lanes && (op == AOp::JacResist || op == AOp::JacReact)) continue;
      if (!(kAmirOps[body.insts[i].op].flags & ir::Pure)) inst(i);
    }
    if (tangents_.lanes) tangentRows();
    if (part_) {
      for (uint32_t i = 0; i < L.numNets; ++i) {
        if (sumC_[i]) store(sumC_[i], RES, i);
        if (sumQ_[i]) store(sumQ_[i], CHG, i);
      }
      for (uint32_t e = 0; e < nf.entries.size(); ++e) {
        if (sumJR_[e]) store(sumJR_[e], JR, e);
        if (sumJQ_[e]) store(sumJQ_[e], JQ, e);
      }
      return;
    }
    LLVMValueRef zero = x.constF(0.0, W);
    for (uint32_t i = 0; i < L.numNets; ++i) {
      store(sumC_[i] ? sumC_[i] : zero, RES, i);
      if (reactive()) store(sumQ_[i] ? sumQ_[i] : zero, CHG, i);
    }
    for (uint32_t e = 0; e < nf.entries.size() && !tangents_.lanes; ++e) {
      if (nf.entries[e].resist) store(sumJR_[e] ? sumJR_[e] : zero, JR, e);
      if (reactive() && nf.entries[e].react) store(sumJQ_[e] ? sumJQ_[e] : zero, JQ, e);
    }
  }

  Unit& x;
  LLVMBuilderRef b;
  const KernelPlan& k;
  const ir::Body& body;
  const Layout& L;
  Kernel kind_;
  unsigned W;
  std::vector<LLVMValueRef> num_, bool_, packVal_, sumC_, sumQ_, sumJR_, sumJQ_, chg_;
  std::vector<uint8_t> onDemand_;
  TangentPlan tangents_;                    // node form, one instance: the derivatives in vectors, or an empty plan
  std::vector<LLVMValueRef> tangentVal_;
  LLVMValueRef V = nullptr, P = nullptr, cache = nullptr, DDT = nullptr, temperature = nullptr, abstime = nullptr, Q = nullptr, C = nullptr,
               JR = nullptr, JQ = nullptr, RES = nullptr, CHG = nullptr, count = nullptr, stride = nullptr, index = nullptr;
  bool soa_ = false;   // one instance (`index`) of a struct of arrays
  bool part_ = false;

 public:
  LLVMValueRef fn = nullptr;
  bool hasCurrent(uint32_t net) const { return sumC_[net] != nullptr; }   // after emit(), node form: is anything added to the row
  bool hasCharge(uint32_t net) const { return sumQ_[net] != nullptr; }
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
    x.exported(fn);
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
struct ParamInfo {
  double lo = 0, hi = 0;
  uint32_t flags = 0;   // VAMS_PARAM_*
};
ParamInfo paramInfo_(const HModule* h, uint32_t i) {
  ParamInfo p;
  if (!h || i >= h->params.size()) return p;
  const HParam& hp = h->params[i];
  if (hp.type == Type::Integer) p.flags |= VAMS_PARAM_INTEGER;
  if (hp.type == Type::Long) p.flags |= VAMS_PARAM_LONG;
  if (hp.type == Type::String) p.flags |= VAMS_PARAM_STRING;
  if (hp.range.present && !hp.range.loExpr.valid() && !hp.range.hiExpr.valid()) {   // else the set-up checks it
    p.flags |= 2u | (hp.range.loInclusive ? 4u : 0u) | (hp.range.hiInclusive ? 8u : 0u);
    p.lo = hp.range.lo;
    p.hi = hp.range.hi;
  }
  return p;
}
struct AnalogPart {
  const KernelPlan* k = nullptr;
  const Layout* L = nullptr;
  LLVMValueRef setup = nullptr, eval = nullptr, batch = nullptr, nodes = nullptr, nodesResist = nullptr, nodesBatch = nullptr;
  const HModule* hir = nullptr;
  const AmirModule* source = nullptr;   // the module as lowered: names, counts, defaults
  const NodeTable* nodeTable = nullptr; // the node form, from the plan or from the CFG kernels; null without one
  LLVMValueRef point = nullptr, smallSignal = nullptr;   // eval_point, eval_small_signal
  LLVMValueRef noise = nullptr;                          // eval_noise (with noisePlan), or null
  NoisePlan noisePlan;
  uint32_t pointState = 0;
  bool needsEnv = false;   // the CFG kernels call the run-time library
  std::string pointMissing, nodesMissing;   // why there is no eval_point / no node form
  const std::vector<double>* abstol = nullptr;   // per net and flow (ModelInput)
  const std::vector<double>* nodeset = nullptr;
  const ModelInput* input = nullptr;            // the published tables (ABI 13)
  LLVMValueRef paramSetup = nullptr;            // <m>_param_setup, or null
  uint32_t cache = 0;                           // without k: what setup computes, for control-flow kernels
  LLVMValueRef setupEnv = nullptr;              // setup with a vams_env, or null
};
struct DigitalPart {
  const DmirModule* m = nullptr;
  const DigitalLayout* L = nullptr;
  LLVMValueRef init = nullptr, eval = nullptr, batch = nullptr;
};
LLVMValueRef emitDescriptor(Unit& x, const std::string& name, const StringInterner& strings, const AnalogPart& a, const DigitalPart& d, vams_dev_layout* devOut,
                            LLVMValueRef eventModel = nullptr) {
  LLVMValueRef null = LLVMConstNull(x.ptr);
  auto fnOrNull = [&](LLVMValueRef f) { return f ? f : null; };
  auto stringTable = [&](const std::vector<Symbol>& names, const char* label) -> LLVMValueRef {
    if (names.empty()) return null;
    std::vector<LLVMValueRef> e;
    for (Symbol s : names) e.push_back(x.cstring(strings.str(s)));
    return x.privateConstant(LLVMConstArray2(x.ptr, e.data(), e.size()), label);
  };
  // The names, counts and defaults come from the module as lowered (`am`): a module that
  // only has the point form has no kernel plan. The contributions are listed in the
  // order of the plan's body when there is one (the order of C[]).
  const AmirModule* am = a.source;
  const uint32_t numNets = am ? static_cast<uint32_t>(am->nets.size()) : 0, numContribs = a.k ? a.L->numContribs : am ? contributionCount(*am) : 0;
  LLVMValueRef defaults = null, contribs = null, signalFlags = null;
  if (am && !am->paramDefaults.empty()) {
    std::vector<LLVMValueRef> e;
    for (double v : am->paramDefaults) e.push_back(LLVMConstReal(x.f64, v));
    defaults = x.privateConstant(LLVMConstArray2(x.f64, e.data(), e.size()), ".defaults");
  }
  if (numContribs != 0) {
    std::array<LLVMTypeRef, 3> fields{x.i32, x.i32, x.i32};
    LLVMTypeRef contribTy = LLVMStructTypeInContext(x.c, fields.data(), 3, 0);
    std::vector<LLVMValueRef> e;
    for (const ir::Inst& in : (a.k ? a.k->m : *am).body.insts) {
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
  // Node form: which nets are ports, the Jacobian pattern, parameter types and ranges.
  LLVMValueRef nodeFlags = null, entries = null, paramInfo = null, missing = null, nodeNames = null, flows = null, pointMissing = null, stateInit = null;
  uint32_t terminals = 0, nodeFormFlags = 0, numEntries = 0, numNodes = numNets, numFlows = 0, numImplicit = 0, numState = 0;
  if (am) {
    terminals = portCount(a.hir, numNets);
    const NodeTable* t = a.nodeTable;
    if (t) {
      numNodes = t->size();
      numFlows = t->flows;
      numImplicit = t->implicit;
      numState = t->state;
    } else {
      missing = x.cstring(a.nodesMissing);
      numFlows = static_cast<uint32_t>(am->flows.size());   // the point form's unknowns: nets, then the flows
      numNodes = numNets + numFlows;
    }
    if (numNodes != 0) {
      std::vector<LLVMValueRef> e, names;
      for (uint32_t i = 0; i < numNodes; ++i) {
        uint32_t flags = i < terminals ? 1u : 0u;   // VAMS_NODE_*
        if (t) flags |= (t->resist[i] ? 2u : 0u) | (t->react[i] ? 4u : 0u) | (i >= t->nets && i < t->nets + t->flows ? 8u : 0u) | (i >= t->nets + t->flows ? 16u : 0u);
        e.push_back(LLVMConstInt(x.i8, flags, 0));
        names.push_back(x.cstring(t ? std::string(t->names[i]) : i < numNets ? std::string(strings.str(am->nets[i])) : "flow" + std::to_string(i - numNets)));
      }
      nodeFlags = x.privateConstant(LLVMConstArray2(x.i8, e.data(), e.size()), ".node_flags");
      nodeNames = x.privateConstant(LLVMConstArray2(x.ptr, names.data(), names.size()), ".node_names");
    }
    if (t && !t->entries.empty()) {
      std::array<LLVMTypeRef, 3> fields{x.i32, x.i32, x.i32};
      LLVMTypeRef entryTy = LLVMStructTypeInContext(x.c, fields.data(), 3, 0);
      std::vector<LLVMValueRef> e;
      for (const NodeForm::Entry& en : t->entries) {
        uint32_t flags = (en.resist ? 1u : 0u) | (en.react ? 2u : 0u) | (en.resist ? uint32_t(idx(en.resistTime)) << 4 : 0u) | (en.react ? uint32_t(idx(en.reactTime)) << 6 : 0u);   // VAMS_JAC_*
        std::array<LLVMValueRef, 3> v{x.ci32(en.row), x.ci32(en.col), x.ci32(flags)};
        e.push_back(LLVMConstStructInContext(x.c, v.data(), 3, 0));
      }
      entries = x.privateConstant(LLVMConstArray2(entryTy, e.data(), e.size()), ".jac_entries");
      numEntries = static_cast<uint32_t>(t->entries.size());
    }
    if (t) nodeFormFlags = (t->constResist ? 1u : 0u) | (t->constReact ? 2u : 0u) | (t->general && !t->lanes ? 4u : 0u);   // VAMS_NODES_*
    const std::vector<AmirModule::FlowBranch>& flowBranches = t ? t->flowBranches : am->flows;
    if (!flowBranches.empty()) {
      std::array<LLVMTypeRef, 3> fields{x.i32, x.i32, x.i32};
      LLVMTypeRef flowTy = LLVMStructTypeInContext(x.c, fields.data(), 3, 0);
      std::vector<LLVMValueRef> e;
      for (const AmirModule::FlowBranch& f : flowBranches) {
        std::array<LLVMValueRef, 3> v{x.ci32(f.pos), x.ci32(f.neg), x.ci32(f.probeOnly ? 1u : 0u)};   // kNone32 is -1: ground; VAMS_FLOW_PROBE_ONLY
        e.push_back(LLVMConstStructInContext(x.c, v.data(), 3, 0));
      }
      flows = x.privateConstant(LLVMConstArray2(flowTy, e.data(), e.size()), ".flows");
    }
    if (!am->params.empty()) {
      std::array<LLVMTypeRef, 4> fields{x.f64, x.f64, x.i32, x.i32};
      LLVMTypeRef infoTy = LLVMStructTypeInContext(x.c, fields.data(), 4, 0);
      std::vector<LLVMValueRef> e;
      // A parameter whose value shaped the module at compile time (an array bound) and that the
      // code does not read: a card may not change it.
      std::vector<uint8_t> read(am->params.size(), 0);
      for (const ir::Inst& in : am->body.insts)
        if (static_cast<AOp>(in.op) == AOp::Param && in.a < read.size()) read[in.a] = 1;
      if (a.paramSetup)   // another parameter's default reads it: the set-up code follows a change
        for (const ir::Inst& in : am->setup[0].body.insts)
          if (static_cast<AOp>(in.op) == AOp::Param && in.a < read.size()) read[in.a] = 1;
      for (uint32_t i = 0; i < am->params.size(); ++i) {
        ParamInfo pi = paramInfo_(a.hir, i);
        if (!read[i] && (!a.hir || i >= a.hir->params.size() || a.hir->params[i].compileTime)) pi.flags |= VAMS_PARAM_SHAPE;
        std::array<LLVMValueRef, 4> v{LLVMConstReal(x.f64, pi.lo), LLVMConstReal(x.f64, pi.hi), x.ci32(pi.flags), x.ci32(0)};
        e.push_back(LLVMConstStructInContext(x.c, v.data(), 4, 0));
      }
      paramInfo = x.privateConstant(LLVMConstArray2(infoTy, e.data(), e.size()), ".param_info");
    }
    if (!a.point && !a.pointMissing.empty()) pointMissing = x.cstring(a.pointMissing);
    // The state after a reset: the memory variables' initial values, then the lengths of
    // the string variables (cfg_kernel.cpp: a string cell holds a pointer's bits, its
    // length is a cell after the memory), then the point form's own cells, zero. A string
    // cell's initial value is the address of a constant: the table is a struct of doubles
    // and pointers, 8 bytes each, that a host reads as doubles.
    {
      const uint32_t cells = am->memoryCells(), lengths = stringCells(*am);
      std::vector<LLVMValueRef> e(std::max<uint32_t>(std::max<uint32_t>(a.pointState, numState), cells + lengths), LLVMConstReal(x.f64, 0.0));
      bool anyInit = false, anyPointer = false;
      uint32_t len = cells;
      for (const AmirModule::MemoryVar& mv : am->memory) {
        for (size_t k = 0; k < mv.init.size() && k < mv.count; ++k) {
          double v = mv.init[k];
          if (mv.type != Type::String) {
            if (v != 0.0 || std::signbit(v)) e[mv.first + k] = LLVMConstReal(x.f64, v), anyInit = true;
            continue;
          }
          size_t text = static_cast<size_t>(v);
          if (text >= am->strings.size() || am->strings[text].empty()) continue;
          e[mv.first + k] = x.cstring(am->strings[text]);
          e[len + k] = LLVMConstReal(x.f64, static_cast<double>(am->strings[text].size()));
          anyInit = anyPointer = true;
        }
        if (mv.type == Type::String) len += mv.count;
      }
      if (anyInit) {
        if (!anyPointer) {
          stateInit = x.privateConstant(LLVMConstArray2(x.f64, e.data(), e.size()), ".state_init");
        } else {
          LLVMValueRef init = LLVMConstStructInContext(x.c, e.data(), static_cast<unsigned>(e.size()), 1);   // packed: 8-byte elements, no padding
          stateInit = x.privateConstant(init, ".state_init");
          LLVMSetAlignment(stateInit, 8);
        }
      }
    }
  }
  // ABI 5: the device contract's tables (runtime/vams_model.h).
  LLVMValueRef abstolTable = null, nodesetTable = null, chargeSites = null, limits = null, collapsible = null, noise = null, ac = null, opvars = null, textDefaults = null;
  uint32_t numChargeSites = 0, numLimits = 0, numCollapsible = 0, numNoise = 0, numAc = 0, numOpvars = 0, contractFlags = 0, numAcDyn = 0, numAcDynSites = 0;
  LLVMValueRef acDyn = null;
  if (am) {
    const NodeTable* t = a.nodeTable;
    auto node = [](uint32_t n) { return n == kNone32 ? VAMS_GROUND : n; };
    auto i32s = [&](std::initializer_list<LLVMValueRef> v) {
      std::vector<LLVMValueRef> f(v);
      return LLVMConstStructInContext(x.c, f.data(), static_cast<unsigned>(f.size()), 0);
    };
    auto array = [&](std::vector<LLVMValueRef>& e, const char* label) { return e.empty() ? null : x.privateConstant(LLVMConstArray2(LLVMTypeOf(e[0]), e.data(), e.size()), label); };
    if (numNodes != 0) {
      std::vector<LLVMValueRef> tol, set;
      for (uint32_t i = 0; i < numNodes; ++i) {
        bool flow = t && i >= t->nets && i < t->nets + t->flows, implicit = t && i >= t->nets + t->flows;
        double v = a.abstol && i < a.abstol->size() && !implicit ? (*a.abstol)[i] : implicit ? 0.0 : flow ? 1e-12 : 1e-6;
        double n = a.nodeset && i < a.nodeset->size() && !implicit ? (*a.nodeset)[i] : std::nan("");
        tol.push_back(LLVMConstReal(x.f64, v));
        set.push_back(LLVMConstReal(x.f64, n));
      }
      abstolTable = array(tol, ".node_abstol");
      nodesetTable = array(set, ".node_nodeset");
    }
    if (t) {
      std::vector<LLVMValueRef> e;
      for (uint32_t i = 0; i < t->size(); ++i)
        if (t->react[i]) e.push_back(i32s({x.ci32(i), x.ci32(1), x.ci32(VAMS_SITE_LTE), x.ci32(0)}));
      numChargeSites = static_cast<uint32_t>(e.size());
      chargeSites = array(e, ".charge_sites");
      e.clear();
      for (const NodeTable::Limit& l : t->limits) e.push_back(i32s({x.cstring(l.function), x.ci32(l.kind), x.ci32(l.nargs)}));
      numLimits = static_cast<uint32_t>(e.size());
      limits = array(e, ".limits");
      e.clear();
      for (const NodeTable::Collapsible& c : t->collapsible) e.push_back(i32s({x.ci32(c.node), x.ci32(node(c.into)), x.ci32(c.flow), x.ci32(c.direct ? VAMS_COLLAPSE_FLOW : 0)}));
      numCollapsible = static_cast<uint32_t>(e.size());
      collapsible = array(e, ".collapsible");
      e.clear();
      for (const NodeTable::Source& n : t->noise) e.push_back(i32s({x.cstring(n.name), x.ci32(node(n.pos)), x.ci32(node(n.neg)), x.ci32(n.kind), x.ci32(n.site)}));
      numNoise = static_cast<uint32_t>(e.size());
      noise = array(e, ".noise");
      e.clear();
      for (const NodeTable::Source& n : t->ac) e.push_back(i32s({x.cstring(n.name), x.ci32(node(n.pos)), x.ci32(node(n.neg))}));
      numAc = static_cast<uint32_t>(e.size());
      ac = array(e, ".ac");
      e.clear();
      for (const NodeTable::Dyn& dy : t->dyn) e.push_back(i32s({x.ci32(dy.row), x.ci32(dy.col), x.ci32(dy.site), x.ci32(0)}));
      numAcDyn = static_cast<uint32_t>(e.size());
      numAcDynSites = t->dynSites;
      acDyn = array(e, ".ac_dyn");
      if ((!t->general || t->lanes) && !a.needsEnv) contractFlags |= VAMS_FLAG_BATCH_OK;
    }
    // Op-vars: the variables the compiled model keeps in its state (scalar numbers); see the notes.
    if (t) {
      std::vector<LLVMValueRef> e;
      for (const Opvars::Var& v : opvarsOf(*am, *t).vars) {
        const AmirModule::MemoryVar& mv = *v.memory;
        auto text = [&](Symbol s) { return x.cstring(s.valid() ? strings.str(s) : std::string_view()); };
        e.push_back(i32s({x.cstring(strings.str(mv.name)), text(v.desc), text(v.units), x.ci32(mv.first), x.ci32(mv.type == Type::Integer ? VAMS_PARAM_INTEGER : 0u)}));
      }
      numOpvars = static_cast<uint32_t>(e.size());
      opvars = array(e, ".opvars");
    }
    if (a.hir) {
      std::vector<LLVMValueRef> e;
      bool any = false;
      for (uint32_t i = 0; i < am->params.size(); ++i) {
        const HParam* hp = i < a.hir->params.size() ? &a.hir->params[i] : nullptr;
        bool text = hp && hp->type == Type::String && hp->value.type == Type::String;
        e.push_back(text ? x.cstring(strings.str(hp->value.s)) : null);
        any = any || text;
      }
      if (any) textDefaults = array(e, ".param_text_defaults");
    }
    for (const ir::Inst& in : am->body.insts) {
      AOp op = static_cast<AOp>(in.op);
      Builtin bi = static_cast<Builtin>(in.a);
      if ((op == AOp::CallN || op == AOp::CallOp) && (bi == Builtin::Simparam || bi == Builtin::SimparamStr)) contractFlags |= VAMS_FLAG_SIMPARAM;
      if ((op == AOp::SysQuery || op == AOp::CallN) && (bi == Builtin::Temperature || bi == Builtin::Vt)) contractFlags |= VAMS_FLAG_TEMPERATURE;
      if (op == AOp::CallN && bi == Builtin::Mfactor) contractFlags |= VAMS_FLAG_MFACTOR;
    }
  }
  vams_dev_counts counts{};
  counts.params = am ? static_cast<uint32_t>(am->params.size()) : 0;
  counts.cache = a.k ? a.L->numCache : a.cache;
  counts.state = numState;
  counts.limits = numLimits;
  counts.nodes = numNodes;
  counts.entries = numEntries;
  counts.noise = numNoise;
  counts.ac = numAc;
  counts.flows = numFlows;
  counts.collapsible = numCollapsible;
  // (a `ddt` has a state slot, but nothing of its history is kept in this form)
  const uint32_t opSites = am && a.needsEnv && (x.opt.emit != EmitKind::Osdi || cfgEnvUse(*am, x.opt.skipSysTasks).ops) ? am->numStates : 0;
  counts.op_sites = opSites;
  counts.terminals = terminals;
  counts.ac_dyn = numAcDyn;
  counts.ac_dyn_sites = numAcDynSites;
  counts.simparams = am && a.needsEnv ? static_cast<uint32_t>(cfgSimparams(*am).size()) : 0;
  if (x.opt.emit == EmitKind::Osdi && am)   // thousands of instances in memory of a simulator that never frees one (vams_device.h)
    counts.share = VAMS_DEV_SHARE | (!a.nodeTable || a.nodeTable->readsRow ? VAMS_DEV_SHARE_ROW : 0u) | (cfgEnvUse(*am, x.opt.skipSysTasks).ctx ? 0u : VAMS_DEV_NO_CTX) |
                   (a.nodeTable && a.nodeTable->observed ? VAMS_DEV_OBSERVED : 0u) | (a.nodeTable && !a.nodeTable->reactPlace.empty() ? VAMS_DEV_DENSE_REACT : 0u);
  counts.card_cache = a.nodeTable ? a.nodeTable->cardCache : 0;
  const vams_dev_layout devLayout = vams_dev_layout_of(&counts);
  if (devOut) *devOut = devLayout;
  LLVMValueRef contract = LLVMGetNamedGlobal(x.mod, "vams_dev_contract");
  if (!contract) {
    contract = LLVMAddGlobal(x.mod, x.i8, "vams_dev_contract");   // runtime/vams_device.c (libvamsdev.a)
    LLVMSetVisibility(contract, LLVMHiddenVisibility);
  }

  static const std::vector<Symbol> kNoNames;
  std::vector<LLVMValueRef> fields{
      x.ci32(VAMS_ABI_VERSION),
      x.ci32(x.target.vectorWidth),
      x.cstring(name),
      x.ci32(numNets),
      x.ci32(am ? am->params.size() : 0),
      x.ci32(am ? am->numStates : 0),
      x.ci32(numContribs),
      x.ci32(a.k ? a.L->numCache : a.cache),
      x.ci32((x.opt.freezeParams ? 1u : 0u) | (a.needsEnv ? 2u : 0u) | contractFlags),   // VAMS_FLAG_*
      stringTable(am ? am->nets : kNoNames, ".nets"),
      stringTable(am ? am->params : kNoNames, ".params"),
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
      fnOrNull(d.batch),
      x.ci32(terminals),
      x.ci32(numEntries),
      x.ci32(nodeFormFlags),
      x.ci32(0),
      nodeFlags,
      entries,
      paramInfo,
      missing,
      fnOrNull(a.nodes),
      fnOrNull(a.nodesResist),
      fnOrNull(a.nodesBatch),
      x.ci32(numNodes),
      x.ci32(numFlows),
      x.ci32(numImplicit),
      x.ci32(numState),
      nodeNames,
      flows,
      x.ci32(a.point ? a.pointState : 0),
      x.ci32(opSites),
      pointMissing,
      fnOrNull(a.point),
      stateInit,
      // ABI 5
      x.cstring(VAMS_CONTRACT_VERSION),
      am ? contract : null,
      x.ci32(devLayout.card_size),
      x.ci32(devLayout.inst_size),
      x.ci32(numChargeSites),
      x.ci32(numLimits),
      x.ci32(numCollapsible),
      x.ci32(numNoise),
      x.ci32(numAc),
      x.ci32(numOpvars),
      abstolTable,
      nodesetTable,
      chargeSites,
      limits,
      collapsible,
      noise,
      ac,
      opvars,
      null,   // param_desc: no attributes from the front end yet
      null,   // param_units
      textDefaults,
      fnOrNull(a.paramSetup),
      x.ci32(numAcDyn),
      x.ci32(numAcDynSites),
      acDyn,
      // ABI 6
      eventModel ? eventModel : null,
      // ABI 10
      fnOrNull(a.smallSignal)};
  {   // ABI 11: the noise generators (cfgNoisePlan) and eval_noise
    const NoisePlan& np = a.noisePlan;
    auto record = [&](std::initializer_list<LLVMValueRef> v) {
      std::vector<LLVMValueRef> f(v);
      return LLVMConstStructInContext(x.c, f.data(), static_cast<unsigned>(f.size()), 0);
    };
    std::vector<LLVMValueRef> gens, sites;
    if (a.noise) {
      for (const NoisePlan::Gen& g : np.gens) gens.push_back(record({x.cstring(g.row), x.cstring(g.col), x.ci32(g.key), x.ci32(g.source)}));
      for (const NoisePlan::Site& st : np.sites) {
        std::vector<LLVMValueRef> bytes;
        for (uint8_t v : st.isString) bytes.push_back(LLVMConstInt(x.i8, v, 0));
        LLVMValueRef kinds = bytes.empty() ? null : x.privateConstant(LLVMConstArray2(x.i8, bytes.data(), bytes.size()), ".noise_cell_string");
        sites.push_back(record({x.ci32(st.kind), x.ci32(st.firstCell), x.ci32(static_cast<uint32_t>(st.isString.size())), x.ci32(0), kinds}));
      }
    }
    auto table = [&](std::vector<LLVMValueRef>& e, const char* label) { return e.empty() ? null : x.privateConstant(LLVMConstArray2(LLVMTypeOf(e[0]), e.data(), e.size()), label); };
    fields.push_back(x.ci32(a.noise ? static_cast<uint32_t>(np.gens.size()) : 0));
    fields.push_back(x.ci32(a.noise ? static_cast<uint32_t>(np.keys.size()) : 0));
    fields.push_back(x.ci32(a.noise ? static_cast<uint32_t>(np.sites.size()) : 0));
    fields.push_back(x.ci32(a.noise ? np.cells : 0));
    fields.push_back(table(gens, ".noise_gens"));
    fields.push_back(table(sites, ".noise_sites"));
    fields.push_back(fnOrNull(a.noise));
  }
  {   // ABI 13: ddt$k's tolerances and the desc/units rows
    std::vector<LLVMValueRef> tol, meta;
    if (a.input && am) {
      for (double v : a.input->ddtAbstol) tol.push_back(LLVMConstReal(x.f64, v));
      for (const ModelInput::Meta& r : a.input->meta) {
        meta.push_back(x.cstring(r.kind));
        meta.push_back(x.cstring(r.name));
        meta.push_back(r.hasDesc ? x.cstring(r.desc) : LLVMConstNull(x.ptr));
        meta.push_back(r.hasUnits ? x.cstring(r.units) : LLVMConstNull(x.ptr));
      }
    }
    fields.push_back(x.ci32(static_cast<uint32_t>(tol.size())));
    fields.push_back(x.ci32(static_cast<uint32_t>(meta.size() / 4)));
    fields.push_back(tol.empty() ? LLVMConstNull(x.ptr) : x.privateConstant(LLVMConstArray2(x.f64, tol.data(), tol.size()), ".ddt_abstol"));
    fields.push_back(meta.empty() ? LLVMConstNull(x.ptr) : x.privateConstant(LLVMConstArray2(x.ptr, meta.data(), meta.size()), ".meta"));
  }
  {   // ABI 14: the GPU images are objects of their own (compileGpuBlob); here, their addresses
    std::vector<LLVMValueRef> images;
    LLVMValueRef why = LLVMConstNull(x.ptr);
    if (am && !x.opt.gpu.empty()) {
      const std::vector<GpuGap> gaps = gpuGaps(*am, x.opt, strings);
      if (!gaps.empty()) why = x.cstring(gpuGapText(gaps));
      else
        for (size_t k = 0; k < x.opt.gpu.size(); ++k) {
          LLVMValueRef image = LLVMAddGlobal(x.mod, x.i8, gpuImageSymbol(name, k).c_str());
          LLVMSetVisibility(image, LLVMHiddenVisibility);
          images.push_back(image);
        }
    }
    std::vector<LLVMValueRef> simparams;   // ABI 15
    if (am && (!images.empty() || a.needsEnv))
      for (const std::string& s : cfgSimparams(*am)) simparams.push_back(x.cstring(s));
    fields.push_back(x.ci32(static_cast<uint32_t>(images.size())));
    fields.push_back(x.ci32(static_cast<uint32_t>(simparams.size())));
    fields.push_back(images.empty() ? LLVMConstNull(x.ptr) : x.privateConstant(LLVMConstArray2(x.ptr, images.data(), images.size()), ".gpu_images"));
    fields.push_back(why);
    fields.push_back(simparams.empty() ? LLVMConstNull(x.ptr) : x.privateConstant(LLVMConstArray2(x.ptr, simparams.data(), simparams.size()), ".simparams"));
  }
  {   // ABI 16: the layout of cards and instances, all of uint32_t
    std::array<uint32_t, sizeof(vams_dev_layout) / sizeof(uint32_t)> words;
    std::memcpy(words.data(), &devLayout, sizeof devLayout);
    std::vector<LLVMValueRef> e;
    for (uint32_t w : words) e.push_back(x.ci32(w));
    fields.push_back(x.privateConstant(LLVMConstArray2(x.i32, e.data(), e.size()), ".dev_layout"));
    fields.push_back(fnOrNull(a.setupEnv));
  }
  LLVMValueRef init = LLVMConstStructInContext(x.c, fields.data(), static_cast<unsigned>(fields.size()), 0);
  LLVMValueRef g = LLVMAddGlobal(x.mod, LLVMTypeOf(init), ("vams_model_" + name).c_str());
  LLVMSetInitializer(g, init);
  LLVMSetGlobalConstant(g, 1);
  x.exported(g);
  return g;
}

}  // namespace

bool hasContributions(const AmirModule& m) {
  return std::ranges::any_of(m.body.insts, [](const ir::Inst& i) {
    const AOp op = static_cast<AOp>(i.op);
    return op == AOp::ContribFlow || op == AOp::ContribPotential || op == AOp::ContribKeyed || op == AOp::ContribIndirect;
  });
}
uint32_t contributionCount(const AmirModule& m) {
  uint32_t n = 0;
  for (const ir::Inst& i : m.body.insts) n += static_cast<AOp>(i.op) == AOp::ContribFlow || static_cast<AOp>(i.op) == AOp::ContribPotential;
  return n;
}

bool hasVectorMath(const TargetInfo& target, Builtin b, unsigned lanes) {
  if (b == Builtin::Min || b == Builtin::Max || mathIntrinsic(b)) return true;
  return !mathName(b).empty() && target.fma && (lanes == 2 || (lanes == 4 && target.avx2) || (lanes == 8 && target.avx512));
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
    t.fma = has("+fma");
  } else {
    t.cpu = o.cpu;   // EXTEND(target): vector capabilities of other named CPUs
    t.avx512 = o.cpu == "x86-64-v4";
    t.avx2 = t.fma = t.avx512 || o.cpu == "x86-64-v3";
  }
  if (t.triple.starts_with("aarch64") || t.triple.starts_with("arm64")) t.fma = true;
  LLVMTargetRef target = nullptr;
  char* message = nullptr;
  if (LLVMGetTargetFromTriple(t.triple.c_str(), &target, &message)) return std::unexpected("LLVM has no target for `" + t.triple + "`: " + takeMessage(message));
  unsigned widest = t.avx512 ? 8 : t.avx2 ? 4 : 2;
  t.vectorWidth = o.vectorWidth != 0 ? o.vectorWidth : widest;
  if (t.vectorWidth != 2 && t.vectorWidth != 4 && t.vectorWidth != 8) return std::unexpected(std::format("--vector-width must be 2, 4 or 8 (got {})", t.vectorWidth));
  return t;
}

KernelPlan prepareKernel(const AmirModule& m, const CodegenOptions& o, const TargetInfo& t) {
  KernelPlan k;
  k.m = m;
  DiagSink scratch(nullptr);
  PassContext ctx{scratch};
  // --fast-math is also the permission for the AMIR simplifier's inexact folds
  // (x * 0 -> 0, x + 0 -> x): they apply to what the back end re-simplifies here.
  ctx.fp = o.fastMath ? FpModel::Fast : FpModel::Exact;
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
  po.vectorMath = [&t, own = o.vectorMath](Builtin b, unsigned lanes) { return (own || mathName(b).empty()) && hasVectorMath(t, b, lanes); };
  k.packs = planPacks(k.m, k.bt, po);
  if (auto ok = verifyPackPlan(k.m, k.packs); !ok) k.error = "pack plan: " + ok.error();
  k.nodes = planNodeForm(k.m, k.bt);
  return k;
}

namespace be {

// The planned kernels wrap 32-bit integer arithmetic lane by lane (base/int_semantics.h);
// integer `**` is the CFG kernels' (cfg_kernel.cpp): a module with it takes those.
bool hasIntegerArithmetic(const AmirModule& m) {
  for (const ir::Inst& in : m.body.insts) {
    if (in.type != Type::Integer) continue;
    switch (static_cast<AOp>(in.op)) {
      case AOp::Pow:     // integer `**`: the CFG kernels call vams_dev_pow_int32
      case AOp::CallN: return true;
      default: break;
    }
  }
  return false;
}

NodeTable nodeTableOf(const KernelPlan& k, const StringInterner& strings) {
  NodeTable t;
  t.nets = static_cast<uint32_t>(k.m.nets.size());
  for (Symbol s : k.m.nets) t.names.emplace_back(strings.str(s));
  t.resist = k.nodes.nodeResist;
  t.react = k.nodes.nodeReact;
  t.entries = k.nodes.entries;
  t.resistEntries = k.nodes.resistEntries;
  t.reactEntries = k.nodes.reactEntries;
  t.constResist = k.nodes.constResist;
  t.constReact = k.nodes.constReact;
  return t;
}

std::string describeNodeTable(const NodeTable& t) {
  static constexpr const char* kNames[] = {"const", "param", "temp", "bias"};
  std::string out, resist, react;
  for (uint32_t i = 0; i < t.size(); ++i) {
    if (t.resist[i]) resist += " " + t.names[i];
    if (t.react[i]) react += " " + t.names[i];
  }
  out += std::format("  node form: {} nodes ({} nets, {} branch flows, {} implicit), {} Jacobian entries ({} resistive{}, {} reactive{})\n", t.size(), t.nets, t.flows,
                     t.implicit, t.entries.size(), t.resistEntries, t.resistEntries && t.constResist ? ", none depends on the bias" : "", t.reactEntries,
                     t.reactEntries && t.constReact ? ", none depends on the bias" : "");
  if (t.state) out += std::format("    state: {} cells\n", t.state);
  out += "    current into:" + (resist.empty() ? std::string(" -") : resist) + "\n";
  out += "    charge into:" + (react.empty() ? std::string(" -") : react) + "\n";
  for (const NodeForm::Entry& e : t.entries) {
    out += std::format("    ({}, {})", t.names[e.row], t.names[e.col]);
    if (e.resist) out += std::format("  resist:{}", kNames[idx(e.resistTime)]);
    if (e.react) out += std::format("  react:{}", kNames[idx(e.reactTime)]);
    out += "\n";
  }
  return out;
}

}  // namespace be

namespace be {
namespace {
// A class of components as planned kernels (reroll.h).
std::optional<ClassKernels> emitClassKernels(Unit& x, const RollClass& cls, const StringInterner& strings, const std::string& name) {
  const AmirModule& sub = cls.sub;
  if (cls.cfg) {
    auto cfg = emitCfgNodeKernels(x, sub, strings, name, true, {}, false);
    if (!cfg) return std::nullopt;
    for (LLVMValueRef fn : {cfg->resist, cfg->nodes, cfg->batch}) LLVMSetLinkage(fn, LLVMInternalLinkage);
    for (LLVMValueRef fn : {cfg->resist, cfg->nodes})   // one instance at a time: not needed where the lanes have a kernel
      if (!LLVMGetFirstUse(fn)) LLVMDeleteFunction(fn);
    ClassKernels out;
    out.nodes = cfg->batch;
    out.rows = cfg->table.size();
    out.implicit = cfg->table.implicit;
    out.entries = std::move(cfg->table.entries);
    for (uint32_t k = 0; k < cls.contribs; ++k) {
      out.hasResist.push_back(1);
      out.hasReact.push_back(cfg->table.react[cls.inputs + k]);
    }
    return out;
  }
  KernelPlan k;   // as planned with the rest of the module: only taken out of it
  k.m = sub;
  k.bt = bindingTimes(k.m);
  k.nodes = planNodeForm(k.m, k.bt);
  if (auto ok = verifyAmir(k.m); !ok) return std::nullopt;   // the straight-line kernels do not depend on it
  if (!k.nodes.ok) return std::nullopt;
  const Layout L = makeLayout(k);
  ClassKernels out;
  out.numCache = L.numCache;
  out.entries = k.nodes.entries;
  if (L.numCache) {
    KernelFn setup(x, k, L, Kernel::Setup, name + "_setup", true);
    setup.emit();
    out.setup = setup.fn;
  }
  KernelFn nodes(x, k, L, Kernel::NodesBatch, name + "_nodes", false, true), resist(x, k, L, Kernel::NodesResistBatch, name + "_resist", false, true);
  nodes.emit();
  resist.emit();
  out.nodes = nodes.fn;
  out.resist = resist.fn;
  for (const ir::Inst& in : k.m.body.insts)
    if (static_cast<AOp>(in.op) == AOp::ContribFlow) {
      out.hasResist.push_back(nodes.hasCurrent(in.a));
      out.hasReact.push_back(nodes.hasCharge(in.a));
    }
  return out;
}
std::optional<ClassValues> emitClassValues(Unit& x, const AmirModule& sub, const std::string& name) {
  KernelPlan k;
  k.m = sub;
  k.bt = bindingTimes(k.m);
  k.nodes = planNodeForm(k.m, k.bt);
  if (!verifyAmir(k.m)) return std::nullopt;
  const Layout L = makeLayout(k);
  ClassValues out;
  out.count = L.numCache;
  for (const ir::Inst& in : k.m.body.insts) {
    if (static_cast<AOp>(in.op) != AOp::ContribFlow) continue;
    const uint32_t slot = L.cacheSlot[in.c];
    if (const ir::Inst& v = k.m.body.insts[in.c]; slot == kNone32 && (static_cast<AOp>(v.op) != AOp::Const || k.m.consts[v.a] != 1.0 || out.slot.empty())) return std::nullopt;
    out.slot.push_back(slot);
  }
  KernelFn setup(x, k, L, Kernel::Setup, name, true);
  setup.emit();
  out.setup = setup.fn;
  return out;
}
// VAMSC_REROLL=0: the straight-line kernels, which the re-rolled ones are compared with; all:
// re-rolled whatever the size and the gain (tests).
enum class Reroll : uint8_t { Off, WhereItPays, All };
Reroll rerolling() {
  const char* v = std::getenv("VAMSC_REROLL");
  return !v ? Reroll::WhereItPays : *v == '0' ? Reroll::Off : *v == 'a' ? Reroll::All : Reroll::WhereItPays;
}
// A module with branch flows that are unknowns, made ready to be cut up (reroll.h): a flow is
// read like the potential of a net behind the nets, so that conditions can become selections.
// Null: something in it needs the kernels of the whole control-flow graph.
std::optional<KernelPlan> planWithFlows(const AmirModule& m, const CodegenOptions& o, const TargetInfo& t) {
  if (!m.keyed.empty() || !m.memory.empty() || std::ranges::any_of(m.flows, &AmirModule::FlowBranch::port)) return std::nullopt;
  AmirModule open = m;
  open.setup.clear();
  open.nets.resize(m.nets.size() + m.flows.size(), m.name);
  for (ir::Inst& in : open.body.insts)
    if (static_cast<AOp>(in.op) == AOp::FlowUnknown) in = ir::Inst{static_cast<uint8_t>(AOp::Potential), in.type, in.flags, static_cast<uint32_t>(m.nets.size()) + in.a, kNone32, kNone32};
  if (!amirKernelGap(open).empty()) return std::nullopt;
  if (open.body.blocks.size() > 1) {   // what goes to a branch equation must do so at every evaluation
    const std::vector<std::vector<uint64_t>> dominators = ir::dominators(open.body);
    std::vector<uint8_t> always(open.body.blocks.size(), 0);   // on every path: dominates every block the body ends in
    for (size_t k = 0; k < always.size(); ++k) {
      always[k] = 1;
      for (size_t e = 0; e < always.size(); ++e) {
        const ir::Block& blk = open.body.blocks[e];
        if (blk.count && static_cast<AOp>(open.body.insts[blk.first + blk.count - 1].op) == AOp::Ret) always[k] &= dominators[e][k / 64] >> (k % 64) & 1;
      }
    }
    auto isFlow = [&](const ir::Inst& in) {
      return std::ranges::any_of(m.flows, [&](const AmirModule::FlowBranch& f) { return (f.pos == in.a && f.neg == in.b) || (f.pos == in.b && f.neg == in.a); });
    };
    for (size_t k = 0; k < always.size(); ++k)
      for (uint32_t i = 0; i < open.body.blocks[k].count && !always[k]; ++i) {
        const ir::Inst& in = open.body.insts[open.body.blocks[k].first + i];
        if (static_cast<AOp>(in.op) == AOp::ContribPotential || (static_cast<AOp>(in.op) == AOp::ContribFlow && isFlow(in))) return std::nullopt;
      }
  }
  KernelPlan k = prepareKernel(open, o, t);
  if (!k.error.empty() || k.m.body.blocks.size() != 1 || hasIntegerArithmetic(k.m)) return std::nullopt;
  return k;
}
// Does the module get the planned kernels (else those of the control-flow graph)?
bool plannedNodeForm(const AmirModule& m, const CodegenOptions& o, const TargetInfo& t, KernelPlan& k, std::string& error) {
  if (!amirKernelGap(m).empty()) return false;
  k = prepareKernel(m, o, t);
  error = k.error;
  return error.empty() && k.m.body.blocks.size() == 1 && !hasIntegerArithmetic(k.m) && k.nodes.ok && m.flows.empty();
}
}  // namespace

bool gpuHasSetup(const AmirModule& m, const CodegenOptions& options, const TargetInfo& target) {
  KernelPlan k;
  std::string error;
  return plannedNodeForm(m, options, target, k, error);
}

std::expected<GpuLaneKernels, std::string> emitGpuLaneKernels(Unit& x, const AmirModule& m, const StringInterner& strings, const std::string& name) {
  GpuLaneKernels out;
  KernelPlan k;
  std::string error;
  if (plannedNodeForm(m, x.opt, x.target, k, error)) {
    const Layout L = makeLayout(k);
    for (auto [kind, suffix, into] : {std::tuple{Kernel::Nodes, "_eval_nodes_lane", &out.nodes}, std::tuple{Kernel::NodesResist, "_eval_nodes_resist_lane", &out.resist},
                                      std::tuple{Kernel::Setup, "_setup_lane", &out.setup}}) {
      KernelFn f(x, k, L, kind, name + suffix, true);
      f.emit();
      *into = f.fn;
    }
    return out;
  }
  if (!error.empty()) return std::unexpected(error);
  out.cfg = true;
  for (bool resist : {false, true}) {
    auto f = emitCfgLaneKernel(x, m, strings, name + (resist ? "_eval_nodes_resist_lane" : "_eval_nodes_lane"), resist);
    if (!f) return std::unexpected(f.error());
    (resist ? out.resist : out.nodes) = *f;
  }
  return out;
}
}  // namespace be

std::string printKernelDump(const AmirModule& m, const CodegenOptions& o, const TargetInfo& t, const StringInterner& strings, std::string& out) {
  std::string planGap = amirKernelGap(m), cfgGap = cfgKernelGap(m, o.skipSysTasks);
  if (planGap.empty()) {
    KernelPlan k = prepareKernel(m, o, t);
    if (k.m.body.blocks.size() == 1 && !be::hasIntegerArithmetic(k.m)) {
      printKernelPlan(k.m, k.bt, k.packs, strings, out);
      if (k.nodes.ok && m.flows.empty()) {
        printNodeForm(k, strings, out);
        return {};
      }
      out += "  node form of the plan: none (" + (k.nodes.ok ? std::string("branch flows are unknowns") : k.nodes.why) + "); the node kernels are compiled from the control-flow graph\n";
      out += describeCfgBatch(m, strings, o.skipSysTasks);
      out += describeCfgNodeForm(m, strings);
      return {};
    }
    planGap = k.m.body.blocks.size() == 1 ? "integer `**`" : "analog control flow that cannot be if-converted (loops)";
  }
  if (!cfgGap.empty()) return "code generation for " + cfgGap;
  printAmir(m, strings, out);
  out += "  kernels: compiled from the control-flow graph (" + planGap + "): no setup\n";
  out += describeCfgBatch(m, strings, o.skipSysTasks);
  out += describeCfgNodeForm(m, strings);
  return {};
}

std::vector<uint8_t> be::instanceParams(const AmirModule& m, const HModule* hir, const StringInterner& strings) {
  std::vector<uint8_t> is(m.params.size(), 0);
  for (size_t i = 0; hir && i < is.size() && i < hir->params.size(); ++i) is[i] = hir->params[i].instance;
  if (std::ranges::contains(is, 1)) return is;
  static constexpr std::string_view kUsual[] = {"w", "l", "nf", "ng", "ad", "as", "pd", "ps", "nrd", "nrs", "sa", "sb", "sd", "sc", "area", "pj", "mult", "dtemp"};
  for (size_t i = 0; i < is.size(); ++i) {
    std::string name(strings.str(m.params[i]));
    for (char& ch : name) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    is[i] = std::ranges::contains(kUsual, name);
  }
  return is;
}

ObjectCode compileModels(std::span<const ModelInput> models, const StringInterner& strings, const CodegenOptions& o, const TargetInfo& t,
                         IrDump dump, bool wantObject) {
  initLlvm();
  Unit x(o, t);
  if (!models.empty()) x.tag = std::string(strings.str(models[0].name()));
  std::vector<OsdiModel> osdiModels;
  for (const ModelInput& given : models) {
    ModelInput in = given;
    std::string name(strings.str(in.name()));
    auto failed = [&](const std::string& why) { 
      ObjectCode code;
      code.error = "module `" + name + "`: " + why;
      return code;
    };
    auto unsupported = [&](const std::string& what) { 
      ObjectCode code;
      code.unimplemented = what + " (module `" + name + "`)";
      return code;
    };
    // An OSDI library publishes the node form only; a module without one cannot be an
    // OSDI device (yet), and neither can one with a digital part (that needs bridges
    // between the two domains).
    const bool osdi = o.emit == EmitKind::Osdi;
    if (osdi && in.digital) return unsupported("an OSDI device from a module with digital processes");
    AnalogPart analog;
    std::vector<std::string> textDefaults;
    KernelPlan k;
    Layout L;
    NodeTable nodeTable;
    std::unique_ptr<AmirModule> whole;   // the module with its memory in the order of the kernels' state (CfgNodeKernels::whole)
    LLVMValueRef observe = nullptr;
    x.terminals = osdi && !x.opt.testbenchDevice && in.analog && in.hir ? portCount(in.hir, static_cast<uint32_t>(in.analog->nets.size())) : kNone32;
    if (in.analog) {
      // Two families of kernels. The planned ones (setup, the node form, on request the
      // branch form) need a module that if-conversion makes straight-line and whose
      // derivatives the autodiff pass wrote out; they cache what parameters determine and
      // evaluate a SIMD lane per instance. The CFG kernels (cfg_kernel.cpp) compile the
      // module as lowered: branch flows, memory variables, loops, calln. A module gets
      // the planned node form when it has one, else the CFG one.
      analog.source = in.analog;
      analog.hir = in.hir;
      analog.abstol = &in.abstol;
      analog.nodeset = &in.nodeset;
      analog.input = &in;
      for (uint32_t i = 0; i < in.analog->params.size(); ++i) {
        const HParam* hp = in.hir && i < in.hir->params.size() ? &in.hir->params[i] : nullptr;
        textDefaults.push_back(hp && hp->value.type == Type::String ? std::string(strings.str(hp->value.s)) : std::string());
      }
      // The parameter set-up code: dependent defaults and range checks at run time. A
      // module whose set-up code needs more than the card keeps its constant defaults.
      if (!in.analog->setup.empty() && rerolling() != Reroll::Off)
        analog.paramSetup = emitRolledParamSetup(x, in.analog->setup[0], name, rerolling() == Reroll::All, [&](const AmirModule& sub, const std::string& n) { return emitClassValues(x, sub, n); });
      if (!in.analog->setup.empty() && !analog.paramSetup)
        if (auto fn = emitCfgSetupKernel(x, in.analog->setup[0], name)) analog.paramSetup = *fn;
      analog.needsEnv = cfgNeedsEnv(*in.analog, o.skipSysTasks);
      std::string planGap = amirKernelGap(*in.analog), cfgGap = cfgKernelGap(*in.analog, o.skipSysTasks),
                  pointGap = cfgKernelGap(*in.analog, o.skipSysTasks, true);
      const bool wantPoint = !osdi && (o.pointKernel || o.emit == EmitKind::Executable);
      bool planned = planGap.empty();
      if (planned) {
        k = prepareKernel(*in.analog, o, t);
        if (!k.error.empty()) return failed(k.error);
        planned = k.m.body.blocks.size() == 1 && !hasIntegerArithmetic(k.m);
      }
      const bool plannedNodes = planned && k.nodes.ok && in.analog->flows.empty();
      if (!planned && !cfgGap.empty() && !(wantPoint && pointGap.empty())) return unsupported("code generation for " + cfgGap);
      if (!plannedNodes && !cfgGap.empty()) {
        if (osdi) return unsupported("an OSDI device from a module with " + cfgGap);
        analog.nodesMissing = "the node form of a module with " + cfgGap;
      }
      std::optional<RolledKernels> rolled;
      RollTarget target;
      auto roll = [&](const KernelPlan& open, NodeTable table, bool cfg) {
        const RollInput body{open.m, open.nodes.ddt, in.analog->flows, static_cast<uint32_t>(in.analog->nets.size())};
        target = RollTarget{table.entries, table.nets, table.flows, table.implicit, cfg};
        auto plan = planRoll(body, rerolling() == Reroll::All);
        if (!plan) return;
        rolled = emitRolled(x, body, target, *plan, name, [&](const RollClass& cls, const std::string& n) { return emitClassKernels(x, cls, strings, n); });
        if (!rolled) return;
        nodeTable = std::move(table);   // (its entries stay where they are)
      };
      if (plannedNodes && !o.branchForm && o.gpu.empty() && rerolling() != Reroll::Off)
        roll(k, nodeTableOf(k, strings), false);
      if (!plannedNodes && cfgGap.empty() && !analog.needsEnv && !o.branchForm && o.gpu.empty() && rerolling() != Reroll::Off &&
          (in.analog->body.insts.size() >= kLeastToRoll || rerolling() == Reroll::All))
        if (auto open = planWithFlows(*in.analog, o, t)) roll(*open, cfgNodeTableOf(*in.analog, strings), true);
      if (rolled) {
        if (plannedNodes) {
          L = makeLayout(k);
          L.numCache = rolled->numCache;
          analog.k = &k;
          analog.L = &L;
        }
        analog.cache = rolled->numCache;
        analog.nodeTable = &nodeTable;
        analog.setup = rolled->setup;
        analog.nodes = rolled->nodes;
        analog.nodesResist = rolled->resist;
        if (!osdi) analog.nodesBatch = emitRolledBatch(x, target, *rolled, name);
      } else if (planned && (plannedNodes || (!osdi && o.branchForm))) {
        L = makeLayout(k);
        analog.k = &k;
        analog.L = &L;
        KernelFn setup(x, k, L, Kernel::Setup, name + "_setup");
        setup.emit();
        analog.setup = setup.fn;
        // The per-contribution kernels: on request only, never part of the OSDI interface.
        if (!osdi && o.branchForm) {
          KernelFn eval(x, k, L, Kernel::Eval, name + "_eval"), batch(x, k, L, Kernel::Batch, name + "_eval_batch");
          eval.emit();
          batch.emit();
          analog.eval = eval.fn;
          analog.batch = batch.fn;
        }
      }
      if (rolled) {
      } else if (plannedNodes) {
        nodeTable = nodeTableOf(k, strings);
        analog.nodeTable = &nodeTable;
        KernelFn nodes(x, k, L, Kernel::Nodes, name + "_eval_nodes");
        nodes.emit();
        analog.nodes = nodes.fn;
        if (hugeBody(*in.analog)) {   // one copy less of a flattened hierarchy's computation (cfg_kernel.cpp kHugeBody)
          analog.nodesResist = resistThroughNodes(x, nodeTable, nodes.fn, name + "_eval_nodes_resist");
        } else {
          KernelFn resist(x, k, L, Kernel::NodesResist, name + "_eval_nodes_resist");
          resist.emit();
          analog.nodesResist = resist.fn;
        }
        if (!osdi) {   // OSDI evaluates one instance per call
          KernelFn nodesBatch(x, k, L, Kernel::NodesBatch, name + "_eval_nodes_batch");
          nodesBatch.emit();
          analog.nodesBatch = nodesBatch.fn;
        }
      } else if (cfgGap.empty()) {
        auto cfg = emitCfgNodeKernels(x, *in.analog, strings, name, !osdi, textDefaults, !analog.k, instanceParams(*in.analog, in.hir, strings));
        if (!cfg) return failed("the CFG node kernels: " + cfg.error());
        nodeTable = std::move(cfg->table);
        analog.nodeTable = &nodeTable;
        observe = cfg->observe;
        if ((whole = std::move(cfg->whole))) analog.source = whole.get();
        analog.nodes = cfg->nodes;
        analog.nodesResist = cfg->resist;
        analog.nodesBatch = cfg->batch;
        if (!analog.k) {
          analog.setup = cfg->setup;
          analog.setupEnv = cfg->setupEnv;
          analog.cache = nodeTable.cache;
        }
      }
      // The point form, for a runner that integrates in time itself (executables).
      if (pointGap.empty() && wantPoint) {
        auto point = emitCfgPointKernel(x, *in.analog, name, textDefaults, strings);
        if (!point) return failed("the point kernel: " + point.error());
        analog.point = *point;
        analog.pointState = cfgPointState(*in.analog);
      } else {
        analog.pointMissing = !pointGap.empty() ? "the point form of a module with " + pointGap : osdi ? "not in an OSDI library" : "not asked for (--point-kernel)";
      }
      // The small-signal evaluation (an ac analysis: complex tangents), for executables and
      // the contract library (vams_contract.small_signal).
      if (pointGap.empty() && !osdi && o.smallSignal) {
        auto ss = emitCfgSmallSignalKernel(x, *in.analog, name, textDefaults, strings);
        if (!ss) return failed("the small-signal kernel: " + ss.error());
        analog.smallSignal = *ss;
      }
      // The noise generators (Device::noise): eval_noise, in every kind of output.
      const bool noisy = std::ranges::any_of(in.analog->body.insts, [](const ir::Inst& i) { return static_cast<AOp>(i.op) == AOp::CallN && info(static_cast<Builtin>(i.a)).cls == BuiltinClass::Noise; });
      if (pointGap.empty() && noisy) {   // (the plan looks at every contribution's operands)
        NoisePlan np = cfgNoisePlan(*analog.source, strings);
        if (!np.empty()) {
          auto nf = emitCfgNoiseKernel(x, *analog.source, name, textDefaults, strings, np, whole ? nodeTable.state : kNone32);
          if (!nf) return failed("the noise kernel: " + nf.error());
          analog.noise = *nf;
          analog.noisePlan = std::move(np);
        }
      }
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
    vams_dev_layout devLayout{};
    LLVMValueRef descriptor = emitDescriptor(x, name, strings, analog, digital, &devLayout);
    if (osdi && in.analog) {
      auto model = emitOsdiModel(x, name, strings, *analog.source, nodeTable, devLayout, analog.needsEnv, in, descriptor, observe);
      if (!model) return unsupported(model.error());
      osdiModels.push_back(std::move(*model));
    }
  }
  ObjectCode code = finish(x, dump, wantObject);
  code.osdi = std::move(osdiModels);
  return code;
}

// A model with nothing but the event-driven digital part (digital_codegen.cpp).
LLVMValueRef be::emitDigitalDescriptor(Unit& x, const std::string& name, const StringInterner& strings, LLVMValueRef digital) {
  vams_dev_layout layout{};
  return emitDescriptor(x, name, strings, AnalogPart{}, DigitalPart{}, &layout, digital);
}

ObjectCode compileRegistry(std::span<const std::string> names, const std::string& top, const CodegenOptions& o, const TargetInfo& t, const TestbenchEmbed* tb,
                           const TestbenchEmbed::Mixed* libraryMixed) {
  initLlvm();
  Unit x(o, t);
  x.tag = "registry";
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
    x.exported(g);
  };
  exported(LLVMConstArray2(x.ptr, e.data(), e.size()), "vams_models");
  exported(x.ci32(e.size()), "vams_model_count");
  if (topModel) exported(topModel, "vams_top");
  // vams_mixed: the digital half's program and libvamsdig's entries (runtime/vams_dig_mixed.cpp)
  auto mixedOf = [&](const TestbenchEmbed::Mixed& mx) {
    std::array<LLVMTypeRef, 1> p1{x.ptr};
    std::array<LLVMTypeRef, 2> p2{x.ptr, x.ptr};
    LLVMValueRef program = LLVMAddGlobal(x.mod, x.i8, "vd_mixed_program");
    LLVMValueRef sessionNew = LLVMAddFunction(x.mod, "vd_mixed_session_new", LLVMFunctionType(x.ptr, p1.data(), 1, 0));
    LLVMValueRef linksFn = LLVMAddFunction(x.mod, "vd_mixed_links", LLVMFunctionType(x.i32, p2.data(), 2, 0));
    LLVMValueRef halfNew = LLVMAddFunction(x.mod, "vd_mixed_half_new", LLVMFunctionType(x.ptr, p2.data(), 2, 0));
    LLVMValueRef sessionEnd = LLVMAddFunction(x.mod, "vd_mixed_session_end", LLVMFunctionType(x.ptr, p1.data(), 1, 0));
    std::array<LLVMValueRef, 8> mv{program, x.ci32(mx.memoryCells), x.ci32(0), sessionNew, linksFn, halfNew, sessionEnd, x.cstring(mx.model)};
    return LLVMConstStructInContext(x.c, mv.data(), static_cast<unsigned>(mv.size()), 0);
  };
  if (libraryMixed && libraryMixed->present) exported(mixedOf(*libraryMixed), "vams_library_mixed");
  if (topModel && tb) {   // vams_testbench, member by member; `run` refers to libvamstb.a, so the linker takes it
    LLVMValueRef null = LLVMConstNull(x.ptr);
    LLVMValueRef abstol = null;
    if (!tb->abstol.empty()) {
      std::vector<LLVMValueRef> e;
      for (double v : tb->abstol) e.push_back(LLVMConstReal(x.f64, v));
      abstol = x.privateConstant(LLVMConstArray2(x.f64, e.data(), e.size()), ".abstol");
    }
    auto cstr = [&](const std::string& s) { return x.cstring(s); };   // NUL-terminated
    std::array<LLVMTypeRef, 4> runParams{x.ptr, x.ptr, x.i32, x.ptr};
    LLVMValueRef run = LLVMAddFunction(x.mod, "vams_run_testbench", LLVMFunctionType(x.i32, runParams.data(), 4, 0));
    std::vector<LLVMValueRef> counts, names, values, cardValues;
    for (const TestbenchEmbed::Card& card : tb->cards) {
      counts.push_back(x.ci32(card.settings.size()));
      for (const auto& [name, value] : card.settings) names.push_back(cstr(name)), values.push_back(LLVMConstReal(x.f64, value));
      for (double v : card.values) cardValues.push_back(LLVMConstReal(x.f64, v));
    }
    auto table = [&](LLVMTypeRef ty, std::vector<LLVMValueRef>& e, const char* label) { return e.empty() ? null : x.privateConstant(LLVMConstArray2(ty, e.data(), e.size()), label); };
    LLVMValueRef mixed = null;
    if (tb->mixed.present) mixed = x.privateConstant(mixedOf(tb->mixed), ".mixed");
    std::vector<LLVMValueRef> aliasNames, aliasTargets;
    for (const auto& [alias, target] : tb->aliases) aliasNames.push_back(cstr(alias)), aliasTargets.push_back(cstr(target));
    std::vector<LLVMValueRef> unknownNames;
    for (const auto& names3 : tb->unknownNames)
      for (const std::string& s : names3) unknownNames.push_back(cstr(s));
    std::vector<LLVMValueRef> nodesets;
    for (double v : tb->nodeset) nodesets.push_back(LLVMConstReal(x.f64, v));
    std::array<LLVMValueRef, 22> v{cstr(tb->text), cstr(tb->input), cstr(tb->title), tb->unsupported.empty() ? null : cstr(tb->unsupported),
                                   tb->diagnostics.empty() ? null : cstr(tb->diagnostics), abstol, x.ci32(tb->cards.size()), x.ci32(0),
                                   table(x.i32, counts, ".card_settings"), table(x.ptr, names, ".card_names"), table(x.f64, values, ".card_setting_values"),
                                   table(x.f64, cardValues, ".card_values"), run, mixed, x.ci32(static_cast<uint32_t>(aliasNames.size())), x.ci32(0),
                                   table(x.ptr, aliasNames, ".alias_names"), table(x.ptr, aliasTargets, ".alias_targets"), table(x.ptr, unknownNames, ".unknown_names"),
                                   table(x.f64, nodesets, ".nodeset"), LLVMConstReal(x.f64, tb->timeUnit), LLVMConstReal(x.f64, tb->timePrecision)};
    exported(LLVMConstStructInContext(x.c, v.data(), static_cast<unsigned>(v.size()), 0), "vams_top_testbench");
  }
  return finish(x, IrDump::None, true);
}

}  // namespace vams
