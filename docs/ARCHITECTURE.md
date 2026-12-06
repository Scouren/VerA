# Architecture

How the compiler is put together, who owns each table, and where a change
goes. `AGENTS.md`'s Layout section lists the files; `TESTING.md` lists the
oracles. The design follows the Zig compiler's: `Z:` below cites a file of
the pinned Zig source. History: `research/plan/transition.md` (the rules'
cards), and `old-final:lib/TODO.md` (the plan this file replaces).

## The pipeline

```
vams   lib/std/vams     preprocess, parse, AstGen       source text → Vir (one per unit)
sema   src/Sema         elaborate, lower                Vir → Zcu → Air + Air.Device, or std_sim.Program
Air    src/Air          Verify, Liveness, Setup, Float  Air → its analyses
codegen src/codegen     one backend per output          Air + analyses, or Program → text
link   src/link         spawns `zig`                    text → .so, .osdi, executable
```

A stage is a pure function of one input and writes one output. It reads no
file, spawns no thread and touches no other stage's tables. The spine,
`src/Compilation.zig`, is the only reader of files and the only owner of
threads: it queues the jobs, runs them in order and merges the diagnostics.

### The fixed order

`Compilation.Job`, run by `Compilation.runJob` and nowhere else:

```
read_inputs → spice → preprocess → astgen (one per unit, parallel) → sema_top (Sema.elaborate → Zcu)
analog : sema_analog (Sema.analyze → Air, Air.Device)
         → air_passes: Air.Verify.check          (safety builds; Z:Zcu/PerThread.zig:4788)
                       Air.Liveness.analyze      (core body, once)
                       Air.Setup                 (invariance: E0531, hoisting, $limit)
                       Air.Float.analyze         (Interval inside; verdict + its own Diag)
         → codegen(Backend, Input{air, ip, device, liveness, setup, verdict}) → link → run
digital: sema_digital (→ std_sim.Program) → codegen(.digital_exe | .digital_device | .rtlil) → link → run_digital
errors : getAllErrors = each stage's own diagnostics (preprocessor, spice, Vir.diag per unit, zcu.failed,
         float.diag, the spine's), merged in source order into one fresh bundle per call
```

