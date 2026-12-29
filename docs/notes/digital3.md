# Benches with forks, cheaper dumps, and seventeen designs nobody tuned for

Goes on from `digital2.md`. The race: `tools/digital_race.py`, now timed in both orders (ours first, then theirs first; the best counts).

## Benches as one function: what is new in it (`src/backend/digital_fuse.h`, `src/dig/fuse.cpp`)

* **`fork`**: each branch is a task of its own (`addThread`), behind the one that has the fork, with the statements `[first, last)` of the same
  text. The thread that forked stands at the `fork` with a count (`vd_fuse::Task::join`); the last branch to end wakes it. A branch that is not
  at work has the pc all ones. On the way out the kernel gets a thread for each branch at work.
* **Named events** are variables of the function that count their triggers.
* **`disable`** of any block, by a thread in it, a branch, or somebody else (`Fuse::disable`, as `Kernel::disableScope`): the branches of its forks are
  over, the thread in it goes on behind it. If one of them is about to run in this time step it is left to the kernel. Which blocks a thread is in
  follows from the text; the kernel's list of them is made on the way out.
* Tasks with `fork` or `disable` in them are written out too (`Rewriter::inlineTasks`), and functions that only compute (`inlineFunctions`). Blocks that nobody
  disables are dropped from threads (`dropBlocks`; not with an application).
* Assignments to bits, parts and concatenations (`leaves`, `assignParts`). With an index that is x or outside the body does it.
* A register that has a default and an override in one block (`done <= 0; ... done <= 1;`) may lead to a net somebody waits for: the net is
  evaluated once, after both. Not if somebody waits for the register itself: he sees both (`Design::leadsOf`).

`tb_uart` 0.70 -> 9.97, `tb_alu` 0.26, `tb_soc` 0.41 and `tb_spi` 1.8 before the last three points.

## Dumps

Cause of 0.21 to 0.30: we wrote twice Verilator's lines, for each port of a net or variable had a code of its own; and looked at too many bytes, for each
net of a view had two cache lines to itself.

* Names that are interconnected share a code (18.2.3.7 allows it): a port collapsed onto its net or variable (12.3.10), and a net that one
  output port alone drives from a variable (`Kernel::dumpSame`; not with VPI, nor if a `force` names the net).
* The nets of a view lie together, the widest first; the state is compared with that of the last step by a SIMD kernel (`simd::Kernels::differ`),
  and only variables whose own bits differ are written.
* What a dump shows of a routine that one block alone calls is a variable of that block (`Planner::keepShown`), so the kernels go on. Not in logic that does not
  always come to the call, nor of a routine that several blocks call: then a dump that shows it still keeps the kernels out (`Plan::shows`).

## The planner's cost

The plan of `stages:1000` had become 8.5 % dearer with `digital2.md`. One `Canon` serves all keys (its tables are emptied by a counter), who writes and reads what is one linked table
(`Lists`), blocks of plain registers are not copied or unrolled: 91.5 -> 78.3 M instructions for `stages/run`.

## Found on the way

A block that a clock made by the logic wakes, not at an edge of the bench's clock, printed with the `$time` of an earlier cycle in a program whose bench is one
function: the time was not set where the function hands a pending cycle back (`digital_fused_hands_back.v`, designs 91046).

A function body's unused high bits were cleared with `&`, which makes x of a z (`assign a = f(n)` with n = z): now the bits are taken as a part and put
behind zeros (`digital_dead_bits_keep_z.v`).

Logic whose event list does not name all it reads (`always @(a) y = f(a);`, f reads a register of the module as well) was, in the kernels, logic that waits
for all it reads. Wrong in three ways: it ran again for what it writes itself; it used the fresh value of another such net where the standard gives the one
from before; and a register written twice in a step, back to its old value, did not wake it (such a unit now runs by events, `Plan::shortUnit`,
`twice()`). `digital_short_lists_in_kernel.v`, functions 94004 and 94047.

Such logic runs once, or seldom, and what it took then must stay, an x above all (`tools/digital_fuzz.py --kind lists`, `digital_rare_logic_*.v`). Wrong in
programs: the steps that bring a net up to date for a reader (`makeRecipe`) ran it anew, and an x looked known; it was evaluated together with other such
logic that its list names (`lookBelow` had only what its body reads); a change of what it names and back in one step was not seen (now the kernels are
left at the second change: `namedByShort`); on the way out of the kernels it was taken to be woken by registers that vals had not followed
(`keepShort`). Logic that somebody waits for reads registers it does not name: these lead to it as well (`leadsOf`).

