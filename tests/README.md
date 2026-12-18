# The test area

Every part of the compiler has a place here where it can be tested on its own. After any
change to the compiler, run everything with one command from the project root:

    ./check.sh                 # build, unit tests, all suites, RTLIL check, fuzz smoke, benchmark
    ./check.sh --sanitize      # the same under AddressSanitizer + UBSan
    ./check.sh --bless         # accept the current output as the new expectation

Today that is 141 unit tests and 215 data-driven tests in 15 suites (153 files, a
revision counting as a test: 74 golden, 35 UI, 24 FileCheck, 14 numeric, 34 `backend`,
21 `osdi`, 7 `run`, 6 incremental scripts), the RTLIL checker over the 16 tests of
`rtlil/` and 60 generated designs, and the fuzz smoke run (152 seeds in 3 languages and
3,000 mutated inputs). The RTLIL
step needs `python3` and is skipped without it. The conformance suite is not part of
`check.sh` (it needs a checkout of the suite): see [Conformance](#conformance) below.

| Suite | Tests this stage | How it is checked |
|---|---|---|
| `unittests/` (next to `tests/`) | arena, SoA tables, interners, compile-time tables, source manager, token tables, query engine, dataflow, IR builder/verifier, the simplifier's exactness, option parsing, sessions; four-state vectors (`test_logic.cpp`), the display formatter (`test_format.cpp`), the reference interpreter and the testbench parser (`test_machine.cpp`), the RTLIL emitter (`test_rtlil.cpp`), the back end through `dlopen`, the node-form plan and the OSDI layout (`test_backend.cpp`) | C++ `TEST` / `CHECK` |
| `lexer/` | tokens, lexical errors | golden `--dump=tokens`, UI |
| `preproc/` | macros, conditionals, includes, keyword sets, language modes | golden `--dump=pp` (shows macro provenance), UI |
| `parser/` | every syntax node, precedence, error recovery, language gating | golden `--dump=ast`, UI |
| `sema/` | name resolution, typing, access functions, contexts, back-traces | UI + rendered `.stderr` |
| `consteval/` | parameter evaluation, ranges, elaboration and overrides | golden `--dump=consts` / `--dump=elab`, UI |
| `hir/` | typed HIR, the item tree | FileCheck on `--dump=hir`, golden `--dump=items` |
| `amir/` | analog lowering, each pass, `--dump-after` | FileCheck on `--dump=amir` |
| `dmir/` | digital lowering | golden / FileCheck on `--dump=dmir` |
| `autodiff/` | the Jacobian from the autodiff pass | numeric: against finite differences |
| `backend/` | the LLVM back end: kernel plans (binding times, packs, the node form), LLVM IR, analog executables under every code-generation option, the node kernels, OSDI libraries (`osdi_*.va`), compiled digital models (`digital_*.v`) | golden, FileCheck, `backend` (built, run, compared with the IR interpreter), `osdi` (built, loaded by the OSDI host, compared with the IR interpreter or a golden) and `run` (built, stepped, compared with a golden trace) |
| `diff/` | the back end on more models | differential: an executable vs the IR interpreter; `run_external.sh` vs other compilers (never run: OpenVAF is not installed) |
| `run/` | the reference runner and interpreter: `//!` testbenches, display tasks, events, analog operators, functions, branch flows, retained variables, Newton, backward Euler | golden: the transcript of `vamsc --run` (`//@ args: --run`), `<name>.out.golden` |
| `rtlil/` | the Yosys RTLIL output (`--emit=rtlil`) and its refusals | golden (`<name>.out.golden`); then `tools/rtlil_check.py` reads every golden back, checks its structure and co-simulates it with the compiled model |
| `host/` | not a suite: `osdi_host.c`, the OSDI test host (`build/vamsc-osdi-host`) that `check: osdi` runs | |
| `incremental/` | which queries re-run after an edit | multi-step `.inc` scripts |
| `driver/` | CLI flags, JSON schema, exit codes | golden |
| `fuzz/` | the whole compiler on arbitrary bytes | must not crash; trees and IR must verify |
| `bench/` | throughput and memory per stage | lines/s against a recorded baseline |

All data-driven suites are run by one binary, `vamsc-test`, which links the compiler as
a library (no compiler process is spawned per test; the `backend`, `run` and `osdi`
checks do run the program or library they built). It always passes `--verify-each`, so
the IR verifier runs after every pass in every test.

    build/vamsc-test --root .                       # everything
    build/vamsc-test --root . --filter sema/        # one suite, or any substring of a path
    build/vamsc-test --root . --list
    build/vamsc-test --root . --bless               # rewrite .golden / .stderr files

## Writing a test

A test is one source file. Lines starting with `//@` say how to run it:

    //@ check: golden | ui | filecheck | numeric | backend | osdi | run
    //@ stage: sema            run the pipeline up to this stage      (--stop-after)
    //@ dump: ast              print this form and compare it         (--dump)
    //@ args: -D FAST -x verilog-a
    //@ eval: a=1.5 b=0        operating point (numeric, backend, osdi)
    //@ run: en=1 : clk=1      arguments of the compiled program (run) or of the OSDI host (osdi)
    //@ exit: 1                expected exit status
    //@ revisions: fast slow   run once per revision
    //@[fast] args: -D FAST    a directive for one revision only

`check:` can be left out: a file with `//~` annotations is a UI test, one with
`// CHECK:` lines a FileCheck test, anything else a golden test.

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
point by the IR interpreter, and every Jacobian entry the autodiff pass produced is
compared with a central finite difference, resistive and reactive parts separately.

**Backend** (`check: backend`). The real driver builds an executable through the LLVM
back end (with the test's `//@ args:`, so revisions can cover `-O0`, `--pack=all`,
`--vector-width=8`, ...), always adding `--branch-form`, so that the program has both
forms. It is run at the `//@ eval:` point twice in the branch form (`--branch --ddt
0.25`): once through the scalar kernel `eval` and once with `--batch 37`, where the
runtime also checks every instance of the SIMD batch kernel against the scalar kernel.
Every contribution and Jacobian entry of both runs is compared with the interpreter.
Then the node form, which is what a build without `--branch-form` has, is compared the
same way: `./model --raw --nodes` and `--nodes --batch 37` against a reference derived
from the interpreter (`nodeReference` in `tools/vamsc-test/main.cpp`): the current and
the charge of every node, dI/dV and dQ/dV of every entry, and that no non-zero element
is missing from the Jacobian pattern. For a module without a node form the program must
exit with status 4. Values are compared with a tolerance of 1e-9 relative to the sum of
the magnitudes of the terms that make them up (so a charge of 1e-12 C is really
checked); NaN equals NaN and an infinity only itself. Skipped (not failed) when there is
no `cc` to link with. The LLVM IR tests in `tests/backend/llvm_*.va` name x86-64 vector
math symbols and expect an x86-64 glibc host.

A `backend` test can only be written for a model the kernels compile. A model with a
system task, an analog operator other than `ddt`, an event or any other interpreter-only
construct is refused by the back end (`VA0902`); its test is a `tests/run/` transcript.

**OSDI** (`check: osdi`). The real driver builds `<name>.osdi`, and the OSDI host
(`tests/host/osdi_host.c`, built as `build/vamsc-osdi-host`; `$VAMSC_OSDI_HOST`
overrides the path) loads it with `dlopen` and drives it through the OSDI interface
alone. Two checks, either or both:

    //@ eval: a=0.6 k=0 is=2e-14 inst.rs=25 inst.$mfactor=2 $temperature=348.15

Node voltages, model parameters, `inst.name=value` instance parameters; plain numbers
(`2000`, not `2k`). The residuals, charges and Jacobian the host loads are compared with
the interpreter, scaled by `$mfactor`; the host also checks the rest of the interface
against itself, and its exit status must be 0.

    //@ run: --describe
    //@ exit: 3

The host's arguments for a golden run: its standard output must equal
`<name>.osdi.golden`, and `//@ exit:` is the host's status (3: a setup call reported an
error; what it reported is in the golden). A refusal of `--emit=osdi` itself is an
ordinary UI test with `//@ args: --emit=osdi` (`osdi_refused_*.va`). This shows that a
library is self-consistent and computes the interpreter's numbers; it cannot show that
a simulator loads it (none is installed here).

