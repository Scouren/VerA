# Yosys RTLIL output (`--emit=rtlil`)

    vamsc design.v --emit=rtlil [--top=m] [-o design.il]
    yosys -p "read_rtlil design.il; hierarchy -check; synth; stat"

The digital output for synthesis: one RTLIL module per module and distinct parameter set, from the
design as `vamsc --run` elaborates it (`src/elab`, `src/run`: every compile-time check of the simulator
holds here too). Several source files, `-y`, `-v`, `--libmap`, `--std=1364-2005` work as for `--run`.
All of it is written, or nothing is and the exit status is 1.

| where | what |
|---|---|
| `src/rtlil/design.cpp` | the modules and their names, `DesignGen::run`, the driver's entry `emitRtlil` |
| `src/rtlil/module.cpp` | items, ports, gates, instances; nets and their drivers (`resolve`, `netRun`); clocks, enables, asynchronous controls (`finishClocked`) |
| `src/rtlil/expr.cpp` | bound expressions, indices, assignment targets, memory addresses |
| `src/rtlil/stmt.cpp` | statements: branches, `case`, loops, `disable`, calls, initial blocks, `$readmem` |
| `src/rtlil/udp.cpp` | user-defined primitives |
| `src/rtlil/net.*` | signals as chunks, hash-consed cells, folding, cofactors, values with holes |
| `src/rtlil/write.cpp` | what is live, and the text |
| `tools/rtlil_model.py` | a second reader: strict parser, rules of the cells, two- and four-state evaluator |
| `tools/rtlil_check.py`, `tools/rtlil_gen.py` | co-simulation beside `vamsc --run`; random designs |
| `tools/rtlil_yosys.py` (`.sh`) | Yosys: synthesis, and a proof against `read_verilog` of the same source |

## Finished cells, not processes

RTLIL can hold an `always` as a `process`, which Yosys' pass `proc` turns into cells. The emitter writes the
cells. A process says what it means only through what `proc` finds in it: which switch is the asynchronous
reset, which feedback is a latch, in which order the assigns of a case apply. `$dff`, `$adff`, `$dlatch`,
`$mux` and `$pmux` have a definition each. They can be checked one by one, they need no `disable`, loop or
blocking assignment in RTLIL, and they are what `read_verilog; proc` ends in.

A process is executed on signals instead of values. After `if` or `case` a variable is a multiplexer of what
the ways left in it; bits that no way changed pass by the multiplexer. An exit (`disable`, a loop condition that
is a signal) records the state and the condition, and the states are joined where the block ends. Loops run while
their condition is constant (4 million times) or guarded by a signal (4096 times). Functions and tasks run in
place. At the end `Net::parts` looks for paths that end in the register itself:

* without a clock: such bits are latches, the others wires;
* with a clock: the condition of the other paths is the enable (`$dffe`), so one register splits where its bits have
  different enables.

The clock is the edge whose signal neither the first `if`s nor any value depends on (IEEE 1364.1). For every
other edge the value is computed again with that signal active and not active (`Net::cofactor`): what remains
is the asynchronous value and the synchronous one, however the `if`s are written.

## What is written

| Verilog | RTLIL |
|---|---|
| module | `\m`; with parameter values given: `$paramod\m\W=s32'...`, above 60 characters `$paramod$<sha1>\m`, as Yosys names them, with `hdlname`. Instances that differ only below (a `defparam`, a configuration) get `$1`, `$2` |
| the only top module | `attribute \top 1` |
| net, variable | `wire` with `width`, `offset`, `upto`, `signed`, direction and port number; `\blk.x` in a named block, `\a[3]` per element of an array kept as registers |
| attribute | on the module, wire, memory, instance, register it is attached to; `src` on everything |
| operators | the cell of the same name, sized by 5.4 and 5.5; operands lose bits that only extend them; `===` is `$eqx`; multiplication, division, modulus by a power of two and constant shifts are wires; `**` with an exponent of at most 8 bits is multiplications (Yosys cannot map `$pow`) |
| variable select | `$shiftx`: x, that is any value, outside the vector |
| target with a variable index | one comparison per position, or a shifted mask where positions overlap |
| `case` | `$eq` per item, `$pmux` where the items exclude each other or `parallel_case` says so, else `$mux` in order; a case that covers every value, or `full_case`, leaves no latch |
| clocked process | `$dff`, `$dffe`; `$adff(e)` for a constant asynchronous value, `$aldff(e)` for a signal, `$dffsr(e)` for two controls with different values; polarities as written |
| no clock, incomplete | `$dlatch`, warning VA1603 |
| array | `memory` with `$memrd` (asynchronous, `memory_dff` merges registers), `$memwr` with `PRIORITY` in the order of the statements, `$meminit` from initial blocks and `$readmem`. Registers instead: written without a clock or by an asynchronous reset, read after `=` in one process, only constant indices, attribute `mem2reg` |
| initial value | attribute `init` on registers and latches; a variable nothing else assigns is a constant |
| `z` in a driver | `$tribuf`, one per net and module |
| several drivers | `wand`/`wor`: `$and`/`$or`; `tri0`/`tri1`, pull gates and other strengths: a multiplexer that ends in the weaker driver |
| gates, `nmos`, `pmos`, `cmos` | logic, tristate buffers |
| primitive | `$lut`; a latch or a flip-flop with set and reset, told from the table |
| `(* blackbox *)` | ports and parameters, attribute `blackbox`; instances carry `parameter`s |
| no definition | a cell of that name, positional connections `$1`, `$2`; warning VA1604 |

