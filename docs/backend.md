# The back end: device-model kernels, LLVM, the object cache

What happens between AMIR (the analog IR, `include/vams/ir`) and machine code, why it is done that way, and what was measured. The digital
half of the back end is in [digital.md](digital.md), the OSDI layer in [osdi.md](osdi.md), the interfaces in [outputs.md](outputs.md).

```
 AMIR ── codegen_prep ──> KernelEmitter (src/backend/kernel) ──> LLVM modules ──> passes ──> order.cpp ──> object code ──> link.cpp
                           │ equal cells: reroll.cpp              partition,                  (kernels of     object_cache.cpp
                           │ one lane per instance: wfv.cpp       split of huge functions      compact models)
                           └ --gpu: gpu_kernel.cpp
```

## One generator of kernels (`src/backend/kernel`)

Every kernel comes from the control-flow graph as lowering made it: the point form (what the interpreter computes, for programs), the
node form (what a simulator stamps, for libraries), its resistive slice, the batch, set-up, small signal, noise, and the GPU's.

* **The point form gives the interpreter's bits.** `Unit::fp` sets no floating-point flag; `--fast-math` sets all of them and
  gives that up, but not for `src/gm`, comparisons and selections: NaN and infinity stay usable as marks (`retry_at`, an argument not given). Five
  models at 200 points: nothing becomes NaN; the largest relative change is 3e-14 in
  three, 4e-11 in EKV and 2e-6 in PSP 103 (not looked into). LLVM's `contract` on derivatives would gain 0 to 6 %, and would make the Jacobian depend on the CPU.
* **Derivatives** are carried forward, one tangent per unknown a value can depend on (`CfgDeps`), in vectors of 4 lanes along the unknowns. The
  autodiff pass (`src/ir/autodiff.cpp`) serves `--dump=amir`, `--eval` and `ddx` only: it is the second, independent derivation.
* **`ddt`**: one that enters contributions linearly, with factors and conditions the card decides, is a node charge (`CfgDeps::classifyDdt`);
  any other becomes an implicit unknown.
* **Set-up** (`SetupPlan`): what the card, the temperature, given flags and ports decide is computed once per instance, through branches too, with
  the reciprocals of divisors and whole matrix entries. What follows from the *device's* temperature (`$temperature + V(t)`) has cells
  of its own for the case V(t) = 0: BSIM-BULK 0.80, CMG 0.83, MEXTRAM 0.64 of the time without self-heating.
* **Entries a card makes 0** (`CardPattern`): the sparsity for the default card comes first in the descriptor; the rest is skipped at run time.
* **Loops that have settled** (`src/lower/settle.h`): a Newton loop without `break` stops when a turn left its variables the same bits. HiSIM2 0.42.
* **Observers** (`src/ir/observers.cpp`): op-variables, noise arguments and `$strobe` text are computed when somebody asks for them.
* **Noise in a contract library** is an entry of its own, `eval_nodes_noise` (`splitNoise`); no evaluation contains it, nor the checks of its operands.
  An instance keeps its last point and computes at `noise_psd`, or before something changes that the evaluation had: a commit (if the noise reads the state), the
  card, `$simparam`, a small-signal evaluation. With domain errors asked for, every evaluation computes it, as the interpreter does. A *call* of it at the end of
  `eval_nodes`, never taken, cost PSP 103 a tenth of its time (another order of the whole kernel): so the host calls. Models whose noise only an evaluation can tell
  (an operator with a history, a string variable, a loop until settled) and GPU kernels compute it always.

### Batches

One instance per SIMD lane (`vectorizeLaneKernel`, `wfv.cpp`): every value a vector, each block under the mask of the lanes that reach it, a region
skipped if no lane goes there. A model with operators that keep a history, `$table_model`, strings, files or random numbers runs one instance after
the other; a lane that prints or fails is evaluated again alone. A batch costs a whole vector however few instances it has: from three on it is
faster than the scalar kernel.

### Repeated cells (`reroll.cpp`)

The body of a flattened design is cut into components; those of equal structure form a class, compiled once at the target's width and called over tables.
Terms are added in the order of the body, so the sums have the same bits. A body is rolled when size times filled lanes reaches 2,000
(`worthRolling`): measured on 65 circuits, nothing rolled is slower than 1.05 but a chain of 500 ideal sources.

| | cells | compile, s (straight-line / rolled) | `eval_nodes`, us |
|---|---:|---:|---:|
| RC-diode ladder | 200 | 3.6 / 0.36 | 2.0 / 0.75 |
| | 10,000 | 78.5 / 1.4 | 510 / 48 |
| EKV 2.6 transistors | 24 | 12.9 / 2.2 | 185 / 7.1 |
| | 1,024 | 199 / 10.6 | |

