# Notes: the math library and the contraction policy (branch mathlib)

`/home/claude/research/gpu_kernels.md` sections 3.4 and 3.5 are the design. Measurements: Xeon (sapphirerapids)
2.1 GHz, 2 cores shared with other agents (load 6 to 10); every time is the best of 300 to 1500 short runs.

## M1: one implementation of every transcendental function

| File | What |
|---|---|
| `src/gm/gm_kernels.h` | the functions, a template over the arithmetic: exp, expm1, log, log10, log1p, pow, fmod, sin, cos, tan, asin, acos, atan, atan2, sinh, cosh, tanh, asinh, acosh, atanh, hypot (`limexp` is exp) |
| `src/gm/gm_tables.h` | tables of 16 and minimax coefficients, written by `tools/gen/gm_tables.py` (60-digit decimal arithmetic, own Remez; no build needs Python) |
| `src/gm/gm.cpp`, `gm_fma.cpp`, `gm_native.h` | the template on doubles: `vams_gm_*` (`runtime/vams_gm.h`), a member of libvamssim and libvamsdev |
| `src/backend/gm_ir.cpp` | the template on LLVM values of 1, 2, 4 or 8 lanes |
| `tools/vamsc-gm` | compiled against native, bit for bit; `--bench`; `--ir` |
| `tools/gm/gm_ulp.c` | the error against libquadmath; writes `unittests/math_refs.inc` |

