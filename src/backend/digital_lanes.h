// The kernel of many equal components side by side, one of the two forms of a kernel (digital_cycle.cpp chooses).
//
// A *component* is a set of clocked processes that share variables, with the combinational
// logic (units of the plan's sweep, dig/plan.h) that computes what they read. Components of one
// shape, whatever constants they contain, are the *lanes* of one kernel:
//
//   for each tile of W lanes: load its state; for each cycle: compute; store its state
//
// so a variable is a vector of W elements of the narrowest type that holds the component's
// data (one bit: a bit of a word), values live in registers from one cycle to the next, and
// `if` and `case` become selects. What the logic computes for others only (an output nobody in
// the component reads) is not computed here: the kernel (src/dig) evaluates it when somebody looks.
//
// Exact two-state: a value here is a plane `a` and a plane `b` of unknown bits (base/logic.h)
// that is null while no bit can be unknown. No variable of a component holds an x or z when a
// cycle starts; the operations that can make one (division by zero, a select out of range, an
// x literal, a memory word never written) carry their plane `b` like the four-state code
// does, and a cycle that would write an unknown bit stops before it writes anything.
//
// digital_lanes_expr.cpp: values and expressions; digital_lanes.cpp: statements, packs of one-bit registers, the
// functions, prices.
#pragma once
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "digital_design.h"

namespace vams::be::lanes {

using namespace cyc;

struct V {                                // a value: one bit (a word with a bit per lane) or `w` bits in a lane element
  LLVMValueRef a = nullptr, b = nullptr;  // b null: every bit known
  uint32_t w = 1;
};

// How many lanes, of w or fewer, make a tile whose memories (`bytes` a lane) stay under 1 GB: offsets in a tile
// and the numbers of a memory's elements (Emitter::wordPtr) are 32 bits, those with a sign.
constexpr unsigned lanesThatFit(uint64_t bytes, unsigned w) {
  while (w > 1 && bytes * w > uint64_t(1) << 30) w /= 2;
  return w;
}
static_assert(lanesThatFit(0, 64) == 64 && lanesThatFit(uint64_t(1) << 26, 16) == 16 &&
              lanesThatFit((uint64_t(1) << 26) + 1, 16) == 8);
static_assert(lanesThatFit(uint64_t(1) << 29, 64) == 2 && lanesThatFit(uint64_t(1) << 40, 64) == 1);

// The kernel of the components `lanes` (one shape; the first one is the text the code is made from).
struct Emitter {
  Unit& x;
  const Kernel& k;
  Design& d;
  const std::vector<Shape*>& lanes;
  const Shape& c;
  Uniforms& uniforms;
  std::set<uint32_t> reads;  // the uniforms it uses
  const uint32_t n;
  unsigned W = 1, T = 64;
  LLVMTypeRef elemTy = nullptr, laneTy = nullptr, bitTy = nullptr, boolTy = nullptr;
  uint32_t widest = 1;  // the widest value made so far: what a lane element must hold
  uint32_t laneRegs = 0;
  static constexpr uint32_t kRows = 16;  // a memory of at most this many words is as many registers

  std::vector<Field> fields;
  std::vector<uint32_t> memField, extField[2];  // per ref: its field, or kNone32
  std::map<std::array<uint32_t, 3>, V>
      constants;  // (constant, low bit, width) that differ between the lanes: found by the trial run, loaded per tile
  // The nets others read (Shape::outs), computed when somebody looks: a function per `part` of
  // them, from the state as it is. Their values may be wider than the cycle's: `wide` bits.
  struct Out {
    uint32_t ref, part;
    bool mayX = false;
    bool partly = false;  // some of its bits can be unknown in a way only the four-state code gives
    uint32_t field = kNone32, plane = kNone32;
  };
  std::vector<Out> outs;
  uint32_t parts = 0;
  unsigned narrow = 64, wide = 64;
  std::map<std::array<uint32_t, 3>, V> viewConstants;
  bool measuring = false;
  uint32_t tileBytes = 0;

  Emitter(Unit& unit, Design& design, const std::vector<Shape*>& ls, Uniforms& u)
      : x(unit), k(design.k), d(design), lanes(ls), c(*ls[0]), uniforms(u), n(static_cast<uint32_t>(ls.size())) {}

  // The tables of a kernel made elsewhere.
  void take(const FlowKernel& f);

  LLVMBuilderRef B() const { return x.b; }
  void setLanes(unsigned w, unsigned t);

