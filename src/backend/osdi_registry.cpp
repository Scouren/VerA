// What an OSDI library exports once: OSDI_DESCRIPTORS and their number and size, the version, the natures of the nodes
// with their attributes, and the limiting functions it asks the simulator for (runtime/osdi_0_4.h). The tables and
// callbacks a descriptor refers to are in the units of the modules (osdi.cpp, osdi_callbacks.cpp).
#include <bit>

#include "osdi_emit.h"
#include "struct_constant.h"

namespace vams {

using namespace be;

namespace {

union AnyDescriptor {
  OsdiDescriptor v04;  // 0.3 has its first OSDI_0_3_DESCRIPTOR_SIZE bytes
  OsdiDescriptor_0_5 v05;
};

class OsdiRegistry {
 public:
  explicit OsdiRegistry(Unit& unit) : x(unit), version(unit.opt.osdiVersion) {}

  void add(const OsdiModel& m) { descriptors.push_back(descriptor(m)); }
  void emit(uint32_t limitKinds);

 private:
  using Values = std::vector<LLVMValueRef>;
  size_t descriptorSize() const {
    return version == 3 ? OSDI_0_3_DESCRIPTOR_SIZE : version == 4 ? sizeof(OsdiDescriptor) : sizeof(OsdiDescriptor_0_5);
  }
  LLVMValueRef external(const std::string& name) {  // defined by the module's unit: only its address is needed
    LLVMValueRef g = LLVMAddGlobal(x.mod, x.i8, name.c_str());
    x.exported(g);
    return g;
  }
  LLVMValueRef exported(LLVMValueRef init, const char* name, bool constant) {
    LLVMValueRef g = LLVMAddGlobal(x.mod, LLVMTypeOf(init), name);
    LLVMSetInitializer(g, init);
    LLVMSetGlobalConstant(g, constant);
    return g;
  }
  template <class S>
  LLVMValueRef list(const std::vector<StructConstant<S>>& e, const char* name) {
    Values v;
    for (const StructConstant<S>& s : e) v.push_back(s.value(x));
    if (v.empty()) v.push_back(LLVMConstNull(x.i64));
    return exported(LLVMConstStructInContext(x.c, v.data(), static_cast<unsigned>(v.size()), 0), name, false);
  }
  LLVMValueRef descriptor(const OsdiModel& m);
  LLVMValueRef natures(const OsdiModel& m, const std::vector<ModelInput::Nature>& of);
  void natureTables();
  void limitTable(uint32_t kinds);

