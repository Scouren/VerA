# Designs with many copies of a module (branch hierarchy, December 25)

The specification is `swarm/specs/hierarchy.md`. Done: H1 (quadratic steps), H2 (the state table), H6 (digital literals), and instead of H3 to H5 a re-roller that takes
variables in memory, and the tables of a design as bytes.

## Why there is no body per class (H3 to H5), measured on December 25
1,000 MOS-like cells take 4,820 M instructions: LLVM 53 %, our back end 30 %, the front end 16 %. One body per class with instances as rows would save about 700 M (15 %)
for some 1,500 lines and a way to be silently wrong (a word missing in the key of a class); its rows in the back end perhaps 800 M more. When it was designed the quadratic steps
still hid that: they were most of what it seemed to save. In mixed designs the split is 0.09 s of 10.5 s. What compiled once per instance did so because the re-roller refused
the body, and that needs no new representation: 1,000 comparators with their digital half went from 7.7 to 0.5 s with stores in it. What would speak for H3 again is memory (10,000 cells: 0.9 GB).

## Rules that keep it linear
* **Dominators** are a tree (`ir::Dominators`, ir_core.h), of the graph or, with `reverse`, of its exits; the one implementation for all bodies of AMIR. "On every path" is
  `Dominators(body, true).dominates(k, 0)`. A block that nothing leads to is dominated by itself alone.
* **`VarSet`** (lower/assigned.h) is a window over another set. An analog block writes to the variables it mentions, which in a flat design are neighbours: an
  `if` copies the window. Never a loop over `h.vars` per statement or loop.
* **The flattener's tables by top-level module** (`ByTop`, `ofFlat`): a flat module takes its rows, it does not look through the design. `mine(scope)` is two array reads.
* **The connection of an array of instances** is listed once per array (`connectedBits`).
* **The node table** (`cfgNodeTable`) makes one pass over the instructions for all flows, one for all delays; branches are found in maps (`flowOf`, `probeOf`).
* **`AmirModule::ddts`** says of a ddt() what a runner and OSDI ask (tolerance, whether it is an unknown for the host). Nothing behind lowering reads HIR expressions.
* **A digital literal** is read once per syntax node (`Elaborator::literal`); every use has a row of its own, as `fixWidth` changes rows in place, but one constant, and one more per
  width it is extended to. The constant of a parameter stays its own: an SDF file changes it. So "more digits than its size" is said once, not per instance.

## Variables in memory in the re-roller (src/backend/reroll.h)
* A variable that the body stores belongs to one component: its store and all that reads it are tied together. The class has a variable of its own, gathered before the call and scattered after it.
* Refused: a store under a condition, a second store, a load after the store, arrays, strings, 64-bit integers. What is left reads the last accepted point and writes the next one, so no order matters.
* An OSDI device with such variables is not re-rolled: its observer (`splitObservers`) leaves out of an iterate what no equation reads.
* Bits: `rerolled_instances_have_their_own_variables`. Run time against straight-line code, one circuit, AVX-512: 30 cells with three variables 504 -> 251 ns; 300 comparators and RC cells 4.35 -> 3.65 us.

## When a body is re-rolled, and what its loops cost (December 25)
* **The rule** (`worthRolling`): size times lanes filled is 2,000 (`rollSize`: `bodySize` without derivatives, 8 per branch flow that is an unknown), and at least 13 of 20 lanes are filled, counted by
  instructions, or from 4,096 instructions on 9 of 20. So 250 instructions at 8 lanes if all are filled, 500 at 4, 1,000 at 2. Measured on 65 circuits (ladders, MOS-like, bipolar and
  mixed cells, `if` cells, comparators, sources, grids, 4 to 64 kinds of cell with 1 to 12 of each) at 8, 4 and 2 lanes, `eval_nodes` and `_resist`, load 3 to 5: nothing re-rolled is slower than 1.05 but a chain
  of 500 ideal voltage sources (1.08 to 1.16; its straight-line code takes 19 s to compile). What is re-rolled takes 0.28 to 0.96 of the time at 8 lanes, 0.27 to 0.97 at 4, 0.25 to 1.05 at 2.
