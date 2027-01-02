// What src/backend/repeats.cpp keeps from LLVM's InstCombine: words that it does not come back from (freezeRepeats) and deep logic of single bits that
// it takes long for (freezeDeepBits). Counted, so that a failure is a number and no long run. tests/run/digital_repeated_parts.v compiles and
// runs such words.
#include <format>
#include <functional>
#include <string>
#include <vector>

#include "../src/backend/llvm_unit.h"
#include "helpers.h"

using namespace vams;

namespace {
struct Maker {  // i32 f(i8 a, i8 b, i8 c, i8 d, i32 old)
  be::Unit& x;
  LLVMValueRef fn;
  LLVMValueRef byte(unsigned i) { return LLVMBuildZExt(x.b, LLVMGetParam(fn, i), x.i32, ""); }
  LLVMValueRef up(LLVMValueRef v, unsigned by) { return by ? LLVMBuildShl(x.b, v, x.ci32(by), "") : v; }
  LLVMValueRef either(LLVMValueRef p, LLVMValueRef q) { return LLVMBuildOr(x.b, p, q, ""); }
  LLVMValueRef word(std::vector<LLVMValueRef> parts) {  // the lowest first
    LLVMValueRef w = parts[0];
    for (unsigned i = 1; i < parts.size(); ++i) w = either(w, up(parts[i], 8 * i));
    return w;
  }
  LLVMValueRef turned(LLVMValueRef w) { return LLVMBuildXor(x.b, up(w, 20), w, ""); }
};
struct Case {
  const char* what;
  size_t frozen;
  std::function<LLVMValueRef(Maker&)> make;
};
}  // namespace

TEST(words_with_one_byte_in_several_places_are_frozen_where_they_meet_themselves) {
  CodegenOptions options;
  auto target = resolveTarget(options);
  if (!target) return ut::fail(__FILE__, __LINE__, target.error());
  const std::vector<Case> cases{
      {"{a, a, a, a} turned", 1,
       [](Maker& m) {
         LLVMValueRef a = m.byte(0);
         return m.turned(m.word({a, a, a, a}));
       }},
      {"{a, b, b, a} turned", 1,
       [](Maker& m) {
         LLVMValueRef a = m.byte(0), b = m.byte(1);
         return m.turned(m.word({a, b, b, a}));
       }},
      {"bytes written into an older word, turned", 1,
       [](Maker& m) {
         LLVMValueRef a = m.byte(0), w = LLVMGetParam(m.fn, 4);
         for (unsigned i = 0; i < 4; ++i)
           w = m.either(LLVMBuildAnd(m.x.b, w, m.x.ci32(~(0xFFu << 8 * i)), ""), m.up(a, 8 * i));
         return m.turned(w);
       }},
      {"{a, a, a, a} by itself", 0,
       [](Maker& m) {
         LLVMValueRef a = m.byte(0);
         return LLVMBuildLShr(m.x.b, m.word({a, a, a, a}), m.x.ci32(5), "");
       }},
      {"{a, b, c, d} turned", 0,
       [](Maker& m) {
         return m.turned(m.word({m.byte(0), m.byte(1), m.byte(2), m.byte(3)}));
       }},
      {"a sign and a byte, turned", 0,
       [](Maker& m) {
         LLVMValueRef sign = LLVMBuildICmp(m.x.b, LLVMIntSLT, LLVMGetParam(m.fn, 0), LLVMConstNull(m.x.i8), "");
         return m.turned(m.either(m.up(LLVMBuildSExt(m.x.b, sign, m.x.i32, ""), 8), m.byte(0)));
       }},
      {"sums of bytes, turned", 0,
       [](Maker& m) {
         LLVMValueRef a = m.byte(0), b = m.byte(1);
         LLVMValueRef s = LLVMBuildXor(m.x.b, a, b, "");
         return m.turned(m.word({s, s, s, s}));
       }},
  };
  for (const Case& c : cases) {
    be::Unit x(options, *target);
    LLVMTypeRef params[] = {x.i8, x.i8, x.i8, x.i8, x.i32};
    Maker m{x, LLVMAddFunction(x.mod, "f", LLVMFunctionType(x.i32, params, 5, 0))};
    LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, m.fn, ""));
    LLVMBuildRet(x.b, c.make(m));
    const size_t frozen = be::freezeRepeats(x.mod);
    CHECK_EQ(be::invalidity(x.mod, c.what), std::string());
    if (frozen != c.frozen)
      ut::fail(__FILE__, __LINE__, std::format("{}: {} frozen, not {}", c.what, frozen, c.frozen));
  }
}

TEST(deep_logic_of_single_bits_is_frozen_where_much_logic_reads_it) {
  CodegenOptions options;
  auto target = resolveTarget(options);
  if (!target) return ut::fail(__FILE__, __LINE__, target.error());
  // A carry through 12 places, each read by the next one and by others, which are logic or stores (the last
  // one has no next); of bits, or of whole words.
  struct Case {
    unsigned width, logic, stores, frozen;
  };
  for (const auto& [width, logic, stores, frozen] : {Case{1, 2, 0, 3}, {1, 1, 0, 0}, {1, 0, 2, 0}, {8, 2, 0, 0}}) {
    be::Unit x(options, *target);
    LLVMTypeRef t = LLVMIntTypeInContext(x.c, width), params[] = {t, t, x.ptr};
    LLVMValueRef f = LLVMAddFunction(x.mod, "f", LLVMFunctionType(t, params, 3, 0));
    LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, f, ""));
    LLVMValueRef carry = LLVMGetParam(f, 0);
    for (unsigned k = 0; k < 12; ++k) {
      carry =
          k % 2 ? LLVMBuildAnd(x.b, carry, LLVMGetParam(f, 1), "") : LLVMBuildOr(x.b, carry, LLVMGetParam(f, 1), "");
      for (unsigned r = 0; r < logic; ++r)
        LLVMBuildStore(x.b, LLVMBuildXor(x.b, carry, LLVMGetParam(f, r), ""), LLVMGetParam(f, 2));
      for (unsigned r = 0; r < stores; ++r) LLVMBuildStore(x.b, carry, LLVMGetParam(f, 2));
    }
    LLVMBuildRet(x.b, carry);
    CHECK_EQ(be::freezeDeepBits(x.mod), size_t(frozen));
    CHECK_EQ(be::invalidity(x.mod, "frozen bits"), std::string());
  }
}
