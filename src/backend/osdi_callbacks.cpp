// The callbacks of an OSDI library (osdi_emit.h).
//
// A callback is a small function that passes the module to vams_osdi_<callback> of runtime/vams_osdi.c. Those a simulator
// calls at every iterate are made for the module instead: what vams_osdi.c does in loops over tables, as straight code
// with the module's offsets, rows and flags in it (the same operations in the same order per node, so the same bits).
#include <numeric>

#include "osdi_emit.h"

namespace vams::be {
namespace {

LLVMTypeRef functionType(const Unit& x, char result, const char* arguments) {
  auto typeOf = [&](char c) {
    return c == 'p' ? x.ptr : c == 'i' ? x.i32 : c == 'd' ? x.f64 : c == 's' ? x.i64 : x.voidTy;
  };
  std::vector<LLVMTypeRef> types;
  for (const char* a = arguments; *a; ++a) types.push_back(typeOf(*a));
  return LLVMFunctionType(typeOf(result), types.data(), static_cast<unsigned>(types.size()), 0);
}
struct RuntimeFunction {
  LLVMTypeRef type;
  LLVMValueRef fn;
};
RuntimeFunction runtimeFunction(Unit& x, const std::string& name, char result, const char* arguments) {
  RuntimeFunction f{functionType(x, result, arguments), LLVMGetNamedFunction(x.mod, name.c_str())};
  if (!f.fn) x.exported(f.fn = LLVMAddFunction(x.mod, name.c_str(), f.type));  // libvamsosdi.a: in the same library
  return f;
}

// What the callbacks of a module are written with: its instance `inst`, whose arrays stand at the offsets of `l`.
struct Code {
  Unit& x;
  const std::string& model;
  const NodeTable& t;
  const vams_osdi_layout& l;
  LLVMBuilderRef b = x.b;
  LLVMValueRef fn = nullptr, inst = nullptr;

  Code(Unit& unit, const OsdiParts& of) : x(unit), model(of.name), t(of.nodes), l(of.layout) {}

  static constexpr size_t kEntries = 256;   // a larger device (a flattened circuit): loops over constant tables
  static constexpr uint32_t kPieces = 128;  // ... and any callback of more pieces of straight code than this
  static constexpr uint32_t kRun =
      12;  // so many like elements in a row are a loop: straight code is no faster, and LLVM's time grows with its square

  void begin(const char* callback, const char* arguments, char result) {
    fn = LLVMAddFunction(x.mod, (model + "_osdi_" + callback).c_str(), functionType(x, result, arguments));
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

  LLVMBasicBlockRef block(const char* name) { return LLVMAppendBasicBlockInContext(x.c, fn, name); }
  LLVMValueRef select(LLVMValueRef c, LLVMValueRef a, LLVMValueRef d) { return LLVMBuildSelect(b, c, a, d, ""); }
  LLVMValueRef any(LLVMValueRef word, uint32_t bits) {
    return LLVMBuildICmp(b, LLVMIntNE, LLVMBuildAnd(b, word, x.ci32(bits), ""), x.ci32(0), "");
  }
  void storeByte(LLVMValueRef v, LLVMValueRef ptr) {
    LLVMSetAlignment(LLVMBuildStore(b, (LLVMTypeOf(v) == x.i8 ? v : LLVMBuildZExt(b, v, x.i8, "")), ptr), 1);
  }
  LLVMValueRef callRuntime(const char* name, char result, const char* arguments, std::vector<LLVMValueRef> args) {
    const RuntimeFunction f = runtimeFunction(x, name, result, arguments);
    return LLVMBuildCall2(b, f.type, f.fn, args.data(), static_cast<unsigned>(args.size()), "");
  }
};

// The residual, the Jacobian and the right-hand side added to the simulator's.
struct Loads : Code {
  using Code::Code;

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
};

// eval(handle, inst, model, info) of a module whose kernels read and write nothing but numbers: vams_osdi_eval with what
// the module has and has not in it: only the parts of vams_env, the states and the limits it uses. What is rare is
// called: an evaluation that printed, ended or failed (vams_osdi_finish), the text and the operators of the point before
// (vams_osdi_commit). An accepted point (CALC_OP of a host that says so) of a module with a memory, and anything not as it
// should be, is vams_osdi_eval's, before anything was touched.
class Evaluation : Code {
 public:
  Evaluation(Unit& unit, const OsdiParts& of);
  void emit();

