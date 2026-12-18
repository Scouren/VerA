# Scoring and closing the VPI with the suite's applications (branch `vpi-suite`)

Notes of the `vpi-suite` branch, written to be merged into README.md. The VPI itself is
described in `digital-vpi.md`; this file says what changed since.

## Running the suite's VPI applications (`run.py --vpi-apps`)

The user approved building the suite's `.c` fixtures with the system C compiler and
loading them into `vamsc --run`. Nothing else from the suite is executed (not its
harness, not its scripts). Opt-in only; never part of check.sh or CTest:

    python3 tools/conformance/run.py --vamsc build/vamsc --suite <suite> --vpi-apps \
        --filter verilog/pli --tsv /tmp/vpi.tsv

Per fixture of language `vpi` (a `.c`, or a design whose same-stem `.c` names it with
`//! design`, which is judged as that `.c`, conform.c `app_of`): a scratch directory of
its own under the run's temporary directory; `cc -std=c99 -shared -fPIC -I
<vamsc>/../include/vams/vpi -I <fixture dir>` (`$CC`, `--vpi-include`); links to the
data files the `.c` and the design name; `vamsc --run --vpi=<so>` of the design (`.v`:
`-x verilog` and the `//@` options; `.va`/`.vams`: the language of its suite directory,
`--vpi-testbench=<.c>`). Build and run go through `Runner.spawn` (the `--timeout`,
the `--mem-mib` address-space limit, no core) inside `unshare -n` (no network; run.py
refuses `--vpi-apps` where a network namespace cannot be made). Judged as any run
fixture (`judge_ran` on the `.c`'s lines); a failed build is a `fail`. `--compare`
does not count `unsupported -> *` of a VPI fixture as a regression.

## The application's banner (`--vpi-testbench`)

`vpi::bannerTestbench` (`src/vpi/analog_host.cpp`) turns the ` *! ` lines of an
application into the reference runner's testbench: `*! analysis op` = `analysis
static` + `solve`; `*! analysis tran <start> <stop> [<max step>]` = `analysis tran` +
`solve` + a `time` grid of <max step> (default (stop - start)/50, as VerA);
`*! analysis ac ...` = `analysis ac` + `solve` (no sweep yet); other `*!` lines pass
through as `//!`; `design`, `expect`, `library`, `instances`, `external` are dropped.
More than one analysis is refused (EXTEND).

`vpi_sim_control` (Verilog-AMS 12.36) is `vpi_control` under its Verilog-AMS name.

`tools/vamsc-test`: `//@ args:` of a `check: vpi` test may say `{here}` (the test's
directory), e.g. `--vpi-testbench={here}/banner.c`.

## Analog system tasks and functions (Verilog-AMS 12.32)

`src/vpi/analog_systf.{h,cpp}` has the scheme. An analog run loads its applications
before semantic analysis (`loadVpiApplications`, `src/run/run.cpp`, called from
`src/driver/compilation.cpp`), so sema knows the names: `Analyzer::userSystf` makes a
call the built-in `VpiSystf` (site, mode, arguments): mode 0 a function's value, -1 a
task's call (into a hidden variable), k > 0 argument k as the task put it (each
variable argument is assigned that). The AMIR machine (`amir_eval.cpp`, `vpiSystf`)
calls `callAnalogSystf` at every evaluation; the tangent of each output is the
partials the application declared (derivtf, once per site while the design is built)
and put (`vpi_put_value` on a `vpiDerivative` handle) times the arguments' tangents.
While calltf runs, the call (`vpiSysFuncCall`/`vpiSysTaskCall`), its arguments
(`vpi_handle_by_index`, `vpiArgument`; index 0 is the returned value) and its
derivatives are objects; the call and its arguments read as at the site's last call
afterwards (a constant argument before any call); a derivative only during the call.
compiletf runs once per site before cbEndOfCompile.

## The analog object model

