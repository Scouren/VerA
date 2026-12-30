// Flat expressions (dig/flat_expr.h): from the tree to operations, and what an operation does.
#include "vams/dig/flat_expr.h"

#include <bit>

#include "vams/dig/kernel.h"

namespace vams::dig {
namespace {

uint64_t lowBits(uint32_t width) {
  return width >= 64 ? ~uint64_t(0) : (uint64_t(1) << width) - 1;
}

bool isConstant(Kernel& k, uint32_t expr) {
  if (k.exprs[expr].op == EOp::Const) return true;
  std::vector<ReadBits> reads;
  return readBits(k, expr, reads) && reads.empty();
}

// Whether `expr` is [lo, lo + width) of one element of a net or variable: which?
bool constantPlace(Kernel& k, uint32_t expr, int64_t lo, uint32_t width, ReadBits& out) {
  const Expr e = k.exprs[expr];
  if (lo < 0 || lo + width > e.width) return false;
  switch (e.op) {
    case EOp::Read:
    case EOp::ReadElem: {
      const Object& o = k.objects[e.a];
      if (o.isAuto || o.kind == ObjKind::Real || o.width != e.width) return false;
      uint32_t elem = 0;
      if (e.op == EOp::ReadElem) {
        for (uint32_t i = 0; i < k.extra[e.b]; ++i)
          if (!isConstant(k, k.extra[e.b + 1 + i])) return false;
        if (!k.elemIndex(o, e.b, elem)) return false;
      }
      out = {k.rep(e.a), elem, static_cast<uint32_t>(lo), width, false};
      return k.objects[out.obj].width == o.width && elem < k.objects[out.obj].count;
    }
    case EOp::PartSel: return constantPlace(k, e.a, lo + static_cast<int32_t>(e.b), width, out);
    case EOp::BitSel: {
      elab::I128 index = 0;
      if (!isConstant(k, e.b) || !k.evalIndex(e.b, index)) return false;
      const int64_t offset = elab::dimAt(k.extra, e.c).offset(index);
      return offset >= 0 && constantPlace(k, e.a, offset, width, out);
    }
    default: return false;
  }
}

struct Compiler {
  Kernel& k;
  FlatCode& code;

  void put(FlatOp::Kind kind, uint32_t at, uint64_t mask, uint32_t arg = 0, uint32_t shift = 0) {
    code.ops.push_back({kind, static_cast<uint8_t>(at), static_cast<uint8_t>(shift), arg, mask});
  }
  uint32_t widthOf(uint32_t expr) const { return k.exprs[expr].width; }
  bool narrow(uint32_t expr) const {
    const Expr& e = k.exprs[expr];
    return !e.isReal() && e.width >= 1 && e.width <= 64;
  }

  bool load(uint32_t expr, uint32_t at) {
    ReadBits r;
    const uint32_t width = widthOf(expr);
    if (!constantPlace(k, expr, 0, width, r) || k.staticSlot_[r.obj] == kNone32) return false;
    const uint32_t cell = k.staticSlot_[r.obj] + r.elem;
    if (k.objects[r.obj].width <= 64)
      put(FlatOp::Load, at, lowBits(width), cell, r.lo);
    else
      put(FlatOp::LoadWide, at, r.lo, cell, width);
    return true;
  }

  // The value of a narrow expression at place `at` of the stack. False: the stack is not deep enough.
  bool value(uint32_t expr, uint32_t at) {
    if (at + 2 >= FlatCode::kDepth) return false;
    if (load(expr, at)) return true;
    const size_t before = code.ops.size();
    const int done = operation(expr, at);
    if (done >= 0) return done != 0;
    code.ops.resize(before);
    put(FlatOp::Tree, at, 0, expr);
    return true;
  }