 private:
  void checkArguments();
  void checkReadiness();
  void prefetchInstance(uint64_t head);
  void publish();
  void commitAcceptedPoint();
  void describeStep();
  void gatherInputs();
  void callKernels();
  void scaleByMultiplicity();
  void keepWhatItLeaves();
  void observe();
  void finishRareCases();
  void leave();

  void unless(LLVMValueRef bad, const char* next) {  // what is out of the ordinary: vams_osdi_eval's
    LLVMBasicBlockRef go = block(next);
    LLVMBuildCondBr(b, bad, general, go);
    LLVMPositionBuilderAtEnd(b, go);
  }
  LLVMValueRef isNull(LLVMValueRef p) { return LLVMBuildICmp(b, LLVMIntEQ, p, null, ""); }
  LLVMValueRef either(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildOr(b, p, q, ""); }
  LLVMValueRef both(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildAnd(b, p, q, ""); }
  LLVMValueRef field(size_t offset) { return bytes(device, offset); }  // of the vams_dev_instance
  LLVMValueRef envField(size_t offset) { return field(offsetof(vams_dev_instance, env) + offset); }
  LLVMValueRef ofInfo(LLVMTypeRef type, size_t offset) { return load(type, bytes(info, offset)); }
  // &vector[state_idx[k]], a state vector of the simulator
  LLVMValueRef simulators(LLVMValueRef vector, LLVMValueRef k) {
    LLVMValueRef at = entryOf(bytes(inst, l.inst_state_idx), k);
    return LLVMBuildGEP2(b, x.f64, vector, &at, 1, "");
  }
  LLVMValueRef usedText();
  void callFinish();

  const vams_dev_layout& dev;
  const CfgEnvUse use;
  const bool needsEnv, observed;
  bool history = false;  // an evaluation may depend on the last accepted point; else it can be made again
  const bool v05 = x.opt.osdiVersion >= 5;
  const uint32_t limits = static_cast<uint32_t>(t.limits.size());

