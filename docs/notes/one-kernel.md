# One generator of device-model kernels (branch one-kernel, December 24)

There were two: the planned kernels (llvm_codegen.cpp: one block, SIMD batches, packs of tangents) and those of the control-flow
graph (cfg_kernel.cpp). Nobody could say when which was the better one. Now `cfg_kernel.cpp` makes every kernel: scalar, resistive, batch,
OSDI, GPU lane, and the shared kernels of the re-roller. Gone: `KernelFn`, `KernelPlan`, `planNodeForm`, `tangent_pack.cpp`, the packer and `--pack`,
`bindingTimes`, `reciprocalDivisors`, `VAMSC_TANGENT_STATS`. Why it was slower, and each cause alone: `swarm/reports/r3-one-kernel.md`.

**A planned kernel was wrong** where a condition on the bias switches a `ddt`: 0.6006 A for 0.2006 A (`tests/run/ddt_bias_switch.va`, all routes).
Such a `ddt` needs an unknown of its own (`osdi_three_terminal.va`: 4 nodes instead of 3). That costs `node_form_charge.va` up to 1.5 times the time.

## The rules it got (none asks for a model's size but where said)
* **Set-up** (`SetupPlan`): the reciprocal of a divisor the card decides (`reciprocal`), and whole entries of the matrix the card decides (`entries`,
  `cardEntries`). An entry that is another's with its sign turned (`turned`) has a cell too, but a batch reads one column and subtracts it from 0.
* **Turned derivatives** (`findTurned`): what reads a and c through V(a, c) alone has d/dc = -d/da; a batch computes one of them. Same bits, as every
  sum starts at +0; not in modules with equations of their own. run_options.va: 8 % of a batch.
* **Sums** of a batch are locals until the end (`localOutputs`), up to `kManySums` = 4,096 instructions (HICUM, 5,500, lost 10 to 30 %).
* **No work for nothing**: no partial that nobody reads, no sum with a constant 0, slopes that cannot be infinite where the argument's structure says so
  (`range`; a power only between 0 and 1: above it the slope overflows with the value, and the zeros of the other columns must stay zeros).
* **`ir::Builder` numbers values over dominating blocks**, not in one block only. Linear in the blocks: 950 to 1,150 instructions per `if`, alike
  for 1,000, 10,000 and 40,000 of them in one module (callgrind).
* **The loop over the groups is inside the vector function** (`LaneBatch`, wfv.cpp); a region is skipped from a cost of 50 on.
* **No SLP vectoriser in node kernels**: it packs loads of potentials the host has just stored one by one (VCCS 5 -> 15 ns).
* **Sizes** (`bodySize`) do not count the autodiff pass's instructions, which no kernel reads.
* **order.cpp** keeps the source's order of a batch where ours would move over a quarter more numbers to the stack (`stackMoves`): mosp60.va with
  AVX2 390 -> 260 ns per instance. One instance at a time gains by the order all the same.
* **Re-roller**: when a body is re-rolled says hierarchy.md (`worthRolling`).

## What a user can see
* `--pack` is an unknown option. `--dump=kernel` lists per entry when it is known; no packs, no "computed in setup".
* **At a bias where a slope is infinite** (`sqrt(V)` at 0 V) every kernel now gives what `--run` gives, inf. The planned ones had 0, the autodiff pass's rule,
  which `--eval` and `--dump=amir` still have (`guarded_slopes.va`). So a small straight-line model at such a bias has an infinite entry in the matrix.
* More models have a set-up on a GPU: all without flags in it and up to `kLongModel` instructions, not only those of one block (`gpuHasSetup`).

## Time, new over planned (LLVM 23, `ab.py`: same arrays, both orders, median of 4 processes, load 6)
AVX-512 / AVX2:

