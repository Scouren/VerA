// Loops and vectors of the kernels of repeated components (reroll.h).
#pragma once
#include "llvm_unit.h"

namespace vams::be {

// A function being written: loops and vectors of `W` doubles.
struct Writer {
  Unit& x;
  LLVMBuilderRef b;
  LLVMValueRef fn;
  unsigned W;

  LLVMTypeRef ints() const { return LLVMVectorType(x.i32, W); }
  LLVMValueRef at(LLVMTypeRef ty, LLVMValueRef base, LLVMValueRef index) const {
    return LLVMBuildGEP2(b, ty, base, &index, 1, "");
  }
  LLVMValueRef add(LLVMValueRef v, LLVMValueRef w) const { return LLVMBuildAdd(b, v, w, ""); }
  LLVMValueRef load(LLVMTypeRef ty, LLVMValueRef ptr, unsigned align) const {
    LLVMValueRef v = LLVMBuildLoad2(b, ty, ptr, "");
    LLVMSetAlignment(v, align);
    return v;
  }
  void store(LLVMValueRef v, LLVMValueRef ptr, unsigned align) const {
    LLVMSetAlignment(LLVMBuildStore(b, v, ptr), align);
  }
  LLVMValueRef word(LLVMValueRef table, LLVMValueRef index) const {
    return LLVMBuildSExt(b, load(x.i32, at(x.i32, table, index), 4), x.i64, "");
  }
  // base[index[lane]]. Fewer than 8 lanes one by one: AVX2's gather is no faster, and slow on some processors; SSE has none.
  LLVMValueRef gather(LLVMValueRef base, LLVMValueRef index) const {
    const LLVMTypeRef ty = x.vec(W);
    if (W >= 8) {
      LLVMValueRef lanes = load(ints(), index, 4);
      return maskedGather(x, b, ty, LLVMBuildGEP2(b, x.f64, base, &lanes, 1, ""), 8,
                          LLVMConstAllOnes(LLVMVectorType(x.i1, W)), LLVMGetPoison(ty));
    }
    LLVMValueRef v = LLVMGetPoison(ty);
    for (unsigned l = 0; l < W; ++l)
      v = LLVMBuildInsertElement(b, v, load(x.f64, at(x.f64, base, word(index, x.ci64(l))), 8), x.ci32(l), "");
    return v;
  }
  void scatter(LLVMValueRef v, LLVMValueRef base, LLVMValueRef index) const {
    if (W >= 8) {
      LLVMValueRef lanes = load(ints(), index, 4);
      return maskedScatter(x, b, v, LLVMBuildGEP2(b, x.f64, base, &lanes, 1, ""), 8,
                           LLVMConstAllOnes(LLVMVectorType(x.i1, W)));
    }
    for (unsigned l = 0; l < W; ++l)
      store(LLVMBuildExtractElement(b, v, x.ci32(l), ""), at(x.f64, base, word(index, x.ci64(l))), 8);
  }
  LLVMBasicBlockRef block(const char* label) const { return LLVMAppendBasicBlockInContext(x.c, fn, label); }
  // for (i = from; i < to; i += step) body(i)
  template <class F>
  void loop(LLVMValueRef from, LLVMValueRef to, unsigned step, const char* label, F&& inner) const {
    LLVMBasicBlockRef before = LLVMGetInsertBlock(b), run = block(label), done = block("done");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, from, to, ""), run, done);
    LLVMPositionBuilderAtEnd(b, run);
    LLVMValueRef i = LLVMBuildPhi(b, x.i64, "i");
    inner(i);
    LLVMValueRef next = add(i, x.ci64(step));
    LLVMBasicBlockRef last = LLVMGetInsertBlock(b);
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, next, to, ""), run, done);
    LLVMAddIncoming(i, &from, &before, 1);
    LLVMAddIncoming(i, &next, &last, 1);
    LLVMPositionBuilderAtEnd(b, done);
  }
};

}  // namespace vams::be
