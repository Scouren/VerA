// Calls of the run-time library (runtime/vams_sim.h, vams_device.h): analog operators with a history, events, system tasks and
// functions, strings, noise and AC sources, domain errors.
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../../../runtime/vams_device.h"
#include "../../../runtime/vams_model.h"
#include "../../../runtime/vams_sim.h"
#include "../../ir/domain.h"
#include "vams/ir/runtime_calls.h"
#include "emitter.h"

namespace vams::be {

static_assert(sizeof(vams_arg) == 40 && offsetof(vams_arg, reserved) == 4 && offsetof(vams_arg, real) == 8 &&
                  offsetof(vams_arg, integer) == 16 && offsetof(vams_arg, string) == 24,
              "argCells builds vams_arg templates as {i8, i8, i16, i32, double, i64, ptr, i64}");

// ---- the run-time library (runtime/vams_sim.h) ---------------------------------------------
LLVMValueRef KernelEmitter::bytes(LLVMValueRef base, size_t offset) {
  LLVMValueRef at = x.ci64(offset);
  return LLVMBuildGEP2(b, x.i8, base, &at, 1, "");
}

LLVMValueRef KernelEmitter::loadField(LLVMValueRef base, size_t offset, LLVMTypeRef ty) {
  LLVMValueRef v = LLVMBuildLoad2(b, ty, bytes(base, offset), "");
  LLVMSetAlignment(v, 8);
  return v;
}

void KernelEmitter::storeField(LLVMValueRef v, LLVMValueRef base, size_t offset, unsigned align) {
  LLVMSetAlignment(LLVMBuildStore(b, v, bytes(base, offset)), align);
}

// A call of a C function of the library; declared on first use with the arguments' types.
LLVMValueRef KernelEmitter::runtime(const char* name, LLVMTypeRef result, std::initializer_list<LLVMValueRef> args) {
  std::vector<LLVMTypeRef> types;
  for (LLVMValueRef a : args) types.push_back(LLVMTypeOf(a));
  LLVMTypeRef fnTy = LLVMFunctionType(result, types.data(), static_cast<unsigned>(types.size()), 0);
  LLVMValueRef f = LLVMGetNamedFunction(x.mod, name);
  if (!f) {
    f = LLVMAddFunction(x.mod, name, fnTy);
    x.attr(f, LLVMAttributeFunctionIndex, "nounwind");
  }
  std::vector<LLVMValueRef> v(args);
  return LLVMBuildCall2(b, fnTy, f, v.data(), static_cast<unsigned>(v.size()), "");
}

// Entry k of a table of NUL-terminated texts as a string ("" for a null table or entry).
LLVMValueRef KernelEmitter::textOf(LLVMValueRef table, uint32_t k, std::string_view fallback) {
  LLVMBasicBlockRef from = LLVMGetInsertBlock(b), read = block("text"), join = block("texted");
  LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, table, LLVMConstNull(x.ptr), ""), join, read);
  LLVMPositionBuilderAtEnd(b, read);
  LLVMValueRef index = x.ci64(k);
  LLVMValueRef entry = LLVMBuildLoad2(b, x.ptr, LLVMBuildGEP2(b, x.ptr, table, &index, 1, ""), "");
  LLVMSetAlignment(entry, 8);
  LLVMBasicBlockRef have = block("text_entry"), readEnd = nullptr;
  LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, entry, LLVMConstNull(x.ptr), ""), join, have);
  readEnd = LLVMGetInsertBlock(b);
  LLVMPositionBuilderAtEnd(b, have);
  LLVMValueRef s = LLVMConstNull(strTy);
  s = LLVMBuildInsertValue(b, s, entry, 0, "");
  s = LLVMBuildInsertValue(b, s, runtime("strlen", x.i64, {entry}), 1, "");
  LLVMBasicBlockRef haveEnd = LLVMGetInsertBlock(b);
  LLVMBuildBr(b, join);
  LLVMPositionBuilderAtEnd(b, join);
  LLVMValueRef phi = LLVMBuildPhi(b, strTy, "");
  LLVMValueRef dflt = stringConstant(fallback);
  LLVMAddIncoming(phi, &dflt, &from, 1);
  LLVMAddIncoming(phi, &dflt, &readEnd, 1);
  LLVMAddIncoming(phi, &s, &haveEnd, 1);
  return phi;
}

// A string parameter: the set-up code's text, else vams_env.param_text, else its default.
LLVMValueRef KernelEmitter::paramText(uint32_t k) {
  if (setup()) return textOf(paramText_, k);
  std::string_view fallback = k < textDefaults.size() ? std::string_view(textDefaults[k]) : std::string_view();
  if (!env) return stringConstant(fallback);
  LLVMBasicBlockRef from = LLVMGetInsertBlock(b), read = block("param_text"), join = block("param_texted");
  LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, env, LLVMConstNull(x.ptr), ""), join, read);
  LLVMPositionBuilderAtEnd(b, read);
  LLVMValueRef v = textOf(loadField(env, offsetof(vams_env, param_text), x.ptr), k, fallback);
  LLVMBasicBlockRef readEnd = LLVMGetInsertBlock(b);
  LLVMBuildBr(b, join);
  LLVMPositionBuilderAtEnd(b, join);
  LLVMValueRef phi = LLVMBuildPhi(b, strTy, "");
  LLVMValueRef dflt = stringConstant(fallback);
  LLVMAddIncoming(phi, &dflt, &from, 1);
  LLVMAddIncoming(phi, &v, &readEnd, 1);
  return phi;
}