Preprocessing is serial in command-line order: `` `define ``,
`` `timescale `` and `` `default_nettype `` carry from file to file
(IEEE 1364-2005 §19), so a compilation unit is not a file. Everything after
it runs per unit.

## Owners

One file writes each table; everyone else reads it.

| Table | Owner (the one writer) | Zig's |
|---|---|---|
| `Ast` | `lib/std/vams/Parse.zig` | `Parse.zig` |
| `Vir` (+ `Vir.diag`) | `lib/std/vams/AstGen.zig`; `Vir` exports its own iteration (`bodies`, `operands`) | `AstGen.zig` → `Zir.zig` |
| `SysFn.table` | `lib/std/vams/SysFn.zig` (`EnumArray`: a tag without a row does not compile) | `BuiltinFn.zig` |
| `Diag` | `Diag.Wip` appends; one dedupe key (`Wip.Key`) | `ErrorBundle.zig` |
| `InternPool`; `Type`, `Value` views over its `Index` | `src/InternPool.zig` | `InternPool.zig`, `Type.zig`, `Value.zig` |
| `Zcu` (`failed`) | `Sema.fail`, `failRule`, `failArg` | `Zcu.zig` |
| `Air`, `Air.Device` | `src/Sema.zig` and `src/Sema/<construct>.zig` | `Air.zig` |
| Air analyses | each pass returns its result and its own `Diag` | `Air/Liveness.zig` |
| `codegen.Backend` | `src/codegen.zig`: one enum, `generate` | `codegen.zig` |
| `link.Output` | the backend; `src/link.zig` imports no compiler module | `link.zig` |
| the job queue, the bundle | `src/Compilation.zig` | `Compilation.zig` |

Every IR (`Ast`, `Vir`, `Air`, `InternPool`, `Zcu`, `Air.Device`, `Diag`)
is a `MultiArrayList` plus `extra: []u32` and typed `enum(u32)` handles with
a `none` sentinel; the hot row types carry size asserts.

## The rules

`tools/layout.py` checks them in `check`. A rule not true yet is a
`pending <card>` line there, and a pending rule that passes fails the run.

| # | Rule | Check |
|---|---|---|
| RL1 | No two tracked paths differ only by case | fold and compare `git ls-files` |
| RL2 | Every tracked file of `src lib build tests tools` matches one row of the path table | unmatched path fails |
| RL3 | Imports follow `module_specs` order; a relative `@import` stays inside its owner's files | the build, and a resolve of every relative import |
| RL4 | `codegen` reads `sema` only as data: `sema.Zcu`, `sema.digital.{Lowered,Port,Vpi}`, `sema.Sema.{Analysis,Vpi,VpiAttr,Bind}` | any other `sema.` token under `src/codegen/` |
| RL5 | One Vir walker: payload reflection only in `lib/std/vams/Vir.zig` | grep |
| RL6 | One Air walker: operand enumeration only in `src/Air.zig` (`operands`, `bodies`) | operand loops outside `Air.zig` fail |
| RL7 | One diagnostics path: Sema reports through `Sema.fail*`; a pass returns its own `Diag`; `Diag.Wip` is built only in `lib/std/vams/`, `src/Compilation.zig`, `src/Air/Float*`, `src/vpi_host.zig` | grep |
| RL8 | One dedupe rule: `Wip.Key` | grep `dedupe` outside `Diag/Wip.zig` |
| RL9 | Passes run from `Compilation`'s `air_passes` job only | a pass entry called under `src/codegen/` or `src/Sema` |
| RL10 | One refusal path: a refused source is a coded diagnostic in the bundle | grep `not_built`; `error.Unsupported` only where it is mapped |
| RL11 | Tests of a public API live in `tests/unit/` | path regex |
| RL12 | No stale name of a deleted file, directory or step (`research/`, `CHANGELOG.md`, `TODO.md` excepted; `old-final:<path>` cites the tag) | regex |
| RL13 | Every `Air.Inst.Tag` and `SysFn.Tag` has its table rows and reaches the pass oracles | the compiler; the tag name-list test in `tests/air_passes.zig` |
| RL14 | One type system: a lowered value's type is a `Type`; `Sema.Ty` does not exist | grep |

Direction: a module imports only modules above it in `build/common.zig`'s
`module_specs`. `lib/` imports nothing from `src/`; `Air` imports no
`sema`; `codegen` reads `Air`, `Zcu` and `sema.digital`'s output types and
calls no Sema function.

## Where a change goes

| Change | Files, in order | Rule |
|---|---|---|
| New Air instruction | `src/Air.zig` `Inst.Tag` + its `tag_info` row; `Air/print.zig`; `Air/Verify.zig` (operand types); `Air/interp.zig` (the oracle's semantics); `Air/Interval.zig`; `Air/Float/{Walk,verdict}.zig`; `Air/Setup.zig`; `codegen/zig/Function.zig`; `codegen/verilog/sample.zig` or its refusal row; the producer in `src/Sema/<construct>.zig`; the generator in `tests/air_passes/` and `falsify.oracleSlice` | A payload over 8 bytes is an `extra` struct read by `extraData`. Prefer a `call` with a `SysFn.Tag` when the backends only render it |
| New check or diagnostic code | a `lib/std/vams/Diag/codes.zon` row (never renumber; the `key` names the clause); the check in the `Sema/` file that owns the construct, or `lib/std/vams/AstGen/check.zig` when it needs no elaboration; report with `Sema.fail`, `failRule` or `failArg`; a fixture in `tests/conformance` with `//! lrm` and `//! reject` | One writer of `zcu.failed`; a pass's diagnostic goes in its own `Diag` |
| A construct VerA does not implement yet | its `unsup` row in `codes.zon` (key `unsup-<std>-<clause><letter>`), raised by `Sema.fail` where the construct would be lowered; a fixture under `tests/refused/<flag>/` | The backlog is `tools/diag_gaps.py report`'s "refused" column; implementing it deletes the raise site and moves the fixture into the suite |
| New system function | `lib/std/vams/SysFn.zig` `Tag` + `table` row; `src/Sema/syscall.zig`; `src/Air/call_facts.zig` row; `src/codegen/zig/calls.zig`; math in `lib/std/kernels/` with its reference in `tests/kernels_ref/`; `Air/interp.zig`'s host call | `SysFn` is the one table every stage switches on; no string compare past `fromName` |
| New Zig-backend lowering | an instruction: `codegen/zig/Function.zig`; an operator family with state: `codegen/zig/ops/<family>.zig`; a device declaration: `DeclGen.zig`, `state.zig`, `stamps.zig`, `setup.zig`; a declaration a host reads: `lib/std/contract.zig` first | Read the analyses in `codegen.Input`; never re-walk Air ad hoc, never call Sema |
| New Air pass | `src/Air/<Name>.zig` (`pub fn run(gpa, air, ip, opts) Allocator.Error!Result`), exported from `src/Air.zig`; called from `Compilation`'s `air_passes` job in §"The fixed order"; its result reaches backends through `codegen.Input` | Its oracle in `tests/air_passes/` against `Air.interp`, never recomputing the pass's own way |
| New backend | `src/codegen/<lang>.zig` + `src/codegen/<lang>/`; a `codegen.Backend` tag; one prong in the spine's codegen job; its refusals as coded rows (`codegen.Failure`) | `verilog` (`--emit-verilog`) is the newest complete one |
| New CLI flag | `src/main.zig` (parse, field, usage text); the resolved setting in `src/Compilation/Config.zig`; read by the job that needs it; a row in `tests/argv.zig`; a doc transcript when user-visible | Config is resolved once at the edge; jobs never read options |
| New oracle | `tests/<name>.zig` (its header names the oracle); a row in `build/oracles.zig`'s steps table with `.reads` naming every list file; a line in `TESTING.md`'s map | A step that does not spawn `zig` is a cache keyed on its declared inputs |
| New syntax or Vir instruction | `lib/std/vams/tokenizer.zig`, `Parse.zig`/`Parse/`, `Ast.zig`, `AstGen/<area>.zig`, `Vir/Inst.zig` (tag + `Payload`) | Sema walks it through `Vir.bodies`/`Vir.operands` |
| New interned key | `src/InternPool.zig` `Key` variant + `Tag` + `get`/`indexToKey` prongs; a well-known index only when more than one stage uses the constant | Keys hash by exact bits |
| New Zcu or Sema table | a `src/Zcu.zig` field (elaboration output) or a `Sema` field (lowering scratch), with the six data-layout answers and its one writer in its doc comment | An existence table, not a flag column; a typed `enum(u32)` index with `none` |
| A walk over Vir or Air | Vir: `Vir.bodies`/`Vir.operands`; Air: `Air.operands`/`Air.bodies` | A hook is a parameter, never found by `@hasDecl` |
| Data shared by Sema and a backend | the IR's module (`Air`, `Air.Device`, `std_sim.Program`) | A backend may read `Zcu` and `sema.digital.Lowered`; it never calls Sema |
| A baseline or digest | `tests/baseline/<what>-old.tsv` (frozen) or `tests/<root>.sha256`, with its header line | Never edited by hand; re-recorded by its step's `-D…-record` |

