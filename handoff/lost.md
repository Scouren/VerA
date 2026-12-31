# Compiled Verilog against Verilator 5.054: state of the work (branch `lost`, December 30)

Merged up to ca2b43fe. Everything below runs on one thread. Times: a shared machine with two cores, load 5 to 13 (differences under 1.3x are not safe).
Instruction counts: callgrind, `--target-cpu=x86-64-v3`, (long run - short run) / cycles; they do not hang on the load and are the better measure.

**Since then (December 31), counted and not raced again**: words built bit by bit are put together (`src/backend/bits.cpp`), LLVM knows the range of a register, lines of a
dump have no loop. Instructions a cycle: eccmem 986 -> 351, `clog2` by hand 893 -> 147, obs-noc:4 13,811 -> 10,218, vcd-fir:16 14,035 -> 12,993, vcd-idle:64 45,444 -> 39,503,
vcd-rv32 9,276 -> 9,096; geometric mean of 59 designs 0.93. As they were: obs-xr, clkdiv, obs-wallace. What it takes: up to 15 % more to compile.

## 1. The race of today, as far as it got

42 of 123 designs, with the program of 146971d7 (without the new event queue, which came with ca2b43fe). Geometric mean 2.02; 9 lost. All that was
lost on December 29 is in it. Not run: most of `untuned`, `tests`, `tuned`, `benches`, the rest of `blocks`. (Of 119 designs on December 25: 19 lost, mean 2.52.)
Raw results: section 6. Ratio = Verilator's time / ours, below 1 we lose.

| design | December 29 | today | ns ours / theirs (best) | what is left |
|---|---:|---:|---:|---|
| obs-xr:128 | 0.5365 | 0.47 | 470 / 221 | x that never goes away: both planes (price of four states). Not planned |
| math_clog2 | 0.4502 | 0.52 | 272 / 143 | the source gives Verilator its own `$clog2`, us a loop written by hand. Not looked at closely |
| clkdiv.v | 0.9584 | 0.65 | 284 / 186 | ripple of clocks: 1,394 instructions a cycle, theirs 1,452; about 6 mispredicted branches a cycle |
| vcd-idle:64 | 0.4588 | 0.70 | 10,618 / 7,485 | 49,086 instructions: lines 12,700, `compareState` 8,000, `view` calls, views of nets that change in every cycle |
| vcd-rv32 | 0.3876 | 0.87 | 1,614 / 1,401 | 9,265 instructions: `dumpLines` 2,900, `compareState` 2,100; about half of the time is the system writing the file |
| obs-noc:4 | 0.4955 | 0.89 | 2,029 / 1,810 | 13,802 instructions in one function: 80 arbiters and multiplexers evaluated in every cycle, also without a request |
| vcd-fir:16 | 0.5605 | 0.90 | 3,604 / 3,233 | the same; little logic, nearly all of it is text |
| eccmem.v | 1.2168 | 0.90 | 152 / 136 | 152 ns / 136; it was 1.22 at a lower load |
| obs-wallace:16 | 1.0158 | 0.98 | 406 / 398 | even within the noise |
| obs-xbar:16:64 | 0.6044 | 1.01 | 882 / 889 |  |
| obs-ooo:64 | 1.0516 | 1.05 | 742 / 777 |  |
| obs-chain:1000 | 1.0941 | 1.16 | 760 / 883 |  |
| obs-chk:16:7 | 0.8343 | 1.26 | 1,664 / 2,092 |  |
| axixbar.v | 1.0726 | 1.35 | 176 / 238 |  |
| obs-ooo:16 | 1.212 | 1.40 | 223 / 313 |  |
| obs-tri:32 | 0.5144 | 1.44 | 126 / 182 |  |
| netlist.v | 0.0002 | 1.46 | 121 / 177 |  |
| fpu.v | 1.7009 | 1.49 | 80 / 120 |  |
| log-fir:16 | 0.5927 | 1.50 | 207 / 310 |  |
| obs-latch:16 | 0.8504 | 1.52 | 331 / 504 |  |
| cordic.v | - | 1.53 | 95 / 146 |  |
| obs-rv32:4 | 1.4737 | 1.55 | 609 / 940 |  |

