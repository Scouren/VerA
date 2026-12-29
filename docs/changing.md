# How to change what

One worked order per kind of change: the files in the order you touch them, what the build forces you to do, and the tests to add. The README has the short table.
`grep -rn EXTEND src include runtime` lists the marked places. Three rules run through all of it:

* **The reference first.** A new construct gets its meaning in the interpreter, `vamssim` or the digital kernel, with a transcript in `tests/run/` checked by hand.
  Compiled code follows; until it can, the back end refuses by name (`cfgKernelGap`, `VA0902`).
* **A run-time meaning is written once** ([architecture.md](architecture.md), rule 1).
* **Legality comes with the feature**, or a program that used to be refused becomes accepted.

Then `./check.sh --dev`. `tests/README.md` says how to write each kind of test.

## The source language

### A keyword, an operator, a directive

1. `include/vams/defs/tokens.def`: `KEYWORD(Name, "spelling", mask)`, `PUNCT(...)` or `DIRECTIVE(...)`. Hash and longest-match table are derived; the build fails with a message if no
   hash seed fits (`kKeywordTableSize`, `lex/token.h`). `TokenKind` is one byte and about 30 of 256 kinds are left, so functions are rows of `builtins.def`, not keywords.
2. An operator: also `operators.def` (precedence, associativity, the HIR operation). Digital code binds tokens itself (`src/elab/bind_operators.cpp`); analog
   typing is in `src/sema/expressions.cpp`.
