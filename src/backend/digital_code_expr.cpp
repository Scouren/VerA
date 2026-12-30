// Expressions of a digital design as machine code (digital_code.h): which ones are compiled, and their values: two
// planes of 64 bits (base/logic.h: a = value, b = unknown), every operator exactly as lv:: computes it. The rest is
// left to the kernel (`fallback`).
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <format>

#include "digital_code.h"

namespace vams::be::digital {

bool Gen::narrow(uint32_t id) const {
  const Expr& e = img.exprs[id];
  return !e.isReal() && e.width >= 1 && e.width <= 64;
}

bool Gen::compiled(uint32_t id) {
  if (ok[id] >= 0) return ok[id];
  ok[id] = 0;
  bool r = decide(id);
  ok[id] = r;
  return r;
}

bool Gen::decide(uint32_t id) {
  const Expr& e = img.exprs[id];
  if (!narrow(id)) return false;
  if (lanes) {  // the batch: no storage but its state words, no call into the kernel, no reals
    switch (e.op) {
      case EOp::Read: return batchWord(rep(e.a)) != kNone32 && img.objects[rep(e.a)].width == e.width;
      case EOp::ReadElem:
      case EOp::ToVec: return false;
      case EOp::SysCall:
        if (static_cast<dig::Sys>(e.a) != dig::Sys::Signed && static_cast<dig::Sys>(e.a) != dig::Sys::Unsigned)
          return false;
        break;
      case EOp::Lt:
      case EOp::Le:
      case EOp::Gt:
      case EOp::Ge:
      case EOp::Eq:
      case EOp::Ne:
      case EOp::CaseEq:
      case EOp::CaseNe:
        if (e.c == 2) return false;
        break;
      default: break;
    }
  }
  auto same = [&](uint32_t c) {
    return compiled(c) && img.exprs[c].width == e.width;
  };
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
    case EOp::BitXnor:
    case EOp::Div:
    case EOp::Mod: return same(e.a) && same(e.b);
    case EOp::Lt:
    case EOp::Le:
    case EOp::Gt:
    case EOp::Ge:
    case EOp::Eq:
    case EOp::Ne:
    case EOp::CaseEq:
    case EOp::CaseNe:
      if (e.c == 2)
        return e.width == 1 && e.op != EOp::CaseEq && e.op != EOp::CaseNe && realCompiled(e.a) && realCompiled(e.b);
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
      return draws.count(id) != 0;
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
    case EOp::Resolve:
      for (uint32_t i = 0; i < img.extra[e.a]; ++i)
        if (const uint32_t p = img.extra[e.a + 1 + i]; img.exprs[p].op != EOp::Empty && !compiled(p)) return false;
      return true;
    case EOp::Repl: return compiled(e.b) && uint64_t(img.exprs[e.b].width) * e.a == e.width;
    default: return false;
  }
}

void Gen::findDraws() {
  bool some = false;
  for (const Expr& e : img.exprs)
    some = some || (e.op == EOp::SysCall && e.a == static_cast<uint32_t>(dig::Sys::Random));
  if (!some) return;
  for (uint32_t c = 0; c < img.codes.size(); ++c)
    for (const dig::Instr& in : img.codes[c].ins) {
      if (in.op != dig::SOp::Assign) continue;
      std::map<uint32_t, uint32_t> here;
      if (scanDraws(in.b, here)) draws.insert(here.begin(), here.end());
    }
}

