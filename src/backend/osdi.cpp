// --emit=osdi: the OSDI 0.4 interface of a library (runtime/osdi_0_4.h).
//
// Nothing here computes anything. The kernels are the ones every vamsc library has
// (llvm_codegen.cpp); the OSDI callbacks are C code linked into the library
// (runtime/vams_osdi.c, libvamsosdi.a). This file emits what connects the two
// (runtime/vams_osdi.h describes the layering):
//
//   per module, in its codegen unit (emitOsdiModel)
//     <m>_osdi_nodes, <m>_osdi_entries, <m>_osdi_params   the descriptor's tables
//     a vams_osdi_module                                  the module's vams_model and blob layout
//     <m>_osdi_<callback>                                 one small function per OSDI callback, which
//                                                         passes that module to vams_osdi_<callback>
//   once per library (compileOsdiRegistry)
//     OSDI_DESCRIPTORS, OSDI_NUM_DESCRIPTORS, OSDI_DESCRIPTOR_SIZE, OSDI_VERSION_MAJOR/MINOR
//   (the sixth exported symbol, osdi_log, is defined by libvamsosdi.a)
//
// Every other symbol of the library is hidden (Unit::exported).
//
// Nodes are the node form's (NodeTable): the module's nets in net order, the ports first
// (the terminals), then the internal nets; then a flow node (is_flow) per branch whose
// current is an unknown; then the implicit unknowns of the CFG kernels. Jacobian entries
// are the node form's. States are the variables that keep their value from one point to
// the next. EXTEND(osdi): noise sources, collapsible pairs and op-vars are further tables
// of the same kind.
#include <cstddef>

#include "../../runtime/vams_device.h"
#include "../../runtime/vams_osdi.h"
#include "llvm_unit.h"

