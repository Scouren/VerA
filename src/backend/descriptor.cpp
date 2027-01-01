// The descriptor of a model (descriptor.h): the tables the node form, the point form and the device contract publish.
// EXTEND(abi): a member of vams_model is set where its table is made.
#include "descriptor.h"

#include <algorithm>
#include <cmath>

#include "../../runtime/vams_device.h"
#include "struct_constant.h"

namespace vams {
namespace be {
namespace {

int32_t signedNet(uint32_t n) {  // ground is -1
  return static_cast<int32_t>(n);
}
uint32_t nodeOrGround(uint32_t n) {
  return n == kNone32 ? VAMS_GROUND : n;
}

class Descriptor {
 public:
  Descriptor(Unit& unit, const std::string& model, const StringInterner& interner)
      : x(unit), name(model), strings(interner), texts(unit) {}

  void analog(const AnalogPart& part);
  // The numbers of vams_model decide where a card and an instance keep things.
  vams_dev_layout layOut(const AnalogPart* a);
  LLVMValueRef emit(LLVMValueRef digital, const vams_dev_layout& layout);

 private:
  using Values = std::vector<LLVMValueRef>;

  // An array for a member and its length for another.
  template <class T, class E>
  void table(E* vams_model::* member, const std::vector<T>& e, const char* label, unsigned align) {
    d.address(member, x.table(e, label, align));
  }
  template <class E>
  void array(E* vams_model::* member, Values e, const char* label) {
    if (!e.empty()) d.address(member, x.privateConstant(LLVMConstArray2(LLVMTypeOf(e[0]), e.data(), e.size()), label));
  }
  LLVMValueRef record(std::initializer_list<LLVMValueRef> fields) const {
    Values f(fields);
    return LLVMConstStructInContext(x.c, f.data(), static_cast<unsigned>(f.size()), 0);
  }

  void collectTexts();
  void contributions();
  void nodes();
  void parameters();
  void initialState();
  void tolerances();
  void contractSites();
  void opVariables();
  void whatItReads();
  void kernels();
  void noiseGenerators();
  void published();
  void gpuImages();

  Unit& x;
  const std::string& name;
  const StringInterner& strings;
  StructConstant<vams_model> d;
  vams_model& n = d.numbers;

  const AnalogPart* a = nullptr;
  const AmirModule* m = nullptr;
  const NodeTable* t = nullptr;
  const HModule* hir = nullptr;