**The point form and small signal** (`reroll_point.cpp`) are `eval_nodes_resist` of a module made for it, into a dense matrix, so there is one set of loops. A `ddt` becomes
the backward-Euler difference on variables in memory; in small signal it is 0 with slopes along further nets, which stand for the imaginary parts of the
columns (`AOp::Turn`, made there only). Checked operands leave marks, `ac_stim` is a variable that the wrapper fills. What the card decides stands in a cache
(`point_setup`, `point_num_cache`: more than 0 tells that it was rolled).

| point form and small signal beside the node form, EKV 2.6 | compile, CPU s | library, MB | `eval_point`, us | small signal, us |
|---|---:|---:|---:|---:|
| 64, straight-line / rolled | 23.9 / 6.9 | 12.3 / 2.9 | 1,353 / 101 | 1,483 / 130 |
| 1,024, straight-line / rolled | no end: 155 s, then out of memory at 5.8 GB / 33.8 | - / 25.0 | - / 1,430 (matrix kept, `VAMS_POINT_JACOBIAN_KEPT`) | - / 79,000, most of it to clear the dense matrix |

Not rolled: a store under a condition, port branches; in small signal a `ddt` of a `ddt`. `VERA_REROLL=0` switches it off.

### An order of our own (`order.cpp`)

Compact models wait for results; LLVM keeps the order of the source across calls and branches. For whole kernels at `-O2` a pass moves work
between blocks after LLVM's passes: 0.93 to 1.00 of the time on 19 published models (0.95 typical), no bit changed. Most of the gain is
from *delaying* work. Nothing moves above a branch whose way the card does not decide. `--no-order` switches it off.

## One math library (`src/gm`)

`exp`, `ln`, `pow`, `sin` and 17 more exist once, as templates over the arithmetic (`gm_kernels.h`), which give the native function, the
form for 2, 4 and 8 lanes and LLVM IR. The constant folder, the interpreter, every kernel and the GPU compute the same bits on every
CPU. `fma` is written in the algorithm; below x86-64-v3 it is emulated (ten times slower, same bits). A NaN result is always the same NaN.

* Largest error seen (a million points in each of 40 ranges against 113 bits): 0.81 ulp; `exp` 0.54, `ln` 0.61, `pow` 0.55. glibc's vector library
  allows itself 4. `vera-gm` compares every width of every instruction set with the native library, also a few units beside each threshold of the code (2,000,000
  points a function: no bit differs). Check with it and `tools/measure/gm_ulp.c` after a change; the tables come from `tools/gen/gm_tables.py`.
* Against glibc: scalar `exp` 0.67, `pow` 0.91, `ln` 1.11 of the time; 8 lanes `exp` 0.66 to 0.99, `pow` 0.76; slower in lanes: `tan` 1.6, `hypot` 2.2.

## LLVM

The back end uses LLVM's C API, versions 18 to 23, and asks the loaded library for its version. Headers are optional:
`include/vams/backend/llvm_c.h` declares what is used, and `tools/llvm_decls.py` compares it with the real ones.

* **LLVM below 23 miscompiles a masked merge of integer bits with AVX-512** (`select(m, (a & ~C) | (b & C), b)`). `avoidMaskedMerge`
  (`llvm_compile.cpp`) rewrites the pattern before code generation; an LTO link with AVX-512 is searched for it and repeated without LTO if one is found.
* **InstCombine of LLVM 22 and 23 does not come back** from some words that have one byte or half-word in several places and are combined with themselves
  shifted, `((w << 20) ^ w) >> 27` with `w = {b, b, b, b}`. `freezeRepeats` (`repeats.cpp`) finds them behind LLVM's first passes, however the source puts
  them together, and sets a `freeze` before both sides. What becomes such a word later in the pipeline (a loop that LLVM itself writes out) it does not see.
* **Deep logic of single bits** (adders, netlists of cells): for every `and` and `or` InstCombine looks through six levels of such logic on either side
  (`isImpliedCondition`), once for every reader. A `freeze` from the third level on, where three or more others of that logic read it (`freezeDeepBits`), makes an array
  multiplier and netlists a fifth cheaper to compile, and no program slower. It has to come behind `foldBits`: before it, a mesh ran 8 % slower. With two readers it
  saved a third, and cost a netlist 2.6 % of every cycle.
