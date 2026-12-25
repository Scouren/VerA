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
* From 2,000 / lanes instructions on (`leastToRoll`; `bodySize`, without derivatives): 250 with AVX-512, 500 with AVX2, 1,000 with SSE. Below, straight-line code compiles in about a second at
  most and is as fast or faster. eval_nodes, straight-line against re-rolled at 8 lanes: 20 comparators with an RC cell 170 / 138 ns, 30: 264 / 188, 100: 746 / 703, 10 MOS-like cells 307 / 278,
  20: 629 / 447, 50 voltage sources 150 / 130, 40 cells with an `if` 263 / 227. At 4 lanes 0.8 to 1.45 at the threshold and 1 from twice its size on; at 2 lanes up to 1.9, and 0.9 at three times its size, for a tenth of the compile time.
* What made small bodies slow was never the class kernels but the sums. Rows with sums of one shape were added in vectors from 16 rows on only; the scalar loop for the others mispredicts a branch per
  row. It is two rows now (12 MOS-like cells 634 -> 235 ns).
* **What the card decides of JR and JQ stands in the cache** (`carded`; `<m>_card`, which the set-up calls), an evaluation copies it by vectors under a mask: linear cells have hardly anything else.
  A flow's +1 and -1 are among it. One such entry alone in a vector stays a sum.
* **Flows of voltage sources** are added to their rows by vectors, in rounds of different rows (`rounds`), so that a row still gets them in the order of the body.

## Compact models in a circuit (December 25)
Circuits of EKV 2.6 transistors, straight-line against re-rolled, AVX-512, one circuit; the bits are the same (24 of them, 200 operating points):

| transistors | compile, s | tran, us | dc, us |
|---|---|---|---|
| 24 | 10.2 / 2.4 | 97 / 6.6 | 105 / 4.7 |
| 64 | 27.1 / 4.4 | 574 / 44 | |

* What stood in the way: a noise call (0 but in eval_noise), a contribution to one of several branches over a pair of nets without a flow of its own (the same as one to its nets), `$vt(T)` as a call
  (it is lowered to its formula now), and which ddt() of a class are unknowns (`ClassKernels::implicit` lists them).
* **Large circuits only** (`flattened`: 65 unknowns and 4,096 instructions, some 22 transistors). A batch of small circuits takes one circuit per lane; re-rolled it takes them one after the other and has to copy
  each out of the batch: 8 transistors, 64 circuits at once, 2.1 -> 5.4 us per circuit, 1,024 at once 5.2 -> 20 us, though one alone goes from 6.0 to 1.8 us. A large circuit had no lanes in a batch
  either (24 transistors, 64 at once: 133 -> 54 us).
* What is left: `eval_noise` is straight-line code for all instances. In a circuit of 1,024 transistors (200 s, 2.5 GB; tran 0.61 ms, dc 0.57 ms) it is 9 MB of code, whose register allocation takes two
  thirds of the time (`LiveRange::isLiveAtIndexes`: quadratic in the calls a value lives across). A class of noise kernels would end that.

## Tables (Unit::table, Texts in llvm_unit.h)
A table without addresses is one constant of bytes, laid out as the C structure that reads it; names are one constant, and tables of addresses in it. LLVM still reads and writes a byte in about 150
instructions each (bitcode), 8 % of the 1,000 cells; constants of 64-bit words are no better.

`vamsc-bench --check` holds four shapes of design ("scale.*") to it: four times the parts, at most five times the instructions and allocations. No baseline: the two counts are compared
with each other. `vamsc-bench --source scale-SHAPE:N` prints one.

## README
* Compile and run time: circuits of compact models with noise (EKV 2.6) are re-rolled from some 22 transistors on: 64 of them compile in 4.4 s instead of 27 and evaluate 12 times as fast (AVX-512).
* The table of recommendations: `ir/dataflow.h` is gone, its last client was the bit matrix of dominators.
