# Yosys RTLIL output (`--emit=rtlil`)

    vamsc design.v --emit=rtlil [--top=m] [-o design.il]
    yosys -p "read_rtlil design.il; hierarchy -check; synth; stat"

The digital output for synthesis: one RTLIL module per module and distinct parameter set, from the
design as `vamsc --run` elaborates it (`src/elab`, `src/run`: every compile-time check of the simulator
holds here too). Several source files, `-y`, `-v`, `--libmap`, `--std=1364-2005` work as for `--run`.
All of it is written, or nothing is and the exit status is 1.

| where | what |
|---|---|
| `src/rtlil/design.cpp` | the modules and their names, the driver's entry `emitRtlil` |
| `src/rtlil/module.cpp`, `nets.cpp`, `instances.cpp`, `primitives.cpp` | one module: ports and items; nets and their drivers; instances; gates and user-defined primitives |
| `src/rtlil/process.cpp` | clocks, enables, asynchronous controls of a process |
| `src/rtlil/expr.cpp`, `stmt.cpp` | expressions, indices, targets, memory addresses; statements, loops, calls, initial blocks |
| `src/rtlil/net.cpp` | signals as chunks, hash-consed cells, folding, cofactors, values with holes |
| `src/rtlil/write.cpp` | what is live, and the text |
| `tools/rtlil_model.py` | a second reader: strict parser, rules of the cells, two- and four-state evaluator |
| `tools/rtlil_check.py`, `tools/rtlil_gen.py` | simulation beside `vamsc --run`; random designs |
| `tools/rtlil_yosys.py` | Yosys: synthesis, and a proof against `read_verilog` of the same source |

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
  different enables. An outermost constant is a synchronous reset (`$sdff`, `$sdffe`), which counts without the enable.
  A register that takes only constants may be the state of a machine: it stays a `$dff` or `$adff` whose D has its own
  output where it keeps its value, for Yosys' `fsm_detect` looks at no others. Bits that a process only keeps are not its:
  another one may assign them or be clocked by them (a ripple counter).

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
| variable select | `$shiftx`: x, that is any value, outside the vector. Arithmetic on the position that cannot overflow (`i * 12 + 11 -: 12`, an array's stride) becomes the order of what is chosen from: words side by side, no adder and no multiplier |
| target with a variable index | one comparison of the index itself per element or position, arithmetic undone in the same way; a shifted mask where positions overlap |
| `case` | `$eq` per item, `$pmux` where the items exclude each other or `parallel_case` says so, else `$mux` in order; `$pmux`, too, for `if (s == 1) ... else if (s == 2) ...` with four or more values of one signal; a case that covers every value, or `full_case`, leaves no latch. From 8 values on, where all that a variable takes is constant: a word of a memory `$rom$1` that nothing writes (`$memrd`, `$meminit`), each table once |
| clocked process | `$dff`, `$dffe`, `$sdff(e)`; `$adff(e)` for a constant asynchronous value, `$aldff(e)` for a signal, `$dffsr(e)` for two controls with different values; polarities as written |
| no clock, incomplete | `$dlatch`, warning VA1603 |
| array | `memory` with `$memrd` (asynchronous, `memory_dff` merges registers), `$memwr` with `PRIORITY` in the order of the statements, `$meminit` from initial blocks and `$readmem`. Registers instead: written without a clock or by an asynchronous reset, read after `=` in one process, only constant indices, attribute `mem2reg` |
| initial value | attribute `init` on registers and latches; a variable nothing else assigns is a constant |
| `z` in a driver | `$tribuf`, one per net and module |
| `{a, b} = v` | every index is evaluated first, then the parts are written, the left one last, as `--run` does |
| several drivers | `wand`/`wor`: `$and`/`$or`; `tri0`/`tri1`, pull gates and other strengths: a multiplexer that ends in the weaker driver. An open input port keeps the pull of its type; one joined to a net that may be z is refused |
| names | a name that two things would have (an escaped identifier spelled like an element or a block's variable) gets a suffix |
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

`check.sh` simulates every golden of `tests/rtlil/` and 60 random designs beside `--run`, and with Yosys installed proves the goldens
equal to `read_verilog` of the source. Beyond that, December 2026, Yosys 0.72:

| what | result |
|---|---|
| random designs beside `--run`, more than 1,200 | no difference that is not explained above |
| random designs through Yosys, 100 | all synthesise; 96 equal, 4 out of time |
| RV32I system (`tests/bench/rtl`) | simulated for 12,000 steps running its program; its parts proven equal; as a whole the proof runs out of memory |
| the conformance suite's Verilog | of the designs that are no test benches 146 simulated without a difference, 10 differ for a known reason (registers that a timing check writes, a latch made of gates) |
| 50,000 lines, 28,701 cells | 0.21 s of processor time |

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
