# The test area

Every part of the compiler has a place here where it can be tested on its own. After any
change to the compiler, run everything with one command from the project root:

    ./check.sh                 # build, unit tests, all suites, fuzz smoke, benchmark
    ./check.sh --sanitize      # the same under AddressSanitizer + UBSan
    ./check.sh --bless         # accept the current output as the new expectation

| Suite | Tests this stage | How it is checked |
|---|---|---|
| `unittests/` (next to `tests/`) | arena, SoA tables, interners, compile-time tables, source manager, token tables, query engine, dataflow, IR builder/verifier, option parsing, sessions | C++ `TEST` / `CHECK` |
| `lexer/` | tokens, lexical errors | golden `--dump=tokens`, UI |
| `preproc/` | macros, conditionals, includes, keyword sets, language modes | golden `--dump=pp` (shows macro provenance), UI |
| `parser/` | every syntax node, precedence, error recovery, language gating | golden `--dump=ast`, UI |
| `sema/` | name resolution, typing, access functions, contexts, back-traces | UI + rendered `.stderr` |
| `consteval/` | parameter evaluation, ranges, elaboration and overrides | golden `--dump=consts` / `--dump=elab`, UI |
| `hir/` | typed HIR, the item tree | FileCheck on `--dump=hir`, golden `--dump=items` |
| `amir/` | analog lowering, each pass, `--dump-after` | FileCheck on `--dump=amir` |
| `dmir/` | digital lowering | golden / FileCheck on `--dump=dmir` |
| `autodiff/` | the Jacobian from the autodiff pass | numeric: against finite differences |
| `backend/` | the LLVM back end: kernel plans (binding times, packs), LLVM IR, analog executables under every code-generation option, compiled digital models (`digital_*.v`) | golden, FileCheck, `backend` (built, run, compared with the IR interpreter) and `run` (built, stepped, compared with a golden trace) |
| `diff/` | the back end on more models | differential: an executable vs the IR interpreter; `run_external.sh` vs other compilers |
| `run/` | the reference runner and interpreter: `//!` testbenches, display tasks, Newton, backward Euler | golden: the transcript of `vamsc --run` (`//@ args: --run`) |
| `incremental/` | which queries re-run after an edit | multi-step `.inc` scripts |
| `driver/` | CLI flags, JSON schema, exit codes | golden |
| `fuzz/` | the whole compiler on arbitrary bytes | must not crash; trees and IR must verify |
| `bench/` | throughput and memory per stage | lines/s against a recorded baseline |

All data-driven suites are run by one binary, `vamsc-test`, which links the compiler as
a library (no process is spawned per test). It always passes `--verify-each`, so the IR
verifier runs after every pass in every test.

    build/vamsc-test --root .                       # everything
    build/vamsc-test --root . --filter sema/        # one suite, or any substring of a path
    build/vamsc-test --root . --list
    build/vamsc-test --root . --bless               # rewrite .golden / .stderr files

## Writing a test

A test is one source file. Lines starting with `//@` say how to run it:

    //@ check: golden | ui | filecheck | numeric | backend | run
    //@ stage: sema            run the pipeline up to this stage      (--stop-after)
    //@ dump: ast              print this form and compare it         (--dump)
    //@ args: -D FAST -x verilog-a
    //@ eval: a=1.5 b=0        operating point (numeric, backend)
    //@ exit: 1                expected exit status
    //@ revisions: fast slow   run once per revision
    //@[fast] args: -D FAST    a directive for one revision only

`check:` can be left out: a file with `//~` annotations is a UI test, one with
`// CHECK:` lines a FileCheck test, anything else a golden test.

**Golden** (`check: golden`). The output of `--dump=<what>` (plus rendered diagnostics,
if any) must equal `<name>.<what>.golden` (`<name>.<revision>.<what>.golden` with
revisions). Create or update the file with `--bless` and read the diff.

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
`--vector-width=8`, ...). It is run at the `//@ eval:` point twice: once through the
scalar kernel and once with `--batch 37`, where the runtime also checks every instance
of the SIMD batch kernel against the scalar kernel. Every contribution and Jacobian
entry of both runs is compared with the interpreter. Skipped (not failed) when there is
no `cc` to link with. The LLVM IR tests in `tests/backend/llvm_*.va` name x86-64 vector
math symbols and expect an x86-64 glibc host.

**Run** (`check: run`). The real driver builds an executable, which is run with the
`//@ run:` arguments; its output is compared with `<stem>.run.golden`. For a digital top
module the arguments are steps separated by `:` (`en=1 : clk=1 : clk=0`), and the output
is the value of every signal after each step. The program is run a second time with
`--batch 37`, where the runtime drives 37 instances with varied inputs through the SIMD
batch kernel and compares each with the single-instance kernel. There is no reference
simulator for digital code in this tree: check a new golden by hand before blessing it.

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
