# Verilog nobody tuned for, in the kernels

The component kernels (`digital-dod.md`) were made with a few designs in mind. This is what kept others on the event queue,
and what was done about each cause. The designs are `tools/digital_untuned.py`; `tools/digital_race.py --set untuned|tests`
runs them, and 40 of Verilator's own tests read in place, against Verilator built with g++ and with clang (the better one
counts), and says for each the ratio, how often a kernel was entered, and whether the outputs agree. Never entered, or
different, is a failure.

## A process that has not run yet

`Plan::Mode::Never`: when the design is closed (`Kernel::closed`: no VPI, no libraries), a process whose events cannot come
(a module nobody connects, a clock tied to a constant) is out of the schedule. Others that have not run may run later: the kernels
are entered beside them, and left before their first run (`Kernel::mayEnter`, `CycleRun::wakes`).

## System tasks

A clocked process with a system task stays in the groups, as a batch of its own after the others in source order. The kernel
runs its registers; a check before the cycle says whether the cycle comes to a system task (`check` returns 2). Then

* a flow says itself which ones it comes to, with the values of the arguments (`vd_say`), and `Kernel::say` prints them in
  the order in which `--run` does;
* lanes leave the kernels for that cycle.

`$finish`, `$stop` and file output take the same way. Logic that prints runs by events, as often as it is evaluated.

What a process of a kernel prints comes at its turn in the group (`Kernel::say`), its cycle later. If something outside writes one of the
kernel's variables with `=` in between, the kernel gives the cycle back and `Kernel::runPendingInCells` runs the bodies
on `vals`: without their system tasks, which have been carried out, and of the group whose turn it is only the processes that came before.
(Both were wrong until benches 11062: lines printed twice.)

## `=` in clocked processes, loops, case tables

* Elements and bits written with `=` count one by one (`writesFirst`): an array that a process writes before it reads is its own
  variable (`Class::Local`, up to 64 words), a larger one a memory whose reads see the writes before them.
* A loop is written out if the body then has at most 4,096 statements; longer ones, and those of open length, are kept as loops in a flow (`backJump`). A
  body without loops has no limit: a ROM of 4,096 words is a table.
* A `case` over constants with constant results is a load from a table, sparse ones and `casez` too (`FlowBody::tableOf`).

## Logic that several parts read

`Flow::findShared`: a unit of logic is evaluated once and kept in the state when that costs less than evaluating it in each
part that reads it: `cost * (readers - 1) > 8 + 4 * values + readers`. Blocks of `always`, reads at a variable index and
FIFO outputs count too. The unknown bit lies beside the value, so the fast version goes on until somebody reads it.

## Nets that several drivers share

`Planner::lowerTristates` gives each `assign` of such a net a net of its own and puts them together with one more assignment, whose
expression is `EOp::Resolve`: pairs of a value and an enable (of a `bufif` or `notif`; an `assign` has none and lets go by its value z).
Per bit: a strong 0 or 1, and, from an unknown enable or an x, "perhaps one": the result is a value if nothing contradicts it, z if
nobody drives, else x. All drivers have to be strong, without delay, on the same bits; nobody may ask for strengths (`%v`, a dump,
a `bufif`'s net passed on by a port to one with other drivers): those nets stay with the event queue's resolution. The
fast version of a flow tells z apart up to the resolution (`exZ`), elsewhere a z counts as unknown.

A select of all the bits of a net at a port, `.q(q[W-1:0])`, is the net: the port is collapsed as it is for `.q(q)`.

## Latches, and loops of the logic

Their value hangs on what it was, so they have to be evaluated for every settled state, once inputs or registers have changed, and
in the order of the sweep: another order can let a glitch through a latch that is closing. The plan sweeps a latch like other logic
(`Plan::Keep::Latch`; not an array, or a variable that a thread writes later) and says which units are in a loop (`Plan::loops`).

A design with such logic (`Design::settles`) is one component, a flow with parts. Every latch and every unit in a loop has a place in
the state; at the entry and at the exit it goes from and to `vals` (`vd_field::Held`). `Flow::settleLogic` runs the marked logic up
through the units, and again while any is marked, as `Kernel::runSweep` does; units stand in one part only if none reads
another. `edges`, which looks for the edges of the design's own clocks after every change of an input and after every cycle, settles
the logic first: so the hooks that such clocks have in the runtime, the compiled loops and the windows serve latches as well.
Nothing is settled between the registers and what else changes in that time step (`vd_component::edges`, 2). A loop that never
settles ends the run as under `--run` (`vd_stuck`).

A design that gates its clocks has more groups than a mask has bits. With more than 32 (`Plan::wide`) those that only clocks of the
design's own wake are numbered last; from the 32nd on they share the last bit, and the state says which are meant
(`vd_component::wokenAt`, `Kernel::groupBit`).

`latch:16` 10,583 -> 300 ns, `latch:64` 34,900 -> 1,511 ns.

## Which form: a trial run, and prices

The forms are lanes (equal components side by side, every statement carried out), a program in parts (each runs when something it
reads has changed) and a program in one piece. Sizes do not tell which is the cheapest: `fir:64:4` and `idle:64` are equally large; in
the one everything moves in every cycle, in the other a seventh. So `--emit=exe` runs the design for a moment before
it makes the code (`src/run/digital_trial.cpp`): 1,024 time steps or 1.5 million statements and changes, whatever comes first. It
notes in which steps each object changed, how often each statement ran, and how often a predictor with a table missed
a branch. The budget counts work, not time: the same source gives the same code. Nothing is printed, no file is opened except
the regular one that a `$readmem` names with a constant, `$finish` ends it, and what it finds changes the form of the code alone.
`VAMSC_DIG_TRIAL=0` leaves it out; then, and for libraries, the old size limits hold.

* A part stays by itself if `share * (cost + 50) + 2 + min(share, 1 - share) * 80 < cost`, in instructions, where
  `share` is the share of the cycles in which something it reads changes. The others of its clock become one part (`Flow::joinBusy`).
  If all that saves less than 200, the component is one piece.
* One lane against a program: 1.5 times the text against what the statements that ran cost, plus 80 for each missed branch and 160
  because its registers go from one cycle to the next through memory (`cpu:1`: 8.7 ns as a program, 4.5 as a lane).
* Several lanes against as many programs: the instructions of the lanes' trial code (`Emitter::price`; a vector counts by its
  registers, a gather six per element), once and a half if they have to look first whether they may stop.

