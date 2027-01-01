# Tests

Run everything with one command from the project root after a change to the compiler:

    ./check.sh --dev              # an -O1 build in build-dev/ (the check before a commit)
    ./check.sh                    # the Release build in build/
    ./check.sh --sanitize         # under AddressSanitizer and UndefinedBehaviorSanitizer
    ./check.sh --sanitize-quick   # two minutes of it: for a change to the simulator, the preprocessor or the VPI
    ./check.sh --bless            # accept the current output as the new expectation (also with --dev)

It ends with the slowest steps; `build*/check-times` has the seconds of all. A step that needs a program
that is not installed (`python3`, `cc`, ngspice, Yosys) is skipped and says so. The conformance suite is
not part of it: see [below](#conformance).

| Directory | What a file in it checks | How |
|---|---|---|
| `lexer/` | tokens, lexical errors | `--dump=tokens`, diagnostics |
| `preproc/` | macros, conditionals, includes, keyword sets, language modes, protected envelopes | `--dump=pp`, diagnostics |
| `parser/` | every syntax node, precedence, error recovery | `--dump=ast`, diagnostics |
| `sema/` | names, types, access functions, contexts | diagnostics with their rendered text |
| `consteval/` | parameter values, ranges, elaboration and overrides | `--dump=consts`, `--dump=elab`, diagnostics |
| `hir/` | the typed tree and the item tree that queries depend on | `--dump=hir`, `--dump=items` |
| `hier/` | flattening of analog hierarchies, paramsets, SPICE netlists, aliases | `--dump=flat`, transcripts |
| `amir/` | the analog IR: lowering and every pass | FileCheck on `--dump=amir` |
| `autodiff/` | derivatives | finite differences; the back end |
| `backend/` | the LLVM back end: kernels under every code-generation option (`point_*`, `cfg_*`, `simt_*`), LLVM IR (`llvm_*`), OSDI libraries (`osdi_*`), compiled Verilog (`digital_*`) | the interpreter; FileCheck; goldens |
| `run/` | what a design prints: analog testbenches (`.va`), Verilog (`.v`), mixed ones | transcript of `vera --run`, compared again with every compiled route |
| `mixed/` | the split of a mixed design, connect modules, `wreal`, driver access | transcripts, diagnostics |
| `lrm/` | the LRM and IEEE 1364 clause by clause: many small programs to a file, each checks itself | `cases` |
| `vpi/` | VPI applications beside digital, analog and mixed designs | the application is built with `cc` and run |
| `rtlil/` | `--emit=rtlil` and its refusals | goldens; `tools/rtlil_check.py` simulates them beside `--run`; Yosys |
| `host/` | the C hosts of the contract and OSDI libraries, with inputs `*.cva`, `*.cv` | the unit test `the_device_contract_serves_a_c_host` |
| `incremental/` | which queries run again after an edit | scripts, `.inc` |
| `driver/` | output formats, exit codes (the options themselves: `unittests/test_driver.cpp`) | goldens |
| `fuzz/` | arbitrary bytes | must not crash |
| `bench/` | the designs and counts of the speed gate | `vera-bench`, `tools/digital_speed.py`; its README |
| `exe_vs_run.known`, `lrm/routes.known` | the sources whose compiled routes are known to differ from `--run`, with the reason | the check fails too when one agrees again |

`unittests/` tests what a source file cannot reach: containers, SIMD kernels, query engine, IR verifier,
linear solver, formats, option parsing, libraries through `dlopen`, the VPI of a compiled program. One
`TEST` per behaviour, named as a sentence; `vera-unittests NAME` runs the ones that contain NAME.

All data-driven suites are run by one binary, `vera-test`, which links the compiler as a
library (no compiler process is spawned per test; the `backend`, `osdi`, `run` and `vpi`
checks do run the program, library or application they built, and `vpi` runs the `vera`
binary). It always passes `--verify-each`, so the IR verifier runs after every pass in
every test.

    build-dev/vera-test --root .                       # everything
    build-dev/vera-test --root . --filter sema/        # one suite, or any substring of a path
    build-dev/vera-test --root . --list
    build-dev/vera-test --root . --bless               # rewrite .golden / .stderr files
    build-dev/vera-test --cases exe --root .           # tests/lrm/ through run, exe, lib or osdi (steps of check.sh);
                                                        # --case NAME: one program; known differences: tests/lrm/routes.known
    build-dev/vera-test --exe-vs-run --root .          # compiled routes against --run (a step of check.sh)
    build-dev/vera-test --kernel-vs-machine [vera options] file   # point and node form vs the interpreter

## Writing a test

A test is one source file. Lines starting with `//@` say how to run it:

    //@ check: golden | ui | filecheck | numeric | backend | osdi | run | vpi | cases
    //@ stage: sema            run the pipeline up to this stage      (--stop-after)
    //@ dump: ast              print this form and compare it         (--dump)
    //@ args: -D FAST -x verilog-a
    //@ eval: a=1.5 b=0        operating point (numeric, backend, osdi)
    //@ run: en=1 : clk=1      arguments of the compiled program (run), of the OSDI host (osdi),
                               or the VPI applications (vpi: `app.c [more.c]`)
    //@ exit: 1                expected exit status
    //@ revisions: fast slow   run once per revision
    //@[fast] args: -D FAST    a directive for one revision only

`check:` can be left out: a file with `//~` annotations is a UI test, one with
`// CHECK:` lines a FileCheck test, anything else a golden test.

A `cases` file holds many programs. The lines before the first `//=` line are put before
each of them (not with `alone`):

    //= NAME ok [vera options]        runs, prints `ok=1` and never `ok=0` (macros `C, `D)
    //= NAME run                       as ok, through --run only (a twin takes the compiled routes)
    //= NAME fail                      the run finds an error
    //= NAME compile                   no error
    //= NAME reject VA0625             the compiler reports this code

`@lin(a,b,n)` stands for n + 1 evenly spaced numbers (`//! time @lin(0,10n,20)`).

Do not confuse `//@` with `//!`. `//@` lines are for `vera-test`. `//!` lines are the
testbench that `vera --run` executes (`bias`, `sweep`, `solve`, `time`, ...; README.md,
"A testbench directive"); a `tests/run/` file has both.

**Golden** (`check: golden`). The output of `--dump=<what>` (plus rendered diagnostics,
if any) must equal `<name>.<what>.golden` (`<name>.<revision>.<what>.golden` with
revisions). Without a `dump:` it is whatever the command prints, compared with
`<name>.out.golden`: the transcript of `--run`, the text of `--emit=rtlil`, the output
of `--eval`. Diagnostics follow a `--- diagnostics ---` line. Create or update the file
with `--bless` and read the diff.

**UI** (`check: ui`): diagnostics. Annotate the source where each diagnostic is expected:

    x = gian * 2;        //~ ERROR VA0302          on this line
                         //~^ WARN VA0315          one line up (one more per extra ^)
                         //~| ERROR VA0308         same line as the previous annotation
    //~? ERROR VA0317                              anywhere (e.g. in an included file)
    q <= d;              //[veriloga]~ ERROR VA0207   only in revision `veriloga`

Text after the code must be contained in the message. Matching is precise and
exhaustive: a diagnostic without an annotation fails the test, and so does an
annotation without a diagnostic. In addition the fully rendered text is compared with
`<name>.stderr`, so a change to wording, labels, notes or layout shows up in review.

**FileCheck** (`check: filecheck`): for IR, where the whole dump is too brittle to pin.

    // CHECK: contrib_flow a, b        must appear, after the previous match
    // CHECK-NEXT: jac_resist @[[#]]   must be on the very next line
    // CHECK-NOT: sqrt                 must not appear before the next match

`[[#]]` matches any number (so tests do not hard-code instruction ids); runs of spaces
are collapsed.

**Numeric** (`check: numeric`). The model is compiled, evaluated at the `//@ eval:`
point, and every Jacobian entry the autodiff pass produced is compared with a central
finite difference, resistive and reactive parts separately.

**Backend** (`check: backend`). Three comparisons, each against the reference:

1. For every module without branch flows and run-time calls: the real driver builds an executable with the test's `//@ args:`
   (so revisions can cover `-O0`, `--vector-width=8`, ...), runs
   it at the `//@ eval:` point through the scalar kernels and with `--batch 37` (where the runtime
   checks every instance of the SIMD batch kernel against the scalar one), and compares the node
   form with a reference derived from the interpreter (`nodeReference`): the current and the
   charge of every node, dI/dV and dQ/dV of every entry, and that no non-zero element is
   missing from the pattern.
2. For every module of the file, the point form and the node form (`kernelVsMachine`): a shared
   library with `eval_point` is loaded and driven next to `AmirMachine` through a static
   point, two transient iterates, a second step and a static point again, with accepts in
   between. `eval_point` must give the same doubles, what it printed, its retry and
   breakpoint times; `eval_nodes` the same values (implicit unknowns solved and
   eliminated). A kernel that cannot compile the module fails the test.
3. A source with `//!` lines: its testbench executable against `vera --run`, byte for
   byte, with the same exit status.

Values are compared with a tolerance of 1e-9 relative to the sum of the magnitudes of the
terms that make them up; NaN equals NaN and an infinity only itself. The LLVM IR tests in
`tests/backend/llvm_*.va` name x86-64 vector math symbols and expect an x86-64 glibc host: elsewhere a test with `--target-cpu=x86-64...` is skipped.

**OSDI** (`check: osdi`). The real driver builds `<name>.osdi`, and the OSDI host
(`tests/host/osdi_host.c`, built as `vera-osdi-host`; `$VERA_OSDI_HOST` overrides the
path) loads it with `dlopen` and drives it through the OSDI interface alone. Two checks,
either or both:

    //@ eval: a=0.6 k=0 is=2e-14 inst.rs=25 inst.$mfactor=2 $temperature=348.15

Node voltages (and branch flows and implicit unknowns), model
parameters, `inst.name=value` instance parameters; plain numbers (`2000`, not `2k`). The
residuals, charges and Jacobian the host loads are compared with the interpreter or, for
a module with unknowns besides its nets, with the node form of a shared library of the same source,
scaled by `$mfactor`; the host also checks the rest of the interface against itself, and
its exit status must be 0.

    //@ run: --describe
    //@ exit: 3

The host's arguments for a golden run: its standard output must equal
`<name>.osdi.golden`, and `//@ exit:` is the host's status (3: a setup call reported an
error). A refusal of `--emit=osdi` itself is an ordinary UI test with
`//@ args: --emit=osdi`. This shows that a library is self-consistent and computes the
reference's numbers; that a simulator loads it is checked by `tools/osdi_ac.py` where ngspice is installed.

