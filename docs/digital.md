# Verilog: elaboration, the event kernel, compiled programs

`vera --run design.v` elaborates a design and simulates it in place. `vera --emit=exe design.v` makes a program that prints
the same. Both run one simulation kernel; the program has machine code for the statements and, for most clocked designs,
component kernels that bypass the event queue. This file says which layer does what, the rules that keep them equal, and what
was measured. The rules of the standard, clause by clause, are in `docs/conformance/ieee1364-audit.md`.

```
 syntax tree ── src/elab ──> elab::Design ── src/run ──> tables of dig::Kernel ── src/dig ──> --run
                                                             │
                                                             └─ src/backend/digital_* ──> image + machine code ──> program
```

## Elaboration (`src/elab`, `include/vams/elab`)

`elab::Elaborator` builds `elab::Design`: scopes, declarations, parameters with their final values, items, port bindings,
user-defined primitives, and bound expressions. It knows nothing about simulation. Its clients are the simulator (`dig::Sim`), the
RTLIL output, the flattener of analog hierarchies and the insertion of connect modules.

* `design.scopes[0]` is the root. A scope is a module instance, a generate block (`name[3]`, `genblk<n>`, 12.4.3), a named
  block, a task or a function.
* A parameter knows where its value came from (default, override, `defparam`); its type follows 4.10.1.
* Every node of a bound expression has its width and sign by 5.4 and 5.5; `EOp::Resize` marks where a context extends an
  operand. Later stages read sizes there and never from the syntax. Shift amounts, exponents of `**`, parts of a
  concatenation and conditions are self-determined; a real operand makes the node real.
* A value has two planes, `a` and `b` (`base/logic.h`): 0 is 00, 1 is 10, z is 01, x is 11. The operators are `lv::` functions.

## The kernel (`src/dig`, library `vamsdig`)

`dig::Kernel` is the stratified event queue of clause 11 with nets and strengths, primitives, switches, module paths, timing
checks, system tasks, dumps and SDF. It is free of the syntax tree: CMake refuses a front-end header there. What a run wants to
know of the source goes through virtual functions (`report`, `nodeText`), which `dig::Sim` answers from the tree and
`dig::ProgramKernel` from tables in the program. VPI works the same way (`vpiChanged` and its kin, under `Kernel::vpiOn`).

The run gets a stack of 512 MB, because functions and tasks recurse on it. `VERA_DIG_STATS=1` prints how a run or a
compilation went; 3 says why something is done by events.

### The event queue

What the static schedule does not take, and everything with `VERA_DIG_PLAN=0`, is run by events of 32 plain bytes (`dig/event.h`). `dig/event_queue.h` keeps a slot per time: a wheel of
4,096 ticks for what comes soon, a heap for the rest. A value of more than 64 bits waits in `Kernel::wideValues`.

Before the run `src/dig/netlist.cpp` makes a table of *elements*, the assignments and gates (`dig/netlist.h` describes it), and `src/dig/elements.cpp` runs it:

* **What is evaluated.** Expressions of at most 64 bits are flat lists of operations (`dig/flat_expr.h`), where a select at a constant place, of however wide a vector, is one load; most gates and port connections are
  not even a list. The statements that `--run` interprets use the same lists. What has no operation is evaluated from the tree.
* **Where it goes.** A driver whose bits nobody else drives writes them into the net. Strong drivers that overlap are resolved over their own bits. Nets with strengths, pulls, wired logic, net delays, switches or a
  force go through `Kernel::resolveNet`, bit by bit where only bits have changed.
* **Who is told.** Elements that read one object have consecutive numbers, so one event wakes a range of them, and one event brings the values of a range. Of these only those that read a changed bit are evaluated. The others
  keep the turn that they are given, because if their own bits change before it comes, it is their place in the queue.

The last point is a promise: the order of events within a time step is the one that an event per evaluation would give, also where 11.4.2 leaves it open. `tools/digital_fuzz.py --kind events` writes designs that print it. With a VPI application,
and with driver access of Verilog-AMS, every element is evaluated the general way, as `Element::General` is.

