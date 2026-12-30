// Expressions of at most 64 bits as a flat list of operations on (value, unknown) planes: what the event queue
// evaluates in place of the tree (elab/eval.h), to the same value. An operation works on a small stack of planes:
// `at` is its result and first operand, at + 1 and at + 2 are the others. A select at a constant place of a net or
// variable, however wide, is one load. Whatever has no operation here is one `Tree`: that part by ExprEval::evalVec.
#pragma once
#include <cstdint>
#include <vector>

#include "vams/base/config.h"
#include "vams/base/logic.h"

namespace vams::dig {

struct Kernel;

struct Planes {  // as LogicVec's: 0 is 00, 1 is 10, z is 01, x is 11 (a, b)
  uint64_t a, b;
  bool operator==(const Planes&) const = default;
};
inline Bit bitOf(const Planes& v) {  // the lowest
  return static_cast<Bit>((v.a & 1) | (v.b & 1) << 1);
}
// Table 9-2: 1 posedge, 2 negedge.
constexpr bool isEdge(uint8_t edge, Bit from, Bit to) {
  const Bit off = edge == 1 ? Bit::Zero : Bit::One, on = edge == 1 ? Bit::One : Bit::Zero;
  return (from == off && to != off) || (from != on && to == on);
}

inline Planes bitAnd(const Planes& x, const Planes& y) {
  const uint64_t some = (x.a | x.b) & (y.a | y.b);  // neither is a 0
  return {some, some & ~(x.a & ~x.b & y.a & ~y.b)};
}
inline Planes bitOr(const Planes& x, const Planes& y) {
  const uint64_t some = x.a | x.b | y.a | y.b;
  return {some, some & ~((x.a & ~x.b) | (y.a & ~y.b))};
}
inline Planes bitXor(const Planes& x, const Planes& y) {
  const uint64_t b = x.b | y.b;
  return {(x.a ^ y.a) | b, b};
}

struct FlatOp {
  enum Kind : uint8_t {
    End,       // the value is that of the bottom of the stack
    Load,      // the bits `mask` of cell `arg`, `shift` down
    LoadWide,  // `shift` bits of cell `arg` from bit `mask` on
    Const,     // FlatCode::consts[arg]
    Tree,      // expression `arg`
    // one operand
    Input,  // as an input of a gate: z is x
    Not,
    Mask,    // its low bits
    Shift,   // `shift` down
    Extend,  // from `shift` bits, by the sign
    Repeat,  // `arg` copies of `shift` bits
    Neg,
    LogNot,
    RedAnd,
    RedOr,
    RedXor,
    Invert,  // of one bit
    // two operands
    And,
    Or,
    Xor,
    Join,  // the first above `shift` bits of the second
    LogAnd,
    LogOr,
    Add,
    Sub,
    Mul,
    Eq,
    CaseEq,
    Less,        // unsigned
    LessSigned,  // of `shift` bits
    ShiftLeft,
    ShiftRight,
    ShiftSigned,  // of `shift` bits
    // three
    Cond,
  };
  Kind kind = End;
  uint8_t at = 0, shift = 0;
  uint32_t arg = 0;
  uint64_t mask = 0;  // of the result
};

struct FlatCode {
  static constexpr uint32_t kDepth = 16;  // of the stack
  std::vector<FlatOp> ops;
  std::vector<Planes> consts;
  // Per expression: how often it was asked for, up to kOften; then kNone, or its operations + kOften + 1. Most that
  // are evaluated from their tree are so once or twice, in `initial`.
  std::vector<uint32_t> known;
  static constexpr uint32_t kOften = 8, kNone = kNone32;

  // The operations for an expression, or for a gate over its inputs; kNone32: it takes the tree.
  uint32_t compile(Kernel& k, uint32_t expr);
  uint32_t compileGate(Kernel& k, uint32_t gate);
  // The operations for an expression that is evaluated once more; kNone32: it takes the tree this time.
  uint32_t of(Kernel& k, uint32_t expr) {
    if (expr < known.size() && known[expr] > kOften) return known[expr] == kNone ? kNone32 : known[expr] - kOften - 1;
    return find(k, expr);
  }
  uint32_t find(Kernel& k, uint32_t expr);
  // Whether the operations from `first` on are one, of one or two loads, inverted perhaps: then as an element has them.
  bool direct(uint32_t first, struct Element& e) const;
};

// Bits of a net or variable, at a constant place and within one word of it.
struct Operand {
  uint32_t cell = 0;  // in Kernel::vals
  uint32_t word = 0;
  uint8_t shift = 0;
  bool wide = false;  // the cell has more than 64 bits
};
bool operandOf(Kernel& k, uint32_t expr, Operand& out);  // false: it is no such thing

// The bits of a net or variable that an expression reads: those of one element, or `whole`.
struct ReadBits {
  uint32_t obj = 0, elem = 0, lo = 0, width = 0;
  bool whole = true;
};
// ... all of them. False: it calls something, and may have another value without a change.
bool readBits(Kernel& k, uint32_t expr, std::vector<ReadBits>& out);

}  // namespace vams::dig
