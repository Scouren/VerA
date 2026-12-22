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

**Error** (`gm_ulp`, 1,000,000 points per range, 40 ranges, against 113-bit libquadmath; ulp of the result): exp 0.54 (0.75
for subnormal results), expm1 0.72, log 0.61, log10 0.61, log1p 0.63, pow 0.54 (0.72 for results near the ends of the
range), sin 0.78, cos 0.77, tan 0.77, asin 0.63, acos 0.64, atan 0.63, atan2 0.80, sinh 0.63, cosh 0.55, tanh 0.61,
asinh 0.61, acosh 0.60, atanh 0.61, hypot 0.63 (0.51 for normal results). fmod is exact. Special values: C99 annex F;
a NaN result is always 0x7ff8000000000000. glibc's libmvec allows 4 ulp.

**Speed**, ns per call (glibc 2.39 / own). Scalar latency-free loops, then 4 lanes (AVX2) and 8 lanes (AVX-512) against
libmvec:

| | scalar | 4 lanes | 8 lanes |
|---|---|---|---|
| exp | 4.3 / 3.7 | 0.88 / 0.91 | 0.63 to 0.79 / 0.51 to 0.64 |
| log | 4.7 / 6.2 | 1.34 / 1.68 | 0.97 to 1.2 / 0.93 to 1.1 |
| log10 | 9.1 / 7.5 | 1.9 / 1.9 | 0.76 / 1.0 |
| pow | 11.4 / 14.8 | 5.0 / 5.2 | 3.3 / 3.3 |
| sin, cos | 6.4 / 5.7 | 1.0 to 1.5 / 1.2 | 0.96 / 0.88 |
| tan | 7.2 / 10.2 | 1.2 / 2.5 | 1.0 / 2.2 |
| asin, acos | 5.0 / 9.8 | 1.7 / 1.6 | 1.2 / 1.4 |
| atan | 5.7 / 5.8 | 1.9 / 1.7 | 1.4 / 1.4 |
| atan2 | 18.0 / 10.9 | 2.3 / 3.6 | 1.9 / 2.9 |
| sinh, cosh | 12.1, 6.3 / 12.8, 8.4 | 1.5, 1.8 / 2.2, 2.0 | 1.0, 0.8 / 1.4, 1.2 |
| tanh | 17.8 / 17.5 | 2.9 / 3.5 | 2.1 / 2.2 |
| asinh, acosh, atanh | 12.6, 10.2, 12.2 / 18.6, 15.4, 11.1 | 5.4, 5.3, 4.5 / 4.6, 3.8, 3.0 | 2.2, 2.0, 1.4 / 3.2, 2.5, 2.0 |
| log1p, expm1 | 7.1, 8.4 / 7.3, 7.4 | 2.3, 1.8 / 2.1, 2.0 | 1.1, 0.95 / 1.3, 1.1 to 1.4 |
| hypot, fmod | 4.0, 3.4 / 8.8, 6.8 | 1.2, - / 1.5, 0.9 | 0.6, - / 1.3, 0.75 |

**Not reached: "never slower".** exp, sin, cos, atan, pow in vectors, log10, atan2 scalar are as fast or faster; scalar log
(1.1 to 1.3 times), scalar pow (1.3), scalar tan, asin, hypot, fmod (1.4 to 2.2) and the 8-lane forms of tan, atan2,
sinh, cosh, asinh, hypot (1.4 to 2.1) are slower than a library with four times the error allowance and other bits per
width. What counts is the kernel:

| ns per instance (before = main 8681f1a) | eval_nodes | eval_nodes_batch |
|---|---|---|
| gpu_diode (exp, pow) | 34 / 37 to 45 | 17 to 21 / 8.4 |
| gpu_mos (ln, exp, pow, log, sqrt) | 141 / 126 | 43 / 32 |
| mosp60 | 1080 / 1096 | 276 to 304 / 230 to 240 |
| gpu_loop (a Newton loop with exp) | 326 / 374 | 143 / 79 |
| big25 | 1890 / 1700 | 361 / 375 |

Compile time (`--emit=shared -j1 --no-cache`, CPU seconds, release before / dev build after): big25 1.46 / 1.54, ladder200
2.2 / 2.4, many100 (100 modules: a copy of the 8-lane functions each) 3.9 / 5.0, mosp60 0.87 / 1.28.
