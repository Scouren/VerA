// Functions cut into parts, so that LLVM's work on them stays linear in their size.
//
// A module flattened from a hierarchy of hundreds of instances becomes one kernel of tens
// of thousands of instructions, mostly in one basic block. LLVM's machine-code generation
// (instruction selection's DAG combines, the machine scheduler, the register allocator) and
// some of its optimisations (the SLP vectoriser) grow faster than the size of a function,
// so such a kernel took most of a minute (docs/notes/backend-perf.md). Here every function
// over `limit` instructions has its long blocks cut into straight runs of about `chunk`
// instructions; each run moves into a function of its own (`<f>.part<k>`, internal,
// noinline) that the block calls in its place.
//
// Values that cross a cut live in a frame (one alloca of the original function, passed to
// every part): each such value has a slot of its own for the whole function, written once
// where it is computed (by the part that computes it, or by the function before the call of
// the first part that reads it) and read where it is used (by a later part, or by the
// function after the call, for its own uses). A slot is written only by its value's
// definition, so the slot holds what the SSA value would: the order of evaluation and the
// result are unchanged, and the cut works the same at any optimisation level.
//
// Not moved: phis, allocas (they stay in the entry block), the terminator. A part never
// spans two blocks.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <string_view>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "llvm_unit.h"

namespace vams::be {
namespace {

constexpr uint64_t kStackFrame = 64 * 1024;  // a larger frame comes from the heap

struct Splitter {
  Splitter(Unit& u, LLVMTargetDataRef t) : x(u), td(t) {}
  Unit& x;
  LLVMTargetDataRef td;
  LLVMValueRef F = nullptr;
  std::string name;
  // The frame: one slot per value that crosses a cut.
  std::unordered_map<LLVMValueRef, uint64_t> slotOf;
  uint64_t frameSize = 0;
  LLVMValueRef frame = nullptr;  // the alloca (its size is set at the end)
  unsigned parts = 0;
  bool noVectoriser = false;  // F is kept from the SLP vectoriser (kernel/kernels.cpp finishKernel)

  uint64_t slot(LLVMValueRef v) {
    auto it = slotOf.find(v);
    if (it != slotOf.end()) return it->second;
    LLVMTypeRef ty = LLVMTypeOf(v);
    uint64_t align = std::max<uint64_t>(LLVMABIAlignmentOfType(td, ty), 1);
    uint64_t at = (frameSize + align - 1) / align * align;
    frameSize = at + LLVMABISizeOfType(td, ty);
    slotOf.emplace(v, at);
    return at;
  }
  LLVMValueRef slotPtr(LLVMBuilderRef b, LLVMValueRef base, uint64_t at) {
    LLVMValueRef index = x.ci64(at);
    return LLVMBuildGEP2(b, x.i8, base, &index, 1, "");
  }

