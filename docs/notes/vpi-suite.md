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
