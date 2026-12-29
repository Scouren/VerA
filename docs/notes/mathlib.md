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
| `tools/measure/gm_ulp.c` | the error against libquadmath; writes `unittests/math_refs.inc` |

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
result): exp 0.54 (0.75 for subnormal results), expm1 0.77, log 0.61, log10 0.61, log1p 0.61, pow 0.55 (0.76 near the ends
of the range), sin 0.78, cos 0.77, tan 0.76, asin 0.63, acos 0.61, atan 0.63, atan2 0.80, sinh 0.63, cosh 0.55, tanh 0.61,
asinh 0.61, acosh 0.60, atanh 0.61, hypot 0.51 (0.63 for subnormal results). Largest seen, not proven bounds. fmod is exact. Special
values: C99 annex F; a NaN result is always 0x7ff8000000000000. glibc's libmvec allows 4 ulp.

**Speed.** The machine is shared, and two runs differ by a fifth or more. So two versions run in turns in one process, slices of
microseconds, and the figure is the median of the ratios of neighbours (`tools/gm/ab_kernels.c` for kernels). One library against
itself gives 0.996 to 1.004. Function calls, own time / the C library's (glibc 2.39 and its libmvec), best twentieth of 6,000 slices:

| | scalar | scalar, each call waiting for the last | 4 lanes | 8 lanes | 8 lanes, ns, own / libmvec |
|---|---|---|---|---|---|
| exp | 0.67 | 1.05 | 0.72 to 1.08 | 0.66 to 0.99 | 0.65 / 0.96 |
| log | 1.11 | 1.10 | 0.95 | 0.96 | 0.97 / 0.99 |
| log10 | 0.66 | 0.84 | 0.99 | 1.27 | 1.24 / 0.95 |
| pow | 0.91 | 0.97 | 0.67 | 0.76 | 1.95 / 2.61 |
| sin | 0.60 | 0.77 | 1.12 | 1.12 | 0.72 / 0.63 |
| cos | 0.63 | 0.76 | 1.07 | 1.11 | 0.91 / 0.82 |
| tan | 0.96 to 1.45 | 1.07 | 1.63 | 1.57 | 2.22 / 1.37 |
| atan | 0.89 | 0.85 | 0.84 | 0.84 | 1.38 / 1.61 |
| sinh | 0.53 | 0.51 | 1.28 | 1.23 | 1.73 / 1.41 |
| tanh | 0.77 | 0.73 | 1.26 | 1.04 | 2.54 / 2.42 |
| hypot | 1.5 | 1.05 | 1.36 | 2.22 | 1.56 / 0.57 |

Slower than libmvec per call: sin, cos, sinh, tanh, log10 by up to a quarter, tan and hypot by more. libmvec allows itself 4 ulp; `tan` here
divides once with a corrected quotient (a 512-bit division alone is 16 cycles, about 1 ns per lane), `hypot` corrects its root. Replacing the division
by Newton steps would make the scalar tan slower, since every form must do the same arithmetic. Not done.

How several lanes treat special cases: `pow`, `sin`, `cos`, `tan` compute the ordinary arguments in line and, if any lane has another one, call the
whole function once for those lanes (`rareLanes`; `pow`: base not normal and positive, or a result out of the normal range; the others: beyond 2^30).
That took pow from 2.88 to 1.95 ns. A batch in which some lane always has a base of 0 pays for both. `exp` keeps its selects: compact models
underflow it at every evaluation.

Kernels against the ones before this branch (8681f1a, contraction and libm), time now / before, 2,500 slices, bias in +-0.5 V:

| | eval_nodes | eval_nodes_resist | eval_nodes_batch |
|---|---|---|---|
| gpu_diode (exp, pow) | 0.91 | 0.85 | 0.43 |
| gpu_mos (ln, exp, pow, log, sqrt) | 0.75 | 0.99 | 0.77 |
| mosp60 | 0.91 | 0.93 | 0.87 |
| big25 | 0.97 | 0.97 | 0.93 |
| gpu_loop (a Newton loop with exp) | 0.99 | 0.99 | 0.50 |
| a loop of `pow` | 0.90 | 0.90 | 0.17 |
| tests/backend/simt_loops.va | 0.96 | 0.98 | 0.74 |

(The first report of this branch had big25's batch 3 to 9 % slower and the Newton loop 8 %. Measured in turns it was 1.6 to 2 % and 3 to 4 %; the
shorter chain of `exp` and the new `pow` removed both.) An integer `%` by a literal is now an integer remainder.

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

## Batches of modules that use `vams_env`

