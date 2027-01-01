// The kernels of a device model: what is made of a module, and of which parts. Start here.
//
// They compute what the reference interpreter does (AmirMachine::Impl::run, src/ir/amir_eval.cpp), from the module as
// lowered: a graph of blocks with branch flows as unknowns, variables that keep their value from one point to the next,
// loops, operators of the run-time library. Derivatives are taken here, in forward mode: a value carries one tangent per
// unknown it can depend on.
//
//   kernels.cpp       one function per kernel of a module; NodeKernels: the steps from a module to its node form
//   gap.cpp           what kernels cannot do, and what a module needs of the run-time library
//   deps.h            which unknowns each value depends on (CfgDeps); which ddt() is a charge of its nodes
//   card_only.h       what the card alone decides
//   node_table.cpp    the rows, the entries of the matrix and the sources of a node form
//   setup_plan.h      what is computed once per card, and where it stands in the cache; card_pattern.h: which entries
//                     of the matrix a card makes 0
//   emitter.h         one kernel (KernelEmitter), a file per part of the language: flow.cpp (blocks, loops; emit() is
//                     its table of contents), instructions.cpp (one instruction), arithmetic.cpp, tangents.cpp,
//                     branches.cpp (contributions), calls.cpp (operators, tasks, strings, noise), memory.cpp,
//                     outputs.cpp, cache.cpp (the set-up), device.cpp (without the run-time library)
//   batch.h           many instances: a lane each (../wfv.cpp), or one after the other
//
// EXTEND(amir-op): a new op needs its dependence rule in CfgDeps::ruleValue and its case in KernelEmitter::inst, both
// as the interpreter has it.
//
// Two forms:
//
//   point  <m>_eval_point: one evaluation as the interpreter does it, for the testbench runner. Unknowns: the nets, then
//          the branch flows. A ddt() is a backward-Euler difference against the last accepted point (0 in a static
//          solve); dense residual and Jacobian for this dt.
//   nodes  <m>_eval_nodes, _resist, _batch: the node form of runtime/vams_model.h. Unknowns (nodes): the nets, the
//          branch flows, then one implicit unknown y_s per ddt state s, whose row is
//              d/dt(x_s) - y_s = 0       (RES[s] = -y_s, CHG[s] = x_s)
//          for a ddt() that is no charge of its nodes (CfgDeps::folded).
//
// Branch flows. A branch whose flow is an unknown (AmirModule::flows) puts that flow into the rows of its two nets and
// has an equation of its own (outputs.cpp, finish).
//
// Flow probes. `I(a,b)` read on a branch that has flow contributions is the sum of all of them, wherever they stand in
// the body. Like the interpreter, the kernel runs the body again with the sums of the last pass until a pass reproduces
// them (at most 8 passes; status VAMS_STATUS_UNSETTLED otherwise). The interpreter starts from the sums of its previous
// evaluation, the kernel from zero; once a pass reproduces its input the two compute from the same numbers.
//
// State. What an instance keeps between calls is an array of doubles; a kernel reads the accepted copy (`prev`) and
// writes the next one (`next`); accepting a point copies next to prev. Cells: the memory variables, the lengths of the
// strings, then for the point form the quantity under each ddt and one flag "a point was accepted since the reset".
//
// Exactness. Values and derivatives have the interpreter's bits, operation for operation, with one exception: it keeps a
// zero tangent 0 whatever the slope; a kernel tests for that only where a slope can be infinite while the value is
// finite (KernelEmitter::scaled). So where some value of the evaluation overflows, entries of the matrix can be NaN here
// that are numbers there. No fused multiply-add unless --fast-math.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <numeric>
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

// A compact model this long gets no second copy of its computation for the evaluations without charges in a contract
// library at the default level: it costs a quarter of the compile time. An OSDI library has it: without the charges an iterate of a DC
// solution takes 0.61 (BSIM4), 0.65 (MEXTRAM), 0.80 (HICUM), 0.83 (PSP103), 0.95 (HiSIM2) of the instructions. Counted by bodySize.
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
  // No SLP vectoriser. The tangents are vectors already;
  // what it finds besides made no model faster and took up to 40 % of a long one's compile time. In a small one it
  // packs the loads of the unknowns, which the host has just written one by one: each then waits for the store buffer
  // (the ideal VCCS: 5 -> 15 ns).
  if (nodes || bodySize(m) > kLongModel) x.attr(fn, LLVMAttributeFunctionIndex, kNoVectoriser);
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

// <m>_observe(X, P, cache, temperature, abstime, prev, next, env): the observer (splitObservers), and
// <m>_eval_nodes_noise, the same without `next`: with buffers for the equations it leaves empty.
static LLVMValueRef observeThrough(Unit& x, const NodeTable& t, LLVMValueRef kernel, const std::string& name,
                                   bool next) {
  LLVMBuilderRef b = x.b;
  std::vector<LLVMTypeRef> params{x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr, x.ptr};
  if (next) params.push_back(x.ptr);
  const unsigned count = static_cast<unsigned>(params.size());
  LLVMValueRef fn = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.voidTy, params.data(), count, 0));
  x.exported(fn);
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  LLVMValueRef res = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max<uint64_t>(t.size(), 1)), "res");
  LLVMValueRef jac = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, std::max<uint64_t>(t.entries.size(), 1)), "jac");
  auto given = [&](unsigned k) {
    return LLVMGetParam(fn, k);
  };
  std::array<LLVMValueRef, 10> args{given(0),
                                    given(1),
                                    given(2),
                                    given(3),
                                    given(4),
                                    res,
                                    jac,
                                    given(5),
                                    next ? given(6) : LLVMConstNull(x.ptr),
                                    given(count - 1)};
  LLVMBuildCall2(b, LLVMGlobalGetValueType(kernel), kernel, args.data(), 10, "");
  LLVMBuildRetVoid(b);
  return fn;
}

// When the entries of the branch equations are known.
static void equationTimes(const AmirModule& m, const EntryTimes& times, NodeTable& table) {
  for (NodeEntry& e : table.entries)
    if (const uint32_t k = e.row - table.nets; k < times.equation[0].size() && !m.flows[k].port)
      e.resistTime = times.equation[0][k], e.reactTime = times.equation[1][k];
}