bool Gen::scanDraws(uint32_t id, std::map<uint32_t, uint32_t>& here) const {
  const Expr& e = img.exprs[id];
  auto pair = [&](uint32_t p, uint32_t q) {  // C++ does not say which the kernel evaluates first: one draws, and the
                                             // other does not read its seed
    std::map<uint32_t, uint32_t> a, b;
    if (!scanDraws(p, a) || !scanDraws(q, b) || (!a.empty() && !b.empty())) return false;
    const uint32_t other = a.empty() ? p : q;
    for (const std::map<uint32_t, uint32_t>* m : {&a, &b})
      for (auto& [d1, seed] : *m) {
        bool reads = false;
        dig::eachRead(img, other, [&](uint32_t o, uint32_t) { reads = reads || o == seed; }, [](const Expr&) {});
        if (reads) return false;
        here[d1] = seed;
      }
    return true;
  };
  auto none = [&](uint32_t c) {
    std::map<uint32_t, uint32_t> m;
    return scanDraws(c, m) && m.empty();
  };
  switch (e.op) {
    case EOp::Const:
    case EOp::Read: return true;
    case EOp::Resize:
    case EOp::BitNot:
    case EOp::Neg:
    case EOp::LogNot:
    case EOp::PartSel:
    case EOp::RedAnd:
    case EOp::RedNand:
    case EOp::RedOr:
    case EOp::RedNor:
    case EOp::RedXor:
    case EOp::RedXnor: return scanDraws(e.a, here);
    case EOp::Repl: return scanDraws(e.b, here);
    case EOp::Add:
    case EOp::Sub:
    case EOp::Mul:
    case EOp::Div:
    case EOp::Mod:
    case EOp::BitAnd:
    case EOp::BitOr:
    case EOp::BitXor:
    case EOp::BitXnor:
    case EOp::Lt:
    case EOp::Le:
    case EOp::Gt:
    case EOp::Ge:
    case EOp::Eq:
    case EOp::Ne:
    case EOp::CaseEq:
    case EOp::CaseNe:
    case EOp::Shl:
    case EOp::Shr:
    case EOp::AShl:
    case EOp::AShr:
    case EOp::BitSel:
    case EOp::IdxPartSel: return pair(e.a, e.b);
    case EOp::Cond: return none(e.a) && none(e.b) && none(e.c);
    case EOp::LogAnd:
    case EOp::LogOr: return none(e.a) && none(e.b);
    case EOp::ReadElem:
      for (uint32_t i = 0; i < img.extra[e.b]; ++i)
        if (!none(img.extra[e.b + 1 + i])) return false;
      return true;
    case EOp::Resolve:
      for (uint32_t i = 0; i < img.extra[e.a]; ++i)
        if (!none(img.extra[e.a + 1 + i])) return false;
      return true;
    case EOp::Concat:
      for (uint32_t i = 0; i < img.extra[e.a]; ++i) {
        std::map<uint32_t, uint32_t> m;
        if (!scanDraws(img.extra[e.a + 1 + i], m)) return false;
        for (auto& [d1, seed] : here)
          dig::eachRead(
              img, img.extra[e.a + 1 + i],
              [&, s = seed](uint32_t o, uint32_t) {
                if (o == s) m[kNone32] = 0;
              },
              [](const Expr&) {});
        if (m.count(kNone32)) return false;  // (a seed drawn from twice: left to the kernel)
        here.insert(m.begin(), m.end());
      }
      return true;
    case EOp::SysCall: {
      const auto sys = static_cast<dig::Sys>(e.a);
      const uint32_t n = img.extra[e.b];
      if (sys == dig::Sys::Signed || sys == dig::Sys::Unsigned) return n == 1 && scanDraws(img.extra[e.b + 1], here);
      if (sys != dig::Sys::Random) return sys == dig::Sys::Time || sys == dig::Sys::Stime;
      if (e.width != 32 || n > 1) return false;
      uint32_t seed = kNone32;
      if (n == 1 && img.exprs[img.extra[e.b + 1]].op != EOp::Empty) {
        const Expr& s = img.exprs[img.extra[e.b + 1]];
        if (s.op != EOp::Read || s.width != 32) return false;
        seed = rep(s.a);
      }
      here[id] = seed;
      return true;
    }
    default: return false;
  }
}