// A string: (pointer, length), as vams_str.
LLVMValueRef KernelEmitter::stringConstant(std::string_view text) {
  std::array<LLVMValueRef, 2> v{x.cstring(text), x.ci64(text.size())};
  return LLVMConstStructInContext(x.c, v.data(), 2, 0);
}

void KernelEmitter::stringsEqual(uint32_t i, const ir::Inst& in, bool negate) {
  LLVMValueRef sa = value(i, in.a), sb = value(i, in.b);
  LLVMValueRef la = LLVMBuildExtractValue(b, sa, 1, ""), lb = LLVMBuildExtractValue(b, sb, 1, "");
  LLVMValueRef sameLength = LLVMBuildICmp(b, LLVMIntEQ, la, lb, "");
  LLVMBasicBlockRef cmp = block("memcmp"), join = block("compared"), from = LLVMGetInsertBlock(b);
  LLVMBuildCondBr(b, sameLength, cmp, join);
  LLVMPositionBuilderAtEnd(b, cmp);
  LLVMValueRef r =
      runtime("memcmp", x.i32, {LLVMBuildExtractValue(b, sa, 0, ""), LLVMBuildExtractValue(b, sb, 0, ""), la});
  LLVMValueRef eq = LLVMBuildICmp(b, LLVMIntEQ, r, x.ci32(0), "");
  LLVMBasicBlockRef cmpEnd = LLVMGetInsertBlock(b);
  LLVMBuildBr(b, join);
  LLVMPositionBuilderAtEnd(b, join);
  LLVMValueRef phi = LLVMBuildPhi(b, x.i1, "");
  LLVMValueRef no = LLVMConstInt(x.i1, 0, 0);
  LLVMAddIncoming(phi, &no, &from, 1);
  LLVMAddIncoming(phi, &eq, &cmpEnd, 1);
  val_[i] = number(negate ? LLVMBuildNot(b, phi, "") : phi);
}

// The strings of an argument list as an array of vams_str, and its length.
std::pair<LLVMValueRef, uint32_t> KernelEmitter::stringArray(uint32_t i, const std::vector<uint32_t>& cells) {
  if (cells.empty()) return {LLVMConstNull(x.ptr), 0};
  LLVMValueRef array = buffer(BufNames, strTy, cells.size(), "names");
  for (uint32_t k = 0; k < cells.size(); ++k) {
    LLVMValueRef v = value(i, cells[k]);
    if (LLVMTypeOf(v) != strTy) v = stringConstant("");
    LLVMValueRef index = x.ci64(k);
    LLVMSetAlignment(LLVMBuildStore(b, v, LLVMBuildGEP2(b, strTy, array, &index, 1, "")), 8);
  }
  return {array, static_cast<uint32_t>(cells.size())};
}

KernelEmitter::ArgList KernelEmitter::argCells(uint32_t i, const std::vector<uint32_t>& cells) {
  LLVMValueRef null = LLVMConstNull(x.ptr);
  if (cells.empty()) return {null, null, null, 0};
  LLVMValueRef nums = nullptr, strs = nullptr;  // this call site's own buffers (entryAlloca)
  std::array<LLVMTypeRef, 8> fields{x.i8, x.i8, LLVMInt16TypeInContext(x.c), x.i32, x.f64, x.i64, x.ptr, x.i64};
  LLVMTypeRef cellTy = LLVMStructTypeInContext(x.c, fields.data(), 8, 0);
  std::vector<LLVMValueRef> tmpl;
  for (uint32_t k = 0; k < cells.size(); ++k) {
    const ir::Inst& a = body.insts[cells[k]];
    uint32_t cls = a.c == kNone32 ? 0 : a.c;
    uint8_t kind = VAMS_ARG_REAL, flags = 0;
    uint16_t width = 0;
    uint32_t dynamic = 0;
    double real = 0.0;
    int64_t integer = 0;
    LLVMValueRef str = LLVMConstNull(x.ptr);
    uint64_t len = 0;
    const ir::Inst* v = a.a == kNone32 ? nullptr : &body.insts[a.a];
    const bool constant = v && static_cast<AOp>(v->op) == AOp::Const;
    if ((cls & argclass::kNull) || a.a == kNone32) {
      kind = VAMS_ARG_NULL;
    } else if (a.type == Type::String) {
      kind = VAMS_ARG_STRING;
      if (cls & argclass::kLiteral) flags = VAMS_ARG_LITERAL;
      if (constant && v->type == Type::String) {
        const std::string& text = m.strings[static_cast<size_t>(m.consts[v->a])];
        str = x.cstring(text);
        len = text.size();
      } else {
        LLVMValueRef sv = value(i, cells[k]);
        if (LLVMTypeOf(sv) == strTy) {
          dynamic = 2;
          LLVMValueRef index = x.ci64(k);
          if (!strs) strs = buffer(BufStrs, strTy, cells.size(), "strs");
          LLVMSetAlignment(LLVMBuildStore(b, sv, LLVMBuildGEP2(b, strTy, strs, &index, 1, "")), 8);
        }
      }
    } else if (a.type ==
               Type::Long) {  // the 64 bits as the integer (AmirMachine::argOf); a wider value is them sign-extended
      uint32_t w = cls & argclass::kBitsMask;
      kind = VAMS_ARG_INTEGER;
      if (w == 0 || (cls & argclass::kSigned)) flags = VAMS_ARG_SIGNED;
      width = static_cast<uint16_t>(w ? w : 64);
      if (a.c != kNone32 && (cls & argclass::kTime)) flags |= VAMS_ARG_TIME;
      if (constant) {
        integer = std::bit_cast<int64_t>(m.consts[v->a]);
        real = static_cast<double>(integer);
      } else {
        dynamic = 3;  // runtime/vams_device.c assemble: num[k] holds the bits
        if (!nums) nums = buffer(BufNums, x.f64, cells.size(), "nums");
        storeAt(value(i, cells[k]), nums, k);
      }
    } else {
      if (a.type == Type::Integer) {
        uint32_t w = cls & argclass::kBitsMask;
        kind = VAMS_ARG_INTEGER;
        if (w == 0 || (cls & argclass::kSigned)) flags = VAMS_ARG_SIGNED;
        width = static_cast<uint16_t>(w ? w : 32);
      }
      if (a.c != kNone32 && (cls & argclass::kTime))
        flags |= VAMS_ARG_TIME;  // a $monitor ignores a change of it alone (AmirMachine::argOf)
      if (constant) {
        real = m.consts[v->a];
        integer = std::isfinite(real) ? (std::isnan(real)                 ? 0
                                         : real >= 9.2233720368547758e18  ? INT64_MAX
                                         : real <= -9.2233720368547758e18 ? INT64_MIN
                                                                          : static_cast<int64_t>(real))
                                      : 0;
      } else {
        dynamic = 1;
        if (!nums) nums = buffer(BufNums, x.f64, cells.size(), "nums");
        storeAt(value(i, cells[k]), nums, k);
      }
    }
    std::array<LLVMValueRef, 8> f{LLVMConstInt(x.i8, kind, 0),
                                  LLVMConstInt(x.i8, flags, 0),
                                  LLVMConstInt(LLVMInt16TypeInContext(x.c), width, 0),
                                  x.ci32(dynamic),
                                  LLVMConstReal(x.f64, real),
                                  LLVMConstInt(x.i64, static_cast<uint64_t>(integer), 1),
                                  str,
                                  x.ci64(len)};
    tmpl.push_back(LLVMConstStructInContext(x.c, f.data(), 8, 0));
  }
  LLVMValueRef g = x.privateConstant(LLVMConstArray2(cellTy, tmpl.data(), tmpl.size()), ".args");
  LLVMSetAlignment(g, 8);
  return {g, nums ? nums : null, strs ? strs : null, static_cast<uint32_t>(cells.size())};
}