Who calls it: `evalBuiltin`, `evalBuiltinN`, `builtinPartials` (folder, sema's constants, AMIR simplifier, interpreter),
AMIR's `%` and `**`, the digital evaluator's `$ln`, `$pow`, ... (`src/elab/eval.cpp`), the analog operators' `ac_stim` and
`idtmod`, the limiting functions of `runtime/vams_device.c`, and every kernel. libm and libmvec are not called by
generated code any more (`-lmvec` is gone from the link). Not moved: `$rdist_*` (`src/sim/dist.cpp`), filter responses
(complex exp), time-scale powers of ten: one implementation each already, called by every path.

**Same bits everywhere.** `+ - * / sqrt` and `fma` round once; nothing is contracted; estimates of 1/x and 1/sqrt(x) come
from integer arithmetic. `fma` is written in the algorithm, so a CPU without it needs a software one: x86-64 below
v3 (`gm_native.h`, Boldo and Melquiond's sum rounded to odd; about ten times slower, same bits). `vams_gm_*` asks the CPU once
per call; code compiled for x86-64-v3 and up calls `vams_gm_fma_*` past the question. Kernels for a target without the
instruction call `vams_gm_*` lane by lane.
A first version without any fma (Dekker products) was measured and dropped: 1.3 to 2 times slower in vectors.

**Forms.** One lane on a CPU: a call of the native function (it branches for special cases; compiling the IR form
into each kernel gained nothing and cost compile time). 2, 4, 8 lanes: IR in the module, special cases by selects,
tables of 16 by `vpermi2pd` (AVX-512, 4 and 8 lanes), a gather, or loads (2 lanes); `vscalefpd` for the power of two
where there is AVX-512. Only the reduction of angles above 2^30 (Payne and Hanek, all in 32-bit limbs) and the loop of
`fmod` (quotients above 2^50) branch, on "any lane". One lane of IR (no branches) is the GPU's form.
A function with more than 64 math calls keeps them as calls (`limitMathInlining`); below, LLVM decides.
`llvm_partition.cpp` gives every module its copy of what it calls.

`pow(x, 2)` is `x * x`, in the library and for a literal exponent in the emitter (LLVM did that for libm's pow).
An exp or pow that underflows to 0 starts from an exact 0: the CPU's microcode assist for the underflow cost 500 ns per
diode evaluation (`exp(-(vd + bv) / vt)`).

**Error** (`gm_ulp`, 1,000,000 points per range, 40 ranges, against 113-bit libquadmath; largest error in ulp of the
result): exp 0.54 (0.75 for subnormal results), expm1 0.71, log 0.61, log10 0.61, log1p 0.61, pow 0.55 (0.76 near the ends
of the range), sin 0.78, cos 0.77, tan 0.76, asin 0.63, acos 0.61, atan 0.63, atan2 0.80, sinh 0.63, cosh 0.55, tanh 0.61,
asinh 0.61, acosh 0.60, atanh 0.61, hypot 0.51 (0.63 for subnormal results). Largest seen, not proven bounds. fmod is exact. Special
values: C99 annex F; a NaN result is always 0x7ff8000000000000. glibc's libmvec allows 4 ulp.

**Speed**, ns per call, glibc 2.39 / own, one run each of `vamsc-gm --bench` and of the same loops over glibc and libmvec,
one after the other at load 2 to 4 (another run differs by up to a fifth):

| | scalar | 4 lanes (AVX2 / own) | 8 lanes (AVX-512 / own) |
|---|---|---|---|
| exp | 3.65 / 3.55 | 0.90 / 0.93 | 0.72 / 0.62 |
| log | 3.38 / 4.63 | 1.26 / 1.69 | 0.96 / 0.92 |
| log10 | 7.29 / 5.07 | 1.50 / 1.81 | 0.75 / 1.02 |
| pow | 11.2 / 11.5 | 4.70 / 5.65 | 2.79 / 3.80 |
| sin | 6.35 / 6.72 | 1.02 / 1.37 | 0.73 / 1.02 |
| cos | 6.84 / 6.70 | 1.04 / 1.33 | 0.74 / 1.01 |
| tan | 7.10 / 12.2 | 1.08 / 2.53 | 0.91 / 2.21 |
| asin | 4.86 / 9.85 | 1.58 / 1.46 | 1.29 / 1.18 |
| acos | 5.29 / 6.03 | 1.73 / 1.64 | 1.19 / 1.33 |
| atan | 5.43 / 5.72 | 1.62 / 1.67 | 1.08 / 1.08 |
| atan2 | 18.0 / 11.0 | 1.92 / 3.60 | 1.45 / 2.35 |
| sinh | 12.4 / 6.57 | 1.49 / 2.23 | 1.03 / 1.37 |
| cosh | 5.97 / 5.29 | 1.78 / 1.84 | 0.79 / 1.06 |
| tanh | 11.6 / 10.1 | 2.64 / 2.95 | 1.59 / 1.81 |
| asinh | 9.13 / 13.5 | 5.77 / 4.25 | 2.24 / 2.65 |
| acosh | 7.53 / 11.8 | 5.28 / 3.78 | 2.10 / 2.41 |
| atanh | 13.4 / 9.45 | 4.47 / 3.11 | 1.40 / 2.30 |
| log1p | 7.17 / 6.94 | 1.99 / 2.03 | 0.95 / 1.19 |
| expm1 | 6.34 / 5.30 | 1.25 / 1.94 | 0.79 / 1.12 |
| hypot | 4.48 / 8.97 | 0.84 / 1.48 | 0.47 / 1.19 |
| fmod | 4.35 / 4.42 | no libmvec version / 1.04 | none / 0.87 |

**Not reached: "not slower than glibc and libmvec" per call.** At 8 lanes only exp, log, asin and atan are as fast; pow, sin
and cos take 1.35 to 1.4 times libmvec's time, tan and hypot about 2.5 times. Scalar log, tan, asin, asinh, acosh and
hypot are slower than glibc (1.4 to 2 times). The price of an error five times smaller and of one result at every width.
In a kernel most of it comes back, since the inlined function spills no registers around a call:

| ns per instance, before (8681f1a) / now | eval_nodes | eval_nodes_batch |
|---|---|---|
| gpu_diode (exp, pow) | 33.9 / 34.7 | 21.2 / 8.5 |
| gpu_mos (ln, exp, pow, log, sqrt) | 143 / 105 | 44.7 / 31.4 |
| mosp60 | 1089 / 1078 | 285 / 245 |
| a loop of `pow` (the slow case of backend-perf.md M8) | 164 / 149 | 230 / 30.6 |
| gpu_loop (a Newton loop with exp) | 326 / 351 (slower) | 143 / 78 |
| tests/backend/simt_loops.va | 716 / 701 | 567 / 545 |
| big25 | 1900 / 1910 | 355 to 373 / 364 to 394 (slower) |

(256 instances, random bias in +-1 V, best of 1500 rounds; "before" is a Release build, "now" the dev build: the
kernels are LLVM's work in both.) An integer `%` by a literal is now an integer remainder.

Compile time, the 8-lane functions being compiled in every module that uses them (`--emit=shared -j1 --no-cache`, CPU
seconds, Release before / dev build after, on a loaded machine): big25 1.46 / 1.54, ladder200 2.2 / 2.4, many100 (100
modules) 3.9 / 5.0, mosp60 0.87 / 1.28. A library is 90 KB larger (the native functions, twice).

Goldens: none of the tests' transcripts moved (0 re-blessed). Four FileCheck tests name the new callees, and
`tests/bench/ir-llvm18.txt` was recorded again: the batch kernel of mos1 has 1030 instructions for 553, its math inlined.

Checked on the merge with main 13818f9: `./check.sh --dev` passes up to its last step, the speed gate, which fails on
`stages/run` (+64 % allocations). That is main's: a build without this branch gives the same count (133,631 against
133,633 here); the baseline was recorded before digital-dod's kernel was merged. Conformance: 0 regressed outside the VPI
applications; those (119 `.c` programs of the suite) were not built or run.

## M2: nothing is contracted

Planned kernels gave derivative arithmetic LLVM's `contract` flag; the scalar kernel, the batch, a CPU without the
instruction and another LLVM fused differently, so the Jacobian had several values. Now no arithmetic gets a flag
(`Unit::fp`; `--fast-math` still gives all of them, and then the kernels may differ). Bit for bit the same: eval_nodes,
eval_nodes_resist and eval_nodes_batch, on `native`, `x86-64`, `x86-64-v3` and `-v4` (`every_kernel_of_a_model_computes_the_same_bits`,
unittests/test_math.cpp: three planned models and one of the control-flow graph, 320 instances each). With the flag put back
the test reports up to 1,323 differing doubles.

The other choice was an emitter's rule that writes `llvm.fma` itself. It would give one Jacobian per kind of CPU (with or
without the instruction) and one that is not the interpreter's, and it can gain no more than the flag did. The flag's gain,
`contract` / none, ns per instance, best of 3 interleaved runs of 1500 rounds:

| | eval_nodes | eval_nodes_resist | eval_nodes_batch |
|---|---|---|---|
| gpu_mos | 104.6 / 106.7 | 117.8 / 120.8 | 31.1 / 32.7 |
| gpu_diode | 32.7 / 32.8 | 11.6 / 11.7 | 8.1 / 7.6 |
| mosp60 | 813 / 862 | 816 / 861 | 178 / 180 |
| big25 | 1418 / 1451 | 1450 / 1475 | 240 / 268 (runs of one library spread from 240 to 345) |
| ladder200 | 2190 / 2191 | 2242 / 2249 | 2096 / 2123 |

So the price is 0 to 6 % of the scalar kernels' time.