  int unary(FlatOp::Kind kind, uint32_t operand, uint32_t at, uint64_t mask, uint32_t shift = 0, uint32_t arg = 0) {
    if (!narrow(operand)) return -1;
    if (!value(operand, at)) return 0;
    put(kind, at, mask, arg, shift);
    return 1;
  }
  int binary(FlatOp::Kind kind, uint32_t x, uint32_t y, uint32_t at, uint64_t mask, uint32_t shift = 0) {
    if (!narrow(x) || !narrow(y)) return -1;
    if (!value(x, at) || !value(y, at + 1)) return 0;
    put(kind, at, mask, 0, shift);
    return 1;
  }
  int inverted(int done, uint32_t at) {
    if (done == 1) put(FlatOp::Invert, at, 1);
    return done;
  }

  // 1: done; 0: too deep; -1: there is no operation for it.
  int operation(uint32_t expr, uint32_t at) {
    const Expr e = k.exprs[expr];
    const uint64_t mask = lowBits(e.width);
    switch (e.op) {
      case EOp::Const: {
        const LogicVec& v = k.consts[e.a];
        if (v.width() != e.width) return -1;
        put(FlatOp::Const, at, mask, static_cast<uint32_t>(code.consts.size()));
        code.consts.push_back({v.a()[0], v.b()[0]});
        return 1;
      }
      case EOp::PartSel: {
        const int64_t lo = static_cast<int32_t>(e.b);
        return lo < 0 || lo + e.width > widthOf(e.a) ? -1
                                                     : unary(FlatOp::Shift, e.a, at, mask, static_cast<uint32_t>(lo));
      }
      case EOp::Concat: return concat(e, at);
      case EOp::Repl:
        return e.width != uint64_t(e.a) * widthOf(e.b) ? -1
                                                       : unary(FlatOp::Repeat, e.b, at, mask, widthOf(e.b) & 63, e.a);
      case EOp::Resize:
        if (!e.isSigned() || e.width <= widthOf(e.a)) return unary(FlatOp::Mask, e.a, at, mask);
        return unary(FlatOp::Extend, e.a, at, mask, widthOf(e.a));
      case EOp::Neg: return unary(FlatOp::Neg, e.a, at, mask);
      case EOp::BitNot: return unary(FlatOp::Not, e.a, at, mask);
      case EOp::LogNot: return unary(FlatOp::LogNot, e.a, at, mask);
      case EOp::RedAnd: return unary(FlatOp::RedAnd, e.a, at, lowBits(widthOf(e.a)));
      case EOp::RedOr: return unary(FlatOp::RedOr, e.a, at, mask);
      case EOp::RedXor: return unary(FlatOp::RedXor, e.a, at, mask);
      case EOp::RedNand: return inverted(unary(FlatOp::RedAnd, e.a, at, lowBits(widthOf(e.a))), at);
      case EOp::RedNor: return inverted(unary(FlatOp::RedOr, e.a, at, mask), at);
      case EOp::RedXnor: return inverted(unary(FlatOp::RedXor, e.a, at, mask), at);
      case EOp::Add: return binary(FlatOp::Add, e.a, e.b, at, mask);
      case EOp::Sub: return binary(FlatOp::Sub, e.a, e.b, at, mask);
      case EOp::Mul: return binary(FlatOp::Mul, e.a, e.b, at, mask);
      case EOp::BitAnd: return binary(FlatOp::And, e.a, e.b, at, mask);
      case EOp::BitOr: return binary(FlatOp::Or, e.a, e.b, at, mask);
      case EOp::BitXor: return binary(FlatOp::Xor, e.a, e.b, at, mask);
      case EOp::BitXnor: {
        const int done = binary(FlatOp::Xor, e.a, e.b, at, mask);
        if (done == 1) put(FlatOp::Not, at, mask);
        return done;
      }
      case EOp::LogAnd: return binary(FlatOp::LogAnd, e.a, e.b, at, mask);
      case EOp::LogOr: return binary(FlatOp::LogOr, e.a, e.b, at, mask);
      case EOp::Lt:
      case EOp::Le:
      case EOp::Gt:
      case EOp::Ge:
      case EOp::Eq:
      case EOp::Ne:
      case EOp::CaseEq:
      case EOp::CaseNe: return comparison(e, at);
      case EOp::Shl:
      case EOp::AShl: return binary(FlatOp::ShiftLeft, e.a, e.b, at, mask);
      case EOp::Shr: return binary(FlatOp::ShiftRight, e.a, e.b, at, mask);
      case EOp::AShr:
        return binary(e.isSigned() ? FlatOp::ShiftSigned : FlatOp::ShiftRight, e.a, e.b, at, mask, e.width);
      case EOp::Cond:
        if (!narrow(e.a) || !narrow(e.b) || !narrow(e.c)) return -1;
        if (!value(e.a, at) || !value(e.b, at + 1) || !value(e.c, at + 2)) return 0;
        put(FlatOp::Cond, at, mask);
        return 1;
      default: return -1;
    }
  }