Refused with VA1600, which names the construct: delays, events and waits inside a process, `fork`, `force`,
procedural `assign`, event triggers, real numbers, system functions that compute, a loop without a known end,
two clocks or both edges, edges mixed with signals, registers that hold z, several processes for one
variable, drivers that conflict, hierarchical references into another module, bidirectional switches, `trireg`,
an analog block. Ignored with VA1601, once per module and kind: delays of assignments and gates, `specify`,
tasks that print, dump or end a run. Warned of with VA1602, because simulation and netlist can differ: an
incomplete event list, a process that reads nothing, comparisons with x or z, a function's variable read
before its call assigns it, `=` in one clocked process read in another, asynchronous loads and set-and-reset
pairs. As for any warning: `-Wno-synth-ignored`, `-Werror=synth-mismatch`, `synth-latch`, `synth-blackbox`.

## What "equal" means

Where the simulation has 0 or 1 the netlist has the same. Where it has x the netlist may have anything:
`x` in the text is "any value". So a design whose control flow depends on x (an `if` on a register that was never
reset) can behave otherwise. `===` and `!==` compare as `==` and `!=`; with an x or z digit on one side they are
constant (warned of). `casez` and `casex` ignore the digits they ignore in the standard.

## Checked

Runs of 22 and 23 December 2026; Yosys 0.72 (WebAssembly build). "Simulated": the netlist, evaluated by
`tools/rtlil_model.py`, beside `vamsc --run` on random inputs, every signal with a name on both sides after every step.

| what | result |
|---|---|
| `tests/rtlil/`, 23 designs and 3 refusals | goldens; simulated (but two that are not meant to be: black boxes, ignored constructs) |
| the same through Yosys | all 22 without unknown modules pass `hierarchy -check; proc; check -assert; synth; check -assert`; 11 proven equal to `read_verilog`; the others use what it does not read, `$pow`, or a construct listed below |
| random designs, 1,000 (seeds 20000 to 20999) | 999 agree; in one the simulation compares an x (`0 ** -1`) with `!==`: the generator no longer writes that |
| random designs through Yosys, 100 (seeds 100 to 139, 5000 to 5059) | all synthesise; 96 equal (3 of them in a bounded check of 12 steps), 4 undecided: out of time |
| RV32I system (`tests/bench/rtl`) | simulated for 12,000 steps running its program; its core, ALU, decoder, register file, UART and timer proven equal; as a whole Yosys synthesises it with 16 words of memory and runs out of memory in the proof |
| `digital_sources.cpp` (5 kinds), `tools/digital_rtl.py mix` (3 seeds of 24 blocks, about 4,000 cells) | simulated |
| suite, Verilog fixtures | 591 of those the front end accepts are test benches with delays and are refused; of the modules inside them and the rest 146 simulated without a difference, 10 differ for a known reason: 9 registers that a timing check writes, and a latch made of gates, a loop the evaluator refuses. 218 more are written but end at time 0 or name no signal: checked as text only |
| 50,000 lines, 28,701 cells, 8.6 MB of text | 0.21 s of processor time for the whole run (-O1 build), of which two thirds of the instructions are the emitter's |

Where Yosys' `read_verilog` and the standard differ (the netlist follows the standard; `--run` agrees):

* `v[i -: n] = x` (and `+:` with a negative index) that begins below the vector: IEEE 1364-2005 5.2.1 writes the bits
  that are inside, Yosys none (`tests/rtlil/targets.v`);
* an expression on an input port is not widened to the port: 12.3.9.1 makes the connection an assignment, so
  `.b(3'd7 << 1)` on a 5-bit port is 14, in Yosys 6.

It does not read `disable`, user-defined primitives, ANSI ports of some net types, `$finish` outside an initial
block, or port expressions; those are compared with the simulation only.

## Limits

* Hierarchical references into other modules, arrays of instances of unknown modules, `(* whitebox *)`.
* `// synopsys full_case` and the like in comments are not read; the attributes are.
* A memory written in one process and read by another at the same edge with `=` is a race that is not warned of.
* A combinational loop in the source is written as it stands; `check` in Yosys finds it.

## The old digital IR (DMIR)

RTLIL no longer uses it, and `--cycle-model`, which existed to check RTLIL, is gone. DMIR itself stays: a
Verilog-AMS module whose digital processes do not touch its analog block is not split, and in a contract library
(`--emit=shared`) its digital half is DMIR's two-state model (`digital_init`, `digital_eval`, `digital_eval_batch`,
`signal_names` of `vams_model.h`; `unittests/test_backend.cpp` pins them). To retire it: give such a module the
event-driven model (`vams_digital`) that split designs and Verilog have, then remove `src/lower/lower_dmir.cpp`,
`src/ir/dmir.*`, `DigitalFn` in `src/backend/llvm_codegen.cpp`, `run_digital` in `runtime/vams_main.c`, the query
`module_dmir`, and those fields (a new ABI).
