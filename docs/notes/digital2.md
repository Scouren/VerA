# Constructs that no longer send a design to the event queue

`digital-cover.md` tells how the kernels came to run Verilog nobody tuned for. This is what was still refused at the door, item by item.
Sources: `tests/bench/blocks/` (blocks as engineers write them, and benches); the fuzz kind is `--kind constructs`.

## What runs beside the kernels

`VAMSC_DIG_STATS=1` says so when compiling: `beside: 2 of 10 processes, 0 of 17 assignments` (threads that are `always` blocks, processes and
logic with an event each, gates). `=3` names each `always` and why. `digital_race.py --set blocks|benches` fails on a design with
something beside, as it does on one that never entered.

## Dumps and forces

What counts is what is carried out, not what is in the text. While something is held by `force` or `assign`, no kernel
runs (`Kernel::enterCycles`); the start of an override makes all of them leave (`leaveAll`), and its end lets them come back at once
(`mayReturn`).

* A dump that is on leaves the kernels in; what works across time steps (loops, windows, the bench as one function) waits (`Kernel::dumping`).
  `Plan::dumped` names the nets that a `$dumpvars` may show: each gets a view (`findOuts`). At the end of a step the views run,
  and only variables in words of the state that differ from the last step are compared and written (`Kernel::dumpFromTiles`), in the order
  of the file. A loop variable that several blocks of one edge use makes these blocks one (`Planner::join`), so that the dump shows what
  the last one left; blocks of different edges that share one run beside the kernels.
* If a function or task is written out, as below, a dump that is on still keeps the kernels out (`Plan::shows`).

* A dump shows the variables of functions and tasks (18.1.2). A call that is written out gives them their values by `SOp::Show`, which
  only bodies on `vals` carry out; `unrollLoops` leaves it out of the copy that the plan and the kernels go by. The operands of `?:`, `&&` and
  `||` that would not have been evaluated keep it from doing so (`Rewriter::when`). That is right from the first call on, so only
  with a `$dumpvars` that an `initial` reaches before it waits; with a later one calls stay calls (`Planner::dumped`).
* The sweep writes nets, not their drivers. While a net is held its drivers are kept (`keepDrivers`, `driveHeld`), and `resolveNet` does the
  rest. A variable of the logic keeps a force's value after the release until the logic is evaluated (9.3.2): the kernels wait for that
  (`afterForce_`).

## `q <= #d x`

A process has one delay (`Plan::Group::delay`). If nothing happens until it has passed, nobody can tell a write at `t + d` from one at `t`:
the cycle is done at once. Else its event waits (`Kernel::cycleWaits`); what comes in between (another group, a write from outside)
makes the component leave, with the updates due when they were (`Component::firedAt`). `Plan::reach` is how long after an edge something is still
written: with clocks of the design's own, one delay more for each, and only if all delays are one. Loops and windows without the
queue (`quietWait`, `clockWindow`, express loops) are for waits longer than that; a bench of several threads is not fused.

## Tasks, `disable`

What a task does to variables of the module is judged in the block that calls it. `disable` of a block that the statement stands in is a
jump, in a body that never waits (`Rewriter::leaveBlocks`); the unroller lets such jumps leave a loop that is written out.

## Variables that several blocks use

* Two clocks that write one memory: a log per group; two groups in one time step do their writes in the order of the clocks, and if the
  clocks come the other way round the component leaves (`vd_component::ordered`).
* `=` in a clocked block, read by others: blocks of the same edge that share it become one (`Planner::join`), in the order of the text. Blocks of
  other edges may read it if the edges do not come together (`Plan::apart`: then the component leaves). A clock may be made so too: what it
  wakes runs before the updates of the edge. Not in the kernels: such a clock beside one divided with `<=` that wakes a reader
  of the first (`Planner::unseen`; `digital_blocking_order.v`), and a block whose variable a thread uses or writes in mid-step.
* `<=` in `always @*`, and lists that leave something out: the logic goes last in the active events (`Plan::late`), or keeps the
  value of its last run (`Plan::Keep::Listed`, `Flow::listed`).

## Clocks that are bits, wired nets, cells

* `@(posedge c[i])`: the net is taken apart if different clocks write its bits (`Planner::splitVectors`); the kernel follows edges by bits.
  An edge of an expression becomes that of a net with its value (`edgeNets`), unless the value can come and go within a time step (`pulses`).
* `pullup`, `tri0`, `wand`, several drivers: `EOp::Resolve` in place of the resolution at run time, for nets without strengths that matter:
  not what a switch passes on.
* User-defined primitives (`src/dig/udp_plan.cpp`): a table becomes logic or a clocked block; edges count only from situations that can come up,
  and rows for x go when no input can be x after time 0. `--delay-mode=path|distributed|unit|zero` drops or replaces the delays of the
  cells as `` `delay_mode_zero `` and its kin do, whatever the source says.

## State that nobody sees

`Planner::dropDead`: assignments that lead to no output, thread, clock, system task or address go, and unread bits are 0 from the start.
Not with a dump, VPI, or as a library.

## Benches

Tasks with timing are written out in the threads that call them (`Rewriter::inlineTasks`; static, not recursive, never disabled, at most
4,096 statements). The bench's memories are read and written in the function itself; a wait for an output of the design is looked
at after each cycle and sweep (`vd_fuse::kLook`). `fork`, `->` and named events are not: such a bench still runs thread by thread.

## Compile time

LLVM's work on one function grows faster than its size. If instructions times blocks are more than 40 million (300 million for the fast version of a
cycle): `O1` and the quick code generator, in a module of its own; if it has more than 40,000 instructions: three passes only
(`llvm_partition.cpp`). The views of a dump: from 1,500 instructions.

## Expressions, wide registers

`Planner::simplify`: replications by zero go, `2 ** e` is a shift, `x ** 2` to `x ** 16` products. Other powers: a function of the program (flows
alone; up to 128 bits). `$clog2`: leading zeros. `Bits::lo, w` say exactly which bits of a wide register are meant: its pieces no longer
overlap because they share a bit of the mask.

## Found on the way

A compiled program whose fused bench was left in the middle of an `always` block that reads what it writes ran for ever
(`Kernel::fuseLeave`; `digital_block_reads_itself_fused.v`).

A process that waits for the notifier of a timing check never ran if no statement writes that variable, which is how cell
libraries have it (`always @(bad) q <= 1'bx;`): after a violation q kept its value, by `--run` and in programs. The plan now
counts a timing check as a writer of its notifier (`Planner::never`; `digital_notifier_wakes.v`).

A `=` variable of a clocked block that a thread writes in the same time step lost that write in a program, if it was the value
from before the step (`Plan::midReads` now counts writes). After `$finish` a program still settled the logic of that step.

Without a wait between them, `v[0] = 1; v[0] = 0;` are two edges (`digital_bit_clocks.v`), and a `pmos` passes on that its data is a mere
pull-up (`digital_pulled_nets.v`): two fixtures of the conformance suite found that no fuzz kind has either.
