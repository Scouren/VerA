// Batches: many instances of a module, one per vector lane (wfv.cpp makes the lanes), or one after the other where a module has
// something lanes cannot do.
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../../../runtime/vams_device.h"
#include "../../../runtime/vams_model.h"
#include "batch.h"

namespace vams::be {

namespace {

// eval_nodes_batch over the scalar kernel: a group of `W` instances at a time is transposed into buffers, and back.
class LaneLoop {
 public:
  LaneLoop(Unit& unit, const NodeTable& nodes, uint32_t params, const std::vector<uint32_t>& read, LLVMValueRef kernel,
           uint32_t cells)
      : x(unit), t(nodes), numParams(params), numCache(cells), card(read), scalar(kernel) {}
  LLVMValueRef emit(const std::string& name);

 private:
  struct Part {
    LLVMValueRef local, soa;
    uint32_t width, first, count;  // of the local array, per lane
  };

  void begin(const std::string& name);
  void listParts();
  LLVMValueRef wholeGroups();
  void group(LLVMValueRef i);
  void sameCard(LLVMValueRef i);
  void lastInstances(LLVMValueRef from);
  void gather(LLVMValueRef i);
  void call(LLVMValueRef l, LLVMValueRef i);

  LLVMBasicBlockRef block(const char* label) { return LLVMAppendBasicBlockInContext(x.c, fn, label); }
  LLVMValueRef buffer(uint32_t count, const char* label) {
    LLVMValueRef a = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max(count, 1u)), label);
    LLVMSetAlignment(a, 64);
    return a;
  }
  LLVMValueRef at(LLVMValueRef base, LLVMValueRef k) { return LLVMBuildGEP2(b, x.f64, base, &k, 1, ""); }
  LLVMValueRef add(LLVMValueRef a, LLVMValueRef c) { return LLVMBuildAdd(b, a, c, ""); }
  LLVMValueRef mul(LLVMValueRef a, uint64_t k) { return LLVMBuildMul(b, a, x.ci64(k), ""); }
  LLVMValueRef column(LLVMValueRef base, LLVMValueRef k, LLVMValueRef i) {  // &X[k * stride + i]
    return at(base, add(LLVMBuildMul(b, k, LLVMGetParam(fn, 1), ""), i));
  }
  LLVMValueRef lane(const Part& a, uint64_t l, LLVMValueRef k) {
    return at(a.local, add(x.ci64(l * a.width + a.first), k));
  }
  LLVMValueRef load(LLVMTypeRef ty, LLVMValueRef from) {
    LLVMValueRef r = LLVMBuildLoad2(b, ty, from, "");
    LLVMSetAlignment(r, 8);
    return r;
  }
  void store(LLVMValueRef value, LLVMValueRef to) { LLVMSetAlignment(LLVMBuildStore(b, value, to), 8); }

  // body(k) for k in [0, count): written out if there are few, else a loop (memory variables: arrays of thousands
  // of cells would make the function, and LLVM's time on it, grow with them).
  template <class Body>
  void times(uint64_t count, Body&& body) {
    if (count <= 4) {
      for (uint64_t k = 0; k < count; ++k) body(x.ci64(k));
      return;
    }
    LLVMBasicBlockRef from = LLVMGetInsertBlock(b), loop = block("each"), after = block("each.done");
    LLVMBuildBr(b, loop);
    LLVMPositionBuilderAtEnd(b, loop);
    LLVMValueRef k = LLVMBuildPhi(b, x.i64, "k"), zero = x.ci64(0);
    body(k);
    LLVMValueRef k1 = add(k, x.ci64(1));
    LLVMBasicBlockRef latch = LLVMGetInsertBlock(b);
    LLVMAddIncoming(k, &zero, &from, 1);
    LLVMAddIncoming(k, &k1, &latch, 1);
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, k1, x.ci64(count), ""), loop, after);
    LLVMPositionBuilderAtEnd(b, after);
  }

  Unit& x;
  const NodeTable& t;
  const uint32_t numParams, numCache;
  const std::vector<uint32_t>& card;  // the parameters the kernel reads
  LLVMValueRef scalar;
  LLVMBuilderRef b = x.b;
  const unsigned W = std::max(1u, x.target.vectorWidth);
  LLVMTypeRef lanesTy = x.vec(W), bitsTy = W == 1 ? x.i64 : LLVMVectorType(x.i64, W);

  LLVMValueRef fn = nullptr;
  LLVMValueRef v = nullptr, sp = nullptr, res = nullptr, chg = nullptr, jr = nullptr, jq = nullptr, sn = nullptr;
  LLVMValueRef p = nullptr, ca = nullptr;             // one card and its cache
  LLVMValueRef statusAt = nullptr, heldAt = nullptr;  // heldAt: the group has the card in `p`
  std::vector<Part> in, out;
};

