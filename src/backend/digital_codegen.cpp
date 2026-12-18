// Machine code for a compiled digital design (runtime/vams_dig.h describes the run time).
//
// Every body (a process, a task, a function) becomes `int32 vd_code_<k>(vd_hot*, Thread*)`:
// a state machine with one block per instruction of the reference simulator's code
// (src/run/digital_sim.h, SOp), entered through a switch on Thread::pc, so a suspended
// process resumes where it stopped with nothing else to restore (its live values are in
// storage and in the thread's own stacks, which the kernel keeps). Jumps, conditional
// jumps and blocking assignments are compiled; the other instructions (timing controls,
// task calls, system tasks, fork, disable, ...) call `vd_step`, the kernel's instruction
// interpreter, which keeps them one implementation with `vamsc --run`.
//
// Expressions of at most 64 bits are compiled on two 64-bit planes per value (base/logic.h:
// a = value, b = unknown), every operator exactly as lv:: computes it: a value with no x or
// z bit costs one test more than two-state code. What is not compiled (wider values, reals,
// function calls and system functions, memories, automatic variables) is evaluated by the
// kernel (`vd_eval`): the reference simulator's ExprEval over the same storage.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <bit>
#include <format>
#include <memory>
#include <string>
#include <unordered_map>

#include "digital_gen.h"
#include "llvm_unit.h"

namespace vams::be {
namespace {

using dig::EOp;
using dig::Expr;

struct Val {
  LLVMValueRef a, b;
};

// Where a LogicVec of at most 64 bits keeps its two planes (base/logic.h: inline words).
size_t planeOffset() {
  static const size_t off = [] {
    LogicVec v(64, 0x0123456789abcdefull);
    const unsigned char* p = reinterpret_cast<const unsigned char*>(&v);
    for (size_t o = 0; o + 8 <= sizeof v; o += 8) {
      uint64_t w;
      std::memcpy(&w, p + o, 8);
      if (w == 0x0123456789abcdefull) return o;
    }
    return size_t(8);
  }();
  return off;
}

// ---- bodies shared by instances ----------------------------------------------------------------------------
// The instances of a module are bound into codes and expressions of their own, identical up to
// the ids they use. Canon writes everything the generator reads of a body (or of an
// expression function) as a key, every id renamed by its first appearance (objects after
// their port aliases), and lists the actual ids in that order. Equal keys: one function
// serves them all, reading the ids it needs (storage slots, object, lvalue, expression and
// scope ids) from a table per body (vd_rel_data at vd_rel_code[code] / vd_rel_expr[expr]).
struct Canon {
  const dig::Kernel& img;
  std::string key;
  std::vector<uint32_t> objs, lvals, exprs, scopes, routines;
  std::unordered_map<uint32_t, uint32_t> objN, lvalN, exprN, scopeN, routineN;
  explicit Canon(const dig::Kernel& k) : img(k) {}

  void u32(uint32_t v) { key.append(reinterpret_cast<const char*>(&v), 4); }
  void u64(uint64_t v) { key.append(reinterpret_cast<const char*>(&v), 8); }
  static bool fresh(std::unordered_map<uint32_t, uint32_t>& m, std::vector<uint32_t>& list, uint32_t id, uint32_t& n) {
    auto [it, isNew] = m.try_emplace(id, static_cast<uint32_t>(list.size()));
    if (isNew) list.push_back(id);
    n = it->second;
    return isNew;
  }
  void dim(uint32_t at) {
    for (uint32_t i = 0; i < 4; ++i) u32(img.extra[at + i]);
  }
  void obj(uint32_t o) {
    o = img.rep(o);
    uint32_t n;
    if (!fresh(objN, objs, o, n)) return u32(n);
    u32(0xFFFF0001u);
    const elab::Decl& d = img.objects[o];
    u32(static_cast<uint32_t>(d.kind) | uint32_t(d.isAuto) << 8 | uint32_t(d.isSigned) << 9 | uint32_t(d.net) << 16);
    u32(d.width);
    u32(d.count);
    u32(static_cast<uint32_t>(d.dims.size()));
    for (const elab::Dim& x : d.dims) u64(static_cast<uint64_t>(x.left)), u64(static_cast<uint64_t>(x.right));
    u32(o < img.objRt.size() && img.objRt[o].slot != kNone32 ? 1 : 0);
  }
  void scope(uint32_t sc) {
    uint32_t n;
    fresh(scopeN, scopes, sc, n);
    u32(n);
  }
  void list(uint32_t at) {   // [n, exprs...]
    uint32_t n = img.extra[at];
    u32(n);
    for (uint32_t i = 0; i < n; ++i) expr(img.extra[at + 1 + i]);
  }
  void expr(uint32_t id) {
    uint32_t n;
    if (!fresh(exprN, exprs, id, n)) return u32(n);
    u32(0xFFFF0002u);
    const Expr& e = img.exprs[id];
    u32(static_cast<uint32_t>(e.op) | uint32_t(e.flags) << 8);
    u32(e.width);
    switch (e.op) {
      case EOp::Const: {
        const LogicVec& c = img.consts[e.a];
        u32(c.width());
        for (uint32_t i = 0; i < c.words(); ++i) u64(c.a()[i]), u64(c.b()[i]);
        break;
      }
      case EOp::RealConst: u64(std::bit_cast<uint64_t>(img.realConsts[e.a])); break;
      case EOp::Read: obj(e.a); break;
      case EOp::ReadElem: obj(e.a), list(e.b); break;
      case EOp::BitSel: expr(e.a), expr(e.b), dim(e.c); break;
      case EOp::PartSel: expr(e.a), u32(e.b); break;
      case EOp::IdxPartSel: expr(e.a), expr(e.b), dim(e.c), u32(img.extra[e.c + 4]); break;
      case EOp::Concat: list(e.a); break;
      case EOp::Repl: u32(e.a), expr(e.b); break;
      case EOp::Neg: case EOp::BitNot: case EOp::LogNot: case EOp::RedAnd: case EOp::RedNand: case EOp::RedOr: case EOp::RedNor:
      case EOp::RedXor: case EOp::RedXnor: case EOp::Resize: case EOp::ToReal: case EOp::ToVec: expr(e.a); break;
      case EOp::Cond: expr(e.a), expr(e.b), expr(e.c); break;
      case EOp::Call: {
        uint32_t r;
        fresh(routineN, routines, e.a, r);
        u32(r);
        list(e.b);
        break;
      }
      case EOp::SysCall: {
        u32(e.a);
        uint32_t k = img.extra[e.b];
        u32(k);
        for (uint32_t i = 0; i < k; ++i) expr(img.extra[e.b + 1 + i]);
        break;
      }
      case EOp::Scope: scope(e.a); break;
      case EOp::Empty: break;
      default: expr(e.a), expr(e.b), u32(e.c); break;   // the binary operators (c: signed, real, Pow's exponent)
    }
  }
  void lval(uint32_t id) {
    uint32_t n;
    if (!fresh(lvalN, lvals, id, n)) return u32(n);
    u32(0xFFFF0003u);
    const dig::LVal& l = img.lvals[id];
    u32(static_cast<uint32_t>(l.op) | uint32_t(l.isReal) << 8);
    u32(l.width);
    if (l.op == dig::LOp::Concat) {
      uint32_t k = img.extra[l.a];
      u32(k);
      for (uint32_t i = 0; i < k; ++i) lval(img.extra[l.a + 1 + i]);
      return;
    }
    if (l.obj == kNone32) u32(0xFFFF0004u);
    else obj(l.obj);
    if (l.index == kNone32) u32(0xFFFF0005u);
    else list(l.index);
    switch (l.op) {
      case dig::LOp::Bit: expr(l.a); break;
      case dig::LOp::Part: u32(l.a); break;
      case dig::LOp::IdxPart: expr(l.a), u32(l.b); break;
      default: break;
    }
  }
  void code(uint32_t k) {
    const dig::Code& c = img.codes[k];
    u32(0xFFFF0006u);
    u32(static_cast<uint32_t>(c.ins.size()));
    for (const dig::Instr& in : c.ins) {
      u32(static_cast<uint32_t>(in.op) | uint32_t(in.flags) << 8);
      scope(in.scope);
      switch (in.op) {
        case dig::SOp::Assign: lval(in.a), expr(in.b); break;
        case dig::SOp::AssignNB:
          if (in.c != kNone32) u32(1);   // a timing control: the kernel's
          else u32(0), lval(in.a), expr(in.b);
          break;
        case dig::SOp::Jump: u32(in.a); break;
        case dig::SOp::JumpIfNot: u32(in.a), expr(in.b); break;
        case dig::SOp::Delay: expr(in.b); break;
        case dig::SOp::Case: {
          expr(in.a);
          uint32_t m = img.extra[in.b];
          u32(m);
          for (uint32_t i = 0; i < m; i += 2) expr(img.extra[in.b + 1 + i]), u32(img.extra[in.b + 2 + i]);
          u32(in.c);
          break;
        }
        default: break;   // the kernel takes it (vd_step reads the thread's own code)
      }
    }
  }
  // The ids a shared function reads, in table order: slots, objects, lvalues, expressions, scopes.
  void table(std::vector<uint32_t>& out) const {
    for (uint32_t o : objs) out.push_back(o < img.objRt.size() ? img.objRt[o].slot : kNone32);
    for (uint32_t o : objs) out.push_back(o);
    for (uint32_t l : lvals) out.push_back(l);
    for (uint32_t e : exprs) out.push_back(e);
    for (uint32_t sc : scopes) out.push_back(sc);
  }
};

struct Gen {
  Unit& x;
  const dig::Kernel& img;   // the bound design: its expressions, instructions, storage slots
  LLVMValueRef h = nullptr, th = nullptr;   // the current function's parameters
  LLVMValueRef fn = nullptr;
  std::vector<int8_t> ok;   // per expression: compiled natively (1), not (0), unknown (-1)
  LLVMTypeRef fromRealTy, timeTy, realtimeTy, delayTy, delayRealTy, nbaBitsTy, nbaRealTy;
  LLVMValueRef fromRealFn, timeFn, realtimeFn, delayFn, delayRealFn, nbaBitsFn, nbaRealFn;
  LLVMTypeRef stepTy, doneTy, evalTy, evalRealTy, condTy, assignBitsTy, assignRealTy, assignExprTy, changedTy, overridesTy, caseTy;
  LLVMValueRef stepFn, doneFn, evalFn, evalRealFn, condFn, assignBitsFn, assignRealFn, assignExprFn, changedFn, overridesFn, caseFn;
  uint32_t steppedOps[32] = {};
  uint32_t compiledCodes = 0, compiledInstrs = 0, steppedInstrs = 0, compiledExprs = 0, evaluatedExprs = 0;

