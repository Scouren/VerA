# sim-run: the run time of the two runners

The files here serve `vamsc --run` and generated programs alike (`libvamssim.a`), so both change together.

## The linear solve (`vams/sim/linear_solve.h`, `src/sim/linear_solve.cpp`)
* `LinearSolver` is a sparse LU. Once per pattern: an order by Markowitz counts, with pivots of at least a tenth of their
  column. Then flat arrays, refactored at each iterate: no search, no allocation, no test in the loops.
* The pattern is the set of entries that were ever non-zero. It depends on values only, not on what a device declares, so the
  interpreter and the compiled model choose the same order and print the same bits.
* `scanMatrix` replaces the test for finite entries and counts the non-zeros in the same pass; another count than the
  pattern's means a new entry, and a new order.
* Equations without entries and unknowns that no equation names (a ground net) are left out; the unknown keeps its value.
* A multiplier over 100 or a pivot under 1e-10: a new order for the new numbers. No usable pivot, or a solution over 1e12
  times the scaled right-hand side: `solveDense`, unchanged, decides and words the diagnosis. The last case is a system
  that is nearly singular though no pivot is small (80 gain stages: true solution 1e58).
* Dense is kept for those systems only: it is not faster at any size (n = 2: 0.069 against 0.049 us; n = 32: 7.0 against 0.7).

| instructions (callgrind), compiled program | unknowns | before | after |
|---|---|---|---|
| resistor-diode ladder of 10, 41 points | 13 | 4.65 M | 3.49 M |
| ladder of 50 | 54 | 37.2 M | 12.3 M |
| ladder of 200 | 204 | 495 M | 108 M |
| mesh 10 x 10 | 102 | 151 M | 35.8 M |
| 30 RLC sections with switches | 184 | 305 M | 66.9 M |

What is left on large circuits is clearing and scanning the dense Jacobian. Callgrind counts a long `memset` by the byte, so its share
is overstated.

Checked against the old solver by a trace of every iterate and accepted point: 1,738 fixtures of the Verilog-A and
Verilog-AMS suites (202 with Newton, 916 solves, 893 of them sparse) and 15 generated circuits of up to 402 unknowns
(1,537 iterations): equal iterations and accepted points everywhere; solutions differ by at most 1.7e-16 of the largest
unknown (1.2e-12 of a small one's own value).

## Waveforms of the mixed runner
`applyWaves` keeps the segment of the last time and searches by bisection only on a step back. 20,000 points: 2,481 M ->
224 M instructions. Compared with the old search on 800,000 times in random order: the same bits. The analog runner has no such search (its waves are
indexed by the point).

## Found on the way, not fixed here
`ground g;` in a module that is not the top one does not ground the net (`src/hier/flatten.cpp`): it becomes a floating
unknown. `I(a,g) <+ V(a,g)/1k` in a submodule behind 1k from 1 V gives 1.0 V, in the top module 0.5 V. The ladders of
multicore.md (`lad*.va`) therefore carry no current.