  Texts texts;
  std::vector<uint32_t> nodeNames, paramNames, meta;  // in `texts`
  std::vector<Opvars::Var> outputs;
  std::vector<std::array<uint32_t, 3>> outputTexts;  // name, desc, units
};

void Descriptor::analog(const AnalogPart& part) {
  a = &part, m = part.source, t = part.nodeTable, hir = part.input->hir;
  n.num_nets = static_cast<uint32_t>(m->nets.size());
  n.num_params = static_cast<uint32_t>(m->params.size());
  n.num_cache = part.cache;
  n.num_nodes = t->size(), n.num_flows = t->flows, n.num_implicit = t->implicit, n.num_state = t->state;
  n.num_terminals = portCount(hir, n.num_nets);
  collectTexts();
  table(&vams_model::param_defaults, m->paramDefaults, ".defaults", 8);
  contributions();
  nodes();
  parameters();
  if (!part.point && !part.pointMissing.empty())
    d.address(&vams_model::point_form_missing, x.cstring(part.pointMissing));
  initialState();
  tolerances();
  contractSites();
  opVariables();
  whatItReads();
}

// Every name first: they are one constant.
void Descriptor::collectTexts() {
  for (const std::string& s : t->names) nodeNames.push_back(texts.put(s));
  for (Symbol s : m->params) paramNames.push_back(texts.put(strings.str(s)));
  auto written = [&](Symbol s) {
    return texts.put(s.valid() ? strings.str(s) : std::string_view());
  };
  outputs = opvarsOf(*m, *t).vars;
  for (const Opvars::Var& v : outputs)
    outputTexts.push_back({written(v.memory->name), written(v.desc), written(v.units)});
  for (const ModelInput::Meta& r : a->input->meta)
    meta.insert(meta.end(), {texts.put(r.kind), texts.put(r.name), r.hasDesc ? texts.put(r.desc) : kNone32,
                             r.hasUnits ? texts.put(r.units) : kNone32});
}

void Descriptor::contributions() {
  std::vector<vams_contribution> e;
  for (const ir::Inst& in : m->body.insts)
    if (const AOp op = static_cast<AOp>(in.op); op == AOp::ContribFlow || op == AOp::ContribPotential)
      e.push_back({op == AOp::ContribFlow, signedNet(in.a), signedNet(in.b)});
  n.num_contribs = static_cast<uint32_t>(e.size());
  table(&vams_model::contribs, e, ".contribs", 4);
}

// The unknowns, the matrix's pattern and the branch flows.
void Descriptor::nodes() {
  std::vector<uint8_t> flags;
  for (uint32_t i = 0; i < n.num_nodes; ++i)
    flags.push_back(static_cast<uint8_t>((i < n.num_terminals ? VAMS_NODE_TERMINAL : 0u) |
                                         (t->resist[i] ? VAMS_NODE_RESIST : 0u) | (t->react[i] ? VAMS_NODE_REACT : 0u) |
                                         (i >= t->nets && i < t->nets + t->flows ? VAMS_NODE_FLOW : 0u) |
                                         (i >= t->nets + t->flows ? VAMS_NODE_IMPLICIT : 0u)));
  table(&vams_model::node_flags, flags, ".node_flags", 1);
  const LLVMValueRef names = texts.addresses(nodeNames, ".node_names");
  d.address(&vams_model::node_names, names);
  if (n.num_nets) d.address(&vams_model::net_names, names);  // the nets are the first of the nodes

  std::vector<vams_jacobian_entry> entries;
  for (const NodeEntry& en : t->entries)
    entries.push_back({en.row, en.col,
                       (en.resist ? VAMS_JAC_RESIST | uint32_t(idx(en.resistTime)) << 4 : 0u) |
                           (en.react ? VAMS_JAC_REACT | uint32_t(idx(en.reactTime)) << 6 : 0u)});
  n.num_jac_entries = static_cast<uint32_t>(entries.size());
  table(&vams_model::jac_entries, entries, ".jac_entries", 4);
  n.node_form_flags = (t->constResist ? VAMS_NODES_CONST_RESIST : 0u) | (t->constReact ? VAMS_NODES_CONST_REACT : 0u) |
                      (t->oneByOne ? VAMS_NODES_ONE_BY_ONE : 0u);
  std::vector<vams_flow> flows;
  for (const AmirModule::FlowBranch& f : t->flowBranches)
    flows.push_back({signedNet(f.pos), signedNet(f.neg), f.probeOnly ? VAMS_FLOW_PROBE_ONLY : 0u});
  table(&vams_model::flows, flows, ".flows", 4);
}

// The types and ranges of the parameters, and which of them the structure depends on.
void Descriptor::parameters() {
  table(&vams_model::param_info, paramInfo(*m, hir, a->paramSetup != nullptr), ".param_info", 8);

  Values defaults;
  bool any = false;
  for (uint32_t i = 0; hir && i < m->params.size(); ++i) {
    const HParam* p = i < hir->params.size() ? &hir->params[i] : nullptr;
    const bool text = p && p->type == Type::String && p->value.type == Type::String;
    defaults.push_back(text ? x.cstring(strings.str(p->value.s)) : LLVMConstNull(x.ptr));
    any = any || text;
  }
  if (any) array(&vams_model::param_text_defaults, defaults, ".param_text_defaults");
}

// The state after a reset: the memory variables' initial values, then the lengths of the string variables (kernel/: a
// string cell holds a pointer's bits, its length is a cell after the memory), then the point form's own cells, zero. A
// string cell's initial value is the address of a constant: the table is a struct of doubles and pointers, 8 bytes each,
// that a host reads as doubles.
void Descriptor::initialState() {
  const uint32_t cells = m->memoryCells();
  Values e(std::max({a->pointState, n.num_state, cells + stringCells(*m)}), LLVMConstReal(x.f64, 0.0));
  bool anyInit = false, anyPointer = false;
  uint32_t length = cells;
  for (const AmirModule::MemoryVar& v : m->memory) {
    for (size_t k = 0; k < v.init.size() && k < v.count; ++k) {
      const double init = v.init[k];
      if (v.type != Type::String) {
        if (init != 0.0 || std::signbit(init)) e[v.first + k] = LLVMConstReal(x.f64, init), anyInit = true;
        continue;
      }
      const size_t text = static_cast<size_t>(init);
      if (text >= m->strings.size() || m->strings[text].empty()) continue;
      e[v.first + k] = x.cstring(m->strings[text]);
      e[length + k] = LLVMConstReal(x.f64, static_cast<double>(m->strings[text].size()));
      anyInit = anyPointer = true;
    }
    if (v.type == Type::String) length += v.count;
  }
  if (!anyInit) return;
  LLVMValueRef init = anyPointer ? LLVMConstStructInContext(x.c, e.data(), static_cast<unsigned>(e.size()), 1)
                                 : LLVMConstArray2(x.f64, e.data(), e.size());
  LLVMValueRef g = x.privateConstant(init, ".state_init");
  if (anyPointer) LLVMSetAlignment(g, 8);
  d.address(&vams_model::state_init, g);
}

void Descriptor::tolerances() {
  std::vector<double> abstol, nodeset;
  for (uint32_t i = 0; i < n.num_nodes; ++i) {
    const bool implicit = i >= t->nets + t->flows;
    auto of = [&](const std::vector<double>& given, double otherwise) {
      return !implicit && i < given.size() ? given[i] : otherwise;
    };
    abstol.push_back(of(a->input->abstol, implicit ? 0.0 : i >= t->nets ? 1e-12 : 1e-6));
    nodeset.push_back(of(a->input->nodeset, std::nan("")));
  }
  table(&vams_model::node_abstol, abstol, ".node_abstol", 8);
  table(&vams_model::node_nodeset, nodeset, ".node_nodeset", 8);
}

// ABI 5: charges, limiting functions, branches that can collapse, sources, delays.
void Descriptor::contractSites() {
  std::vector<vams_charge_site> charges;
  for (uint32_t i = 0; i < t->size(); ++i)
    if (t->react[i]) charges.push_back({i, 1, VAMS_SITE_LTE, 0});
  n.num_charge_sites = static_cast<uint32_t>(charges.size());
  table(&vams_model::charge_sites, charges, ".charge_sites", 4);

  Values limits, noise, ac;
  for (const NodeTable::Limit& l : t->limits)
    limits.push_back(record({x.cstring(l.function), x.ci32(l.kind), x.ci32(l.nargs)}));
  n.num_limits = static_cast<uint32_t>(limits.size());
  array(&vams_model::limits, limits, ".limits");

  std::vector<vams_collapsible> shorts;
  for (const NodeTable::Collapsible& c : t->collapsible)
    shorts.push_back({c.node, nodeOrGround(c.into), c.flow, c.direct ? uint32_t(VAMS_COLLAPSE_FLOW) : 0u});
  n.num_collapsible = static_cast<uint32_t>(shorts.size());
  table(&vams_model::collapsible, shorts, ".collapsible", 4);

  for (const NodeTable::Source& s : t->noise)
    noise.push_back(record(
        {x.cstring(s.name), x.ci32(nodeOrGround(s.pos)), x.ci32(nodeOrGround(s.neg)), x.ci32(s.kind), x.ci32(s.site)}));
  n.num_noise = static_cast<uint32_t>(noise.size());
  array(&vams_model::noise, noise, ".noise");
  for (const NodeTable::Source& s : t->ac)
    ac.push_back(record({x.cstring(s.name), x.ci32(nodeOrGround(s.pos)), x.ci32(nodeOrGround(s.neg))}));
  n.num_ac = static_cast<uint32_t>(ac.size());
  array(&vams_model::ac, ac, ".ac");

  std::vector<vams_ac_dyn> delays;
  for (const NodeTable::Dyn& dy : t->dyn) delays.push_back({dy.row, dy.col, dy.site, 0});
  n.num_ac_dyn = static_cast<uint32_t>(delays.size());
  n.num_ac_dyn_sites = t->dynSites;
  table(&vams_model::ac_dyn, delays, ".ac_dyn", 4);
}

// The variables the compiled model keeps in its state (scalar numbers).
void Descriptor::opVariables() {
  Values e;
  for (size_t k = 0; k < outputs.size(); ++k) {
    const AmirModule::MemoryVar& v = *outputs[k].memory;
    const auto& [text, desc, units] = outputTexts[k];
    e.push_back(record({texts.at(text), texts.at(desc), texts.at(units), x.ci32(v.first),
                        x.ci32(v.type == Type::Integer ? VAMS_PARAM_INTEGER : 0u)}));
  }
  n.num_opvars = static_cast<uint32_t>(e.size());
  array(&vams_model::opvars, e, ".opvars");
}

void Descriptor::whatItReads() {
  n.flags = (x.opt.freezeParams ? VAMS_FLAG_FROZEN_PARAMS : 0u) | (a->needsEnv ? VAMS_FLAG_NEEDS_ENV : 0u);
  if (!t->oneByOne && !a->needsEnv) n.flags |= VAMS_FLAG_BATCH_OK;
  for (const ir::Inst& in : m->body.insts) {
    const AOp op = static_cast<AOp>(in.op);
    const Builtin bi = static_cast<Builtin>(in.a);
    if ((op == AOp::CallN || op == AOp::CallOp) && (bi == Builtin::Simparam || bi == Builtin::SimparamStr))
      n.flags |= VAMS_FLAG_SIMPARAM;
    if ((op == AOp::SysQuery || op == AOp::CallN) && (bi == Builtin::Temperature || bi == Builtin::Vt))
      n.flags |= VAMS_FLAG_TEMPERATURE;
    if (op == AOp::CallN && bi == Builtin::Mfactor) n.flags |= VAMS_FLAG_MFACTOR;
  }
}

vams_dev_layout Descriptor::layOut(const AnalogPart* part) {
  vams_dev_counts c{};
  c.params = n.num_params, c.cache = n.num_cache, c.state = n.num_state, c.limits = n.num_limits;
  c.nodes = n.num_nodes, c.entries = n.num_jac_entries, c.noise = n.num_noise, c.ac = n.num_ac;
  c.flows = n.num_flows, c.collapsible = n.num_collapsible, c.terminals = n.num_terminals;
  c.ac_dyn = n.num_ac_dyn, c.ac_dyn_sites = n.num_ac_dyn_sites;
  if (part) {
    const CfgEnvUse use = cfgEnvUse(*m, x.opt.skipSysTasks);
    const bool osdi = x.opt.emit == EmitKind::Osdi;
    // (a `ddt` has a state slot, but nothing of its history is kept in the node form)
    if (part->needsEnv && (!osdi || use.ops)) n.num_op_sites = m->numStates;
    c.op_sites = n.num_op_sites;
    if (part->needsEnv) c.simparams = static_cast<uint32_t>(cfgSimparams(*m).size());
    c.card_cache = t->cardCache;
    if (part->nodesNoise) c.share = VAMS_DEV_NOISE_LATER | (part->noiseState ? VAMS_DEV_NOISE_STATE : 0u);
    if (osdi)  // thousands of instances in memory of a simulator that never frees one (vams_device.h)
      c.share = VAMS_DEV_SHARE | (t->readsRow ? VAMS_DEV_SHARE_ROW : 0u) | (use.ctx ? 0u : VAMS_DEV_NO_CTX) |
                (!use.ctx && use.numbers ? VAMS_DEV_SIMPARAM : 0u) | (t->observed ? VAMS_DEV_OBSERVED : 0u) |
                (!t->reactPlace.empty() ? VAMS_DEV_DENSE_REACT : 0u);
  }
  return vams_dev_layout_of(&c);
}

void Descriptor::kernels() {
  d.address(&vams_model::setup, a->setup);
  d.address(&vams_model::setup_env, a->setupEnv);
  d.address(&vams_model::param_setup, a->paramSetup);
  d.address(&vams_model::eval_nodes, a->nodes);
  d.address(&vams_model::eval_nodes_resist, a->nodesResist);
  d.address(&vams_model::eval_nodes_batch, a->nodesBatch);
  d.address(&vams_model::eval_nodes_noise, a->nodesNoise);
  d.address(&vams_model::eval_point, a->point);
  d.address(&vams_model::eval_small_signal, a->smallSignal);
  if (a->point) n.point_num_state = a->pointState;
  d.address(&vams_model::point_setup, a->pointSetup);
  n.point_num_cache = a->pointCache;
}

// ABI 11: the noise generators (cfgNoisePlan) and eval_noise.
void Descriptor::noiseGenerators() {
  if (!a->noise) return;
  const NoisePlan& plan = a->noisePlan;
  Values gens, sites;
  for (const NoisePlan::Gen& g : plan.gens)
    gens.push_back(record({x.cstring(g.row), x.cstring(g.col), x.ci32(g.key), x.ci32(g.source)}));
  for (const NoisePlan::Site& s : plan.sites)
    sites.push_back(record({x.ci32(s.kind), x.ci32(s.firstCell), x.ci32(static_cast<uint32_t>(s.isString.size())),
                            x.ci32(0), x.table(s.isString, ".noise_cell_string", 1)}));
  n.num_noise_gens = static_cast<uint32_t>(gens.size());
  n.num_noise_keys = static_cast<uint32_t>(plan.keys.size());
  n.num_noise_sites = static_cast<uint32_t>(sites.size());
  n.num_noise_cells = plan.cells;
  array(&vams_model::noise_gens, gens, ".noise_gens");
  array(&vams_model::noise_sites, sites, ".noise_sites");
  d.address(&vams_model::eval_noise, a->noise);
}

// ABI 13: the tolerances of the ddt$k, and the rows of desc and units.
void Descriptor::published() {
  n.num_ddt_abstol = static_cast<uint32_t>(a->input->ddtAbstol.size());
  n.num_meta = static_cast<uint32_t>(meta.size() / 4);
  table(&vams_model::ddt_abstol, a->input->ddtAbstol, ".ddt_abstol", 8);
  d.address(&vams_model::meta, texts.addresses(meta, ".meta"));
}

// ABI 14: the GPU images are objects of their own (compileGpuBlob): their addresses. ABI 15: what $simparam reads.
void Descriptor::gpuImages() {
  Values images, simparams;
  if (!x.opt.gpu.empty()) {
    if (const std::vector<GpuGap> gaps = gpuGaps(*m, x.opt, strings); !gaps.empty())
      d.address(&vams_model::gpu_missing, x.cstring(gpuGapText(gaps)));
    else
      for (size_t k = 0; k < x.opt.gpu.size(); ++k) {
        images.push_back(LLVMAddGlobal(x.mod, x.i8, gpuImageSymbol(name, k).c_str()));
        LLVMSetVisibility(images.back(), LLVMHiddenVisibility);
      }
  }
  if (!images.empty() || a->needsEnv)
    for (const std::string& s : cfgSimparams(*m)) simparams.push_back(x.cstring(s));
  n.num_gpu_images = static_cast<uint32_t>(images.size());
  n.num_simparams = static_cast<uint32_t>(simparams.size());
  array(&vams_model::gpu_images, images, ".gpu_images");
  array(&vams_model::simparams, simparams, ".simparams");
}

LLVMValueRef Descriptor::emit(LLVMValueRef digital, const vams_dev_layout& layout) {
  n.abi_version = VAMS_ABI_VERSION;
  n.vector_width = x.target.vectorWidth;
  n.card_size = layout.card_size, n.instance_size = layout.inst_size;
  d.address(&vams_model::digital, digital);
  d.address(&vams_model::name, x.cstring(name.substr(0, name.size() - x.opt.symbolSuffix.size())));
  d.address(&vams_model::version, x.cstring(VAMS_CONTRACT_VERSION));
  if (a) {
    LLVMValueRef contract = LLVMGetNamedGlobal(x.mod, "vams_dev_contract");
    if (!contract) {
      contract = LLVMAddGlobal(x.mod, x.i8, "vams_dev_contract");  // runtime/vams_device.c (libvamsdev.a)
      LLVMSetVisibility(contract, LLVMHiddenVisibility);
    }
    d.address(&vams_model::contract, contract);
    d.address(&vams_model::param_names, texts.addresses(paramNames, ".params"));
    kernels();
    noiseGenerators();
    published();
    gpuImages();
  }
  d.address(&vams_model::dev_layout, x.table(std::vector<vams_dev_layout>{layout}, ".dev_layout", 4));
  LLVMValueRef init = d.value(x), g = LLVMAddGlobal(x.mod, LLVMTypeOf(init), ("vams_model_" + name).c_str());
  LLVMSetInitializer(g, init);
  LLVMSetGlobalConstant(g, 1);
  x.exported(g);
  return g;
}

}  // namespace

std::vector<vams_param_info> paramInfo(const AmirModule& m, const HModule* hir, bool setUp) {
  // A parameter whose value was used at compile time and that the code does not read: a card may not change it.
  std::vector<uint8_t> read(m.params.size(), 0);
  auto reads = [&](const AmirModule& of) {
    for (const ir::Inst& in : of.body.insts)
      if (static_cast<AOp>(in.op) == AOp::Param && in.a < read.size()) read[in.a] = 1;
  };
  reads(m);
  if (setUp) reads(m.setup[0]);  // another parameter's default reads it: the set-up code follows a change
  std::vector<vams_param_info> e;
  for (uint32_t i = 0; i < m.params.size(); ++i) {
    const HParam* p = hir && i < hir->params.size() ? &hir->params[i] : nullptr;
    vams_param_info info{};
    if (p) {
      info.flags = (p->type == Type::Integer ? VAMS_PARAM_INTEGER : 0u) |
                   (p->type == Type::Long ? VAMS_PARAM_LONG : 0u) | (p->type == Type::String ? VAMS_PARAM_STRING : 0u) |
                   (p->shape ? VAMS_PARAM_STRUCTURE : 0u) | (p->local ? VAMS_PARAM_LOCAL : 0u);
      if (const auto& r = p->range; r.present && !r.loExpr.valid() && !r.hiExpr.valid()) {  // else the set-up checks it
        info.flags |= VAMS_PARAM_RANGE | (r.loInclusive ? VAMS_PARAM_LO_INCLUSIVE : 0u) |
                      (r.hiInclusive ? VAMS_PARAM_HI_INCLUSIVE : 0u);
        info.lo = r.lo, info.hi = r.hi;
      }
    }
    if ((info.flags & VAMS_PARAM_STRUCTURE) || (!read[i] && (!p || p->compileTime))) info.flags |= VAMS_PARAM_SHAPE;
    e.push_back(info);
  }
  return e;
}

LLVMValueRef emitDescriptor(Unit& x, const std::string& name, const StringInterner& strings, const AnalogPart* analog,
                            LLVMValueRef digital, vams_dev_layout& layout) {
  Descriptor d(x, name, strings);
  if (analog) d.analog(*analog);
  layout = d.layOut(analog);
  return d.emit(digital, layout);
}

LLVMValueRef emitDigitalDescriptor(Unit& x, const std::string& name, const StringInterner& strings,
                                   LLVMValueRef digital) {
  vams_dev_layout layout{};
  return emitDescriptor(x, name, strings, nullptr, digital, layout);
}

}  // namespace be
}  // namespace vams