An overtaken value (inertial delay, 6.1.3) stays in the queue and does nothing when its time comes: taking it out could take out a time step that `$monitor`, a dump or the VPI would have seen. A net that takes a value and gives it back within one time step starts such a delay again in the event queue, and not in the plan, which evaluates it once; the standard leaves that open (11.4.2), so the two may differ there.

### Time 0

The standard leaves the order open in which processes start (11.4.2). Ours is Verilator's (`Sim::orderProcesses`, `Kernel::start`; `tests/run/digital_start_order.v`):

1. nets, continuous assignments and primitives settle;
2. the values of declarations (`reg a = 1;`), which nobody sees as a change or an edge;
3. every `always @(...)` begins to wait, wherever it stands in the source, so that it sees what an `initial` sets;
4. the `initial` blocks, in the order of the source;
5. logic runs once, if something that it reads has a value by then: `always @*`, and an `always @(list)` without edges that names all that its statement reads and only computes with `=`. Without this a block on a
   constant input would leave x for good. To the standard it is the change from x to that value, seen by a block that waited already;
6. every other `always`: `always #5 clk = ~clk;`, `always begin @(posedge clk) ... end`.

One thing is not Verilator's: a variable is x before `initial rst = 0;` and 0 after it, which is a `negedge` (Table 9-1), and an asynchronous reset that is over before the first clock depends on it. Verilator's variables are 0 from the
start, so it needs no such edge, and counts it only when asked to (its option `x-initial-edge`). The event control of an analog block begins to wait after the `initial` blocks: the first value of a variable is no event to it.

### The static schedule

Before a run `Kernel::buildPlan` sorts the processes (`VERA_DIG_PLAN=0` switches it off):

| | |
|---|---|
| sweep | assignments, gates without delay and `always @*`, in the order of their dependences, with a dirty bit each |
| groups | clocked processes with one edge list that write with `<=` only: one event for all |
| exact | clocked processes that also write with `=`: one event each, in the order of the source |
| threads | everything else |

A thread always finds the logic settled: of the orders that 11.4.2 allows, the one in which nobody sees it halfway. What a unit of
logic keeps from its last run is one property (`Plan::Keep`: nothing, while a selector is unknown, a latch, a list that leaves something
out), and whoever wants its value although nothing it waits for has changed asks `Kernel::whenWanted`: evaluate it, recall what the component
holds, or leave it. The generators ask the same of `Design` (`src/backend/digital_design.h`: `holds`, `latch`, `listed`, `sticks`). Logic that writes
with `<=` and is read by something that keeps a value runs by events (`Planner::staysLate`), because a `<=` writes after all that is active (11.3).

The plan is off for a whole design with a VPI application, driver access of Verilog-AMS, SDF annotation or `$dumpports`. While a `force`
or a procedural `assign` holds something, the component kernels below are not entered. `VERA_DIG_STATS=3` says so.

### A saved run

`$save` (Annex C.8, `src/dig/save.cpp`) writes what the run has made of the tables of its design, and `$restart` begins a run that makes those tables
anew, as at time 0, and goes on from there. So a state holds for one design, by a hash of what its statements and its plan say, and for one
version of the format; whether `--run` or a program wrote it makes no difference.

* **It is in the form of the event queue**, which all ways of running understand. The components leave their kernels first, as they do for a `force`, and
  the assignments, gates and drivers get what only the netlist has (`Kernel::tellTables`). What follows from the design and the rest (netlists, recipes, kernels) is made
  again. An event names elements by number, and these are the same in every run of a design.
* **The thread that calls `$save` goes on first**, in the middle of its time step, and nothing settles before it, as nothing did in the run that was
  saved. A process with a `$save` is therefore a thread, never a part of the plan, whose place in a group would be on the stack. In a function there is
  nothing to go on at: it saves nothing, with a warning.
* **Files** (`FileTable::restore`, for the log and the dumps too). A state says paths and contents, and it may be old or somebody else's, so what this run has done
  itself decides. A file that it has opened with `"w"` before it came to its `$restart` is empty already, and gets back what it held; the state has the contents of every written file up to 16
  MB. Any other that is written on must begin as it did then, by its length and its last 4 KB, and is shortened to that; one that was empty then must be missing. A closed one that this
  run has not emptied is not looked at. A dump that has not begun may empty a file whose name the design itself says, or one that is missing. All are looked at before one is changed. Somebody who knows how a file begins can still make a state that shortens it: a state is to be trusted
  as a design is, which can write any file, too.