  Unit& x;
  const int version;
  Values descriptors;
  std::vector<ModelInput::Nature> known;  // the natures of all nodes, each once
};

LLVMValueRef OsdiRegistry::descriptor(const OsdiModel& m) {
  StructConstant<AnyDescriptor> d;
  OsdiDescriptor& n = d.numbers.v04;
  auto table = [&](const char* what, uint32_t count) {
    return count ? external(m.name + what) : nullptr;
  };
  d.address(&OsdiDescriptor::name, x.cstring(m.name));
  n.num_nodes = m.numNodes;
  n.num_terminals = m.numTerminals;
  d.address(&OsdiDescriptor::nodes, table("_osdi_nodes", 1));
  n.num_jacobian_entries = m.numEntries;
  d.address(&OsdiDescriptor::jacobian_entries, table("_osdi_entries", 1));
  n.num_collapsible = m.numCollapsible;  // two pairs per collapsible branch
  d.address(&OsdiDescriptor::collapsible, table("_osdi_collapsible", m.numCollapsible));
  n.collapsed_offset = m.collapsedOffset;
  n.num_noise_src = m.numNoise;
  d.address(&OsdiDescriptor::noise_sources, table("_osdi_noise", m.numNoise));
  n.num_params = 2 * m.numParams + 1;  // the instance's, $mfactor, the model's
  n.num_instance_params = m.numParams + 1;
  n.num_opvars = m.numOpvars;
  d.address(&OsdiDescriptor::param_opvar, table("_osdi_params", 1));
  n.node_mapping_offset = m.nodeMappingOffset;
  n.jacobian_ptr_resist_offset = m.jacobianPtrResistOffset;
  n.num_states = m.numStates;  // each $limit's last value
  n.state_idx_off = m.stateIdxOffset;
  n.bound_step_offset = m.boundStepOffset;  // $bound_step and the next event, or none
  n.instance_size = m.instanceSize;
  n.model_size = m.modelSize;
  for (const OsdiCallback& callback : kOsdiCallbacks) {
    if (callback.since > version) continue;
    LLVMValueRef f =
        LLVMAddFunction(x.mod, (m.name + "_osdi_" + callback.name).c_str(), LLVMFunctionType(x.voidTy, nullptr, 0, 0));
    x.exported(f);
    d.address(callback.offset, f);
  }
  if (version >= 4) {
    n.num_resistive_jacobian_entries = m.numResistEntries;
    n.num_reactive_jacobian_entries = m.numReactEntries;
    n.num_inputs = static_cast<uint32_t>(m.residualNature.size());  // the nets and branch flows
    d.address(&OsdiDescriptor::inputs, table("_osdi_inputs", n.num_inputs));
    d.address(&OsdiDescriptor::unknown_nature, natures(m, m.unknownNature));
    d.address(&OsdiDescriptor::residual_nature, natures(m, m.residualNature));
    d.address(&OsdiDescriptor::noise_source_type, table("_osdi_noise_type", m.numNoise));
    n.module_flags = m.moduleFlags;
  }
  if (version >= 5) {  // absdelay_count, transition_count 0: the library evaluates both itself
    d.numbers.v05.tail.discontinuity_offset = OSDI_NO_OFFSET;
    d.address(offsetof(OsdiDescriptor_0_5, tail) + offsetof(OsdiTail_0_5, jacobian_values),
              table("_osdi_jacobian_values", m.numEntries));
  }
  return d.value(x, descriptorSize());
}

// Per node its nature: 0.4 { ref_type, index into OSDI_NATURES }, 0.5 the index.
LLVMValueRef OsdiRegistry::natures(const OsdiModel& m, const std::vector<ModelInput::Nature>& of) {
  std::vector<uint32_t> v;
  for (uint32_t i = 0; i < m.numNodes; ++i) {
    uint32_t index = OSDI_NO_OFFSET;
    if (i < of.size() && !of[i].name.empty()) {
      index = static_cast<uint32_t>(std::ranges::find(known, of[i]) - known.begin());
      if (index == known.size()) known.push_back(of[i]);
    }
    if (version == 4) v.push_back(index == OSDI_NO_OFFSET ? NATREF_NONE : NATREF_NATURE);
    v.push_back(index);
  }
  return x.table(v, ".osdi_node_natures", 4);
}

// The natures with their attributes (units, access, abstol). The disciplines are not listed: every node refers to its
// natures directly.
void OsdiRegistry::natureTables() {
  std::vector<StructConstant<OsdiAttribute>> attributes;
  std::vector<StructConstant<OsdiNature_0_4>> rows04;
  std::vector<StructConstant<OsdiNature_0_5>> rows05;
  for (const ModelInput::Nature& nature : known) {
    const uint32_t first = static_cast<uint32_t>(attributes.size());
    auto attribute = [&](const char* key, uint32_t type) -> StructConstant<OsdiAttribute>& {
      attributes.emplace_back().numbers.value_type = type;
      attributes.back().address(&OsdiAttribute::name, x.cstring(key));
      return attributes.back();
    };
    auto text = [&](const char* key, const std::string& value) {
      if (!value.empty()) attribute(key, ATTR_TYPE_STR).address(offsetof(OsdiAttribute, value), x.cstring(value));
    };
    text("units", nature.units);
    text("access", nature.access);
    if (nature.abstol > 0.0) attribute("abstol", ATTR_TYPE_REAL).numbers.value.real = nature.abstol;
    auto fill = [&](auto& row) {
      auto& n = row.numbers;
      row.address(offsetof(OsdiNature_0_4, name), x.cstring(nature.name));
      n.parent = n.ddt = n.idt = OSDI_NO_OFFSET;
      n.attr_start = first, n.num_attr = static_cast<uint32_t>(attributes.size()) - first;
    };
    if (version == 4)
      fill(rows04.emplace_back()), rows04.back().numbers.parent_type = NATREF_NONE;
    else
      fill(rows05.emplace_back());
  }
  exported(x.ci32(known.size()), "OSDI_NATURES_LEN", true);
  exported(x.ci32(attributes.size()), "OSDI_ATTRIBUTES_LEN", true);
  exported(x.ci32(0), "OSDI_DISCIPLINES_LEN", true);
  if (version == 4)
    list(rows04, "OSDI_NATURES");
  else
    list(rows05, "OSDI_NATURES");
  list(attributes, "OSDI_ATTRIBUTES");
  list(std::vector<StructConstant<OsdiDiscipline>>(), "OSDI_DISCIPLINES");
}

// The limiting functions the library's $limit calls ask for: the simulator fills in func_ptr when it loads the library.
// Absent when no module limits.
void OsdiRegistry::limitTable(uint32_t kinds) {
  static constexpr const char* kNames[VAMS_LIM_KINDS] = {"pnjlim", "fetlim", "limvds", "limitlog"};
  static constexpr uint32_t kArguments[VAMS_LIM_KINDS] = {2, 1, 0, 1};  // after (init, check, vnew, vold)
  std::vector<StructConstant<OsdiLimFunction>> e;
  for (uint32_t k = 0; k < VAMS_LIM_KINDS; ++k)
    if (kinds & (1u << k)) {
      e.emplace_back().numbers.num_args = kArguments[k];
      e.back().address(&OsdiLimFunction::name, x.cstring(kNames[k]));
    }
  LLVMValueRef table = list(e, "OSDI_LIM_TABLE");
  exported(x.ci32(e.size()), "OSDI_LIM_TABLE_LEN", true);
  // How libvamsosdi finds it: hidden names (a hidden reference to OSDI_LIM_TABLE itself would hide the exported symbol).
  LLVMSetVisibility(exported(table, "vams_osdi_lim_table", false), LLVMHiddenVisibility);
  LLVMSetVisibility(exported(x.ci32(e.size()), "vams_osdi_lim_table_len", false), LLVMHiddenVisibility);
}

void OsdiRegistry::emit(uint32_t limitKinds) {
  exported(x.ci32(OSDI_VERSION_MAJOR_CURR), "OSDI_VERSION_MAJOR", true);
  exported(x.ci32(static_cast<uint32_t>(version)), "OSDI_VERSION_MINOR", true);
  exported(x.ci32(descriptors.size()), "OSDI_NUM_DESCRIPTORS", true);
  if (version >= 4) {  // a host takes a library without a descriptor size for 0.3
    exported(x.ci32(descriptorSize()), "OSDI_DESCRIPTOR_SIZE", true);
    natureTables();
  }
  LLVMValueRef all = LLVMConstStructInContext(x.c, descriptors.data(), static_cast<unsigned>(descriptors.size()), 0);
  LLVMSetAlignment(exported(all, "OSDI_DESCRIPTORS", false), 8);
  if (limitKinds) limitTable(limitKinds);
}

}  // namespace

ObjectCode compileOsdiRegistry(std::span<const OsdiModel> models, const CodegenOptions& o, const TargetInfo& t) {
  if (models.empty()) {
    ObjectCode failed;
    failed.error = "an OSDI library needs at least one module with analog contributions";
    return failed;
  }
  initLlvm();
  Unit x(o, t);
  OsdiRegistry registry(x);
  uint32_t limitKinds = 0;
  for (const OsdiModel& m : models) {
    registry.add(m);
    limitKinds |= m.limitKinds;
  }
  registry.emit(limitKinds);
  return finish(x, IrDump::None, true);
}

}  // namespace vams
