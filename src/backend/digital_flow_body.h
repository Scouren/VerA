// Code for the statements and the logic of a design, one value after the other (digital_flow.cpp
// makes programs of it).
//
// A value is an integer of its own size (a bit, 32, 64 bits, whole words above), with every
// bit above its width clear. `if` and `case` stay branches: LLVM turns the short ones into
// selects. Logic is evaluated once, under all the conditions that everybody who reads it is under.
//
// Exact as the kernels of digital_cycle.cpp are: a value has a second plane `b` of its unknown
// bits, null where the text shows that no bit can be unknown. There are two versions. The other
// than the slow one has a single bit `u` in place of `b`: some bit may be unknown (a memory word
// has one, an index is out of range). A cycle in which that reaches a register, a memory or a
// decision does not happen there (`bail`). The slow one has both planes of everything.
#pragma once
#include <bit>

#include "digital_design.h"

namespace vams::be::cyc {

struct V {
  LLVMValueRef a = nullptr, b = nullptr;  // b null: every bit known
  uint32_t w = 1;
  LLVMValueRef u = nullptr;    // fast version, in place of b: whether some bit is unknown
  LLVMValueRef mem = nullptr;  // a wide one: where it lies in memory too, for as long as the function runs (eight bytes
                               // more can be read)
  LLVMValueRef z = nullptr;    // fast version: the bits that are z, known to be so (`exZ`; elsewhere they count as
                               // unknown); `a` is 0 there
};
inline uint32_t wordsOf(uint32_t w) {
  return (w + 63) / 64;
}
inline uint32_t cellBytes(uint32_t w) {
  return w <= 8 ? 1 : w <= 16 ? 2 : w <= 32 ? 4 : 8 * wordsOf(w);
}  // in memory

struct FlowBody {
  Unit& x;
  const Kernel& k;
  Design& d;
  const Shape& c;
  Uniforms& uniforms;
  FlowKernel out;

  struct Reg {
    uint32_t ref = kNone32, w = 1, at = 0, plane = 0;  // places in the state: of the value, of its unknown bits
  };
  struct Mem {
    uint32_t ref = kNone32, w = 1, stride = 1, depth = 0;
    uint64_t at = 0, plane = 0;
  };
  std::vector<Reg> regs;
  std::vector<Mem> mems;
  std::vector<uint32_t> regOf, memOf;  // per ref

  FlowBody(Unit& unit, Design& design, const Shape& shape, Uniforms& u)
      : x(unit), k(design.k), d(design), c(shape), uniforms(u) {}

  // ---- integers ----
  LLVMBuilderRef B() const { return x.b; }
  LLVMTypeRef intTy(uint32_t bits) const { return LLVMIntTypeInContext(x.c, bits); }
  static uint32_t bitsFor(uint32_t w) { return w == 1 ? 1 : w <= 32 ? 32 : 64 * wordsOf(w); }
  LLVMTypeRef ty(uint32_t w) const { return intTy(bitsFor(w)); }
  LLVMValueRef num(uint32_t w, uint64_t v) const { return LLVMConstInt(ty(w), v, 0); }
  LLVMValueRef onesOf(uint32_t w) const { return onesIn(w, w); }
  LLVMValueRef onesIn(uint32_t n, uint32_t w) const {  // the n lowest bits, in the type of width w
    const uint32_t t = bitsFor(w);
    std::vector<uint64_t> words((t + 63) / 64, 0);
    for (uint32_t i = 0; i < words.size(); ++i)
      words[i] = n >= 64 * (i + 1) ? ~uint64_t(0) : n > 64 * i ? ones(n - 64 * i) : 0;
    if (t < 64) words[0] &= ones(t);
    return LLVMConstIntOfArbitraryPrecision(intTy(t), static_cast<unsigned>(words.size()), words.data());
  }
  LLVMValueRef literal(const uint64_t* p, uint32_t w) const {
    std::vector<uint64_t> words(p, p + wordsOf(w));
    if (w % 64) words.back() &= ones(w % 64);
    return LLVMConstIntOfArbitraryPrecision(ty(w), static_cast<unsigned>(words.size()), words.data());
  }
  static bool zero(LLVMValueRef v) { return LLVMIsConstant(v) && LLVMIsNull(v); }
  static bool full(LLVMValueRef v) { return LLVMIsConstant(v) && v == LLVMConstAllOnes(LLVMTypeOf(v)); }
  LLVMValueRef And(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildAnd(B(), p, q, ""); }
  LLVMValueRef Or(LLVMValueRef p, LLVMValueRef q) { return !p ? q : !q ? p : LLVMBuildOr(B(), p, q, ""); }
  LLVMValueRef Xor(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildXor(B(), p, q, ""); }
  LLVMValueRef Not(LLVMValueRef p, uint32_t w) { return Xor(p, onesOf(w)); }  // of a value of width w
  LLVMValueRef cut(LLVMValueRef p, uint32_t w) {
    return bitsFor(w) == w ? p : And(p, onesOf(w));
  }                                                            // the bits above w cleared
  LLVMValueRef fit(LLVMValueRef p, uint32_t w, uint32_t to) {  // zero-extended, or cut
    if (!p || w == to) return p;
    LLVMTypeRef t = ty(to);
    if (to > w) return bitsFor(w) == bitsFor(to) ? p : LLVMBuildZExt(B(), p, t, "");
    if (bitsFor(w) != bitsFor(to)) p = LLVMBuildTrunc(B(), p, t, "");
    return cut(p, to);
  }
  LLVMValueRef sext(LLVMValueRef p, uint32_t w) {  // sign-extended to its whole integer
    const uint32_t t = bitsFor(w);
    if (t == w) return p;
    LLVMValueRef s = LLVMConstInt(intTy(t), t - w, 0);
    return LLVMBuildAShr(B(), LLVMBuildShl(B(), p, s, ""), s, "");
  }
  LLVMValueRef cmp(LLVMIntPredicate p, LLVMValueRef a, LLVMValueRef b) { return LLVMBuildICmp(B(), p, a, b, ""); }
  LLVMValueRef nonzero(LLVMValueRef p) {
    return !p ? num(1, 0) : LLVMTypeOf(p) == x.i1 ? p : cmp(LLVMIntNE, p, LLVMConstNull(LLVMTypeOf(p)));
  }
  LLVMValueRef sel(LLVMValueRef m, LLVMValueRef t, LLVMValueRef f) {
    return t == f || full(m) ? t : zero(m) ? f : LLVMBuildSelect(B(), m, t, f, "");
  }
  LLVMValueRef selPlane(LLVMValueRef m, LLVMValueRef t, LLVMValueRef f, uint32_t w) {  // null: all 0
    if (!t && !f) return nullptr;
    return sel(m, t ? t : num(w, 0), f ? f : num(w, 0));
  }

  // ---- values ----
  V lit(uint64_t a, uint32_t w) { return V{num(w, a & ones(w)), nullptr, w}; }
  V unknown(uint32_t w) { return slow ? V{onesOf(w), onesOf(w), w} : V{onesOf(w), nullptr, w, num(1, 1)}; }
  V zed(uint32_t w) { return slow ? V{num(w, 0), onesOf(w), w} : unknown(w); }
  V resized(V v, uint32_t to) {
    V r{fit(v.a, v.w, to), fit(v.b, v.w, to), to, v.u};
    if (v.z) r.z = fit(v.z, v.w, to);
    return r;
  }
  V plain(V v) {  // a z is unknown to who does not ask for it
    if (v.z) v.u = Or(v.u, nonzero(v.z)), v.z = nullptr;
    return v;
  }
  V extended(V v, uint32_t to, bool sgn) {
    if (!sgn || to <= v.w) return resized(v, to);
    auto ext = [&](LLVMValueRef p) -> LLVMValueRef {
      if (!p) return nullptr;
      p = v.w == 1 ? LLVMBuildSExt(B(), p, ty(to), "") : sext(p, v.w);
      if (v.w > 1 && bitsFor(v.w) != bitsFor(to)) p = LLVMBuildSExt(B(), p, ty(to), "");
      return cut(p, to);
    };
    return V{ext(v.a), ext(v.b), to, v.u};
  }
  LLVMValueRef up(LLVMValueRef p, uint32_t by) {
    return by ? LLVMBuildShl(B(), p, LLVMConstInt(LLVMTypeOf(p), by, 0), "") : p;
  }
  LLVMValueRef down(LLVMValueRef p, uint32_t by) {
    return by ? LLVMBuildLShr(B(), p, LLVMConstInt(LLVMTypeOf(p), by, 0), "") : p;
  }
  V concat(V hi, V lo) {
    const uint32_t w = hi.w + lo.w;
    auto join = [&](LLVMValueRef h, LLVMValueRef l) -> LLVMValueRef {
      if (!h && !l) return nullptr;
      LLVMValueRef r = l ? fit(l, lo.w, w) : nullptr;
      return h ? Or(r, up(fit(h, hi.w, w), lo.w)) : r;
    };
    return V{join(hi.a, lo.a), join(hi.b, lo.b), w, Or(hi.u, lo.u)};
  }
  V part(V v, uint32_t lo, uint32_t w) {  // inside v
    if (lo == 0) return resized(v, w);
    auto piece = [&](LLVMValueRef p) -> LLVMValueRef {
      if (!p) return nullptr;
      p = down(p, lo);
      if (bitsFor(v.w) != bitsFor(w)) p = LLVMBuildTrunc(B(), p, ty(w), "");
      return lo + w == v.w ? p : cut(p, w);
    };
    V r{piece(v.a), piece(v.b), w, v.u};
    if (v.z) r.z = piece(v.z);
    return r;
  }
  V bitsOf(V v, int64_t lo, uint32_t w) { return lo == 0 && w == v.w ? v : bitsWithin(*this, v, lo, w); }
  V select(LLVMValueRef m, V t, V f) {
    return V{sel(m, t.a, f.a), selPlane(m, t.b, f.b, t.w), t.w, selPlane(m, t.u, f.u, 1)};
  }
  void truth(V v, LLVMValueRef& one, LLVMValueRef& zeroBit) {
    if (!v.b) {
      one = nonzero(v.a), zeroBit = Not(one, 1);
      return;
    }
    one = nonzero(And(v.a, Not(v.b, v.w)));
    zeroBit = Not(nonzero(Or(v.a, v.b)), 1);
  }
  V bit3(LLVMValueRef one, LLVMValueRef zeroBit) {  // neither: x
    LLVMValueRef nz = Not(zeroBit, 1);
    return V{nz, And(nz, Not(one, 1)), 1};
  }
  V orX(LLVMValueRef r, LLVMValueRef unk, uint32_t w) {  // r, or x in all bits where `unk`
    if (!unk || zero(unk)) return V{r, nullptr, w};
    if (!slow) return V{r, nullptr, w, unk};
    return V{sel(unk, onesOf(w), r), sel(unk, onesOf(w), num(w, 0)), w};
  }
  LLVMValueRef unknownIn(V p) { return !slow ? p.u : p.b ? nonzero(p.b) : nullptr; }
  LLVMValueRef unknownIn(V p, V q) { return Or(unknownIn(p), unknownIn(q)); }
  // Something hangs on v that an unknown bit would decide otherwise: that is for the slow version.
  V decided(V v) {
    if (v.u) giveUp(std::exchange(v.u, nullptr));
    return v;
  }

  // ---- the function being generated ----
  LLVMValueRef fn = nullptr, st = nullptr, uni = nullptr;
  LLVMBasicBlockRef allocas = nullptr;    // ends when the function is done
  std::vector<LLVMValueRef> cur, curB;    // per register: where its value of this cycle is, and its unknown bits (slow)
  std::vector<LLVMValueRef> next, nextB;  // ... and that of the next one (the same place, or another); fast: nextB is a
                                          // flag, made when some are unknown
  struct Reads {                          // what the function depends on
    std::set<uint32_t> regs, mems, inputs /* Uniforms */, wires /* units */;
  } reads;
  std::map<uint32_t, std::vector<uint32_t>> wires;  // units whose values are kept in the state, a place per driver
                                                    // (`wireAt` + wirePlanes: of the unknown bits)
  uint32_t wirePlanes = 0;
  std::map<uint32_t, std::vector<uint32_t>>
      kept;  // ... of them the units that may keep their value (Plan::holds): always there
  const std::vector<uint32_t>* keeps = nullptr;  // `run` is for such a unit
  std::set<uint32_t> making;                     // the units whose value the function makes, though they have a place
  std::vector<V> old;                            // ... its value of this cycle, loaded before it is written
  std::vector<uint8_t> wrote, late;              // ... written so far; read after that (found by a trial run)
  bool slow = false, trial = false;
  bool inView = false;   // a view is being made
  bool checked = false;  // fast, but the registers may have unknown bits: they are looked at
  bool inLoop = false;   // the statement stands in a loop that stays one
  std::map<uint32_t, FlowKernel::Say*>* asked =
      nullptr;  // the function only looks which of its system tasks (by statement; 0: any) the process comes to: it
                // writes nothing else
  LLVMValueRef bail = nullptr;  // an i1 cell: this cycle is not to be done here
  bool stops = false;           // ... something can set it
  struct Site {  // a write of a memory word, done at the end of the cycle: cells of this function, or of the state
    uint32_t mem = 0;
    LLVMValueRef on = nullptr, at = nullptr, a = nullptr, b = nullptr, bits = nullptr;  // bits null: all
  };
  std::function<Site(uint32_t mem, bool bits)> siteCells;  // where the next one is kept; null, or an empty one: here
  std::vector<Site> sites;
  std::set<uint32_t> direct;  // memories that a process writes with `=`: nobody else has to do with them