LLVMValueRef KernelEmitter::functionAddress(const char* name) {
  LLVMValueRef f = LLVMGetNamedFunction(x.mod, name);
  if (!f) f = LLVMAddFunction(x.mod, name, LLVMFunctionType(x.voidTy, nullptr, 0, 0));
  return f;
}

std::vector<uint32_t> KernelEmitter::cellsOf(const ir::Inst& in) const {
  std::vector<uint32_t> cells;
  for (uint32_t cell = in.b; cell != kNone32; cell = body.insts[cell].b) cells.push_back(cell);
  return cells;
}

void KernelEmitter::callOp(uint32_t i, const ir::Inst& in) {
  Builtin bi = static_cast<Builtin>(in.a);
  std::vector<uint32_t> cells = cellsOf(in);
  if (device_ && bi != Builtin::Limit && bi != Builtin::Ddx) return deviceCall(i, bi, cells);
  if (bi == Builtin::TableModel) return tableModel(i, in, cells);
  if (info(bi).cls == BuiltinClass::Impure) return callImpure(i, in, cells);
  switch (bi) {
    case Builtin::InitialStep:
    case Builtin::FinalStep: {
      auto [names, n] = stringArray(i, cells);
      LLVMValueRef r = runtime(bi == Builtin::InitialStep ? "vams_op_initial_step" : "vams_op_final_step", x.i32,
                               {step, names, x.ci32(n)});
      val_[i] = number(LLVMBuildICmp(b, LLVMIntNE, r, x.ci32(0), ""));
      return;
    }
    case Builtin::Limit:
      if (!point()) return limit(i, cells);
      break;
    case Builtin::Ddx: {  // the tangent of argument 0 along the unknown argument 1 names; itself constant
      uint32_t index = static_cast<uint32_t>(m.consts[body.insts[body.insts[cells[1]].a].a]);
      val_[i] = index < U ? tangent(cells[0], index) : zero;
      return;
    }
    default: break;
  }
  RuntimeOp op = runtimeOp(bi);
  const uint32_t n = static_cast<uint32_t>(cells.size());
  LLVMValueRef args = buffer(BufArgs, x.f64, std::max(n, 1u), "args"),
               partials = buffer(BufPartials, x.f64, std::max(n, 1u), "partials");
  for (uint32_t k = 0; k < n; ++k) {  // numeric arguments in source order; an omitted one (or a string) is NaN
    const ir::Inst& a = body.insts[cells[k]];
    bool omitted = a.a == kNone32 || (a.c != kNone32 && (a.c & argclass::kNull)) || a.type == Type::String;
    storeAt(omitted ? c(std::nan("")) : value(i, cells[k]), args, k);
    storeAt(zero, partials, k);
  }
  LLVMValueRef acc = opState(opAcc, in.c), nxt = opState(opNext, in.c);
  storeField(LLVMConstInt(x.i8, 0, 0), nxt, offsetof(vams_op_state, flags), 1);
  val_[i] = runtime(op.symbol, x.f64, {step, acc, nxt, args, x.ci32(n), partials});
  // The site's requests: the earliest of the evaluation wins.
  LLVMValueRef flags = LLVMBuildLoad2(b, x.i8, bytes(nxt, offsetof(vams_op_state, flags)), "");
  auto has = [&](unsigned bit) {
    return LLVMBuildICmp(b, LLVMIntNE, LLVMBuildAnd(b, flags, LLVMConstInt(x.i8, bit, 0), ""), LLVMConstInt(x.i8, 0, 0),
                         "");
  };
  LLVMValueRef retry = loadField(nxt, offsetof(vams_op_state, retry_at), x.f64),
               was = loadField(env, offsetof(vams_env, retry_at), x.f64);
  LLVMValueRef earlier =
      select(LLVMBuildFCmp(b, LLVMRealUNO, was, was, ""), retry, select(less(retry, was), retry, was));
  storeField(select(has(VAMS_OP_RETRY), earlier, was), env, offsetof(vams_env, retry_at), 8);
  LLVMValueRef bp = loadField(nxt, offsetof(vams_op_state, breakpoint), x.f64),
               bpWas = loadField(env, offsetof(vams_env, breakpoint), x.f64);
  storeField(select(has(VAMS_OP_BREAKPOINT), select(less(bp, bpWas), bp, bpWas), bpWas), env,
             offsetof(vams_env, breakpoint), 8);
  chain(i, cells, [&](size_t k) { return loadAt(partials, k); });
  if (ss() && !cells.empty() && acOpOf(bi) != VAMS_AC_NONE) {  // a frequency response (vamssim) where it has one
    LLVMValueRef parts = buffer(BufNums, x.f64, 2, "gain");
    LLVMValueRef omega = select(LLVMBuildICmp(b, LLVMIntEQ, mode_, x.ci32(1), ""), dt, c(-1.0));
    LLVMValueRef has = runtime("vams_op_ac_gain", x.i32,
                               {step, x.ci32(acOpOf(bi)), acc, args, x.ci32(n), omega, at(parts, 0), at(parts, 1)});
    LLVMValueRef ok = LLVMBuildICmp(b, LLVMIntNE, has, x.ci32(0), "");
    LLVMValueRef re = loadAt(parts, 0), im = loadAt(parts, 1);
    const Set& d = D.dep[i];
    for (size_t k = 0; k < d.size(); ++k) tan_[i][k] = select(ok, gainColumn(cells[0], d[k], re, im), tan_[i][k]);
  }
  if (!point() && D.auxOf[i] != kNone32 && D.auxCol(D.auxOf[i]).kind == CfgDeps::Aux::Dyn) {
    // absdelay(x, td): in a small-signal analysis x e^{-j w td} where the large-signal
    // Jacobian has partial * dx. Kept: td, the partial, dx per column of the table.
    const uint32_t site = D.auxCol(D.auxOf[i]).index, col = D.auxOf[i];
    if (dynSite_) {
      storeAt(n > 1 ? loadAt(args, 1) : zero, dynSite_, 2 * site);
      storeAt(n > 0 ? loadAt(partials, 0) : zero, dynSite_, 2 * site + 1);
    }
    for (uint32_t e = 0; e < T_->dyn.size(); ++e)
      if (T_->dyn[e].site == site && dynDx_ && !cells.empty()) storeAt(tangent(cells[0], T_->dyn[e].col), dynDx_, e);
    const Set& d = D.dep[i];
    auto it = std::ranges::lower_bound(d, col);
    if (it != d.end() && *it == col) {
      if (!W_)
        tan_[i][static_cast<size_t>(it - d.begin())] = one;
      else if (tanNeeded_[i]) {
        LLVMValueRef& v = vec_[i][place_[col] / W_];
        v = LLVMBuildInsertElement(b, orZeros(v), one, x.ci32(place_[col] % W_), "");
      }
    }
  }
}

