# conf9: the last open conformance fixtures

## One implementation, two callers (the exe gap)

* `takeOutcome(ctx, DeviceResult&)` (vams/sim/context.h, sys_tasks.cpp): what the tasks of an evaluation did, read
  from the context in one place by `AmirMachine` and by `CompiledDevice` (runtime/vams_tb.cpp). The compiled side
  had dropped `$fatal`'s finish number and line.
* `runTimescale` (src/run/run.cpp): the module's `` `timescale `` for `$simparam("timeUnit" | "timePrecision")`, called by
  `--run` and by the driver for an executable's testbench (`vams_testbench.time_unit`, `time_precision`: appended
  members, the program and its runtime are always built together).
* `shareFiles(ctx, DigitalHalf&)` (vams/sim/mixed.h; `DigitalHalf::file`, `closeFile`): the analog half uses the
  descriptors the digital half opened, interpreted and compiled. Behind the interface and not over `FileTable`, so
  that an analog program does not link the digital file code.
* `$clog2` of a value wider than 32 bits is one built-in call of two integers, the low and the high half (it was a
  binary search written in HIR whose shared operands lowering copied: 838,210 lines of AMIR for
  `clog2_nested_contexts.va`, which then did not compile in 100 s; it now compiles and runs in 0.2 s).

## Explicit D2A events: region 1b (LRM 8.5.3.6, 8.5.1)

* The kernel calls `explicitEvents` when the active events of a cycle are done, before the inactive and the
  non-blocking update events (`dig::EventQueue::runUntil`; only a client that has the hook pays for it, and only a
  mixed design with event flags sets it).
* The split gives the discrete reads inside the statement of `@(posedge d)` cells of their own (`name$mxd$1b`,
  `Link::atEvent`); the runner fills them with the values after region 1 of the event's cycle. They do not make the
  analog block sensitive to those signals (8.4.3.2).
* A second event of the same time slot (the same flag again, or other values): the earlier event is evaluated there,
  and the variables its statement assigns (`MixedLinks::latched`) start the next evaluation of that time
  (`keepEventState`, sim/mixed_runner.cpp). What the statement printed is recovered as the lines an evaluation
  without the event does not print. Limits: a file write or a `$finish` of such an earlier event is lost, and so is
  its text when the other lines of the evaluation differ too.

## Connect modules of arrays (LRM 7.8.4, 6.9.3)

* Insertion keeps the defparams that name instances of the source (it dropped all): it follows the paramset selection.
* An edge per element of an array of instances or gates; a scalar net on such an array becomes the concatenation of
  the elements' nets where they differ. `split` names an element's connect module `sig__u_1__port`. Not done: a
  vector net of the other domain on an array.

## Smaller

* `p.potential.abstol` of a vector port whose bits are different nets; the 7.2.4 minimum per bit (`bitDisc_`,
  `NetSegments::net` may be `a[1]`).
* A paramset's scope has the `` `timescale `` of its declaration: 19.8's check (VA0813) refused every paramset in a source
  with a `` `timescale ``.
* `$fatal(3)` is VA0622 (Syntax 9-7). VA0208 "reserved but not implemented" is gone: a keyword that starts no module
  item or statement is VA0204 / VA0205 with the rule.
* `//! limit` on models without `$limit` (docs/conformance/README.md).