**Run** (`check: run`). The real driver builds an executable with the test's `//@ args:`,
runs it with the `//@ run:` arguments, and compares its output with `<stem>.run.golden`;
it is run a second time with `--batch 37`, which must not fail. A Verilog design
(`backend/digital_*.v`) is a compiled program that prints what `vera --run` prints (the
golden is the run's transcript); an analog top module with point arguments
(`backend/node_form_run.va`) prints the node form of a default build.

**VPI** (`check: vpi`, `tests/vpi/`). `//@ run: app.c [more.c]` names the applications
beside the design; `vera-test` builds each with `cc -shared` (`-I include/vams/vpi`),
runs the `vera` binary in a scratch directory with `--run --vpi=<each library>` and the
test's `//@ args:` (`{here}` is the test's directory, e.g.
`--vpi-testbench={here}/banner.c`), and compares standard output, then `--- stderr ---`
and standard error, with `<name>.out.golden`. `check.h` is the applications' self-check:
an application calls `exit(1)` on its first failed check.

**Transcripts** (`tests/run/`). A golden test whose command is `--run`:

    //@ args: --run
    //@ exit: 77              only for a run that must end with a status other than 0
    //! bias V(gnd) = 0
    //! sweep V(in) = 0, 0.5, 1
    //! solve
    //! print none