* **Who adds something that a run keeps** has to put it there. The structures are taken apart member by member, so that one more does not compile, and the size of the
  kernel is asserted.

Every length is checked when it is read, the whole by its hash, and every number that is a place before anything runs (`Kernel::stateFits`).

## Programs (`src/backend/digital_*`, `runtime/vams_dig*`)

`buildDigitalExecutable` elaborates as `--run` does and writes the kernel's own tables, the design and the names into the program (the
image, `src/dig/image.cpp`: one description serves writing and reading). Beside it stands machine code:

* a state machine per process, task and function, and a function per assignment and event expression (`digital_code.h`);
  values of at most 64 bits are two registers, and what the generator does not compile it hands to the kernel (`vd_step`,
  `vd_eval`), so a program can always run everything. Bodies are shared by the instances of a module (`Canon`);
* component kernels, below.

A design of Verilog-AMS has the same digital half in its program, driven by the mixed-signal runner through `dig::KernelHalf`. A
library (`--emit=shared`) is one model per top module with ports to set, run and read (`vams_digital` in `runtime/vams_model.h`), and a
two-state batch for many copies (`digital_batch.h`).

### Component kernels

Clocked processes that share variables form a component. A kernel holds its state in a packed form and runs a cycle as a function call.
It is exact: it starts only from a state it can represent, checks before a cycle that would leave it, and hands back to the
ordinary code then (`Kernel::leaveCycles`), with a growing pause before the next try. `VERA_DIG_CYCLES=0` switches them off.

| form | for | how |
|---|---|---|
| lanes (`digital_lanes.h`) | many equal components, and small ones | one SIMD lane per component; every statement is carried out; two-state |
| flow (`digital_flow.h`) | components without equals | a program in parts, one per module instance and edge list; a part runs when something it reads has changed. Two versions: a fast one with one "may be unknown" bit per value, a slow one with both planes |

Which form is cheaper cannot be seen from sizes: `fir:64:4` and `idle:64` are equally large, but in one everything moves in every cycle
and in the other a seventh. So `--emit=exe` runs the design for a moment while compiling (`src/run/digital_trial.cpp`: 1,024 time steps
or 1.5 million statements; it prints nothing and writes nothing) and prices the forms with what it saw. The budget counts work, not
time, so a source always gives the same code. `VERA_DIG_TRIAL=0` leaves it out.

A bench that reads the design in every cycle must not bring the whole state back. So cells are computed when they are read
(`Kernel::touch`), nets that others read have a function of the kernel (views), a loop of a bench is compiled a second time with the kernels
in it (`digital_code_loops.cpp`), and a bench of several threads, with `fork` and `disable`, becomes one function with a small
queue of its own (`digital_fuse.h`, `dig/fuse.h`; what it cannot do leaves to the ordinary body).

The order of logic, groups and cycle within a time step is written once, in `dig/step_order.h` (`logicSettles`, `groupRuns`, `cycleRuns`, `clashes`).
The event queue carries it out (`KernelStep`, `src/dig/steps.cpp`); a loop of a bench (`ExpressStep`) and a fused bench (`Fuse`) make code
of it. Change it there and nowhere else: when there were copies, a fused bench woke its waiters in another order than `--run`.

### Output

A call that prints is read at its first execution (`ShownCall`, `src/dig/display.cpp`): its formats become pieces (`LogicFormat`, `src/sim/logic_format.cpp`), which are
appended to one text. A program evaluates the arguments itself where it can and hands them over (`vd_show`, `Kernel::Given`), so a loop of a bench
that prints stays in its fast form; the kernels do the same with what a process of theirs prints (`vd_say`). A `$sformat` whose format is no constant is read every time.

A dump (`src/dig/dump.cpp`, the lines: `vcd.cpp`) compares the state of the kernels with what it was at the end of the last time step, by vectors, and takes the changed
values from there (`dump_values.cpp`); when some component is out of its kernel, each variable is compared with the last value written. A thread that is all there is
sees to the end of its time steps itself (`Kernel::dumpsInPassing`), also from within its loops (`vd_dump`). A clocked block that writes a variable with `=` beside others with `<= #d` stays
outside the kernels if a dump shows that variable, for a kernel takes the whole block d later (16 such blocks: 0.155 s for 0.050 s). To get that back, run the cycle at the edge, and put its registers into the dump d later. Digits of all bases: `src/base/digits.cpp`; a dump's
lines: `dumpLines` of `src/simd`.

