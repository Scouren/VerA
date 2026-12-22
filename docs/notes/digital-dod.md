# The digital simulator's fast paths

The kernel in `src/dig` runs a design for `vamsc --run` and inside every program that
`vamsc --emit=exe` makes. Three layers sit on top of its event queue, each exact with respect to
the one below it, and each switched off by an environment variable:

| layer | files | off |
| --- | --- | --- |
| static schedule | `dig/plan.h`, `src/dig/plan.cpp`, `planrun.cpp`, `unroll.cpp` | `VAMSC_DIG_PLAN=0` |
| component kernels (programs only) | `src/backend/digital_cycle.cpp`, `src/dig/cycle.cpp` | `VAMSC_DIG_CYCLES=0` |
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

## Next

1. (done: fuzzing against `VAMSC_DIG_PLAN=0`, with several clocks and gated clocks)
2. Threads: measure on an idle machine; share the components out too (a heterogeneous design has few
   tiles each); one-cycle calls of observed benches stay on one thread.
3. Narrower lanes: one wide value sets the element size of a whole kernel.
4. Heterogeneous designs (`dig-soc`): adders recognised from gates, small shared components as lanes.
5. Start-up: `gates:64` spends most of its run reading an 8 MB image; the planner allocates per instance.
6. The event path that is left (no plan, or refused processes): smaller records, prefetch, resuming
   waiting threads in batches. None of this has been tried.