LLVMValueRef Gen::drawn(uint32_t seedObj) {
  LLVMValueRef hidden = seedObj == kNone32 ? get(x.ptr, at(get(x.ptr, xp->e), offsetof(dig::vd_loop, seed))) : nullptr;
  LLVMValueRef s = hidden ? get(x.i32, hidden) : LLVMBuildTrunc(B(), get(x.i64, xp->vars.at(seedObj).a), x.i32, "");
  s = sel(LLVMBuildICmp(B(), LLVMIntEQ, s, x.ci32(0), ""), x.ci32(259341593), s);
  s = LLVMBuildAdd(B(), LLVMBuildMul(B(), s, x.ci32(69069), ""), x.ci32(1), "");
  if (hidden)
    set(hidden, s);
  else
    writeExpress(seedObj, Val{LLVMBuildZExt(B(), s, x.i64, ""), c64(0)}, 32, xp->at, xpBack);
  auto f = [&](double v) {
    return LLVMConstReal(x.f64, v);
  };
  LLVMValueRef bits = LLVMBuildOr(B(), LLVMBuildLShr(B(), s, x.ci32(9), ""), x.ci32(0x3f800000u), "");
  LLVMValueRef c = LLVMBuildFPExt(B(), LLVMBuildBitCast(B(), bits, LLVMFloatTypeInContext(x.c), ""), x.f64, "");
  c = LLVMBuildFAdd(B(), c, LLVMBuildFMul(B(), c, f(0.00000011920928955078125), ""), "");
  c = LLVMBuildFAdd(B(), LLVMBuildFMul(B(), f(4294967295.0), LLVMBuildFSub(B(), c, f(1.0), ""), ""), f(-2147483648.0),
                    "");
  c = LLVMBuildFDiv(B(), LLVMBuildFAdd(B(), c, f(2147483648.0), ""), f(4294967295.0), "");
  c = LLVMBuildFSub(B(), LLVMBuildFMul(B(), c, f(4294967296.0), ""), f(2147483648.0), "");
  c = LLVMBuildSelect(B(), LLVMBuildFCmp(B(), LLVMRealOGE, c, f(0.0), ""), c, LLVMBuildFSub(B(), c, f(1.0), ""), "");
  return And(LLVMBuildFPToSI(B(), c, x.i64, ""), c64(0xFFFFFFFFu));
}

bool Gen::indexCompiled(uint32_t id) {
  if (!narrow(id) || !compiled(id)) return false;
  const Expr& i = img.exprs[id];
  return i.isSigned() || i.width < 64;
}

bool Gen::realCompiled(uint32_t id) {
  if (rok.empty()) rok.assign(img.exprs.size(), -1);
  if (rok[id] >= 0) return rok[id];
  rok[id] = 0;
  const Expr& e = img.exprs[id];
  bool r = false;
  if (e.isReal() && !lanes) switch (e.op) {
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

void Gen::touch(uint32_t o, LLVMValueRef elem) {
  if (xp) return;
  if (!inBody || !derived || derived->empty() || !((*derived)[o] & 1)) return;
  LLVMBasicBlockRef look = block("touch"), on = block("fresh");
  LLVMValueRef lazy = LLVMBuildLoad2(B(), x.i32, hotField(offsetof(dig::vd_hot, lazy)), "lazy");
  LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntNE, lazy, x.ci32(0), ""), look, on);
  LLVMPositionBuilderAtEnd(B(), look);
  LLVMValueRef args[] = {h, objId(o), elem};
  LLVMBuildCall2(B(), touchTy, touchFn, args, 3, "");
  LLVMBuildBr(B(), on);
  LLVMPositionBuilderAtEnd(B(), on);
}

std::pair<LLVMValueRef, LLVMValueRef> Gen::element(uint32_t o, uint32_t list) {
  const elab::Decl& d = img.objects[o];
  LLVMValueRef elem = c64(0), good = LLVMConstInt(x.i1, 1, 0);
  for (uint32_t k = 0; k < img.extra[list]; ++k) {
    LLVMValueRef known;
    LLVMValueRef i = index(img.extra[list + 1 + k], known);
    const elab::Dim& dim = d.dims[k];
    const int64_t lo = std::min(dim.left, dim.right), hi = std::max(dim.left, dim.right);
    LLVMValueRef in = LLVMBuildAnd(B(), LLVMBuildICmp(B(), LLVMIntSGE, i, c64(static_cast<uint64_t>(lo)), ""),
                                   LLVMBuildICmp(B(), LLVMIntSLE, i, c64(static_cast<uint64_t>(hi)), ""), "");
    good = LLVMBuildAnd(B(), good, LLVMBuildAnd(B(), known, in, ""), "");
    // Elements in declaration order: the left bound first (ExprEval::elemIndex).
    LLVMValueRef pos = dim.left >= dim.right ? LLVMBuildSub(B(), c64(static_cast<uint64_t>(dim.left)), i, "")
                                             : LLVMBuildSub(B(), i, c64(static_cast<uint64_t>(dim.left)), "");
    elem = LLVMBuildAdd(B(), LLVMBuildMul(B(), elem, c64(dim.size()), ""), pos, "");
  }
  return {LLVMBuildSelect(B(), good, elem, c64(0), ""), good};
}