The `//!` lines are the testbench; `vera --run` executes it and its transcript is
`<name>.out.golden`. With `//! print none` the transcript is only what the model prints, so
write a `$strobe` per value you want pinned and say in the test's header comment what the
values must be. A `.v` file is a Verilog design for the digital simulator (no `//!` lines;
its `$display` output is the transcript). These references are the oracle the compiled
routes are compared with, and nothing in this tree checks them but these goldens, the unit
tests and the conformance suite: work the expected numbers out by hand before you bless.
Exit statuses: analog 1 a failed run, 2 an unknown directive or name, 77 a directive or
construct the runner cannot express; digital 1 compile-time errors, 3 a run-time error.

**Compiled routes against `--run`** (`vera-test --exe-vs-run`, a step of `check.sh`).
Every source of `tests/run`, `tests/backend`, `tests/mixed` and `tests/vpi` that runs (a
Verilog design, or a `//!` testbench) goes through `vera --run` and through
`vera --emit=exe` and its program; an analog testbench also through the contract library
and the OSDI library of the same source (`--emit=shared|osdi --testbench-device`,
`./model --device=lib:|osdi:`). Standard output, standard error and the exit status must
be equal. A known difference is a line of `tests/exe_vs_run.known` (`lib:` / `osdi:`
prefixes for the library routes) with its reason; a listed source that agrees again fails
the step too. OSDI transcripts are compared with each point's text moved behind its
numbers (OSDI delivers it at accept time). Nothing to write: a new transcript test is
covered automatically.

