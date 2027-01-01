#pragma once
// What the rewriters of digital kernels ask of LLVM's values of at most 64 bits (bits.cpp, bit_tables.cpp).
#include <algorithm>
#include <bit>
#include <cstdint>
#include <string_view>

#include "vams/backend/llvm_c.h"

namespace vams::be::bits {

inline bool is(LLVMValueRef v, LLVMOpcode op) {
  return LLVMIsAInstruction(v) && LLVMGetInstructionOpcode(v) == op;
}

// The operations that this file looks into: without effect.
inline bool movesBits(LLVMValueRef v) {
  if (!LLVMIsAInstruction(v)) return false;
  switch (LLVMGetInstructionOpcode(v)) {
    case LLVMAnd:
    case LLVMOr:
    case LLVMXor:
    case LLVMShl:
    case LLVMLShr:
    case LLVMAShr:
    case LLVMZExt:
    case LLVMSExt:
    case LLVMTrunc:
    case LLVMSelect:
    case LLVMICmp: return true;
    default: return false;
  }
}

inline bool calls(LLVMValueRef v, std::string_view name) {
  size_t n = 0;
  const char* s = LLVMGetValueName2(LLVMGetCalledValue(v), &n);
  return std::string_view(s, n).starts_with(name);
}

// The width of an integer of at most 64 bits, or 0.
inline unsigned widthOf(LLVMValueRef v) {
  LLVMTypeRef t = LLVMTypeOf(v);
  if (LLVMGetTypeKind(t) != LLVMIntegerTypeKind) return 0;
  const unsigned w = LLVMGetIntTypeWidth(t);
  return w <= 64 ? w : 0;
}

inline uint64_t ones(unsigned n) {
  return n >= 64 ? ~0ull : (1ull << n) - 1;
}

inline bool constant(LLVMValueRef v, uint64_t& c) {
  if (!LLVMIsAConstantInt(v) || !widthOf(v)) return false;
  c = LLVMConstIntGetZExtValue(v) & ones(widthOf(v));
  return true;
}

// The bits of `v` that can be 1.
inline uint64_t possible(LLVMValueRef v, int depth = 0) {
  const uint64_t all = ones(widthOf(v));
  uint64_t c = 0;
  if (constant(v, c)) return c;
  if (!LLVMIsAInstruction(v) || depth > 6) return all;
  auto of = [&](unsigned i) {
    return possible(LLVMGetOperand(v, i), depth + 1);
  };
  switch (LLVMGetInstructionOpcode(v)) {
    case LLVMAnd: return of(0) & of(1);
    case LLVMOr:
    case LLVMXor: return of(0) | of(1);
    case LLVMFreeze: return of(0);
    case LLVMZExt: return widthOf(LLVMGetOperand(v, 0)) ? of(0) : all;
    case LLVMTrunc: return widthOf(LLVMGetOperand(v, 0)) ? of(0) & all : all;
    case LLVMSelect: return of(1) | of(2);
    case LLVMLShr: return constant(LLVMGetOperand(v, 1), c) && c < 64 ? of(0) >> c : all;
    case LLVMShl: return constant(LLVMGetOperand(v, 1), c) && c < 64 ? of(0) << c & all : all;
    case LLVMLoad: {  // !range [0, c)
      LLVMValueRef range = LLVMGetMetadata(v, LLVMGetMDKindIDInContext(LLVMGetTypeContext(LLVMTypeOf(v)), "range", 5));
      LLVMValueRef bounds[2] = {};
      if (!range || LLVMGetMDNodeNumOperands(range) != 2) return all;
      LLVMGetMDNodeOperands(range, bounds);
      if (!constant(bounds[0], c) || c != 0 || !constant(bounds[1], c) || c == 0) return all;
      return ones(static_cast<unsigned>(std::bit_width(c - 1)));
    }
    default: return all;
  }
}

// Whether `v` could be poison, such as a shift by too much whose result a selection passes over: that must not come into an `or`.
inline bool mayBePoison(LLVMValueRef v, int depth = 0) {
  uint64_t c = 0;
  if (LLVMIsAArgument(v) || constant(v, c)) return false;
  if (!LLVMIsAInstruction(v) || depth > 6) return true;
  switch (LLVMGetInstructionOpcode(v)) {
    case LLVMLoad: return false;
    case LLVMShl:
    case LLVMLShr:
    case LLVMAShr:
      return !constant(LLVMGetOperand(v, 1), c) || c >= std::max(widthOf(v), 1u) ||
             mayBePoison(LLVMGetOperand(v, 0), depth + 1);
    case LLVMAnd:
    case LLVMOr:
    case LLVMXor:
    case LLVMZExt:
    case LLVMSExt:
    case LLVMTrunc:
    case LLVMICmp:
    case LLVMSelect:
    case LLVMAdd:
    case LLVMSub:
    case LLVMMul:
      for (int i = 0; i < LLVMGetNumOperands(v); ++i)
        if (mayBePoison(LLVMGetOperand(v, static_cast<unsigned>(i)), depth + 1)) return true;
      return false;
    default: return true;
  }
}

}  // namespace vams::be::bits