LLVMValueRef LaneLoop::emit(const std::string& name) {
  begin(name);
  listParts();
  lastInstances(W > 1 ? wholeGroups() : x.ci64(0));
  LLVMBuildRet(b, LLVMBuildLoad2(b, x.i32, statusAt, ""));
  return fn;
}

// (n, stride, V, P, cache, temperature, abstime, RES, CHG, JR, JQ, prev, next, envs)
void LaneLoop::begin(const std::string& name) {
  std::vector<LLVMTypeRef> params = batchParams(x, false);
  fn = LLVMAddFunction(x.mod, name.c_str(),
                       LLVMFunctionType(x.i32, params.data(), static_cast<unsigned>(params.size()), 0));
  x.exported(fn);
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  LLVMPositionBuilderAtEnd(b, block("entry"));
  const uint32_t N = t.size(), E = static_cast<uint32_t>(t.entries.size()), S = t.state;
  v = buffer(N * W, "v"), sp = buffer(S * W, "prev"), res = buffer(N * W, "res"), chg = buffer(N * W, "chg");
  jr = buffer(E * W, "jr"), jq = buffer(E * W, "jq"), sn = buffer(S * W, "next");
  p = buffer(numParams, "p"), ca = buffer(numCache, "cache");
  statusAt = LLVMBuildAlloca(b, x.i32, "status"), heldAt = LLVMBuildAlloca(b, x.i1, "held");
  LLVMBuildStore(b, x.ci32(0), statusAt);
}

// What goes in and comes out. Of a Jacobian the parts that exist, as runs of entries: the others are never touched.
void LaneLoop::listParts() {
  const uint32_t N = t.size(), E = static_cast<uint32_t>(t.entries.size()), S = t.state;
  in = {{v, LLVMGetParam(fn, 2), N, 0, N}, {sp, LLVMGetParam(fn, 11), S, 0, S}};
  out = {{res, LLVMGetParam(fn, 7), N, 0, N}, {chg, LLVMGetParam(fn, 8), N, 0, N}, {sn, LLVMGetParam(fn, 12), S, 0, S}};
  for (bool resist : {true, false}) {
    uint32_t end = kNone32;  // of the run that is open
    for (uint32_t k = 0; k < E; ++k) {
      if (!(resist ? t.entries[k].resist : t.entries[k].react)) continue;
      if (end == k)
        ++out.back().count;
      else
        out.push_back({resist ? jr : jq, LLVMGetParam(fn, resist ? 9 : 10), E, k, 1});
      end = k + 1;
    }
  }
}

// The card and the cache of instance i.
void LaneLoop::gather(LLVMValueRef i) {
  for (uint32_t k : card) store(load(x.f64, column(LLVMGetParam(fn, 3), x.ci64(k), i)), at(p, x.ci64(k)));
  times(numCache, [&](LLVMValueRef k) { store(load(x.f64, column(LLVMGetParam(fn, 4), k, i)), at(ca, k)); });
}