std::optional<ClassKernels> emitClassKernels(Unit& x, const AmirModule& m, const StringInterner& strings,
                                             const std::string& name, bool matrix) {
  const CfgDeps deps(m, true);
  NodeTable table = cfgNodeTable(m, deps, strings);
  CardOnly cardOnly(m);
  const EntryTimes times(m, deps, looseValues(m, blocksOf(m.body), ir::Dominators(m.body, false)),
                         [&](uint32_t v) { return cardOnly(v); });
  equationTimes(m, times, table);
  for (uint32_t row = 0; row < deps.nets; ++row) table.resist[row] = 0;
  bool reversed = false;
  for (const ir::Inst& in :
       m.body.insts)  // a contribution that is nothing but a charge has no current; a flow is added by the big module
    if (static_cast<AOp>(in.op) == AOp::ContribFlow && deps.flowOf(in.a, in.b, &reversed) == kNone32 &&
        !(static_cast<AOp>(m.body.insts[in.c].op) == AOp::Ddt && deps.lin[in.c]))
      table.resist[in.a] = 1;
  const SetupPlan plan = planSetup(m, deps, {.skipSysTasks = x.opt.skipSysTasks});
  ClassKernels out;
  if (plan.count && !(out.setup = emitLaneSetup(x, m, deps, table, plan, name + "_setup"))) return std::nullopt;
  for (const bool resist : {false, true}) {
    const std::string suffix = resist ? "_resist" : "_nodes";
    KernelEmitter lane(x, m, deps, &table, resist ? Variant::NodesResist : Variant::Nodes, name + suffix + "_lane",
                       true);
    lane.classKernel = true, lane.matrix = matrix;
    lane.plan = plan.count ? &plan : nullptr;
    lane.textDefaults.resize(m.params.size());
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
  const SetupPlan plan = planSetup(m, deps, {.skipSysTasks = x.opt.skipSysTasks});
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

// The entries of the matrix with a charge, numbered on their own: an OSDI instance holds their values side by side.
static void placeReactive(NodeTable& t) {
  t.reactPlace.clear();
  for (uint32_t place = 0; const NodeEntry& e : t.entries) t.reactPlace.push_back(place), place += e.react;
}

// The kernels of a module's node form, and the table they share. Each step looks at what the ones before decided.
class NodeKernels {
 public:
  NodeKernels(Unit& unit, const AmirModule& module, const std::string& kernels, bool withBatch,
              const std::vector<std::string>& texts)
      : x(unit),
        m(module),
        name(kernels),
        textDefaults(texts),
        batch(withBatch),
        osdi(unit.opt.emit == EmitKind::Osdi),
        lone(osdi && !withBatch),
        long_(bodySize(module) > kLongModel),
        deps(module, true) {}

  std::expected<CfgNodeKernels, std::string> make(const StringInterner& strings, bool cacheSetup,
                                                  const std::vector<uint8_t>& ownParams) {
    if (x.terminals != kNone32) deps.direct = directBranches(m, deps, x.terminals);
    out.table = cfgNodeTable(m, deps, strings);
    tellTimes(m, deps, out.table);
    if (osdi && !flattened(m) && out.table.entries.size() <= 128) placeReactive(out.table);
    // An OSDI library evaluates what only observers read when they do (runtime/vams_osdi.c): op-vars, noise.
    const bool lazy = lone && testSwitch("VERA_OSDI_EAGER") != '1' && !flattened(m) && !deps.settles();
    if (cacheSetup && !flattened(m)) planTheSetup(lazy);
    if (lazy) splitTheObservers();
    if (!osdi && !unwieldy(m) && !deps.settles() && testSwitch("VERA_EAGER_NOISE") != '1') splitTheNoise();
    followTheDefaultCard();
    orderTheCache(ownParams);
    if (lone && plan.wantsNarrow) groupTheEntries();
    planned = plan.count ? &plan : nullptr;
    tellTheTable();

    bool ok = true;
    if (planned && std::ranges::contains(plan.warmed, 1)) ok = warmKernel();
    ok = ok && (!planned || setupKernel()) && (!silent || noiseKernel()) && scalarKernels() &&
         (!split || observerKernel()) && (!batch || batchKernel());
    if (!ok) return std::unexpected(error);
    return std::move(out);
  }

 private:
  // The least work, in additions, that follows from one potential to be worth cells of the cache (SetupPlan::warm).
  static constexpr uint32_t kWorthWarming = 100;
  static constexpr uint32_t kLine = 8;  // numbers in a cache line

  SetupPlan planFor(const std::vector<uint8_t>& settled) const {
    const char test = testSwitch("VERA_WARM");  // '0': no values of a potential in the cache; '1': however few
    const uint32_t warmth = !lone || x.target.gpu || test == '0' ? 0 : test == '1' ? 1 : kWorthWarming;
    const bool packed = x.opt.gpu.empty();
    return planSetup(m, deps,
                     {.domainChecks = !osdi && cfgNeedsEnv(m, x.opt.skipSysTasks),
                      .skipSysTasks = x.opt.skipSysTasks,
                      .packed = packed,
                      .cardCells = packed && !x.opt.freezeParams && long_,
                      .settled = settled,
                      .warmth = warmth});
  }
  void planTheSetup(bool lazy) {
    std::vector<uint8_t> settled;
    if (lazy) settled = settledPhis(m, x.opt.osdiVersion < 5);  // (a 0.5 host can raise the event later again)
    if (!std::ranges::contains(settled, 1)) settled.clear();
    plan = planFor(settled);
    if (plan.count == 0 && !settled.empty()) plan = planFor({});
  }

  std::vector<uint8_t> noisyContributions() const {
    std::vector<uint8_t> noisy(m.body.insts.size(), 0);
    auto isNoise = [&](uint32_t u) {
      return deps.isAux(u) && deps.auxCol(u).kind == CfgDeps::Aux::Noise;
    };
    for (uint32_t i = 0; i < noisy.size(); ++i)
      if (const ir::Inst& in = m.body.insts[i]; isContribution(static_cast<AOp>(in.op)))
        noisy[i] = std::ranges::any_of(deps.dep[in.c], isNoise);
    return noisy;
  }
  std::vector<uint8_t> atSetup() const {
    return plan.count == 0 ? std::vector<uint8_t>(m.body.insts.size(), 0) : plan.is;
  }
  // The arguments of the noise calls are for the few points where a host asks (vams_model.eval_nodes_noise).
  void splitTheNoise() {
    if ((silent = splitNoise(m, atSetup(), noisyContributions()))) quietDeps.emplace(silent->quiet, true);
  }

  void splitTheObservers() {
    const std::vector<uint8_t> noisy = noisyContributions(), setupTime = atSetup();
    const std::vector<uint8_t> none(m.body.insts.size(), 0), first = storedFirst(m);
    const bool inTheIterate = x.opt.skipSysTasks || testSwitch("VERA_TOLD_LATER") == '0';
    const std::vector<uint8_t> later = inTheIterate ? none : tasksToldLater(m);
    split = splitObservers(m, setupTime, noisy, first, later);
    if (!split && std::ranges::contains(later, 1))
      split = splitObservers(m, setupTime, noisy, first, none);  // a text needs what an evaluation does once only
    if (!split && !plan.settled.empty()) plan = planFor({});
  }

  // Where the branches go for the default card, and which entries of the matrix it has.
  void followTheDefaultCard() {
    plan.likely.assign(m.body.insts.size(), 0);
    const char test =
        testSwitch("VERA_CARD_PATTERN");  // '0': every entry at every evaluation; '1': also in small models
    everyPattern = test == '1';
    if (plan.count == 0 || !(long_ || everyPattern || (lone && out.table.entries.size() > kLine))) return;
    defaultCard(m, plan);
    if (lone) usualCells(m, plan);
    plan.wantsNarrow = lone && split && !x.target.gpu && test != '0';
  }

  void orderTheCache(const std::vector<uint8_t>& ownParams) {
    if (lone && plan.count >= kSplitCache && std::ranges::contains(ownParams, 1)) {
      const std::vector<uint8_t> own = dependsOn(m, plan, ownParams);
      uint32_t cells[2] = {0, 0};
      for (uint32_t i = 0; i < own.size(); ++i)
        if (plan.cached(i) && !plan.bit[i]) ++cells[own[i]];
      const bool apart = cells[0] >= kSplitCache / 2 && cells[1] != 0;
      plan.number(split ? &split->reads : nullptr, apart ? &own : nullptr);
    } else if (split && plan.count != 0) {
      plan.number(&split->reads);
    }
  }

  void groupTheEntries() {
    pattern.emplace(m, deps, plan);
    if (!pattern->split(out.table, everyPattern ? 1 : kLine)) return pattern.reset();
    out.table.narrowBit = plan.narrow;
    if (!out.table.reactPlace.empty()) placeReactive(out.table);
  }

  // What the table says of the cache: its size, and how far the cells go that every evaluation reads.
  void tellTheTable() {
    NodeTable& t = out.table;
    t.cache = plan.count;
    t.cardCache = plan.card;
    t.readsRow = !cardReads(m, planned).empty();
    auto early = [&](uint32_t cell) {
      if (cell < plan.card)
        t.earlyCard = std::max(t.earlyCard, cell + 1);
      else
        t.early = std::max(t.early, cell - plan.card + (plan.card ? 2 : 1));
    };
    for (uint32_t i = 0; split && i < plan.slot.size(); ++i)
      if (plan.cached(i) && split->reads[i] && (plan.usual.empty() || plan.usual[i]))
        early(plan.isBit(i) ? plan.slot[i] / 64 : plan.slot[i]);
    for (const SetupPlan::Entry& e : plan.entries) early(e.cell);
    t.tells = split && split->tells;
    if (const CfgEnvUse use = cfgEnvUse(body(), x.opt.skipSysTasks); t.tells) t.quiet = !use.ctx && !use.numbers;
  }

  // ---- the kernels ---------------------------------------------------------------------------------
  // What an iterate computes.
  const AmirModule& body() const { return split ? split->lean : silent ? silent->quiet : m; }
  const CfgDeps& bodyDeps() const { return split ? *leanDeps : silent ? *quietDeps : deps; }
  bool emitted(KernelEmitter& kernel) {
    kernel.plan = planned, kernel.warmth = warm;
    kernel.textDefaults = textDefaults;
    kernel.emit();
    error = kernel.error;
    return error.empty();
  }

  bool warmKernel() {
    KernelEmitter compute(x, m, deps, &out.table, Variant::Warm, name + "_warm");
    compute.plan = planned;
    compute.emitWarm();
    x.attr(compute.fn, kWholeFunction, "");
    x.attr(compute.fn, LLVMAttributeFunctionIndex, "noinline");
    x.attr(compute.fn, LLVMAttributeFunctionIndex, kNoVectoriser);
    warm = compute.fn;
    x.parts.insert(warm);  // a call of it ties no module to another (the observer's is not optimised)
    error = compute.error;
    return error.empty();
  }

  bool setupKernel() {
    KernelEmitter compute(x, m, deps, &out.table, Variant::Cache, name + "_setup_env");
    compute.warmth = warm;
    compute.plan = planned;
    compute.pattern = pattern ? &*pattern : nullptr;
    compute.emitCache();
    x.attr(compute.fn, kSetupFunction, "");
    if (long_) x.attr(compute.fn, LLVMAttributeFunctionIndex, kNoVectoriser);
    if (long_) x.attr(compute.fn, kColdFunction, "");  // once per instance and card, and a third of LLVM's time at -O2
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
    error = compute.error;
    return error.empty();
  }

  bool scalarKernels() {
    if (split) leanDeps.emplace(deps, split->order, body(), false);
    auto kernel = [&](std::optional<KernelEmitter>& of, Variant variant, const char* suffix) {
      of.emplace(x, body(), bodyDeps(), &out.table, variant, name + suffix);
      if (silent) of->whole = &m;
      if (split) of->part = KernelEmitter::Part::Lean, of->carried = split->carried;
      return emitted(*of);
    };
    if (!kernel(nodes, Variant::Nodes, "_eval_nodes")) return false;
    out.nodes = nodes->fn;
    if (flattened(m) || (x.opt.optLevel < 3 && long_ && !osdi)) {
      finishKernel(x, m, out.nodes, true);
      out.resist = resistThroughNodes(x, out.table, out.nodes, name + "_eval_nodes_resist");
      return true;
    }
    std::optional<KernelEmitter> resist;
    if (!kernel(resist, Variant::NodesResist, "_eval_nodes_resist")) return false;
    out.resist = resist->fn;
    finishKernel(x, m, out.nodes, true);
    finishKernel(x, m, out.resist, true);
    return true;
  }

  bool noiseKernel() {
    const CfgDeps seen(deps, {}, silent->noise, !silent->derivatives);
    KernelEmitter kernel(x, silent->noise, seen, &out.table, Variant::NodesResist, name + "_noise");
    kernel.part = KernelEmitter::Part::Noise, kernel.whole = &m;
    if (!emitted(kernel)) return false;
    finishKernel(x, m, kernel.fn);
    if (long_) x.attr(kernel.fn, kColdFunction, "");
    out.noise = observeThrough(x, out.table, kernel.fn, name + "_eval_nodes_noise", false);
    x.parts.insert(out.noise);  // a call of it ties no module to another
    out.noiseState = silent->state;
    return true;
  }

  bool observerKernel() {
    const CfgDeps seen(deps, split->order, split->observer, !split->derivatives);
    KernelEmitter observer(x, split->observer, seen, &out.table, Variant::NodesResist, name + "_observer");
    observer.part = KernelEmitter::Part::Observer, observer.carried = split->carried;
    if (!emitted(observer)) return false;
    finishKernel(x, m, observer.fn);
    if (long_) x.attr(observer.fn, kColdFunction, "");  // for the few points something looks at
    out.observe = observeThrough(x, out.table, observer.fn, name + "_observe", true);
    out.table.state = split->carried, out.table.observed = split->whole.memoryCells();
    out.whole = std::make_unique<AmirModule>(std::move(split->whole));
    return true;
  }

  // The lane kernel is vectorised as a whole (wfv.cpp), the graph under masks: loops, the passes of a flow probe and
  // calls of the run-time library too, at any size, and no scalar copy for the last instances. What it does not know
  // runs one instance after the other.
  bool batchKernel() {
    const bool plain = cfgLanes(m, deps, out.table, x.opt.skipSysTasks);
    const bool group = !plain && cfgGroups(body(), bodyDeps(), x.opt.skipSysTasks);
    const std::string whole = name + "_eval_nodes_batch";
    if (plain || group) {
      KernelEmitter lane(x, body(), bodyDeps(), &out.table, Variant::Nodes, name + "_eval_nodes_lane", true, nullptr,
                         group ? KernelEmitter::Device::Batch : KernelEmitter::Device::None);
      if (!emitted(lane)) return false;
      std::vector<LLVMTypeRef> params = batchParams(x, group);
      LLVMTypeRef type = LLVMFunctionType(x.i32, params.data(), static_cast<unsigned>(params.size()), 0);
      LLVMValueRef fn = LLVMAddFunction(x.mod, (group ? name + "_eval_nodes_group" : whole).c_str(), type);
      if (group)
        LLVMSetLinkage(fn, LLVMInternalLinkage);
      else
        x.exported(fn);
      LLVMValueRef instances = LLVMGetParam(fn, group ? 14 : 0);  // (vams_group_fn: of the whole batch)
      std::string why;
      if (intoBatch(x, lane.fn, fn, laneArguments(x, fn, params.size(), group), instances, why)) {
        out.batch = group ? emitGroupBatch(x, body(), bodyDeps(), out.table, fn, *nodes, whole) : fn;
        out.table.oneByOne = false;
      }
      if (!LLVMGetFirstUse(lane.fn)) LLVMDeleteFunction(lane.fn);
    }
    if (!out.batch)
      out.batch = emitLaneLoop(x, out.table, static_cast<uint32_t>(m.params.size()), cardReads(m, planned), out.nodes,
                               whole, plan.count);
    return true;
  }

  Unit& x;
  const AmirModule& m;
  const std::string& name;
  const std::vector<std::string>& textDefaults;
  const bool batch, osdi;
  const bool lone;   // the kernels of an OSDI device: one instance, whose memory the compiler lays out
  const bool long_;  // a compact model: kLongModel

  CfgDeps deps;
  SetupPlan plan;
  const SetupPlan* planned = nullptr;  // null: nothing is set-up time
  std::optional<ObserverSplit> split;
  std::optional<CfgDeps> leanDeps;  // of split->lean
  std::optional<NoiseSplit> silent;
  std::optional<CfgDeps> quietDeps;  // of silent->quiet
  std::optional<CardPattern> pattern;
  bool everyPattern = false;

  LLVMValueRef warm = nullptr;
  std::optional<KernelEmitter> nodes;
  CfgNodeKernels out;
  std::string error;
};

std::expected<CfgNodeKernels, std::string> emitCfgNodeKernels(Unit& x, const AmirModule& given,
                                                              const StringInterner& strings, const std::string& name,
                                                              bool batch, const std::vector<std::string>& textDefaults,
                                                              bool cacheSetup, const std::vector<uint8_t>& ownParams) {
  std::unique_ptr<AmirModule> active;
  if (x.opt.emit == EmitKind::Osdi && !batch && testSwitch("VERA_OSDI_EAGER") != '1' && !flattened(given))
    active = withoutIdleState(given);
  auto kernels =
      NodeKernels(x, active ? *active : given, name, batch, textDefaults).make(strings, cacheSetup, ownParams);
  if (kernels && !kernels->whole) kernels->whole = std::move(active);
  return kernels;
}

// What a GPU's kernels take from a set-up cache: that of the library's kernels (vams_model.num_cache), where it needs no
// environment. Not in a long model: hundreds of numbers for every instance. `core`: a device of --emit=core has them in its card,
// one for all its instances, and `finish` gives the set-up the given flags.
static SetupPlan gpuPlan(const AmirModule& m, const CfgDeps& deps, const CodegenOptions& options, bool core = false,
                         std::vector<uint32_t> reads = {}) {
  if (!core && (bodySize(m) > kLongModel || flattened(m))) return {};
  SetupPlan plan = planSetup(m, deps,
                             {.domainChecks = cfgNeedsEnv(m, options.skipSysTasks) && !core,
                              .skipSysTasks = options.skipSysTasks,
                              .shared = core,
                              .reads = std::move(reads)});
  return plan.env && !core ? SetupPlan() : plan;
}

bool gpuHasSetup(const AmirModule& m, const CodegenOptions& options) {
  return gpuPlan(m, CfgDeps(m, true), options).count != 0;
}

// What the rows of the nets are made of: `resist` only where something adds a current, not for a sum of `ddt`s alone; and
// which charges are another's with the sign turned (the two ends of a capacitor); and where most of them return to.
static void currentsAndTwins(const AmirModule& m, const CfgDeps& D, GpuLaneKernels& out) {
  auto onlyCharge = [&](auto& self, uint32_t v) -> bool {
    const ir::Inst& in = m.body.insts[v];
    if (!D.lin[v]) return false;
    switch (static_cast<AOp>(in.op)) {
      case AOp::Ddt: return true;
      case AOp::Neg:
      case AOp::Div: return self(self, in.a);
      case AOp::Mul: return self(self, D.lin[in.a] ? in.a : in.b);
      case AOp::Add:
      case AOp::Sub: return self(self, in.a) && self(self, in.b);
      default: return false;
    }
  };
  std::vector<uint8_t> current(D.nets, 0);
  std::vector<std::vector<std::pair<uint32_t, bool>>> charges(
      D.nets);  // the contributions with one, and whether negated
  for (uint32_t k = 0; k < D.flows; ++k)
    for (uint32_t net : {m.flows[k].pos, m.flows[k].neg})
      if (net < D.nets && !D.isDirect(k)) current[net] = 1;
  for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
    const ir::Inst& in = m.body.insts[i];
    if (!isContribution(static_cast<AOp>(in.op))) continue;
    const auto [pos, neg] = sourceRows(m, D, in);
    for (const auto& [net, minus] : {std::pair(pos, false), std::pair(neg, true)}) {
      if (net >= D.nets) continue;
      if (!onlyCharge(onlyCharge, in.c)) current[net] = 1;
      if (D.lin[in.c]) charges[net].emplace_back(i, minus);
    }
  }
  out.twin.assign(D.nets, kNone32);
  int64_t most = 0;
  for (uint32_t net = 0; net < D.nets; ++net) {
    const int64_t returns = std::ranges::count(charges[net], true, &std::pair<uint32_t, bool>::second);
    if (returns >= most && returns) out.returnNet = returns > most ? net : kNone32, most = returns;
    out.table.resist[net] = current[net];
    for (auto& [contribution, minus] : charges[net]) minus = !minus;
    for (uint32_t other = 0; other < net && !charges[net].empty(); ++other)
      if (charges[other] == charges[net]) out.twin[net] = other;
    for (auto& [contribution, minus] : charges[net]) minus = !minus;
  }
}

// The entries that nothing can make other than 0. The equation of a branch with an unknown for its flow has a place for V(pos) and
// V(neg), where a potential is contributed, and for the flow itself, where a flow is; which of them holds may change. It cannot
// where every contribution is a potential and one of them always runs, nor where every one is a flow.
static std::vector<uint8_t> idleEntries(const AmirModule& m, const CfgDeps& D, const NodeTable& table) {
  std::vector<uint8_t> potential(D.flows, 0), other(D.flows, 0), always(D.flows, 0), idle;
  ControlDeps on(m.body);
  const std::vector<uint32_t> block = blocksOf(m.body);
  for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
    const ir::Inst& in = m.body.insts[i];
    if (!isContribution(static_cast<AOp>(in.op))) continue;
    const uint32_t k = D.branchOf(in);
    if (k == kNone32) continue;
    const bool holds =
        static_cast<AOp>(in.op) == AOp::ContribPotential || (static_cast<AOp>(in.op) == AOp::ContribKeyed && in.b == 0);
    (holds ? potential : other)[k] = 1;
    if (holds && on.of(block[i]).empty()) always[k] = 1;
    if (static_cast<AOp>(in.op) == AOp::ContribIndirect) potential[k] = 1;  // (neither: every place stays)
  }
  for (const NodeEntry& e : table.entries) {
    const uint32_t k = e.row - D.nets;
    bool never = false;
    if (e.row >= D.nets && k < D.flows && !m.flows[k].port && !m.flows[k].probeOnly && !D.isDirect(k) &&
        !std::ranges::binary_search(D.branchDep[k], e.col))
      never = e.col == e.row ? always[k] && !other[k]
                             : (e.col == m.flows[k].pos || e.col == m.flows[k].neg) && other[k] && !potential[k];
    idle.push_back(never);
  }
  return idle;
}