  Gen(Unit& u, const dig::Kernel& k) : x(u), img(k), ok(k.exprs.size(), -1) {
    auto decl = [&](const char* name, LLVMTypeRef ret, std::initializer_list<LLVMTypeRef> params, LLVMTypeRef& ty) {
      std::vector<LLVMTypeRef> p(params);
      ty = LLVMFunctionType(ret, p.data(), static_cast<unsigned>(p.size()), 0);
      LLVMValueRef f = LLVMAddFunction(x.mod, name, ty);
      x.attr(f, LLVMAttributeFunctionIndex, "nounwind");
      return f;
    };
    stepFn = decl("vd_step", x.i32, {x.ptr, x.ptr}, stepTy);
    doneFn = decl("vd_done", x.voidTy, {x.ptr, x.ptr}, doneTy);
    evalFn = decl("vd_eval", x.voidTy, {x.ptr, x.i32, x.ptr}, evalTy);
    evalRealFn = decl("vd_eval_real", x.f64, {x.ptr, x.i32}, evalRealTy);
    condFn = decl("vd_cond", x.i32, {x.ptr, x.i32}, condTy);
    assignBitsFn = decl("vd_assign_bits", x.voidTy, {x.ptr, x.i32, x.i64, x.i64, x.i32}, assignBitsTy);
    assignRealFn = decl("vd_assign_real", x.voidTy, {x.ptr, x.i32, x.f64}, assignRealTy);
    assignExprFn = decl("vd_assign_expr", x.voidTy, {x.ptr, x.i32, x.i32}, assignExprTy);
    changedFn = decl("vd_changed", x.voidTy, {x.ptr, x.i32}, changedTy);
    overridesFn = decl("vd_overrides", x.i32, {x.ptr}, overridesTy);
    caseFn = decl("vd_case_match", x.i32, {x.i64, x.i64, x.i64, x.i64, x.i32}, caseTy);
    fromRealFn = decl("vd_from_real", x.voidTy, {x.f64, x.i32, x.ptr}, fromRealTy);
    timeFn = decl("vd_time", x.i64, {x.ptr}, timeTy);
    realtimeFn = decl("vd_realtime", x.f64, {x.ptr}, realtimeTy);
    delayFn = decl("vd_delay", x.voidTy, {x.ptr, x.ptr, x.i64, x.i64, x.i32, x.i32, x.i32, x.i32}, delayTy);
    delayRealFn = decl("vd_delay_real", x.voidTy, {x.ptr, x.ptr, x.f64, x.i32, x.i32}, delayRealTy);
    nbaBitsFn = decl("vd_nba_bits", x.voidTy, {x.ptr, x.i32, x.i64, x.i64, x.i32, x.i32}, nbaBitsTy);
    nbaRealFn = decl("vd_nba_real", x.voidTy, {x.ptr, x.i32, x.f64}, nbaRealTy);
  }

  LLVMBuilderRef B() const { return x.b; }
  LLVMValueRef c64(uint64_t v) const { return LLVMConstInt(x.i64, v, 0); }
  static uint64_t maskOf(uint32_t w) { return w >= 64 ? ~uint64_t(0) : (uint64_t(1) << w) - 1; }
  LLVMValueRef at(LLVMValueRef base, size_t off) const {
    LLVMValueRef idx = c64(off);
    return LLVMBuildGEP2(B(), x.i8, base, &idx, 1, "");
  }
  LLVMValueRef hotField(size_t off) const { return at(h, off); }
  LLVMBasicBlockRef block(const char* name) const { return LLVMAppendBasicBlockInContext(x.c, fn, name); }

  uint32_t rep(uint32_t obj) const { return img.rep(obj); }

  // A function shared by several bodies: ids come from its table (Canon::table), else constants.
  const Canon* rel = nullptr;
  LLVMValueRef tab = nullptr;
  LLVMValueRef relLoad(uint32_t index) {
    LLVMValueRef idx = c64(index);
    return LLVMBuildLoad2(B(), x.i32, LLVMBuildGEP2(B(), x.i32, tab, &idx, 1, ""), "");
  }
  LLVMValueRef idOf(const std::unordered_map<uint32_t, uint32_t>& m, size_t base, uint32_t id) {
    if (!rel) return x.ci32(id);
    auto it = m.find(id);
    if (it == m.end()) {
      std::fprintf(stderr, "vamsc: internal error: digital codegen: an id outside the shared body's table\n");
      std::abort();
    }
    return relLoad(static_cast<uint32_t>(base + it->second));
  }
  LLVMValueRef objId(uint32_t o) { return idOf(rel ? rel->objN : noIds, rel ? rel->objs.size() : 0, o); }
  LLVMValueRef lvalId(uint32_t l) { return idOf(rel ? rel->lvalN : noIds, rel ? 2 * rel->objs.size() : 0, l); }
  LLVMValueRef exprId(uint32_t e) { return idOf(rel ? rel->exprN : noIds, rel ? 2 * rel->objs.size() + rel->lvals.size() : 0, e); }
  LLVMValueRef scopeId(uint32_t sc) {
    return idOf(rel ? rel->scopeN : noIds, rel ? 2 * rel->objs.size() + rel->lvals.size() + rel->exprs.size() : 0, sc);
  }
  // The byte offset of an object's first cell (sizeof(LogicVec) or 8 per slot) plus `extra`.
  LLVMValueRef slotBytes(uint32_t o, size_t cell, size_t extra) {
    if (!rel) return c64(size_t(img.objRt[o].slot) * cell + extra);
    LLVMValueRef sl = LLVMBuildZExt(B(), idOf(rel->objN, 0, o), x.i64, "");
    return LLVMBuildAdd(B(), LLVMBuildMul(B(), sl, c64(cell), ""), c64(extra), "");
  }
  LLVMValueRef cellAt(LLVMValueRef base, uint32_t o, size_t cell, size_t extra) {
    LLVMValueRef off = slotBytes(o, cell, extra);
    return LLVMBuildGEP2(B(), x.i8, base, &off, 1, "");
  }
  std::unordered_map<uint32_t, uint32_t> noIds;