// Instance i from lane l's buffers.
void LaneLoop::call(LLVMValueRef l, LLVMValueRef i) {
  const uint32_t N = t.size(), E = static_cast<uint32_t>(t.entries.size()), S = t.state;
  // envs[i], or null without an array
  LLVMValueRef envs = LLVMGetParam(fn, 13), null = LLVMConstNull(x.ptr), offset = mul(i, sizeof(vams_env));
  LLVMValueRef env = LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntEQ, envs, null, ""), null,
                                     LLVMBuildGEP2(b, x.i8, envs, &offset, 1, ""), "");
  std::array<LLVMValueRef, 12> args{at(v, mul(l, N)),     p,
                                    numCache ? ca : null, LLVMGetParam(fn, 5),
                                    LLVMGetParam(fn, 6),  at(res, mul(l, N)),
                                    at(chg, mul(l, N)),   at(jr, mul(l, E)),
                                    at(jq, mul(l, E)),    at(sp, mul(l, S)),
                                    at(sn, mul(l, S)),    env};
  LLVMValueRef one = LLVMBuildCall2(b, LLVMGlobalGetValueType(scalar), scalar, args.data(), 12, "");
  LLVMBuildStore(b, LLVMBuildOr(b, LLVMBuildLoad2(b, x.i32, statusAt, ""), one, ""), statusAt);
}

// Returns the first instance that is left.
LLVMValueRef LaneLoop::wholeGroups() {
  LLVMValueRef whole = LLVMBuildAnd(b, LLVMGetParam(fn, 0), x.ci64(~uint64_t(W - 1)), ""), zero = x.ci64(0);
  LLVMBasicBlockRef entry = LLVMGetInsertBlock(b), first = block("first"), loop = block("group"), rest = block("rest");
  LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, whole, zero, ""), rest, first);
  LLVMPositionBuilderAtEnd(b, first);
  gather(zero);
  LLVMBasicBlockRef firstEnd = LLVMGetInsertBlock(b);
  LLVMBuildBr(b, loop);
  LLVMPositionBuilderAtEnd(b, loop);
  LLVMValueRef i = LLVMBuildPhi(b, x.i64, "i");
  group(i);
  LLVMValueRef i1 = add(i, x.ci64(W));
  LLVMBasicBlockRef latch = LLVMGetInsertBlock(b);
  LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, i1, whole, ""), loop, rest);
  LLVMAddIncoming(i, &zero, &firstEnd, 1);
  LLVMAddIncoming(i, &i1, &latch, 1);
  LLVMPositionBuilderAtEnd(b, rest);
  LLVMValueRef left = LLVMBuildPhi(b, x.i64, "");
  LLVMAddIncoming(left, &zero, &entry, 1);
  LLVMAddIncoming(left, &whole, &latch, 1);
  return left;
}

void LaneLoop::group(LLVMValueRef i) {
  sameCard(i);
  for (const Part& a : in)
    times(a.count, [&](LLVMValueRef k) {
      LLVMValueRef all = load(lanesTy, column(a.soa, add(k, x.ci64(a.first)), i));
      for (unsigned l = 0; l < W; ++l) store(LLVMBuildExtractElement(b, all, x.ci32(l), ""), lane(a, l, k));
    });
  times(W, [&](LLVMValueRef l) {
    LLVMBasicBlockRef other = block("card"), run = block("instance");
    LLVMBuildCondBr(b, LLVMBuildLoad2(b, x.i1, heldAt, ""), run, other);
    LLVMPositionBuilderAtEnd(b, other);
    gather(add(i, l));
    LLVMBuildBr(b, run);
    LLVMPositionBuilderAtEnd(b, run);
    call(l, add(i, l));
  });
  for (const Part& a : out)
    times(a.count, [&](LLVMValueRef k) {
      LLVMValueRef all = LLVMGetPoison(lanesTy);
      for (unsigned l = 0; l < W; ++l) all = LLVMBuildInsertElement(b, all, load(x.f64, lane(a, l, k)), x.ci32(l), "");
      store(all, column(a.soa, add(k, x.ci64(a.first)), i));
    });
}

