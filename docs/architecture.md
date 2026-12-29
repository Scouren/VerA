# Architecture and design rules

For somebody who will change vamsc. The README has the picture; this file has the reasons.

## Three languages, one front end

Verilog-AMS is the superset; Verilog and Verilog-A are two different subsets of it. So there is one lexer, one preprocessor and one parser, and a bit mask says which
language has what: every keyword in `tokens.def`, every syntax node in `ast_nodes.def`, every function in `builtins.def`. A digital construct in a `.va` file is
parsed and reported as `VA0207`, not as a syntax error. After the parser the language decides the way:

* **Verilog** goes to the elaborator and the event kernel ([digital.md](digital.md)).
* **Verilog-A** is flattened, analysed and lowered to AMIR ([analog.md](analog.md)).
* **Verilog-AMS with digital behaviour** is split into one of each ([mixed.md](mixed.md)).

`runFrontEnd` (`src/driver/front_end.cpp`) is the real order of the analog stages, `compileInputs` (`src/driver/compilation.cpp`) the choice of the way.

## The rules

**1. A run-time meaning is written once.** Analog operators, events, system tasks, files, random numbers and the testbench runner live in `src/sim` (library
`vamssim`), the digital kernel in `src/dig`. The interpreter, generated programs and libraries call them. Generated code may compute arithmetic itself; it may not
repeat a rule. So a fix there fixes `--run`, programs and both libraries at once. CMake refuses to configure if `vamssim` or `vamsdig` include a header of the
compiler.

**2. Compiled code prints what the reference prints.** `vamsc --run` defines the meaning; every testbench in `tests/` goes through the program and both libraries too
and is compared byte for byte (`vamsc-test --exe-vs-run`). A difference is a bug, or a rule of an interface, and then it stands with its reason in
`tests/exe_vs_run.known`; a listed source that agrees again fails the check, so the list cannot go stale.

**3. The optimiser does not change what a model computes.** A rewrite in `AmirBuilder::simplified` (`src/ir/amir.cpp`) must give the interpreter's bits for every input, with
infinities, NaN and -0:

| Rewrite | When |
|---|---|
| operations on constants | always, with the interpreter's own functions |
| `x*1`, `x/1`, `pow(x,1)`, `x-0`, `-(-x)`, `select` with equal arms | always |
| `x+0` → `x` | with a proof that x is not -0 (`AmirBuilder::facts`) |
| `x*0` → 0 | with a proof that x is finite and not negative |
| `x-x`, `x/x`, `0/x`, `x==x` | never |

Only `--fast-math` waives the proofs, and only for the kernels.

**4. Hot data is flat arrays of small structs, referred to by 32-bit ids.** A token has 5 bytes, a syntax node 13, a HIR expression 14, an IR instruction 16, a source
location 4 over all files (the top bit marks a macro expansion). `MultiArray` (`base/soa.h`) is struct-of-arrays in one allocation. Cold data uses `std::`
containers.

**5. What can be enumerated is a table.** The `.def` files in `include/vams/defs/` expand into enums and `constexpr` tables; `consteval` functions derive the keyword hash, the
operator table and the lookup maps, and a malformed table is a build error. Where a row needs code, the switch over its enum has no `default` and the build uses
`-Werror=switch`: adding a row makes the compiler list the places.

**6. Diagnostics cost nothing until they are printed.** One stores ids of tokens; line, column, snippet and macro back-trace are computed when it is rendered. A stage does
not stop at its first error, and one mistake is reported once.

**7. Stages are functions of one module.** Sema, lowering and the passes touch nothing else, so modules go through in parallel with equal output for any `-j`, and
a session can remember results per module.

**8. Legality comes with the feature.** The conformance suite has about 1,400 sources that must be refused.

## The analog pipeline

```
 tokens ─ parser ─ Ast ─ src/hier ─ parser ─ Ast ─ src/sema ─ HIR ─ src/lower ─ AMIR ─┬─ AmirMachine (--run)
          5 B      13 B  flat module        13 B  resolved,       SSA, control-      └─ simplify, autodiff, dce ─ src/backend
                                                  typed           flow graph, 16 B       (passes.def)
```

HIR (`include/vams/sema/hir.h`) is one module with names resolved, types known and constants evaluated. AMIR (`include/vams/ir/amir.h`) has one instruction set (`amir_ops.def`) for arithmetic,
contributions, probes, memory variables (variables that keep their value from point to point) and calls of the run time (`calln`, `callop`, `systask`), and the code that evaluates
dependent parameter defaults and ranges. `dce` never removes an operation that can fail at run time.

The interpreter reads AMIR as lowering made it, and has derivatives of its own. So the simplifier, the autodiff pass and the kernels can each be compared with something
that does not depend on them.

## Batch, session, cache

One compile calls the stage functions in a straight line. `--watch` keeps an `IncrementalSession` (`src/driver/session.cpp`) that wraps the same functions as queries
(`queries.def`): after an edit a query runs again only if something it read changed, and if its result has the same fingerprint everything behind it is left alone. A
comment edit lexes one file and stops; an edit in one module's body compiles that module. The rule that keeps it correct: **the fingerprint covers everything a consumer can see in the
value, including the token positions its diagnostics point to.** The digital path, the split and the flattener are no queries; for `--emit` and `--run` a session
compiles as a batch and the object cache supplies what did not change.

## Threads

Several inputs: one unit per thread. Within a unit sema, lowering, passes and code generation run one task per module; the rest is serial. Results never depend on the number of threads:
tasks write to their own slots, ids are assigned before the modules are analysed, and diagnostics are merged in module order.

## SIMD in the compiler

Bulk loops over buffers are in `src/simd/kernels.cpp`, compiled once per instruction set and chosen at start-up (`--simd=`, `$VAMSC_SIMD`). That file may include only
`<experimental/simd>` and C headers: a shared inline function compiled for AVX-512 could otherwise be linked into code for another CPU. Used in place: `FlatIndex`
(`base/flat_index.h`), the hash table behind interning and value numbering. The lexer turns text into bitmaps first and then walks the bits of token starts.

## Choices where goals conflict

| Conflict | Choice |
|---|---|
| reuse between builds or raw batch speed | the same functions; memory only in a session |
| a lossless syntax tree or a compact one | compact |
| one IR or several | analog designs have AMIR; digital ones are tables of the kernel, whose rules are the standard's own |
| a separate elaborator per use | `src/elab` is one, for the simulator, RTLIL, the flattener and connect modules; `src/sema/elaborate.cpp` only shows an unflattened analog hierarchy (`--dump=elab`) |
| LLVM IR as text or in memory | in memory, through the C API; no C text in between |