`AnalogHost` (`src/vpi/analog_host.cpp`) builds the instances from
`Compilation::flatInstances` (`hier::flatten` keeps each module instance: path, module,
parent, where its module is written), the nets of the flat module, and a branch per
distinct (pos, neg) a contribution writes, given to the instance whose module holds the
contribution's source (the k-th occurrence of a location is the k-th instance of that
module). A net `<inst>.branch(a,b)` that `isolateBranches` made is the net it is tied
to, and its 0 V source is not a branch. Quantities (`vpiPotential`, `vpiFlow` of a
branch) read x; a flow without an unknown is the sum of the instance's contributions to
the branch at the accepted point (the machine runs traced: `AmirDevice::lastResult`).

## Specify objects and action callbacks (digital)

`vpiModPath` (one per declaration), `vpiPathTerm` (`vpiModPathIn`/`Out`,
`vpiModDataPathIn`, `vpiExpr`, `vpiEdge`, `vpiDirection`), `vpiPathType`,
`vpiPolarity`, `vpiCondition`, `vpiDelay`; get/put of 1, 2, 3, 6, 12 delays with the
mtm and pulsere layouts; `vpiTchk` terms (`vpiTchkRefTerm`/`DataTerm`/`Notifier`,
`vpiExpr` iteration) and limits; `vpi_handle_multi(vpiInterModPath, out port, in port)`
of ports one net joins (delays kept, no timing effect). `cbForce`, `cbRelease`,
`cbAssign`, `cbDeassign` (object or NULL, the resultant value), `cbDisable`,
`cbTchkViolation` through kernel hooks `Sim::vpiOverride`, `vpiDisabled`,
`vpiTchkViolation`. `vpi_iterate(vpiCallback, obj | NULL | time queue)` and
`vpiTimeQueue` (`Scheduler::times()`). A pointer the VPI did not give out is refused
("not a handle"), never read.

## After backend-unify (dig::Kernel)

The kernel calls three more virtual hooks under `Kernel::vpiOn`: `vpiOverride` (after a
procedural assign/force/deassign/release), `vpiDisabled`, `vpiTchkViolation`;
`PathRt::node`/`condNode` (include/vams/dig/kernel.h) are the path declaration and its
condition, for the VPI only. The analog host recognises the flattener's isolation ties
by their shape (`V(net[, other]) <+ 0` on a `...branch(...)` net), so it follows any
naming the flattener uses.

## More digital relations