**Run** (`check: run`). The real driver builds an executable (with the test's `//@ args:`
only, so by default without `--branch-form`), which is run with the `//@ run:` arguments; its output is compared with
`<stem>.run.golden`. For a digital top module the arguments are steps separated by `:`
(`en=1 : clk=1 : clk=0`), and the output is the value of every signal after each step.
The program is run a second time with `--batch 37`, where the runtime drives 37
instances with varied inputs through the SIMD batch kernel and compares each with the
single-instance kernel. For an analog top module (`backend/node_form_run.va`) the
arguments are an operating point and the output is the node form a default build
prints; with `--batch 37` the runtime checks `eval_nodes_batch` against `eval_nodes`.
There is no reference simulator for digital code in this tree: check a new golden by
hand before blessing it.

**Transcripts** (`tests/run/`). A golden test whose command is `--run`:

    //@ args: --run
    //@ exit: 77              only for a run that must end with a status other than 0
    //! bias V(gnd) = 0
    //! sweep V(in) = 0, 0.5, 1
    //! solve
    //! print none

The `//!` lines are the testbench; `vamsc --run` executes it on the reference
interpreter and its transcript is `<name>.out.golden`. With `//! print none` the
transcript is only what the model prints, so write a `$strobe` per value you want
pinned and say in the test's header comment what the values must be. This interpreter is
the oracle that `backend` and `osdi` tests compare compiled code with, and nothing in
this tree checks it but these goldens, two unit tests and the conformance suite: work
the expected numbers out by hand before you bless. Exit statuses: 1 a failed run, 2 an
unknown directive or name, 77 a directive or construct the runner cannot express.

