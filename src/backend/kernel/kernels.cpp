// Kernels compiled from the control-flow graph: every module the reference interpreter
// runs and that needs no run-time library, with the interpreter's meaning
// (AmirMachine::Impl::run, src/ir/amir_eval.cpp).
//
// The one generator of device-model kernels. It compiles the module as lowered: branch flows as unknowns
// (potential contributions, current probes), variables that keep their value from one
// point to the next (load/store), conditions, loops, pure built-ins of any arity (calln); a
// straight-line model is a graph of one block. It takes derivatives itself, in forward mode, the
// way the interpreter does: a value carries one
// tangent per unknown it can depend on. Which unknowns those are is a static dependence
// analysis (CfgDeps below), so tangents are sparse and the node form has its pattern.
//
// Two forms come out of one emitter (CfgFn):
//
//   point  <m>_eval_point: one evaluation as the interpreter does it, for the testbench
//          runner. Unknowns: the nets, then the branch flows. A ddt() is a backward-Euler
//          difference against the last accepted point (0 in a static solve); dense
//          residual and Jacobian "for this dt". The same operations in the same order as
//          the interpreter, for values and derivatives: the results are the same doubles.
//   nodes  <m>_eval_nodes, _resist, _batch: the node form of runtime/vams_model.h. Unknowns (nodes): the nets, the
//          branch flows, then one implicit unknown y_s per ddt state s, whose row is
//              d/dt(x_s) - y_s = 0       (RES[s] = -y_s, CHG[s] = x_s)
//          for a ddt() that is no charge of its nodes (CfgDeps::folded).
//          The batch kernel is the same emitter with one instance per SIMD lane (wfv.cpp).
//
// Branch flows. A branch whose flow is an unknown (lowering lists them in
// AmirModule::flows) puts that flow into the rows of its two nets and has an equation of
// its own: V(pos) - V(neg) - (what was contributed) for a potential source and a probe,
// I - (what was contributed) for a flow source.
//
// Flow probes. `I(a,b)` read on a branch that has flow contributions is the sum of all of
// them, wherever they stand in the body. Like the interpreter, the kernel runs the body
// again with the sums of the last pass until a pass reproduces them (at most 8 passes;
// status VAMS_STATUS_UNSETTLED otherwise). The interpreter starts from the sums of its
// previous evaluation, the kernel from zero; once a pass reproduces its input the two
// compute from the same numbers.
//
// State. What an instance keeps between calls is an array of doubles; a kernel reads the
// accepted copy (`prev`) and writes the next one (`next`); accepting a point copies next
// to prev. Cells: the memory variables (both forms), then for the point form the
// quantity under each ddt (the history of the backward-Euler difference) and one flag
// "a point was accepted since the reset".
//
// Exactness. Values: as the interpreter computes them (evalArith, evalBuiltin,
// builtinPartials, operation for operation). Derivatives: a zero tangent stays zero
// whatever the slope (the interpreter's rule; `scaled`), so an infinite or NaN slope
// never reaches a column the value does not depend on. No `contract` flag (no fused multiply-add) unless --fast-math.
//
// EXTEND(amir-op): a new op needs its dependence rule in CfgDeps::rule and its case in
// CfgFn::inst, both mirroring the interpreter.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

#include "../../../runtime/vams_batch.h"
#include "../../../runtime/vams_model.h"
#include "../reroll.h"
#include "vams/ir/observers.h"
#include "batch.h"

