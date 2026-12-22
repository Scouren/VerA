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
LLVMValueRef runtimeCallback(Unit& x, const Callback& cb, LLVMTypeRef& runtimeTy) {
  std::vector<LLVMTypeRef> types{x.ptr};
  for (const char* a = cb.arguments; *a; ++a) types.push_back(typeOf(x, *a));
  runtimeTy = LLVMFunctionType(typeOf(x, cb.result), types.data(), static_cast<unsigned>(types.size()), 0);
  std::string name = std::string("vams_osdi_") + cb.name;
  LLVMValueRef callee = LLVMGetNamedFunction(x.mod, name.c_str());
  if (!callee) {
    callee = LLVMAddFunction(x.mod, name.c_str(), runtimeTy);
    x.exported(callee);   // defined in libvamsosdi.a, inside the same library: a direct call
  }
  return callee;
}
void emitCallback(Unit& x, const std::string& model, const Callback& cb, LLVMValueRef module) {
  if (LLVMGetNamedFunction(x.mod, (model + "_osdi_" + cb.name).c_str())) return;   // made for the module (Direct)
  std::vector<LLVMTypeRef> own;
  for (const char* a = cb.arguments; *a; ++a) own.push_back(typeOf(x, *a));
  LLVMTypeRef result = typeOf(x, cb.result), runtimeTy = nullptr;
  LLVMValueRef callee = runtimeCallback(x, cb, runtimeTy);
  LLVMValueRef fn = LLVMAddFunction(x.mod, (model + "_osdi_" + cb.name).c_str(), LLVMFunctionType(result, own.data(), static_cast<unsigned>(own.size()), 0));
  x.exported(fn);
  LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  std::vector<LLVMValueRef> args{module};
  for (unsigned i = 0; i < own.size(); ++i) args.push_back(LLVMGetParam(fn, i));
  LLVMValueRef r = LLVMBuildCall2(x.b, runtimeTy, callee, args.data(), static_cast<unsigned>(args.size()), "");
  if (cb.result == 'v') LLVMBuildRetVoid(x.b);
  else LLVMBuildRet(x.b, r);
}

// The callbacks a simulator calls at every iterate, made for the module instead: what vams_osdi.c does
// in loops over tables, as straight code with the module's offsets, rows and flags in it (the same
// operations in the same order per node, so the same bits). `eval` as well for a module whose kernels
// read and write nothing but numbers; whatever is out of the ordinary goes to vams_osdi_eval.
struct Direct {
  Unit& x;
  const std::string& model;
  const NodeTable& t;
  const vams_osdi_layout& l;
  LLVMBuilderRef b = x.b;
  LLVMValueRef fn = nullptr, inst = nullptr;

  static constexpr size_t kEntries = 1024;   // a flattened circuit keeps the loops

  void begin(const char* callback, const char* arguments, char result) {
    std::vector<LLVMTypeRef> types;
    for (const char* a = arguments; *a; ++a) types.push_back(typeOf(x, *a));
    fn = LLVMAddFunction(x.mod, (model + "_osdi_" + callback).c_str(), LLVMFunctionType(typeOf(x, result), types.data(), static_cast<unsigned>(types.size()), 0));
    x.exported(fn);
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
    inst = LLVMGetParam(fn, 0);
  }
  LLVMValueRef bytes(LLVMValueRef base, uint64_t offset) {
    LLVMValueRef at = x.ci64(offset);
    return LLVMBuildGEP2(b, x.i8, base, &at, 1, "");
  }
  LLVMValueRef load(LLVMTypeRef ty, LLVMValueRef ptr) {
    LLVMValueRef v = LLVMBuildLoad2(b, ty, ptr, "");
    LLVMSetAlignment(v, ty == x.i32 ? 4 : 8);
    return v;
  }
  void store(LLVMValueRef v, LLVMValueRef ptr) { LLVMSetAlignment(LLVMBuildStore(b, v, ptr), LLVMTypeOf(v) == x.i32 ? 4 : 8); }
  LLVMValueRef number(uint32_t array, uint32_t k) { return load(x.f64, bytes(inst, array + 8ull * k)); }
  LLVMValueRef add(LLVMValueRef a, LLVMValueRef c) { return x.fp(LLVMBuildFAdd(b, a, c, "")); }
  LLVMValueRef mul(LLVMValueRef a, LLVMValueRef c) { return x.fp(LLVMBuildFMul(b, a, c, "")); }
  LLVMValueRef target(LLVMValueRef dst, uint32_t node) {   // &dst[node_mapping[node]]
    LLVMValueRef at = LLVMBuildZExt(b, load(x.i32, bytes(inst, l.inst_node_mapping + 4ull * node)), x.i64, "");
    return LLVMBuildGEP2(b, x.f64, dst, &at, 1, "");
  }

