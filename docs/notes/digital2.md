# Constructs that no longer send a design to the event queue

`digital-cover.md` tells how the kernels came to run Verilog nobody tuned for. This is what was still refused at the door, item by item.
Sources: `tests/bench/blocks/` (blocks as engineers write them, and benches); the fuzz kind is `--kind constructs`.

## What runs beside the kernels

`VAMSC_DIG_STATS=1` says so when compiling: `beside: 2 of 10 processes, 0 of 17 assignments` (threads that are `always` blocks, processes and
logic with an event each, gates). `=3` names each `always` and why. `digital_race.py --set blocks|benches` fails on a design with
something beside, as it does on one that never entered.

## Dumps and forces

What counts is what is carried out, not what is in the text. While a dump is on, or something is held by `force` or `assign`, no kernel
runs (`Kernel::enterCycles`); `$dumpvars`, `$dumpon` and the start of an override make all of them leave (`leaveAll`), and its end lets
them come back at once (`mayReturn`).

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
