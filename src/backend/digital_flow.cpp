// The kernel of a component that has no equals (digital_cycle.cpp has those with many): its
// clocked processes and the logic they read as one program, one after the other.
//
//   for each cycle: the logic and the processes, then the writes of memories
//
// The registers stay in memory, each at its place: a processor has too few of its own, and moving
// values between them costs more than the loads. A process writes a register where the statement
// stands; who reads it later in the same cycle has loaded it before (`old`).
//
// A value is an integer of its own size (a bit, 32, 64 bits, whole words above), with every
// bit above its width clear. `if` and `case` stay branches: LLVM turns the short ones into
// selects. Logic that a single statement reads is evaluated there, under its conditions; what
// several read, once, before the first of them.
//
// Exact as the kernels of digital_cycle.cpp are: a value has a second plane `b` of its unknown
// bits, null where the text shows that no bit can be unknown. There are two versions. The other
// than the slow one has a single bit `u` in place of `b`: some bit may be unknown (a memory word
// has one, an index is out of range). A cycle in which that reaches a register, a memory or a
// decision does not happen there (`bail`; the state is then the one before it). The slow one has
// both planes of everything, and does that cycle, and more of them when they are frequent;
// `drive` changes from one to the other.
#include <bit>

#include "digital_design.h"

namespace vams::be::cyc {
namespace {

struct V {
  LLVMValueRef a = nullptr, b = nullptr;   // b null: every bit known
  uint32_t w = 1;
  LLVMValueRef u = nullptr;                // fast version, in place of b: whether some bit is unknown
};
uint32_t wordsOf(uint32_t w) { return (w + 63) / 64; }
uint32_t cellBytes(uint32_t w) { return w <= 8 ? 1 : w <= 16 ? 2 : w <= 32 ? 4 : 8 * wordsOf(w); }   // in memory

struct Flow {
  Unit& x;
  const Kernel& k;
  Design& d;
  const Shape& c;
  Uniforms& uniforms;
  FlowKernel out;

  struct Reg {
    uint32_t ref = kNone32, w = 1, at = 0, plane = 0;   // places in the state: of the value, of its unknown bits
    bool written = false;
  };
  struct Mem {
    uint32_t ref = kNone32, w = 1, stride = 1, depth = 0;
    uint64_t at = 0, plane = 0;
  };
  std::vector<Reg> regs;
  std::vector<Mem> mems;
  std::vector<uint32_t> regOf, memOf;   // per ref

  Flow(Unit& unit, Design& design, const Shape& shape, Uniforms& u) : x(unit), k(design.k), d(design), c(shape), uniforms(u) {}