What still runs by events: strengths, tristate nets with pulls or switches, latches that are arrays, bodies of more than 100,000
instructions, clocked primitives without a delay whose output wakes something beside a `<=` or is there for a `#0` (`udp_plan.cpp`), and designs with
delays that do not fit the next section.

### Delays of the design

`assign #1 y = a;`, gates with delays and module paths (clause 14) are events on the queue. In the kernels they are logic without a delay, and a
time step is done at once, to its end (`Kernel::settledStep`, `src/dig/settled.cpp`; as code: `Gen::settleExpress`, `digital_fuse_settled.cpp`): the
clocked processes take what was there before the clock moved, then the logic gets its last values. That is right when nobody can tell:

* *Now*: nothing is on its way, and nothing happens for longer than the longest way through the design plus the largest limit of a timing check
  (`Plan::Delays::reach`). In a loop of a bench or a fused bench it is enough that no clock moves in that time and that whatever the bench looks at
  has arrived (`looks`): `@(posedge clk) #1 a = ...` is common. Else the step is left to the events, from the state before it; module paths and timing
  checks then find that everything has been as it is for long (`Kernel::unsettle`).
* *At all* (`src/dig/plan_delays.cpp`, once, by the times at which a change of each input arrives): every edge that wakes a clocked process, asynchronous sets
  and resets and the edges of sequential primitives too, comes over one way of the logic, so no pulse can; what such a process reads changes later than its
  latest clock arrives; every timing check keeps its distance.

Refused, with the reason under `VERA_DIG_STATS=3`: latches, waiting for a delayed net (event controls, `$monitor`, named events that such logic triggers), clocks out
of registers or of several ways, `$skew` and its kin, net delays, switches, loops through delays. Dumps, forces and VPI keep the events while they are there. Two inputs that both wake
something and change at one time, or an input that may overtake the clock it changes with, send that one step to the events. While a design with delays runs by events, none of
it is in a kernel.

### Equal instances

Where many instances repeat and are wired to each other, the design is one component, and its flow is cut along the instances
(`digital_flow_twins.cpp`, from a cost of 30,000 on). Two parts are equal if their text is, up to which variables they name and the values of constants. The function is made
for the first. Registers, logic and shadows lie in one order in all of them, so a place is the same distance from the first one's for everything that belongs to one part: the
function gets a row of a table with a distance for the part itself and one for each neighbour, the marks it makes, and the constants that differ. 256 routers are 16 kinds.
Smaller designs fit in the processor's cache without: a 4x4 network would run 1.4 times as long. `VERA_DIG_FLOW=6` cuts every design so, for tests;
`tools/digital_fuzz.py --kind meshes` writes such grids.

What only somebody outside looks at, under a dump every net, is computed by functions of its own, the views (`Flow::cutViews`), which were 40 to 90 % of the code of many designs with a dump.
Equal ones are one function with a row in the same way, in designs of any size, unless they are small beside their row (`Flow::viewFunctions`).

Nets that hang on the same registers and inputs are one view. Under a dump the logic of one net is under many others, and a view reads the nets of other views instead of
computing them again (`FlowBody::lent`). What is under a net hangs on no more than the net itself, so "the one that hangs on less comes first" is an order without circles. Who runs
a view runs those before it that it needs (`vd_component::needs`, `eachNeeded`; in a loop of a bench `Gen::lookFunction`).

### Decisions that were tried the other way

* Registers of a flow stay in memory and branches stay branches. Registers as SSA values over the cycle loop, and all arms computed
  and selected, were slower on `rv32`: spills, and work that a branch skips.
* A kernel is cut into functions late (from 150,000 instructions on). Cut at 8,000, as analog models are, every value that crosses a cut goes
  through memory: `ooo:16` 7,862 instructions a cycle instead of 2,875.
* A packed bus (`addr[i * 32 +: 32] <= ...`) stays one variable. One variable for each word gained nothing: `axixbar` 1,555
  instructions a cycle instead of 1,536.