`VAMSC_DIG_STATS=1` prints the prices, 4 those of the parts.

A body of more than 100,000 instructions stays on the event queue (`Flow::kMostCode`): LLVM takes minutes for one. Functions written out at every
call make them (functions 13080: with a latch in the design all logic that keeps a value is the kernel's, 10 -> 86 s to compile; 10 s again).
Busy parts are joined up to 12,000 operations of text.

The second cause weighed more: a kernel of more than 8,000 instructions was cut into functions of 128 (`llvm_split.cpp`, made for the
straight code of analog models), and every value that crossed a cut went through memory: 7,862 instructions a cycle for
`ooo:16`, 2,875 as lanes. A kernel is many short blocks, and LLVM's time hardly grows with it: the fast versions are cut from
150,000 on. The slow ones take most of the compile time (`wallace:40` 51 s whole, 10 s cut): they are cut from 40,000 on, into 2,000 each. A
design with a register that never gets a value stays in the slow one for good (`xr:128`).

ns per cycle, before -> after: `fir:64:4` 954 -> 157, `wallace:16` 982 -> 181, `ooo:16` 602 -> 129, `ooo:64` 2,581 -> 247,
`xr:16` 179 -> 81, `xr:128` 2,024 -> 959, `busy:512` 1,152 -> 437, `rv32:2` 329 -> 115, `rv32:4` 420 -> 202.

## Net arrays and knots

* An array of nets is swept as a whole or not at all: the kernels class variables, not elements.
* What the plan makes of an assignment with a function depends on the elements of an array that it reads, if all indices are
  constants; before, a value for one element of an array made of another was a loop through the array. An `always` block of the
  source depends on all of the array: its first run comes with any change.
* `Kernel::touch` evaluates nets that hang together in the order of the sweep; reading one may add to the lists it walks.

## Tests

`tools/digital_fuzz.py --kind habits` (system tasks, unused modules, `=` to arrays, open loops) and `--kind buses` (nets
that several drivers let go of, latches); `tests/run/digital_{never_runs,prints_in_kernel,own_arrays,case_tables,net_arrays}.v`;
`unittests/test_digital_trial.cpp`.

Logic that a process reads for a print is evaluated on the state before that process's own writes and stays; the writes are undone
(`Kernel::touch` under `CycleRun::dry`; before, both were undone and a later reader got the old value: habits 12108). A view of a
design with latches takes from the state only what hangs on its past: of other logic the parts have kept only what they read (habits 12043).

A clock that the logic makes may wake processes that are in no kernel: `Kernel::runDirect` runs these too (clocks 14018; they were
passed over whenever the bench's write ran without the event queue).

## The batch of a library

`BatchGen` (`batch_init`, `batch_eval` of `vams_digital`) stays: component kernels are the lanes of one design, four-state, in a state
of their own; a library's host has n copies of the whole design in an array that it lays out and strides itself, and a component
kernel never sees more than one of them. `tests/host/digital_batch.cv`, 1,024 copies: 38 ns a copy and cycle, 1,341 ns through `run_until`.

## What is still on the event queue

* Tri-state nets with strengths, delays, pulls or switches; latches that are arrays, or that a thread writes.
* `**`, `<= #1`, logic that prints, a register that leads to a variable somebody waits for when it is assigned several times a cycle.
* A library is made without a trial run: its form is chosen by size.