namespace vams::be {

// A compact model this long gets no second copy of its computation for the evaluations without charges
// at the default level: 2 % less work for one iterate of a DC solution costs a quarter of the compile time.
// Counted by bodySize.
constexpr size_t kLongModel = 1250;

constexpr uint32_t kSplitCache =
    64;  // cells from which on an OSDI instance's set-up cache is two blocks (SetupPlan::card)

// A body this large (a module flattened from a hierarchy of thousands of instances) is
// compiled without LLVM's optimisation passes (`optnone`, so also at -O0 in code
// generation): several of them (jump threading, SimplifyCFG, GVN, the register
// allocator) are superlinear in the size of one function, and compile time would grow
// with the square of the hierarchy; the codegen unit's machine code is generated at -O0
// (the greedy register allocator alone takes seconds on such a function). And its
// eval_nodes_resist calls eval_nodes.
static void unoptimised(Unit& x, LLVMValueRef fn) {
  // finish() cuts what it can of such a function into parts that LLVM optimises as any
  // function (llvm_split.cpp); what stays (a body of thousands of small blocks) is optnone.
  x.largeBody = true;
  x.attr(fn, LLVMAttributeFunctionIndex, "optnone");
  x.attr(fn, LLVMAttributeFunctionIndex, "noinline");
}

// A kernel of a compact model stays one function, however long: it is a graph of short blocks, which
// LLVM compiles in about linear time, and its parts would pass their values through memory (a third of
// the speed of HICUM). A module flattened from a hierarchy is long runs of code: cut, or not optimised.
static void finishKernel(Unit& x, const AmirModule& m, LLVMValueRef fn, bool nodes = false) {
  if (unwieldy(m))
    unoptimised(x, fn);
  else if (!flattened(m))
    x.attr(fn, kWholeFunction, "");
  // No SLP vectoriser (it leaves functions with this attribute alone, in every LLVM). The tangents are vectors already;
  // what it finds besides made no model faster and took up to 40 % of a long one's compile time. In a small one it
  // packs the loads of the unknowns, which the host has just written one by one: each then waits for the store buffer
  // (the ideal VCCS: 5 -> 15 ns). The attribute is gone again before code generation (compileFresh).
  if (nodes || bodySize(m) > kLongModel) x.attr(fn, LLVMAttributeFunctionIndex, "noimplicitfloat");
}

// <m>_eval_nodes_resist of a large module: eval_nodes with buffers for the charges.
static LLVMValueRef resistThroughNodes(Unit& x, const NodeTable& t, LLVMValueRef nodes, const std::string& name) {
  LLVMBuilderRef b = x.b;
  std::array<LLVMTypeRef, 10> params{x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
  LLVMValueRef fn = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.i32, params.data(), 10, 0));
  x.exported(fn);
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  LLVMValueRef chg = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max<uint64_t>(t.size(), 1)), "chg");
  LLVMValueRef jq = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max<uint64_t>(t.entries.size(), 1)), "jq");
  std::array<LLVMValueRef, 12> args{LLVMGetParam(fn, 0),
                                    LLVMGetParam(fn, 1),
                                    LLVMGetParam(fn, 2),
                                    LLVMGetParam(fn, 3),
                                    LLVMGetParam(fn, 4),
                                    LLVMGetParam(fn, 5),
                                    chg,
                                    LLVMGetParam(fn, 6),
                                    jq,
                                    LLVMGetParam(fn, 7),
                                    LLVMGetParam(fn, 8),
                                    LLVMGetParam(fn, 9)};
  std::array<LLVMTypeRef, 12> types{x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr, x.ptr};
  LLVMBuildRet(b, LLVMBuildCall2(b, LLVMFunctionType(x.i32, types.data(), 12, 0), nodes, args.data(), 12, ""));
  return fn;
}

// <m>_observe(X, P, cache, temperature, abstime, prev, next, env): the observer (splitObservers), with buffers for the
// equations it leaves empty.
static LLVMValueRef observeThrough(Unit& x, const NodeTable& t, LLVMValueRef kernel, const std::string& name) {
  LLVMBuilderRef b = x.b;
  std::array<LLVMTypeRef, 8> params{x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr, x.ptr};
  LLVMValueRef fn = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.voidTy, params.data(), 8, 0));
  x.exported(fn);
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  LLVMValueRef res = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max<uint64_t>(t.size(), 1)), "res");
  LLVMValueRef jac = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max<uint64_t>(t.entries.size(), 1)), "jac");
  std::array<LLVMValueRef, 10> args{
      LLVMGetParam(fn, 0), LLVMGetParam(fn, 1), LLVMGetParam(fn, 2), LLVMGetParam(fn, 3), LLVMGetParam(fn, 4), res, jac,
      LLVMGetParam(fn, 5), LLVMGetParam(fn, 6), LLVMGetParam(fn, 7)};
  LLVMBuildCall2(b, LLVMGlobalGetValueType(kernel), kernel, args.data(), 10, "");
  LLVMBuildRetVoid(b);
  return fn;
}

