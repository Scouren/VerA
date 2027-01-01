// One RTLIL module being built (`--emit=rtlil`): wires, signals and cells as flat arrays.
//
// A signal is a run of chunks (a slice of a wire, or constant bits), least significant
// first. A word-level cell drives one internal wire of its own; cells are hash-consed
// (same type, flags and inputs: one cell) and folded where their inputs are constant, with
// the four-state operators of base/logic.h. The functions named after Verilog operators
// take operands already sized and signed by the elaborator (IEEE 1364-2005 5.4, 5.5).
//
// `x` in a constant is "any value": where Verilog's result is x, a folded signal may hold
// something else (docs/rtlil.md, "What equal means"). `z` is kept only through
// multiplexers, where tristate drivers look for it.
#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "vams/base/config.h"
#include "vams/base/logic.h"

namespace vams::rtlil {

inline constexpr uint32_t kConstWire = 0xFFFF'FFFEu;

struct Chunk {
  uint32_t wire = kConstWire;  // kConstWire: `lo` is a position in Net::bits
  uint32_t lo = 0, width = 0;
};
struct Sig {
  uint32_t at = 0, n = 0, width = 0;  // Net::chunks[at .. at + n)
};

enum class Op : uint8_t {
  // combinational, output Y: hash-consed
  Not,
  Neg,
  ReduceAnd,
  ReduceOr,
  ReduceXor,
  ReduceBool,
  And,
  Or,
  Xor,
  Xnor,
  Add,
  Sub,
  Mul,
  Div,
  Mod,
  Pow,
  Lt,
  Le,
  Eq,
  Ne,
  Eqx,
  Nex,
  Ge,
  Gt,
  Shl,
  Shr,
  Sshr,
  Shiftx,
  Mux,    // in: A, B, S
  Pmux,   // in: A, B, S
  Lut,    // in: A, table (constant)
  Memrd,  // in: ADDR; aux: the memory
  // the rest drives signals of the module (`y`)
  Tribuf,  // in: A, EN
  Dff,     // in: CLK, D, EN (width 0: none)
  Sdff,    // in: CLK, D, EN, SRST, SRST_VALUE (constant): SRST counts without EN, too
  Adff,    // in: CLK, D, EN, ARST, ARST_VALUE (constant)
  Aldff,   // in: CLK, D, EN, ALOAD, AD
  Dffsr,   // in: CLK, D, EN, SET, CLR
  Dlatch,  // in: EN, D
  Memwr,   // in: CLK, EN, ADDR, DATA; aux: the memory
};
enum : uint8_t {
  F_Signed = 1,    // operand A
  F_BSigned = 2,   // operand B
  F_ClkLow = 4,    // the clock's negative edge
  F_AsyncLow = 8,  // ARST, SRST or ALOAD active at 0
};

struct Cell {
  Op op = Op::Not;
  uint8_t flags = 0;
  bool live = false;
  uint32_t node = 0;  // syntax node, for `src` and attributes
  uint32_t aux = 0;
  uint32_t out = kNone32;  // combinational: the wire it drives
  Sig y;                   // sequential and tristate: what it drives
  Sig in[5];
};

struct Wire {
  uint32_t width = 1;
  uint32_t cell = kNone32;                    // internal: the cell that drives it
  uint32_t obj = kNone32;                     // a wire of the source: its declaration ...
  uint32_t elem = 0;                          // ... and the element of an array
  uint32_t aliasWire = kNone32, aliasLo = 0;  // printed as a slice of this wire
  bool mayZ = false;                          // a multiplexer with a z somewhere among its data
  bool stale = false;                         // a value an earlier call left behind: written as x
};

class Net {
 public:
  void clear();

  std::vector<Chunk> chunks;
  std::vector<Wire> wires;
  std::vector<Cell> cells;
  std::string bits;   // constants, one of 0 1 x z per bit, least significant first
  uint32_t node = 0;  // the syntax node new cells are for

  // ---- signals ----
  uint32_t addWire(uint32_t width) {
    wires.push_back(Wire{});
    wires.back().width = width;
    return static_cast<uint32_t>(wires.size() - 1);
  }
  Sig whole(uint32_t wire) { return make({Chunk{wire, 0, wires[wire].width}}); }
  Sig make(std::span<const Chunk> cs);
  Sig make(std::initializer_list<Chunk> cs) { return make(std::span<const Chunk>(cs.begin(), cs.size())); }
  Sig constant(const LogicVec& v);
  Sig filled(uint32_t width, char bit);
  Sig bit(bool one) { return filled(1, one ? '1' : '0'); }
  Sig number(uint32_t width, uint64_t v) { return constant(LogicVec(width, v)); }
  Sig slice(Sig s, uint32_t lo, uint32_t width);
  Sig select(Sig s, int64_t lo, uint32_t width);  // x outside
  Sig concat(std::span<const Sig> lsbFirst);
  Sig concat(std::initializer_list<Sig> l) { return concat(std::span<const Sig>(l.begin(), l.size())); }
  Sig repeat(Sig s, uint32_t count);
  Sig extend(Sig s, uint32_t width, bool sgn);  // or truncate
  Sig replace(Sig s, uint32_t lo, Sig by);      // s with by at [lo, lo + by.width)
  std::span<const Chunk> of(Sig s) const { return {chunks.data() + s.at, s.n}; }
  bool same(Sig a, Sig b) const;
  bool isConst(Sig s) const;
  bool isFilled(Sig s, char bit) const;  // constant, every bit `bit`
  bool hasUnknown(Sig s) const;          // an x or z among its constant bits
  LogicVec value(Sig s) const;           // of a constant
  char bitAt(Sig s, uint32_t i) const;   // '0' '1' 'x' 'z', or 0 for a wire's bit
  bool toInt(Sig s, bool sgn, int64_t& out) const { return isConst(s) && lv::toInt64(value(s), sgn, out); }