* **What made small bodies slow**, each found by counting instructions per loop (callgrind, 100 voltage sources at 2 lanes: 9,700 instructions an evaluation, now 2,100; straight-line 1,800):
  * lanes that are not filled: 3 of 8 cost 1.1 to 1.4, 2 of 8 1.5 to 2.6. No code cures that, only the rule;
  * flows of sources were added to their rows afterwards, with a second gather and scatter. They are terms of the sums now (`flowsAt`);
  * the equations of sources were taken for unknown until the evaluation. `EntryTimes::equation` says when they are known; they stand in the set-up cache like the other entries the card decides;
  * a class that is linear computed its part of the matrix, which nobody read (`emitClassKernels(..., matrix = false)`);
  * whole vectors of the cached matrix are copied in runs, not under masks; gathers of fewer than 8 lanes are loads one by one (AVX2's own were slower).
* Rows with sums of one shape are added in vectors from two rows on: the scalar loop for the others mispredicts a branch per row.
* **What the card decides of JR and JQ stands in the cache** (`carded`; `<m>_card`, which the set-up calls), an evaluation copies it: linear cells have hardly anything else. One such entry alone in a
  vector stays a sum.
* **Batches** take one circuit per lane over the same tables, so every table entry names a whole vector and nothing is gathered. Before, circuit after circuit was copied out of the batch and back:
  4 to 12 times the time of straight-line lanes. Now, 64 circuits, AVX-512: 0.64 to 1.2 from 48 MOS-like cells, 200 RC cells or 100 sources on, 1.3 to 1.7 for the smallest and the linear ones (24 to 48 RC-diode cells, 80 to
  200 resistors); AVX2 0.66 to 1.45.
* A source of potential beside another branch over the same two nets (LRM 3.12) is told apart by its flow (`RollInput::beside`): what is contributed to it goes to the net that stands for that flow.
* Refused still: a store under a condition, two sources side by side in one component.

## Compact models in a circuit (December 25)
Circuits of EKV 2.6 transistors, straight-line against re-rolled, AVX-512; the bits are the same:

| transistors | compile, s | one circuit, us | 64 at once, us each |
|---|---|---|---|
| 8 | 6.9 / 2.0 | 8.4 / 4.2 | 2.5 / 3.1 |
| 16 | 7.5 / 2.2 | 40 / 6.6 | 58 / 9.4 |
| 24 | 12.9 / 2.2 | 185 / 7.1 | 200 / 14 |
| 64 | 29 / 3.0 | | |
| 1,024 | 199 / 10.6 (2.5 GB / 1.46 GB) | | |

* What stood in the way: a noise call (0 but in eval_noise), a contribution to one of several branches over a pair of nets without a flow of its own (the same as one to its nets), `$vt(T)` as a call
  (it is lowered to its formula now), and which ddt() of a class are unknowns (`ClassKernels::implicit` lists them).
* **Noise** (`NoiseBody`, `emitRolledNoise`): a noise call is read like the potential of a further net, and what is asked for are effects: the arguments of the calls, the contributions, and their slopes by each
  call (`addNoiseSlopes`: products, sums, quotients and selections; anything else, and the circuit stays straight-line code). One scalar kernel per class, `emitCfgNoiseKernel` with every contribution as a key, one component after the
  other. `eval_noise` adds the contributions to their keys in the order of the body; `<m>_noise_sources` fills `vams_env.noise` (coefficient, power, exponent). The node kernels call that if a host has the array; an OSDI
  library asks for it when the simulator does (`observe`). **Commit 10a8ab44 had left that out: a re-rolled circuit with noise reported none** by `load_noise` and the contract's `noise_psd`.
* The structure of the generators (`noiseStructure`) is linear in the contributions, and the sets of `ReadBeforeAssigned` and `LiveInLoops` lie over each other instead of being copied: the variables of named blocks stand
  behind all others, so that a window reached over the whole design (0.8 GB for 1,024 transistors).
* The point form of an executable and the small-signal kernel are still straight-line code.

## Tables (Unit::table, Texts in llvm_unit.h)
A table without addresses is one constant of bytes, laid out as the C structure that reads it; names are one constant, and tables of addresses in it. LLVM still reads and writes a byte in about 150
instructions each (bitcode), 8 % of the 1,000 cells; constants of 64-bit words are no better.

`vamsc-bench --check` holds four shapes of design ("scale.*") to it: four times the parts, at most five times the instructions and allocations. No baseline: the two counts are compared
with each other. `vamsc-bench --source scale-SHAPE:N` prints one.

## README
* Compile and run time: circuits of compact models with noise (EKV 2.6) are re-rolled from some 8 transistors on: 64 of them compile in 3.0 s instead of 29, 1,024 in 11 s instead of 199.
* The table of recommendations: `ir/dataflow.h` is gone, its last client was the bit matrix of dominators.
