// AMIR -> LLVM IR -> object code, in memory. See vams/backend/codegen.h for the shape of
// what is emitted and runtime/vams_model.h for the ABI.
//
// The kernels are in cfg_kernel.cpp; this file has the descriptor and what goes into a unit.
// The OSDI interface built on them is in osdi.cpp; what the files share, in llvm_unit.h.
#include <chrono>
#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <mutex>

#include "../../runtime/vams_device.h"
#include "../ir/amir_rebuild.h"
#include "vams/base/pair_table.h"
#include "llvm_unit.h"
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

const char* mathIntrinsic(Builtin b) {
  return b == Builtin::Sqrt ? "llvm.sqrt" : b == Builtin::Abs ? "llvm.fabs" : nullptr;
}

}  // namespace be

using namespace be;

namespace {

// vams_model_<name>: see runtime/vams_model.h. EXTEND(abi). Either part may be absent.
struct ParamInfo {
  double lo = 0, hi = 0;
  uint32_t flags = 0;  // VAMS_PARAM_*
};
ParamInfo paramInfo_(const HModule* h, uint32_t i) {
  ParamInfo p;
  if (!h || i >= h->params.size()) return p;
  const HParam& hp = h->params[i];
  if (hp.type == Type::Integer) p.flags |= VAMS_PARAM_INTEGER;
  if (hp.type == Type::Long) p.flags |= VAMS_PARAM_LONG;
  if (hp.type == Type::String) p.flags |= VAMS_PARAM_STRING;
  if (hp.range.present && !hp.range.loExpr.valid() && !hp.range.hiExpr.valid()) {  // else the set-up checks it
    p.flags |= 2u | (hp.range.loInclusive ? 4u : 0u) | (hp.range.hiInclusive ? 8u : 0u);
    p.lo = hp.range.lo;
    p.hi = hp.range.hi;
  }
  return p;
}
struct AnalogPart {
  LLVMValueRef setup = nullptr, nodes = nullptr, nodesResist = nullptr, nodesBatch = nullptr;
  const HModule* hir = nullptr;
  const AmirModule* source = nullptr;                   // the module as lowered: names, counts, defaults
  const NodeTable* nodeTable = nullptr;                 // the node form; null without one
  LLVMValueRef point = nullptr, smallSignal = nullptr;  // eval_point, eval_small_signal
  LLVMValueRef noise = nullptr;                         // eval_noise (with noisePlan), or null
  NoisePlan noisePlan;
  uint32_t pointState = 0;
  bool needsEnv = false;                        // the kernels call the run-time library
  std::string pointMissing, nodesMissing;       // why there is no eval_point / no node form
  const std::vector<double>* abstol = nullptr;  // per net and flow (ModelInput)
  const std::vector<double>* nodeset = nullptr;
  const ModelInput* input = nullptr;  // the published tables (ABI 13)
  LLVMValueRef paramSetup = nullptr;  // <m>_param_setup, or null
  uint32_t cache = 0;                 // doubles of what setup computes
  LLVMValueRef setupEnv = nullptr;    // setup with a vams_env, or null
};
LLVMValueRef emitDescriptor(Unit& x, const std::string& name, const StringInterner& strings, const AnalogPart& a,
                            vams_dev_layout* devOut, LLVMValueRef eventModel = nullptr) {
  LLVMValueRef null = LLVMConstNull(x.ptr);
  auto fnOrNull = [&](LLVMValueRef f) {
    return f ? f : null;
  };
  // The names, counts and defaults come from the module as lowered (`am`): a module that
  // only has the point form has no kernel plan.
  const AmirModule* am = a.source;
  Texts texts(x);
  std::vector<uint32_t> nodeAt, paramAt, metaAt;
  std::vector<std::array<uint32_t, 3>> opvarAt;  // name, desc, units
  const std::vector<Opvars::Var> outputs =
      am && a.nodeTable ? opvarsOf(*am, *a.nodeTable).vars : std::vector<Opvars::Var>();
  if (am) {
    const size_t nets = am->nets.size(), nodes = a.nodeTable ? a.nodeTable->size() : nets + am->flows.size();
    for (size_t i = 0; i < nodes; ++i)
      nodeAt.push_back(texts.put(a.nodeTable ? std::string_view(a.nodeTable->names[i])
                                 : i < nets  ? strings.str(am->nets[i])
                                             : std::string_view("flow" + std::to_string(i - nets))));
    for (Symbol s : am->params) paramAt.push_back(texts.put(strings.str(s)));
    auto written = [&](Symbol s) {
      return texts.put(s.valid() ? strings.str(s) : std::string_view());
    };
    for (const Opvars::Var& v : outputs)
      opvarAt.push_back({written(v.memory->name), written(v.desc), written(v.units)});
    if (a.input)
      for (const ModelInput::Meta& r : a.input->meta)
        metaAt.insert(metaAt.end(), {texts.put(r.kind), texts.put(r.name), r.hasDesc ? texts.put(r.desc) : kNone32,
                                     r.hasUnits ? texts.put(r.units) : kNone32});
  }
  const uint32_t numNets = am ? static_cast<uint32_t>(am->nets.size()) : 0,
                 numContribs = am ? contributionCount(*am) : 0;
  LLVMValueRef defaults = null, contribs = null;
  if (am) defaults = x.table(am->paramDefaults, ".defaults", 8);
  if (numContribs != 0) {
    std::vector<vams_contribution> e;
    for (const ir::Inst& in : am->body.insts) {
      AOp op = static_cast<AOp>(in.op);
      if (op != AOp::ContribFlow && op != AOp::ContribPotential) continue;
      e.push_back(
          {op == AOp::ContribFlow, static_cast<int32_t>(in.a), static_cast<int32_t>(in.b)});  // kNone32 is -1: ground
    }
    contribs = x.table(e, ".contribs", 4);
  }
  // Node form: which nets are ports, the Jacobian pattern, parameter types and ranges.
  LLVMValueRef nodeFlags = null, entries = null, paramInfo = null, missing = null, nodeNames = null, flows = null,
               pointMissing = null, stateInit = null;
  uint32_t terminals = 0, nodeFormFlags = 0, numEntries = 0, numNodes = numNets, numFlows = 0, numImplicit = 0,
           numState = 0;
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
      numFlows = static_cast<uint32_t>(am->flows.size());  // the point form's unknowns: nets, then the flows
      numNodes = numNets + numFlows;
    }
    {
      std::vector<uint8_t> e;
      for (uint32_t i = 0; i < numNodes; ++i) {
        uint32_t flags = i < terminals ? 1u : 0u;  // VAMS_NODE_*
        if (t)
          flags |= (t->resist[i] ? 2u : 0u) | (t->react[i] ? 4u : 0u) |
                   (i >= t->nets && i < t->nets + t->flows ? 8u : 0u) | (i >= t->nets + t->flows ? 16u : 0u);
        e.push_back(static_cast<uint8_t>(flags));
      }
      nodeFlags = x.table(e, ".node_flags", 1);
      nodeNames = texts.addresses(nodeAt, ".node_names");
    }
    if (t && !t->entries.empty()) {
      std::vector<vams_jacobian_entry> e;
      for (const NodeEntry& en : t->entries) {
        uint32_t flags = (en.resist ? 1u : 0u) | (en.react ? 2u : 0u) |
                         (en.resist ? uint32_t(idx(en.resistTime)) << 4 : 0u) |
                         (en.react ? uint32_t(idx(en.reactTime)) << 6 : 0u);  // VAMS_JAC_*
        e.push_back({en.row, en.col, flags});
      }
      entries = x.table(e, ".jac_entries", 4);
      numEntries = static_cast<uint32_t>(t->entries.size());
    }
    if (t)
      nodeFormFlags = (t->constResist ? 1u : 0u) | (t->constReact ? 2u : 0u) | (t->oneByOne ? 4u : 0u);  // VAMS_NODES_*
    const std::vector<AmirModule::FlowBranch>& flowBranches = t ? t->flowBranches : am->flows;
    std::vector<vams_flow> branches;
    for (const AmirModule::FlowBranch& f : flowBranches)
      branches.push_back({static_cast<int32_t>(f.pos), static_cast<int32_t>(f.neg),
                          f.probeOnly ? VAMS_FLOW_PROBE_ONLY : 0u});  // kNone32 is -1: ground
    flows = x.table(branches, ".flows", 4);
    if (!am->params.empty()) {
      std::vector<vams_param_info> e;
      // A parameter the structure depends on (a generate condition, an array bound), and one whose
      // value was used at compile time and that the code does not read: a card may not change it.
      std::vector<uint8_t> read(am->params.size(), 0);
      for (const ir::Inst& in : am->body.insts)
        if (static_cast<AOp>(in.op) == AOp::Param && in.a < read.size()) read[in.a] = 1;
      if (a.paramSetup)  // another parameter's default reads it: the set-up code follows a change
        for (const ir::Inst& in : am->setup[0].body.insts)
          if (static_cast<AOp>(in.op) == AOp::Param && in.a < read.size()) read[in.a] = 1;
      for (uint32_t i = 0; i < am->params.size(); ++i) {
        ParamInfo pi = paramInfo_(a.hir, i);
        const HParam* declared = a.hir && i < a.hir->params.size() ? &a.hir->params[i] : nullptr;
        if (declared && declared->shape) pi.flags |= VAMS_PARAM_STRUCTURE;
        if ((pi.flags & VAMS_PARAM_STRUCTURE) || (!read[i] && (!declared || declared->compileTime)))
          pi.flags |= VAMS_PARAM_SHAPE;
        e.push_back({pi.lo, pi.hi, pi.flags, 0});
      }
      paramInfo = x.table(e, ".param_info", 8);
    }
    if (!a.point && !a.pointMissing.empty()) pointMissing = x.cstring(a.pointMissing);
    // The state after a reset: the memory variables' initial values, then the lengths of
    // the string variables (cfg_kernel.cpp: a string cell holds a pointer's bits, its
    // length is a cell after the memory), then the point form's own cells, zero. A string
    // cell's initial value is the address of a constant: the table is a struct of doubles
    // and pointers, 8 bytes each, that a host reads as doubles.
    {
      const uint32_t cells = am->memoryCells(), lengths = stringCells(*am);
      std::vector<LLVMValueRef> e(std::max<uint32_t>(std::max<uint32_t>(a.pointState, numState), cells + lengths),
                                  LLVMConstReal(x.f64, 0.0));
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
          LLVMValueRef init = LLVMConstStructInContext(x.c, e.data(), static_cast<unsigned>(e.size()),
                                                       1);  // packed: 8-byte elements, no padding
          stateInit = x.privateConstant(init, ".state_init");
          LLVMSetAlignment(stateInit, 8);
        }
      }
    }
  }
  // ABI 5: the device contract's tables (runtime/vams_model.h).
  LLVMValueRef abstolTable = null, nodesetTable = null, chargeSites = null, limits = null, collapsible = null,
               noise = null, ac = null, opvars = null, textDefaults = null;
  uint32_t numChargeSites = 0, numLimits = 0, numCollapsible = 0, numNoise = 0, numAc = 0, numOpvars = 0,
           contractFlags = 0, numAcDyn = 0, numAcDynSites = 0;
  LLVMValueRef acDyn = null;
  if (am) {
    const NodeTable* t = a.nodeTable;
    auto node = [](uint32_t n) {
      return n == kNone32 ? VAMS_GROUND : n;
    };
    auto i32s = [&](std::initializer_list<LLVMValueRef> v) {
      std::vector<LLVMValueRef> f(v);
      return LLVMConstStructInContext(x.c, f.data(), static_cast<unsigned>(f.size()), 0);
    };
    auto array = [&](std::vector<LLVMValueRef>& e, const char* label) {
      return e.empty() ? null : x.privateConstant(LLVMConstArray2(LLVMTypeOf(e[0]), e.data(), e.size()), label);
    };
    {
      std::vector<double> tol, set;
      for (uint32_t i = 0; i < numNodes; ++i) {
        bool flow = t && i >= t->nets && i < t->nets + t->flows, implicit = t && i >= t->nets + t->flows;
        double v = a.abstol && i < a.abstol->size() && !implicit ? (*a.abstol)[i]
                   : implicit                                    ? 0.0
                   : flow                                        ? 1e-12
                                                                 : 1e-6;
        double n = a.nodeset && i < a.nodeset->size() && !implicit ? (*a.nodeset)[i] : std::nan("");
        tol.push_back(v);
        set.push_back(n);
      }
      abstolTable = x.table(tol, ".node_abstol", 8);
      nodesetTable = x.table(set, ".node_nodeset", 8);
    }
    if (t) {
      std::vector<vams_charge_site> charges;
      for (uint32_t i = 0; i < t->size(); ++i)
        if (t->react[i]) charges.push_back({i, 1, VAMS_SITE_LTE, 0});
      numChargeSites = static_cast<uint32_t>(charges.size());
      chargeSites = x.table(charges, ".charge_sites", 4);
      std::vector<LLVMValueRef> e;
      for (const NodeTable::Limit& l : t->limits)
        e.push_back(i32s({x.cstring(l.function), x.ci32(l.kind), x.ci32(l.nargs)}));
      numLimits = static_cast<uint32_t>(e.size());
      limits = array(e, ".limits");
      e.clear();
      std::vector<vams_collapsible> shorts;
      for (const NodeTable::Collapsible& c : t->collapsible)
        shorts.push_back({c.node, node(c.into), c.flow, c.direct ? uint32_t(VAMS_COLLAPSE_FLOW) : 0u});
      numCollapsible = static_cast<uint32_t>(shorts.size());
      collapsible = x.table(shorts, ".collapsible", 4);
      for (const NodeTable::Source& n : t->noise)
        e.push_back(
            i32s({x.cstring(n.name), x.ci32(node(n.pos)), x.ci32(node(n.neg)), x.ci32(n.kind), x.ci32(n.site)}));
      numNoise = static_cast<uint32_t>(e.size());
      noise = array(e, ".noise");
      e.clear();
      for (const NodeTable::Source& n : t->ac)
        e.push_back(i32s({x.cstring(n.name), x.ci32(node(n.pos)), x.ci32(node(n.neg))}));
      numAc = static_cast<uint32_t>(e.size());
      ac = array(e, ".ac");
      std::vector<vams_ac_dyn> delays;
      for (const NodeTable::Dyn& dy : t->dyn) delays.push_back({dy.row, dy.col, dy.site, 0});
      numAcDyn = static_cast<uint32_t>(delays.size());
      numAcDynSites = t->dynSites;
      acDyn = x.table(delays, ".ac_dyn", 4);
      if (!t->oneByOne && !a.needsEnv) contractFlags |= VAMS_FLAG_BATCH_OK;
    }
    // Op-vars: the variables the compiled model keeps in its state (scalar numbers); see the notes.
    if (t) {
      std::vector<LLVMValueRef> e;
      for (size_t k = 0; k < outputs.size(); ++k) {
        const AmirModule::MemoryVar& mv = *outputs[k].memory;
        e.push_back(i32s({texts.at(opvarAt[k][0]), texts.at(opvarAt[k][1]), texts.at(opvarAt[k][2]), x.ci32(mv.first),
                          x.ci32(mv.type == Type::Integer ? VAMS_PARAM_INTEGER : 0u)}));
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
      if ((op == AOp::CallN || op == AOp::CallOp) && (bi == Builtin::Simparam || bi == Builtin::SimparamStr))
        contractFlags |= VAMS_FLAG_SIMPARAM;
      if ((op == AOp::SysQuery || op == AOp::CallN) && (bi == Builtin::Temperature || bi == Builtin::Vt))
        contractFlags |= VAMS_FLAG_TEMPERATURE;
      if (op == AOp::CallN && bi == Builtin::Mfactor) contractFlags |= VAMS_FLAG_MFACTOR;
    }
  }
  vams_dev_counts counts{};
  counts.params = am ? static_cast<uint32_t>(am->params.size()) : 0;
  counts.cache = a.cache;
  counts.state = numState;
  counts.limits = numLimits;
  counts.nodes = numNodes;
  counts.entries = numEntries;
  counts.noise = numNoise;
  counts.ac = numAc;
  counts.flows = numFlows;
  counts.collapsible = numCollapsible;
  // (a `ddt` has a state slot, but nothing of its history is kept in this form)
  const uint32_t opSites =
      am && a.needsEnv && (x.opt.emit != EmitKind::Osdi || cfgEnvUse(*am, x.opt.skipSysTasks).ops) ? am->numStates : 0;
  counts.op_sites = opSites;
  counts.terminals = terminals;
  counts.ac_dyn = numAcDyn;
  counts.ac_dyn_sites = numAcDynSites;
  counts.simparams = am && a.needsEnv ? static_cast<uint32_t>(cfgSimparams(*am).size()) : 0;
  if (const CfgEnvUse use = am ? cfgEnvUse(*am, x.opt.skipSysTasks) : CfgEnvUse{};
      x.opt.emit == EmitKind::Osdi &&
      am)  // thousands of instances in memory of a simulator that never frees one (vams_device.h)
    counts.share = VAMS_DEV_SHARE | (!a.nodeTable || a.nodeTable->readsRow ? VAMS_DEV_SHARE_ROW : 0u) |
                   (use.ctx       ? 0u
                    : use.numbers ? VAMS_DEV_NO_CTX | VAMS_DEV_SIMPARAM
                                  : VAMS_DEV_NO_CTX) |
                   (a.nodeTable && a.nodeTable->observed ? VAMS_DEV_OBSERVED : 0u) |
                   (a.nodeTable && !a.nodeTable->reactPlace.empty() ? VAMS_DEV_DENSE_REACT : 0u);
  counts.card_cache = a.nodeTable ? a.nodeTable->cardCache : 0;
  const vams_dev_layout devLayout = vams_dev_layout_of(&counts);
  if (devOut) *devOut = devLayout;
  LLVMValueRef contract = LLVMGetNamedGlobal(x.mod, "vams_dev_contract");
  if (!contract) {
    contract = LLVMAddGlobal(x.mod, x.i8, "vams_dev_contract");  // runtime/vams_device.c (libvamsdev.a)
    LLVMSetVisibility(contract, LLVMHiddenVisibility);
  }

  std::vector<LLVMValueRef> fields{
      x.ci32(VAMS_ABI_VERSION), x.ci32(x.target.vectorWidth),
      x.cstring(name.substr(0, name.size() - x.opt.symbolSuffix.size())), x.ci32(numNets),
      x.ci32(am ? am->params.size() : 0), x.ci32(numContribs), x.ci32(a.cache),
      x.ci32((x.opt.freezeParams ? 1u : 0u) | (a.needsEnv ? 2u : 0u) | contractFlags),  // VAMS_FLAG_*
      x.ci32(0),
      numNets ? nodeNames : null,  // the first of the nodes
      texts.addresses(paramAt, ".params"), defaults, contribs, fnOrNull(a.setup), x.ci32(terminals), x.ci32(numEntries),
      x.ci32(nodeFormFlags), x.ci32(0), nodeFlags, entries, paramInfo, missing, fnOrNull(a.nodes),
      fnOrNull(a.nodesResist), fnOrNull(a.nodesBatch), x.ci32(numNodes), x.ci32(numFlows), x.ci32(numImplicit),
      x.ci32(numState), nodeNames, flows, x.ci32(a.point ? a.pointState : 0), x.ci32(opSites), pointMissing,
      fnOrNull(a.point), stateInit,
      // ABI 5
      x.cstring(VAMS_CONTRACT_VERSION), am ? contract : null, x.ci32(devLayout.card_size), x.ci32(devLayout.inst_size),
      x.ci32(numChargeSites), x.ci32(numLimits), x.ci32(numCollapsible), x.ci32(numNoise), x.ci32(numAc),
      x.ci32(numOpvars), abstolTable, nodesetTable, chargeSites, limits, collapsible, noise, ac, opvars,
      null,  // param_desc: no attributes from the front end yet
      null,  // param_units
      textDefaults, fnOrNull(a.paramSetup), x.ci32(numAcDyn), x.ci32(numAcDynSites), acDyn,
      // ABI 6
      eventModel ? eventModel : null,
      // ABI 10
      fnOrNull(a.smallSignal)};
  {  // ABI 11: the noise generators (cfgNoisePlan) and eval_noise
    const NoisePlan& np = a.noisePlan;
    auto record = [&](std::initializer_list<LLVMValueRef> v) {
      std::vector<LLVMValueRef> f(v);
      return LLVMConstStructInContext(x.c, f.data(), static_cast<unsigned>(f.size()), 0);
    };
    std::vector<LLVMValueRef> gens, sites;
    if (a.noise) {
      for (const NoisePlan::Gen& g : np.gens)
        gens.push_back(record({x.cstring(g.row), x.cstring(g.col), x.ci32(g.key), x.ci32(g.source)}));
      for (const NoisePlan::Site& st : np.sites) {
        std::vector<LLVMValueRef> bytes;
        for (uint8_t v : st.isString) bytes.push_back(LLVMConstInt(x.i8, v, 0));
        LLVMValueRef kinds =
            bytes.empty() ? null
                          : x.privateConstant(LLVMConstArray2(x.i8, bytes.data(), bytes.size()), ".noise_cell_string");
        sites.push_back(record({x.ci32(st.kind), x.ci32(st.firstCell),
                                x.ci32(static_cast<uint32_t>(st.isString.size())), x.ci32(0), kinds}));
      }
    }
    auto table = [&](std::vector<LLVMValueRef>& e, const char* label) {
      return e.empty() ? null : x.privateConstant(LLVMConstArray2(LLVMTypeOf(e[0]), e.data(), e.size()), label);
    };
    fields.push_back(x.ci32(a.noise ? static_cast<uint32_t>(np.gens.size()) : 0));
    fields.push_back(x.ci32(a.noise ? static_cast<uint32_t>(np.keys.size()) : 0));
    fields.push_back(x.ci32(a.noise ? static_cast<uint32_t>(np.sites.size()) : 0));
    fields.push_back(x.ci32(a.noise ? np.cells : 0));
    fields.push_back(table(gens, ".noise_gens"));
    fields.push_back(table(sites, ".noise_sites"));
    fields.push_back(fnOrNull(a.noise));
  }
  {  // ABI 13: ddt$k's tolerances and the desc/units rows
    const std::vector<double> tol = a.input && am ? a.input->ddtAbstol : std::vector<double>();
    fields.push_back(x.ci32(static_cast<uint32_t>(tol.size())));
    fields.push_back(x.ci32(static_cast<uint32_t>(metaAt.size() / 4)));
    fields.push_back(x.table(tol, ".ddt_abstol", 8));
    fields.push_back(texts.addresses(metaAt, ".meta"));
  }
  {  // ABI 14: the GPU images are objects of their own (compileGpuBlob); here, their addresses
    std::vector<LLVMValueRef> images;
    LLVMValueRef why = LLVMConstNull(x.ptr);
    if (am && !x.opt.gpu.empty()) {
      const std::vector<GpuGap> gaps = gpuGaps(*am, x.opt, strings);
      if (!gaps.empty())
        why = x.cstring(gpuGapText(gaps));
      else
        for (size_t k = 0; k < x.opt.gpu.size(); ++k) {
          LLVMValueRef image = LLVMAddGlobal(x.mod, x.i8, gpuImageSymbol(name, k).c_str());
          LLVMSetVisibility(image, LLVMHiddenVisibility);
          images.push_back(image);
        }
    }
    std::vector<LLVMValueRef> simparams;  // ABI 15
    if (am && (!images.empty() || a.needsEnv))
      for (const std::string& s : cfgSimparams(*am)) simparams.push_back(x.cstring(s));
    fields.push_back(x.ci32(static_cast<uint32_t>(images.size())));
    fields.push_back(x.ci32(static_cast<uint32_t>(simparams.size())));
    fields.push_back(images.empty()
                         ? LLVMConstNull(x.ptr)
                         : x.privateConstant(LLVMConstArray2(x.ptr, images.data(), images.size()), ".gpu_images"));
    fields.push_back(why);
    fields.push_back(simparams.empty()
                         ? LLVMConstNull(x.ptr)
                         : x.privateConstant(LLVMConstArray2(x.ptr, simparams.data(), simparams.size()), ".simparams"));
  }
  {  // ABI 16: the layout of cards and instances, all of uint32_t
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

uint32_t contributionCount(const AmirModule& m) {
  uint32_t n = 0;
  for (const ir::Inst& i : m.body.insts)
    n += static_cast<AOp>(i.op) == AOp::ContribFlow || static_cast<AOp>(i.op) == AOp::ContribPotential;
  return n;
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
    auto has = [&](std::string_view f) {
      return ("," + t.features + ",").find("," + std::string(f) + ",") != std::string::npos;
    };
    t.avx2 = has("+avx2");
    t.avx512 = has("+avx512f") && has("+avx512dq") && has("+avx512vl");
    t.fma = has("+fma");
  } else {
    t.cpu = o.cpu;  // EXTEND(target): vector capabilities of other named CPUs
    t.avx512 = o.cpu == "x86-64-v4";
    t.avx2 = t.fma = t.avx512 || o.cpu == "x86-64-v3";
  }
  if (t.triple.starts_with("aarch64") || t.triple.starts_with("arm64")) t.fma = true;
  LLVMTargetRef target = nullptr;
  char* message = nullptr;
  if (LLVMGetTargetFromTriple(t.triple.c_str(), &target, &message))
    return std::unexpected("LLVM has no target for `" + t.triple + "`: " + takeMessage(message));
  unsigned widest = t.avx512 ? 8 : t.avx2 ? 4 : 2;
  t.vectorWidth = o.vectorWidth != 0 ? o.vectorWidth : widest;
  if (t.vectorWidth != 2 && t.vectorWidth != 4 && t.vectorWidth != 8)
    return std::unexpected(std::format("--vector-width must be 2, 4 or 8 (got {})", t.vectorWidth));
  return t;
}

namespace be {

std::unique_ptr<AmirModule> kernelModule(const AmirModule& m, const CodegenOptions& o) {
  if (!o.freezeParams && !o.fastMath) return nullptr;
  auto k = std::make_unique<AmirModule>(m);
  DiagSink scratch(nullptr);
  PassContext ctx{scratch};
  ctx.fp = o.fastMath ? FpModel::Fast : FpModel::Exact;
  if (o.freezeParams) {
    freezeParams(*k);
    runSimplify(*k, ctx);
    runFoldBranches(*k, ctx);
  }
  runSimplify(*k, ctx);
  runDce(*k, ctx);
  return k;
}

std::string describeNodeTable(const NodeTable& t) {
  static constexpr const char* kNames[] = {"const", "param", "temp", "bias"};
  std::string out, resist, react;
  for (uint32_t i = 0; i < t.size(); ++i) {
    if (t.resist[i]) resist += " " + t.names[i];
    if (t.react[i]) react += " " + t.names[i];
  }
  out += std::format(
      "  node form: {} nodes ({} nets, {} branch flows, {} implicit), {} Jacobian entries ({} resistive{}, {} "
      "reactive{})\n",
      t.size(), t.nets, t.flows, t.implicit, t.entries.size(), t.resistEntries,
      t.resistEntries && t.constResist ? ", none depends on the bias" : "", t.reactEntries,
      t.reactEntries && t.constReact ? ", none depends on the bias" : "");
  if (t.state) out += std::format("    state: {} cells\n", t.state);
  out += "    current into:" + (resist.empty() ? std::string(" -") : resist) + "\n";
  out += "    charge into:" + (react.empty() ? std::string(" -") : react) + "\n";
  for (const NodeEntry& e : t.entries) {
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
// VAMSC_REROLL=0: the straight-line kernels, which the re-rolled ones are compared with; all:
// re-rolled whatever the size and the gain (tests).
enum class Reroll : uint8_t { Off, WhereItPays, All };
Reroll rerolling() {
  const char* v = std::getenv("VAMSC_REROLL");
  return !v ? Reroll::WhereItPays : *v == '0' ? Reroll::Off : *v == 'a' ? Reroll::All : Reroll::WhereItPays;
}
// Per branch flow that is an unknown: its branch is a keyed one (RollInput::beside).
std::vector<uint8_t> flowsBeside(const AmirModule& m) {
  std::vector<uint8_t> beside(m.flows.size(), 0);
  for (const AmirModule::KeyedBranch& k : m.keyed)
    if (k.flow != kNone32) beside[k.flow] = 1;
  return beside;
}
// The slopes of the contributions of a NoiseBody by the noise calls, as further effects. False: one is not linear in a call.
bool addNoiseSlopes(AmirModule& open, NoiseBody& own, uint32_t firstSource, uint32_t firstCell,
                    uint32_t firstContribution) {
  using Slopes = std::vector<std::pair<uint32_t, uint32_t>>;  // (source, value), sorted
  std::vector<Slopes> slope(open.body.insts.size());
  const uint32_t firstSlope = firstContribution + static_cast<uint32_t>(own.contributions.size());
  bool linear = true;
  rebuildAmir(
      open,
      [&](AmirBuilder& b, const AmirModule& old, uint32_t i, uint32_t, const uint32_t* now) {
        const ir::Inst& in = old.body.insts[i];
        const ir::OpInfo& oi = kAmirOps[in.op];
        static const Slopes kNoSlopes;
        auto of = [&](ir::Operand kind, uint32_t v) -> const Slopes& {
          return (kind == ir::Operand::V || kind == ir::Operand::O) && v != kNone32 ? slope[v] : kNoSlopes;
        };
        const Slopes &p = of(oi.a, in.a), &q = of(oi.b, in.b), &r = of(oi.c, in.c);
        auto real = [&](AOp op, uint32_t x, uint32_t y = kNone32, uint32_t z = kNone32) {
          return b.value(op, Type::Real, x, y, z);
        };
        auto merge = [&](const Slopes& x, const Slopes& y, auto&& made) {  // made(value or kNone32, value or kNone32)
          Slopes out;
          for (size_t j = 0, k = 0; j < x.size() || k < y.size();) {
            const uint32_t s = std::min(j < x.size() ? x[j].first : kNone32, k < y.size() ? y[k].first : kNone32);
            const uint32_t a = j < x.size() && x[j].first == s ? x[j++].second : kNone32,
                           c = k < y.size() && y[k].first == s ? y[k++].second : kNone32;
            out.emplace_back(s, made(a, c));
          }
          return out;
        };
        const AOp op = static_cast<AOp>(in.op);
        if (op == AOp::Potential && in.a != kNone32 && in.a >= firstSource && in.a < firstCell)
          slope[i] = {{in.a - firstSource, b.constant(1.0)}};
        if (p.empty() && q.empty() && r.empty()) return;
        switch (op) {
          case AOp::Neg: slope[i] = merge(p, {}, [&](uint32_t t, uint32_t) { return real(AOp::Neg, t); }); break;
          case AOp::Add:
            slope[i] = merge(p, q, [&](uint32_t t, uint32_t u) {
              return t == kNone32 ? u : u == kNone32 ? t : real(AOp::Add, t, u);
            });
            break;
          case AOp::Sub:
            slope[i] = merge(p, q, [&](uint32_t t, uint32_t u) {
              return t == kNone32 ? real(AOp::Neg, u) : u == kNone32 ? t : real(AOp::Sub, t, u);
            });
            break;
          case AOp::Mul:
            linear &= p.empty() || q.empty();
            slope[i] = merge(p, q, [&](uint32_t t, uint32_t u) {
              return t != kNone32 ? real(AOp::Mul, t, now[in.b]) : real(AOp::Mul, now[in.a], u);
            });
            break;
          case AOp::Div:
            linear &= q.empty();
            slope[i] = merge(p, {}, [&](uint32_t t, uint32_t) {
              return real(AOp::Mul, t, real(AOp::Div, b.constant(1.0), now[in.b]));
            });
            break;
          case AOp::Select:
            slope[i] = merge(q, r, [&](uint32_t t, uint32_t u) {
              return real(AOp::Select, now[in.a], t == kNone32 ? b.zero() : t, u == kNone32 ? b.zero() : u);
            });
            break;
          case AOp::ContribFlow:
            for (const auto& [s, t] : r)
              if (in.a >= firstContribution) {
                b.effect(AOp::ContribFlow, firstSlope + static_cast<uint32_t>(own.slopes.size()), kNone32, t);
                own.slopes.emplace_back(in.a - firstContribution, s);
              }
            break;
          default: linear &= in.type != Type::Real; break;
        }
      },
      kNoReplacement);
  open.nets.resize(firstSlope + own.slopes.size(), open.name);
  return linear;
}
// A module made ready to be cut up (reroll.h): one block, a branch flow that is an unknown read like the potential of a
// net behind the nets, so that conditions can become selections, and a variable in memory as RollInput::memory says.
// Null: something in it does not allow that. With `noise`: NoiseBody.
std::optional<AmirModule> bodyToRoll(const AmirModule& m, const NoisePlan* noise = nullptr, NoiseBody* own = nullptr) {
  if (std::ranges::any_of(m.flows, &AmirModule::FlowBranch::port)) return std::nullopt;
  if (std::ranges::any_of(m.memory, [](const AmirModule::MemoryVar& v) {
        return v.count != 1 || v.type == Type::String || v.type == Type::Long;
      }))
    return std::nullopt;
  AmirModule open = m;
  open.setup.clear();
  const uint32_t firstStore = static_cast<uint32_t>(m.nets.size() + m.flows.size()),
                 firstLoad = static_cast<uint32_t>(m.params.size());
  open.nets.resize(firstStore + m.memory.size(), m.name);
  if (!m.memory.empty()) {
    open.params.resize(firstLoad + m.memory.size(), m.name),
        open.paramDefaults.resize(firstLoad + m.memory.size(), 0.0);
    // Every evaluation stores a variable once, after its last load, or never: a load sees the last accepted point.
    std::vector<uint8_t> stored(m.memory.size(), 0);
    const ir::Dominators after(m.body, true);
    for (uint32_t k = 0; k < m.body.blocks.size(); ++k)
      for (uint32_t i = m.body.blocks[k].first; i < m.body.blocks[k].first + m.body.blocks[k].count; ++i) {
        ir::Inst& in = open.body.insts[i];
        const AOp op = static_cast<AOp>(in.op);
        if (op != AOp::Load && op != AOp::Store) continue;
        if (stored[in.a] || (op == AOp::Store && !noise && !after.dominates(k, 0))) return std::nullopt;
        if (op == AOp::Load)
          in = ir::Inst{static_cast<uint8_t>(AOp::Param), in.type, in.flags, firstLoad + in.a, kNone32, kNone32};
        else if (stored[in.a] = 1; noise)
          in = open.body.insts[0];
        else
          in = ir::Inst{static_cast<uint8_t>(AOp::ContribFlow), in.type, in.flags, firstStore + in.a, kNone32, in.c};
      }
    open.memory.clear(), open.outputs.clear();
  }
  const uint32_t firstCell = noise ? firstStore + static_cast<uint32_t>(noise->sources.size()) : 0,
                 firstContribution = noise ? firstCell + noise->cells : 0;
  if (noise) {
    rebuildAmir(
        open,
        [&](AmirBuilder& b, const AmirModule& old, uint32_t i, uint32_t, const uint32_t* now) {
          if (noise->sourceOf[i] == kNone32) return;
          const NoisePlan::Site& site = noise->sites[noise->sourceOf[i]];
          for (uint32_t j = 0, cell = old.body.insts[i].b; j < site.isString.size(); ++j, cell = old.body.insts[cell].b)
            b.effect(AOp::ContribFlow, firstCell + site.firstCell + j, kNone32,
                     site.isString[j] ? b.constant(1.0) : now[old.body.insts[cell].a]);
        },
        [&](AmirBuilder& b, const AmirModule& old, uint32_t i, uint32_t, uint32_t, uint32_t c) {
          const AOp op = static_cast<AOp>(old.body.insts[i].op);
          if (noise->keyOf[i] != kNone32)
            return own->contributions.push_back(i),
                   b.effect(AOp::ContribFlow, firstContribution + static_cast<uint32_t>(own->contributions.size()) - 1,
                            kNone32, c);
          if (noise->sourceOf[i] != kNone32)
            return b.value(AOp::Potential, Type::Real, firstStore + noise->sourceOf[i]);
          const bool unasked = op == AOp::ContribFlow || op == AOp::ContribPotential || op == AOp::ContribKeyed ||
                               op == AOp::JacResist || op == AOp::JacReact;
          return op == AOp::Ddt || unasked ? b.zero() : kNone32;  // (ddt: 0 at an operating point)
        });
    open.nets.resize(firstContribution + own->contributions.size(), m.name);
  }
  DiagSink scratch(nullptr);
  PassContext ctx{scratch};
  for (ir::Inst& in : open.body.insts) {
    const AOp op = static_cast<AOp>(in.op);
    if (op == AOp::FlowUnknown)
      in = ir::Inst{static_cast<uint8_t>(AOp::Potential),        in.type, in.flags,
                    static_cast<uint32_t>(m.nets.size()) + in.a, kNone32, kNone32};
    else if (op == AOp::ContribKeyed && in.b == 1 && m.keyed[in.a].flow == kNone32)
      in = ir::Inst{
          static_cast<uint8_t>(AOp::ContribFlow), in.type, in.flags, m.keyed[in.a].pos, m.keyed[in.a].neg, in.c};
    else if (op == AOp::ContribKeyed && m.keyed[in.a].flow != kNone32)
      in = ir::Inst{static_cast<uint8_t>(in.b == 0 ? AOp::ContribPotential : AOp::ContribFlow),
                    in.type,
                    in.flags,
                    static_cast<uint32_t>(m.nets.size()) + m.keyed[in.a].flow,
                    kNone32,
                    in.c};
    else if (op == AOp::CallN && info(static_cast<Builtin>(in.a)).cls == BuiltinClass::Noise)
      in = open.body.insts[0];  // 0 but in eval_noise
  }
  runDce(open, ctx);  // the arguments of the noise calls
  if (!amirKernelGap(open).empty()) return std::nullopt;
  if (open.body.blocks.size() > 1) {  // what goes to a branch equation must do so at every evaluation
    const ir::Dominators after(open.body, true);
    PairTable flows;
    const std::vector<uint8_t> beside = flowsBeside(m);
    for (uint32_t k = 0; k < m.flows.size(); ++k)
      if (!beside[k]) flows.add(m.flows[k].pos, m.flows[k].neg);
    for (uint32_t k = 0; k < open.body.blocks.size(); ++k)
      for (uint32_t i = 0; i < open.body.blocks[k].count && !after.dominates(k, 0); ++i) {
        const ir::Inst& in = open.body.insts[open.body.blocks[k].first + i];
        if (static_cast<AOp>(in.op) == AOp::ContribPotential ||
            (static_cast<AOp>(in.op) == AOp::ContribFlow &&
             ((in.a >= m.nets.size() && in.a < firstStore) || flows.find(in.a, in.b) != PairTable::kNone)))
          return std::nullopt;
      }
  }
  runIfConvert(open, ctx);
  runSimplify(open, ctx);
  runDce(open, ctx);
  if (open.body.blocks.size() != 1 || !verifyAmir(open)) return std::nullopt;
  if (noise && !addNoiseSlopes(open, *own, firstStore, firstCell, firstContribution)) return std::nullopt;
  return open;
}
}  // namespace
}  // namespace be

std::string printKernelDump(const AmirModule& given, const CodegenOptions& o, const StringInterner& strings,
                            std::string& out) {
  const std::unique_ptr<AmirModule> changed = kernelModule(given, o);
  const AmirModule& m = changed ? *changed : given;
  if (const std::string gap = cfgKernelGap(m, o.skipSysTasks); !gap.empty()) return "code generation for " + gap;
  printAmir(m, strings, out);
  out += describeCfgBatch(m, strings, o.skipSysTasks);
  out += describeCfgNodeForm(m, strings);
  return {};
}

std::vector<uint8_t> be::instanceParams(const AmirModule& m, const HModule* hir, const StringInterner& strings) {
  std::vector<uint8_t> is(m.params.size(), 0);
  for (size_t i = 0; hir && i < is.size() && i < hir->params.size(); ++i) is[i] = hir->params[i].instance;
  if (std::ranges::contains(is, 1)) return is;
  static constexpr std::string_view kUsual[] = {"w",   "l",  "nf", "ng", "ad", "as",   "pd", "ps",   "nrd",
                                                "nrs", "sa", "sb", "sd", "sc", "area", "pj", "mult", "dtemp"};
  for (size_t i = 0; i < is.size(); ++i) {
    std::string name(strings.str(m.params[i]));
    for (char& ch : name) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    is[i] = std::ranges::contains(kUsual, name);
  }
  return is;
}

ObjectCode compileModels(std::span<const ModelInput> models, const StringInterner& strings, const CodegenOptions& o,
                         const TargetInfo& t, IrDump dump, bool wantObject) {
  initLlvm();
  Unit x(o, t);
  if (!models.empty()) x.tag = std::string(strings.str(models[0].name())) + o.symbolSuffix;
  std::vector<OsdiModel> osdiModels;
  for (const ModelInput& given : models) {
    ModelInput in = given;
    const std::string name = std::string(strings.str(in.name())) + o.symbolSuffix;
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
    // An OSDI library publishes the node form only; a module without one cannot be an OSDI device (yet).
    const bool osdi = o.emit == EmitKind::Osdi;
    AnalogPart analog;
    std::vector<std::string> textDefaults;
    NodeTable nodeTable;
    std::unique_ptr<AmirModule> changed;  // kernelModule
    std::unique_ptr<AmirModule>
        whole;  // the module with its memory in the order of the kernels' state (CfgNodeKernels::whole)
    LLVMValueRef observe = nullptr;
    x.terminals = osdi && !x.opt.testbenchDevice && in.analog && in.hir
                      ? portCount(in.hir, static_cast<uint32_t>(in.analog->nets.size()))
                      : kNone32;
    if (in.analog) {
      if ((changed = kernelModule(*in.analog, o))) in.analog = changed.get();
      analog.source = in.analog;
      analog.hir = in.hir;
      analog.abstol = &in.abstol;
      analog.nodeset = &in.nodeset;
      analog.input = &in;
      for (uint32_t i = 0; i < in.analog->params.size(); ++i) {
        const HParam* hp = in.hir && i < in.hir->params.size() ? &in.hir->params[i] : nullptr;
        textDefaults.push_back(hp && hp->value.type == Type::String ? std::string(strings.str(hp->value.s))
                                                                    : std::string());
      }
      // The parameter set-up code: dependent defaults and range checks at run time. A
      // module whose set-up code needs more than the card keeps its constant defaults.
      if (!in.analog->setup.empty() && rerolling() != Reroll::Off)
        analog.paramSetup = emitRolledParamSetup(x, in.analog->setup[0], name, rerolling() == Reroll::All);
      if (!in.analog->setup.empty() && !analog.paramSetup)
        if (auto fn = emitCfgSetupKernel(x, in.analog->setup[0], name)) analog.paramSetup = *fn;
      analog.needsEnv = cfgNeedsEnv(*in.analog, o.skipSysTasks);
      const std::string cfgGap = cfgKernelGap(*in.analog, o.skipSysTasks),
                        pointGap = cfgKernelGap(*in.analog, o.skipSysTasks, true);
      const bool wantPoint = !osdi && (o.pointKernel || o.emit == EmitKind::Executable);
      if (!cfgGap.empty()) {
        if (!(wantPoint && pointGap.empty())) return unsupported("code generation for " + cfgGap);
        analog.nodesMissing = "the node form of a module with " + cfgGap;
      }
      std::optional<RolledKernels> rolled;
      RollTarget target;
      const bool all = rerolling() == Reroll::All;
      const uint32_t lanes = std::max(x.target.vectorWidth, 1u);
      const size_t size = rollSize(*in.analog);
      const bool noisy = std::ranges::any_of(in.analog->body.insts, [](const ir::Inst& i) {
        return static_cast<AOp>(i.op) == AOp::CallN && info(static_cast<Builtin>(i.a)).cls == BuiltinClass::Noise;
      });
      RolledNoise rolledNoise;
      const std::vector<uint8_t> beside = flowsBeside(*in.analog);
      auto rollInput = [&](const AmirModule& open, std::span<const AmirModule::FlowBranch> flows, size_t nets) {
        return RollInput{open,
                         flows,
                         static_cast<uint32_t>(nets),
                         flows.empty() ? std::span<const uint8_t>() : beside,
                         in.analog->memory,
                         static_cast<uint32_t>(in.analog->params.size())};
      };
      // (An OSDI device leaves to an observer what no equation reads: splitObservers.)
      if (cfgGap.empty() && o.gpu.empty() && !(osdi && !in.analog->memory.empty()) && rerolling() != Reroll::Off &&
          (all || size * lanes >= 2000))
        if (auto open = bodyToRoll(*in.analog)) {
          const RollInput body = rollInput(*open, in.analog->flows, in.analog->nets.size());
          auto plan = planRoll(body, all);
          if (plan && !all && !worthRolling(*plan, size, lanes)) plan.reset();
          if (plan) {
            nodeTable = cfgNodeTableOf(*in.analog, strings);
            target =
                RollTarget{nodeTable.entries, nodeTable.nets, nodeTable.flows, nodeTable.implicit, nodeTable.state};
          }
          if (NoisePlan np; plan && noisy &&
                            !(np = cfgNoisePlan(*in.analog, strings))
                                 .empty()) {  // the kernels have to tell it, or they are of no use
            NoiseBody own;
            if (auto noise = bodyToRoll(*in.analog, &np, &own)) {
              const RollInput noiseBody = rollInput(*noise, {}, noise->nets.size());
              if (auto noisePlan = planRoll(noiseBody, true))
                if (auto r = emitRolledNoise(x, noiseBody, *noisePlan, own, *in.analog, np, nodeTable, strings, name))
                  rolledNoise = *r, analog.noisePlan = std::move(np);
            }
            if (!rolledNoise.sources) plan.reset();
          }
          if (plan)
            rolled = emitRolled(x, body, target, *plan, strings, name, osdi ? nullptr : rolledNoise.sources, !osdi);
          if (!rolled) rolledNoise = {};
        }
      if (rolled) {
        analog.cache = rolled->numCache;
        analog.nodeTable = &nodeTable;
        analog.setup = rolled->setup;
        analog.nodes = rolled->nodes;
        analog.nodesResist = rolled->resist;
        analog.nodesBatch = rolled->batch;
        if ((observe = rolledNoise.observe))
          nodeTable.observed = 1;  // (it writes no variable: the modules with any are not re-rolled here)
      } else if (cfgGap.empty()) {
        auto cfg = emitCfgNodeKernels(x, *in.analog, strings, name, !osdi, textDefaults, true,
                                      instanceParams(*in.analog, in.hir, strings));
        if (!cfg) return failed("the node kernels: " + cfg.error());
        nodeTable = std::move(cfg->table);
        analog.nodeTable = &nodeTable;
        observe = cfg->observe;
        if ((whole = std::move(cfg->whole))) analog.source = whole.get();
        analog.nodes = cfg->nodes;
        analog.nodesResist = cfg->resist;
        analog.nodesBatch = cfg->batch;
        analog.setup = cfg->setup;
        analog.setupEnv = cfg->setupEnv;
        analog.cache = nodeTable.cache;
      }
      // The point form, for a runner that integrates in time itself (executables).
      if (pointGap.empty() && wantPoint) {
        auto point = emitCfgPointKernel(x, *in.analog, name, textDefaults, strings);
        if (!point) return failed("the point kernel: " + point.error());
        analog.point = *point;
        analog.pointState = cfgPointState(*in.analog);
      } else {
        analog.pointMissing = !pointGap.empty() ? "the point form of a module with " + pointGap
                              : osdi            ? "not in an OSDI library"
                                                : "not asked for (--point-kernel)";
      }
      // The small-signal evaluation (an ac analysis: complex tangents), for executables and
      // the contract library (vams_contract.small_signal).
      if (pointGap.empty() && !osdi && o.smallSignal) {
        auto ss = emitCfgSmallSignalKernel(x, *in.analog, name, textDefaults, strings);
        if (!ss) return failed("the small-signal kernel: " + ss.error());
        analog.smallSignal = *ss;
      }
      // The noise generators (Device::noise): eval_noise, in every kind of output.
      if (rolledNoise.eval) {
        analog.noise = rolledNoise.eval;
      } else if (pointGap.empty() && noisy) {
        NoisePlan np = cfgNoisePlan(*analog.source, strings);
        if (!np.empty()) {
          auto nf =
              emitCfgNoiseKernel(x, *analog.source, name, textDefaults, strings, np, whole ? nodeTable.state : kNone32);
          if (!nf) return failed("the noise kernel: " + nf.error());
          analog.noise = *nf;
          analog.noisePlan = std::move(np);
        }
      }
    }
    vams_dev_layout devLayout{};
    LLVMValueRef part = nullptr;
    if (in.digital) {  // defined by its own object (addDigitalModels, digital_exe.cpp)
      part = LLVMAddGlobal(x.mod, x.i8, digitalPartSymbol(name).c_str());
      LLVMSetVisibility(part, LLVMHiddenVisibility);
    }
    LLVMValueRef descriptor = emitDescriptor(x, name, strings, analog, &devLayout, part);
    if (osdi) {
      auto model = emitOsdiModel(x, name, strings, *analog.source, nodeTable, devLayout, analog.needsEnv, in,
                                 descriptor, observe);
      if (!model) return unsupported(model.error());
      osdiModels.push_back(std::move(*model));
    }
  }
  ObjectCode code = finish(x, dump, wantObject);
  code.osdi = std::move(osdiModels);
  return code;
}

// A model with nothing but the event-driven digital part (digital_codegen.cpp).
LLVMValueRef be::emitDigitalDescriptor(Unit& x, const std::string& name, const StringInterner& strings,
                                       LLVMValueRef digital) {
  vams_dev_layout layout{};
  return emitDescriptor(x, name, strings, AnalogPart{}, &layout, digital);
}

ObjectCode compileRegistry(std::span<const std::string> names, const std::string& top, const CodegenOptions& o,
                           const TargetInfo& t, const TestbenchEmbed* tb, const TestbenchEmbed::Mixed* libraryMixed) {
  initLlvm();
  Unit x(o, t);
  x.tag = "registry";
  std::vector<LLVMValueRef> e;
  LLVMValueRef topModel = nullptr;
  for (const std::string& name : names) {
    e.push_back(LLVMAddGlobal(x.mod, x.i8, ("vams_model_" + name).c_str()));  // defined in another unit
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
    std::array<LLVMValueRef, 8> mv{program,    x.ci32(mx.memoryCells), x.ci32(0), sessionNew, linksFn, halfNew,
                                   sessionEnd, x.cstring(mx.model)};
    return LLVMConstStructInContext(x.c, mv.data(), static_cast<unsigned>(mv.size()), 0);
  };
  if (libraryMixed && libraryMixed->present) exported(mixedOf(*libraryMixed), "vams_library_mixed");
  // vams_testbench, member by member; `run` refers to libvamstb.a, so the linker takes it
  auto testbench = [&](auto& self, const TestbenchEmbed* tb) -> LLVMValueRef {
    LLVMValueRef null = LLVMConstNull(x.ptr);
    LLVMValueRef abstol = null;
    if (!tb->abstol.empty()) {
      std::vector<LLVMValueRef> e;
      for (double v : tb->abstol) e.push_back(LLVMConstReal(x.f64, v));
      abstol = x.privateConstant(LLVMConstArray2(x.f64, e.data(), e.size()), ".abstol");
    }
    auto cstr = [&](const std::string& s) {
      return x.cstring(s);
    };  // NUL-terminated
    std::array<LLVMTypeRef, 4> runParams{x.ptr, x.ptr, x.i32, x.ptr};
    LLVMValueRef run = LLVMGetNamedFunction(x.mod, "vams_run_testbench");
    if (!run) run = LLVMAddFunction(x.mod, "vams_run_testbench", LLVMFunctionType(x.i32, runParams.data(), 4, 0));
    std::vector<LLVMValueRef> counts, names, values, cardValues;
    for (const TestbenchEmbed::Card& card : tb->cards) {
      counts.push_back(x.ci32(card.settings.size()));
      for (const auto& [name, value] : card.settings)
        names.push_back(cstr(name)), values.push_back(LLVMConstReal(x.f64, value));
      for (double v : card.values) cardValues.push_back(LLVMConstReal(x.f64, v));
    }
    auto table = [&](LLVMTypeRef ty, std::vector<LLVMValueRef>& e, const char* label) {
      return e.empty() ? null : x.privateConstant(LLVMConstArray2(ty, e.data(), e.size()), label);
    };
    LLVMValueRef mixed = null;
    if (tb->mixed.present) mixed = x.privateConstant(mixedOf(tb->mixed), ".mixed");
    std::vector<LLVMValueRef> aliasNames, aliasTargets;
    for (const auto& [alias, target] : tb->aliases)
      aliasNames.push_back(cstr(alias)), aliasTargets.push_back(cstr(target));
    std::vector<LLVMValueRef> unknownNames;
    for (const auto& names3 : tb->unknownNames)
      for (const std::string& s : names3) unknownNames.push_back(cstr(s));
    std::vector<LLVMValueRef> nodesets;
    for (double v : tb->nodeset) nodesets.push_back(LLVMConstReal(x.f64, v));
    std::vector<LLVMValueRef> chargeSites, chargeAbstol;
    for (const ChargeSite& c : tb->charges) {
      chargeSites.push_back(x.ci32(c.kind)), chargeSites.push_back(x.ci32(c.state));
      chargeAbstol.push_back(LLVMConstReal(x.f64, c.abstol));
    }
    std::vector<LLVMValueRef> givenNames, givenValues, models, others;
    for (const auto* list : {&tb->given, &tb->set})
      for (const auto& [name, value] : *list)
        givenNames.push_back(cstr(name)), givenValues.push_back(LLVMConstReal(x.f64, value));
    for (const TestbenchEmbed& s : tb->structures) {
      models.push_back(LLVMAddGlobal(x.mod, x.i8, ("vams_model_" + top + s.suffix).c_str()));
      others.push_back(x.privateConstant(self(self, &s), ".structure"));
    }
    std::array<LLVMValueRef, 32> v{cstr(tb->text),
                                   cstr(tb->input),
                                   cstr(tb->title),
                                   tb->unsupported.empty() ? null : cstr(tb->unsupported),
                                   tb->diagnostics.empty() ? null : cstr(tb->diagnostics),
                                   abstol,
                                   x.ci32(tb->cards.size()),
                                   x.ci32(static_cast<uint32_t>(tb->structures.size())),
                                   table(x.i32, counts, ".card_settings"),
                                   table(x.ptr, names, ".card_names"),
                                   table(x.f64, values, ".card_setting_values"),
                                   table(x.f64, cardValues, ".card_values"),
                                   run,
                                   mixed,
                                   x.ci32(static_cast<uint32_t>(aliasNames.size())),
                                   x.ci32(static_cast<uint32_t>(tb->given.size())),
                                   table(x.ptr, aliasNames, ".alias_names"),
                                   table(x.ptr, aliasTargets, ".alias_targets"),
                                   table(x.ptr, unknownNames, ".unknown_names"),
                                   table(x.f64, nodesets, ".nodeset"),
                                   LLVMConstReal(x.f64, tb->timeUnit),
                                   LLVMConstReal(x.f64, tb->timePrecision),
                                   table(x.ptr, givenNames, ".given_names"),
                                   table(x.f64, givenValues, ".given_values"),
                                   table(x.ptr, models, ".structure_models"),
                                   table(x.ptr, others, ".structures"),
                                   x.ci32(static_cast<uint32_t>(tb->set.size())),
                                   x.ci32(0),
                                   x.ci32(static_cast<uint32_t>(tb->charges.size())),
                                   x.ci32(0),
                                   table(x.i32, chargeSites, ".charge_sites"),
                                   table(x.f64, chargeAbstol, ".charge_abstol")};
    return LLVMConstStructInContext(x.c, v.data(), static_cast<unsigned>(v.size()), 0);
  };
  if (topModel && tb) exported(testbench(testbench, tb), "vams_top_testbench");
  return finish(x, IrDump::None, true);
}

}  // namespace vams