std::optional<ClassKernels> emitClassKernels(Unit& x, const AmirModule& m, const StringInterner& strings,
                                             const std::string& name, bool matrix) {
  const CfgDeps deps(m, true);
  NodeTable table = cfgNodeTable(m, deps, strings);
  CardOnly cardOnly(m);
  const EntryTimes times(m, deps, looseValues(m, blocksOf(m.body), ir::Dominators(m.body, false)),
                         [&](uint32_t v) { return cardOnly(v); });
  for (NodeEntry& e : table.entries)
    if (const uint32_t k = e.row - deps.nets; k < times.equation[0].size())
      e.resistTime = times.equation[0][k], e.reactTime = times.equation[1][k];
  for (uint32_t row = 0; row < deps.nets; ++row) table.resist[row] = 0;
  bool reversed = false;
  for (const ir::Inst& in :
       m.body.insts)  // a contribution that is nothing but a charge has no current; a flow is added by the big module
    if (static_cast<AOp>(in.op) == AOp::ContribFlow && deps.flowOf(in.a, in.b, &reversed) == kNone32 &&
        !(static_cast<AOp>(m.body.insts[in.c].op) == AOp::Ddt && deps.lin[in.c]))
      table.resist[in.a] = 1;
  const SetupPlan plan = planSetup(m, deps, false, x.opt.skipSysTasks, false, false);
  ClassKernels out;
  if (plan.count && !(out.setup = emitLaneSetup(x, m, deps, table, plan, name + "_setup"))) return std::nullopt;
  for (const bool resist : {false, true}) {
    const std::string suffix = resist ? "_resist" : "_nodes";
    CfgFn lane(x, m, deps, &table, resist ? Variant::NodesResist : Variant::Nodes, name + suffix + "_lane", true);
    lane.classKernel = true, lane.matrix = matrix;
    lane.plan = plan.count ? &plan : nullptr;
    lane.textDefaults.resize(m.params.size());
    lane.strings_ = &strings;
    lane.emit();
    if (!lane.error.empty()) return std::nullopt;
    std::vector<LLVMTypeRef> params = batchParams(x, false);
    if (resist)
      params.erase(params.end() - 2,
                   params.end());  // (n, stride, V, P, cache, temperature, abstime, RES, JR, prev, next, env)
    LLVMValueRef fn = LLVMAddFunction(x.mod, (name + suffix).c_str(),
                                      LLVMFunctionType(x.i32, params.data(), static_cast<unsigned>(params.size()), 0));
    LLVMSetLinkage(fn, LLVMInternalLinkage);
    std::vector<LLVMValueRef> arguments;
    for (unsigned k = 2; k + 1 < params.size(); ++k) arguments.push_back(LLVMGetParam(fn, k));
    arguments.push_back(LLVMConstNull(x.ptr));
    std::string why;
    if (!intoBatch(x, lane.fn, fn, std::move(arguments), x.ci64(0), why))
      return std::nullopt;  // (0 in all: its arrays are a tile of the first-level cache's size, nothing to prefetch)
    if (!LLVMGetFirstUse(lane.fn)) LLVMDeleteFunction(lane.fn);
    (resist ? out.resist : out.nodes) = fn;
  }
  out.numCache = plan.count;
  out.rows = table.size();
  out.implicit.resize(deps.implicit);
  for (uint32_t s = 0; s < m.numStates; ++s)
    if (deps.implicitOf[s] != kNone32) out.implicit[deps.implicitOf[s]] = s;
  out.entries = std::move(table.entries);
  out.hasResist = std::move(table.resist), out.hasReact = std::move(table.react);
  return out;
}

std::optional<ClassValues> emitClassValues(Unit& x, const AmirModule& m, const std::string& name) {
  const CfgDeps deps(m, true);
  const SetupPlan plan = planSetup(m, deps, false, x.opt.skipSysTasks, false, false);
  ClassValues out;
  out.count = plan.count;
  for (const ir::Inst& in : m.body.insts) {
    if (static_cast<AOp>(in.op) != AOp::ContribFlow) continue;
    const uint32_t slot = plan.count ? plan.slot[in.c] : kNone32;
    if (const ir::Inst& v = m.body.insts[in.c];
        slot == kNone32 && (static_cast<AOp>(v.op) != AOp::Const || m.consts[v.a] != 1.0 || out.slot.empty()))
      return std::nullopt;
    out.slot.push_back(slot);
  }
  if (!(out.setup = emitLaneSetup(x, m, deps, NodeTable(), plan, name))) return std::nullopt;
  return out;
}

