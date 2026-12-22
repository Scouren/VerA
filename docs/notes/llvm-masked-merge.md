# Notes: LLVM 18 miscompiles a masked merge of bits (AVX-512)

`select(m, (a & ~C) | (b & C), b)` on vectors of 32- or 64-bit elements gives wrong bits: LLVM folds the constant as a broadcast into a masked
`vpternlog` and swaps the operands without the constant. No diagnostic. Found by `tools/digital_fuzz.py`; LLVM 18.1.3.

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

`masked_merges_of_bits_are_compiled_right` (unittests/test_masked_merge.cpp) compiles and runs 144 variants at four levels.
Counted in what vamsc emits today: none in the math library, in the kernels of 149 models, or in 51 modules after the link optimiser.
