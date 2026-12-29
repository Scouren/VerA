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
// current is an unknown; then the implicit unknowns. Jacobian entries
// are the node form's. States are the variables that keep their value from one point to
// the next. EXTEND(osdi): noise sources, collapsible pairs and op-vars are further tables
// of the same kind.
#include <cstddef>
#include <numeric>

#include "../../runtime/vams_device.h"
#include "../../runtime/vams_osdi.h"
#include "llvm_unit.h"

namespace vams {
namespace be {
namespace {

struct Callback {
  const char* name;
  char result;            // 'v' void, 'p' pointer, 'i' uint32_t
  const char* arguments;  // 'p' pointer, 'i' uint32_t, 'd' double, 's' size_t
  size_t descriptorOffset;
  int since = 3;  // the OSDI version (0.x) that has it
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
    {"given_flag_model", 'i', "pi", offsetof(OsdiDescriptor, given_flag_model), 4},
    {"given_flag_instance", 'i', "pi", offsetof(OsdiDescriptor, given_flag_instance), 4},
    {"write_jacobian_array_resist", 'v', "ppp", offsetof(OsdiDescriptor, write_jacobian_array_resist), 4},
    {"write_jacobian_array_react", 'v', "ppp", offsetof(OsdiDescriptor, write_jacobian_array_react), 4},
    {"load_jacobian_with_offset_resist", 'v', "pps", offsetof(OsdiDescriptor, load_jacobian_with_offset_resist), 4},
    {"load_jacobian_with_offset_react", 'v', "pps", offsetof(OsdiDescriptor, load_jacobian_with_offset_react), 4},
    {"load_noise_params", 'v', "pppp", offsetof(OsdiDescriptor, load_noise_params), 4},
    {"accept", 'v', "ppp", offsetof(OsdiDescriptor_0_5, tail) + offsetof(OsdiTail_0_5, accept), 5},
};

LLVMTypeRef typeOf(const Unit& x, char c) {
  return c == 'p' ? x.ptr : c == 'i' ? x.i32 : c == 'd' ? x.f64 : c == 's' ? x.i64 : x.voidTy;
}

// <m>_osdi_<callback>(args...) { return vams_osdi_<callback>(module, args...); }
LLVMValueRef runtimeCallback(Unit& x, const Callback& cb, LLVMTypeRef& runtimeTy) {
  std::vector<LLVMTypeRef> types{x.ptr};
  for (const char* a = cb.arguments; *a; ++a) types.push_back(typeOf(x, *a));
  runtimeTy = LLVMFunctionType(typeOf(x, cb.result), types.data(), static_cast<unsigned>(types.size()), 0);
  std::string name = std::string("vams_osdi_") + cb.name;
  LLVMValueRef callee = LLVMGetNamedFunction(x.mod, name.c_str());
  if (!callee) {
    callee = LLVMAddFunction(x.mod, name.c_str(), runtimeTy);
    x.exported(callee);  // defined in libvamsosdi.a, inside the same library: a direct call
  }
  return callee;
}
void emitCallback(Unit& x, const std::string& model, const Callback& cb, LLVMValueRef module) {
  if (LLVMGetNamedFunction(x.mod, (model + "_osdi_" + cb.name).c_str())) return;  // made for the module (Direct)
  std::vector<LLVMTypeRef> own;
  for (const char* a = cb.arguments; *a; ++a) own.push_back(typeOf(x, *a));
  LLVMTypeRef result = typeOf(x, cb.result), runtimeTy = nullptr;
  LLVMValueRef callee = runtimeCallback(x, cb, runtimeTy);
  LLVMValueRef fn = LLVMAddFunction(x.mod, (model + "_osdi_" + cb.name).c_str(),
                                    LLVMFunctionType(result, own.data(), static_cast<unsigned>(own.size()), 0));
  x.exported(fn);
  LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  std::vector<LLVMValueRef> args{module};
  for (unsigned i = 0; i < own.size(); ++i) args.push_back(LLVMGetParam(fn, i));
  LLVMValueRef r = LLVMBuildCall2(x.b, runtimeTy, callee, args.data(), static_cast<unsigned>(args.size()), "");
  if (cb.result == 'v')
    LLVMBuildRetVoid(x.b);
  else
    LLVMBuildRet(x.b, r);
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

  static constexpr size_t kEntries = 256;   // a larger device (a flattened circuit): loops over constant tables
  static constexpr uint32_t kPieces = 128;  // ... and any callback of more pieces of straight code than this
  static constexpr uint32_t kRun =
      12;  // so many like elements in a row are a loop: straight code is no faster, and LLVM's time grows with its square

  void begin(const char* callback, const char* arguments, char result) {
    std::vector<LLVMTypeRef> types;
    for (const char* a = arguments; *a; ++a) types.push_back(typeOf(x, *a));
    fn = LLVMAddFunction(x.mod, (model + "_osdi_" + callback).c_str(),
                         LLVMFunctionType(typeOf(x, result), types.data(), static_cast<unsigned>(types.size()), 0));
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
  void store(LLVMValueRef v, LLVMValueRef ptr) {
    LLVMSetAlignment(LLVMBuildStore(b, v, ptr), LLVMTypeOf(v) == x.i32 ? 4 : 8);
  }
  LLVMValueRef number(uint32_t array, uint32_t k) { return load(x.f64, bytes(inst, array + 8ull * k)); }
  LLVMValueRef add(LLVMValueRef a, LLVMValueRef c) { return x.fp(LLVMBuildFAdd(b, a, c, "")); }
  LLVMValueRef mul(LLVMValueRef a, LLVMValueRef c) { return x.fp(LLVMBuildFMul(b, a, c, "")); }
  LLVMValueRef target(LLVMValueRef dst, uint32_t node) {
    return target(dst, x.ci64(node));
  }  // &dst[node_mapping[node]]
  LLVMValueRef target(LLVMValueRef dst, LLVMValueRef node) {
    LLVMValueRef at = LLVMBuildZExt(b, load(x.i32, element(x.i32, l.inst_node_mapping, node)), x.i64, "");
    return LLVMBuildGEP2(b, x.f64, dst, &at, 1, "");
  }
  LLVMValueRef element(LLVMTypeRef ty, uint32_t array, LLVMValueRef k) {
    return LLVMBuildGEP2(b, ty, bytes(inst, array), &k, 1, "");
  }
  // body(k) for k = first .. end-1, a loop
  template <class Body>
  void loop(uint64_t first, uint64_t end, uint64_t step, Body&& body) {
    LLVMBasicBlockRef from = LLVMGetInsertBlock(b), head = block("each"), done = block("done");
    LLVMBuildBr(b, head);
    LLVMPositionBuilderAtEnd(b, head);
    LLVMValueRef k = LLVMBuildPhi(b, x.i64, "k"), start = x.ci64(first);
    body(k);
    LLVMValueRef next = LLVMBuildAdd(b, k, x.ci64(step), "");
    LLVMBasicBlockRef last = LLVMGetInsertBlock(b);
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, next, x.ci64(end), ""), head, done);
    LLVMAddIncoming(k, &start, &from, 1);
    LLVMAddIncoming(k, &next, &last, 1);
    LLVMPositionBuilderAtEnd(b, done);
  }
  LLVMValueRef numbers(const std::vector<uint32_t>& v) {  // a constant table
    return x.table(v, ".osdi_index", 4);
  }
  LLVMValueRef entryOf(LLVMValueRef table, LLVMValueRef k) {
    return LLVMBuildZExt(b, load(x.i32, LLVMBuildGEP2(b, x.i32, table, &k, 1, "")), x.i64, "");
  }
  // body(k) for the elements 0 .. n-1 that are wanted, in order: a loop for a long run, straight code for a short
  // one, and where that is a lot of code, one loop over a table of them.
  template <class Wanted, class Body>
  void forEach(uint32_t n, Wanted&& wanted, Body&& body) {
    std::vector<uint32_t> list;
    std::vector<std::pair<uint32_t, uint32_t>> runs;
    uint32_t pieces = 0;
    for (uint32_t first = 0, end; first < n; first = end) {
      const bool on = wanted(first);
      for (end = first + 1; end < n && wanted(end) == on;) ++end;
      if (!on) continue;
      runs.push_back({first, end});
      pieces += end - first < kRun ? end - first : 4;
      for (uint32_t k = first; k < end; ++k) list.push_back(k);
    }
    if (pieces > kPieces) {
      LLVMValueRef table = numbers(list);
      return loop(0, list.size(), 1, [&](LLVMValueRef k) { body(entryOf(table, k)); });
    }
    for (auto [first, end] : runs) {
      if (end - first >= kRun)
        loop(first, end, 1, body);
      else
        for (uint32_t k = first; k < end; ++k) body(x.ci64(k));
    }
  }
  template <class Body>
  void forRange(uint32_t n, Body&& body) {  // body(k) for k < n
    if (n >= kRun) return loop(0, n, 1, body);
    for (uint32_t k = 0; k < n; ++k) body(x.ci64(k));
  }
  // array[0 .. n) *= by, in vectors
  void scaleArray(uint32_t array, uint32_t n, LLVMValueRef by) {
    const unsigned widest = std::clamp(x.target.vectorWidth, 1u, 8u);
    auto scale = [&](LLVMValueRef k, unsigned lanes) {
      LLVMValueRef at = element(x.f64, array, k), v = LLVMBuildLoad2(b, x.vec(lanes), at, "");
      LLVMSetAlignment(v, 8);
      LLVMSetAlignment(LLVMBuildStore(b, mul(v, x.splat(by, lanes)), at), 8);
    };
    uint32_t k = 0;
    if (n > 8 * widest) {
      k = n / widest * widest;
      loop(0, k, widest, [&](LLVMValueRef i) { scale(i, widest); });
    }
    while (k < n) {
      unsigned lanes = widest;
      while (k + lanes > n) lanes /= 2;
      scale(x.ci64(k), lanes);
      k += lanes;
    }
  }