`eval_nodes_batch` evaluated one instance after the other as soon as a module had a `$limit`, a noise source, `$simparam`, a system task or a
branch flow. Now the lane kernel written for GPUs (`CfgFn::Device`, docs/notes/gpu.md) has a second form for a CPU's lanes: what `vams_env` holds
is in arrays, effects are status bits. `vams_dev_batch` (`runtime/vams_batch.c`) moves groups of 64 instances from and to their environments.
What a lane cannot do is done again by `eval_nodes`: an instance whose status says that it printed, ended or failed, one at another analysis or
iterate than its group, a host with its own limiting functions (OSDI's) or with domain errors on.

Of the modules in `tests/` that need the run-time library or have branch flows, 45 run in lanes now; 19 stay one by one (operators with a history, `$table_model`,
strings, files, random numbers). Loops, flow probes and integer `**` go through `wfv.cpp`, and so does the rest (since December 24 there is no other way).

`a_batch_does_to_its_environments_what_eval_nodes_does` (unittests/test_batch.cpp): five models, three levels of x86-64, analyses and limiting
modes, instances that differ from their group; every double, every environment output, every context's outcome and text equal eval_nodes'.
Five deliberate errors in the driver were each found.

ns per instance, 256 instances, 8 lanes, before / now (the same compiler with `VAMSC_BATCH_GROUPS=0`, 600 slices in turns, dev build):

| | with environments | without |
|---|---|---|
| kbjt (2 `$limit`, 3 noise sources, `$simparam`) | 212 / 80 | 290 / 28 |
| kfet (3 kinds of `$limit`, tasks; some instances print and are done twice) | 267 / 178 | 387 / 30 |
| kflow (a branch flow, integer `**`) | 41 / 33 | 41 / 22 |
| kprobe (a flow probe) | 931 / 92 | 1784 / 61 |

Some 50 ns per instance go into the environments: every one is its own set of small arrays in memory, and so is each context. A host that lays out
arrays per batch would save that; the contract has no such call yet (`vams_lane_env` is the layout it would take).

## Audit of the emitted CPU code

Looked at: machine code of mos1, mos10, mosp60, big25, big100, ops (counts of spills, scalar operations, calls), then timed in turns
(`tools/gm/ab_kernels.c`). What was wrong, and what it cost:

| Found | Now | Measured |
|---|---|---|
| 64-byte spills on a stack aligned to 16: each of the thousands of spills and reloads touched two cache lines. LLVM learns of the slots after it gave up the frame pointer that aligning needs | functions on vectors wider than 16 bytes get `stackrealign` (`alignWideFrames`, llvm_compile.cpp) | mosp60, mos10, big25: batches 3 to 10 % faster |
| 50 to 180 columns are more streams than a CPU prefetches; beyond L2 every group waited for memory | from 2 MiB of columns on, the loop prefetches four groups ahead what the kernel reads and writes (`prefetch.cpp`) | 100,000 instances: mosp60 864 -> 416 ns, mos10 259 -> 146, mos1 62 -> 55, gpu_mos 56 -> 41 |
| Columns 2 or 4 KiB apart (a stride of 512, 1024, ...) share cache sets | `vams_batch_stride` (vams_model.h) for hosts | mosp60 at 1,024 instances: stride 1,024 460 ns, 1,032 317 ns; other models 0 to 17 % |
| "Large body" (4,096 AMIR instructions) meant flattened circuits and hit compact models: no `eval_nodes_resist` of their own, no lanes on the control-flow path | only with more than 64 unknowns as well, or over 65,536 instructions | `eval_nodes_resist`: big25 0.52, big100 0.40 of the time; big25 with a `$finish`: batch 2,433 -> 663 ns. Compile time +10 to +170 % |
| LLVM's loop vectoriser: a scalar copy of the kernel for the last instances, and no lanes for a kernel that llvm_split.cpp has cut | every control-flow batch through `wfv.cpp`; without loops all lanes run, so stores keep nothing | mos10 0.84, kflow 0.38, kprobe 0.55; the scalar copy (1,264 operations in mos10) is gone |
| `eval_nodes_resist` did not use packs; and a long kernel with few packs was emitted level by level for nothing | packs in both, if there is one for every 200 instructions | resist: mosp60 0.78, gpu_mos 0.76; eval_nodes: big25 0.92, big100 0.73 |

Not a loss, or not worth it:
* **Spills** are half of a large kernel's instructions and stay. LLVM's other schedulers (`-pre-RA-sched=list-ilp`, `list-burr`, no machine scheduler)
  spill up to a third less; the kernels ran within +-8 % of the same time, 3 % faster on average with `list-ilp`, for 7 % more compile time and a
  process-wide option. Not taken.
* **ops** is calls of the operators' run-time functions; nothing in it can go into lanes.
* Emitting a pack's operands on demand in the order of the body: large kernels 20 % faster, small ones up to 37 % slower. The density rule gives the first without the second.

Before (d39f5ae) / now, ns per instance of the batch, bias in +-0.5 V, one library after the other in turns, dev build, load 4 to 6:

| | 256 instances | 100,000 instances | eval_nodes | eval_nodes_resist | compile, CPU s |
|---|---|---|---|---|---|
| mos1 | 31.7 / 28.7 | 168 / 105 | 0.99 | 1.00 | 0.16 / 0.17 |
| mos10 | 219 / 186 | 400 / 308 | 1.00 | 1.00 | 0.88 / 0.73 |
| mosp60 | 235 / 226 | 1,199 / 750 | 0.95 | 0.78 | 0.84 / 1.17 |
| big25 | 370 / 308 | 1,353 / 1,022 | 0.86 | 0.52 | 1.08 / 1.83 |
| big100 | not resolved (1,700 to 2,900 for each) | 5,731 / 3,637 | 0.67 | 0.40 | 5.2 / 5.8 |
| gpu_mos | 32.1 / 33.3 | 105 / 81 | 0.99 | 0.76 | 0.15 / 0.16 |
| gpu_diode | 8.9 / 8.2 | 12.0 / 12.2 | 1.00 | 1.00 | 0.07 / 0.08 |
| kbjt (`$limit`, noise; no environments) | 177 / 20.9 | 400 / 31.0 | 0.99 | 0.99 | 0.26 / 0.35 |
| big25 with a `$finish` | 2,433 / 663 | 4,274 / 999 | 1.04 | 0.68 | 1.04 / 2.84 |

So that it stays: `tests/bench/ir` has mosp60 (an own resistive kernel, packs) and bjt (a batch in groups) as well; `tests/backend/llvm_batch_memory.va` checks
the prefetches and the aligned frame.

Next, by what the numbers say: a large batch spends its time on memory, and most of its columns are parameters and cached values that instances of one
card share. The GPU kernels have a `card` map for that; `eval_nodes_batch` does not.

## The speed list: what is next, in order

Conformance goes first; this is where speed goes on afterwards. The measurements are of LLVM 18 on a loaded machine; do them again with 23.

1. **OSDI.** Branch `mathlib-osdi` has it working (its last gate: the OSDI and unit tests, not the whole of check.sh). The wrapper cost more than the model:
   of some 3,000 instructions per iterate of mos1, 1,100 are the model, 500 compute the instance's layout again (constant for a model), 860 are the
   `load_*` loops. There: `load_*` and `write_jacobian_array_*` as straight code per module, `eval` as well for modules without environment, state or
   `$limit`, the layout in the descriptor (ABI 16). ns per iterate (`osdi_bench`: eval, residual, Jacobian, right-hand side), before / there: diode 265 / 95, mos1
   600 / 330, `$limit` BJT 505 / 365, mos10 1,570 / 1,355, mosp60 2,700 / 2,530. Left: a direct `eval` for modules with `$limit`, noise or `$simparam` (most real
   compact models); 576 bytes of text buffers in every instance, between the header and the numbers an iterate reads.
2. **The scalar kernels** (`eval_nodes`, what OSDI and SPICE hosts call) do 9 to 16 % of their arithmetic in vectors. What is there to pack is found
   by `planPacks` one level at a time and only where it pays at once. To try: packs over the tangents of one value (the same
   operation along every unknown, already side by side in the derivative code), and whole Jacobian rows.
3. **Spills**: half of a large kernel's instructions. LLVM's other schedulers changed the time by no more than 8 % either way (above). To try: an
   order of the kernel's own that keeps few values alive, which only a scheduler that knows the tangents' structure can find.
4. **Shared cards in batches**: `eval_nodes_batch` reads parameters and cached values per instance; at 100,000 instances memory is most of the time.
   The GPU kernels take a `card` map.
5. **8-lane `tan` and `hypot`**: 1.6 and 2.2 times libmvec's time.

Settled on the way (correctness):
* `osdi_bench` on `ops` did not end: every iterate of a static solve is an accepted point for OSDI, and `absdelay` added each to its history, which every
  evaluation copies. Worse, the delayed waveform then started from the first iterate, not the converged one. Now a point takes the place of
  what was there at its time, and history no delay can reach is dropped (`unittests/test_operators.cpp`).
* The finite-difference check of mos10 fails at its default point (all potentials 0) by 9e-4: `abs(vds)` has a kink there. The two entries in question equal
  the one-sided differences towards negative vds to 5 and 6 digits; at an operating point all entries agree with central differences, the error
  falling with the square of the step down to 1.4e-9. The Jacobian is right.