  // ---- words of one bit per lane, folded where a side is known ----
  LLVMValueRef none() const { return LLVMConstNull(bitTy); }
  LLVMValueRef all() const { return LLVMConstAllOnes(bitTy); }
  static bool zero(LLVMValueRef v) { return LLVMIsConstant(v) && LLVMIsNull(v); }
  static bool full(LLVMValueRef v) { return LLVMIsConstant(v) && v == LLVMConstAllOnes(LLVMTypeOf(v)); }
  std::map<LLVMValueRef, LLVMValueRef> inverse;
  std::map<LLVMValueRef, std::pair<LLVMValueRef, LLVMValueRef>> factors;  // of a conjunction
  LLVMValueRef And(LLVMValueRef p, LLVMValueRef q);
  bool opposite(LLVMValueRef p, LLVMValueRef q) const;
  LLVMValueRef Or(LLVMValueRef p, LLVMValueRef q);
  LLVMValueRef Xor(LLVMValueRef p, LLVMValueRef q);
  LLVMValueRef Not(LLVMValueRef p);
  // (LLVM does not fold a bit cast of a constant vector here, and the trial run has none to fold.)
  LLVMValueRef toBool(LLVMValueRef bits);
  LLVMValueRef fromBool(LLVMValueRef v);
  LLVMValueRef any(LLVMValueRef bits);  // as an i1
  // ---- lane elements ----
  LLVMValueRef lane(uint64_t v) const;
  void note(uint32_t w);
  LLVMValueRef cmp(LLVMIntPredicate p, LLVMValueRef a, LLVMValueRef b);
  LLVMValueRef splat(LLVMValueRef v, LLVMTypeRef vecTy, unsigned count);

  // ---- values ----
  LLVMValueRef plane(uint64_t v, uint32_t w) { return w == 1 ? (v & 1 ? all() : none()) : lane(v & ones(w)); }
  V lit(uint64_t a, uint64_t b, uint32_t w);
  V unknown(uint32_t w) { return lit(~uint64_t(0), ~uint64_t(0), w); }
  // A plane of width w as one of width to: zero-extended or cut.
  LLVMValueRef sized(LLVMValueRef p, uint32_t w, uint32_t to);
  V resized(V v, uint32_t to);
  LLVMValueRef signedPlane(LLVMValueRef p, uint32_t w);  // sign-extended to the whole element
  V extended(V v, uint32_t to, bool sgn);
  LLVMValueRef shifted(LLVMValueRef p, uint32_t left) { return left ? LLVMBuildShl(B(), p, lane(left), "") : p; }
  V concat(V hi, V lo);
  V part(V v, uint32_t lo, uint32_t w);  // inside v
  LLVMValueRef nonzero(LLVMValueRef p, uint32_t w) { return !p ? none() : w == 1 ? p : cmp(LLVMIntNE, p, lane(0)); }
  LLVMValueRef selPlane(LLVMValueRef m, LLVMValueRef t, LLVMValueRef f, uint32_t w);  // null: all 0
  V select(LLVMValueRef m, V t, V f) { return V{selPlane(m, t.a, f.a, t.w), selPlane(m, t.b, f.b, t.w), t.w}; }
  V bit3(LLVMValueRef one, LLVMValueRef zeroBit);  // neither: x
  void truth(V v, LLVMValueRef& one, LLVMValueRef& zeroBit);
  V boolean(LLVMValueRef one, LLVMValueRef unk);          // a known truth value, x where `unk`
  V arith(LLVMValueRef r, LLVMValueRef unk, uint32_t w);  // x where `unk`, else r cut to w bits (more than one)
  LLVMValueRef unknownIn(V p, V q);

  // ---- reading ----
  enum Context { InProcess = 0, InNet = 1 };
  struct Def {
    V v;
    LLVMValueRef lanes;  // where it has been given a value
  };
  using Env = std::map<Ref, Def>;
  struct Scope {  // a body being generated
    Context where = InProcess;
    Env* env = nullptr;  // what it has assigned so far (blocking)
  };
  Scope scope;
  std::vector<V> cur;                               // per ref: a register's value at the start of the cycle
  std::map<std::pair<uint32_t, uint32_t>, V> rows;  // (ref, row): of a small memory
  std::vector<V> ext[2];                            // per ref
  struct Seg {
    uint32_t lo;
    V v;
  };
  std::map<Ref, std::vector<Seg>> nets;
  std::set<uint32_t> evaluated, evaluating;
  LLVMValueRef tile = nullptr;              // the current tile
  bool unknownWords = false;                // the memories' unknown planes are looked at
  LLVMValueRef forced = nullptr;            // lanes that must not do this cycle whatever it writes
  std::map<uint32_t, uint32_t> conditions;  // uniform one-bit inputs by how often a process tests one
  std::map<uint32_t, bool> assumed;         // ... their value in this version (by ref)