std::expected<CfgNodeKernels, std::string> emitCfgNodeKernels(Unit& x, const AmirModule& given,
                                                              const StringInterner& strings, const std::string& name,
                                                              bool batch, const std::vector<std::string>& textDefaults,
                                                              bool cacheSetup, const std::vector<uint8_t>& ownParams) {
  const bool osdi = x.opt.emit == EmitKind::Osdi;
  const char* everyTime =
      std::getenv("VAMSC_OSDI_EAGER");  // measurement switch: 1: op-vars, noise and all state at every evaluation
  const bool eager = everyTime && everyTime[0] == '1';
  std::unique_ptr<AmirModule> active;
  if (osdi && !batch && !eager && !flattened(given)) active = withoutIdleState(given);
  const AmirModule& m = active ? *active : given;
  CfgDeps deps(m, true);
  const char* flowsOff =
      std::getenv("VAMSC_DIRECT_FLOWS");  // measurement switch: 0: every branch keeps its flow unknown
  if (x.terminals != kNone32 && !(flowsOff && flowsOff[0] == '0')) deps.direct = directBranches(m, deps, x.terminals);
  CfgNodeKernels out;
  out.table = cfgNodeTable(m, deps, strings);
  tellTimes(m, deps, out.table);
  if (osdi && !flattened(m) && out.table.entries.size() <= 128)
    for (uint32_t place = 0; const NodeEntry& e : out.table.entries)
      out.table.reactPlace.push_back(place), place += e.react;
  SetupPlan plan;
  if (const char* off = std::getenv("VAMSC_CFG_CACHE"); off && off[0] == '0') cacheSetup = false;  // measurement switch
  static const bool weights = [] {                                                                 // measurement switch
    const char* off = std::getenv("VAMSC_CARD_WEIGHTS");
    return !(off && off[0] == '0');
  }();
  static const int packs = [] {  // measurement switch: 0: a double per cached value, in the order of the source
    const char* off = std::getenv("VAMSC_PACKED_CACHE");
    return off && off[0] == '0' ? 0 : 1;
  }();
  const char* warms = std::getenv(
      "VAMSC_WARM");  // measurement switch: 0: no values of a potential in the cache; 1: also in small models, however few
  const uint32_t warmth = !osdi || batch || x.target.gpu || packs == 0 || (warms && warms[0] == '0') ? 0
                          : warms && warms[0] == '1'                                                 ? 1
                                                                                                     : 100;
  auto planFor = [&](const std::vector<uint8_t>& settled) {
    return planSetup(
        m, deps, !osdi && cfgNeedsEnv(m, x.opt.skipSysTasks), x.opt.skipSysTasks, packs != 0 && x.opt.gpu.empty(),
        packs != 0 && x.opt.gpu.empty() && !x.opt.freezeParams && bodySize(m) > kLongModel, settled, warmth);
  };
  // An OSDI library evaluates what only observers read when they do (runtime/vams_osdi.c): op-vars, noise.
  const bool lazy = osdi && !batch && !eager && !flattened(m) && !deps.settles();
  if (cacheSetup && !flattened(m)) {
    std::vector<uint8_t> settled;
    if (lazy) settled = settledPhis(m, x.opt.osdiVersion < 5);  // (a 0.5 host can raise the event later again)
    if (std::ranges::find(settled, 1) == settled.end()) settled.clear();
    plan = planFor(settled);
    if (plan.count == 0 && !settled.empty()) plan = planFor({});
  }
  std::unique_ptr<ObserverSplit> split;
  if (lazy) {
    std::vector<uint8_t> noisy(m.body.insts.size(), 0), setupTime = plan.is;
    if (plan.count == 0) setupTime.assign(noisy.size(), 0);
    for (uint32_t i = 0; i < noisy.size(); ++i)
      if (const ir::Inst& in = m.body.insts[i]; isContribution(static_cast<AOp>(in.op)))
        noisy[i] = std::ranges::any_of(
            deps.dep[in.c], [&](uint32_t u) { return deps.isAux(u) && deps.auxCol(u).kind == CfgDeps::Aux::Noise; });
    const char* tellsOff = std::getenv("VAMSC_TOLD_LATER");  // measurement switch: 0: every iterate makes its text
    const std::vector<uint8_t> none(m.body.insts.size(), 0),
        first = storedFirst(m),
        later = x.opt.skipSysTasks || (tellsOff && tellsOff[0] == '0') ? none : tasksToldLater(m);
    auto s = splitObservers(m, setupTime, noisy, first, later);
    if (!s && std::ranges::contains(later, 1))
      s = splitObservers(m, setupTime, noisy, first, none);  // a text needs what an evaluation does once only
    if (s) split = std::make_unique<ObserverSplit>(std::move(*s));
    if (!split && !plan.settled.empty()) plan = planFor({});
  }
  plan.likely.assign(m.body.insts.size(), 0);
  const char* patterns = std::getenv(
      "VAMSC_CARD_PATTERN");  // measurement switch: 0: every entry at every evaluation; 1: also in small models
  const bool everyPattern = patterns && patterns[0] == '1';
  if (plan.count != 0 && weights &&
      (bodySize(m) > kLongModel || everyPattern || (osdi && !batch && out.table.entries.size() > 8))) {
    defaultCard(m, plan);
    if (osdi && !batch) usualCells(m, plan);
    plan.wantsNarrow = osdi && !batch && split && packs != 0 && !x.target.gpu && !(patterns && patterns[0] == '0');
  }
  if (osdi && !batch && plan.count >= kSplitCache && std::ranges::contains(ownParams, 1)) {
    const std::vector<uint8_t> own = dependsOn(m, plan, ownParams);
    uint32_t cells[2] = {0, 0};
    for (uint32_t i = 0; i < own.size(); ++i)
      if (plan.cached(i) && !plan.bit[i]) ++cells[own[i]];
    const bool apart = cells[0] >= kSplitCache / 2 && cells[1] != 0;
    plan.number(split ? &split->reads : nullptr, apart ? &own : nullptr);
    if (std::getenv("VAMSC_OBSERVER_STATS"))
      std::fprintf(stderr, "vamsc set-up %s: %u numbers of the card, %u of the instance's own parameters\n",
                   name.c_str(), cells[0], cells[1]);
  } else if (split && plan.count != 0) {
    plan.number(&split->reads);
  }
  std::unique_ptr<CardPattern> pattern;
  if (osdi && !batch && plan.wantsNarrow) {
    pattern = std::make_unique<CardPattern>(m, deps, plan);
    if (pattern->split(out.table, everyPattern ? 1 : 8)) {  // 8: a line of the instance's values
      out.table.narrowBit = plan.narrow;
      if (!out.table.reactPlace.empty()) {
        out.table.reactPlace.clear();
        for (uint32_t place = 0; const NodeEntry& e : out.table.entries)
          out.table.reactPlace.push_back(place), place += e.react;
      }
    } else {
      pattern.reset();
    }
    if (std::getenv("VAMSC_OBSERVER_STATS"))
      std::fprintf(stderr,
                   "vamsc matrix %s: %u of %zu entries in the first group; %zu operations decide about the others\n",
                   name.c_str(), out.table.split() ? out.table.dense : 0, out.table.entries.size(),
                   pattern ? pattern->ops.size() : 0);
  }
  const SetupPlan* planned = plan.count ? &plan : nullptr;
  out.table.cache = plan.count;
  out.table.readsRow = !cardReads(m, planned).empty();
  out.table.cardCache = plan.card;
  for (uint32_t i = 0; split && i < plan.slot.size(); ++i)
    if (plan.cached(i) && split->reads[i] && (plan.usual.empty() || plan.usual[i])) {
      const uint32_t cell = plan.isBit(i) ? plan.slot[i] / 64 : plan.slot[i];
      if (cell < plan.card)
        out.table.earlyCard = std::max(out.table.earlyCard, cell + 1);
      else
        out.table.early = std::max(out.table.early, cell - plan.card + (plan.card ? 2 : 1));
    }
  for (const SetupPlan::Entry& e : plan.entries) {
    if (e.cell < plan.card)
      out.table.earlyCard = std::max(out.table.earlyCard, e.cell + 1);
    else
      out.table.early = std::max(out.table.early, e.cell - plan.card + (plan.card ? 2 : 1));
  }
  LLVMValueRef warm = nullptr;
  if (planned && std::ranges::contains(plan.warmed, 1)) {
    CfgFn compute(x, m, deps, &out.table, Variant::Warm, name + "_warm");
    compute.plan = planned;
    compute.emitWarm();
    if (!compute.error.empty()) return std::unexpected(compute.error);
    x.attr(compute.fn, kWholeFunction, "");
    x.attr(compute.fn, LLVMAttributeFunctionIndex, "noinline");
    x.attr(compute.fn, LLVMAttributeFunctionIndex, "noimplicitfloat");  // no SLP vectoriser (finishKernel)
    warm = compute.fn;
    x.parts.insert(warm);  // a call of it ties no module to another (the observer's is not optimised)
    if (std::getenv("VAMSC_OBSERVER_STATS"))
      std::fprintf(stderr, "vamsc warm %s: %td values of V(%s), %td of them in the cache\n", name.c_str(),
                   std::ranges::count(plan.warmed, 1), std::string(strings.str(m.nets[plan.pivot])).c_str(),
                   std::ranges::count_if(std::views::iota(0u, static_cast<uint32_t>(plan.slot.size())),
                                         [&](uint32_t i) { return plan.isWarm(i) && plan.cached(i); }));
  }
  if (planned) {
    CfgFn compute(x, m, deps, &out.table, Variant::Cache, name + "_setup_env");
    compute.warmth = warm;
    compute.plan = planned;
    compute.pattern = pattern.get();
    compute.emitCache();
    if (!compute.error.empty()) return std::unexpected(compute.error);
    x.attr(compute.fn, kSetupFunction, "");
    if (bodySize(m) > kLongModel)
      x.attr(compute.fn, LLVMAttributeFunctionIndex, "noimplicitfloat");  // no SLP vectoriser (finishKernel)
    // <m>_setup(P, temperature, cache): the same without an environment
    std::array<LLVMTypeRef, 3> types{x.ptr, x.f64, x.ptr};
    out.setup = LLVMAddFunction(x.mod, (name + "_setup").c_str(), LLVMFunctionType(x.voidTy, types.data(), 3, 0));
    x.exported(out.setup);
    x.attr(out.setup, LLVMAttributeFunctionIndex, "nounwind");
    LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, out.setup, "entry"));
    std::array<LLVMValueRef, 4> args{LLVMGetParam(out.setup, 0), LLVMGetParam(out.setup, 1), LLVMGetParam(out.setup, 2),
                                     LLVMConstNull(x.ptr)};
    LLVMBuildCall2(x.b, LLVMGlobalGetValueType(compute.fn), compute.fn, args.data(), 4, "");
    LLVMBuildRetVoid(x.b);
    if (plan.env) out.setupEnv = compute.fn;
  }
  const AmirModule& body = split ? split->lean : m;
  out.table.tells = split && split->tells;
  if (const CfgEnvUse use = cfgEnvUse(body, x.opt.skipSysTasks); out.table.tells)
    out.table.quiet = !use.ctx && !use.numbers;
  std::unique_ptr<CfgDeps> leanDeps;
  if (split) leanDeps = std::make_unique<CfgDeps>(deps, *split, body, false);
  const CfgDeps& bodyDeps = split ? *leanDeps : deps;
  auto lean = [&](CfgFn& fn) {
    if (split) fn.part = CfgFn::Part::Lean, fn.carried = split->carried;
  };
  CfgFn nodes(x, body, bodyDeps, &out.table, Variant::Nodes, name + "_eval_nodes");
  lean(nodes);
  nodes.plan = planned, nodes.warmth = warm;
  nodes.textDefaults = textDefaults;
  nodes.strings_ = &strings;
  nodes.emit();
  if (!nodes.error.empty()) return std::unexpected(nodes.error);
  out.nodes = nodes.fn;
  if (flattened(m) || (x.opt.optLevel < 3 && bodySize(m) > kLongModel)) {
    finishKernel(x, m, nodes.fn, true);
    out.resist = resistThroughNodes(x, out.table, nodes.fn, name + "_eval_nodes_resist");
  } else {
    CfgFn resist(x, body, bodyDeps, &out.table, Variant::NodesResist, name + "_eval_nodes_resist");
    lean(resist);
    resist.plan = planned, resist.warmth = warm;
    resist.textDefaults = textDefaults;
    resist.strings_ = &strings;
    resist.emit();
    if (!resist.error.empty()) return std::unexpected(resist.error);
    out.resist = resist.fn;
    finishKernel(x, m, nodes.fn, true);
    finishKernel(x, m, resist.fn, true);
  }
  if (split) {
    const CfgDeps seen(deps, *split, split->observer, !split->derivatives);
    CfgFn observer(x, split->observer, seen, &out.table, Variant::NodesResist, name + "_observer");
    observer.part = CfgFn::Part::Observer, observer.carried = split->carried;
    observer.plan = planned, observer.warmth = warm;
    observer.textDefaults = textDefaults;
    observer.strings_ = &strings;
    observer.emit();
    if (!observer.error.empty()) return std::unexpected(observer.error);
    finishKernel(x, m, observer.fn);
    if (bodySize(m) > kLongModel) x.attr(observer.fn, kColdFunction, "");  // for the few points something looks at
    out.observe = observeThrough(x, out.table, observer.fn, name + "_observe");
    out.table.state = split->carried, out.table.observed = split->whole.memoryCells();
    out.whole = std::make_unique<AmirModule>(std::move(split->whole));
    if (std::getenv(
            "VAMSC_OBSERVER_STATS")) {  // measurement: what an instance still carries from one evaluation to the next
      std::fprintf(stderr, "vamsc observers %s: %u of %u cells carried:", name.c_str(), split->carried,
                   out.table.observed);
      for (const AmirModule::MemoryVar& v : out.whole->memory)
        if (v.first < split->carried) std::fprintf(stderr, " %s", std::string(strings.str(v.name)).c_str());
      std::fprintf(stderr, "\n");
    }
  } else if (active) {
    out.whole = std::move(active);
  }
  if (batch && std::getenv("VAMSC_BATCH_STATS")) {  // measurement: which batch each module gets
    bool lanes = cfgLanes(m, deps, out.table, x.opt.skipSysTasks), loops = false;
    for (uint32_t k = 0; k < m.body.blocks.size(); ++k) {
      const ir::Block& blk = m.body.blocks[k];
      if (blk.count == 0) continue;
      const ir::Inst& last = m.body.insts[blk.first + blk.count - 1];
      loops = loops || (static_cast<AOp>(last.op) == AOp::Br && last.a <= k) ||
              (static_cast<AOp>(last.op) == AOp::CondBr && (last.b <= k || last.c <= k));
    }
    std::fprintf(stderr, "vamsc batch %s: %s%s%s%s\n", name.c_str(),
                 lanes                                    ? "lane kernel"
                 : cfgGroups(m, deps, x.opt.skipSysTasks) ? "lane kernel in groups"
                                                          : "instance loop",
                 loops ? ", loops" : "", deps.probes.empty() ? "" : ", flow probes",
                 cfgNeedsEnv(m, x.opt.skipSysTasks) ? ", run-time library" : "");
  }
  const bool plain = batch && cfgLanes(m, deps, out.table, x.opt.skipSysTasks),
             group = batch && !plain && cfgGroups(m, deps, x.opt.skipSysTasks);
  if (plain || group) {
    CfgFn lane(x, m, deps, &out.table, Variant::Nodes, name + "_eval_nodes_lane", true, nullptr,
               group ? CfgFn::Device::Batch : CfgFn::Device::None);
    lane.plan = planned;
    lane.textDefaults = textDefaults;
    lane.strings_ = &strings;
    lane.emit();
    if (!lane.error.empty()) return std::unexpected(lane.error);
    // The lane kernel is vectorised as a whole (wfv.cpp), the graph under masks: loops, the passes
    // of a flow probe and calls of the run-time library too, at any size, and no scalar copy for
    // the last instances. What it does not know runs one instance after the other.
    std::string why;
    std::vector<LLVMTypeRef> params = batchParams(x, group);
    LLVMValueRef fn = LLVMAddFunction(x.mod, (name + (group ? "_eval_nodes_group" : "_eval_nodes_batch")).c_str(),
                                      LLVMFunctionType(x.i32, params.data(), static_cast<unsigned>(params.size()), 0));
    if (group)
      LLVMSetLinkage(fn, LLVMInternalLinkage);
    else
      x.exported(fn);
    if (intoBatch(x, lane.fn, fn, laneArguments(x, fn, params.size(), group), LLVMGetParam(fn, group ? 14 : 0), why))
      out.batch = fn;  // (vams_group_fn: the instances of the whole batch)
    if (!LLVMGetFirstUse(lane.fn)) LLVMDeleteFunction(lane.fn);
    if (std::getenv("VAMSC_BATCH_STATS"))
      std::fprintf(stderr, "vamsc batch %s: %s\n", name.c_str(),
                   out.batch ? "the lane kernel vectorised under masks" : ("not vectorised: " + why).c_str());
    if (out.batch) {
      if (group) out.batch = emitGroupBatch(x, m, deps, out.table, out.batch, nodes, name + "_eval_nodes_batch");
      out.table.oneByOne = false;
    }
  }
  if (batch && !out.batch)
    out.batch = emitLaneLoop(x, out.table, static_cast<uint32_t>(m.params.size()), cardReads(m, planned), nodes.fn,
                             name + "_eval_nodes_batch", plan.count);
  return out;
}

