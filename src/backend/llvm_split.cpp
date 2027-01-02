// Functions cut into parts, so that LLVM's work on them stays linear in their size.
//
// A module flattened from a hierarchy of hundreds of instances becomes one kernel of tens
// of thousands of instructions, mostly in one basic block. LLVM's machine-code generation
// (instruction selection's DAG combines, the machine scheduler, the register allocator) and
// some of its optimisations (the SLP vectoriser) grow faster than the size of a function,
// so such a kernel took most of a minute (docs/backend.md). Here every function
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
// Not moved: phis, allocas (they stay in the entry block), the terminator, and addresses at a
// fixed distance from an argument, which a part computes itself. A part never spans two blocks.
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
  bool coldSetup = false;     // F is a set-up and cold: so are its parts (those of a digital kernel are its hot code)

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

  // Values the run reads that it does not compute, in first-use order.
  static std::vector<LLVMValueRef> inputsOf(const std::vector<LLVMValueRef>& run,
                                            const std::unordered_set<LLVMValueRef>& inRun) {
    std::vector<LLVMValueRef> ins;
    std::unordered_set<LLVMValueRef> seen;
    for (LLVMValueRef inst : run)
      for (int k = 0, n = LLVMGetNumOperands(inst); k < n; ++k) {
        LLVMValueRef v = LLVMGetOperand(inst, static_cast<unsigned>(k));
        if (!v || inRun.count(v) || (!LLVMIsAInstruction(v) && !LLVMIsAArgument(v))) continue;
        if (seen.insert(v).second) ins.push_back(v);
      }
    return ins;
  }
  // Values the run computes that something outside it reads.
  std::vector<LLVMValueRef> outputsOf(const std::vector<LLVMValueRef>& run,
                                      const std::unordered_set<LLVMValueRef>& inRun) const {
    std::vector<LLVMValueRef> outs;
    for (LLVMValueRef inst : run) {
      if (LLVMTypeOf(inst) == x.voidTy) continue;
      LLVMUseRef u = LLVMGetFirstUse(inst);
      while (u && inRun.count(LLVMGetUser(u))) u = LLVMGetNextUse(u);
      if (u) outs.push_back(inst);
    }
    return outs;
  }

  // At a fixed distance from an argument or a variable of F. A kernel has one for every variable of its state, all in its
  // first block: each part computes those that it reads, else they would all go through the frame.
  static bool fixedAddress(LLVMValueRef v) {
    if (!LLVMIsAGetElementPtrInst(v)) return false;
    LLVMValueRef base = LLVMGetOperand(v, 0);
    if (!LLVMIsAArgument(base) && !LLVMIsAAllocaInst(base)) return false;
    for (int k = 1, n = LLVMGetNumOperands(v); k < n; ++k)
      if (!LLVMIsAConstantInt(LLVMGetOperand(v, static_cast<unsigned>(k)))) return false;
    return true;
  }
  // The fixed addresses that the run reads, again in front of it, to move along.
  void addressesAgain(std::vector<LLVMValueRef>& run) {
    std::unordered_map<LLVMValueRef, LLVMValueRef> again;
    std::vector<LLVMValueRef> copies;
    LLVMPositionBuilderBefore(x.b, run.front());
    for (LLVMValueRef inst : run)
      for (int k = 0, n = LLVMGetNumOperands(inst); k < n; ++k) {
        LLVMValueRef v = LLVMGetOperand(inst, static_cast<unsigned>(k));
        if (!v || !fixedAddress(v)) continue;
        LLVMValueRef& copy = again[v];
        if (!copy) {
          copy = LLVMInstructionClone(v);
          LLVMInsertIntoBuilder(x.b, copy);
          copies.push_back(copy);
        }
        LLVMSetOperand(inst, static_cast<unsigned>(k), copy);
      }
    run.insert(run.begin(), copies.begin(), copies.end());
  }

  // Moves the instructions run[0..n) of one block into a new part.
  void cut(std::vector<LLVMValueRef> run, std::unordered_set<LLVMValueRef>& storedHere) {
    addressesAgain(run);
    const std::unordered_set<LLVMValueRef> inRun(run.begin(), run.end());
    const std::vector<LLVMValueRef> ins = inputsOf(run, inRun), outs = outputsOf(run, inRun);
    LLVMValueRef after = LLVMGetNextInstruction(run.back());
    LLVMPositionBuilderBefore(x.b, run.front());
    storeInputs(ins, storedHere);
    LLVMValueRef part = callPart();
    LLVMPositionBuilderBefore(x.b, after);
    readBack(outs, inRun);
    fillPart(part, run, ins, outs);
  }
  // In F: the inputs that are F's own values go to their slots (once per block); a value a
  // part computed is in its slot already (F's copy of it, `back`, stands for it).
  LLVMValueRef sourceOf(LLVMValueRef v) const {
    auto back = backOf.find(v);
    return back != backOf.end() ? back->second : v;
  }
  void storeInputs(const std::vector<LLVMValueRef>& ins, std::unordered_set<LLVMValueRef>& storedHere) {
    for (LLVMValueRef v : ins)
      if (LLVMValueRef src = sourceOf(v); !partValues.count(src) && storedHere.insert(src).second)
        LLVMBuildStore(x.b, src, slotPtr(x.b, frame, slot(src)));
  }
  LLVMValueRef callPart() {
    LLVMTypeRef params[] = {x.ptr};
    LLVMTypeRef type = LLVMFunctionType(x.voidTy, params, 1, 0);
    LLVMValueRef part = LLVMAddFunction(x.mod, std::format("{}.part{}", name, parts++).c_str(), type);
    x.parts.insert(part);
    LLVMSetLinkage(part, LLVMInternalLinkage);
    x.attr(part, LLVMAttributeFunctionIndex, "nounwind");
    x.attr(part, LLVMAttributeFunctionIndex, "noinline");
    x.attr(part, 1, "noalias");
    if (noVectoriser) x.attr(part, LLVMAttributeFunctionIndex, kNoVectoriser);
    if (coldSetup) x.attr(part, kColdFunction, "");
    LLVMBuildCall2(x.b, type, part, &frame, 1, "");
    return part;
  }
  // F's own uses of the run's results: read back after the call.
  void readBack(const std::vector<LLVMValueRef>& outs, const std::unordered_set<LLVMValueRef>& inRun) {
    for (LLVMValueRef v : outs) {
      std::vector<LLVMValueRef> users;
      for (LLVMUseRef u = LLVMGetFirstUse(v); u; u = LLVMGetNextUse(u)) users.push_back(LLVMGetUser(u));
      std::vector<std::pair<LLVMValueRef, unsigned>> uses;  // (user, operand) outside the run, in F
      for (LLVMValueRef user : users) {
        if (inRun.count(user)) continue;
        for (int k = 0, n = LLVMGetNumOperands(user); k < n; ++k)
          if (LLVMGetOperand(user, static_cast<unsigned>(k)) == v) uses.emplace_back(user, static_cast<unsigned>(k));
      }
      const uint64_t at = slot(v);
      partValues.insert(v);
      if (uses.empty()) continue;
      LLVMValueRef back = LLVMBuildLoad2(x.b, LLVMTypeOf(v), slotPtr(x.b, frame, at), "");
      backOf[back] = v;
      for (auto& [user, k] : uses) LLVMSetOperand(user, k, back);
    }
  }
  // The part: its inputs from their slots, the run, its outputs to their slots.
  void fillPart(LLVMValueRef part, const std::vector<LLVMValueRef>& run, const std::vector<LLVMValueRef>& ins,
                const std::vector<LLVMValueRef>& outs) {
    LLVMBuilderRef b = LLVMCreateBuilderInContext(x.c);
    LLVMPositionBuilderAtEnd(b, LLVMAppendBasicBlockInContext(x.c, part, "entry"));
    LLVMValueRef base = LLVMGetParam(part, 0);
    std::unordered_map<LLVMValueRef, LLVMValueRef> local;
    for (LLVMValueRef v : ins)
      local[v] = LLVMBuildLoad2(b, LLVMTypeOf(v), slotPtr(b, base, slotOf.at(sourceOf(v))), "");
    for (LLVMValueRef inst : run) {
      LLVMInstructionRemoveFromParent(inst);
      LLVMInsertIntoBuilder(b, inst);
      for (int k = 0, n = LLVMGetNumOperands(inst); k < n; ++k) {
        LLVMValueRef v = LLVMGetOperand(inst, static_cast<unsigned>(k));
        auto it = v ? local.find(v) : local.end();
        if (it != local.end()) LLVMSetOperand(inst, static_cast<unsigned>(k), it->second);
      }
    }
    for (LLVMValueRef v : outs) LLVMBuildStore(b, v, slotPtr(b, base, slotOf.at(v)));
    LLVMBuildRetVoid(b);
    LLVMDisposeBuilder(b);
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
        if (fixedAddress(i)) continue;  // (addressesAgain)
        runs.back().push_back(i);
        if (runs.back().size() >= chunk) runs.emplace_back();
      }
      for (auto& r : runs)
        if (r.size() >= chunk / 4 && r.size() >= 64) cut(std::move(r), storedHere);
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
    s.coldSetup = marked(f, kSetupFunction) && coldFunction(f);
    s.run(marked(f, kSetupFunction)                                    ? kSetupChunk
          : marked(f, kCycleFunction) || marked(f, kSlowCycleFunction) ? kCycleChunk
                                                                       : kChunk);
    parts += s.parts;
  }
  return parts;
}

}  // namespace vams::be