LLVMValueRef Gen::elementCell(uint32_t o, LLVMValueRef elem) {
  LLVMValueRef byte = LLVMBuildMul(B(), elem, c64(sizeof(LogicVec)), ""), base = cellOf(o);
  return LLVMBuildGEP2(B(), x.i8, base, &byte, 1, "");
}

LLVMValueRef Gen::cellOf(uint32_t o) {
  LLVMValueRef vals = LLVMBuildLoad2(B(), x.ptr, hotField(offsetof(dig::vd_hot, vals)), "vals");
  return cellAt(vals, o, sizeof(LogicVec), planeOffset());
}

Val Gen::load(uint32_t obj) {
  if (lanes) return batchLoad(obj);
  if (xp) {
    if (auto it = xp->vars.find(obj); it != xp->vars.end()) {
      const bool was = settledReads && it->second.sa;
      return Val{get(x.i64, was ? it->second.sa : it->second.a), get(x.i64, was ? it->second.sb : it->second.b)};
    }
    if (isDerived(obj)) return readExpress(obj, uint32_t(0));
  }
  touch(obj, c64(0));
  LLVMValueRef vals = LLVMBuildLoad2(B(), x.ptr, hotField(offsetof(dig::vd_hot, vals)), "vals");
  LLVMValueRef cell = cellAt(vals, obj, sizeof(LogicVec), planeOffset());
  return Val{LLVMBuildLoad2(B(), x.i64, cell, "a"), LLVMBuildLoad2(B(), x.i64, at(cell, 8), "b")};
}

LLVMValueRef Gen::sext(LLVMValueRef v, uint32_t w) {
  if (w >= 64) return v;
  LLVMValueRef s = cv(64 - w);
  return LLVMBuildAShr(B(), LLVMBuildShl(B(), v, s, ""), s, "");
}

Val Gen::bit3(LLVMValueRef one, LLVMValueRef zero) {
  LLVMValueRef nz = LLVMBuildNot(B(), zero, "");
  LLVMValueRef unk = LLVMBuildAnd(B(), nz, LLVMBuildNot(B(), one, ""), "");
  return Val{zext(nz), zext(unk)};
}

void Gen::truth(Val v, LLVMValueRef& one, LLVMValueRef& zero) {
  one = ne0(And(v.a, Not(v.b)));
  zero = eq0(Or(v.a, v.b));
}

void Gen::truthOf(uint32_t id, LLVMValueRef& one, LLVMValueRef& zero) {
  if (img.exprs[id].isReal()) {
    one = LLVMBuildFCmp(B(), LLVMRealUNE, rex(id), LLVMConstReal(x.f64, 0.0), "");
    zero = Not(one);
    return;
  }
  truth(ex(id), one, zero);
}

LLVMValueRef Gen::toReal(Val v, uint32_t w, bool sgn) {
  LLVMValueRef known = And(v.a, Not(v.b));
  if (!sgn) return LLVMBuildUIToFP(B(), known, x.f64, "");
  LLVMValueRef neg = ne0(And(known, cv(uint64_t(1) << (w - 1))));
  LLVMValueRef mag = sel(neg, And(LLVMBuildNeg(B(), known, ""), cv(maskOf(w))), known);
  LLVMValueRef r = LLVMBuildUIToFP(B(), mag, x.f64, "");
  return sel(neg, LLVMBuildFNeg(B(), r, ""), r);
}