  LLVMBasicBlockRef block(const char* n = "") { return LLVMAppendBasicBlockInContext(x.c, fn, n); }
  bool open() const { return LLVMGetInsertBlock(B()) && !LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(B())); }
  void to(LLVMBasicBlockRef b) { LLVMPositionBuilderAtEnd(B(), b); }
  LLVMValueRef cell(LLVMTypeRef t, LLVMValueRef init) {  // a variable of the function; init: at its start
    LLVMBasicBlockRef was = LLVMGetInsertBlock(B());
    to(allocas);
    LLVMValueRef p = LLVMBuildAlloca(B(), t, "");
    if (init) LLVMBuildStore(B(), init, p);
    to(was);
    return p;
  }
  LLVMValueRef load(LLVMTypeRef t, LLVMValueRef p) { return LLVMBuildLoad2(B(), t, p, ""); }
  void store(LLVMValueRef v, LLVMValueRef p) { LLVMBuildStore(B(), v, p); }
  LLVMValueRef bytePtr(LLVMValueRef p, uint64_t off) {
    LLVMValueRef i = x.ci64(off);
    return LLVMBuildInBoundsGEP2(B(), x.i8, p, &i, 1, "");
  }
  LLVMValueRef loadCell(LLVMValueRef p, uint32_t w) {  // from the state
    LLVMTypeRef t = intTy(8 * cellBytes(w));
    LLVMValueRef v = load(t, p);
    LLVMSetAlignment(v, std::min(8u, cellBytes(w)));
    if (w == 1) return LLVMBuildTrunc(B(), v, x.i1, "");
    return t == ty(w) ? v : LLVMBuildZExt(B(), v, ty(w), "");
  }
  void storeCell(LLVMValueRef v, LLVMValueRef p, uint32_t w) {
    LLVMTypeRef t = intTy(8 * cellBytes(w));
    if (w == 1)
      v = LLVMBuildZExt(B(), v, t, "");
    else if (t != ty(w))
      v = LLVMBuildTrunc(B(), v, t, "");
    LLVMSetAlignment(LLVMBuildStore(B(), v, p), std::min(8u, cellBytes(w)));
  }
  void giveUp(LLVMValueRef when) {
    if (zero(when)) return;
    stops = true;
    store(Or(load(x.i1, bail), when), bail);
  }

  // ---- reading ----
  enum Context { InProcess = 0, InNet = 1 };
  enum Known : uint8_t { Unreached, None /* no value yet */, All, Some };
  struct Var {  // a variable a body assigns with =
    Ref ref;
    LLVMValueRef a, b;  // b: of the unknown bits, or (fast) whether there are any
    uint32_t w;
  };
  struct Body {
    Context where = InProcess;
    std::vector<Var> vars;
    std::map<Ref, uint32_t> at;  // their places there
    std::vector<uint8_t> now;    // per var, at this point (Known)
  };
  Body* body = nullptr;
  struct Seg {
    uint32_t lo;
    V v;
  };
  std::map<Ref, std::vector<Seg>> nets;
  std::set<uint32_t> evaluated, evaluating;