// What a GPU's kernels take from a set-up cache: that of the library's kernels (vams_model.num_cache), where it needs no
// environment. Not in a long model: hundreds of numbers for every instance.
static SetupPlan gpuPlan(const AmirModule& m, const CfgDeps& deps, const CodegenOptions& options) {
  if (bodySize(m) > kLongModel || flattened(m)) return {};
  SetupPlan plan = planSetup(m, deps, cfgNeedsEnv(m, options.skipSysTasks), options.skipSysTasks, false, false);
  return plan.env ? SetupPlan() : plan;
}

bool gpuHasSetup(const AmirModule& m, const CodegenOptions& options) {
  return gpuPlan(m, CfgDeps(m, true), options).count != 0;
}

std::expected<GpuLaneKernels, std::string> emitGpuLaneKernels(Unit& x, const AmirModule& m,
                                                              const StringInterner& strings, const std::string& name) {
  const CfgDeps deps(m, true);
  const NodeTable table = cfgNodeTable(m, deps, strings);
  const SetupPlan plan = gpuPlan(m, deps, x.opt);
  GpuLaneKernels out;
  if (plan.count && !(out.setup = emitLaneSetup(x, m, deps, table, plan, name + "_setup_lane")))
    return std::unexpected("the set-up of a GPU's kernels");
  for (const bool resist : {false, true}) {
    CfgFn lane(x, m, deps, &table, resist ? Variant::NodesResist : Variant::Nodes,
               name + (resist ? "_eval_nodes_resist_lane" : "_eval_nodes_lane"), true, nullptr, CfgFn::Device::Gpu);
    lane.plan = plan.count ? &plan : nullptr;
    lane.textDefaults.resize(m.params.size());
    lane.strings_ = &strings;
    lane.emit();
    if (!lane.error.empty()) return std::unexpected(lane.error);
    (resist ? out.resist : out.nodes) = lane.fn;
  }
  return out;
}

