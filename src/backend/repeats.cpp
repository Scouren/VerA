// Words in which one value stands in several places, and LLVM's InstCombine.
//
//   ((w << 20) ^ w) >> 27   with  w = {b, b, b, b}
//
// InstCombine of LLVM 22 and 23 does not come back from this. What it can do with an `or` hangs on which of its bits somebody asks for; on the
// way it asks of an `or` of two parts whether that is another such `or` rotated (convertOrOfShiftsToFunnelShift), and the question clears the flag
// `disjoint` of the other one, whatever the answer is used for. The next visit of that one sets the flag again, so who reads it is visited once
// more, and asks.
//
// It takes a word that is combined with itself shifted, and in it one value, extended from a narrower one, in two places. With a `freeze` before
// each side of that operation nothing changes but that LLVM does not look through it. However the source puts the word together, it is there after
// the first passes: a concatenation, shifts and `|`, bytes written in a loop.
#include <algorithm>
#include <unordered_map>
#include <vector>

#include "bit_values.h"
#include "llvm_unit.h"

namespace vams::be {
namespace {

using bits::is;

struct Piece {
  LLVMValueRef value;  // a zext
  int low, width;      // where its bits lie
  bool operator==(const Piece&) const = default;
};
using Word = std::vector<Piece>;  // side by side; empty: anything else

bool isLogic(LLVMValueRef v) {
  return is(v, LLVMAnd) || is(v, LLVMOr) || is(v, LLVMXor);
}
LLVMTypeRef elementOf(LLVMTypeRef t) {
  return LLVMGetTypeKind(t) == LLVMVectorTypeKind ? LLVMGetElementType(t) : t;
}
// The constant that `v` is, in each lane if it is a vector.
bool constantOf(LLVMValueRef v, uint64_t& c) {
  if (!LLVMIsConstant(v)) return false;
  if (LLVMGetTypeKind(LLVMTypeOf(v)) == LLVMVectorTypeKind) v = LLVMGetAggregateElement(v, 0);
  return v && bits::constant(v, c);
}
bool overlap(const Word& a, const Word& b) {
  return std::ranges::any_of(a, [&](const Piece& p) {
    return std::ranges::any_of(b, [&](const Piece& q) { return p.low < q.low + q.width && q.low < p.low + p.width; });
  });
}
// Some value stands in both, and twice in one. (A piece that was shifted out is no longer there.)
bool repeatTheSame(const Word& a, const Word& b) {
  auto times = [](const Word& w, LLVMValueRef v) {
    return std::ranges::count(w, v, &Piece::value);
  };
  return std::ranges::any_of(
      a, [&](const Piece& p) { return times(b, p.value) && times(a, p.value) + times(b, p.value) > 2; });
}

class Repeats {
 public:
  explicit Repeats(LLVMModuleRef mod) : b_(LLVMCreateBuilderInContext(LLVMGetModuleContext(mod))) {}
  ~Repeats() { LLVMDisposeBuilder(b_); }
  Repeats(const Repeats&) = delete;
  size_t frozen = 0;

  void run(LLVMValueRef function) {
    words_.clear();
    for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(function); block; block = LLVMGetNextBasicBlock(block))
      for (LLVMValueRef v = LLVMGetFirstInstruction(block); v; v = LLVMGetNextInstruction(v))
        if (Word w = wordOf(v); !w.empty()) words_.emplace(v, std::move(w));
  }