  // dst[row of i] += sign * array[i], for the rows that can have a value
  void perNode(const char* callback, uint32_t array, const std::vector<uint8_t>* rows, bool negative) {
    begin(callback, "ppp", 'v');
    for (uint32_t i = 0; rows && i < t.size(); ++i) {
      if (!(*rows)[i]) continue;
      LLVMValueRef to = target(LLVMGetParam(fn, 2), i), v = number(array, i);
      store(add(load(x.f64, to), negative ? x.fp(LLVMBuildFNeg(b, v, "")) : v), to);
    }
    LLVMBuildRetVoid(b);
  }
  // J x - I(x) + lim_rhs per node; with alpha, plus alpha (Jq x + lim_rhs_q)
  void spiceRhs(const char* callback, bool tran) {
    begin(callback, tran ? "ppppd" : "pppp", 'v');
    LLVMValueRef dst = LLVMGetParam(fn, 2), alpha = tran ? LLVMGetParam(fn, 4) : nullptr;
    uint32_t e = 0;
    for (uint32_t row = 0; row < t.size(); ++row) {   // the entries are sorted by row
      if (!t.resist[row] && !t.react[row]) continue;
      LLVMValueRef to = target(dst, row), sum = load(x.f64, to);
      for (; e < t.entries.size() && t.entries[e].row == row; ++e) {
        LLVMValueRef g = t.entries[e].resist ? number(l.inst_jac, e) : nullptr;
        if (tran && t.entries[e].react) {
          LLVMValueRef c = mul(alpha, number(l.inst_jac_q, e));
          g = g ? add(g, c) : c;
        }
        if (g) sum = add(sum, mul(g, number(l.inst_x, t.entries[e].col)));
      }
      LLVMValueRef v = x.fp(LLVMBuildFNeg(b, number(l.inst_res, row), ""));
      if (!t.limits.empty()) v = add(number(l.inst_lim_res, row), v);
      if (tran && !t.limits.empty()) v = add(v, mul(alpha, number(l.inst_lim_q, row)));
      store(add(sum, v), to);
    }
    LLVMBuildRetVoid(b);
  }
  // *pointer[k] += resist[k] and / or alpha * react[k]; a null pointer: nothing wants the entry
  void jacobian(const char* callback, uint32_t pointers, bool resist, bool react) {
    begin(callback, react ? "ppd" : "pp", 'v');
    LLVMValueRef nowhere = LLVMBuildAlloca(b, x.f64, "nowhere");
    store(LLVMConstReal(x.f64, 0.0), nowhere);
    for (uint32_t k = 0; k < t.entries.size(); ++k) {
      LLVMValueRef g = resist && t.entries[k].resist ? number(l.inst_jac, k) : nullptr;
      if (react && t.entries[k].react) {
        LLVMValueRef c = mul(LLVMGetParam(fn, 2), number(l.inst_jac_q, k));
        g = g ? add(g, c) : c;
      }
      if (!g) continue;
      LLVMValueRef p = load(x.ptr, bytes(inst, pointers + sizeof(double*) * k));
      p = LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntEQ, p, LLVMConstNull(x.ptr), ""), nowhere, p, "");
      store(add(load(x.f64, p), g), p);
    }
    LLVMBuildRetVoid(b);
  }
  void array(const char* callback, uint32_t from, bool react) {   // the entries that have the part, one after the other
    begin(callback, "ppp", 'v');
    uint64_t n = 0;
    std::vector<LLVMValueRef> values;
    for (uint32_t k = 0; k < t.entries.size(); ++k)
      if (react ? t.entries[k].react : t.entries[k].resist) values.push_back(number(from, k));
    for (LLVMValueRef v : values) store(v, bytes(LLVMGetParam(fn, 2), 8 * n++));
    LLVMBuildRetVoid(b);
  }

  // eval(handle, inst, model, info) of a module without a vams_env, a state or a $limit.
  void eval(LLVMValueRef module, LLVMValueRef general, const vams_dev_layout& dev) {
    begin("eval", "pppp", 'i');
    LLVMValueRef handle = LLVMGetParam(fn, 0), info = LLVMGetParam(fn, 3);
    inst = LLVMGetParam(fn, 1);
    auto block = [&](const char* name) { return LLVMAppendBasicBlockInContext(x.c, fn, name); };
    LLVMBasicBlockRef given = block("given"), ready = block("ready"), full = block("full"), resistive = block("resistive"), judged = block("evaluated"), good = block("good"),
                      scale = block("scale"), kept = block("kept"), other = block("general");
    LLVMValueRef null = LLVMConstNull(x.ptr);
    LLVMBuildCondBr(b, LLVMBuildOr(b, LLVMBuildICmp(b, LLVMIntEQ, inst, null, ""), LLVMBuildICmp(b, LLVMIntEQ, info, null, ""), ""), other, given);
    LLVMPositionBuilderAtEnd(b, given);
    LLVMValueRef statusAt = bytes(inst, l.inst_status), state = load(x.i32, statusAt), solve = load(x.ptr, bytes(info, offsetof(OsdiSimInfo, prev_solve)));
    LLVMValueRef usable = LLVMBuildAnd(b, LLVMBuildICmp(b, LLVMIntNE, LLVMBuildAnd(b, state, x.ci32(VAMS_OSDI_READY), ""), x.ci32(0), ""), LLVMBuildICmp(b, LLVMIntNE, solve, null, ""), "");
    LLVMBuildCondBr(b, usable, ready, other);
    LLVMPositionBuilderAtEnd(b, ready);
    LLVMValueRef flags = load(x.i32, bytes(info, offsetof(OsdiSimInfo, flags))), time = load(x.f64, bytes(info, offsetof(OsdiSimInfo, abstime)));
    std::vector<LLVMValueRef> v;
    for (uint32_t i = 0; i < t.size(); ++i) v.push_back(load(x.f64, target(solve, i)));
    for (uint32_t i = 0; i < t.size(); ++i) store(v[i], bytes(inst, l.inst_x + 8ull * i));
    LLVMValueRef d = bytes(inst, l.inst_dev), T = load(x.f64, bytes(d, offsetof(vams_dev_instance, temperature)));
    LLVMValueRef X = bytes(inst, l.inst_x), P = bytes(d, dev.inst_row), cache = bytes(d, dev.inst_cache), RES = bytes(inst, l.inst_res), CHG = bytes(inst, l.inst_q), JR = bytes(inst, l.inst_jac),
                 JQ = bytes(inst, l.inst_jac_q);
    constexpr uint32_t kResist = CALC_RESIST_RESIDUAL | CALC_RESIST_JACOBIAN | CALC_RESIST_LIM_RHS, kReact = CALC_REACT_RESIDUAL | CALC_REACT_JACOBIAN | CALC_REACT_LIM_RHS;
    LLVMValueRef calc = LLVMBuildAnd(b, flags, x.ci32(kResist | kReact), "");
    LLVMValueRef reactive = x.opt.osdiCalcAll ? LLVMConstInt(x.i1, 1, 0)
                                              : LLVMBuildOr(b, LLVMBuildICmp(b, LLVMIntEQ, calc, x.ci32(0), ""), LLVMBuildICmp(b, LLVMIntNE, LLVMBuildAnd(b, calc, x.ci32(kReact), ""), x.ci32(0), ""), "");
    LLVMBuildCondBr(b, reactive, full, resistive);
    auto call = [&](const char* kernel, std::vector<LLVMValueRef> args) {
      LLVMValueRef k = LLVMGetNamedFunction(x.mod, (model + kernel).c_str());
      return LLVMBuildCall2(b, LLVMGlobalGetValueType(k), k, args.data(), static_cast<unsigned>(args.size()), "");
    };
    LLVMPositionBuilderAtEnd(b, full);
    LLVMValueRef s1 = call("_eval_nodes", {X, P, cache, T, time, RES, CHG, JR, JQ, null, null, null});
    LLVMBuildBr(b, judged);
    LLVMPositionBuilderAtEnd(b, resistive);
    LLVMValueRef s2 = call("_eval_nodes_resist", {X, P, cache, T, time, RES, JR, null, null, null});
    LLVMBuildBr(b, judged);
    LLVMPositionBuilderAtEnd(b, judged);
    LLVMValueRef s = LLVMBuildPhi(b, x.i32, "status");
    LLVMAddIncoming(s, &s1, &full, 1);
    LLVMAddIncoming(s, &s2, &resistive, 1);
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, s, x.ci32(0), ""), good, other);   // an index error, a branch that did not settle: said there
    LLVMPositionBuilderAtEnd(b, good);
    LLVMValueRef m = load(x.f64, bytes(d, offsetof(vams_dev_instance, mfactor))), one = LLVMConstReal(x.f64, 1.0);
    LLVMBuildCondBr(b, LLVMBuildFCmp(b, LLVMRealUEQ, m, one, ""), kept, scale);
    LLVMPositionBuilderAtEnd(b, scale);
    auto scaled = [&](uint32_t from, uint32_t k, LLVMValueRef by) { store(mul(number(from, k), by), bytes(inst, from + 8ull * k)); };
    LLVMValueRef mq = LLVMBuildSelect(b, reactive, m, one, "");   // the charges of a resistive evaluation are the last one's, scaled then
    for (uint32_t i = 0; i < t.size(); ++i) scaled(l.inst_res, i, m), scaled(l.inst_q, i, mq);
    for (uint32_t k = 0; k < t.entries.size(); ++k) {
      if (t.entries[k].resist) scaled(l.inst_jac, k, m);
      if (t.entries[k].react) scaled(l.inst_jac_q, k, mq);
    }
    LLVMBuildBr(b, kept);
    LLVMPositionBuilderAtEnd(b, kept);
    LLVMValueRef op = LLVMBuildAnd(b, flags, x.ci32(CALC_OP), "");
    LLVMValueRef commits = LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntNE, op, x.ci32(0), ""), x.ci32(VAMS_OSDI_EVALUATED | VAMS_OSDI_OP_COMMITS), x.ci32(VAMS_OSDI_EVALUATED), "");
    store(LLVMBuildOr(b, state, commits, ""), statusAt);
    store(LLVMBuildAnd(b, flags, x.ci32(~uint32_t(CALC_OP)), ""), bytes(inst, l.inst_flags));
    store(time, bytes(inst, l.inst_t_eval));
    store(time, bytes(d, offsetof(vams_dev_instance, t_eval)));
    store(x.ci32(0), bytes(d, offsetof(vams_dev_instance, last_status)));
    LLVMBuildRet(b, x.ci32(0));
    LLVMPositionBuilderAtEnd(b, other);
    std::array<LLVMValueRef, 5> args{module, handle, inst, LLVMGetParam(fn, 2), info};
    LLVMValueRef r = LLVMBuildCall2(b, LLVMGlobalGetValueType(general), general, args.data(), 5, "");
    LLVMSetTailCall(r, 1);
    LLVMBuildRet(b, r);
  }
};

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
                                                    const NodeTable& t, const vams_dev_layout& devLayout, bool needsEnv, const HModule* hir,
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
  const vams_osdi_layout l = vams_osdi_layout_of(nodes, params, entries, t.state + limits, collapsible, devLayout.card_size, devLayout.inst_size);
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
  if (entries <= Direct::kEntries && !std::getenv("VAMSC_OSDI_GENERAL")) {   // measurement switch
    Direct d{x, name, t, l};
    const std::vector<uint8_t> all(nodes, 1);
    d.perNode("load_residual_resist", l.inst_res, &t.resist, false);
    d.perNode("load_residual_react", l.inst_q, &t.react, false);
    d.perNode("load_limit_rhs_resist", l.inst_lim_res, t.limits.empty() ? nullptr : &all, true);
    d.perNode("load_limit_rhs_react", l.inst_lim_q, t.limits.empty() ? nullptr : &all, true);
    d.spiceRhs("load_spice_rhs_dc", false);
    d.spiceRhs("load_spice_rhs_tran", true);
    d.jacobian("load_jacobian_resist", l.inst_jac_ptr, true, false);
    d.jacobian("load_jacobian_react", l.inst_react_ptr, false, true);
    d.jacobian("load_jacobian_tran", l.inst_jac_ptr, true, true);
    d.array("write_jacobian_array_resist", l.inst_jac, false);
    d.array("write_jacobian_array_react", l.inst_jac_q, true);
    if (!needsEnv && t.limits.empty() && t.state == 0) {
      const Callback* general = std::ranges::find_if(kCallbacks, [](const Callback& c) { return std::string_view(c.name) == "eval"; });
      LLVMTypeRef ty = nullptr;
      d.eval(module, runtimeCallback(x, *general, ty), devLayout);
    }
  }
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