std::expected<LLVMValueRef, std::string> emitCfgPointKernel(Unit& x, const AmirModule& m, const std::string& name,
                                                            const std::vector<std::string>& textDefaults,
                                                            const StringInterner& strings) {
  CfgDeps deps(m, false);
  CfgFn point(x, m, deps, nullptr, Variant::Point, name + "_eval_point");
  point.textDefaults = textDefaults;
  point.strings_ = &strings;
  point.emit();
  if (!point.error.empty()) return std::unexpected(point.error);
  finishKernel(x, m, point.fn);
  return point.fn;
}

NoisePlan cfgNoisePlan(const AmirModule& m, const StringInterner& strings) {
  NoisePlan plan;
  static_cast<NoiseStructure&>(plan) = noiseStructure(m, strings);
  plan.sourceOf.assign(m.body.insts.size(), kNone32);
  for (uint32_t k = 0; k < plan.sources.size(); ++k) {
    const ir::Inst& call = m.body.insts[plan.sources[k]];
    plan.sourceOf[plan.sources[k]] = k;
    Builtin b = static_cast<Builtin>(call.a);
    NoisePlan::Site site;
    site.kind = b == Builtin::WhiteNoise     ? VAMS_NOISE_SITE_WHITE
                : b == Builtin::FlickerNoise ? VAMS_NOISE_SITE_FLICKER
                : b == Builtin::NoiseTable   ? VAMS_NOISE_SITE_TABLE
                                             : VAMS_NOISE_SITE_TABLE_LOG;
    site.firstCell = plan.cells;
    for (uint32_t cell : argCellsOf(m, call)) site.isString.push_back(m.body.insts[cell].type == Type::String ? 1 : 0);
    plan.cells += static_cast<uint32_t>(site.isString.size());
    plan.sites.push_back(std::move(site));
  }
  return plan;
}