// GpuLaneKernels::check: the module without all that is neither a contribution to a branch with an unknown of its own nor a call
// of $fatal or $error nor a $simparam that somebody has to answer.
static std::string emitCheck(Unit& x, const AmirModule& m, const CfgDeps& D, const StringInterner& strings,
                             const std::string& name, GpuLaneKernels& out) {
  std::vector<uint8_t> kept(m.body.insts.size(), 0);
  bool any = false;
  for (uint32_t i = 0; i < kept.size(); ++i) {
    const ir::Inst& in = m.body.insts[i];
    const AOp op = static_cast<AOp>(in.op);
    kept[i] = (isContribution(op) && D.branchOf(in) != kNone32) ||
              (op == AOp::SysTask && !x.opt.skipSysTasks &&
               (static_cast<SysTask>(in.a) == SysTask::Fatal || static_cast<SysTask>(in.a) == SysTask::Error)) ||
              (op == AOp::CallN && static_cast<Builtin>(in.a) == Builtin::Simparam && numberOrError(m, in));
    any |= kept[i] != 0;
  }
  if (!any) return "";
  const std::optional<AmirModule> part = onlyEffects(m, kept);
  if (!part) {
    out.check = out.resist, out.checkNodes = out.table.size();
    out.checkEntries = static_cast<uint32_t>(out.table.entries.size());
    return "";
  }
  CfgDeps deps(*part, true);
  deps.direct = directBranches(*part, deps, x.terminals);
  const NodeTable table = cfgNodeTable(*part, deps, strings);
  KernelEmitter lane(x, *part, deps, &table, Variant::NodesResist, name + "_check_lane", true, nullptr,
                     KernelEmitter::Device::Gpu);
  lane.textDefaults.resize(m.params.size());
  lane.emit();
  out.check = lane.fn, out.checkNodes = table.size(), out.checkEntries = static_cast<uint32_t>(table.entries.size());
  return lane.error;
}

