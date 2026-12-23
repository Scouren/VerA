# The digital simulator's fast paths

The kernel in `src/dig` runs a design for `vamsc --run` and inside every program that
`vamsc --emit=exe` makes. Three layers sit on top of its event queue, each exact with respect to
the one below it, and each switched off by an environment variable:

| layer | files | off |
| --- | --- | --- |
| static schedule | `dig/plan.h`, `src/dig/plan.cpp`, `planrun.cpp`, `unroll.cpp` | `VAMSC_DIG_PLAN=0` |
| component kernels (programs only) | `src/backend/digital_cycle.cpp` (lanes), `digital_flow.cpp` (one after the other), `src/dig/cycle.cpp` | `VAMSC_DIG_CYCLES=0` |
| observed cycles (programs only) | `src/dig/ondemand.cpp`, `Express` in `src/backend/digital_codegen.cpp` | with the kernels |

`VAMSC_DIG_STATS=1` prints, when compiling, the components, why a process is in none and what
became of each loop of a bench; when running, how often components entered and stopped.

## The static schedule

`Kernel::buildPlan` sorts the processes of a design:

* **sweep**: continuous assignments, gates without delay (lowered to assignments) and `always @*`
  blocks, in the order of their dependences, a dirty bit each. Units that lead to a variable
  somebody waits for (`Plan::queuedUnits`) keep an event each, because their order can be seen.
* **groups**: clocked processes with one edge list and non-blocking writes only, run by one event.
* **exact**: clocked processes that also write with `=`: one event each, in source order.
* **threads**: everything else.

A thread always finds the combinational logic settled: of the orders 11.4.2 allows, the one in
which nobody sees logic halfway.

Forces, procedural continuous assignments, SDF annotation, `$dumpports`, Verilog-AMS driver access
and VPI applications switch the plan off for the whole design.

## Component kernels

Clocked processes that share variables form a component. Components of one shape, constants
aside, are the lanes of one kernel, whose state is packed in tiles of W lanes. A kernel is two-state
and exact: it starts only from a state without x or z, a check runs before a cycle that could write
one, and then the four-state code takes over (`leaveCycles`), with an exponential back-off.

* One-bit registers of a flip-flop module per bit are packed into words (`Pack`).
* Memories of at most 16 words are registers; larger ones use gather and scatter, with a plane for
  words never written.
* The loop is split on the most used one-bit input that all lanes share (usually the reset).
* A clock loop that nobody watches runs K cycles per call (`clockWindow`).

* `VAMSC_DIG_THREADS=N` shares the tiles of long runs among N threads (default 1): only windows, where
  threads meet once per call. The results are the same for any N.

A process is refused, and runs on `vals` beside the kernels, when it writes a variable that a thread reads
with `=`, a memory that another kind of process writes, or a watched variable several times a cycle.
Designs with a value change dump, and libraries (`--emit=shared`, mixed-signal halves), have no
kernels.

## Components without equals

A component that has no equals, a value of more than 64 bits or a clock of its own is not worth lanes.
`src/backend/digital_flow.cpp` compiles it as a program (a `flow` in `vd_component`); `digital_flow_body.h`
makes the code of statements and logic, `digital_design.h` is what both kinds of kernel know of a design.

* **Not the small ones** (`kCompact`, under 900 expressions): the lanes' code with one lane keeps their registers
  in the processor. Instructions for 2,000 cycles of `dig-soc:1` as lanes and as a program: 2.71 M and 1.99 M at the end only,
  3.65 M and 4.40 M observed, 3.74 M and 5.25 M observed and driven. The limit lies between two designs, no more.
* **Registers stay in memory**, branches stay branches. Registers as SSA values over the cycle loop, and all
  arms computed and selected, were both tried on `rv32` and were slower: spills and copies, and work a
  branch would have skipped.
* **Two versions.** The fast one keeps one bit `u` per value, "some bit is unknown", and gives a cycle up
  when that reaches a register, a memory or a decision; the state is then what it was. The slow one has both
  planes of everything and never stops. `tick` changes between them, so an x no longer sends the component back
  to the event queue.