std::expected<LLVMValueRef, std::string> emitCfgNoiseKernel(Unit& x, const AmirModule& m, const std::string& name,
                                                            const std::vector<std::string>& textDefaults,
                                                            const StringInterner& strings, const NoisePlan& plan,
                                                            uint32_t carried) {
  CfgDeps deps(m, false, false, true);
  CfgFn fn(x, m, deps, nullptr, Variant::Point, name + "_eval_noise", false, &plan);
  fn.carried = carried;
  fn.textDefaults = textDefaults;
  fn.strings_ = &strings;
  fn.emit();
  if (!fn.error.empty()) return std::unexpected(fn.error);
  // Run a few times per operating point, never in an iteration: compile time matters more.
  finishKernel(x, m, fn.fn);
  if (bodySize(m) > kLongModel && !unwieldy(m)) x.attr(fn.fn, kColdFunction, "");
  return fn.fn;
}

std::expected<LLVMValueRef, std::string> emitCfgSmallSignalKernel(Unit& x, const AmirModule& m, const std::string& name,
                                                                  const std::vector<std::string>& textDefaults,
                                                                  const StringInterner& strings) {
  CfgDeps deps(m, false, true);
  CfgFn ss(x, m, deps, nullptr, Variant::SmallSignal, name + "_eval_small_signal");
  ss.textDefaults = textDefaults;
  ss.strings_ = &strings;
  ss.emit();
  if (!ss.error.empty()) return std::unexpected(ss.error);
  finishKernel(x, m, ss.fn);
  return ss.fn;
}

