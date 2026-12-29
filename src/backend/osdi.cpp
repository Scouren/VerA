// --emit=osdi: the OSDI 0.4 interface of a library (runtime/osdi_0_4.h; 0.3 and 0.5 as well).
//
// Nothing here computes anything. The kernels are the ones every vamsc library has (kernel/); the OSDI callbacks are C
// code linked into the library (runtime/vams_osdi.c, libvamsosdi.a). What connects the two (runtime/vams_osdi.h
// describes the layering):
//
//   per module, in its codegen unit (emitOsdiModel)
//     <m>_osdi_nodes, <m>_osdi_entries, <m>_osdi_params   the descriptor's tables
//     a vams_osdi_module                                  the module's vams_model and blob layout
//     <m>_osdi_<callback>                                 one small function per OSDI callback (osdi_callbacks.cpp)
//   once per library (osdi_registry.cpp)
//     OSDI_DESCRIPTORS, OSDI_NUM_DESCRIPTORS, OSDI_DESCRIPTOR_SIZE, OSDI_VERSION_MAJOR/MINOR
//   (the sixth exported symbol, osdi_log, is defined by libvamsosdi.a)
//
// Every other symbol of the library is hidden (Unit::exported).
//
// Nodes are the node form's (NodeTable): the module's nets in net order, the ports first (the terminals), then the
// internal nets; then a flow node (is_flow) per branch whose current is an unknown; then the implicit unknowns. Jacobian
// entries are the node form's. States are the limited voltages; the variables that keep their value are the library's own.
#include "osdi_emit.h"
#include "struct_constant.h"

namespace vams {
namespace be {
namespace {

uint32_t nodeOrNone(uint32_t n) {
  return n == kNone32 ? OSDI_NO_OFFSET : n;
}

// The tables of one module.
class OsdiTables {
 public:
  OsdiTables(Unit& unit, const std::string& model, const StringInterner& interner, const AmirModule& module,
             const NodeTable& nodes, const ModelInput& given, const vams_osdi_layout& layout)
      : x(unit), name(model), strings(interner), m(module), t(nodes), in(given), l(layout), texts(unit) {}

  void emit() {
    collectNames();
    nodes();
    entries();
    collapsible();
    noiseSources();
    parameters();
    if (x.opt.osdiVersion >= 4) additions();
  }
  OsdiModel summary(uint32_t terminals, bool needsEnv) const;

 private:
  struct Named {              // a parameter, $mfactor or op-var
    uint32_t first, aliases;  // of `names`: its name, its aliases behind it
    uint32_t description, units;
  };

  // A table other objects refer to by name. Writable: the C header declares the descriptor's members as pointers to
  // non-const data.
  void table(LLVMValueRef init, const char* suffix) {
    LLVMValueRef g = LLVMAddGlobal(x.mod, LLVMTypeOf(init), (name + suffix).c_str());
    LLVMSetInitializer(g, init);
    LLVMSetAlignment(g, 8);
    x.exported(g);
  }
  template <class T>
  void table(const std::vector<T>& v, const char* suffix) {  // without addresses
    if (v.empty()) return;
    table(LLVMConstStringInContext(x.c, reinterpret_cast<const char*>(v.data()),
                                   static_cast<unsigned>(v.size() * sizeof(T)), 1),
          suffix);
  }
  template <class S>
  void table(const std::vector<StructConstant<S>>& v, const char* suffix) {
    std::vector<LLVMValueRef> e;
    for (const StructConstant<S>& s : v) e.push_back(s.value(x));
    table(LLVMConstStructInContext(x.c, e.data(), static_cast<unsigned>(e.size()), 0), suffix);
  }

  void collectNames();
  void nodes();
  void entries();
  void collapsible();
  void noiseSources();
  void parameters();
  void additions();
  uint32_t moduleFlags() const;

