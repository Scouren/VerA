# The test area

Every part of the compiler has a place here where it can be tested on its own. After any
change to the compiler, run everything with one command from the project root:

    ./check.sh --dev           # -O1 build in build-dev/: build, unit tests, all suites, exe/lib/osdi vs --run,
                               # RTLIL check, fuzz smoke, benchmark (the gate before every commit)
    ./check.sh                 # the same with the Release build in build/
    ./check.sh --sanitize      # the same under AddressSanitizer + UBSan
    ./check.sh --bless         # accept the current output as the new expectation (combine with --dev)

Today that is 199 unit tests; 359 data-driven tests in 19 suites (8 of them the `cases` files of `lrm/`, about 590 programs; for the rest: 258 source files and 6
incremental scripts, a revision counting as a test: 131 golden, 55 UI, 25 FileCheck, 14
numeric, 46 `backend`, 34 `osdi`, 7 `run`, 22 `vpi`, 6 incremental); the comparison of
every testbench through `--run`, the executable and both libraries (159 sources, 6 known
differences, 43 that only compile); the RTLIL checker over the 16 tests of `rtlil/` and
60 generated designs; and the fuzz smoke run (265 seeds in 3 languages and 3,000 mutated
inputs). The RTLIL step needs `python3` and is skipped without it; `backend`, `osdi`,
`run` and `vpi` tests are skipped (not failed) without a `cc` to link with. The
conformance suite is not part of `check.sh` (it needs a checkout of the suite): see
[Conformance](#conformance) below.

| Suite | Tests this stage | How it is checked |
|---|---|---|
| `unittests/` (next to `tests/`) | arena, SoA tables, interners, compile-time tables, source manager, token tables, query engine, dataflow, IR builder/verifier, the simplifier's exactness, option parsing, sessions; four-state vectors and their formats (`test_logic.cpp`, `test_logic_format.cpp`), the display formatter (`test_format.cpp`), the reference interpreter and the testbench reader (`test_machine.cpp`), protected envelopes and their cryptography (`test_protect.cpp`), the RTLIL emitter (`test_rtlil.cpp`), libraries through `dlopen`, the node-form plan, the OSDI layout, the device contract through its C host (`test_backend.cpp`) | C++ `TEST` / `CHECK` |
| `lexer/` | tokens, lexical errors | golden `--dump=tokens`, UI |
| `preproc/` | macros, conditionals, includes, keyword sets, language modes, protected envelopes | golden `--dump=pp` (shows macro provenance), UI |
| `parser/` | every syntax node, precedence, error recovery, language gating | golden `--dump=ast`, UI |
| `sema/` | name resolution, typing, access functions, contexts, the analog language's rules, back-traces | UI + rendered `.stderr` |
| `consteval/` | parameter evaluation, ranges, elaboration and overrides | golden `--dump=consts` / `--dump=elab`, UI |
| `hier/` | hierarchy flattening, paramsets, SPICE netlists, node aliases, `$simprobe` | golden `--dump=flat`, transcripts, UI |
| `mixed/` | the mixed-signal split, connect-module insertion, four-state reads, `wreal`, driver access, the rules of the two contexts | transcripts of `--run`, UI |
| `lrm/` | the rules of the Verilog-AMS LRM clause by clause: many small programs per file, legal ones that check themselves against the rule or a closed form, illegal ones with the code of their diagnostic (docs/conformance/vams-audit.md) | `cases` |
| `hir/` | typed HIR, the item tree | FileCheck on `--dump=hir`, golden `--dump=items` |
| `amir/` | analog lowering, each pass, `--dump-after` | FileCheck on `--dump=amir` |
| `dmir/` | the two-state digital lowering (`--cycle-model`, RTLIL) | golden / FileCheck on `--dump=dmir` |
| `autodiff/` | the Jacobian from the autodiff pass | numeric: against finite differences; `backend` |
| `backend/` | the LLVM back end: kernel plans (binding times, packs, the node form), LLVM IR, both kernel families under every code-generation option (`point_*.va`, `cfg_operators.va`, `simt_*.va`), OSDI libraries (`osdi_*.va`), compiled Verilog programs (`digital_*.v`) | golden, FileCheck, `backend`, `osdi`, `run` |
| `diff/` | the back end on more models | `backend`; `run_external.sh` vs other compilers (never run: OpenVAF is not installed) |
| `run/` | the references: analog `//!` testbenches (display tasks, events, analog operators, filters, functions, branch flows, retained variables, strings and files, random numbers, ac, noise claims, `$table_model`, ...), Verilog designs on the digital simulator (`*.v`) | golden: the transcript of `vamsc --run`, `<name>.out.golden`; UI for refusals |
| `vpi/` | VPI applications against digital, analog and mixed designs | `vpi`: the application built with `cc`, run in `vamsc --run --vpi=`, its output golden |
| `rtlil/` | the Yosys RTLIL output (`--emit=rtlil`) and its refusals | golden (`<name>.out.golden`); then `tools/rtlil_check.py` reads every golden back, checks its structure and co-simulates it with the cycle model |
| `host/` | not a suite: `osdi_host.c` (`build/vamsc-osdi-host`, run by `check: osdi`), `contract_host.c` (`build/vamsc-contract-host`), and its inputs: `*.cva` (Verilog-A) and `*.cv` (Verilog) with `*.expected` goldens, run by the unit test `the_device_contract_serves_a_c_host` | `//@ host[NAME]: ARGS` lines, golden |
| `incremental/` | which queries re-run after an edit | multi-step `.inc` scripts |
| `driver/` | CLI flags, JSON schema, exit codes | golden |
| `fuzz/` | the whole compiler on arbitrary bytes | must not crash; trees and IR must verify |
| `bench/` | throughput and memory per stage | `vamsc-bench`; `check.sh` compares with `tests/bench/baseline.txt` when that file exists (it does not today) |
| `exe_vs_run.known` | not a suite: the sources whose compiled routes are known to print something else than `vamsc --run`, with the reason | read by `vamsc-test --exe-vs-run` |

All data-driven suites are run by one binary, `vamsc-test`, which links the compiler as a
library (no compiler process is spawned per test; the `backend`, `osdi`, `run` and `vpi`
checks do run the program, library or application they built, and `vpi` runs the `vamsc`
binary). It always passes `--verify-each`, so the IR verifier runs after every pass in
every test.

    build-dev/vamsc-test --root .                       # everything
    build-dev/vamsc-test --root . --filter sema/        # one suite, or any substring of a path
    build-dev/vamsc-test --root . --list
    build-dev/vamsc-test --root . --bless               # rewrite .golden / .stderr files
    build-dev/vamsc-test --cases exe --root .           # tests/lrm/ through run, exe, lib or osdi (steps of check.sh);
                                                        # --case NAME: one program; known differences: tests/lrm/routes.known
    build-dev/vamsc-test --exe-vs-run --root .          # compiled routes against --run (a step of check.sh)
    build-dev/vamsc-test --kernel-vs-machine [vamsc options] file   # both kernel families vs the interpreter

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

    //= NAME ok [vamsc options]        runs, prints `ok=1` and never `ok=0` (macros `C, `D)
    //= NAME run                       as ok, through --run only (a twin takes the compiled routes)
    //= NAME fail                      the run finds an error
    //= NAME compile                   no error
    //= NAME reject VA0625             the compiler reports this code

`@lin(a,b,n)` stands for n + 1 evenly spaced numbers (`//! time @lin(0,10n,20)`).

Do not confuse `//@` with `//!`. `//@` lines are for `vamsc-test`. `//!` lines are the
testbench that `vamsc --run` executes (`bias`, `sweep`, `solve`, `time`, ...; README.md,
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

1. For every module the planned kernels take (one block after if-conversion, no
   run-time calls): the real driver builds an executable with the test's `//@ args:`
   (so revisions can cover `-O0`, `--pack=all`, `--vector-width=8`, ...) and
   `--branch-form`, runs it at the `//@ eval:` point through the scalar kernel and with
   `--batch 37` (where the runtime checks every instance of the SIMD batch kernel against
   the scalar one), and compares every contribution and Jacobian entry with the
   interpreter; then the node form (`./model --raw --nodes`, also with `--batch 37`)
   against a reference derived from the interpreter (`nodeReference`): the current and the
   charge of every node, dI/dV and dQ/dV of every entry, and that no non-zero element is
   missing from the pattern.
2. For every module of the file, both kernel families (`kernelVsMachine`): a shared
   library with `eval_point` is loaded and driven next to `AmirMachine` through a static
   point, two transient iterates, a second step and a static point again, with accepts in
   between. `eval_point` must give the same doubles, what it printed, its retry and
   breakpoint times; `eval_nodes` the same values (implicit unknowns solved and
   eliminated). A CFG kernel that cannot compile the module fails the test.
3. A source with `//!` lines: its testbench executable against `vamsc --run`, byte for
   byte, with the same exit status.

Values are compared with a tolerance of 1e-9 relative to the sum of the magnitudes of the
terms that make them up; NaN equals NaN and an infinity only itself. The LLVM IR tests in
`tests/backend/llvm_*.va` name x86-64 vector math symbols and expect an x86-64 glibc host.

**OSDI** (`check: osdi`). The real driver builds `<name>.osdi`, and the OSDI host
(`tests/host/osdi_host.c`, built as `vamsc-osdi-host`; `$VAMSC_OSDI_HOST` overrides the
path) loads it with `dlopen` and drives it through the OSDI interface alone. Two checks,
either or both:

    //@ eval: a=0.6 k=0 is=2e-14 inst.rs=25 inst.$mfactor=2 $temperature=348.15

Node voltages (and, for a CFG module, branch flows and implicit unknowns), model
parameters, `inst.name=value` instance parameters; plain numbers (`2000`, not `2k`). The
residuals, charges and Jacobian the host loads are compared with the interpreter (planned
modules) or with the node form of a shared library of the same source (CFG modules),
scaled by `$mfactor`; the host also checks the rest of the interface against itself, and
its exit status must be 0.

    //@ run: --describe
    //@ exit: 3

The host's arguments for a golden run: its standard output must equal
`<name>.osdi.golden`, and `//@ exit:` is the host's status (3: a setup call reported an
error). A refusal of `--emit=osdi` itself is an ordinary UI test with
`//@ args: --emit=osdi`. This shows that a library is self-consistent and computes the
reference's numbers; it cannot show that a simulator loads it (none is installed here).

**Run** (`check: run`). The real driver builds an executable with the test's `//@ args:`,
runs it with the `//@ run:` arguments, and compares its output with `<stem>.run.golden`;
it is run a second time with `--batch 37`, which must not fail. A Verilog design
(`backend/digital_*.v`) is a compiled program that prints what `vamsc --run` prints (the
golden is the run's transcript); an analog top module with point arguments
(`backend/node_form_run.va`) prints the node form of a default build.

**VPI** (`check: vpi`, `tests/vpi/`). `//@ run: app.c [more.c]` names the applications
beside the design; `vamsc-test` builds each with `cc -shared` (`-I include/vams/vpi`),
runs the `vamsc` binary in a scratch directory with `--run --vpi=<each library>` and the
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

The `//!` lines are the testbench; `vamsc --run` executes it and its transcript is
`<name>.out.golden`. With `//! print none` the transcript is only what the model prints, so
write a `$strobe` per value you want pinned and say in the test's header comment what the
values must be. A `.v` file is a Verilog design for the digital simulator (no `//!` lines;
its `$display` output is the transcript). These references are the oracle the compiled
routes are compared with, and nothing in this tree checks them but these goldens, the unit
tests and the conformance suite: work the expected numbers out by hand before you bless.
Exit statuses: analog 1 a failed run, 2 an unknown directive or name, 77 a directive or
construct the runner cannot express; digital 1 compile-time errors, 3 a run-time error.

**Compiled routes against `--run`** (`vamsc-test --exe-vs-run`, a step of `check.sh`).
Every source of `tests/run`, `tests/backend`, `tests/mixed` and `tests/vpi` that runs (a
Verilog design, or a `//!` testbench) goes through `vamsc --run` and through
`vamsc --emit=exe` and its program; an analog testbench also through the contract library
and the OSDI library of the same source (`--emit=shared|osdi --testbench-device`,
`./model --device=lib:|osdi:`). Standard output, standard error and the exit status must
be equal. A known difference is a line of `tests/exe_vs_run.known` (`lib:` / `osdi:`
prefixes for the library routes) with its reason; a listed source that agrees again fails
the step too. OSDI transcripts are compared with each point's text moved behind its
numbers (OSDI delivers it at accept time). Nothing to write: a new transcript test is
covered automatically.

**RTLIL** (`tests/rtlil/`). A golden test whose command is `--emit=rtlil`, plus lines for
the second checker:

    //@ args: --emit=rtlil
    //@ exit: 1                           only for a refusal (the golden then holds the diagnostics)
    // cosim: en=1 : clk=1 : clk=0        a stimulus (any number of such lines)
    // cosim: no-random                   only the listed stimuli
    // cosim: reference inputs/flat.v     compare the ports with the cycle model of this
    //                                    other source (a design with instances)
    // cosim: skip <why>                  structure only

`vamsc-test` compares the text with `<name>.out.golden`. `check.sh` then runs
`tools/rtlil_check.py --suite tests/rtlil --vamsc <build>/vamsc --fuzz 60`, which parses
every golden, checks its structure, evaluates it with a small RTLIL interpreter and
compares it, signal by signal and step by step, with the two-state cycle model
(`--emit=exe --cycle-model`) of the same source on the `cosim:` stimuli and on random
sequences; then it does the same for 60 generated designs. Yosys is the real judge of an
RTLIL file and has never been run on these: read a new golden against its source before
blessing it. `docs/notes/rtlil.md` says what must be written for each construct.

**Contract host** (`tests/host/*.cva`, `*.cv`). Not run by `vamsc-test` (the extensions
keep them out): the unit test `the_device_contract_serves_a_c_host` builds each file with
`--emit=shared` and runs `vamsc-contract-host` once per `//@ host[NAME]: ARGS` line,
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
in this tree and not part of `check.sh`; `tools/conformance/` runs vamsc against a
checkout of it:

    python3 tools/conformance/run.py --vamsc build-dev/vamsc --suite <checkout> \
            --tsv /tmp/me.tsv --compare docs/conformance/baseline.tsv   # exit 1 on a regression
    python3 tools/conformance/run.py ... --filter ch04_expressions      # one chapter
    python3 tools/conformance/run.py ... --compare-via --via=exe        # compiled programs against --run
    python3 tools/conformance/run.py ... --vpi-apps --filter verilog/pli    # the suite's VPI applications (opt-in)
    python3 tools/conformance/selftest.py                               # after changing the runner
    python3 tools/conformance/kernels.py ...                            # both kernel families vs the interpreter

A legal fixture is compiled and, when it has a testbench, run with `vamsc --run`; its
transcript is judged against what the fixture states. An illegal one passes only if vamsc
refuses it and accepts the legal twin it names. `--via=exe|lib|osdi` judges the analog
fixtures through a compiled route instead, and `--compare-via` lists the fixtures whose
verdict differs from `--run`'s (`--known` takes the lists in
`tools/conformance/known_via_*.txt`). Compare runs by fixture name (`--compare`), never by
count, and do not edit `docs/conformance/baseline.tsv` or `gaps.tsv` in a branch: the
main session regenerates them. The score, the verdicts and the gap list are explained in
`docs/conformance/README.md`; README.md, "Conformance suite", says what the score does and
does not measure. The current baseline: Verilog-A 1,849 of 2,065, Verilog 1,193 of 1,274,
Verilog-AMS 667 of 739.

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
5. If the change can affect speed or memory, compare `vamsc-bench` before and after.

Hygiene the runner enforces: a test file without `//@` directives fails; an expectation
file that no test produces is reported as stale (and removed by `--bless`).

## Fuzzing

`tests/fuzz/fuzz_frontend.cpp` is one entry point built two ways. `vamsc-fuzz-smoke`
(always built, part of `check.sh`) mutates the test sources with a deterministic
generator, so a failure is reproducible from `--seed` and the iteration count.
With clang, `cmake -DVAMS_FUZZ=ON` also builds coverage-guided libFuzzer targets:
`vamsc-fuzz-lex`, `vamsc-fuzz-pp`, `vamsc-fuzz-parse` and `vamsc-fuzz-full` (one stage
each), and `vamsc-fuzz`, where the first input byte picks the language and the stage.
`tests/fuzz/corpus/` holds seeds. To shrink a failing input, see
`tools/reduce/interesting.sh`.