**RTLIL** (`tests/rtlil/`). A golden test whose command is `--emit=rtlil`, plus a line for the
other checkers:

    //@ args: --emit=rtlil
    //@ exit: 1                           only for a refusal (the golden then holds the diagnostics)
    // cosim: clean                       simulate it; no value is x once every register is set
    // cosim: exclusive                   ... with asynchronous controls one at a time
    // cosim: weak                        ... compare only what both sides know
    // cosim: none                        structure only
    // yosys: <why>                       Yosys' own reading of the source is known to differ

`vera-test` compares the text with `<name>.out.golden`. `check.sh` then runs
`tools/rtlil_check.py --suite tests/rtlil --vera <build>/vera --fuzz 60`: it parses every
golden, checks the rules of each cell and one driver per bit, and evaluates the netlist beside
`vera --run` on random inputs, every named signal after every step, then the same for 60
random designs. Where Yosys is installed (or `YOSYS=<path>` names it), `tools/rtlil_yosys.py`
synthesises each design and proves it equal to what `read_verilog` makes of the source.

**Contract host** (`tests/host/*.cva`, `*.cv`). Not run by `vera-test` (the extensions
keep them out): the unit test `the_device_contract_serves_a_c_host` builds each file with
`--emit=shared` and runs `vera-contract-host` once per `//@ host[NAME]: ARGS` line,
comparing its output with `<stem>.<NAME>.expected` (`//@ host-exit[NAME]:` an exit
status). The host's actions (`describe`, `checks`, `eval`, `newton`, `tran`, `noise`,
`ac`, `collapse`, `batch`, `ports`, `set`, `run`, ...) are listed in
`tests/host/contract_host.c`. Every golden prints the ABI number and the contract version
string, so a bump re-blesses them all.

The SIMD kernels of the compiler itself are tested in `unittests/test_simd.cpp` (every
variant against the scalar reference, for every length and several alignments) and by
the fuzzer, which lexes every input with the best kernels and with the scalar ones and
requires identical tokens.

