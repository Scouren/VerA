#include "parity.h"

#include <bit>
#include <vector>

namespace vams::be {
namespace {

// Fewer bits than this of one word stay as they are: the mask, the count and the last bit cost about as much.
constexpr size_t kWorthwhile = 5;

bool is(LLVMValueRef v, LLVMOpcode op) {
  return LLVMIsAInstruction(v) && LLVMGetInstructionOpcode(v) == op;
}

bool isFlag(LLVMValueRef v) {
  LLVMTypeRef t = LLVMTypeOf(v);
  return LLVMGetTypeKind(t) == LLVMIntegerTypeKind && LLVMGetIntTypeWidth(t) == 1;
}

bool usedOnce(LLVMValueRef v) {
  LLVMUseRef u = LLVMGetFirstUse(v);
  return u && !LLVMGetNextUse(u);
}

// The width of a word of at most 64 bits, or 0.
unsigned wordWidth(LLVMValueRef v) {
  LLVMTypeRef t = LLVMTypeOf(v);
  if (LLVMGetTypeKind(t) != LLVMIntegerTypeKind) return 0;
  const unsigned w = LLVMGetIntTypeWidth(t);
  return w <= 64 ? w : 0;
}

bool constant(LLVMValueRef v, uint64_t& c) {
  if (!LLVMIsAConstantInt(v) || !wordWidth(v)) return false;
  c = LLVMConstIntGetZExtValue(v);
  return true;
}

// A flag that is one bit of a word, or its opposite.
struct BitTest {
  LLVMValueRef word = nullptr;  // null: it is something else
  uint64_t mask = 0;
  bool inverted = false;
};

BitTest bitTest(LLVMValueRef v) {
  uint64_t c = 0;
  if (is(v, LLVMTrunc)) {
    LLVMValueRef x = LLVMGetOperand(v, 0);
    const unsigned w = wordWidth(x);
    if (!w) return {};
    if (is(x, LLVMLShr) && constant(LLVMGetOperand(x, 1), c) && c < w) return {LLVMGetOperand(x, 0), 1ull << c, false};
    return {x, 1, false};
  }
  if (!is(v, LLVMICmp)) return {};
  LLVMValueRef x = LLVMGetOperand(v, 0);
  const unsigned w = wordWidth(x);
  if (!w || !constant(LLVMGetOperand(v, 1), c)) return {};
  const LLVMIntPredicate p = LLVMGetICmpPredicate(v);
  const uint64_t top = 1ull << (w - 1), all = top | (top - 1);
  if (p == LLVMIntSLT && c == 0) return {x, top, false};
  if (p == LLVMIntSGT && (c & all) == all) return {x, top, true};
  uint64_t mask = 0;
  if ((p != LLVMIntEQ && p != LLVMIntNE) || !is(x, LLVMAnd) || !constant(LLVMGetOperand(x, 1), mask) ||
      !std::has_single_bit(mask) || (c != 0 && c != mask))
    return {};
  return {LLVMGetOperand(x, 0), mask, (p == LLVMIntEQ) == (c == 0)};
}

// The bits of one word in a tree.
struct Word {
  LLVMValueRef word;
  uint64_t mask;  // those that count: a bit taken twice is gone
  size_t bits;    // tests in the tree
};

struct Tree {
  std::vector<Word> words;
  std::vector<std::pair<LLVMValueRef, size_t>> leaves;  // and the place of its word, or kNone
  bool inverted = false;                                // of the constants in it
};
constexpr size_t kNone = ~size_t{0};

// The operands of `root` through exclusive ors that nobody else reads, in its own block: what is computed before a loop stays there.
Tree treeOf(LLVMValueRef root) {
  Tree t;
  LLVMBasicBlockRef block = LLVMGetInstructionParent(root);
  std::vector<LLVMValueRef> todo{root};
  while (!todo.empty()) {
    LLVMValueRef v = todo.back();
    todo.pop_back();
    if (v == root || (is(v, LLVMXor) && usedOnce(v) && LLVMGetInstructionParent(v) == block)) {
      todo.push_back(LLVMGetOperand(v, 1));
      todo.push_back(LLVMGetOperand(v, 0));
      continue;
    }
    if (uint64_t c = 0; constant(v, c)) {
      t.inverted ^= (c & 1) != 0;
      continue;
    }
    const BitTest b = bitTest(v);
    size_t at = kNone;
    if (b.word) {
      for (at = 0; at < t.words.size() && t.words[at].word != b.word; ++at) {
      }
      if (at == t.words.size() && at < 16)
        t.words.push_back({b.word, 0, 0});  // (a tree of many words: no search without end)
      if (at == t.words.size()) at = kNone;
    }
    if (at != kNone) t.words[at].mask ^= b.mask, ++t.words[at].bits;
    t.leaves.emplace_back(v, at);
  }
  return t;
}

// Removes what `v`, which nobody reads, alone was computed for.
void eraseUnread(LLVMValueRef v) {
  std::vector<LLVMValueRef> todo{v};
  while (!todo.empty()) {
    v = todo.back();
    todo.pop_back();
    LLVMValueRef a = LLVMGetOperand(v, 0), b = LLVMGetNumOperands(v) > 1 ? LLVMGetOperand(v, 1) : nullptr;
    LLVMInstructionEraseFromParent(v);
    for (LLVMValueRef x : {a, b == a ? nullptr : b})
      if (x && !LLVMGetFirstUse(x) &&
          (is(x, LLVMXor) || is(x, LLVMICmp) || is(x, LLVMTrunc) || is(x, LLVMLShr) || is(x, LLVMAnd)))
        todo.push_back(x);
  }
}

LLVMValueRef parity(LLVMModuleRef mod, LLVMBuilderRef b, const Word& w) {
  LLVMTypeRef t = LLVMTypeOf(w.word);
  LLVMValueRef count = LLVMGetIntrinsicDeclaration(mod, LLVMLookupIntrinsicID("llvm.ctpop", 10), &t, 1);
  LLVMValueRef bits = LLVMBuildAnd(b, w.word, LLVMConstInt(t, w.mask, 0), "");
  return LLVMBuildTrunc(b, LLVMBuildCall2(b, LLVMFunctionType(t, &t, 1, 0), count, &bits, 1, ""),
                        LLVMInt1TypeInContext(LLVMGetModuleContext(mod)), "");
}

// `root` anew, if a word gives it enough bits.
void rewrite(LLVMModuleRef mod, LLVMBuilderRef b, LLVMValueRef root) {
  const Tree t = treeOf(root);
  bool worthwhile = false;
  for (const Word& w : t.words) worthwhile |= w.bits >= kWorthwhile;
  if (!worthwhile) return;
  LLVMPositionBuilderBefore(b, root);
  LLVMValueRef r = nullptr;
  auto take = [&](LLVMValueRef v) {
    r = r ? LLVMBuildXor(b, r, v, "") : v;
  };
  for (const auto& [v, at] : t.leaves)
    if (at == kNone || t.words[at].bits < kWorthwhile) take(v);
  bool inverted = t.inverted;
  for (const auto& [v, at] : t.leaves)
    if (at != kNone && t.words[at].bits >= kWorthwhile) inverted ^= bitTest(v).inverted;
  for (const Word& w : t.words)
    if (w.bits >= kWorthwhile && w.mask) take(parity(mod, b, w));
  LLVMTypeRef flag = LLVMTypeOf(root);
  if (inverted || !r) take(LLVMConstInt(flag, inverted, 0));
  LLVMReplaceAllUsesWith(root, r);
  eraseUnread(root);
}

// The end of a tree: not an operand that `treeOf` goes through from its reader.
bool isRoot(LLVMValueRef v) {
  if (!is(v, LLVMXor) || !isFlag(v)) return false;
  LLVMUseRef u = LLVMGetFirstUse(v);
  if (!u) return false;
  LLVMValueRef by = LLVMGetUser(u);
  return LLVMGetNextUse(u) || !is(by, LLVMXor) || LLVMGetInstructionParent(by) != LLVMGetInstructionParent(v);
}

}  // namespace

bool hasParity(LLVMModuleRef mod) {
  size_t trees = 0, all = 0;
  for (LLVMValueRef f = LLVMGetFirstFunction(mod); f; f = LLVMGetNextFunction(f))
    for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(f); block; block = LLVMGetNextBasicBlock(block))
      for (LLVMValueRef v = LLVMGetFirstInstruction(block); v; v = LLVMGetNextInstruction(v), ++all)
        trees += is(v, LLVMXor) && isFlag(v) && !LLVMIsAConstant(LLVMGetOperand(v, 1));
  return trees >= 32 && trees * 64 >= all;
}

void foldParity(LLVMModuleRef mod) {
  LLVMBuilderRef b = LLVMCreateBuilderInContext(LLVMGetModuleContext(mod));
  for (LLVMValueRef f = LLVMGetFirstFunction(mod); f; f = LLVMGetNextFunction(f))
    for (LLVMBasicBlockRef block = LLVMGetFirstBasicBlock(f); block; block = LLVMGetNextBasicBlock(block))
      for (LLVMValueRef v = LLVMGetFirstInstruction(block), next; v; v = next) {
        next = LLVMGetNextInstruction(v);  // (what goes away with `v` comes before it)
        if (isRoot(v)) rewrite(mod, b, v);
      }
  LLVMDisposeBuilder(b);
}

}  // namespace vams::be
