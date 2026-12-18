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