  // ---- which expressions are compiled ----
  bool narrow(uint32_t id) const {
    const Expr& e = img.exprs[id];
    return !e.isReal() && e.width >= 1 && e.width <= 64;
  }
  bool compiled(uint32_t id) {
    if (ok[id] >= 0) return ok[id];
    ok[id] = 0;
    bool r = decide(id);
    ok[id] = r;
    return r;
  }
  bool decide(uint32_t id) {
    const Expr& e = img.exprs[id];
    if (!narrow(id)) return false;
    auto same = [&](uint32_t c) { return compiled(c) && img.exprs[c].width == e.width; };
    switch (e.op) {
      case EOp::Const: return img.consts[e.a].width() == e.width;
      case EOp::Read: {
        uint32_t o = rep(e.a);
        const elab::Decl& d = img.objects[o];
        return !d.isAuto && d.kind != elab::ObjKind::Real && img.objRt[o].slot != kNone32 && d.width == e.width;
      }
      case EOp::Resize: return compiled(e.a);
      case EOp::BitNot:
      case EOp::Neg: return same(e.a);
      case EOp::Add:
      case EOp::Sub:
      case EOp::Mul:
      case EOp::BitAnd:
      case EOp::BitOr:
      case EOp::BitXor:
      case EOp::BitXnor: return same(e.a) && same(e.b);
      case EOp::Lt:
      case EOp::Le:
      case EOp::Gt:
      case EOp::Ge:
      case EOp::Eq:
      case EOp::Ne:
      case EOp::CaseEq:
      case EOp::CaseNe:
        if (e.c == 2) return e.width == 1 && e.op != EOp::CaseEq && e.op != EOp::CaseNe && realCompiled(e.a) && realCompiled(e.b);
        return e.width == 1 && compiled(e.a) && compiled(e.b) && img.exprs[e.a].width == img.exprs[e.b].width;
      case EOp::LogNot: return e.width == 1 && condCompiled(e.a);
      case EOp::RedAnd:
      case EOp::RedNand:
      case EOp::RedOr:
      case EOp::RedNor:
      case EOp::RedXor:
      case EOp::RedXnor: return e.width == 1 && compiled(e.a);
      case EOp::LogAnd:
      case EOp::LogOr: return e.width == 1 && condCompiled(e.a) && condCompiled(e.b);
      case EOp::Cond: return condCompiled(e.a) && same(e.b) && same(e.c);
      case EOp::ReadElem: {
        uint32_t o = rep(e.a);
        const elab::Decl& d = img.objects[o];
        if (d.isAuto || d.kind == elab::ObjKind::Real || img.objRt[o].slot == kNone32 || d.width != e.width) return false;
        uint32_t n = img.extra[e.b];
        if (n != d.dims.size()) return false;
        for (uint32_t k = 0; k < n; ++k)
          if (!indexCompiled(img.extra[e.b + 1 + k])) return false;
        return true;
      }
      case EOp::IdxPartSel: return compiled(e.a) && indexCompiled(e.b);
      case EOp::ToVec: return realCompiled(e.a);
      case EOp::SysCall: {
        auto sys = static_cast<dig::Sys>(e.a);
        uint32_t n = img.extra[e.b];
        if (sys == dig::Sys::Time) return e.width == 64 && !e.isSigned();
        if (sys == dig::Sys::Stime) return e.width == 32 && !e.isSigned();
        if ((sys == dig::Sys::Signed || sys == dig::Sys::Unsigned) && n == 1) {
          uint32_t a = img.extra[e.b + 1];
          return img.exprs[a].op != EOp::Empty && compiled(a);
        }
        return false;
      }
      case EOp::Shl:
      case EOp::Shr:
      case EOp::AShl:
      case EOp::AShr: return same(e.a) && compiled(e.b);
      case EOp::PartSel: return compiled(e.a);
      case EOp::BitSel: {
        if (e.width != 1 || !compiled(e.a) || !compiled(e.b)) return false;
        const Expr& i = img.exprs[e.b];
        return i.isSigned() || i.width < 64;
      }
      case EOp::Concat: {
        uint32_t n = img.extra[e.a], total = 0;
        for (uint32_t k = 0; k < n; ++k) {
          uint32_t p = img.extra[e.a + 1 + k];
          if (!compiled(p)) return false;
          total += img.exprs[p].width;
        }
        return total == e.width;
      }
      case EOp::Repl: return compiled(e.b) && uint64_t(img.exprs[e.b].width) * e.a == e.width;
      default: return false;
    }
  }

  // An index (evalInt / evalIndex): a compiled vector whose value fits a signed 64-bit integer.
  bool indexCompiled(uint32_t id) {
    if (!narrow(id) || !compiled(id)) return false;
    const Expr& i = img.exprs[id];
    return i.isSigned() || i.width < 64;
  }
  // A condition (evalCond): a compiled vector or real.
  bool condCompiled(uint32_t id) { return img.exprs[id].isReal() ? realCompiled(id) : compiled(id); }
  std::vector<int8_t> rok;
  bool realCompiled(uint32_t id) {
    if (rok.empty()) rok.assign(img.exprs.size(), -1);
    if (rok[id] >= 0) return rok[id];
    rok[id] = 0;
    const Expr& e = img.exprs[id];
    bool r = false;
    if (e.isReal()) switch (e.op) {
        case EOp::RealConst: r = true; break;
        case EOp::Read: {
          uint32_t o = rep(e.a);
          const elab::Decl& d = img.objects[o];
          r = !d.isAuto && d.kind == elab::ObjKind::Real && img.objRt[o].slot != kNone32;
          break;
        }
        case EOp::ToReal: r = narrow(e.a) && compiled(e.a); break;
        case EOp::Neg: r = realCompiled(e.a); break;
        case EOp::Add:
        case EOp::Sub:
        case EOp::Mul:
        case EOp::Div: r = realCompiled(e.a) && realCompiled(e.b); break;
        case EOp::Cond: r = condCompiled(e.a) && realCompiled(e.b) && realCompiled(e.c); break;
        case EOp::SysCall: r = static_cast<dig::Sys>(e.a) == dig::Sys::Realtime; break;
        default: break;
      }
    rok[id] = r;
    return r;
  }

  // ---- values ----
  Val load(uint32_t obj) {
    LLVMValueRef vals = LLVMBuildLoad2(B(), x.ptr, hotField(offsetof(dig::vd_hot, vals)), "vals");
    LLVMValueRef cell = cellAt(vals, obj, sizeof(LogicVec), planeOffset());
    return Val{LLVMBuildLoad2(B(), x.i64, cell, "a"), LLVMBuildLoad2(B(), x.i64, at(cell, 8), "b")};
  }
  LLVMValueRef sext(LLVMValueRef v, uint32_t w) {
    if (w >= 64) return v;
    LLVMValueRef s = c64(64 - w);
    return LLVMBuildAShr(B(), LLVMBuildShl(B(), v, s, ""), s, "");
  }
  LLVMValueRef sel(LLVMValueRef c, LLVMValueRef t, LLVMValueRef f) { return LLVMBuildSelect(B(), c, t, f, ""); }
  LLVMValueRef ne0(LLVMValueRef v) { return LLVMBuildICmp(B(), LLVMIntNE, v, c64(0), ""); }
  LLVMValueRef eq0(LLVMValueRef v) { return LLVMBuildICmp(B(), LLVMIntEQ, v, c64(0), ""); }
  LLVMValueRef And(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildAnd(B(), p, q, ""); }
  LLVMValueRef Or(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildOr(B(), p, q, ""); }
  LLVMValueRef Xor(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildXor(B(), p, q, ""); }
  LLVMValueRef Not(LLVMValueRef p) { return LLVMBuildNot(B(), p, ""); }
  LLVMValueRef zext(LLVMValueRef i1v) { return LLVMBuildZExt(B(), i1v, x.i64, ""); }

  // A one-bit result from (is one, is zero); neither: x.
  Val bit3(LLVMValueRef one, LLVMValueRef zero) {
    LLVMValueRef nz = LLVMBuildNot(B(), zero, "");
    LLVMValueRef unk = LLVMBuildAnd(B(), nz, LLVMBuildNot(B(), one, ""), "");
    return Val{zext(nz), zext(unk)};
  }
  // lv::truth (redOr): one when a bit is a known 1, zero when every bit is a known 0.
  void truth(Val v, LLVMValueRef& one, LLVMValueRef& zero) {
    one = ne0(And(v.a, Not(v.b)));
    zero = eq0(Or(v.a, v.b));
  }
  // The truth of a vector or real operand (ExprEval::evalCond): (is one, is zero).
  void truthOf(uint32_t id, LLVMValueRef& one, LLVMValueRef& zero) {
    if (img.exprs[id].isReal()) {
      one = LLVMBuildFCmp(B(), LLVMRealUNE, rex(id), LLVMConstReal(x.f64, 0.0), "");
      zero = Not(one);
      return;
    }
    truth(ex(id), one, zero);
  }
  // lv::toReal of a value of width w.
  LLVMValueRef toReal(Val v, uint32_t w, bool sgn) {
    LLVMValueRef known = And(v.a, Not(v.b));
    if (!sgn) return LLVMBuildUIToFP(B(), known, x.f64, "");
    LLVMValueRef neg = ne0(And(known, c64(uint64_t(1) << (w - 1))));
    LLVMValueRef mag = sel(neg, And(LLVMBuildNeg(B(), known, ""), c64(maskOf(w))), known);
    LLVMValueRef r = LLVMBuildUIToFP(B(), mag, x.f64, "");
    return sel(neg, LLVMBuildFNeg(B(), r, ""), r);
  }
  // lv::select(v, off, w) of a value of width wb: bits outside it are x.
  Val select(Val v, LLVMValueRef off, uint32_t w, uint32_t wb) {
    LLVMValueRef m = c64(maskOf(w));
    auto dynMask = [&](LLVMValueRef n) {   // the n low bits, n in [0, 64]
      LLVMValueRef big = LLVMBuildICmp(B(), LLVMIntUGE, n, c64(64), "");
      LLVMValueRef sh = LLVMBuildShl(B(), c64(1), sel(big, c64(0), n), "");
      return sel(big, c64(~uint64_t(0)), LLVMBuildSub(B(), sh, c64(1), ""));
    };
    auto clamp = [&](LLVMValueRef n) {   // into [0, 64]
      LLVMValueRef lo = sel(LLVMBuildICmp(B(), LLVMIntSLT, n, c64(0), ""), c64(0), n);
      return sel(LLVMBuildICmp(B(), LLVMIntSGT, lo, c64(64), ""), c64(64), lo);
    };
    LLVMValueRef neg = LLVMBuildICmp(B(), LLVMIntSLT, off, c64(0), "");
    LLVMValueRef negOff = LLVMBuildNeg(B(), off, "");
    LLVMValueRef hiIn = clamp(LLVMBuildSub(B(), c64(wb), off, ""));   // result bits below wb - off come from v ...
    LLVMValueRef loOut = clamp(negOff);                                // ... and not those below -off
    LLVMValueRef inside = And(And(dynMask(hiIn), Not(dynMask(loOut))), m);
    auto shift = [&](LLVMValueRef p) {
      LLVMValueRef right = sel(LLVMBuildICmp(B(), LLVMIntUGE, off, c64(64), ""), c64(0), LLVMBuildLShr(B(), p, And(off, c64(63)), ""));
      LLVMValueRef left = sel(LLVMBuildICmp(B(), LLVMIntUGE, negOff, c64(64), ""), c64(0), LLVMBuildShl(B(), p, And(negOff, c64(63)), ""));
      return sel(neg, left, right);
    };
    LLVMValueRef outside = And(Not(inside), m);
    return Val{Or(And(shift(v.a), inside), outside), Or(And(shift(v.b), inside), outside)};
  }
  // An index as ExprEval::evalInt reads it: its value, and whether it is known.
  LLVMValueRef index(uint32_t id, LLVMValueRef& known) {
    Val v = ex(id);
    known = eq0(v.b);
    const Expr& e = img.exprs[id];
    return e.isSigned() ? sext(v.a, e.width) : v.a;
  }
  LLVMValueRef alloca2() {   // two words in the entry block
    LLVMBasicBlockRef entry = LLVMGetEntryBasicBlock(fn);
    LLVMBuilderRef eb = LLVMCreateBuilderInContext(x.c);
    LLVMValueRef first = LLVMGetFirstInstruction(entry);
    if (first) LLVMPositionBuilderBefore(eb, first);
    else LLVMPositionBuilderAtEnd(eb, entry);
    LLVMValueRef buf = LLVMBuildAlloca(eb, LLVMArrayType2(x.i64, 2), "planes");
    LLVMDisposeBuilder(eb);
    return buf;
  }
  Val allX(uint32_t w) { return Val{c64(maskOf(w)), c64(maskOf(w))}; }
  Val arith(LLVMValueRef unk, LLVMValueRef r, uint32_t w) {
    LLVMValueRef m = c64(maskOf(w));
    return Val{sel(unk, m, And(r, m)), sel(unk, m, c64(0))};
  }