  // Moves the instructions run[0..n) of one block into a new part.
  void cut(const std::vector<LLVMValueRef>& run, std::unordered_set<LLVMValueRef>& storedHere) {
    std::unordered_set<LLVMValueRef> inRun(run.begin(), run.end());
    // Values the run reads that it does not compute, in first-use order.
    std::vector<LLVMValueRef> ins;
    std::unordered_set<LLVMValueRef> seenIn;
    for (LLVMValueRef inst : run) {
      int n = LLVMGetNumOperands(inst);
      for (int k = 0; k < n; ++k) {
        LLVMValueRef v = LLVMGetOperand(inst, static_cast<unsigned>(k));
        if (!v || inRun.count(v)) continue;
        if (!LLVMIsAInstruction(v) && !LLVMIsAArgument(v)) continue;
        if (seenIn.insert(v).second) ins.push_back(v);
      }
    }
    // Values the run computes that something outside it reads.
    std::vector<LLVMValueRef> outs;
    for (LLVMValueRef inst : run) {
      if (LLVMTypeOf(inst) == x.voidTy) continue;
      for (LLVMUseRef u = LLVMGetFirstUse(inst); u; u = LLVMGetNextUse(u))
        if (!inRun.count(LLVMGetUser(u))) {
          outs.push_back(inst);
          break;
        }
    }
    LLVMValueRef first = run.front(), after = LLVMGetNextInstruction(run.back());
    LLVMBuilderRef b = x.b;
    // In F: the inputs that are F's own values go to their slots (once per block); a value a
    // part computed is in its slot already (F's copy of it, `back`, stands for it).
    LLVMPositionBuilderBefore(b, first);
    std::unordered_map<LLVMValueRef, uint64_t> inSlot;
    for (LLVMValueRef v : ins) {
      auto bk = backOf.find(v);
      LLVMValueRef src = bk != backOf.end() ? bk->second : v;
      if (!partValues.count(src) && !storedHere.count(src)) {
        LLVMBuildStore(b, src, slotPtr(b, frame, slot(src)));
        storedHere.insert(src);
      }
      inSlot[v] = slotOf.at(src);
    }
    LLVMTypeRef params[] = {x.ptr};
    LLVMTypeRef fnTy = LLVMFunctionType(x.voidTy, params, 1, 0);
    LLVMValueRef G = LLVMAddFunction(x.mod, std::format("{}.part{}", name, parts++).c_str(), fnTy);
    x.parts.insert(G);
    LLVMSetLinkage(G, LLVMInternalLinkage);
    x.attr(G, LLVMAttributeFunctionIndex, "nounwind");
    x.attr(G, LLVMAttributeFunctionIndex, "noinline");
    x.attr(G, 1, "noalias");
    if (noVectoriser) x.attr(G, LLVMAttributeFunctionIndex, kNoVectoriser);
    LLVMValueRef args[] = {frame};
    LLVMBuildCall2(b, fnTy, G, args, 1, "");
    // F's own uses of the run's results: read back after the call.
    LLVMPositionBuilderBefore(b, after);
    for (LLVMValueRef v : outs) {
      std::vector<std::pair<LLVMValueRef, unsigned>> uses;  // (user, operand) outside the run, in F
      std::vector<LLVMValueRef> users;
      for (LLVMUseRef u = LLVMGetFirstUse(v); u; u = LLVMGetNextUse(u)) users.push_back(LLVMGetUser(u));
      for (LLVMValueRef user : users) {
        if (inRun.count(user)) continue;
        int n = LLVMGetNumOperands(user);
        for (int k = 0; k < n; ++k)
          if (LLVMGetOperand(user, static_cast<unsigned>(k)) == v) uses.emplace_back(user, static_cast<unsigned>(k));
      }
      slot(v);
      partValues.insert(v);
      if (uses.empty()) continue;
      LLVMValueRef back = LLVMBuildLoad2(b, LLVMTypeOf(v), slotPtr(b, frame, slotOf[v]), "");
      backOf[back] = v;
      for (auto& [user, k] : uses) LLVMSetOperand(user, k, back);
    }
    // The part: its inputs from their slots, the run, its outputs to their slots.
    LLVMBuilderRef gb = LLVMCreateBuilderInContext(x.c);
    LLVMPositionBuilderAtEnd(gb, LLVMAppendBasicBlockInContext(x.c, G, "entry"));
    LLVMValueRef base = LLVMGetParam(G, 0);
    std::unordered_map<LLVMValueRef, LLVMValueRef> local;
    for (LLVMValueRef v : ins) local[v] = LLVMBuildLoad2(gb, LLVMTypeOf(v), slotPtr(gb, base, inSlot.at(v)), "");
    for (LLVMValueRef inst : run) {
      LLVMInstructionRemoveFromParent(inst);
      LLVMInsertIntoBuilder(gb, inst);
      int n = LLVMGetNumOperands(inst);
      for (int k = 0; k < n; ++k) {
        LLVMValueRef v = LLVMGetOperand(inst, static_cast<unsigned>(k));
        auto it = v ? local.find(v) : local.end();
        if (it != local.end()) LLVMSetOperand(inst, static_cast<unsigned>(k), it->second);
      }
    }
    for (LLVMValueRef v : outs) LLVMBuildStore(gb, v, slotPtr(gb, base, slotOf.at(v)));
    LLVMBuildRetVoid(gb);
    LLVMDisposeBuilder(gb);
  }
  std::unordered_set<LLVMValueRef> partValues;            // values computed in a part (their slot is written there)
  std::unordered_map<LLVMValueRef, LLVMValueRef> backOf;  // F's load of such a value -> the value