// $limit in the node form: vams_dev_limit (runtime/vams_device.c) limits the access as
// the caller asks (vams_env.lim_flags) and keeps the limited value. Derivatives: along
// every unknown, the access's (the Jacobian is the one of the limited point, as SPICE
// devices stamp it); along the call's own column, 1, so that the rows' tangents along it
// give the limiting right-hand side (auxRow).
void KernelEmitter::limit(uint32_t i, const std::vector<uint32_t>& cells) {
  const uint32_t col = D.auxOf[i];
  const CfgDeps::AuxCol& a = D.auxCol(col);
  const NodeTable::Limit& site = T_->limits[a.index];
  LLVMValueRef access = cells.empty() ? zero : value(i, cells[0]);
  const uint32_t n = cells.size() > 2 ? static_cast<uint32_t>(cells.size() - 2) : 0;
  LLVMValueRef args = buffer(BufArgs, x.f64, std::max(n, 1u), "limit_args");
  for (uint32_t k = 0; k < n; ++k) {
    const ir::Inst& c = body.insts[cells[k + 2]];
    bool omitted = c.a == kNone32 || c.type == Type::String;
    storeAt(omitted ? LLVMConstReal(x.f64, std::nan("")) : value(i, cells[k + 2]), args, k);
  }
  LLVMValueRef lim =
      device_ ? deviceLimit(a.index, site.kind, access, args, n)
              : runtime("vams_dev_limit", x.f64, {env, x.ci32(a.index), x.ci32(site.kind), access, args, x.ci32(n)});
  val_[i] = lim;
  store(fsub(lim, access), delta_[a.index]);
  if (W_)
    return vectors(i, [&](uint32_t g) {
      LLVMValueRef t = cells.empty() ? nullptr : vectorOf(cells[0], g);
      return place_[col] / W_ == g ? LLVMBuildInsertElement(b, orZeros(t), one, x.ci32(place_[col] % W_), "") : t;
    });
  tangents(i, [&](uint32_t u) { return u == col ? one : cells.empty() ? zero : tangent(cells[0], u); });
}