  // An index as k * of + c, exactly: no step on the way overflows, so arithmetic on it can be undone.
  struct Affine {
    Sig of;
    bool sgn = false;  // of `of`
    int64_t k = 1, c = 0;
    int64_t least() const { return sgn ? -(int64_t(1) << (of.width - 1)) : 0; }  // `of` has at most 40 bits
    int64_t most() const { return least() + (int64_t(1) << of.width) - 1; }
  };
  Affine affine(Sig s, bool sgn);

  // ---- operators (both operands as wide as the result, unless said otherwise) ----
  Sig bitNot(Sig a);
  Sig bitwise(Op op, Sig a, Sig b);          // And, Or, Xor, Xnor
  Sig arith(Op op, Sig a, Sig b, bool sgn);  // Add, Sub, Mul, Div, Mod
  Sig neg(Sig a);
  Sig power(Sig a, bool aSigned, Sig b, bool bSigned);
  Sig compare(Op op, Sig a, Sig b, bool sgn);
  Sig shift(Op op, Sig a, Sig amount);                         // Shl, Shr, Sshr
  Sig shiftx(Sig a, Sig low, bool lowSigned, uint32_t width);  // a[low +: width], x outside
  Sig reduce(Op op, Sig a);                                    // ReduceAnd, ReduceOr, ReduceXor
  Sig truth(Sig a);                                            // 1 bit: a != 0
  Sig mux(Sig s, Sig ifZero, Sig ifOne);
  // One-hot (or none) select: the value whose select is 1, else `other`.
  struct Arm {
    Sig sel, val;
  };
  Sig pmux(std::span<const Arm> arms, Sig other);
  Sig lut(Sig in, const std::string& table);  // table[i] for input i
  Sig memrd(uint32_t memory, Sig addr, uint32_t width);
  // Control logic on one bit.
  Sig andBit(Sig a, Sig b);
  Sig orBit(Sig a, Sig b);
  Sig muxBit(Sig s, Sig ifZero, Sig ifOne);

  // `if (s == 1) ... else if (s == 2) ...`: at most one applies. Turns such a chain of multiplexers into one $pmux, where
  // all are looked at together, not in turn. The last step: cells change in place.
  void parallelChoices();

  uint32_t addCell(Cell c) {
    c.node = c.node ? c.node : node;
    cells.push_back(c);
    return static_cast<uint32_t>(cells.size() - 1);
  }

  // ---- looking back into what was built ----
  const Cell* driver(uint32_t wire) const {  // the combinational cell behind an internal wire
    return wire == kConstWire || wires[wire].cell == kNone32 ? nullptr : &cells[wires[wire].cell];
  }
  bool mayZ(Sig s) const;
  // `s` with one bit of a wire at a known value, logic rebuilt and folded.
  struct Cofactor {
    uint32_t wire = 0, bit = 0;
    char value = '1';
    std::unordered_map<uint32_t, Sig> memo;  // cell -> its new output
  };
  Sig cofactor(Sig s, Cofactor& c);
  // True when `s` depends on the bit (through combinational cells).
  bool dependsOn(Sig s, uint32_t wire, uint32_t bit, std::unordered_map<uint32_t, bool>& memo) const;

  // A value with holes: paths of its multiplexers that end in "no value" (a register that
  // keeps what it has, a driver that is off). `parts` cuts it into runs of bits with one
  // enable each: value is d where en is 1, a hole where it is 0.
  struct Hole {
    enum Kind : uint8_t { Home, Z } kind = Home;
    uint32_t wire = 0, count = 0, width = 0;  // Home: bit i of the value is bit i % width of wire + i / width
  };
  struct Part {
    uint32_t lo = 0, width = 0;
    Sig en, d;  // en constant 0: nothing but holes
  };
  std::vector<Part> parts(Sig s, const Hole& h);
  // True when a value is chosen from constants and holes alone, as the next state of a machine is: all of it at once, for bits
  // that are set one by one are flags.
  bool picksConstants(Sig s, const Hole& h) {
    if (s.n != 1 || s.width < 2) return false;
    std::unordered_set<uint64_t> seen;
    return picksConstants(s, 0, h, seen);
  }
  // `s` without its outermost choices of a constant: bits [lo, lo + width) are `value` where `on` is 1.
  struct Reset {
    uint32_t lo = 0, width = 0;
    Sig on, value;
  };
  Sig withoutResets(Sig s, const Hole& h, std::vector<Reset>& out);
  bool isHole(const Chunk& c, uint32_t pos, const Hole& h) const;  // c at bit `pos` of the value

 private:
  Sig raw(Op op, uint8_t flags, uint32_t yWidth, std::initializer_list<Sig> in, uint32_t aux = 0);
  Sig rebuild(const Cell& c, const Sig* in, uint32_t yWidth);
  uint64_t hash(Sig s, uint64_t h) const;
  void narrow(Sig& a, Sig& b, bool& sgn);
  Sig muxRun(Sig s, Sig a, Sig b);
  bool isOneOf(Sig s, Sig& of, std::vector<std::string>& values) const;
  struct PartState;
  bool picksConstants(Sig s, uint32_t pos, const Hole& h, std::unordered_set<uint64_t>& seen);
  void cuts(Sig s, uint32_t pos, PartState& st);
  std::pair<Sig, Sig> held(Sig s, uint32_t pos, PartState& st);
  bool dependsCell(uint32_t cell, uint32_t wire, uint32_t bit, std::unordered_map<uint32_t, bool>& memo) const;

  std::vector<uint32_t> table_;  // open addressing: cell indices
  uint32_t entries_ = 0;
};

}  // namespace vams::rtlil