  int concat(const Expr& e, uint32_t at) {
    const uint32_t n = k.extra[e.a];
    uint32_t width = 0;
    for (uint32_t i = 0; i < n; ++i) {
      const uint32_t part = k.extra[e.a + 1 + i];
      if (!narrow(part)) return -1;
      width += widthOf(part);
      if (!value(part, i ? at + 1 : at)) return 0;
      if (i) put(FlatOp::Join, at, 0, 0, widthOf(part));
    }
    return n && width == e.width ? 1 : -1;
  }

  // a <= b is !(b < a), also where one of them has unknown bits: both are x.
  int comparison(const Expr& e, uint32_t at) {
    if (e.c == 2 || widthOf(e.a) != widthOf(e.b)) return -1;
    const uint32_t width = widthOf(e.a);
    const FlatOp::Kind less = e.c == 1 ? FlatOp::LessSigned : FlatOp::Less;
    switch (e.op) {
      case EOp::Lt: return binary(less, e.a, e.b, at, 1, width);
      case EOp::Gt: return binary(less, e.b, e.a, at, 1, width);
      case EOp::Le: return inverted(binary(less, e.b, e.a, at, 1, width), at);
      case EOp::Ge: return inverted(binary(less, e.a, e.b, at, 1, width), at);
      case EOp::Eq: return binary(FlatOp::Eq, e.a, e.b, at, 1);
      case EOp::Ne: return inverted(binary(FlatOp::Eq, e.a, e.b, at, 1), at);
      case EOp::CaseEq: return binary(FlatOp::CaseEq, e.a, e.b, at, 1);
      default: return inverted(binary(FlatOp::CaseEq, e.a, e.b, at, 1), at);
    }
  }