// $table_model: the run-time library's (vams_op_table_model) through vams_dev_table, with
// the call site's state (the data it captured) and the partials along its arguments.
void KernelEmitter::tableModel(uint32_t i, const ir::Inst& in, const std::vector<uint32_t>& cells) {
  ArgList a = argCells(i, cells);
  const uint32_t n = static_cast<uint32_t>(cells.size());
  LLVMValueRef partials = buffer(BufPartials, x.f64, std::max(n, 1u), "partials");
  for (uint32_t k = 0; k < n; ++k) storeAt(zero, partials, k);
  LLVMValueRef acc = opState(opAcc, in.c), nxt = opState(opNext, in.c);
  useCtx();
  val_[i] = runtime(
      "vams_dev_table", x.f64,
      {functionAddress("vams_op_table_model"), ctx, step, acc, nxt, a.tmpl, x.ci32(a.n), a.nums, a.strs, partials});
  chain(i, cells, [&](size_t k) { return loadAt(partials, k); });
}

// A function with an effect or a string result, or one that asks the simulator.
void KernelEmitter::callImpure(uint32_t i, const ir::Inst& in, const std::vector<uint32_t>& cells) {
  Builtin bi = static_cast<Builtin>(in.a);
  if (bi == Builtin::Simparam && simparam(i, cells)) return;
  useCtx();
  if (bi == Builtin::ScanItem) {  // item k of the last scan, as the type of the variable it goes to
    LLVMValueRef k = LLVMBuildFPToUI(b, cells.empty() ? zero : value(i, cells[0]), x.i32, "");
    if (in.type == Type::String)
      val_[i] = runtime("vams_sys_scan_string", strTy, {ctx, k});
    else if (in.type == Type::Integer)
      val_[i] = LLVMBuildSIToFP(b, runtime("vams_sys_scan_integer", x.i64, {ctx, k}), x.f64, "");
    else
      val_[i] = runtime("vams_sys_scan_real", x.f64, {ctx, k});
    return;
  }
  RuntimeFn fn = runtimeFn(bi);
  ArgList a = argCells(i, cells);
  val_[i] = runtime(fn.strFn ? "vams_dev_call_str" : "vams_dev_call", fn.strFn ? strTy : x.f64,
                    {functionAddress(fn.symbol), ctx, a.tmpl, x.ci32(a.n), a.nums, a.strs});
}

// $simparam of a constant name without a call: the step's iteration, or the caller's table of
// numbers (vams_env.simparam). False: vams_sys_simparam has to look the name up.
bool KernelEmitter::simparam(uint32_t i, const std::vector<uint32_t>& cells) {
  const std::optional<std::string> name = cells.empty() ? std::nullopt : constantText(m, cells[0]);
  if (!name) return false;
  if (*name == "iteration") {
    LLVMValueRef v = LLVMBuildLoad2(b, x.i32, bytes(step, offsetof(vams_step, iteration)), "");
    LLVMSetAlignment(v, 4);
    val_[i] = LLVMBuildSIToFP(b, v, x.f64, "");
    return true;
  }
  const std::vector<std::string> names = cfgSimparams(m);
  const uint64_t k = static_cast<uint64_t>(std::ranges::find(names, *name) - names.begin());
  const ir::Inst* second = cells.size() > 1 ? &body.insts[cells[1]] : nullptr;
  if (second && second->type == Type::Long) return false;
  const bool fallback = second && second->a != kNone32 && second->type != Type::String &&
                        !(second->c != kNone32 && (second->c & argclass::kNull));
  LLVMValueRef other = fallback ? value(i, cells[1]) : zero;
  LLVMValueRef table = loadField(env, offsetof(vams_env, simparam), x.ptr);
  if (fallback && x.opt.emit == EmitKind::Osdi) {  // there is a table (vams_device.c)
    LLVMValueRef v = loadAt(table, k);
    val_[i] = select(LLVMBuildICmp(b, LLVMIntEQ, LLVMBuildBitCast(b, v, x.i64, ""), x.ci64(VAMS_SIMPARAM_ABSENT), ""),
                     other, v);
    return true;
  }
  LLVMBasicBlockRef read = block("simparam"), ask = block("simparam_ask"), join = block("simparam_known");
  LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, table, LLVMConstNull(x.ptr), ""), ask, read);
  LLVMPositionBuilderAtEnd(b, read);
  LLVMValueRef v = loadAt(table, k), absent = LLVMBuildICmp(b, LLVMIntEQ, LLVMBuildBitCast(b, v, x.i64, ""),
                                                            x.ci64(VAMS_SIMPARAM_ABSENT), "");
  LLVMValueRef known = v;
  LLVMBasicBlockRef readEnd = LLVMGetInsertBlock(b);
  if (cells.size() > 1) {
    known = select(absent, other, v);
    LLVMBuildBr(b, join);
  } else {
    LLVMBuildCondBr(b, absent, ask, join);
  }
  LLVMPositionBuilderAtEnd(b, ask);
  useCtx();  // a name the simulator does not have, and no default: a failure
  ArgList a = argCells(i, cells);
  LLVMValueRef asked =
      runtime("vams_dev_call", x.f64,
              {functionAddress(runtimeFn(Builtin::Simparam).symbol), ctx, a.tmpl, x.ci32(a.n), a.nums, a.strs});
  LLVMBasicBlockRef askEnd = LLVMGetInsertBlock(b);
  LLVMBuildBr(b, join);
  LLVMPositionBuilderAtEnd(b, join);
  val_[i] = LLVMBuildPhi(b, x.f64, "");
  LLVMAddIncoming(val_[i], &known, &readEnd, 1);
  LLVMAddIncoming(val_[i], &asked, &askEnd, 1);
  return true;
}

