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
  LLVMValueRef onesIn(uint32_t n, uint32_t w) const;  // the n lowest bits, in the type of width w
  LLVMValueRef literal(const uint64_t* p, uint32_t w) const;
  static bool zero(LLVMValueRef v) { return LLVMIsConstant(v) && LLVMIsNull(v); }
  static bool full(LLVMValueRef v) { return LLVMIsConstant(v) && v == LLVMConstAllOnes(LLVMTypeOf(v)); }
  LLVMValueRef And(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildAnd(B(), p, q, ""); }
  LLVMValueRef Or(LLVMValueRef p, LLVMValueRef q) { return !p ? q : !q ? p : LLVMBuildOr(B(), p, q, ""); }
  LLVMValueRef Xor(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildXor(B(), p, q, ""); }
  LLVMValueRef Not(LLVMValueRef p, uint32_t w) { return Xor(p, onesOf(w)); }  // of a value of width w
  LLVMValueRef cut(LLVMValueRef p, uint32_t w) {
    return bitsFor(w) == w ? p : And(p, onesOf(w));
  }  // the bits above w cleared
  LLVMValueRef fit(LLVMValueRef p, uint32_t w, uint32_t to);  // zero-extended, or cut
  LLVMValueRef sext(LLVMValueRef p, uint32_t w);              // sign-extended to its whole integer
  LLVMValueRef cmp(LLVMIntPredicate p, LLVMValueRef a, LLVMValueRef b) { return LLVMBuildICmp(B(), p, a, b, ""); }
  LLVMValueRef nonzero(LLVMValueRef p);
  LLVMValueRef sel(LLVMValueRef m, LLVMValueRef t, LLVMValueRef f);
  LLVMValueRef selPlane(LLVMValueRef m, LLVMValueRef t, LLVMValueRef f, uint32_t w);  // null: all 0

  // ---- values ----
  V lit(uint64_t a, uint32_t w) { return V{num(w, a & ones(w)), nullptr, w}; }
  V unknown(uint32_t w) { return slow ? V{onesOf(w), onesOf(w), w} : V{onesOf(w), nullptr, w, num(1, 1)}; }
  V zed(uint32_t w) { return slow ? V{num(w, 0), onesOf(w), w} : unknown(w); }
  V resized(V v, uint32_t to);
  V plain(V v);  // a z is unknown to who does not ask for it
  V extended(V v, uint32_t to, bool sgn);
  LLVMValueRef up(LLVMValueRef p, uint32_t by);
  LLVMValueRef down(LLVMValueRef p, uint32_t by);
  V concat(V hi, V lo);
  V part(V v, uint32_t lo, uint32_t w);  // inside v
  V bitsOf(V v, int64_t lo, uint32_t w) { return lo == 0 && w == v.w ? v : bitsWithin(*this, v, lo, w); }
  V select(LLVMValueRef m, V t, V f);
  void truth(V v, LLVMValueRef& one, LLVMValueRef& zeroBit);
  V bit3(LLVMValueRef one, LLVMValueRef zeroBit);       // neither: x
  V orX(LLVMValueRef r, LLVMValueRef unk, uint32_t w);  // r, or x in all bits where `unk`
  LLVMValueRef unknownIn(V p) { return !slow ? p.u : p.b ? nonzero(p.b) : nullptr; }
  LLVMValueRef unknownIn(V p, V q) { return Or(unknownIn(p), unknownIn(q)); }
  // Something hangs on v that an unknown bit would decide otherwise: that is for the slow version.
  V decided(V v);

  // ---- the function being generated ----
  LLVMValueRef fn = nullptr, st = nullptr, uni = nullptr;
  LLVMBasicBlockRef allocas = nullptr;      // ends when the function is done
  std::vector<LLVMValueRef> homes, homesB;  // per register: its address in the state and that of its unknown bits, made
                                            // for a function that asks
  LLVMValueRef cur(uint32_t r) { return home(homes[r], regs[r].at); }  // where its value of this cycle is
  LLVMValueRef curB(uint32_t r) { return home(homesB[r], regs[r].plane); }
  // ... another place for the next one's; fast: besideB is a flag, made when some bits are unknown
  std::vector<LLVMValueRef> beside, besideB;
  LLVMValueRef next(uint32_t r) { return beside[r] ? beside[r] : cur(r); }
  LLVMValueRef nextB(uint32_t r) { return besideB[r] ? besideB[r] : curB(r); }  // (slow)
  LLVMValueRef home(LLVMValueRef& address, uint32_t at);
  struct Reads {  // what the function depends on
    std::set<uint32_t> regs, mems, inputs /* Uniforms */, wires /* units */;
  } reads;
  std::map<uint32_t, std::vector<uint32_t>> wires;  // units whose values are kept in the state, a place per driver
                                                    // (`wireAt` + wirePlanes: of the unknown bits)
  uint32_t wirePlanes = 0;
  std::map<uint32_t, std::vector<uint32_t>>
      kept;  // ... of them the units that may keep their value (Plan::Keep): always there
  const std::vector<uint32_t>* keeps = nullptr;  // `run` is for such a unit
  std::set<uint32_t> making;                     // the units whose value the function makes, though they have a place
  std::vector<V> old;                            // ... its value of this cycle, loaded before it is written
  std::vector<uint8_t> wrote, late;              // ... written so far; read after that (found by a trial run)
  bool slow = false, trial = false;
  bool inView = false;   // a view is being made
  // While a view is made: nets that another one computes, which is run before it (vd_component::needs). A view reads only those of a smaller
  // rank, so there is no circle.
  struct Lent {
    uint32_t at, plane, view, rank;  // where its value lies in the state, and its unknown bits
  };
  std::map<Ref, Lent> lent;
  uint32_t rank = 0;  // of the view that is being made; 0: none is
  const Lent* lentTo(const Ref& r, uint32_t reader) const {
    const auto it = reader ? lent.find(r) : lent.end();
    return it != lent.end() && it->second.rank < reader ? &it->second : nullptr;
  }
  std::set<Ref> borrowed;  // ... that the function being made reads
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

  // The function is one for several equal parts (Flow::Twins). Then a place of the state is where the part has it for which the function
  // runs; what each has as an input, and the constants that differ, are in its row of a table.
  std::function<LLVMValueRef(uint64_t)> moved;
  std::function<void(uint32_t, uint32_t, uint32_t)> sameInput;  // (object, element, its first word among the inputs)
  std::function<LLVMValueRef(uint32_t, bool)> movedInput;
  std::function<LLVMValueRef(uint32_t)> looseValue;  // of an expression of Design::loose, 64 bits
  LLVMValueRef inputPtr(uint32_t u, bool plane) {    // a word of an input; the unknown bits lie the other way round
    LLVMValueRef i = movedInput ? movedInput(u, plane) : x.ci64(plane ? ~uint64_t(u) : u);
    return LLVMBuildInBoundsGEP2(B(), x.i64, uni, &i, 1, "");
  }

  LLVMBasicBlockRef block(const char* n = "") { return LLVMAppendBasicBlockInContext(x.c, fn, n); }
  bool open() const { return LLVMGetInsertBlock(B()) && !LLVMGetBasicBlockTerminator(LLVMGetInsertBlock(B())); }
  void to(LLVMBasicBlockRef b) { LLVMPositionBuilderAtEnd(B(), b); }
  LLVMValueRef cell(LLVMTypeRef t, LLVMValueRef init);  // a variable of the function; init: at its start
  LLVMValueRef load(LLVMTypeRef t, LLVMValueRef p) { return LLVMBuildLoad2(B(), t, p, ""); }
  void store(LLVMValueRef v, LLVMValueRef p) { LLVMBuildStore(B(), v, p); }
  LLVMValueRef bytePtr(LLVMValueRef p, uint64_t off);
  LLVMValueRef loadCell(LLVMValueRef p, uint32_t w);  // from the state
  void storeCell(LLVMValueRef v, LLVMValueRef p, uint32_t w);
  void storeWords(LLVMValueRef v, LLVMValueRef p, uint32_t w);  // in 64 bits at least (Kernel::Given)
  void giveUp(LLVMValueRef when);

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
  int varOf(Ref r) const;
  V readVar(uint32_t i);
  V readRef(uint32_t o, uint32_t elem, int64_t lo, uint32_t w);
  V loadReg(uint32_t r);
  static constexpr uint32_t kWideV = 128;
  std::set<uint32_t> mineRegs;  // the registers that the function being made writes
  V external(uint32_t o, uint32_t elem);
  V netBits(uint32_t o, uint32_t elem, int64_t lo, uint32_t w) { return plain(netBitsZ(o, elem, lo, w)); }
  V netBitsZ(uint32_t o, uint32_t elem, int64_t lo, uint32_t w);
  void unit(uint32_t u);

  // ---- which statement needs which logic ----
  // The nets an expression reads, bit by bit as `ex` reads them.
  template <class Fn>
  void demand(uint32_t id, Fn&& unitOf) {
    const Expr& e = k.exprs[id];
    auto net = [&](uint32_t o, uint32_t elem, int64_t lo, uint32_t w) {
      if (d.cls[o] != Class::Net) return;
      if (lentTo(Ref{o, elem}, rank)) return void(borrowed.insert(Ref{o, elem}));
      if (lo < 0 || lo + int64_t(w) > int64_t(k.objects[o].width)) lo = 0, w = k.objects[o].width;
      for (uint32_t u : d.driversOf(o, elem, lo, w))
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
        if (d.constant(e.b, at) && c.direct(e.a, o, elem))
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
  void forgetNeeds();
  std::set<Ref> readOut;  // while `collecting`: what of a unit's variables somebody else reads
  bool collecting = false, filtered = false;
  // What of unit u has a place in the state when it is shared: not the loop variables and flags of an `always` block.
  std::vector<Driver> given(uint32_t u);
  void needUnit(uint32_t u, Reader by);
  uint32_t needText(const Code& code, uint32_t unit1);
  void needProcess(uint32_t pi) { processText[pi] = needText(d.codeOf(pi), kNone32); }
  void needHere(uint32_t u) { needUnit(u, Reader{{0, 0}, kNone32}); }
  // The nearest statement that every way to pc `a` and to pc `b` passes.
  uint32_t meet(Text& t, uint32_t a, uint32_t b);
  Place meet(Place p, Place q);
  Place outermost(Place p) const;
  Place whereRead(const std::vector<Reader>& rs);
  void settleNeeds();
  // needHere: what several of these read stands before all of them, not where the first one comes to it.
  void evaluateHere();
  void evaluateAt(uint32_t pc);  // of the running text
  void assignedBy(const Instr& in, std::set<Ref>& all) const;
  std::set<Ref> assigned(const Code& code) const;  // with =
  // ---- expressions ----
  // Index expression e as a distance from the end the count starts at, 64 bits: a word (`words`)
  // from the left bound, a bit from the right one. `good`: every bit known and the element there
  // (all `width` of them, for a part). `Use::Write`: a write there does nothing if a bit is x; the fast version only
  // knows that one may be, which is not for it to decide. (What is read there may be x then, and that is all it says.)
  enum class Use { Read, Write };
  LLVMValueRef offset(uint32_t e, const Dim& m, uint32_t width, LLVMValueRef& good, bool words, Use use,
                      LLVMValueRef* known = nullptr);
  // The same for a part of w bits of a vector of `all` that has w bits more on either side.
  // `good`: all known, and some of it lies in the vector.
  LLVMValueRef partlyAt(uint32_t e, Dim m, uint32_t w, uint32_t all, LLVMValueRef& good);
  LLVMValueRef word(uint32_t o, uint32_t list, LLVMValueRef& good, Use use);
  LLVMValueRef wordPtr(const Mem& m, LLVMValueRef at, bool plane);
  V readWord(uint32_t o, uint32_t list);
  V oneOf(uint32_t o, uint32_t list);  // Design::varies
  LLVMValueRef shift(LLVMValueRef v, LLVMValueRef by, uint32_t wBy, uint32_t t, bool left,
                     bool arithmetic);                                 // v: t bits; more than it has: 0, or the sign
  V selectBits(V v, LLVMValueRef off, uint32_t w, LLVMValueRef good);  // off is 64 bits, inside v where good
  // Whether a value can be z by intention: `en ? d : 'bz`, itself or by a port; and whether a unit drives its net with
  // one.
  bool mayLetGo(uint32_t id);
  // 'bz, {32{1'bz}}: the value of what reads nothing, if some of its bits are z; else none.
  LogicVec constantZ(uint32_t id);
  std::map<uint32_t, uint8_t> letting;
  bool letsGo(uint32_t u);
  // As `ex`, but the fast version tells z apart: for the drivers of a bus, and what they make together.
  V exZ(uint32_t id);
  // EOp::Resolve, as elab::ExprEval::evalVec has it. The fast version gives up on every bit that is not one of 0, 1 and
  // z.
  V resolve(uint32_t id);
  V ex(uint32_t id);
  // b ** e by squaring, in a function of its own: as many turns as the exponent has bits.
  LLVMValueRef power(LLVMValueRef b, LLVMValueRef e);
  void sameWidth(const Expr& e) const;
  LLVMValueRef differ(V p, V q);  // case inequality
  // One bit each, without planes: a side that decides the result hides that the other is unknown.
  V logical(bool conjunction, V p, V q);
  V bitwise(EOp op, V p, V q);

  // ---- statements ----
  // `old` with v in the bits an lvalue names. `valid`: the write happens; `bits`: which bits (null: all).
  V merge(const LVal& l, uint32_t o, const std::function<V()>& old, V v, LLVMValueRef& valid, LLVMValueRef& bits);
  V merged(V was, LLVMValueRef sa, LLVMValueRef sb, LLVMValueRef bits, uint32_t all, LLVMValueRef u);
  void write(uint32_t lval, V v, bool nba);
  void giveVar(uint32_t i, V now);
  std::function<void(Place)> onPlace;            // told of each statement before it is made
  std::function<void(uint32_t r, V v)> onWrite;  // told before
  void writeReg(uint32_t r, V v);
  // The items of a `case` that are constants: they may have x and z bits, whichever version this is.
  std::vector<V> fixedItems(const std::vector<uint32_t>& t);
  LLVMValueRef matches(uint8_t kind, V s,
                       V v);  // lv::caseMatch: casez (1) ignores z bits of either side, casex (2) x and z

  // Instructions 1 .. n - 2, jumps forward only. `enable`: whether the body runs at all.
  void run(const Code& code, LLVMValueRef enable);
  // A `case` with constant items as a table over the values of its selector (or the first of them, as far as there are
  // items): what the arm assigns, when every arm assigns a constant to one variable; else which arm it is.
  std::map<std::string, LLVMValueRef> tables;
  LLVMValueRef tableOf(const std::vector<uint64_t>& rows, uint32_t bytes);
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
      if (pc + 1 >= code.ins.size() || code.ins[pc].op != SOp::Assign || !d.value(code.ins[pc].b, v)) return false;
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
  bool plainItems(const std::vector<uint32_t>& t) const;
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
      if (!d.value(t[1 + i], v)) {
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
  void process(uint32_t pi, LLVMValueRef enable);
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
             std::vector<LLVMTypeRef> params);  // the state and the inputs come first
  LLVMBasicBlockRef first = nullptr;
  LLVMValueRef end();
  // Ends the function in place, with false, if something unknown was in the way.
  void check();
  // The write of a memory word that `s` keeps.
  void put(const Site& s);
};

}  // namespace vams::be::cyc
