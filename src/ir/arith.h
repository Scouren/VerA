// The value of an arithmetic operation (evalArith, amir.h), for the interpreter's loop and the simplifier to have inline:
// with a known operation and type it is that operation.
#pragma once
#include <cmath>
#include <limits>

#include "vams/base/int_semantics.h"
#include "vams/ir/amir.h"
#include "vams_gm.h"

namespace vams {

// The integer a bitwise op works on. Defined for every double, so that folding or
// interpreting `~x` can never be undefined behaviour inside the compiler: NaN gives 0,
// values beyond 64 bits saturate.
inline long long bitsOperand(double x) {
  if (!(x == x)) return 0;
  if (x >= 9223372036854775808.0) return std::numeric_limits<long long>::max();
  if (x <= -9223372036854775808.0) return std::numeric_limits<long long>::min();
  return static_cast<long long>(x);
}

// EXTEND(amir-op): the value of a new arithmetic AMIR op.
inline int64_t evalLong(AOp op, int64_t x, int64_t y) {
  switch (op) {
    case AOp::Neg: return subInt64(0, x);
    case AOp::LogNot: return x == 0;
    case AOp::BitNot: return ~x;
    case AOp::Add: return addInt64(x, y);
    case AOp::Sub: return subInt64(x, y);
    case AOp::Mul: return mulInt64(x, y);
    case AOp::Div: return divInt64(x, y);
    case AOp::Mod: return modInt64(x, y);
    case AOp::Pow: return powInt64(x, y);
    case AOp::CmpLt: return x < y;
    case AOp::CmpLe: return x <= y;
    case AOp::CmpGt: return x > y;
    case AOp::CmpGe: return x >= y;
    case AOp::CmpEq: return x == y;
    case AOp::CmpNe: return x != y;
    case AOp::LogAnd: return x != 0 && y != 0;
    case AOp::LogOr: return x != 0 || y != 0;
    case AOp::BitAnd: return x & y;
    case AOp::BitOr: return x | y;
    case AOp::BitXor: return x ^ y;
    case AOp::Shl: return shlInt64(x, y);
    case AOp::LShr: return lshrInt64(x, y);
    case AOp::AShr: return ashrInt64(x, y);
    case AOp::UDiv: return udivInt64(x, y);
    case AOp::UMod: return umodInt64(x, y);
    default: ice("evalArith: this op has no 64-bit integer value");
  }
}

[[gnu::always_inline]] inline double arith(AOp op, Type type, double x, double y) {
  if (type == Type::Long) return longSlot(evalLong(op, longOf(x), longOf(y)));
  bool integer = type == Type::Integer;
  if (integer) {  // 32-bit two's complement (LRM 3.2)
    switch (op) {
      case AOp::Neg: return wrapInt32(-x);
      case AOp::Add: return wrapInt32(x + y);
      case AOp::Sub: return wrapInt32(x - y);
      case AOp::Mul:
        return wrapInt32(static_cast<double>(wrapInt32(static_cast<int64_t>(x) * static_cast<int64_t>(y))));
      case AOp::Div: return y == 0.0 ? 0.0 : wrapInt32(std::trunc(x / y));
      case AOp::Pow: return static_cast<double>(powInt32(static_cast<int64_t>(x), static_cast<int64_t>(y)));
      case AOp::Mod:
        return vams_gm_fmod(x, y) + 0.0;  // an integer has no -0; NaN by 0, a domain error where one is reported
      case AOp::RealToInt: return static_cast<double>(realToInt32(x));
      default: break;
    }
  }
  switch (op) {
    case AOp::Neg: return -x;
    case AOp::LogNot: return x == 0.0;
    case AOp::BitNot: return static_cast<double>(~bitsOperand(x));
    case AOp::IntToReal: return x;
    case AOp::RealToInt:
      return std::round(x);  // half away from zero, as llvm.round in generated code; defined for every x
    case AOp::Add: return x + y;
    case AOp::Sub: return x - y;
    case AOp::Mul: return x * y;
    case AOp::Div: return integer ? std::trunc(x / y) : x / y;
    case AOp::Mod: return vams_gm_fmod(x, y);
    case AOp::Pow: return vams_gm_pow(x, y);
    case AOp::CmpLt: return x < y;
    case AOp::CmpLe: return x <= y;
    case AOp::CmpGt: return x > y;
    case AOp::CmpGe: return x >= y;
    case AOp::CmpEq: return x == y;
    case AOp::CmpNe: return x != y;
    case AOp::LogAnd: return x != 0.0 && y != 0.0;
    case AOp::LogOr: return x != 0.0 || y != 0.0;
    case AOp::BitAnd: return static_cast<double>(bitsOperand(x) & bitsOperand(y));
    case AOp::BitOr: return static_cast<double>(bitsOperand(x) | bitsOperand(y));
    case AOp::BitXor: return static_cast<double>(bitsOperand(x) ^ bitsOperand(y));
    default: ice("evalArith: this op has no arithmetic value (add a case for a new arithmetic op)");
  }
}

}  // namespace vams