Above 1.6: obs-latch:64 1.6, math_cond_huge 1.7, linecode.v 2.5, dma.v 2.5, obs-tri:8 2.7, log-chk:16:1 2.9, afifo2.v 3.0, panel.v 3.1, axil.v 3.8, axil_b.v 3.9, gentree.v 4.1, cpu8.v 4.2, dpram.v 4.7, fsmtask.v 5.2, blkclk2.v 5.3, i2c.v 5.8, cache.v 6.6, prio.v 6.8, dly.v 98.2.
gates.v has no ratio (Verilator's side did not give one). blkclk2: the checksum differs, and that is Verilator's: a reset that is 1 from the beginning is no edge for it
(checked: without that edge we print its number).

## 2. Done (instructions a cycle, before -> after)

| what | effect |
|---|---|
| **D** delays in the plan and the kernels (`plan_delays.cpp`, `settled.cpp`, `digital_fuse_settled.cpp`) | netlist 1,065,320 -> 3,005; dly 10,461 -> 61 |
| **N** the cut into parts counted shared logic once for each reader; logic between parts has a price (`Flow::loadsOf`, `joinBusy`); trial run with delays | netlist 3,005 -> 1,106; xbar:16:64 7,955 -> 5,398; axixbar 1,536 -> 1,284; noc:4 17,549 -> 13,802 |
| **T** arrays of tristate gates are one driver (`Planner::sideBySide`) | tri:32 2,671 -> 1,014; tri:8 869 -> 419 |
| **E** clocks looked at together (`Flow::lookAtWindow`); closed latches return at once (`latchesBefore`) | latch:64 10,556 -> 5,314; latch:16 3,179 -> 2,015; clkdiv 1,582 -> 1,394 |
| **V** views of a dump by what they hang on, at rest while that is (`cutViews`, `unlessMoved`) | vcd-rv32 13,488 -> 9,265; vcd-idle:64 59,135 -> 49,086; vcd-fir:8 9,716 -> 9,215 |
| **F** and the first part of V: branch output-speed; the event queue: `event-queue.md` | log-fir 0.59 -> 1.50 |

Wrong results found and put right on the way: undelayed sequential UDPs beside `<=` and `#0`; `always @(cfg)` when a component leaves at that change; a block woken by a
variable's first value; `q <= #d` that took newer data.

## 3. Refuted by measurement (do not try again without a new reason)

* **P**, variables of their own for the words of a packed bus: axixbar 1,536 -> 1,555.
* **S**, one body for equal parts, their differences in a table: noc:4 has 849 instead of 1,421 L1 instruction misses a cycle, but 11 % more instructions and takes 8 % more time. Only for
  the versions for unknown bits it costs nothing at run time and saves compile time: noc:4 20.8 -> 15.4 s, latch:64 5.4 -> 4.0 s. The code: `S-digital_share.cpp`, `S.patch` beside this file; not reviewed or fuzzed.
* Designs of delayed logic alone (ev2, ev3) as a step at once in the sweep: 36.6 -> 93.2 M and 120.6 -> 127.2 M instructions. The event queue is the better place.

## 4. Left, with cause and remedy

1. `cycles obs-idle:8` is 9 % worse in the gate of ca2b43fe (685,167 -> 748,102). Not looked at. Suspects: `Flow::joinBusy` (kWire) or the views; compare 13c1802a, 64081ac4, 146971d7.
2. Dumps: `compareState` works word by word through a list of parts. Remedy: skip the runs of views that rested (they cannot differ), and take fields that fill whole elements by vector.
   Expected (not measured): idle:64 -10 %.
3. noc: skip an arbiter and its multiplexers while no request is there. The trial run knows how often; needs branches inside a part, not only around parts.
4. clkdiv: branches of the ripple. Look at what is mispredicted first (callgrind --branch-sim).
5. A delayed design runs by events as a whole while one step of it does not fit; none of it is in a kernel then. Refused altogether: latches and waits on delayed nets, clocks out of
   registers (reset synchronisers), `$skew` and its kin. Remedy for the first: the undelayed components stay in their kernels.
6. Undelayed UDP dividers beside `<=` go by events (right, but slow): evaluate the primitives of the plan before the inactive region.

## 5. Not checked

* On ca2b43fe by me: tests `digital` 118, `ieee1364` 55, fuzz delays, designs, lists 7400-7439 (one difference: delays, `d7328` = a latch whose enable falls when its data rises, a
  race that 11.4.2 leaves open). Stopped unfinished: unit tests, --exe-vs-run, the other fuzz kinds. On 146971d7 all of these ran: no difference. The coordinator's gate of ca2b43fe: 0 regressed.
* The Dev build was run at 12d2ffef (`digital` 113 passed), not since: latches, views and the cut have not been in one.
* The fuzz kind `delays` has two known sources of legal differences: hazards of width zero at a timing check, and such latches. About 1 seed in 500.

## 6. How to run the race

    python3 tools/digital_race.py --vamsc BUILD/vamsc --verilator .../bin/verilator --set untuned --dir DIR --json FILE --lock LOCK --target 0.3 --rounds 2

Sets: blocks, benches, tuned, untuned, vcd, tests; one call for each. FILE keeps what has been run, so a broken run goes on where it was; `--before FILE` compares. DIR keeps
Verilator's programs (17 to 25 s each, twice): **delete it on another computer**, they are built with -march=native. Nothing else may run meanwhile, else only ratios above 1.3 say something. Counts instead
of times: `tools/digital_speed.py --build BUILD` (baseline in tests/bench). Then put the table into docs/performance.md, whose table is still that of December 25.
Raw results of today, a JSON line each: `race-dec30.json` beside this file.