  void run(size_t chunk) {
    noVectoriser = LLVMGetEnumAttributeAtIndex(
        F, LLVMAttributeFunctionIndex, LLVMGetEnumAttributeKindForName(kNoVectoriser.data(), kNoVectoriser.size()));
    // The frame: a byte array in the entry block, sized once every slot is known.
    LLVMBasicBlockRef entry = LLVMGetEntryBasicBlock(F);
    LLVMBuilderRef eb = LLVMCreateBuilderInContext(x.c);
    LLVMPositionBuilderBefore(eb, LLVMGetFirstInstruction(entry));
    LLVMValueRef placeholder = LLVMBuildAlloca(eb, x.i8, "frame.placeholder");
    frame = placeholder;
    std::vector<LLVMBasicBlockRef> blocks;
    for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(F); bb; bb = LLVMGetNextBasicBlock(bb)) blocks.push_back(bb);
    for (LLVMBasicBlockRef bb : blocks) {
      std::vector<LLVMValueRef> seq;  // what may move: not a phi, an alloca or the terminator
      LLVMValueRef term = LLVMGetBasicBlockTerminator(bb);
      std::unordered_set<LLVMValueRef> storedHere;
      std::vector<std::vector<LLVMValueRef>> runs(1);
      for (LLVMValueRef i = LLVMGetFirstInstruction(bb); i; i = LLVMGetNextInstruction(i)) {
        if (i == term) break;
        if (i == placeholder || LLVMIsAPHINode(i) || LLVMIsAAllocaInst(i)) {  // a barrier
          if (!runs.back().empty()) runs.emplace_back();
          continue;
        }
        runs.back().push_back(i);
        if (runs.back().size() >= chunk) runs.emplace_back();
      }
      for (auto& r : runs)
        if (r.size() >= chunk / 4 && r.size() >= 64) cut(r, storedHere);
    }
    // The frame's real size: on the stack, or (a large one: thousands of vector values of
    // a flattened batch kernel) from the heap, freed at every return.
    LLVMPositionBuilderBefore(eb, placeholder);
    LLVMValueRef real;
    uint64_t bytes = (std::max<uint64_t>(frameSize, 1) + 63) / 64 * 64;
    if (bytes <= kStackFrame) {
      real = LLVMBuildAlloca(eb, LLVMArrayType2(x.i8, bytes), "frame");
      LLVMSetAlignment(real, 64);
    } else {
      LLVMTypeRef allocParams[] = {x.i64, x.i64}, freeParams[] = {x.ptr};
      LLVMTypeRef allocTy = LLVMFunctionType(x.ptr, allocParams, 2, 0),
                  freeTy = LLVMFunctionType(x.voidTy, freeParams, 1, 0);
      LLVMValueRef allocFn = LLVMGetNamedFunction(x.mod, "aligned_alloc"), freeFn = LLVMGetNamedFunction(x.mod, "free");
      if (!allocFn) allocFn = LLVMAddFunction(x.mod, "aligned_alloc", allocTy);
      if (!freeFn) freeFn = LLVMAddFunction(x.mod, "free", freeTy);
      LLVMValueRef args[] = {x.ci64(64), x.ci64(bytes)};
      real = LLVMBuildCall2(eb, allocTy, allocFn, args, 2, "frame");
      for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(F); bb; bb = LLVMGetNextBasicBlock(bb)) {
        LLVMValueRef term = LLVMGetBasicBlockTerminator(bb);
        if (!term || !LLVMIsAReturnInst(term)) continue;
        LLVMPositionBuilderBefore(eb, term);
        LLVMValueRef freeArgs[] = {real};
        LLVMBuildCall2(eb, freeTy, freeFn, freeArgs, 1, "");
      }
    }
    LLVMReplaceAllUsesWith(placeholder, real);
    LLVMInstructionEraseFromParent(placeholder);
    LLVMDisposeBuilder(eb);
  }
};

}  // namespace

static bool marked(LLVMValueRef f, std::string_view with) {
  return LLVMGetStringAttributeAtIndex(f, LLVMAttributeFunctionIndex, with.data(),
                                       static_cast<unsigned>(with.size())) != nullptr;
}
bool wholeFunction(LLVMValueRef f) {
  return marked(f, kWholeFunction);
}
bool coldFunction(LLVMValueRef f) {
  return marked(f, kColdFunction);
}

static constexpr size_t kChunk = 128, kSetupLimit = 3000, kSetupChunk = 1000;

size_t splitLargeFunctions(Unit& x, LLVMTargetDataRef td) {
  std::vector<LLVMValueRef> big;
  for (LLVMValueRef f = LLVMGetFirstFunction(x.mod); f; f = LLVMGetNextFunction(f))
    if (LLVMGetFirstBasicBlock(f) && !wholeFunction(f) &&
        instructionCount(f) > (marked(f, kSetupFunction)       ? kSetupLimit
                               : marked(f, kCycleFunction)     ? kCycleLimit
                               : marked(f, kSlowCycleFunction) ? kSlowCycleLimit
                                                               : kSplitLimit))
      big.push_back(f);
  size_t parts = 0;
  for (LLVMValueRef f : big) {
    Splitter s(x, td);
    s.F = f;
    size_t len = 0;
    const char* n = LLVMGetValueName2(f, &len);
    s.name = std::string(n ? n : "", len);
    s.run(marked(f, kSetupFunction)                                    ? kSetupChunk
          : marked(f, kCycleFunction) || marked(f, kSlowCycleFunction) ? kCycleChunk
                                                                       : kChunk);
    parts += s.parts;
  }
  return parts;
}

}  // namespace vams::be