  Val ex(uint32_t id) {
    if (!compiled(id)) return fallback(id);
    const Expr& e = img.exprs[id];
    uint32_t w = e.width;
    LLVMValueRef m = c64(maskOf(w));
    switch (e.op) {
      case EOp::Const: {
        const LogicVec& c = img.consts[e.a];
        return Val{c64(c.a()[0]), c64(c.b()[0])};
      }
      case EOp::Read: return load(rep(e.a));
      case EOp::Resize: {
        Val v = ex(e.a);
        uint32_t wo = img.exprs[e.a].width;
        if (w <= wo) return Val{And(v.a, m), And(v.b, m)};
        if (e.isSigned()) return Val{And(sext(v.a, wo), m), And(sext(v.b, wo), m)};
        return v;
      }
      case EOp::BitNot: {
        Val v = ex(e.a);
        return Val{And(Or(Not(v.a), v.b), m), v.b};
      }
      case EOp::BitAnd:
      case EOp::BitOr: {
        Val p = ex(e.a), q = ex(e.b);
        LLVMValueRef p1 = And(p.a, Not(p.b)), q1 = And(q.a, Not(q.b));
        LLVMValueRef p0 = And(Not(p.a), Not(p.b)), q0 = And(Not(q.a), Not(q.b));
        LLVMValueRef one = e.op == EOp::BitAnd ? And(p1, q1) : Or(p1, q1);
        LLVMValueRef zero = e.op == EOp::BitAnd ? Or(p0, q0) : And(p0, q0);
        LLVMValueRef unk = And(Not(Or(one, zero)), m);
        return Val{And(Or(one, unk), m), unk};
      }
      case EOp::BitXor:
      case EOp::BitXnor: {
        Val p = ex(e.a), q = ex(e.b);
        LLVMValueRef unk = Or(p.b, q.b);
        LLVMValueRef v = Xor(p.a, q.a);
        if (e.op == EOp::BitXnor) v = Not(v);
        return Val{And(Or(v, unk), m), unk};
      }
      case EOp::Neg: {
        Val v = ex(e.a);
        return arith(ne0(v.b), LLVMBuildNeg(B(), v.a, ""), w);
      }
      case EOp::Add:
      case EOp::Sub:
      case EOp::Mul: {
        Val p = ex(e.a), q = ex(e.b);
        LLVMValueRef r = e.op == EOp::Add ? LLVMBuildAdd(B(), p.a, q.a, "") : e.op == EOp::Sub ? LLVMBuildSub(B(), p.a, q.a, "") : LLVMBuildMul(B(), p.a, q.a, "");
        return arith(ne0(Or(p.b, q.b)), r, w);
      }
      case EOp::Lt:
      case EOp::Le:
      case EOp::Gt:
      case EOp::Ge: {
        if (e.c == 2) {
          LLVMValueRef p = rex(e.a), q = rex(e.b);
          LLVMRealPredicate pred = e.op == EOp::Lt ? LLVMRealOLT : e.op == EOp::Le ? LLVMRealOLE : e.op == EOp::Gt ? LLVMRealOGT : LLVMRealOGE;
          return Val{zext(LLVMBuildFCmp(B(), pred, p, q, "")), c64(0)};
        }
        Val p = ex(e.a), q = ex(e.b);
        uint32_t wo = img.exprs[e.a].width;
        bool sgn = e.c == 1;
        LLVMValueRef pa = sgn ? sext(p.a, wo) : p.a, qa = sgn ? sext(q.a, wo) : q.a;
        LLVMIntPredicate pred = e.op == EOp::Lt ? (sgn ? LLVMIntSLT : LLVMIntULT) : e.op == EOp::Le ? (sgn ? LLVMIntSLE : LLVMIntULE)
                                : e.op == EOp::Gt                   ? (sgn ? LLVMIntSGT : LLVMIntUGT)
                                                                    : (sgn ? LLVMIntSGE : LLVMIntUGE);
        LLVMValueRef r = zext(LLVMBuildICmp(B(), pred, pa, qa, ""));
        LLVMValueRef unk = ne0(Or(p.b, q.b));
        return Val{sel(unk, c64(1), r), sel(unk, c64(1), c64(0))};
      }
      case EOp::Eq:
      case EOp::Ne: {
        if (e.c == 2) {
          LLVMValueRef r = LLVMBuildFCmp(B(), e.op == EOp::Eq ? LLVMRealOEQ : LLVMRealUNE, rex(e.a), rex(e.b), "");
          return Val{zext(r), c64(0)};
        }
        Val p = ex(e.a), q = ex(e.b);
        LLVMValueRef unk = Or(p.b, q.b);
        LLVMValueRef differ = ne0(And(Xor(p.a, q.a), Not(unk)));
        LLVMValueRef anyUnk = ne0(unk);
        // eq: 0 when two known bits differ, else x when a bit is unknown, else 1.
        LLVMValueRef isX = And(Not(differ), anyUnk);
        LLVMValueRef eqOne = And(Not(differ), Not(anyUnk));
        LLVMValueRef one = e.op == EOp::Eq ? eqOne : differ;
        LLVMValueRef zero = e.op == EOp::Eq ? differ : eqOne;
        (void)isX;
        return bit3(one, zero);
      }
      case EOp::CaseEq:
      case EOp::CaseNe: {
        Val p = ex(e.a), q = ex(e.b);
        LLVMValueRef same = And(LLVMBuildICmp(B(), LLVMIntEQ, p.a, q.a, ""), LLVMBuildICmp(B(), LLVMIntEQ, p.b, q.b, ""));
        if (e.op == EOp::CaseNe) same = Not(same);
        return Val{zext(same), c64(0)};
      }
      case EOp::LogNot: {
        LLVMValueRef one, zero;
        truthOf(e.a, one, zero);
        return bit3(zero, one);
      }
      case EOp::LogAnd:
      case EOp::LogOr: {
        LLVMValueRef p1, p0, q1, q0;
        truthOf(e.a, p1, p0);
        truthOf(e.b, q1, q0);
        if (e.op == EOp::LogAnd) return bit3(And(p1, q1), Or(p0, q0));
        return bit3(Or(p1, q1), And(p0, q0));
      }
      case EOp::RedAnd:
      case EOp::RedNand:
      case EOp::RedOr:
      case EOp::RedNor:
      case EOp::RedXor:
      case EOp::RedXnor: {
        Val v = ex(e.a);
        uint64_t mo = maskOf(img.exprs[e.a].width);
        LLVMValueRef one, zero;
        if (e.op == EOp::RedAnd || e.op == EOp::RedNand) {
          zero = ne0(And(And(Not(v.a), Not(v.b)), c64(mo)));
          one = And(Not(zero), eq0(v.b));
        } else if (e.op == EOp::RedOr || e.op == EOp::RedNor) {
          truth(v, one, zero);
        } else {
          LLVMValueRef known = eq0(v.b);
          LLVMTypeRef ty = x.i64;
          LLVMValueRef ctpop = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID("llvm.ctpop", 10), &ty, 1);
          LLVMValueRef args[] = {v.a};
          LLVMValueRef pop = LLVMBuildCall2(B(), LLVMFunctionType(x.i64, &ty, 1, 0), ctpop, args, 1, "");
          LLVMValueRef odd = ne0(And(pop, c64(1)));
          one = And(known, odd);
          zero = And(known, Not(odd));
        }
        bool inv = e.op == EOp::RedNand || e.op == EOp::RedNor || e.op == EOp::RedXnor;
        return inv ? bit3(zero, one) : bit3(one, zero);
      }
      case EOp::Cond: {
        LLVMValueRef c1, c0;
        truthOf(e.a, c1, c0);
        Val t = ex(e.b), f = ex(e.c);
        LLVMValueRef unk = And(Or(Or(t.b, f.b), Xor(t.a, f.a)), m);
        Val merged{Or(t.a, unk), unk};
        return Val{sel(c1, t.a, sel(c0, f.a, merged.a)), sel(c1, t.b, sel(c0, f.b, merged.b))};
      }
      case EOp::Shl:
      case EOp::AShl:
      case EOp::Shr:
      case EOp::AShr: {
        Val v = ex(e.a), n = ex(e.b);
        LLVMValueRef unk = ne0(n.b);
        LLVMValueRef big = LLVMBuildICmp(B(), LLVMIntUGE, n.a, c64(w), "");
        LLVMValueRef amt = sel(LLVMBuildICmp(B(), LLVMIntUGT, n.a, c64(63), ""), c64(63), n.a);
        Val r;
        if (e.op == EOp::Shl || e.op == EOp::AShl) {
          r = Val{sel(big, c64(0), And(LLVMBuildShl(B(), v.a, amt, ""), m)), sel(big, c64(0), And(LLVMBuildShl(B(), v.b, amt, ""), m))};
        } else if (e.op == EOp::AShr && e.isSigned()) {
          r = Val{And(LLVMBuildAShr(B(), sext(v.a, w), amt, ""), m), And(LLVMBuildAShr(B(), sext(v.b, w), amt, ""), m)};
        } else {
          r = Val{sel(big, c64(0), LLVMBuildLShr(B(), v.a, amt, "")), sel(big, c64(0), LLVMBuildLShr(B(), v.b, amt, ""))};
        }
        return Val{sel(unk, m, r.a), sel(unk, m, r.b)};
      }
      case EOp::PartSel: {
        Val v = ex(e.a);
        int64_t lo = static_cast<int32_t>(e.b);
        uint32_t wb = img.exprs[e.a].width;
        if (lo >= 0 && lo + int64_t(w) <= int64_t(wb)) {
          LLVMValueRef s = c64(static_cast<uint64_t>(lo));
          return Val{And(LLVMBuildLShr(B(), v.a, s, ""), m), And(LLVMBuildLShr(B(), v.b, s, ""), m)};
        }
        return select(v, c64(static_cast<uint64_t>(lo)), w, wb);
      }
      case EOp::IdxPartSel: {
        Val v = ex(e.a);
        LLVMValueRef known;
        LLVMValueRef i = index(e.b, known);
        elab::Dim d = elab::dimAt(img.extra, e.c);
        bool down = img.extra[e.c + 4] != 0;
        LLVMValueRef low = down ? LLVMBuildSub(B(), i, c64(w - 1), "") : i;
        LLVMValueRef off = d.left >= d.right ? LLVMBuildSub(B(), low, c64(static_cast<uint64_t>(d.right)), "")
                                             : LLVMBuildSub(B(), c64(static_cast<uint64_t>(d.right)), LLVMBuildAdd(B(), low, c64(w - 1), ""), "");
        Val r = select(v, off, w, img.exprs[e.a].width);
        return Val{sel(known, r.a, m), sel(known, r.b, m)};
      }
      case EOp::ReadElem: {
        uint32_t o = rep(e.a);
        const elab::Decl& d = img.objects[o];
        uint32_t n = img.extra[e.b];
        LLVMValueRef elem = c64(0), good = LLVMConstInt(x.i1, 1, 0);
        for (uint32_t k = 0; k < n; ++k) {
          LLVMValueRef known;
          LLVMValueRef i = index(img.extra[e.b + 1 + k], known);
          const elab::Dim& dim = d.dims[k];
          int64_t lo = std::min(dim.left, dim.right), hi = std::max(dim.left, dim.right);
          LLVMValueRef in = And(LLVMBuildICmp(B(), LLVMIntSGE, i, c64(static_cast<uint64_t>(lo)), ""), LLVMBuildICmp(B(), LLVMIntSLE, i, c64(static_cast<uint64_t>(hi)), ""));
          good = And(good, And(known, in));
          // Elements in declaration order: the left bound first (ExprEval::elemIndex).
          LLVMValueRef pos = dim.left >= dim.right ? LLVMBuildSub(B(), c64(static_cast<uint64_t>(dim.left)), i, "") : LLVMBuildSub(B(), i, c64(static_cast<uint64_t>(dim.left)), "");
          elem = LLVMBuildAdd(B(), LLVMBuildMul(B(), elem, c64(dim.size()), ""), pos, "");
        }
        elem = sel(good, elem, c64(0));
        LLVMValueRef vals = LLVMBuildLoad2(B(), x.ptr, hotField(offsetof(dig::vd_hot, vals)), "vals");
        LLVMValueRef base = cellAt(vals, o, sizeof(LogicVec), planeOffset());
        LLVMValueRef byte = LLVMBuildMul(B(), elem, c64(sizeof(LogicVec)), "");
        LLVMValueRef cell = LLVMBuildGEP2(B(), x.i8, base, &byte, 1, "");
        LLVMValueRef ca = LLVMBuildLoad2(B(), x.i64, cell, ""), cb = LLVMBuildLoad2(B(), x.i64, at(cell, 8), "");
        return Val{sel(good, ca, m), sel(good, cb, m)};
      }
      case EOp::ToVec: {
        LLVMValueRef r = rex(e.a);
        LLVMValueRef buf = alloca2();
        LLVMValueRef args[] = {r, x.ci32(w), buf};
        LLVMBuildCall2(B(), fromRealTy, fromRealFn, args, 3, "");
        return Val{LLVMBuildLoad2(B(), x.i64, buf, ""), LLVMBuildLoad2(B(), x.i64, at(buf, 8), "")};
      }
      case EOp::SysCall: {
        auto sys = static_cast<dig::Sys>(e.a);
        if (sys == dig::Sys::Time || sys == dig::Sys::Stime) {
          LLVMValueRef args[] = {h};
          LLVMValueRef t = LLVMBuildCall2(B(), timeTy, timeFn, args, 1, "");
          return Val{And(t, m), c64(0)};
        }
        // $signed / $unsigned: the operand's bits, sized as the call (ExprEval::evalVec).
        uint32_t a = img.extra[e.b + 1];
        Val v = ex(a);
        uint32_t wo = img.exprs[a].width;
        if (w <= wo) return Val{And(v.a, m), And(v.b, m)};
        if (e.isSigned()) return Val{And(sext(v.a, wo), m), And(sext(v.b, wo), m)};
        return v;
      }
      case EOp::BitSel: {
        Val v = ex(e.a), i = ex(e.b);
        const Expr& ie = img.exprs[e.b];
        elab::Dim d = elab::dimAt(img.extra, e.c);
        LLVMValueRef idx = ie.isSigned() ? sext(i.a, ie.width) : i.a;
        int64_t lo = std::min(d.left, d.right), hi = std::max(d.left, d.right);
        LLVMValueRef inRange = And(LLVMBuildICmp(B(), LLVMIntSGE, idx, c64(static_cast<uint64_t>(lo)), ""), LLVMBuildICmp(B(), LLVMIntSLE, idx, c64(static_cast<uint64_t>(hi)), ""));
        LLVMValueRef off = d.left >= d.right ? LLVMBuildSub(B(), idx, c64(static_cast<uint64_t>(d.right)), "") : LLVMBuildSub(B(), c64(static_cast<uint64_t>(d.right)), idx, "");
        LLVMValueRef safe = sel(inRange, And(off, c64(63)), c64(0));
        LLVMValueRef bitA = And(LLVMBuildLShr(B(), v.a, safe, ""), c64(1)), bitB = And(LLVMBuildLShr(B(), v.b, safe, ""), c64(1));
        LLVMValueRef good = And(inRange, eq0(i.b));
        return Val{sel(good, bitA, c64(1)), sel(good, bitB, c64(1))};
      }
      case EOp::Concat: {
        LLVMValueRef a = c64(0), b = c64(0);
        uint32_t n = img.extra[e.a];
        for (uint32_t k = 0; k < n; ++k) {
          uint32_t p = img.extra[e.a + 1 + k];
          uint32_t wp = img.exprs[p].width;
          Val v = ex(p);
          if (k) {
            a = LLVMBuildShl(B(), a, c64(wp), "");
            b = LLVMBuildShl(B(), b, c64(wp), "");
          }
          a = Or(a, v.a);
          b = Or(b, v.b);
        }
        return Val{a, b};
      }
      case EOp::Repl: {
        Val v = ex(e.b);
        uint32_t wi = img.exprs[e.b].width;
        LLVMValueRef a = c64(0), b = c64(0);
        for (uint32_t k = 0; k < e.a; ++k) {
          if (k) {
            a = LLVMBuildShl(B(), a, c64(wi), "");
            b = LLVMBuildShl(B(), b, c64(wi), "");
          }
          a = Or(a, v.a);
          b = Or(b, v.b);
        }
        return Val{a, b};
      }
      default: return fallback(id);
    }
  }