  // body(list) for the entries: where the card makes those behind the first group 0, for that group; else for all of them, in
  // the order of rows and columns, so that a sum adds up as it does in a library with one group.
  template <class Body>
  void grouped(Body&& body) {
    std::vector<uint32_t> all(t.entries.size());
    std::iota(all.begin(), all.end(), 0u);
    if (!t.split()) return body(all);
    LLVMBasicBlockRef few = block("few"), every = block("every"), done = block("added");
    x.weigh(LLVMBuildCondBr(b, any(load(x.i32, bytes(inst, l.inst_status)), VAMS_OSDI_NARROW), few, every), true);
    LLVMPositionBuilderAtEnd(b, few);
    body(std::vector<uint32_t>(all.begin(), all.begin() + t.dense));
    LLVMBuildBr(b, done);
    LLVMPositionBuilderAtEnd(b, every);
    std::ranges::sort(all, {}, [&](uint32_t e) { return std::pair(t.entries[e].row, t.entries[e].col); });
    body(all);
    LLVMBuildBr(b, done);
    LLVMPositionBuilderAtEnd(b, done);
  }

  // dst[row of i] += sign * array[i], for the rows that can have a value
  void perNode(const char* callback, uint32_t array, const std::vector<uint8_t>* rows, bool negative) {
    begin(callback, "ppp", 'v');
    if (rows)
      forEach(
          t.size(), [&](uint32_t i) { return (*rows)[i] != 0; },
          [&](LLVMValueRef i) {
            LLVMValueRef to = target(LLVMGetParam(fn, 2), i), v = load(x.f64, element(x.f64, array, i));
            store(add(load(x.f64, to), negative ? x.fp(LLVMBuildFNeg(b, v, "")) : v), to);
          });
    LLVMBuildRetVoid(b);
  }
  // J x, then lim_rhs - I(x), per node; with alpha, plus alpha (Jq x + lim_rhs_q). Two rounds, as nodes that are one unknown of
  // the simulator (collapsed, ground) share a target and the sums must be taken in the order of vams_osdi.c.
  void spiceRhs(const char* callback, bool tran) {
    begin(callback, tran ? "ppppd" : "pppp", 'v');
    LLVMValueRef dst = LLVMGetParam(fn, 2), alpha = tran ? LLVMGetParam(fn, 4) : nullptr;
    if (tran) {  // alpha 0: the static right-hand side, whatever the charges are
      LLVMBasicBlockRef still = LLVMAppendBasicBlockInContext(x.c, fn, "static"),
                        moving = LLVMAppendBasicBlockInContext(x.c, fn, "moving");
      LLVMBuildCondBr(b, LLVMBuildFCmp(b, LLVMRealUNE, alpha, LLVMConstReal(x.f64, 0.0), ""), moving, still);
      LLVMPositionBuilderAtEnd(b, still);
      LLVMValueRef dc = LLVMGetNamedFunction(x.mod, (model + "_osdi_load_spice_rhs_dc").c_str());
      std::array<LLVMValueRef, 4> args{inst, LLVMGetParam(fn, 1), dst, LLVMGetParam(fn, 3)};
      LLVMSetTailCall(LLVMBuildCall2(b, LLVMGlobalGetValueType(dc), dc, args.data(), 4, ""), 1);
      LLVMBuildRetVoid(b);
      LLVMPositionBuilderAtEnd(b, moving);
    }
    if (t.entries.size() > kEntries) return rhsLoops(dst, alpha);
    std::vector<LLVMValueRef> to(t.size()), known(t.size());
    for (uint32_t i = 0; i < t.size(); ++i)
      if (t.resist[i] || t.react[i]) to[i] = target(dst, i);
    auto at = [&](uint32_t col) {
      return known[col] ? known[col] : known[col] = number(l.inst_x, col);
    };
    auto group = [&](const std::vector<uint32_t>& list) {
      std::ranges::fill(known, nullptr);
      size_t k = 0;
      for (uint32_t row = 0; row < t.size(); ++row) {  // the list is sorted by row
        LLVMValueRef sum = nullptr;
        for (; k < list.size() && t.entries[list[k]].row == row; ++k) {
          const uint32_t e = list[k];
          LLVMValueRef g = t.entries[e].resist ? number(l.inst_jac, e) : nullptr;
          if (tran && t.entries[e].react) {
            LLVMValueRef c = mul(alpha, number(l.inst_jac_q, t.reactAt(e)));
            g = g ? add(g, c) : c;
          }
          if (!g) continue;
          if (!to[row]) to[row] = target(dst, row);
          if (!sum) sum = load(x.f64, to[row]);
          sum = add(sum, mul(g, at(t.entries[e].col)));
        }
        if (sum) store(sum, to[row]);
      }
    };
    grouped(group);
    for (uint32_t row = 0; row < t.size(); ++row) {
      if (!to[row]) continue;
      LLVMValueRef v = x.fp(LLVMBuildFNeg(b, number(l.inst_res, row), ""));
      if (!t.limits.empty()) v = x.fp(LLVMBuildFSub(b, number(l.inst_lim_res, row), number(l.inst_res, row), ""));
      if (tran && !t.limits.empty()) v = add(v, mul(alpha, number(l.inst_lim_q, row)));
      store(add(load(x.f64, to[row]), v), to[row]);
    }
    LLVMBuildRetVoid(b);
  }
  // The same for a large device: a row at a time, its sum in a register, over tables of the rows and the columns.
  void rhsLoops(LLVMValueRef dst, LLVMValueRef alpha) {
    std::vector<uint32_t> rows, starts, cols;
    for (uint32_t e = 0; e < t.entries.size(); ++e) {
      if (rows.empty() || rows.back() != t.entries[e].row) rows.push_back(t.entries[e].row), starts.push_back(e);
      cols.push_back(t.entries[e].col);
    }
    starts.push_back(static_cast<uint32_t>(t.entries.size()));
    LLVMValueRef rowTable = numbers(rows), startTable = numbers(starts), colTable = numbers(cols);
    loop(0, rows.size(), 1, [&](LLVMValueRef r) {
      LLVMValueRef to = target(dst, entryOf(rowTable, r)), begin = load(x.f64, to), first = entryOf(startTable, r);
      LLVMValueRef end = entryOf(startTable, LLVMBuildAdd(b, r, x.ci64(1), ""));
      LLVMBasicBlockRef from = LLVMGetInsertBlock(b), each = block("entry"), done = block("row");
      LLVMBuildBr(b, each);
      LLVMPositionBuilderAtEnd(b, each);
      LLVMValueRef k = LLVMBuildPhi(b, x.i64, "k"), sum = LLVMBuildPhi(b, x.f64, "sum");
      LLVMValueRef g = load(x.f64, element(x.f64, l.inst_jac, k));  // 0 for an entry without the part
      if (alpha) g = add(g, mul(alpha, load(x.f64, element(x.f64, l.inst_jac_q, k))));
      LLVMValueRef more = add(sum, mul(g, load(x.f64, element(x.f64, l.inst_x, entryOf(colTable, k))))),
                   next = LLVMBuildAdd(b, k, x.ci64(1), "");
      LLVMAddIncoming(k, &first, &from, 1);
      LLVMAddIncoming(k, &next, &each, 1);
      LLVMAddIncoming(sum, &begin, &from, 1);
      LLVMAddIncoming(sum, &more, &each, 1);
      LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, next, end, ""), each, done);
      LLVMPositionBuilderAtEnd(b, done);
      store(more, to);
    });
    forEach(
        t.size(), [](uint32_t) { return true; },
        [&](LLVMValueRef i) {
          auto of = [&](uint32_t array) {
            return load(x.f64, element(x.f64, array, i));
          };
          LLVMValueRef v = t.limits.empty() ? x.fp(LLVMBuildFNeg(b, of(l.inst_res), ""))
                                            : x.fp(LLVMBuildFSub(b, of(l.inst_lim_res), of(l.inst_res), ""));
          if (alpha && !t.limits.empty()) v = add(v, mul(alpha, of(l.inst_lim_q)));
          LLVMValueRef to = target(dst, i);
          store(add(load(x.f64, to), v), to);
        });
    LLVMBuildRetVoid(b);
  }
  // *pointer[k] += resist[k] and / or alpha * react[k]; a null pointer: nothing wants the entry
  void jacobian(const char* callback, uint32_t pointers, bool resist, bool react) {
    begin(callback, react ? "ppd" : "pp", 'v');
    LLVMValueRef nowhere = LLVMBuildAlloca(b, x.f64, "nowhere");
    store(LLVMConstReal(x.f64, 0.0), nowhere);
    const uint32_t entries = static_cast<uint32_t>(t.entries.size());
    auto part = [&](LLVMValueRef k, LLVMValueRef kq, bool r, bool q) {
      LLVMValueRef g = r ? load(x.f64, element(x.f64, l.inst_jac, k)) : nullptr;
      if (q) {
        LLVMValueRef c = mul(LLVMGetParam(fn, 2), load(x.f64, element(x.f64, l.inst_jac_q, kq)));
        g = g ? add(g, c) : c;
      }
      LLVMValueRef p = load(x.ptr, element(x.ptr, pointers, k));
      p = LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntEQ, p, LLVMConstNull(x.ptr), ""), nowhere, p, "");
      store(add(load(x.f64, p), g), p);
    };
    if (t.split()) {
      grouped([&](const std::vector<uint32_t>& list) {
        for (uint32_t k : list)
          if ((resist && t.entries[k].resist) || (react && t.entries[k].react)) {
            const uint32_t own = resist ? k : t.reactAt(k);  // the reactive pointers stand where the reactive values do
            part(x.ci64(own), x.ci64(t.reactAt(k)), resist && t.entries[k].resist, react && t.entries[k].react);
          }
      });
    } else if (resist && react) {  // every entry has a part; the part it has not is a 0 no kernel writes
      if (entries > kPieces && t.reactPlace.empty())
        loop(0, entries, 1, [&](LLVMValueRef k) { part(k, k, true, true); });
      else
        for (uint32_t k = 0; k < entries; ++k)
          part(x.ci64(k), x.ci64(t.reactAt(k)), t.entries[k].resist, t.entries[k].react);
    } else if (react && !t.reactPlace.empty()) {
      forRange(t.reactRoom(), [&](LLVMValueRef k) { part(k, k, false, true); });
    } else {
      forEach(
          entries, [&](uint32_t k) { return react ? t.entries[k].react : t.entries[k].resist; },
          [&](LLVMValueRef k) { part(k, k, resist, react); });
    }
    LLVMBuildRetVoid(b);
  }
  void array(const char* callback, uint32_t from, bool react) {  // the entries that have the part, one after the other
    begin(callback, "ppp", 'v');
    if (react && !t.reactPlace.empty()) {
      if (t.reactRoom()) LLVMBuildMemCpy(b, LLVMGetParam(fn, 2), 8, bytes(inst, from), 8, x.ci64(8ull * t.reactRoom()));
      LLVMBuildRetVoid(b);
      return;
    }
    // where the caller's array is, nothing of the instance is
    uint32_t n = 0, first = 0, runs = 0;
    std::vector<uint32_t> to(t.entries.size()), list;
    for (uint32_t k = 0; k < t.entries.size(); ++k)
      to[k] = (react ? t.entries[k].react : t.entries[k].resist) ? n++ : UINT32_MAX;
    for (uint32_t k = 0; k < t.entries.size(); ++k)
      if (to[k] != UINT32_MAX) list.push_back(k), runs += k == 0 || to[k - 1] == UINT32_MAX;
    if (runs > kPieces / 4) {
      LLVMValueRef table = numbers(list);
      loop(0, list.size(), 1, [&](LLVMValueRef k) {
        LLVMValueRef v = load(x.f64, element(x.f64, from, entryOf(table, k)));
        store(v, LLVMBuildGEP2(b, x.f64, LLVMGetParam(fn, 2), &k, 1, ""));
      });
      LLVMBuildRetVoid(b);
      return;
    }
    while (first < t.entries.size()) {  // runs, copied whole
      uint32_t end = first + 1;
      while (end < t.entries.size() && (to[end] == UINT32_MAX) == (to[first] == UINT32_MAX)) ++end;
      if (to[first] != UINT32_MAX)
        LLVMBuildMemCpy(b, bytes(LLVMGetParam(fn, 2), 8ull * to[first]), 8, bytes(inst, from + 8ull * first), 8,
                        x.ci64(8ull * (end - first)));
      first = end;
    }
    LLVMBuildRetVoid(b);
  }

  LLVMBasicBlockRef block(const char* name) { return LLVMAppendBasicBlockInContext(x.c, fn, name); }
  LLVMValueRef select(LLVMValueRef c, LLVMValueRef a, LLVMValueRef d) { return LLVMBuildSelect(b, c, a, d, ""); }
  LLVMValueRef any(LLVMValueRef word, uint32_t bits) {
    return LLVMBuildICmp(b, LLVMIntNE, LLVMBuildAnd(b, word, x.ci32(bits), ""), x.ci32(0), "");
  }
  void storeByte(LLVMValueRef v, LLVMValueRef ptr) {
    LLVMSetAlignment(LLVMBuildStore(b, (LLVMTypeOf(v) == x.i8 ? v : LLVMBuildZExt(b, v, x.i8, "")), ptr), 1);
  }
  LLVMValueRef callRuntime(const char* name, char result, const char* arguments, std::vector<LLVMValueRef> args) {
    std::vector<LLVMTypeRef> types;
    for (const char* a = arguments; *a; ++a) types.push_back(typeOf(x, *a));
    LLVMTypeRef ty = LLVMFunctionType(typeOf(x, result), types.data(), static_cast<unsigned>(types.size()), 0);
    LLVMValueRef callee = LLVMGetNamedFunction(x.mod, name);
    if (!callee) x.exported(callee = LLVMAddFunction(x.mod, name, ty));
    return LLVMBuildCall2(b, ty, callee, args.data(), static_cast<unsigned>(args.size()), "");
  }

  // In a circuit whose instances fill more than the second-level cache, an evaluation waits for its own instance: its
  // lines are asked for at once, from the head to the end of the fixed part, the state it leaves and the first
  // numbers of the set-up cache (those that every evaluation reads come first: SetupPlan).
  void prefetchInstance(const vams_dev_layout& dev,
                        uint64_t head) {  // head: of a vams_dev_instance, from where on it is read
    struct
        Settings {  // VAMSC_OSDI_PREFETCH=<KiB of instances from which>[,<cells of the set-up cache>[,<1: the state too>]] (measurement switch; 0: none)
      uint64_t fromKiB = 1024, cells = 512, state = 1;
      Settings() {
        const char* v = std::getenv("VAMSC_OSDI_PREFETCH");
        if (!v) return;
        char* end = nullptr;
        fromKiB = std::strtoull(v, &end, 10);
        if (*end == ',') cells = std::strtoull(end + 1, &end, 10);
        if (*end == ',') state = std::strtoull(end + 1, &end, 10);
      }
    };
    static const Settings set;
    if (set.fromKiB == 0 || l.inst_size + dev.shared_size < 1024) return;
    LLVMValueRef hot = LLVMGetNamedGlobal(x.mod, "vams_osdi_hot");
    if (!hot) x.exported(hot = LLVMAddGlobal(x.mod, x.i64, "vams_osdi_hot"));
    LLVMBasicBlockRef fetch = block("fetch"), go = block("go");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntUGT, load(x.i64, hot), x.ci64(set.fromKiB * 1024), ""), fetch, go);
    LLVMPositionBuilderAtEnd(b, fetch);
    LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID("llvm.prefetch", 13), &x.ptr, 1);
    auto lines = [&](LLVMValueRef of, uint64_t from, uint64_t to, bool write) {
      for (uint64_t at = from; at < to; at += 64) {
        std::array<LLVMValueRef, 4> args{bytes(of, at), x.ci32(write), x.ci32(3), x.ci32(1)};
        LLVMBuildCall2(b, LLVMGlobalGetValueType(f), f, args.data(), 4, "");
      }
    };
    LLVMValueRef cache = load(x.ptr, bytes(inst, l.inst_dev + offsetof(vams_dev_instance, cache)));
    lines(inst, l.inst_dev + head, l.inst_dev + sizeof(vams_dev_instance), false);
    if (set.state) lines(inst, l.inst_dev + dev.inst_prev, l.inst_dev + dev.inst_lim_prev, true);
    if (t.split()) {
      lines(inst, l.inst_status, l.inst_jac + 8ull * t.dense, false);
      lines(inst, l.inst_jac_ptr, l.inst_jac_ptr + 8ull * t.dense, false);
    } else {
      lines(inst, l.inst_status, l.inst_q, false);
    }
    lines(cache, 0, 8 * std::min<uint64_t>(t.early ? t.early : t.cache - t.cardCache, set.cells), false);
    if (t.earlyCard) lines(load(x.ptr, cache), 0, 8 * std::min<uint64_t>(t.earlyCard, set.cells), false);
    LLVMBuildBr(b, go);
    LLVMPositionBuilderAtEnd(b, go);
  }

  // eval(handle, inst, model, info): vams_osdi_eval with what the module has and has not in it: only the parts of
  // vams_env, the states and the limits it uses. What is rare is called: an evaluation that printed, ended or failed
  // (vams_osdi_finish), the text and the operators of the point before (vams_osdi_commit). An accepted point (CALC_OP of a
  // host that says so) of a module with a memory, and anything not as it should be, is vams_osdi_eval's, before anything
  // was touched.
  struct EvalOf {
    bool env = false;  // the kernels read a vams_env
    CfgEnvUse use;
    bool retained = false;  // a variable keeps its value from point to point
    bool observed = false;  // the op-vars and noise arguments have a kernel of their own
  };
  void eval(LLVMValueRef module, LLVMValueRef general, const vams_dev_layout& dev, const EvalOf& of) {
    begin("eval", "pppp", 'i');
    LLVMValueRef handle = LLVMGetParam(fn, 0), info = LLVMGetParam(fn, 3);
    inst = LLVMGetParam(fn, 1);
    const uint32_t nodes = t.size(), limits = static_cast<uint32_t>(t.limits.size()), cells = t.state;
    const bool history =
        of.use.step || of.retained;  // else an evaluation can be made again, and none depends on another
    LLVMBasicBlockRef other = block("general");
    auto unless = [&](LLVMValueRef bad, const char* next) {
      LLVMBasicBlockRef go = block(next);
      LLVMBuildCondBr(b, bad, other, go);
      LLVMPositionBuilderAtEnd(b, go);
    };
    LLVMValueRef null = LLVMConstNull(x.ptr), one = LLVMConstReal(x.f64, 1.0), nought = LLVMConstReal(x.f64, 0.0),
                 never = LLVMConstReal(x.f64, INFINITY);
    auto isNull = [&](LLVMValueRef p) {
      return LLVMBuildICmp(b, LLVMIntEQ, p, null, "");
    };
    auto either = [&](LLVMValueRef p, LLVMValueRef q) {
      return LLVMBuildOr(b, p, q, "");
    };
    unless(either(isNull(inst), isNull(info)), "given");
    LLVMValueRef statusAt = bytes(inst, l.inst_status), state = load(x.i32, statusAt),
                 solve = load(x.ptr, bytes(info, offsetof(OsdiSimInfo, prev_solve)));
    LLVMValueRef flags = load(x.i32, bytes(info, offsetof(OsdiSimInfo, flags))),
                 time = load(x.f64, bytes(info, offsetof(OsdiSimInfo, abstime)));
    LLVMValueRef ready = any(state, VAMS_OSDI_READY);
    LLVMValueRef bad = either(LLVMBuildNot(b, ready, ""), isNull(solve)), prevState = nullptr, nextState = nullptr;
    if (limits) {
      prevState = load(x.ptr, bytes(info, offsetof(OsdiSimInfo, prev_state)));
      nextState = load(x.ptr, bytes(info, offsetof(OsdiSimInfo, next_state)));
      bad = either(bad, either(isNull(prevState), isNull(nextState)));
    }
    if (history)
      bad = either(bad, LLVMBuildAnd(b, any(flags, CALC_OP), any(state, VAMS_OSDI_OP_COMMITS),
                                     ""));  // an accepted point: vams_osdi_eval's
    const bool v05 = x.opt.osdiVersion >= 5;
    if (history && v05) bad = either(bad, any(flags, INITIAL_STEP | FINAL_STEP));
    unless(bad, "ready");
    prefetchInstance(dev, of.use.step || of.use.ctx
                              ? offsetof(vams_dev_instance, step)
                              : offsetof(vams_dev_instance, env) + (limits ? 0 : offsetof(vams_env, step)));
    LLVMValueRef d = bytes(inst, l.inst_dev), env = bytes(d, offsetof(vams_dev_instance, env));
    auto field = [&](size_t offset) {
      return bytes(d, offset);
    };
    auto envField = [&](size_t offset) {
      return bytes(d, offsetof(vams_dev_instance, env) + offset);
    };
    LLVMValueRef T = load(x.f64, field(offsetof(vams_dev_instance, temperature)));
    LLVMValueRef tran = LLVMBuildAnd(b, any(flags, ANALYSIS_TRAN), any(flags, CALC_REACT_RESIDUAL), "");
    LLVMValueRef acceptedAt = field(offsetof(vams_dev_instance, has_accepted));

    auto textOf = [&] {  // the context was used, or a line is to be made
      static_assert(offsetof(vams_env, untold) == offsetof(vams_env, ctx_used) + 4 &&
                    offsetof(vams_env, ctx_used) % 8 == 0);
      LLVMTypeRef both = t.tells ? x.i64 : x.i32;
      return LLVMBuildICmp(b, LLVMIntNE, load(both, envField(offsetof(vams_env, ctx_used))), LLVMConstNull(both), "");
    };
    LLVMValueRef hasAccepted = nullptr, iteration = nullptr;
    auto publish = [&] {
      if ((of.use.ctx || of.use.numbers) && !t.quiet)
        iteration =
            callRuntime("vams_osdi_publish", 'i', "ppp", {module, inst, bytes(info, offsetof(OsdiSimInfo, paras))});
    };
    if (!history) publish();
    if (history) {  // the simulator has moved on: the last evaluation was of an accepted point
      LLVMValueRef open =
          LLVMBuildAnd(b, any(state, VAMS_OSDI_EVALUATED), LLVMBuildNot(b, any(state, VAMS_OSDI_OP_COMMITS), ""), "");
      LLVMValueRef last = load(x.f64, bytes(inst, l.inst_t_eval));
      LLVMValueRef on =
          LLVMBuildAnd(b, tran, LLVMBuildFCmp(b, LLVMRealOGT, time, last, ""), "");  // a static solve commits nothing
      if (v05) on = select(any(state, VAMS_OSDI_ACCEPTS), any(state, VAMS_OSDI_ACCEPTED), on);
      LLVMValueRef moved = LLVMBuildAnd(b, open, on, "");
      LLVMBasicBlockRef commit = block("commit"), committed = block("committed");
      LLVMBuildCondBr(b, moved, commit, committed);
      LLVMPositionBuilderAtEnd(b, commit);
      if (of.use.ctx || of.use.ops) {
        LLVMBasicBlockRef long_ = block("commit_all"), short_ = block("commit_numbers");
        LLVMValueRef used = of.use.ops ? LLVMConstInt(x.i1, 1, 0) : textOf();
        LLVMBuildCondBr(b, used, long_, short_);
        LLVMPositionBuilderAtEnd(b, long_);
        callRuntime("vams_osdi_commit", 'v', "pppi", {module, handle, inst, x.ci32(1)});
        LLVMBuildBr(b, committed);
        LLVMPositionBuilderAtEnd(b, short_);
      }
      forRange(cells, [&](LLVMValueRef k) {
        store(load(x.f64, element(x.f64, l.inst_dev + dev.inst_next, k)),
              element(x.f64, l.inst_dev + dev.inst_prev, k));
      });
      store(last, field(offsetof(vams_dev_instance, t_accepted)));
      store(x.ci32(1), acceptedAt);
      store(x.ci32(0), envField(offsetof(vams_env, analog_initial)));
      LLVMBuildBr(b, committed);
      LLVMPositionBuilderAtEnd(b, committed);
      hasAccepted = LLVMBuildICmp(b, LLVMIntNE, load(x.i32, acceptedAt), x.ci32(0), "");
      publish();
      if (of.use.step) {
        if (!iteration) iteration = x.ci32(1);
        auto step = [&](size_t offset) {
          return field(offsetof(vams_dev_instance, step) + offset);
        };
        LLVMValueRef accepted = load(x.f64, field(offsetof(vams_dev_instance, t_accepted)));
        LLVMValueRef since = select(LLVMBuildFCmp(b, LLVMRealOGT, time, accepted, ""),
                                    x.fp(LLVMBuildFSub(b, time, accepted, "")), nought);
        store(time, step(offsetof(vams_step, abstime)));
        store(select(tran, since, nought), step(offsetof(vams_step, dt)));
        store(accepted, step(offsetof(vams_step, t_accepted)));
        store(T, step(offsetof(vams_step, temperature)));
        storeByte(hasAccepted, step(offsetof(vams_step, has_accepted)));
        storeByte(LLVMBuildNot(b, hasAccepted, ""), step(offsetof(vams_step, initial_step)));
        storeByte(LLVMConstInt(x.i1, 0, 0), step(offsetof(vams_step, final_step)));
        auto kind = [&](uint32_t k) {
          return LLVMConstInt(x.i8, k, 0);
        };
        LLVMValueRef analysis =
            select(any(flags, ANALYSIS_AC), kind(VAMS_SIM_AC),
                   select(any(flags, ANALYSIS_NOISE), kind(VAMS_SIM_NOISE),
                          select(tran, kind(VAMS_SIM_TRAN),
                                 select(any(flags, ANALYSIS_IC), kind(VAMS_SIM_IC), kind(VAMS_SIM_DC)))));
        storeByte(analysis, step(offsetof(vams_step, analysis)));
        store(iteration, step(offsetof(vams_step, iteration)));
      }
    }
    forRange(nodes, [&](LLVMValueRef i) { store(load(x.f64, target(solve, i)), element(x.f64, l.inst_x, i)); });
    auto simulators = [&](LLVMValueRef vector, LLVMValueRef k) {  // &vector[state_idx[k]]
      LLVMValueRef at = entryOf(bytes(inst, l.inst_state_idx), k);
      return LLVMBuildGEP2(b, x.f64, vector, &at, 1, "");
    };
    forRange(limits, [&](LLVMValueRef k) {
      store(load(x.f64, simulators(prevState, k)), element(x.f64, l.inst_dev + dev.inst_lim_prev, k));
    });

    LLVMValueRef X = bytes(inst, l.inst_x), P = load(x.ptr, field(offsetof(vams_dev_instance, row))),
                 cache = load(x.ptr, field(offsetof(vams_dev_instance, cache))), RES = bytes(inst, l.inst_res),
                 CHG = bytes(inst, l.inst_q), JR = bytes(inst, l.inst_jac), JQ = bytes(inst, l.inst_jac_q),
                 prev = cells ? field(dev.inst_prev) : null, next = cells ? field(dev.inst_next) : null;
    constexpr uint32_t kResist = CALC_RESIST_RESIDUAL | CALC_RESIST_JACOBIAN | CALC_RESIST_LIM_RHS,
                       kReact = CALC_REACT_RESIDUAL | CALC_REACT_JACOBIAN | CALC_REACT_LIM_RHS;
    LLVMValueRef reactive = x.opt.osdiCalcAll
                                ? LLVMConstInt(x.i1, 1, 0)
                                : either(LLVMBuildNot(b, any(flags, kResist | kReact), ""), any(flags, kReact));
    if (of.env) {
      LLVMValueRef limiting = LLVMBuildOr(b, select(any(flags, INIT_LIM), x.ci32(VAMS_LIM_INIT), x.ci32(0)),
                                          select(any(flags, ENABLE_LIM), x.ci32(VAMS_LIM_ENABLE), x.ci32(0)), "");
      if (limits) {
        store(limiting, envField(offsetof(vams_env, lim_flags)));
        store(x.ci32(0), envField(offsetof(vams_env, limited)));
      }
    }
    LLVMBasicBlockRef full = block("full"), resistive = block("resistive"), judged = block("evaluated");
    LLVMBuildCondBr(b, reactive, full, resistive);
    auto call = [&](const char* kernel, std::vector<LLVMValueRef> args) {
      LLVMValueRef k = LLVMGetNamedFunction(x.mod, (model + kernel).c_str());
      return LLVMBuildCall2(b, LLVMGlobalGetValueType(k), k, args.data(), static_cast<unsigned>(args.size()), "");
    };
    LLVMValueRef given = of.env ? env : null;
    LLVMPositionBuilderAtEnd(b, full);
    LLVMValueRef s1 = call("_eval_nodes", {X, P, cache, T, time, RES, CHG, JR, JQ, prev, next, given});
    LLVMBuildBr(b, judged);
    LLVMPositionBuilderAtEnd(b, resistive);
    LLVMValueRef s2 = call("_eval_nodes_resist", {X, P, cache, T, time, RES, JR, prev, next, given});
    LLVMBuildBr(b, judged);
    LLVMPositionBuilderAtEnd(b, judged);
    LLVMValueRef s = LLVMBuildPhi(b, x.i32, "status");
    LLVMAddIncoming(s, &s1, &full, 1);
    LLVMAddIncoming(s, &s2, &resistive, 1);
    // An index error, a branch that did not settle: said by vams_osdi_eval, which evaluates again where that changes nothing.
    LLVMValueRef wrong = LLVMBuildICmp(b, LLVMIntNE, s, x.ci32(0), "");
    if (!history) unless(wrong, "good");
    LLVMValueRef m = load(x.f64, field(offsetof(vams_dev_instance, mfactor)));
    LLVMBasicBlockRef scale = block("scale"), scaleCharges = block("scale_charges"), kept = block("kept");
    LLVMBuildCondBr(b, LLVMBuildFCmp(b, LLVMRealOEQ, m, one, ""), kept, scale);
    LLVMPositionBuilderAtEnd(b, scale);
    const uint32_t entries = static_cast<uint32_t>(t.entries.size());  // the entries without the part are 0 and stay so
    scaleArray(l.inst_res, nodes, m);
    if (limits) scaleArray(l.inst_lim_res, nodes, m);
    scaleArray(l.inst_jac, entries, m);
    LLVMBuildCondBr(b, reactive, scaleCharges,
                    kept);  // the charges of a resistive evaluation are the last one's, scaled then
    LLVMPositionBuilderAtEnd(b, scaleCharges);
    scaleArray(l.inst_q, nodes, m);
    if (limits) scaleArray(l.inst_lim_q, nodes, m);
    scaleArray(l.inst_jac_q, t.reactRoom(), m);
    LLVMBuildBr(b, kept);
    LLVMPositionBuilderAtEnd(b, kept);
    forRange(limits, [&](LLVMValueRef k) {
      store(load(x.f64, element(x.f64, l.inst_dev + dev.inst_lim_next, k)), simulators(nextState, k));
    });
    store(LLVMBuildOr(b, LLVMBuildAnd(b, state, x.ci32(~uint32_t(VAMS_OSDI_ACCEPTED | VAMS_OSDI_OBSERVED)), ""),
                      x.ci32(VAMS_OSDI_EVALUATED), ""),
          statusAt);
    store(LLVMBuildAnd(b, flags, x.ci32(~uint32_t(CALC_OP)), ""), bytes(inst, l.inst_flags));
    store(time, bytes(inst, l.inst_t_eval));
    if (of.observed) {
      LLVMBasicBlockRef look = block("observe"), on = block("solve");
      LLVMBuildCondBr(b, any(state, VAMS_OSDI_WATCHED), look, on);
      LLVMPositionBuilderAtEnd(b, look);
      callRuntime("vams_osdi_observe", 'v', "pp", {module, inst});
      LLVMBuildBr(b, on);
      LLVMPositionBuilderAtEnd(b, on);
    }
    if (of.use.ctx || of.use.ops) {
      LLVMBasicBlockRef more = block("finish"), quiet = block("quiet");
      LLVMValueRef used = of.use.ops ? LLVMConstInt(x.i1, 1, 0) : textOf();
      if (t.tells &&
          !of.use
               .ops) {  // what is only noted waits for the accepted point: an evaluation of the derivatives alone is one (vams_osdi.c, conclude)
        LLVMBasicBlockRef noted = block("noted");
        LLVMBuildCondBr(b, either(wrong, used), noted, quiet);
        LLVMPositionBuilderAtEnd(b, noted);
        LLVMValueRef alone = LLVMBuildAnd(b, any(flags, CALC_RESIST_JACOBIAN | CALC_REACT_JACOBIAN),
                                          LLVMBuildNot(b, any(flags, CALC_RESIST_RESIDUAL | ANALYSIS_TRAN), ""), "");
        used = either(alone,
                      LLVMBuildICmp(b, LLVMIntNE, load(x.i32, envField(offsetof(vams_env, ctx_used))), x.ci32(0), ""));
      }
      LLVMBuildCondBr(b, either(wrong, used), more, quiet);
      LLVMPositionBuilderAtEnd(b, more);
      LLVMValueRef r = callRuntime("vams_osdi_finish", 'i', "pppdi", {module, handle, inst, time, s});
      LLVMSetTailCall(r, 1);
      LLVMBuildRet(b, r);
      LLVMPositionBuilderAtEnd(b, quiet);
      store(never, field(offsetof(vams_dev_instance, bound_step)));
      store(never, bytes(inst, l.inst_bound));
    } else if (history) {
      LLVMBasicBlockRef more = block("finish"), quiet = block("quiet");
      LLVMBuildCondBr(b, wrong, more, quiet);
      LLVMPositionBuilderAtEnd(b, more);
      LLVMValueRef r = callRuntime("vams_osdi_finish", 'i', "pppdi", {module, handle, inst, time, s});
      LLVMSetTailCall(r, 1);
      LLVMBuildRet(b, r);
      LLVMPositionBuilderAtEnd(b, quiet);
    }
    store(time, field(offsetof(vams_dev_instance, t_eval)));
    LLVMValueRef moved =
        limits ? LLVMBuildICmp(b, LLVMIntNE, load(x.i32, envField(offsetof(vams_env, limited))), x.ci32(0), "")
               : LLVMConstInt(x.i1, 0, 0);
    store(select(moved, x.ci32(VAMS_STATUS_LIMITED), x.ci32(0)), field(offsetof(vams_dev_instance, last_status)));
    store(x.ci32(0), field(offsetof(vams_dev_instance, failed)));
    LLVMBuildRet(b, select(moved, x.ci32(EVAL_RET_FLAG_LIM), x.ci32(0)));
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
  LLVMSetAlignment(g, 8);
  x.exported(g);
  return g;
}