 private:
  Word of(LLVMValueRef v, unsigned operand) const {
    const auto it = words_.find(LLVMGetOperand(v, operand));
    return it == words_.end() ? Word{} : it->second;
  }
  Word wordOf(LLVMValueRef v) {
    const LLVMOpcode op = LLVMGetInstructionOpcode(v);
    uint64_t c = 0;
    switch (op) {
      case LLVMZExt: {
        const int from = static_cast<int>(LLVMGetIntTypeWidth(elementOf(LLVMTypeOf(LLVMGetOperand(v, 0)))));
        Word w = of(v, 0);
        return w.empty() && from >= 8 ? Word{{v, 0, from}} : w;
      }
      case LLVMTrunc: return inside(of(v, 0), v);
      case LLVMShl:
      case LLVMLShr: {
        if (!constantOf(LLVMGetOperand(v, 1), c)) return {};
        Word w = of(v, 0);
        for (Piece& p : w) p.low += (op == LLVMShl ? 1 : -1) * static_cast<int>(std::min<uint64_t>(c, 1u << 20));
        return inside(std::move(w), v);
      }
      case LLVMAnd: {
        if (!constantOf(LLVMGetOperand(v, 1), c)) return {};
        Word w = of(v, 0);
        std::erase_if(w, [&](const Piece& p) {  // (a constant has 64 bits at the most)
          return p.low >= 0 && p.low + p.width <= 64 && !(c >> p.low & ones(static_cast<unsigned>(p.width)));
        });
        return w;
      }
      case LLVMOr:
      case LLVMXor:
      case LLVMAdd: return both(v);
      default: return {};
    }
  }
  static uint64_t ones(unsigned n) { return n >= 64 ? ~uint64_t(0) : (uint64_t(1) << n) - 1; }
  static Word inside(Word w, LLVMValueRef v) {
    const int width = static_cast<int>(LLVMGetIntTypeWidth(elementOf(LLVMTypeOf(v))));
    std::erase_if(w, [&](const Piece& p) { return p.low >= width || p.low + p.width <= 0; });
    return w;
  }
  Word both(LLVMValueRef v) {
    constexpr size_t kMost = 32;  // pieces that are remembered
    Word a = of(v, 0);
    const Word b = of(v, 1);
    if (!overlap(a, b)) {
      for (const Piece& p : b)
        if (a.size() < kMost) a.push_back(p);
      return a;
    }
    if (repeatTheSame(a, b)) {
      LLVMPositionBuilderBefore(b_, v);
      for (unsigned i : {0u, 1u}) LLVMSetOperand(v, i, LLVMBuildFreeze(b_, LLVMGetOperand(v, i), ""));
      ++frozen;
    }
    return {};
  }

  LLVMBuilderRef b_;
  std::unordered_map<LLVMValueRef, Word> words_;
};

}  // namespace

size_t freezeDeepBits(LLVMModuleRef mod) {
  constexpr unsigned kLevels = 3, kReaders = 3;
  LLVMBuilderRef b = LLVMCreateBuilderInContext(LLVMGetModuleContext(mod));
  size_t frozen = 0;
  std::unordered_map<LLVMValueRef, unsigned> levels;  // of such logic below and with it
  for (LLVMValueRef f = LLVMGetFirstFunction(mod); f; f = LLVMGetNextFunction(f)) {
    levels.clear();
    for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(f); block; block = LLVMGetNextBasicBlock(block))
      for (LLVMValueRef v = LLVMGetFirstInstruction(block); v; v = LLVMGetNextInstruction(v)) {
        if (!isLogic(v) || is(v, LLVMXor) || LLVMGetIntTypeWidth(elementOf(LLVMTypeOf(v))) != 1) continue;
        unsigned most = 0;
        for (unsigned i : {0u, 1u})
          if (const auto it = levels.find(LLVMGetOperand(v, i)); it != levels.end()) most = std::max(most, it->second);
        levels[v] = most + 1;
        if (most + 1 < kLevels) continue;
        unsigned readers = 0;
        for (LLVMUseRef u = LLVMGetFirstUse(v); u; u = LLVMGetNextUse(u)) readers += isLogic(LLVMGetUser(u));
        if (readers < kReaders) continue;
        LLVMPositionBuilderBefore(b, LLVMGetNextInstruction(v));
        LLVMValueRef still = LLVMBuildFreeze(b, v, "");
        LLVMReplaceAllUsesWith(v, still);
        LLVMSetOperand(still, 0, v);
        ++frozen;
      }
  }
  LLVMDisposeBuilder(b);
  return frozen;
}

size_t freezeRepeats(LLVMModuleRef mod) {
  Repeats r(mod);
  for (LLVMValueRef f = LLVMGetFirstFunction(mod); f; f = LLVMGetNextFunction(f)) r.run(f);
  return r.frozen;
}

}  // namespace vams::be