namespace vams {
namespace be {
namespace {

struct Callback {
  const char* name;
  char result;            // 'v' void, 'p' pointer, 'i' uint32_t
  const char* arguments;  // 'p' pointer, 'i' uint32_t, 'd' double
  size_t descriptorOffset;
};
// In descriptor order. EXTEND(osdi): a callback is a row here, a function in
// runtime/vams_osdi.c and its prototype in runtime/vams_osdi.h.
constexpr Callback kCallbacks[] = {
    {"access", 'p', "ppii", offsetof(OsdiDescriptor, access)},
    {"setup_model", 'v', "pppp", offsetof(OsdiDescriptor, setup_model)},
    {"setup_instance", 'v', "pppdipp", offsetof(OsdiDescriptor, setup_instance)},
    {"eval", 'i', "pppp", offsetof(OsdiDescriptor, eval)},
    {"load_noise", 'v', "ppdp", offsetof(OsdiDescriptor, load_noise)},
    {"load_residual_resist", 'v', "ppp", offsetof(OsdiDescriptor, load_residual_resist)},
    {"load_residual_react", 'v', "ppp", offsetof(OsdiDescriptor, load_residual_react)},
    {"load_limit_rhs_resist", 'v', "ppp", offsetof(OsdiDescriptor, load_limit_rhs_resist)},
    {"load_limit_rhs_react", 'v', "ppp", offsetof(OsdiDescriptor, load_limit_rhs_react)},
    {"load_spice_rhs_dc", 'v', "pppp", offsetof(OsdiDescriptor, load_spice_rhs_dc)},
    {"load_spice_rhs_tran", 'v', "ppppd", offsetof(OsdiDescriptor, load_spice_rhs_tran)},
    {"load_jacobian_resist", 'v', "pp", offsetof(OsdiDescriptor, load_jacobian_resist)},
    {"load_jacobian_react", 'v', "ppd", offsetof(OsdiDescriptor, load_jacobian_react)},
    {"load_jacobian_tran", 'v', "ppd", offsetof(OsdiDescriptor, load_jacobian_tran)},
    {"given_flag_model", 'i', "pi", offsetof(OsdiDescriptor, given_flag_model)},
    {"given_flag_instance", 'i', "pi", offsetof(OsdiDescriptor, given_flag_instance)},
    {"write_jacobian_array_resist", 'v', "ppp", offsetof(OsdiDescriptor, write_jacobian_array_resist)},
    {"write_jacobian_array_react", 'v', "ppp", offsetof(OsdiDescriptor, write_jacobian_array_react)},
};

LLVMTypeRef typeOf(const Unit& x, char c) { return c == 'p' ? x.ptr : c == 'i' ? x.i32 : c == 'd' ? x.f64 : x.voidTy; }

// <m>_osdi_<callback>(args...) { return vams_osdi_<callback>(module, args...); }
void emitCallback(Unit& x, const std::string& model, const Callback& cb, LLVMValueRef module) {
  std::vector<LLVMTypeRef> own, runtime{x.ptr};
  for (const char* a = cb.arguments; *a; ++a) own.push_back(typeOf(x, *a));
  runtime.insert(runtime.end(), own.begin(), own.end());
  LLVMTypeRef result = typeOf(x, cb.result);
  LLVMTypeRef runtimeTy = LLVMFunctionType(result, runtime.data(), static_cast<unsigned>(runtime.size()), 0);
  std::string runtimeName = std::string("vams_osdi_") + cb.name;
  LLVMValueRef callee = LLVMGetNamedFunction(x.mod, runtimeName.c_str());
  if (!callee) {
    callee = LLVMAddFunction(x.mod, runtimeName.c_str(), runtimeTy);
    x.exported(callee);   // defined in libvamsosdi.a, inside the same library: a direct call
  }
  LLVMValueRef fn = LLVMAddFunction(x.mod, (model + "_osdi_" + cb.name).c_str(), LLVMFunctionType(result, own.data(), static_cast<unsigned>(own.size()), 0));
  x.exported(fn);
  LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  std::vector<LLVMValueRef> args{module};
  for (unsigned i = 0; i < own.size(); ++i) args.push_back(LLVMGetParam(fn, i));
  LLVMValueRef r = LLVMBuildCall2(x.b, runtimeTy, callee, args.data(), static_cast<unsigned>(args.size()), "");
  if (cb.result == 'v') LLVMBuildRetVoid(x.b);
  else LLVMBuildRet(x.b, r);
}

// A table other objects refer to by name. Writable: the C header declares the
// descriptor's members as pointers to non-const data.
LLVMValueRef table(Unit& x, LLVMValueRef init, const std::string& name) {
  LLVMValueRef g = LLVMAddGlobal(x.mod, LLVMTypeOf(init), name.c_str());
  LLVMSetInitializer(g, init);
  x.exported(g);
  return g;
}

}  // namespace

std::expected<OsdiModel, std::string> emitOsdiModel(Unit& x, const std::string& name, const StringInterner& strings, const AmirModule& m,
                                                    const NodeTable& t, uint32_t cardSize, uint32_t instanceSize, bool needsEnv, const HModule* hir,
                                                    LLVMValueRef vamsModel) {
  const uint32_t nets = t.nets, nodes = t.size(), params = static_cast<uint32_t>(m.params.size());
  const uint32_t entries = static_cast<uint32_t>(t.entries.size());
  const uint32_t terminals = portCount(hir, nets);
  const uint32_t limits = static_cast<uint32_t>(t.limits.size()), collapsible = 2 * static_cast<uint32_t>(t.collapsible.size());
  if (hir) {
    for (uint32_t i = 0; i < nets && i < hir->nets.size(); ++i) {
      if (i >= terminals && hir->nets[i].isPort) return std::unexpected("an OSDI device whose ports are not the module's first nets");
      if (hir->nets[i].kind != NetKind::Analog) return std::unexpected("an OSDI device with a net that has no analog discipline (`" + std::string(strings.str(hir->nets[i].name)) + "`)");
    }
  }
  const vams_osdi_layout l = vams_osdi_layout_of(nodes, params, entries, t.state + limits, collapsible, cardSize, instanceSize);
  LLVMValueRef null = LLVMConstNull(x.ptr);
  LLVMValueRef empty = x.cstring(""), volt = x.cstring("V"), ampere = x.cstring("A");
  auto node = [](uint32_t n) { return n == kNone32 ? OSDI_NO_OFFSET : n; };

  // OsdiNode { name, units, residual_units, resist_residual_off, react_residual_off, resist_limit_rhs_off, react_limit_rhs_off, is_flow }
  // A net: its potential in V, its row a current in A. A branch flow: its current in A,
  // its row a branch equation in V (is_flow). An implicit unknown: no units.
  {
    std::array<LLVMTypeRef, 8> fields{x.ptr, x.ptr, x.ptr, x.i32, x.i32, x.i32, x.i32, x.i8};
    LLVMTypeRef nodeTy = LLVMStructTypeInContext(x.c, fields.data(), 8, 0);
    std::vector<LLVMValueRef> e;
    for (uint32_t i = 0; i < nodes; ++i) {
      bool charge = t.react[i] != 0;   // no offset for a node no charge reaches
      bool flow = i >= nets && i < nets + t.flows, implicit = i >= nets + t.flows;
      LLVMValueRef units = implicit ? empty : flow ? ampere : volt, residual = implicit ? empty : flow ? volt : ampere;
      std::array<LLVMValueRef, 8> v{x.cstring(t.names[i]), units, residual, x.ci32(l.inst_res + 8 * i), x.ci32(charge ? l.inst_q + 8 * i : OSDI_NO_OFFSET),
                                    x.ci32(l.inst_lim_res + 8 * i), x.ci32(charge ? l.inst_lim_q + 8 * i : OSDI_NO_OFFSET), LLVMConstInt(x.i8, flow ? 1 : 0, 0)};
      e.push_back(LLVMConstStructInContext(x.c, v.data(), 8, 0));
    }
    table(x, LLVMConstArray2(nodeTy, e.data(), e.size()), name + "_osdi_nodes");
  }
  // OsdiJacobianEntry { {node_1 = row, node_2 = column}, react_ptr_off, flags }
  {
    std::array<LLVMTypeRef, 4> fields{x.i32, x.i32, x.i32, x.i32};
    LLVMTypeRef entryTy = LLVMStructTypeInContext(x.c, fields.data(), 4, 0);
    std::vector<LLVMValueRef> e;
    for (uint32_t i = 0; i < entries; ++i) {
      const NodeForm::Entry& en = t.entries[i];
      uint32_t flags = (en.resist ? JACOBIAN_ENTRY_RESIST : 0u) | (en.react ? JACOBIAN_ENTRY_REACT : 0u);
      std::array<LLVMValueRef, 4> v{x.ci32(en.row), x.ci32(en.col), x.ci32(en.react ? l.inst_react_ptr + static_cast<uint32_t>(sizeof(double*)) * i : OSDI_NO_OFFSET), x.ci32(flags)};
      e.push_back(LLVMConstStructInContext(x.c, v.data(), 4, 0));
    }
    table(x, LLVMConstArray2(entryTy, e.data(), e.size()), name + "_osdi_entries");
  }
  // OsdiNodePair[]: two per collapsible branch: (node, into) and (flow, ground)
  if (collapsible) {
    std::array<LLVMTypeRef, 2> fields{x.i32, x.i32};
    LLVMTypeRef pairTy = LLVMStructTypeInContext(x.c, fields.data(), 2, 0);
    std::vector<LLVMValueRef> e;
    for (const NodeTable::Collapsible& c : t.collapsible) {
      std::array<LLVMValueRef, 2> a{x.ci32(c.node), x.ci32(node(c.into))}, b{x.ci32(c.flow), x.ci32(OSDI_NO_OFFSET)};
      e.push_back(LLVMConstStructInContext(x.c, a.data(), 2, 0));
      e.push_back(LLVMConstStructInContext(x.c, b.data(), 2, 0));
    }
    table(x, LLVMConstArray2(pairTy, e.data(), e.size()), name + "_osdi_collapsible");
  }
  // OsdiNoiseSource { name, {node_1, node_2} }
  if (!t.noise.empty()) {
    std::array<LLVMTypeRef, 3> fields{x.ptr, x.i32, x.i32};
    LLVMTypeRef noiseTy = LLVMStructTypeInContext(x.c, fields.data(), 3, 0);
    std::vector<LLVMValueRef> e;
    for (const NodeTable::Source& n : t.noise) {
      std::array<LLVMValueRef, 3> v{x.cstring(n.name), x.ci32(node(n.pos)), x.ci32(node(n.neg))};
      e.push_back(LLVMConstStructInContext(x.c, v.data(), 3, 0));
    }
    table(x, LLVMConstArray2(noiseTy, e.data(), e.size()), name + "_osdi_noise");
  }
  // OsdiParamOpvar { name (array of 1 + num_alias strings), num_alias, description, units, flags, len }
  std::vector<const AmirModule::MemoryVar*> opvars = opvarsOf(m, t);
  {
    std::array<LLVMTypeRef, 6> fields{x.ptr, x.i32, x.ptr, x.ptr, x.i32, x.i32};
    LLVMTypeRef paramTy = LLVMStructTypeInContext(x.c, fields.data(), 6, 0);
    auto names = [&](std::string_view text) {
      LLVMValueRef s = x.cstring(text);
      LLVMValueRef g = LLVMAddGlobal(x.mod, LLVMArrayType2(x.ptr, 1), ".osdi_names");
      LLVMSetInitializer(g, LLVMConstArray2(x.ptr, &s, 1));
      LLVMSetLinkage(g, LLVMPrivateLinkage);
      return g;
    };
    std::vector<LLVMValueRef> nameOf;
    for (uint32_t i = 0; i < params; ++i) nameOf.push_back(names(strings.str(m.params[i])));
    auto record = [&](LLVMValueRef nameArray, LLVMValueRef description, uint32_t flags) {
      std::array<LLVMValueRef, 6> v{nameArray, x.ci32(0), description, empty, x.ci32(flags), x.ci32(0)};
      return LLVMConstStructInContext(x.c, v.data(), 6, 0);
    };
    auto type = [&](uint32_t i) {
      if (!hir || i >= hir->params.size()) return PARA_TY_REAL;
      return hir->params[i].type == Type::Integer ? PARA_TY_INT : hir->params[i].type == Type::String ? PARA_TY_STR : PARA_TY_REAL;   // a 64-bit integer: real (OSDI's integers have 32 bits)
    };
    std::vector<LLVMValueRef> e;
    for (uint32_t i = 0; i < params; ++i) e.push_back(record(nameOf[i], empty, type(i) | PARA_KIND_INST));
    e.push_back(record(names("$mfactor"), x.cstring("multiplicity"), PARA_TY_REAL | PARA_KIND_INST));
    for (uint32_t i = 0; i < params; ++i) e.push_back(record(nameOf[i], empty, type(i)));   // model kind: no kind bit
    // Op-vars: a double each, read through access() at the last committed point
    for (const AmirModule::MemoryVar* v : opvars) e.push_back(record(names(strings.str(v->name)), empty, PARA_TY_REAL | PARA_KIND_OPVAR));
    table(x, LLVMConstArray2(paramTy, e.data(), e.size()), name + "_osdi_params");
  }

  // vams_osdi_module { model, layout, options }
  std::array<uint32_t, VAMS_OSDI_LAYOUT_WORDS> words;
  std::memcpy(words.data(), &l, sizeof l);
  std::vector<LLVMValueRef> layout;
  for (uint32_t w : words) layout.push_back(x.ci32(w));
  std::array<LLVMValueRef, 3> moduleFields{vamsModel, LLVMConstArray2(x.i32, layout.data(), layout.size()), x.ci32(x.opt.osdiCalcAll ? VAMS_OSDI_CALC_ALL : 0u)};
  LLVMValueRef module = x.privateConstant(LLVMConstStructInContext(x.c, moduleFields.data(), 3, 0), ".osdi_module");
  for (const Callback& cb : kCallbacks) emitCallback(x, name, cb, module);
  (void)null;

  OsdiModel out;
  out.name = name;
  out.numNodes = nodes;
  out.numTerminals = terminals;
  out.numEntries = entries;
  out.numResistEntries = t.resistEntries;
  out.numReactEntries = t.reactEntries;
  out.numStates = t.state + limits;
  out.numParams = params;
  out.numCollapsible = collapsible;
  out.numNoise = static_cast<uint32_t>(t.noise.size());
  out.numOpvars = static_cast<uint32_t>(opvars.size());
  for (const NodeTable::Limit& lim : t.limits)
    if (lim.kind < VAMS_LIM_KINDS) out.limitKinds |= 1u << lim.kind;
  out.nodeMappingOffset = l.inst_node_mapping;
  out.jacobianPtrResistOffset = l.inst_jac_ptr;
  out.stateIdxOffset = l.inst_state_idx;
  out.collapsedOffset = l.inst_collapsed;
  out.instanceSize = l.inst_size;
  out.modelSize = l.model_size;
  if (needsEnv) out.boundStepOffset = l.inst_bound;
  return out;
}

}  // namespace be

using namespace be;

ObjectCode compileOsdiRegistry(std::span<const OsdiModel> models, const CodegenOptions& o, const TargetInfo& t) {
  initLlvm();
  Unit x(o, t);
  LLVMValueRef null = LLVMConstNull(x.ptr);
  // Something defined by a module's codegen unit: only its address is needed here.
  auto external = [&](const std::string& name) {
    LLVMValueRef g = LLVMAddGlobal(x.mod, x.i8, name.c_str());
    x.exported(g);
    return g;
  };
  auto function = [&](const std::string& name) {
    LLVMValueRef f = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.voidTy, nullptr, 0, 0));
    x.exported(f);
    return f;
  };
  // OsdiDescriptor, member by member (runtime/osdi_0_4.h). The struct type is made of the
  // members' types, so LLVM lays it out as the C compiler does; both are compared below.
  std::vector<LLVMValueRef> descriptors;
  LLVMTypeRef descriptorTy = nullptr;
  size_t accessField = 0;
  for (const OsdiModel& m : models) {
    std::vector<LLVMValueRef> f;
    auto u32 = [&](uint32_t v) { f.push_back(x.ci32(v)); };
    auto ptr = [&](LLVMValueRef v) { f.push_back(v); };
    ptr(x.cstring(m.name));                    // name
    u32(m.numNodes);                           // num_nodes
    u32(m.numTerminals);                       // num_terminals
    ptr(external(m.name + "_osdi_nodes"));     // nodes
    u32(m.numEntries);                         // num_jacobian_entries
    ptr(external(m.name + "_osdi_entries"));   // jacobian_entries
    u32(m.numCollapsible);                     // num_collapsible: two pairs per collapsible branch
    ptr(m.numCollapsible ? external(m.name + "_osdi_collapsible") : null);
    u32(m.collapsedOffset);                    // collapsed_offset
    ptr(m.numNoise ? external(m.name + "_osdi_noise") : null);   // noise_sources
    u32(m.numNoise);                           // num_noise_src
    u32(2 * m.numParams + 1);                  // num_params: instance side, $mfactor, model side
    u32(m.numParams + 1);                      // num_instance_params
    u32(m.numOpvars);                          // num_opvars
    ptr(external(m.name + "_osdi_params"));    // param_opvar
    u32(m.nodeMappingOffset);                  // node_mapping_offset
    u32(m.jacobianPtrResistOffset);            // jacobian_ptr_resist_offset
    u32(m.numStates);                          // num_states: the variables that keep their value, then each $limit's last value
    u32(m.stateIdxOffset);                     // state_idx_off
    u32(m.boundStepOffset);                    // bound_step_offset: $bound_step and the next event, or none
    u32(m.instanceSize);                       // instance_size
    u32(m.modelSize);                          // model_size
    accessField = f.size();
    auto callback = [&](const char* name) { ptr(function(m.name + "_osdi_" + name)); };
    for (const char* name : {"access", "setup_model", "setup_instance", "eval", "load_noise", "load_residual_resist", "load_residual_react", "load_limit_rhs_resist",
                             "load_limit_rhs_react", "load_spice_rhs_dc", "load_spice_rhs_tran", "load_jacobian_resist", "load_jacobian_react", "load_jacobian_tran",
                             "given_flag_model", "given_flag_instance"})
      callback(name);
    u32(m.numResistEntries);                   // num_resistive_jacobian_entries
    u32(m.numReactEntries);                    // num_reactive_jacobian_entries
    callback("write_jacobian_array_resist");
    callback("write_jacobian_array_react");
    u32(0);                                    // num_inputs                       (from here on: as VerA, 0 / NULL)
    ptr(null);                                 // inputs
    ptr(null);                                 // load_jacobian_with_offset_resist
    ptr(null);                                 // load_jacobian_with_offset_react
    ptr(null);                                 // unknown_nature
    ptr(null);                                 // residual_nature
    ptr(null);                                 // noise_source_type
    ptr(null);                                 // load_noise_params
    u32(0);                                    // absdelay_count
    ptr(null);                                 // absdelay_info
    descriptors.push_back(LLVMConstStructInContext(x.c, f.data(), static_cast<unsigned>(f.size()), 0));
    descriptorTy = LLVMTypeOf(descriptors.back());
  }
  ObjectCode failed;
  if (models.empty()) {
    failed.error = "an OSDI library needs at least one module with analog contributions";
    return failed;
  }
  // The layout LLVM gives the descriptor must be the C one.
  {
    LLVMTargetRef target = nullptr;
    char* message = nullptr;
    if (LLVMGetTargetFromTriple(t.triple.c_str(), &target, &message)) {
      failed.error = "LLVM has no target for `" + t.triple + "`: " + takeMessage(message);
      return failed;
    }
    LLVMTargetMachineRef tm = LLVMCreateTargetMachine(target, t.triple.c_str(), t.cpu.c_str(), t.features.c_str(), LLVMCodeGenLevelDefault, LLVMRelocPIC, LLVMCodeModelDefault);
    LLVMTargetDataRef layout = LLVMCreateTargetDataLayout(tm);
    uint64_t size = LLVMABISizeOfType(layout, descriptorTy), access = LLVMOffsetOfElement(layout, descriptorTy, static_cast<unsigned>(accessField));
    LLVMDisposeTargetData(layout);
    LLVMDisposeTargetMachine(tm);
    if (size != sizeof(OsdiDescriptor) || access != offsetof(OsdiDescriptor, access)) {
      failed.error = std::format("the OSDI descriptor is laid out differently by LLVM ({} bytes, access at {}) and by runtime/osdi_0_4.h ({} bytes, access at {})", size, access,
                                 sizeof(OsdiDescriptor), offsetof(OsdiDescriptor, access));
      return failed;
    }
  }
  auto exported = [&](LLVMValueRef init, const char* name, bool constant) {
    LLVMValueRef g = LLVMAddGlobal(x.mod, LLVMTypeOf(init), name);
    LLVMSetInitializer(g, init);
    LLVMSetGlobalConstant(g, constant);
  };
  exported(x.ci32(OSDI_VERSION_MAJOR_CURR), "OSDI_VERSION_MAJOR", true);
  exported(x.ci32(OSDI_VERSION_MINOR_CURR), "OSDI_VERSION_MINOR", true);
  exported(x.ci32(descriptors.size()), "OSDI_NUM_DESCRIPTORS", true);
  exported(x.ci32(sizeof(OsdiDescriptor)), "OSDI_DESCRIPTOR_SIZE", true);
  exported(LLVMConstArray2(descriptorTy, descriptors.data(), descriptors.size()), "OSDI_DESCRIPTORS", false);
  // The limiting functions the library's $limit calls ask the simulator for (OSDI_LIM_TABLE,
  // UNCONFIRMED: U3): { name, number of arguments after (vnew, vold), function }, the last
  // filled in by the simulator when it loads the library. Absent when no module limits.
  uint32_t kinds = 0;
  for (const OsdiModel& m : models) kinds |= m.limitKinds;
  if (kinds) {
    static constexpr const char* kNames[VAMS_LIM_KINDS] = {"pnjlim", "fetlim", "limvds", "limitlog"};
    static constexpr uint32_t kArgs[VAMS_LIM_KINDS] = {2, 1, 0, 1};
    std::array<LLVMTypeRef, 3> fields{x.ptr, x.i32, x.ptr};
    LLVMTypeRef limTy = LLVMStructTypeInContext(x.c, fields.data(), 3, 0);
    std::vector<LLVMValueRef> e;
    for (uint32_t k = 0; k < VAMS_LIM_KINDS; ++k) {
      if (!(kinds & (1u << k))) continue;
      std::array<LLVMValueRef, 3> v{x.cstring(kNames[k]), x.ci32(kArgs[k]), null};
      e.push_back(LLVMConstStructInContext(x.c, v.data(), 3, 0));
    }
    LLVMValueRef table = LLVMAddGlobal(x.mod, LLVMArrayType2(limTy, e.size()), "OSDI_LIM_TABLE");
    LLVMSetInitializer(table, LLVMConstArray2(limTy, e.data(), e.size()));
    exported(x.ci32(e.size()), "OSDI_LIM_TABLE_LEN", true);
    // How libvamsosdi finds it: hidden names (a hidden reference to OSDI_LIM_TABLE itself
    // would hide the exported symbol).
    LLVMValueRef ref = LLVMAddGlobal(x.mod, x.ptr, "vams_osdi_lim_table");
    LLVMSetInitializer(ref, table);
    LLVMSetVisibility(ref, LLVMHiddenVisibility);
    LLVMValueRef count = LLVMAddGlobal(x.mod, x.i32, "vams_osdi_lim_table_len");
    LLVMSetInitializer(count, x.ci32(e.size()));
    LLVMSetVisibility(count, LLVMHiddenVisibility);
  }
  return finish(x, IrDump::None, true);
}

}  // namespace vams
