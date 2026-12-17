# vamsc: a compiler skeleton for Verilog, Verilog-A and Verilog-AMS

`vamsc` is the skeleton of a compiler, not a finished one. Every stage of the pipeline
exists, is wired to the next, and can be run, dumped and tested on its own; the
*language* coverage is deliberately small. The point is that the architecture is in
place, so growing the compiler means adding rows to tables and cases to switches, with
the build and the tests telling you what is still missing.

Written in C++23. Built and tested with GCC 13.3 and Clang 18 (see [C++23](#c23)).
Dependencies: the C++ compiler, the LLVM shared library (version 18 or newer; its
headers are optional, see [Machine code](#machine-code-llvm)), a C compiler driver
(`cc`) to link what it produces, and optionally CMake.

Contents:
[Quick start](#quick-start) ·
[Three languages](#one-driver-three-languages) ·
[Pipeline](#pipeline) ·
[Design rules](#design-rules) ·
[**Where to change what**](#where-to-change-what) ·
[**Performance: SIMD, threads, vector code**](#performance-simd-threads-vector-code) ·
[Machine code](#machine-code-llvm) ·
[Compiler features](#compiler-features-and-where-they-live) ·
[Tests](#tests) ·
[Conformance with the research report](#conformance-with-the-research-report) ·
[C++23](#c23) ·
[Limits and roadmap](#limits-and-roadmap)

## Quick start

    ./check.sh                              # build + every test suite; run after every change
    build/vamsc model.va                    # compile (language from the extension)
    build/vamsc model.va --dump=amir        # look at any intermediate form
    build/vamsc model.va --emit=exe -o model   # machine code through LLVM: an executable ...
    ./model a=1.5 b=0                          # ... that evaluates the top module at a point
    build/vamsc model.va --emit=lib            # libmodel.a   (--emit=shared: libmodel.so)
    build/vamsc model.va --dump=kernel         # what the back end sees: binding times, vector packs
    build/vamsc model.va --dump=llvm           # the LLVM IR it builds
    build/vamsc model.va --eval=a=1.5,b=0   # evaluate currents and Jacobian at a point
    build/vamsc --watch model.va            # recompile incrementally on every save
    build/vamsc --explain VA0310            # long explanation of a diagnostic
    build/vamsc --help

Without CMake: `./build.sh` (plain compiler invocations, output in `build-plain/`).

What works end to end today, on a small language subset:

| Input | Path through the compiler |
|---|---|
| Verilog-A: natures, disciplines, modules, ports, nets, parameters with ranges, variables, branches, `analog` blocks with assignments, `if`/`else`, contributions, math built-ins, `ddt` | lex → preprocess → parse → item tree → sema → elaborate → AMIR (SSA) → simplify → autodiff → DCE → if-convert → LLVM IR → object code → executable, static library or shared library; plus an interpreter for the IR |
| Verilog: `wire`/`reg`, `assign`, `always @(...)`, `initial`, blocking and non-blocking assignment, `if`/`else` | the same front end → DMIR (one CFG per process) → LLVM: a compiled, cycle-based model in the manner of Verilator (flat state array, statically scheduled `eval`, a SIMD batch kernel), in the same library or executable as the analog kernels |
| Verilog-AMS: both of the above in one module; hierarchy with parameter overrides | both IRs |

Speed and storage are in [Performance](#performance-simd-threads-vector-code).
`build/vamsc-bench` reproduces every number there.

## One driver, three languages

Like `gcc` choosing C or C++, one binary compiles all three languages. The language of
an input comes from its extension, and `-x` overrides it:

| Language | Extension | Flag | Alias |
|---|---|---|---|
| Verilog (digital) | `.v`, `.vh` | `-x verilog` | `vlogc` |
| Verilog-A (analog) | `.va` | `-x verilog-a` | `vac` |
| Verilog-AMS (both) | `.vams`, anything else | `-x verilog-ams` | `vamsc` |

The aliases work the way `gcc`/`g++` do: symlink the binary under the other name and it
defaults to that language.

How the languages relate matters for the design. Verilog-AMS is the superset. Verilog
and Verilog-A are two *different* subsets of it (digital and analog); Verilog-A is not a
superset of Verilog. So there is one front end, not three (this is how Clang handles C,
C++ and Objective-C, as opposed to gcc's separate `cc1`/`cc1plus`), and a bit mask says
which languages have what:

* every keyword in `tokens.def` has a mask of the languages that reserve it. `analog` is
  a keyword in Verilog-A/AMS and a plain identifier in Verilog. The lexer is
  language-independent; the preprocessor demotes non-reserved keywords to identifiers,
  which is also how `` `begin_keywords `` works;
* every syntax node in `ast_nodes.def` and every built-in in `builtins.def` has a mask
  of the languages that have it. Using an `always` block in a `.va` file is reported as
  `VA0207`, with the flag that would accept it;
* after the front end the language only decides which IRs are produced: Verilog skips
  AMIR, Verilog-A skips DMIR.

## Pipeline

```
 source text
   │ lex            src/lex/         RawTokens: 5 bytes per token, per file, language-independent
   │ preprocess     src/pp/          TokenStream: macros, includes, `ifdef, keyword sets; macro provenance
   │ parse          src/parser/      Ast: struct-of-arrays, 13 bytes per node
   │ items          src/items/       ItemTree: declarations with stable ids   ← incremental firewall
   │ sema           src/sema/        HIR: resolved, typed, constants evaluated (per module)
   │ elab           src/sema/        instance hierarchy, parameter environments
   │ lower          src/lower/       AMIR (analog, SSA CFG)   and   DMIR (digital, CFG per process)
   │ opt            src/ir/ src/pass/  simplify → autodiff (Jacobian) → dce     (passes.def)
   │ emit           src/backend/     per codegen unit, in parallel: if-convert → binding times → packs →
   │                                 LLVM IR (setup, eval, eval_batch per module) → LLVM passes → object code;
   │                                 digital: classify and order the processes → LLVM IR (dinit, deval, deval_batch)
   ▼ link           src/backend/     executable (with runtime/), static library, or shared library
```

Each arrow is one function, declared in the header of the same name under
`include/vams/`. `--stop-after=<stage>` stops after any of them, `--dump=<form>` prints
what a stage produced, `--time` times them.

Directory map:

```
include/vams/defs/    the tables: every .def file is a single source of truth
include/vams/base/    arena, MultiArray (SoA), FlatIndex (SIMD hash table), interners, simd.h, thread pool
include/vams/simd/    the SIMD kernels' interface; src/simd/ is compiled once per instruction set
include/vams/…        one directory per stage, mirrored by src/…
src/driver/           batch pipeline (compilation.cpp), incremental session (session.cpp), options
tools/vamsc/          the driver binary            tools/vamsc-test/   the test runner
tools/vamsc-bench/    the benchmark                tools/gen/          build-time generator
tools/reduce/         test-case reduction script   stdlib/             disciplines.vams, constants.vams
runtime/              vams_model.h (the ABI of generated code) and the `main` linked into executables
docs/diag/            one long explanation per diagnostic code (embedded into the binary)
unittests/  tests/    the test area (tests/README.md)
```

## Design rules

These are the decisions the code base follows everywhere. They are what "optimal" was
taken to mean; where two goals pull apart, the choice is stated.

**1. Data-oriented storage.** Hot data is flat arrays of small plain structs, referred
to by 32-bit ids, never by pointer.

| Data | Layout | Bytes |
|---|---|---|
| token | `MultiArray<kind u8, offset u32>`; length recomputed from the text | 5 |
| syntax node | `MultiArray<kind u8, main_token u32, lhs u32, rhs u32>` + one `extra` array | 13 |
| HIR expression | `MultiArray<op u8, type u8, a u32, b u32, node u32>` | 14 |
| IR instruction | `{op u8, type u8, flags u16, a u32, b u32, c u32}`, source map in a side table | 16 |
| identifier | `Symbol` into a `StringInterner` | 4 |
| type, constant, nature, discipline, parameter environment | `InternId` into an `InternPool`: equality is an integer compare | 4 |
| source location | one `u32` across all files; top bit marks a macro-expansion entry | 4 |

`MultiArray<Ts...>` (`base/soa.h`) is struct-of-arrays in one allocation: no padding,
one contiguous column per field, and every table hashes and serialises as flat bytes.
Cold data (diagnostics, the macro table, scopes being built) uses ordinary `std::`
containers; nothing on the hot path does.

**2. Compile-time tables.** Everything enumerable lives in a `.def` file under
`include/vams/defs/` and is expanded by X-macros into enums and `constexpr` tables.
`consteval` functions derive the rest inside the C++ compiler: the keyword perfect hash,
the punctuation longest-match table, the character-class table, the operator precedence
table, sorted lookup maps. A malformed table (duplicate spelling, unsorted diagnostic
codes, a diagnostic without documentation, no perfect-hash seed) is a build error with a
message. Where a row needs code (its value, its derivative, its machine code, its
lowering), the switch over the generated enum has no `default` and the build uses
`-Werror=switch`, so adding a row makes the compiler list the places that must handle it.

**3. Diagnostics cost nothing until they happen.** A diagnostic stores token indices.
Line and column, source snippets, macro back-traces and include chains are computed only
when it is rendered. Stages never stop at the first error: the lexer and parser recover
and continue, sema poisons (`Type::Error`) so one mistake is reported once.

**4. Stages are pure functions; modules are the unit of work.** Sema, lowering and the
passes take one module and touch nothing else. That one property gives three things:
the batch driver is a plain loop, modules are lowered and optimised in parallel with
identical output for any `-j`, and the incremental engine can memoise per module.

**5. Batch and incremental share code, not cost.** `runPipeline` calls the stage
functions directly. The incremental session wraps the same functions as queries. A
one-shot compile pays nothing for incrementality.

Where goals conflict:

| Conflict | Choice |
|---|---|
| incremental reuse vs raw batch speed | same functions; memoisation only in `--watch` sessions |
| lossless syntax tree vs compact tree | compact SoA tree; comments kept in a side table on request (`--keep-trivia`) |
| rich diagnostics vs speed | store ids, render lazily |
| declarative tables vs plain tooling | X-macros and `consteval`; one small C++ generator (`tools/gen/`) for embedding the docs |
| parallelism vs determinism | per-task diagnostic sinks, merged in input order, then sorted by position |
| one IR vs two | two dialects (analog equations, digital events) on one shared IR core |

## Where to change what

For each kind of change: the files to touch, in order, what the build or the tests will
force you to do, and which tests to add. `grep -rn EXTEND src include` lists the
extension points in the code; the main ones are tagged `EXTEND(syntax)`,
`EXTEND(builtin)`, `EXTEND(hir-op)`, `EXTEND(amir-op)` and `EXTEND(directive)`.

### A keyword, a punctuation token, an operator

1. `defs/tokens.def`: one `KEYWORD(Name, "spelling", langMask)` or `PUNCT(Name, "spelling")`.
   Nothing else for the lexer: the enum, the perfect hash and the longest-match table are
   regenerated. (Punctuation longer than 4 characters: raise the bound in
   `makePunctTable`, `lex/token.h`.)
2. An operator also needs one line in `defs/operators.def`: precedence, associativity and
   the HIR operation it means. The Pratt parser picks it up from the table.
3. If the HIR operation is new, add it (see [an HIR operation](#an-hir-operation)), and
   give it a typing rule in `binaryExpr` / `expr` in `src/sema/sema.cpp`.

Tests: the unit tests iterate over the token table, so the new row is covered at once.
Add a line to `tests/lexer/basic.va`, an expression to `tests/parser/expressions.va`,
and re-bless.

### A compiler directive

1. `defs/tokens.def`: `DIRECTIVE(Name, "spelling", true)`.
2. `src/pp/preprocessor.cpp`, `Preprocessor::directive`: a `case`. Directives marked
   `false` are recognised and skipped with warning `VA0110`.

Tests: `tests/preproc/` (golden `--dump=pp`; errors in `errors.va`).

### A declaration or a statement

Worked order for, say, `while` loops or `ground` declarations:

1. `defs/ast_nodes.def`: a `NODE` row with its child schema and language mask. The
   dumper, the child walker, the visitor and the tree verifier need no change.
2. `src/parser/parser.cpp`: a `case` in `parseModuleItem` or `parseStatement`, and the
   starting keyword in the synchronisation sets at the top of the file if it should stop
   error recovery. Call `requireLang(NodeKind::X, …)` if not every language has it.
   Until this exists, the keyword is reported as `VA0208` "reserved but not implemented".
3. `include/vams/sema/hir.h`: how it is represented once resolved (an `HStmtKind`, or a
   new record in `HModule`). `src/sema/hir.cpp`: print it in `dumpStmt` / `dumpModule`.
4. `src/sema/sema.cpp`: a `case` in `runModule` or `stmt` with its checks.
5. `src/lower/lower_amir.cpp` and `lower_dmir.cpp`: the `stmt` switches are exhaustive
   over `HStmtKind`, so both stop compiling until the new kind is lowered or explicitly
   reported with `unimplemented(...)` (`VA0902`).
6. If elaboration must see it (anything that changes a module's interface), add it to
   `interfaceFingerprint` in `src/sema/hir.cpp`, or incremental builds will not notice
   the change.

Tests: a golden in `tests/parser/`, UI tests for each new error in `tests/sema/`, a
FileCheck test in `tests/amir/` or `tests/dmir/`, and for analog behaviour a
`tests/autodiff/` and a `tests/diff/` test.

### An expression form

1. `defs/ast_nodes.def`: a `NODE` row.
2. `src/parser/parser.cpp`: `parsePrimary` (or `parseUnary`).
3. `src/sema/sema.cpp`: a `case` in `expr` that yields a typed HIR expression.

### A built-in function, analog operator or system function

1. `defs/builtins.def`: one row (name, arity, class, language mask).
2. The build now fails in three exhaustive switches until you supply:
   its value in `evalBuiltin` (`src/sema/builtins.cpp`; used by the constant evaluator,
   the simplifier and the interpreter alike), its derivative in `builtinDerivative`
   (`src/ir/autodiff.cpp`), and how it is computed in `mathFn`
   (`src/backend/llvm_codegen.cpp`): the name of its libm function (its vector versions
   in libmvec are then used automatically) or of an LLVM intrinsic. A rough cost for the
   packer goes in `scalarCost` (`src/ir/codegen_prep.cpp`).
3. An analog operator (class `AnalogOp`) also needs lowering in the `Call` case of
   `src/lower/lower_amir.cpp`; until then it is reported as `VA0902`. The context rules
   (not in constants, not in digital processes, not under a signal-dependent condition)
   come from the class and need no code.

Tests: add the function to `tests/autodiff/nonlinear.va` (its derivative is then checked
against finite differences) and to `tests/backend/run_options.va` (the scalar and the
batch kernel are then checked against the interpreter under every code-generation
option); a constant use in `tests/consteval/params.va`.

### A diagnostic, or a warning group

1. `defs/diagnostics.def`: one `DIAG` row. Codes are permanent and must stay in
   ascending order (checked at compile time). A warning names its group in the fifth
   column; that is all `-Wno-<group>` and `-Werror=<group>` need.
2. `docs/diag/<code>.md`: the long explanation shown by `--explain`. The build fails
   without it, and also if a file exists for a code that does not.
3. Report it: `diags.report(DiagId::X, span).arg(…).label(…).secondary(span, …).note(…).help(…).fixit(span, "text")`.
   Use token spans (`DiagSpan::token`, `tokenSpan(ast, node)`), not source positions:
   that is what keeps cached diagnostics valid in incremental builds.

Tests: a `//~ ERROR <code>` annotation in the suite of the stage that reports it; the
rendered text is pinned by the `.stderr` file next to the test.

### A type, a nature or discipline attribute

* A value type: `base/types.h` (`Type` stays one byte), `ConstValue`, `InternPool::get`
  / `value`, the conversions `toReal` / `toInt` / `toType` in `src/sema/sema.cpp`.
* A nature or discipline attribute: the key structs in `base/intern_pool.h`, and
  `analyzeGlobals` in `src/sema/sema.cpp`.

### An HIR operation

1. `defs/hir_ops.def`: one `HOP` row with its shape and the AMIR and DMIR instruction it
   lowers to (`None_` if there is no direct counterpart).
2. `src/sema/const_eval.cpp`: its compile-time value. The switch is exhaustive, so the
   build fails until it is there.
3. Unary and binary operations with instruction columns filled in are lowered by the
   table; no code in `src/lower/`. `Special` shapes need a `case` there.

### An AMIR or DMIR instruction

1. `defs/amir_ops.def` (or `dmir_ops.def`): one row with operand schema and flags. The
   printer, the structural verifier, CSE, dead-code elimination and the pass plumbing
   work from the schema. The first four rows (phi, br, condbr, ret) must stay as they are.
2. Forced by exhaustive switches: LLVM IR in `KernelFn::inst` for AMIR or
   `DigitalFn::process` for DMIR (`src/backend/llvm_codegen.cpp`; write it once, it
   serves one lane and W lanes) and, for AMIR, a derivative rule (or an explicit "no dependence") in `Tangents::of`,
   `src/ir/autodiff.cpp`.
3. Its meaning: arithmetic ops in `evalArith` (`src/ir/amir.cpp`), which the simplifier
   and the interpreter share and which aborts loudly on an op it does not know; anything
   else in `evaluate` (`src/ir/amir_eval.cpp`). Folding rules, if any, in
   `AmirBuilder::value`.
4. A new operand kind: `ir::Operand` in `ir/ir_core.h` plus the dialect hooks
   (`amirHooks`, `dmirHooks`) that bound-check and print it.
5. Code generation, in `src/ir/codegen_prep.cpp`: an op that reads something from
   outside the body (like `param` or `potential`) needs its binding time in
   `bindingTimes`; an effect needs its masking rule in `runIfConvert`; arithmetic that
   may share a vector goes into `packable` and `scalarCost`, with the matching case in
   `KernelFn::pack`.

Tests: FileCheck in `tests/amir/` or `tests/dmir/`; verifier cases in
`unittests/test_ir.cpp`.

### An optimisation pass

1. `defs/passes.def`: `PASS(Name, "cli-name", enabledByDefault)` at its position in the
   pipeline. This declares `runName(AmirModule&, PassContext&)`; linking fails until it
   is defined.
2. Define it in `src/ir/` or `src/pass/`. `rebuildAmir` (`src/ir/amir_rebuild.h`)
   re-emits a module through the simplifying builder and calls you after each
   instruction; `runAutoDiff` is the model to copy. A pass must only touch the module it
   is given (they run in parallel).

`--passes=`, `--dump-after=<name>`, `--help` and `--verify-each` pick it up from the
table. Tests: a FileCheck test using `--passes=…,name` or `--dump-after=name`.

### The back end: generated code, its ABI, a target, an output kind

* What a kernel computes: `KernelFn` in `src/backend/llvm_codegen.cpp`. One emitter
  produces `setup`, `eval` and `eval_batch`; `Kernel` says which, `W` how many lanes.
* The ABI (function signatures, the `vams_model` descriptor): `runtime/vams_model.h`
  and its mirror `emitDescriptor`; change both and bump `VAMS_ABI_VERSION`. The runtime
  `main` in `runtime/vams_main.c` is an ordinary user of that header.
* Another LLVM function: the back end uses LLVM's C API. Add the call; if the build
  has no LLVM headers, also add the declaration to `include/vams/backend/llvm_c.h`.
* A target architecture: `initLlvm` (which LLVM target to initialise), `resolveTarget`
  (vector width from CPU features) and `Unit::callMath` (the vector math library's
  naming scheme), all in `llvm_codegen.cpp`.
* An output kind: `EmitKind` (`backend/codegen.h`), `--emit` in
  `src/driver/options.cpp`, the command line in `linkOutput` (`src/backend/link.cpp`).
* A code-generation option: a field of `CodegenOptions`, its flag in `options.cpp`, a
  revision in `tests/backend/run_options.va`.
* The digital part: `DigitalFn::process` (LLVM IR per DMIR op, written once for one
  instance and for W), `makeDigitalLayout` (classifying and ordering processes, the
  private state slots) and `DigitalFn::emitEval` (the schedule), all in
  `llvm_codegen.cpp`. The runtime's stepping loop is `run_digital` in
  `runtime/vams_main.c`.

Tests: `tests/backend/` (kernel plans as goldens, LLVM IR with FileCheck, analog
executables run against the interpreter, digital executables stepped and compared with
hand-checked traces in `digital_*.v`), `unittests/test_backend.cpp` (shared libraries
loaded with `dlopen` and called through the ABI, analog and digital).

### A SIMD kernel, or a loop that should use SIMD

1. Decide which kind it is. A bulk loop over a buffer or a column belongs in the
   kernels: add a field to `simd::Kernels` (`include/vams/simd/kernels.h`), the generic
   implementation in `src/simd/kernels.cpp` (written with `Vec<T>` from `base/simd.h`,
   it is compiled for SSE2, AVX2 and AVX-512 from the one source), and the scalar
   reference in `src/simd/dispatch.cpp`. A probe that must be inlined at its call site
   (like the hash-table group compare in `base/flat_index.h`) uses `VecN<T, N>` directly.
2. `src/simd/kernels.cpp` may include only `<experimental/simd>` and C headers, and all
   helpers stay in its unnamed namespace: it is compiled with several `-m` flag sets,
   and a shared inline function could be linked in its AVX-512 form into code that runs
   on a CPU without AVX-512.
3. Add the comparison with the scalar reference to
   `simd_every_kernel_variant_matches_the_scalar_reference` in `unittests/test_simd.cpp`.

Before reaching for SIMD in a per-token or per-node loop, read the note on latency in
[Performance](#performance-simd-threads-vector-code): the first SIMD lexer here was
slower than the scalar one.

### A pipeline stage, or a `--dump` form

* Stage: a row in `defs/stages.def` (this gives `--stop-after`, `--time` and a valid
  stage name for diagnostics), a block in `runPipeline`, and the matching step in
  `IncrementalSession::build` (`src/driver/session.cpp`).
* Dump: a row in `kDumps` (`driver/options.h`) and the printing call in the same two
  functions. `--help` and option validation follow from the table.

### A query (incremental compilation)

1. `defs/queries.def`: a row.
2. `src/driver/session.cpp`: a struct with `kind`, `Value`, `compute`, `fingerprint`
   (the `Query` concept in `query/query_engine.h` states the contract).
3. Read it with `db.get<Q>(key)` from `build()` or from another query.

The rule that keeps this correct: **the fingerprint must cover everything a consumer can
observe in the value, including the token positions its diagnostics point to.** If a
query deliberately reads something without depending on it (`db.untracked`), the comment
next to it must say which fingerprint covers that read. Do not keep pointers into a
query's value across builds: the value object is replaced whenever the query re-runs.

Tests: a script in `tests/incremental/` asserting which queries `ran:` and which did
`not-ran:` after an edit.

### A data layout

To add a column to a table (say, a flags byte per syntax node): change the
`MultiArray<…>` type and its column enum in the owning struct. Every `push` site stops
compiling until it supplies the new column; hashing and serialisation follow
automatically. Update the `static_assert` on bytes per row next to the struct: it is
there so that a size change is a decision, not an accident. Then run `vamsc-bench`.

### A language, or a language version

`defs/languages.def` (name, `-x` name, extensions, `` `begin_keywords `` string), a mask
bit in `base/language.h`, then the masks in `tokens.def`, `ast_nodes.def` and
`builtins.def`. Finer-grained versions (Verilog-2001 vs 2005) are more mask bits and
more entries in `languageFromKeywordsVersion`. Tests: `tests/preproc/language_keywords.vams`
and `tests/parser/language_modes.vams` use revisions to compile one file in every language.

### A command-line option

A field in `Options` (`driver/options.h`), parsing and the help text in
`src/driver/options.cpp`, the use site. Tests: `unittests/test_driver.cpp`.

### A test, a check mode, a suite

See `tests/README.md`. A new suite is a new directory; a new check mode is one function
in `tools/vamsc-test/main.cpp`.

## Performance: SIMD, threads, vector code

Three separate things are fast here: the compiler's own bulk loops (SIMD), its use of
cores (threads), and the code it generates (vectors). All numbers below were measured
on the machine this was built on: 2 cores, an AVX-512 Xeon at 2.1 GHz, GCC 13 `-O2`,
LLVM 18. It is a small, shared machine and timings move by 10 to 20 % between runs;
each figure is the best of several interleaved runs. `build/vamsc-bench` reproduces
them.

### The compiler: before and after

Synthetic Verilog-A, 100,000 lines, 5,000 modules, one file. "Before" is the previous
hand-over, rebuilt and run side by side with the current tree.

| Stage | Before (1 thread) | Now, 1 thread | Now, 2 threads | What changed |
|---|---|---|---|---|
| lex | 6.4 ms | 4.5 ms | (serial) | SIMD structural index; keywords as two machine words |
| preprocess | 3.7 ms | 1.6 ms | (serial) | SIMD scan of the kind column, bulk column copies |
| parse | 9.4 ms | 8.9 ms | (serial) | unchanged |
| items | 4.2 ms | 4.3 ms | (serial) | unchanged |
| sema | 24.2 ms | 15.9 ms | 12.6 ms | names and literals resolved once through a two-word cache; one task per module |
| elaborate | 17.6 ms | 1.7 ms | (serial) | a quadratic search for top modules replaced by one pass |
| lower | 12.9 ms | 8.3 ms | 5.7 ms | value numbering on the SIMD-probed table |
| opt (simplify, autodiff, dce) | 54.6 ms | 37.9 ms | 24.4 ms | the same table; lock-free work distribution |
| **lex .. opt** | **133 ms, 0.75 M lines/s** | **84 ms, 1.19 M lines/s** | **65 ms, 1.53 M lines/s** | |

The old "total" also included writing C text (about 100 ms). That stage no longer
exists: the back end now produces machine code through LLVM, which is a different
order of magnitude of work and is reported separately:

| LLVM back end, 4,000 lines (200 modules, 600 kernels) | 1 thread | 2 threads |
|---|---|---|
| `-O0` | 0.86 s, 4,700 lines/s | 0.43 s, 9,300 lines/s |
| `-O2` (default) | 3.66 s, 1,100 lines/s | 1.89 s, 2,100 lines/s |

So code generation, not the compiler proper, is where compile time goes: at `-O2`
LLVM takes about 1,000 times longer per line than everything before it. It scales with
cores (2.0x on 2 cores, 16 independent codegen units). Because the AMIR passes have
already done constant folding, CSE and dead-code elimination, `-O0` produced kernels
within measurement noise (about 20 % on this machine) of `-O2` on the two models tried
here, at under a quarter of the compile time; `-O0` is the right setting for edit-compile-run loops.

Storage is unchanged: 5 bytes per token, about 15 per syntax node, 14 per HIR
expression, about 20 per IR instruction.

### SIMD in the compiler

The library is the C++ data-parallel types (`<experimental/simd>`, which becomes
`std::simd` in C++26), wrapped in `base/simd.h`: `Vec<T>` is a register of the widest
size the translation unit is compiled for, `VecN<T, N>` has exactly N lanes everywhere,
and vectors are ordinary values with element-wise operators, as with Zig's `@Vector`.

Width is a compile-time property, and a binary should use what the CPU it runs on has.
So the bulk loops live in one file, `src/simd/kernels.cpp`, which the build compiles
three times (SSE2, AVX2, AVX-512; one variant on other architectures), and
`simd::kernels()` picks a set at start-up. `--simd=` or `$VAMSC_SIMD` forces one.

| Kernel | Used for | Scalar | SSE2 | AVX2 | AVX-512 |
|---|---|---|---|---|---|
| `classify` (structural index) | lexer stage 1 | 0.6 GB/s | 4.8 GB/s | 4.9 GB/s | 13.6 GB/s |
| `hash` (8 lanes of 64 bits) | file contents, fingerprints of SoA columns | 11.4 GB/s | 7.4 GB/s | 14.4 GB/s | 18.4 GB/s |
| `countByte` (and `lineStarts`) | line tables, built on the first diagnostic | 4 GB/s | 11 GB/s | 24 GB/s | 27 GB/s |
| `findEither` | preprocessor: next directive or macro call in the kind column | not measured on its own; the stage went from 3.7 to 1.6 ms | | | |

(The scalar hash is fast because the compiler vectorises the reference loop; the hash
it replaced, 8 bytes at a time through a multiply chain, ran at under 1 GB/s.) The hash
uses `VecN<uint64_t, 8>`, so its value is identical on every machine and can be stored.

Used inline, without dispatch: `FlatIndex` (`base/flat_index.h`), the hash table behind
the string interner and value numbering. It is a Swiss table: one control byte per slot,
16 of them compared in one SIMD instruction per probe, payloads that are indices into
arrays the compiler already has (the instruction array is its own key storage).

How the lexer uses its kernel: stage 1 turns the text into bitmaps (where tokens can
start, identifier characters, newlines, comment ends). Stage 2 iterates the set bits.
White space is never visited, a token's position does not depend on having scanned the
previous token, and identifier and comment ends are one count-trailing-zeros.

Two findings worth keeping:

* The first SIMD lexer was **slower** than the scalar one (13.5 ms against 7.3 ms). It
  used the bitmaps only to find where each run ended. Tokens are short, and "load a
  bitmap word, shift, count zeros" has a longer latency than a byte loop whose exit the
  branch predictor guesses, and every token waited for the previous one. Iterating the
  start bitmap instead removed that dependency chain and gave 4.5 ms. SIMD pays where a
  loop is throughput-bound, not where each step waits on the last.
* The largest single gains were not SIMD: a quadratic loop in elaboration (10x on that
  stage) and number parsing with `std::from_chars` plus a cache in front of the
  interners (the token-resolution pass went from 15 ms to 4 ms).

With Clang 18 and libstdc++ 13 the AVX-512 kernel variant does not compile (a library
incompatibility in 512-bit byte comparisons); the build detects this and stops at AVX2.

### Threads

`-j N` (0 = all cores). Several input files: one compilation unit per thread. Within a
unit: semantic analysis, lowering, the AMIR passes and code generation run one task per
module (codegen: per unit of several modules). Lexing, preprocessing and parsing of a
single file, the item tree, token resolution and elaboration are serial.

Results never depend on the thread count: tasks write to their own slots, diagnostics
are merged in module order, interner ids are assigned in the serial token-resolution
pass, and the number of codegen units is fixed rather than derived from `-j`. A unit
test builds the same library with one and with four threads and compares the object
files byte for byte.

The pool hands out index chunks from one atomic counter. With the previous pool, which
took a lock per task, 5,000 module tasks of a few microseconds each gained almost
nothing from a second thread (lowering 8 %, the passes 15 %); now they gain 45 to 55 %
on a machine whose two hardware threads deliver about 1.8x at best.

### Vector code in what the compiler generates

For every analog module the back end emits three functions, and three more for every
module with digital processes
([Machine code](#machine-code-llvm) has the ABI):

* **Digital `deval_batch`** applies the same idea to digital modules: one instance per
  lane, 4, 8 or 16 instances per step, clock edges as per-instance masks (see
  [Machine code](#machine-code-llvm)).
* **`eval_batch`: every operation is a vector.** One device instance per SIMD lane, 2,
  4 or 8 instances per step (`--vector-width`, default the widest the CPU has). The
  body is the scalar kernel with a wider lane type; `if` has become `select`
  (if-conversion), and `exp`, `log`, `tanh`, `pow`, ... call the vector math library
  (glibc's libmvec). All of the math is in vectors.
* **`eval`: packed.** Inside one instance, `planPacks` groups independent instructions
  of the same kind into vector instructions (`--dump=kernel` lists the packs). It works
  level by level, so lanes can never depend on each other, and sorts candidates by where
  their operands come from, so lanes line up with the packs below. The natural targets
  are forward-mode derivatives: the tangents with respect to each unknown are the same
  computation side by side. `--pack=profitable` (default) keeps a pack when the scalar
  work it replaces outweighs assembling its operands; `--pack=all` packs everything that
  can be packed.
* **`setup`: what need not run per iteration.** Binding-time analysis tags every value
  as known at compile time, at set-up time (parameters, temperature) or only per
  iteration. Compile-time values are folded by vamsc itself, including math functions
  of constants. Set-up-time values are computed once by `setup` into a cache that `eval`
  reads. `--freeze-params` turns parameters into constants, which moves that work to
  compile time as well; `--fast-math` additionally turns division by a set-up-time value
  into multiplication by a cached reciprocal.

Measured on a diode model (one `exp`, a conditional, a charge; 256 instances so that
all arrays stay in cache), nanoseconds per instance:

| | scalar `eval` | `eval_batch`, 2 lanes | 4 lanes | 8 lanes |
|---|---|---|---|---|
| default | about 11 | 4.8 (2.1x) | 3.2 (4.0x) | 3.3 (3.3x) |
| `--fast-math` | about 11 | | 2.6 (4.7x) | 2.2 (5.0x) |
| `--no-vector-math`, 8 lanes | | | | 10.1 (1.2x) |

What these numbers say, including the parts that are not flattering:

* The batch kernel is the big win, and most of it comes from the vector math library:
  without it, 8 lanes are barely faster than scalar.
* 8 lanes were not faster than 4 here. The kernel is dominated by divisions, and this
  CPU divides 8 doubles in about the time it divides 4 twice. With the divisions turned
  into multiplications (`--fast-math`), 8 lanes win. The default is the widest width
  because that is what was asked for; measure your models with `--vector-width`.
* With 4,096 instances instead of 256 the same kernel took 9 to 17 ns per instance
  at every width: 27 arrays no longer fit in the cache and memory bandwidth, not
  arithmetic, was the limit. Callers should evaluate in cache-sized blocks.
* On a second model (an `exp`, a `tanh`, a `sqrt` and a charge, three terminals) the
  batch kernel was 1.7x faster than scalar, not 4x.
* Packing inside one instance made no measurable difference on these small models
  (differences were within run-to-run noise). Packing everything is not automatically
  faster: a pack whose operands have to be gathered lane by lane costs inserts and
  extracts that the scalar code does not have. That is why the default is cost-based
  and `all` is a switch. Larger models with many unknowns, where the tangent packs are
  wide and aligned, are where it should pay; that has not been measured here.

`./model --bench N` (any executable built with `--emit=exe`) prints the scalar and
batch time per instance for your model on your machine.

## Machine code (LLVM)

    vamsc model.va --emit=exe -o model      # executable: evaluates the top module (runtime/vams_main.c)
    vamsc a.va b.va --emit=lib -o libm.a    # static library of every analog module of every input
    vamsc model.va --emit=shared            # shared library, libmodel.so
    vamsc model.va                          # no --emit: check only, nothing is written

AMIR goes straight into LLVM IR in memory, is optimised and turned into object code in
the same process; there is no intermediate text and no C. One codegen unit (a group of
modules, 16 units by default) is one LLVM module in its own `LLVMContext`, and units are
compiled in parallel. The last step is the only one that leaves the process: `ar` for a
static library, the C compiler driver (`cc`, which knows the platform's start-up files
and library paths) for a shared library or an executable. That is the same division of
labour as rustc and clang.

The back end uses LLVM's **C API**. It is the one LLVM interface with a stable ABI, so
the same sources build against LLVM 18 and newer without change: the whole test suite
was run against LLVM 18.1 and, with nothing but the library path changed, against LLVM
20.1. A consequence that
mattered here: the machine this was built on has `libLLVM.so` but not the LLVM headers,
and the build still works, because `include/vams/backend/llvm_c.h` declares the roughly 100
functions used when `<llvm-c/Core.h>` is not installed (and includes the real headers
when it is).

What a library contains, per analog module `m` (`runtime/vams_model.h` is the ABI, for C
and C++ callers):

| Symbol | |
|---|---|
| `m_setup(P, temperature, cache)` | parameter- and temperature-only values, once per instance |
| `m_eval(V, P, cache, DDT, temperature, abstime, Q, C, JR, JQ)` | one instance: contributions, resistive and reactive Jacobian |
| `m_eval_batch(n, stride, ...)` | n instances as a struct of arrays, one instance per SIMD lane |
| `vams_model_m` | descriptor: names, counts, defaults, vector width, the three function pointers |
| `vams_models`, `vams_model_count` | every model in the library |

### Digital modules: compiled like Verilator, in the same library

A module's digital processes are not dumped as a netlist for an event-driven kernel to
interpret. They are compiled, in the same LLVM modules and into the same descriptor as
the analog kernels, so one library serves both sides of a mixed-signal simulator:

| Symbol | |
|---|---|
| `m_dinit(state)` | zero the state, run the `initial` processes |
| `m_deval(state)` | call after changing inputs: settle, clock, commit (below) |
| `m_deval_batch(n, stride, state)` | the same for n instances, one instance per SIMD lane |
| in `vams_model_m` | `num_signals`, `signal_names`, `signal_flags` (reg, input, output), `digital_state_bytes`, the three pointers |

The data is flat: `state` is one byte array, signal i at byte i, followed by private
slots (the previous value of every clock, a shadow value and a pending flag for every
signal written with `<=`). The batch form is a struct of arrays, byte k of instance i at
`state[k * stride + i]`.

The schedule is fixed at compile time (`makeDigitalLayout`, `DigitalFn::emitEval` in
`src/backend/llvm_codegen.cpp`):

1. **Settle.** Combinational processes (`assign`, `always` with a level-sensitive or
   empty list) run in dependency order, found by a topological sort of who writes what
   and who reads it. A combinational loop cannot be ordered; it is iterated until no
   signal changes.
2. **Detect.** For each clocked process, compare its clock signals with the values
   remembered from the previous pass: `posedge`, `negedge`, or any change.
3. **Run** the triggered processes. `=` writes the state at once; `<=` writes the
   shadow slot.
4. **Commit** the shadow slots, remember the clock values, and go back to 1 if any
   clocked process ran (a register may itself be a clock). 100 passes is the limit for
   a design that never settles.

Control flow inside a process becomes masks, exactly as on the analog side, so `eval` is
branch-free and the same emitter produces the batch kernel, where "did the clock rise"
is a per-instance mask. Values are two-state 32-bit integers and a write keeps bit 0;
division by zero yields 0.

Measured on an 8-bit LFSR (13 signals, 30 state bytes; a full clock cycle is two calls
of eval): the single-instance kernel takes 32 to 36 ns per cycle; the batch kernel 17,
10 and 6 ns per instance per cycle with 4, 8 and 16 instances per vector. For
calibration: the batch numbers scale with the vector width as they should, and the
single-instance number is slower than Verilator would be on this design, because the
branch-free form evaluates clocked processes under a mask even when no clock edge
occurred and reads and writes every signal through memory. See the limits.

An executable adds `vams_top` and a `main`. For a digital top module it steps the model:
`./model en=1 : clk=1 : clk=0 : clk=1` sets the signals of each `:`-separated step, calls
eval and prints every signal; with `--batch N` it drives N instances with varied inputs
through the batch kernel and checks each against the single-instance kernel. For an
analog top module it evaluates the module at a point:
`./model a=0.6 c=0` prints the same text as `vamsc --eval`; `--batch N` runs N
instances through the batch kernel and checks each against the scalar kernel;
`--bench N` times both; `--list` lists the models.

Looking at what was generated: `--dump=kernel` (the if-converted AMIR with binding
times and packs), `--dump=llvm` (the IR as built), `--dump=llvm-opt` (after LLVM's
pipeline).

## Compiler features and where they live

| Feature | How to use it | Where |
|---|---|---|
| Incremental compilation | `--watch`; `IncrementalSession` as a library | `query/query_engine.h`, `src/driver/session.cpp` |
| Parallel compilation | `-j N` (several inputs: one thread per unit; one input: sema, lowering, passes and code generation run per module) | `base/thread_pool.h`, `runPipeline` |
| SIMD in the compiler | automatic, chosen at start-up from the CPU; `--simd=scalar\|sse2\|avx2\|avx512` | `base/simd.h`, `simd/kernels.h`, `src/simd/` |
| Machine code | `--emit=exe\|lib\|shared`, `-O0..3`, `--target-cpu`, `--codegen-units` | `src/backend/llvm_codegen.cpp`, `link.cpp` |
| Compiled digital simulation | any module with `assign`/`always`/`initial`: `<module>_dinit`, `_deval`, `_deval_batch` in the same library | `DigitalFn`, `makeDigitalLayout` |
| SIMD batch kernels | `<module>_eval_batch`; `--vector-width=2\|4\|8`, `--no-vector-math` | `KernelFn` with `Kernel::Batch` |
| Vector packing inside one instance | `--pack=profitable\|all\|off`; `--dump=kernel` shows the packs | `planPacks` in `src/ir/codegen_prep.cpp` |
| Compile-time / setup-time / run-time split | automatic; `--freeze-params` makes parameters compile-time; `--fast-math` adds reciprocals | `bindingTimes`, `freezeParams`, `reciprocalDivisors` |
| Diagnostics: human, coloured | default; `--color=auto\|always\|never`, honours `NO_COLOR` | `src/diag/render.cpp` |
| Diagnostics: JSON, short | `--error-format=json\|short` | same |
| Multi-span labels, notes, help, fix-its | automatic | `diag/diagnostic.h` |
| Macro-expansion back-trace | automatic, any nesting depth | expansion locations in `SourceManager` |
| Include chain, instantiation trace | automatic | `render.cpp`, `src/sema/elaborate.cpp` |
| "Did you mean" suggestions | automatic | sema, preprocessor, elaboration |
| Long explanations | `--explain VA0310` | `docs/diag/`, embedded at build time |
| Warning control | `-Wno-<group>`, `-Werror`, `-Werror=<group>`, `-w`, `--error-limit=N` | `DiagOptions` |
| Error recovery | automatic: one run reports all errors | lexer, `parser.cpp`, poisoning in sema |
| Macros | `` `define `` (object- and function-like), `-D` | `src/pp/preprocessor.cpp` |
| Compile-time evaluation | parameters, ranges, nature attributes, instance overrides | `src/sema/const_eval.cpp` |
| Hierarchy elaboration | `--dump=elab`, `--top=<module>` | `src/sema/elaborate.cpp` |
| Automatic differentiation | default pass; `--eval=…` shows the Jacobian | `src/ir/autodiff.cpp` |
| IR verification | `--verify-each` (always on in tests) | `ir::verify`, `verifyAst` |
| Dumps of every form | `--dump=tokens\|pp\|ast\|items\|hir\|consts\|elab\|amir\|dmir\|kernel\|llvm\|llvm-opt`, `--dump-after=<pass>` | per stage |
| Timing and table sizes | `--time`, `--stats` | `runCompiler`, `statsReport` |
| Language selection | extension, `-x`, aliases, `` `begin_keywords `` | `base/language.h`, masks in the tables |

How incremental compilation behaves. Queries (`defs/queries.def`):

```
source(file) → tokens(file) → preprocessed(unit) → ast(unit) → item_tree(unit)
                                                      │
                                      globals(unit) ──┴→ module_hir(module) → module_amir(module)
                                                              │           └→ module_dmir(module)
                                                              └→ module_sig(module) → elaborate(unit)
                                                                 const_value(module, env) ┘
```

After an edit, a query re-runs only if something it read changed, and if its result has
the same fingerprint as before, everything downstream of it is left alone. The tests in
`tests/incremental/` pin the consequences: a comment edit re-lexes one file and stops;
an edit in one module's body recompiles that module only; a changed parameter default
re-runs elaboration; an edited header re-lexes only the header. One conservative case to
know about: an edit that changes the *number* of tokens moves the token positions of
everything after it in the file, and results whose diagnostics point at those positions
are recomputed. Making positions relative to their enclosing item removes that; it is
on the roadmap.

## Tests

`./check.sh` runs all of it: 82 unit tests, 109 data-driven tests across 13 suites, a
fuzz smoke run, and the benchmark. `tests/README.md` describes every suite, how to write
each kind of test, `--bless`, and the checklist for a compiler change. The state at
hand-over:

* unit tests and suites pass with GCC 13 and with Clang 18, against LLVM 18.1 and LLVM
  20.1, and under AddressSanitizer + UndefinedBehaviorSanitizer with leak detection on;
  the CMake-free `./build.sh` build passes them too;
* the back end is tested by running what it produces: 16 analog models and option
  combinations are built into executables and their scalar and batch kernels compared
  with the IR interpreter; 6 digital designs are built, stepped and compared with
  hand-checked traces, each also through the batch kernel with 37 varied instances; and
  shared libraries (analog, and mixed-signal with a purely digital module beside it) are
  loaded with `dlopen` and called through the ABI;
* every SIMD kernel variant this machine can run (scalar, SSE2, AVX2, AVX-512) is
  compared with the scalar reference for every input length from 0 to 300 at several
  alignments, and the lexer produces identical tokens under each;
* 60,000 mutated inputs through the deterministic fuzzer without a crash, an invalid
  tree, an IR verification failure, a code-generation failure or a difference between
  the SIMD and the scalar lexer. The fuzzer found one bug in this round, in new code: a
  faster file loader asked a directory for its size when an include named a directory
  (`tests/preproc/include_directory.vams` now pins the diagnostic);
* testing with Clang also exposed that instruction numbering in the autodiff pass
  depended on the C++ compiler's argument evaluation order (same values, different
  ids). It is now one builder call per statement, and both compilers produce the same
  dumps;
* the coverage-guided libFuzzer target (`-DVAMS_FUZZ=ON`) compiles but was not linked or
  run here: the machine it was built on has no libFuzzer runtime installed;
* `tests/diff/run_external.sh` (comparison with OpenVAF) was not run: OpenVAF was not
  installed. It skips when the tool is missing;
* AVX-512 kernels were only exercised in the GCC build (see above), and nothing was run
  on a non-x86 machine: the single-variant path, NEON and the scalar-per-lane math
  fallback compile-by-design but are untested here.

## Conformance with the research report

The skeleton follows the architecture recommended in the research report (data-oriented
batch core, coarse query layer on top, single-source tables, rustc-style diagnostics and
UI tests, OpenVAF-shaped analog pipeline). Checked item by item:

| Report recommendation | Status |
|---|---|
| Pipeline: source manager → lexer → preprocessor → parser → SoA AST → item tree → elaboration with a constant evaluator → sema/HIR → AMIR → autodiff → Jacobian; DMIR for digital; C back end; a printer for every layer | **As recommended**, except the back end: machine code through LLVM instead of C text, at your request. |
| Two mid-level IRs sharing ids, verifier and dataflow framework | **As recommended** (`ir/ir_core.h`, `ir/dataflow.h`). |
| IRs share the InternPool | **Differs.** AMIR keeps its constants in a per-module table so that modules lower in parallel without a lock. |
| `SourceLoc` = one u32 over all files, top bit = expansion entry, lazy line/column | **As recommended.** |
| Tokens as SoA `{kind, offset}`, 5 bytes, lengths recomputed; trivia in a side table | **As recommended** for comments. Directive records are not kept. |
| AST as SoA `{tag, main_token, lhs, rhs}` + `extra`, 13 bytes; typed views; no lossless CST | **As recommended.** Ids are a typed wrapper struct rather than `enum class`. |
| String interner and InternPool for types, natures, disciplines, constants | **As recommended.** |
| Fixed 16-byte IR instruction, side table for locations, variadic operands in an extra array | **As recommended**, except no variadic operands yet: three operand slots, built-ins limited to two arguments (checked at compile time). |
| Bump arenas per unit and per thread | **Partly.** `Arena` exists and backs the interner; parallel tasks own their output tables instead of per-thread arenas. |
| Lexer: 256-entry character table, keyword perfect hash from `tokens.def` with a version mask, scale factors lexed, value parsing deferred | **As recommended.** The mask is per language; per-version masks are not split out. |
| Preprocessor as a pull-based layer | **Differs.** It materialises the token stream: that keeps the SoA arrays, lets raw tokens be cached per file, and makes `--dump=pp` trivial. Macro bodies as token arrays, expansion records, include locations: as recommended. |
| Hand-written recursive descent + precedence table from `operators.def`; recovery on follow sets with Error nodes and "missing" tokens | **As recommended**, except a missing token is reported with a fix-it rather than inserted into the tree. |
| Content hash per file; stable ids from (file, item path); item tree as firewall | **As recommended.** |
| Query engine: memo of value, fingerprint, dependencies, revision; early cut-off; in memory; `serialize()` hook | **As recommended.** |
| Queries `source, tokens, ast, item_tree, module_sig, const_value, module_hir, module_amir, elaborate` | **As recommended**, plus `preprocessed`, `globals`, `module_dmir`. `const_value` is keyed by (module, parameter environment) and returns all of the module's parameters; `elaborate` is keyed by unit. |
| Batch mode as a straight line over the same functions | **As recommended.** |
| Threading: parallel per file, sequential elaboration, parallel per module; work-stealing pool; diagnostics sorted | **As recommended** in effect. Units compile in parallel; within a unit, semantic analysis, lowering, passes and code generation run per module. Names and literals are resolved in one serial pass first, so the interners are read-only while modules are analysed and ids never depend on scheduling. The pool hands out index chunks from one atomic counter rather than stealing. |
| Diagnostics: `diagnostics.def`, `docs/diag/<code>.md` compiled in, structured object with labels/notes/help/fix-its + applicability, automatic macro and instantiation traces; human, JSON, terse renderers; warning groups; error limit; poisoning | **As recommended**, plus colour. |
| Feature checklist over `.def` tables with exhaustive switches | **As recommended**; see [Where to change what](#where-to-change-what). Derivative rules live in an exhaustive switch rather than in a `builtins.def` column. |
| Test tree `lexer preproc parser sema consteval hir amir dmir autodiff incremental driver diff fuzz bench` + `unittests` | **As recommended.** |
| One runner with `//@` directives, revisions, path normalisation, `--bless`; precise and exhaustive `//~` annotations; FileCheck-style IR checks; verifier after every pass | **As recommended.** |
| Differential tests against OpenVAF and Gnucap | **Partly.** In-tree: executables built by the LLVM back end (scalar and batch kernels) vs the interpreter. External: an accept/reject comparison with OpenVAF only. |
| libFuzzer targets for lexer, preprocessor, parser, full front end | **As recommended**: `vamsc-fuzz-lex`, `-pp`, `-parse`, `-full` from one source file, plus `vamsc-fuzz`, where the input picks the stage. |
| Benchmarks on generated sources, per stage, lines/s and memory, CI gate | **As recommended.** Memory is reported as peak RSS for the run plus the size of each stage's tables, not as RSS per stage. |
| Unit tests with GoogleTest/doctest | **Differs.** A one-header harness (`unittests/ut.h`), so nothing has to be fetched. |
| Test reduction with cvise | **As recommended** (`tools/reduce/interesting.sh`). |
| C++17 with stand-ins for C++20 features | **Superseded:** C++23, at your request. |

Not built, as the report advised leaving for later: on-disk incremental cache, in-place
binary patching, MLIR export. The LLVM back end, which the report also deferred, is now
built. Also not built: a language server (the
session is its core), an OSDI-compatible ABI.

## C++23

Built with `-std=c++23`. What is used, and for what:

| Feature | Where |
|---|---|
| `consteval` | every table builder; a `throw` inside is the build error |
| concepts, `requires` | `SoaColumn`, `Query`, `DataflowAnalysis`; the AST visitor needs no base class |
| `std::span`, `std::bit_cast`, `std::source_location`, `[[likely]]`, `<=>`, designated initializers, `constexpr` `std::ranges::sort` | throughout; no hand-written equivalents remain |
| `std::expected` (C++23) | file loading, option parsing, verifiers, the constant evaluator |
| `if consteval` (C++23) | `check()`: a failed assertion is a compile error in constant evaluation and an ICE at run time |
| multidimensional `operator[]` (C++23) | the tangent table in autodiff: `r[unknown, inst]` |
| `static operator()` (C++23) | hash functors |
| `std::to_underlying`, `std::unreachable`, `std::ranges::contains` (C++23) | `idx(enum)` table lookups, exhaustive switches, searches |
| `std::format` | reports |

C++23 features left out because GCC 13 does not have them, with where they would go:
explicit object parameters ("deducing `this`") for the visitor; `std::print` instead of
`fputs(std::format(...))`; `std::ranges::to`; `std::flat_map` for the macro table;
`import std`. C++26 `#embed` would replace `tools/gen/embed_docs.cpp`.

Toolchains: GCC 13+ as is. Clang 19+ as is. Clang 17/18 with GCC's libstdc++ needs one
flag to see `<expected>`; `CMakeLists.txt` adds it automatically.

## Limits and roadmap

Language (each is rejected with a diagnostic, not miscompiled):
vectors and ranges on nets, `generate`/`genvar`, `for`/`while`/`case`, functions and
tasks, `paramset`, `connectmodule`/`connectrules` and the automatic insertion of
connect modules, `ground`, attributes, `` `timescale `` (skipped with a warning),
token pasting in macros, flow probes (`I(...)` read on the right-hand side), `idt` and
the other analog operators beyond `ddt`, noise and analysis functions, events in analog
blocks, timing controls and four-state values in digital code, parameters and variables
inside digital processes.

Compiler:

* Digital code generation covers what the front end covers, which is little: one-bit,
  two-state signals (no vectors, no X or Z), no delays or time, no loops. What is there
  is compiled properly, but it is far from a Verilator replacement.
* Hierarchy is not flattened. Every module is compiled as its own model; a module's
  eval does not evaluate the instances inside it, and nothing connects their ports.
  Verilator inlines the hierarchy first; here that is the next step for digital, and
  the elaborated instance tree it needs already exists.
* The analog and the digital part of a module do not see each other: there is no
  analog-to-digital event (`cross`, `above`) and no digital value in an analog
  expression. They share a descriptor and a library, and a simulator calls them in turn.
* Digital eval is branch-free, so clocked processes are evaluated under a mask even on
  calls where no clock edge occurred, and every signal access goes through the state
  array. Skipping untriggered processes with a real branch in the single-instance
  kernel, and keeping signals in registers across a pass, are the obvious next gains.
* A sensitivity list without edges is treated as combinational (as synthesis does), and
  a `<=` in a combinational process takes effect when that process ends.
* Nothing independent checked the digital kernels: neither Verilator nor Icarus Verilog
  is installed here, so the expected traces in `tests/backend/digital_*.v` were verified
  by hand, and the batch kernel is checked against the single-instance kernel.
* The ABI (`runtime/vams_model.h`) is this project's own: potentials, parameters and
  ddt values in; contributions, dense resistive and reactive Jacobians and the quantity
  under each `ddt` out. It is not OSDI, and it does not yet export the Jacobian's
  sparsity pattern.
* Generated kernels are branch-free: if-conversion computes both sides of every `if`
  and selects. That is what lets one instance per SIMD lane work, and it is wasted work
  for a model that switches between large alternatives on a parameter (unless
  `--freeze-params` folds the choice away). Keeping such regions as branches in the
  scalar kernel is future work.
* An executable evaluates one top module at one operating point (or times it); there is
  no simulator. `--freeze-params` freezes the declared defaults; specialising per
  instance by its parameter overrides is future work (the elaborator already keys
  instances by parameter environment).
* The vector math library is glibc's libmvec on x86-64. Elsewhere, and with
  `--no-vector-math`, math functions in vector code are called once per lane. Only the
  host can be targeted (no cross-compilation).
* The packer's cost model is a first cut (a per-op constant and a count of inserts);
  it is deliberately conservative by default.
* AMIR control flow is structured and acyclic: phis have two inputs and blocks have at
  most two predecessors. Loops need n-ary phis and a second pass over back edges in
  `rebuildAmir`, the interpreter, if-conversion and the LLVM emitter.
* The simplifier applies `x * 0 → 0`, which is not IEEE-exact for infinities and NaN.
* Nesting and operator chains are limited to 1000 levels (`VA0206`), which bounds every
  recursive walk over the tree; a sum of more than 1000 terms has to be split.
* Token extents of calls stop at the last argument, so an underline can miss the `)`.
* Incremental sessions keep superseded source text and expansion records alive
  (`SourceManager`); a long-running server needs to release them. A missing include file
  that appears later is not noticed until some other input changes.
* Lexing, preprocessing and parsing of one file are sequential; files are parallel.

Suggested order of work: flow probes and branch currents → `idt` and the remaining
analog operators → loops → an OSDI-compatible back end → vectors and four-state values
for digital → connect modules → item-relative positions → on-disk query cache → LSP.

## Further reading

The designs this borrows from, as cited in the research report:

* Zig's data-oriented compiler internals: <https://ziglang.org/download/0.8.0/release-notes.html>
* Carbon's semantic IR: <https://llvm.org/devmtg/2024-04/slides/LightningTalks/Smith-Carbons-high-level-semanticIR.pdf>
* rustc's incremental compilation: <https://github.com/rust-lang/rustc-dev-guide/blob/main/src/queries/incremental-compilation-in-detail.md>
* rustc's UI tests: <https://rustc-dev-guide.rust-lang.org/tests/ui.html>
* rust-analyzer's architecture: <https://rust-analyzer.github.io/book/contributing/architecture.html>
* MLIR operation definitions: <https://mlir.llvm.org/docs/DefiningDialects/Operations/>
* Verilator internals: <https://github.com/verilator/verilator/blob/master/docs/internals.rst>
* slang (SystemVerilog front end): <https://github.com/MikePopoloski/slang>
* OpenVAF-Reloaded: <https://github.com/OpenVAF/OpenVAF-Reloaded>