3. A directive: a `case` in `Preprocessor::directive` (`src/pp/preprocessor.cpp`), its function in `src/pp/directives.cpp`. What it leaves for later stages is a mark in the token stream
   (`TokenStream::Mark`). `` `pragma protect ``: [protected.md](protected.md).

Tests: a line in `tests/lexer/basic.va`, an expression in `tests/parser/expressions.va`, `tests/preproc/`.

### Syntax

`src/parser` is one class (`parser_impl.h` says which file has which productions).

* A statement: a `case` in `parseStatementNoAttrs`; a module item: in `parseModuleItemNoAttrs`; an expression: `parsePrimary`, `parsePostfix`. The node: a row in
  `ast_nodes.def` with its shape and its languages, and `requireLang` where it starts.
* Two properties make error recovery end, and the fuzzer checks them: loops over statements stop at every block closer (`kBlockClosers`) and `parseStatement` never
  takes one; `parseModuleItem` always takes a token, except at `endmodule` or another top-level item.
* The shape of each node is described beside its row in `ast_nodes.def`; a parser golden (`--dump=ast`) shows it.

### A construct of Verilog

1. Declarations, hierarchy, parameters, generate, ports, configurations: `src/elab` (`elaborate.cpp` is the walk; `declarations.cpp`, `parameters.cpp`, `instances.cpp`, `generate.cpp`,
   `ports.cpp`, `names.cpp` its steps). An expression: its size and sign in `src/elab/bind.cpp` and its neighbours, its value in `src/elab/eval.cpp`.
2. A statement: `Sim::compileStmt` (`src/run/digital_stmt.cpp`) binds it into instructions (`SOp`, `include/vams/dig/kernel.h`); `src/dig/kernel.cpp` says what each does. Whatever is
   not the syntax tree belongs into `src/dig`.
3. Compiled programs need nothing more: what the generator does not know it hands to the kernel (`vd_step`, `vd_eval`). For speed: `src/backend/digital_code_body.cpp`, `digital_code_expr.cpp`.
4. RTLIL: `src/rtlil/stmt.cpp`, `expr.cpp`, or a refusal by name. VPI: see below.

Tests: `tests/run/*.v` (its program is compared by itself), `tests/lrm/` for rules, `tools/verilog_model.py` if random designs should use it.

### A construct of Verilog-A

1. `include/vams/sema/hir.h`: how it looks once resolved. `src/sema/hir.cpp` prints it.
2. `src/sema`: `expressions.cpp`, `statements.cpp` or `module.cpp`, with its rules (each with its clause in `docs/diag/`). Many constructs need no new operation: jumps, `disable`, `$monitor` and
   `analog initial` are ordinary HIR with hidden flags.
3. `src/lower/lower_amir.cpp`: the switch over statements is exhaustive. Variables that must keep a value live in memory (`ReadBeforeAssigned`, `src/lower/assigned.h`). An arm of a condition ends with
   `leaveArm`; `Lowering::ifElse` and `Lowering::diamond` are the models.
4. If it changes a module's interface: `interfaceFingerprint` (`src/sema/hir.cpp`), or incremental builds will not notice.
5. The flattener copies declarations in `src/hier/declarations.cpp` and names in `rewrite.cpp`. The splitter: `src/mixed/analog_program.cpp`, `digital_program.cpp`.

Tests: `tests/sema/` for errors, `tests/amir/` (FileCheck), a transcript in `tests/run/`, `tests/backend/` if the kernels needed code.

### A construct of Verilog-AMS

Which half it goes to: `src/mixed/modules.cpp`; the rules `VA14xx`: `rules.cpp`; a new link: both programs, `MixedLinks` (`include/vams/sim/mixed.h`), `src/sim/mixed_runner.cpp` and the plan in
`src/mixed/run.cpp`, which programs and libraries reuse. Disciplines and connect modules: `connect.cpp`, `connect_rules.cpp`. Tests: `tests/mixed/`. `VAMS_MIXED_DUMP=1` prints both programs.

### A diagnostic

1. `diagnostics.def`: one `DIAG` row, codes ascending and permanent. `00xx` lexer, `01xx` `11xx` preprocessor, `02xx` parser, `03xx` sema, `04xx` constants, `05xx` elaboration, `06xx` `07xx` the analog
   language, `08xx` IEEE 1364 rules, `09xx` IR and back end, `10xx` driver, `12xx` digital run time, `13xx` hierarchy, `14xx` mixed, `15xx` protected, `16xx` RTLIL. A warning names its group, which is all that
   `-Wno-GROUP` needs.
2. `docs/diag/<code>.md`: what `--explain` prints, with the clause of the rule. The build fails without it.
3. Report it with token spans, not positions: that keeps cached diagnostics valid and lets the flattener and the splitter point into the source.

## Functions and tasks

### An analog function or operator

`builtins.def`: name, arity, class, languages. The class decides the rest:

| Class | What it is | What to write |
|---|---|---|
| `Math` | a pure function of one or two reals | value in `evalBuiltin`, derivative in `builtinDerivative` (`src/ir/autodiff.cpp`) and, independently, in `builtinPartials` (`src/sema/builtins.cpp`; nothing forces this one), a template in `src/gm/gm_kernels.h` |
| `MathN` | a pure function of any arity | `evalBuiltinN`, `builtinPartials`; `cfgCallN` (`src/backend/kernel/gap.cpp`) |
| `AnalogOp`, `Event` | keeps state between points | the C function in `runtime/vams_sim.h` and `src/sim`, its row in `runtimeOp` (`include/vams/ir/runtime_calls.h`) |
| `SysFunc`, `Impure` | asks the simulator; has an effect | the same, `runtimeFn`; `callNNeedsEnv` if a kernel needs the context |
| `Noise` | a small-signal source | an auxiliary column of the node form (`CfgDeps::Aux`) |

Arguments that are not reals: `builtinArgKind`. A slope that can be infinite needs a guard (`finiteOrZero`). In digital code: `src/elab/analog_consts.cpp`, `bind_calls.cpp`. Tests: `tests/run/functions.va`, `operators.va`,
`events.va`, `filters.va` are the models; for `Math` also `tests/autodiff/nonlinear.va`; the error with `tools/measure/gm_ulp.c`.

### A system task

* **Analog**: a row in `systasks.def`; checks in `src/sema/system_tasks.cpp`; what it does in `src/sim/sys_tasks.cpp` and its row in `runtimeTask`. Text belongs to an evaluation and is committed with the point.
* **Digital**: a row in `digital_systf.def`; a pure function in `ExprEval::pureSysCall` (`src/elab/eval.cpp`), any other in `Kernel::evalSysCall`, a task in `Kernel::execSysTask` (`src/dig/systf.cpp`).
* A conversion of the formats: `src/sim/format.cpp` (analog), `logic_format.cpp` (four-state).

### A testbench line (`//! ...`)

`parseTestbench` (`src/sim/testbench.cpp`), a field of `Testbench`, its use in `src/sim/runner.cpp` and `mixed_runner.cpp`. If the device must answer something new: a member of `vams::Device`, in `AmirDevice` and in the three
compiled adapters `CompiledDevice` (`runtime/vams_tb.cpp`), `ContractDevice` and `OsdiDevice` (`runtime/vams_tb_lib.cpp`). An unhandled keyword is an error (status 2), or status 77 if the vocabulary has it.

### A VPI routine or object

Prototype and constants: `include/vams/vpi/vpi_user.h`. The routine: `src/vpi/vpi_routines.cpp` (exported through `vpi.dynlist`), which asks the host (`vpi::Host`). Digital objects: `Sim::VpiHost`, one file per subject
(`src/run/digital_vpi_*.cpp`); analog ones: `src/vpi/analog_*.cpp`. [vpi.md](vpi.md). Tests: `tests/vpi/`.

## The middle and the back

### An instruction of AMIR

1. `amir_ops.def`: a row with its operands and flags. Printer, verifier, value numbering and dead code follow.
2. Its value and derivative in `AmirMachine` (`src/ir/amir_eval.cpp`); arithmetic in `evalArith` (`src/ir/amir.cpp`), which the simplifier shares.
3. The kernels: what it depends on (`src/backend/kernel/deps.cpp`), its value and tangent (`instructions.cpp`), operation for operation as the interpreter.
4. A folding rule must be exact for every input. `simplifier_is_exact_for_infinities_nan_and_signed_zeros` tries 3,000 random programs: add the operation there.
5. An operation that can fail at run time is pinned (`runDce`, `src/ir/amir_passes.cpp`).

A HIR operation: a row in `hir_ops.def` and its compile-time value in `src/sema/const_eval.cpp`.

### A pass

A row in `passes.def` at its position; define `runNAME(AmirModule&, PassContext&)`. `rebuildAmir` (`src/ir/amir_rebuild.h`) emits a module again through the simplifying builder and keeps headers and flags; `runAutoDiff` is the model.
`--passes=`, `--dump-after=` and `--verify-each` know it from the table.

### The kernels

`src/backend/kernel` ([backend.md](backend.md)): `kernels.cpp` lists the variants, `setup_plan.cpp` what is computed once, `flow.cpp` branches and equations, `outputs.cpp` what is written, `batch.cpp` with `wfv.cpp` the lanes. A new
number for a host: a field of `vams_env` (null allowed) and its buffer. Every kernel is compared with the interpreter by `check: backend` and `vamsc-test --kernel-vs-machine FILE`.

### A field of the contract or of OSDI

1. `runtime/vams_model.h` and its mirror `emitDescriptor` (`src/backend/descriptor.cpp`): change both, and `VAMS_ABI_VERSION`, `VAMS_CONTRACT_VERSION`.
2. A function: `runtime/vams_device.c`; data per instance: `vams_dev_layout_of` (`runtime/vams_device.h`).
3. A line in the host `tests/host/contract_host.c` and in the adapter that uses it. Every golden in `tests/host/` prints the version, so all change.
4. OSDI: `runtime/vams_osdi.c`, the tables in `src/backend/osdi.cpp`, the callbacks in `osdi_callbacks.cpp`, the descriptor in `osdi_registry.cpp`.

### An output, an option, a dump

* An option: a row in the tables of `src/driver/options.cpp` (a flag or a value, with its check), a field of `Options` or `CodegenOptions`, a line of the help text. What contradicts what: `combinationProblem`. Test:
  `unittests/test_driver.cpp`.
* An output: `EmitKind`, the choice in `compileInputs` (`src/driver/compilation.cpp`), the file name and the link in `src/backend/link.cpp`.
* A stage: `stages.def`, `src/driver/front_end.cpp` and `session.cpp`. A dump: `kDumps` (`driver/options.h`). A source with protected text refuses every dump but `tokens`.
* An LLVM function without LLVM's headers: `include/vams/backend/llvm_c.h`. A processor: `src/backend/llvm_codegen.cpp`.

### RTLIL

`src/rtlil` ([rtlil.md](rtlil.md)). A new cell also needs its meaning in `tools/rtlil_model.py`, which the checker uses. Tests: a source in `tests/rtlil/` with a `// cosim:` line, `tools/rtlil_gen.py` for random designs.

## The machinery

* **A query**: a row in `queries.def`, a struct in `src/driver/session.cpp`; a script in `tests/incremental/` says what must run again.
* **A column of a table**: the `MultiArray` type and its enum; every `push` stops compiling until it has the column. Update the `static_assert` on bytes per row: a size change is a decision.
* **A SIMD kernel**: a field of `simd::Kernels`, `src/simd/kernels.cpp`, the scalar reference in `dispatch.cpp`, and `unittests/test_simd.cpp`.
* **A language or a standard**: `languages.def`, `base/language.h`, the masks in the tables; `Preprocessor::keywordSetRank`.
* **A check mode**: a function declared in `tools/vamsc-test/harness.h`, its line in `main.cpp`, its paragraph in `tests/README.md`.
* **A document**: `tools/check_docs.py` checks that what README.md and docs/ name exists.