* Long loops are not written out: a body of at most 4,096 statements after unrolling, else the loop stays.
* A program reads vectors of plain structures from its image as they are, and has an allocator of its own (free lists by size); a library
  keeps its host's.

### Where what is

| | |
|---|---|
| `src/dig/planner.h` | what the planner knows, and the order of its files: `plan_rewrite.cpp`, `plan_nets.cpp`, `plan_reads.cpp`, `plan_modes.cpp`, `plan.cpp` (who may share a variable), `plan_order.cpp`, `plan_delays.cpp` |
| `src/dig/planrun.cpp`, `steps.cpp`, `cycle.cpp`, `ondemand.cpp`, `fuse.cpp` | running the plan: marks and the sweep; a time step; components in and out; cells on demand; a fused bench |
| `src/backend/digital_cycle.cpp` | which components there are, in which form, and their tables for the run time |
| `src/backend/digital_lanes.h`, `digital_flow.h`, `digital_code.h`, `digital_fuse.h`, `digital_batch.h` | the two forms of a kernel; bodies and expressions; a bench as one function; a library's batch. Each names its files |
| `src/backend/parity.h` | exclusive ors of five and more bits of one word become a mask and a count of bits |
| `src/backend/bits.h` (`bits.cpp`, `bit_tables.cpp`) | words that the source builds bit by bit (decoders, scramblers, CRCs, priority encoders) become operations on whole words, and what is long and hangs on at most nine bits (an arbiter) a table |

Some functions stay long on purpose. The operators of the three generators and `Kernel::step` are a `switch` with a case per operator.
`Kernel::fuse` and `Kernel::clockWindow` are one sequence of conditions under which a fast way may be taken, each with an early way out;
`Kernel::makeRecipe` is one recursive walk over what a cell depends on; `Planner::lowerTristates` and `splitVectors` rewrite all tables in one
go. In pieces, the state they share would have to be handed on and the order of the tests would be out of sight.

## Checking

`vera-test --exe-vs-run` runs every source through both ways. `tools/digital_fuzz.py` writes random designs of several kinds; for
`exprs`, `clocks` and `races` the judge is `tools/verilog_model.py`, which knows only the standard and accepts any order that 11.4.2 allows; for
the others the event queue alone judges the schedule, and `--run` the program. `moments` puts all that ordinary Verilog has side by side and lets no
process read what may change when it wakes, so that the standard leaves one result (`tools/digital_moments.py`). `delays` writes netlists of cells with
specify blocks beside RTL with `#d`, looked at before and behind every arrival (`tools/digital_delays.py`). With `--save` the design of any kind is
saved somewhere on its way, by `--run`, the queue and the program, and each goes on from the files of the others; the kind `saves` has open files, monitors,
forces, charge, switches, paths, queues and the like (`tools/digital_saves.py`). A reading of 11.4.1 where both are right and may differ: a
declaration's first value and an `always` that begins at time 0.

## Speed

`tools/digital_race.py` compares with Verilator 5.054, built with g++ and with clang (the faster one counts), and checks that the outputs agree.
December 25, 2026; one thread; two cores with AVX-512, load 1 to 6; output read every cycle; 119 designs (`tests/bench/blocks`, generated
ones, 40 of Verilator's own tests):

| | |
|---|---|
| faster than Verilator | 100 of 119; median ratio 3.3 |
| best | `uart_d1` 75, `tb_uart` 12.7, `math_vliw` 11.2 |
| processors | `rv32` 48 ns a cycle against 103, four of them 241 against 326, `cpu8` 16 against 60 |
| 60 different blocks, 3 clocks (`mix:1:60`) | 132 ns against 517 |
| slower | path delays (`netlist` 0.0006) and `assign #1` (0.42), both before they had kernels, dumps (0.61 to 0.91, December 30; what is left is mostly nets that only the dump looks at, and the file), a mesh of routers (0.52), latches (0.62), single bits of block variables (`eccmem` 0.50) |
| compile time | below Verilator's with g++ but for `idle:256` (33 s against 23) and `mix:3:120` |

`tools/digital_speed.py` counts instructions of 33 programs, short and long, in `check.sh` (`tests/bench/digital-*.txt`).