  LLVMValueRef null = LLVMConstNull(x.ptr), nought = LLVMConstReal(x.f64, 0.0);
  LLVMValueRef module, handle = nullptr, info = nullptr, device = nullptr;
  LLVMValueRef statusAt = nullptr, state = nullptr, flags = nullptr, time = nullptr, temperature = nullptr;
  LLVMValueRef solution = nullptr, prevState = nullptr, nextState = nullptr;  // the simulator's vectors
  LLVMValueRef tran = nullptr, iteration = nullptr, reactive = nullptr, status = nullptr, failed = nullptr;
  LLVMBasicBlockRef general = nullptr;
};

Evaluation::Evaluation(Unit& unit, const OsdiParts& of)
    : Code(unit, of),
      dev(of.device),
      use(of.needsEnv ? cfgEnvUse(of.m, unit.opt.skipSysTasks) : CfgEnvUse{}),
      needsEnv(of.needsEnv),
      observed(of.observed),
      module(of.module) {
  history = use.step || std::ranges::any_of(of.m.memory, [&](const AmirModule::MemoryVar& v) {
              return v.retained && v.first < t.state;
            });
}

void Evaluation::emit() {
  const RuntimeFunction whole = runtimeFunction(x, "vams_osdi_eval", 'i', "ppppp");
  begin("eval", "pppp", 'i');
  general = block("general");
  checkArguments();
  checkReadiness();
  if (history) commitAcceptedPoint();
  publish();
  if (use.step) describeStep();
  gatherInputs();
  callKernels();
  scaleByMultiplicity();
  keepWhatItLeaves();
  if (observed) observe();
  finishRareCases();
  leave();
  LLVMPositionBuilderAtEnd(b, general);
  std::array<LLVMValueRef, 5> args{module, handle, inst, LLVMGetParam(fn, 2), info};
  LLVMValueRef r = LLVMBuildCall2(b, whole.type, whole.fn, args.data(), 5, "");
  LLVMSetTailCall(r, 1);
  LLVMBuildRet(b, r);
}

void Evaluation::checkArguments() {
  handle = LLVMGetParam(fn, 0), inst = LLVMGetParam(fn, 1), info = LLVMGetParam(fn, 3);
  unless(either(isNull(inst), isNull(info)), "given");
  statusAt = bytes(inst, l.inst_status), state = load(x.i32, statusAt);
  solution = ofInfo(x.ptr, offsetof(OsdiSimInfo, prev_solve));
  flags = ofInfo(x.i32, offsetof(OsdiSimInfo, flags));
  time = ofInfo(x.f64, offsetof(OsdiSimInfo, abstime));
}

void Evaluation::checkReadiness() {
  LLVMValueRef ready = any(state, VAMS_OSDI_READY), bad = either(LLVMBuildNot(b, ready, ""), isNull(solution));
  if (limits) {
    prevState = ofInfo(x.ptr, offsetof(OsdiSimInfo, prev_state));
    nextState = ofInfo(x.ptr, offsetof(OsdiSimInfo, next_state));
    bad = either(bad, either(isNull(prevState), isNull(nextState)));
  }
  if (history) bad = either(bad, both(any(flags, CALC_OP), any(state, VAMS_OSDI_OP_COMMITS)));  // an accepted point
  if (history && v05) bad = either(bad, any(flags, INITIAL_STEP | FINAL_STEP));
  unless(bad, "ready");
  prefetchInstance(use.step || use.ctx ? offsetof(vams_dev_instance, step)
                                       : offsetof(vams_dev_instance, env) + (limits ? 0 : offsetof(vams_env, step)));
  device = bytes(inst, l.inst_dev);
  temperature = load(x.f64, field(offsetof(vams_dev_instance, temperature)));
  tran = both(any(flags, ANALYSIS_TRAN), any(flags, CALC_REACT_RESIDUAL));
}

// In a circuit whose instances fill more than the second-level cache, an evaluation waits for its own instance: its
// lines are asked for at once, from the head to the end of the fixed part, the state it leaves and the first
// numbers of the set-up cache (those that every evaluation reads come first: SetupPlan).
void Evaluation::prefetchInstance(uint64_t head) {  // head: of a vams_dev_instance, from where on it is read
  // Instances from 1 MiB on; so many numbers of the set-up cache at most.
  constexpr uint64_t kFromBytes = 1024 * 1024, kCells = 512;
  if (l.inst_size + dev.shared_size < 1024) return;
  LLVMValueRef hot = LLVMGetNamedGlobal(x.mod, "vams_osdi_hot");
  if (!hot) x.exported(hot = LLVMAddGlobal(x.mod, x.i64, "vams_osdi_hot"));
  LLVMBasicBlockRef fetch = block("fetch"), go = block("go");
  LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntUGT, load(x.i64, hot), x.ci64(kFromBytes), ""), fetch, go);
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
  lines(inst, l.inst_dev + dev.inst_prev, l.inst_dev + dev.inst_lim_prev, true);
  if (t.split()) {
    lines(inst, l.inst_status, l.inst_jac + 8ull * t.dense, false);
    lines(inst, l.inst_jac_ptr, l.inst_jac_ptr + 8ull * t.dense, false);
  } else {
    lines(inst, l.inst_status, l.inst_q, false);
  }
  lines(cache, 0, 8 * std::min<uint64_t>(t.early ? t.early : t.cache - t.cardCache, kCells), false);
  if (t.earlyCard) lines(load(x.ptr, cache), 0, 8 * std::min<uint64_t>(t.earlyCard, kCells), false);
  LLVMBuildBr(b, go);
  LLVMPositionBuilderAtEnd(b, go);
}

// The context was used, or a line is to be made.
LLVMValueRef Evaluation::usedText() {
  static_assert(offsetof(vams_env, untold) == offsetof(vams_env, ctx_used) + 4 &&
                offsetof(vams_env, ctx_used) % 8 == 0);
  LLVMTypeRef type = t.tells ? x.i64 : x.i32;
  return LLVMBuildICmp(b, LLVMIntNE, load(type, envField(offsetof(vams_env, ctx_used))), LLVMConstNull(type), "");
}

// $simparam and the iteration, from the simulator's parameters.
void Evaluation::publish() {
  if ((use.ctx || use.numbers) && !t.quiet)
    iteration = callRuntime("vams_osdi_publish", 'i', "ppp", {module, inst, bytes(info, offsetof(OsdiSimInfo, paras))});
}

// Where the simulator has moved on, the last evaluation was of an accepted point: its state is the one before now.
void Evaluation::commitAcceptedPoint() {
  LLVMValueRef open = both(any(state, VAMS_OSDI_EVALUATED), LLVMBuildNot(b, any(state, VAMS_OSDI_OP_COMMITS), ""));
  LLVMValueRef last = load(x.f64, bytes(inst, l.inst_t_eval));
  LLVMValueRef on = both(tran, LLVMBuildFCmp(b, LLVMRealOGT, time, last, ""));  // a static solve commits nothing
  if (v05) on = select(any(state, VAMS_OSDI_ACCEPTS), any(state, VAMS_OSDI_ACCEPTED), on);
  LLVMValueRef moved = both(open, on);
  LLVMBasicBlockRef commit = block("commit"), committed = block("committed");
  LLVMBuildCondBr(b, moved, commit, committed);
  LLVMPositionBuilderAtEnd(b, commit);
  if (use.ctx || use.ops) {
    LLVMBasicBlockRef all = block("commit_all"), numbers = block("commit_numbers");
    LLVMBuildCondBr(b, use.ops ? LLVMConstInt(x.i1, 1, 0) : usedText(), all, numbers);
    LLVMPositionBuilderAtEnd(b, all);
    callRuntime("vams_osdi_commit", 'v', "pppi", {module, handle, inst, x.ci32(1)});
    LLVMBuildBr(b, committed);
    LLVMPositionBuilderAtEnd(b, numbers);
  }
  forRange(t.state, [&](LLVMValueRef k) {
    store(load(x.f64, element(x.f64, l.inst_dev + dev.inst_next, k)), element(x.f64, l.inst_dev + dev.inst_prev, k));
  });
  store(last, field(offsetof(vams_dev_instance, t_accepted)));
  store(x.ci32(1), field(offsetof(vams_dev_instance, has_accepted)));
  store(x.ci32(0), envField(offsetof(vams_env, analog_initial)));
  LLVMBuildBr(b, committed);
  LLVMPositionBuilderAtEnd(b, committed);
}

// vams_step: where the evaluation is, for the kernels that ask.
void Evaluation::describeStep() {
  auto step = [&](size_t offset) {
    return field(offsetof(vams_dev_instance, step) + offset);
  };
  auto kind = [&](uint32_t k) {
    return LLVMConstInt(x.i8, k, 0);
  };
  LLVMValueRef hasAccepted =
      LLVMBuildICmp(b, LLVMIntNE, load(x.i32, field(offsetof(vams_dev_instance, has_accepted))), x.ci32(0), "");
  LLVMValueRef accepted = load(x.f64, field(offsetof(vams_dev_instance, t_accepted)));
  LLVMValueRef since =
      select(LLVMBuildFCmp(b, LLVMRealOGT, time, accepted, ""), x.fp(LLVMBuildFSub(b, time, accepted, "")), nought);
  store(time, step(offsetof(vams_step, abstime)));
  store(select(tran, since, nought), step(offsetof(vams_step, dt)));
  store(accepted, step(offsetof(vams_step, t_accepted)));
  store(temperature, step(offsetof(vams_step, temperature)));
  storeByte(hasAccepted, step(offsetof(vams_step, has_accepted)));
  storeByte(LLVMBuildNot(b, hasAccepted, ""), step(offsetof(vams_step, initial_step)));
  storeByte(LLVMConstInt(x.i1, 0, 0), step(offsetof(vams_step, final_step)));
  LLVMValueRef analysis =
      select(tran, kind(VAMS_SIM_TRAN), select(any(flags, ANALYSIS_IC), kind(VAMS_SIM_IC), kind(VAMS_SIM_DC)));
  auto small = [&](uint32_t points, uint32_t itself) {  // ... or the operating point of it
    return select(any(flags, ANALYSIS_STATIC), kind(points), kind(itself));
  };
  analysis = select(any(flags, ANALYSIS_AC), small(VAMS_ANALYSIS_AC_OP, VAMS_SIM_AC),
                    select(any(flags, ANALYSIS_NOISE), small(VAMS_ANALYSIS_NOISE_OP, VAMS_SIM_NOISE), analysis));
  storeByte(analysis, step(offsetof(vams_step, analysis)));
  store(iteration ? iteration : x.ci32(1), step(offsetof(vams_step, iteration)));
}

// The unknowns and the last limited values, from the simulator's vectors.
void Evaluation::gatherInputs() {
  forRange(t.size(), [&](LLVMValueRef i) { store(load(x.f64, target(solution, i)), element(x.f64, l.inst_x, i)); });
  forRange(limits, [&](LLVMValueRef k) {
    store(load(x.f64, simulators(prevState, k)), element(x.f64, l.inst_dev + dev.inst_lim_prev, k));
  });
  if (!limits || !needsEnv) return;
  store(LLVMBuildOr(b, select(any(flags, INIT_LIM), x.ci32(VAMS_LIM_INIT), x.ci32(0)),
                    select(any(flags, ENABLE_LIM), x.ci32(VAMS_LIM_ENABLE), x.ci32(0)), ""),
        envField(offsetof(vams_env, lim_flags)));
  store(x.ci32(0), envField(offsetof(vams_env, limited)));
}

// eval_nodes, or eval_nodes_resist where the simulator wants no charges.
void Evaluation::callKernels() {
  constexpr uint32_t kResist = CALC_RESIST_RESIDUAL | CALC_RESIST_JACOBIAN | CALC_RESIST_LIM_RHS,
                     kReact = CALC_REACT_RESIDUAL | CALC_REACT_JACOBIAN | CALC_REACT_LIM_RHS;
  reactive = x.opt.osdiCalcAll ? LLVMConstInt(x.i1, 1, 0)
                               : either(LLVMBuildNot(b, any(flags, kResist | kReact), ""), any(flags, kReact));
  LLVMValueRef X = bytes(inst, l.inst_x), P = load(x.ptr, field(offsetof(vams_dev_instance, row))),
               cache = load(x.ptr, field(offsetof(vams_dev_instance, cache))), RES = bytes(inst, l.inst_res),
               CHG = bytes(inst, l.inst_q), JR = bytes(inst, l.inst_jac), JQ = bytes(inst, l.inst_jac_q),
               prev = t.state ? field(dev.inst_prev) : null, next = t.state ? field(dev.inst_next) : null,
               env = needsEnv ? envField(0) : null, T = temperature;
  LLVMBasicBlockRef full = block("full"), resistive = block("resistive"), judged = block("evaluated");
  LLVMBuildCondBr(b, reactive, full, resistive);
  std::array<LLVMValueRef, 2> statuses;
  auto call = [&](LLVMBasicBlockRef in, const char* kernel, std::vector<LLVMValueRef> args) {
    LLVMPositionBuilderAtEnd(b, in);
    LLVMValueRef k = LLVMGetNamedFunction(x.mod, (model + kernel).c_str());
    LLVMValueRef s =
        LLVMBuildCall2(b, LLVMGlobalGetValueType(k), k, args.data(), static_cast<unsigned>(args.size()), "");
    LLVMBuildBr(b, judged);
    return s;
  };
  statuses[0] = call(full, "_eval_nodes", {X, P, cache, T, time, RES, CHG, JR, JQ, prev, next, env});
  statuses[1] = call(resistive, "_eval_nodes_resist", {X, P, cache, T, time, RES, JR, prev, next, env});
  LLVMPositionBuilderAtEnd(b, judged);
  status = LLVMBuildPhi(b, x.i32, "status");
  LLVMAddIncoming(status, &statuses[0], &full, 1);
  LLVMAddIncoming(status, &statuses[1], &resistive, 1);
  // An index error, a branch that did not settle: said by vams_osdi_eval, which evaluates again where that changes
  // nothing.
  failed = LLVMBuildICmp(b, LLVMIntNE, status, x.ci32(0), "");
  if (!history) unless(failed, "good");
}

void Evaluation::scaleByMultiplicity() {
  LLVMValueRef m = load(x.f64, field(offsetof(vams_dev_instance, mfactor)));
  LLVMBasicBlockRef scale = block("scale"), charges = block("scale_charges"), kept = block("kept");
  LLVMBuildCondBr(b, LLVMBuildFCmp(b, LLVMRealOEQ, m, LLVMConstReal(x.f64, 1.0), ""), kept, scale);
  LLVMPositionBuilderAtEnd(b, scale);
  scaleArray(l.inst_res, t.size(), m);
  if (limits) scaleArray(l.inst_lim_res, t.size(), m);
  scaleArray(l.inst_jac, static_cast<uint32_t>(t.entries.size()), m);  // an entry without the part is 0 and stays so
  LLVMBuildCondBr(b, reactive, charges, kept);  // the charges of a resistive evaluation are the last one's, scaled then
  LLVMPositionBuilderAtEnd(b, charges);
  scaleArray(l.inst_q, t.size(), m);
  if (limits) scaleArray(l.inst_lim_q, t.size(), m);
  scaleArray(l.inst_jac_q, t.reactRoom(), m);
  LLVMBuildBr(b, kept);
  LLVMPositionBuilderAtEnd(b, kept);
}

void Evaluation::keepWhatItLeaves() {
  forRange(limits, [&](LLVMValueRef k) {
    store(load(x.f64, element(x.f64, l.inst_dev + dev.inst_lim_next, k)), simulators(nextState, k));
  });
  store(LLVMBuildOr(b, LLVMBuildAnd(b, state, x.ci32(~uint32_t(VAMS_OSDI_ACCEPTED | VAMS_OSDI_OBSERVED)), ""),
                    x.ci32(VAMS_OSDI_EVALUATED), ""),
        statusAt);
  store(LLVMBuildAnd(b, flags, x.ci32(~uint32_t(CALC_OP)), ""), bytes(inst, l.inst_flags));
  store(time, bytes(inst, l.inst_t_eval));
}

void Evaluation::observe() {
  LLVMBasicBlockRef look = block("observe"), on = block("solve");
  LLVMBuildCondBr(b, any(state, VAMS_OSDI_WATCHED), look, on);
  LLVMPositionBuilderAtEnd(b, look);
  callRuntime("vams_osdi_observe", 'v', "pp", {module, inst});
  LLVMBuildBr(b, on);
  LLVMPositionBuilderAtEnd(b, on);
}

// return vams_osdi_finish(...)
void Evaluation::callFinish() {
  LLVMValueRef r = callRuntime("vams_osdi_finish", 'i', "pppdi", {module, handle, inst, time, status});
  LLVMSetTailCall(r, 1);
  LLVMBuildRet(b, r);
}

// An evaluation that failed, used the run-time context or has operators with a history.
void Evaluation::finishRareCases() {
  const bool context = use.ctx || use.ops;
  if (!context && !history) return;  // a failure went to `general`
  LLVMBasicBlockRef more = block("finish"), quiet = block("quiet");
  LLVMValueRef rare = failed;
  if (context) {
    LLVMValueRef used = use.ops ? LLVMConstInt(x.i1, 1, 0) : usedText();
    if (t.tells && !use.ops) {
      // What is only noted waits for the accepted point: an evaluation of the derivatives alone is one (vams_osdi.c,
      // conclude).
      LLVMBasicBlockRef noted = block("noted");
      LLVMBuildCondBr(b, either(failed, used), noted, quiet);
      LLVMPositionBuilderAtEnd(b, noted);
      LLVMValueRef alone = both(any(flags, CALC_RESIST_JACOBIAN | CALC_REACT_JACOBIAN),
                                LLVMBuildNot(b, any(flags, CALC_RESIST_RESIDUAL | ANALYSIS_TRAN), ""));
      used = either(alone,
                    LLVMBuildICmp(b, LLVMIntNE, load(x.i32, envField(offsetof(vams_env, ctx_used))), x.ci32(0), ""));
    }
    rare = either(failed, used);
  }
  LLVMBuildCondBr(b, rare, more, quiet);
  LLVMPositionBuilderAtEnd(b, more);
  callFinish();
  LLVMPositionBuilderAtEnd(b, quiet);
  if (!context) return;
  LLVMValueRef never = LLVMConstReal(x.f64, INFINITY);
  store(never, field(offsetof(vams_dev_instance, bound_step)));
  store(never, bytes(inst, l.inst_bound));
}

void Evaluation::leave() {
  store(time, field(offsetof(vams_dev_instance, t_eval)));
  LLVMValueRef limited =
      limits ? LLVMBuildICmp(b, LLVMIntNE, load(x.i32, envField(offsetof(vams_env, limited))), x.ci32(0), "")
             : LLVMConstInt(x.i1, 0, 0);
  store(select(limited, x.ci32(VAMS_STATUS_LIMITED), x.ci32(0)), field(offsetof(vams_dev_instance, last_status)));
  store(x.ci32(0), field(offsetof(vams_dev_instance, failed)));
  LLVMBuildRet(b, select(limited, x.ci32(EVAL_RET_FLAG_LIM), x.ci32(0)));
}

void directCallbacks(Unit& x, const OsdiParts& of) {
  const vams_osdi_layout& l = of.layout;
  const NodeTable& t = of.nodes;
  const std::vector<uint8_t> all(t.size(), 1);
  const std::vector<uint8_t>* limited = t.limits.empty() ? nullptr : &all;
  Loads d(x, of);
  d.perNode("load_residual_resist", l.inst_res, &t.resist, false);
  d.perNode("load_residual_react", l.inst_q, &t.react, false);
  d.perNode("load_limit_rhs_resist", l.inst_lim_res, limited, true);
  d.perNode("load_limit_rhs_react", l.inst_lim_q, limited, true);
  d.spiceRhs("load_spice_rhs_dc", false);
  d.spiceRhs("load_spice_rhs_tran", true);
  d.jacobian("load_jacobian_resist", l.inst_jac_ptr, true, false);
  d.jacobian("load_jacobian_react", l.inst_react_ptr, false, true);
  d.jacobian("load_jacobian_tran", l.inst_jac_ptr, true, true);
  d.array("write_jacobian_array_resist", l.inst_jac, false);
  d.array("write_jacobian_array_react", l.inst_jac_q, true);
  Evaluation(x, of).emit();
}

// <m>_osdi_<callback>(args...) { return vams_osdi_<callback>(module, args...); }
void passOn(Unit& x, const OsdiParts& of, const OsdiCallback& callback) {
  const RuntimeFunction whole = runtimeFunction(x, std::string("vams_osdi_") + callback.name, callback.result,
                                                ("p" + std::string(callback.arguments)).c_str());
  LLVMValueRef fn = LLVMAddFunction(x.mod, (of.name + "_osdi_" + callback.name).c_str(),
                                    functionType(x, callback.result, callback.arguments));
  x.exported(fn);
  LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  std::vector<LLVMValueRef> args{of.module};
  for (unsigned i = 0; i < LLVMCountParams(fn); ++i) args.push_back(LLVMGetParam(fn, i));
  LLVMValueRef r = LLVMBuildCall2(x.b, whole.type, whole.fn, args.data(), static_cast<unsigned>(args.size()), "");
  if (callback.result == 'v')
    LLVMBuildRetVoid(x.b);
  else
    LLVMBuildRet(x.b, r);
}

}  // namespace

void emitOsdiCallbacks(Unit& x, const OsdiParts& of) {
  if (!testSwitch("VERA_OSDI_GENERAL")) directCallbacks(x, of);
  for (const OsdiCallback& callback : kOsdiCallbacks)
    if (callback.since <= x.opt.osdiVersion &&
        !LLVMGetNamedFunction(x.mod, (of.name + "_osdi_" + callback.name).c_str()))
      passOn(x, of, callback);
}

}  // namespace vams::be