  Unit& x;
  const std::string& name;
  const StringInterner& strings;
  const AmirModule& m;
  const NodeTable& t;
  const ModelInput& in;
  const vams_osdi_layout& l;
  const HModule* hir = in.hir;
  const uint32_t params = static_cast<uint32_t>(m.params.size());
  const Opvars opvars = opvarsOf(m, t);
  Texts texts;
  std::vector<uint32_t> nodeNames, names;  // in `texts`
  std::vector<Named> named;                // the parameters, $mfactor, the op-vars
};

// The names of the nodes; of the parameters, $mfactor and the op-vars, each with its aliases (`aliasparam`) behind it;
// and what the parameters and op-vars say of themselves.
void OsdiTables::collectNames() {
  for (const std::string& s : t.names) nodeNames.push_back(texts.put(s));
  std::vector<std::vector<Symbol>> aliases(params + 1);  // the last: of $mfactor
  if (hir) {
    for (const HAlias& a : hir->aliases) {
      if (a.param < params) aliases[a.param].push_back(a.name);
      if (a.param == kNone32 && a.system.valid() && strings.str(a.system) == "$mfactor")
        aliases[params].push_back(a.name);
    }
  }
  auto add = [&](std::string_view text, Symbol description, Symbol units, std::span<const Symbol> others) {
    auto written = [&](Symbol s) {
      return s.valid() ? texts.put(strings.str(s)) : kNone32;
    };
    named.push_back({static_cast<uint32_t>(names.size()), static_cast<uint32_t>(others.size()), written(description),
                     written(units)});
    names.push_back(texts.put(text));
    for (Symbol s : others) names.push_back(texts.put(strings.str(s)));
  };
  for (uint32_t i = 0; i < params; ++i) {
    const HParam* p = hir && i < hir->params.size() ? &hir->params[i] : nullptr;
    add(strings.str(m.params[i]), p ? p->desc : Symbol(), p ? p->units : Symbol(), aliases[i]);
  }
  add("$mfactor", Symbol(), Symbol(), aliases[params]);
  for (uint32_t k = 0; k < opvars.outputs; ++k)
    add(strings.str(opvars.vars[k].memory->name), opvars.vars[k].desc, opvars.vars[k].units, {});
}

// A net: its potential, its row a flow. A branch flow: its flow, its row a branch equation in the potential (is_flow).
// Units of their natures. An implicit unknown: no units.
void OsdiTables::nodes() {
  LLVMValueRef empty = x.cstring(""), volt = x.cstring("V"), ampere = x.cstring("A");
  std::vector<StructConstant<OsdiNode>> e(t.size());
  for (uint32_t i = 0; i < t.size(); ++i) {
    const bool charge = t.react[i] != 0;  // no offset for a node no charge reaches
    const bool flow = i >= t.nets && i < t.nets + t.flows, implicit = i >= t.nets + t.flows;
    auto unitsOf = [&](const std::vector<ModelInput::Nature>& of, LLVMValueRef otherwise) {
      return implicit ? empty : i < of.size() && !of[i].units.empty() ? x.cstring(of[i].units) : otherwise;
    };
    auto offset = [&](bool has, uint32_t array) {
      return has ? array + 8 * i : OSDI_NO_OFFSET;
    };
    e[i].address(&OsdiNode::name, texts.at(nodeNames[i]));
    e[i].address(&OsdiNode::units, unitsOf(in.unknownNature, flow ? ampere : volt));
    e[i].address(&OsdiNode::residual_units, unitsOf(in.residualNature, flow ? volt : ampere));
    OsdiNode& n = e[i].numbers;
    n.resist_residual_off = offset(true, l.inst_res);
    n.react_residual_off = offset(charge, l.inst_q);
    n.resist_limit_rhs_off = offset(!t.limits.empty(), l.inst_lim_res);
    n.react_limit_rhs_off = offset(!t.limits.empty() && charge, l.inst_lim_q);
    n.is_flow = flow;
  }
  table(e, "_osdi_nodes");
}

void OsdiTables::entries() {
  std::vector<OsdiJacobianEntry> e;
  for (uint32_t i = 0; i < t.entries.size(); ++i) {
    const NodeEntry& en = t.entries[i];
    e.push_back({{en.row, en.col},
                 en.react ? l.inst_react_ptr + static_cast<uint32_t>(sizeof(double*)) * t.reactAt(i) : OSDI_NO_OFFSET,
                 (en.resist ? JACOBIAN_ENTRY_RESIST : 0u) | (en.react ? JACOBIAN_ENTRY_REACT : 0u)});
  }
  if (e.empty())
    table(LLVMConstArray2(x.i8, nullptr, 0), "_osdi_entries");  // the descriptor names it
  else
    table(e, "_osdi_entries");
}

// Two pairs per collapsible branch: (node, into) and (flow, ground).
void OsdiTables::collapsible() {
  std::vector<OsdiNodePair> e;
  for (const NodeTable::Collapsible& c : t.collapsible)
    e.push_back({c.node, nodeOrNone(c.into)}), e.push_back({c.flow, OSDI_NO_OFFSET});
  table(e, "_osdi_collapsible");
}

void OsdiTables::noiseSources() {
  std::vector<StructConstant<OsdiNoiseSource>> e;
  for (const NodeTable::Source& s : t.noise) {
    e.emplace_back().address(&OsdiNoiseSource::name, x.cstring(s.name));
    e.back().numbers.nodes = {nodeOrNone(s.pos), nodeOrNone(s.neg)};
  }
  if (!e.empty()) table(e, "_osdi_noise");
}

// Every parameter as the instance's, $mfactor, every parameter as the model's, the op-vars: a double each, read through
// access(), what the last evaluation left there.
void OsdiTables::parameters() {
  LLVMValueRef all = texts.addresses(names, ".osdi_names"), empty = x.cstring("");
  std::vector<StructConstant<OsdiParamOpvar>> e;
  auto record = [&](uint32_t k, uint32_t flags) {
    const Named& n = named[k];
    auto text = [&](uint32_t at) {
      return at == kNone32 ? empty : texts.at(at);
    };
    LLVMValueRef first = x.ci64(n.first);
    e.emplace_back().address(offsetof(OsdiParamOpvar, name), LLVMConstInBoundsGEP2(x.ptr, all, &first, 1));
    e.back().address(&OsdiParamOpvar::description, k == params ? x.cstring("multiplicity") : text(n.description));
    e.back().address(&OsdiParamOpvar::units, text(n.units));
    e.back().numbers.num_alias = n.aliases;
    e.back().numbers.flags = flags;
  };
  auto everyParameter = [&](uint32_t kind) {
    for (uint32_t i = 0; i < params; ++i) {  // a 64-bit integer: real (OSDI's integers have 32 bits)
      const Type type = hir && i < hir->params.size() ? hir->params[i].type : Type::Real;
      record(i, kind | (type == Type::Integer ? PARA_TY_INT : type == Type::String ? PARA_TY_STR : PARA_TY_REAL));
    }
  };
  everyParameter(PARA_KIND_INST);
  record(params, PARA_TY_REAL | PARA_KIND_INST);
  everyParameter(PARA_KIND_MODEL);
  for (uint32_t k = 0; k < opvars.outputs; ++k) record(params + 1 + k, PARA_TY_REAL | PARA_KIND_OPVAR);
  table(e, "_osdi_params");
}

// What 0.4 and 0.5 add: the unknowns the model reads, each against ground (a host may keep an evaluation while none of
// them moves), the kinds of the noise sources and (0.5) where the instance keeps each Jacobian value.
void OsdiTables::additions() {
  std::vector<OsdiNodePair> inputs;
  std::vector<uint32_t> kinds;
  std::vector<OsdiJacobianValue> values;
  for (uint32_t i = 0; i < t.nets + t.flows; ++i) inputs.push_back({i, OSDI_NO_OFFSET});
  table(inputs, "_osdi_inputs");
  for (const NodeTable::Source& s : t.noise)
    kinds.push_back(s.kind == VAMS_NOISE_FLICKER ? NOISE_TYPE_FLICKER : NOISE_TYPE_WHITE);
  table(kinds, "_osdi_noise_type");
  if (x.opt.osdiVersion < 5) return;
  for (uint32_t k = 0; k < t.entries.size(); ++k) {
    const NodeEntry& e = t.entries[k];
    values.push_back({e.resist ? PARA_KIND_INST | PARA_TY_REAL : 0u, e.react ? PARA_KIND_INST | PARA_TY_REAL : 0u,
                      e.resist ? l.inst_jac + 8 * k : OSDI_NO_OFFSET,
                      e.react ? l.inst_jac_q + 8 * t.reactAt(k) : OSDI_NO_OFFSET});
  }
  table(values, "_osdi_jacobian_values");
}

uint32_t OsdiTables::moduleFlags() const {
  const bool v05 = x.opt.osdiVersion >= 5;
  uint32_t flags = 0;
  for (const ir::Inst& i : m.body.insts) {
    const AOp op = static_cast<AOp>(i.op);
    if (op != AOp::CallN && op != AOp::CallOp) continue;
    const Builtin b = static_cast<Builtin>(i.a);
    if (b == Builtin::Abstime) flags |= MODULEFLAG_ABSTIME;
    if (v05 && b == Builtin::InitialStep) flags |= MODULEFLAG_INITIAL_STEP;
    if (v05 && b == Builtin::FinalStep) flags |= MODULEFLAG_FINAL_STEP;
  }
  if (v05)
    for (const AmirModule::MemoryVar& v : m.memory)
      if (v.retained && v.first < t.state) flags |= MODULEFLAG_HIDDEN_STATE;
  return flags;
}

// What the descriptor says besides.
OsdiModel OsdiTables::summary(uint32_t terminals, bool needsEnv) const {
  OsdiModel out;
  out.name = name;
  out.numNodes = t.size();
  out.numTerminals = terminals;
  out.numEntries = static_cast<uint32_t>(t.entries.size());
  out.numResistEntries = t.resistEntries;
  out.numReactEntries = t.reactEntries;
  out.numStates = static_cast<uint32_t>(t.limits.size());
  out.numParams = params;
  out.numCollapsible = 2 * static_cast<uint32_t>(t.collapsible.size());
  out.numNoise = static_cast<uint32_t>(t.noise.size());
  out.numOpvars = opvars.outputs;
  out.moduleFlags = moduleFlags();
  for (const NodeTable::Limit& limit : t.limits)
    if (limit.kind < VAMS_LIM_KINDS) out.limitKinds |= 1u << limit.kind;
  out.nodeMappingOffset = l.inst_node_mapping;
  out.jacobianPtrResistOffset = l.inst_jac_ptr;
  out.stateIdxOffset = l.inst_state_idx;
  out.collapsedOffset = l.inst_collapsed;
  out.instanceSize = l.inst_size;
  out.modelSize = l.model_size;
  if (needsEnv) out.boundStepOffset = l.inst_bound;

  out.unknownNature = in.unknownNature;
  out.residualNature = in.residualNature;
  // An implicit unknown is the output of a ddt: a tolerance the call names (LRM 4.5.3) is that of a nature of its own,
  // which is named after the module and the call, `ddt$k`, the k-th that is no term of a contribution.
  for (uint32_t s = 0; s < t.implicit && s < t.implicitNode.size(); ++s)
    for (uint32_t k = 0; k < in.ddtNode.size() && k < in.ddtAbstol.size(); ++k)
      if (in.ddtNode[k] == t.implicitNode[s] && in.ddtNode[k] != 0 && in.ddtAbstol[k] > 0.0) {
        out.unknownNature.resize(t.nets + t.flows + s + 1);
        out.unknownNature.back() = {name + ":ddt$" + std::to_string(k), "", "", in.ddtAbstol[k]};
      }
  return out;
}

LLVMValueRef emitModule(Unit& x, const NodeTable& t, const vams_osdi_layout& l, LLVMValueRef model,
                        LLVMValueRef observe) {
  StructConstant<vams_osdi_module> d;
  d.address(&vams_osdi_module::model, model);
  d.address(&vams_osdi_module::observe, observe);
  vams_osdi_module& n = d.numbers;
  n.layout = l;
  n.options = (x.opt.osdiCalcAll ? VAMS_OSDI_CALC_ALL : 0u) | (x.opt.osdiVersion >= 5 ? VAMS_OSDI_V05 : 0u);
  n.num_observed = t.observed;
  n.dense = t.dense;
  n.narrow_cell = kNone32;
  if (t.split()) {  // in the instance's own block of the cache
    n.narrow_cell = t.cardCache ? t.narrowBit / 64 - t.cardCache + 1 : t.narrowBit / 64;
    n.narrow_bit = t.narrowBit % 64;
  }
  return x.privateConstant(d.value(x), ".osdi_module");
}

}  // namespace

std::expected<OsdiModel, std::string> emitOsdiModel(Unit& x, const std::string& name, const StringInterner& strings,
                                                    const AmirModule& m, const NodeTable& t,
                                                    const vams_dev_layout& device, bool needsEnv, const ModelInput& in,
                                                    LLVMValueRef vamsModel, LLVMValueRef observe) {
  const uint32_t terminals = portCount(in.hir, t.nets);
  if (in.hir)
    for (uint32_t i = 0; i < t.nets && i < in.hir->nets.size(); ++i) {
      if (i >= terminals && in.hir->nets[i].isPort)
        return std::unexpected("an OSDI device whose ports are not the module's first nets");
      if (in.hir->nets[i].kind != NetKind::Analog)
        return std::unexpected("an OSDI device with a net that has no analog discipline (`" +
                               std::string(strings.str(in.hir->nets[i].name)) + "`)");
    }
  const vams_osdi_layout layout =
      vams_osdi_layout_of(t.size(), static_cast<uint32_t>(m.params.size()), static_cast<uint32_t>(t.entries.size()),
                          static_cast<uint32_t>(t.limits.size()), 2 * static_cast<uint32_t>(t.collapsible.size()),
                          device.card_size, device.inst_size, t.reactRoom(), device.share);
  OsdiTables tables(x, name, strings, m, t, in, layout);
  tables.emit();
  LLVMValueRef module = emitModule(x, t, layout, vamsModel, observe);
  emitOsdiCallbacks(x, {name, m, t, layout, device, module, needsEnv, observe != nullptr});
  return tables.summary(terminals, needsEnv);
}

}  // namespace be
}  // namespace vams