// A system task through the run-time library, as AmirMachine::sysTask calls it: a
// $monitor's end-of-body check names its site in what's bits 16..31; a task of an analog
// initial block goes through vams_sys_initial_task.
void KernelEmitter::sysTask(const ir::Inst& in) {
  if (in.flags & ir::kToldLater) {  // the observer of the accepted point says it (vams_osdi.c, say)
    LLVMSetAlignment(LLVMBuildStore(b, x.ci32(1), bytes(env, offsetof(vams_env, untold))), 4);
    return;
  }
  std::vector<uint32_t> cells = cellsOf(in);
  if (device_) return deviceTask(static_cast<SysTask>(in.a), cells);
  RuntimeTask task = runtimeTask(static_cast<SysTask>(in.a));
  uint32_t what = task.what;
  // A warning of a compact model, printed at every evaluation while its card asks for it.
  if (const uint32_t variant = what & 0xff; in.flags == 0 && cells.size() == 1 &&
                                            std::string_view(task.symbol) == "vams_sys_display" &&
                                            variant <= VAMS_STROBE)
    if (std::optional<std::string> text = constantText(m, cells[0]);
        text && text->find('%') == std::string::npos && text->find('\0') == std::string::npos) {
      if (variant != VAMS_WRITE) *text += '\n';
      useCtx();
      runtime("vams_ctx_line", x.voidTy,
              {ctx, x.ci32(variant), x.cstring(*text), x.ci32(static_cast<uint32_t>(text->size()))});
      return;
    }
  // Of arguments that follow from the card, the line is made once.
  LLVMBasicBlockRef done = nullptr;
  if (in.flags == 0 && std::string_view(task.symbol) == "vams_sys_display" && (what & 0xff) <= VAMS_STROBE &&
      std::ranges::all_of(cells, [&](uint32_t cell) {
        const uint32_t from = body.insts[cell].a;
        return from == kNone32 || static_cast<AOp>(body.insts[from].op) == AOp::Const ||
               (plan && plan->cached(from) && !plan->isWarm(from));
      })) {
    useCtx();
    LLVMBasicBlockRef make = block("text_made");
    done = block("text_done");
    LLVMValueRef again =
        runtime("vams_ctx_again", x.i32,
                {ctx, x.ci32(what & 0xff), x.ci32(static_cast<uint32_t>(&in - body.insts.data()) + 1)});
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntNE, again, x.ci32(0), ""), done, make);
    LLVMPositionBuilderAtEnd(b, make);
  }
  ArgList a = argCells(kNone32, cells);
  if (!done) useCtx();
  if (in.flags & ir::kMonitorEmit) what |= (static_cast<uint32_t>(&in - body.insts.data()) % 65535u + 1u) << 16;
  if (!(in.flags & ir::kMonitorEmit) && (in.flags & ir::kInitialTask)) {
    runtime("vams_dev_task_wrapped", x.voidTy,
            {functionAddress("vams_sys_initial_task"), functionAddress(task.symbol), ctx, x.ci32(what), a.tmpl,
             x.ci32(a.n), a.nums, a.strs});
    return;
  }
  runtime("vams_dev_task", x.voidTy,
          {functionAddress(task.symbol), ctx, x.ci32(what), a.tmpl, x.ci32(a.n), a.nums, a.strs});
  if (!done) return;
  LLVMBuildBr(b, done);
  LLVMPositionBuilderAtEnd(b, done);
}

// Domain errors (LRM 4.2.4, 4.3.2), point form: before the operation, when the host asks
// for them (vams_env.domain_errors: a runner's evaluation), vamssim decides and fails the run.
// The check of an operation whose result came from the cache.
void KernelEmitter::checkDomain(uint32_t i, const ir::Inst& in) {
  switch (static_cast<AOp>(in.op)) {
    case AOp::Mod: return domainCall(VAMS_DOMAIN_MOD, value(i, in.a), value(i, in.b));
    case AOp::Pow: return domain(Builtin::Pow, value(i, in.a), value(i, in.b));
    case AOp::Call: return domain(static_cast<Builtin>(in.a), value(i, in.b), in.c == kNone32 ? zero : value(i, in.c));
    default: break;
  }
  const std::vector<uint32_t> cells = cellsOf(in);
  domain(static_cast<Builtin>(in.a), cells.empty() ? zero : value(i, cells[0]),
         cells.size() < 2 ? zero : value(i, cells[1]));
}

void KernelEmitter::domain(Builtin bi, LLVMValueRef a, LLVMValueRef y) {
  uint32_t fn;
  if (domainFn(bi, fn)) domainCall(fn, a, y);
}

void KernelEmitter::domainCall(uint32_t fn, LLVMValueRef a, LLVMValueRef y) {
  if (!domainChecks_) return;
  LLVMValueRef on =
      LLVMBuildICmp(b, LLVMIntNE, loadField(env, offsetof(vams_env, domain_errors), x.i32), x.ci32(0), "");
  LLVMBasicBlockRef check = block("domain"), go = block("domain_ok");
  LLVMBuildCondBr(b, on, check, go);
  LLVMPositionBuilderAtEnd(b, check);
  useCtx();
  runtime("vams_sys_domain_error", x.i32, {ctx, x.ci32(fn), a, y});
  LLVMBuildBr(b, go);
  LLVMPositionBuilderAtEnd(b, go);
}

