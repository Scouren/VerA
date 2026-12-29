# sim-run: the run time of the two runners

The files here serve `vamsc --run` and generated programs alike (`libvamssim.a`), so both change together.

## One core for both runners (`vams/sim/runner_core.h`, `src/sim/runner_core.cpp`)
* `RunnerCore` has what the analog runner (`runner.cpp`) and the mixed one (`mixed_runner.cpp`) did twice: the unknowns a testbench
  names, the card, an evaluation, Newton's method, the printed point, the observer. A plain base without virtual functions.
* `$fatal` at an iterate ends the run in both, a solution or not (LRM 9.7.3; tests/mixed/fatal_iterate.vams).
* Kept apart, as each had it: `$simparam("iteration")` starts again at each solution of a mixed run, a mixed run refuses port flows.
* One change of output, a bug: `//! param` by an alias (`aliasparam`) had no effect in a mixed design, and the parameter given by both names
  was no error (tests/mixed/alias_param.vams).
* The free unknowns are found once per run, not at each solve. Instructions (old runner on the same main -> now): 4,000 analog points 140.74 -> 138.79 M,
  ladder of 50 13.95 -> 13.84 M, 20,000 mixed points 169.75 -> 167.73 M.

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

After that, clearing and scanning the dense Jacobian was most of a large circuit's time (callgrind counts a long `memset` by the byte, so its
share is overstated). So a point kernel of at least 16 unknowns (`kPointCells`) lists the elements it can write (`<m>_point_cells`,
`vams_testbench.jacobian_cells`): with `VAMS_POINT_JACOBIAN_KEPT` it clears those only, and the runner scans those only. The matrix, the
order of the pivots and the bits stay as they were; while a gmin shunt is added the runner takes the dense way. Ladder of 100 diodes, 200
points: 745 M -> 70.7 M instructions. `--run` (the interpreter) and `--device=lib|osdi` are still dense.

Checked against the old solver by a trace of every iterate and accepted point: 1,738 fixtures of the Verilog-A and
Verilog-AMS suites (202 with Newton, 916 solves, 893 of them sparse) and 15 generated circuits of up to 402 unknowns
(1,537 iterations): equal iterations and accepted points everywhere; solutions differ by at most 1.7e-16 of the largest
unknown (1.2e-12 of a small one's own value).

## Waveforms of the mixed runner
`applyWaves` keeps the segment of the last time and searches by bisection only on a step back. 20,000 points: 2,481 M ->
224 M instructions. Compared with the old search on 800,000 times in random order: the same bits. The analog runner has no such search (its waves are
indexed by the point).

## Standard output (`vams/sim/transcript.h`: `streamTranscript`, `toTranscript`)
* Before: all text of a run was one string, printed as a C string at the end. A run that was killed had shown nothing, 46 MB of
  text made a process of 131 MB, and `$display("%c", 0)` ended the output.
* Now the string that a process prints as its standard output (vamsc's, a program's) is let out through stdio as it comes: 5.6 MB for
  that program, 57 MB for `--run` (180 before). `$fflush` flushes it, and so does any text for the standard error, so a merged stream has the order of
  the calls. Every other string is kept as before (library callers, the watch session).
* Beside a VPI application the analog transcript goes to the standard error (`src/run/run.cpp`), now also as the run goes on
  (`SideTranscript`): at each point the application's lines, then the point's.
* A run that is killed loses what stdio holds (one buffer) since the last flush, like any C program.

## Operators
* A delay line's history carries two marks behind its data: which content it is, and which content it begins with
  (`vams/sim/op_state.h`). Copies between the accepted and the next state move only what is new. The marks are unique numbers,
  no comparison of contents; `vams_op_state` keeps its size. Every history is allocated by `histReserve`.
* `laplace_*`, `zi_*` take their temporaries from a buffer of the thread.
* `transition` folds the ramps that have ended into its start value, so its history does not grow with the run.
* `$table_model` sorts and prepares the points once, in the site's state; a lookup is a binary search (random tables: 56.7 -> 3.9 us, the same bits).
  Only a spline looks at every isoline; an isoline that is not used cannot raise an extrapolation error.
* CPU time: absdelay over 4,000 samples 434 -> 18.5 ms per 120,000 evaluations, over 100 10.2 -> 8.0; laplace_nd 87 -> 45 and zi_nd 67 -> 32 per
  300,000. Same bits on random walks with rejected steps, steps back and restored states.

## Files of a model (`src/sim/model_files.cpp`)
A file is the text of the accepted points and the edits of this one, shared by the states that hold it: 20,000 logged points 123 -> 0.9 s, the same file.

## VCD
Values go out eight bits at a step through one kept line: 4,000 times of 17 variables 17.1 -> 5.7 ms, 224,308 -> 10 allocations,
the same file. `evcd.cpp` gets its values as strings from its caller; not changed.

## Allocations
No allocation per time point in a program: 289 for 400 points and 301 for 4,000 (3,587 and 33,302 before), 428 and 465 for
2,000 and 20,000 points of a mixed design. The interpreter's device
  keeps its temporaries too (`AmirMachine::branch_`, `callArgs_`, ...): `vamsc --run` 7,904 and 53,837 -> 2,776 and 2,800 for 400 and 4,000 points.
The device no longer clears residual and Jacobian: the kernel does (checked by filling them with NaN before each evaluation).

## Threads (`runtime/vams_pool.h`)
* One pool with claimed chunks, for `batch_parallel` now. A helper spins for 20 us after a job, then sleeps; it is woken for a job of 80 us, or
  when 320 us of smaller ones have gone by without it. Under 4 us the caller works alone. A second host thread, or a job in a job, does
  its chunks alone and does not wait. `vams_pool_cores` follows the affinity mask.
* The work of a batch is measured per model (ns per instance, the shortest seen, forgotten slowly): the compiler emits no
  cost yet. It decides who works, not what comes out: bits were equal in every run.
* Threads stay opt-in. Two threads, load 10 to 12 on two cores, minimum: diode 8192 0.93 to 1.94x (old pool 1.19), PSP103 x 64 0.95 to 1.37x
  (1.00). In the median two threads were slower than one on this busy machine, 0.53 to 0.93x for these: not measured on idle cores.
* For the digital side: `vams_pool_run(threads, chunks, work_ns, fn, job)` can take the place of `dig/workers.h`; it is in libvamssim.a.

## C++ library
Programs link `libstdc++.a` and libgcc's unwinder with `--gc-sections` where the driver has them (`-print-file-name`, asked once, kept in the object
cache), else `-lstdc++`. A small digital program: 4.01 -> 2.31 M instructions, 1.81 -> 2.57 MB; an analog testbench of 400 points
13.2 -> 11.5 M, 1.06 -> 1.39 MB. GCC's Runtime Library Exception 3.1 (in /usr/share/doc/libstdc++-13-dev/copyright) permits it for programs made this way;
libc stays shared. Shared and OSDI libraries keep the shared library (their host has its own), and `--emit=lib` links nothing.

## Found on the way
`ground g;` in a module that is not the top one did not ground the net (fixed on conf-rest, cd2bbc3). The ladders of
multicore.md (`lad*.va`) therefore carried no current; those in the table above are written with the top module's ground.
