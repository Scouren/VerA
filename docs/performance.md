# Performance: what was measured, when, and how to measure again

All figures: December 2026, LLVM 23.1, two cores of a shared 2.1 GHz Xeon with AVX-512 (load 1 to 7 as noted). Times on that machine move by 10 to 20 %, so
they are medians or best values of runs taken in turns. The compiler was tuned on some of these designs and models; where that is so, it is said.

## Compiled Verilog against Verilator 5.054

One thread, Verilator's fastest of g++ and clang++ builds at `-O3 -march=native`, equal checksums.

| Million clock cycles per second, result read at the end | vamsc | Verilator |
|---|---:|---:|
| one small pipelined CPU | 131 | 9.6 |
| 128 of them | 4.2 | 0.39 |
| 512 LFSRs of 32 bits | 42.7 | 1.5 |
| 128 FIFOs with memories | 9.8 | 0.32 |
| 64 16-bit adders out of gates | 116 | 0.29 |
| an RV32I system written by hand | 24.5 | 6.9 |
| an AES and SHA design | 17.5 | 3.7 |

**These seven are designs of ours that the compiler was tuned on**, and all but three are many copies of one block, which suits SIMD. With a bench that reads an
output every cycle the CPU is 7.6 times faster, the LFSRs 4.5, the gates 16, the RV32I system 3.0.

A fairer figure: on 119 designs and sizes, most of them not tuned for (`tests/bench/blocks`, the generators in `tools/`, Verilator's own small tests), output
read every cycle, vamsc is faster on 100 and slower on 19; the geometric mean of the ratios is 2.52 (December 25). On 17 designs written for this
comparison that nobody had tuned for it was 1.15 at first sight, 1.51 after general fixes.

**Where vamsc loses**: designs with delays that stay on the event queue ([digital.md](digital.md), "Delays of the design"; the others went from 1,065,320 instructions
a cycle to 1,106 on a cell-library netlist with path delays, where Verilator, which ignores the delays, takes 1,746, and from 10,461 to 64 on assignments with delays), value change dumps (0.61
to 0.91 on three designs, December 30; half of the time of the last is the system's, which writes the file), single bits written to block variables, latches.

To build a program vamsc takes 0.1 to 33 s, mostly under 1 s; `verilator --binary` 7 to 27 s. Again: `tools/digital_race.py`.

## Compact models against openvaf-r 0.4

Processor seconds of `--emit=osdi` (before December 23): BSIM4 3.5 to 9.4, PSP103 3.5 to 8.5, BSIM-CMG 3.3 to 6.7, HICUM/L2 1.1 to 1.6, HiSIM2 7.9 to 7.6. Less on 17 of
19 models. vamsc uses one core for one model where openvaf-r uses two, so by the clock it is first on 13.

Time of one evaluation of the finished library over openvaf-r's (below 1 vamsc is faster), dc / transient, an otherwise idle machine, medians of three processes in each
order, December 24 (the two diodes: December 28, load 5):

| | one instance | 1,024, one card | 1,024, each its own width and length | 1,024, each its own card |
|---|---:|---:|---:|---:|
| HiSIM2 | 0.39 / 0.39 | 0.40 / 0.40 | 0.41 / 0.41 | |
| BSIM-CMG | 0.61 / 0.58 | 0.62 / 0.63 | | 0.69 / 0.68 |
| PSP103 | 0.74 / 0.71 | 0.67 / 0.66 | 0.69 / 0.70 | 0.80 / 0.81 |
| BSIM-BULK | 0.70 / 0.66 | 0.72 / 0.70 | 0.77 / 0.76 | 0.77 / 0.77 |
| HICUM/L2 | 0.65 / 0.63 | 0.73 / 0.78 | | 0.78 / 0.84 |
| BSIM4 | 0.73 / 0.68 | 0.81 / 0.77 | 0.82 / 0.79 | 0.91 / 0.90 |
| BSIM3 | 0.78 / 0.76 | 0.86 / 0.84 | 0.98 / 0.92 | |
| CMC diode | 0.83 / 0.81 | 0.98 / 0.96 | | **1.1** |
| small diode | 0.45 / 0.89 | 0.72 / 0.96 | | 0.61 / 0.87 |

HiSIM2: openvaf-r's simplifier changes its equations; it was built from a source rewritten to avoid that. Again: `tools/real_models.py`, `tools/osdi_compare.c --time`.

What made the difference, in the order of its size: set-up computed once and shared between instances; op-variables only when asked for; state that is really
carried; one pass for flows read back; tangents in vectors; then memory: an instance of PSP103 went from 59 kB to 3 to 9 kB.

## Compile time

| 200 models, 4,756 lines, `--emit=shared`, 2 threads | |
|---|---:|
| from nothing | 5.2 s |
| nothing changed | 0.15 s |
| one model's body changed | 0.31 s |

Circuits: 10,000 RC-diode cells compile in 1.4 s, 1,024 EKV transistors in 11 s ([backend.md](backend.md), "Repeated cells").

The front end is not where the time goes: 100,000 lines in 5,000 modules took 84 ms from text to optimised AMIR on one thread (measured on the first version; the parser accepts far more
since and was not timed again). LLVM at `-O2` takes about a thousand times longer per line; `-O0` gives kernels within noise of `-O2` on small models in a quarter of
the time.

## The analog runner

Instructions of whole programs (`-O3`, x86-64-v3): an RC circuit, 4,000 points, 22.1 M; a ladder of 20 diodes, 1,000 points, 52.1 M; a mixed circuit, 4,000 points,
43.0 M. No allocation per time point.

## The speed gate

`./check.sh` ends with it, and it fails on growth of more than 4 %. It counts instead of timing, so load does not matter:

| | |
|---|---|
| `vamsc-bench --check tests/bench` | instructions and allocations per stage on generated designs, LLVM instructions per kernel, instructions per OSDI iterate; four designs at two sizes, which must grow at most linearly |
| `tools/digital_speed.py --build build` | instructions of compiled Verilog and transient programs |

After a change that is meant to cost something: `vamsc-bench --write-baseline tests/bench`, `digital_speed.py --write-baseline`, and say why in the commit. `vamsc-bench --source KIND:N`
prints a generated design; `./model --bench N` times the kernels of an analog program.

## Lessons

* **A loop over everything per something** was behind nearly every slow case, not missing SIMD: top modules, dominators as a bit matrix, a copy of all variables per `if`.
  The gate's scaling check looks for the next one.
* **The first SIMD lexer was slower than the scalar one.** Tokens are short; each waited for the one before. Iterating the bitmap of token starts removed the
  chain. SIMD pays where a loop is bound by throughput.
* **In large circuits memory decides**: count cache lines per evaluation before counting instructions.
* **On a busy machine count, or time in turns.** One library against itself differs by up to 15 % with the place of its memory.