* **Huge functions**: LLVM is superlinear in the length of a block. Flattened circuits are cut into parts (`llvm_split.cpp`), compact models never
  (it made HICUM three times slower), set-up code from 3,000 instructions on. Values that cross a cut go through a frame; the address of a variable
  does not, each part computes those that it reads: 7,900 stores of addresses in two blocks kept LLVM's list scheduler busy for 40 s.
* **Frames with 64-byte slots are aligned** (`alignWideFrames`): 3 to 10 % of a batch.
* **What LLVM is not asked to do.** The image of a design stands beside the bitcode, not in it (`ModuleImage::Table`): a hundred instructions a byte saved.
  Set-up code is cold and gets three passes, not `default<O1>`. Models have a pass order of our own (`pipelineOf`). Together, instructions of a whole compilation:
  PSP103 and BSIM4 -42 %, BSIM3 -30 %, a small diode -10 %, designs -1 to -16 %; a model's run within 0.3 %, its results the same bits.
* **`$VERA_LLVM_ARGS`** hands LLVM its own options (`-time-passes`).

## What is compiled again (`object_cache.cpp`)

| Level | Key | Saves |
|---|---|---|
| unit | the bitcode of a group of models + configuration | everything below |
| module | the bitcode of one LLVM module + configuration | LLVM |
| link | the inputs + the tool | the linker |

Configuration is LLVM's version, the resolved CPU, the pipeline and the options. The front end and the emission of IR always run (0.1 s for 200 models),
so no key can miss a language feature. A record's check covers its key, and a temporary file belongs to who made it: containers that share the directory have equal process numbers. A unit ends where a model's own name and size say so (`boundaryAfter`), so an edit stays local. `--cache-verify`
compiles again and compares. The cache is `~/.cache/vera`, at most 1 GiB.

`--lto=auto` inlines the run-time library into kernels that call it (ThinLTO through lld; the libraries exist as bitcode in `<build>/lto`).

## GPU kernels (`gpu_kernel.cpp`)

`--gpu=nvptx64|amdgcn[:cpu]` embeds the node form and set-up as PTX or an AMD code object; [gpu/README.md](gpu/README.md) is the user's side. A GPU thread is the lane
kernel at instance i. The device code compiled for the CPU (`--gpu=host`) gives `eval_nodes`' bits (`unittests/test_gpu.cpp`). An NVIDIA
card has run 17 models with the processor's bits ([gpu/README.md](gpu/README.md)); no AMD card has run any, and no speed is measured. Very large kernels compile slowly for AMD (28 s for 19,000 instructions, most
of it LLVM's scheduler). What needs the run-time library is refused by name (`VA0905`, `VA0906`).

## Tried, and not kept

* **Equal math calls of one instance in one vector**: 80 to 97 % of the calls of twelve models have no partner; two lanes of `exp` cost more than two calls.
* **LLVM's SLP vectoriser** in node kernels: it packs loads of values just stored one by one; no model faster, some 1.3 times slower.
* **One unknown less per tangent** (a column as minus the sum of the others): 0.95 of the time, and it cancels: op-variables off by their own size.
* **Eight tangent lanes**: a compact model has 4 to 10 unknowns.
* **A simulation of the processor** to choose between orders: it did not predict the measurements.
* **A second, simpler generator for modules without branches**: it was wrong for a `ddt` switched by the bias, and nobody could say when it was faster.

* **Our own pass order for designs too**: 8 to 23 % less to compile, and no slower on average over 20 designs, but single ones lost up to 12 % of their cycles.

## Switches for measuring

| | |
|---|---|
| `VERA_REROLL=0`, `=all` | no re-rolling; re-roll whatever the size |
| `VERA_CFG_LANES=0` | batches one instance after the other |
| `VERA_CARD_PATTERN=0`, `VERA_WARM=0`, `VERA_SETTLED_LOOPS=0`, `VERA_TOLD_LATER=0` | without the rule of that name |
| `VERA_OSDI_GENERAL=1` | the OSDI callbacks of `runtime/vams_osdi.c` instead of the emitted ones |
| `VERA_EAGER_NOISE=1` | the noise in every evaluation of a contract library |
| `VERA_OSDI_EAGER=1` | op-variables, noise arguments and all state at every evaluation |
| `VERA_TIME_MODULES=1` | seconds, passes and functions of each LLVM module; the processor time of each stage of a digital design |

`tools/measure/ab_osdi.c` compares and times two OSDI libraries of one source, `ab_library.c` two contract libraries, `tools/osdi_compare.c` libraries of two
compilers. Time in turns and take medians over processes: on a shared machine single runs are off by 20 %, and the circuit allocated first is up to
15 % slower for one and the same library.