// heldAt: whether every instance of the group has the card and the cache that `p` and `ca` hold.
void LaneLoop::sameCard(LLVMValueRef i) {
  auto differs = [&](LLVMValueRef columnAt, LLVMValueRef localAt) {
    return LLVMBuildXor(b, load(bitsTy, columnAt), LLVMBuildBitCast(b, x.splat(load(x.f64, localAt), W), bitsTy, ""),
                        "");
  };
  LLVMValueRef any = LLVMConstNull(bitsTy);
  for (uint32_t k : card)
    any = LLVMBuildOr(b, any, differs(column(LLVMGetParam(fn, 3), x.ci64(k), i), at(p, x.ci64(k))), "");
  if (numCache) {
    LLVMBasicBlockRef here = LLVMGetInsertBlock(b);
    LLVMPositionBuilderBefore(b, LLVMGetFirstInstruction(LLVMGetEntryBasicBlock(fn)));
    LLVMValueRef sumAt = LLVMBuildAlloca(b, bitsTy, "sum");
    LLVMPositionBuilderAtEnd(b, here);
    LLVMBuildStore(b, any, sumAt);
    times(numCache, [&](LLVMValueRef k) {
      LLVMValueRef sum = LLVMBuildLoad2(b, bitsTy, sumAt, "");
      LLVMBuildStore(b, LLVMBuildOr(b, sum, differs(column(LLVMGetParam(fn, 4), k, i), at(ca, k)), ""), sumAt);
    });
    any = LLVMBuildLoad2(b, bitsTy, sumAt, "");
  }
  constexpr std::string_view reduce = "llvm.vector.reduce.or";
  LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(reduce.data(), reduce.size()), &bitsTy, 1);
  LLVMValueRef bits = LLVMBuildCall2(b, LLVMGlobalGetValueType(f), f, &any, 1, "");
  LLVMBuildStore(b, LLVMBuildICmp(b, LLVMIntEQ, bits, x.ci64(0), ""), heldAt);
}

// One after the other, in the buffers of lane 0.
void LaneLoop::lastInstances(LLVMValueRef start) {
  LLVMValueRef zero = x.ci64(0);
  LLVMBasicBlockRef from = LLVMGetInsertBlock(b), header = block("last"), body = block("one"), done = block("done");
  LLVMBuildBr(b, header);
  LLVMPositionBuilderAtEnd(b, header);
  LLVMValueRef i = LLVMBuildPhi(b, x.i64, "i");
  LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, i, LLVMGetParam(fn, 0), ""), body, done);
  LLVMPositionBuilderAtEnd(b, body);
  gather(i);
  for (const Part& a : in)
    times(a.count,
          [&](LLVMValueRef k) { store(load(x.f64, column(a.soa, add(k, x.ci64(a.first)), i)), lane(a, 0, k)); });
  call(zero, i);
  for (const Part& a : out)
    times(a.count,
          [&](LLVMValueRef k) { store(load(x.f64, lane(a, 0, k)), column(a.soa, add(k, x.ci64(a.first)), i)); });
  LLVMValueRef i1 = add(i, x.ci64(1));
  LLVMBasicBlockRef last = LLVMGetInsertBlock(b);
  LLVMBuildBr(b, header);
  LLVMAddIncoming(i, &start, &from, 1);
  LLVMAddIncoming(i, &i1, &last, 1);
  LLVMPositionBuilderAtEnd(b, done);
}

}  // namespace

LLVMValueRef emitLaneLoop(Unit& x, const NodeTable& t, uint32_t numParams, const std::vector<uint32_t>& card,
                          LLVMValueRef scalar, const std::string& name, uint32_t numCache) {
  return LaneLoop(x, t, numParams, card, scalar, numCache).emit(name);
}