## Decisions

Numbered as code comments cite them (`docs/ARCHITECTURE.md decision N`).

1. A file that is one struct (`Sema.zig`, `Sema/*.zig`, `Air/Float.zig`,
   `sim/State.zig`) is not split for length, as Zig keeps its own.
2. Nesting depth has a fixed cap with its own code: workers run on one big
   lazily committed stack, and binary chains loop, so they cost no depth.
3. Air is structured (bodies, not a CFG); devices were re-baselined against
   the behavioural oracles when it landed.
4. The kernels ship as a module (`lib/std/kernels`), installed beside the
   contract.
5. A file's `//!` header keeps its `Contents:` list (`AGENTS.md`).
6. The VPI runtime a C application links lives in `lib/vpi/`; only the host
   driver (`src/vpi_host.zig`) and the emitter (`src/codegen/vpi.zig`) stay
   in `src/`.
7. An Air variable is a slot (`alloc`, `load`, `assign`), not a phi; block
   results via `br` serve expression merges (`?:`, `&&`, `||`). A slot is a
   `var` in the emitted Zig, which LLVM promotes.
8. The device math is Gompute (`gompute.math`), pinned in `build.zig.zon`;
   the contract imports it as `gompute_math`, so host, NVPTX and AMDGCN round
   alike.
9. The float verdict is proven, never assumed. Intervals are sound and
   outward-rounded with ±inf; bounds are inputs (declared ranges,
   `--unknown-bound`, a measured default). Every fast-math verdict carries
   the input box it assumed, and codegen emits a versioned unit: an entry
   check of the box, then the fast body, else the strict body. Only a body
   that computes a transcendental is versioned: the entry check lost to the
   fast body on polynomial devices (`bench-fast`, 2026-11-06: diode +24 %,
   tanh OTA +6 %, square-law MOSFET -9 %, abs -17 %). A batch entry, one
   check per batch, would let polynomial devices be versioned; it is a
   future contract change.
10. A scratch array of at most 64 elements carries a written-element mask,
    not a memset: an unwritten element reads 0 (VAMS §3.2), every write sets
    its bit, and the per-evaluation reset clears one word (ESPice's
    bsource.va).

## Kept deviations from Zig

The Preprocessor (VAMS §10); the module split (`check-<module>`, an
enforced direction); `Sema/` split by construct; `Air.Device`, `Float`,
`Setup`, `Interval` and `interp` (the oracle); the digital IR being
`std_sim.Program`; serial jobs; `link` spawning `zig`; lint levels and the
coded catalogue; `src/Sema/digital/sites*` until the RTLIL emitter owns its
refusal order; `src/Compilation/legacy.zig` until the code rename.