std::expected<LLVMValueRef, std::string> emitCfgSetupKernel(Unit& x, const AmirModule& setup, const std::string& name) {
  if (std::string gap = cfgKernelGap(setup, true); !gap.empty())
    return std::unexpected("parameter set-up code with " + gap);
  for (const ir::Inst& in : setup.body.insts) {  // the card only: no run-time library but the given flags
    AOp op = static_cast<AOp>(in.op);
    Builtin bi = static_cast<Builtin>(in.a);
    if (op == AOp::SysTask || op == AOp::CallOp || op == AOp::Load || op == AOp::Store || op == AOp::Ddt ||
        op == AOp::FlowUnknown || op == AOp::FlowProbe || op == AOp::Potential ||
        (op == AOp::CallN && callNNeedsEnv(bi) && bi != Builtin::ParamGiven && bi != Builtin::PortConnected))
      return std::unexpected("parameter set-up code that needs `" + std::string(kAmirOps[in.op].mnemonic) + "`");
  }
  CfgDeps deps(setup, false);
  CfgFn fn(x, setup, deps, nullptr, Variant::Setup, name + "_param_setup");
  fn.emit();
  if (!fn.error.empty()) return std::unexpected(fn.error);
  finishKernel(x, setup, fn.fn);
  return fn.fn;
}

}  // namespace vams::be