// GpuLaneKernels::four of the lane kernel `lane` (KernelEmitter::Device::Batch); null: it cannot be.
static LLVMValueRef fourLanes(Unit& x, LLVMValueRef lane, bool resist, const std::string& name) {
  std::array<LLVMTypeRef, 13> types;
  types.fill(x.ptr), types[3] = x.f64;
  LLVMValueRef fn = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.i32, types.data(), types.size(), 0));
  auto given = [&](unsigned k) {
    return LLVMGetParam(fn, k);
  };
  LLVMValueRef none = LLVMConstNull(x.ptr), four = x.ci64(4);
  std::vector<LLVMValueRef> to{given(0), given(1), given(2), given(3), LLVMConstReal(x.f64, 0.0),
                               given(4), given(5), given(6), given(7), given(8),
                               given(9), none,     four,     x.ci64(0)};
  if (resist) to.erase(to.begin() + 8), to.erase(to.begin() + 6);  // no charges
  for (const GroupField& f : kGroupFields)
    to.push_back(f.offset == offsetof(vams_lane_env, analysis)   ? x.ci32(VAMS_SIM_DC)
                 : f.word                                        ? x.ci32(0)
                 : f.offset == offsetof(vams_lane_env, mfactor)  ? given(10)
                 : f.offset == kStatusField                      ? given(11)
                 : f.offset == offsetof(vams_lane_env, lim_next) ? given(12)
                                                                 : none);
  to.insert(to.end(), {nullptr, four});
  for (unsigned k = 0; k < types.size(); ++k)
    if (types[k] == x.ptr) x.attr(fn, k + 1, "noalias");
  std::string why;
  if (vectorizeLaneKernel(x, lane, 4, {fn, std::move(to), four, nullptr}, why)) return fn;
  LLVMDeleteFunction(fn);
  return nullptr;
}