template <class T>
LLVMValueRef bytes(Unit& x, const std::vector<T>& v) {  // a table without addresses (Unit::table)
  return LLVMConstStringInContext(x.c, reinterpret_cast<const char*>(v.data()),
                                  static_cast<unsigned>(v.size() * sizeof(T)), 1);
}

}  // namespace

std::expected<OsdiModel, std::string> emitOsdiModel(Unit& x, const std::string& name, const StringInterner& strings,
                                                    const AmirModule& m, const NodeTable& t,
                                                    const vams_dev_layout& devLayout, bool needsEnv,
                                                    const ModelInput& in, LLVMValueRef vamsModel,
                                                    LLVMValueRef observe) {
  const HModule* hir = in.hir;
  const uint32_t nets = t.nets, nodes = t.size(), params = static_cast<uint32_t>(m.params.size());
  const uint32_t entries = static_cast<uint32_t>(t.entries.size());
  const uint32_t terminals = portCount(hir, nets);
  const uint32_t limits = static_cast<uint32_t>(t.limits.size()),
                 collapsible = 2 * static_cast<uint32_t>(t.collapsible.size());
  if (hir) {
    for (uint32_t i = 0; i < nets && i < hir->nets.size(); ++i) {
      if (i >= terminals && hir->nets[i].isPort)
        return std::unexpected("an OSDI device whose ports are not the module's first nets");
      if (hir->nets[i].kind != NetKind::Analog)
        return std::unexpected("an OSDI device with a net that has no analog discipline (`" +
                               std::string(strings.str(hir->nets[i].name)) + "`)");
    }
  }
  const vams_osdi_layout l = vams_osdi_layout_of(nodes, params, entries, limits, collapsible, devLayout.card_size,
                                                 devLayout.inst_size, t.reactRoom(), devLayout.share);
  LLVMValueRef null = LLVMConstNull(x.ptr);
  LLVMValueRef empty = x.cstring(""), volt = x.cstring("V"), ampere = x.cstring("A");
  auto node = [](uint32_t n) {
    return n == kNone32 ? OSDI_NO_OFFSET : n;
  };
  // The names of the nodes; of the parameters, $mfactor and the op-vars, each with its aliases (`aliasparam`) behind it;
  // and what the parameters and op-vars say of themselves.
  const Opvars opvars = opvarsOf(m, t);
  Texts texts(x);
  struct Named {
    uint32_t first, aliases;  // of `names`
    uint32_t description, units;
  };
  std::vector<uint32_t> nodeNames, names;
  std::vector<Named> named;
  for (const std::string& s : t.names) nodeNames.push_back(texts.put(s));
  {
    std::vector<std::vector<Symbol>> aliases(params + 1);  // the last: of $mfactor
    for (size_t k = 0; hir && k < hir->aliases.size(); ++k)
      if (const HAlias& a = hir->aliases[k]; a.param < params)
        aliases[a.param].push_back(a.name);
      else if (a.param == kNone32 && a.system.valid() && strings.str(a.system) == "$mfactor")
        aliases[params].push_back(a.name);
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

  // OsdiNode { name, units, residual_units, resist_residual_off, react_residual_off, resist_limit_rhs_off, react_limit_rhs_off, is_flow }
  // A net: its potential, its row a flow. A branch flow: its flow, its row a branch equation
  // in the potential (is_flow). Units of their natures. An implicit unknown: no units.
  {
    std::array<LLVMTypeRef, 8> fields{x.ptr, x.ptr, x.ptr, x.i32, x.i32, x.i32, x.i32, x.i8};
    LLVMTypeRef nodeTy = LLVMStructTypeInContext(x.c, fields.data(), 8, 0);
    std::vector<LLVMValueRef> e;
    for (uint32_t i = 0; i < nodes; ++i) {
      bool charge = t.react[i] != 0;  // no offset for a node no charge reaches
      bool flow = i >= nets && i < nets + t.flows, implicit = i >= nets + t.flows;
      auto unitsOf = [&](const std::vector<ModelInput::Nature>& of, LLVMValueRef otherwise) {
        return i < of.size() && !of[i].units.empty() ? x.cstring(of[i].units) : otherwise;
      };
      LLVMValueRef units = implicit ? empty : unitsOf(in.unknownNature, flow ? ampere : volt),
                   residual = implicit ? empty : unitsOf(in.residualNature, flow ? volt : ampere);
      std::array<LLVMValueRef, 8> v{texts.at(nodeNames[i]),
                                    units,
                                    residual,
                                    x.ci32(l.inst_res + 8 * i),
                                    x.ci32(charge ? l.inst_q + 8 * i : OSDI_NO_OFFSET),
                                    x.ci32(limits ? l.inst_lim_res + 8 * i : OSDI_NO_OFFSET),
                                    x.ci32(limits && charge ? l.inst_lim_q + 8 * i : OSDI_NO_OFFSET),
                                    LLVMConstInt(x.i8, flow ? 1 : 0, 0)};
      e.push_back(LLVMConstStructInContext(x.c, v.data(), 8, 0));
    }
    table(x, LLVMConstArray2(nodeTy, e.data(), e.size()), name + "_osdi_nodes");
  }
  // OsdiJacobianEntry { {node_1 = row, node_2 = column}, react_ptr_off, flags }
  {
    std::vector<OsdiJacobianEntry> e;
    for (uint32_t i = 0; i < entries; ++i) {
      const NodeEntry& en = t.entries[i];
      uint32_t flags = (en.resist ? JACOBIAN_ENTRY_RESIST : 0u) | (en.react ? JACOBIAN_ENTRY_REACT : 0u);
      e.push_back({{en.row, en.col},
                   en.react ? l.inst_react_ptr + static_cast<uint32_t>(sizeof(double*)) * t.reactAt(i) : OSDI_NO_OFFSET,
                   flags});
    }
    table(x, bytes(x, e), name + "_osdi_entries");
  }
  // OsdiNodePair[]: two per collapsible branch: (node, into) and (flow, ground)
  if (collapsible) {
    std::vector<OsdiNodePair> e;
    for (const NodeTable::Collapsible& c : t.collapsible)
      e.push_back({c.node, node(c.into)}), e.push_back({c.flow, OSDI_NO_OFFSET});
    table(x, bytes(x, e), name + "_osdi_collapsible");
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
  {
    std::array<LLVMTypeRef, 6> fields{x.ptr, x.i32, x.ptr, x.ptr, x.i32, x.i32};
    LLVMTypeRef paramTy = LLVMStructTypeInContext(x.c, fields.data(), 6, 0);
    LLVMValueRef all = texts.addresses(names, ".osdi_names");
    std::vector<LLVMValueRef> e;
    auto record = [&](uint32_t k, uint32_t flags) {
      const Named& n = named[k];
      auto text = [&](uint32_t at) {
        return at == kNone32 ? empty : texts.at(at);
      };
      LLVMValueRef first = x.ci64(n.first);
      std::array<LLVMValueRef, 6> v{LLVMConstInBoundsGEP2(x.ptr, all, &first, 1),
                                    x.ci32(n.aliases),
                                    k == params ? x.cstring("multiplicity") : text(n.description),
                                    text(n.units),
                                    x.ci32(flags),
                                    x.ci32(0)};
      e.push_back(LLVMConstStructInContext(x.c, v.data(), 6, 0));
    };
    auto parameters = [&](uint32_t kind) {
      for (uint32_t i = 0; i < params; ++i) {
        const HParam* p = hir && i < hir->params.size() ? &hir->params[i] : nullptr;
        const uint32_t type = !p                         ? PARA_TY_REAL
                              : p->type == Type::Integer ? PARA_TY_INT
                              : p->type == Type::String
                                  ? PARA_TY_STR
                                  : PARA_TY_REAL;  // a 64-bit integer: real (OSDI's integers have 32 bits)
        record(i, type | kind);
      }
    };
    parameters(PARA_KIND_INST);
    record(params, PARA_TY_REAL | PARA_KIND_INST);
    parameters(PARA_KIND_MODEL);
    // Op-vars: a double each, read through access(): what the last evaluation left there
    for (uint32_t k = 0; k < opvars.outputs; ++k) record(params + 1 + k, PARA_TY_REAL | PARA_KIND_OPVAR);
    table(x, LLVMConstArray2(paramTy, e.data(), e.size()), name + "_osdi_params");
  }
  // What 0.4 and 0.5 add: the unknowns the model reads, each against ground (a host may keep
  // an evaluation while none of them moves), the kinds of the noise sources and (0.5) where
  // the instance keeps each Jacobian value.
  if (x.opt.osdiVersion >= 4) {
    auto words = [&](const std::vector<uint32_t>& v, const char* suffix) {
      if (!v.empty()) table(x, bytes(x, v), name + suffix);
    };
    std::vector<uint32_t> inputs, kinds, values;
    for (uint32_t i = 0; i < nets + t.flows; ++i) inputs.push_back(i), inputs.push_back(OSDI_NO_OFFSET);
    words(inputs, "_osdi_inputs");
    for (const NodeTable::Source& n : t.noise)
      kinds.push_back(n.kind == VAMS_NOISE_FLICKER ? NOISE_TYPE_FLICKER : NOISE_TYPE_WHITE);
    words(kinds, "_osdi_noise_type");
    for (uint32_t k = 0; x.opt.osdiVersion >= 5 && k < entries; ++k)
      for (uint32_t w : {t.entries[k].resist ? PARA_KIND_INST | PARA_TY_REAL : 0u,
                         t.entries[k].react ? PARA_KIND_INST | PARA_TY_REAL : 0u,
                         t.entries[k].resist ? l.inst_jac + 8 * k : OSDI_NO_OFFSET,
                         t.entries[k].react ? l.inst_jac_q + 8 * t.reactAt(k) : OSDI_NO_OFFSET})
        values.push_back(w);
    words(values, "_osdi_jacobian_values");
  }

  // vams_osdi_module { model, layout, options }
  std::array<uint32_t, VAMS_OSDI_LAYOUT_WORDS> words;
  std::memcpy(words.data(), &l, sizeof l);
  std::vector<LLVMValueRef> layout;
  for (uint32_t w : words) layout.push_back(x.ci32(w));
  const uint32_t narrowCell = !t.split()    ? kNone32
                              : t.cardCache ? t.narrowBit / 64 - t.cardCache + 1
                                            : t.narrowBit / 64;  // in the instance's own block
  std::array<LLVMValueRef, 8> moduleFields{
      vamsModel,
      LLVMConstArray2(x.i32, layout.data(), layout.size()),
      x.ci32((x.opt.osdiCalcAll ? VAMS_OSDI_CALC_ALL : 0u) | (x.opt.osdiVersion >= 5 ? VAMS_OSDI_V05 : 0u)),
      x.ci32(t.observed),
      observe ? observe : null,
      x.ci32(t.dense),
      x.ci32(narrowCell),
      x.ci32(t.split() ? t.narrowBit % 64 : 0)};
  LLVMValueRef module = x.privateConstant(LLVMConstStructInContext(x.c, moduleFields.data(), 8, 0), ".osdi_module");
  if (!std::getenv("VAMSC_OSDI_GENERAL")) {  // measurement switch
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
    Direct::EvalOf of;
    of.env = needsEnv;
    of.observed = observe != nullptr;
    of.use = needsEnv ? cfgEnvUse(m, x.opt.skipSysTasks) : CfgEnvUse{};
    for (const AmirModule::MemoryVar& v : m.memory) of.retained |= v.retained && v.first < t.state;
    {
      const Callback* general =
          std::ranges::find_if(kCallbacks, [](const Callback& c) { return std::string_view(c.name) == "eval"; });
      LLVMTypeRef ty = nullptr;
      d.eval(module, runtimeCallback(x, *general, ty), devLayout, of);
    }
  }
  for (const Callback& cb : kCallbacks)
    if (cb.since <= x.opt.osdiVersion) emitCallback(x, name, cb, module);
  (void)null;

  OsdiModel out;
  out.name = name;
  out.numNodes = nodes;
  out.numTerminals = terminals;
  out.numEntries = entries;
  out.numResistEntries = t.resistEntries;
  out.numReactEntries = t.reactEntries;
  out.numStates = limits;
  out.numParams = params;
  out.numCollapsible = collapsible;
  out.numNoise = static_cast<uint32_t>(t.noise.size());
  out.numOpvars = opvars.outputs;
  out.unknownNature = in.unknownNature;
  out.residualNature = in.residualNature;
  // An implicit unknown is the output of a ddt: a tolerance the call names (LRM 4.5.3) is that of a nature of its own, which
  // is named after the module and the call, `ddt$k`, the k-th that is no term of a contribution.
  for (uint32_t s = 0; s < t.implicit; ++s)
    for (uint32_t k = 0; k < in.ddtNode.size() && k < in.ddtAbstol.size(); ++k)
      if (s < t.implicitNode.size() && in.ddtNode[k] == t.implicitNode[s] && in.ddtNode[k] != 0 &&
          in.ddtAbstol[k] > 0.0) {
        out.unknownNature.resize(nets + t.flows + s + 1);
        out.unknownNature.back() = {name + ":ddt$" + std::to_string(k), "", "", in.ddtAbstol[k]};
      }
  for (const ir::Inst& i : m.body.insts) {
    const AOp op = static_cast<AOp>(i.op);
    if (op != AOp::CallN && op != AOp::CallOp) continue;
    const Builtin b = static_cast<Builtin>(i.a);
    if (b == Builtin::Abstime) out.moduleFlags |= MODULEFLAG_ABSTIME;
    if (x.opt.osdiVersion >= 5 && b == Builtin::InitialStep) out.moduleFlags |= MODULEFLAG_INITIAL_STEP;
    if (x.opt.osdiVersion >= 5 && b == Builtin::FinalStep) out.moduleFlags |= MODULEFLAG_FINAL_STEP;
  }
  if (x.opt.osdiVersion >= 5)
    for (const AmirModule::MemoryVar& v : m.memory)
      if (v.retained && v.first < t.state) out.moduleFlags |= MODULEFLAG_HIDDEN_STATE;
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
  // The natures of all nodes, each once: OSDI_NATURES. An index into it, or none.
  const int version = o.osdiVersion;
  std::vector<ModelInput::Nature> natures;
  auto natureIndex = [&](const std::vector<ModelInput::Nature>& of, uint32_t node) {
    if (node >= of.size() || of[node].name.empty()) return OSDI_NO_OFFSET;
    const auto at = std::ranges::find(natures, of[node]);
    if (at != natures.end()) return static_cast<uint32_t>(at - natures.begin());
    natures.push_back(of[node]);
    return static_cast<uint32_t>(natures.size() - 1);
  };
  auto words = [&](const std::vector<uint32_t>& v, const char* name) {
    std::vector<LLVMValueRef> e;
    for (uint32_t w : v) e.push_back(x.ci32(w));
    LLVMValueRef g = e.empty() ? null : LLVMAddGlobal(x.mod, LLVMArrayType2(x.i32, e.size()), name);
    if (!e.empty())
      LLVMSetInitializer(g, LLVMConstArray2(x.i32, e.data(), e.size())), LLVMSetLinkage(g, LLVMPrivateLinkage);
    return g;
  };
  auto natureTable = [&](const OsdiModel& m,
                         const std::vector<ModelInput::Nature>& of) {  // 0.4: { ref_type, index }; 0.5: index
    std::vector<uint32_t> v;
    for (uint32_t i = 0; i < m.numNodes; ++i) {
      const uint32_t index = natureIndex(of, i);
      if (version == 4) v.push_back(index == OSDI_NO_OFFSET ? NATREF_NONE : NATREF_NATURE);
      v.push_back(index);
    }
    return words(v, ".osdi_node_natures");
  };
  // OsdiDescriptor, member by member (runtime/osdi_0_4.h). The struct type is made of the
  // members' types, so LLVM lays it out as the C compiler does; both are compared below.
  std::vector<LLVMValueRef> descriptors;
  LLVMTypeRef descriptorTy = nullptr;
  size_t accessField = 0;
  for (const OsdiModel& m : models) {
    std::vector<LLVMValueRef> f;
    auto u32 = [&](uint32_t v) {
      f.push_back(x.ci32(v));
    };
    auto ptr = [&](LLVMValueRef v) {
      f.push_back(v);
    };
    ptr(x.cstring(m.name));                   // name
    u32(m.numNodes);                          // num_nodes
    u32(m.numTerminals);                      // num_terminals
    ptr(external(m.name + "_osdi_nodes"));    // nodes
    u32(m.numEntries);                        // num_jacobian_entries
    ptr(external(m.name + "_osdi_entries"));  // jacobian_entries
    u32(m.numCollapsible);                    // num_collapsible: two pairs per collapsible branch
    ptr(m.numCollapsible ? external(m.name + "_osdi_collapsible") : null);
    u32(m.collapsedOffset);                                     // collapsed_offset
    ptr(m.numNoise ? external(m.name + "_osdi_noise") : null);  // noise_sources
    u32(m.numNoise);                                            // num_noise_src
    u32(2 * m.numParams + 1);                                   // num_params: instance side, $mfactor, model side
    u32(m.numParams + 1);                                       // num_instance_params
    u32(m.numOpvars);                                           // num_opvars
    ptr(external(m.name + "_osdi_params"));                     // param_opvar
    u32(m.nodeMappingOffset);                                   // node_mapping_offset
    u32(m.jacobianPtrResistOffset);                             // jacobian_ptr_resist_offset
    u32(m.numStates);                                           // num_states: each $limit's last value
    u32(m.stateIdxOffset);                                      // state_idx_off
    u32(m.boundStepOffset);  // bound_step_offset: $bound_step and the next event, or none
    u32(m.instanceSize);     // instance_size
    u32(m.modelSize);        // model_size
    accessField = f.size();
    auto callback = [&](const char* name) {
      ptr(function(m.name + "_osdi_" + name));
    };
    for (const char* name :
         {"access", "setup_model", "setup_instance", "eval", "load_noise", "load_residual_resist",
          "load_residual_react", "load_limit_rhs_resist", "load_limit_rhs_react", "load_spice_rhs_dc",
          "load_spice_rhs_tran", "load_jacobian_resist", "load_jacobian_react", "load_jacobian_tran"})
      callback(name);
    if (version >= 4) {
      callback("given_flag_model");
      callback("given_flag_instance");
      u32(m.numResistEntries);  // num_resistive_jacobian_entries
      u32(m.numReactEntries);   // num_reactive_jacobian_entries
      callback("write_jacobian_array_resist");
      callback("write_jacobian_array_react");
      const uint32_t inputs = static_cast<uint32_t>(m.residualNature.size());  // the nets and branch flows
      u32(inputs);                                                             // num_inputs
      ptr(inputs ? external(m.name + "_osdi_inputs") : null);
      callback("load_jacobian_with_offset_resist");
      callback("load_jacobian_with_offset_react");
      ptr(natureTable(m, m.unknownNature));   // unknown_nature
      ptr(natureTable(m, m.residualNature));  // residual_nature
      ptr(m.numNoise ? external(m.name + "_osdi_noise_type") : null);
      callback("load_noise_params");
      u32(m.moduleFlags);  // module_flags
    }
    if (version >= 5) {
      u32(0);  // absdelay_count: absdelay is evaluated by the library
      ptr(null);
      ptr(m.numEntries ? external(m.name + "_osdi_jacobian_values") : null);
      callback("accept");
      u32(0);  // transition_count: so is transition
      ptr(null);
      u32(OSDI_NO_OFFSET);  // discontinuity_offset
    }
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
    LLVMTargetMachineRef tm = LLVMCreateTargetMachine(target, t.triple.c_str(), t.cpu.c_str(), t.features.c_str(),
                                                      LLVMCodeGenLevelDefault, LLVMRelocPIC, LLVMCodeModelDefault);
    LLVMTargetDataRef layout = LLVMCreateTargetDataLayout(tm);
    uint64_t size = LLVMABISizeOfType(layout, descriptorTy),
             access = LLVMOffsetOfElement(layout, descriptorTy, static_cast<unsigned>(accessField));
    LLVMDisposeTargetData(layout);
    LLVMDisposeTargetMachine(tm);
    const uint64_t expected = version == 3   ? OSDI_0_3_DESCRIPTOR_SIZE
                              : version == 4 ? sizeof(OsdiDescriptor)
                                             : sizeof(OsdiDescriptor_0_5);
    if (size != expected || access != offsetof(OsdiDescriptor, access)) {
      failed.error = std::format(
          "the OSDI descriptor is laid out differently by LLVM ({} bytes, access at {}) and by runtime/osdi_0_4.h ({} "
          "bytes, access at {})",
          size, access, expected, offsetof(OsdiDescriptor, access));
      return failed;
    }
  }
  auto exported = [&](LLVMValueRef init, const char* name, bool constant) {
    LLVMValueRef g = LLVMAddGlobal(x.mod, LLVMTypeOf(init), name);
    LLVMSetInitializer(g, init);
    LLVMSetGlobalConstant(g, constant);
  };
  exported(x.ci32(OSDI_VERSION_MAJOR_CURR), "OSDI_VERSION_MAJOR", true);
  exported(x.ci32(static_cast<uint32_t>(version)), "OSDI_VERSION_MINOR", true);
  exported(x.ci32(descriptors.size()), "OSDI_NUM_DESCRIPTORS", true);
  if (version >= 4) {  // a host takes a library without a descriptor size for 0.3
    exported(x.ci32(version == 4 ? sizeof(OsdiDescriptor) : sizeof(OsdiDescriptor_0_5)), "OSDI_DESCRIPTOR_SIZE", true);
    // The natures with their attributes (units, access, abstol); the disciplines are not
    // listed: every node refers to its natures directly.
    std::vector<LLVMValueRef> rows, attributes;
    auto pack = [&](std::vector<LLVMValueRef> f) {
      return LLVMConstStructInContext(x.c, f.data(), static_cast<unsigned>(f.size()), 0);
    };
    for (const ModelInput::Nature& n : natures) {
      const uint32_t first = static_cast<uint32_t>(attributes.size());
      auto text = [&](const char* key, const std::string& value) {
        if (!value.empty())
          attributes.push_back(
              pack({x.cstring(key), x.ci32(ATTR_TYPE_STR), LLVMConstPtrToInt(x.cstring(value), x.i64)}));
      };
      text("units", n.units);
      text("access", n.access);
      if (n.abstol > 0.0)
        attributes.push_back(
            pack({x.cstring("abstol"), x.ci32(ATTR_TYPE_REAL), x.ci64(std::bit_cast<uint64_t>(n.abstol))}));
      const uint32_t count = static_cast<uint32_t>(attributes.size()) - first;
      std::vector<LLVMValueRef> f{x.cstring(n.name)};
      if (version == 4) f.push_back(x.ci32(NATREF_NONE));
      for (uint32_t w : {OSDI_NO_OFFSET, OSDI_NO_OFFSET, OSDI_NO_OFFSET, first, count})
        f.push_back(x.ci32(w));  // parent, ddt, idt
      rows.push_back(pack(std::move(f)));
    }
    auto list = [&](std::vector<LLVMValueRef>& e, const std::string& name) {
      if (e.empty()) e.push_back(LLVMConstNull(x.i64));
      exported(LLVMConstArray2(LLVMTypeOf(e[0]), e.data(), e.size()), name.c_str(), false);
    };
    exported(x.ci32(natures.size()), "OSDI_NATURES_LEN", true);
    exported(x.ci32(attributes.size()), "OSDI_ATTRIBUTES_LEN", true);
    exported(x.ci32(0), "OSDI_DISCIPLINES_LEN", true);
    std::vector<LLVMValueRef> none;
    list(rows, "OSDI_NATURES"), list(attributes, "OSDI_ATTRIBUTES"), list(none, "OSDI_DISCIPLINES");
  }
  exported(LLVMConstArray2(descriptorTy, descriptors.data(), descriptors.size()), "OSDI_DESCRIPTORS", false);
  // The limiting functions the library's $limit calls ask the simulator for (OSDI_LIM_TABLE,
  // name, number of arguments after (vnew, vold), function }, the last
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