Val Gen::select(Val v, LLVMValueRef off, uint32_t w, uint32_t wb) {
  LLVMValueRef m = cv(maskOf(w));
  auto dynMask = [&](LLVMValueRef n) {  // the n low bits, n in [0, 64]
    LLVMValueRef big = LLVMBuildICmp(B(), LLVMIntUGE, n, cv(64), "");
    LLVMValueRef sh = LLVMBuildShl(B(), cv(1), sel(big, cv(0), n), "");
    return sel(big, cv(~uint64_t(0)), LLVMBuildSub(B(), sh, cv(1), ""));
  };
  auto clamp = [&](LLVMValueRef n) {  // into [0, 64]
    LLVMValueRef lo = sel(LLVMBuildICmp(B(), LLVMIntSLT, n, cv(0), ""), cv(0), n);
    return sel(LLVMBuildICmp(B(), LLVMIntSGT, lo, cv(64), ""), cv(64), lo);
  };
  LLVMValueRef neg = LLVMBuildICmp(B(), LLVMIntSLT, off, cv(0), "");
  LLVMValueRef negOff = LLVMBuildNeg(B(), off, "");
  LLVMValueRef hiIn = clamp(LLVMBuildSub(B(), cv(wb), off, ""));  // result bits below wb - off come from v ...
  LLVMValueRef loOut = clamp(negOff);                             // ... and not those below -off
  LLVMValueRef inside = And(And(dynMask(hiIn), Not(dynMask(loOut))), m);
  auto shift = [&](LLVMValueRef p) {
    LLVMValueRef right =
        sel(LLVMBuildICmp(B(), LLVMIntUGE, off, cv(64), ""), cv(0), LLVMBuildLShr(B(), p, And(off, cv(63)), ""));
    LLVMValueRef left =
        sel(LLVMBuildICmp(B(), LLVMIntUGE, negOff, cv(64), ""), cv(0), LLVMBuildShl(B(), p, And(negOff, cv(63)), ""));
    return sel(neg, left, right);
  };
  LLVMValueRef outside = And(Not(inside), m);
  return Val{Or(And(shift(v.a), inside), outside), Or(And(shift(v.b), inside), outside)};
}

LLVMValueRef Gen::index(uint32_t id, LLVMValueRef& known) {
  Val v = ex(id);
  known = eq0(v.b);
  const Expr& e = img.exprs[id];
  return e.isSigned() ? sext(v.a, e.width) : v.a;
}

LLVMValueRef Gen::alloca2() {
  LLVMBasicBlockRef entry = LLVMGetEntryBasicBlock(fn);
  LLVMBuilderRef eb = LLVMCreateBuilderInContext(x.c);
  LLVMValueRef first = LLVMGetFirstInstruction(entry);
  if (first)
    LLVMPositionBuilderBefore(eb, first);
  else
    LLVMPositionBuilderAtEnd(eb, entry);
  LLVMValueRef buf = LLVMBuildAlloca(eb, LLVMArrayType2(x.i64, 2), "planes");
  LLVMDisposeBuilder(eb);
  return buf;
}

Val Gen::arith(LLVMValueRef unk, LLVMValueRef r, uint32_t w) {
  LLVMValueRef m = cv(maskOf(w));
  return Val{sel(unk, m, And(r, m)), sel(unk, m, cv(0))};
}