  // A real expression: compiled, or the kernel's ExprEval::evalReal.
  LLVMValueRef rex(uint32_t id) {
    const Expr& e = img.exprs[id];
    if (!realCompiled(id)) {
      LLVMValueRef args[] = {h, exprId(id)};
      ++evaluatedExprs;
      return LLVMBuildCall2(B(), evalRealTy, evalRealFn, args, 2, "");
    }
    switch (e.op) {
      case EOp::RealConst: return LLVMConstReal(x.f64, img.realConsts[e.a]);
      case EOp::Read: {
        LLVMValueRef reals = LLVMBuildLoad2(B(), x.ptr, hotField(offsetof(dig::vd_hot, reals)), "reals");
        return LLVMBuildLoad2(B(), x.f64, cellAt(reals, rep(e.a), 8, 0), "");
      }
      case EOp::ToReal: return toReal(ex(e.a), img.exprs[e.a].width, img.exprs[e.a].isSigned());
      case EOp::Neg: return LLVMBuildFNeg(B(), rex(e.a), "");
      case EOp::Add: return LLVMBuildFAdd(B(), rex(e.a), rex(e.b), "");
      case EOp::Sub: return LLVMBuildFSub(B(), rex(e.a), rex(e.b), "");
      case EOp::Mul: return LLVMBuildFMul(B(), rex(e.a), rex(e.b), "");
      case EOp::Div: return LLVMBuildFDiv(B(), rex(e.a), rex(e.b), "");
      case EOp::Cond: {
        LLVMValueRef c1, c0;
        truthOf(e.a, c1, c0);
        LLVMValueRef t = rex(e.b), f = rex(e.c);
        return sel(c1, t, sel(c0, f, LLVMConstReal(x.f64, 0.0)));
      }
      default: {   // $realtime
        LLVMValueRef args[] = {h};
        return LLVMBuildCall2(B(), realtimeTy, realtimeFn, args, 1, "");
      }
    }
  }