std::expected<GpuLaneKernels, std::string> emitGpuLaneKernels(Unit& x, const AmirModule& given,
                                                              const StringInterner& strings, const std::string& name) {
  // The entry `limit` of a device of --emit=core asks what the calls of $limit are given; the points it makes are what all others get,
  // and there $limit is its argument. As a call it has a derivative of its own (CfgDeps::Aux::Limit), a lane more in every slope.
  const std::optional<AmirModule> limited = x.core ? withoutLimits(given) : std::nullopt;
  const AmirModule& m = limited ? *limited : given;
  CfgDeps deps(m, true);
  if (x.core) deps.direct = directBranches(m, deps, x.terminals);
  GpuLaneKernels out;
  out.table = cfgNodeTable(m, deps, strings);
  if (x.core) {
    CardOnly cardOnly(m);
    EntryTimes times(
        m, deps, looseValues(m, blocksOf(m.body), ir::Dominators(m.body, false)),
        [&](uint32_t v) { return cardOnly(v); }, true);
    equationTimes(m, times, out.table);
    times.tell(out.table);
  }
  const NodeTable& table = out.table;
  // A card at which the model calls $fatal or $error by itself is refused by `finish` (emitCheck): no evaluation has to ask again.
  std::optional<AmirModule> asked;
  if (x.core && !x.opt.coreMessages) {  // (--messages: what it says then is asked for)
    const std::vector<uint32_t> blockOf = blocksOf(m.body);
    const std::vector<uint8_t> byTheCard = blocksOfTheCard(m);
    std::vector<uint8_t> gone(m.body.insts.size(), 0);
    for (uint32_t i = 0; i < gone.size(); ++i)
      if (const ir::Inst& in = m.body.insts[i]; static_cast<AOp>(in.op) == AOp::SysTask)
        gone[i] = (static_cast<SysTask>(in.a) == SysTask::Fatal || static_cast<SysTask>(in.a) == SysTask::Error) &&
                  byTheCard[blockOf[i]];
    if (std::ranges::contains(gone, 1)) asked = withoutEffects(m, gone);
  }
  const AmirModule& body = asked ? *asked : m;
  // The densities of the noise are for the few points where a simulator asks.
  std::optional<NoiseSplit> split;
  std::optional<CfgDeps> quietDeps;
  if (x.core && !table.noise.empty()) {
    std::vector<uint8_t> noisy(m.body.insts.size(), 0);
    for (uint32_t i = 0; i < noisy.size(); ++i)
      if (const ir::Inst& in = m.body.insts[i]; isContribution(static_cast<AOp>(in.op)))
        noisy[i] = std::ranges::any_of(
            deps.dep[in.c], [&](uint32_t u) { return deps.isAux(u) && deps.auxCol(u).kind == CfgDeps::Aux::Noise; });
    split = splitNoise(body, std::vector<uint8_t>(m.body.insts.size(), 0), noisy);
    if (split) quietDeps.emplace(split->quiet, true), quietDeps->direct = deps.direct;
    const CfgDeps seen = split ? CfgDeps(deps, {}, split->noise, !split->derivatives) : deps;
    KernelEmitter noise(x, split ? split->noise : body, seen, &table, Variant::NodesResist, name + "_noise_lane", true,
                        nullptr, KernelEmitter::Device::Gpu);
    if (split) noise.part = KernelEmitter::Part::Noise, noise.whole = &m;
    noise.textDefaults.resize(m.params.size());
    noise.emit();
    if (!noise.error.empty()) return std::unexpected(noise.error);
    out.noise = noise.fn, out.noiseGiven = cfgGiven(split ? split->noise : body);
  }
  const AmirModule& quiet = split ? split->quiet : body;
  const CfgDeps& own = split ? *quietDeps : deps;
  std::vector<uint32_t> limitsRead;
  auto isLimit = [](const ir::Inst& in) {
    return static_cast<AOp>(in.op) == AOp::CallOp && static_cast<Builtin>(in.a) == Builtin::Limit;
  };
  if (limited)
    for (const ir::Inst& in : given.body.insts)
      if (isLimit(in)) eachOperand(in, [&](uint32_t v) { limitsRead.push_back(v); });
  SetupPlan plan = gpuPlan(quiet, own, x.opt, x.core, std::move(limitsRead));
  for (uint32_t i = 0; limited && i < plan.is.size(); ++i)
    if (isLimit(given.body.insts[i])) plan.is[i] = 0;  // (a constant stands in its place)
  out.cache = plan.count;
  if (plan.count && !(out.setup = emitLaneSetup(x, quiet, own, table, plan, name + "_setup_lane")))
    return std::unexpected("the set-up of a GPU's kernels");
  // What is asked between the evaluations reads a part of the body.
  auto partOf = [&](const char* suffix, LLVMValueRef& fn, auto&& isKept, const AmirModule& of, const CfgDeps& itsDeps,
                    const NodeTable& itsTable, LLVMValueRef* four = nullptr) -> std::string {
    std::vector<uint8_t> kept(of.body.insts.size(), 0);
    for (uint32_t i = 0; i < kept.size(); ++i) kept[i] = isKept(of.body.insts[i]);
    if (std::ranges::none_of(kept, std::identity())) return "";
    const std::optional<AmirModule> part =
        onlyWith(of, plan.count ? plan.is : std::vector<uint8_t>(kept.size(), 0), kept);
    if (!part) return "";
    const bool slopes = std::ranges::any_of(part->body.insts, [](const ir::Inst& in) {
      return static_cast<AOp>(in.op) == AOp::CallOp && static_cast<Builtin>(in.a) == Builtin::Ddx;
    });
    const CfgDeps seen(itsDeps, {}, *part, !slopes);
    KernelEmitter lane(x, *part, seen, &itsTable, Variant::NodesResist, name + suffix, true, nullptr,
                       KernelEmitter::Device::Gpu);
    lane.plan = plan.count ? &plan : nullptr, lane.whole = &m, lane.fires = four == &out.fourStates || &fn == &out.say;
    lane.says = &fn == &out.say ? &out.messages : nullptr;
    lane.textDefaults.resize(m.params.size());
    lane.emit();
    fn = lane.fn;
    if (four && lane.error.empty() && cfgGroups(*part, seen, x.opt.skipSysTasks, true)) {
      KernelEmitter group(x, *part, seen, &itsTable, Variant::NodesResist, name + suffix + "_of_four", true, nullptr,
                          KernelEmitter::Device::Batch);
      group.plan = lane.plan, group.whole = &m, group.leavesState = group.fires = four == &out.fourStates;
      group.textDefaults.resize(m.params.size());
      group.emit();
      *four = group.error.empty()
                  ? fourLanes(x, group.fn, true, name + (four == &out.fourStates ? "_four_states" : "_four_limits"))
                  : nullptr;
      if (!LLVMGetFirstUse(group.fn)) LLVMDeleteFunction(group.fn);
    }
    return lane.error;
  };
  if (x.core) {
    if (limited) {
      CfgDeps all(given, true);
      all.direct = directBranches(given, all, x.terminals);
      const NodeTable withLimits = cfgNodeTable(given, all, strings);
      if (std::string error = partOf("_limits_lane", out.limits, isLimit, given, all, withLimits, &out.fourLimits);
          !error.empty())
        return std::unexpected(error);
    }
    auto isKnot = [&](const ir::Inst& in) {
      return static_cast<AOp>(in.op) == AOp::Store && quiet.core.knot(in.a);
    };
    auto isWatch = [&](const ir::Inst& in) {
      return static_cast<AOp>(in.op) == AOp::Store && quiet.core.asked(in.a) && !quiet.core.knot(in.a);
    };
    auto isState = [&](const ir::Inst& in) {
      return (static_cast<AOp>(in.op) == AOp::Store && !quiet.core.asked(in.a)) ||
             static_cast<AOp>(in.op) == AOp::SysTask;
    };
    if (std::string error = partOf("_states_lane", out.states, isState, quiet, own, table, &out.fourStates);
        !error.empty())
      return std::unexpected(error);
    auto isValue = [&](const ir::Inst& in) {
      return x.opt.coreValues && static_cast<AOp>(in.op) == AOp::Store &&
             std::ranges::contains(quiet.outputs, in.a, &AmirModule::OutputVar::memory);
    };
    if (std::string error = partOf("_values_lane", out.values, isValue, quiet, own, table); !error.empty())
      return std::unexpected(error);
    for (uint32_t i = 0; x.opt.coreMessages && i < quiet.body.insts.size(); ++i)
      if (printsText(quiet.body.insts[i])) out.messages.push_back(i);
    auto isMessage = [&](const ir::Inst& in) {
      return x.opt.coreMessages && printsText(in);
    };
    if (std::string error = partOf("_say_lane", out.say, isMessage, quiet, own, table); !error.empty())
      return std::unexpected(error);
    if (std::string error = partOf("_watch_lane", out.watch, isWatch, quiet, own, table); !error.empty())
      return std::unexpected(error);
    if (std::string error = partOf("_knots_lane", out.knots, isKnot, quiet, own, table); !error.empty())
      return std::unexpected(error);
  }
  // What somebody else asks for is no part of an evaluation.
  const std::optional<AmirModule> plain = withoutAsked(quiet);
  const AmirModule& evaluated = plain ? *plain : quiet;
  for (const bool resist : {false, true}) {
    KernelEmitter lane(x, evaluated, own, &table, resist ? Variant::NodesResist : Variant::Nodes,
                       name + (resist ? "_eval_nodes_resist_lane" : "_eval_nodes_lane"), true, nullptr,
                       KernelEmitter::Device::Gpu);
    lane.plan = plan.count ? &plan : nullptr;
    lane.leavesState = !out.states;
    lane.textDefaults.resize(m.params.size());
    lane.emit();
    if (!lane.error.empty()) return std::unexpected(lane.error);
    (resist ? out.resist : out.nodes) = lane.fn;
  }
  if (x.core && cfgGroups(quiet, own, x.opt.skipSysTasks, true))
    for (const bool resist : {false, true}) {
      if (resist && bodySize(quiet) > kManySums) break;  // as long to compile as all else, for operating points alone
      KernelEmitter lane(x, evaluated, own, &table, resist ? Variant::NodesResist : Variant::Nodes,
                         name + "_lane_of_four", true, nullptr, KernelEmitter::Device::Batch);
      lane.plan = plan.count ? &plan : nullptr;
      lane.leavesState = !out.states;
      lane.textDefaults.resize(m.params.size());
      lane.emit();
      (resist ? out.fourResist : out.four) =
          lane.error.empty() ? fourLanes(x, lane.fn, resist, name + (resist ? "_four_resist" : "_four")) : nullptr;
      if (!LLVMGetFirstUse(lane.fn)) LLVMDeleteFunction(lane.fn);
    }
  if (x.core) {
    if (table.size() <= 64) {
      CardPattern pattern(quiet, own, plan);
      out.restRows = pattern.atRest(), out.restOps = std::move(pattern.ops), out.restSets = std::move(pattern.sets);
    }
    currentsAndTwins(m, deps, out), out.idle = idleEntries(m, deps, out.table),
                                    out.straight = straightInTheUnknowns(body);
    if (std::string error = emitCheck(x, m, deps, strings, name, out); !error.empty()) return std::unexpected(error);
  }
  return out;
}