  // ---- integers ----
  LLVMBuilderRef B() const { return x.b; }
  LLVMTypeRef intTy(uint32_t bits) const { return LLVMIntTypeInContext(x.c, bits); }
  static uint32_t bitsFor(uint32_t w) { return w == 1 ? 1 : w <= 32 ? 32 : 64 * wordsOf(w); }
  LLVMTypeRef ty(uint32_t w) const { return intTy(bitsFor(w)); }
  LLVMValueRef num(uint32_t w, uint64_t v) const { return LLVMConstInt(ty(w), v, 0); }
  LLVMValueRef onesOf(uint32_t w) const { return onesIn(w, w); }
  LLVMValueRef onesIn(uint32_t n, uint32_t w) const {   // the n lowest bits, in the type of width w
    const uint32_t t = bitsFor(w);
    std::vector<uint64_t> words((t + 63) / 64, 0);
    for (uint32_t i = 0; i < words.size(); ++i) words[i] = n >= 64 * (i + 1) ? ~uint64_t(0) : n > 64 * i ? ones(n - 64 * i) : 0;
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
  LLVMValueRef Not(LLVMValueRef p, uint32_t w) { return Xor(p, onesOf(w)); }   // of a value of width w
  LLVMValueRef cut(LLVMValueRef p, uint32_t w) { return bitsFor(w) == w ? p : And(p, onesOf(w)); }   // the bits above w cleared
  LLVMValueRef fit(LLVMValueRef p, uint32_t w, uint32_t to) {   // zero-extended, or cut
    if (!p || w == to) return p;
    LLVMTypeRef t = ty(to);
    if (to > w) return bitsFor(w) == bitsFor(to) ? p : LLVMBuildZExt(B(), p, t, "");
    if (bitsFor(w) != bitsFor(to)) p = LLVMBuildTrunc(B(), p, t, "");
    return cut(p, to);
  }
  LLVMValueRef sext(LLVMValueRef p, uint32_t w) {   // sign-extended to its whole integer
    const uint32_t t = bitsFor(w);
    if (t == w) return p;
    LLVMValueRef s = LLVMConstInt(intTy(t), t - w, 0);
    return LLVMBuildAShr(B(), LLVMBuildShl(B(), p, s, ""), s, "");
  }
  LLVMValueRef cmp(LLVMIntPredicate p, LLVMValueRef a, LLVMValueRef b) { return LLVMBuildICmp(B(), p, a, b, ""); }
  LLVMValueRef nonzero(LLVMValueRef p) { return !p ? num(1, 0) : LLVMTypeOf(p) == x.i1 ? p : cmp(LLVMIntNE, p, LLVMConstNull(LLVMTypeOf(p))); }
  LLVMValueRef sel(LLVMValueRef m, LLVMValueRef t, LLVMValueRef f) { return t == f || full(m) ? t : zero(m) ? f : LLVMBuildSelect(B(), m, t, f, ""); }
  LLVMValueRef selPlane(LLVMValueRef m, LLVMValueRef t, LLVMValueRef f, uint32_t w) {   // null: all 0
    if (!t && !f) return nullptr;
    return sel(m, t ? t : num(w, 0), f ? f : num(w, 0));
  }

  // ---- values ----
  V lit(uint64_t a, uint32_t w) { return V{num(w, a & ones(w)), nullptr, w}; }
  V unknown(uint32_t w) { return slow ? V{onesOf(w), onesOf(w), w} : V{onesOf(w), nullptr, w, num(1, 1)}; }
  V zed(uint32_t w) { return slow ? V{num(w, 0), onesOf(w), w} : unknown(w); }
  V resized(V v, uint32_t to) { return V{fit(v.a, v.w, to), fit(v.b, v.w, to), to, v.u}; }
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
  LLVMValueRef up(LLVMValueRef p, uint32_t by) { return by ? LLVMBuildShl(B(), p, LLVMConstInt(LLVMTypeOf(p), by, 0), "") : p; }
  LLVMValueRef down(LLVMValueRef p, uint32_t by) { return by ? LLVMBuildLShr(B(), p, LLVMConstInt(LLVMTypeOf(p), by, 0), "") : p; }
  V concat(V hi, V lo) {
    const uint32_t w = hi.w + lo.w;
    auto join = [&](LLVMValueRef h, LLVMValueRef l) -> LLVMValueRef {
      if (!h && !l) return nullptr;
      LLVMValueRef r = l ? fit(l, lo.w, w) : nullptr;
      return h ? Or(r, up(fit(h, hi.w, w), lo.w)) : r;
    };
    return V{join(hi.a, lo.a), join(hi.b, lo.b), w, Or(hi.u, lo.u)};
  }
  V part(V v, uint32_t lo, uint32_t w) {   // inside v
    if (lo == 0) return resized(v, w);
    auto piece = [&](LLVMValueRef p) -> LLVMValueRef {
      if (!p) return nullptr;
      p = down(p, lo);
      if (bitsFor(v.w) != bitsFor(w)) p = LLVMBuildTrunc(B(), p, ty(w), "");
      return lo + w == v.w ? p : cut(p, w);
    };
    return V{piece(v.a), piece(v.b), w, v.u};
  }
  V bitsOf(V v, int64_t lo, uint32_t w) {   // bits outside are x
    if (lo >= 0 && lo + int64_t(w) <= int64_t(v.w)) return part(v, static_cast<uint32_t>(lo), w);
    if (lo >= int64_t(v.w) || lo + int64_t(w) <= 0) return unknown(w);
    V r;
    bool have = false;
    auto push = [&](V piece) { r = have ? concat(piece, r) : piece, have = true; };
    if (lo < 0) push(unknown(static_cast<uint32_t>(-lo)));
    const int64_t from = std::max<int64_t>(lo, 0), to = std::min<int64_t>(lo + w, v.w);
    push(part(v, static_cast<uint32_t>(from), static_cast<uint32_t>(to - from)));
    if (lo + int64_t(w) > int64_t(v.w)) push(unknown(static_cast<uint32_t>(lo + w - v.w)));
    return r;
  }
  V select(LLVMValueRef m, V t, V f) { return V{sel(m, t.a, f.a), selPlane(m, t.b, f.b, t.w), t.w, selPlane(m, t.u, f.u, 1)}; }
  void truth(V v, LLVMValueRef& one, LLVMValueRef& zeroBit) {
    if (!v.b) {
      one = nonzero(v.a), zeroBit = Not(one, 1);
      return;
    }
    one = nonzero(And(v.a, Not(v.b, v.w)));
    zeroBit = Not(nonzero(Or(v.a, v.b)), 1);
  }
  V bit3(LLVMValueRef one, LLVMValueRef zeroBit) {   // neither: x
    LLVMValueRef nz = Not(zeroBit, 1);
    return V{nz, And(nz, Not(one, 1)), 1};
  }
  V orX(LLVMValueRef r, LLVMValueRef unk, uint32_t w) {   // r, or x in all bits where `unk`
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
  LLVMValueRef fn = nullptr, st = nullptr, uni = nullptr, fired = nullptr;
  LLVMBasicBlockRef allocas = nullptr;   // ends when the function is done
  std::vector<LLVMValueRef> next, nextB; // per register: where its value of the next cycle goes, and its unknown bits (fast: a flag, made when some are written)
  std::vector<V> old;                    // ... its value of this cycle, loaded before it is written
  std::vector<uint8_t> wrote, late;      // ... written so far; read after that (found by a trial run)
  bool slow = false, trial = false;
  LLVMValueRef bail = nullptr;           // an i1 cell: this cycle is not to be done here
  bool stops = false;                    // ... something can set it
  struct Site {   // a write of a memory word, done at the end of the cycle
    uint32_t mem;
    LLVMValueRef on, at, a, b, bits;   // bits null: all
  };
  std::vector<Site> sites;

  LLVMBasicBlockRef block(const char* n = "") { return LLVMAppendBasicBlockInContext(x.c, fn, n); }
  bool open() const { return LLVMGetInsertBlock(B()) && !LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(B())); }
  void to(LLVMBasicBlockRef b) { LLVMPositionBuilderAtEnd(B(), b); }
  LLVMValueRef cell(LLVMTypeRef t, LLVMValueRef init) {   // a variable of the function; init: at its start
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
  LLVMValueRef loadCell(LLVMValueRef p, uint32_t w) {   // from the state
    LLVMTypeRef t = intTy(8 * cellBytes(w));
    LLVMValueRef v = load(t, p);
    LLVMSetAlignment(v, std::min(8u, cellBytes(w)));
    if (w == 1) return LLVMBuildTrunc(B(), v, x.i1, "");
    return t == ty(w) ? v : LLVMBuildZExt(B(), v, ty(w), "");
  }
  void storeCell(LLVMValueRef v, LLVMValueRef p, uint32_t w) {
    LLVMTypeRef t = intTy(8 * cellBytes(w));
    if (w == 1) v = LLVMBuildZExt(B(), v, t, "");
    else if (t != ty(w)) v = LLVMBuildTrunc(B(), v, t, "");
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
  struct Var {   // a variable a body assigns with =
    Ref ref;
    LLVMValueRef a, b;   // b: of the unknown bits, or (fast) whether there are any
    uint32_t w;
  };
  struct Body {
    Context where = InProcess;
    std::vector<Var> vars;
    std::vector<uint8_t> now;   // per var, at this point (Known)
  };
  Body* body = nullptr;
  uint32_t numSites = 0;
  struct Seg {
    uint32_t lo;
    V v;
  };
  std::map<Ref, std::vector<Seg>> nets;
  std::set<uint32_t> evaluated, evaluating;
  static constexpr uint32_t kShared = kNone32;
  std::map<uint32_t, uint32_t> siteOf;   // per unit: the one statement that needs it, or kShared

  uint32_t refOf(uint32_t o, uint32_t elem) const { return c.refN.at(Ref{o, elem}); }
  int varOf(Ref r) const {
    for (size_t i = 0; body && i < body->vars.size(); ++i)
      if (body->vars[i].ref == r) return static_cast<int>(i);
    return -1;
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
  V loadReg(uint32_t r) { return V{loadCell(next[r], regs[r].w), slow ? loadCell(nextB[r], regs[r].w) : nullptr, regs[r].w}; }
  V external(uint32_t o, uint32_t elem) {
    const uint32_t w = k.objects[o].width;
    if (w > 64) throw Refuse{"a wide input"};
    const uint32_t u = uniforms.of(k.objRt[o].slot + elem, o, w, body ? body->where : InNet);
    out.reads.insert(u);
    LLVMValueRef i = x.ci64(u), v = load(x.i64, LLVMBuildInBoundsGEP2(B(), x.i64, uni, &i, 1, ""));
    return V{w > 32 ? v : LLVMBuildTrunc(B(), v, ty(w), ""), nullptr, w};
  }
  V netBits(uint32_t o, uint32_t elem, int64_t lo, uint32_t w) {
    if (lo < 0 || lo + int64_t(w) > int64_t(k.objects[o].width)) return bitsOf(netBits(o, elem, 0, k.objects[o].width), lo, w);
    for (uint32_t u : d.drivers[o])
      if (c.drives(u, o, elem, lo, w)) unit(u);
    std::vector<Seg> parts;
    for (const Seg& s : nets[Ref{o, elem}])
      if (s.lo < lo + w && lo < int64_t(s.lo) + s.v.w) parts.push_back(s);
    std::sort(parts.begin(), parts.end(), [](const Seg& p, const Seg& q) { return p.lo < q.lo; });
    V r;
    bool have = false;
    uint32_t at = static_cast<uint32_t>(lo);
    const uint32_t end = at + w;
    auto push = [&](V piece) { r = have ? concat(piece, r) : piece, have = true, at += piece.w; };
    for (const Seg& s : parts) {
      if (s.lo > at) push(zed(s.lo - at));   // undriven: z
      const uint32_t last = std::min(end, s.lo + s.v.w);
      if (last > at) push(part(s.v, at - s.lo, last - at));
    }
    if (at < end) push(zed(end - at));
    return r;
  }
  void unit(uint32_t u) {
    if (evaluated.count(u)) return;
    if (!evaluating.insert(u).second) throw Refuse{"a loop of combinational logic"};
    Body mine, *outer = body;
    mine.where = InNet;
    body = &mine;
    const Plan::Unit& un = k.plan.units[u];
    if (un.proc) {
      const Code& code = d.codeOf(un.id);
      prepare(code);
      run(code, nullptr);
      for (uint32_t i = 0; i < mine.vars.size(); ++i) nets[mine.vars[i].ref].push_back(Seg{0, readVar(i)});
    } else {
      const ContAssign& a = k.assigns[un.id];
      uint32_t pos = k.lvals[a.lval].width;
      V v = resized(ex(a.expr), pos);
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
        d.element(o, e.b, elem);
        if (elem < k.objects[o].count) net(o, elem, 0, e.width);
        return;
      case EOp::PartSel:
        if (c.direct(e.a, o, elem)) return net(o, elem, static_cast<int32_t>(e.b), e.width);
        return demand(e.a, unitOf);
      case EOp::BitSel: {
        int64_t at;
        if (Design::constant(k, e.b, at) && c.direct(e.a, o, elem)) return net(o, elem, at == INT64_MIN ? -1 : elab::dimAt(k.extra, e.c).offset(at), 1);
        return demand(e.a, unitOf), demand(e.b, unitOf);
      }
      case EOp::Concat: return list(e.a);
      case EOp::SysCall: return list(e.b);
      case EOp::Repl: return demand(e.b, unitOf);
      case EOp::Neg: case EOp::BitNot: case EOp::LogNot: case EOp::RedAnd: case EOp::RedNand: case EOp::RedOr: case EOp::RedNor:
      case EOp::RedXor: case EOp::RedXnor: case EOp::Resize: return demand(e.a, unitOf);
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
      case SOp::Assign: case SOp::AssignNB: demand(in.b, unitOf), demandLval(in.a, unitOf); break;
      case SOp::JumpIfNot: demand(in.b, unitOf); break;
      case SOp::Case:
        demand(in.a, unitOf);
        for (uint32_t i = 0; i < code.caseTables[in.b][0]; i += 2) demand(code.caseTables[in.b][1 + i], unitOf);
        break;
      default: break;
    }
  }
  void need(uint32_t u, uint32_t site) {
    auto [it, isNew] = siteOf.try_emplace(u, site);
    if (!isNew && (it->second == site || it->second == kShared)) return;
    if (!isNew) it->second = kShared;
    const Plan::Unit& un = k.plan.units[u];
    if (!un.proc) {
      demand(k.assigns[un.id].expr, [&](uint32_t v, uint32_t, uint32_t) { need(v, it->second); });
      return;
    }
    it->second = kShared;   // a body: before the statement
    if (isNew) needBody(d.codeOf(un.id));
  }
  void needBody(const Code& code) {
    const uint32_t base = numSites;   // of its statements' numbers
    numSites += static_cast<uint32_t>(code.ins.size());
    std::set<uint32_t> own = assigned(code);
    for (uint32_t pc = 1; pc + 1 < code.ins.size(); ++pc)
      demandInstr(code, code.ins[pc], [&](uint32_t u, uint32_t o, uint32_t) {
        if (!own.count(o)) need(u, base + pc);
      });
  }
  std::set<uint32_t> assigned(const Code& code) const {   // with =
    std::set<uint32_t> own;
    for (const Instr& in : code.ins)
      if (in.op == SOp::Assign) d.leaves(in.a, [&](const LVal& l) { own.insert(k.rep(l.obj)); });
    return own;
  }
  // The logic several statements of a body, or others, read: before it.
  void prepare(const Code& code) {
    const std::set<uint32_t> own = assigned(code);
    for (uint32_t pc = 1; pc + 1 < code.ins.size(); ++pc)
      demandInstr(code, code.ins[pc], [&](uint32_t u, uint32_t o, uint32_t) {
        if (!own.count(o)) prepareUnit(u);
      });
  }
  void prepareUnit(uint32_t u) {
    if (evaluated.count(u)) return;
    const Plan::Unit& un = k.plan.units[u];
    if (siteOf.at(u) == kShared) return unit(u);
    if (!un.proc) demand(k.assigns[un.id].expr, [&](uint32_t v, uint32_t, uint32_t) { prepareUnit(v); });
  }

  // ---- expressions ----
  // Index expression e as a distance from the end the count starts at, 64 bits: a word (`words`)
  // from the left bound, a bit from the right one. `good`: every bit known and the element there
  // (all `width` of them, for a part).
  LLVMValueRef offset(uint32_t e, const Dim& m, uint32_t width, LLVMValueRef& good, bool words, LLVMValueRef* known = nullptr) {
    const Expr& i = k.exprs[e];
    V v = ex(e);
    if (LLVMValueRef unk = unknownIn(v)) good = And(good, Not(unk, 1));
    if (known) *known = good;
    if (i.width > 64) throw Refuse{"an index of more than 64 bits"};
    LLVMValueRef p = i.isSigned() ? v.w == 1 ? LLVMBuildSExt(B(), v.a, x.i64, "") : sext(v.a, v.w) : v.a;
    if (LLVMTypeOf(p) != x.i64) p = i.isSigned() ? LLVMBuildSExt(B(), p, x.i64, "") : LLVMBuildZExt(B(), p, x.i64, "");
    const bool down1 = m.left >= m.right;
    const int64_t zeroAt = words ? m.left : down1 ? m.right : m.right + 1 - int64_t(width);
    const bool minus = words ? down1 : !down1;
    LLVMValueRef at = minus ? LLVMBuildSub(B(), x.ci64(static_cast<uint64_t>(zeroAt)), p, "") : zeroAt ? LLVMBuildSub(B(), p, x.ci64(static_cast<uint64_t>(zeroAt)), "") : p;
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
    LLVMValueRef at = LLVMBuildAdd(B(), offset(e, m, w, in, false, &known), x.ci64(w), "");
    good = And(good, And(known, cmp(LLVMIntULT, LLVMBuildSub(B(), at, x.ci64(1), ""), x.ci64(uint64_t(all) + w - 1))));
    return sel(good, at, x.ci64(0));
  }
  LLVMValueRef word(uint32_t o, uint32_t list, LLVMValueRef& good) {
    const Object& x1 = k.objects[o];
    good = num(1, 1);
    LLVMValueRef at = nullptr;
    for (uint32_t i = 0; i < k.extra[list]; ++i) {
      const Dim& m = x1.dims[i];
      LLVMValueRef off = offset(k.extra[list + 1 + i], m, 1, good, true);
      at = at ? LLVMBuildAdd(B(), LLVMBuildMul(B(), at, x.ci64(m.size()), ""), off, "") : off;
    }
    return full(good) ? at : sel(good, at, x.ci64(0));
  }
  LLVMValueRef wordPtr(const Mem& m, LLVMValueRef at, bool plane) {
    LLVMValueRef i = at;
    return LLVMBuildInBoundsGEP2(B(), intTy(8 * m.stride), bytePtr(st, plane ? m.plane : m.at), &i, 1, "");
  }
  V readWord(uint32_t o, uint32_t list) {
    const Mem& m = mems[memOf[refOf(o, kNone32)]];
    LLVMValueRef good, at = word(o, list, good);
    V v{loadCell(wordPtr(m, at, false), m.w), nullptr, m.w};
    LLVMValueRef unk = loadCell(wordPtr(m, at, true), m.w);
    if (slow) v.b = unk;
    else v.u = nonzero(unk);
    return full(good) ? v : select(good, v, unknown(m.w));
  }
  LLVMValueRef shift(LLVMValueRef v, LLVMValueRef by, uint32_t wBy, uint32_t t, bool left, bool arithmetic) {   // v: t bits; more than it has: 0, or the sign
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
  V selectBits(V v, LLVMValueRef off, uint32_t w, LLVMValueRef good) {   // off is 64 bits, inside v where good
    if (!full(good)) off = sel(good, off, x.ci64(0));
    const uint32_t t = std::max(2u, v.w);
    LLVMValueRef n = bitsFor(t) == 64 ? off : bitsFor(t) < 64 ? LLVMBuildTrunc(B(), off, ty(t), "") : LLVMBuildZExt(B(), off, ty(t), "");
    auto piece = [&](LLVMValueRef p) -> LLVMValueRef { return p ? fit(LLVMBuildLShr(B(), fit(p, v.w, t), n, ""), t, w) : nullptr; };
    V r{piece(v.a), piece(v.b), w, v.u};
    return full(good) ? r : select(good, r, unknown(w));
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
        LLVMValueRef good = num(1, 1), off = offset(e.b, m, 1, good, false);
        return selectBits(v, off, 1, good);
      }
      case EOp::IdxPartSel: {
        const Dim m = elab::dimAt(k.extra, e.c);
        const bool dn = k.extra[e.c + 4] != 0;
        int64_t at;
        V v = ex(e.a);
        if (Design::constant(k, e.b, at)) return at == INT64_MIN ? unknown(w) : bitsOf(v, m.indexedLow(at, w, dn), w);
        Dim base = m;   // the lowest index of the part: the base (+:), or w - 1 below it (-:)
        const int64_t s = dn ? int64_t(w) - 1 : 0;
        base.left += s, base.right += s;
        LLVMValueRef in = num(1, 1), off = offset(e.b, base, w, in, false);
        if (full(in) || w == 1) return selectBits(v, off, w, in);
        if (!slow) return selectBits(v, off, w, in);   // partly outside its vector only some bits are x: all count as unknown
        V around = concat(unknown(w), concat(v, unknown(w)));   // x on either side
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
          auto spread = [&](LLVMValueRef p) -> LLVMValueRef { return p ? cut(LLVMBuildSExt(B(), p, ty(w), ""), w) : nullptr; };
          return V{spread(v.a), spread(v.b), w, v.u};
        }
        V r = v;
        while (r.w < w) r = concat(resized(v, std::min(v.w, w - r.w)), r);
        return r;
      }
      case EOp::Resize: return extended(ex(e.a), w, e.isSigned());
      case EOp::SysCall: return extended(ex(k.extra[e.b + 1]), w, e.isSigned());   // $signed, $unsigned
      case EOp::BitNot: {
        V v = ex(e.a);
        LLVMValueRef r = Not(v.a, w);
        return V{v.b ? Or(r, v.b) : r, v.b, w, v.u};
      }
      case EOp::BitAnd: case EOp::BitOr: case EOp::BitXor: case EOp::BitXnor: return bitwise(e.op, ex(e.a), ex(e.b));
      case EOp::Neg: {
        V v = ex(e.a);
        return orX(cut(LLVMBuildNeg(B(), v.a, ""), w), unknownIn(v), w);
      }
      case EOp::Add: case EOp::Sub: case EOp::Mul: {
        V p = ex(e.a), q = ex(e.b);
        LLVMValueRef r = e.op == EOp::Add ? LLVMBuildAdd(B(), p.a, q.a, "") : e.op == EOp::Sub ? LLVMBuildSub(B(), p.a, q.a, "") : LLVMBuildMul(B(), p.a, q.a, "");
        return orX(cut(r, w), unknownIn(p, q), w);
      }
      case EOp::Div: case EOp::Mod: {   // lv::divmod: magnitudes, then the signs; by 0: x
        if (w > 128) throw Refuse{"a division of more than 128 bits"};
        V p = ex(e.a), q = ex(e.b);
        LLVMValueRef unk = Or(unknownIn(p, q), Not(nonzero(q.a), 1));
        if (w == 1) return orX(e.op == EOp::Div ? p.a : num(1, 0), unk, 1);
        const bool sgn = e.isSigned();
        auto negative = [&](V v) { return nonzero(down(v.a, w - 1)); };
        LLVMValueRef pn = sgn ? negative(p) : nullptr, qn = sgn ? negative(q) : nullptr;
        auto magnitude = [&](V v, LLVMValueRef neg) { return sgn ? sel(neg, cut(LLVMBuildNeg(B(), v.a, ""), w), v.a) : v.a; };
        LLVMValueRef mp = magnitude(p, pn), mq = sel(unk, num(w, 1), magnitude(q, qn));
        LLVMValueRef r = e.op == EOp::Div ? LLVMBuildUDiv(B(), mp, mq, "") : LLVMBuildURem(B(), mp, mq, "");
        if (sgn) r = cut(sel(e.op == EOp::Div ? Xor(pn, qn) : pn, LLVMBuildNeg(B(), r, ""), r), w);
        return orX(r, unk, w);
      }
      case EOp::Lt: case EOp::Le: case EOp::Gt: case EOp::Ge: {
        sameWidth(e);
        V p = ex(e.a), q = ex(e.b);
        const bool sgn = e.c == 1;
        LLVMValueRef pa = sgn ? sext(p.a, p.w) : p.a, qa = sgn ? sext(q.a, q.w) : q.a;
        LLVMIntPredicate pr = e.op == EOp::Lt ? (sgn ? LLVMIntSLT : LLVMIntULT) : e.op == EOp::Le ? (sgn ? LLVMIntSLE : LLVMIntULE)
                              : e.op == EOp::Gt                   ? (sgn ? LLVMIntSGT : LLVMIntUGT)
                                                                  : (sgn ? LLVMIntSGE : LLVMIntUGE);
        return orX(cmp(pr, pa, qa), unknownIn(p, q), 1);
      }
      case EOp::Eq: case EOp::Ne: case EOp::CaseEq: case EOp::CaseNe: {
        sameWidth(e);
        V p = ex(e.a), q = ex(e.b);
        const bool caseOp = e.op == EOp::CaseEq || e.op == EOp::CaseNe, ne = e.op == EOp::Ne || e.op == EOp::CaseNe;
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
      case EOp::LogAnd: case EOp::LogOr: {
        LLVMValueRef p1, p0, q1, q0;
        V p = ex(e.a), q = ex(e.b);
        truth(p, p1, p0), truth(q, q1, q0);
        if (!p.b && !q.b) return logical(e.op == EOp::LogAnd, V{p1, nullptr, 1, p.u}, V{q1, nullptr, 1, q.u});
        return e.op == EOp::LogAnd ? bit3(And(p1, q1), Or(p0, q0)) : bit3(Or(p1, q1), And(p0, q0));
      }
      case EOp::RedAnd: case EOp::RedNand: case EOp::RedOr: case EOp::RedNor: case EOp::RedXor: case EOp::RedXnor: {
        V v = ex(e.a);
        const bool inv = e.op == EOp::RedNand || e.op == EOp::RedNor || e.op == EOp::RedXnor;
        LLVMValueRef one, z;
        if (e.op == EOp::RedXor || e.op == EOp::RedXnor) {
          LLVMValueRef odd = v.a;
          if (v.w > 1) {
            LLVMTypeRef t = ty(v.w);
            LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID("llvm.ctpop", 10), &t, 1), args[] = {v.a};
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
        if (full(c1)) return ex(e.b);
        if (full(c0)) return ex(e.c);
        V t = ex(e.b), f = ex(e.c);
        if (!cv.b) {
          V r = select(c1, t, f);
          r.u = Or(r.u, cv.u);
          return r;
        }
        LLVMValueRef unk = Or(Or(t.b, f.b), Xor(t.a, f.a));
        return select(c1, t, select(c0, f, V{Or(t.a, unk), unk, w}));
      }
      case EOp::Shl: case EOp::AShl: case EOp::Shr: case EOp::AShr: {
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
      default: throw Refuse{"an operator the kernels do not have"};
    }
  }
  void sameWidth(const Expr& e) const {
    if (k.exprs[e.a].width != k.exprs[e.b].width) throw Refuse{"a comparison of different widths"};
  }
  LLVMValueRef differ(V p, V q) {   // case inequality
    LLVMValueRef dx = Xor(p.a, q.a);
    if (p.b || q.b) dx = Or(dx, p.b && q.b ? Xor(p.b, q.b) : p.b ? p.b : q.b);
    return nonzero(dx);
  }
  // One bit each, without planes: a side that decides the result hides that the other is unknown.
  V logical(bool conjunction, V p, V q) {
    LLVMValueRef u = nullptr;
    auto open1 = [&](V v) { return conjunction ? v.a : Not(v.a, 1); };   // it does not decide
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
    LLVMValueRef p1 = And(p.a, Not(pb, w)), q1 = And(q.a, Not(qb, w)), p0 = Not(Or(p.a, pb), w), q0 = Not(Or(q.a, qb), w);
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
      LLVMValueRef off = offset(l.a, base, w, valid, false);
      if (w > 1 && !full(valid) && slow) {   // some of its bits may lie outside
        const uint32_t more = all + 2 * w;
        valid = num(1, 1);
        LLVMValueRef at1 = partlyAt(l.a, base, w, all, valid);
        LLVMValueRef n1 = bitsFor(more) == 64 ? at1 : bitsFor(more) < 64 ? LLVMBuildTrunc(B(), at1, ty(more), "") : LLVMBuildZExt(B(), at1, ty(more), "");
        auto put = [&](LLVMValueRef p) -> LLVMValueRef { return p ? part(V{cut(LLVMBuildShl(B(), p, n1, ""), more), nullptr, more}, w, all).a : nullptr; };
        bits = put(onesIn(w, more));
        return merged(old(), put(fit(v.a, w, more)), put(fit(v.b, w, more)), bits, all, nullptr);
      }
      if (w > 1 && !full(valid)) giveUp(Not(valid, 1));   // x, outside, or partly outside
      if (all == 1) return v;
      if (!full(valid)) off = sel(valid, off, x.ci64(0));
      LLVMValueRef n = bitsFor(all) == 64 ? off : bitsFor(all) < 64 ? LLVMBuildTrunc(B(), off, ty(all), "") : LLVMBuildZExt(B(), off, ty(all), "");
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
      LLVMValueRef good, at = word(o, l.index, good);
      V value = merge(l, o, [&] { return lit(0, m.w); }, v, valid, bits);
      LLVMValueRef on = And(good, valid);
      Site s{mi, cell(x.i1, nullptr), cell(x.i64, LLVMGetPoison(x.i64)), cell(ty(m.w), LLVMGetPoison(ty(m.w))), slow ? cell(ty(m.w), LLVMGetPoison(ty(m.w))) : nullptr, bits ? cell(ty(m.w), LLVMGetPoison(ty(m.w))) : nullptr};
      store(on, s.on), store(at, s.at), store(value.a, s.a);
      if (bits) store(bits, s.bits);
      if (slow) store(value.b ? value.b : num(m.w, 0), s.b);
      else if (value.u) giveUp(And(on, value.u));
      sites.push_back(s);
      return;
    }
    uint32_t elem = 0;
    if (l.index != kNone32) d.element(o, l.index, elem);
    if (nba) {
      const uint32_t r = regOf[refOf(o, elem)], w = regs[r].w;
      V now = merge(l, o, [&] {
        return slow ? loadReg(r) : V{loadCell(next[r], w), nullptr, w, nextB[r] ? load(x.i1, nextB[r]) : nullptr};
      }, v, valid, bits);
      if (!full(valid)) {   // an index that names no bit writes nothing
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
    const Var& var = body->vars[static_cast<size_t>(i)];
    V now = merge(l, o, [&] { return readVar(static_cast<uint32_t>(i)); }, v, valid, bits);
    if (!full(valid)) now = select(valid, now, readVar(static_cast<uint32_t>(i)));
    LLVMValueRef b = slow ? now.b : now.u;
    store(now.a, var.a);
    store(b ? b : num(slow ? var.w : 1, 0), var.b);
    body->now[static_cast<size_t>(i)] = b ? Some : All;
  }
  void writeReg(uint32_t r, V v) {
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
  LLVMValueRef matches(uint8_t kind, V s, V v) {   // lv::caseMatch: casez (1) ignores z bits of either side, casex (2) x and z
    if (kind == 0 || (!s.b && !v.b)) return Not(differ(s, v), 1);
    LLVMValueRef sb = s.b ? s.b : num(s.w, 0), vb = v.b ? v.b : num(s.w, 0);
    auto z = [&](LLVMValueRef a, LLVMValueRef b) { return And(Not(a, s.w), b); };
    LLVMValueRef dont = kind == 2 ? Or(sb, vb) : Or(z(s.a, sb), z(v.a, vb));
    return Not(nonzero(And(Or(Xor(s.a, v.a), Xor(sb, vb)), Not(dont, s.w))), 1);
  }

  // Instructions 1 .. n - 2, jumps forward only. `enable`: whether the body runs at all.
  void run(const Code& code, LLVMValueRef enable) {
    const size_t n = code.ins.size();
    Body& me = *body;
    std::set<Ref> own;
    for (const Instr& in : code.ins)
      if (in.op == SOp::Assign)
        d.leaves(in.a, [&](const LVal& l) {
          uint32_t elem = 0;
          if (l.index != kNone32) d.element(k.rep(l.obj), l.index, elem);
          own.insert(Ref{k.rep(l.obj), elem});
        });
    for (const Ref& r : own) {
      const uint32_t w = k.objects[r.obj].width;
      Var v{r, cell(ty(w), nullptr), cell(slow ? ty(w) : x.i1, nullptr), w};
      if (d.cls[r.obj] == Class::State) {
        const V now = loadReg(regOf[refOf(r.obj, r.elem)]);
        store(now.a, v.a), store(slow ? now.b : num(1, 0), v.b);
        me.now.push_back(slow ? Some : All);
      } else {
        store(onesOf(w), v.a), store(onesOf(slow ? w : 1), v.b);
        me.now.push_back(None);
      }
      me.vars.push_back(v);
    }
    std::vector<LLVMBasicBlockRef> blocks(n, nullptr);
    std::vector<std::vector<uint8_t>> at(n);
    LLVMBasicBlockRef last = block();
    auto arrive = [&](uint32_t pc) {   // from here to pc: what is known there
      if (pc >= n - 1) pc = static_cast<uint32_t>(n - 1);
      if (!blocks[pc]) blocks[pc] = pc == n - 1 ? last : block();
      if (at[pc].empty()) at[pc] = me.now;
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
    bool running = true;
    for (uint32_t pc = 1; pc + 1 < n; ++pc) {
      if (blocks[pc]) {
        if (running) LLVMBuildBr(B(), arrive(pc));
        to(blocks[pc]);
        me.now = at[pc];
        running = true;
      }
      if (!running) continue;
      const Instr& in = code.ins[pc];
      switch (in.op) {
        case SOp::Assign: write(in.a, ex(in.b), false); break;
        case SOp::AssignNB: write(in.a, ex(in.b), true); break;
        case SOp::Jump:
          LLVMBuildBr(B(), arrive(in.a));
          running = false;
          break;
        case SOp::JumpIfNot: {
          LLVMValueRef one, z;
          truth(decided(ex(in.b)), one, z);
          LLVMBasicBlockRef then = block();
          LLVMBuildCondBr(B(), one, then, arrive(in.a));
          to(then);
          break;
        }
        case SOp::Case:
          choose(code, in, arrive);
          running = false;
          break;
        default: break;
      }
    }
    if (running) LLVMBuildBr(B(), arrive(static_cast<uint32_t>(n - 1)));
    to(last);
    if (!at[n - 1].empty()) me.now = at[n - 1];
  }
  template <class Arrive>
  void choose(const Code& code, const Instr& in, Arrive&& arrive) {
    V s = decided(ex(in.a));
    const std::vector<uint32_t>& t = code.caseTables[in.b];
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

  // One cycle of the processes.
  void cycle() {
    nets.clear(), evaluated.clear(), evaluating.clear(), sites.clear();
    const bool several = std::popcount(c.groups) > 1;
    for (auto& [pi, g] : c.procs) {
      const Code& code = d.codeOf(pi);
      Body mine;
      body = &mine;
      if (!trial)   // what this process writes first, and somebody reads later
        for (const Instr& in : code.ins)
          if (in.op == SOp::AssignNB || in.op == SOp::Assign)
            d.leaves(in.a, [&](const LVal& l) {
              const uint32_t o = k.rep(l.obj);
              uint32_t elem = 0;
              if (d.memory[o] || d.cls[o] != Class::State) return;
              if (l.index != kNone32) d.element(o, l.index, elem);
              const uint32_t r = regOf[refOf(o, elem)];
              if (late[r] && !old[r].a) old[r] = loadReg(r);
            });
      prepare(code);
      LLVMValueRef on = several ? LLVMBuildTrunc(B(), LLVMBuildLShr(B(), fired, x.ci32(g), ""), x.i1, "") : nullptr;
      run(code, on);
      for (uint32_t i = 0; i < mine.vars.size(); ++i) {
        const Ref& r = mine.vars[i].ref;
        if (d.cls[r.obj] != Class::State) continue;
        writeReg(regOf[refOf(r.obj, r.elem)], readVar(i));
      }
      body = nullptr;
    }
  }

  // ---- layout ----
  // The state: `drive`'s words (what the slow version found in the registers' unknown planes, how
  // many cycles it does at a time) and the registers; their unknown bits; a copy; the memories.
  static constexpr uint32_t kHeader = 16;
  uint32_t saved = 0, regBytes = 0;   // a copy of the registers as the cycle found them
  void layout() {
    const size_t nr = c.refs.size();
    regOf.assign(nr, kNone32), memOf.assign(nr, kNone32);
    uint32_t at = kHeader;
    for (uint32_t bytes : {64u, 8u, 4u, 2u, 1u})   // the wide ones first: all lie at multiples of their size
      for (uint32_t r = 0; r < nr; ++r) {
        const Ref& ref = c.refs[r];
        if (d.cls[ref.obj] != Class::State || ref.elem == kNone32) continue;
        const uint32_t w = k.objects[ref.obj].width, size = cellBytes(w);
        if (bytes == 64 ? size <= 8 : size != bytes) continue;
        if (k.objects[ref.obj].kind == elab::ObjKind::Real) throw Refuse{"a real variable"};
        regOf[r] = static_cast<uint32_t>(regs.size());
        regs.push_back(Reg{r, w, at, 0, false});
        at += size;
      }
    uint64_t end = (at + 63) / 64 * 64;
    for (Reg& r : regs) {
      r.plane = r.at + static_cast<uint32_t>(end);
      out.fields.push_back(Field{vd_field::Reg, r.at, cellBytes(r.w), r.w, 1, r.ref, 0, {}});
      out.fields.push_back(Field{vd_field::Unknown, r.plane, cellBytes(r.w), r.w, 1, r.ref, 0, {}});
    }
    saved = static_cast<uint32_t>(2 * end);
    regBytes = static_cast<uint32_t>(end);
    end *= 3;
    for (uint32_t r = 0; r < nr; ++r) {
      const Ref& ref = c.refs[r];
      if (d.cls[ref.obj] != Class::State || ref.elem != kNone32) continue;
      const Object& o = k.objects[ref.obj];
      Mem m;
      m.ref = r, m.w = o.width, m.stride = cellBytes(o.width), m.depth = o.count;
      m.at = end, end += (uint64_t(m.stride) * m.depth + 63) / 64 * 64;
      m.plane = end, end += (uint64_t(m.stride) * m.depth + 63) / 64 * 64;
      if (end > UINT32_MAX / 2) throw Refuse{"memories of more than 2 GB"};
      memOf[r] = static_cast<uint32_t>(mems.size());
      mems.push_back(m);
      out.fields.push_back(Field{vd_field::Memory, static_cast<uint32_t>(m.at), m.stride, m.w, m.depth, r, 0, {}});
      out.fields.push_back(Field{vd_field::Unknown, static_cast<uint32_t>(m.plane), m.stride, m.w, m.depth, r, 0, {}});
    }
    out.bytes = static_cast<uint32_t>(end);
    for (auto& [pi, g] : c.procs)
      for (const Instr& in : d.codeOf(pi).ins)
        if (in.op == SOp::AssignNB || in.op == SOp::Assign)
          d.leaves(in.a, [&](const LVal& l) {
            const uint32_t o = k.rep(l.obj);
            uint32_t elem = 0;
            if (d.memory[o] || d.cls[o] != Class::State) return;
            if (l.index != kNone32) d.element(o, l.index, elem);
            regs[regOf[refOf(o, elem)]].written = true;
          });
  }

  // ---- functions ----
  void begin(const std::string& name, bool step) {
    LLVMTypeRef params[] = {x.ptr, x.ptr, x.i64, x.i64, x.i32}, stepParams[] = {x.ptr, x.ptr, x.i32};
    fn = LLVMAddFunction(x.mod, name.c_str(), step ? LLVMFunctionType(x.i1, stepParams, 3, 0) : LLVMFunctionType(x.i64, params, 5, 0));
    LLVMSetLinkage(fn, LLVMInternalLinkage);
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    x.attr(fn, 1, "noalias"), x.attr(fn, 2, "noalias");
    st = LLVMGetParam(fn, 0), uni = LLVMGetParam(fn, 1), fired = LLVMGetParam(fn, step ? 2 : 4);
    allocas = block("entry");
    to(block("start"));
    next.assign(regs.size(), nullptr), nextB.assign(regs.size(), nullptr);
    old.assign(regs.size(), V{}), wrote.assign(regs.size(), 0);
    bail = nullptr;
  }
  void end(LLVMBasicBlockRef start) {
    to(allocas);
    LLVMBuildBr(B(), start);
  }
  void copyRegs(uint32_t from, uint32_t to1) {   // whole vectors at a time
    const uint32_t v = std::min(64u, std::bit_floor(std::max(1u, x.target.vectorWidth) * 8));
    LLVMTypeRef t = LLVMVectorType(x.i64, std::max(2u, v / 8));
    const uint32_t step = std::max(2u, v / 8) * 8;
    for (uint32_t at = 0; at < regBytes; at += step) {
      LLVMValueRef q = load(t, bytePtr(st, from + at));
      LLVMSetAlignment(q, 16);
      LLVMSetAlignment(LLVMBuildStore(B(), q, bytePtr(st, to1 + at)), 16);
    }
  }
  // One cycle; false: it is not done (the memories are as they were, the registers are not).
  LLVMValueRef function(const std::string& name, bool isSlow, bool isTrial) {
    slow = isSlow, trial = isTrial, stops = false;
    begin(name, true);
    LLVMBasicBlockRef start = LLVMGetInsertBlock(B());
    bail = cell(x.i1, num(1, 0));
    for (uint32_t r = 0; r < regs.size(); ++r) {
      next[r] = bytePtr(st, regs[r].at);
      if (slow) nextB[r] = bytePtr(st, regs[r].plane);
    }
    LLVMBasicBlockRef first = LLVMGetInsertBlock(B()), mine = block();
    to(mine);
    cycle();
    LLVMBasicBlockRef after = LLVMGetInsertBlock(B());
    to(first);
    for (const Site& s : sites) store(num(1, 0), s.on);
    LLVMBuildBr(B(), mine);
    to(after);
    if (stops && !slow) {
      LLVMValueRef bad = load(x.i1, bail);
      for (uint32_t r = 0; r < regs.size(); ++r)
        if (nextB[r]) bad = Or(bad, load(x.i1, nextB[r]));
      LLVMBasicBlockRef stop = block("stop"), go = block("go");
      LLVMBuildCondBr(B(), bad, stop, go);
      to(stop);
      LLVMBuildRet(B(), num(1, 0));
      to(go);
    }
    for (const Site& s : sites) {
      const Mem& m = mems[s.mem];
      LLVMTypeRef t = ty(m.w);
      LLVMBasicBlockRef put = block(), done = block();
      LLVMBuildCondBr(B(), load(x.i1, s.on), put, done);
      to(put);
      LLVMValueRef at = load(x.i64, s.at), p = wordPtr(m, at, false), q = wordPtr(m, at, true), v = load(t, s.a), u = slow ? load(t, s.b) : num(m.w, 0);
      if (s.bits) {
        LLVMValueRef keep = Not(load(t, s.bits), m.w);
        v = Or(And(loadCell(p, m.w), keep), v);
        u = Or(And(loadCell(q, m.w), keep), u);
      }
      storeCell(u, q, m.w);
      storeCell(v, p, m.w);
      LLVMBuildBr(B(), done);
      to(done);
    }
    if (slow) {   // is anything left that the fast version could not hold?
      LLVMValueRef u = nullptr;
      for (uint32_t at = regBytes; at < 2 * regBytes; at += 8) u = Or(u, load(x.i64, bytePtr(st, at)));
      store(u, st);
    }
    LLVMBuildRet(B(), num(1, 1));
    end(start);
    return fn;
  }
  // `cycles` cycles: by the fast version while it can, then a while by the other, twice as long
  // each time the fast one soon stops again.
  LLVMValueRef drive(const std::string& name, LLVMValueRef fast, bool fastStops, LLVMValueRef other) {
    begin(name, false);
    LLVMBasicBlockRef start = LLVMGetInsertBlock(B()), head = block("head"), quick = block("quick"), did = block("did"), rest = block("rest"), by = block("by"), one = block("one"), leave = block("leave");
    LLVMValueRef holdAt = bytePtr(st, 8), cycles = LLVMGetParam(fn, 3);
    LLVMValueRef count = cell(x.i64, x.ci64(0)), since = cell(x.i64, nullptr), until = cell(x.i64, nullptr);
    auto call = [&](LLVMValueRef f) {
      LLVMValueRef args[] = {st, uni, fired};
      return LLVMBuildCall2(B(), LLVMGlobalGetValueType(f), f, args, 3, "");
    };
    auto next1 = [&] {
      LLVMValueRef n = LLVMBuildAdd(B(), load(x.i64, count), x.ci64(1), "");
      store(n, count);
      return n;
    };
    LLVMBuildBr(B(), head);
    to(head);
    store(load(x.i64, count), since);
    LLVMBuildCondBr(B(), cmp(LLVMIntEQ, load(x.i64, st), x.ci64(0)), quick, by);
    to(quick);
    // The copy is made here: beside the cycle's code LLVM would take the registers out of the vectors.
    if (fastStops) copyRegs(0, saved);
    LLVMBuildCondBr(B(), call(fast), did, rest);
    to(did);
    LLVMBuildCondBr(B(), cmp(LLVMIntULT, next1(), cycles), quick, leave);
    to(rest);
    if (fastStops) copyRegs(saved, 0);
    LLVMValueRef hold = load(x.i64, holdAt), twice = up(hold, 1), done = LLVMBuildSub(B(), load(x.i64, count), load(x.i64, since), "");
    twice = sel(cmp(LLVMIntULT, twice, x.ci64(1024)), twice, x.ci64(1024));
    store(sel(cmp(LLVMIntULT, done, up(hold, 2)), twice, x.ci64(1)), holdAt);
    LLVMBuildBr(B(), by);
    to(by);
    LLVMValueRef last = LLVMBuildAdd(B(), load(x.i64, count), load(x.i64, holdAt), "");
    store(sel(cmp(LLVMIntULT, last, cycles), last, cycles), until);
    LLVMBuildBr(B(), one);
    to(one);
    call(other);
    LLVMValueRef n = next1();
    LLVMBasicBlockRef over = block();
    LLVMBuildCondBr(B(), cmp(LLVMIntULT, n, load(x.i64, until)), one, over);
    to(over);
    LLVMBuildCondBr(B(), cmp(LLVMIntULT, n, cycles), head, leave);
    to(leave);
    LLVMBuildRet(B(), cycles);
    end(start);
    return fn;
  }

  void plan() {   // which logic is one statement's
    siteOf.clear();
    numSites = 0;
    for (auto& [pi, g] : c.procs) needBody(d.codeOf(pi));
  }

  FlowKernel make(const std::string& name) {
    layout();
    plan();
    auto version = [&](const char* suffix, bool isSlow) {
      late.assign(regs.size(), 0);
      LLVMDeleteFunction(function(name + "_trial", isSlow, true));
      fn = nullptr;
      LLVMValueRef f = function(name + suffix, isSlow, false);
      x.attr(f, LLVMAttributeFunctionIndex, "noinline");
      out.made.push_back(f);
      return f;
    };
    LLVMValueRef fast = version("_fast", false);
    const bool fastStops = stops;
    LLVMValueRef other = version("_slow", true);
    x.attr(other, LLVMAttributeFunctionIndex, "optsize");
    out.run = drive(name, fast, fastStops, other);
    out.made.push_back(out.run);
    fn = nullptr;
    // For Kernel::enterCycles: begin with the slow version, one cycle at a time.
    for (uint32_t i = 0; i < 2; ++i) {
      out.fields.push_back(Field{vd_field::Const, 8 * i, 8, 64, 1, kNone32, 0, {}});
      out.fields.back().row = 1;
    }
    return std::move(out);
  }
};

}  // namespace

FlowKernel emitFlow(Unit& x, Design& d, const Shape& c, Uniforms& uniforms, const std::string& name) {
  Flow f(x, d, c, uniforms);
  try {
    return f.make(name);
  } catch (const Refuse&) {
    if (f.fn) LLVMDeleteFunction(f.fn);
    for (LLVMValueRef v : f.out.made) LLVMDeleteFunction(v);
    throw;
  }
}

}  // namespace vams::be::cyc