**RTLIL** (`tests/rtlil/`). A golden test whose command is `--emit=rtlil`, plus lines for
the second checker:

    //@ args: --emit=rtlil
    //@ exit: 1                           only for a refusal (the golden then holds the diagnostics)
    // cosim: en=1 : clk=1 : clk=0        a stimulus (any number of such lines)
    // cosim: no-random                   only the listed stimuli
    // cosim: reference inputs/flat.v     compare the ports with the compiled model of this
    //                                    other source (a design with instances)
    // cosim: skip <why>                  structure only

`vamsc-test` compares the text with `<name>.out.golden`. `check.sh` then runs
`tools/rtlil_check.py --suite tests/rtlil --vamsc build/vamsc --fuzz 60`, which parses
every golden, checks its structure, evaluates it with a small RTLIL interpreter and
compares it, signal by signal and step by step, with the compiled model of the same
source on the `cosim:` stimuli and on 8 random sequences; then it does the same for 60
generated designs. Yosys is the real judge of an RTLIL file and has never been run on
these: read a new golden against its source before blessing it.
`docs/notes/rtlil.md` says what must be written for each construct.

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

    python3 tools/conformance/run.py --vamsc build/vamsc --suite <checkout> \
            --tsv /tmp/me.tsv --compare docs/conformance/baseline.tsv   # exit 1 on a regression
    python3 tools/conformance/run.py ... --filter ch04_expressions      # one chapter
    python3 tools/conformance/selftest.py                               # after changing the runner

A legal fixture is compiled and, when it has a `//!` testbench, run with `vamsc --run`
on the reference interpreter; its transcript is judged against what the fixture states.
An illegal one passes only if vamsc refuses it and accepts the legal twin it names. The
runner also tries `--emit=lib` on every fixture that compiles and records the outcome
in the `detail` column, without judging it. Compare runs by fixture name (`--compare`),
never by count, and do not edit `docs/conformance/baseline.tsv` or `gaps.tsv` in a
branch: the main session regenerates them. The score, the verdicts and the gap list are
explained in `docs/conformance/README.md`; README.md, "Conformance suite", says what the
score does and does not measure (it is the interpreter's, not compiled code's).

At `52f855c` a whole run reproduced the baseline byte for byte (Verilog-A 565 of 2,065,
Verilog-AMS 43 of 739, Verilog 0 of 1,274) and the self-test passed its 49 cases.

## Checklist for a change to the compiler

1. Add or change the tests for the stage you touched (table above). A new diagnostic
   needs a UI test; a new syntax node a parser golden; a new IR op or pass a FileCheck
   test; anything that changes numbers a numeric and a backend test. Anything the
   reference interpreter executes (a system task, an analog operator, an event) gets a
   `tests/run/` test: a small model with `//!` directives whose transcript states the
   expected values, checked by hand before it is blessed.
2. `./check.sh`. If expectation files differ and the new output is what you intend,
   `./check.sh --bless`, then review the diff of `tests/` like code.
3. `./check.sh --sanitize` before merging anything that touches memory layout, the
   lexer or the parser.
4. If the change can affect speed or memory, compare `vamsc-bench` before and after.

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