  uint32_t refOf(uint32_t o, uint32_t elem) const { return c.refN.at(Ref{o, elem}); }
  bool uniform(uint32_t ref) const;
  bool small(uint32_t o) const { return n > 1 && k.objects[o].count <= kRows; }

  V readRef(uint32_t o, uint32_t elem, int64_t lo, uint32_t w);
  V zed(uint32_t w) { return lit(0, ~uint64_t(0), w); }
  V bitsOf(V v, int64_t lo, uint32_t w) { return bitsWithin(*this, v, lo, w); }
  V netBits(uint32_t o, uint32_t elem, int64_t lo, uint32_t w);
  void unit(uint32_t u);

  // Bits [lo, lo + w) of constant i.
  V constPart(uint32_t i, uint32_t lo, uint32_t w);
  // The constant behind an expression, if it is one: a literal, or a net tied to one.
  const uint32_t* constantOf(uint32_t id) const;
  bool fixedValue(V v, uint64_t& out) const;  // the same known value in every lane

  // An index list as a word number; `good`: the lanes where every index is known and in range.
  LLVMValueRef word(uint32_t o, uint32_t list, LLVMValueRef& good);
  // Index expression e against a range: its distance from the end the count starts at. For a
  // word (`fromLeft`) the left bound is word 0; for a bit the right bound is bit 0.
  LLVMValueRef offset(uint32_t e, const Dim& m, uint32_t width, bool down, LLVMValueRef& good, bool words);
  LLVMValueRef wordPtr(const Field& f, LLVMValueRef at);  // per lane: the element of word `at`
  LLVMValueRef bytePtr(LLVMValueRef p, uint64_t off);
  LLVMValueRef gather(const Field& f, LLVMValueRef at);
  // The same word in every lane, known here (a loop that has been written out): they lie side by side.
  LLVMValueRef rowPtr(const Field& f, LLVMValueRef at);
  LLVMValueRef gather(const Field&, LLVMValueRef p, bool);
  void scatter(const Field& f, LLVMValueRef at, LLVMValueRef v, LLVMValueRef mask);
  V readWord(uint32_t o, uint32_t list);

  // ---- expressions: the low `need` bits of the value ----
  // No bit above `need` of the value can be x: arithmetic may then ignore them.
  bool clean(uint32_t id, uint32_t need) const;
  V ex(uint32_t id, uint32_t need);
  // A one-bit value that is a bit, or an exclusive or of bits, of lane elements, as an element that
  // is 0 or 1: no trip through a mask. Null: it is something else.
  LLVMValueRef laneBit(uint32_t id);
  bool variesIn(uint32_t id) const;  // a constant expression whose value differs between the lanes
  uint32_t sameWidth(const Expr& e) const;
  V boolean1(LLVMValueRef v, LLVMValueRef unk) { return boolean(unk && !zero(unk) ? And(v, Not(unk)) : v, unk); }
  V negate(V v);
  LLVMValueRef differ(V p, V q);  // case inequality
  V bitwise(EOp op, V p, V q);
  // w bits of v from bit `off` on, in the lanes `good`; x in the others.
  V selectBits(V v, LLVMValueRef off, uint32_t w, LLVMValueRef good);

  // ---- statements ----
  struct Writes {                                     // of the clocked processes, non-blocking
    std::map<std::pair<uint32_t, uint32_t>, V> regs;  // (ref, row): the value after the cycle
    struct Word {
      uint32_t ref;
      LLVMValueRef at, mask;
      V value, field;  // field: which bits (known), as a value of the word's width
      bool whole;
    };
    std::vector<Word> words;
    LLVMValueRef partial =
        nullptr;  // lanes where a part is written partly outside its variable: that cycle is not done here
  };
  static constexpr uint32_t kNoRow = kNone32;

  // `old` with `v` in the bits an lvalue names (l.op), in the lanes of `mask`.
  V merge(const LVal& l, uint32_t o, V old, V v, LLVMValueRef mask, V* field, LLVMValueRef& valid, Writes* nba);
  void write(uint32_t lval, V v, LLVMValueRef mask, Env& env, Writes* nba);  // nba null: blocking
  // Instructions in order, each under the lanes that reach it.
  void body(const Code& code, LLVMValueRef entry, Env& env, Writes* nba);
  void countCondition(uint32_t id);