// eval_noise at a noise call: 1 when it is the probed source (AmirMachine::noiseProbe),
// else its large-signal value; its arguments go to args (a string as pointer bits and length).
void KernelEmitter::noiseSite(uint32_t i, const ir::Inst& in) {
  const uint32_t k = noise_->sourceOf[i];
  LLVMValueRef hit = LLVMBuildICmp(b, LLVMIntEQ, noiseProbe_, x.ci32(k), "");
  val_[i] = select(hit, one, val_[i]);
  const NoisePlan::Site& site = noise_->sites[k];
  std::vector<uint32_t> cells = argCellsOf(m, in);
  for (size_t j = 0; j < cells.size() && j < site.isString.size(); ++j) {
    LLVMValueRef v = value(i, cells[j]);
    LLVMValueRef first = atDynamic(noiseArgs_, x.ci64(2ull * (site.firstCell + j))),
                 second = atDynamic(noiseArgs_, x.ci64(2ull * (site.firstCell + j) + 1));
    if (LLVMTypeOf(v) == strTy) {
      store(LLVMBuildBitCast(b, LLVMBuildPtrToInt(b, LLVMBuildExtractValue(b, v, 0, ""), x.i64, ""), x.f64, ""), first);
      store(LLVMBuildUIToFP(b, LLVMBuildExtractValue(b, v, 1, ""), x.f64, ""), second);
    } else {
      store(v, first);
    }
  }
}