* **Parts.** More than `kWhole` of cost, or several edge lists: a part per module instance and edge list.
  Parts write their registers in place, so who reads a register runs before who writes it (`arrange`); where parts
  go round in a circle, some new values wait beside the state (`shadows`, `commit`). What changed marks its readers, a bit
  each in words that `step` scans; an unmarked part is passed over. A part with a branch that is seldom taken (`findGuard`)
  is not marked by what only that branch reads. Logic that several parts read is evaluated once when it costs enough.
* **Unknown bits by part** (`dimAt`): a part runs its slow version as long as something it reads or writes is unknown, so
  an x that never goes away costs its readers alone. Inputs may have unknown bits too: their planes lie before the
  uniforms (`uniforms[-1 - n]`), and the component stays in its kernel.
* **A `case` as a table** (`lookUp`): a constant for every value of the selector, into one variable, is a load. Without a default
  it keeps its value while the selector has unknown bits (`Plan::holds`): if it hangs on the registers alone, it has a place
  in the state (`vd_field::Held`) and is evaluated for every value they take. Else, and for true latches, it is
  evaluated by events, with all that leads to it.
* **Functions and tasks** are written out in the processes and assignments that call them, and loops too (`dig/rewrite.h`), when what
  they do depends on their arguments alone.
* **Clocks of the design's own** (dividers, gates): `edges` compares them with what they were and says which
  groups they wake; a window follows them without the event queue. The plan has changed for `--run` too: such
  a clock moves when the logic has settled, and its groups run after the sweep that is pending
  (`Plan::Group::derived`, `Plan::observed` = 2).
* The plan takes values of up to 4096 bits (`kWidest`); its masks then have a bit for every `grain` of bits.

`VAMSC_DIG_FLOW` when compiling: 0 lanes alone, 2 to 4 for tests (see `tools/digital_fuzz.py --help`).

**No machine code for what a kernel alone runs** (`idle` in `digital_cycle.cpp`): where every clocked process is in a flow,
nobody else writes what the flows hold, and one clock wakes them, the design cannot leave its kernels after the first
cycles. The interpreter does those; the bodies and expressions are not compiled, which is half of the compile time.

`VAMSC_DIG_STATS=3` when compiling says why logic or a process runs by events.

## Observed cycles

A bench that reads the design every cycle must not bring the whole state back to `vals`, nor go
through the event queue. While all components are in (`CycleRun::hide`):

* **Cells on demand** (`Kernel::touch`): a cell is computed when it is read, from the tile or from the
  logic behind it. The third time, the way to it is kept as a `Recipe`.
* **Views** (`Emitter::view`): nets that others read and whose logic lies in one lane are computed by a
  function of the kernel, for a tile at a time.
* **Quiet stretches** (`quietWait`): nothing is scheduled before `quietUntil_`, so a delay moves `now`
  and runs the woken groups directly. The queue is told by `endQuiet`, from `schedule`.
* **Express loops** (`Express`, `vd_loop`): a loop of a bench is compiled a second time with the kernels
  in it: its variables are values, a delay calls the kernels of the edges before it, a read of an
  output calls its view. Whatever it cannot do (an x on an input, a system task, another event
  before the end of a delay) leaves to the ordinary body at that statement (`loopLeave`).

* **Fused benches** (`digital_fuse.h`, `dig/fuse.h`): a bench of several threads and `always` blocks, with the clocked processes that no
  kernel has, becomes one function with a small event queue of its own, in the order of the kernel's. A statement it cannot do
  leaves to the ordinary body, and the function is tried again later.

What must stay as it is: the inputs that the logic goes by are those of its last settling
(`CycleRun::before`, `vd_loop::before`), and a component whose group ran keeps the inputs it had then
(`loadExternal`), even when another component reads newer ones.

## Start-up

A program reads its tables from an image. Vectors of plain structures are copied whole; the drivers
of nets and the knots between them are found when first asked for; and the program has an allocator of
its own (`runtime/vams_dig_program.cpp`: free lists by size). The compiler defines `operator new` in the module
that has `main`, so libraries keep their host's.

## An LLVM 18 miscompile

With AVX-512, `select(m, (a & ~C) | (b & C), a)` over 32- or 64-bit elements becomes a masked
`vpternlog` with C inverted. `avoidMaskedMerge` (`src/backend/llvm_compile.cpp`) rewrites it before code
generation. A link with `--lto` generates code in the linker and is not covered.