  // Closes the operations from `first` on. One `Tree` alone is nothing gained.
  uint32_t finish(size_t first, bool done) {
    if (!done || (code.ops.size() == first + 1 && code.ops.back().kind == FlatOp::Tree)) {
      code.ops.resize(first);
      return kNone32;
    }
    put(FlatOp::End, 0, 0);
    return static_cast<uint32_t>(first);
  }
};

}  // namespace

bool readBits(Kernel& k, uint32_t expr, std::vector<ReadBits>& out) {
  const Expr e = k.exprs[expr];
  ReadBits place;
  if (!e.isReal() && constantPlace(k, expr, 0, e.width, place)) {
    out.push_back(place);
    return true;
  }
  auto list = [&](uint32_t at) {
    bool pure = true;
    for (uint32_t i = 0; i < k.extra[at]; ++i) pure = readBits(k, k.extra[at + 1 + i], out) && pure;
    return pure;
  };
  auto all = [&](std::initializer_list<uint32_t> operands) {
    bool pure = true;
    for (uint32_t x : operands) pure = readBits(k, x, out) && pure;
    return pure;
  };
  switch (e.op) {
    case EOp::Const:
    case EOp::RealConst:
    case EOp::Scope:
    case EOp::Empty: return true;
    case EOp::Read: out.push_back({.obj = k.rep(e.a)}); return true;
    case EOp::ReadElem: out.push_back({.obj = k.rep(e.a)}); return list(e.b);
    case EOp::Concat:
    case EOp::Resolve: return list(e.a);
    case EOp::Repl: return all({e.b});
    case EOp::Call:
    case EOp::SysCall: return list(e.b), false;
    case EOp::PartSel:
    case EOp::Neg:
    case EOp::BitNot:
    case EOp::LogNot:
    case EOp::RedAnd:
    case EOp::RedNand:
    case EOp::RedOr:
    case EOp::RedNor:
    case EOp::RedXor:
    case EOp::RedXnor:
    case EOp::Resize:
    case EOp::ToReal:
    case EOp::ToVec: return all({e.a});
    case EOp::Cond: return all({e.a, e.b, e.c});
    default: return all({e.a, e.b});
  }
}

uint32_t FlatCode::find(Kernel& k, uint32_t expr) {
  if (known.size() < k.exprs.size()) known.resize(k.exprs.size(), 0);
  if (known[expr] < kOften && ++known[expr] < kOften) return kNone32;
  const uint32_t first = compile(k, expr);
  known[expr] = first == kNone32 ? kNone : first + kOften + 1;
  return first;
}

bool operandOf(Kernel& k, uint32_t expr, Operand& out) {
  ReadBits r;
  const uint32_t width = k.exprs[expr].width;
  if (k.exprs[expr].isReal() || !width || width > 64 || !constantPlace(k, expr, 0, width, r)) return false;
  if (k.staticSlot_[r.obj] == kNone32 || r.lo % 64 + width > 64) return false;
  out = {k.staticSlot_[r.obj] + r.elem, r.lo / 64, static_cast<uint8_t>(r.lo % 64), k.objects[r.obj].width > 64};
  return true;
}

uint32_t FlatCode::compile(Kernel& k, uint32_t expr) {
  Compiler c{k, *this};
  const size_t first = ops.size();
  std::vector<ReadBits> reads;
  if (!c.narrow(expr) || !readBits(k, expr, reads)) return kNone32;  // (what a call does is done once, or not at all)
  return c.finish(first, c.value(expr, 0));
}

// and, or, xor and their inverses, buf and not (7.2, 7.3): an input z is an x.
uint32_t FlatCode::compileGate(Kernel& k, uint32_t gate) {
  Compiler c{k, *this};
  const size_t first = ops.size();
  const std::vector<uint32_t>& in = k.gates[gate].inputs;
  FlatOp::Kind op = FlatOp::Input;
  bool invert = false;
  switch (k.gates[gate].kind) {
    case GateKind::And: op = FlatOp::And; break;
    case GateKind::Nand: op = FlatOp::And, invert = true; break;
    case GateKind::Or: op = FlatOp::Or; break;
    case GateKind::Nor: op = FlatOp::Or, invert = true; break;
    case GateKind::Xor: op = FlatOp::Xor; break;
    case GateKind::Xnor: op = FlatOp::Xor, invert = true; break;
    case GateKind::Buf: break;
    case GateKind::Not: invert = true; break;
    default: return kNone32;
  }
  bool done = !in.empty() && (op != FlatOp::Input || in.size() == 1);
  std::vector<ReadBits> reads;
  for (size_t i = 0; i < in.size() && done; ++i) {
    done = c.narrow(in[i]) && c.widthOf(in[i]) == 1 && readBits(k, in[i], reads) && c.value(in[i], i ? 1 : 0);
    if (i && done) c.put(op, 0, 1);
  }
  if (in.size() == 1 && !invert) c.put(FlatOp::Input, 0, 1);
  if (invert) c.put(FlatOp::Invert, 0, 1);
  return c.finish(first, done);
}

bool FlatCode::direct(uint32_t first, Element& e) const {
  auto operand = [&](const FlatOp& op, Operand& to) {
    if (op.kind == FlatOp::Load) {
      to = {op.arg, 0, op.shift, false};
      return op.mask == lowBits(e.width);
    }
    if (op.kind != FlatOp::LoadWide || op.mask % 64 + op.shift > 64) return false;
    to = {op.arg, static_cast<uint32_t>(op.mask / 64), static_cast<uint8_t>(op.mask % 64), true};
    return op.shift == e.width;
  };
  const FlatOp* op = ops.data() + first;
  if (!operand(*op++, e.x)) return false;
  e.op = FlatOp::Load;
  if (op->kind == FlatOp::Input) {
    e.op = (op++)->kind;
  } else if (op->kind == FlatOp::Load || op->kind == FlatOp::LoadWide) {
    if (!operand(*op++, e.y)) return false;
    if (op->kind != FlatOp::And && op->kind != FlatOp::Or && op->kind != FlatOp::Xor) return false;
    e.op = (op++)->kind;
  }
  e.invert = op->kind == FlatOp::Not || op->kind == FlatOp::Invert;
  return op[e.invert].kind == FlatOp::End;
}

// ---- running ------------------------------------------------------------------------------------------
namespace {

uint64_t ones(const Planes& v) {  // the bits that are 1
  return v.a & ~v.b;
}
Planes planesOf(Bit b) {
  return {static_cast<uint64_t>(b) & 1, static_cast<uint64_t>(b) >> 1};
}
Bit truth(const Planes& v) {
  return ones(v) ? Bit::One : v.b ? Bit::X : Bit::Zero;
}
Planes unknown(uint64_t mask) {
  return {mask, mask};
}
// `width` bits of `words` from `lo` on.
uint64_t bitsAt(const uint64_t* words, uint64_t lo, uint32_t width) {
  const uint64_t at = lo & 63, *w = words + (lo >> 6);
  uint64_t v = *w >> at;
  if (at + width > 64) v |= w[1] << (64 - at);
  return v & lowBits(width);
}
int64_t signedValue(uint64_t v, uint32_t width) {
  return static_cast<int64_t>(v << (64 - width)) >> (64 - width);
}

// x << y, x >> y or x >>> y, of `width` bits: x where the amount has unknown bits (5.1.12).
Planes shifted(FlatOp::Kind kind, Planes x, const Planes& y, uint64_t mask) {
  if (y.b) return unknown(mask);
  const uint32_t width = static_cast<uint32_t>(std::popcount(mask));
  const uint64_t n = std::min<uint64_t>(y.a, width);
  if (kind == FlatOp::ShiftSigned) {
    const int by = static_cast<int>(std::min<uint64_t>(n, 63));
    return {static_cast<uint64_t>(signedValue(x.a, width) >> by) & mask,
            static_cast<uint64_t>(signedValue(x.b, width) >> by) & mask};
  }
  if (n == 64) return {};
  if (kind == FlatOp::ShiftLeft) return {x.a << n & mask, x.b << n & mask};
  return {x.a >> n, x.b >> n};
}

}  // namespace

Planes Kernel::evalFlat(uint32_t first) {
  Planes stack[FlatCode::kDepth];
  for (const FlatOp* op = flat.ops.data() + first;; ++op) {
    Planes& x = stack[op->at];
    const Planes& y = stack[op->at + 1];
    const uint64_t mask = op->mask;
    switch (op->kind) {
      case FlatOp::End: return stack[0];
      case FlatOp::Load: {
        const LogicVec& cell = vals[op->arg];
        x = {cell.inlineA() >> op->shift & mask, cell.inlineB() >> op->shift & mask};
        break;
      }
      case FlatOp::LoadWide: {
        const LogicVec& cell = vals[op->arg];
        x = {bitsAt(cell.a(), mask, op->shift), bitsAt(cell.b(), mask, op->shift)};
        break;
      }
      case FlatOp::Const: x = flat.consts[op->arg]; break;
      case FlatOp::Tree: {
        const size_t place = static_cast<size_t>(op - flat.ops.data());
        const LogicVec v = evalVec(op->arg);
        op = flat.ops.data() + place;  // (a function that it calls may have added others)
        x = {v.a()[0], v.b()[0]};
        break;
      }
      case FlatOp::Input: x.a |= x.b; break;
      case FlatOp::Not:
      case FlatOp::Invert: x.a = (~x.a | x.b) & mask; break;
      case FlatOp::Mask: x = {x.a & mask, x.b & mask}; break;
      case FlatOp::Shift: x = {x.a >> op->shift & mask, x.b >> op->shift & mask}; break;
      case FlatOp::Extend:
        x = {static_cast<uint64_t>(signedValue(x.a, op->shift)) & mask,
             static_cast<uint64_t>(signedValue(x.b, op->shift)) & mask};
        break;
      case FlatOp::Repeat: {
        const Planes one = x;
        for (uint32_t i = 1; i < op->arg; ++i) x = {x.a << op->shift | one.a, x.b << op->shift | one.b};
        break;
      }
      case FlatOp::Neg: x = x.b ? unknown(mask) : Planes{(0 - x.a) & mask, 0}; break;
      case FlatOp::LogNot: x = planesOf(lv::invert(truth(x))); break;
      case FlatOp::RedAnd: {
        const bool zero = (~x.a & ~x.b & mask) != 0;
        x = {!zero, !zero && x.b};
        break;
      }
      case FlatOp::RedOr: x = planesOf(truth(x)); break;
      case FlatOp::RedXor: x = x.b ? unknown(1) : Planes{static_cast<uint64_t>(std::popcount(x.a) & 1), 0}; break;
      case FlatOp::And: x = bitAnd(x, y); break;
      case FlatOp::Or: x = bitOr(x, y); break;
      case FlatOp::Xor: x = bitXor(x, y); break;
      case FlatOp::Join: x = {x.a << op->shift | y.a, x.b << op->shift | y.b}; break;
      case FlatOp::LogAnd: x = planesOf(lv::logAnd(truth(x), truth(y))); break;
      case FlatOp::LogOr: x = planesOf(lv::logOr(truth(x), truth(y))); break;
      case FlatOp::Add: x = x.b | y.b ? unknown(mask) : Planes{(x.a + y.a) & mask, 0}; break;
      case FlatOp::Sub: x = x.b | y.b ? unknown(mask) : Planes{(x.a - y.a) & mask, 0}; break;
      case FlatOp::Mul: x = x.b | y.b ? unknown(mask) : Planes{(x.a * y.a) & mask, 0}; break;
      case FlatOp::Eq: {
        const uint64_t b = x.b | y.b, differ = (x.a ^ y.a) & ~b;
        x = differ ? Planes{} : b ? unknown(1) : Planes{1, 0};
        break;
      }
      case FlatOp::CaseEq: x = {x == y, 0}; break;
      case FlatOp::Less: x = x.b | y.b ? unknown(1) : Planes{x.a < y.a, 0}; break;
      case FlatOp::LessSigned:
        x = x.b | y.b ? unknown(1) : Planes{signedValue(x.a, op->shift) < signedValue(y.a, op->shift), 0};
        break;
      case FlatOp::ShiftLeft:
      case FlatOp::ShiftRight:
      case FlatOp::ShiftSigned: x = shifted(op->kind, x, y, mask); break;
      case FlatOp::Cond: {
        const Planes& z = stack[op->at + 2];
        const Bit c = truth(x);
        if (c != Bit::X) {
          x = c == Bit::One ? y : z;
          break;
        }
        const uint64_t b = y.b | z.b | (y.a ^ z.a);  // Table 5-21
        x = {y.a | b, b};
        break;
      }
    }
  }
}

}  // namespace vams::dig