std::vector<LLVMTypeRef> batchParams(Unit& x, bool group) {
  std::vector<LLVMTypeRef> p{x.i64, x.i64, x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
  if (group)
    appendGroupFields(x, p);
  else
    p.push_back(x.ptr);
  return p;
}

std::vector<LLVMValueRef> laneArguments(Unit& x, LLVMValueRef fn, size_t params, bool group) {
  std::vector<LLVMValueRef> a;
  for (unsigned k = 2; k < 13; ++k) a.push_back(LLVMGetParam(fn, k));
  a.push_back(LLVMConstNull(x.ptr));
  for (unsigned k = 13; group && k < params; ++k) a.push_back(LLVMGetParam(fn, k));
  return a;
}

bool cfgLanes(const AmirModule& m, const CfgDeps& D, const NodeTable& t, bool skipSysTasks) {
  if (testSwitch("VAMSC_CFG_LANES") == '0') return false;  // one instance after the other
  if (flattened(m) || cfgNeedsEnv(m, skipSysTasks) || D.numLimits || D.flows || D.numDyn || !t.noise.empty() ||
      !t.ac.empty())
    return false;
  for (const ir::Inst& in : m.body.insts) {  // domain checks call the run-time library
    AOp op = static_cast<AOp>(in.op);
    if (op == AOp::SysTask || op == AOp::CallOp) return false;
  }
  return true;
}

bool cfgGroups(const AmirModule& m, const CfgDeps& D, bool skipSysTasks) {
  if (testSwitch("VAMSC_CFG_LANES") == '0') return false;
  if (flattened(m) || D.numDyn || !cfgGiven(m)) return false;
  bool needsEnv = false;
  for (const ir::Inst& in : m.body.insts) {
    const AOp op = static_cast<AOp>(in.op);
    if ((op == AOp::CallOp || op == AOp::CallN || (op == AOp::SysTask && !skipSysTasks)) &&
        !cfgDeviceGap(m, in, needsEnv).empty())
      return false;
    if (op == AOp::CallN && static_cast<Builtin>(in.a) == Builtin::PortConnected && constantIndex(m, in) == kNone32)
      return false;
    if (op != AOp::SysTask && in.type == Type::String && op != AOp::Const && op != AOp::Arg) return false;
    if ((op == AOp::CmpEq || op == AOp::CmpNe || op == AOp::CmpLt || op == AOp::CmpLe || op == AOp::CmpGt ||
         op == AOp::CmpGe) &&
        m.body.insts[in.a].type == Type::String)
      return false;
  }
  return true;
}

LLVMValueRef emitGroupBatch(Unit& x, const AmirModule& m, const CfgDeps& D, const NodeTable& t, LLVMValueRef group,
                            const KernelEmitter& nodes, const std::string& name) {
  LLVMBuilderRef b = x.b;
  auto words = [&](const std::vector<uint32_t>& v) {
    std::vector<LLVMValueRef> e;
    for (uint32_t w : v) e.push_back(x.ci32(w));
    return e.empty() ? LLVMConstNull(x.ptr) : x.privateConstant(LLVMConstArray2(x.i32, e.data(), e.size()), ".given");
  };
  std::vector<LLVMValueRef> parts, names;
  for (const NodeEntry& e : t.entries)
    parts.push_back(LLVMConstInt(x.i8, (e.resist ? VAMS_JAC_RESIST : 0) | (e.react ? VAMS_JAC_REACT : 0), 0));
  for (const std::string& s : cfgSimparams(m)) names.push_back(x.cstring(s));
  const std::vector<uint32_t> given = cfgGiven(m).value_or(std::vector<uint32_t>());
  uint32_t ports = 0;
  for (const ir::Inst& in : m.body.insts)
    if (static_cast<AOp>(in.op) == AOp::CallN && static_cast<Builtin>(in.a) == Builtin::PortConnected)
      ports = std::max(ports, constantIndex(m, in) + 1);
  auto count = [&](size_t n) {
    return x.ci32(static_cast<uint32_t>(n));
  };
  std::vector<LLVMValueRef> f{
      group,
      nodes.fn,
      x.ci32((nodes.needsEnv() ? VAMS_GROUP_ENV : 0u) | (nodes.usesCtx() ? VAMS_GROUP_CTX : 0u)),
      count(t.size()),
      count(m.params.size()),
      count(t.state),
      count(t.entries.size()),
      count(ports),
      count(D.numLimits),
      count(nodes.whole ? 0 : t.noise.size()),  // (of a part: the noise has an entry of its own)
      count(t.ac.size()),
      count(D.flows),
      count(given.size()),
      count(names.size()),
      count(t.cache),
      x.ci32(0),
      words(given),
      parts.empty() ? LLVMConstNull(x.ptr)
                    : x.privateConstant(LLVMConstArray2(x.i8, parts.data(), parts.size()), ".parts"),
      names.empty() ? LLVMConstNull(x.ptr)
                    : x.privateConstant(LLVMConstArray2(x.ptr, names.data(), names.size()), ".simparams")};
  LLVMValueRef kernel =
      x.privateConstant(LLVMConstStructInContext(x.c, f.data(), static_cast<unsigned>(f.size()), 0), ".batch");
  std::vector<LLVMTypeRef> params = batchParams(x, false), types{x.ptr};
  types.insert(types.end(), params.begin(), params.end());
  LLVMValueRef fn = LLVMAddFunction(x.mod, name.c_str(),
                                    LLVMFunctionType(x.i32, params.data(), static_cast<unsigned>(params.size()), 0));
  x.exported(fn);
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  LLVMTypeRef driveTy = LLVMFunctionType(x.i32, types.data(), static_cast<unsigned>(types.size()), 0);
  LLVMValueRef drive = LLVMGetNamedFunction(x.mod, "vams_dev_batch");
  if (!drive) drive = LLVMAddFunction(x.mod, "vams_dev_batch", driveTy);
  LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  std::vector<LLVMValueRef> args{kernel};
  for (unsigned k = 0; k < params.size(); ++k) args.push_back(LLVMGetParam(fn, k));
  LLVMBuildRet(b, LLVMBuildCall2(b, driveTy, drive, args.data(), static_cast<unsigned>(args.size()), ""));
  return fn;
}

bool intoBatch(Unit& x, LLVMValueRef lane, LLVMValueRef fn, std::vector<LLVMValueRef> arguments, LLVMValueRef total,
               std::string& why) {
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  x.attr(fn, kWholeFunction, "lanes");  // as the scalar kernel (finishKernel): in parts it moves a third more
  for (unsigned k = 0; k < LLVMCountParams(fn); ++k)
    if (LLVMTypeOf(LLVMGetParam(fn, k)) == x.ptr) x.attr(fn, k + 1, "noalias");  // the arrays of a batch do not overlap
  LaneBatch to{fn, std::move(arguments), LLVMGetParam(fn, 0), total};
  to.arguments.insert(to.arguments.end(), {nullptr, LLVMGetParam(fn, 1)});
  if (vectorizeLaneKernel(x, lane, std::max(1u, x.target.vectorWidth), to, why)) return true;
  LLVMDeleteFunction(fn);
  return false;
}

LLVMValueRef emitLaneSetup(Unit& x, const AmirModule& m, const CfgDeps& deps, const NodeTable& table,
                           const SetupPlan& plan, const std::string& name) {
  KernelEmitter compute(x, m, deps, &table, Variant::Cache, name, true);
  compute.plan = &plan;
  compute.emitCache();
  return compute.error.empty() ? compute.fn : nullptr;
}

std::string describeCfgBatch(const AmirModule& m, const StringInterner& strings, bool skipSysTasks) {
  CfgDeps deps(m, true);
  NodeTable t = cfgNodeTable(m, deps, strings);
  return cfgLanes(m, deps, t, skipSysTasks) || cfgGroups(m, deps, skipSysTasks)
             ? "  batch: one instance per SIMD lane\n"
             : "  batch: one instance after the other (eval_nodes_batch loops over the instances)\n";
}

}  // namespace vams::be