  // The kernel evaluates it (ExprEval over the same storage).
  Val fallback(uint32_t id) {
    ++evaluatedExprs;
    LLVMValueRef buf = alloca2();
    LLVMValueRef args[] = {h, exprId(id), buf};
    LLVMBuildCall2(B(), evalTy, evalFn, args, 3, "");
    return Val{LLVMBuildLoad2(B(), x.i64, buf, "a"), LLVMBuildLoad2(B(), x.i64, at(buf, 8), "b")};
  }

  // The truth of a condition (9.4): known nonzero.
  LLVMValueRef cond(uint32_t id) {
    if (condCompiled(id)) {
      LLVMValueRef one, zero;
      truthOf(id, one, zero);
      return one;
    }
    LLVMValueRef args[] = {h, exprId(id)};
    return LLVMBuildICmp(B(), LLVMIntNE, LLVMBuildCall2(B(), condTy, condFn, args, 2, ""), x.ci32(0), "");
  }

  // ---- writes ----
  // A whole vector variable of at most 64 bits in static storage: the compiled code writes
  // it (Rt::writeBits), unless an assign or force may hold something.
  bool directTarget(const dig::LVal& l) const {
    if (l.op != dig::LOp::Whole || l.isReal || l.obj == kNone32 || l.index != kNone32) return false;
    uint32_t o = rep(l.obj);
    const elab::Decl& d = img.objects[o];
    return !d.isAuto && d.kind == elab::ObjKind::Var && d.width <= 64 && d.width == l.width && img.objRt[o].slot != kNone32;
  }
  void storeWhole(const dig::LVal& l, Val v, uint32_t vw, uint32_t lval) {
    uint32_t o = rep(l.obj), w = l.width;
    if (vw > w) v = Val{And(v.a, c64(maskOf(w))), And(v.b, c64(maskOf(w)))};
    LLVMBasicBlockRef held = block("held"), fast = block("fast"), write = block("write"), done = block("written");
    LLVMValueRef hArgs[] = {h};
    LLVMValueRef any = LLVMBuildCall2(B(), overridesTy, overridesFn, hArgs, 1, "");
    LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntNE, any, x.ci32(0), ""), held, fast);
    LLVMPositionBuilderAtEnd(B(), held);
    LLVMValueRef args[] = {h, lvalId(lval), v.a, v.b, x.ci32(vw > w ? w : vw)};
    LLVMBuildCall2(B(), assignBitsTy, assignBitsFn, args, 5, "");
    LLVMBuildBr(B(), done);
    LLVMPositionBuilderAtEnd(B(), fast);
    LLVMValueRef vals = LLVMBuildLoad2(B(), x.ptr, hotField(offsetof(dig::vd_hot, vals)), "vals");
    LLVMValueRef cell = cellAt(vals, o, sizeof(LogicVec), planeOffset());
    LLVMValueRef ca = LLVMBuildLoad2(B(), x.i64, cell, ""), cb = LLVMBuildLoad2(B(), x.i64, at(cell, 8), "");
    LLVMValueRef same = And(LLVMBuildICmp(B(), LLVMIntEQ, ca, v.a, ""), LLVMBuildICmp(B(), LLVMIntEQ, cb, v.b, ""));
    LLVMBuildCondBr(B(), same, done, write);
    LLVMPositionBuilderAtEnd(B(), write);
    LLVMBuildStore(B(), v.a, cell);
    LLVMBuildStore(B(), v.b, at(cell, 8));
    LLVMValueRef cArgs[] = {h, objId(o)};
    LLVMBuildCall2(B(), changedTy, changedFn, cArgs, 2, "");
    LLVMBuildBr(B(), done);
    LLVMPositionBuilderAtEnd(B(), done);
  }

  // ---- bodies ----
  void storePc(uint32_t pc) { LLVMBuildStore(B(), x.ci32(pc), at(th, offsetof(dig::Thread, pc))); }
  void ret(int32_t v) { LLVMBuildRet(B(), x.ci32(static_cast<uint32_t>(v))); }
  void count() {
    LLVMValueRef p = hotField(offsetof(dig::vd_hot, statements));
    LLVMBuildStore(B(), LLVMBuildAdd(B(), LLVMBuildLoad2(B(), x.i64, p, ""), c64(1), ""), p);
  }
  void setScope(uint32_t scope) { LLVMBuildStore(B(), scopeId(scope), hotField(offsetof(dig::vd_hot, curScope))); }
  LLVMValueRef overBudget() {
    LLVMValueRef s = LLVMBuildLoad2(B(), x.i64, hotField(offsetof(dig::vd_hot, statements)), "");
    LLVMValueRef b = LLVMBuildLoad2(B(), x.i64, hotField(offsetof(dig::vd_hot, stepBudget)), "");
    return LLVMBuildICmp(B(), LLVMIntUGT, s, b, "");
  }
  // After an instruction that went on to `pc` (Sim::step returned true; `checkFinished`:
  // it returned !finished): stop when the run is over, report a runaway, else go on.
  void cont(uint32_t pc, LLVMBasicBlockRef target, bool checkFinished) {
    if (checkFinished) {
      LLVMValueRef f = LLVMBuildLoad2(B(), x.i8, hotField(offsetof(dig::vd_hot, finished)), "");
      LLVMBasicBlockRef stop = block("stop"), go = block("go");
      LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntNE, f, LLVMConstInt(x.i8, 0, 0), ""), stop, go);
      LLVMPositionBuilderAtEnd(B(), stop);
      storePc(pc);
      ret(0);
      LLVMPositionBuilderAtEnd(B(), go);
    }
    LLVMBasicBlockRef spent = block("spent");
    LLVMBuildCondBr(B(), overBudget(), spent, target);
    LLVMPositionBuilderAtEnd(B(), spent);
    storePc(pc);
    ret(2);
  }

  LLVMValueRef relData = nullptr, relCode = nullptr, relExpr = nullptr;   // the tables of shared functions
  LLVMValueRef body(uint32_t k, const Canon* shared = nullptr) {
    const dig::Code& code = img.codes[k];
    LLVMTypeRef params[] = {x.ptr, x.ptr};
    fn = LLVMAddFunction(x.mod, std::format("vd_code_{}{}", shared ? "shared_" : "", k).c_str(), LLVMFunctionType(x.i32, params, 2, 0));
    LLVMSetLinkage(fn, LLVMInternalLinkage);
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    h = LLVMGetParam(fn, 0);
    th = LLVMGetParam(fn, 1);
    LLVMBasicBlockRef entry = block("entry"), dispatch = block("dispatch"), end = block("end");
    LLVMPositionBuilderAtEnd(B(), entry);
    // The code this thread runs (a shared body serves several): its table, and what a step compares.
    LLVMValueRef codeId = LLVMBuildLoad2(B(), x.i32, at(th, offsetof(dig::Thread, code)), "code");
    rel = shared;
    tab = nullptr;
    if (shared) {
      LLVMValueRef ci = LLVMBuildZExt(B(), codeId, x.i64, "");
      LLVMValueRef off = LLVMBuildLoad2(B(), x.i32, LLVMBuildGEP2(B(), x.i32, relCode, &ci, 1, ""), "");
      LLVMValueRef o64 = LLVMBuildZExt(B(), off, x.i64, "");
      tab = LLVMBuildGEP2(B(), x.i32, relData, &o64, 1, "tab");
    }
    LLVMBuildBr(B(), dispatch);
    size_t n = code.ins.size();
    std::vector<LLVMBasicBlockRef> bb(n);
    for (size_t i = 0; i < n; ++i) bb[i] = block(std::format("i{}", i).c_str());
    auto target = [&](uint32_t pc) { return pc < n ? bb[pc] : end; };
    LLVMPositionBuilderAtEnd(B(), dispatch);
    LLVMValueRef pc = LLVMBuildLoad2(B(), x.i32, at(th, offsetof(dig::Thread, pc)), "pc");
    LLVMValueRef sw = LLVMBuildSwitch(B(), pc, end, static_cast<unsigned>(n));
    for (size_t i = 0; i < n; ++i) LLVMAddCase(sw, x.ci32(static_cast<uint32_t>(i)), bb[i]);
    LLVMPositionBuilderAtEnd(B(), end);   // past the last instruction: the body is done (Sim::step)
    LLVMValueRef dargs[] = {h, th};
    LLVMBuildCall2(B(), doneTy, doneFn, dargs, 2, "");
    ret(0);

    // The kernel's interpreter takes the instruction at pc i (Sim::step).
    auto stepAt = [&](uint32_t i, bool counted = true) {
      if (counted) {
        ++steppedInstrs;
        ++steppedOps[static_cast<size_t>(code.ins[i].op)];
      }
      storePc(i);
      LLVMValueRef args[] = {h, th};
      LLVMValueRef r = LLVMBuildCall2(B(), stepTy, stepFn, args, 2, "");
      LLVMBasicBlockRef stopped = block("stopped"), went = block("went"), spent = block("spent"), same = block("same"), other = block("other");
      LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntEQ, r, x.ci32(0), ""), stopped, went);
      LLVMPositionBuilderAtEnd(B(), stopped);
      ret(0);
      LLVMPositionBuilderAtEnd(B(), went);
      LLVMBuildCondBr(B(), overBudget(), spent, same);
      LLVMPositionBuilderAtEnd(B(), spent);
      ret(2);
      LLVMPositionBuilderAtEnd(B(), same);
      LLVMValueRef codeNow = LLVMBuildLoad2(B(), x.i32, at(th, offsetof(dig::Thread, code)), "");
      LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntEQ, codeNow, codeId, ""), dispatch, other);
      LLVMPositionBuilderAtEnd(B(), other);
      ret(1);
    };
    for (uint32_t i = 0; i < n; ++i) {
      const dig::Instr& in = code.ins[i];
      LLVMPositionBuilderAtEnd(B(), bb[i]);
      switch (in.op) {
        case dig::SOp::Delay: {
          const Expr& d = img.exprs[in.b];
          bool real = d.isReal() && realCompiled(in.b), vec = !d.isReal() && narrow(in.b) && compiled(in.b);
          if (!real && !vec) break;
          // A delay in a function body is an error the kernel reports.
          LLVMBasicBlockRef inFn = block("infunction"), go = block("delay");
          LLVMValueRef tid = LLVMBuildLoad2(B(), x.i32, at(th, offsetof(dig::Thread, tid)), "");
          LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntEQ, tid, x.ci32(kNone32), ""), inFn, go);
          LLVMPositionBuilderAtEnd(B(), inFn);
          stepAt(i, false);
          LLVMPositionBuilderAtEnd(B(), go);
          count();
          setScope(in.scope);
          if (real) {   // Kernel::delayOf, from the value
            LLVMValueRef args[] = {h, th, rex(in.b), scopeId(in.scope), x.ci32(i + 1)};
            LLVMBuildCall2(B(), delayRealTy, delayRealFn, args, 5, "");
          } else {
            Val v = ex(in.b);
            LLVMValueRef args[] = {h, th, v.a, v.b, x.ci32(d.width), x.ci32(d.isSigned() ? 1 : 0), scopeId(in.scope), x.ci32(i + 1)};
            LLVMBuildCall2(B(), delayTy, delayFn, args, 8, "");
          }
          ret(0);
          ++compiledInstrs;
          continue;
        }
        case dig::SOp::AssignNB: {
          if (in.c != kNone32) break;
          const Expr& v = img.exprs[in.b];
          if (v.isReal() ? !realCompiled(in.b) : !(narrow(in.b) && compiled(in.b))) break;
          count();
          setScope(in.scope);
          if (v.isReal()) {
            LLVMValueRef args[] = {h, lvalId(in.a), rex(in.b)};
            LLVMBuildCall2(B(), nbaRealTy, nbaRealFn, args, 3, "");
          } else {
            Val val = ex(in.b);
            LLVMValueRef args[] = {h, lvalId(in.a), val.a, val.b, x.ci32(v.width), x.ci32(v.isSigned() ? 1 : 0)};
            LLVMBuildCall2(B(), nbaBitsTy, nbaBitsFn, args, 6, "");
          }
          cont(i + 1, target(i + 1), false);
          ++compiledInstrs;
          continue;
        }
        case dig::SOp::Jump:
          if (in.flags & 1) break;
          count();
          cont(in.a, target(in.a), false);
          ++compiledInstrs;
          continue;
        case dig::SOp::JumpIfNot: {
          count();
          setScope(in.scope);
          LLVMValueRef c = cond(in.b);
          LLVMBasicBlockRef t = block("then"), f = block("else");
          LLVMBuildCondBr(B(), c, t, f);
          LLVMPositionBuilderAtEnd(B(), t);
          cont(i + 1, target(i + 1), true);
          LLVMPositionBuilderAtEnd(B(), f);
          cont(in.a, target(in.a), true);
          ++compiledInstrs;
          continue;
        }
        case dig::SOp::Assign: {
          count();
          setScope(in.scope);
          const dig::LVal& l = img.lvals[in.a];
          if (directTarget(l) && narrow(in.b)) {
            storeWhole(l, ex(in.b), img.exprs[in.b].width, in.a);
          } else if (!l.isReal && narrow(in.b)) {
            Val v = ex(in.b);
            LLVMValueRef args[] = {h, lvalId(in.a), v.a, v.b, x.ci32(img.exprs[in.b].width)};
            LLVMBuildCall2(B(), assignBitsTy, assignBitsFn, args, 5, "");
          } else {
            LLVMValueRef args[] = {h, lvalId(in.a), exprId(in.b)};
            LLVMBuildCall2(B(), assignExprTy, assignExprFn, args, 3, "");
          }
          cont(i + 1, target(i + 1), true);
          ++compiledInstrs;
          continue;
        }
        case dig::SOp::Case: {
          if (!narrow(in.a) || !compiled(in.a)) break;
          uint32_t nItems = img.extra[in.b];
          bool all = true;
          for (uint32_t k = 0; k < nItems; k += 2) all = all && narrow(img.extra[in.b + 1 + k]) && compiled(img.extra[in.b + 1 + k]) && img.exprs[img.extra[in.b + 1 + k]].width == img.exprs[in.a].width;
          if (!all) break;
          count();
          setScope(in.scope);
          Val sv = ex(in.a);
          for (uint32_t k = 0; k < nItems; k += 2) {
            Val iv = ex(img.extra[in.b + 1 + k]);
            LLVMValueRef match;
            if (in.flags == 0) {
              match = And(LLVMBuildICmp(B(), LLVMIntEQ, sv.a, iv.a, ""), LLVMBuildICmp(B(), LLVMIntEQ, sv.b, iv.b, ""));
            } else {
              // lv::caseMatch: casex ignores x and z bits of either side, casez z bits.
              LLVMValueRef dont = in.flags == 2 ? Or(sv.b, iv.b) : Or(And(Not(sv.a), sv.b), And(Not(iv.a), iv.b));
              match = eq0(And(Or(Xor(sv.a, iv.a), Xor(sv.b, iv.b)), Not(dont)));
            }
            uint32_t tpc = img.extra[in.b + 2 + k];
            LLVMBasicBlockRef hit = block("hit"), next = block("next");
            LLVMBuildCondBr(B(), match, hit, next);
            LLVMPositionBuilderAtEnd(B(), hit);
            cont(tpc, target(tpc), true);
            LLVMPositionBuilderAtEnd(B(), next);
          }
          cont(in.c, target(in.c), true);
          ++compiledInstrs;
          continue;
        }
        default: break;
      }
      stepAt(i);
    }
    ++compiledCodes;
    rel = nullptr;
    return fn;
  }

  // A narrow expression the kernel evaluates on its own: `void vd_x_<id>(vd_hot*, uint64_t out[2])`.
  LLVMValueRef exprFn(uint32_t id, const Canon* shared = nullptr) {
    LLVMTypeRef params[] = {x.ptr, x.ptr};
    fn = LLVMAddFunction(x.mod, std::format("vd_x_{}{}", shared ? "shared_" : "", id).c_str(), LLVMFunctionType(x.voidTy, params, 2, 0));
    LLVMSetLinkage(fn, LLVMInternalLinkage);
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    h = LLVMGetParam(fn, 0);
    th = nullptr;
    LLVMValueRef out = LLVMGetParam(fn, 1);
    LLVMPositionBuilderAtEnd(B(), block("entry"));
    rel = shared;
    tab = nullptr;
    if (shared) {   // the expression the kernel calls it for: vd_hot::xid
      LLVMValueRef xi = LLVMBuildZExt(B(), LLVMBuildLoad2(B(), x.i32, hotField(offsetof(dig::vd_hot, xid)), "xid"), x.i64, "");
      LLVMValueRef off = LLVMBuildLoad2(B(), x.i32, LLVMBuildGEP2(B(), x.i32, relExpr, &xi, 1, ""), "");
      LLVMValueRef o64 = LLVMBuildZExt(B(), off, x.i64, "");
      tab = LLVMBuildGEP2(B(), x.i32, relData, &o64, 1, "tab");
    }
    Val v = ex(id);
    rel = nullptr;
    LLVMBuildStore(B(), v.a, out);
    LLVMBuildStore(B(), v.b, at(out, 8));
    LLVMBuildRetVoid(B());
    ++compiledExprs;
    return fn;
  }
};

}  // namespace