## Checking

`tools/digital_fuzz.py --vamsc build/vamsc --seeds A..B` writes random designs and benches (clock
loops, benches that read or drive every cycle, watchers, pokes) and compares the program with
`--run`.

`vamsc-bench --source dig-<kind>:N:CYCLES` prints the benchmark designs; `dig-obs-<kind>` reads the output
every cycle and `dig-drv-<kind>` also drives an input.

## Where a deviation could hide

No difference is known. What the checks do not cover:

* Since the audit by clause (`docs/conformance/ieee1364-audit.md`) the fuzzer also runs the event queue
  alone, and `--kind exprs|clocks|races` judges by `tools/verilog_model.py`, which knows only the standard:
  several, gated and derived clocks, wide values, memories, reals, writes from outside in mid-cycle, force and
  release, and races, whose results must be reachable by some order of 11.4.2. No difference was found.
  Not in the generators: latches fed by two changing inputs, tri-state buses, module paths.
* Every difference it found lay where two groups run at one time while a bench or an `always` block writes
  their inputs with `=` (`netLater`, `fresh`, the shared `uniforms` in `src/dig/cycle.cpp`). Look there first.
* `--lto`: the LLVM 18 miscompile above is not worked around in code the linker generates.
* A runaway without delay in an express loop is found by a coarser count, so the statement that the
  diagnostic names can be another one of the loop.

## Against Verilator 5.054

`tools/digital_race.py` compares speed and checksums; `tools/digital_rtl.py` makes the designs that lanes do not
suit. One thread, x86-64 with AVX-512, load average 5 to 7 (expect tens of percent of noise), Dec 22:

| design | before `digital_flow.cpp` | after | Verilator |
| --- | --- | --- | --- |
| `rv32` (RV32I pipeline, caches, UART, timer; runs a program) | 16.0 M cycles/s | 28.8 M (3.6x) | 8.0 to 8.2 M |
| `obs-rv32` (output read every cycle) | 2.8 M | 4.1 M (**0.5x: slower than Verilator**) | 8.0 to 8.2 M |
| `mix:1:60` (60 different blocks, 3 clocks, 3,800 lines) | 0.069 M | 2.8 M (1.5x) | 1.8 M |
| `mix:1:250` (14,900 lines) | 0.0047 M | about 0.32 M (about 1.07x, a tie) | 0.27 to 0.30 M |

`mix:1:700` (40,400 lines) has not been run. The lanes' leads (7 to 400 times) hold for many equal copies only.

## Next

1. **The observed loop** (`obs-rv32`): the bench's loop is left to the ordinary body at the read of `q`
   (`VAMSC_DIG_STATS=1` says "left to the body"). Find why the view is not used there, then call `tick` directly:
   `run` costs a wake-up and a cascade check a cycle. When that is faster, lower `kCompact`. Loops with a gated clock are not compiled with the
   kernels at all (`CycleTables::closed`, `FlowKernel::outside`): the loop would have to ask `edges` when it
   writes an input.
2. **Activity**: count how many parts run per cycle on `mix:1:250` (nothing prints it yet). Inputs that change
   every cycle mark parts whose `if (valid)` then does nothing: test that condition before the call. Commit
   and evaluation walk the marks twice.
3. **Code size**: `mix:1:250` makes an executable of 31 MB and takes 14 s of CPU to compile. The slow version doubles
   the code; bodies and expression functions of processes the kernels run are compiled as well. Equal
   instances could share a part's function (`Canon`), with their places as an argument.
4. **`mix:1:700`**: build time, instruction cache, then speed.
5. **Threads**: tiles are shared out for lanes only. A flow needs its parts in macro-tasks. Never measured on
   an idle machine.
6. **Limits to lift**: 32 edge lists in a design (an own clock per instance makes a list each); a clock divider written
   with `=`; a memory with two writing blocks (both run as `exact`); a sweep that comes while a cycle waits
   makes a design with a gated clock leave its kernel; value change dumps; an equal instance inside a large
   component gets no lanes.
7. Narrower lanes, adders recognised from gates, bit slices, a flat image without copies at start-up, and smaller
   event records with prefetch: not begun.