`vpiIODecl` of tasks and functions; `vpiDelay` of a primitive or continuous assignment
(nothing, the one expression, or a `vpiListOp` operation, 26.3.4) and `vpi_get_delays`
of a delay control; a case item's `vpiExpr`; a replication's operands (the count, then
the replicated expressions); `vpiBaseExpr`/`vpiWidthExpr`/`vpiIndexedPartSelectType`;
`vpiFunction`/`vpiArgument` of a function call (its `vpiFuncType` from the function's
result); an event statement's `vpiNamedEvent`, a disable's `vpiExpr`, a task call's
`vpiTask` (by name from the statement's scope); `vpiDecompile` keeps the source's
spacing. Refusals: a value-change callback or a delayed put on an automatic variable;
`vpiParent` of a whole object; `vpiScope` of an expression (Verilog-AMS 11.6.19);
`vpi_get_delays` of an object written without delays.
`src/elab/elaborate.cpp`: an attribute value is checked in the innermost module or
generate scope around it, so a genvar is a constant there (IEEE 1364-2005 3.8).

## Branch `vpi2`

Debugging the suite's applications: `run.py --vpi-apps --vpi-log DIR` writes each
application's command, exit status, standard output and standard error to `DIR/<stem>.log`.

### Digital object model

* Names: `vpi_handle_by_name` gives a module's port before the net of the same name.
  `vpiConnByName` is TRUE when the instance connects its ports by name.
* Handles: `c` tags a handle's kind (statement, timing control ...) except on nets and
  variables, where it is an element + 1; `isStmt`/`tokenOf`/`getStr` check the type first
  (an element number used to be mistaken for a tag). Element 0 of an integer/time/real array
  is `(vpiVarSelect, decl, 0, 1)`; an expression handle has a scope (never 0) in `b`.
  `nodeExpr` binds an expression once per (scope, node): one handle each.
* New objects: generate scope arrays (`vpiGenScopeArray`, `vpiIndex`/`vpiArray`/
  `vpiImplicitDecl` of a gen scope), `vpiParamAssign` (an instance's overrides) and
  `vpiDefParam`, `vpiRange` relations, UDP definitions (`vpiUdpDefn`, its `vpiIODecl`s,
  `vpiTableEntry` read as a string or as VerA's vector of 16-bit symbols, `vpiInitial`),
  event references of event statements (a constant select is the element; `arr[i]` is an
  event select, `c = kEvSel`, put on its element when put; automatic arrays are refused:
  "activation frame"), attributes (26.6.42, below), `vpiUse` (the statements and
  expressions that name an object), net declaration assignments among `vpiContAssign`
  (after the assign statements) with their values.
* Drivers and loads: primitive inputs that read an object; the force and procedural assign
  statements in effect (tracked in `overrideDone`; a force from the application replaces
  the statement's).
* `vpi_iterate(vpiModule, module)` includes the instances inside its generate blocks.
* Values: `vpiStrengthVal` fills the application's array (27.14), strong for variables;
  a named event has no value and no size; reading a system function call inside another
  call's calltf runs it (26.6.19); a put on a function call that is not active is ignored
  (Verilog-AMS 12.30); a put from a read-only synchronisation callback is refused.
* Callbacks: `cbNextSimTime` fires at the first slot after the time it was registered at;
  the current time queue is listed while events precede read-only synchronisation
  (`Scheduler::holds`); a callback reports the index it was registered with; NULL time or
  value structures of `cbValueChange` report neither; a module's `cbStmt` is among each
  statement's callbacks; `cbError` fires on a run-time error (`Sim::report` ->
  `vpiRunError`); `vpi_control(vpiSetInteractiveScope)` and `cbInteractiveScopeChange`.
* Files: `vpi_mcd_printf` refuses a channel that is not open; `vpi_printf` writes to the
  standard output and the log file; the string buffers keep their address (`assign`).
* A system task or function registered after the design was built is kept (no call can
  name it).

### Attributes (IEEE 1364-2005 3.8, 26.6.42)

`vpi_iterate(vpiAttribute, obj)`: the `AttrSpec`s of the `Attributed` wrappers of the
object's syntax node (`attrsAt`), and of a declaration, assignment or instance list the
object is a member of; also those the parser keeps beside the tree (`Ast::sideAttributes`:
ANSI port declarations, port connections, after a unary operator, a `?`, a function
name). A module has its definition's (`vpiDefAttribute` 1) and its instantiation's; a port
its declaration's and its connection's. A later attribute of the same name replaces an
earlier one; no value is 1; a value is a constant of the scope it is written in
(`constValue`, so a constant function call changes nothing). Handle: `a` = AttrSpec,
`b` = scope << 1 | definition, `c` = the owner's handle.

### Mixed-signal runs (`src/vpi/mixed_host.cpp`)

One host over both halves: the analog host (fed by the mixed runner through
`RunObserver`: begin, `converged` with rejection and back-up halfway into the step,
accepted, end) and the digital half's host, which attaches itself per analysis
(`Vpi::attach` -> `adopt`, `detachHost` -> `drop`). `Obj::owner` (from `Vpi::maker`) says
which half made a handle; a call on a handle goes to its half; names and NULL references
go to the digital half first (a net both halves hold is the analog half's); `acb*`
callbacks and analog controls go to the analog half. In composite mode `cbEndOfCompile`,
`cbStartOfSimulation`, `cbEndOfSimulation` fire once. `Kernel::runUntil` has the VPI
region hooks and `KernelHalf::end` fires `cbEndOfSimulation`. A mixed design takes the
application's banner testbench (one analysis).

### Banner forms

* Several `*! analysis` lines: one testbench each, run one after the other with one host
  (`bannerTestbenches`; `makeAnalogHost(..., analyses)`: compile/start once, end after the
  last; an `acbAbsTime` registered from the final step of one analysis is for the next).
* `*! external <tran|ac|op> <t> <dt> <f>` (VerA's external host): no solve; every analog
  system task/function call is called once per point at that time, step and frequency;
  a quantity reads as no solution (error code `NOSOLUTION`).

### Run-time errors and the exit status

A run-time error of the digital kernel fails the run (exit 3, `--run` and compiled
programs alike) unless a VPI `cbError` callback took it (`Kernel::errorTaken`). The suite's
run-time error fixtures all say `//! exit any`; `cb_error_chk_error.c` wants 0.

### IEEE 1364-2005 9.7.3 in the kernel

`@(arr[i])` of a named event array waits on one element: a change of `i` is no event
(`Kernel::eventIndex`, `Waiter::lastIndex`).

### The analog statement object model (Verilog-AMS 11.6.2-11.6.24, 2.9)

`AnalogHost` reads the design as written: with `--vpi` the flattener keeps the tokens and
tree it replaces (`Compilation::sourceTokens`, `sourceAst`; hook in `src/hier/flatten.cpp`).
A syntax object is `(type, node, instance, kSyn)`: processes (`vpiProcess` of a module:
its `analog` blocks, `vpiAnalog`), statements (begin, if/else, while, repeat, event
control, assignment, system task call), contributions (`vpiContrib`: `vpiBranch`,
`vpiRhs`, no `vpiLhs`; `vpiDirect`, `vpiFlow`), expressions (operations, constants,
function and system function calls, access functions with their `vpiBranch` and
`vpiDiscipline`). Natures and disciplines (11.6.2): `vpi_iterate(vpiNature|vpiDiscipline,
NULL)`, `vpiPotentialNature`/`vpiFlowNature`, a nature's `vpiParent` (its base) and
`vpiChild`ren; a node's or a port's `vpiDiscipline`. Ports of analog modules
(`vpiPort`: by name before the net of the same name, `vpiNode`), variables, branches by
name (declared branches in declaration order, then the unnamed ones; an unnamed branch has
an empty name). Attributes of all of these (`attrIterate`, as the digital half's). A
net's `vpiPort` iteration: the ports of its module it is the low connection of (none: an
empty iteration, no error). In a mixed run, `vpiBranch`/`vpiNode` of a digital-half
module go to the analog half's module of the same name (`MixedHost::analogTwin`).

### External hosts with libraries and instances

`*! library <design>` (relative to the application's directory) and `*! instances <n>`
with `*! external` points (`bannerExternalHost`, `runExternalPoints(libs, instances,
points)`): `src/run/run.cpp` compiles each library as a unit of its own (its analog call
sites are numbered after the main design's: each library calls only its own range) with
a device and an `AnalogHost` of its own (`setSecondary`: no cbEndOfCompile/
cbStartOfSimulation/cbEndOfSimulation of its own). Per point: each library in order (its
host attached, so `vpi_iterate(vpiModule, NULL)` is its design), each instance in order
(`setAnalogHostInstance`: the call objects carry the instance in `Obj::c`'s high half,
so each instance's call has its own user data).

### `vpi_control(vpiReset)` (Verilog-AMS 12.36, IEEE 1364-2005 C.7)

A digital `vamsc --run` only (refused in a compiled program or a mixed-signal run): the
current run ends (`Vpi::resetRequested`; no cbEndOfSimulation), and `simulateDigital`
(hook in `src/run/digital_run.cpp`) elaborates the design again into a new `Sim` and runs
it from time 0 (`Vpi::restarting`): its host fires no cbEndOfCompile, compiletf or
cbStartOfSimulation, and re-registers the live callbacks on objects (value change,
statement, force/release, assign/deassign, disable) on the new run; pending time
callbacks are cancelled with the events. There is no interactive mode: a stop_value of 0
also starts processing at once; `$reset_value` is not kept.

## Not done (`run.py --vpi-apps`: 117 of 120)

* The ac sweep (ac_freq_and_imaginary): the reference runner has no small-signal solver
  (analog runtime's).
* `vpi_get_vlog_info`'s product is `vamsc`; vlog_info.c wants `VerA` (not ours to claim).
* Protected envelopes (protected_envelope.c).