ObjectCode compileDigitalProgram(const dig::Kernel& image, const std::string& bytes, const CodegenOptions& options, const TargetInfo& target, IrDump dump,
                                 const char* programName, const DigitalModelSpec* model) {
  initLlvm();
  Unit x(options, target);
  Gen g(x, image);
  // Bodies and expression functions grouped by Canon key: a group of several is one function
  // reading its ids from per-member tables. VAMSC_DIG_SHARE=0: one function each.
  const char* shareEnv = std::getenv("VAMSC_DIG_SHARE");
  bool share = !(shareEnv && shareEnv[0] == '0');
  struct Group {
    std::vector<uint32_t> members;
    std::unique_ptr<Canon> canon;   // the first member's
  };
  std::vector<Group> groups;
  std::unordered_map<std::string, uint32_t> byKey;
  auto classify = [&](uint32_t id, bool isCode) {
    auto c = std::make_unique<Canon>(image);
    c->key.push_back(isCode ? 'C' : 'X');
    if (isCode) c->code(id);
    else c->expr(id);
    auto [it, isNew] = byKey.try_emplace(c->key, static_cast<uint32_t>(groups.size()));
    if (isNew) groups.push_back(Group{{}, std::move(c)});
    groups[it->second].members.push_back(id);
    return it->second;
  };
  std::vector<uint32_t> codeGroup(image.codes.size(), kNone32);
  if (share)
    for (uint32_t k = 0; k < image.codes.size(); ++k) codeGroup[k] = classify(k, true);
  std::vector<uint8_t> wanted(image.exprs.size(), 0);
  auto want = [&](uint32_t id) {
    if (id < wanted.size() && g.narrow(id) && g.compiled(id)) wanted[id] = 1;
  };
  for (const dig::ContAssign& a : image.assigns) want(a.expr);
  for (const dig::EventControl& ec : image.eventControls)
    for (const dig::EventItem& it : ec.items)
      if (it.edge != 4) want(it.expr);
  std::vector<uint32_t> exprGroup(image.exprs.size(), kNone32);
  if (share)
    for (uint32_t id = 0; id < image.exprs.size(); ++id)
      if (wanted[id]) exprGroup[id] = classify(id, false);
  // The tables: per member of a group of several, its ids (Canon::table of its own canon).
  std::vector<uint32_t> data{0}, codeOff(image.codes.size(), 0), exprOff;
  bool anyShared = false, anySharedExpr = false;
  for (const Group& gr : groups) {
    if (gr.members.size() < 2) continue;
    bool isCode = gr.canon->key[0] == 'C';
    if (!isCode && exprOff.empty()) exprOff.assign(image.exprs.size(), 0);
    for (uint32_t m : gr.members) {
      Canon c(image);
      c.key.push_back(gr.canon->key[0]);
      if (isCode) c.code(m);
      else c.expr(m);
      if (c.key != gr.canon->key) {
        std::fprintf(stderr, "vamsc: internal error: digital codegen: a shared body's key is not reproducible\n");
        std::abort();
      }
      (isCode ? codeOff : exprOff)[m] = static_cast<uint32_t>(data.size());
      c.table(data);
    }
    anyShared = true;
    anySharedExpr = anySharedExpr || !isCode;
  }
  if (anyShared) {
    auto u32s = [&](const std::vector<uint32_t>& v, const char* name) {
      std::vector<LLVMValueRef> e;
      e.reserve(v.size());
      for (uint32_t w : v) e.push_back(x.ci32(w));
      return x.privateConstant(LLVMConstArray2(x.i32, e.data(), e.size()), name);
    };
    g.relData = u32s(data, "vd_rel_data");
    g.relCode = u32s(codeOff, "vd_rel_code");
    if (anySharedExpr) g.relExpr = u32s(exprOff, "vd_rel_expr");
  }
  std::vector<LLVMValueRef> groupFn(groups.size(), nullptr);
  uint32_t sharedCodes = 0, sharedExprs = 0;
  std::vector<LLVMValueRef> codes;
  for (uint32_t k = 0; k < image.codes.size(); ++k) {
    uint32_t gi = codeGroup[k];
    if (gi == kNone32 || groups[gi].members.size() < 2) {
      codes.push_back(g.body(k));
      continue;
    }
    if (!groupFn[gi]) groupFn[gi] = g.body(k, groups[gi].canon.get());
    else ++sharedCodes;
    codes.push_back(groupFn[gi]);
  }
  // Continuous assignments and event controls: their expressions as functions of their own.
  std::vector<LLVMValueRef> exprs(image.exprs.size(), LLVMConstNull(x.ptr));
  for (uint32_t id = 0; id < image.exprs.size(); ++id) {
    if (!wanted[id]) continue;
    uint32_t gi = exprGroup[id];
    if (gi == kNone32 || groups[gi].members.size() < 2) {
      exprs[id] = g.exprFn(id);
      continue;
    }
    if (!groupFn[gi]) groupFn[gi] = g.exprFn(id, groups[gi].canon.get());
    else ++sharedExprs;
    exprs[id] = groupFn[gi];
  }

  LLVMValueRef blob = x.privateConstant(LLVMConstStringInContext(x.c, bytes.data(), static_cast<unsigned>(bytes.size()), 1), "vd_image");
  LLVMValueRef codeTable = x.privateConstant(LLVMConstArray2(x.ptr, codes.data(), codes.size()), "vd_codes");
  LLVMValueRef exprTable = x.privateConstant(LLVMConstArray2(x.ptr, exprs.data(), exprs.size()), "vd_exprs");
  LLVMValueRef progVals[] = {blob, x.ci64(bytes.size()), x.ci32(static_cast<uint32_t>(codes.size())), codeTable, x.ci32(static_cast<uint32_t>(exprs.size())), exprTable};
  LLVMValueRef progInit = LLVMConstStructInContext(x.c, progVals, 6, 0);
  if (model) {   // a library model: vams_digital and the descriptor vams_model_<name> (ABI 6)
    LLVMValueRef prog = x.privateConstant(progInit, "vd_program");
    std::vector<LLVMValueRef> names, widths, dirs, decls;
    for (size_t i = 0; i < model->portNames.size(); ++i) {
      names.push_back(x.cstring(model->portNames[i]));
      widths.push_back(x.ci32(model->portWidth[i]));
      dirs.push_back(LLVMConstInt(x.i8, model->portDir[i], 0));
      decls.push_back(x.ci32(model->portDecl[i]));
    }
    LLVMValueRef null = LLVMConstNull(x.ptr);
    auto table = [&](LLVMTypeRef ty, std::vector<LLVMValueRef>& e, const char* label) { return e.empty() ? null : x.privateConstant(LLVMConstArray2(ty, e.data(), e.size()), label); };
    auto fn = [&](const char* name) {   // libvamsdig.a (runtime/vams_dig_lib.cpp); the types do not matter to a pointer
      LLVMValueRef f = LLVMGetNamedFunction(x.mod, name);
      return f ? f : LLVMAddFunction(x.mod, name, LLVMFunctionType(x.voidTy, nullptr, 0, 0));
    };
    std::vector<LLVMValueRef> fields{prog, LLVMConstReal(x.f64, model->tick), x.ci32(static_cast<uint32_t>(names.size())), x.ci32(0), table(x.ptr, names, ".port_names"),
                                     table(x.i32, widths, ".port_width"), table(x.i8, dirs, ".port_dir"), table(x.i32, decls, ".port_decl"),
                                     fn("vd_lib_create"), fn("vd_lib_destroy"), fn("vd_lib_set"), fn("vd_lib_get"), fn("vd_lib_next_time"), fn("vd_lib_run_until"),
                                     fn("vd_lib_now"), fn("vd_lib_finished"), fn("vd_lib_transcript"), fn("vd_lib_diagnostics")};
    LLVMValueRef digital = x.privateConstant(LLVMConstStructInContext(x.c, fields.data(), static_cast<unsigned>(fields.size()), 0), ".digital");
    emitDigitalDescriptor(x, model->name, *model->strings, digital);
    return finish(x, dump, true);
  }
  if (programName) {   // the digital half of a mixed design: the testbench's vams_mixed refers to it
    LLVMValueRef g = LLVMAddGlobal(x.mod, LLVMTypeOf(progInit), programName);
    LLVMSetInitializer(g, progInit);
    LLVMSetGlobalConstant(g, 1);
    return finish(x, dump, true);
  }
  LLVMValueRef prog = x.privateConstant(progInit, "vd_program");

  LLVMTypeRef mainParams[] = {x.i32, x.ptr};
  LLVMValueRef mainFn = LLVMAddFunction(x.mod, "main", LLVMFunctionType(x.i32, mainParams, 2, 0));
  LLVMTypeRef runParams[] = {x.ptr, x.i32, x.ptr};
  LLVMTypeRef runTy = LLVMFunctionType(x.i32, runParams, 3, 0);
  LLVMValueRef runFn = LLVMAddFunction(x.mod, "vams_dig_main", runTy);
  LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, mainFn, "entry"));
  LLVMValueRef args[] = {prog, LLVMGetParam(mainFn, 0), LLVMGetParam(mainFn, 1)};
  LLVMBuildRet(x.b, LLVMBuildCall2(x.b, runTy, runFn, args, 3, ""));
  if (std::getenv("VAMSC_DIG_STATS"))
    std::fprintf(stderr, "vamsc digital: %u bodies, %u instructions compiled, %u taken by the kernel; %u expression functions; %u expressions left to the kernel; %u bodies and %u expressions served by a shared function\n",
                 g.compiledCodes, g.compiledInstrs, g.steppedInstrs, g.compiledExprs, g.evaluatedExprs, sharedCodes, sharedExprs);
  if (std::getenv("VAMSC_DIG_STATS"))
    for (int op = 0; op < 32; ++op)
      if (g.steppedOps[op]) std::fprintf(stderr, "vamsc digital op %d: %u\n", op, g.steppedOps[op]);
  return finish(x, dump, true);
}

}  // namespace vams::be