  // ---- one-bit registers as words ----
  // `q[i+1] <= en ? q[i] ^ k[i] : q[i+1]`, one flip-flop module per bit: processes of one shape in
  // one lane, each with a one-bit register. Their registers are the bits of one element, and
  // their logic is done on the whole of it where the bits have the same operations on operands
  // that lie in step (found by following each bit back to where it comes from); a few bits
  // that differ are done apart and put in. Not worth it, or an x in sight: PackFail, and they stay
  // registers of their own.
  struct PackFail {
    uint32_t pack;
    const char* why;
  };
  struct Pack {
    std::vector<uint32_t> refs, procs;  // per bit: its register; its process (index in c.procs)
    uint32_t group = 0;
    LLVMValueRef word = nullptr;  // its value at the start of the cycle
  };
  std::vector<Pack> packs;
  std::set<uint32_t> noPack;                          // first registers of packs that failed
  std::vector<std::pair<uint32_t, uint32_t>> packOf;  // per ref: (pack, bit), or (kNone32, 0)
  std::vector<uint8_t> packedProc;                    // per process of c
  bool mayPack = true;
  std::vector<LLVMValueRef> packNext;  // per pack: its value after the cycle

  void findPacks();

  struct Item {  // a bit of an expression's value
    uint32_t id, bit;
    auto operator<=>(const Item&) const = default;
  };
  struct Leaf {  // where a bit comes from: a literal, or a bit of a variable
    enum What : uint8_t { Zero, One, Register, Input, Constant, Packed, Net } what = Zero;
    uint32_t which = 0, bit = 0;  // ref, constant or pack; Net: ref
    auto operator<=>(const Leaf&) const = default;
  };
  struct Packing {  // the pack at work
    uint32_t number = 0, w = 0, ops = 0;
    Context where = InProcess;  // of the bits being followed: through a net the inputs are the settled ones
    std::map<std::pair<int, std::vector<Item>>, LLVMValueRef> made;
  } pk;
  [[noreturn]] void fail(const char* why = "") { throw PackFail{pk.number, why}; }
  LLVMValueRef onesOf(uint32_t w) const { return lane(ones(w)); }
  LLVMValueRef wAnd(LLVMValueRef p, LLVMValueRef q, uint32_t w);
  LLVMValueRef wOr(LLVMValueRef p, LLVMValueRef q, uint32_t w);
  LLVMValueRef wNot(LLVMValueRef p, uint32_t w);
  LLVMValueRef spread(V bit, uint32_t w);  // one bit in all w
  V exAs(uint32_t id, uint32_t w);         // in the context of the bits being followed
  // Follows a bit through selects, concatenations and nets to an operator (true: `it`) or to
  // where it is stored (`leaf`).
  bool follow(Item& it, Leaf& leaf, Context& where);
  LLVMValueRef source(const Leaf& l);              // the element that holds the bit
  LLVMValueRef moved(LLVMValueRef v, int64_t by);  // bits towards the top (by > 0) or the bottom
  LLVMValueRef gatherBits(const std::vector<Leaf>& leaves);
  LLVMValueRef packed(std::vector<Item> items);
  LLVMValueRef operation(EOp op, const std::vector<Item>& items);
  // The processes of a pack, all at once: masks and values have a bit for each.
  LLVMValueRef packedCycle(uint32_t number, LLVMValueRef entry);

  // One cycle: the values after it in `w`. Returns the lanes that must not do it (null: none can).
  LLVMValueRef cycle(LLVMValueRef fired, Writes& w);

  // ---- layout ----
  void layout();
  // ---- the function ----
  V loadField(const Field& f, LLVMValueRef base);
  void storeField(const Field& f, LLVMValueRef base, LLVMValueRef v);
  LLVMTypeRef typeOf(uint32_t w) const { return w == 1 ? bitTy : laneTy; }

  enum Mode { Run, Check };
  bool mayStop = false;
  LLVMValueRef making = nullptr;  // the function being generated
  LLVMValueRef function(const std::string& name, Mode mode, bool unknownPlanes,
                        uint32_t split);  // split: a ref whose two values get a loop each
  // The inputs every lane reads alike: what the processes read (not from 1 on), and the logic.
  LLVMValueRef loadUniforms(LLVMValueRef uni, int from, uint32_t split);
  // Tiles [0, count): the outs of `part` (kNone32: all, the trial run) as the state and the
  // logic's inputs make them.
  LLVMValueRef view(const std::string& name, uint32_t part, bool unknownPlanes);
  // The variables of the tile, per field, for what reads them.
  void setState(const std::vector<V>& now);
  void loops(LLVMValueRef fn, LLVMValueRef tiles, Mode mode);

  uint64_t memoryBytes(uint32_t bytes) const;  // of a lane: both planes
  // A trial run of the generator finds the widest value: the element type of the real one.
  void measure();
  // What a cycle of all lanes costs, in instructions of the processor, roughly: every instruction is executed.
  double price();
};
}  // namespace vams::be::lanes