**Incremental** (`*.inc`). A script of edits and builds with assertions about what the
query engine did:

    #@ args: -x verilog-a --dump=amir
    === file main.va
    ...text...
    === build
    errors: 0
    ran: tokens=1 module_amir=1      these queries executed (optionally exactly N times)
    not-ran: elaborate               these did not
    output: const 7                  the dump contains this text

The first `=== file` is the root; further files are its includes. Query names are the
ones in `include/vams/defs/queries.def`.

## Conformance

The VAMS Conformance Suite is the external yardstick for all three languages. It is not
in this tree and not part of `check.sh`; `tools/conformance/` runs VerA against a
checkout of it:

    python3 tools/conformance/run.py --vera build-dev/vera --suite <checkout> \
            --tsv me.tsv --compare docs/conformance/baseline.tsv   # exit 1 on a regression
    python3 tools/conformance/run.py ... --filter ch04_expressions      # one chapter
    python3 tools/conformance/run.py ... --compare-via --via=exe        # compiled programs against --run
    python3 tools/conformance/run.py ... --vpi-apps --filter verilog/pli    # the suite's VPI applications (opt-in)
    python3 tools/conformance/selftest.py                               # after changing the runner
    python3 tools/conformance/kernels.py ...                            # point and node form vs the interpreter

A legal fixture is compiled and, when it has a testbench, run with `vera --run`; its
transcript is judged against what the fixture states. An illegal one passes only if VerA
refuses it and accepts the legal twin it names. `--via=exe|lib|osdi` judges the analog
fixtures through a compiled route instead, and `--compare-via` lists the fixtures whose
verdict differs from `--run`'s (`--known` takes the lists in
`tools/conformance/known_via_*.txt`). Compare runs by fixture name (`--compare`), never by
count; `docs/conformance/baseline.tsv` and `gaps.tsv` are written by `run.py` and `report.py`,
not by hand. The score, the verdicts and the gap list are explained in
`docs/conformance/README.md`.

## Checklist for a change to the compiler

1. Add or change the tests for the stage you touched (table above). A new diagnostic needs
   a UI test; a new syntax node a parser golden; a new IR op or pass a FileCheck test;
   anything that changes numbers a numeric and a `backend` test. Anything a reference
   executes (an analog system task, operator or event; a Verilog statement or system
   task) gets a `tests/run/` test whose transcript states the expected values, checked by
   hand before it is blessed; `--exe-vs-run` then covers the compiled routes.
2. `./check.sh --dev`. If expectation files differ and the new output is what you intend,
   `./check.sh --dev --bless`, then review the diff of `tests/` like code. A difference in
   `--exe-vs-run` is a bug, or a rule of an interface that goes into
   `tests/exe_vs_run.known` with its reason.
3. The conformance suite with `--compare` on the chapters you touched (and on everything
   before a merge): an illegal fixture that becomes accepted is a regression.
4. `./check.sh --sanitize` before merging anything that touches memory layout, the
   lexer, the parser or the run-time libraries.
5. If the change can affect speed or memory, compare `vera-bench` before and after.

Hygiene the runner enforces: a test file without `//@` directives fails; an expectation
file that no test produces is reported as stale (and removed by `--bless`).

## Fuzzing

`tests/fuzz/fuzz_frontend.cpp` is one entry point built two ways. `vera-fuzz-smoke`
(always built, part of `check.sh`) mutates the test sources with a deterministic
generator, so a failure is reproducible from `--seed` and the iteration count.
With clang, `cmake -DVAMS_FUZZ=ON` also builds coverage-guided libFuzzer targets:
`vera-fuzz-lex`, `vera-fuzz-pp`, `vera-fuzz-parse` and `vera-fuzz-full` (one stage
each), and `vera-fuzz`, where the first input byte picks the language and the stage.
`tests/fuzz/corpus/` holds seeds. To shrink a failing input, see
`tools/reduce/interesting.sh`.