void KernelEmitter::callN(uint32_t i, const ir::Inst& in) {
  Builtin bi = static_cast<Builtin>(in.a);
  std::vector<uint32_t> cells;
  for (uint32_t cell = in.b; cell != kNone32; cell = body.insts[cell].b) cells.push_back(cell);
  auto arg = [&](size_t k) {
    return k < cells.size() ? value(i, cells[k]) : zero;
  };
  const bool real = in.type == Type::Real;
  if (isPureMath(bi)) {
    if (!(in.flags & ir::kTangent)) domain(bi, arg(0), arg(1));
    Math r = math(bi, arg(0), arg(1), real);
    val_[i] = in.type == Type::Integer ? wrap32(intrinsic("llvm.trunc", r.v)) : r.v;
    if (!real) return;
    // to[u] += partial[k] * from[u], for the arguments whose partial is not 0.
    tangents(i, [&](uint32_t u) {
      LLVMValueRef t = zero;
      for (size_t k = 0; k < cells.size() && k < 2; ++k) {
        LLVMValueRef partial = k == 0 ? r.dx : r.dy;
        if (!partial) continue;  // a constant 0: skipped by the interpreter as well
        t = select(LLVMBuildFCmp(b, LLVMRealOEQ, partial, zero, ""), t, fadd(t, scaled(partial, tangent(cells[k], u))));
      }
      return t;
    });
    return;
  }
  if (device_ && callNNeedsEnv(bi) && D.auxOf[i] == kNone32) return deviceCall(i, bi, cells);
  switch (bi) {
    case Builtin::Analysis: {
      auto [names, n] = stringArray(i, cells);
      val_[i] = number(
          LLVMBuildICmp(b, LLVMIntNE, runtime("vams_sys_analysis", x.i32, {step, names, x.ci32(n)}), x.ci32(0), ""));
      return;
    }
    case Builtin::Simparam:
    case Builtin::SimparamStr: return callImpure(i, in, cells);
    case Builtin::ParamGiven:
    case Builtin::PortConnected: {  // a flag of the instance, by index; no table: none given / all connected
      LLVMValueRef table = bi == Builtin::ParamGiven ? given : ports;
      LLVMValueRef index = LLVMBuildFPToUI(b, arg(0), x.i64, "");
      if (setup() && bi == Builtin::ParamGiven) {  // set-up code: the given flags are always passed
        LLVMValueRef flag = LLVMBuildLoad2(b, x.i8, LLVMBuildGEP2(b, x.i8, table, &index, 1, ""), "");
        val_[i] = number(LLVMBuildICmp(b, LLVMIntNE, flag, LLVMConstInt(x.i8, 0, 0), ""));
        return;
      }
      LLVMBasicBlockRef read = block("flag"), join = block("flagged"), from = LLVMGetInsertBlock(b);
      LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, table, LLVMConstNull(x.ptr), ""), join, read);
      LLVMPositionBuilderAtEnd(b, read);
      LLVMValueRef flag = LLVMBuildLoad2(b, x.i8, LLVMBuildGEP2(b, x.i8, table, &index, 1, ""), "");
      LLVMValueRef set = number(LLVMBuildICmp(b, LLVMIntNE, flag, LLVMConstInt(x.i8, 0, 0), ""));
      LLVMBuildBr(b, join);
      LLVMPositionBuilderAtEnd(b, join);
      LLVMValueRef phi = LLVMBuildPhi(b, x.f64, "");
      LLVMValueRef absent = bi == Builtin::ParamGiven ? zero : one;
      LLVMAddIncoming(phi, &absent, &from, 1);
      LLVMAddIncoming(phi, &set, &read, 1);
      val_[i] = phi;
      return;
    }
    case Builtin::AcStim:
    case Builtin::WhiteNoise:
    case Builtin::FlickerNoise:
      if (!point() && D.auxOf[i] != kNone32) return smallSignal(i, bi, cells);
      if (bi == Builtin::AcStim) {  // ("name", mag, phase): mag cos(phase) in its small-signal analysis, else 0
        LLVMValueRef name =
            cells.empty() || LLVMTypeOf(value(i, cells[0])) != strTy ? stringConstant("") : value(i, cells[0]);
        LLVMValueRef args = buffer(BufArgs, x.f64, 2, "ac_args");
        LLVMValueRef mag = cells.size() > 1 ? value(i, cells[1]) : c(std::nan("")),
                     phase = cells.size() > 2 ? value(i, cells[2]) : c(std::nan(""));
        storeAt(mag, args, 0);
        storeAt(phase, args, 1);
        // a vams_str by value is two integer registers: pass it as (pointer, length)
        val_[i] = runtime(
            "vams_op_ac_stim", x.f64,
            {step, LLVMBuildExtractValue(b, name, 0, ""), LLVMBuildExtractValue(b, name, 1, ""), args, x.ci32(2)});
        if (ss()) {  // the phasor mag e^(j phase) in the stimulus column
          LLVMValueRef parts = buffer(BufNums, x.f64, 2, "phasor");
          storeAt(zero, parts, 0);
          storeAt(zero, parts, 1);
          LLVMValueRef has =
              runtime("vams_op_ac_phasor", x.i32,
                      {step, LLVMBuildExtractValue(b, name, 0, ""), LLVMBuildExtractValue(b, name, 1, ""), args,
                       x.ci32(2), at(parts, 0), at(parts, 1)});
          LLVMValueRef ok = LLVMBuildICmp(b, LLVMIntNE, has, x.ci32(0), "");
          LLVMValueRef re = loadAt(parts, 0), im = loadAt(parts, 1);
          tangents(i, [&](uint32_t u) {
            return u == U ? select(ok, re, zero) : u == D.W + U ? select(ok, im, zero) : zero;
          });
          return;
        }
        if (cells.size() > 1) {  // d/d mag = cos(phase) where the source is on (the interpreter's rule)
          LLVMValueRef on = LLVMBuildFCmp(b, LLVMRealUNE, val_[i], zero, "");
          LLVMValueRef k = libm("cos", cells.size() > 2 ? phase : zero);
          tangents(i, [&](uint32_t u) { return select(on, scaled(k, tangent(cells[1], u)), zero); });
        }
        return;
      }
      val_[i] = runtime(bi == Builtin::WhiteNoise ? "vams_op_white_noise" : "vams_op_flicker_noise", x.f64,
                        {step, LLVMConstNull(x.ptr), x.ci32(0)});
      return;
    case Builtin::Vt: val_[i] = fdiv(fmul(c(kBoltzmann), cells.empty() ? temperature : arg(0)), c(kCharge)); break;
    case Builtin::Temperature: val_[i] = temperature; break;
    case Builtin::Abstime:
    case Builtin::Realtime: val_[i] = abstime; break;
    case Builtin::NoiseTable:  // 0 in every large-signal analysis (analog3)
    case Builtin::NoiseTableLog:
    case Builtin::AnalogNodeAlias:
    case Builtin::AnalogPortAlias:  // resolved by the flattener; 0 where it is not (AmirMachine's callN)
      val_[i] = zero;
      break;
    case Builtin::AnalogInitial: {  // `$analog_initial$`: the host's vams_env.analog_initial (LRM 5.2.1)
      LLVMValueRef ai = loadField(env, offsetof(vams_env, analog_initial), x.i32);
      val_[i] = number(LLVMBuildICmp(b, LLVMIntNE, ai, x.ci32(0), ""));
      break;
    }
    case Builtin::Mfactor: {  // the instance's (vams_env.mfactor; 0 or no env: 1)
      LLVMValueRef mf = loadField(env, offsetof(vams_env, mfactor), x.f64);
      val_[i] = select(LLVMBuildFCmp(b, LLVMRealOEQ, mf, zero, ""), one, mf);
      break;
    }
    case Builtin::Hflip:
    case Builtin::Vflip: val_[i] = one; break;
    default: val_[i] = zero; break;  // positions and angles; small-signal sources in a large-signal evaluation
  }
}

// A noise or AC source in the node form: 0 in the large-signal evaluation, with a unit
// tangent along its column; its arguments go to the sources it reaches (noise: power,
// flicker exponent; AC: magnitude, phase as written).
void KernelEmitter::smallSignal(uint32_t i, Builtin bi, const std::vector<uint32_t>& cells) {
  const CfgDeps::AuxCol& a = D.auxCol(D.auxOf[i]);
  auto arg = [&](size_t k, double fallback) {
    if (k >= cells.size() || body.insts[cells[k]].a == kNone32 || body.insts[cells[k]].type == Type::String)
      return c(fallback);
    return value(i, cells[k]);
  };
  LLVMValueRef buf = a.kind == CfgDeps::Aux::Noise ? noiseBuf_ : acBuf_;
  LLVMValueRef first = nullptr, second = nullptr;
  if (bi == Builtin::WhiteNoise)
    first = arg(0, 0.0), second = zero;
  else if (bi == Builtin::FlickerNoise)
    first = arg(0, 0.0), second = arg(1, 1.0);
  else
    first = arg(1, 1.0), second = arg(2, 0.0);
  for (const SourceIndex::Place& source : (a.kind == CfgDeps::Aux::Noise ? noiseAt_ : acAt_).of(a.index)) {
    storeAt(first, buf, 3 * source.number + 1);
    storeAt(second, buf, 3 * source.number + 2);
  }
  val_[i] = zero;
  tangents(i, [&](uint32_t) { return one; });
}

}  // namespace vams::be