  uint32_t refOf(uint32_t o, uint32_t elem) const { return c.refN.at(Ref{o, elem}); }
  int varOf(Ref r) const {
    if (!body) return -1;
    auto it = body->at.find(r);
    return it == body->at.end() ? -1 : static_cast<int>(it->second);
  }
  V readVar(uint32_t i) {
    const Var& v = body->vars[i];
    LLVMValueRef b = body->now[i] == All ? nullptr : load(slow ? ty(v.w) : x.i1, v.b);
    return slow ? V{load(ty(v.w), v.a), b, v.w} : V{load(ty(v.w), v.a), nullptr, v.w, b};
  }
  V readRef(uint32_t o, uint32_t elem, int64_t lo, uint32_t w) {
    if (int i = varOf(Ref{o, elem}); i >= 0) return bitsOf(readVar(static_cast<uint32_t>(i)), lo, w);
    switch (d.cls[o]) {
      case Class::Net: return netBits(o, elem, lo, w);
      case Class::Local: return unknown(w);
      case Class::State: {
        const uint32_t r = regOf[refOf(o, elem)];
        if (wrote[r]) late[r] = 1;
        return bitsOf(old[r].a ? old[r] : loadReg(r), lo, w);
      }
      default: return bitsOf(external(o, elem), lo, w);
    }
  }
  V loadReg(uint32_t r) {
    reads.regs.insert(r);
    if (checked) return V{loadCell(cur[r], regs[r].w), nullptr, regs[r].w, nonzero(loadCell(curB[r], regs[r].w))};
    V v{loadCell(cur[r], regs[r].w), slow ? loadCell(curB[r], regs[r].w) : nullptr, regs[r].w};
    if (!slow && v.w > kWideV && !mineRegs.contains(r)) v.mem = cur[r];
    return v;
  }
  static constexpr uint32_t kWideV = 128;
  std::set<uint32_t> mineRegs;  // the registers that the function being made writes
  V external(uint32_t o, uint32_t elem) {
    const uint32_t w = k.objects[o].width;
    const uint32_t u = uniforms.of(k.objRt[o].slot + elem, o, w, body ? body->where : InNet);
    for (uint32_t n = 0; n < wordsOf(w); ++n) {
      out.reads.insert(u + n), reads.inputs.insert(u + n);
      if (!inView) uniforms.hard.insert(u + n);
    }
    LLVMValueRef i = x.ci64(u), p = LLVMBuildInBoundsGEP2(B(), x.i64, uni, &i, 1, "");
    LLVMValueRef v = load(w > 64 ? ty(w) : x.i64, p), b = nullptr;
    if (w > 64) LLVMSetAlignment(v, 8);
    for (uint32_t n = 0; n < wordsOf(w) && (slow || checked); ++n) {  // the unknown bits lie the other way round
      LLVMValueRef j = x.ci64(~uint64_t(u + n)), one = load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, uni, &j, 1, ""));
      if (w <= 64)
        b = one;
      else
        one = fit(one, 64, w), b = n ? Or(b, up(one, 64 * n)) : one;
    }
    if (w <= 32) v = LLVMBuildTrunc(B(), v, ty(w), ""), b = b ? LLVMBuildTrunc(B(), b, ty(w), "") : b;
    return checked ? V{v, nullptr, w, nonzero(b)} : V{v, b, w};
  }
  V netBits(uint32_t o, uint32_t elem, int64_t lo, uint32_t w) { return plain(netBitsZ(o, elem, lo, w)); }
  V netBitsZ(uint32_t o, uint32_t elem, int64_t lo, uint32_t w) {
    if (lo < 0 || lo + int64_t(w) > int64_t(k.objects[o].width))
      return bitsOf(netBits(o, elem, 0, k.objects[o].width), lo, w);
    for (uint32_t u : d.drivers[o])
      if (c.drives(u, o, elem, lo, w)) unit(u);
    std::vector<Seg> parts = piecesWithin(nets[Ref{o, elem}], lo, w);
    if (parts.size() == 1 && parts[0].lo <= lo && parts[0].lo + parts[0].v.w >= lo + w)
      return part(parts[0].v, static_cast<uint32_t>(lo) - parts[0].lo, w);
    for (Seg& s : parts) s.v = plain(s.v);
    if (!slow && w > kWideV && w == k.objects[o].width &&
        parts.size() > 1) {  // whole bytes side by side: put together in memory
      uint32_t next1 = 0;
      for (const Seg& s : parts) next1 = s.lo == next1 && s.v.w % 8 == 0 ? next1 + s.v.w : UINT32_MAX;
      if (next1 == w) {
        LLVMValueRef p = cell(LLVMArrayType2(x.i64, wordsOf(w) + 1), nullptr);
        V r;
        r.w = w, r.mem = p;
        for (const Seg& s : parts) {
          LLVMValueRef v = LLVMTypeOf(s.v.a) == intTy(s.v.w) ? s.v.a : LLVMBuildTrunc(B(), s.v.a, intTy(s.v.w), "");
          LLVMSetAlignment(LLVMBuildStore(B(), v, bytePtr(p, s.lo / 8)), 1);
          r.u = Or(r.u, s.v.u);
        }
        r.a = loadCell(p, w);
        return r;
      }
    }
    return joined(*this, parts, lo, w);
  }
  void unit(uint32_t u) {
    if (evaluated.count(u)) return;
    if (auto it = wires.find(u);
        it != wires.end() &&
        (!making.count(u) || evaluating.count(u))) {  // somebody else has (or it reads what it was)
      reads.wires.insert(u);
      const std::vector<Driver> all = given(u);
      for (size_t i = 0; i < all.size(); ++i) {
        const Driver& r = all[i];
        nets[Ref{k.rep(r.obj), r.elem}].push_back(
            Seg{static_cast<uint32_t>(r.lo),
                V{loadCell(bytePtr(st, it->second[i]), r.width),
                  slow ? loadCell(bytePtr(st, it->second[i] + wirePlanes), r.width) : nullptr, r.width,
                  checked ? nonzero(loadCell(bytePtr(st, it->second[i] + wirePlanes), r.width)) : nullptr,
                  !slow && r.width > kWideV ? bytePtr(st, it->second[i]) : nullptr}});
      }
      evaluated.insert(u);
      return;
    }
    if (!evaluating.insert(u).second) throw Refuse{"a loop of combinational logic", kNone32, true};
    Body mine, *outer = body;
    mine.where = InNet;
    body = &mine;
    const Plan::Unit& un = k.plan.units[u];
    if (un.proc) {
      const Code& code = d.codeOf(un.id);
      const uint32_t outside = std::exchange(running, bodyOf.at(u));
      evaluateAt(0);
      keeps = d.holds(u) ? &kept.at(u) : nullptr;
      run(code, nullptr);
      running = outside;
      for (uint32_t i = 0; i < mine.vars.size(); ++i) nets[mine.vars[i].ref].push_back(Seg{0, readVar(i)});
    } else {
      const ContAssign& a = k.assigns[un.id];
      uint32_t pos = k.lvals[a.lval].width;
      V v = resized(exZ(a.expr), pos);
      for (uint32_t x1 : a.drivers) {
        const Driver& r = k.drivers[x1];
        pos -= r.width;
        nets[Ref{k.rep(r.obj), r.elem}].push_back(Seg{static_cast<uint32_t>(r.lo), part(v, pos, r.width)});
      }
    }
    body = outer;
    evaluated.insert(u);
  }

  // ---- which statement needs which logic ----
  // The nets an expression reads, bit by bit as `ex` reads them.
  template <class Fn>
  void demand(uint32_t id, Fn&& unitOf) {
    const Expr& e = k.exprs[id];
    auto net = [&](uint32_t o, uint32_t elem, int64_t lo, uint32_t w) {
      if (d.cls[o] != Class::Net) return;
      if (lo < 0 || lo + int64_t(w) > int64_t(k.objects[o].width)) lo = 0, w = k.objects[o].width;
      for (uint32_t u : d.drivers[o])
        if (c.drives(u, o, elem, lo, w)) unitOf(u, o, elem);
    };
    auto list = [&](uint32_t at) {
      for (uint32_t i = 0; i < k.extra[at]; ++i) demand(k.extra[at + 1 + i], unitOf);
    };
    uint32_t o, elem;
    switch (e.op) {
      case EOp::Const: return;
      case EOp::Read: return net(k.rep(e.a), 0, 0, e.width);
      case EOp::ReadElem:
        o = k.rep(e.a);
        if (d.memory[o]) return list(e.b);
        if (d.varies(o, e.b)) {
          for (uint32_t i = 0; i < k.objects[o].count; ++i) net(o, i, 0, e.width);
          return list(e.b);
        }
        d.element(o, e.b, elem);
        if (elem < k.objects[o].count) net(o, elem, 0, e.width);
        return;
      case EOp::PartSel:
        if (c.direct(e.a, o, elem)) return net(o, elem, static_cast<int32_t>(e.b), e.width);
        return demand(e.a, unitOf);
      case EOp::BitSel: {
        int64_t at;
        if (Design::constant(k, e.b, at) && c.direct(e.a, o, elem))
          return net(o, elem, at == INT64_MIN ? -1 : elab::dimAt(k.extra, e.c).offset(at), 1);
        return demand(e.a, unitOf), demand(e.b, unitOf);
      }
      case EOp::Concat:
      case EOp::Resolve: return list(e.a);
      case EOp::SysCall: return list(e.b);
      case EOp::Repl: return demand(e.b, unitOf);
      case EOp::Neg:
      case EOp::BitNot:
      case EOp::LogNot:
      case EOp::RedAnd:
      case EOp::RedNand:
      case EOp::RedOr:
      case EOp::RedNor:
      case EOp::RedXor:
      case EOp::RedXnor:
      case EOp::Resize: return demand(e.a, unitOf);
      case EOp::Cond: demand(e.c, unitOf); [[fallthrough]];
      default: demand(e.a, unitOf), demand(e.b, unitOf);
    }
  }
  template <class Fn>
  void demandLval(uint32_t id, Fn&& unitOf) {
    const LVal& l = k.lvals[id];
    if (l.op == LOp::Concat) {
      for (uint32_t i = 0; i < k.extra[l.a]; ++i) demandLval(k.extra[l.a + 1 + i], unitOf);
      return;
    }
    if (l.index != kNone32)
      for (uint32_t i = 0; i < k.extra[l.index]; ++i) demand(k.extra[l.index + 1 + i], unitOf);
    if (l.op == LOp::Bit || l.op == LOp::IdxPart) demand(l.a, unitOf);
  }
  template <class Fn>
  void demandInstr(const Code& code, const Instr& in, Fn&& unitOf) {
    switch (in.op) {
      case SOp::Assign:
      case SOp::AssignNB: demand(in.b, unitOf), demandLval(in.a, unitOf); break;
      case SOp::JumpIfNot: demand(in.b, unitOf); break;
      case SOp::Case:
        demand(in.a, unitOf);
        for (uint32_t i = 0; i < code.caseTables[in.b][0]; i += 2) demand(code.caseTables[in.b][1 + i], unitOf);
        break;
      case SOp::SysTask:  // (what `asked` evaluates of it, while its function is made)
        if (asked)
          for (auto& [pc, s] : *asked)
            if (pc && &in == &code.ins[pc])
              for (const auto& a : s->args) demand(a[0], unitOf);
        break;
      default: break;
    }
  }
  // Where in the bodies of the function being made each unit is evaluated: before a statement that
  // every way to those who read it passes.
  struct Place {
    uint32_t text = 0, pc = 0;  // of `texts`; pc 0: before all of it
    auto operator<=>(const Place&) const = default;
  };
  struct Text {
    const Code* code = nullptr;   // null: the function itself
    uint32_t unit = kNone32;      // it is this unit's body
    std::vector<uint32_t> above;  // per statement: the nearest one that every way to it passes
  };
  struct Reader {
    Place place;
    uint32_t unit = kNone32;  // its expression; else a statement at `place`
  };
  std::vector<Text> texts;
  std::map<uint32_t, uint32_t> bodyOf;                // unit -> its text
  std::map<uint32_t, uint32_t> processText;           // process -> its text
  std::map<uint32_t, std::vector<Reader>> readersOf;  // unit -> who reads it
  std::map<uint32_t, Place> placeOf;
  std::map<Place, std::vector<uint32_t>> unitsAt;
  std::vector<uint32_t> inputsFirst;  // the units, each after what it reads
  uint32_t running = 0;               // the text whose statements are being made
  void forgetNeeds() {
    texts.assign(1, Text{}), bodyOf.clear(), processText.clear(), readersOf.clear(), placeOf.clear(), unitsAt.clear(),
        inputsFirst.clear();
    running = 0;
  }
  std::set<Ref> readOut;  // while `collecting`: what of a unit's variables somebody else reads
  bool collecting = false, filtered = false;
  // What of unit u has a place in the state when it is shared: not the loop variables and flags of an `always` block.
  std::vector<Driver> given(uint32_t u) {
    std::vector<Driver> all = d.drivenBy(u);
    if (filtered && k.plan.units[u].proc && !d.holds(u) && !d.sticks(u))
      std::erase_if(all, [&](const Driver& r) { return !readOut.contains(Ref{k.rep(r.obj), r.elem}); });
    return all;
  }
  void needUnit(uint32_t u, Reader by) {
    auto [it, isNew] = readersOf.try_emplace(u);
    it->second.push_back(by);
    if (!isNew) return;
    const Plan::Unit& un = k.plan.units[u];
    if (wires.count(u) && !making.count(u)) {
    } else if (!un.proc) {
      demand(k.assigns[un.id].expr, [&](uint32_t v, uint32_t o, uint32_t elem) {
        if (collecting) readOut.insert(Ref{o, elem});
        needUnit(v, Reader{{}, u});
      });
    } else {
      bodyOf[u] = needText(d.codeOf(un.id), u);
      if (d.listed(u))  // it looks at what it waits for (Flow::listed), before all else
        for (const EventItem& i : d.itemsOf(un.id))
          demand(i.expr, [&](uint32_t v, uint32_t o, uint32_t elem) {
            if (collecting) readOut.insert(Ref{o, elem});
            needUnit(v, Reader{{0, 0}, kNone32});
          });
    }
    inputsFirst.push_back(u);
  }
  uint32_t needText(const Code& code, uint32_t unit1) {
    const uint32_t number = static_cast<uint32_t>(texts.size());
    texts.push_back(Text{&code, unit1, {}});
    const std::set<Ref> own = assigned(code);
    for (uint32_t pc = 1; pc + 1 < code.ins.size(); ++pc)
      demandInstr(code, code.ins[pc], [&](uint32_t u, uint32_t o, uint32_t elem) {
        if (own.contains(Ref{o, elem})) return;
        if (collecting) readOut.insert(Ref{o, elem});
        needUnit(u, Reader{{number, pc}, kNone32});
      });
    return number;
  }
  void needProcess(uint32_t pi) { processText[pi] = needText(d.codeOf(pi), kNone32); }
  void needHere(uint32_t u) { needUnit(u, Reader{{0, 0}, kNone32}); }
  // The nearest statement that every way to pc `a` and to pc `b` passes.
  uint32_t meet(Text& t, uint32_t a, uint32_t b) {
    if (t.above.empty()) {
      const size_t n = t.code->ins.size();
      t.above.assign(n, kNone32);
      t.above[1] = 0;
      auto from = [&](uint32_t pc, uint32_t to) {
        if (to >= n) return;
        if (t.above[to] == kNone32) {
          t.above[to] = pc;
          return;
        }
        uint32_t x1 = t.above[to], y1 = pc;  // (jumps go forward: what is above has a smaller number)
        while (x1 != y1) x1 > y1 ? x1 = t.above[x1] : y1 = t.above[y1];
        t.above[to] = x1;
      };
      for (uint32_t pc = 1; pc + 1 < n; ++pc) {
        if (t.above[pc] == kNone32) continue;
        const Instr& in = t.code->ins[pc];
        if (in.op == SOp::Jump) {
          from(pc, in.a);
        } else if (in.op == SOp::Case) {
          const std::vector<uint32_t>& items = t.code->caseTables[in.b];
          for (uint32_t i = 0; i < items[0]; i += 2) from(pc, items[2 + i]);
          from(pc, in.c);
        } else {
          from(pc, pc + 1);
          if (in.op == SOp::JumpIfNot) from(pc, in.a);
        }
      }
    }
    if (t.above[a] == kNone32) return b;  // never reached
    if (t.above[b] == kNone32) return a;
    while (a != b) a > b ? a = t.above[a] : b = t.above[b];
    return a;
  }
  Place meet(Place p, Place q) {
    while (p.text != q.text) {  // out of the body that is made later, to where its unit stands
      Place& in = p.text > q.text ? p : q;
      const uint32_t u = texts[in.text].unit;
      if (u == kNone32) {  // two processes: before the first
        return Place{std::min(p.text, q.text) ? std::min(outermost(p).text, outermost(q).text) : 0, 0};
      }
      in = placeOf.at(u);
    }
    return p.pc == q.pc || !p.pc || !q.pc ? Place{p.text, std::min(p.pc, q.pc)}
                                          : Place{p.text, meet(texts[p.text], p.pc, q.pc)};
  }
  Place outermost(Place p) const {
    while (texts[p.text].unit != kNone32) p = placeOf.at(texts[p.text].unit);
    return p;
  }
  Place whereRead(const std::vector<Reader>& rs) {
    Place at1;
    bool some = false;
    for (const Reader& r : rs) {
      const Place p = r.unit == kNone32 ? r.place : placeOf.at(r.unit);
      at1 = some ? meet(at1, p) : p, some = true;
    }
    return at1;
  }
  void settleNeeds() {
    for (size_t i = inputsFirst.size(); i-- > 0;) {
      const uint32_t u = inputsFirst[i];
      for (const Reader& r : readersOf[u])
        if (r.unit != kNone32 && !placeOf.count(r.unit)) throw Refuse{"a loop of combinational logic", kNone32, true};
      for (const Reader& r : readersOf[u])
        if (r.unit == kNone32 && texts[r.place.text].unit != kNone32 && !placeOf.count(texts[r.place.text].unit))
          throw Refuse{"a loop of combinational logic", kNone32, true};
      placeOf[u] = whereRead(readersOf[u]);
    }
    for (uint32_t u : inputsFirst) unitsAt[placeOf[u]].push_back(u);
  }
  // needHere: what several of these read stands before all of them, not where the first one comes to it.
  void evaluateHere() {
    if (auto it = unitsAt.find(Place{0, 0}); it != unitsAt.end())
      for (uint32_t u : it->second) unit(u);
  }
  void evaluateAt(uint32_t pc) {  // of the running text
    if (auto it = unitsAt.find(Place{running, pc}); it != unitsAt.end())
      for (uint32_t u : it->second) unit(u);
  }
  std::set<Ref> assignedBy(const Instr& in) const {
    std::set<Ref> own;
    d.leaves(in.a, [&](const LVal& l) {
      if (const uint32_t o = k.rep(l.obj); !d.memory[o]) d.eachElement(l, [&](uint32_t e) { own.insert(Ref{o, e}); });
    });
    return own;
  }
  std::set<Ref> assigned(const Code& code) const {  // with =
    std::set<Ref> own;
    for (const Instr& in : code.ins)
      if (in.op == SOp::Assign) own.merge(assignedBy(in));
    return own;
  }
  // ---- expressions ----
  // Index expression e as a distance from the end the count starts at, 64 bits: a word (`words`)
  // from the left bound, a bit from the right one. `good`: every bit known and the element there
  // (all `width` of them, for a part). `Use::Write`: a write there does nothing if a bit is x; the fast version only
  // knows that one may be, which is not for it to decide. (What is read there may be x then, and that is all it says.)
  enum class Use { Read, Write };
  LLVMValueRef offset(uint32_t e, const Dim& m, uint32_t width, LLVMValueRef& good, bool words, Use use,
                      LLVMValueRef* known = nullptr) {
    const Expr& i = k.exprs[e];
    V v = use == Use::Write && !slow ? decided(ex(e)) : ex(e);
    if (LLVMValueRef unk = unknownIn(v)) good = And(good, Not(unk, 1));
    if (known) *known = good;
    if (i.width > 64) throw Refuse{"an index of more than 64 bits"};
    LLVMValueRef p = i.isSigned() ? v.w == 1 ? LLVMBuildSExt(B(), v.a, x.i64, "") : sext(v.a, v.w) : v.a;
    if (LLVMTypeOf(p) != x.i64) p = i.isSigned() ? LLVMBuildSExt(B(), p, x.i64, "") : LLVMBuildZExt(B(), p, x.i64, "");
    const bool down1 = m.left >= m.right;
    const int64_t zeroAt = words ? m.left : down1 ? m.right : m.right + 1 - int64_t(width);
    const bool minus = words ? down1 : !down1;
    LLVMValueRef at = minus    ? LLVMBuildSub(B(), x.ci64(static_cast<uint64_t>(zeroAt)), p, "")
                      : zeroAt ? LLVMBuildSub(B(), p, x.ci64(static_cast<uint64_t>(zeroAt)), "")
                               : p;
    const int64_t last = int64_t(m.size()) - int64_t(width);
    if (last < 0) throw Refuse{"a part select wider than its vector"};
    const bool inside = !i.isSigned() && !minus && zeroAt == 0 && i.width < 63 && ones(i.width) <= uint64_t(last);
    if (!inside) good = And(good, cmp(LLVMIntULE, at, x.ci64(static_cast<uint64_t>(last))));
    return at;
  }
  // The same for a part of w bits of a vector of `all` that has w bits more on either side.
  // `good`: all known, and some of it lies in the vector.
  LLVMValueRef partlyAt(uint32_t e, Dim m, uint32_t w, uint32_t all, LLVMValueRef& good) {
    LLVMValueRef in = num(1, 1), known = num(1, 1);
    LLVMValueRef at = LLVMBuildAdd(B(), offset(e, m, w, in, false, Use::Write, &known), x.ci64(w), "");
    good = And(good, And(known, cmp(LLVMIntULT, LLVMBuildSub(B(), at, x.ci64(1), ""), x.ci64(uint64_t(all) + w - 1))));
    return sel(good, at, x.ci64(0));
  }
  LLVMValueRef word(uint32_t o, uint32_t list, LLVMValueRef& good, Use use) {
    const Object& x1 = k.objects[o];
    good = num(1, 1);
    LLVMValueRef at = nullptr;
    for (uint32_t i = 0; i < k.extra[list]; ++i) {
      const Dim& m = x1.dims[i];
      LLVMValueRef off = offset(k.extra[list + 1 + i], m, 1, good, true, use);
      at = at ? LLVMBuildAdd(B(), LLVMBuildMul(B(), at, x.ci64(m.size()), ""), off, "") : off;
    }
    return full(good) ? at : sel(good, at, x.ci64(0));
  }
  LLVMValueRef wordPtr(const Mem& m, LLVMValueRef at, bool plane) {
    LLVMValueRef i = at;
    return LLVMBuildInBoundsGEP2(B(), intTy(8 * m.stride), bytePtr(st, plane ? m.plane : m.at), &i, 1, "");
  }
  V readWord(uint32_t o, uint32_t list) {
    const uint32_t mi = memOf[refOf(o, kNone32)];
    const Mem& m = mems[mi];
    reads.mems.insert(mi);
    LLVMValueRef good, at = word(o, list, good, Use::Read);
    V v{loadCell(wordPtr(m, at, false), m.w), nullptr, m.w};
    LLVMValueRef unk = loadCell(wordPtr(m, at, true), m.w);
    if (slow)
      v.b = unk;
    else
      v.u = nonzero(unk);
    if (direct.count(mi))  // what this process has written there with `=`, the last one last (it is stored at the end
                           // of the cycle)
      for (const Site& s : sites) {
        if (s.mem != mi) continue;
        const V w{loadCell(s.a, m.w), slow ? loadCell(s.b, m.w) : nullptr, m.w};
        const V all = s.bits ? merged(v, w.a, w.b, loadCell(s.bits, m.w), m.w, nullptr) : w;
        v = select(And(loadCell(s.on, 1), cmp(LLVMIntEQ, load(x.i64, s.at), at)), all, v);
      }
    return full(good) ? v : select(good, v, unknown(m.w));
  }
  V oneOf(uint32_t o, uint32_t list) {  // Design::varies
    const uint32_t n = k.objects[o].count, w = k.objects[o].width;
    LLVMValueRef good, at = word(o, list, good, Use::Read);
    std::vector<V> all;
    for (uint32_t i = 0; i < n; ++i) all.push_back(readRef(o, i, 0, w));
    V r = all[0];
    if (n <= 8) {
      for (uint32_t i = 1; i < n; ++i) r = select(cmp(LLVMIntEQ, at, x.ci64(i)), all[i], r);
    } else {  // through memory
      auto pick = [&](auto&& plane, LLVMTypeRef t, LLVMValueRef none) -> LLVMValueRef {
        if (std::none_of(all.begin(), all.end(), [&](const V& v) { return plane(v) != nullptr; })) return nullptr;
        LLVMValueRef p = cell(LLVMArrayType2(t, n), nullptr);
        auto place = [&](LLVMValueRef i) {
          return LLVMBuildInBoundsGEP2(B(), t, p, &i, 1, "");
        };
        for (uint32_t i = 0; i < n; ++i) store(plane(all[i]) ? plane(all[i]) : none, place(x.ci64(i)));
        return load(t, place(at));
      };
      r.a = pick([](const V& v) { return v.a; }, ty(w), nullptr);
      r.b = pick([](const V& v) { return v.b; }, ty(w), num(w, 0));
      r.u = pick([](const V& v) { return v.u; }, x.i1, num(1, 0));
    }
    return full(good) ? r : select(good, r, unknown(w));
  }
  LLVMValueRef shift(LLVMValueRef v, LLVMValueRef by, uint32_t wBy, uint32_t t, bool left,
                     bool arithmetic) {  // v: t bits; more than it has: 0, or the sign
    LLVMTypeRef vt = LLVMTypeOf(v);
    if (LLVMTypeOf(by) == x.i1) by = LLVMBuildZExt(B(), by, x.i32, "");
    const uint32_t bt = LLVMGetIntTypeWidth(LLVMTypeOf(by));
    const bool fits = wBy < 32 && ones(wBy) < t;
    LLVMValueRef big = fits ? nullptr : cmp(LLVMIntUGE, by, LLVMConstInt(LLVMTypeOf(by), t, 0));
    LLVMValueRef n = bt == t ? by : bt > t ? LLVMBuildTrunc(B(), by, vt, "") : LLVMBuildZExt(B(), by, vt, "");
    if (arithmetic) return LLVMBuildAShr(B(), v, big ? sel(big, LLVMConstInt(vt, t - 1, 0), n) : n, "");
    if (big) n = sel(big, LLVMConstNull(vt), n);
    LLVMValueRef r = left ? LLVMBuildShl(B(), v, n, "") : LLVMBuildLShr(B(), v, n, "");
    return big ? sel(big, LLVMConstNull(vt), r) : r;
  }
  V selectBits(V v, LLVMValueRef off, uint32_t w, LLVMValueRef good) {  // off is 64 bits, inside v where good
    if (!full(good)) off = sel(good, off, x.ci64(0));
    if (v.mem && w <= 64) {  // from its bytes: eight of them, and one more when the part begins inside a byte
      auto bytes = [&](LLVMTypeRef t1, uint64_t more1) {
        LLVMValueRef i = LLVMBuildAdd(B(), down(off, 3), x.ci64(more1), ""),
                     p = LLVMBuildInBoundsGEP2(B(), x.i8, v.mem, &i, 1, ""), r = load(t1, p);
        LLVMSetAlignment(r, 1);
        return r;
      };
      LLVMValueRef s = And(off, x.ci64(7)), r = LLVMBuildLShr(B(), bytes(x.i64, 0), s, "");
      if (w > 57)
        r = Or(r, LLVMBuildShl(B(),
                               LLVMBuildShl(B(), LLVMBuildZExt(B(), bytes(x.i8, 8), x.i64, ""),
                                            LLVMBuildSub(B(), x.ci64(63), s, ""), ""),
                               x.ci64(1), ""));
      V one{fit(r, 64, w), nullptr, w, v.u};
      return full(good) ? one : select(good, one, unknown(w));
    }
    const uint32_t t = std::max(2u, v.w);
    LLVMValueRef n = bitsFor(t) == 64  ? off
                     : bitsFor(t) < 64 ? LLVMBuildTrunc(B(), off, ty(t), "")
                                       : LLVMBuildZExt(B(), off, ty(t), "");
    auto piece = [&](LLVMValueRef p) -> LLVMValueRef {
      return p ? fit(LLVMBuildLShr(B(), fit(p, v.w, t), n, ""), t, w) : nullptr;
    };
    V r{piece(v.a), piece(v.b), w, v.u};
    return full(good) ? r : select(good, r, unknown(w));
  }
  // Whether a value can be z by intention: `en ? d : 'bz`, itself or by a port; and whether a unit drives its net with
  // one.
  bool mayLetGo(uint32_t id) {
    const Expr& e = k.exprs[id];
    switch (e.op) {
      case EOp::Cond: return mayLetGo(e.b) || mayLetGo(e.c);
      case EOp::Read: {
        const uint32_t o = k.rep(e.a);
        if (d.cls[o] != Class::Net) return false;
        return std::ranges::any_of(d.drivers[o], [&](uint32_t v) { return letsGo(v); });
      }
      case EOp::Resize:
        if (mayLetGo(e.a)) return true;
        break;
      case EOp::ReadElem: return false;
      default: break;
    }
    return constantZ(id).width() != 0;
  }
  // 'bz, {32{1'bz}}: the value of what reads nothing, if some of its bits are z; else none.
  LogicVec constantZ(uint32_t id) {
    std::vector<uint32_t> objs;
    k.collectReads(id, objs);
    if (!objs.empty() || k.exprs[id].width > 4096 || k.exprs[id].isReal()) return {};
    LogicVec v = const_cast<Kernel&>(k).evalVec(id);
    for (uint32_t i = 0; i < v.words(); ++i)
      if (v.b()[i] & ~v.a()[i]) return v;
    return {};
  }
  std::map<uint32_t, uint8_t> letting;
  bool letsGo(uint32_t u) {
    auto [it, isNew] = letting.try_emplace(u, 0);
    if (!isNew) return it->second;
    const Plan::Unit& un = k.plan.units[u];
    const bool is = !un.proc && mayLetGo(k.assigns[un.id].expr);
    letting[u] = is;
    return is;
  }
  // As `ex`, but the fast version tells z apart: for the drivers of a bus, and what they make together.
  V exZ(uint32_t id) {
    const Expr& e = k.exprs[id];
    if (slow) return ex(id);
    if (e.op == EOp::Read && d.cls[k.rep(e.a)] == Class::Net && varOf(Ref{k.rep(e.a), 0}) < 0)
      return netBitsZ(k.rep(e.a), 0, 0, e.width);
    if (e.op == EOp::Cond && mayLetGo(id)) {
      const V cv = ex(e.a);
      const V t = exZ(e.b), f = exZ(e.c);
      LLVMValueRef c1 = nonzero(cv.a);
      V r = select(c1, t, f);
      r.u = Or(r.u, cv.u), r.z = selPlane(c1, t.z, f.z, e.width);
      return r;
    }
    if (e.op == EOp::Resolve) return resolve(id);
    if (e.op != EOp::Read && e.op != EOp::ReadElem)
      if (const LogicVec v = constantZ(id); v.width()) {
        std::vector<uint64_t> a(v.words()), z(v.words());
        bool x1 = false;
        for (uint32_t i = 0; i < v.words(); ++i)
          a[i] = v.a()[i] & ~v.b()[i], z[i] = v.b()[i] & ~v.a()[i], x1 = x1 || (v.a()[i] & v.b()[i]);
        V r{literal(a.data(), e.width), nullptr, e.width, x1 ? num(1, 1) : nullptr};
        r.z = literal(z.data(), e.width);
        return r;
      }
    return ex(id);
  }
  // EOp::Resolve, as elab::ExprEval::evalVec has it. The fast version gives up on every bit that is not one of 0, 1 and
  // z.
  V resolve(uint32_t id) {
    const Expr& e = k.exprs[id];
    const uint32_t w = e.width, n = k.extra[e.a];
    LLVMValueRef s0 = num(w, 0), s1 = s0, p0 = s0, p1 = s0, u = nullptr;
    auto spread = [&](LLVMValueRef bit) {
      return w == 1 ? bit : sel(bit, onesOf(w), num(w, 0));
    };
    for (uint32_t i = 0; i < n; i += 2) {
      const uint32_t en = k.extra[e.a + 2 + i];
      const bool bufif = k.exprs[en].op != EOp::Empty;
      if (!slow) {
        V v = bufif ? ex(k.extra[e.a + 1 + i]) : exZ(k.extra[e.a + 1 + i]);
        if (bufif) {
          const V g = ex(en);
          LLVMValueRef on = spread(nonzero(g.a));
          u = Or(u, g.u), u = v.u ? Or(u, And(v.u, nonzero(g.a))) : u;
          s1 = Or(s1, And(on, v.a)), s0 = Or(s0, And(on, Not(v.a, w)));
        } else {
          u = Or(u, v.u);
          s1 = Or(s1, v.a), s0 = Or(s0, Not(v.z ? Or(v.a, v.z) : v.a, w));
        }
        continue;
      }
      const V v = ex(k.extra[e.a + 1 + i]);
      LLVMValueRef b = v.b ? v.b : num(w, 0), one = And(v.a, Not(b, w)), zero1 = Not(Or(v.a, b), w), x1 = And(v.a, b);
      if (!bufif) {
        s1 = Or(s1, one), s0 = Or(s0, zero1), p0 = Or(p0, x1), p1 = Or(p1, x1);
        continue;
      }
      const V g = ex(en);
      LLVMValueRef gb = g.b ? g.b : num(1, 0), on = spread(And(g.a, Not(gb, 1))), dim1 = spread(gb);
      s1 = Or(s1, And(on, one)), s0 = Or(s0, And(on, zero1));
      p1 = Or(p1, Or(And(on, b), And(dim1, Not(zero1, w)))), p0 = Or(p0, Or(And(on, b), And(dim1, Not(one, w))));
    }
    if (!slow) {
      if (e.c == 3) return V{And(s1, Not(s0, w)), nullptr, w, u, nullptr, Not(Or(s1, s0), w)};
      V r{e.c == 1 ? Not(s0, w) : s1, nullptr, w, e.c == 4 ? u : Or(u, nonzero(And(s1, s0)))};
      if (e.c != 1 && e.c != 2) r.z = Not(Or(s1, s0), w);
      return r;
    }
    LLVMValueRef one = And(s1, Not(Or(s0, p0), w)), zero1 = And(s0, Not(Or(s1, p1), w)),
                 none = Not(Or(Or(s0, s1), Or(p0, p1)), w);
    if (e.c == 1) one = Not(Or(s0, p0), w), none = num(w, 0);
    if (e.c == 2) zero1 = Not(Or(s1, p1), w), none = num(w, 0);
    if (e.c == 3) zero1 = s0;
    if (e.c == 4) one = s1;
    LLVMValueRef x1 = Not(Or(Or(one, zero1), none), w);
    return V{Or(one, x1), Or(none, x1), w};
  }
  V ex(uint32_t id) {
    const Expr& e = k.exprs[id];
    const uint32_t w = e.width;
    uint32_t o, elem;
    uint64_t known;
    if (Design::value(k, id, known)) return lit(known, w);
    switch (e.op) {
      case EOp::Const: {
        const LogicVec& v = k.consts[e.a];
        LLVMValueRef b = literal(v.b(), w);
        if (zero(b)) return V{literal(v.a(), w), nullptr, w};
        return slow ? V{literal(v.a(), w), b, w} : unknown(w);
      }
      case EOp::Read: return readRef(k.rep(e.a), 0, 0, w);
      case EOp::ReadElem:
        o = k.rep(e.a);
        if (d.memory[o]) return readWord(o, e.b);
        if (d.varies(o, e.b)) return oneOf(o, e.b);
        d.element(o, e.b, elem);
        return elem >= k.objects[o].count ? unknown(w) : readRef(o, elem, 0, w);
      case EOp::PartSel: {
        const int64_t lo = static_cast<int32_t>(e.b);
        return c.direct(e.a, o, elem) ? readRef(o, elem, lo, w) : bitsOf(ex(e.a), lo, w);
      }
      case EOp::BitSel: {
        const Dim m = elab::dimAt(k.extra, e.c);
        int64_t at;
        if (Design::constant(k, e.b, at)) {
          const int64_t lo = at == INT64_MIN ? -1 : m.offset(at);
          return c.direct(e.a, o, elem) ? readRef(o, elem, lo, 1) : bitsOf(ex(e.a), lo, 1);
        }
        V v = ex(e.a);
        LLVMValueRef good = num(1, 1), off = offset(e.b, m, 1, good, false, Use::Read);
        return selectBits(v, off, 1, good);
      }
      case EOp::IdxPartSel: {
        const Dim m = elab::dimAt(k.extra, e.c);
        const bool dn = k.extra[e.c + 4] != 0;
        int64_t at;
        V v = ex(e.a);
        if (Design::constant(k, e.b, at)) return at == INT64_MIN ? unknown(w) : bitsOf(v, m.indexedLow(at, w, dn), w);
        Dim base = m;  // the lowest index of the part: the base (+:), or w - 1 below it (-:)
        const int64_t s = dn ? int64_t(w) - 1 : 0;
        base.left += s, base.right += s;
        LLVMValueRef in = num(1, 1), off = offset(e.b, base, w, in, false, Use::Read);
        if (full(in) || w == 1) return selectBits(v, off, w, in);
        if (!slow)
          return selectBits(v, off, w, in);  // partly outside its vector only some bits are x: all count as unknown
        V around = concat(unknown(w), concat(v, unknown(w)));  // x on either side
        in = num(1, 1);
        off = partlyAt(e.b, base, w, v.w, in);
        return selectBits(around, off, w, in);
      }
      case EOp::Concat: {
        LLVMValueRef a = nullptr, b = nullptr, u = nullptr;
        uint32_t pos = 0;
        for (uint32_t i = k.extra[e.a]; i-- > 0;) {
          V v = ex(k.extra[e.a + 1 + i]);
          a = Or(a, up(fit(v.a, v.w, w), pos));
          if (v.b) b = Or(b, up(fit(v.b, v.w, w), pos));
          u = Or(u, v.u);
          pos += v.w;
        }
        return V{a, b, w, u};
      }
      case EOp::Repl: {
        V v = ex(e.b);
        if (v.w == 1 && w > 1) {
          auto spread = [&](LLVMValueRef p) -> LLVMValueRef {
            return p ? cut(LLVMBuildSExt(B(), p, ty(w), ""), w) : nullptr;
          };
          return V{spread(v.a), spread(v.b), w, v.u};
        }
        V r = v;
        while (r.w < w) r = concat(resized(v, std::min(v.w, w - r.w)), r);
        return r;
      }
      case EOp::Resize: return extended(ex(e.a), w, e.isSigned());
      case EOp::SysCall: {  // $signed, $unsigned; $clog2 (17.11): the place above the top bit of v - 1
        V v = ex(k.extra[e.b + 1]);
        if (static_cast<Sys>(e.a) != Sys::Clog2) return extended(v, w, e.isSigned());
        LLVMValueRef unk = unknownIn(v);
        if (v.w == 1) return orX(num(w, 0), unk, w);
        LLVMTypeRef t = LLVMTypeOf(v.a);
        LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID("llvm.ctlz", 9), &t, 1),
                     args[] = {LLVMBuildSub(B(), v.a, LLVMConstInt(t, 1, 0), ""), LLVMConstInt(x.i1, 0, 0)};
        LLVMTypeRef params[] = {t, x.i1};
        const uint32_t bits = LLVMGetIntTypeWidth(t);
        LLVMValueRef n = LLVMBuildSub(B(), LLVMConstInt(t, bits, 0),
                                      LLVMBuildCall2(B(), LLVMFunctionType(t, params, 2, 0), f, args, 2, ""), "");
        n = sel(nonzero(v.a), n, LLVMConstNull(t));
        return orX(fit(n, bits, w), unk, w);
      }
      case EOp::Pow: {  // lv::pow; Table 5-6 for an exponent below zero
        if (w > 128) throw Refuse{"a power of more than 128 bits"};
        V p = ex(e.a), q = ex(e.b);
        const uint32_t we = q.w;
        LLVMValueRef unk = unknownIn(p, q), r = cut(power(p.a, q.a), w);
        if (e.c == 1) {
          LLVMValueRef below = nonzero(down(q.a, we - 1)), one = cmp(LLVMIntEQ, p.a, num(w, 1));
          LLVMValueRef v = sel(one, num(w, 1), num(w, 0));
          if (e.isSigned()) v = sel(cmp(LLVMIntEQ, p.a, onesOf(w)), sel(fit(q.a, we, 1), onesOf(w), num(w, 1)), v);
          r = sel(below, v, r);
          unk = Or(unk, And(below, Not(nonzero(p.a), 1)));
        }
        return orX(r, unk, w);
      }
      case EOp::BitNot: {
        V v = ex(e.a);
        LLVMValueRef r = Not(v.a, w);
        return V{v.b ? Or(r, v.b) : r, v.b, w, v.u};
      }
      case EOp::BitAnd:
      case EOp::BitOr:
      case EOp::BitXor:
      case EOp::BitXnor: return bitwise(e.op, ex(e.a), ex(e.b));
      case EOp::Neg: {
        V v = ex(e.a);
        return orX(cut(LLVMBuildNeg(B(), v.a, ""), w), unknownIn(v), w);
      }
      case EOp::Add:
      case EOp::Sub:
      case EOp::Mul: {
        V p = ex(e.a), q = ex(e.b);
        LLVMValueRef r = e.op == EOp::Add   ? LLVMBuildAdd(B(), p.a, q.a, "")
                         : e.op == EOp::Sub ? LLVMBuildSub(B(), p.a, q.a, "")
                                            : LLVMBuildMul(B(), p.a, q.a, "");
        return orX(cut(r, w), unknownIn(p, q), w);
      }
      case EOp::Div:
      case EOp::Mod: {  // lv::divmod: magnitudes, then the signs; by 0: x
        if (w > 128) throw Refuse{"a division of more than 128 bits"};
        V p = ex(e.a), q = ex(e.b);
        LLVMValueRef unk = Or(unknownIn(p, q), Not(nonzero(q.a), 1));
        if (w == 1) return orX(e.op == EOp::Div ? p.a : num(1, 0), unk, 1);
        const bool sgn = e.isSigned();
        auto negative = [&](V v) {
          return nonzero(down(v.a, w - 1));
        };
        LLVMValueRef pn = sgn ? negative(p) : nullptr, qn = sgn ? negative(q) : nullptr;
        auto magnitude = [&](V v, LLVMValueRef neg) {
          return sgn ? sel(neg, cut(LLVMBuildNeg(B(), v.a, ""), w), v.a) : v.a;
        };
        LLVMValueRef mp = magnitude(p, pn), mq = sel(unk, num(w, 1), magnitude(q, qn));
        LLVMValueRef r = e.op == EOp::Div ? LLVMBuildUDiv(B(), mp, mq, "") : LLVMBuildURem(B(), mp, mq, "");
        if (sgn) r = cut(sel(e.op == EOp::Div ? Xor(pn, qn) : pn, LLVMBuildNeg(B(), r, ""), r), w);
        return orX(r, unk, w);
      }
      case EOp::Lt:
      case EOp::Le:
      case EOp::Gt:
      case EOp::Ge: {
        sameWidth(e);
        V p = ex(e.a), q = ex(e.b);
        const bool sgn = e.c == 1;
        LLVMValueRef pa = sgn ? sext(p.a, p.w) : p.a, qa = sgn ? sext(q.a, q.w) : q.a;
        LLVMIntPredicate pr = e.op == EOp::Lt   ? (sgn ? LLVMIntSLT : LLVMIntULT)
                              : e.op == EOp::Le ? (sgn ? LLVMIntSLE : LLVMIntULE)
                              : e.op == EOp::Gt ? (sgn ? LLVMIntSGT : LLVMIntUGT)
                                                : (sgn ? LLVMIntSGE : LLVMIntUGE);
        return orX(cmp(pr, pa, qa), unknownIn(p, q), 1);
      }
      case EOp::Eq:
      case EOp::Ne:
      case EOp::CaseEq:
      case EOp::CaseNe: {
        sameWidth(e);
        const bool caseOp = e.op == EOp::CaseEq || e.op == EOp::CaseNe, ne = e.op == EOp::Ne || e.op == EOp::CaseNe;
        if (caseOp && !slow)  // `^data === 1'bx`: not so while all of the other side is known
          for (uint32_t side : {e.a, e.b})
            if (k.exprs[side].op == EOp::Const && k.consts[k.exprs[side].a].hasUnknown())
              return V{num(1, ne), nullptr, 1, ex(side == e.a ? e.b : e.a).u};
        V p = ex(e.a), q = ex(e.b);
        if (!p.b && !q.b) return V{cmp(ne ? LLVMIntNE : LLVMIntEQ, p.a, q.a), nullptr, 1, Or(p.u, q.u)};
        if (caseOp) {
          LLVMValueRef diff = differ(p, q);
          return V{ne ? diff : Not(diff, 1), nullptr, 1};
        }
        LLVMValueRef unk = Or(p.b, q.b);
        LLVMValueRef d1 = nonzero(And(Xor(p.a, q.a), Not(unk, p.w)));
        LLVMValueRef same = And(Not(d1, 1), Not(nonzero(unk), 1));
        return ne ? bit3(d1, same) : bit3(same, d1);
      }
      case EOp::LogNot: {
        V v = ex(e.a);
        LLVMValueRef one, z;
        truth(v, one, z);
        return v.b ? bit3(z, one) : V{z, nullptr, 1, v.u};
      }
      case EOp::LogAnd:
      case EOp::LogOr: {
        LLVMValueRef p1, p0, q1, q0;
        V p = ex(e.a), q = ex(e.b);
        truth(p, p1, p0), truth(q, q1, q0);
        if (!p.b && !q.b) return logical(e.op == EOp::LogAnd, V{p1, nullptr, 1, p.u}, V{q1, nullptr, 1, q.u});
        return e.op == EOp::LogAnd ? bit3(And(p1, q1), Or(p0, q0)) : bit3(Or(p1, q1), And(p0, q0));
      }
      case EOp::RedAnd:
      case EOp::RedNand:
      case EOp::RedOr:
      case EOp::RedNor:
      case EOp::RedXor:
      case EOp::RedXnor: {
        V v = ex(e.a);
        const bool inv = e.op == EOp::RedNand || e.op == EOp::RedNor || e.op == EOp::RedXnor;
        LLVMValueRef one, z;
        if (e.op == EOp::RedXor || e.op == EOp::RedXnor) {
          LLVMValueRef odd = v.a;
          if (v.w > 1) {
            LLVMTypeRef t = ty(v.w);
            LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID("llvm.ctpop", 10), &t, 1),
                         args[] = {v.a};
            odd = LLVMBuildTrunc(B(), LLVMBuildCall2(B(), LLVMFunctionType(t, &t, 1, 0), f, args, 1, ""), x.i1, "");
          }
          return orX(inv ? Not(odd, 1) : odd, unknownIn(v), 1);
        }
        if (e.op == EOp::RedAnd || e.op == EOp::RedNand) {
          if (!v.b) return V{cmp(inv ? LLVMIntNE : LLVMIntEQ, v.a, onesOf(v.w)), nullptr, 1, v.u};
          z = nonzero(And(Not(v.a, v.w), Not(v.b, v.w)));
          one = And(Not(z, 1), Not(nonzero(v.b), 1));
        } else {
          truth(v, one, z);
        }
        if (!v.b) return V{inv ? z : one, nullptr, 1, v.u};
        return inv ? bit3(z, one) : bit3(one, z);
      }
      case EOp::Cond: {
        V cv = ex(e.a);
        LLVMValueRef c1, c0;
        truth(cv, c1, c0);
        if (full(c1) && !cv.u) return ex(e.b);
        if (full(c0) && !cv.u) return ex(e.c);
        V t = ex(e.b), f = ex(e.c);
        if (!cv.b) {
          V r = select(c1, t, f);
          r.u = Or(r.u, cv.u);
          return r;
        }
        LLVMValueRef unk = Or(Or(t.b, f.b), Xor(t.a, f.a));
        return select(c1, t, select(c0, f, V{Or(t.a, unk), unk, w}));
      }
      case EOp::Shl:
      case EOp::AShl:
      case EOp::Shr:
      case EOp::AShr: {
        const bool left = e.op == EOp::Shl || e.op == EOp::AShl, arithmetic = e.op == EOp::AShr && e.isSigned();
        V v = ex(e.a), s = ex(e.b);
        if (w == 1 && arithmetic) return s.b ? select(nonzero(s.b), unknown(1), v) : V{v.a, v.b, 1, Or(v.u, s.u)};
        const uint32_t m = std::max(w, 2u), t = bitsFor(m);
        auto move = [&](LLVMValueRef p) -> LLVMValueRef {
          if (!p) return nullptr;
          p = fit(p, w, m);
          return fit(shift(arithmetic ? sext(p, w) : p, s.a, s.w, t, left, arithmetic), t, w);
        };
        V r{move(v.a), move(v.b), w, Or(v.u, s.u)};
        return s.b ? select(nonzero(s.b), unknown(w), r) : r;
      }
      case EOp::Resolve: return plain(resolve(id));
      default: throw Refuse{"an operator the kernels do not have"};
    }
  }
  // b ** e by squaring, in a function of its own: as many turns as the exponent has bits.
  LLVMValueRef power(LLVMValueRef b, LLVMValueRef e) {
    LLVMTypeRef params[] = {LLVMTypeOf(b), LLVMTypeOf(e)}, type = LLVMFunctionType(params[0], params, 2, 0);
    const std::string name =
        std::format("vd.pow.{}.{}", LLVMGetIntTypeWidth(params[0]), LLVMGetIntTypeWidth(params[1]));
    LLVMValueRef f = LLVMGetNamedFunction(x.mod, name.c_str());
    if (!f) {
      f = LLVMAddFunction(x.mod, name.c_str(), type);
      LLVMSetLinkage(f, LLVMInternalLinkage);
      LLVMBasicBlockRef from = LLVMGetInsertBlock(B()), start = LLVMAppendBasicBlockInContext(x.c, f, ""),
                        turn = LLVMAppendBasicBlockInContext(x.c, f, ""),
                        done = LLVMAppendBasicBlockInContext(x.c, f, "");
      LLVMPositionBuilderAtEnd(B(), start);
      LLVMBuildBr(B(), turn);
      LLVMPositionBuilderAtEnd(B(), turn);
      LLVMValueRef r = LLVMBuildPhi(B(), params[0], ""), base = LLVMBuildPhi(B(), params[0], ""),
                   left = LLVMBuildPhi(B(), params[1], "");
      const bool bit = params[1] == x.i1;
      LLVMValueRef odd = bit ? left : LLVMBuildTrunc(B(), left, x.i1, "");
      LLVMValueRef r1 = LLVMBuildSelect(B(), odd, LLVMBuildMul(B(), r, base, ""), r, ""),
                   base1 = LLVMBuildMul(B(), base, base, ""),
                   left1 = bit ? LLVMConstNull(x.i1) : LLVMBuildLShr(B(), left, LLVMConstInt(params[1], 1, 0), "");
      LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntEQ, left1, LLVMConstNull(params[1]), ""), done, turn);
      LLVMValueRef in[][2] = {
          {LLVMConstInt(params[0], 1, 0), r1}, {LLVMGetParam(f, 0), base1}, {LLVMGetParam(f, 1), left1}};
      LLVMBasicBlockRef blocks[] = {start, turn};
      LLVMAddIncoming(r, in[0], blocks, 2), LLVMAddIncoming(base, in[1], blocks, 2),
          LLVMAddIncoming(left, in[2], blocks, 2);
      LLVMPositionBuilderAtEnd(B(), done);
      LLVMBuildRet(B(), r1);
      LLVMPositionBuilderAtEnd(B(), from);
    }
    LLVMValueRef args[] = {b, e};
    return LLVMBuildCall2(B(), type, f, args, 2, "");
  }
  void sameWidth(const Expr& e) const {
    if (k.exprs[e.a].width != k.exprs[e.b].width) throw Refuse{"a comparison of different widths"};
  }
  LLVMValueRef differ(V p, V q) {  // case inequality
    LLVMValueRef dx = Xor(p.a, q.a);
    if (p.b || q.b) dx = Or(dx, p.b && q.b ? Xor(p.b, q.b) : p.b ? p.b : q.b);
    return nonzero(dx);
  }
  // One bit each, without planes: a side that decides the result hides that the other is unknown.
  V logical(bool conjunction, V p, V q) {
    LLVMValueRef u = nullptr;
    auto open1 = [&](V v) {
      return conjunction ? v.a : Not(v.a, 1);
    };  // it does not decide
    if (q.u) u = Or(u, And(q.u, open1(p)));
    if (p.u) u = Or(u, And(p.u, open1(q)));
    if (p.u && q.u) u = Or(u, And(p.u, q.u));
    return V{conjunction ? And(p.a, q.a) : Or(p.a, q.a), nullptr, 1, u};
  }
  V bitwise(EOp op, V p, V q) {
    const uint32_t w = p.w;
    if (!p.b && !q.b) {
      LLVMValueRef u = Or(p.u, q.u);
      switch (op) {
        case EOp::BitAnd: return w == 1 ? logical(true, p, q) : V{And(p.a, q.a), nullptr, w, u};
        case EOp::BitOr: return w == 1 ? logical(false, p, q) : V{Or(p.a, q.a), nullptr, w, u};
        case EOp::BitXor: return V{Xor(p.a, q.a), nullptr, w, u};
        default: return V{Not(Xor(p.a, q.a), w), nullptr, w, u};
      }
    }
    LLVMValueRef pb = p.b ? p.b : num(w, 0), qb = q.b ? q.b : num(w, 0);
    if (op == EOp::BitXor || op == EOp::BitXnor) {
      LLVMValueRef unk = Or(pb, qb), v = Xor(p.a, q.a);
      if (op == EOp::BitXnor) v = Not(v, w);
      return V{Or(v, unk), unk, w};
    }
    LLVMValueRef p1 = And(p.a, Not(pb, w)), q1 = And(q.a, Not(qb, w)), p0 = Not(Or(p.a, pb), w),
                 q0 = Not(Or(q.a, qb), w);
    LLVMValueRef one = op == EOp::BitAnd ? And(p1, q1) : Or(p1, q1), z = op == EOp::BitAnd ? Or(p0, q0) : And(p0, q0);
    LLVMValueRef unk = Not(Or(one, z), w);
    return V{Or(one, unk), unk, w};
  }

  // ---- statements ----
  // `old` with v in the bits an lvalue names. `valid`: the write happens; `bits`: which bits (null: all).
  V merge(const LVal& l, uint32_t o, const std::function<V()>& old, V v, LLVMValueRef& valid, LLVMValueRef& bits) {
    const Object& x1 = k.objects[o];
    const uint32_t all = x1.width;
    valid = num(1, 1), bits = nullptr;
    if (l.op == LOp::Whole || l.op == LOp::Elem) return v;
    int64_t at = static_cast<int32_t>(l.a);
    bool fixed = l.op == LOp::Part;
    if (!fixed && Design::constant(k, l.a, at)) {
      at = at == INT64_MIN ? -1 : l.op == LOp::Bit ? x1.range.offset(at) : x1.range.indexedLow(at, l.width, l.b != 0);
      fixed = true;
    }
    LLVMValueRef sa, sb;
    if (fixed) {
      if (at < 0 || at + int64_t(l.width) > int64_t(all)) throw Refuse{"a write outside its variable"};
      if (at == 0 && l.width == all) return v;
      const uint32_t lo = static_cast<uint32_t>(at);
      bits = up(onesIn(l.width, all), lo);
      sa = up(fit(v.a, l.width, all), lo), sb = v.b ? up(fit(v.b, l.width, all), lo) : nullptr;
    } else {
      Dim base = x1.range;
      const uint32_t w = l.width;
      if (l.op == LOp::IdxPart && l.b) base.left += int64_t(w) - 1, base.right += int64_t(w) - 1;
      LLVMValueRef off = offset(l.a, base, w, valid, false, Use::Write);
      if (w > 1 && !full(valid) && slow) {  // some of its bits may lie outside
        const uint32_t more = all + 2 * w;
        valid = num(1, 1);
        LLVMValueRef at1 = partlyAt(l.a, base, w, all, valid);
        LLVMValueRef n1 = bitsFor(more) == 64  ? at1
                          : bitsFor(more) < 64 ? LLVMBuildTrunc(B(), at1, ty(more), "")
                                               : LLVMBuildZExt(B(), at1, ty(more), "");
        auto put = [&](LLVMValueRef p) -> LLVMValueRef {
          return p ? part(V{cut(LLVMBuildShl(B(), p, n1, ""), more), nullptr, more}, w, all).a : nullptr;
        };
        bits = put(onesIn(w, more));
        return merged(old(), put(fit(v.a, w, more)), put(fit(v.b, w, more)), bits, all, nullptr);
      }
      if (w > 1 && !full(valid)) giveUp(Not(valid, 1));  // x, outside, or partly outside
      if (all == 1) return v;
      if (!full(valid)) off = sel(valid, off, x.ci64(0));
      LLVMValueRef n = bitsFor(all) == 64  ? off
                       : bitsFor(all) < 64 ? LLVMBuildTrunc(B(), off, ty(all), "")
                                           : LLVMBuildZExt(B(), off, ty(all), "");
      bits = LLVMBuildShl(B(), onesIn(w, all), n, "");
      sa = LLVMBuildShl(B(), fit(v.a, w, all), n, ""), sb = v.b ? LLVMBuildShl(B(), fit(v.b, w, all), n, "") : nullptr;
    }
    return merged(old(), sa, sb, bits, all, v.u);
  }
  V merged(V was, LLVMValueRef sa, LLVMValueRef sb, LLVMValueRef bits, uint32_t all, LLVMValueRef u) {
    LLVMValueRef keep = Not(bits, all);
    LLVMValueRef b = was.b ? And(was.b, keep) : nullptr;
    return V{Or(And(was.a, keep), sa), Or(b, sb), all, Or(was.u, u)};
  }
  void write(uint32_t lval, V v, bool nba) {
    const LVal& l = k.lvals[lval];
    v = resized(v, l.width);
    if (l.op == LOp::Concat) {
      uint32_t pos = 0;
      for (uint32_t i = k.extra[l.a]; i-- > 0;) {
        const uint32_t p = k.extra[l.a + 1 + i], w = k.lvals[p].width;
        write(p, part(v, pos, w), nba);
        pos += w;
      }
      return;
    }
    const uint32_t o = k.rep(l.obj);
    LLVMValueRef valid, bits;
    if (d.memory[o]) {
      const uint32_t mi = memOf[refOf(o, kNone32)];
      const Mem& m = mems[mi];
      if (inLoop) throw Refuse{"a memory written in a loop whose length the text does not give"};
      if (!nba) direct.insert(mi);
      LLVMValueRef good, at = word(o, l.index, good, Use::Write);
      V value = merge(l, o, [&] { return lit(0, m.w); }, v, valid, bits);
      LLVMValueRef on = And(good, valid);
      Site s;
      if (siteCells) {
        s = siteCells(mi, bits);
      }
      if (!s.on) {
        LLVMTypeRef t = intTy(8 * cellBytes(m.w));
        s = Site{mi,
                 cell(x.i8, LLVMConstNull(x.i8)),
                 cell(x.i64, LLVMGetPoison(x.i64)),
                 cell(t, LLVMGetPoison(t)),
                 slow ? cell(t, LLVMGetPoison(t)) : nullptr,
                 bits ? cell(t, LLVMGetPoison(t)) : nullptr};
      }
      storeCell(on, s.on, 1), store(at, s.at), storeCell(value.a, s.a, m.w);
      if (s.bits) storeCell(bits ? bits : onesOf(m.w), s.bits, m.w);
      if (slow)
        storeCell(value.b ? value.b : num(m.w, 0), s.b, m.w);
      else if (value.u)
        giveUp(And(on, value.u));
      sites.push_back(s);
      return;
    }
    uint32_t elem = 0;
    if (l.index != kNone32 && !d.element(o, l.index, elem)) {  // (varies) every element: what it was, or this
      if (nba) throw Refuse{"an array written with <= and = at a variable index"};
      LLVMValueRef there, at = word(o, l.index, there, Use::Write);
      for (uint32_t n = 0; n < k.objects[o].count; ++n) {
        const uint32_t i = static_cast<uint32_t>(varOf(Ref{o, n}));
        const V was = readVar(i);
        V now = merge(l, o, [&] { return was; }, v, valid, bits);
        giveVar(i, select(And(And(there, valid), cmp(LLVMIntEQ, at, x.ci64(n))), now, was));
      }
      return;
    }
    if (elem >= k.objects[o].count) return;  // no such element
    if (nba) {
      const uint32_t r = regOf[refOf(o, elem)], w = regs[r].w;
      V now = merge(
          l, o,
          [&] {
            return slow ? V{loadCell(next[r], w), loadCell(nextB[r], w), w}
                        : V{loadCell(next[r], w), nullptr, w, nextB[r] ? load(x.i1, nextB[r]) : nullptr};
          },
          v, valid, bits);
      if (!full(valid)) {  // an index that names no bit writes nothing
        LLVMBasicBlockRef in = block(), out1 = block();
        LLVMBuildCondBr(B(), valid, in, out1);
        to(in);
        writeReg(r, now);
        LLVMBuildBr(B(), out1);
        to(out1);
      } else {
        writeReg(r, now);
      }
      return;
    }
    const int i = varOf(Ref{o, elem});
    V now = merge(l, o, [&] { return readVar(static_cast<uint32_t>(i)); }, v, valid, bits);
    if (!full(valid)) now = select(valid, now, readVar(static_cast<uint32_t>(i)));
    giveVar(static_cast<uint32_t>(i), now);
  }
  void giveVar(uint32_t i, V now) {
    const Var& var = body->vars[i];
    LLVMValueRef b = slow ? now.b : now.u;
    store(now.a, var.a);
    store(b ? b : num(slow ? var.w : 1, 0), var.b);
    body->now[i] = b ? Some : All;
  }
  std::function<void(Place)> onPlace;            // told of each statement before it is made
  std::function<void(uint32_t r, V v)> onWrite;  // told before
  void writeReg(uint32_t r, V v) {
    if (onWrite) onWrite(r, v);
    wrote[r] = 1;
    storeCell(v.a, next[r], v.w);
    if (slow) {
      storeCell(v.b ? v.b : num(v.w, 0), nextB[r], v.w);
      return;
    }
    if (v.u && !nextB[r]) nextB[r] = cell(x.i1, num(1, 0)), stops = true;
    if (nextB[r]) store(v.u ? v.u : num(1, 0), nextB[r]);
  }
  // The items of a `case` that are constants: they may have x and z bits, whichever version this is.
  std::vector<V> fixedItems(const std::vector<uint32_t>& t) {
    const bool planes = std::exchange(slow, true);
    std::vector<V> fixed(t[0] / 2);
    for (uint32_t i = 0; i < t[0]; i += 2)
      if (k.exprs[t[1 + i]].op == EOp::Const) fixed[i / 2] = ex(t[1 + i]);
    slow = planes;
    return fixed;
  }
  LLVMValueRef matches(uint8_t kind, V s,
                       V v) {  // lv::caseMatch: casez (1) ignores z bits of either side, casex (2) x and z
    if (kind == 0 || (!s.b && !v.b)) return Not(differ(s, v), 1);
    LLVMValueRef sb = s.b ? s.b : num(s.w, 0), vb = v.b ? v.b : num(s.w, 0);
    auto z = [&](LLVMValueRef a, LLVMValueRef b) {
      return And(Not(a, s.w), b);
    };
    LLVMValueRef dont = kind == 2 ? Or(sb, vb) : Or(z(s.a, sb), z(v.a, vb));
    return Not(nonzero(And(Or(Xor(s.a, v.a), Xor(sb, vb)), Not(dont, s.w))), 1);
  }

  // Instructions 1 .. n - 2, jumps forward only. `enable`: whether the body runs at all.
  void run(const Code& code, LLVMValueRef enable) {
    const size_t n = code.ins.size();
    Body& me = *body;
    const std::vector<uint32_t>* keep = std::exchange(keeps, nullptr);
    const std::set<Ref> own = assigned(code);
    for (const Ref& r : own) {
      const uint32_t w = k.objects[r.obj].width;
      Var v{r, cell(ty(w), nullptr), cell(slow ? ty(w) : x.i1, nullptr), w};
      if (d.cls[r.obj] == Class::State) {
        const V now = loadReg(regOf[refOf(r.obj, r.elem)]);
        store(now.a, v.a), store(slow ? now.b : num(1, 0), v.b);
        me.now.push_back(slow ? Some : All);
      } else if (keep) {  // (in the order of Design::drivenBy)
        LLVMValueRef p = bytePtr(st, (*keep)[me.vars.size()]);
        store(loadCell(p, w), v.a),
            store(slow ? loadCell(bytePtr(st, (*keep)[me.vars.size()] + wirePlanes), w) : num(1, 0), v.b);
        me.now.push_back(slow ? Some : All);
      } else {
        // The plan has seen to it that every bit is written before it is read (writesFirst). One bit `u` for all cannot
        // say that, when they are written one after the other: it says from the beginning that nothing is unknown.
        store(onesOf(w), v.a), store(slow ? onesOf(w) : num(1, 0), v.b);
        me.now.push_back(None);
      }
      me.at[r] = static_cast<uint32_t>(me.vars.size());
      me.vars.push_back(v);
    }
    std::vector<LLVMBasicBlockRef> blocks(n, nullptr);
    std::vector<std::vector<uint8_t>> at(n);
    std::vector<uint8_t> came(n, 0);
    LLVMBasicBlockRef last = block();
    auto arrive = [&](uint32_t pc) {  // from here to pc: what is known there
      if (pc >= n - 1) pc = static_cast<uint32_t>(n - 1);
      if (!blocks[pc]) blocks[pc] = pc == n - 1 ? last : block();
      came[pc] = 1;
      if (at[pc].empty())
        at[pc] = me.now;
      else
        for (size_t i = 0; i < me.now.size(); ++i)
          if (at[pc][i] != me.now[i]) at[pc][i] = Some;
      return blocks[pc];
    };
    if (enable) {
      LLVMBasicBlockRef in = block();
      LLVMBuildCondBr(B(), enable, in, arrive(static_cast<uint32_t>(n - 1)));
      to(in);
    }
    std::map<uint32_t, uint32_t> loopEnds;  // the test of a loop that stays one -> the jump back to it (dig::backJump)
    for (uint32_t pc = 1; pc + 1 < n; ++pc)
      if (backJump(code, pc)) loopEnds[code.ins[pc].a] = pc;
    uint32_t loopsEnd = 0;
    bool open1 = true;
    for (uint32_t pc = 1; pc + 1 < n; ++pc) {
      const auto loop = loopEnds.find(pc);
      if (loop != loopEnds.end() && !blocks[pc]) blocks[pc] = block("loop");
      if (blocks[pc]) {
        if (open1) LLVMBuildBr(B(), arrive(pc));
        to(blocks[pc]);
        if (!came[pc]) {  // nobody comes here
          LLVMBuildUnreachable(B());
          open1 = false;
          continue;
        }
        me.now = at[pc];
        open1 = true;
      }
      if (!open1) continue;
      if (loop != loopEnds.end()) {  // the second time there is what the first has left
        loopsEnd = std::max(loopsEnd, loop->second);
        for (uint32_t i = pc; i < loop->second; ++i) {
          if (code.ins[i].op == SOp::Assign)
            for (const Ref& w : assignedBy(code.ins[i]))
              if (const int v = varOf(w); v >= 0) me.now[static_cast<size_t>(v)] = Some;
          if (code.ins[i].op == SOp::AssignNB && !asked) eachReg(code.ins[i].a, [&](uint32_t r) { wrote[r] = 1; });
        }
      }
      inLoop = pc < loopsEnd;
      if (onPlace) onPlace(Place{running, pc});
      evaluateAt(pc);
      const Instr& in = code.ins[pc];
      switch (in.op) {
        case SOp::Assign: write(in.a, ex(in.b), false); break;
        case SOp::AssignNB:
          if (!asked) write(in.a, ex(in.b), true);
          break;
        case SOp::SysTask:  // Kernel::sayOnly has done it, if this cycle comes here
          if (asked) {
            auto it = asked->find(pc);
            const FlowKernel::Say& s = *(it == asked->end() ? asked->at(0) : it->second);
            for (const auto& [e, a, b, w] : s.args) {
              const V v = decided(ex(e));
              storeCell(v.a, bytePtr(st, a), w);
              storeCell(v.b ? v.b : num(w, 0), bytePtr(st, b), w);
            }
            storeCell(num(1, 1), bytePtr(st, s.on), 1);
          }
          break;
        case SOp::Jump:
          if (in.a < pc) {
            LLVMValueRef turns = cell(x.i64, x.ci64(0)), n1 = LLVMBuildAdd(B(), load(x.i64, turns), x.ci64(1), "");
            store(n1, turns);
            LLVMBasicBlockRef stuck = block("stuck");
            LLVMBuildCondBr(B(), cmp(LLVMIntULT, n1, x.ci64(uint64_t(1) << 26)), blocks[in.a], stuck);
            to(stuck);
            LLVMTypeRef params[] = {x.i32}, type = LLVMFunctionType(x.voidTy, params, 1, 0);
            LLVMValueRef f = LLVMGetNamedFunction(x.mod, "vd_stuck"), args[] = {x.ci32(in.node)};
            LLVMBuildCall2(B(), type, f ? f : LLVMAddFunction(x.mod, "vd_stuck", type), args, 1, "");
            LLVMBuildUnreachable(B());
          } else {
            LLVMBuildBr(B(), arrive(in.a));
          }
          open1 = false;
          break;
        case SOp::JumpIfNot: {
          LLVMValueRef one, z;
          truth(decided(ex(in.b)), one, z);
          if (loop != loopEnds.end() && !slow && bail)
            one = And(one, Not(load(x.i1, bail), 1));  // given up: not on and on with some value
          LLVMBasicBlockRef then = block();
          LLVMBuildCondBr(B(), one, then, arrive(in.a));
          to(then);
          break;
        }
        case SOp::Case:
          choose(code, in, arrive);
          open1 = false;
          break;
        default: break;
      }
    }
    inLoop = false;
    if (open1) LLVMBuildBr(B(), arrive(static_cast<uint32_t>(n - 1)));
    to(last);
    if (!at[n - 1].empty()) me.now = at[n - 1];
  }
  // A `case` with constant items as a table over the values of its selector (or the first of them, as far as there are
  // items): what the arm assigns, when every arm assigns a constant to one variable; else which arm it is.
  std::map<std::string, LLVMValueRef> tables;
  LLVMValueRef tableOf(const std::vector<uint64_t>& rows, uint32_t bytes) {
    LLVMValueRef& all =
        tables[std::string(reinterpret_cast<const char*>(rows.data()), rows.size() * 8) + static_cast<char>(bytes)];
    if (!all) {
      std::vector<LLVMValueRef> es;
      for (uint64_t v : rows) es.push_back(LLVMConstInt(intTy(8 * bytes), v, 0));
      all = x.privateConstant(LLVMConstArray2(intTy(8 * bytes), es.data(), es.size()), "vd_case");
    }
    return all;
  }
  template <class Arrive>
  bool lookUp(const Code& code, const Instr& in, Arrive&& arrive) {
    const std::vector<uint32_t>& t = code.caseTables[in.b];
    const uint32_t n = t[0] / 2, sel1 = dig::selector(k, in.a), w = k.exprs[sel1].width;
    if (n < 8 || w > 64) return false;
    uint64_t span = 0;
    for (uint32_t i = 0; i < t[0]; i += 2) {
      const Expr& e = k.exprs[t[1 + i]];
      if (e.op != EOp::Const) return false;
      if (w <= 12) continue;
      const LogicVec& v = k.consts[e.a];
      if (v.hasUnknown() || e.width > 64) return false;
      if (w >= 64 || v.a()[0] < uint64_t(1) << w) span = std::max(span, v.a()[0] + 1);
    }
    if (w <= 12)
      span = uint64_t(1) << w;
    else if (!span || span > 65536 || span > std::max<uint64_t>(4096, 16 * uint64_t(n)))
      return false;
    std::vector<uint32_t> arm(span, in.c);  // per value: the statement it goes to
    std::vector<uint8_t> found(span, 0);
    for (uint32_t i = 0; i < t[0]; i += 2) {
      const LogicVec& v = k.consts[k.exprs[t[1 + i]].a];
      uint64_t care = ~uint64_t(0);
      bool never = false;  // it has bits that no known value matches
      for (uint32_t j = 0; j < v.words(); ++j) {
        const uint64_t dont = in.flags == 0   ? 0
                              : in.flags == 1 ? v.b()[j] & ~v.a()[j]
                                              : v.b()[j];  // casez: z, casex: x and z (lv::caseMatch)
        never = never || (v.b()[j] & ~dont) || (j && (v.a()[j] & ~dont));
        if (!j) care = ~dont;
      }
      const uint64_t a = v.a()[0] & care & ones(std::min(v.width(), 64u));
      if (never) continue;
      if ((care & ones(std::min(v.width(), 64u))) == ones(std::min(v.width(), 64u))) {
        if (a < span && !std::exchange(found[a], 1)) arm[a] = t[2 + i];
        continue;
      }
      for (uint64_t at = 0; at < span; ++at)
        if ((at & care) == a && !std::exchange(found[at], 1)) arm[at] = t[2 + i];
    }
    // What the arms do.
    uint32_t end = kNone32, lval = kNone32;
    auto constant = [&](uint32_t pc, uint64_t& v) {  // what the arm at pc assigns
      if (pc + 1 >= code.ins.size() || code.ins[pc].op != SOp::Assign || !Design::value(k, code.ins[pc].b, v))
        return false;
      const LVal& l = k.lvals[code.ins[pc].a];
      if (l.op != LOp::Whole || l.index != kNone32 || l.width > 64 || l.width != k.objects[k.rep(l.obj)].width)
        return false;
      if (lval == kNone32) lval = code.ins[pc].a;
      if (k.rep(k.lvals[lval].obj) != k.rep(l.obj)) return false;
      v &= ones(l.width);
      const uint32_t to1 = code.ins[pc + 1].op == SOp::Jump ? code.ins[pc + 1].a : pc + 1;
      if (end == kNone32) end = to1;
      return end == to1;  // (an arm that does more goes elsewhere)
    };
    std::map<uint32_t, uint64_t> value;     // per arm
    bool constants = true, holes = w > 12;  // holes: some values go to the statement after the items
    for (uint64_t at = 0; at < span; ++at) {
      holes = holes || !found[at];
      if (!found[at] || value.count(arm[at])) continue;
      constants = constants && constant(arm[at], value[arm[at]]);
    }
    constants = constants && !value.empty() && varOf(Ref{k.rep(k.lvals[lval].obj), 0}) >= 0;
    uint64_t other = 0;
    const uint32_t was = end;
    const bool keeps = constants && in.c == end;  // ... with no default: the variable stays as it is
    const bool otherToo = constants && !keeps && constant(in.c, other) && was == end;  // ... which is a constant, too
    end = was;
    if (!constants && w > 12) return false;
    const V s = decided(ex(sel1));
    if (s.b && !zero(s.b)) {  // with unknown bits: one item after the other, or none
      LLVMBasicBlockRef known = block("known"), dark = block("dark");
      LLVMBuildCondBr(B(), nonzero(s.b), dark, known);
      to(dark);
      if (in.flags == 0 && plainItems(t))
        LLVMBuildBr(B(), arrive(in.c));
      else
        oneByOne(t, in, V{fit(s.a, w, k.exprs[in.a].width), fit(s.b, w, k.exprs[in.a].width), k.exprs[in.a].width},
                 arrive);
      to(known);
    }
    LLVMValueRef at = LLVMTypeOf(s.a) == x.i64 ? s.a : LLVMBuildZExt(B(), s.a, x.i64, ""), inside = nullptr;
    if (w > 12) {
      inside = cmp(LLVMIntULT, at, x.ci64(span));
      at = LLVMBuildSelect(B(), inside, at, x.ci64(0), "");
    }
    auto row = [&](const std::vector<uint64_t>& rows, uint32_t width) {
      const uint32_t bytes = cellBytes(width);
      return loadCell(LLVMBuildInBoundsGEP2(B(), intTy(8 * bytes), tableOf(rows, bytes), &at, 1, ""), width);
    };
    if (constants) {
      const uint32_t wide = k.lvals[lval].width;
      std::vector<uint64_t> rows(span), hits(found.begin(), found.end());
      for (uint64_t i = 0; i < span; ++i) rows[i] = found[i] ? value.at(arm[i]) : other;
      LLVMValueRef hit = nullptr;  // the value is of an item
      if (holes && !otherToo) {
        if (std::find(hits.begin(), hits.end(), 0) != hits.end()) hit = row(hits, 1);
        if (inside) hit = hit ? And(hit, inside) : inside;
      }
      if (holes && !otherToo && !keeps) {
        LLVMBasicBlockRef yes = block(), no = arrive(in.c);
        LLVMBuildCondBr(B(), hit, yes, no);
        to(yes);
        hit = nullptr;
      }
      V v{row(rows, wide), nullptr, wide};
      if (otherToo && inside) v = select(inside, v, lit(other, wide));
      if (hit) v = select(hit, v, readVar(static_cast<uint32_t>(varOf(Ref{k.rep(k.lvals[lval].obj), 0}))));
      write(lval, v, false);
      LLVMBuildBr(B(), arrive(end));
      return true;
    }
    std::map<uint32_t, uint32_t> number;
    std::vector<uint64_t> rows(span);
    for (uint64_t i = 0; i < span; ++i)
      rows[i] = number.try_emplace(arm[i], static_cast<uint32_t>(number.size())).first->second;
    LLVMValueRef which = row(rows, 16),
                 sw = LLVMBuildSwitch(B(), which, arrive(arm[0]), static_cast<unsigned>(number.size()));
    for (auto& [pc, i] : number)
      if (i) LLVMAddCase(sw, num(16, i), arrive(pc));
    return true;
  }
  bool plainItems(const std::vector<uint32_t>& t) const {
    for (uint32_t i = 0; i < t[0]; i += 2)
      if (k.consts[k.exprs[t[1 + i]].a].hasUnknown()) return false;
    return true;
  }
  template <class Arrive>
  void oneByOne(const std::vector<uint32_t>& t, const Instr& in, V s, Arrive&& arrive) {
    std::vector<V> fixed = fixedItems(t);
    for (uint32_t i = 0; i < t[0]; i += 2) {
      V v = fixed[i / 2].a ? fixed[i / 2] : decided(ex(t[1 + i]));
      LLVMValueRef hit = matches(in.flags, s, v);
      LLVMBasicBlockRef no = block();
      LLVMBuildCondBr(B(), hit, arrive(t[2 + i]), no);
      to(no);
    }
    LLVMBuildBr(B(), arrive(in.c));
  }
  template <class Arrive>
  void choose(const Code& code, const Instr& in, Arrive&& arrive) {
    const std::vector<uint32_t>& t = code.caseTables[in.b];
    if (lookUp(code, in, arrive)) return;
    V s = decided(ex(in.a));
    bool plain = !s.b && s.w <= 64 && s.w > 1;
    std::vector<std::pair<uint64_t, uint32_t>> items;
    std::set<uint64_t> seen;
    for (uint32_t i = 0; i < t[0] && plain; i += 2) {
      uint64_t v;
      if (!Design::value(k, t[1 + i], v)) {
        // An item with x or z bits: never equal to a known selector (casez, casex: a mask).
        plain = in.flags == 0 && k.exprs[t[1 + i]].op == EOp::Const;
        continue;
      }
      if (seen.insert(v & ones(s.w)).second) items.emplace_back(v & ones(s.w), t[2 + i]);
    }
    if (plain) {
      LLVMValueRef sw = LLVMBuildSwitch(B(), s.a, arrive(in.c), static_cast<unsigned>(items.size()));
      for (auto& [v, pc] : items) LLVMAddCase(sw, num(s.w, v), arrive(pc));
      return;
    }
    oneByOne(t, in, s, arrive);
  }

  // One cycle of the processes.
  void process(uint32_t pi, LLVMValueRef enable) {
    const Code& code = d.codeOf(pi);
    Body mine;
    body = &mine;
    if (!trial)  // what this process writes first, and somebody reads later
      for (const Instr& in : code.ins)
        if (in.op == SOp::AssignNB || in.op == SOp::Assign)
          eachReg(in.a, [&](uint32_t r) {
            if (late[r] && !old[r].a) old[r] = loadReg(r);
          });
    running = processText.at(pi);
    evaluateAt(0);
    run(code, enable);
    running = 0;
    for (uint32_t i = 0; i < mine.vars.size(); ++i) {
      const Ref& r = mine.vars[i].ref;
      if (d.cls[r.obj] == Class::State && !asked) writeReg(regOf[refOf(r.obj, r.elem)], readVar(i));
    }
    body = nullptr;
  }
  template <class Fn>
  void eachReg(uint32_t lval, Fn&& fn) const {  // the registers an lvalue names
    d.leaves(lval, [&](const LVal& l) {
      const uint32_t o = k.rep(l.obj);
      if (d.memory[o] || d.cls[o] != Class::State) return;
      d.eachElement(l, [&](uint32_t elem) { fn(regOf[refOf(o, elem)]); });
    });
  }

  // ---- functions ----
  void begin(const std::string& name, LLVMTypeRef result,
             std::vector<LLVMTypeRef> params) {  // the state and the inputs come first
    params.insert(params.begin(), {x.ptr, x.ptr});
    fn = LLVMAddFunction(x.mod, name.c_str(),
                         LLVMFunctionType(result, params.data(), static_cast<unsigned>(params.size()), 0));
    LLVMSetLinkage(fn, LLVMInternalLinkage);
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    x.attr(fn, slow ? kSlowCycleFunction : kCycleFunction, "");
    x.attr(fn, 1, "noalias"), x.attr(fn, 2, "noalias");
    st = LLVMGetParam(fn, 0), uni = LLVMGetParam(fn, 1);
    allocas = block("entry");
    first = block("start");
    to(first);
    for (auto* v : {&cur, &curB, &next, &nextB}) v->assign(regs.size(), nullptr);
    old.assign(regs.size(), V{}), wrote.assign(regs.size(), 0);
    nets.clear(), evaluated.clear(), evaluating.clear(), sites.clear(), direct.clear();
    reads = Reads();
    stops = false;
    bail = nullptr;
    body = nullptr;
  }
  LLVMBasicBlockRef first = nullptr;
  LLVMValueRef end() {
    to(allocas);
    LLVMBuildBr(B(), first);
    return std::exchange(fn, nullptr);
  }
  // Ends the function in place, with false, if something unknown was in the way.
  void check() {
    if (!stops || slow) return;
    LLVMValueRef bad = load(x.i1, bail);
    for (uint32_t r = 0; r < regs.size(); ++r)
      if (nextB[r]) bad = Or(bad, load(x.i1, nextB[r]));
    LLVMBasicBlockRef stop = block("stop"), go = block("go");
    LLVMBuildCondBr(B(), bad, stop, go);
    to(stop);
    LLVMBuildRet(B(), num(1, 0));
    to(go);
  }
  // The write of a memory word that `s` keeps.
  void put(const Site& s) {
    const Mem& m = mems[s.mem];
    LLVMValueRef at = load(x.i64, s.at), p = wordPtr(m, at, false), q = wordPtr(m, at, true), v = loadCell(s.a, m.w),
                 u = slow ? loadCell(s.b, m.w) : num(m.w, 0);
    if (s.bits) {
      LLVMValueRef keep = Not(loadCell(s.bits, m.w), m.w);
      v = Or(And(loadCell(p, m.w), keep), v);
      u = Or(And(loadCell(q, m.w), keep), u);
    }
    storeCell(u, q, m.w);
    storeCell(v, p, m.w);
  }
};

}  // namespace vams::be::cyc