std::expected<LLVMValueRef, std::string> emitCfgPointKernel(Unit& x, const AmirModule& m, const std::string& name,
                                                            const std::vector<std::string>& textDefaults) {
  CfgDeps deps(m, false);
  KernelEmitter point(x, m, deps, nullptr, Variant::Point, name + "_eval_point");
  point.textDefaults = textDefaults;
  point.emit();
  point.finishPointCells(name);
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
                                                            const NoisePlan& plan, uint32_t carried) {
  CfgDeps deps(m, false, false, true);
  KernelEmitter fn(x, m, deps, nullptr, Variant::Point, name + "_eval_noise", false, &plan);
  fn.carried = carried;
  fn.textDefaults = textDefaults;
  fn.emit();
  if (!fn.error.empty()) return std::unexpected(fn.error);
  // Run a few times per operating point, never in an iteration: compile time matters more.
  finishKernel(x, m, fn.fn);
  if (bodySize(m) > kLongModel && !unwieldy(m)) x.attr(fn.fn, kColdFunction, "");
  return fn.fn;
}

LLVMValueRef emitCfgAcSources(Unit& x, const AmirModule& m, const NodeTable& table, const StringInterner& strings,
                              const std::string& name) {
  const size_t n = m.body.insts.size();
  std::vector<uint8_t> of(n, 0), driven(n, 0);  // depends on an ac_stim(); is a contribution of such
  for (bool changed = true; changed;) {
    changed = false;
    for (uint32_t i = 0; i < n; ++i) {
      const ir::Inst& in = m.body.insts[i];
      uint8_t now = static_cast<AOp>(in.op) == AOp::CallN && static_cast<Builtin>(in.a) == Builtin::AcStim;
      eachOperand(in, [&](uint32_t v) { now |= of[v]; });
      if (now == of[i]) continue;
      of[i] = 1, driven[i] = isContribution(static_cast<AOp>(in.op)), changed = true;
    }
  }
  std::optional<NoiseSplit> split = splitNoise(m, std::vector<uint8_t>(n, 0), driven, true);
  if (!split) return nullptr;
  DiagSink scratch(nullptr);
  PassContext ctx{scratch};
  runDce(split->noise, ctx);
  const NodeTable own = cfgNodeTableOf(split->noise, strings);
  if (own.ac.size() != table.ac.size()) return nullptr;
  for (size_t k = 0; k < own.ac.size(); ++k)
    if (own.ac[k].pos != table.ac[k].pos || own.ac[k].neg != table.ac[k].neg || own.ac[k].name != table.ac[k].name)
      return nullptr;
  const CfgDeps deps(split->noise, true);
  KernelEmitter kernel(x, split->noise, deps, &own, Variant::NodesResist, name + "_ac");
  kernel.part = KernelEmitter::Part::Stimuli;
  kernel.emit();
  if (!kernel.error.empty()) return nullptr;
  finishKernel(x, m, kernel.fn);
  LLVMValueRef fn = observeThrough(x, own, kernel.fn, name + "_ac_sources", false);
  LLVMSetLinkage(fn, LLVMInternalLinkage);
  return fn;
}

std::expected<LLVMValueRef, std::string> emitCfgSmallSignalKernel(Unit& x, const AmirModule& m, const std::string& name,
                                                                  const std::vector<std::string>& textDefaults) {
  CfgDeps deps(m, false, true);
  KernelEmitter ss(x, m, deps, nullptr, Variant::SmallSignal, name + "_eval_small_signal");
  ss.textDefaults = textDefaults;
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
  KernelEmitter fn(x, setup, deps, nullptr, Variant::Setup, name + "_param_setup");
  fn.emit();
  if (!fn.error.empty()) return std::unexpected(fn.error);
  finishKernel(x, setup, fn.fn);
  return fn.fn;
}

}  // namespace vams::be