| | `eval_nodes` | `_resist` | batch 8 | 64 | 1,024 | set-up | OSDI dc, 1 / 64 / 1,024 (AVX-512) | tran |
|---|---|---|---|---|---|---|---|---|
| resistor | 0.98 / 1.00 | 0.97 / 0.96 | 0.99 / 1.04 | 1.02 / 1.01 | 0.98 / 0.90 | 1.02 / 1.02 | 1.01 / 1.01 / 1.07 | 1.00 / 1.06 / 1.07 |
| current_source | 1.03 / 1.02 | 0.97 / 0.99 | 0.99 / 1.04 | 1.00 / 1.01 | 0.97 / 0.93 | 1.00 / 1.25 | 1.00 / 1.05 / 1.01 | 1.00 / 1.04 / 1.07 |
| vccs | 0.96 / 0.97 | 1.08 / 1.00 | 0.93 / 1.05 | 0.99 / 1.01 | 0.97 / 0.99 | 0.66 / 1.07 | 1.00 / 0.96 / 0.98 | 1.01 / 0.96 / 0.96 |
| ekv_longchannel | 0.92 / 0.73 | 0.90 / 0.72 | 0.95 / 0.84 | 0.98 / 0.85 | 0.98 / 0.82 | 1.00 / 1.24 | 0.96 / 0.96 / 0.95 | 0.96 / 0.95 / 0.96 |
| charges_card | 0.61 / 0.98 | 1.15 / 1.13 | 0.94 / 0.97 | 0.94 / 0.98 | 0.88 / 0.96 | 0.54 / 0.49 | 1.03 / 1.04 / 1.04 | 0.88 / 0.79 / 0.83 |
| run_options | 0.76 / 0.84 | 0.76 / 0.84 | 0.96 / 1.01 | 0.94 / 0.99 | 0.96 / 0.98 | 0.98 / 0.98 | 0.78 / 0.80 / 0.78 | 0.78 / 0.81 / 0.79 |
| mos1 | 0.70 / 0.76 | 0.74 / 0.78 | 0.91 / 0.97 | 0.98 / 1.01 | 1.02 / 0.99 | 1.01 / 0.88 | 0.82 / 0.77 / 0.77 | 0.78 / 0.72 / 0.73 |
| coupled | 0.78 / 0.94 | 0.77 / 1.00 | 0.96 / 0.95 | 0.97 / 0.95 | 0.96 / 0.95 | 0.96 / 0.94 | 0.81 / 0.80 / 0.82 | 0.79 / 0.79 / 0.79 |
| mosp60 | 0.74 / 0.71 | 0.95 / 1.16 | 0.92 / 0.76 | 0.90 / 0.78 | 0.89 / 0.79 | 0.96 / 0.84 | 0.93 / 0.91 / 0.93 | 0.54 / 0.70 / 0.72 |
| osdi_diode | 0.78 / 1.00 | 0.96 / 1.08 | 0.98 / 0.88 | 0.98 / 0.87 | 0.97 / 0.94 | 0.60 / 0.59 | 1.09 / 0.94 / 0.95 | 1.11 / 1.00 / 1.04 |

The other published models already had these kernels. Bits: all 26 libraries equal main's (`ab_osdi check`). Time over main's, OSDI 1 / 64 / 1,024 instances in dc: BSIM-CMG 0.84 / 0.96 / 0.96, EKV
0.98 / 0.97 / 0.97, PSP103, HICUM, BSIM4, MEXTRAM, HiSIM2, CMC diode 0.98 to 1.01. Batch of 8 / 64 / 1,024: EKV 0.89 / 0.89 / 0.91, BSIM4 0.97 / 0.97 / 1.02,
HICUM 1.00 / 0.97 / 0.98, PSP103 0.99 / 0.98 / 1.05, MEXTRAM 1.04 / 0.86 / 0.97.

Code (`.text`) and compile time of a library: mosp60 695 -> 621 kB, 0.78; coupled 460 -> 422 kB, 0.77; CMC diode 987 -> 968 kB; the others within 2.5 kB, and in time within the noise.

