# Notes: LLVM before 23 miscompiles a masked merge of bits (AVX-512)

`select(m, (a & ~C) | (b & C), b)` on vectors of 32- or 64-bit elements gives wrong bits: LLVM folds the constant as a broadcast into a masked
`vpternlog` and swaps the operands without the constant. No diagnostic. Found by `tools/digital_fuzz.py`.

**Which LLVM.** 18.1.3 and 20.1.2 are wrong in the same 1,038 of 12,000 random cases (after LLVM's passes; 497 for the code generator alone), 23.1.8 in
none. 19, 21 and 22 were not at hand. `wrongMaskedMerge` (`llvm_unit.h`) counts everything below 23 as wrong, asked at run time of the libLLVM that is
loaded and, for a link, of the lld that is used.

**When.** Random masked logic (and, or, xor, select, and the sign operations of floating point), compiled for x86-64-v4 and for plain x86-64 and
run on the same inputs, over 40,000 functions:
* `C` a splat, and the lanes outside the mask keep the operand that is masked with `C` itself, in either arm. In floating point this is
  a copysign written in bits. `llvm.copysign`, `fabs`, `fneg` and other trees of logic were never wrong.
* `((a ^ b) & C) ^ b` as well, but only if the code generator optimises and LLVM's passes did not run, which vamsc never does.
* Every wrong result had a masked, merging `vpternlog` (777 of 777); no function without one was wrong.

**What vamsc does.**
1. `avoidMaskedMerge` (`llvm_compile.cpp`) rewrites the merge after LLVM's passes, before machine code and before ThinLTO bitcode is written. After
   it 0 of 22,000 were wrong, and LLVM's passes, run again, do not bring the form back.
2. Inlining across modules in an LTO link can make the merge anew (an example of two modules: 4 of 8 lanes wrong). So for an AVX-512 target
   `link` looks at the machine code of an LTO link; if there is a masked merging `vpternlog`, it links again without LTO, where 1 applies.
   Of 48 programs built with `--lto=all` none had one.

`masked_merges_of_bits_are_compiled_right` (unittests/test_masked_merge.cpp) compiles and runs 144 variants at four levels (45 are wrong without the
rewrite); `a_masked_merge_made_by_the_link_is_right` links the two modules (4 of 8 lanes wrong without the look at the code).
Counted in what vamsc emits today: none in the math library, in the kernels of 149 models, or in 51 modules after the link optimiser.

## Other differences between LLVM versions, met on the way

* 22+ dropped the alignment argument of `llvm.masked.gather` and `llvm.masked.scatter`.
* 23 has two branch opcodes (70, 71) in place of `LLVMBr` (`isBranch`, `llvm_unit.h`). Unhandled, wfv.cpp refused every kernel with control flow and its batch ran one
  instance at a time, with right results: only `tests/backend/llvm_batch_memory.va` showed it. `VAMSC_BATCH_STATS=1` prints what each batch became.
* An lld older than LLVM turns LTO off (LLVM 20 with lld 18 here).
