# vamsc: a compiler skeleton for Verilog, Verilog-A and Verilog-AMS

`vamsc` is the skeleton of a compiler, not a finished one. Every stage of the pipeline
exists, is wired to the next, and can be run, dumped and tested on its own; the
*language* coverage is deliberately small. The point is that the architecture is in
place, so growing the compiler means adding rows to tables and cases to switches, with
the build and the tests telling you what is still missing.

Two things run a model today, and they do not cover the same language. The **reference
interpreter** (`vamsc --run`) executes what the analog front end accepts, system tasks
and analog operators included; it is what the [conformance score](#conformance-suite) is
measured on. The **compiled back end** (`--emit=...`, machine code through LLVM) covers
less: it refuses a module that uses anything only the interpreter executes.
[Outputs](#outputs-what-exists-today-and-what-does-not) says for each output what exists
and what does not.

Written in C++23. The tree as it is now was built and tested with GCC 13.3; the first
skeleton also with Clang 18 (see [C++23](#c23), and [Tests](#tests) for what was run
on which state of the tree).
Dependencies: the C++ compiler, the LLVM shared library (version 18 or newer; its
headers are optional, see [Machine code](#machine-code-llvm)), a C compiler driver
(`cc`) to link what it produces, and optionally CMake. Python 3 (standard library only)
runs two checkers that are not part of the compiler: `tools/rtlil_check.py` and the
conformance runner in `tools/conformance/`.

Contents:
[Quick start](#quick-start) ·
[Three languages](#one-driver-three-languages) ·
[Pipeline](#pipeline) ·
[Design rules](#design-rules) ·
[**Where to change what**](#where-to-change-what) ·
[**Performance: SIMD, threads, vector code**](#performance-simd-threads-vector-code) ·
[**Outputs**](#outputs-what-exists-today-and-what-does-not) ·
[Machine code](#machine-code-llvm) ·
[Compiler features](#compiler-features-and-where-they-live) ·
[Tests](#tests) ·
[**Conformance suite**](#conformance-suite) ·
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
    build/vamsc model.va --run              # run the testbench in the file's `//!` lines on the
                                            # reference interpreter and print its transcript
    build/vamsc model.va --run --param r=2000   # ... with a parameter of the top module overridden
    build/vamsc model.va --emit=osdi           # model.osdi: an OSDI 0.4 library (see Outputs for what was checked)
    build/vamsc-osdi-host model.osdi --describe   # the test host: load it and print its tables
    build/vamsc design.v --emit=rtlil -o design.il   # Yosys RTLIL text for a digital-only design
    build/vamsc --watch model.va            # recompile incrementally on every save
    build/vamsc --explain VA0310            # long explanation of a diagnostic
    build/vamsc --help

Without CMake: `./build.sh` (plain compiler invocations, output in `build-plain/`).

What works end to end today, on a small language subset:

| Input | Path through the compiler |
|---|---|
| Verilog-A, **compiled**: natures, disciplines, modules, ports, nets, parameters with ranges, variables, branches, `analog` blocks with assignments, `if`/`else`, `?:`/`&&`/`\|\|` (short-circuit), contributions, the math built-ins of class `Math` in `builtins.def` (`exp`, `ln`, `pow`, `sqrt`, ...), `ddt`, `$temperature`, `$vt`, `$abstime` | lex → preprocess → parse → item tree → sema → elaborate → AMIR (SSA) → simplify → autodiff → DCE → if-convert → LLVM IR → object code → executable, static library, shared library or OSDI library. The node form and OSDI need flow contributions with `ddt` as a linear term |
| Verilog-A, **interpreted only** (`--run`): all of the above, and system tasks (`$strobe`, `$display`, `$finish`, `$fatal`, ...; `defs/systasks.def`), analog events (`@(initial_step)`, `cross`, `above`, `timer`), the analog operators `idt`, `idtmod`, `ddx`, `absdelay`, `transition`, `slew`, `last_crossing`, the remaining math functions (`sinh`, `atan2`, `floor`, ...), system functions (`$simparam`, `$param_given`, `analysis`, ...), branch flows as unknowns (a potential contribution gets its branch equation; `I(a,b)` can be read), variables that keep their value from one point to the next | the same front end → AMIR as lowering produced it → `AmirMachine`, the reference interpreter, driven by the testbench runner: operating points, sweeps, Newton's method, backward Euler on a fixed time grid. The back end refuses such a module with `VA0902` |
| Verilog: `wire`/`reg`, `assign`, `always @(...)`, `initial`, blocking and non-blocking assignment, `if`/`else`; one-bit signals, ports declared in the module body | the same front end → DMIR (one CFG per process) → LLVM: a compiled, cycle-based model in the manner of Verilator (flat state array, statically scheduled `eval`, a SIMD batch kernel), in the same library or executable as the analog kernels; or → Yosys RTLIL text. The parser accepts all of IEEE 1364-2005 Annex A; semantic analysis reports everything beyond this row as `VA0902` |
| Verilog-AMS: both of the above in one module; hierarchy with parameter overrides (elaborated, not evaluated) | both IRs |

Speed and storage are in [Performance](#performance-simd-threads-vector-code);
`build/vamsc-bench` is the tool that measures them. What each output is worth today is in
[Outputs](#outputs-what-exists-today-and-what-does-not), and where vamsc stands on the
VAMS Conformance Suite in [Conformance suite](#conformance-suite).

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
  of the languages that have it, and every system task in `systasks.def` says whether
  it exists in analog blocks, in digital processes or in both. Using an `always` block
  in a `.va` file is reported as `VA0207`, with the flag that would accept it; calling
  `$displayb` in an analog block as `VA0601`;
* after the front end the language only decides which IRs are produced: Verilog skips
  AMIR, Verilog-A skips DMIR.

The parser accepts the whole syntax of IEEE 1364-2005 (Annex A) in all three languages:
Verilog-A gets the shared part (ranges, based literals, the full operator set, `case`,
loops, functions, `generate`, attributes, ...) and the digital-only constructs carry
`lang::Digital` in `ast_nodes.def`, so a `.va` file that uses one gets `VA0207`. Parsing
is not meaning: what semantic analysis has no rule for is reported as `VA0902` at the
construct (see [Limits](#limits-and-roadmap)).

## Pipeline

```
 source text
   │ lex            src/lex/         RawTokens: 5 bytes per token, per file, language-independent
   │ preprocess     src/pp/          TokenStream: macros, includes, `ifdef, keyword sets; macro provenance
   │ parse          src/parser/      Ast: struct-of-arrays, 13 bytes per node; all of IEEE 1364-2005 Annex A
   │ items          src/items/       ItemTree: declarations with stable ids   ← incremental firewall
   │ sema           src/sema/        HIR: resolved, typed, constants evaluated (per module)
   │ elab           src/sema/        instance hierarchy, parameter environments
   │ lower          src/lower/       AMIR (analog, SSA CFG)   and   DMIR (digital, CFG per process)
   │   └─ --run     src/run/         the `//!` testbench of the file on the reference interpreter
   │                src/ir/amir_eval.cpp   (AmirMachine; display text from src/sim/): a transcript, no code
   │ opt            src/ir/ src/pass/  simplify (exact) → autodiff (Jacobian) → dce     (passes.def)
   │ emit           src/backend/     per codegen unit, in parallel: if-convert → binding times → packs → node form →
   │                                 LLVM IR (setup, eval_nodes, eval_nodes_resist, eval_nodes_batch
   │                                 per module; eval, eval_batch with --branch-form) → LLVM passes → object code;
   │                                 digital: classify and order the processes → LLVM IR (dinit, deval, deval_batch);
   │                                 --emit=osdi: the OSDI tables and one small function per callback (osdi.cpp);
   │                                 --emit=rtlil: DMIR and HIR → Yosys RTLIL text (rtlil.cpp), no LLVM, no link
   ▼ link           src/backend/     executable (with runtime/), static library, shared library,
                                     or OSDI library (with the C callbacks of runtime/vams_osdi.c)
```

Each arrow is one function, declared in the header of the same name under
`include/vams/`. `--stop-after=<stage>` stops after any of them, `--dump=<form>` prints
what a stage produced, `--time` times them.

`--run` branches off after `lower`: the interpreter executes the AMIR as lowering
produced it, so the oracle does not depend on the optimiser, and it differentiates on
its own (forward mode, while it evaluates) rather than through the autodiff pass, so the
two can be compared (`unittests/test_machine.cpp`). The back end asks `amirKernelGap`
(`src/ir/amir_eval.cpp`) before it compiles a module and reports `VA0902` for one that
uses an op only the interpreter executes; `amir_ops.def` lists those ops in its last block.

Directory map:

```
include/vams/defs/    the tables: every .def file is a single source of truth
include/vams/base/    arena, MultiArray (SoA), FlatIndex (SIMD hash table), interners, simd.h, thread pool,
                      logic.h (four-state vectors; tested, not yet used by any stage)
include/vams/simd/    the SIMD kernels' interface; src/simd/ is compiled once per instruction set
include/vams/…        one directory per stage, mirrored by src/…
src/parser/           one Parser class (parser_impl.h), its productions in five files by area
src/ir/               AMIR and DMIR, the passes, code-generation preparation (codegen_prep.cpp),
                      and the reference interpreter AmirMachine (amir_eval.cpp, ir/amir_machine.h)
src/sim/              format.cpp: the text a display task prints, for every simulator in the tree
src/run/              testbench.cpp (the `//!` directives) and runner.cpp (`vamsc --run`)
src/backend/          llvm_codegen.cpp (kernels, descriptor), llvm_unit.h (shared by the back end's files),
                      osdi.cpp (--emit=osdi), rtlil.cpp (--emit=rtlil), link.cpp
src/driver/           batch pipeline (compilation.cpp), incremental session (session.cpp), options
tools/vamsc/          the driver binary            tools/vamsc-test/   the test runner
tools/vamsc-bench/    the benchmark                tools/gen/          build-time generator
tools/reduce/         test-case reduction script   stdlib/             disciplines.vams, constants.vams
tools/rtlil_check.py  reads RTLIL back: structure, and co-simulation with the compiled model
tools/conformance/    run.py, report.py, selftest.py: vamsc against the VAMS Conformance Suite
runtime/              vams_model.h (the ABI of generated code), vams_main.c (the `main` linked into
                      executables), osdi_0_4.h, vams_osdi.h and vams_osdi.c (the OSDI side of a library)
docs/diag/            one long explanation per diagnostic code (embedded into the binary)
docs/conformance/     the conformance score, the gap list, the baseline (README.md, baseline.tsv, gaps.tsv)
docs/notes/           one file of notes per landed branch: measurements, limits, what was not verified
unittests/  tests/    the test area (tests/README.md); tests/host/osdi_host.c is the OSDI test host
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

**6. The optimiser does not change what a model computes.** The AMIR simplifier
(`AmirBuilder::simplified`, `src/ir/amir.cpp`) makes a rewrite only if it gives the bits
the interpreter computes for the unsimplified instruction for every input, infinities,
NaN and `-0.0` included (any NaN counts as equal to any NaN).

| Rewrite | When |
|---|---|
| an operation on constants | always, with `evalArith` / `evalBuiltin`, the interpreter's own functions (`1 / 0` becomes the infinity it is) |
| `x * 1`, `1 * x`, `x / 1`, `pow(x, 1)` → `x`; `x * -1`, `x / -1` → `neg x`; `neg(neg x)` → `x`; `x - 0`, `x + -0`, `-0 + x` → `x` | always |
| `select` on a constant; `select` and `phi` with equal arms; logic with a constant or repeated operand | always |
| `x + 0`, `0 + x`, `x - -0` → `x` | only with a proof that `x` is not `-0.0` (`-0 + 0` is `+0`) |
| `x * 0` → `0` | only with a proof that `x` is finite and not negative (`inf * 0` and `NaN * 0` are NaN, `-1 * 0` is `-0`) |
| `x - x`, `x / x`, `0 / x`, `0 - x`, `x == x` | never |

The prover is `AmirBuilder::facts`: a few structural facts (finite, sign bit clear, not
`-0.0`, boolean). The two rows that need a proof are made without one only under
`FpModel::Fast`, which nothing sets except the back end under `--fast-math`, and then
only for the kernel it prepares (`prepareKernel`); the passes of the `opt` stage always
run exact, so `--dump=amir --fast-math` shows the exact IR.

Derivatives follow one fixed formula per operation (the table at the top of
`src/ir/autodiff.cpp`). A tangent that is structurally zero is not an instruction at
all, so nothing relies on folding `t * 0`. Instructions the autodiff pass creates carry
`ir::kTangent`, and only those may be contracted into fused multiply-adds by the back
end; a value the model itself defines never is. What is still not exact is listed in
[Limits](#limits-and-roadmap).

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
force you to do, and which tests to add. `grep -rn EXTEND src include runtime` lists the
extension points in the code; the main ones are tagged `EXTEND(syntax)`,
`EXTEND(builtin)`, `EXTEND(systask)`, `EXTEND(hir-op)`, `EXTEND(amir-op)`,
`EXTEND(dmir-op)`, `EXTEND(directive)`, `EXTEND(abi)` and `EXTEND(osdi)`.

One rule runs through all of it since the interpreter and the back end stopped covering
the same language: **the reference interpreter comes first.** A new construct gets its
meaning in `AmirMachine` and a `tests/run/` transcript; the compiled kernels take it
over afterwards, and until they do `amirKernelGap` names it and the back end refuses
the module (`VA0902`) instead of compiling something else.

### A keyword, a punctuation token, an operator

1. `defs/tokens.def`: one `KEYWORD(Name, "spelling", langMask)` or `PUNCT(Name, "spelling")`.
   Nothing else for the lexer: the enum, the perfect hash and the longest-match table are
   regenerated. (Punctuation longer than 4 characters: raise the bound in
   `makePunctTable`, `lex/token.h`.)
2. An operator also needs one line in `defs/operators.def`: precedence, associativity and
   the HIR operation it means. The Pratt parser picks it up from the table. The
   operators that are parsed but have no meaning yet (`<<`, `>>`, `<<<`, `>>>`, `===`,
   `!==`, `~^`, `^~`, the reduction operators) have `Error` in that column, and sema
   reports them as `VA0902`.
3. If the HIR operation is new, add it (see [an HIR operation](#an-hir-operation)), and
   give it a typing rule in `binaryExpr` / `expr` in `src/sema/sema.cpp`.

The budget: `TokenKind` is one byte (it is a SoA column, and `TokenSet` has 256 bits).
There are 150 keywords and 212 token kinds, so 44 kinds are left. The keyword perfect
hash has 4096 slots (`kKeywordTableSize`, `lex/token.h`); the build fails with a message
if no seed works for a new set of keywords. Math functions stay rows of `builtins.def`,
not keywords, for this reason.

Tests: the unit tests iterate over the token table, so the new row is covered at once.
Add a line to `tests/lexer/basic.va`, an expression to `tests/parser/expressions.va`,
and re-bless. A word that becomes reserved may be an identifier in an existing test.

### A compiler directive

1. `defs/tokens.def`: `DIRECTIVE(Name, "spelling", true)`.
2. `src/pp/preprocessor.cpp`, `Preprocessor::directive`: a `case`. Directives marked
   `false` are recognised and skipped with warning `VA0110`.

Tests: `tests/preproc/` (golden `--dump=pp`; errors in `errors.va`).

### The parser's files

`src/parser/` is one class, `Parser` (`parser_impl.h`: token cursor, tree building,
error recovery, the synchronisation sets in `namespace parser_sets`), with its
productions split over five files:

| File | Productions |
|---|---|
| `parser.cpp` | compilation unit, natures, disciplines, module header, the module-item dispatch (`parseModuleItemNoAttrs`), branch and discipline net declarations |
| `parser_decl.cpp` | attributes, ranges, declarators, strengths, delays, ports, nets and `reg`, variables, events, genvars, parameters, functions, tasks |
| `parser_inst.cpp` | module and UDP instances, gates, continuous assignments, `defparam`, generate, UDP definitions, specify blocks and timing checks, configurations |
| `parser_stmt.cpp` | statements (`parseStatementNoAttrs`), blocks, `case`, loops, event and delay controls, assignments, task enables |
| `parser_expr.cpp` | expressions, numbers, concatenations, selects, hierarchical names, calls, min:typ:max |

* A statement: a `case` in `parseStatementNoAttrs`. A module item: a `case` in
  `parseModuleItemNoAttrs`. An expression form: `parsePrimary` / `parsePostfix`.
* A construct only some languages have: set its mask in `ast_nodes.def` and call
  `requireLang(NodeKind::X, token, "what it is")` where it starts (`VA0207`).
* Two properties make error recovery terminate, and the fuzzer checks them: loops over
  statements stop at every block closer (`parser_sets::kBlockClosers`) and
  `parseStatement` never consumes one; `parseModuleItem` always consumes at least one
  token. Keep both.
* Node shapes worth knowing before reading or writing a consumer:
  * a declaration is a list: qualifiers first (`Modifier` = one keyword, `Range`,
    `Strength`, `Delay`), then one `Ident` (plain name) or `Declarator` (name with
    dimensions and/or an initial value) per declared name;
  * `ParamGroup` (`parameter` | `localparam` | `specparam`, type qualifiers, then
    `ParamDecl`s); a `ParamDecl` is always inside one; the analog `from` range stays on
    `ParamDecl.rhs` (`parseParamAssignment`);
  * `Instance.lhs` is a `ParamAssigns` list (named `ParamAssign`s, or ordered
    expressions; for a UDP: a `Strength` and the delay values), `Instance.rhs` an
    `InstanceBody` or, for several instances, an `InstanceBodies` list; connections are
    expressions, `PortConn` (named) or `EmptyArg`;
  * a plain `assign a = b;` is a `ContinuousAssign`; with a strength, a delay or several
    targets it is an `AssignGroup` of them;
  * `always @(...) s` keeps the event control on the `AlwaysBlock`; anywhere else
    `@(...) s` is an `EventStmt`, `#d s` a `DelayStmt`;
  * a task enable, user or system, is `TaskEnable(Call | HierCall)`;
  * `8'hFF` is a `SizedLit` (main token = the based literal, lhs = the size token),
    `'hFF` a `BasedLit`;
  * attribute instances wrap what they precede: `Attributed(Attributes, node)`.
    Consumers unwrap (`Analyzer::unwrap` in sema);
  * a block carries its name as a `Label` child;
  * a UDP table row (`UdpEntry`) and an edge descriptor list (`EdgeList`) are token
    ranges: the lexer delivers one `UdpSymbol` token per character there;
  * `parseFunction(analogTok)` records the `analog` keyword of an analog function as the
    first `Modifier` child.

### A declaration or a statement

Most of the syntax is already parsed (above), so for most constructs the work starts at
step 3: sema reports what it has no rule for as `VA0902` "this construct (`name`) is not
implemented yet" (`Analyzer::unimplemented`, in the `default:` of `expr`, `stmt` and
`runModule`), and implementing one is a `case` there. Worked order for, say, `while`
loops (parsed, no meaning yet) or `ground` declarations (not parsed yet):

1. `defs/ast_nodes.def`: a `NODE` row with its child schema and language mask. The
   dumper, the child walker, the visitor and the tree verifier need no change.
2. The parser file of its area (table above): a `case` in `parseModuleItemNoAttrs` or
   `parseStatementNoAttrs`, and the starting keyword in the synchronisation sets
   (`parser_sets` in `parser_impl.h`) if it should stop error recovery. Call
   `requireLang(NodeKind::X, …)` if not every language has it. Until this exists, a
   keyword where a module item or a statement should start is reported as `VA0208`
   "reserved but not implemented".
3. `include/vams/sema/hir.h`: how it is represented once resolved (an `HStmtKind`, or a
   new record in `HModule`). `src/sema/hir.cpp`: print it in `dumpStmt` / `dumpModule`.
4. `src/sema/sema.cpp`: a `case` in `runModule` or `stmt` with its checks.
5. `src/lower/lower_amir.cpp` and `lower_dmir.cpp`: the `stmt` switches are exhaustive
   over `HStmtKind`, so both stop compiling until the new kind is lowered or explicitly
   reported with `unimplemented(...)` (`VA0902`). In `lower_amir.cpp` so does
   `scanAssignments`, which decides which variables must live in memory because a read
   can come before an assignment (`load` / `store`, see
   [an interpreter op](#an-interpreter-op-and-how-the-back-end-takes-it-over)).
   A statement that assigns variables conditionally (a loop, a `case`) assigns through
   `Lowering::assign` and closes each arm with `leaveArm`; it never copies `vars`
   (that copy was quadratic). `Lowering::ifElse` is the model.
6. If elaboration must see it (anything that changes a module's interface), add it to
   `interfaceFingerprint` in `src/sema/hir.cpp`, or incremental builds will not notice
   the change.

Tests: a golden in `tests/parser/`, UI tests for each new error in `tests/sema/`, a
FileCheck test in `tests/amir/` or `tests/dmir/`, a transcript in `tests/run/` for what
the statement does, and once the kernels compile it a `tests/autodiff/` and a
`tests/diff/` test.

### An expression form

1. `defs/ast_nodes.def`: a `NODE` row.
2. `src/parser/parser_expr.cpp`: `parsePrimary` or `parsePostfix` (or `parseUnary`).
3. `src/sema/sema.cpp`: a `case` in `expr` that yields a typed HIR expression.
4. An operator that must not evaluate one of its operands (as `?:`, `&&` and `||` must
   not): `Lowering::diamond` in `src/lower/lower_amir.cpp` builds the blocks;
   `HOp::Select` is the model. The digital lowering evaluates both operands.

### A built-in function, analog operator or system function

1. `defs/builtins.def`: one row (name, arity, class, language mask). The class decides
   everything that follows:

   | Class | What it is | Lowered to | Who executes it |
   |---|---|---|---|
   | `Math` | pure function of one or two reals; allowed in constants | `call` | interpreter and compiled kernels |
   | `MathN` | pure function of any arity; allowed in constants | `calln` | interpreter only |
   | `AnalogOp` | keeps state across time steps (`idt`, `transition`, ...) | `ddt` for `ddt`; `callop` with a state slot for the rest | `ddt`: both; the rest: interpreter only |
   | `Event` | event function (`cross`, `timer`, ...): only in `@(...)` | `callop` with a state slot | interpreter only |
   | `SysFunc` | simulator query (`$simparam`, `analysis`, ...) | `sys` for `$temperature`, `$vt`, `$abstime` without arguments; `calln` for the rest | `sys`: both; the rest: interpreter only |
   | `Noise` | small-signal source: zero in every large-signal analysis | `calln` | interpreter only (as zero) |

2. A `Math` row makes the build fail in three exhaustive switches until you supply:
   its value in `evalBuiltin` (`src/sema/builtins.cpp`; used by the constant evaluator,
   the simplifier and the interpreter alike), its derivative in `builtinDerivative`
   (`src/ir/autodiff.cpp`), and how it is computed in `mathFn`
   (`src/backend/llvm_codegen.cpp`): the name of its libm function (its vector versions
   in libmvec are then used automatically) or of an LLVM intrinsic. A rough cost for the
   packer goes in `scalarCost` (`src/ir/codegen_prep.cpp`). The build does **not** force
   the fourth place: `builtinPartials` (`src/sema/builtins.cpp`), the derivative the
   interpreter uses. It is written independently of `builtinDerivative` on purpose, so
   that the two can be compared; without a `case` there the interpreter's Jacobian has
   a zero where the function is.
   * `builtinDerivative` returns the slope the argument's tangent is multiplied by;
     `builtinTangent` calls it once per instruction and argument, not once per unknown.
     A function whose slope can be infinite or NaN at a point of its domain needs a
     guard (`sqrt` is the model, `finiteOrZero` the helper). Create instructions with
     `tv`, `test` and `call`, which set `ir::kTangent`, and keep one builder call per
     statement (instruction numbering must not depend on the C++ compiler's argument
     evaluation order).
3. A row of any other class needs no switch in the build. Supply its value in
   `evalBuiltinN` and its derivative in `builtinPartials` (`MathN`), or its meaning in
   the interpreter (`AmirMachine::Impl::callN` for a query, `callOp` for an operator or
   event with state; `src/ir/amir_eval.cpp`, `EXTEND(builtin)`). If its arguments are
   not all reals, or it returns an integer: `builtinArgKind` and `builtinReturnsInteger`
   (`src/sema/builtins.cpp`). Lowering goes by class (`Lowering::expr`, case `Call`,
   `src/lower/lower_amir.cpp`) and needs code only for a new class.
4. The context rules (an event function only in an event expression, nothing but `Math`
   and `MathN` in constants, nothing analog in digital processes, no analog operator
   under a signal-dependent condition) come from the class, in `builtinCall`
   (`src/sema/sema.cpp`), and need no code.
5. The back end takes a function over when its row moves from `MathN` to `Math`: the
   three switches of step 2 then demand its machine code. Until then a module that
   calls it is compiled by nothing: `amirKernelGap` names the function and the back
   end reports `VA0902`.

Tests: a transcript in `tests/run/` (`functions.va`, `operators.va` and `events.va` are
the models: a `$strobe` per value, checked by hand before blessing); for a `Math` row
also `tests/autodiff/nonlinear.va` (its derivative is then checked against finite
differences) and `tests/backend/run_options.va` (the scalar and the batch kernel are
then checked against the interpreter under every code-generation option); a constant
use in `tests/consteval/params.va`; each new error in `tests/sema/`.

### A system task

A system task is a statement (`$strobe(...);`, `$finish;`). A system *function*
(`$simparam(...)`, `$temperature`) is a row of `builtins.def` (above).

1. `defs/systasks.def`: one `SYSTASK(Name, "$spelling", minArgs, maxArgs, Kind, Radix,
   Context)` row. The table gives the name lookup (`findSysTask`), the arity check, the
   context check (`Analog`, `Digital` or `Both`: `VA0601`) and "did you mean".
2. `src/sema/sema.cpp`, `taskEnable` (`EXTEND(systask)`): checks of its arguments. The
   `Display` and `Severity` kinds get theirs from `checkDisplayArgs`: every conversion
   of a format string has an argument of a type it can display (`VA0602` to `VA0604`).
3. What it does, in the analog reference interpreter: `AmirMachine::Impl::sysTask`
   (`src/ir/amir_eval.cpp`, `EXTEND(systask)`). The switch is over the *kind*
   (`SysTaskKind` in `sema/systasks.h`: `Display`, `Severity`, `Control`), so a new row
   of an existing kind needs code only where it differs (as `$strobe`, which prints at
   the end of the step, and `$debug`, which prints at every iteration); a new kind stops
   the build there. What a task reports goes into `MachineResult` (`text`, `finish`,
   `fatal`, ...), and `Runner::run` (`src/run/runner.cpp`) acts on it.
4. The text it prints: `formatDisplay` / `formatString` (`src/sim/format.cpp`), which
   take evaluated arguments and know nothing about any IR. A new conversion is a letter
   in `parseFormat` and a `case` in `convert`.
5. Nothing in lowering: every task is the HIR statement `HStmtKind::SysTask` and the
   AMIR effect `systask` with a chain of `arg` cells (`Lowering::argList`). The digital
   lowering reports `VA0902` for a system task in a process until there is a digital
   simulator to run it.
6. Nothing in the back end, and that is a limit: compiled kernels have no system tasks.
   `amirKernelGap` names the task and `--emit` reports `VA0902`.

Tests: `tests/sema/system_tasks.va` (each error), `tests/hir/system_tasks.va` and
`tests/amir/system_tasks.va` (the forms), a transcript in `tests/run/`
(`display_formats.va` is the model), `unittests/test_format.cpp` for a conversion.

### A testbench directive

`vamsc --run` reads the lines of the root file that start with `//!` (before
preprocessing). The vocabulary is the VAMS Conformance Suite's; `docs/conformance/README.md`
has the whole table.

1. `src/run/testbench.cpp`, `parseTestbench`: a branch for the keyword, and a field of
   `Testbench` (`include/vams/run/testbench.h`) for what it says. Three lists decide
   what an unhandled keyword means: `harnessOnly` (read by the suite's harness, ignored
   here: `lrm`, `reject`, `exit`, ...), `notImplemented` (part of the vocabulary, asserts
   something the runner cannot check yet: the run ends with status 77, which no harness
   counts as a pass), and anything else is an error (status 2), so a typo cannot
   silently test nothing. Implementing a directive moves it out of `notImplemented`.
2. `src/run/runner.cpp`, `Runner::run`: use it. The runner builds the card (`card`),
   the operating points (the product of the `sweep` and `psweep` columns), holds the
   unknowns a directive names, and for each point calls `solvePoint` (Newton's method
   on the interpreter's residual and Jacobian with `//! solve`) and `printPoint`.
3. If the model must be able to see it: a field of `MachinePoint`
   (`include/vams/ir/amir_machine.h`) or an entry in `Runner::simparams`.

Implemented today: `param`, `psweep`, `bias`, `sweep`, `wave`, `solve`, `time`, `temp`,
`analysis`, `plusargs` (parsed, not used), `print`. Status 77: `noise`, `acstim`, `acdyn`,
`qsite`, `seed`, `meta`, `abstol`, `limit`, `display`, `spice`, `discipline-resolution`,
and also a module hierarchy, a port flow `I(<p>)` and any Verilog (digital) design.

Tests: a file in `tests/run/` with `//@ args: --run` (and `//@ exit:` for a refusal);
its transcript is `<name>.out.golden`. `unittests/test_machine.cpp` has the parser's
cases. Then run the conformance suite with `--compare` (see
[Conformance suite](#conformance-suite)): a directive is worth what it unlocks there.

### An interpreter op, and how the back end takes it over

`defs/amir_ops.def` ends with the ops that only the reference interpreter executes:
`flow` (a branch flow that is an unknown), `flow_probe`, `calln`, `callop`, `load` /
`store` (a variable kept in memory between points), `arg` and `systask`.

* What one means: its `case` in `AmirMachine::Impl::run` (`src/ir/amir_eval.cpp`,
  `EXTEND(amir-op)`), value and derivative together: the machine carries one tangent
  per unknown (`T(i)`, the `lin` helper). State that lives from one accepted point to
  the next belongs in `AmirMachine` (`q_`, `mem_`, `ops_`) with its accepted copy, and
  is committed in `accept()` and cleared in `reset()`.
* To let the kernels compile one, in this order: its derivative rule in `Tangents::of`
  (`src/ir/autodiff.cpp`; today these ops return "no dependence" there, which is only
  right because nothing compiled uses them); its binding time and masking rule in
  `src/ir/codegen_prep.cpp`; its LLVM IR in `KernelFn::inst`; if it needs storage or an
  extra unknown, the ABI (`runtime/vams_model.h`, `emitDescriptor`, `VAMS_ABI_VERSION`)
  and for a branch-current unknown `planNodeForm`; then remove it from `amirKernelGap`.
  The `check: backend` tests then compare the kernels with the interpreter.
* Until then `amirKernelGap` must keep naming it. That function is the only thing that
  stands between an interpreter-only op and wrong machine code.

Tests: `tests/amir/flows.va` and `tests/amir/system_tasks.va` (FileCheck on the forms),
`tests/run/` (what they do), `unittests/test_machine.cpp` (the machine's Jacobian
against finite differences and against the autodiff pass).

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
   serves one lane and W lanes); for AMIR, a derivative rule (or an explicit "no
   dependence") in `Tangents::of`, `src/ir/autodiff.cpp`, and its meaning in
   `AmirMachine::Impl::run`, `src/ir/amir_eval.cpp`; for DMIR, its RTLIL in `ruleOf`
   (shape and cell type) and `constantValue`, `src/backend/rtlil.cpp`, with the cell's
   semantics for the checker in `Sim.cell` and `check`, `tools/rtlil_check.py`.
   * In `Tangents::of`, something that is the same for every unknown (a reciprocal, a
     slope) goes through `once(slot, ...)`.
3. Its meaning: arithmetic ops in `evalArith` (`src/ir/amir.cpp`), which the simplifier
   and the interpreter share and which aborts loudly on an op it does not know, with
   the derivative next to the call in `AmirMachine::Impl::run`; anything else entirely
   in that function (`evaluate`, the older one-shot entry point, is a wrapper around the
   machine).
4. Folding rules, if any, in `AmirBuilder::simplified` (`src/ir/amir.cpp`). A rule must
   be exact for every input ([design rule 6](#design-rules)), or ask `facts()` or
   `fp_`. A rule that fires without a constant operand also needs its op in
   `kRuleWithoutConstant` in `AmirBuilder::value`, which is the fast path. A fact the
   prover should know about the op's result: `AmirBuilder::facts`, only what holds for
   every input. Then run the unit tests: `simplifier_is_exact_for_infinities_nan_and_signed_zeros`
   builds 3,000 random programs with and without the simplifier and fails with the seed
   and the inputs if a rule is wrong; add a new op to `kBinary` / `kUnary` there.
5. A new operand kind: `ir::Operand` in `ir/ir_core.h` plus the dialect hooks
   (`amirHooks`, `dmirHooks`) that bound-check and print it.
6. Code generation, in `src/ir/codegen_prep.cpp`: an op that reads something from
   outside the body (like `param` or `potential`) needs its binding time in
   `bindingTimes`; an effect needs its masking rule in `runIfConvert`; arithmetic that
   may share a vector goes into `packable` and `scalarCost`, with the matching case in
   `KernelFn::pack`; an op through which a `ddt` stays linear goes into `planNodeForm`,
   with its counterpart in `KernelFn::charge`.
7. An op the kernels do not compile yet: say so in `amirKernelGap` and see
   [an interpreter op](#an-interpreter-op-and-how-the-back-end-takes-it-over).

Tests: FileCheck in `tests/amir/` or `tests/dmir/`; verifier cases in
`unittests/test_ir.cpp`; for a DMIR op a design in `tests/rtlil/`.

### An optimisation pass

1. `defs/passes.def`: `PASS(Name, "cli-name", enabledByDefault)` at its position in the
   pipeline. This declares `runName(AmirModule&, PassContext&)`; linking fails until it
   is defined.
2. Define it in `src/ir/` or `src/pass/`. `rebuildAmir` (`src/ir/amir_rebuild.h`)
   re-emits a module through the simplifying builder and calls you after each
   instruction; `runAutoDiff` is the model to copy. A pass must only touch the module it
   is given (they run in parallel).
3. Three things a rebuilding pass must carry over, all of which `rebuildAmir` does for
   you: the module header (`AmirModule::copyHeader`: nets, parameters, flows, memory
   variables, strings; a new field of the module is added there once), the tangent flag
   (a pass that emits through its own `AmirBuilder` passes `inst.flags & ir::kTangent`
   to `value` itself), and the `FpModel` it was given in `PassContext::fp`.
   `runIfConvert` (`src/ir/codegen_prep.cpp`) builds its module by hand and does not
   copy the whole header; see [Limits](#limits-and-roadmap).

`--passes=`, `--dump-after=<name>`, `--help` and `--verify-each` pick it up from the
table. Tests: a FileCheck test using `--passes=…,name` or `--dump-after=name`.

### The back end: generated code, its ABI, a target

* What a kernel computes: `KernelFn` in `src/backend/llvm_codegen.cpp`. One emitter
  produces all six analog kernels; `Kernel` says which (`Setup`, `Eval`, `Batch`,
  `Nodes`, `NodesResist`, `NodesBatch`), `W` how many lanes. `compileModels` emits
  `Eval` and `Batch` only with `--branch-form` (`CodegenOptions::branchForm`) or for a
  module that has no node form. Floating-point flags are
  set in one place, `Unit::fp` (`src/backend/llvm_unit.h`): all of them under
  `--fast-math`, otherwise `contract` on instructions flagged `ir::kTangent` and nothing
  on the model's own arithmetic. A pack is a tangent only if every lane is.
* The ABI (function signatures, the `vams_model` descriptor): `runtime/vams_model.h`
  and its mirror `emitDescriptor`; change both and bump `VAMS_ABI_VERSION` (and the
  literal in `emitDescriptor`). The runtime `main` in `runtime/vams_main.c` is an
  ordinary user of that header.
* Another LLVM function: the back end uses LLVM's C API. Add the call; if the build
  has no LLVM headers, also add the declaration to `include/vams/backend/llvm_c.h`.
* A target architecture: `initLlvm` (which LLVM target to initialise) and
  `resolveTarget` (vector width from CPU features) in `llvm_codegen.cpp`, and
  `Unit::callMath` (the vector math library's naming scheme) in `llvm_unit.h`.
* A code-generation option: a field of `CodegenOptions`, its flag in `options.cpp`, a
  revision in `tests/backend/run_options.va`.
* What the back end's files share: `src/backend/llvm_unit.h` (`Unit`, `finish`).
* The digital part: `DigitalFn::process` (LLVM IR per DMIR op, written once for one
  instance and for W), `makeDigitalLayout` (classifying and ordering processes, the
  private state slots) and `DigitalFn::emitEval` (the schedule), all in
  `llvm_codegen.cpp`. The runtime's stepping loop is `run_digital` in
  `runtime/vams_main.c`.

Tests: `tests/backend/` (kernel plans as goldens, LLVM IR with FileCheck, analog
executables run against the interpreter, digital executables stepped and compared with
hand-checked traces in `digital_*.v`), `unittests/test_backend.cpp` (shared libraries
loaded with `dlopen` and called through the ABI, analog and digital).

### The node form

The node form is the model as a circuit simulator stamps it: a residual per node and a
sparse Jacobian ([Machine code](#the-node-form-abi-3) has the ABI).

* Which uses of `ddt` are linear, the Jacobian pattern and the binding time of each
  entry: `planNodeForm` in `src/ir/codegen_prep.cpp` (`NodeForm` in
  `backend/codegen.h`). `--dump=kernel` prints the result (`printNodeForm`).
* What a node kernel computes: in `KernelFn`, `contributeToNodes` (a flow contribution
  into the rows of its two nets), `stampJacobian`, `charge` (the charge behind a value
  that is linear in `ddt`) and `emitNodeForm` (the stores, and the slice of
  `eval_nodes_resist`).
* A new rule in `planNodeForm` needs its counterpart in `KernelFn::charge`. The build
  does not force that; the emitter stops with an internal error if they disagree.
* A potential contribution in the node form: `planNodeForm` refuses it today. It needs
  an extra unknown (the branch current) with a row of its own: more nodes than nets in
  `NodeForm`, `is_flow` nodes in `emitOsdiModel`.
* The reference for tests is derived from the interpreter: `nodeReference` in
  `tools/vamsc-test/main.cpp`.

Tests: every `check: backend` test builds with `--branch-form` and compares both forms
with the interpreter: `./model --raw --branch` (and `--batch 37`) for the
per-contribution kernels, `./model --raw --nodes` (and `--batch 37`) for the node
kernels; `tests/backend/node_form_run.va` pins what a default build (node form only)
prints; `tests/backend/node_form_charge.va` (every linear use of `ddt`),
`node_form_ladder.va` and `node_form_refused.va` (goldens of the pattern and of the two
refusals).

### An output kind

* The option: `EmitKind` (`backend/codegen.h`), `--emit` and its help line in
  `src/driver/options.cpp`, the default file name in `defaultOutputName` and the command
  line in `linkOutput` (`src/backend/link.cpp`).
* Where it branches off: `runPipeline` (`src/driver/compilation.cpp`), in the `emit`
  block, and the link step in `runCompiler`. An output made from machine code goes
  through `compileModels` and a registry object (`compileRegistry`,
  `compileOsdiRegistry`); one that is text (RTLIL) returns before LLVM is touched and is
  written to standard output or to `-o`.
* **OSDI** (`--emit=osdi`), layers: `runtime/osdi_0_4.h` (the OSDI structs and
  constants), `runtime/vams_osdi.h` (how a vamsc model is laid out behind OSDI: the two
  blobs, parameter ids), `runtime/vams_osdi.c` (the callbacks, written once in C, built
  as `libvamsosdi.a`), `src/backend/osdi.cpp` (per module the tables and one small
  function per callback; per library the exported symbols).
  * A callback: a row in `kCallbacks` (`osdi.cpp`), a function in `vams_osdi.c`, its
    prototype in `vams_osdi.h`, and the member in `compileOsdiRegistry`.
  * More per-instance or per-model data: a field of `vams_osdi_layout` and a line in
    `vams_osdi_layout_of` (`vams_osdi.h`); the emitter and the callbacks both include
    it, so the offsets cannot disagree.
  * A table (noise sources, collapsible pairs, op-vars): `emitOsdiModel` for the table,
    `OsdiModel` (`backend/codegen.h`) for the count the registry needs,
    `compileOsdiRegistry` for the descriptor member.
  * A value of the OSDI header that is marked `UNCONFIRMED`: compare it with the real
    `osdi_0_4.h` before relying on it; `docs/notes/abi-osdi.md` lists which of them a
    generated library depends on.
  * Tests: `//@ check: osdi` (see `tests/README.md`), `tests/host/osdi_host.c`.
* **RTLIL** (`--emit=rtlil`): `src/backend/rtlil.cpp`, from DMIR (the processes) and
  HIR (instances, and the analog content that makes a module unsuitable).
  * A DMIR op: `ruleOf` and `constantValue` (both exhaustive); a tighter value range
    than "any 32 bits" in `rangeOf`.
  * Widths on signals (vectors): `Wire::width` and `Module::build` (declaration),
    `rangeOf` for `ReadSig`, and the `init` attribute.
  * Another kind of driver or another refusal: `Module::checkContent`,
    `Module::checkDrivers`.
  * Tests: a `.v` in `tests/rtlil/` with `//@ args: --emit=rtlil` (and `//@ exit: 1`
    for a refusal) and a `// cosim:` line with a stimulus; then `./check.sh --bless`
    and check the golden by hand. `docs/notes/rtlil.md` says what is written for each
    construct.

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
in `tools/vamsc-test/main.cpp` (`runGolden`, `runUi`, `runFileCheck`, `runNumeric`,
`runBackend`, `runOsdi`, `runProgram`) and its line in the dispatch in `main`. Two
checks live outside that runner because they need Python: `tools/rtlil_check.py` (run
by `check.sh` over `tests/rtlil/`) and `tools/conformance/run.py` (not part of
`check.sh`: it needs a checkout of the suite). After a change to the conformance
runner or its report: `python3 tools/conformance/selftest.py`.

## Performance: SIMD, threads, vector code

Three separate things are fast here: the compiler's own bulk loops (SIMD), its use of
cores (threads), and the code it generates (vectors). All numbers below were measured
on the machine this was built on: 2 cores, an AVX-512 Xeon at 2.1 GHz, GCC 13 `-O2`,
LLVM 18. It is a small, shared machine and timings move by 10 to 20 % between runs;
each figure is the best of several interleaved runs. `build/vamsc-bench` is the tool
that measures the compiler's stages and the back end.

**Which numbers are current.** The tables of this section were not all taken on the same
tree, and none was re-measured for this revision of the README (the machine was loaded
by other builds). Each table says which tree it describes:

* *first skeleton*: the tree before the parser was extended to IEEE 1364-2005, the
  simplifier made exact, the derivatives changed, and the node form added (commit
  `ff87768`). Still the only measurement there is for the per-stage times, the SIMD
  kernels, the threads, the diode kernel and the digital LFSR. The SIMD kernels, the
  thread pool and the digital emitter have not changed since; the front-end stages, the
  analog kernels and the back end's amount of work have.
* *from the notes*: measured by the branch that made the change, under the conditions
  stated with the table, against that branch's own baseline. The details and the
  measurements that were discarded are in `docs/notes/analog-opts.md` and
  `docs/notes/abi-osdi.md`.

### The compiler: before and after

*First skeleton.* Synthetic Verilog-A, 100,000 lines, 5,000 modules, one file. "Before"
is the hand-over before that one, rebuilt and run side by side; "now" is `ff87768`.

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

What has changed in these stages since, and what is known about its cost:

* The parser accepts all of IEEE 1364-2005 Annex A and the keyword table has 150 entries
  in 4096 slots instead of 512. The lexer, the preprocessor, the parser and sema were
  not timed again after that.
* Lowering and the passes were quadratic in the size of one module and are linear now:
  the constant table is hashed past 16 entries, lowering keeps an undo log of
  assignments instead of copying every variable at every `if`, and the value-numbering
  table of a block releases its memory after a large block. *From the notes*
  (`analog-opts`): one module with N parameters, N variables, N distinct literals and
  N/6 `if`s, `vamsc wide.va -w --time --stop-after=opt`, best of 3, milliseconds, taken
  on a quiet machine with the branch before its last refinements:

  | N | lower, before | lower, now | opt, before | opt, now |
  |---|---|---|---|---|
  | 800 | 0.47 | 0.23 | 1.13 | 0.94 |
  | 3,200 | 4.93 | 0.88 | 9.03 | 3.73 |
  | 12,800 | 72.4 | 3.69 | 112 | 16.5 |
  | 25,600 | 312 | 7.00 | 472 | 32.3 |

  The AMIR that lowering produces was byte-identical to the baseline's for N = 800 and
  N = 6,400.
* On the standard benchmark of the table above (many small modules) the same changes
  were neutral: 78.17 M instructions executed against 77.85 M (+0.4 %) for a whole run at
  `--lines 4000 --repeat 1`, counted with callgrind, which does not depend on machine
  load. Wall-clock runs of that comparison were taken under load and are not reported.

The old "total" also included writing C text (about 100 ms). That stage no longer
exists: the back end now produces machine code through LLVM, which is a different
order of magnitude of work and is reported separately:

| LLVM back end, 4,000 lines (200 modules, 600 kernels), *first skeleton* | 1 thread | 2 threads |
|---|---|---|
| `-O0` | 0.86 s, 4,700 lines/s | 0.43 s, 9,300 lines/s |
| `-O2` (default) | 3.66 s, 1,100 lines/s | 1.89 s, 2,100 lines/s |

That table was measured on three kernels per module (`setup`, `eval`, `eval_batch`). A
default build today emits four (`setup`, `eval_nodes`, `eval_nodes_resist`,
`eval_nodes_batch`), and `--branch-form` adds `eval` and `eval_batch` for six (see
[Vector code](#vector-code-in-what-the-compiler-generates)); LLVM's time is the compile
time. *From the notes* (`abi-osdi`, "the node form is the form"): CPU time of
`vamsc many.va --emit=lib -j 1` on 150 diode-like modules, best of 3, load average
about 2.5 on 2 cores, so not comparable with the wall-clock table above:

| `--emit=lib`, 150 modules | node form only (default) | `--branch-form` (all six kernels) |
|---|---|---|
| `-O0` | 0.32 s | 0.42 s |
| `-O2` | 1.55 s | 2.50 s |
| library size | 624 kB | 936 kB |

An OSDI library has `setup`, `eval_nodes` and `eval_nodes_resist` only (`--emit=osdi -O2`
of the same file took 2.25 s in an earlier measurement of the same note, against 2.94 s
for the six-kernel library of that day). `vamsc-bench` compiles with the default
options. Measuring the default again on a quiet machine is open.

So code generation, not the compiler proper, is where compile time goes: at `-O2`
LLVM takes about 1,000 times longer per line than everything before it (*first
skeleton*; the node kernels roughly double LLVM's share). It scales with
cores (2.0x on 2 cores, 16 independent codegen units). Because the AMIR passes have
already done constant folding, CSE and dead-code elimination, `-O0` produced kernels
within measurement noise (about 20 % on this machine) of `-O2` on the two models tried
here, at under a quarter of the compile time; `-O0` is the right setting for edit-compile-run loops.

Storage is unchanged: 5 bytes per token, 13 per syntax node plus its share of the
`extra` array (about 15 in all), 14 per HIR expression, about 20 per IR instruction
(`static_assert`s pin the 5, the 13 and the 16-byte instruction; `--stats` prints the
rest for any input).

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

For every analog module the back end emits `setup` and the node kernels `eval_nodes`,
`eval_nodes_resist`, `eval_nodes_batch`; with `--branch-form`, or for a module that has
no node form, also the per-contribution kernels `eval` and `eval_batch`. Three more
come with every module with digital processes ([Machine code](#machine-code-llvm) has
the ABI). All six analog kernels are the same instruction stream from the same emitter;
what is said about `eval` below holds for `eval_nodes` and `eval_nodes_resist`, and what
is said about `eval_batch` for `eval_nodes_batch`. Most measurements below were taken on
`eval` and `eval_batch`, before the node form was the default. The one comparison of the
two forms (*from the notes*, `abi-osdi`; the diode model of the table below, 256
instances, `./model --bench 3000000` from one executable built with `--branch-form`,
both forms alternating, best of 10, load average about 2.5 on 2 cores), nanoseconds per
instance:

| | scalar | batch, 8 lanes |
|---|---|---|
| branch form (`eval`, `eval_batch`) | 7.90 | 1.60 |
| node form (`eval_nodes`, `eval_nodes_batch`) | 8.77 | 1.73 |

The node kernels were about 10 % slower on this model (they fold two Jacobian
instructions into four entries and write twelve values instead of eleven); under that
load this is at the edge of what the measurement resolves.

* **Digital `deval_batch`** applies the same idea to digital modules: one instance per
  lane, 4, 8 or 16 instances per step, clock edges as per-instance masks (see
  [Machine code](#machine-code-llvm)).
* **`eval_batch`: every operation is a vector.** One device instance per SIMD lane, 2,
  4 or 8 instances per step (`--vector-width`, default the widest the CPU has). The
  body is the scalar kernel with a wider lane type; `if` has become `select`
  (if-conversion), and `exp`, `log`, `tanh`, `pow`, ... call the vector math library
  (glibc's libmvec). All of the math is in vectors.
* **`eval`: packed, sparingly.** Inside one instance, `planPacks` groups independent
  instructions of the same kind into vector instructions (`--dump=kernel` lists the
  packs). It works level by level, so lanes can never depend on each other, and sorts
  candidates by where their operands come from, so lanes line up with the packs below.
  `--pack=profitable` (default) keeps a pack when

      scalarCost * (lanes - 1) > kMoveCost * (inserts or shuffles) + kMoveCost * lanes

  with a shuffle, an insert and an extract at two adds each (`kMoveCost`), and every
  lane assumed to be extracted again because its users are not planned yet. In effect
  the default packs calls into the vector math library (two `pow` or `exp` become one
  libmvec call) and a divide or square root whose operands are already vectors, and it
  never packs adds and multiplies: on the kernel of `tests/backend/kernel_plan.va`
  it keeps 0 of 33 candidates, where `--pack=all` packs 24 of them in 8 packs. The
  reason is below, with the measurement. `--pack=all` packs everything that can be
  packed, including the forward-mode tangents, which are the same computation side by
  side for each unknown.
* **Derivatives may be fused, values may not.** Instructions created by the autodiff
  pass carry `ir::kTangent`; `Unit::fp` gives a flagged `fadd`, `fsub`, `fmul` or `fneg`
  LLVM's `contract` flag, in every kernel, and LLVM fuses a multiply with the add it
  feeds only when both carry it. So on a CPU with FMA (`x86-64-v3` and up) the Jacobian
  is computed with `vfmadd` instructions, and nothing the model itself defines is:
  contributions, node residuals, charges and the sums that fold Jacobian instructions
  into entries are emitted without the flag. `tests/backend/llvm_tangent_fma.va` pins
  the flags. *From the notes* (`abi-osdi`), executable against `vamsc --eval` at one
  operating point each, on this machine, whose CPU has FMA: residuals bit-identical on
  the five models tried; Jacobian entries differing in the last one or two bits on two
  of them (largest 2 ulp, 2.5e-16 relative), against a test tolerance of 1e-9.
* **`setup`: what need not run per iteration.** Binding-time analysis tags every value
  as known at compile time, at set-up time (parameters, temperature) or only per
  iteration. Compile-time values are folded by vamsc itself, including math functions
  of constants. Set-up-time values are computed once by `setup` into a cache that `eval`
  reads. `--freeze-params` turns parameters into constants, which moves that work to
  compile time as well.
* **`--fast-math`** does three things: every LLVM floating-point instruction gets all
  fast-math flags; division by a set-up-time value becomes multiplication by a cached
  reciprocal (`reciprocalDivisors`); and the simplification the back end runs after
  if-conversion may fold `x * 0` to `0` and `x + 0` to `x` without a proof
  (`FpModel::Fast`). `tests/backend/fast_math_folds.va` pins the last: `tanh(v) * 0.0`
  and its tangents stay in the exact kernel (20 instructions) and are gone in the fast
  one (9). Under `--fast-math` the guards on derivative slopes (below) are not
  guaranteed: `nnan` / `ninf` make a discarded `0.5 / 0` poison.

What the derivative changes of the `analog-opts` branch did to the kernels, in
instruction counts, which do not depend on the machine (*from the notes*; over the 22
analog test models that existed then, as the back end sees them):

| | before | now |
|---|---|---|
| instructions | 999 | 1,004 |
| `div` | 77 | 57 |
| `pow` | 9 | 5 |

The derivative of `pow(x, y)` reuses the power (`y * pow(x, y) / x`: one call per power
in the source instead of two), the tangents of `a / b` share one reciprocal, and the
slopes of `sqrt` and `pow` are guarded so that the Jacobian stays finite (the five extra
instructions). The table of formulas is at the top of `src/ir/autodiff.cpp`.

*First skeleton:* measured on a diode model (one `exp`, a conditional, a charge; 256
instances so that all arrays stay in cache), nanoseconds per instance. These kernels
were generated before the changes above (shared reciprocal, fused tangents, the new
pack rule), and the table was not measured again:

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
  (A later measurement does not confirm "dominated by divisions" as a general rule: on
  a model of mobility-style quotients, 14 divides instead of 32 in the kernel made no
  measurable difference in either kernel; `docs/notes/analog-opts.md`.)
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

**The pack rule, measured** (*from the notes*, `abi-osdi`). The first cost model kept a
two-lane `div` pack almost always, and that made the default scalar kernel slower than
`--pack=off`. Inside one instance the kernel is a chain of dependent steps, not a
throughput-bound loop: two scalar divides in different chains overlap in the CPU;
packed, each waits for the other's operands, and the inserts and extracts lengthen both
chains. Across the analog test sources the old rule chose 24 two-lane `div`, 2
four-lane `div` and 7 two-lane `pow` packs; the rule above keeps the 7 `pow` packs and
none of the `div` packs. Scalar `eval`, `./model --bench 3000000`, nanoseconds per
instance, old and new rule built from the same tree, best of 8 and best of 10
alternating runs, machine quiet (load average 0.4 to 1.5):

| Model | packs before | now | old rule | new rule | |
|---|---|---|---|---|---|
| `osdi_diode.va` (series resistance, charge) | 2 x `div`, twice | none | 26.0, 25.2 | 13.2, 10.5 | about 2x faster |
| `kernel_plan.va` | 2 x `div` | none | 21.9, 21.1 | 17.3, 16.4 | 21 % faster |
| `node_form_ladder.va` | 2 x `div` | none | 15.2, 15.0 | 13.5, 14.5 | 4 to 11 % faster |
| `run_options.va` | 2 x `div`, twice | none | 58.5, 55.2 | 55.7, 57.1 | within noise |
| three `pow` with parameter exponents | 2 x `pow`, 2 x `div` | 2 x `pow` | 39.8, 36.6 | 38.7, 37.2 | within noise |

Nothing got slower beyond the 3 % that two runs of the same binary differ by. The batch
kernels do not use the packer and are unaffected. Not done: comparisons and `select` as
packable ops, so that guarded slopes pack with their powers, and a second planning pass
that knows a pack's real users instead of assuming extracts.

**The one-`pow` derivative, measured** (*from the notes*, `analog-opts`; taken with the
old pack rule, before the table above). `junction`: a depletion charge and two more
powers whose exponents are parameters, two unknowns; 6 calls to `pow` in the kernel
before, 3 now. `./model --bench 3000000`, nanoseconds per instance, best of 6, baseline
and new alternating, in a quiet stretch, with executables built from the branch before
its last compile-speed refinements:

| `junction` | scalar `eval`, before | now | `eval_batch` (8 lanes), before | now |
|---|---|---|---|---|
| default | 43.9 | 47.8 | 17.7 | 14.8 |
| `--no-vector-math` | 86.2 | 48.5 | 116 | 73.2 |
| `--pack=off` | 84.4 | 43.5 | | |
| `-O0` | 48.6 | 41.4 | 17.0 | 12.7 |

* The one-`pow` derivative halves the time wherever each `pow` is a call of its own:
  without vector math, without packing, and (less) in the batch kernel.
* In the default scalar kernel it measured 9 % slower on this model. The packer had put
  the six powers of the old form into two libmvec calls; the three powers of the new
  form are one two-lane call and one scalar call, the same number of calls, and each
  power now carries a divide and a few guard instructions. The new pack rule was not
  measured on this model; on the "three `pow`" model of the table above, the nearest
  thing that was, old and new rule were within noise of each other.
* The batch column of the `--pack=off` row is left out: the batch kernel does not depend
  on `--pack`, and the pair the note recorded there was disturbed.

`./model --bench N` (any executable built with `--emit=exe`) prints the scalar and
batch time per instance for your model on your machine.

## Outputs: what exists today and what does not

Five things come out of vamsc. One is a transcript from the reference interpreter;
three are machine code through LLVM; one is text for a synthesis tool.

| Output | Option | Made from | Checked here against | Never checked against |
|---|---|---|---|---|
| Transcript of a testbench | `--run` | AMIR, interpreted (`AmirMachine`) | hand-checked goldens in `tests/run/`; the VAMS Conformance Suite | compiled code |
| Executable | `--emit=exe` | LLVM kernels + `runtime/vams_main.c` | the interpreter, at operating points (`check: backend`, `check: run`) | a simulator; the `//!` testbenches |
| Contract library | `--emit=lib`, `--emit=shared` | LLVM kernels + the `vams_model` descriptor | the interpreter, through `dlopen` in unit tests | any program outside this tree |
| OSDI library | `--emit=osdi` | the node kernels + `runtime/vams_osdi.c` | the interpreter, through the test host (`check: osdi`) | ngspice or any other simulator; a real `osdi_0_4.h` |
| RTLIL text | `--emit=rtlil` | DMIR and HIR, no LLVM | the compiled digital model, through `tools/rtlil_check.py` | Yosys |

Three statements hold for all of the compiled outputs:

* **They cover less language than `--run`.** `compileModels` asks `amirKernelGap` first
  and reports `VA0902` ("code generation for system task `$strobe` ... is not implemented
  yet") for a module with a system task, an analog operator other than `ddt`, an event,
  a function of class `MathN`, a branch flow that is read (`I(a,b)` on the right-hand
  side), or a variable that keeps its value between points. Nothing is written.
* **Hierarchy is not evaluated.** Every module is its own model; a module's kernels do
  not evaluate the instances inside it.
* **No simulator was ever run on any of them.** ngspice, Yosys, Verilator, Icarus
  Verilog and OpenVAF are not installed where vamsc is developed. What stands in for
  them is named in each subsection, and it is this project's own reading of each
  interface.

### The transcript of `--run`

    vamsc model.va --run [--param name=value]...

What exists. The testbench is the `//!` lines of the file (`bias`, `sweep`, `psweep`,
`param`, `wave`, `time`, `temp`, `solve`, `analysis`, `print`; see
[a testbench directive](#a-testbench-directive)). The runner (`src/run/runner.cpp`)
builds the parameter card and checks it against the declared ranges, walks the
operating points, holds the unknowns a directive names, and finds the others by
Newton's method on the interpreter's residual and Jacobian (dense elimination with
partial pivoting, at most 100 iterations, a point where residual or Jacobian is not
finite halved back towards the last good iterate, converged when every step is within
the nature's `abstol` plus 1e-12 relative) or
leaves them at 0 without `//! solve`. With a `time` grid it steps by backward Euler and
commits the state of the analog operators after each accepted point. It prints the
model's own display output and, unless `//! print none`, the unknowns, the residual
and the non-zero Jacobian entries of every point. Exit status: 0, 1 (a failed run:
`$fatal`, a range violation, no convergence), 2 (usage: an unknown directive, an
unknown net), 77 ("cannot express this testbench").

What does not. It is an oracle, not a simulator: one module, one instance, no
hierarchy (status 77), no digital part (a Verilog design: status 77), no AC or noise
analysis (the small-signal sources are zero), no time-step control, no limiting
(`$limit` returns the access itself), at most 4096 operating points. `--run` cannot be
combined with `--emit`: nothing here runs a compiled model through a testbench.

### Executable (`--emit=exe`)

What exists. The kernels of every module of the input, a table of them, and `main` from
`libvamsrt.a` (`runtime/vams_main.c`), which evaluates the top module at one operating
point: `./model a=0.6 c=0` prints the node form (current and charge into every node,
the sparse Jacobian) and checks `eval_nodes_resist` against `eval_nodes`; `--batch N`
drives N instances through the batch kernel and checks each against the scalar one;
`--bench N` times both; `--raw`, `--list`, `--nodes` (exit status 4 for a model without
a node form). In a program built with `--branch-form`, `--branch [--ddt X]` does the
same with the per-contribution kernels, in the format of `vamsc --eval`. For a digital
top module it steps the compiled model (`./model en=1 : clk=1 : clk=0`). Details in
[Machine code](#machine-code-llvm).

What does not. There is no solver and no time loop in the executable, it does not read
`//!` lines, and since modules with system tasks are refused, no executable prints a
`$strobe`. So an executable cannot produce the transcript that `--run` produces, and
the conformance score cannot be measured on compiled code yet.

### Contract library (`--emit=lib`, `--emit=shared`)

The contract is one header, `runtime/vams_model.h` (ABI version 3): a library exports
one `vams_model_<module>` descriptor per module, with names, counts, defaults, the
Jacobian pattern and the function pointers, and the table `vams_models`.

What exists. Per analog module `setup` and the node kernels `eval_nodes`,
`eval_nodes_resist`, `eval_nodes_batch` (a residual per node, a sparse Jacobian with a
binding time per entry); with `--branch-form`, or for a module without a node form,
`eval` and `eval_batch` (one value per contribution, dense Jacobians); per module with
digital processes `dinit`, `deval`, `deval_batch`; parameter types and ranges. A static library is an `ar` archive
(`lib<name>.a`), a shared one is linked by `cc` (`lib<name>.so`). Unit tests load a
shared library with `dlopen` and call every kernel through the descriptor, analog,
node form and mixed-signal, and build the same library with one and with four threads
and compare the object files byte for byte.

What does not. The ABI is this project's own and is versioned, not stable: a caller
checks `abi_version`. No program outside this tree uses it. There are no given flags
and no `$mfactor` outside OSDI, no simulator-state argument, and none of the optional
entry points a simulator eventually wants (limiting, noise, AC, op-vars, breakpoints,
node collapsing); each needs front-end support first. A module with a potential
contribution (`V(a, b) <+ ...`) or a `ddt` that is not linear in a flow contribution
gets `eval` and `eval_batch` without `--branch-form`, so that it has kernels at all,
and null node kernels (`node_form_missing` says why, and `./model --nodes` exits with
status 4): what a simulator stamps needs a branch-current unknown for the one and an
unknown per operator for the other, and neither exists in the compiled path.

### OSDI library (`--emit=osdi`)

    vamsc model.va --emit=osdi                 # model.osdi
    vamsc a.va b.va --emit=osdi -o lib.osdi    # every analog module of every input
    build/vamsc-osdi-host model.osdi --describe
    build/vamsc-osdi-host model.osdi a=0.6 k=0 is=2e-14 'inst.$mfactor=2'

What exists. A shared library that exports exactly the six OSDI 0.4 symbols
(`OSDI_VERSION_MAJOR`, `OSDI_VERSION_MINOR`, `OSDI_NUM_DESCRIPTORS`,
`OSDI_DESCRIPTOR_SIZE`, `OSDI_DESCRIPTORS`, `osdi_log`), one descriptor of 360 bytes per
analog module: the nodes (terminals first), the Jacobian entries of the node form, the
parameters as model and as instance parameters plus `$mfactor`, and the callbacks
(`access`, `setup_model`, `setup_instance`, `eval`, the `load_*` family, given flags,
`write_jacobian_array_*`). The callbacks are C, written once (`runtime/vams_osdi.c`,
linked from `libvamsosdi.a`); they call the generated `setup`, `eval_nodes` and
`eval_nodes_resist`. A parameter outside its declared range is reported at setup.
`eval` runs the resistive slice when the simulator asks for nothing reactive
(`--osdi-calc=all`: always everything).

What was checked. `vamsc-osdi-host` (`tests/host/osdi_host.c`) loads a library with
`dlopen` and drives it in the order a simulator does, using only `runtime/osdi_0_4.h`;
the residuals, charges and Jacobian it loads are compared with the interpreter (12 of
the 21 `check: osdi` tests; the other 9 pin descriptor tables, transcripts and what
setup reports for out-of-range parameters as goldens), and the host checks the rest of
the interface against itself (the transient Jacobian, the SPICE right-hand sides, the
Jacobian against finite differences of the residuals). Struct sizes and offsets are
pinned by `static_assert`s in `unittests/test_backend.cpp`.

What does not exist, plainly:

* **No simulator has loaded one of these libraries.** ngspice is not installed here.
* **There is no official OSDI header in this tree.** `runtime/osdi_0_4.h` was
  transcribed from a research report on the reference compiler, and marks every value
  that report could not confirm as `UNCONFIRMED` (34 such marks). The host is written
  against the same file, so if the transcription is wrong somewhere, the host is wrong
  in the same place. `docs/notes/abi-osdi.md` lists the unconfirmed facts a generated
  library depends on and what breaks if each is wrong.
* No transient or AC analysis was run: no solver was written around a library. The
  pieces such an analysis uses are checked algebraically against the DC stamps.
* Refused (`VA0902`, nothing is written): everything `amirKernelGap` names; a module
  without a node form (a potential contribution, or a `ddt` that is not linear in a
  flow contribution); a module with digital processes; a net without an analog discipline; a parameter that is
  neither real nor integer. `--freeze-params` with `--emit=osdi` is a usage error.
* Not there because the compiled path has no construct for them: `$limit` and the
  limiting functions (the limit right-hand sides are zero), noise, node collapsing,
  `$simparam`, op-vars, `$bound_step`, string parameters, parameter aliases,
  descriptions and units of parameters. Every node has units "V" and residual units
  "A", whatever its discipline.

### RTLIL (`--emit=rtlil`)

    vamsc design.v --emit=rtlil              # RTLIL text on standard output
    vamsc design.v --emit=rtlil -o design.il # ... or in a file

What exists. For a digital-only design, one RTLIL module per source module, in the form
Yosys's own Verilog front end produces before its `proc` pass: wires, cells for
expressions, `connect` for `assign`, one `process` per `always` with a case tree and
`sync` rules, `init` attributes from `initial` blocks, instance cells, a `top`
attribute. Either the whole design is written or nothing is: a module with an analog
block, a net with an analog discipline, several drivers on one signal, or an `initial`
whose values are not constants is refused with `VA0903`, an event list mixing edges
and plain signals with `VA0902`.

What was checked. `tools/rtlil_check.py` is a second reader written from the format's
rules. It checks the structure of every golden in `tests/rtlil/`, evaluates each with a
small RTLIL interpreter, and compares it signal by signal and step by step with the
compiled model (`--emit=exe`) of the same source, on the stimulus in the test and on
random sequences; `check.sh` also runs 60 generated designs through the same
comparison.

What does not exist, plainly:

* **Yosys has never read this text.** It is not installed here. The checker is this
  project's reading of the format; it catches errors in the emitter's own logic, not a
  misunderstanding of RTLIL shared by emitter and checker.
* **The meaning is the compiled model's, not yet IEEE 1364's.** Expressions are
  evaluated on 32-bit signed integers, not with Verilog's sizing rules, so `if (~a)` is
  always taken and `a - b < 0` can be true for one-bit operands; division by zero
  yields 0, not x. `docs/notes/rtlil.md` lists the cases and expects
  `tests/rtlil/arith.v` to differ from Yosys's own `read_verilog` because of it.
* Coverage is the digital front end's: one-bit, two-state signals and `if`/`else`. No
  vectors, `case`, loops, functions, gates, delays, memories, tri-state, module
  parameters or `\src` attributes. `--top` does not select a subset.
* The help text says `<name>.il`; without `-o` the text goes to standard output.

## Machine code (LLVM)

    vamsc model.va --emit=exe -o model      # executable: evaluates the top module (runtime/vams_main.c)
    vamsc a.va b.va --emit=lib -o libm.a    # static library of every analog module of every input
    vamsc model.va --emit=shared            # shared library, libmodel.so
    vamsc model.va --emit=osdi              # OSDI 0.4 library, model.osdi
    vamsc model.va                          # no --emit: check only, nothing is written

AMIR goes straight into LLVM IR in memory, is optimised and turned into object code in
the same process; there is no intermediate text and no C. One codegen unit (a group of
modules, 16 units by default) is one LLVM module in its own `LLVMContext`, and units are
compiled in parallel. The last step is the only one that leaves the process: `ar` for a
static library, the C compiler driver (`cc`, which knows the platform's start-up files
and library paths) for a shared library, an OSDI library or an executable. That is the
same division of labour as rustc and clang. An executable links `libvamsrt.a` and an
OSDI library `libvamsosdi.a`; both are looked for in `$VAMSC_RUNTIME_DIR`, else
`--runtime-dir`, else the directory the compiler was built in. Like every shared object vamsc links on
x86-64 glibc, an OSDI library depends on `libmvec` and `libm`
(`--no-vector-math` drops `libmvec`).

The back end uses LLVM's **C API**. It is the one LLVM interface with a stable ABI, so
the same sources build against LLVM 18 and newer without change: at the first skeleton
the whole test suite was run against LLVM 18.1 and, with nothing but the library path
changed, against LLVM 20.1. Everything added since (the node form, OSDI, fused
tangents) was built and tested against LLVM 18.1 only. A consequence that
mattered here: the machine this was built on has `libLLVM.so` but not the LLVM headers,
and the build still works, because `include/vams/backend/llvm_c.h` declares the 110
functions used when `<llvm-c/Core.h>` is not installed (and includes the real headers
when it is).

What a library contains, per analog module `m` (`runtime/vams_model.h` is the ABI, for C
and C++ callers; `VAMS_ABI_VERSION` is 3):

| Symbol | |
|---|---|
| `m_setup(P, temperature, cache)` | parameter- and temperature-only values, once per instance |
| `m_eval_nodes(V, P, cache, temperature, abstime, RES, CHG, JR, JQ)` | one instance in the node form: a current and a charge per node, a sparse Jacobian |
| `m_eval_nodes_resist(V, P, cache, temperature, abstime, RES, JR)` | the resistive slice of it: what a DC iteration asks for |
| `m_eval_nodes_batch(n, stride, ...)` | `eval_nodes` for n instances as a struct of arrays, one instance per SIMD lane |
| `m_eval(V, P, cache, DDT, temperature, abstime, Q, C, JR, JQ)` | only with `--branch-form` (below): one instance, a value per contribution, dense resistive and reactive Jacobian |
| `m_eval_batch(n, stride, ...)` | only with `--branch-form`: `eval` for n instances, one per SIMD lane |
| `vams_model_m` | descriptor: names, counts, defaults, vector width, parameter types and ranges (`param_info`), the node form's tables, the function pointers |
| `vams_models`, `vams_model_count` | every model in the library |

The node form is the form: the three node kernels exist for every analog module that
has one. The per-contribution kernels `eval` and `eval_batch` (the *branch form*) are
generated only with `--branch-form` (about twice the code to compile), which the
`check: backend` tests use to compare per-contribution values with the interpreter, and
for a module that has no node form yet, so that it has kernels at all; that exception
goes away with branch-current unknowns. A null pointer means the kernel was not
generated; for the node kernels `node_form_missing` holds the reason. An OSDI library
contains `setup`, `eval_nodes` and `eval_nodes_resist` only, and hides every symbol but
OSDI's own six.

### The node form (ABI 3)

The branch form, `eval`, returns one value per *contribution*, dense `JR`/`JQ` tables of
`num_contribs x num_nets`, takes the time derivative of every `ddt` in (`DDT`) and gives
the quantity under it out (`Q`). A simulator needs something else: per *node*, and
sparse. That is the node form: what every library has by default, and what the OSDI
library is built on.

* A node is a net. The first `num_terminals` nets are the ports, in port-list order
  (`node_flags[i] & VAMS_NODE_TERMINAL`).
* `RES[node]`: the current that flows out of the node into the device. `I(p, n) <+ i`
  adds `+i` to `RES[p]` and `-i` to `RES[n]`; ground has no row.
* `CHG[node]`: the charge behind the node's `ddt` terms, same signs. The simulator
  differentiates: the current out of node k is `RES[k] + d/dt CHG[k]`. No `DDT` goes in.
* `jac_entries[k] = {row, col, flags}`: the `(row, col)` pairs that can be non-zero,
  sorted by row, then column, each listed once. `JR[k] = d RES[row] / d V[col]`,
  `JQ[k] = d CHG[row] / d V[col]`. `JR[k]` is written only when the entry has
  `VAMS_JAC_RESIST`, `JQ[k]` only when it has `VAMS_JAC_REACT`; the other elements are
  never touched.
* Each part carries its binding time: `VAMS_JAC_RESIST_TIME(flags)` and
  `VAMS_JAC_REACT_TIME(flags)` are `VAMS_TIME_CONST`, `_PARAM`, `_TEMP` or `_BIAS`. A
  part that is not `_BIAS` has the same value at every operating point.
  `node_form_flags` says when that holds for all of them (`VAMS_NODES_CONST_RESIST`,
  `_REACT`): the device is a linear conductance or capacitance matrix.
* `eval_nodes_resist` evaluates only the instructions that `RES` and `JR` depend on (a
  reachability pass from those roots; `ddt` reads as zero).
* `param_info[i]`: `VAMS_PARAM_INTEGER`, and the declared range (`lo`, `hi`, inclusive
  bits). `P` still holds every parameter as a double.

The node kernels are the same instruction stream as `eval`, emitted by the same
`KernelFn`, with three differences: `ddt` reads as zero; a flow contribution is added
to the rows of its two nets with opposite signs; a Jacobian instruction is added to the
entries `(pos, col)` and `(neg, col)`. The charge of a contribution is found by walking
its value, `value = R + d/dt(Q)`:

| Value | Its charge Q |
|---|---|
| `ddt(x)`, x free of `ddt` | `x` |
| `u + v`, `u - v`, `-u` | the same combination of the charges |
| `u * k`, `k * u`, `u / k` with k not depending on the bias | `Q(u) * k`, `Q(u) / k` (the factor moves under the derivative) |
| `c ? u : v` with c free of `ddt` (what if-conversion makes of a conditional contribution) | `c ? Q(u) : Q(v)`: the charge of the branch taken |
| anything else that reads a `ddt`-dependent value | none: not linear |

**What has no node form.** `planNodeForm` classifies every value as free of `ddt`,
linear in it, or not, and refuses a module when a flow contribution's value is not
linear (`ddt(q) * V(a)`, `tanh(ddt(q))`, `ddt(ddt(q))`, `ddt(q) / V(a)`: the operator
needs an unknown and a row of its own) or when it has a potential contribution
(`V(a, b) <+ ...`: that needs a branch-current unknown). Refused means: `eval_nodes` is
null, `node_form_missing` holds the reason, `--dump=kernel` prints
`node form: none (...)`, and `./model --nodes` exits with status 4. `eval` and
`eval_batch` are generated for such a module without `--branch-form`, so
`--emit=exe|lib|shared` still work for it (`./model` then evaluates the branch form);
`--emit=osdi` reports `VA0902` and writes nothing. Nothing is approximated.

Known cost: setup-time Jacobian entries are flagged as such but still stored by
`eval_nodes` at every call (a load from the cache and a store each); the fused
`eval_nodes` is the only kernel with charges (there is no reactive-only one).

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
of eval; *first skeleton*, and the digital emitter has not changed since): the
single-instance kernel takes 32 to 36 ns per cycle; the batch kernel 17,
10 and 6 ns per instance per cycle with 4, 8 and 16 instances per vector. For
calibration: the batch numbers scale with the vector width as they should, and the
single-instance number is slower than Verilator would be on this design, because the
branch-free form evaluates clocked processes under a mask even when no clock edge
occurred and reads and writes every signal through memory. See the limits.

An executable adds `vams_top` and a `main`. For a digital top module it steps the model:
`./model en=1 : clk=1 : clk=0 : clk=1` sets the signals of each `:`-separated step, calls
eval and prints every signal; with `--batch N` it drives N instances with varied inputs
through the batch kernel and checks each against the single-instance kernel. For an
analog top module it evaluates the module at a point: `./model a=0.6 c=0` prints the
node form (the current and the charge into every node, every Jacobian entry with when
it is first known), checks `eval_nodes_resist` against `eval_nodes` and that no element
outside the pattern was written; `--batch N` runs N instances through
`eval_nodes_batch` and checks each against `eval_nodes`; `--bench N` times both;
`--list` lists the models; `--nodes` insists on the node form (status 4 for a model
without one, which is otherwise evaluated in the branch form). In a program built with
`--branch-form`, `--branch` does all of this with `eval` and `eval_batch` and prints the
same text as `vamsc --eval`; `--ddt X` sets every `ddt` state derivative (default 0,
DC). `tests/backend/node_form_run.run.golden` shows what a default build prints.

Looking at what was generated: `--dump=kernel` (the if-converted AMIR with binding
times and packs, then the node form: its entries and when each is first known, or why
there is none), `--dump=llvm` (the IR as built), `--dump=llvm-opt` (after LLVM's
pipeline). For an RC ladder (`tests/backend/node_form_ladder.va`) the node form reads:

    node form: 10 Jacobian entries (10 resistive, none depends on the bias, 2 reactive, none depends on the bias)
      current into: a b n1 n2
      charge into: n1 n2
      (a, a)  resist:param
      (a, n1)  resist:param
      ...
      (n1, n1)  resist:param  react:param

## Compiler features and where they live

| Feature | How to use it | Where |
|---|---|---|
| Incremental compilation | `--watch`; `IncrementalSession` as a library | `query/query_engine.h`, `src/driver/session.cpp` |
| Parallel compilation | `-j N` (several inputs: one thread per unit; one input: sema, lowering, passes and code generation run per module) | `base/thread_pool.h`, `runPipeline` |
| SIMD in the compiler | automatic, chosen at start-up from the CPU; `--simd=scalar\|sse2\|avx2\|avx512` | `base/simd.h`, `simd/kernels.h`, `src/simd/` |
| Reference interpreter and testbench runner | `--run` executes the file's `//!` testbench and prints the transcript; `--param name=value` overrides a parameter of the top module (a plain number) | `ir/amir_machine.h`, `src/ir/amir_eval.cpp`, `src/run/` |
| System tasks and display formatting | `$display`, `$strobe`, `$write`, `$monitor`, `$debug`, `$fatal`, `$error`, `$warning`, `$info`, `$finish`, `$stop` in analog blocks (interpreter only) | `defs/systasks.def`, `taskEnable` in sema, `src/sim/format.cpp` |
| Machine code | `--emit=exe\|lib\|shared\|osdi`, `-O0..3`, `--target-cpu`, `--codegen-units` | `src/backend/llvm_codegen.cpp`, `llvm_unit.h`, `link.cpp` |
| Node form (residual per node, sparse Jacobian): the default | `<module>_eval_nodes`, `_eval_nodes_resist`, `_eval_nodes_batch`; what `./model` evaluates | `planNodeForm` in `src/ir/codegen_prep.cpp`, `KernelFn::emitNodeForm` |
| Branch form (value per contribution, dense Jacobian): opt-in | `--branch-form` adds `<module>_eval`, `_eval_batch` (about twice the code to compile); `./model --branch` | `compileModels`, `CodegenOptions::branchForm` |
| OSDI 0.4 library | `--emit=osdi`; `--osdi-calc=flags\|all` (whether `eval` looks at the simulator's `CALC_*` flags); `build/vamsc-osdi-host` | `src/backend/osdi.cpp`, `runtime/vams_osdi.c`, `runtime/osdi_0_4.h` |
| Yosys RTLIL text | `--emit=rtlil` (standard output, or `-o`) for a digital-only design | `src/backend/rtlil.cpp`; `tools/rtlil_check.py` |
| Compiled digital simulation | any module with `assign`/`always`/`initial`: `<module>_dinit`, `_deval`, `_deval_batch` in the same library | `DigitalFn`, `makeDigitalLayout` |
| SIMD batch kernels | `<module>_eval_batch`; `--vector-width=2\|4\|8`, `--no-vector-math` | `KernelFn` with `Kernel::Batch` |
| Vector packing inside one instance | `--pack=profitable\|all\|off`; `--dump=kernel` shows the packs | `planPacks` in `src/ir/codegen_prep.cpp` |
| Compile-time / setup-time / run-time split | automatic; `--freeze-params` makes parameters compile-time; `--fast-math` adds reciprocals | `bindingTimes`, `freezeParams`, `reciprocalDivisors` |
| Exact simplification; fused derivative arithmetic | automatic; `--fast-math` gives up both guarantees for the kernels | `AmirBuilder::simplified`, `AmirBuilder::facts`, `ir::kTangent`, `Unit::fp` |
| Short-circuit `?:`, `&&`, `\|\|` | automatic in analog code: only the selected operand is evaluated | `Lowering::diamond` in `src/lower/lower_amir.cpp` |
| Conformance measurement | `python3 tools/conformance/run.py --vamsc build/vamsc --suite <checkout>` | `tools/conformance/`, `docs/conformance/` |
| Diagnostics: human, coloured | default; `--color=auto\|always\|never`, honours `NO_COLOR` | `src/diag/render.cpp` |
| Diagnostics: JSON, short | `--error-format=json\|short` | same |
| Multi-span labels, notes, help, fix-its | automatic | `diag/diagnostic.h` |
| Macro-expansion back-trace | automatic, any nesting depth | expansion locations in `SourceManager` |
| Include chain, instantiation trace | automatic | `render.cpp`, `src/sema/elaborate.cpp` |
| "Did you mean" suggestions | automatic | sema, preprocessor, elaboration |
| Long explanations | `--explain VA0310` | `docs/diag/`, embedded at build time |
| Warning control | `-Wno-<group>`, `-Werror`, `-Werror=<group>`, `-w`, `--error-limit=N` | `DiagOptions` |
| Error recovery | automatic: one run reports all errors | lexer, `src/parser/parser_impl.h` (`syncStatement`, `parser_sets`), poisoning in sema |
| Macros | `` `define `` (object- and function-like), `-D` | `src/pp/preprocessor.cpp` |
| Compile-time evaluation | parameters, ranges, nature attributes, instance overrides | `src/sema/const_eval.cpp` |
| Hierarchy elaboration | `--dump=elab`, `--top=<module>` | `src/sema/elaborate.cpp` |
| Automatic differentiation | default pass; `--eval=…` shows its Jacobian (complete only for what the kernels compile, see [Limits](#limits-and-roadmap)); the interpreter differentiates on its own | `src/ir/autodiff.cpp`; `AmirMachine::Impl::run` |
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

`./check.sh` runs all of it: 141 unit tests, 215 data-driven tests across 15 suites,
the RTLIL checker over `tests/rtlil/` and 60 generated designs, a fuzz smoke run, and
the benchmark. `tests/README.md` describes every suite, how to write each kind of test,
`--bless`, and the checklist for a compiler change. The conformance suite is measured
separately ([next section](#conformance-suite)): it needs a checkout of the suite.

The 215 data-driven tests (153 files; a revision counts as a test) by how they are
checked: 74 golden, 35 UI, 24 FileCheck, 14 numeric, 34 `backend`, 21 `osdi`, 7 `run`,
6 incremental scripts.

**What was run on this tree** (the CMake Release build with GCC 13.3 against LLVM 18.1,
on the machine described under Performance; main at `52f855c`, the node form as the
default):

* 141 unit tests and 215 data-driven tests pass, none skipped;
* `tools/rtlil_check.py`: 11 RTLIL files well formed, 5 refusals wrote no RTLIL, 11
  designs co-simulated with the compiled model over 99 stimulus sequences (the
  hierarchical one against a flat reference), and 60 random designs equal to the
  compiled model over 120 sequences;
* the fuzz smoke run of `check.sh`: 152 seeds in 3 languages and 3,000 mutated inputs
  without a crash, an invalid tree, an IR verification failure, a code-generation
  failure or a difference between the SIMD and the scalar lexer;
* the conformance runner reproduces `docs/conformance/baseline.tsv` byte for byte, and
  its self-test passes (49 cases).

**What was not run on this tree.** The first skeleton (82 unit tests, 109 data-driven
tests) passed with GCC 13 and with Clang 18, against LLVM 18.1 and LLVM 20.1, under
AddressSanitizer + UndefinedBehaviorSanitizer with leak detection on, and in the
CMake-free `./build.sh` build; 60,000 mutated inputs went through the fuzzer. Of the
branches that landed since, the notes record this much and no more: `abi-osdi` ran
`./build.sh` and a sanitizer build before its merge with main and not after;
`analog-opts` ran neither, and checked that a Clang-built `vamsc` prints byte-identical
`--dump=amir` and `--dump=kernel` for the analog test sources; nothing was built
against LLVM 20 again. So for the tree as it is now, Clang, LLVM 20, the sanitizers,
`./build.sh` and a long fuzzer run are all open. `./check.sh --sanitize` is the first
thing to run on a quiet machine: the notes record no sanitizer run that covered the
rewritten parser, the reference interpreter or the RTLIL emitter.

How the parts are tested:

* the back end is tested by running what it produces: 34 combinations of analog model,
  operating point and code-generation option are built into executables with
  `--branch-form`, and both forms, scalar and batch (the node kernels where the model
  has a node form), are compared with the IR interpreter; one default build (node form
  only) is pinned as a golden (`node_form_run.va`); 6 digital designs are built,
  stepped and compared with hand-checked traces, each also through the batch kernel
  with 37 varied instances; shared libraries (analog, and mixed-signal with a purely digital module
  beside it) are loaded with `dlopen` and called through the ABI;
* OSDI libraries are loaded by the test host and compared with the interpreter (see
  [Outputs](#osdi-library---emitosdi)). The checks were themselves checked once: with
  the sign of the charge flipped in the emitter, the node-form and OSDI tests failed,
  and so did the host's own finite-difference check (`docs/notes/abi-osdi.md`);
* the reference interpreter is the oracle for all of the above, so it has its own
  checks: its Jacobian against finite differences and against the autodiff pass
  (`unittests/test_machine.cpp`), 13 transcripts in `tests/run/` whose values were
  checked by hand, and the conformance suite;
* the simplifier is checked for exactness on 3,000 random programs, with and without
  it, at infinities, NaN and both zeros (`unittests/test_ir.cpp`);
* the display formatter and the four-state vectors have unit tests against the tables
  of the standards (`test_format.cpp`; `test_logic.cpp`, IEEE 1364-2005 clause 5);
* every SIMD kernel variant this machine can run (scalar, SSE2, AVX2, AVX-512) is
  compared with the scalar reference for every input length from 0 to 300 at several
  alignments, and the lexer produces identical tokens under each;
* testing with Clang at the first skeleton exposed that instruction numbering in the
  autodiff pass depended on the C++ compiler's argument evaluation order (same values,
  different ids). It is one builder call per statement since, and the rule is kept in
  the new derivative code;
* the coverage-guided libFuzzer target (`-DVAMS_FUZZ=ON`) compiles but was not linked or
  run here: the machine it was built on has no libFuzzer runtime installed;
* `tests/diff/run_external.sh` (comparison with OpenVAF) was not run: OpenVAF was not
  installed. It skips when the tool is missing;
* nothing independent checked the digital kernels or the RTLIL: neither Verilator, nor
  Icarus Verilog, nor Yosys is installed here. The expected traces in
  `tests/backend/digital_*.v` were verified by hand, and the RTLIL is compared with
  those same kernels;
* AVX-512 kernels were only exercised in the GCC build (see above), and nothing was run
  on a non-x86 machine: the single-variant path, NEON and the scalar-per-lane math
  fallback compile-by-design but are untested here.

## Conformance suite

Where vamsc stands on the VAMS Conformance Suite, the yardstick for Verilog (IEEE
1364-2005), Verilog-A and Verilog-AMS (LRM 2023). `docs/conformance/README.md` has the
whole picture: how the suite states what it expects, how the runner judges, the score
by chapter, and the gap list (which missing feature blocks how many fixtures).

    SUITE=/path/to/vams-conformance-suite
    python3 tools/conformance/run.py --vamsc build/vamsc --suite $SUITE --tsv out.tsv \
            --compare docs/conformance/baseline.tsv     # exit 1 on a regression
    python3 tools/conformance/run.py --vamsc build/vamsc --suite $SUITE --filter ch04_expressions

A whole run took 66 s wall-clock (27 s user) on the 2 shared cores this was written on,
under the load of other builds. It uses only the Python standard library, reads the
suite and writes nothing into it. Compare runs by fixture name (`--compare`), never
by count. To move the baseline after a compiler change, review the `--compare` output,
then write `docs/conformance/baseline.tsv` with `--tsv` and regenerate the report with
`tools/conformance/report.py` (the exact lines are in `docs/conformance/README.md`).

**The score** (suite revision `c7be64c`, vamsc at `937279b`; `tests/` only, without the
external manifests; reproduced for this README at `52f855c`, where `--compare` against
the baseline reported 0 improved, 0 regressed and the TSV was byte-identical):

| Language | Fixtures | Pass | Accepted, not verified | Rejected, not verified | Fail | Not an input vamsc takes |
|---|---:|---:|---:|---:|---:|---:|
| Verilog-A | 2,065 | **565** | 40 | 551 | 909 | 0 |
| Verilog | 1,274 | **0** | 1 | 435 | 796 | 42 |
| Verilog-AMS | 739 | **43** | 7 | 183 | 428 | 78 |
| SPICE decks | 1,110 | **0** | 0 | 0 | 0 | 1,110 |

No fixture crashes vamsc, hangs it or produces an internal error. `Pass` is the only
column that is a pass. The runner is stricter than the suite's own harness in one
respect: a rejection test passes only if vamsc refuses it *and* accepts the legal twin
the fixture names, with a diagnostic that is not "not implemented"; a refusal that
cannot be tied to the rule is "rejected, not verified".

What the score does and does not say:

* **It is measured on the reference interpreter, not on compiled code.** A legal
  fixture passes when `vamsc --run` executes its testbench and the transcript meets
  what the fixture states (its `ok=` lines, its expected text, its exit status). No
  executable, library or OSDI device is run by the judge. Of the 608 passes, 524 are
  such run fixtures and 84 are rejection tests.
* **The compiled back end can compile none of the 524.** The runner also tries
  `--emit=lib` on every fixture that compiles and records the outcome in the `detail`
  column of `baseline.tsv`: 519 are refused by `amirKernelGap` (314 for a system task,
  which is how a fixture reports its result; 134 for a function or operator; 48 for a
  retained variable; 23 for branch flows), and the other 5 have no contribution to
  generate code for. Measured on compiled code, no legal fixture would pass today, and
  none will until the kernels can print: system tasks in generated code are the first
  thing a compiled score needs.
* **Verilog (digital) conformance is 0, and stays 0 until a digital simulator lands.**
  745 of the 786 legal Verilog fixtures are judged against the `$display` output of an
  event-driven simulation with time; `vamsc --run` ends with status 77 for a Verilog
  design. The compiled digital path (two-state, one-bit signals, 32-bit arithmetic, no
  time) is not what these fixtures test, and it has no system tasks either.
* **VPI is not implemented.** The 120 VPI applications and the designs they drive are
  counted as "not an input vamsc takes", and so are the SPICE decks, which are for a
  simulator.
* **The interpreter is wrong on some fixtures it runs.** 47 legal fixtures (46
  Verilog-A, 1 Verilog-AMS) compile and run but do not meet what the fixture states;
  in 39 of them at least one self-check prints `ok=0`, that is, the reference
  interpreter computes a value the suite says is wrong. They are in `baseline.tsv` with
  verdict `fail`, `got` = `accepted` and `expected` = `run`. An oracle with known
  wrong answers is still the oracle the back end is compared with; fix these first.
* 121 illegal fixtures are accepted (Verilog-A 97, Verilog 11, Verilog-AMS 13): rules
  vamsc does not check yet. (The generated report in `docs/conformance/README.md`
  prints 143, 11 and 14 under "Illegal input accepted": its count also takes in the 47
  legal fixtures of the previous point.)
* The other failures are fixtures that must compile and are refused: Verilog-A 766,
  Verilog 785, Verilog-AMS 414. The gap list groups them by the missing feature; the
  largest groups are constructs that are parsed but have no meaning yet (`VA0902`),
  functions and operators vamsc does not know, `string` variables, user-defined
  functions, `connectmodule` / `connectrules`, and `paramset`.
* The runner lacks some testbench directives (`noise`, `acdyn`, `limit`, ...); a
  fixture that uses one is "accepted, not verified", never a pass. The suite's external
  manifests (2,771 more rows) were not run: their sources are not in the checkout.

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
| Fixed 16-byte IR instruction, side table for locations, variadic operands in an extra array | **As recommended**, except that there is no extra array: three operand slots, and an argument list of any length is a chain of `arg` instructions (`calln`, `callop`, `systask`). Built-ins of class `Math`, the ones the kernels compile, are limited to two arguments (checked at compile time). |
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
| Test tree `lexer preproc parser sema consteval hir amir dmir autodiff incremental driver diff fuzz bench` + `unittests` | **As recommended**, plus `backend`, `run`, `rtlil` and `host`. |
| One runner with `//@` directives, revisions, path normalisation, `--bless`; precise and exhaustive `//~` annotations; FileCheck-style IR checks; verifier after every pass | **As recommended.** |
| Differential tests against OpenVAF and Gnucap | **Partly.** In-tree: executables built by the LLVM back end (scalar, batch and node kernels) and OSDI libraries vs the interpreter; RTLIL vs the compiled digital model. External: the VAMS Conformance Suite, on the interpreter; an accept/reject comparison with OpenVAF, which was never run (not installed). |
| libFuzzer targets for lexer, preprocessor, parser, full front end | **As recommended**: `vamsc-fuzz-lex`, `-pp`, `-parse`, `-full` from one source file, plus `vamsc-fuzz`, where the input picks the stage. |
| Benchmarks on generated sources, per stage, lines/s and memory, CI gate | **As recommended.** Memory is reported as peak RSS for the run plus the size of each stage's tables, not as RSS per stage. |
| Unit tests with GoogleTest/doctest | **Differs.** A one-header harness (`unittests/ut.h`), so nothing has to be fetched. |
| Test reduction with cvise | **As recommended** (`tools/reduce/interesting.sh`). |
| C++17 with stand-ins for C++20 features | **Superseded:** C++23, at your request. |

Not built, as the report advised leaving for later: on-disk incremental cache, in-place
binary patching, MLIR export. The LLVM back end, which the report also deferred, is
built, and so is an OSDI 0.4 library output (`--emit=osdi`), which no simulator has
loaded yet. Also not built: a language server (the session is its core).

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

Stated first, because everything else is read in their light:

* **No external tool has checked any output.** ngspice never loaded an OSDI library,
  Yosys never read the RTLIL, and no Verilog simulator checked the digital kernels:
  none of them is installed where vamsc is developed. See
  [Outputs](#outputs-what-exists-today-and-what-does-not) for what stands in for each.
* **The compiled back end refuses modules that use interpreter-only AMIR ops**
  (`amirKernelGap`): system tasks, analog operators other than `ddt`, events, the math
  functions of class `MathN`, system functions other than `$temperature`, `$vt` and
  `$abstime`, branch flows that are read, variables that keep their value between
  points. That is almost every model that reports anything.
* **The conformance score is the interpreter's.** No fixture is run as compiled code,
  and none of the passing ones could be ([Conformance suite](#conformance-suite)).
* **Verilog (digital) conformance is 0** until a digital simulator lands: there is no
  event queue, no time, no `$display` in digital code. `include/vams/base/logic.h` has
  the four-state vectors such a simulator needs, with unit tests, and nothing uses it yet.
* **The compiled digital path is two-state with 32-bit arithmetic** on one-bit signals;
  it does not follow Verilog's expression sizing, and neither does the RTLIL made from
  the same IR.
* **VPI is not implemented.**

Language. Each of these is rejected with a diagnostic, not miscompiled. The measured
list, with the number of conformance fixtures behind each, is the gap list in
`docs/conformance/README.md`.

* Parsed, but without a meaning yet (`VA0902` from semantic analysis, at the
  construct): ranges and vectors on `wire`/`reg`, port declarations in the module header
  (`module m(input clk, ...)`), `generate`/`genvar`, `for`/`while`/`repeat`/`case`,
  functions and tasks in Verilog, `defparam`, named port connections, concatenations
  and selects, shifts, case equality and reduction operators, delays and the other
  timing controls, named events, gates, UDPs, specify blocks, configurations.
* Not parsed yet (`VA0201`, `VA0203` or `VA0208`): `paramset`,
  `connectmodule`/`connectrules` and the automatic insertion of connect modules,
  `ground`, `analog function`, `string` variables, ranges on nets declared with a
  discipline (`electrical [0:3] bus`), array parameters and assignment patterns
  (`'{...}`), `aliasparam`, derived natures, `exclude` ranges, indirect contributions,
  analog `initial` blocks, system parameters on instances (`.$mfactor(...)`).
* Preprocessor: `` `timescale `` is skipped with a warning; token pasting in macros,
  `` `pragma ``, `` `unconnected_drive ``, `` `__LINE__ `` and `` `__FILE__ `` are errors.
* Standard headers: `stdlib/disciplines.vams` has `electrical` and `thermal` only, and
  `stdlib/constants.vams` six constants.
* Digital processes: no parameters or variables, no system tasks, no real values
  (`VA0902` from the digital lowering), no X or Z.
* Accepted, with a simplified meaning in the interpreter: the noise sources and
  `ac_stim` are zero (there is no small-signal analysis); `$limit` returns the access
  it is given; `absdelta` never fires; `$mfactor`, `$hflip`, `$vflip` are 1 and
  `$xposition`, `$yposition`, `$angle` are 0; `limexp` is `exp`; the derivative of a
  `ddx` is taken as constant.

Compiler:

* `--eval` prints the Jacobian of the autodiff pass, and that pass emits no derivative
  through an interpreter-only op. For a module that uses one, the values `--eval` prints
  are right and its Jacobian can be silently incomplete: `I(a,b) <+ sinh(V(a,b)) +
  2 * V(a,b)` prints `d/dV(a) = 2`. `--run` prints the interpreter's own Jacobian,
  which is right. (`check: numeric` tests would catch it; none uses such an op.)
* `--passes=...,if-convert` on a module with interpreter-only content crashes:
  `runIfConvert` builds its module by hand and drops the strings, flows and memory
  variables of the header. The back end never runs if-conversion on such a module (it
  refuses it first), so only an explicit `--passes` reaches this.
* The reference interpreter gives a wrong answer on 39 conformance fixtures that it
  runs (a self-check prints `ok=0`), among them real-to-integer conversion, which rounds
  but does not saturate. See [Conformance suite](#conformance-suite).
* The reference runner is an oracle, not a simulator: dense linear algebra, a fixed
  time grid with backward Euler and no error control, one module, no hierarchy.
* Digital code generation covers what the front end covers, which is little: one-bit,
  two-state signals (no vectors, no X or Z), no delays or time, no loops. What is there
  is compiled properly, but it is far from a Verilator replacement.
* Hierarchy is not flattened. Every module is compiled as its own model; a module's
  eval does not evaluate the instances inside it, and nothing connects their ports.
  Verilator inlines the hierarchy first; here that is the next step for digital, and
  the elaborated instance tree it needs already exists. The runner refuses a hierarchy
  too.
* The analog and the digital part of a module do not see each other: an analog event
  (`cross`, `above`) cannot trigger a digital process, and there is no digital value in
  an analog expression. They share a descriptor and a library, and a simulator calls
  them in turn.
* Digital eval is branch-free, so clocked processes are evaluated under a mask even on
  calls where no clock edge occurred, and every signal access goes through the state
  array. Skipping untriggered processes with a real branch in the single-instance
  kernel, and keeping signals in registers across a pass, are the obvious next gains.
* A sensitivity list without edges is treated as combinational (as synthesis does), and
  a `<=` in a combinational process takes effect when that process ends.
* The ABI (`runtime/vams_model.h`, version 3) is this project's own. Beside the
  per-contribution form it has the node form with the Jacobian's sparsity pattern; it
  has no given flags, no `$mfactor`, no simulator state and no optional entry points
  (limiting, noise, AC, op-vars) outside what the OSDI layer adds.
* No node form, hence no OSDI device, for a potential contribution and for a `ddt` that
  is not linear in a flow contribution; such a module gets only the branch form, which
  no simulator interface consumes. These are the next two steps for the node form: a
  branch-current unknown, and an unknown per operator. The node kernels measured about
  10 % slower than the branch ones on one diode model (see
  [Vector code](#vector-code-in-what-the-compiler-generates)); larger models were not
  measured.
* The OSDI callbacks are table-driven C loops, not per-device generated code, and
  setup-time Jacobian entries are stored again at every `eval`. `JACOBIAN_ENTRY_*_CONST`
  is not set although the information exists, because its value is unconfirmed.
* Generated kernels are branch-free: if-conversion computes both sides of every `if`
  and selects, and of every `?:`, `&&` and `||` (the short-circuit form exists in the IR
  and in the interpreter; the kernels compute the unselected operand and discard it).
  That is what lets one instance per SIMD lane work, and it is wasted work for a model
  that switches between large alternatives on a parameter (unless `--freeze-params`
  folds the choice away). Keeping such regions as branches in the scalar kernel is
  future work.
* An executable evaluates one top module at one operating point (or times it); there is
  no simulator. `--freeze-params` freezes the declared defaults; specialising per
  instance by its parameter overrides is future work (the elaborator already keys
  instances by parameter environment).
* The vector math library is glibc's libmvec on x86-64. Elsewhere, and with
  `--no-vector-math`, math functions in vector code are called once per lane. Only the
  host can be targeted (no cross-compilation).
* The packer's cost model is a per-op constant, a count of moves and the assumption
  that every lane is extracted again. It does not pack comparisons or `select`, so a
  guarded slope does not pack with its power, and it plans level by level without
  knowing a pack's real users.
* What is still not exact: a folded math function uses the host's libm and `eval_batch`
  uses libmvec, which can differ in the last bit; `--fast-math` puts every fast-math
  flag on every LLVM instruction, and under it the guards on derivative slopes are not
  guaranteed; a constant domain error (`ln(-1.0)`) folds silently to NaN instead of
  being diagnosed; `abs` has slope +1 at 0.
* AMIR control flow is structured and acyclic: phis have two inputs and blocks have at
  most two predecessors. Loops need n-ary phis and a second pass over back edges in
  `rebuildAmir`, the interpreter, if-conversion and the LLVM emitter.
* Two structures are quadratic in the wrong shape of model: the tangent table of the
  autodiff pass is dense (unknowns x instructions), and `ir::dominators` keeps one bit
  set per block per block (it runs under `--verify-each` and in if-conversion).
* Nesting and operator chains are limited to 1000 levels (`VA0206`), which bounds every
  recursive walk over the tree; a sum of more than 1000 terms has to be split.
* Token extents of calls stop at the last argument, so an underline can miss the `)`.
* Incremental sessions keep superseded source text and expansion records alive
  (`SourceManager`); a long-running server needs to release them. A missing include file
  that appears later is not noticed until some other input changes. `--watch` checks
  only: it does not run `--emit` or `--run`.
* Lexing, preprocessing and parsing of one file are sequential; files are parallel.
* Loose ends in the tree that the documentation cannot fix: `--help` points to
  `docs/notes/lang-analog.md`, which does not exist; `--help` says RTLIL goes to `<name>.il` (it goes to standard output without
  `-o`); `include/vams/base/logic.h` and `include/vams/defs/operators.def` name a file
  `src/run/digital_elab_expr.cpp` that does not exist yet; the comment at the top of
  `runtime/vams_model.h` still presents `eval` as the per-iteration entry point and does
  not say that `eval` and `eval_batch` are null without `--branch-form` for a module
  that has a node form.

Suggested order of work. The first three make what exists trustworthy; the rest grow it.

1. Run what could not be run: `./check.sh --sanitize`, Clang, LLVM 20, `./build.sh`; and
   on a machine that has them, Yosys over `tests/rtlil/*.out.golden` and ngspice with a
   `.osdi` (after comparing `runtime/osdi_0_4.h` with the real header).
2. Fix the interpreter where the suite says it is wrong (the 39 `ok=0` fixtures), and
   make `--eval` refuse or differentiate interpreter-only ops.
3. Let the kernels take the interpreter-only ops over, system tasks first, so that an
   executable can print a transcript and the conformance score can be measured on
   compiled code; then potential contributions (branch-current unknowns) in the kernels
   and the node form.
4. The digital simulator on `base/logic.h` (four-state, events, time, `$display`), which
   is what moves the Verilog score off 0; widths in sema and DMIR.
5. The largest groups of the gap list: the parsed-but-meaningless constructs (loops,
   `case`, functions, vectors, `generate`), `string` variables, `paramset`, connect
   modules.
6. Item-relative positions → on-disk query cache → LSP.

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