## Slower than before, and why
* **Independent functions of one instance were packed**: planned `eval_nodes_resist` of mosp60.va has 46 vector divisions and 14 calls, ours 128 and 60. It costs that
  entry 1.16 with AVX2 (OSDI in dc 1.15), nothing with AVX-512, and `eval_nodes` of a circuit too small to be re-rolled 1.17 to 1.35 (a ladder of 12 to 16 cells) or
  1.25 (20 different cells). Packing them does not pay: below.
* **Entries of 1 to 10 ns**: resistive evaluation of VCCS, charges_card and osdi_diode 1.08 to 1.15, a set-up up to 1.25 (0.2 to 1 ns): sums start at +0, as in `--run`, and more
  numbers are kept in the set-up.
* A batch costs a whole vector however few instances it has: one alone takes 1.4 to 2.9 times `eval_nodes`, from three on it is faster. Long models: against `eval_nodes`
  in a loop over the same arrays (`VAMSC_CFG_LANES=0`) lanes take 0.3 to 0.7 of the time with AVX-512 (BSIM4, PSP103; 8 to 8,192 instances), 0.4 to 0.9 with AVX2.

## Tried, and not kept: functions of one instance in one vector (December 25)
A pass over the scalar kernels grouped, inside a block, calls of one function (and quotients) that have as many of them on the way to their operands, and made one call of `vamsc_gm_<f>_v2` / `_v4` of 2 or 4 of them.
AVX2, `eval_nodes` / `_resist` against without, median of pairs, load 3 to 5:

| | calls, 2 or 4 | calls, 4 only | quotients |
|---|---|---|---|
| mosp60 | 1.03 / 1.06 | 1.00 / 1.00 | 1.05 / 1.06 |
| mos1 | 1.06 / 1.05 | | 1.12 / 1.11 |
| coupled | | 1.05 / 1.04 | 0.99 / 1.00 |
| 8, 12, 16 RC-diode cells | 0.85 / 0.82 (12) | 0.89 / 0.91, 0.84 / 0.81, 0.86 / 0.86 | 0.91 / 0.89 (12) |
| 4 and 8 MOS-like cells | 1.03 / 1.06 (8) | 1.08 / 1.06, 1.02 / 1.05 | 1.02 / 1.00 (8) |
| 4 and 8 bipolar cells | | 1.07 / 1.17, 0.92 / 0.94 | 1.00 / 1.05, 1.00 / 0.90 |

* mosp60 has hardly any partners: of its 60 calls 8 became 4 pairs. The planned kernel had them because it was one block without branches.
* Two lanes cost more than two calls: the scalar `exp` is 32 instructions with a table, `vamsc_gm_exp_v2` 128. Scalar calls that do not depend on each other overlap in the processor anyway.
* What gains is a circuit of cells with nothing but one `exp` each, and no rule told those from the MOS-like and bipolar ones.
* LLVM's SLP vectoriser with the vector functions declared to it (`vector-function-abi-variant`) and loads of potentials it may not pack: mos1 1.25 / 1.35, mosp60 1.01 / 1.04, 8 cells 0.87 / 0.83; it packed no call.

## The autodiff pass stays
`--dump=amir` and `--eval` print its derivatives, `ddx` is lowered with its rules, `check: numeric` tests it, and it is the second, independent derivation the interpreter is
compared with. No kernel reads it any more.

## README
* 156, 303, 438, 892 to 900, 1329, 1340 to 1374, 1910: one family; `llvm_codegen.cpp` has the descriptor and the drivers, `cfg_kernel.cpp` the kernels.
* 852 to 858 ("the planned kernels" as the fourth place of a new op): out. 1685 to 1692, 1801, 2131: `--pack` and the packer out. 1802: `SetupPlan`.
* 924, 965: `--dump=kernel` as above.