Val Gen::ex(uint32_t id) {
  if (!compiled(id)) return fallback(id);
  const Expr& e = img.exprs[id];
  uint32_t w = e.width;
  LLVMValueRef m = cv(maskOf(w));
  switch (e.op) {
    case EOp::Const: {
      const LogicVec& c = img.consts[e.a];
      return Val{cv(c.a()[0]), cv(c.b()[0])};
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
      LLVMValueRef r = e.op == EOp::Add   ? LLVMBuildAdd(B(), p.a, q.a, "")
                       : e.op == EOp::Sub ? LLVMBuildSub(B(), p.a, q.a, "")
                                          : LLVMBuildMul(B(), p.a, q.a, "");
      return arith(ne0(Or(p.b, q.b)), r, w);
    }
    case EOp::Div:
    case EOp::Mod: {  // lv::divmod: magnitudes divided, signs after (toward zero; the remainder takes the
                      // dividend's); by 0: x
      Val p = ex(e.a), q = ex(e.b);
      bool sgn = e.isSigned();
      LLVMValueRef top = cv(uint64_t(1) << (w - 1));
      LLVMValueRef nx = sgn ? ne0(And(p.a, top)) : nullptr, ny = sgn ? ne0(And(q.a, top)) : nullptr;
      LLVMValueRef mx = sgn ? sel(nx, And(LLVMBuildNeg(B(), p.a, ""), m), p.a) : p.a;
      LLVMValueRef my = sgn ? sel(ny, And(LLVMBuildNeg(B(), q.a, ""), m), q.a) : q.a;
      LLVMValueRef zero = eq0(my);
      LLVMValueRef safe = sel(zero, cv(1), my);
      LLVMValueRef r;
      if (e.op == EOp::Div) {
        r = LLVMBuildUDiv(B(), mx, safe, "");
        if (sgn) r = sel(Xor(nx, ny), LLVMBuildNeg(B(), r, ""), r);
      } else {
        r = LLVMBuildURem(B(), mx, safe, "");
        if (sgn) r = sel(nx, LLVMBuildNeg(B(), r, ""), r);
      }
      return arith(Or(ne0(Or(p.b, q.b)), zero), r, w);
    }
    case EOp::Lt:
    case EOp::Le:
    case EOp::Gt:
    case EOp::Ge: {
      if (e.c == 2) {
        LLVMValueRef p = rex(e.a), q = rex(e.b);
        LLVMRealPredicate pred = e.op == EOp::Lt   ? LLVMRealOLT
                                 : e.op == EOp::Le ? LLVMRealOLE
                                 : e.op == EOp::Gt ? LLVMRealOGT
                                                   : LLVMRealOGE;
        return Val{zext(LLVMBuildFCmp(B(), pred, p, q, "")), cv(0)};
      }
      Val p = ex(e.a), q = ex(e.b);
      uint32_t wo = img.exprs[e.a].width;
      bool sgn = e.c == 1;
      LLVMValueRef pa = sgn ? sext(p.a, wo) : p.a, qa = sgn ? sext(q.a, wo) : q.a;
      LLVMIntPredicate pred = e.op == EOp::Lt   ? (sgn ? LLVMIntSLT : LLVMIntULT)
                              : e.op == EOp::Le ? (sgn ? LLVMIntSLE : LLVMIntULE)
                              : e.op == EOp::Gt ? (sgn ? LLVMIntSGT : LLVMIntUGT)
                                                : (sgn ? LLVMIntSGE : LLVMIntUGE);
      LLVMValueRef r = zext(LLVMBuildICmp(B(), pred, pa, qa, ""));
      LLVMValueRef unk = ne0(Or(p.b, q.b));
      return Val{sel(unk, cv(1), r), sel(unk, cv(1), cv(0))};
    }
    case EOp::Eq:
    case EOp::Ne: {
      if (e.c == 2) {
        LLVMValueRef r = LLVMBuildFCmp(B(), e.op == EOp::Eq ? LLVMRealOEQ : LLVMRealUNE, rex(e.a), rex(e.b), "");
        return Val{zext(r), cv(0)};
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
      return Val{zext(same), cv(0)};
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
        zero = ne0(And(And(Not(v.a), Not(v.b)), cv(mo)));
        one = And(Not(zero), eq0(v.b));
      } else if (e.op == EOp::RedOr || e.op == EOp::RedNor) {
        truth(v, one, zero);
      } else {
        LLVMValueRef known = eq0(v.b);
        LLVMTypeRef ty = vt;
        LLVMValueRef ctpop = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID("llvm.ctpop", 10), &ty, 1);
        LLVMValueRef args[] = {v.a};
        LLVMValueRef pop = LLVMBuildCall2(B(), LLVMFunctionType(x.i64, &ty, 1, 0), ctpop, args, 1, "");
        LLVMValueRef odd = ne0(And(pop, cv(1)));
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
      LLVMValueRef big = LLVMBuildICmp(B(), LLVMIntUGE, n.a, cv(w), "");
      LLVMValueRef amt = sel(LLVMBuildICmp(B(), LLVMIntUGT, n.a, cv(63), ""), cv(63), n.a);
      Val r;
      if (e.op == EOp::Shl || e.op == EOp::AShl) {
        r = Val{sel(big, cv(0), And(LLVMBuildShl(B(), v.a, amt, ""), m)),
                sel(big, cv(0), And(LLVMBuildShl(B(), v.b, amt, ""), m))};
      } else if (e.op == EOp::AShr && e.isSigned()) {
        r = Val{And(LLVMBuildAShr(B(), sext(v.a, w), amt, ""), m), And(LLVMBuildAShr(B(), sext(v.b, w), amt, ""), m)};
      } else {
        r = Val{sel(big, cv(0), LLVMBuildLShr(B(), v.a, amt, "")), sel(big, cv(0), LLVMBuildLShr(B(), v.b, amt, ""))};
      }
      return Val{sel(unk, m, r.a), sel(unk, m, r.b)};
    }
    case EOp::PartSel: {
      Val v = ex(e.a);
      int64_t lo = static_cast<int32_t>(e.b);
      uint32_t wb = img.exprs[e.a].width;
      if (lo >= 0 && lo + int64_t(w) <= int64_t(wb)) {
        LLVMValueRef s = cv(static_cast<uint64_t>(lo));
        return Val{And(LLVMBuildLShr(B(), v.a, s, ""), m), And(LLVMBuildLShr(B(), v.b, s, ""), m)};
      }
      return select(v, cv(static_cast<uint64_t>(lo)), w, wb);
    }
    case EOp::IdxPartSel: {
      Val v = ex(e.a);
      LLVMValueRef known;
      LLVMValueRef i = index(e.b, known);
      elab::Dim d = elab::dimAt(img.extra, e.c);
      bool down = img.extra[e.c + 4] != 0;
      LLVMValueRef low = down ? LLVMBuildSub(B(), i, cv(w - 1), "") : i;
      LLVMValueRef off = d.left >= d.right ? LLVMBuildSub(B(), low, cv(static_cast<uint64_t>(d.right)), "")
                                           : LLVMBuildSub(B(), cv(static_cast<uint64_t>(d.right)),
                                                          LLVMBuildAdd(B(), low, cv(w - 1), ""), "");
      Val r = select(v, off, w, img.exprs[e.a].width);
      return Val{sel(known, r.a, m), sel(known, r.b, m)};
    }
    case EOp::ReadElem: {
      uint32_t o = rep(e.a);
      const elab::Decl& d = img.objects[o];
      auto [elem, good] = element(o, e.b);
      if (xp && isDerived(o)) {
        if (uint32_t fixed; dig::constantElement(img, o, e.b, fixed))
          return fixed < d.count ? readExpress(o, fixed) : Val{m, m};
        Val v = readExpress(o, elem);
        return Val{sel(good, v.a, m), sel(good, v.b, m)};
      }
      if (!lanes) touch(o, elem);
      LLVMValueRef cell = elementCell(o, elem);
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
        return Val{And(t, m), cv(0)};
      }
      if (sys == dig::Sys::Random) {
        if (xp) return Val{drawn(draws.at(id)), c64(0)};
        LLVMValueRef buf = alloca2(), args[] = {h, exprId(id), buf};
        LLVMBuildCall2(B(), evalTy, evalFn, args, 3, "");
        return Val{LLVMBuildLoad2(B(), x.i64, buf, ""), LLVMBuildLoad2(B(), x.i64, at(buf, 8), "")};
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
      LLVMValueRef inRange = And(LLVMBuildICmp(B(), LLVMIntSGE, idx, cv(static_cast<uint64_t>(lo)), ""),
                                 LLVMBuildICmp(B(), LLVMIntSLE, idx, cv(static_cast<uint64_t>(hi)), ""));
      LLVMValueRef off = d.left >= d.right ? LLVMBuildSub(B(), idx, cv(static_cast<uint64_t>(d.right)), "")
                                           : LLVMBuildSub(B(), cv(static_cast<uint64_t>(d.right)), idx, "");
      LLVMValueRef safe = sel(inRange, And(off, cv(63)), cv(0));
      LLVMValueRef bitA = And(LLVMBuildLShr(B(), v.a, safe, ""), cv(1)),
                   bitB = And(LLVMBuildLShr(B(), v.b, safe, ""), cv(1));
      LLVMValueRef good = And(inRange, eq0(i.b));
      return Val{sel(good, bitA, cv(1)), sel(good, bitB, cv(1))};
    }
    case EOp::Concat: {
      LLVMValueRef a = cv(0), b = cv(0);
      uint32_t n = img.extra[e.a];
      for (uint32_t k = 0; k < n; ++k) {
        uint32_t p = img.extra[e.a + 1 + k];
        uint32_t wp = img.exprs[p].width;
        Val v = ex(p);
        if (k) {
          a = LLVMBuildShl(B(), a, cv(wp), "");
          b = LLVMBuildShl(B(), b, cv(wp), "");
        }
        a = Or(a, v.a);
        b = Or(b, v.b);
      }
      return Val{a, b};
    }
    case EOp::Resolve: {  // (as elab::ExprEval::evalVec)
      const LLVMValueRef all = cv(e.width >= 64 ? ~uint64_t(0) : (uint64_t(1) << e.width) - 1), zero = cv(0);
      LLVMValueRef s0 = zero, s1 = zero, p0 = zero, p1 = zero;
      auto Not1 = [&](LLVMValueRef v) {
        return LLVMBuildXor(B(), v, all, "");
      };
      for (uint32_t i = 0; i < img.extra[e.a]; i += 2) {
        const uint32_t en = img.extra[e.a + 2 + i];
        const Val v = ex(img.extra[e.a + 1 + i]);
        LLVMValueRef one = And(v.a, Not1(v.b)), nil = Not1(Or(v.a, v.b)), x1 = And(v.a, v.b);
        if (img.exprs[en].op == EOp::Empty) {
          s1 = Or(s1, one), s0 = Or(s0, nil), p0 = Or(p0, x1), p1 = Or(p1, x1);
          continue;
        }
        const Val g = ex(en);  // (one bit, for all of the value)
        auto spread = [&](LLVMValueRef bit) {
          return And(LLVMBuildSub(B(), zero, bit, ""), all);
        };
        LLVMValueRef on = spread(And(g.a, LLVMBuildXor(B(), g.b, cv(1), ""))), dim = spread(g.b);
        s1 = Or(s1, And(on, one)), s0 = Or(s0, And(on, nil));
        p1 = Or(p1, Or(And(on, v.b), And(dim, Not1(nil)))), p0 = Or(p0, Or(And(on, v.b), And(dim, Not1(one))));
      }
      LLVMValueRef one = And(s1, Not1(Or(s0, p0))), nil = And(s0, Not1(Or(s1, p1))),
                   none = Not1(Or(Or(s0, s1), Or(p0, p1)));
      if (e.c == 1) one = Not1(Or(s0, p0)), none = zero;
      if (e.c == 2) nil = Not1(Or(s1, p1)), none = zero;
      if (e.c == 3) nil = s0;
      if (e.c == 4) one = s1;
      LLVMValueRef x1 = Not1(Or(Or(one, nil), none));
      return Val{Or(one, x1), Or(none, x1)};
    }
    case EOp::Repl: {
      Val v = ex(e.b);
      uint32_t wi = img.exprs[e.b].width;
      LLVMValueRef a = cv(0), b = cv(0);
      for (uint32_t k = 0; k < e.a; ++k) {
        if (k) {
          a = LLVMBuildShl(B(), a, cv(wi), "");
          b = LLVMBuildShl(B(), b, cv(wi), "");
        }
        a = Or(a, v.a);
        b = Or(b, v.b);
      }
      return Val{a, b};
    }
    default: return fallback(id);
  }
}

LLVMValueRef Gen::rex(uint32_t id) {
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
    default: {  // $realtime
      LLVMValueRef args[] = {h};
      return LLVMBuildCall2(B(), realtimeTy, realtimeFn, args, 1, "");
    }
  }
}

Val Gen::fallback(uint32_t id) {
  ++evaluatedExprs;
  LLVMValueRef buf = alloca2();
  LLVMValueRef args[] = {h, exprId(id), buf};
  LLVMBuildCall2(B(), evalTy, evalFn, args, 3, "");
  return Val{LLVMBuildLoad2(B(), x.i64, buf, "a"), LLVMBuildLoad2(B(), x.i64, at(buf, 8), "b")};
}

LLVMValueRef Gen::cond(uint32_t id) {
  if (condCompiled(id)) {
    LLVMValueRef one, zero;
    truthOf(id, one, zero);
    return one;
  }
  LLVMValueRef args[] = {h, exprId(id)};
  return LLVMBuildICmp(B(), LLVMIntNE, LLVMBuildCall2(B(), condTy, condFn, args, 2, ""), x.ci32(0), "");
}

}  // namespace vams::be::digital