A bench that lets the clock fall and rise with no time between, and writes inputs between the two, wakes blocks, then the logic, then other blocks. The
compiled loop of a bench knew "logic first" and "logic last" only, so the second blocks saw the logic of the old inputs. The standard allows both orders
(5.4.2), `--run` has one: such a pass is now left to the event queue (`digital_loop_two_edges.v`, designs 96070).

## The race

`tools/digital_race.py`, December 25, load 1 to 6 (mostly 3 to 4), output read every cycle, one thread, both orders, the faster of Verilator 5.054's g++
and clang++ builds. `obs-mem:20` is left out: its start-up (a million
words filled with x) was counted as cycles; the tool now takes a run of no cycles off (not raced again yet). `gates` has no ratio (Verilator refuses it; ours 1,181 ns). `blkclk2` prints something else than Verilator: a race the standard leaves open.
The seventeen new designs in `tests/bench/blocks` are `axixbar cache cordic cpu8 dma eccmem fpu linecode netlist panel sobel soc_wb spijtag tb_alu tb_soc
tb_spi video`.

<!-- race -->
| design | ratio | ns a cycle, ours / theirs | compile, s | program, MB |
|---|---:|---:|---:|---:|
| netlist | 0.0006 | 155860 / 96.8 | 0.2 / 8 | 4.8 |
| test:math_clog2 | 0.38 | 199 / 75.4 | 0.2 / 8 | 3.6 |
| log-fir:16 | 0.39 | 488 / 192 | 0.3 / 8 | 3.7 |
| dly | 0.42 | 748 / 315 | 0.1 / 11 | 3.5 |
| eccmem | 0.50 | 185 / 92.3 | 0.9 / 7 | 4.5 |
| obs-tri:32 | 0.50 | 226 / 114 | 3.3 / 7 | 3.9 |
| obs-noc:4 | 0.52 | 2858 / 1478 | 10.2 / 13 | 6.9 |
| vcd-rv32 | 0.54 | 1718 / 928 | 1.0 / 10 | 4.1 |
| test:math_cond_huge | 0.57 | 91.0 / 51.9 | 0.9 / 8 | 3.7 |
| vcd-idle:64 | 0.60 | 9564 / 5750 | 10.2 / 27 | 8.0 |
| obs-latch:64 | 0.62 | 1340 / 837 | 2.3 / 7 | 4.3 |
| vcd-fir:16 | 0.63 | 3391 / 2144 | 0.3 / 10 | 3.7 |
| obs-xr:128 | 0.66 | 224 / 148 | 2.5 / 8 | 5.0 |
| obs-xbar:16:64 | 0.81 | 762 / 618 | 5.2 / 9 | 4.4 |
| obs-latch:16 | 0.84 | 370 / 311 | 0.8 / 8 | 3.7 |
| obs-wallace:16 | 0.89 | 215 / 191 | 4.7 / 9 | 5.3 |
| obs-tri:8 | 0.94 | 78.6 / 74.0 | 1.1 / 8 | 3.6 |
| obs-ooo:64 | 0.95 | 433 / 410 | 8.0 / 11 | 4.6 |
| obs-chk:16:7 | 0.99 | 1578 / 1566 | 0.5 / 8 | 3.7 |
| axixbar | 1.02 | 145 / 147 | 0.8 / 7 | 3.8 |
| obs-chain:1000 | 1.06 | 730 / 775 | 4.4 / 11 | 6.5 |
| obs-ooo:16 | 1.10 | 157 / 173 | 1.3 / 8 | 3.8 |
| fpu | 1.11 | 69.3 / 76.9 | 0.5 / 8 | 3.6 |
| test:inst_array_partial | 1.14 | 43.5 / 49.7 | 0.3 / 8 | 3.6 |
| clkdiv | 1.16 | 98.3 / 114 | 0.3 / 7 | 3.6 |
| test:unopt_combo | 1.34 | 44.4 / 59.8 | 0.3 / 8 | 3.5 |
| obs-rv32:4 | 1.35 | 241 / 326 | 1.8 / 10 | 4.7 |
| test:func_plog | 1.36 | 34.2 / 46.6 | 0.3 / 8 | 3.5 |
| log-chk:16:1 | 1.43 | 5317 / 7617 | 0.5 / 8 | 3.8 |
| obs-chk:16 | 1.44 | 208 / 299 | 0.4 / 9 | 3.7 |
| obs-busy:512 | 1.45 | 576 / 832 | 3.5 / 11 | 5.2 |
| obs-mix:2:60 | 1.73 | 343 / 592 | 10.1 / 13 | 9.3 |
| obs-fir:64:4 | 1.77 | 208 / 370 | 1.5 / 9 | 4.9 |
| test:inst_mnpipe | 1.82 | 31.8 / 57.9 | 0.3 / 8 | 3.5 |
| obs-wide:4096 | 1.83 | 521 / 952 | 4.8 / 9 | 3.8 |
| spijtag | 1.84 | 36.8 / 67.5 | 0.5 / 7 | 3.7 |
| dma | 1.85 | 34.1 / 63.2 | 0.8 / 7 | 3.7 |
| obs-func:32 | 1.86 | 3299 / 6123 | 5.8 / 12 | 7.6 |
| test:func_noinl | 1.88 | 35.4 / 66.6 | 0.3 / 8 | 3.6 |
| test:math_precedence | 1.89 | 26.3 / 49.5 | 0.3 / 8 | 3.6 |
| obs-chain:100 | 1.89 | 44.4 / 84.0 | 0.3 / 10 | 3.8 |
| linecode | 1.89 | 31.8 / 60.2 | 1.1 / 7 | 3.7 |
| obs-wallace:40 | 1.92 | 1090 / 2089 | 16.9 / 19 | 14.4 |
| test:tri_eqcase | 1.96 | 28.2 / 55.2 | 0.2 / 8 | 3.5 |
| obs-func:4 | 2.08 | 248 / 516 | 1.7 / 7 | 4.0 |
| obs-rv32 | 2.13 | 48.4 / 103 | 0.6 / 8 | 4.0 |
| panel | 2.13 | 26.1 / 55.5 | 0.5 / 7 | 3.7 |
| obs-mix:3:120 | 2.16 | 544 / 1172 | 18.2 / 16 | 15.5 |
| regfile | 2.21 | 37.1 / 81.9 | 0.3 / 9 | 3.6 |
| tb_alu | 2.24 | 84.2 / 188 | 1.1 / 8 | 3.6 |
| obs-xr:16 | 2.24 | 27.5 / 61.6 | 0.3 / 8 | 3.7 |
| obs-rom:256 | 2.39 | 35.0 / 83.5 | 0.3 / 15 | 4.8 |
| sdpram | 2.42 | 30.7 / 74.2 | 0.3 / 8 | 3.6 |
| obs-crypto:3 | 2.48 | 300 / 744 | 14.2 / 14 | 33.6 |
| obs-rv32:2 | 2.49 | 71.8 / 179 | 1.0 / 9 | 4.2 |
| obs-busy:64 | 2.52 | 42.4 / 107 | 0.3 / 8 | 3.7 |
| obs-fir:16 | 2.71 | 25.7 / 69.6 | 0.3 / 7 | 3.7 |
| afifo2 | 2.94 | 20.0 / 58.8 | 0.2 / 8 | 3.6 |
| test:select_negative | 3.04 | 15.9 / 48.3 | 0.1 / 8 | 3.5 |
| obs-wide:512 | 3.28 | 80.4 / 263 | 0.5 / 8 | 3.6 |
| dpram | 3.49 | 18.7 / 65.3 | 0.3 / 7 | 3.6 |
| sdram | 3.53 | 14.5 / 51.1 | 0.4 / 9 | 3.6 |
| test:case_dupitems | 3.53 | 14.7 / 51.7 | 0.2 / 8 | 3.5 |
| cpu8 | 3.67 | 16.2 / 59.5 | 0.3 / 8 | 3.7 |
| ripple2 | 3.74 | 25.8 / 96.5 | 0.3 / 8 | 3.5 |
| axil_b | 3.76 | 17.3 / 65.1 | 0.2 / 7 | 3.6 |
| sobel | 3.77 | 16.0 / 60.3 | 0.3 / 7 | 3.6 |
| obs-mem:12 | 3.82 | 17.4 / 66.4 | 0.3 / 8 | 3.6 |
| blkclk2 | 3.84 | 16.4 / 63.0 | 0.2 / 7 | 3.5 |
| soc_wb | 3.87 | 18.9 / 73.2 | 0.3 / 7 | 3.7 |
| obs-crypto | 3.92 | 66.3 / 260 | 4.3 / 12 | 13.8 |
| obs-mix:1:60 | 3.92 | 132 / 517 | 10.4 / 14 | 10.0 |
| cordic | 3.93 | 30.2 / 119 | 0.4 / 8 | 3.7 |
| axil | 3.93 | 17.2 / 67.8 | 0.2 / 8 | 3.6 |
| video | 3.94 | 14.3 / 56.4 | 0.3 / 7 | 3.6 |
| spi | 3.99 | 16.4 / 65.6 | 0.3 / 8 | 3.6 |
| obs-idle:64 | 4.00 | 109 / 434 | 7.5 / 13 | 7.4 |
| prio | 4.11 | 16.2 / 66.7 | 0.2 / 8 | 3.6 |
| test:math_pow2 | 4.11 | 10.4 / 42.8 | 0.2 / 8 | 3.5 |
| fsmtask | 4.21 | 22.1 / 92.9 | 0.4 / 10 | 3.6 |
| test:select_lhs_oob2 | 4.26 | 15.1 / 64.2 | 0.2 / 7 | 3.6 |
| test:tri_array_bufif | 4.46 | 11.6 / 51.6 | 0.2 / 8 | 3.5 |
| uart | 4.51 | 12.9 / 58.3 | 0.3 / 7 | 3.6 |
| test:mem_file | 4.53 | 22.1 / 100 | 0.3 / 9 | 3.6 |
| sens | 4.59 | 12.9 / 59.4 | 0.2 / 7 | 3.5 |
| test:mem_iforder | 4.71 | 16.9 / 79.5 | 0.2 / 8 | 3.5 |
| tb_spi | 4.75 | 42.7 / 203 | 0.6 / 8 | 3.6 |
| test:func_endian | 4.77 | 12.2 / 58.3 | 0.2 / 8 | 3.5 |
| test:func_sum | 5.04 | 11.2 / 56.5 | 0.2 / 9 | 3.5 |
| tb_fifo | 5.11 | 74.5 / 381 | 0.5 / 9 | 3.6 |
| cache | 5.16 | 13.8 / 71.4 | 0.3 / 8 | 3.7 |
| test:select_little | 5.30 | 10.5 / 55.8 | 0.2 / 8 | 3.5 |
| test:opt_table_fsm | 5.31 | 16.9 / 89.6 | 0.3 / 8 | 3.6 |
| i2c | 5.37 | 9.2 / 49.6 | 0.4 / 9 | 3.7 |
| test:gen_forif | 5.40 | 7.3 / 39.5 | 0.2 / 8 | 3.5 |
| tb_soc | 5.53 | 45.6 / 252 | 1.2 / 9 | 3.6 |
| test:math_swap | 5.55 | 12.9 / 71.9 | 0.2 / 8 | 3.6 |
| obs-idle:256 | 5.67 | 494 / 2797 | 33.1 / 23 | 22.0 |
| tb_mem | 5.68 | 57.2 / 325 | 0.5 / 8 | 3.6 |
| gentree | 5.73 | 13.6 / 78.0 | 0.3 / 8 | 3.7 |
| test:select_ascending | 5.78 | 9.1 / 52.8 | 0.2 / 7 | 3.5 |
| test:gen_for_shuffle | 5.95 | 8.9 / 52.7 | 0.2 / 8 | 3.5 |
| test:mod_recurse | 6.01 | 14.4 / 86.5 | 0.3 / 8 | 3.6 |
| test:param_sel | 6.77 | 6.1 / 41.5 | 0.2 / 8 | 3.5 |
| test:inst_notunsized | 6.90 | 5.9 / 40.8 | 0.2 / 8 | 3.5 |
| test:case_deep | 7.20 | 16.1 / 116 | 0.6 / 8 | 3.8 |
| test:gate_implicit | 7.23 | 7.2 / 51.8 | 0.2 / 7 | 3.5 |
| test:mem_func | 7.32 | 8.7 / 63.4 | 0.2 / 8 | 3.5 |
| test:gen_assign | 7.43 | 5.4 / 40.2 | 0.2 / 8 | 3.5 |
| test:math_concat0 | 7.55 | 7.0 / 53.0 | 0.2 / 8 | 3.5 |
| test:func_outfirst | 7.82 | 6.7 / 52.6 | 0.2 / 8 | 3.5 |
| test:if_deep | 7.95 | 7.0 / 55.5 | 0.2 / 8 | 3.6 |
| test:math_shift_rep | 8.79 | 6.2 / 54.2 | 0.2 / 7 | 3.5 |
| test:math_imm | 8.81 | 5.1 / 45.3 | 0.3 / 11 | 3.6 |
| test:case_reducer | 9.25 | 4.8 / 43.9 | 0.1 / 9 | 3.7 |
| test:case_onehot | 10.71 | 4.9 / 52.3 | 0.1 / 8 | 3.5 |
| test:math_vliw | 11.24 | 5.9 / 66.2 | 0.5 / 8 | 3.5 |
| tb_uart | 12.65 | 26.1 / 329 | 0.6 / 8 | 3.6 |
| uart_d1 | 75.22 | 13.0 / 976 | 0.4 / 13 | 3.6 |
<!-- end -->

What the lost ones wait for: `netlist` (path delays of a `specify` block) and `dly` (`assign #1`) run by events, for a kernel has no delays; `eccmem` and
`axixbar` write single bits of block variables, each a read and write of the whole; the dumps spend what is left in taking values out of the tiles
and in views; `log-fir` formats text; `noc`, `latch`, `tri`, `xbar` not looked at yet.
