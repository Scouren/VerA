# vamsc: a compiler for Verilog, Verilog-A and Verilog-AMS

`vamsc` compiles Verilog (IEEE 1364-2005), Verilog-A and Verilog-AMS (LRM 2023) with one
driver, one front end and one LLVM back end. It started as a skeleton (every stage wired
to the next, a small language); the goal set since is full conformance to all three
languages and four outputs: an executable, two libraries (OSDI 0.4, and a device-contract
library modelled on the reference compiler VerA), and RTLIL for Yosys (digital only).
This file is the map: what each stage does, and for every kind of change which files to
touch ([**Where to change what**](#where-to-change-what)). `docs/notes/` holds the
detailed record of each branch that built a part, with its measurements and what it did
not verify; this file links to it and does not repeat it.

Two things run a design, and they print the same:

* **`vamsc --run`, the reference.** An analog or mixed design runs on the reference
  interpreter of the analog IR (`AmirMachine`) under the reference runner of `vamssim`;
  a Verilog design runs on the digital reference simulator (event-driven, four-state).
  The [conformance score](#conformance-suite) is measured on it.
* **Compiled code.** `--emit=exe` builds a native program that runs the same testbench
  through the same runner (analog), or the same simulation kernel with the process bodies
  compiled (digital), and prints the same transcript. `./check.sh` compares the two on
  every testbench in `tests/`, and the conformance runner can compare them on the whole
  suite (`--compare-via`). The two libraries are checked the same way, through a program
  that drives its testbench through a library (`./model --device=lib:|osdi:`), within the
  rules each interface sets ([Outputs](#outputs-what-each-does-and-does-not-do)).

What makes "the same" hold by construction rather than by testing alone: the run-time
semantics that are not arithmetic (analog operators, events, system tasks, files, random
numbers, the testbench runner) exist once, in `vamssim`, and the digital simulation kernel
exists once, in `src/dig/`; the interpreter, the simulator and generated code all call
them ([one implementation](#one-implementation-of-the-run-time)).

Written in C++23, built with GCC 13.3 (Clang 18 checked on a snapshot, see
[Build](#build)). Dependencies: the C++ compiler, the LLVM shared library (developed with
23.1, any version from 18 on works; headers optional, see [Machine code](#machine-code-llvm)), a C compiler driver
(`cc`) to link what it produces and to build VPI applications, CMake (Ninja and lld are
used when installed). Python 3 (standard library only) runs `tools/rtlil_check.py` and
the conformance runner in `tools/conformance/`.

Contents:
[Quick start](#quick-start) ·
[Three languages](#one-driver-three-languages) ·
[Pipeline](#pipeline) ·
[Design rules](#design-rules) ·
[**Where to change what**](#where-to-change-what) ·
[**Outputs**](#outputs-what-each-does-and-does-not-do) ·
[Machine code](#machine-code-llvm) ·
[VPI](#vpi) ·
[Protected envelopes](#protected-envelopes) ·
[**Performance**](#performance) ·
[Compiler features](#compiler-features-and-where-they-live) ·
[Build](#build) ·
[Tests](#tests) ·
[**Conformance suite**](#conformance-suite) ·
[Conformance with the research report](#conformance-with-the-research-report) ·
[C++23](#c23) ·
[Limits and roadmap](#limits-and-roadmap)

## Quick start

    ./check.sh --dev                        # -O1 build in build-dev/ + every check; run after every change
    ./check.sh                              # the Release build in build/, the same checks
    build/vamsc model.va                    # check only (language from the extension)
    build/vamsc model.va --run              # run the `//!` testbench of the file, print the transcript
    build/vamsc model.va --run --param r=2000   # ... with a parameter of the top module overridden
    build/vamsc design.v --run +seed=3      # a Verilog design on the digital reference simulator
    build/vamsc model.va --emit=exe -o model && ./model     # the same transcript from machine code
    build/vamsc model.va --emit=shared --testbench-device -o libmodel.so
    ./model --device=lib:./libmodel.so      # the program's testbench through the contract library
    build/vamsc model.va --emit=osdi --testbench-device -o model.osdi
    ./model --device=osdi:./model.osdi      # ... through the OSDI 0.4 library
    build/vamsc-contract-host ./libmodel.so describe        # a C host of the device contract
    build/vamsc-osdi-host model.osdi --describe             # a C host of OSDI
    build/vamsc design.v --emit=rtlil -o design.il          # Yosys RTLIL (a small digital subset)
    cc -shared -fPIC -I include/vams/vpi app.c -o app.so && build/vamsc design.v --run --vpi=./app.so
    build/vamsc ip.v --run --protect-keys=keys.json         # a source with protected envelopes
    build/vamsc model.va --dump=amir        # any intermediate form (--help lists them)
    build/vamsc --explain VA0310            # long explanation of a diagnostic
    build/vamsc --help

Without CMake: `./build.sh` (plain compiler invocations, output in `build-plain/`).

What a source can be, and what happens to it:

| Input | `--run` | `--emit=exe` | libraries |
|---|---|---|---|
| Verilog-A, one module or a hierarchy (instances, generate, paramsets, `//! spice` netlists) | the hierarchy is flattened into one module per top-level instance, lowered to AMIR, interpreted by `AmirMachine` under vamssim's runner: operating points, sweeps, Newton's method, transient grids with event location, ac analysis | a program over the compiled *point form* (`eval_point`) under the same runner | contract library and OSDI library from the *node form* (`eval_nodes`) |
| Verilog (IEEE 1364-2005, all of it) | elaborated (`src/elab`), bound into the instruction tables of the digital kernel (`src/run/digital_*`), simulated by `dig::Kernel` (`src/dig`): four-state, event-driven, clause 11 scheduling, specify, SDF, VCD, VPI | a program: the same kernel and tables, the process bodies as machine code | a contract-library model of the design (`vams_digital`: event-driven, plus a two-state SIMD batch); no OSDI; RTLIL for the synthesizable part |
| Verilog-AMS with digital behaviour | split into an analog and a digital program (`src/mixed`), connect modules inserted, both halves run side by side by vamssim's mixed-signal runner | the same runner over the compiled analog device and the compiled digital half | contract library (both halves); no OSDI (an OSDI device is analog only) |

## One driver, three languages

Like `gcc` choosing C or C++, one binary compiles all three languages. The language of
an input comes from its extension, and `-x` overrides it:

| Language | Extension | Flag | Alias |
|---|---|---|---|
| Verilog (digital) | `.v`, `.vh` | `-x verilog` | `vlogc` |
| Verilog-A (analog) | `.va` | `-x verilog-a` | `vac` |
| Verilog-AMS (both) | `.vams`, anything else | `-x verilog-ams` | `vamsc` |

The aliases work the way `gcc`/`g++` do: symlink the binary under the other name and it
defaults to that language. `--std=1364-1995|1364-2001|1364-2001-noconfig|1364-2005`
makes every input Verilog with that standard's keyword set as the default
`` `begin_keywords `` set and its rules (a port width mismatch is padded, not refused);
without it, or with `--std=VAMS-2023`, the Verilog-AMS rules for the digital subset apply
(`docs/notes/digital-vpi.md`).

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
  of the languages that have it, and every analog system task in `systasks.def` says
  whether it exists in analog blocks, in digital processes or in both. Using an `always`
  block in a `.va` file is reported as `VA0207`, with the flag that would accept it;
* after the parser the language decides the path: a Verilog design goes to the digital
  elaborator and simulator; a Verilog-A design to the analog pipeline (items, sema, HIR,
  AMIR); a Verilog-AMS design with digital behaviour is split into one of each.

The parser accepts the whole syntax of IEEE 1364-2005 (Annex A) and of the Verilog-AMS
LRM in all three languages; the digital-only constructs carry `lang::Digital` in
`ast_nodes.def`, so a `.va` file that uses one gets `VA0207`.

## Pipeline

```
 source text
   │ lex            src/lex/          RawTokens: 5 bytes per token, per file, language-independent
   │ preprocess     src/pp/           TokenStream: macros, includes, `ifdef, keyword sets, `pragma protect
   │                                  (protect.cpp: envelopes decrypted into a hidden virtual file)
   │ parse          src/parser/       Ast: struct-of-arrays, 13 bytes per node; IEEE 1364-2005 Annex A + LRM
   │
   ├─ Verilog ───── src/elab/         Elaborator: instance tree, parameters, generate, ports, 5.4 sizing
   │                src/run/digital_* dig::Sim binds statements into the kernel's tables
   │                src/dig/          dig::Kernel runs them (--run), or a program does (--emit=exe)
   │
   │ split          src/mixed/        Verilog-AMS with digital behaviour: connect modules, then an analog
   │                                  program (on below) and a digital program (the Verilog path above)
   │ flatten        src/hier/         an analog hierarchy: one flat module per top-level instance
   │                                  (paramsets, SPICE primitives and `//! spice` netlists), re-parsed
   │ items          src/items/        ItemTree: declarations with stable ids   ← incremental firewall
   │ sema           src/sema/         HIR: resolved, typed, constants evaluated (per module)
   │ elab           src/sema/         instance hierarchy, parameter environments (--dump=elab)
   │ lower          src/lower/        AMIR (analog, SSA CFG)
   │   └─ --run     src/run/run.cpp   AmirDevice over AmirMachine (src/ir/amir_eval.cpp) under vamssim's
   │                                  runner (src/sim/runner.cpp; mixed: src/sim/mixed_runner.cpp)
   │ opt            src/ir/ src/pass/ simplify (exact) → autodiff (Jacobian) → dce     (passes.def)
   │ emit           src/backend/      per codegen unit, in parallel:
   │                                    planned kernels (llvm_codegen.cpp): one block, SIMD batch, autodiff
   │                                    CFG kernels (cfg_kernel.cpp): every AMIR op, loops, run-time calls
   │                                    OSDI tables (osdi.cpp); compiled digital bodies (digital_codegen.cpp)
   │                                    --emit=rtlil: src/elab → Yosys text (src/rtlil/), no LLVM
   ▼ link           src/backend/      executable, static or shared library, OSDI library, with the
                                      run-time archives (runtime/, src/sim/, src/dig/)
```

Each analog stage is one function, declared in the header of the same name under
`include/vams/`. `--stop-after=<stage>` stops after any of them, `--dump=<form>` prints
what a stage produced (`--dump=flat` the flattened hierarchy as source text), `--time`
times them. The real order is in `runPipeline` (`src/driver/compilation.cpp`); a Verilog
input goes to `runDigital` (`--run`), `buildDigitalExecutable` (`--emit=exe`) or
`buildDigitalLibrary` (`--emit=shared|lib`) from `runCompiler` instead.

### Elaboration: two elaborators, one language-neutral

`src/elab/` (`elab::Elaborator`, `include/vams/elab/`) knows nothing about simulation:
it builds `elab::Design` (scopes, declarations, parameters with their final values and
where they came from, routines, items, port bindings, UDPs, expressions bound with their
IEEE 1364 5.4/5.5 widths and signs) and reports what is wrong with the hierarchy and the
declarations (`VA05xx`, `VA08xx`). Three clients use it: the digital simulator (`dig::Sim`
derives from it), the hierarchy flattener (`hier::HierElab`, which adds paramsets through
the virtual `externalInstance`), and connect-module insertion (`src/mixed/connect.cpp`).
`src/sema/elaborate.cpp` is the older elaborator of the analog pipeline, over HIR: it is
what `--dump=elab` and the incremental query `elaborate` show. `--dump=elab` skips
flattening, so it shows the hierarchy as written; in every other run an analog hierarchy
reaches sema already flat.

### Hierarchy flattening (`src/hier`)

An analog design with instances, generate constructs, defparams or paramsets becomes, right
after parsing, one flat module per top-level instance (`hier::flatten`): a new token
stream in which every declaration of an instance is renamed by its path (`u1.r`,
`g[2].u.x`), ports are the parent's nets, parameters carry the expression of their final
value, generate constructs are replaced by the blocks selected, and every token keeps the
source location it came from (`hier::TokenPatch` for tokens whose meaning changed). The
flat module is parsed again and everything after it sees an ordinary module, so sema
checks it with all its rules. Paramsets (`src/hier/paramset.cpp`), SPICE primitives
(`stdlib/spice_primitives.vams`) and `//! spice` netlists (`src/hier/spice.cpp`) are
resolved here, and branches shared by instances are kept apart by 0 V ties
(`Flattener::isolateBranches`). Details: `docs/notes/analog-hier.md`, `docs/notes/analog3.md`.

### The mixed-signal split (`src/mixed`)

A Verilog-AMS design with digital behaviour is split right after parsing (`mixed::split`)
into two token streams with the original source locations: the analog program (no
processes, primitives or discrete declarations; on to flattening and sema) and the digital
program (no analog blocks; to the digital elaborator). Before the split,
`insertConnectModules` resolves disciplines and inserts connect modules (LRM 7.4-7.8,
Annex F). The two halves are linked through variables of both programs named with `$`
(`d$mxd`, `mx$p<k>`, ...: D2A values and events, A2D probes, values and events), and run
side by side by `runMixed` (`src/sim/mixed_runner.cpp`): an analog solution is tentative
until analog time moves on, digital events cause analog solves in region 3b, A2D events
are located inside a step. The rules of the two contexts are `VA14xx`
(`Splitter::checkModule`, also for a design that is not split: `mixed::check`). Details:
`docs/notes/mixed.md`, `docs/notes/analog3.md`.

### Sema, HIR, AMIR

Sema (`src/sema/sema.cpp`, `Analyzer`) resolves and types one module into HIR
(`include/vams/sema/hir.h`) and checks the analog language's rules (`VA03xx`, `VA06xx`).
Lowering (`src/lower/lower_amir.cpp`) makes AMIR: SSA, a control-flow graph with loops,
one instruction set (`defs/amir_ops.def`) for arithmetic, contributions, probes and branch
flows, memory variables (variables that keep their value from point to point), calls of
the run-time library (`calln`, `callop`, `systask`), set-up code (`AmirModule::setup`:
parameter defaults and ranges as code). The passes (`defs/passes.def`) are exact
([design rule 6](#design-rules)); `dce` never removes an operation that can fail at run
time (`ir::kPinned`).

`AmirMachine` (`include/vams/ir/amir_machine.h`, `src/ir/amir_eval.cpp`) is the reference
interpreter: it executes the AMIR as lowering produced it (so the oracle does not depend
on the optimiser), with forward-mode derivatives of its own (so the autodiff pass can be
compared with it). `AmirDevice` (`src/run/amir_device.cpp`) makes it a `vams::Device`
(`include/vams/sim/device.h`: unknowns, parameters, a card, `eval`, `accept`, `reset`,
small-signal and noise queries), which is all the runner sees.

### The digital kernel (`src/dig`), shared by `--run` and compiled programs

`dig::Kernel` (`include/vams/dig/kernel.h`, library `vamsdig`) is the IEEE 1364-2005
clause 11 kernel (threads on the stratified event queue, nets and drivers with strengths,
primitives, switches, module paths, timing checks), the system tasks and functions of
clause 17, value change dumps (clause 18) and SDF annotation (clause 16). It never sees
the syntax tree: what a run needs to know about the source goes through virtual hooks
(`report`, `nodeText`, ...; the VPI hooks `vpiChanged`, `vpiExecute`, ... under
`Kernel::vpiOn`). Two callers:

* `vamsc --run design.v`: `dig::Sim` (`src/run/digital_sim.h`: `elab::Elaborator` +
  `dig::Kernel`) elaborates, binds the statements into the kernel's tables
  (`Sim::compileStmt`) and runs them in place; the VPI host lives here (it needs the tree).
* a compiled program: `src/backend/digital_exe.cpp` writes the same tables, the design and
  the interner as an image (`src/dig/image.cpp`) beside machine code for every body
  (`digital_codegen.cpp`: a state machine per process, task and function; one function per
  continuous assignment and event expression; bodies shared by the instances of a module);
  `runtime/vams_dig_main.cpp` reads the image into a `dig::ProgramKernel` and runs it.
  What the generated code does not compile it hands to the kernel (`vd_step`, `vd_eval`).

The mixed-signal runner sees the digital half as a `DigitalHalf`; `dig::KernelHalf`
(`include/vams/dig/half.h`) is that adapter, one for `--run` and compiled programs.
`CMakeLists.txt` refuses to configure if `src/dig` or the runtime entries include a
front-end header. Details: `docs/notes/backend-unify.md`, `docs/notes/backend-digital.md`,
`docs/notes/lang-digital.md`.

### One implementation of the run time

`vamssim` (`src/sim/`, `include/vams/sim/`, C interface `runtime/vams_sim.h`) is the
run-time semantics of Verilog-A(MS) that are not arithmetic: every analog operator and
event function (`vams_op_*`: `idt`, `transition`, `cross`, `laplace_*`, `$table_model`,
...), every analog system task and function (`vams_sys_*`: display, files, random
numbers, `$simparam`, domain errors), the testbench reader (`src/sim/testbench.cpp`), the
runner (`src/sim/runner.cpp`: Newton with dense LU, transient grids, event location,
breakpoints, ac analysis, noise claims), the mixed-signal runner, and the AST-free pieces
of the digital simulator (scheduler, net resolution, UDP tables, file I/O, `$display`
formatting of four-state values, `$random` and the 17.9 distributions). It depends on the
standard library only; `CMakeLists.txt` refuses any other include.

The rule: **a run-time meaning is written once, in vamssim (analog) or `src/dig`
(digital), and every executor calls it.** The interpreter calls vamssim through the tables
of `include/vams/ir/runtime_calls.h` (`runtimeOp`, `runtimeFn`, `runtimeTask`); the CFG
kernels emit calls of the same symbols at the same places; a testbench program links
vamssim and runs its runner over the compiled model (`runtime/vams_tb.cpp`, `libvamstb.a`);
the libraries link it for the operators their models call. No operator, task or runner rule
is re-implemented in generated code, so a fix in vamssim fixes `--run`, executables and
both libraries at once.

Directory map:

```
include/vams/defs/    the tables: every .def file is a single source of truth
include/vams/base/    arena, MultiArray (SoA), FlatIndex (SIMD hash table), interners, simd.h, thread pool,
                      logic.h (four-state vectors: the digital simulator's values)
include/vams/simd/    the SIMD kernels' interface; src/simd/ is compiled once per instruction set
include/vams/…        one directory per stage or layer, mirrored by src/…
src/pp/               preprocessor; protect.cpp, protect_crypto.cpp: protected envelopes (clause 28)
src/parser/           one Parser class (parser_impl.h), its productions in five files by area
src/elab/             the language-neutral elaborator and expression evaluator (IEEE 1364 rules)
src/hier/             hierarchy flattening, paramsets, SPICE (Annex E)
src/mixed/            the mixed-signal split, connect rules and connect-module insertion, its adapters
src/sema/ src/lower/  the analog pipeline: HIR, AMIR
src/ir/               AMIR, the passes, code-generation preparation (codegen_prep.cpp),
                      the reference interpreter AmirMachine (amir_eval.cpp)
src/rtlil/            RTLIL for Yosys, from the elaborated design
src/run/              run.cpp (`--run` of an analog or mixed design), amir_device.cpp, and the digital
                      simulator's front half: digital_*.cpp (binding, specify, libraries, VPI host)
src/dig/              the digital kernel (library vamsdig): one for --run and compiled programs
src/sim/              vamssim: the analog run time, the runners, the digital simulator's AST-free pieces
src/vpi/              the VPI core (vpi.cpp), the analog and mixed object models, analog system functions
src/backend/          llvm_codegen.cpp (planned kernels, descriptor), cfg_kernel.cpp (CFG kernels),
                      wfv.cpp (SIMD over lanes for CFG kernels), llvm_split.cpp (huge functions),
                      osdi.cpp, digital_codegen.cpp + digital_exe.cpp (compiled Verilog), rtlil.cpp, link.cpp
src/driver/           batch pipeline (compilation.cpp), incremental session (session.cpp), options
runtime/              vams_model.h (the ABI and the device contract), vams_device.c (the contract's
                      functions), vams_main.c (`main` of a model program), vams_tb.cpp / vams_tb_lib.cpp
                      (testbench programs, --device), vams_osdi.c (OSDI over the contract), vams_dig_*.cpp
                      (compiled digital programs, libraries, mixed halves), vams_sim.h (vamssim's C interface)
stdlib/               disciplines.vams, constants.vams, spice_primitives.vams, driver_access.vams
tools/vamsc/          the driver binary            tools/vamsc-test/   the test runner
tools/vamsc-bench/    the benchmark                tools/gen/          build-time generator
tools/reduce/         test-case reduction script   tools/rtlil_check.py  reads RTLIL back, co-simulates it
tools/conformance/    run.py, report.py, selftest.py, kernels.py, known_via_*.txt
docs/diag/            one long explanation per diagnostic code (embedded into the binary)
docs/conformance/     the conformance score, the gap list, the baseline (README.md, baseline.tsv, gaps.tsv)
docs/notes/           one file of notes per landed branch: what was built, measurements, limits
unittests/  tests/    the test area (tests/README.md); tests/host/ holds the OSDI and contract hosts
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

**7. One implementation of every run-time meaning.** What a model does at run time that
is not arithmetic is written once: analog operators, events, system tasks, files, random
numbers and the testbench runner in vamssim, the digital simulation kernel in `src/dig`.
The interpreter, the digital simulator, generated code and the libraries all call it
([one implementation](#one-implementation-of-the-run-time)). Generated code may compute
arithmetic itself; it may not re-implement a rule.

**8. Compiled code prints what the reference prints.** Every testbench in `tests/` is run
through `vamsc --run`, through the executable and through both libraries, and the
transcripts are compared byte for byte (`vamsc-test --exe-vs-run`, a step of
`check.sh`). A difference is either a bug or a rule of an interface (OSDI cannot ask for a
step to be retried, for instance) and then it is listed with its reason in
`tests/exe_vs_run.known` (and `tools/conformance/known_via_*.txt` for the suite); a listed
source that agrees again fails the step too, so the lists cannot go stale.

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
extension points in the code; the tags are `EXTEND(syntax)`, `EXTEND(token)`,
`EXTEND(directive)`, `EXTEND(builtin)`, `EXTEND(systask)`, `EXTEND(hir-op)`,
`EXTEND(amir-op)`, `EXTEND(hierarchy)`, `EXTEND(abi)`,
`EXTEND(contract)`, `EXTEND(osdi)`, `EXTEND(llvm)`, `EXTEND(target)` and `EXTEND(simd)`.

Three rules run through all of it:

* **The reference defines the meaning, compiled code follows.** A new analog construct gets
  its meaning in `AmirMachine` (or in vamssim, if it is not arithmetic) and a `tests/run/`
  transcript; a new digital construct in the kernel (`src/dig`) and a `tests/run/*.v`
  transcript. The compiled paths then follow: the CFG kernels compile every AMIR op, and
  until one does, `cfgKernelGap` (`src/backend/cfg_kernel.cpp`) names it and the back end
  refuses the module (`VA0902`) instead of compiling something else. The planned kernels
  have their own gate, `amirKernelGap` (`src/ir/amir_eval.cpp`): a module they cannot
  take goes to the CFG kernels, not to an error.
* **Run-time meanings live in one place** ([design rule 7](#design-rules)): vamssim for
  the analog side (`runtime/vams_sim.h`, tables in `include/vams/ir/runtime_calls.h`),
  `src/dig` for the digital side.
* **Legality comes with the feature.** The conformance suite has about 1,400 fixtures that
  must be refused; implement every construct together with its rules, or an illegal
  program that used to be refused becomes accepted (a regression `--compare` reports).

### A keyword, a punctuation token, an operator

1. `defs/tokens.def`: one `KEYWORD(Name, "spelling", langMask)` or `PUNCT(Name, "spelling")`.
   Nothing else for the lexer: the enum, the perfect hash and the longest-match table are
   regenerated. (Punctuation longer than 4 characters: raise the bound in
   `makePunctTable`, `lex/token.h`.) A token whose meaning sema needs as a symbol or a
   constant: `EXTEND(token)` in `src/sema/sema.cpp`.
2. An operator also needs one line in `defs/operators.def`: precedence, associativity and
   the HIR operation it means. The Pratt parser picks it up from the table. The digital
   path maps tokens itself (`bindSelf` in `src/elab/bind.cpp`); the analog path takes the
   HIR column, and the operators with `Error` there (shifts, case equality, xnor, the
   reduction operators) are typed by hand in `binaryExpr` and the unary case of `expr`
   (`src/sema/sema.cpp`).
3. If the HIR operation is new, add it (see [an HIR operation](#an-hir-operation)), and
   give it a typing rule in `binaryExpr` / `expr`.

The budget: `TokenKind` is one byte (a SoA column; `TokenSet` has 256 bits). There are 156
keywords and 222 token kinds (10 variable tokens, 56 punctuators, 156 keywords), so 34
are left. The keyword perfect hash has 4096 slots (`kKeywordTableSize`, `lex/token.h`);
the build fails with a message if no seed works for a new set of keywords. Math functions
stay rows of `builtins.def`, not keywords, for this reason.

Tests: the unit tests iterate over the token table, so the new row is covered at once.
Add a line to `tests/lexer/basic.va`, an expression to `tests/parser/expressions.va`,
and re-bless. A word that becomes reserved may be an identifier in an existing test.

### A compiler directive, a `` `pragma ``

1. `defs/tokens.def`: `DIRECTIVE(Name, "spelling", true)`.
2. `src/pp/preprocessor.cpp`, `Preprocessor::directive`: a `case`. What the directive
   leaves for later stages is a mark in the token stream (`TokenStream::Mark`:
   `` `default_nettype ``, `` `default_discipline ``, ...; read back with
   `TokenStream::defaultNettype` and the like). A directive that must reach the digital
   elaborator through the flattener: `EXTEND(directive)` in `src/hier/flatten.cpp`.
3. `` `pragma protect ``: see [a protected-envelope pragma](#a-protected-envelope-pragma).
   Other pragmas are skipped.

Tests: `tests/preproc/` (golden `--dump=pp`; errors in a UI test).

### The parser's files

`src/parser/` is one class, `Parser` (`parser_impl.h`: token cursor, tree building,
error recovery, the synchronisation sets in `namespace parser_sets`), with its
productions split over five files:

| File | Productions |
|---|---|
| `parser.cpp` | compilation unit, natures, disciplines, module header, the module-item dispatch (`parseModuleItemNoAttrs`), branch and discipline net declarations, `paramset` (`parseParamset`) |
| `parser_decl.cpp` | attributes, ranges, declarators, strengths, delays, ports, nets and `reg`, variables, events, genvars, parameters (`parseParamAssignment`: dimensions, value ranges), functions, tasks |
| `parser_inst.cpp` | module and UDP instances, gates, continuous assignments, `defparam`, generate, UDP definitions, specify blocks and timing checks, configurations |
| `parser_stmt.cpp` | statements (`parseStatementNoAttrs`), blocks, `case`, loops, event and delay controls, assignments, task enables, jumps, indirect branch assignments |
| `parser_expr.cpp` | expressions, numbers, concatenations, assignment patterns (`'{...}`), selects, hierarchical names, calls, min:typ:max |

`connectrules` is parsed in `src/mixed/parse_connect.cpp`.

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
    dimensions and/or an initial value; for a net with a discipline the value is a
    nodeset) per declared name;
  * `ParamGroup` (`parameter` | `localparam` | `specparam`, type qualifiers, then
    `ParamDecl`s); a `ParamDecl` is always inside one; its rhs is a single `ParamRange`
    or a `ParamSpec` list (dimensions, `from`/`exclude` ranges, value sets);
  * `Instance.lhs` is a `ParamAssigns` list (named `ParamAssign`s, or ordered
    expressions; for a UDP: a `Strength` and the delay values), `Instance.rhs` an
    `InstanceBody` or, for several instances, an `InstanceBodies` list; connections are
    expressions, `PortConn` (named) or `EmptyArg`;
  * a plain `assign a = b;` is a `ContinuousAssign`; with a strength, a delay or several
    targets it is an `AssignGroup` of them;
  * `always @(...) s` keeps the event control on the `AlwaysBlock`; anywhere else
    `@(...) s` is an `EventStmt`, `#d s` a `DelayStmt`;
  * `analog initial s` is an `AnalogBlock` whose token after the main token is
    `initial`; `target : f == g;` is a `Contribution` whose main token is the `:`;
  * a task enable, user or system, is `TaskEnable(Call | HierCall)`;
  * `8'hFF` is a `SizedLit` (main token = the based literal, lhs = the size token),
    `'hFF` a `BasedLit`;
  * attribute instances wrap what they precede: `Attributed(Attributes, node)`.
    Consumers unwrap (`Analyzer::unwrap` in sema); attributes the parser keeps beside the
    tree (port connections, after an operator) are in `Ast::sideAttributes`;
  * a block carries its name as a `Label` child;
  * a UDP table row (`UdpEntry`) and an edge descriptor list (`EdgeList`) are token
    ranges: the lexer delivers one `UdpSymbol` token per character there.

### A construct of Verilog (digital)

The digital path never goes through sema or HIR. Worked order:

1. Syntax: [the parser's files](#the-parsers-files), with `lang::Digital` in its
   `ast_nodes.def` mask if it is digital only.
2. Declarations, hierarchy, parameters, generate, ports, configurations: `src/elab/`
   (`elaborate.cpp`, `ports.cpp`, `config.cpp`, `udp.cpp`), reported as `VA05xx`/`VA08xx`.
   A new expression form or operator: `bindSelf` / `fixWidth` in `src/elab/bind.cpp` (its
   IEEE 1364 5.4 size and sign), its value in `ExprEval::evalVec` / `evalReal`
   (`src/elab/eval.cpp`).
3. A statement: `Sim::compileStmt` (`src/run/digital_stmt.cpp`) binds it into instructions
   (`SOp`, `include/vams/dig/kernel.h`), and `Kernel::step` (`src/dig/kernel.cpp`) says what
   each does. Everything that is not the syntax tree belongs in `src/dig/`.
4. Compiled programs need nothing more: an instruction the generator does not compile is
   handed to the kernel (`vd_step`), an expression to `vd_eval`. To compile it (speed):
   the state machine in `src/backend/digital_codegen.cpp` (and `Canon`, so that bodies
   shared by instances stay shared), then check that `vamsc-test --exe-vs-run` still
   agrees.
5. If VPI must see it: the object model in `src/run/digital_vpi.cpp` (see [a VPI
   routine](#a-vpi-routine-or-object)).

Tests: a `tests/run/*.v` file (`//@ args: --run`, transcript golden; its compiled program
is then compared by `--exe-vs-run` automatically), UI tests for its errors, a
`tests/backend/digital_*.v` (`check: run`) if it changes generated code.
`docs/notes/lang-digital.md` has the layers in detail.

### A construct of Verilog-A (analog behaviour)

Worked order for a statement, a declaration or an expression form:

1. Syntax: [the parser's files](#the-parsers-files). Until a module item or statement
   keyword has a parser `case`, it is reported as starting neither (`VA0204`, `VA0205`).
2. `include/vams/sema/hir.h`: how it is represented once resolved (an `HStmtKind`, a field
   of `HModule`, an `HOp`). `src/sema/hir.cpp`: print it in `dumpStmt` / `dumpModule`.
3. `src/sema/sema.cpp` (`EXTEND(syntax)`): a `case` in `expr`, `stmt` or `runModule`
   with its checks (`VA03xx`, `VA06xx`, each with its LRM clause in `docs/diag/`). What
   sema has no rule for reaches `Analyzer::unimplemented` (`VA0902`). Many constructs
   need no new IR at all: sema lowers jumps, `disable`, `$monitor` and analog initial
   blocks to plain HIR (hidden flags and guards; `docs/notes/analog3.md`).
4. `src/lower/lower_amir.cpp`: the `stmt` switch is exhaustive over `HStmtKind`, so the
   build stops until the new kind is lowered. `scanAssignments` decides which variables
   must live in memory (a read can come before an assignment). A statement that assigns
   conditionally goes through `Lowering::assign` and closes each arm with `leaveArm`
   (never copy `vars`; that was quadratic); `Lowering::ifElse` is the model. An operator
   that must not evaluate one of its operands: `Lowering::diamond` (`HOp::Select` is the
   model).
5. If it needs a new AMIR op: [an AMIR instruction](#an-amir-instruction).
6. If elaboration must see it (anything that changes a module's interface), add it to
   `interfaceFingerprint` in `src/sema/hir.cpp`, or incremental builds will not notice.
7. If the flattener copies or renames it (a declaration in an instance, a hierarchical
   name): `src/hier/flatten.cpp`. If the mixed splitter must put it in one half:
   `src/mixed/split.cpp`.

Tests: a golden in `tests/parser/`, UI tests for each new error in `tests/sema/`, a
FileCheck test in `tests/amir/`, a transcript in `tests/run/` (checked by hand before
blessing; its executable and both libraries are then compared by `--exe-vs-run`), and a
`tests/backend/` test if the kernels needed new code.

### A construct of Verilog-AMS (mixed signal), a connect rule

* What goes to which half, the link variables, the legality rules of the two contexts
  (`VA14xx`): `src/mixed/split.cpp` (`Splitter`, `checkModule`), `src/mixed/mixed_impl.h`
  (`Rewriter`: new tokens get real text in the file `<mixed>`). A new kind of link: both
  programs' rewrites, `MixedLinks` (`include/vams/sim/mixed.h`), the runner's use of it
  (`src/sim/mixed_runner.cpp`), and `mixedLinkPlan` / `mixedLinks` (`src/mixed/run.cpp`),
  which the back end reuses for compiled programs and libraries (`addMixedDigital`,
  `src/backend/digital_exe.cpp`).
* Discipline resolution and connect-module insertion: `src/mixed/connect.cpp`
  (`insertConnectModules`); connect rules are parsed in `src/mixed/parse_connect.cpp`.
* The co-simulation semantics (when a solution becomes final, region 3b, event
  delivery): `runMixed` in `src/sim/mixed_runner.cpp` (vamssim: the compiled program
  runs the same code).

`VAMS_MIXED_DUMP=1 vamsc x.vams` prints both programs as text. Tests: `tests/mixed/`
(transcripts and rule tests). `docs/notes/mixed.md` describes every link.

### Hierarchy, paramsets, SPICE

`src/hier/`: `flatten.cpp` (`Flattener`: naming, ports as aliases, parameter values,
generate, `$mfactor` and the geometry parameters, `isolateBranches`, out-of-context
declarations, `$analog_node_alias`, `$simprobe`), `paramset.cpp` (`HierElab`, selection),
`spice.cpp` (Annex E netlists). Rules: `VA13xx`. A token whose meaning changes in the flat
module is a `hier::TokenPatch`, never a new source location. Tests: `tests/hier/`
(`--dump=flat` goldens, transcripts, errors).

### A built-in function, analog operator or analog system function

1. `defs/builtins.def`: one row (name, arity, class, language mask). The class decides
   what follows:

   | Class | What it is | AMIR | Planned kernels | CFG kernels |
   |---|---|---|---|---|
   | `Math` | pure function of one or two reals; allowed in constants | `call` | yes | yes |
   | `MathN` | pure function of any arity; allowed in constants | `calln` | no | yes |
   | `AnalogOp` | keeps state across time steps (`idt`, `transition`, `laplace_*`, ...) | `ddt`; `callop` with a state slot for the rest | `ddt` only | yes, through vamssim |
   | `Event` | event function (`cross`, `timer`, ...): only in `@(...)` | `callop` with a state slot | no | yes, through vamssim |
   | `SysFunc` | simulator query (`$simparam`, `analysis`, `$mfactor`, ...) | `sys` or `calln` | `$temperature`, `$vt`, `$abstime` | yes |
   | `Noise` | small-signal source: zero in every large-signal analysis | `calln` | no | yes (an auxiliary column) |
   | `Impure` | has an effect or fills variables (`$fopen`, `$random`, `$sformat`, `$table_model`, ...) | `callop` | no | yes, through vamssim |

2. A `Math` row makes the build fail in three exhaustive switches until you supply: its
   value in `evalBuiltin` (`src/sema/builtins.cpp`; the constant evaluator, the
   simplifier and the interpreter all use it), its derivative in `builtinDerivative`
   (`src/ir/autodiff.cpp`), and how it is computed: a template in `src/gm/gm_kernels.h`, which
   gives the scalar, the vector and the LLVM IR form (`docs/notes/mathlib.md`; check its
   error with `tools/gm/gm_ulp.c`), or an LLVM intrinsic. A rough cost for the packer goes in `scalarCost`
   (`src/ir/codegen_prep.cpp`). The build does **not** force the fourth place:
   `builtinPartials` (`src/sema/builtins.cpp`), the derivative the interpreter uses,
   written independently of `builtinDerivative` on purpose so the two can be compared.
   * `builtinDerivative` returns the slope the argument's tangent is multiplied by. A
     function whose slope can be infinite or NaN at a point of its domain needs a guard
     (`sqrt` is the model, `finiteOrZero` the helper). Create instructions with `tv`,
     `test` and `call`, which set `ir::kTangent`, and keep one builder call per statement
     (instruction numbering must not depend on the C++ compiler's argument order).
   * A function that can fail at run time (outside its domain) is checked by
     `vams_sys_domain_error` in runner evaluations, and `runDce` pins it
     (`src/ir/amir_passes.cpp`).
3. A `MathN` row: its value in `evalBuiltinN`, its derivative in `builtinPartials`. The
   CFG kernels compile it once `cfgCallN` (`src/backend/cfg_kernel.cpp`) lists it.
4. Anything with state, an effect or a run-time query is written once, in vamssim: the C
   function in `runtime/vams_sim.h` and `src/sim/` (`analog_ops.cpp`, `filters.cpp`,
   `sys_tasks.cpp`, `table_model.cpp`, ...), a `case` in `runtimeOp` or `runtimeFn`
   (`include/vams/ir/runtime_calls.h`, `EXTEND(builtin, systask)`). The interpreter
   (`AmirMachine::Impl::callOp` / `callN`, `EXTEND(builtin)`) and the CFG kernels
   (`CfgFn::inst`; a context query also `callNNeedsEnv` and its case in `CfgFn::callN`)
   then both call it. What the device contract or OSDI must see of it (a noise source, an
   AC stimulus, a limiting function) is an auxiliary column of the node form
   (`CfgDeps::Aux`, `CfgFn::auxRow`).
5. Arguments that are not all reals, or an integer result: `builtinArgKind` and
   `builtinReturnsInteger` (`src/sema/builtins.cpp`). The context rules (an event function
   only in an event expression, only `Math`/`MathN` in constants, nothing analog in
   digital processes, no analog operator under a run-time condition) come from the class,
   in `builtinCall` (`src/sema/sema.cpp`).
6. The same function in digital code (a Verilog-AMS design's digital half, paramset
   values): the digital elaborator's `elab::Options::analogMath` (`src/elab/bind.cpp`: `pow(x, y)` is
   `$pow(x, y)`, the analog random functions).

Tests: a transcript in `tests/run/` (`functions.va`, `operators.va`, `events.va`,
`filters.va`, `table_model.va` are models: a `$strobe` per value, checked by hand); for a
`Math` row also `tests/autodiff/nonlinear.va` (derivative against finite differences)
and `tests/backend/run_options.va` (kernels against the interpreter under every
code-generation option); a constant use in `tests/consteval/params.va`; each new error in
`tests/sema/`.

### A system task or function

**Analog** (in an analog block). A system task is a statement (`$strobe(...);`); a system
function (`$simparam(...)`) is a row of `builtins.def` (above).

1. `defs/systasks.def`: one `SYSTASK(Name, "$spelling", minArgs, maxArgs, Kind, Radix,
   Context)` row: name lookup (`findSysTask`), arity, context (`Analog`, `Digital`, `Both`:
   `VA0601`) and "did you mean".
2. `src/sema/sema.cpp`, `taskEnable` (`EXTEND(systask)`): checks of its arguments; the
   `Display` and `Severity` kinds get theirs from `checkDisplayArgs` (`VA0602`-`VA0604`).
3. What it does: a function of vamssim (`vams_sys_display`, `vams_sys_file`, ...,
   `src/sim/sys_tasks.cpp`) and its row in `runtimeTask` (`runtime_calls.h`). The
   interpreter (`AmirMachine::Impl::sysTask`) and the CFG kernels (`CfgFn::sysTask`) call
   it with the arguments as tagged cells (`vams_arg`). Text belongs to the evaluation and
   is committed when the point is accepted (`vams_ctx_begin` / `vams_ctx_accept`).
4. The text it prints: `formatDisplay` / `formatString` (`src/sim/format.cpp`). A new
   conversion is a letter in `parseFormat` and a `case` in `convert`.
5. Nothing in lowering: every task is the HIR statement `HStmtKind::SysTask` and the AMIR
   effect `systask` with a chain of `arg` cells.

A `$name` that no table defines, no standard names and no loaded VPI application
registered compiles with warning `VA0636` (group `unregistered-systf`; LRM 2.8.3 makes it
grammatical): a function is 0.0, a task does nothing (`standardSystfName`,
`docs/notes/analog3.md`).

**Digital** (in a Verilog process). A row `DSYS(...)` in `defs/digital_systf.def` (name,
task or function, result width and sign), then: a pure function (a function of its
arguments only, so constants can use it) in `ExprEval::pureSysCall` (`src/elab/eval.cpp`);
any other function in `Kernel::evalSysCall`, a task in `Kernel::execSysTask` (both
`src/dig/systf.cpp`); the AST-free parts (formatting, files, `$random`) in vamssim
(`src/sim/logic_format.cpp`, `fileio.cpp`, `dist.cpp`). Compiled programs get it from the
kernel (system tasks are left to `vd_step`).

Tests: `tests/sema/system_tasks.va` (each analog error), a transcript in `tests/run/`
(`display_formats.va`, `strings_files.va`, `digital_display.v` are models),
`unittests/test_format.cpp` / `test_logic_format.cpp` for a conversion.

### A testbench directive

`vamsc --run` reads the lines of the root file that start with `//!` (before
preprocessing). The vocabulary is the VAMS Conformance Suite's (VerA's `--run`
vocabulary); `docs/conformance/README.md` has the table.

1. `src/sim/testbench.cpp`, `parseTestbench`: a branch for the keyword, a field of
   `Testbench` (`include/vams/sim/testbench.h`). Two lists decide what an unhandled keyword
   means: `harnessOnly` (read by the suite's harness, ignored here: `lrm`, `reject`,
   `exit`, ...) and `notImplemented` (part of the vocabulary, asserts something the
   runner cannot check: the run ends with status 77; today `qsite`, `seed`, `limit`);
   anything else is an error (status 2), so a typo cannot silently test nothing.
2. `src/sim/runner.cpp`, `Runner`: use it (`solvePoint`, `printPoint`, the analysis
   loops). If the mixed-signal runner must honour it too: `src/sim/mixed_runner.cpp`.
3. If the device must answer something new: a member of `vams::Device`
   (`include/vams/sim/device.h`), implemented by `AmirDevice` (`src/run/amir_device.cpp`)
   and by the three compiled adapters: `CompiledDevice` (`runtime/vams_tb.cpp`, over the
   point form), `ContractDevice` and `OsdiDevice` (`runtime/vams_tb_lib.cpp`). The
   compiled ones usually need a kernel or a descriptor table first
   ([the back end](#the-back-end-two-families-of-kernels)). Where an interface cannot
   answer, the testbench program exits 77 and the source goes into
   `tests/exe_vs_run.known` with the reason.

Implemented: `param`, `psweep`, `bias`, `sweep`, `wave`, `solve`, `time`, `temp`,
`analysis`, `frequencies`, `acdyn`, `acstim`, `noise`, `abstol`, `meta`, `display`,
`discipline-resolution`, `breakpoints`, `plusargs`, `print`, and `spice` (read by the
compiler, `src/hier/spice.cpp`).

Tests: a file in `tests/run/` with `//@ args: --run` (and `//@ exit:` for a refusal); its
transcript is `<name>.out.golden`. Then run the conformance suite with `--compare`: a
directive is worth what it unlocks there.

### A VPI routine or object

A VPI application is C code built as a shared library and loaded into `vamsc --run`
([VPI](#vpi)).

* A constant, a structure, a routine's prototype: `include/vams/vpi/vpi_user.h` (IEEE
  1364-2005 Annex G plus the Verilog-AMS additions; the numbers match the suite's tables).
* A routine: its C entry point in `src/vpi/vpi.cpp` (exported from `vamsc` through
  `src/vpi/vpi.dynlist`), which checks its arguments, keeps the error status of
  `vpi_chk_error`, and asks the current host (`vpi::Host`, `src/vpi/vpi.h`: `handle`,
  `iterate`, `get`, `getValue`, `putValue`, `addCallback`, `control`, ...).
* An object or a relation of the digital object model: `Sim::VpiHost`
  (`src/run/digital_vpi.cpp`), which reads the elaborated design and the syntax tree. If
  the kernel must report an event (a value change, a force, a statement), a virtual hook
  of `dig::Kernel` under `Kernel::vpiOn` (keep their signatures stable: compiled programs
  share the kernel).
* The analog object model (nets, branches, analog statements and expressions, natures,
  `acb*` callbacks): `AnalogHost` (`src/vpi/analog_host.cpp`), fed by the runner through
  `RunObserver` (`include/vams/sim/run_observer.h`). A mixed run: `MixedHost`
  (`src/vpi/mixed_host.cpp`) routes each handle to the half that made it.
* An analog system task or function registered by an application: `src/vpi/analog_systf.cpp`
  (`callAnalogSystf`), bound by `Analyzer::userSystf` in sema, called by the interpreter.
* The application's banner (` *! ` lines become the testbench): `bannerTestbench`.

Tests: `tests/vpi/` (`check: vpi`: `//@ run: app.c` names the applications, which
vamsc-test builds with `cc -shared`; `check.h` is their self-check). For the suite's own
applications: `run.py --vpi-apps` ([Conformance](#conformance-suite)).

### A protected-envelope pragma

`include/vams/pp/protect.h`; `src/pp/protect.cpp` (the `` `pragma protect `` expressions,
the key provider and its JSON reader, the envelope interpreter `protect::Protector`);
`src/pp/protect_crypto.cpp` (encodings, DES/3DES-CBC, MD5, SHA-1). A new keyword: the
interpreter in `protect.cpp`. A new method or encoding: `protect_crypto.cpp` and its
dispatch (unknown ones are `VA1503`). Never put decrypted text into a `protect::Problem`
message. Where the cleartext is hidden: `protect::encodedDataEnd` (lexer),
`protectDirective` (preprocessor, `SourceManager::markProtected`), `redactProtected`
(`src/diag/render.cpp`), the dump refusal (`VA1511`), `Host::protection` (VPI). Rules:
`VA1500`-`VA1511`. Tests: `unittests/test_protect.cpp` (published test vectors, envelopes
built in the test), `tests/preproc/protect_*.v`, `tests/vpi/protected.v`.
`docs/notes/protect.md` has the table of clause 28.

### A diagnostic, or a warning group

1. `defs/diagnostics.def`: one `DIAG` row. Codes are permanent and must stay in ascending
   order (checked at compile time). Ranges: `00xx` lexer, `01xx` and `11xx` preprocessor,
   `02xx` parser, `03xx` semantic analysis, `04xx` constant evaluation, `05xx`
   elaboration, `06xx`-`07xx` the analog language and its system tasks, `08xx` IEEE 1364
   rules checked by the digital elaborator, `09xx` IR and back end (`VA0902` "not
   implemented", `VA0903` a code-generation failure), `10xx` driver, `12xx` the digital
   run time, `13xx` hierarchy and SPICE, `14xx` mixed signal, `15xx` protected envelopes.
   A warning names its group in the fifth column; that is all `-Wno-<group>` and
   `-Werror=<group>` need.
2. `docs/diag/<code>.md`: the long explanation shown by `--explain`, naming the LRM or
   IEEE 1364 clause of the rule. The build fails without it, and also if a file exists for
   a code that does not (131 codes today).
3. Report it: `diags.report(DiagId::X, span).arg(…).label(…).secondary(span, …).note(…).help(…).fixit(span, "text")`.
   Use token spans (`DiagSpan::token`, `tokenSpan(ast, node)`), not source positions:
   that is what keeps cached diagnostics valid in incremental builds and what lets the
   flattener and the splitter keep pointing into the source. The digital elaborator reports
   through `Elaborator::err` / `errTok`, the kernel's run-time errors through its virtual
   `Kernel::report`.

Tests: a `//~ ERROR <code>` annotation in the suite of the stage that reports it; the
rendered text is pinned by the `.stderr` file next to the test.

### A type, a nature or discipline attribute

* A value type: `base/types.h` (`Type` stays one byte; `Type::Long` is the 64-bit
  integer), `ConstValue`, `InternPool::get` / `value`, the conversions `toReal` / `toInt` /
  `toType` in `src/sema/sema.cpp`, and its slot representation in
  `include/vams/base/int_semantics.h`.
* A nature or discipline attribute: the key structs in `base/intern_pool.h`, and
  `analyzeGlobals` in `src/sema/sema.cpp`.

### An HIR operation

1. `defs/hir_ops.def`: one `HOP` row with its shape and the AMIR instruction it
   lowers to (`None_` if there is no direct counterpart).
2. `src/sema/const_eval.cpp` (`EXTEND(hir-op)`): its compile-time value. The switch is
   exhaustive, so the build fails until it is there.
3. Unary and binary operations with instruction columns filled in are lowered by the
   table; no code in `src/lower/`. `Special` shapes need a `case` there.

### An AMIR instruction

1. `defs/amir_ops.def`: one row with operand schema and flags. The printer, the structural
   verifier, CSE, dead-code elimination and the pass plumbing work from the schema. The
   first four rows (phi, br, condbr, ret) must stay as they are. An op that can fail at
   run time must be pinned against `dce` (`runDce`).
2. Its meaning, value and derivative together: its `case` in `AmirMachine::Impl::run`
   (`src/ir/amir_eval.cpp`, `EXTEND(amir-op)`); arithmetic in `evalArith` / `evalConvert`
   (`src/ir/amir.cpp`), which the simplifier shares. State that lives from one accepted
   point to the next belongs in the machine with its accepted copy (committed in
   `accept()`, cleared in `reset()`), or, better, in vamssim.
3. The CFG kernels (they compile every op): its dependence in `CfgDeps::rule` and its value
   and tangent in `CfgFn::inst` (`src/backend/cfg_kernel.cpp`), mirroring the interpreter
   operation for operation (the point form must give the same doubles); `cfgKernelGap`
   names it until then.
4. The planned kernels (optional: speed and SIMD batch): a derivative rule in
   `Tangents::of` (`src/ir/autodiff.cpp`), its binding time and masking rule in
   `src/ir/codegen_prep.cpp` (`bindingTimes`, `runIfConvert`; `packable` / `scalarCost`
   with `KernelFn::pack` if it may share a vector; `planNodeForm` with `KernelFn::charge`
   if a `ddt` stays linear through it), its LLVM IR in `KernelFn::inst`
   (`src/backend/llvm_codegen.cpp`). Until then `amirKernelGap` names it, and the module
   goes to the CFG kernels.
5. Folding rules, if any, in `AmirBuilder::simplified` (`src/ir/amir.cpp`). A rule must be
   exact for every input ([design rule 6](#design-rules)), or ask `facts()` or `fp_`. A
   rule that fires without a constant operand also needs its op in
   `kRuleWithoutConstant`. Then run the unit tests:
   `simplifier_is_exact_for_infinities_nan_and_signed_zeros` builds 3,000 random programs
   with and without the simplifier; add a new op to `kBinary` / `kUnary` there.
6. A new operand kind: `ir::Operand` in `ir/ir_core.h` plus the dialect hooks
   (`amirHooks`) that bound-check and print it.

Tests: FileCheck in `tests/amir/`; verifier cases in `unittests/test_ir.cpp`;
`tests/backend/point_*.va` and `cfg_operators.va` are the models of a `check: backend`
test that drives both kernel forms next to the interpreter (`kernelVsMachine`).

### An optimisation pass

1. `defs/passes.def`: `PASS(Name, "cli-name", enabledByDefault)` at its position in the
   pipeline. This declares `runName(AmirModule&, PassContext&)`; linking fails until it
   is defined.
2. Define it in `src/ir/` or `src/pass/`. `rebuildAmir` (`src/ir/amir_rebuild.h`)
   re-emits a module through the simplifying builder and calls you after each
   instruction; `runAutoDiff` is the model to copy. A pass must only touch the module it
   is given (they run in parallel).
3. What a rebuilding pass must carry over, all of which `rebuildAmir` does for you: the
   module header (`AmirModule::copyHeader`; a new field of the module is added there once),
   the flags of each instruction (the tangent flag, and the flags of effects such as
   `ir::kInitialTask`, `ir::kMonitorEmit`, which only the interpreter used to see), and
   the `FpModel` it was given in `PassContext::fp`.

`--passes=`, `--dump-after=<name>`, `--help` and `--verify-each` pick it up from the
table. Tests: a FileCheck test using `--passes=…,name` or `--dump-after=name`.

### The back end: two families of kernels

| | planned kernels (`llvm_codegen.cpp`, `KernelFn`) | CFG kernels (`cfg_kernel.cpp`, `CfgFn`) |
|---|---|---|
| input | the module if-converted to one block, derivatives from the autodiff pass | the module as lowered: its control-flow graph |
| takes | arithmetic, `call`, `ddt` linear in flow contributions (`amirKernelGap` is empty) | every op of `amir_ops.def`; what one cannot compile yet, `cfgKernelGap` names (then `VA0902`) |
| derivatives | autodiff (`jac_*` instructions) | forward mode in the emitter, one tangent per unknown a value can depend on (`CfgDeps`) |
| kernels | `setup`, node form, on request the branch form | node form, point form (`eval_point`), set-up code (`param_setup`), small-signal (`eval_small_signal`), noise (`eval_noise`) |
| batch | one SIMD lane per instance | one lane per instance when LLVM's vectoriser can (`cfgLanes`) or through `vectorizeLaneKernel` (`wfv.cpp`) for loops; one instance after the other when the model needs the run-time library |

* What a planned kernel computes: `KernelFn` (`Kernel` says which: `Setup`, `Eval`,
  `Batch`, `Nodes`, `NodesResist`, `NodesBatch`; `W` how many lanes). Floating-point
  flags are set in one place, `Unit::fp` (`src/backend/llvm_unit.h`): `contract` on
  instructions flagged `ir::kTangent`, nothing on the model's own arithmetic, everything
  under `--fast-math`.
* What a CFG kernel computes: `CfgFn` with a `Variant` (`Nodes`, `NodesResist`, `Point`,
  `Setup`, `SmallSignal`); dependences in `CfgDeps`; which `ddt` folds into a node charge
  in `CfgDeps::classifyDdt` and the charge in `CfgFn::charge`; a new kernel output for the
  host is a `vams_env` field (null allowed), a buffer in `CfgFn::allocate` and
  `CfgFn::copyOut`.
* Huge functions (a flattened hierarchy): `src/backend/llvm_split.cpp` cuts long blocks
  into part functions compiled in parallel; `kBigFunction` picks a cheaper pipeline.
* Another LLVM function: the back end uses LLVM's C API. Add the call; if the build has
  no LLVM headers, also the declaration in `include/vams/backend/llvm_c.h` (`EXTEND(llvm)`).
* A target architecture: `initLlvm` and `resolveTarget` in `llvm_codegen.cpp`
  (`EXTEND(target)`), and `Unit::callMath` (the vector math library's naming) in
  `llvm_unit.h`.
* A code-generation option: a field of `CodegenOptions` (`backend/codegen.h`), its flag
  in `src/driver/options.cpp`, a revision in `tests/backend/run_options.va`.
* The compiled digital design: `src/backend/digital_exe.cpp` (`buildDigitalExecutable`,
  `buildDigitalLibrary`, the image), `digital_codegen.cpp` (bodies, `Canon`, `BatchGen` for
  the two-state batch of a library model).

Tests: `tests/backend/` (kernel plans as goldens, LLVM IR with FileCheck, `check: backend`:
planned and CFG kernels against the interpreter, `check: osdi`, `check: run`),
`unittests/test_backend.cpp` (libraries loaded with `dlopen`, the contract through its C
host). `vamsc-test --kernel-vs-machine [options] file` compares both kernel forms of any
file with the interpreter; `tools/conformance/kernels.py` does it over the suite.

### A contract ABI field

The ABI and the device contract are one header, `runtime/vams_model.h` (`vams_model`,
`vams_contract`, `vams_env`, `vams_digital`, `vams_mixed`).

1. The member in `vams_model.h` (`EXTEND(abi)`), and its mirror in `emitDescriptor`
   (`src/backend/llvm_codegen.cpp`): change both, bump `VAMS_ABI_VERSION` (17 today), and
   for a change of the contract's meaning `VAMS_CONTRACT_VERSION` (a host accepts a model
   only if that string matches exactly; it reads `vamsc-contract-0.12.0` today).
2. A contract function: `runtime/vams_device.c` (written once for every model;
   `libvamsdev.a`), per-instance data in `vams_dev_layout_of` (`runtime/vams_device.h`,
   `EXTEND(contract)`).
3. A line in the C host (`tests/host/contract_host.c`: `describe` or an action) and in the
   testbench adapter that uses it (`ContractDevice`, `runtime/vams_tb_lib.cpp`).
4. If OSDI exposes it: `runtime/vams_osdi.c` (OSDI is a client of the contract), the table
   in `emitOsdiModel`, the descriptor member in `compileOsdiRegistry`
   (`src/backend/osdi.cpp`).

Tests: `tests/host/*.cva` with `*.expected` goldens (every golden prints the ABI number
and the version string, so a bump re-blesses them all), driven by the unit test
`the_device_contract_serves_a_c_host`.

### The node form

The node form is the model as a circuit simulator stamps it: a residual and a charge per
node (nets, then branch flows, then implicit unknowns), a sparse Jacobian with a binding
time per entry ([Machine code](#machine-code-llvm) has the ABI).

* Planned kernels: `planNodeForm` in `src/ir/codegen_prep.cpp` (`NodeForm` in
  `backend/codegen.h`) decides which uses of `ddt` are linear, the pattern and binding
  times; `KernelFn::contributeToNodes`, `stampJacobian`, `charge`, `emitNodeForm` emit it.
  A new rule in `planNodeForm` needs its counterpart in `KernelFn::charge` (the emitter
  stops with an internal error if they disagree).
* CFG kernels: the node table (`cfgNodeTable`), flow rows, port-flow rows, implicit
  unknowns for a `ddt` that cannot be a charge, keyed branches, indirect assignments, all
  in `cfg_kernel.cpp`.
* `--dump=kernel` prints the plan, or the CFG node table ("batch: one instance per SIMD
  lane" or "one instance after the other"). The reference for tests is derived from the
  interpreter: `nodeReference` in `tools/vamsc-test/main.cpp`.

### An output kind

* The option: `EmitKind` (`backend/codegen.h`), `--emit` and its help line in
  `src/driver/options.cpp`, the default file name in `defaultOutputName` and the command
  line in `linkOutput` (`src/backend/link.cpp`).
* Where it branches off: `runCompiler` (`src/driver/compilation.cpp`) sends a Verilog input
  to `buildDigitalExecutable` / `buildDigitalLibrary`; everything else goes through
  `runPipeline`'s `emit` block (`compileModels`, then a registry object: `compileRegistry`,
  `compileOsdiRegistry`) and the link step. RTLIL is text: it returns before LLVM is touched.
* **OSDI** (`--emit=osdi`), layers: `runtime/osdi_0_4.h` (the OSDI structs and constants),
  `runtime/vams_osdi.h` (how a vamsc model is laid out behind OSDI: model and instance
  blobs holding a contract card and instance, `vams_osdi_layout_of`), `runtime/vams_osdi.c`
  (the callbacks, written once in C over the contract, `libvamsosdi.a`),
  `src/backend/osdi.cpp` (per module the tables; per library the exported symbols).
  * A callback: a row in `kCallbacks` (`osdi.cpp`, `EXTEND(osdi)`), a function in
    `vams_osdi.c`, its prototype in `vams_osdi.h`, the member in `compileOsdiRegistry`.
  * A table (noise sources, collapsible pairs, op-vars, the limit table): `emitOsdiModel`,
    `OsdiModel` (`backend/codegen.h`) for the count the registry needs.
  * Tests: `//@ check: osdi` (see `tests/README.md`), `tests/host/osdi_host.c`, and the
    `osdi:` lines of `--exe-vs-run`.
* **RTLIL** (`--emit=rtlil`): `src/rtlil/`, from the elaborated design: `design.cpp` (modules and
  parameter sets), `module.cpp` (ports, wires, instances), `expr.cpp` (operators to cells),
  `stmt.cpp` (processes to multiplexers, flip-flops, latches and memories), `udp.cpp`, `net.cpp`,
  `write.cpp` (the text). A new cell also needs its meaning in `tools/rtlil_model.py`, which
  the checker and the co-simulation use. Tests: `tests/rtlil/`, `tools/rtlil_gen.py` (random designs).
  * Tests: a `.v` in `tests/rtlil/` with `//@ args: --emit=rtlil` (and `//@ exit: 1` for
    a refusal) and a `// cosim:` line with a stimulus; then `./check.sh --bless` and
    check the golden by hand. `docs/notes/rtlil.md` says what is written for each construct.

### A SIMD kernel, or a loop that should use SIMD

1. Decide which kind it is. A bulk loop over a buffer or a column belongs in the
   kernels: add a field to `simd::Kernels` (`include/vams/simd/kernels.h`, `EXTEND(simd)`),
   the generic implementation in `src/simd/kernels.cpp` (written with `Vec<T>` from
   `base/simd.h`, it is compiled for SSE2, AVX2 and AVX-512 from the one source), and the
   scalar reference in `src/simd/dispatch.cpp`. A probe that must be inlined at its call
   site (like the hash-table group compare in `base/flat_index.h`) uses `VecN<T, N>`
   directly.
2. `src/simd/kernels.cpp` may include only `<experimental/simd>` and C headers, and all
   helpers stay in its unnamed namespace: it is compiled with several `-m` flag sets,
   and a shared inline function could be linked in its AVX-512 form into code that runs
   on a CPU without AVX-512.
3. Add the comparison with the scalar reference to
   `simd_every_kernel_variant_matches_the_scalar_reference` in `unittests/test_simd.cpp`.

Before reaching for SIMD in a per-token or per-node loop, read the note on latency in
[Performance](#simd-in-the-compiler): the first SIMD lexer here was slower than the
scalar one.

### A pipeline stage, or a `--dump` form

* Stage: a row in `defs/stages.def` (this gives `--stop-after`, `--time` and a valid
  stage name for diagnostics), a block in `runPipeline`, and the matching step in
  `IncrementalSession::build` (`src/driver/session.cpp`).
* Dump: a row in `kDumps` (`driver/options.h`) and the printing call in the same two
  functions. `--help` and option validation follow from the table. A source with
  protected text refuses every dump but `tokens` (`VA1511`): keep it so for a new one.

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
`builtins.def`. A Verilog standard (`--std`) is `PpOptions::std` and
`Preprocessor::keywordSetRank` (`VA0111` refuses a newer keyword set). Tests:
`tests/preproc/language_keywords.vams` and `tests/parser/language_modes.vams` use
revisions to compile one file in every language.

### A command-line option

A field in `Options` (`driver/options.h`), parsing and the help text in
`src/driver/options.cpp`, the use site. Tests: `unittests/test_driver.cpp`.

### A test, a check mode, a suite

See `tests/README.md`. A new suite is a new directory; a new check mode is one function
in `tools/vamsc-test/main.cpp` (`runGolden`, `runUi`, `runFileCheck`, `runNumeric`,
`runBackend`, `runOsdi`, `runProgram`, `runVpi`) and its line in the dispatch in `main`.
Checks outside that dispatch: `vamsc-test --exe-vs-run` (`exeVsRunMain`) and
`--kernel-vs-machine`; `tools/rtlil_check.py` (run by `check.sh` over `tests/rtlil/`); the
contract host goldens (`tests/host/`, a unit test); `tools/conformance/run.py` (not part
of `check.sh`: it needs a checkout of the suite). After a change to the conformance
runner or its report: `python3 tools/conformance/selftest.py`.

## Outputs: what each does and does not do

Four outputs come out of the back end, and one transcript out of the reference:

| Output | Option | Made from | Checked here against | Never checked against |
|---|---|---|---|---|
| Transcript | `--run` | AMIR interpreted under vamssim's runner; a Verilog design on the digital simulator | hand-checked goldens in `tests/run/`; the VAMS Conformance Suite | another simulator |
| Executable | `--emit=exe` | analog: CFG point form + `libvamstb.a` (the runner); Verilog: compiled bodies + the kernel image + `libvamsdig.a`; mixed: both | `vamsc --run`, byte for byte (`--exe-vs-run`, `run.py --compare-via`) | a simulator |
| Contract library | `--emit=shared`, `--emit=lib` | node form (planned or CFG kernels) + `vams_model` descriptors + `libvamsdev.a` | the interpreter (`check: backend`), a C host (`vamsc-contract-host`), `--run` through `./model --device=lib:` | any program outside this tree |
| OSDI 0.4 library | `--emit=osdi` | node form + `runtime/vams_osdi.c` over the contract | a C host (`vamsc-osdi-host`, `check: osdi`), `--run` through `./model --device=osdi:` | ngspice or any other simulator; a real `osdi_0_4.h` |
| RTLIL text | `--emit=rtlil` | the elaborated design (`src/elab`), no LLVM | `--run` (co-simulation, `tools/rtlil_check.py`) and Yosys 0.72 (synthesis, equivalence) | Yosys |

**No simulator or synthesis tool has run any of them.** ngspice, Yosys, Verilator, Icarus
Verilog and OpenVAF are not installed where vamsc is developed (none is on `PATH`). What
stands in for each is named below, and it is this project's own reading of each interface.

### The transcript of `--run`

    vamsc model.va --run [--param name=value]...        # analog or mixed: exit 0, 1 failed run, 2 usage, 77
    vamsc design.v --run [+plusarg]... [--vpi=app.so]   # Verilog: exit 0, 1 compile-time errors, 3 run-time error

What exists. An analog design (after flattening and the split) runs as a `Device` under
vamssim's runner: the card (defaults, `//! param`, `--param`, dependent defaults, range
checks by the set-up code), operating points (the product of `sweep` and `psweep`),
Newton's method with dense LU on the device's residual and Jacobian, transient grids with
backward Euler, events located inside a step (`--- point N: crossing located at T ---`),
breakpoints (`timer`, `transition`), ac analysis at `//! frequencies` with every
operator's frequency response, checks of the device's noise generators (`//! noise`), of
its published tolerances and descriptions (`//! abstol`, `//! meta`). A Verilog-AMS design
with digital behaviour runs the same device beside the digital kernel under the
mixed-signal runner. A Verilog design runs on the digital simulator: four-state,
event-driven, every clause of IEEE 1364-2005 the suite tests (specify paths and timing
checks with `--negative-timing`, SDF, VCD and extended VCD, configurations with
`--libmap`/`--liblist`, file I/O, `$random` and the distributions), with VPI
applications. Status 77 means "this testbench asks for something the runner cannot
express" (the directive or construct is named).

What does not. It is an oracle, not a production simulator: dense linear algebra, no
truncation-error step control (the grid is the testbench's, refined only at events and
breakpoints), no noise analysis that solves for output noise (`//! noise` checks the
generators), one analysis per testbench line. `--run` cannot be combined with `--emit`.

### Executable (`--emit=exe`)

What exists.

* **An analog source with a `//!` testbench** builds a program that runs that testbench:
  `./model [--param NAME=VALUE]...` prints what `vamsc --run` prints (standard output,
  then standard error, the same exit status). The program is vamssim's runner
  (`runtime/vams_tb.cpp`, `libvamstb.a`) over the compiled point form (`eval_point`: the
  interpreter's evaluation, the same operations in the same order, so the same doubles),
  plus the small-signal and noise kernels when the testbench asks for them. The compiler
  binds every card the testbench will ask for and embeds them with the testbench text
  (`TestbenchEmbed`); a `--param` card the compiler did not see is bound at run time by
  the compiled set-up code. Structural parameters (one a generate construct depends on)
  are fixed when the program is built (`addTestbenchOverrides`).
* **The same program over a library**: `./model --device=lib:./libmodel.so` or
  `--device=osdi:./model.osdi` (`runtime/vams_tb_lib.cpp`: `ContractDevice` through the
  contract's function table only, `OsdiDevice` through the OSDI descriptor and callbacks
  only) runs the testbench through a library built from the same source with
  `--testbench-device`. This is how the libraries are compared with `--run`.
* **Other arguments** evaluate the top module at one point (`runtime/vams_main.c`):
  `./model a=0.6 c=0` prints the node form and checks `eval_nodes_resist` against
  `eval_nodes`; `--batch N` checks the batch kernel instance by instance; `--bench N
  [--instances K] [--threads T]` times them; `--nodes`, `--branch [--ddt X]` (with
  `--branch-form`), `--raw`, `--list`.
* **A Verilog design** builds a program that prints what `vamsc --run` prints: the kernel
  image and machine code for every body ([the digital kernel](#the-digital-kernel-srcdig-shared-by---run-and-compiled-programs)),
  `+plusargs` as for `--run`.
* **A split Verilog-AMS design** builds a program that runs vamssim's mixed-signal runner
  over the compiled analog device and the compiled digital half.

What does not. A compiled program cannot load a VPI application (`--vpi` with `--emit=exe`
is refused: both object-model hosts answer from compiler structures the program does not
have; `docs/notes/backend-lib.md` M3 says what it would take). Beyond that, the
differences from `--run` are listed with their reason: `tests/exe_vs_run.known` has no
executable entry, and `tools/conformance/known_via_exe.txt` one suite fixture (a 64-bit
integer case; the entry predates the compiled `Type::Long` of `backend-perf` M0 and was
not re-checked for this README).

### Contract library (`--emit=shared`, `--emit=lib`)

The device contract is VerA's, as C data and function pointers: `runtime/vams_model.h`
(`VAMS_ABI_VERSION` 17, `VAMS_CONTRACT_VERSION` `"vamsc-contract-0.17.0"`; a host accepts
a model only if the version string matches exactly). A library exports one
`vams_model_<module>` descriptor per model and the table `vams_models`; the contract's
functions are written once in `runtime/vams_device.c` (`libvamsdev.a`).

What exists.

* **Analog models**: unknowns (ports, internal nodes, branch flows, implicit unknowns)
  with natures' `abstol` and nodesets; typed parameters with ranges, string parameters,
  given flags; a card (`card_set`, `card_prepare`: type, range and shape checks, the
  compiled set-up code for dependent defaults) and instances (`instance_create`,
  `instance_set`, `instance_init`, `instance_rebind`); the node form with a sparse
  Jacobian and binding times, constant entries (`const_jacobian`); charge sites; limiting
  (`$limit`: `seed`, `limit_rhs`, `advance_iteration`, `check_convergence`); collapsible
  branches; state across accepted points (`init_state`, `update_state` with a retry time,
  `state_ctl` commit/revert); breakpoints and `$bound_step`; noise sources (`noise_psd`,
  `noise_probe`); AC stimuli and frequency-dependent terms (`ac_stim`, `ac_dyn`,
  `small_signal` when the small-signal kernel was built); op-vars; display text and a
  status latch (`$fatal`, `$finish`, ...); `batch_parallel` (the batch over a thread pool,
  `VAMS_THREADS`). `$mfactor` scales every row.
* **Verilog designs** (`vamsc design.v --emit=shared`): one model per top-level module,
  `vams_digital`: the design simulated as `--run` simulates it (`create`, `set`,
  `run_until`, `next_time`, `get`, `transcript`, `diagnostics`), plus a two-state SIMD
  batch of n copies of the design (`batch_init`, `batch_eval`; `batch_refused` says why a
  design cannot have one).
* **Split Verilog-AMS designs**: the analog models plus the digital half
  (`vams_library_mixed`).
* `--testbench-device` builds the library as the source's testbench sees it (structural
  `//! param` values, modules without contributions too), for `./model --device=lib:`.
* Checked: the C host `vamsc-contract-host` (`tests/host/contract_host.c`) loads a library
  and drives every concept; its `checks` action tests the contract against itself (the
  Jacobian against central differences, the resistive-only evaluation, constant entries,
  `$mfactor`, revert); the goldens in `tests/host/` pin the rest. `--device=lib:` runs
  every testbench of `tests/` and (with `run.py --via=lib`) of the suite.

What does not. The ABI is this project's own and versioned, not stable: no program
outside this tree uses it. In a library `ac_stim` is a small-signal source (0 in a
large-signal evaluation), unlike `--run`, which evaluates it as a value in an ac
analysis. A static library (`--emit=lib`) leaves the host to link `libvamsdev.a` and
`libvamssim.a`. Parameter descriptions and units are not in the tables; op-vars are the
variables the model keeps in its state.

### OSDI library (`--emit=osdi`)

    vamsc model.va --emit=osdi                 # model.osdi
    vamsc a.va b.va --emit=osdi -o lib.osdi    # every analog module of every input
    build/vamsc-osdi-host model.osdi --describe
    build/vamsc-osdi-host model.osdi a=0.9 --limit 3 --noise 1000

What exists. A shared library that exports the six OSDI 0.4 symbols (`OSDI_VERSION_MAJOR`,
`OSDI_VERSION_MINOR`, `OSDI_NUM_DESCRIPTORS`, `OSDI_DESCRIPTOR_SIZE`, `OSDI_DESCRIPTORS`,
`osdi_log`), plus `OSDI_LIM_TABLE` / `OSDI_LIM_TABLE_LEN` when a module limits, and hides
everything else; one descriptor of 360 bytes per analog module. OSDI is a client of the
contract (`runtime/vams_osdi.c`): a model blob holds a contract card, an instance blob a
contract instance. Every module the contract takes is an OSDI device, operators, events,
system tasks, `$limit` (through the limit table and the state vectors), noise sources,
collapsible pairs, op-vars, `$simparam`, `$mfactor` and the step bound included. The
evaluation with `CALC_OP` is taken as the accepted point (state committed, display text
sent to `osdi_log`). Checked by `vamsc-osdi-host` (`tests/host/osdi_host.c`: loads the
library with `dlopen`, drives it as a simulator does using only `runtime/osdi_0_4.h`,
compares residuals, charges and Jacobian with the interpreter or the node form, checks the
interface against itself) and by `--device=osdi:` over every testbench of `tests/`.

What OSDI cannot show (rules of the interface, each listed where it changes a transcript):
no event location inside a step (OSDI has no way to ask for a retry), `$final_step` never
true, no breakpoints but `bound_step_offset`, a new card restarts the device, no analysis
name and no `(at t = ...)` in messages, no domain errors (NaN, as a SPICE device gives
it), small-signal is G + jωC only (no stimulus; `absdelay`, `laplace_*`, `zi_*`, `idt` keep
their large-signal partials), no published `ddt` tolerances or descriptions of nets and
variables. Refused (`VA0902`): a net declared between two ports, a digital net, a split
mixed-signal design, `--freeze-params`. The full table is in `docs/notes/backend-lib.md`.

What does not exist, plainly:

* **Checked in ngspice 47 and against openvaf-r** (`docs/notes/real-models.md`,
  `tools/real_models.py`): 48 of 49 published compact-model sources compile (BSIM3/4/6, BSIM-BULK,
  -CMG, -IMG, -SOI, PSP102/103, HICUM/L2, MEXTRAM, HiSIM2/HV/SOTB, ASM-HEMT, MVSG, EKV, diodes). Their currents,
  charges, admittances and noise were compared at thousands of bias points and in op, dc, ac, noise and
  transient runs; every difference has its reason there, several are errors of openvaf-r.
* `runtime/osdi_0_4.h` was compared with the official header. ngspice 47 loads 0.3, 0.4 and
  0.5 libraries; `--osdi-version` chooses (default 0.4).
* In an OSDI ac analysis `absdelay`, `laplace_*` and `zi_*` keep their large-signal partials.

### RTLIL (`--emit=rtlil`)

    vamsc design.v --emit=rtlil              # RTLIL text on standard output
    vamsc design.v --emit=rtlil -o design.il # ... or in a file
    yosys -p 'read_rtlil design.il; synth; stat'

`src/rtlil/` writes the design as the simulator's own elaborator (`src/elab`) sees it: one
RTLIL module per module and parameter set (Yosys' `$paramod` names), finished cells
rather than `process` objects, so every cell has its own definition. It takes the synthesizable part of IEEE 1364-2005: vectors and
signedness, `case` in its three kinds, loops, functions and tasks, memories with initial
contents, latches, flip-flops with every reset and enable, tri-state, gates, UDPs,
generate, parameters, attributes, black boxes. What cannot be synthesised is refused by
name (`VA1600`) and then nothing is written; what is ignored warns (`-Wno-synth-...`,
`-Werror=synth-...`).

Checked with **Yosys 0.72** (`tools/rtlil_yosys.py`; `check.sh` runs it when `yosys` is on the
PATH or in `$YOSYS`): the directed tests and 100 random designs pass `hierarchy -check;
check -assert; synth`, 96 of the random ones are proven equal to Yosys' own reading of the source
(4 ran out of time). 1,000 random designs and an RV32I system agree with `--run`. Where Yosys departs from the
standard, vamsc follows the standard. Limits and the two known departures:
`docs/notes/rtlil.md`.

## Machine code (LLVM)

AMIR goes straight into LLVM IR in memory, is optimised and turned into object code in
the same process; there is no intermediate text and no C. The work is cut for speed
(`docs/notes/objcache.md`):

* **Units.** Models are grouped by the content of the unit, not by its number
  (`kUnitSize`, `boundaryAfter` in `src/driver/compilation.cpp`), so an edit moves only the
  unit it is in.
* **Partition.** The functions of a unit are written into small LLVM modules, tables apart
  from code (`src/backend/llvm_partition.cpp`); parts cut out of huge functions
  (`llvm_split.cpp`) are modules too. All of them go through one work queue without
  barriers (`base/work_queue.h`), each in its own `LLVMContext` (`llvm_compile.cpp`).
* **Object cache.** Every module, unit and link is stored under a BLAKE3 key of its bitcode
  and of everything else that shapes the result (LLVM, CPU, options, linker, runtime):
  `~/.cache/vamsc`, `--cache-dir`, `--no-cache`, `--cache-size` (1 GiB),
  `--cache-stats`, `--cache-verify` (`src/backend/object_cache.cpp`).
* **Link-time optimisation.** `--lto=auto` (default) inlines the run-time library into
  kernels that call it, by ThinLTO through `lld` (`link.cpp`; the run-time libraries exist
  as bitcode in `<build>/lto`); `all` and `off` are the other settings.
* **Equal components once.** A flattened circuit of many equal cells becomes one SIMD loop over a
  table of them (`src/backend/reroll.cpp`, `docs/notes/hir-flatten.md`).

The last step is the only one that leaves the process: `ar` for a static library, the C
compiler driver (`cc`, with `lld` when it is there) for everything else. Run-time archives
are looked for in `$VAMSC_RUNTIME_DIR`, else `--runtime-dir`, else the directory the
compiler was built in:

| Archive | Source | Linked into (`linkOutput`, `src/backend/link.cpp`) |
|---|---|---|
| `libvamsrt.a` | `runtime/vams_main.c` | executables (`main` of a model program) |
| `libvamstb.a` | `runtime/vams_tb.cpp`, `vams_tb_lib.cpp` | executables (taken only by a program that embeds a testbench) |
| `libvamsdev.a` | `runtime/vams_device.c`, `vams_batch.c`, `src/gm/` | executables, shared libraries, OSDI libraries |
| `libvamsosdi.a` | `runtime/vams_osdi.c` | OSDI libraries (`libvamssim.a` and `libvamsdev.a` with `--exclude-libs`: only OSDI's symbols are exported) |
| `libvamsdig.a` | `src/dig/`, parts of `src/elab/`, `runtime/vams_dig_*.cpp` | executables and shared libraries |
| `libvamssim.a` | `src/sim/` | executables, shared libraries, OSDI libraries (only the members referred to) |

A static library (`--emit=lib`) links nothing: its user links the archives.

The back end uses LLVM's **C API**, the one LLVM interface with a stable ABI, and asks the
loaded library for its version at run time. CMake takes the newest LLVM it finds
(`-DVAMS_LLVM_LIBRARY=` names another). What differs between versions is handled in one
place each: masked gather and scatter lost an argument (`maskedGather`, `llvm_unit.h`), the
branch opcodes changed in 23 (`wfv.cpp`), and **LLVM below 23 miscompiles a masked merge of
integer bits with AVX-512**: vamsc rewrites the pattern before code generation and scans
LTO links for it (`avoidMaskedMerge`; `docs/notes/llvm-masked-merge.md`). Headers are not
needed: `include/vams/backend/llvm_c.h` declares the functions used when
`<llvm-c/Core.h>` is not installed. `$VAMSC_LLVM_ARGS` hands LLVM its own options
(`-time-passes`).

**One math library** (`src/gm`, `src/backend/gm_ir.cpp`, `docs/notes/mathlib.md`). `exp`, `ln`,
`pow`, `sin` and 17 more exist once as templates that yield the scalar function, the vector
form of 2, 4 and 8 lanes and LLVM IR. The constant folder, the interpreter, every kernel
and the GPU use it, and nothing is fused by LLVM: a model computes the same bits on every
route and CPU. The largest error seen is below 0.81 ulp.

**GPU kernels** (`--gpu=nvptx64|amdgcn[:cpu]`, `src/backend/gpu_kernel.cpp`,
`docs/gpu/README.md`, `docs/notes/gpu.md`). The node form and `setup` of a model as PTX or
an AMD code object, embedded in the library beside the CPU code and described by
`vams_gpu_image`. A construct that cannot run there is refused by name (`VA0905`,
`VA0906`). The device code was compared bit for bit on the CPU; **no GPU has run it**.

What a library contains per analog module `m` (`runtime/vams_model.h`; `VAMS_ABI_VERSION`):

| Symbol | |
|---|---|
| `m_setup(P, temperature, cache)` | parameter- and temperature-only values (planned kernels; null for a CFG module) |
| `m_eval_nodes`, `m_eval_nodes_resist` | the node form: a residual and a charge per node, a sparse Jacobian; the resistive slice |
| `m_eval_nodes_batch(n, stride, ...)` | the node form for n instances as a struct of arrays |
| `m_eval_point` | one evaluation as the interpreter defines it (executables, or `--point-kernel`) |
| `m_eval_small_signal`, `m_eval_noise` | the ac and noise evaluations of the point form (when a testbench needs them, or `--small-signal`) |
| `m_param_setup` | the module's set-up code: dependent defaults and range checks at run time |
| `m_eval`, `m_eval_batch` | the branch form, only with `--branch-form` |
| `vams_model_m` | descriptor: names, counts, defaults, parameter types and ranges, the node table, the Jacobian pattern, the contract's tables and function pointers |
| `vams_models`, `vams_model_count` | every model in the library |

### Two families of kernels

A module gets **planned kernels** when it if-converts to one block, its `ddt`s are linear
in flow contributions and it uses no run-time call (`amirKernelGap` is empty): then
`setup` caches parameter-only values, the autodiff pass gives the Jacobian, the packer may
vectorise inside one instance, and the batch kernel puts one instance in each SIMD lane.
Every other module gets **CFG kernels**, compiled from its control-flow graph: loops,
memory variables, branch flows, keyed and port branches, indirect assignments, strings,
64-bit integers, and every call of the run-time library (`vams_env` carries the
operator states, the context and the outputs a host needs). Nodes of a CFG module: the
nets, then one per branch flow, then one implicit unknown per `ddt` that cannot be folded
into a node charge. Its batch kernel is SIMD when LLVM's loop vectoriser takes the lane
kernel (no loops) or through `vectorizeLaneKernel` (`wfv.cpp`: loops and flow probes under
per-lane masks), also for models with `$limit`, noise, `$simparam` and tasks (a lane that
prints or fails is replayed alone); operators with a history, `$table_model`, strings,
files and random numbers are evaluated one instance after the other. `--dump=kernel` says which family a module got and which batch.

### The node form, as a simulator sees it

* A node is a net, a branch flow or an implicit unknown. The first `num_terminals` nets
  are the ports, in port-list order (`VAMS_NODE_TERMINAL`).
* `RES[node]`: the current that flows out of the node into the device. `I(p, n) <+ i`
  adds `+i` to `RES[p]` and `-i` to `RES[n]`; ground has no row. A flow's row is its
  branch equation; a port flow's row is `x - RES[p]`.
* `CHG[node]`: the charge behind the node's `ddt` terms, same signs. The simulator
  differentiates: row k is `RES[k] + d/dt CHG[k] = 0`. No `DDT` goes in.
* `jac_entries[k] = {row, col, flags}`: the pairs that can be non-zero, sorted by row then
  column. `JR[k] = d RES[row] / d V[col]` (written only with `VAMS_JAC_RESIST`), `JQ[k]` the
  same for `CHG` (`VAMS_JAC_REACT`). Each part carries its binding time
  (`VAMS_TIME_CONST`, `_PARAM`, `_TEMP`, `_BIAS`); a part that is not `_BIAS` has the same
  value at every operating point.
* `eval_nodes_resist` evaluates only what `RES` and `JR` depend on.

The charge of a contribution is found by walking its value, `value = R + d/dt(Q)`:
`ddt(x)` gives `x`; sums, differences and negations combine charges; a factor that does not
depend on the bias moves under the derivative; `c ? u : v` with `c` free of `ddt` gives the
charge of the branch taken; anything else that reads a `ddt`-dependent value is not linear
(in the planned kernels the module then goes to the CFG kernels, which give that `ddt` an
implicit unknown). An RC ladder (`tests/backend/node_form_ladder.va`) under
`--dump=kernel`:

    node form: 10 Jacobian entries (10 resistive, none depends on the bias, 2 reactive, none depends on the bias)
      current into: a b n1 n2
      charge into: n1 n2
      (a, a)  resist:param
      ...
      (n1, n1)  resist:param  react:param

The branch form (`--branch-form`: `eval`, `eval_batch`, one value per contribution, dense
Jacobians, `DDT` in and `Q` out) is kept because the `check: backend` tests compare it with
the interpreter's per-contribution trace; no simulator interface uses it.

## VPI

A VPI application (IEEE 1364-2005 clauses 26-27, Verilog-AMS clauses 11-12) is C code built
as a shared library and loaded into `vamsc --run`:

    cc -shared -fPIC -I include/vams/vpi app.c -o app.so
    vamsc --run design.v --vpi=./app.so                         # repeatable
    vamsc --run design.va --vpi=./app.so --vpi-testbench=app.c   # the application's ` *! ` banner as the testbench

`vlog_startup_routines` run before elaboration (before semantic analysis for an analog
design: `loadVpiApplications`), so the system tasks and functions they register are known
to the elaborator and to sema. With an application loaded the transcript is written as it
happens, interleaved with the application's own output; an analog run's transcript goes to
standard error.

| Layer | Where | What |
|---|---|---|
| header | `include/vams/vpi/vpi_user.h` | Annex G (every constant, checked against the suite's table), the structures, every routine; the Verilog-AMS analog values, analog systf data, `acb*` reasons, analog object types |
| core | `src/vpi/vpi.cpp`, `vpi.h` | the C entry points (exported from `vamsc` through `vpi.dynlist`), `dlopen` of the applications, handles (`vpi::Obj`), the error status of `vpi_chk_error`, string buffers, callback and systf registration, iterators, mcds and printing |
| digital object model | `src/run/digital_vpi.cpp` (`Sim::VpiHost`) | scopes, declarations, arrays, bits, parameters, ports, primitives, UDP definitions, continuous assignments, processes, statements and expressions (bound on demand from the tree, `vpiDecompile` the source text), module paths and timing checks with their delays, attributes, drivers and loads; values in every format, scheduled puts, force/release; every callback of 27.33 including `cbStmt`, value change and the action callbacks; `vpi_control` including `vpiReset` (the run starts again from time 0) |
| analog object model | `src/vpi/analog_host.cpp` (`AnalogHost`) | instances, nets, ports, branches (declared and unnamed), natures and disciplines, analog processes, statements, contributions and expressions as written (the flattener keeps the source tree for it), quantities, `vpi_get_analog_value`, analog time, frequency (ac), `acb*` callbacks including `acbConvergenceTest` (a rejected step backs up), external hosts (`*! external`, `*! library`, `*! instances`) |
| mixed | `src/vpi/mixed_host.cpp` (`MixedHost`) | one host over both halves: a handle goes to the half that made it |
| analog system tasks and functions | `src/vpi/analog_systf.cpp` | `vpi_register_analog_systf`: sema binds the call (`Analyzer::userSystf`), the interpreter calls `calltf` at every evaluation, the partials an application declares (`derivtf`) enter the Jacobian |

Protected objects follow their envelope's `viewport` ([protected envelopes](#protected-envelopes)).

What does not exist: a compiled program cannot load an application (`--vpi` with
`--emit=exe` is refused; `docs/notes/backend-lib.md` M3 says what it would take);
`vpiReset` is refused in a compiled or a mixed-signal run; save/restart never happens
(`vpi_put_data` / `vpi_get_data` refuse outside its callbacks); `vpi_get_vlog_info`
names the product `vamsc`, where one suite application wants `VerA`. Details:
`docs/notes/digital-vpi.md`, `docs/notes/vpi-suite.md`.

## Protected envelopes

vamsc reads decryption envelopes (IEEE 1364-2005 clause 28, `` `pragma protect ``): it
decodes and decrypts their blocks with keys given on the command line, checks their
digests, and compiles the cleartext as if it were written where the envelope is.

    vamsc ip.v --run --protect-keys=keys.json        # JSON key profile, or lines `key <owner> <name> <hex>` / `iv <hex>`
    vamsc ip.v --protect-key=Vendor:k1=0123456789abcdef --protect-iv=1234567890abcdef

Implemented: encodings uuencode, base64, quoted-printable and raw; methods `des-cbc` and
`3des-cbc` with PKCS#7 padding; digests `sha1` and `md5`; key blocks (a session key under a
named key); nesting; scope and `reset` of the pragma values; licenses (always "not
licensed": `VA1507`); `viewport`. Keys reach vamsc only through the options; nothing is
built in. The cleartext stays hidden: the lexer does not tokenize encoded lines, the
cleartext lives in a virtual file marked protected, a diagnostic located in it keeps its
code but loses its text and points at `begin_protected`, every `--dump` but `tokens` is
refused (`VA1511`), and VPI reports `vpiIsProtected` and refuses values a viewport does not
allow. Not implemented: asymmetric methods (rsa, elgamal, pgp-rsa) and the optional ciphers
(aes, blowfish, ...): `VA1503`; vamsc does not encrypt (an encryption envelope is
`VA1509`). Message arguments of a diagnostic located in clear text can still name a
protected object. Details: `docs/notes/protect.md`.

## Performance

Three separate things are fast here: the compiler's own work (SIMD, threads, the cache), the
code it generates (vectors, one lane per instance, state in registers), and the run time
that code calls. The machine: 2 cores shared with other builds, an AVX-512 Xeon at 2.1 GHz;
timings move by 10 to 20 % there, so each figure is the best of several interleaved runs.

**Today** (December 2026, LLVM 23, one thread; `race/` = the harness described in
`docs/notes/digital-dod.md`, which compares the printed checksums):

| Compiled Verilog, million cycles per second | vamsc | Verilator 5.054 |
|---|---:|---:|
| one small pipelined CPU | 131 | 9.6 |
| 128 of them | 4.2 | 0.39 |
| 512 32-bit LFSRs | 42.7 | 1.5 |
| 128 FIFOs with memories | 9.8 | 0.32 |
| 128 chains of 96 tiny modules | 48.5 | 0.43 |
| 64 16-bit adders out of gates | 116 | 0.29 |

**These designs are ours, and the compiler was tuned on them. On designs it was not tuned for, Verilator still wins about as
often as it loses:** 80 designs and sizes (`tools/`, and Verilator's own small tests read in place), output read every cycle, one thread,
the faster of Verilator's g++ and clang++ builds: Verilator faster on 36, on 14 of them by more than 10 times; geometric mean of
the ratios 0.77 (December 24; the day before 59, 42 and 0.13). What is slowest: tri-state buses and latches, which still run
from the event queue (up to 500 times slower), value change dumps, wide multiplier arrays, an out-of-order core
(`docs/notes/digital-cover.md`).

About the table: all but the first are many copies of one block, which suits SIMD
lanes, and the bench reads its result at the end. With a bench that reads an output every
cycle vamsc is 7.6 (CPU), 4.5 (LFSRs) and 16 times (gates) faster. Verilator ran with a C++ driver,
`-O3 -march=native` (`-O1` for the gates, whose C++ did not compile in 50 minutes at `-O3`).

**Designs without equal parts** are compiled as a program of their own (`src/backend/digital_flow.cpp`): a hand-written
RV32I system runs at 24.5 M cycles/s against Verilator's 6.9 when read at the end and at 24.4 M against 8.1
when an output is read every cycle; an AES and SHA design at 17.5 M against 3.7 and 11.9 M against 3.0. A generated design of
60 different blocks runs at 10.4 M against 1.7 (read every cycle 6.4 M against 2.0), one of 250 (15,000 lines) at 0.75 M against 0.32.
(December 24, one thread, a machine with load 4 to 7, Verilator built with g++; again designs the compiler was tuned on.)

Building the program took vamsc 0.3 to 5.5 s, Verilator with g++ 26 to 117 s.

| Published compact models, against openvaf-r 0.4 | vamsc | openvaf-r |
|---|---:|---:|
| `--emit=osdi`, BSIM4, processor seconds | 3.5 | 9.4 |
| PSP103 | 3.5 | 8.5 |
| BSIM-CMG | 3.3 | 6.7 |
| HICUM/L2 | 1.1 | 1.6 |
| HiSIM2 | 7.9 | 7.6 |

vamsc needs less processor time on 17 of 19 models but uses one core for one model where openvaf-r uses both, so it is
first by the clock on 13 (measured before December 23).

One evaluation of the finished library, time against openvaf-r 0.4 (below 1 vamsc is faster; dc / transient; an otherwise idle
machine, medians of three processes in each order of the two libraries, December 24):

| | one instance | 1,024, one card and geometry | 1,024, each its own width and length | 1,024, each its own card |
|---|---:|---:|---:|---:|
| HiSIM2 | 0.39 / 0.39 | 0.40 / 0.40 | 0.41 / 0.41 | |
| BSIM-CMG | 0.61 / 0.58 | 0.62 / 0.63 | | 0.69 / 0.68 |
| PSP103 | 0.74 / 0.71 | 0.67 / 0.66 | 0.69 / 0.70 | 0.80 / 0.81 |
| BSIM-BULK | 0.70 / 0.66 | 0.72 / 0.70 | 0.77 / 0.76 | 0.77 / 0.77 |
| HICUM/L2 | 0.65 / 0.63 | 0.73 / 0.78 | | 0.78 / 0.84 |
| BSIM4 | 0.73 / 0.68 | 0.81 / 0.77 | 0.82 / 0.79 | 0.91 / 0.90 |
| BSIM3 | 0.78 / 0.76 | 0.86 / 0.84 | 0.98 / 0.92 | |
| CMC diode | 0.83 / 0.81 | 0.98 / 0.96 | | **1.05 / 1.03** |
| `diode` | 0.45 / 0.89 | 0.72 / 0.96 | | **1.12 / 1.49** |

The two diodes still lose when every instance has a card of its own: vamsc touches more cache lines per instance. openvaf-r's
simplifier changes HiSIM2's equations; it was built from a source rewritten to avoid that.
`docs/notes/osdi-speed.md`, `tools/osdi_compare.c --time`.

| Rebuilding 200 models (`--emit=shared`, 2 threads) | |
|---|---:|
| from nothing | 5.2 s |
| nothing changed | 0.15 s |
| one model's body changed | 0.31 s |

The rest of this chapter is the record of how it got there. Each table says which tree it
describes: *first skeleton* is commit `ff87768`; *from the notes* was measured by the branch
that made the change (`docs/notes/`), against that branch's own baseline.

`./check.sh` ends with a **speed gate** (`vamsc-bench --check tests/bench`): instructions
and allocations per stage on generated designs, LLVM instructions per kernel, instructions of
compiled digital programs. It fails on growth of more than 4 %. `vamsc-bench --source KIND:N[:CYCLES]`
prints the generated designs; `./model --bench N` times the kernels of an analog program.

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
  in 4096 slots instead of 512 (156 today). The lexer, the preprocessor, the parser and sema were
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
single file, the item tree, token resolution, elaboration, flattening and the mixed split
are serial.

Results never depend on the thread count: tasks write to their own slots, diagnostics
are merged in module order, interner ids are assigned in the serial token-resolution
pass, and the number of codegen units is fixed rather than derived from `-j`. A unit
test builds the same library with one and with four threads and compares the object
files byte for byte.

The pool hands out index chunks from one atomic counter. With the previous pool, which
took a lock per task, 5,000 module tasks of a few microseconds each gained almost
nothing from a second thread (lowering 8 %, the passes 15 %); now they gain 45 to 55 %
on a machine whose two hardware threads deliver about 1.8x at best.

### The back end's compile time

Code generation, not the compiler proper, is where compile time goes: at `-O2` LLVM takes
about 1,000 times longer per line than everything before it (*first skeleton*, 4,000
lines in 200 modules: `-O0` 0.86 s on one thread, 0.43 s on two; `-O2` 3.66 s and
1.89 s). It scales with cores (16 independent codegen units). Because the AMIR passes
have already done constant folding, CSE and dead-code elimination, `-O0` produced kernels
within measurement noise of `-O2` on the models tried, at under a quarter of the compile
time: `-O0` is the right setting for edit-compile-run loops.

What a default library contains matters too (*from the notes*, `abi-osdi`: 150 diode-like
modules, `--emit=lib -j 1`, CPU time, load about 2.5): the node form alone 0.32 s at
`-O0` and 1.55 s at `-O2`, the six kernels of `--branch-form` 0.42 s and 2.50 s. The
small-signal kernel is about as large as the node kernels together; generating it for
every model doubled the back end's time on `vamsc-bench` (`-O2`, 2.3 s to 4.3 s;
`backend-lib` M6), so it is built only when a testbench asks for an ac or noise analysis,
or with `--small-signal`.

**Flattened hierarchies** (*from the notes*, `backend-perf` M1). A flattened hierarchy is
one huge basic block, and LLVM's machine scheduler and instruction selection are
superlinear in the size of a block. Functions over 8,000 instructions now have their long
blocks cut into parts of 128 instructions (`src/backend/llvm_split.cpp`), compiled as up
to 8 modules of their own on the thread pool (the objects are byte-identical with `-j 1`
and `-j 2`). RC-diode ladder (`vamsc-bench --source ladder:N`), `vamsc l.va --emit=shared`,
wall time, load 1.0 to 1.2; *before* is the dev compiler of `2b9b368`:

| N cells | before | after, `-j 1` | after, `-j 2` |
|---|---|---|---|
| 200 | 2.66 s | 1.40 s | 0.98 s |
| 600 | 13.1 s | 6.54 s | 4.16 s |
| 1000 | 3.49 s (bodies over 16384 AMIR instructions were compiled `optnone`, machine code at `-O0`) | 8.72 s | 4.94 s |
| 2000 | 10.6 s (the same `-O0` path) | | 8.92 s |

The kernels the new compiler makes of the 1000-cell ladder are optimised: `eval_nodes`
25.0 µs before, 21.5 µs after (`./model --bench 3000`, best of 3, load 1.2). A body of
thousands of small blocks (no long run to cut, the suite's `sequential_ifs_10000.va`) keeps
the old treatment (`optnone`, 37 s before and after under load 5). Compiled Verilog shares
one body among the instances of a module (`Canon`, `backend-perf` M5): `vamsc --emit=exe`
of 512 LFSR instances went from 6.0 s to 0.35 s (Release, wall).


### Vector code in generated analog code

Planned kernels:

* **Batch kernels: every operation is a vector.** One device instance per SIMD lane, 2, 4
  or 8 instances per step (`--vector-width`, default the widest the CPU has). The body is
  the scalar kernel with a wider lane type; `if` has become `select` (if-conversion), and
  `exp`, `log`, `tanh`, `pow`, ... are the vector forms of vamsc's own math library.
* **Packing inside one instance, sparingly.** `planPacks` groups independent instructions
  of the same kind into vector instructions; `--pack=profitable` (default) keeps a pack
  only when `scalarCost * (lanes - 1) > kMoveCost * (inserts or shuffles) + kMoveCost * lanes`.
  In effect it packs calls into the vector math library and never adds, multiplies or
  divides: inside one instance the kernel is a chain of dependent steps, and two scalar
  divides in different chains overlap in the CPU where a packed one waits for both. The old
  rule, which packed divides, made scalar `eval` up to twice as slow (*from the notes*,
  `abi-osdi`: `osdi_diode.va` 26.0 → 13.2 ns per instance, `kernel_plan.va` 21.9 → 17.3).
  `--pack=all` packs everything, `--pack=off` nothing; `--dump=kernel` lists the packs.
* **Derivatives may be fused, values may not.** Instructions created by the autodiff pass
  carry `ir::kTangent` and get LLVM's `contract` flag, so the Jacobian uses `vfmadd` on a
  CPU with FMA; nothing the model itself defines does (`tests/backend/llvm_tangent_fma.va`
  pins the flags).
* **`setup`: what need not run per iteration.** Binding-time analysis tags every value as
  known at compile time, at set-up time (parameters, temperature) or per iteration.
  Compile-time values are folded by vamsc, set-up-time values computed once into a cache.
  `--freeze-params` makes parameters constants. `--fast-math` adds every LLVM fast-math
  flag, divides by set-up-time values through cached reciprocals, and lets the back end's
  simplifier fold `x * 0` without a proof (`tests/backend/fast_math_folds.va`).

*First skeleton*, a diode model (one `exp`, a conditional, a charge; 256 instances so that
all arrays stay in cache), nanoseconds per instance:

| | scalar `eval` | batch, 2 lanes | 4 lanes | 8 lanes |
|---|---|---|---|---|
| default | about 11 | 4.8 (2.1x) | 3.2 (4.0x) | 3.3 (3.3x) |
| `--fast-math` | about 11 | | 2.6 (4.7x) | 2.2 (5.0x) |
| `--no-vector-math`, 8 lanes | | | | 10.1 (1.2x) |

Most of the batch gain comes from the vector math library; 8 lanes did not beat 4 on this
divide-bound kernel until `--fast-math` turned the divides into multiplications; with
4,096 instances memory bandwidth, not arithmetic, was the limit (evaluate in cache-sized
blocks). The node kernels measured about 10 % slower than the branch ones on this model
(*from the notes*, `abi-osdi`, load 2.5: scalar 8.77 against 7.90 ns, batch 1.73 against
1.60), at the edge of what that measurement resolves.

CFG kernels (*from the notes*, `backend-lib` M7 and `backend-perf` M3, M8). A CFG module
without loops, flow probes or run-time calls gets its batch kernel as a loop over the
instances that LLVM's loop vectoriser turns into one instance per lane (`cfgLanes`;
as measured then, with glibc's vector math): a diode with an `if`, `exp`,
`tanh` and a non-linear `ddt` went from 15.8 to 7.9 ns per instance (load 3.3 to 3.7). A
module with loops or flow probes gets `<m>_eval_nodes_simt` from `vectorizeLaneKernel`
(`src/backend/wfv.cpp`): W instances per call, every value a vector, each block under the
mask of the lanes that reach it, a loop running while some lane is in it; it is bit for bit
equal to the scalar kernel (checked with `memcmp` on 29, 37 and 64 instances). Release
build, `./model a=0.7 --bench 400000`, 256 instances, ns per instance, best of 3, load 2.1
to 2.6, `VAMSC_WFV=0` (the previous batch) against the default:

| model | previous batch | masked lanes |
|---|---|---|
| Newton `while` loop | 324 | 121 |
| flow probe | 17.2 | 7.8 |
| nested loops (`tests/backend/simt_loops.va`) | 648 | 420 |
| `for` loop of `pow` calls | 151 | 156 (noise; the dev build measured 97 against 139) |

The `pow` loop was the exception because math functions were called once per lane there. With
the math library of `docs/notes/mathlib.md`, whose vector forms compute the scalar form's bits,
it went from 230 to 31 ns per instance, a diode from 21 to 8.5; models with `$limit` or noise that
used to run one by one went from 290 to 28 ns (BJT) and from 387 to 30 (FET).

**Threads at run time** (`backend-perf` M3). `vams_contract.batch_parallel` runs
`eval_nodes_batch` over a pool of threads (chunks of whole vectors of at least 64
instances through one atomic counter; `VAMS_THREADS`); `./model --bench N --instances K
--threads T` times it. Diode (`tests/backend/osdi_diode.va`), 8192 instances, 2 threads
with the second core shared: 15.0 → 11.1 and 15.3 → 12.9 ns per instance in two runs. The
threaded batch equals one thread bit for bit (`tests/host/contract_{rc,diode}.cva`).

### Digital run time

**What runs a compiled design today** (`docs/notes/digital-dod.md`). `src/dig/plan.cpp` finds
the processes and assignments that need no event of their own and orders them; both `--run`
and compiled programs use that schedule. `src/backend/digital_cycle.cpp` then compiles the
clocked components it covers: instances of one shape are SIMD lanes, their state is a
structure of arrays kept in registers inside the loop, many clock cycles run in one call up to
the next thing anybody can observe, outputs nobody stores are computed when they are read, and a bench's own
loop is compiled together with the design. The kernels are two-state but exact: they are entered when no
x or z is left in a component's state and left before an operation that could create one.
Whatever does not fit (delays, force, VPI, dumps) runs on the event queue, with the same
results: `tools/digital_fuzz.py` compares random designs with `--run`, with the plain event
queue (`VAMSC_DIG_PLAN=0`) and with a model of the standard in Python
(`tools/verilog_model.py`).

**The event kernel itself** serves the rest, so earlier work went into the kernel (`src/dig`, *from the notes*, `backend-perf` M1, M4-M6): an event
queue without allocation per event or slot, drivers indexed by element, a net with one
strong driver takes the driver's value, plain continuous assignments write their planes
straight through (`FastAssign`), input ports connected to a whole net of their width are
one object with it (`Sim::collapseInputPorts`, IEEE 1364-2005 12.3.10), one compiled body
per module shared by its instances, instance storage as a structure of arrays. 512
instances of a 32-bit LFSR on one clock into a 512-element wire array, 2,000 cycles
(`vamsc-bench --source lfsr:512:2000`), Release, `./program` user time, best of 5
interleaved, load 2.1 to 2.6: **0.446 s before (Release of `1696b35`), 0.154 s after
(2.9x)**. `--run` runs the same kernel and gains with it.

**The two-state batch of a library model** (`backend-perf` M7). `vamsc --emit=shared
design.v` also generates n copies of the design in SIMD lanes (8 x i64 with AVX-512),
taken only when the result cannot depend on process order (`batch_refused` says why
not). `tests/host/digital_batch.cv`, 4,096 copies x 500 cycles, two evaluations per cycle,
best of 3: **15.95 ns per copy-cycle in the batch, 1,202 ns through the event-driven
model** (64 instances, `set` + `run_until`). The batch was checked against the
event-driven model on 300 copies x 200 cycles and on 233 random designs (0 differ).

## Compiler features and where they live

| Feature | How to use it | Where |
|---|---|---|
| Analog reference run | `--run` executes the file's `//!` testbench; `--param name=value` overrides a top parameter | `src/run/run.cpp`, `AmirDevice`, `AmirMachine`, `src/sim/runner.cpp` |
| Digital reference simulation | `--run design.v`, `+plusargs`, `--negative-timing`, `--libmap`, `--liblist`, `--std` | `src/elab/`, `src/run/digital_*`, `src/dig/` |
| Mixed-signal run | `--run design.vams` (split automatically) | `src/mixed/`, `src/sim/mixed_runner.cpp` |
| Hierarchy, paramsets, SPICE | automatic; `--dump=flat`; `//! spice` netlists | `src/hier/` |
| VPI | `--vpi=app.so` (repeatable), `--vpi-testbench=app.c` | `src/vpi/`, `src/run/digital_vpi.cpp` |
| Protected envelopes | `--protect-keys=<file>`, `--protect-key=`, `--protect-iv=` | `src/pp/protect.cpp`, `protect_crypto.cpp` |
| Executables, libraries | `--emit=exe\|lib\|shared\|osdi`, `-O0..3`, `--target-cpu`, `--codegen-units`, `--testbench-device`, `--point-kernel`, `--small-signal` | `src/backend/`, `src/driver/compilation.cpp` |
| Node form, point form, branch form | node form by default; `eval_point` in executables or with `--point-kernel`; `--branch-form` adds `eval`, `eval_batch` | `planNodeForm`, `cfg_kernel.cpp`, `compileModels` |
| OSDI 0.4 library | `--emit=osdi`; `--osdi-calc=flags\|all`; `build/vamsc-osdi-host` | `src/backend/osdi.cpp`, `runtime/vams_osdi.c`, `runtime/osdi_0_4.h` |
| Device contract | `--emit=shared`; `build/vamsc-contract-host` | `runtime/vams_model.h`, `runtime/vams_device.c` |
| Yosys RTLIL text | `--emit=rtlil` (standard output, or `-o`) | `src/rtlil/`; `tools/rtlil_check.py`, `tools/rtlil_yosys.py` |
| SIMD batch kernels | `<module>_eval_nodes_batch`; `--vector-width=2\|4\|8`, `--no-vector-math` | `KernelFn`, `cfgLanes`, `wfv.cpp` |
| Vector packing inside one instance | `--pack=profitable\|all\|off`; `--dump=kernel` shows the packs | `planPacks` in `src/ir/codegen_prep.cpp` |
| Compile-time / setup-time / run-time split | automatic; `--freeze-params`; `--fast-math` adds reciprocals | `bindingTimes`, `freezeParams`, `reciprocalDivisors` |
| Exact simplification; fused derivative arithmetic | automatic; `--fast-math` gives up both for the kernels | `AmirBuilder::simplified`, `AmirBuilder::facts`, `ir::kTangent`, `Unit::fp` |
| Incremental compilation | the object cache (always on); `--watch`, also with `--emit`; `IncrementalSession` as a library | `src/backend/object_cache.cpp`; `query/query_engine.h`, `src/driver/session.cpp` |
| GPU kernels | `--gpu=nvptx64\|amdgcn[:cpu]` | `src/backend/gpu_kernel.cpp` |
| Link-time optimisation | `--lto=auto\|all\|off`, `--linker` | `src/backend/link.cpp` |
| Parallel compilation | `-j N` (several inputs: one thread per unit; one input: sema, lowering, passes and code generation per module) | `base/thread_pool.h`, `runPipeline` |
| SIMD in the compiler | automatic, from the CPU; `--simd=scalar\|sse2\|avx2\|avx512` | `base/simd.h`, `simd/kernels.h`, `src/simd/` |
| Conformance measurement | `python3 tools/conformance/run.py --vamsc build/vamsc --suite <checkout>` | `tools/conformance/`, `docs/conformance/` |
| Diagnostics | human (coloured: `--color`, `NO_COLOR`), `--error-format=json\|short`; labels, notes, help, fix-its; macro back-traces, include chains, instantiation traces; "did you mean" | `src/diag/render.cpp`, `diag/diagnostic.h` |
| Long explanations | `--explain VA0310` | `docs/diag/`, embedded at build time |
| Warning control | `-Wno-<group>`, `-Werror`, `-Werror=<group>`, `-w`, `--error-limit=N` | `DiagOptions`; groups: `unused`, `macro-redefined`, `unsupported-directive`, `portability`, `no-top`, `digital`, `run`, `hierarchy`, `mixed`, `unregistered-systf` |
| Error recovery | automatic: one run reports all errors | lexer, `parser_impl.h` (`syncStatement`, `parser_sets`), poisoning in sema |
| Macros | `` `define `` (object- and function-like, the 1800 text forms), `-D` | `src/pp/preprocessor.cpp` |
| Language selection | extension, `-x`, aliases, `` `begin_keywords ``, `--std` | `base/language.h`, masks in the tables |
| Automatic differentiation | default pass; `--eval=…` shows its Jacobian; the interpreter and the CFG kernels differentiate on their own | `src/ir/autodiff.cpp`, `AmirMachine`, `CfgDeps` |
| IR verification | `--verify-each` (always on in tests) | `ir::verify`, `verifyAst` |
| Dumps | `--dump=tokens\|pp\|ast\|flat\|items\|hir\|consts\|elab\|amir\|kernel\|llvm\|llvm-opt`, `--dump-after=<pass>` | per stage (`kDumps`) |
| Timing and table sizes | `--time`, `--stats` | `runCompiler`, `statsReport` |

How incremental compilation behaves. Queries (`defs/queries.def`):

```
source(file) → tokens(file) → preprocessed(unit) → ast(unit) → item_tree(unit)
                                                      │
                                      globals(unit) ──┴→ module_hir(module) → module_amir(module)
                                                              │
                                                              └→ module_sig(module) → elaborate(unit)
                                                                 const_value(module, env) ┘
```

After an edit, a query re-runs only if something it read changed, and if its result has
the same fingerprint as before, everything downstream of it is left alone. The tests in
`tests/incremental/` pin the consequences: a comment edit re-lexes one file and stops; an
edit in one module's body recompiles that module only; a changed parameter default re-runs
elaboration; an edited header re-lexes only the header. A declaration added to one of 200
modules re-analyses that module and no other. `--watch` answers with diagnostics from the
queries for flat Verilog-A and runs the batch compile, whose unchanged units come from the
object cache, for `--emit`, `--run` and everything else; the digital path, the split and
the flattener are not queries.

## Build

    ./check.sh --dev      # Dev build (-O1) in build-dev/, then every check: the loop for changes
    ./check.sh            # Release build in build/, every check
    ./check.sh --sanitize # Debug + AddressSanitizer + UndefinedBehaviorSanitizer in build-sanitize/
    ./check.sh --bless    # also rewrite expectation files (review `git diff tests/`)
    VAMS_BUILD_DIR=build-clang CC=clang CXX=clang++ ./check.sh   # another compiler, its own directory
    ./build.sh            # no CMake: plain compiler invocations, output in build-plain/

* **CMake** with C++23. A *new* build directory uses **Ninja** when it is installed; an
  existing one keeps the generator it was made with (delete it once to switch).
* **lld** links the compiler and the test tools when the compiler accepts `-fuse-ld=lld`
  (`VAMS_LLD`, on by default); the run-time archives that generated programs link are
  plain C/C++ objects linked by `cc` and are unaffected.
* **The Dev build type** (`-O1`) compiles the large files about a third faster than the
  Release build's `-O3` (sema.cpp 11.5 s against 17.4 s when it was introduced) and gives a
  compiler fast enough for the tests: `./check.sh --dev` is the gate for every commit,
  the Release build is the main session's. Precompiled headers exist (`VAMS_PCH`) and are
  off: measured, they did not pay for themselves.
* `-Werror=switch` is load-bearing: exhaustive switches over the enums generated from the
  `.def` tables are how the build lists every place a new row must be handled.
* `CMakeLists.txt` refuses to configure when `vamssim` or `vamsdig` include a header they
  must not (the layering of [one implementation](#one-implementation-of-the-run-time)).
* A sanitizer build of vamsc links what it generates with the sanitizers too
  (`VAMS_SANITIZE_LINK`), so the run time of generated programs and libraries is checked.

Build time, measured at `9251d09` (a fresh `./check.sh --dev` in a new
worktree, Ninja and lld, 2 cores shared, load average 2.6 to 3.9): 159 build steps in
362 s wall; the slowest objects were `src/hier/flatten.cpp` (22 s), `cfg_kernel.cpp`,
`mixed/split.cpp`, `run/digital_vpi.cpp` and `driver/compilation.cpp` (about 14 s each).
The checks after the build took under a minute. With nothing to rebuild, `./check.sh
--dev` took 45 s on the `backend-perf` branch (`vamsc-test --exe-vs-run` runs its sources
on one thread per core; `VAMSC_TEST_JOBS` overrides).

Toolchains: GCC 13+ as is; Clang 19+ as is; Clang 17/18 with GCC's libstdc++ needs one flag
to see `<expected>`, which `CMakeLists.txt` adds. What was run with which is in
[Tests](#tests).

## Tests

`./check.sh` (or `--dev`) runs all of it: the unit tests, the data-driven suites, the
comparison of compiled programs and libraries with `--run`, the RTLIL checker, a fuzz smoke
run and the benchmark. `tests/README.md` describes every suite, how to write each kind of
test, `--bless`, and the checklist for a compiler change. The conformance suite is measured
separately ([next section](#conformance-suite)): it needs a checkout of the suite.

**What was run on this tree.** With LLVM 23.1.8, Release: the whole of `./check.sh` (225 unit tests, 475 data-driven
tests, `--exe-vs-run`: 377 programs and libraries print what `--run` prints, 0 differ, 6 known differences, 47 only compile; the RTLIL
checker, eight kinds of random digital designs, ngspice against closed forms, the speed gate) and the whole conformance suite with `--vpi-apps`. With LLVM 18, Dev:
`./check.sh --dev`, which adds the programs of `tests/lrm` (589 cases, each with an expected
value from the standard or a closed form) through every route, the RTLIL checker, the digital fuzzer
against the model of the standard, a parser fuzz run and the speed gate. LLVM 20 passed the
unit and data-driven tests on the branch that fixed the masked merge.

**What was not run on this tree**: Clang as the host compiler, `./build.sh`, and a complete
`./check.sh --sanitize` (a partial one, and 28,000 mutated inputs under it, passed:
`docs/notes/audit-2026-12.md`).

How the parts are tested:

* **The references check each other and are checked by hand and by the suite.** The
  interpreter's Jacobian is compared with finite differences and with the autodiff pass
  (`unittests/test_machine.cpp`, `check: numeric`); the 53 tests of `tests/run/` pin
  transcripts (analog, digital, mixed) whose values are checked by hand before blessing; the conformance suite
  judges both references on thousands of fixtures.
* **Compiled code is compared with the references, not with goldens.** `check: backend`
  drives both kernel families of a model next to `AmirMachine` through a static point,
  transient iterates and a second step (`kernelVsMachine`: the point form must give the
  same doubles, the node form the same values within 1e-9 of the terms), runs the planned
  scalar and batch kernels against the interpreter's trace, and runs the testbench
  executable against `vamsc --run` byte for byte. `--exe-vs-run` does that last part for
  every testbench through all three compiled routes.
* **The libraries are driven by C hosts that use only their headers**: `vamsc-osdi-host`
  (`check: osdi`), `vamsc-contract-host` (`tests/host/*.cva`, `.cv`). The checks were
  themselves checked once: with the sign of the charge flipped in the emitter, the
  node-form and OSDI tests failed (`docs/notes/abi-osdi.md`).
* **VPI applications** are built with `cc` and run in `vamsc --run` (`check: vpi`,
  `tests/vpi/`).
* The simplifier is checked for exactness on 3,000 random programs at infinities, NaN and
  both zeros (`unittests/test_ir.cpp`); the cryptography of protected envelopes against
  published test vectors (`unittests/test_protect.cpp`); the four-state operators and
  formats against the tables of IEEE 1364-2005 (`test_logic.cpp`, `test_logic_format.cpp`);
  every SIMD kernel variant the machine can run against the scalar reference
  (`test_simd.cpp`).
* Not checked by anything independent: no simulator or synthesis tool is installed
  (ngspice, Yosys, Icarus Verilog, Verilator, OpenVAF), so the digital transcripts of
  `tests/run/` were verified by hand and against the suite, the RTLIL is compared with the
  cycle model, and the OSDI libraries with this project's own host.
  `tests/diff/run_external.sh` (a comparison with OpenVAF) skips when the tool is missing.
  AVX-512 kernels were exercised in the GCC build only, and nothing was run on a non-x86
  machine.

## Conformance suite

Where vamsc stands on the VAMS Conformance Suite, the yardstick for Verilog (IEEE
1364-2005), Verilog-A and Verilog-AMS (LRM 2023). `docs/conformance/README.md` has the
whole picture: how the suite states what it expects, how the runner judges, the score by
chapter, the gap list, and the fixtures still open with what each needs.

    SUITE=/path/to/vams-conformance-suite                     # a checkout of the suite (read only)
    python3 tools/conformance/run.py --vamsc build/vamsc --suite $SUITE --tsv out.tsv \
            --compare docs/conformance/baseline.tsv           # verdict changes by fixture name; exit 1 on a regression
    python3 tools/conformance/run.py --vamsc build/vamsc --suite $SUITE --filter ch04_expressions
    python3 tools/conformance/run.py ... --via=exe            # judge analog fixtures through the compiled program
    python3 tools/conformance/run.py ... --via=lib            #   ... through the contract library (--device=lib:)
    python3 tools/conformance/run.py ... --via=osdi           #   ... through the OSDI library (--device=osdi:)
    python3 tools/conformance/run.py ... --compare-via --via=exe --known tools/conformance/known_via_exe.txt
                                                              # every fixture through --run, then every accepted one
                                                              # again --via; lists the fixtures whose verdict differs
    python3 tools/conformance/run.py ... --vpi-apps --filter verilog/pli    # also build and run the VPI applications
    python3 tools/conformance/selftest.py                     # after any change to run.py or report.py

`run.py` uses only the Python standard library, reads the suite and writes nothing into it
(every fixture runs in a scratch directory under `--timeout` and `--mem-mib`). Compare runs
by fixture name (`--compare`), never by count. `--vpi-apps` builds the suite's `.c`
applications with the system C compiler and loads them into `vamsc --run`: that executes
untrusted code, so it is opt-in, never part of `check.sh`, and each application runs in a
scratch directory without a network (`unshare -n`; run.py refuses `--vpi-apps` where it
cannot make one). To move the baseline after a compiler change, review the `--compare`
output, then write `docs/conformance/baseline.tsv` with `--tsv` and regenerate the report
with `tools/conformance/report.py` (the exact lines are in `docs/conformance/README.md`);
in a branch, leave `baseline.tsv` and `gaps.tsv` to the main session.

**The score** (`docs/conformance/baseline.tsv`, made with `--vpi-apps`; `tests/` of the
suite, without the external manifests):

| Language | Fixtures | Pass | Accepted, not verified | Rejected, not verified | Fail |
|---|---:|---:|---:|---:|---:|
| Verilog | 1,274 | **1,273** | 0 | 0 | 1 |
| Verilog-A | 2,065 | **2,043** | 0 | 6 | 16 |
| Verilog-AMS | 739 | **729** | 7 | 0 | 3 |

(1,110 SPICE decks are netlists for a simulator, not input of a compiler.) No fixture crashes
vamsc, hangs it or produces an internal error.

**Beyond the suite.** The score no longer finds bugs, so both standards were gone through
clause by clause with tests of our own: `docs/conformance/ieee1364-audit.md` and
`vams-audit.md` list the rules checked, the deviations found and fixed (dozens, several of them
silent wrong results), and what is open.

**Stricter than the suite's own harness.** `Pass` is the only column that is a pass. A
rejection test passes only if vamsc refuses it *and* accepts the legal twin the fixture
names (`//! neighbour`), with a first diagnostic that is not "not implemented". 316 fixtures
name no twin; for them `docs/conformance/reasons.tsv` states the rule that is broken, the
diagnostic and line expected, and the smallest edit that makes the source legal, and `run.py`
checks all of it. That table is ours, not the suite's: the runner counts those passes apart. The
suite's harness counts every refusal of a rejection test as a pass.

What the score does and does not say:

* **It is measured on `--run`**: the analog interpreter under vamssim's runner, the
  digital simulator, the mixed-signal runner. The compiled routes are measured by
  `--via=exe|lib|osdi`, and `--compare-via` lists every fixture whose verdict differs from
  `--run`'s. The comparisons the notes record found no difference beyond the known lists
  (`backend-lib` M6: Verilog-A through exe and lib, 1,252 fixtures run again; through OSDI
  only the listed OSDI rules; `backend-perf` M4-M6: all Verilog and Verilog-AMS fixtures
  through exe). The known lists today: `known_via_exe.txt` 1 fixture,
  `known_via_lib.txt` none, `known_via_osdi.txt` 47 (OSDI cannot locate events, has no
  domain errors, no analysis name, no `$final_step`, no small-signal sources, no digital
  nets: `docs/notes/backend-lib.md`). Those runs were not repeated for this README.
* **Fixtures that pin a VerA limit are not mirrored.** Some rejection fixtures expect a
  refusal that their own header calls a limit of VerA (the reference compiler), not a rule
  of the language (an effectful `timer` argument, `$clog2` of wide arithmetic, `%s` of a
  64-bit value, a probe in a continuous assignment, ...). vamsc gives such a source its
  LRM meaning and the suite counts a failure; that is intended. The same holds for the few
  fixtures that contradict the LRM or another fixture, and for the testbench directives
  that assert VerA's device contract (`//! limit`, `//! seed`: status 77). Each is listed
  with its reason in `docs/conformance/README.md`; a new entry needs the clause that
  justifies it.
* **What is still open**: every failing fixture is explained in `docs/conformance/README.md`: it pins a
  limit of VerA, contradicts the LRM, or wants VerA's name printed; six refusals cannot be
  tied to a rule of the standard (two of them are vamsc's own 64-bit limit of analog integers).
* The suite's external manifests (2,771 more rows) were not run: their sources are git
  submodules that are empty in the checkout.

## Conformance with the research report

The skeleton follows the architecture recommended in the research report (data-oriented
batch core, coarse query layer on top, single-source tables, rustc-style diagnostics and
UI tests, OpenVAF-shaped analog pipeline). Checked item by item:

| Report recommendation | Status |
|---|---|
| Pipeline: source manager → lexer → preprocessor → parser → SoA AST → item tree → elaboration with a constant evaluator → sema/HIR → AMIR → autodiff → Jacobian; DMIR for digital; C back end; a printer for every layer | **As recommended**, except the back end: machine code through LLVM instead of C text, at your request. Added since: hierarchy flattening and the mixed-signal split right after parsing, and a language-neutral elaborator shared by the digital simulator, the flattener and connect-module insertion. **Differs** for digital: Verilog is simulated and compiled from the elaborated design by an event-driven kernel, not through DMIR (DMIR remains for the two-state cycle model and RTLIL). |
| Two mid-level IRs sharing ids, verifier and dataflow framework | **As recommended** (`ir/ir_core.h`, `ir/dataflow.h`). |
| IRs share the InternPool | **Differs.** AMIR keeps its constants in a per-module table so that modules lower in parallel without a lock. |
| `SourceLoc` = one u32 over all files, top bit = expansion entry, lazy line/column | **As recommended.** |
| Tokens as SoA `{kind, offset}`, 5 bytes, lengths recomputed; trivia in a side table | **As recommended** for comments. Directive records are not kept. |
| AST as SoA `{tag, main_token, lhs, rhs}` + `extra`, 13 bytes; typed views; no lossless CST | **As recommended.** Ids are a typed wrapper struct rather than `enum class`. |
| String interner and InternPool for types, natures, disciplines, constants | **As recommended.** |
| Fixed 16-byte IR instruction, side table for locations, variadic operands in an extra array | **As recommended**, except that there is no extra array: three operand slots, and an argument list of any length is a chain of `arg` instructions (`calln`, `callop`, `systask`). Built-ins of class `Math`, the ones the planned kernels compile, are limited to two arguments (checked at compile time). |
| Bump arenas per unit and per thread | **Partly.** `Arena` exists and backs the interner; parallel tasks own their output tables instead of per-thread arenas. |
| Lexer: 256-entry character table, keyword perfect hash from `tokens.def` with a version mask, scale factors lexed, value parsing deferred | **As recommended.** The mask is per language; per-version masks are not split out. |
| Preprocessor as a pull-based layer | **Differs.** It materialises the token stream: that keeps the SoA arrays, lets raw tokens be cached per file, and makes `--dump=pp` trivial. Macro bodies as token arrays, expansion records, include locations: as recommended. |
| Hand-written recursive descent + precedence table from `operators.def`; recovery on follow sets with Error nodes and "missing" tokens | **As recommended**, except a missing token is reported with a fix-it rather than inserted into the tree. |
| Content hash per file; stable ids from (file, item path); item tree as firewall | **As recommended.** |
| Query engine: memo of value, fingerprint, dependencies, revision; early cut-off; in memory; `serialize()` hook | **As recommended.** |
| Queries `source, tokens, ast, item_tree, module_sig, const_value, module_hir, module_amir, elaborate` | **As recommended**, plus `preprocessed`, `globals`. `const_value` is keyed by (module, parameter environment) and returns all of the module's parameters; `elaborate` is keyed by unit. |
| Batch mode as a straight line over the same functions | **As recommended.** |
| Threading: parallel per file, sequential elaboration, parallel per module; work-stealing pool; diagnostics sorted | **As recommended** in effect. Units compile in parallel; within a unit, semantic analysis, lowering, passes and code generation run per module. Names and literals are resolved in one serial pass first, so the interners are read-only while modules are analysed and ids never depend on scheduling. The pool hands out index chunks from one atomic counter rather than stealing. |
| Diagnostics: `diagnostics.def`, `docs/diag/<code>.md` compiled in, structured object with labels/notes/help/fix-its + applicability, automatic macro and instantiation traces; human, JSON, terse renderers; warning groups; error limit; poisoning | **As recommended**, plus colour. |
| Feature checklist over `.def` tables with exhaustive switches | **As recommended**; see [Where to change what](#where-to-change-what). Derivative rules live in an exhaustive switch rather than in a `builtins.def` column. |
| Test tree `lexer preproc parser sema consteval hir amir dmir autodiff incremental driver diff fuzz bench` + `unittests` | **As recommended** (`dmir` went with the old two-state path), plus `backend`, `run`, `rtlil`, `host`, `hier`, `mixed` and `vpi`. |
| One runner with `//@` directives, revisions, path normalisation, `--bless`; precise and exhaustive `//~` annotations; FileCheck-style IR checks; verifier after every pass | **As recommended.** |
| Differential tests against OpenVAF and Gnucap | **Partly.** In-tree: both kernel families vs the interpreter; executables, contract libraries and OSDI libraries vs `vamsc --run`, byte for byte; RTLIL vs the two-state cycle model. External: the VAMS Conformance Suite, on `--run` and through the compiled routes; an accept/reject comparison with OpenVAF, which was never run (not installed). |
| libFuzzer targets for lexer, preprocessor, parser, full front end | **As recommended**: `vamsc-fuzz-lex`, `-pp`, `-parse`, `-full` from one source file, plus `vamsc-fuzz`, where the input picks the stage. |
| Benchmarks on generated sources, per stage, lines/s and memory, CI gate | **As recommended.** Memory is reported as peak RSS for the run plus the size of each stage's tables, not as RSS per stage. |
| Unit tests with GoogleTest/doctest | **Differs.** A one-header harness (`unittests/ut.h`), so nothing has to be fetched. |
| Test reduction with cvise | **As recommended** (`tools/reduce/interesting.sh`). |
| C++17 with stand-ins for C++20 features | **Superseded:** C++23, at your request. |

Not built, as the report advised leaving for later: on-disk incremental cache, in-place
binary patching, MLIR export, a language server (the session is its core). The LLVM back
end, which the report also deferred, is built, and so are the OSDI 0.4 library and the
device-contract library, which no simulator has loaded yet.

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

Toolchains: see [Build](#build).
## Limits and roadmap

Stated first, because everything else is read in their light:

* **Few external tools have checked any output.** Verilator 5.054 prints the same checksums
  as compiled Verilog on the benchmark designs. ngspice 47 runs published compact models compiled by vamsc,
  Yosys 0.72 synthesises the RTLIL. No GPU ran a kernel, no simulator a contract library ([Outputs](#outputs-what-each-does-and-does-not-do)).
* **OSDI cannot carry everything a testbench asks** (event location, `$final_step`,
  analysis names, domain errors, small-signal sources, digital nets): 47 suite fixtures
  differ through `--device=osdi` for these reasons, and the libraries' `ac_stim` is a
  small-signal source where `--run` evaluates a value.
* **A compiled program cannot load a VPI application.**

Language (each is refused with a diagnostic or listed as a known difference, never
miscompiled; `docs/conformance/README.md` names the fixture behind each):

* The geometry system parameters (`$xposition`, `$angle`, `$hflip`, `$vflip`) as defparam
  and paramset targets and through aliases; `$analog_node_alias` re-resolved when a sweep
  changes the path parameter; connect-module insertion per element of an array of
  paramset instances or of gates; an out-of-context declaration below a port changing the
  discipline above it; a vector port whose bits connect to different nets used whole in an
  analog hierarchy (`VA1300`).
* Mixed signal: explicit D2A events in region 1b (LRM 8.5.3.6); one file-descriptor table
  shared by the analog and the digital half; analog event arrays per element.
* An unsigned value wider than 64 bits whose bit 63 is set (`VA0902`).
* Protected envelopes: no asymmetric methods and no optional ciphers (`VA1503`); vamsc
  does not encrypt.

Run time:

* The analog runner is an oracle, not a production simulator: dense LU, no truncation-error
  step control (the testbench's grid, refined at events and breakpoints), no noise
  analysis that solves for output noise (`//! noise` checks the generators), and
  `//! limit`, `//! seed` (VerA's device contract) and `qsite` end with status 77.
* Digital kernels do not cover designs under VPI, force or dumps, and x that stays in the state; those
  run on the event queue.
* Analog batch kernels evaluate models with operator histories, `$table_model`, strings,
  files or random numbers one instance after the other.
* The scalar kernels, what OSDI and SPICE hosts call, do 9 to 16 % of their arithmetic in
  vectors (`docs/notes/mathlib.md`, "the speed list").

Compiler:

* `--eval` prints the Jacobian of the autodiff pass, which emits no derivative through a
  `calln` or `callop`: for `I(a,b) <+ sinh(V(a,b)) + 2 * V(a,b)` it prints `d/dV(a) = 2`
  (checked for this README). `--run`, the interpreter, and the CFG kernels differentiate
  on their own and are right.
* `--passes=...,if-convert` on a module with memory variables crashes (checked for this
  README on `tests/run/retained_variable.va`): `runIfConvert` builds its module by hand and
  does not copy the whole header. The back end never runs if-conversion on such a module
  (it goes to the CFG kernels), so only an explicit `--passes` reaches this.
* The planned packer's cost model is a per-op constant with every lane assumed extracted,
  and it does not pack comparisons or `select`.
* What is still not exact: `--fast-math` gives up exactness by design; a constant domain error (`ln(-1.0)`) folds to NaN instead of being diagnosed.
* Every instance is still flattened by copying its tokens and parsing them again
  (`docs/notes/hir-flatten.md` has the design of templates).
* Only the host CPU and the two GPU targets can be compiled for.
* Loose ends the documentation cannot fix: `vamsc --version` still says "(skeleton)";
  `--help` describes `--emit=exe` as "an executable that evaluates the top module" and
  `--run` as running "on the reference interpreter" (both now do more), does not list
  `--vpi-testbench` or `--keep-trivia`, and says RTLIL goes to `<name>.il` (it goes to
  standard output without `-o`); the header comment of `defs/digital_systf.def` points to
  `Sim::execSysTask` in `src/run/digital_systf.cpp` (now `Kernel::execSysTask`,
  `src/dig/systf.cpp`); the comment of the `MathN` class in `defs/builtins.def` says the
  class is the interpreter's only (the CFG kernels compile it); `VAMS_CONTRACT_VERSION`
  stayed `0.12.0` when `VAMS_ABI_VERSION` became 13.

Suggested order of work:

1. Run what could not be run: a GPU; Clang and the sanitizers on the current tree.
2. The open lists of the two audits (`docs/conformance/`).
3. Speed: scalar kernels in vectors, large designs without equal instances against Verilator.
4. VPI in compiled programs (an image of the object model; `docs/notes/backend-lib.md` M3).
5. Hierarchies as templates; an on-disk query cache; a language server.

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
