# Plan: arch-audit (vera-next against the Zig compiler's architecture)

Planner: arch-audit. Tree read: `arch-audit` @ 89406dba (= lane-b, 2026-12-05). No build was
run; every claim below is a file:line read in this tree or in the Zig fork
(`/home/omare/Documents/Projects/Zig/Temp_Zig_Fork`, cited as `Z:`). Card ids are `AA<n>`;
`Z<n>` ids are finish.md §E's and keep their meaning. `research/plan/switch.md` (C1-C8) is not
restated: where a card here changes a switch card, it says so.

## 0. One screen

1. **The pipeline has the right parts but no PerThread order.** Zig runs, per function,
   `Verify → legalize → Verify → Liveness.analyze → Liveness.Verify → codegen` in one place
   (`Z:src/Zcu/PerThread.zig:4786-4810`). VerA's `Air/Verify.zig` runs after no producer in the
   product (only tests and `Legalize`), though `src/Air.zig:10` says it does; `Air/Legalize.zig`
   has no caller outside `tests/differential/air_passes*`; liveness is computed inside the
   backend (`src/codegen/zig/Liveness.zig`), once per emitted body (`Phase`: core, say, noise, display, setup).
2. **Diagnostics have three dedupe rules and a mutable bundle.** `errors.zig:76-93` (code, file,
   *preprocessed* start, silent), `Diag/Wip.zig:155-163` (code, file, *original* start, counted,
   with a W0650 message exception), and `Builder.dedupe` toggles at `errors.zig:93,204`. An Air
   pass (`Air.Float.analyze`, `Float.zig:221`) writes straight into the compilation's `Wip`, so
   `getAllErrors` had to learn `snapshot` (d443a48b, a lost-diagnostics bug) and `air_passes.zig:55-72`
   counts the Wip's private counters around the call. Zig has one owner: stages fill
   `Zcu.failed_*` maps (`Z:src/Zcu.zig:242-271`), `getAllErrorsAlloc` builds a fresh bundle
   (`Z:src/Compilation.zig:4264`), and `ErrorBundle.Wip` never dedupes.
3. **Shared walks are copied, and the copies drift.** Ten Sema files reflect over Vir payloads to
   find child bodies/operands (`inline else => |t| ... Inst.Payload(t)`; list in AA5), each with its
   own subset (`.case` arms handled in some, `List(Arm)` in others). A visitor hook found by
   `@hasDecl` (`Sema/discrete_check.zig:352`) is silently skipped when the hook is private (the
   reason DUPCLEAN makes "every `@hasDecl` target pub"). An Air tag touches 23 files (`eload`'s
   set) and an oracle that misses one passes (3512085f: `falsify.oracleSlice` lacked `eload`).
4. **`src/sema.zig` and `src/Sema.zig` collide on a case-insensitive filesystem.**
   `git ls-files | sort -f | uniq -di` prints `src/sema.zig`. `test.yaml` runs on `macos-latest`
   and `windows-latest`; neither file is on `main` yet, so the first merge of the rewrite breaks
   checkout there. Q5 (switch.md:1429) kept the file for import stability; AA1 keeps the module
   name and moves only the path.
5. **Codegen imports `sema` for things that are Air's.** `codegen/zig/{setup,state,limit}.zig`
   reach `@import("sema").call_facts.table`; `codegen/zig/ops/filter.zig` decodes Sema's filter
   encoding; `codegen.floatRoots` (an Air-pass input) lives in `codegen.zig:141`. AA2 moves the
   three into `Air`.

Cards: 8 before G0 (AA1-AA8), 3 folded into or after the switch (AA9-AA11), plus Z6-Z8 kept.

## 1. Component map

Verdict: **M** matches, **D** deviates (how), **–** missing.

| Zig component | VerA counterpart | Verdict |
|---|---|---|
| `lib/std/zig/tokenizer.zig` | `lib/std/vams/tokenizer.zig` | M |
| `Ast.zig` (SoA tokens/nodes, `extra_data`, `errors`) | `lib/std/vams/Ast.zig:43-51` (+ `notices`) | M; `notices` are the old parser's warnings (domain) |
| `Parse.zig` | `lib/std/vams/Parse.zig` + `Parse/` | M |
| (none: Zig has no preprocessor) | `lib/std/vams/Preprocessor.zig` + `/` (request-driven, no I/O) | D, justified: VAMS §10 |
| `AstGen.zig` (one file, `compile_errors` in ZIR) | `lib/std/vams/AstGen.zig` + `AstGen/` (by construct), `Vir.diag` (`Vir.zig:53`) | M (errors stored beside the IR, as ZIR does) |
| `Zir.zig` (tag + 8-byte data, `extra`, `string_bytes`) | `lib/std/vams/Vir.zig`, `Vir/Inst.zig` (size asserts `Inst.zig:275-280,637`) | M |
| `BuiltinFn.zig` | `lib/std/vams/SysFn.zig` (`EnumArray` table: a tag without a row does not compile) | M |
| `ErrorBundle.zig` + `.Wip` | `lib/std/vams/Diag.zig`, `Diag/Wip.zig` (+ `Levels`, `codes.zon`, `render`, `suggest`) | D: Wip dedupes (`Wip.zig:155`) and counts per stage; Zig's Wip only appends. Lint levels and coded catalogue are domain additions (keep) |
| Zon / manifest readers in `lib/std/zig` | `lib/std/vams/spice.zig` (Annex E); `src/next/Compilation/libmap.zig` (§13.2 maps) | D: `libmap.zig` is a pure reader (imports `std`, `vams` only) living in the spine. AA6 |
| `InternPool.zig` (Key ⇄ Index, `items` SoA, `extra`, `string_bytes`, well-known indexes) | `src/InternPool.zig` (single-threaded) | M; threads dropped (Z9) |
| `Type.zig`, `Value.zig` (views over `InternPool.Index`) | `Sema.Ty = enum { real, integer, string }` (`Sema.zig:343`), `Sema.Value = { ref, ty }` (`:346`) beside `InternPool` types and `Air.typeOf` | D: two type systems. Z7 (post-switch) |
| `Zcu.zig` (files, namespaces, `failed_*` maps of `*ErrorMsg`) | `src/Zcu.zig` (files, `modules`, `instances` SoA keyed by `Instance.Key`, `failed: MultiArrayList(Failure)` of 15 columns, `:311`) | D: one failure table whose sparse parts are columns (`note`, `help`, `suggest`, `label_src`, `label`, `point`, `insert`); no `failed_codegen`. AA11 (deferred) |
| `Zcu.LazySrcLoc` → `SrcLoc.span` | `Sema.Analysis.srcs` + `src/Sema/locate.zig` (Vir ref → token), `errors.zig` relocation | M in shape; `locate` sits in `Sema/` though only the spine and tests call it |
| `Sema.zig` (one file + `Sema/` helpers) | `src/Sema.zig` + 80 files in `src/Sema/` by transform; `src/Sema/digital*` (the `.v` lowering) | D, ruled: split by transform (finish.md §E item 3) |
| `Air.zig` (tag + 8-byte data, `extra`, `Ref` = interned or instruction, `typeOf`) | `src/Air.zig:76-280` (`Ref` high bit, `.none` sentinel, `Data` 8 bytes asserted `:275`), structured bodies | M |
| `Air/Verify.zig`, run before and after legalize | `src/Air/Verify.zig`; called only by `Legalize.zig:325` and tests | D: never run on Sema's output in the product. AA3 |
| `Air/Legalize.zig`, per backend features | `src/Air/Legalize.zig` (if-conversion) | D: no product caller. Lead decision L (§2) |
| `Air/Liveness.zig` (+ `Liveness/Verify.zig`), backend-independent | `src/codegen/zig/Liveness.zig` (`used`, `assigned`, derivative-lane `masks`, per `Phase`) | D: in the backend, mixed with lanes. Z6 = AA9 |
| (none) | `src/Air/{Interval,Float,Float/,Setup,interp,tan,Device}.zig` | D, justified: §4.3.2 proofs, setup invariance and the MNA device tables have no Zig analogue; `interp` is the oracle |
| `Zcu/PerThread.zig` (per-function pass order) | `src/next/Compilation/air_passes.zig` (float verdict only) + analyses called from inside codegen (`codegen/zig/setup.zig:85`, `state.zig:415`, `limit.zig:512`) | D: no one place runs the passes in order. AA3, AA9 |
| `codegen.zig` (`importBackend` switch, `Z:src/codegen.zig:50`) | `src/codegen.zig:49` `Backend = enum { zig }`; the real dispatch is `Compilation.Backend` (`Compilation.zig:121`, 7 tags incl. `digital_lowering`, not a backend) in `Compilation/backend.zig:117` | D: two enums, dispatch in the spine. AA10 (at C5) |
| `codegen/c.zig` (`DeclGen`, `Function`) | `src/codegen/zig/{DeclGen,Function}.zig` (+ `ops/`, `stamps`, `state`, `noise`, ...) | M: same shape as Zig's C backend |
| other backends | `codegen/{bench,digital_next,rtlil,behavioural,vpi}` | M in placement; `behavioural` reads Air through `Air.interp` (a second Air backend) |
| `link.zig` + `link/Queue.zig`, `link.File` | `src/link.zig` + `link/{File,Queue,Server,Zig,tree,exe,check}.zig` (spawns `zig`) | M: imports no compiler module (`link.zig:6`) |
| `Compilation.zig` (owns Zcu, jobs, cache, `getAllErrorsAlloc`) | `src/next/Compilation.zig` (+ `Compilation/{frontend,backend,errors,air_passes,Config,legacy,libmap}.zig`); serial `Job` queue, AstGen batch on threads (`:325`) | M; Z3 folds the parts at C5. Compiler-level cache missing (Z8/Z10, measure-gated) |
| `main.zig` (args inline) | `src/next/main.zig` + `cli/{args,Options,usage,global_cache}.zig` | D until C5 (Z1 folds) |
| one compiler module + `std` | `build/common.zig:33-82` `module_specs`: 12 new rows + 14 old, ordered by dependency | D, justified: `check-<module>`/`test-<module>` edit loop and an enforced direction |
| (none) | `src/next/lsp.zig`, `src/vpi_host.zig`, `lib/vpi/`, `lib/std/sim` (runtime), `lib/contract*` (device ABI) | D, justified: product surfaces Zig ships elsewhere (zls) or not at all |

Data shapes: every new IR (`Ast`, `Vir`, `Air`, `InternPool`, `Zcu`, `Air.Device`, `Diag`) is
`MultiArrayList` + `extra: []u32` + typed `enum(u32)` handles with `none` sentinels, and the hot
row types carry size asserts. No deviation found there.

## 2. Deviations

Cost is what it has cost already (a commit or a lead ruling), or the change radius it forces.
"Match?" says whether copying Zig is worth it here.

| # | Deviation (evidence) | Cost today | Match? |
|---|---|---|---|
| D1 | Case-fold path collision `src/sema.zig`/`src/Sema.zig` (`git ls-files \| sort -f \| uniq -di`) | Will fail checkout on the macOS and Windows jobs of `test.yaml:27` at the first merge to `main` | Yes, cheapest form: AA1 |
| D2 | Three dedupe rules: `errors.zig:76,91` (silent, preprocessed start), `Wip.zig:155-163` (counted, original start, W0650 by message), `Builder.dedupe` (`errors.zig:93,204`) | d443a48b (W0650 of two units at one place dropped), 06573d85 (diff-diag W0650), d443a48b again (`getAllErrors` drained `comp.wip`: diff-float lost labels). Each new diagnostic route must pick a rule | Yes: one rule in `Wip`, keyed by the caller. AA4 |
| D3 | An Air pass writes the compilation's `Wip` (`Float.zig:221`; `air_passes.zig:55-72` reads `wip.deduped`, `countOf` around it) | Two agents made the same Float arena change the same day (6d1dfd0c, 3512085f) because the pass and its reporting share one function and one table; REFUSEDW (W0650 printed for a refused unit) is in this path | Partly: Zig's codegen fails into `failed_codegen`; VerA's Float output is a bundle beside the IR, as `Vir.diag` already is. AA4 |
| D4 | `Air/Verify.zig` never runs on Sema's output (`Sema.zig:615-647` has no call; `Air.zig:10` claims "after every producer") | Invalid Air is found only by a backend or an oracle downstream (the `eload` misses) | Yes: Zig runs it in safety builds (`Z:PerThread.zig:4788`). AA3 |
| D5 | `Air/Legalize.zig` (342 lines, `diff-air-passes` tests it) has no product caller | Maintained for every new tag (it is in `eload`'s 23-file set) with no output effect | Lead decision L below |
| D6 | Ten reflective Vir walkers in Sema: `timer.zig:194`, `control.zig:155,712`, `access.zig:420`, `func.zig:196`, `discrete_check.zig:352`, `defparam.zig`, `resolve.zig`, `discrete.zig`, `digital/domain.zig`, `digital/constness.zig`; plus `digital/vpi.zig:218` `operandsOf`, `digital/sites/Walk/body.zig:67` | Each copy picks its own subset of payload fields; `@hasDecl(@TypeOf(v), "skips")` (`discrete_check.zig:352`) silently skips a private hook (DUPCLEAN's "every `@hasDecl` target pub") | Yes, in Zig's form: the IR owner exports the iteration (`Zir.findTrackable`, `getParamBody`, `getFnInfo`: `Z:lib/std/zig/Zir.zig:4072,4677,4715`). AA5 |
| D7 | `call_facts` (an Air fact table, imports only `vams`, `air`) in `src/Sema/call_facts.zig`; read by `codegen/zig/{setup:85,state:415,limit:512}` via `@import("sema")` | `codegen` depends on `sema` (`module_specs:66`) for Air facts; the codegen rule "reads nothing else" (`codegen.zig:4`) is false | Yes: AA2 |
| D8 | `codegen.floatRoots` (`codegen.zig:141`), the float pass's input, in the backend module; `Sema/filter.zig:47-158` is an encoding both Sema (writer) and `codegen/zig/ops/filter.zig:36-41` (reader) use | Pass inputs owned by a consumer | Yes: AA2 |
| D9 | Liveness in the backend, recomputed per `Phase` (`Liveness.zig:52`; 7 `Liveness.init` sites: `DeclGen.zig:317`, `setup.zig:188`, `say.zig:83`, `emit.zig:62`, `noise.zig:188,197,584`) with 7 `Options` knobs; Air passes enumerate operands by their own `else => switch (class)` (`Setup.zig:245`, `Float/Walk.zig:578,681`, `Legalize.zig:279`, `Verify.zig:99`) | Every new tag must be taught to each copy; no `Liveness.Verify` | Yes for `used`/`assigned`/operands (Z6 = AA9); no for lanes (Zig-backend-specific) |
| D10 | `else =>` over `Air.Inst.Tag` in passes and the backend (`Function.zig` 36, `Liveness.zig` 15, `noise.zig` 13, ...), each carrying a `// else:` reason | A new tag falls to a default silently: 3512085f (`oracleSlice` missed `eload`/`eassign`) | Partly: Zig's main dispatches are exhaustive; VerA's predicates may keep `else` (cheaper), but the oracle must see every tag. AA7 |
| D11 | Two backend enums (`codegen.zig:49`, `Compilation.zig:121`) and a third `Backend` meaning zig's own (`link/Zig.zig:39`, re-exported as `Config.Backend`, `Config.zig:113`) | Dispatch in the spine (`backend.zig:117-490`); `digital_lowering` is a not-built reason posing as a backend. Ruling finish.md §E item 7 ("no second Air backend") no longer holds: `behavioural` reads Air | Yes, at C5's backends group: AA10 |
| D12 | `Zcu.Failure` carries 7 sparse part columns (`Zcu.zig:311-342`), written only by `Sema.failRule` (`Sema.zig:693-699`), rendered by `errors.zig:94-115` | A new diagnostic part = `Why` field + column + `failRule` line + `errors.zig` branch | Zig's `ErrorMsg.notes` is one child list. Deferred (AA11): do it with the next card that needs a new part |
| D13 | `libmap.zig` (1010 lines, `std`+`vams` only) in the spine | Spine holds a parser; `vams.spice` is the precedent for format readers | Yes: AA6 |
| D14 | Old engine's words for the IEEE 1364 route (`Compilation/legacy.zig`, `Zcu.Failure.rule/name/nums`, `errors.zig:88-89`) | Two message paths per code | No change until C6b (diagnostic-code rename), where it retires with the old driver |
| D15 | `Sema/digital/sites*` (a Sema walk serving one backend's refusal order) | vbackends Z4 | Retires per vbackends T8 at the switch; no card here |

**Kept deviations (do not copy Zig):** the Preprocessor; `Air.Device` and the Float/Setup/Interval
proofs; `Air.interp` (the oracle and `behavioural`'s sampler); the digital IR being
`std_sim.Program` (the shipped `.v` executable interprets it, vbackends Z1); the module split;
lint levels and the code catalogue; serial jobs (Z9 dropped); `link` spawning `zig`; the device
contract's optional declarations read by `@hasDecl` on the host side (that is the ABI's
versioning; P13a's declaration-parity oracle guards it, not this plan).

**Lead decision L (Legalize).** (a) Keep it dormant and tested, and say so in `Legalize.zig`'s
header (recommended until a perf card measures if-conversion on the device corpus: wiring it
changes output, so it is a perf card with its own oracle, not cleanup); (b) delete it and its
`diff-air-passes` rows. Either way the header must stop implying it runs.

## 3. Cleanup cards

Every card: behaviour unchanged unless it says otherwise; work in a worktree per agent-rules;
gate commands are `$S/build.sh W <step> [args] > log 2>&1; echo $?`. "Byte-identical" means the
named `diff-*` steps pass with no list edit and `golden -Dgolden-against=g0` (once G0 exists) is
IDENTICAL. No card here edits an old-pipeline module or what a `diff-*` step imports from the
old side; the new-side call sites a card renames inside `tests/differential/` are listed.

### Before G0 (both pipelines alive)

**AA1. Case-fold collision: the `sema` module's root moves (S).**
- Move `src/sema.zig` → `src/sema_root.zig` (`git mv`); `build/common.zig:59` row `sema` path
  only (module name unchanged, so no `@import("sema")` changes). Grep `sema.zig` in `build/`,
  `tools/`, `tests/`, `research/plan/switch.{md,tsv}` (paths only; prose under `docs/` waits for C7).
- Oracle that would have caught the class: a test that walks `src/`, `lib/`, `tests/` (minus the
  submodule) and fails on two paths equal under ASCII case folding, as `tests/unit/tree_tests.zig`
  plus its namespace line in `tests/unit.zig` (the step declares the tree read: `has_side_effects`).
  Red: run it before the move; it names `src/sema.zig`.
- Gate: `check`, `test`. Depends on nothing. **Must land before R0** (the draft PR to `main`).
- Supersedes switch.md Q5's path (its import argument still holds: the name stays `sema`).

**AA2. Air owns what passes and backends share about Air (M).**
- `src/Sema/call_facts.zig` → `src/Air/call_facts.zig` (`git mv`; its `@import("air")` becomes
  `@import("../Air.zig")`); `src/Air.zig` exports `pub const call_facts`; `src/sema_root.zig` drops
  its export. Callers: `src/codegen/zig/{setup.zig:85,state.zig:415,limit.zig:512}` and
  `src/next/Compilation/air_passes.zig` → `Air.call_facts.table`. The `calls` parameters of
  `Setup`, `Legalize`, `Float` stay (tests pass synthetic tables: `tests/differential/air_passes/{devices,examples}.zig`).
- `codegen.floatRoots` (`src/codegen.zig:141-162`) → `pub fn roots` in `src/Air/Float.zig`; delete
  it from `codegen.zig` and its Contents line. Callers: `air_passes.zig`, `src/codegen/test.zig`,
  `src/next/Compilation/test.zig`, `tests/differential/{codegen.zig,codegen/sides.zig,float.zig}`.
- Split `src/Sema/filter.zig`: lines 47-158 (`Form`, `header_len`, `sections_max`, `lets_max`,
  `Cascade`, `decode`, `refusal`, `int`) → `src/Air/filter.zig` (`Air.filter`, imports
  `InternPool` only); `Sema/filter.zig` keeps `plan` and its helpers and imports `Air.filter`;
  `src/codegen/zig/ops/filter.zig:27` reads `Air.filter`; `sema_root.zig` drops `filter`.
- Deleted: `codegen`'s three `@import("sema").call_facts` sites and `ops/filter.zig`'s `sema` import.
- Oracle: `check`, `test`, `diff-air-passes`, `diff-float`, `diff-codegen` byte-identical (no output
  can change: same functions, new paths). Depends on AA1. Parallel with AA3, AA5, AA6, AA7.

**AA3. Verify runs on every Air Sema produces (S, may open cards).**
- `src/Sema.zig` `analyze`: after `string.finish` (`:638`), `if (std.debug.runtime_safety) try Air.Verify.check(zcu.gpa, air, &zcu.intern_pool);`
  (Zig's `PerThread.zig:4788` form). `src/Air.zig:10` header then tells the truth.
- Measure first: the filtered then full `diff-lower`, `diff-comp`, `diff-codegen` and `test` in
  Debug with the call in. If any violation fires, it is a Sema bug: do not land the call; append one
  card per violation to `queue.md` (fixture, invariant, first instruction) and report. Land only green.
- Oracle: the steps above exit 0. Depends on nothing. Parallel with all (touches `Sema.zig` only).

**AA4. One diagnostic owner: stage bundles in, one dedupe rule (M).**
- `src/Air/Float.zig` `analyze` loses its `wip: *Diag.Wip` parameter: it builds its own
  `Diag.Wip` and the returned `Float` carries `diag: Diag` (the `Vir.diag` precedent,
  `Vir.zig:53`); `Float.deinit` frees it. `src/Air/Float/verdict.zig` and the `report` path write
  that Wip.
- `src/next/Compilation/air_passes.zig`: no `&comp.wip`; the W0650 count assertion (`:55-72`)
  reads `f.diag` (`countOf` on the float's own bundle), not the compilation's counters; the
  E0531 rows (`:44-47`) stay on `comp.wip` (the spine's own).
- `src/next/Compilation/errors.zig` `bundle`: copies `comp.float.?.diag` after the units (where
  `comp.wip`'s float rows sort today). `comp.wip` keeps only the spine's own messages.
- One rule: `Diag/Wip.zig` `Builder.dedupe: bool` → `key: Key = .place` with
  `Key = enum { none, place, place_and_message }`; `emit` dedupes on (code, file, start) and
  `.place_and_message` also compares the message. The W0650 special case leaves `emit`; Float sets
  `.place_and_message` on its W0650. `errors.zig`'s `seen` map (`:76,91`) becomes the Builder's key
  with the preprocessed start: add `at: ?u32` to the key (null = `loc.start`). Trap: `seen` drops
  without counting in `deduped`, `Wip` counts. Keep the header bytes identical: a
  `count: bool = true` on the key that `errors.zig` sets false, or show `deduped` is rendered nowhere.
- Deleted: `seen`, `Builder.dedupe`, the W0650 branch in `Wip.emit`, the `deduped_before` and `w0650_before` reads.
- Oracle: `test` (`test-vams`'s Wip tests, `test-comp`'s d443a48b pair), then `diff-diag`,
  `diff-render`, `diff-comp`, `diff-float` byte-identical. Red for the merged rule: the two
  d443a48b tests stay and pass unchanged. Depends on AA2 (same `air_passes.zig`), AA6 (same
  `errors.zig`), and REFUSEDW (impl-p13, same W0650 path). Size M.

**AA5. Vir exports its child iteration; the reflective copies go (M-L).**
- `lib/std/vams/Vir.zig`: `pub fn bodies(vir: *const Vir, i: Inst.Index, buf: *[N]Body) []const Body`
  (every `Body` field, every `List(Arm)` arm body, in payload field order) and
  `pub fn operands(vir: *const Vir, i: Inst.Index, buf: *[3]Inst.Ref) Operands` (un_node operand,
  `Ref` fields, `List(Inst.Ref)` payloads, as `Sema/control.zig:152-180` reads them). One
  `inline else` reflection lives there; `@setEvalBranchQuota` with it.
- Replace the copies in `src/Sema/{timer,control,access,func,discrete_check,defparam,resolve,discrete}.zig`,
  `src/Sema/digital/{domain,constness}.zig`, `src/Sema/digital/vpi.zig:218` (`operandsOf`) and its
  caller `src/codegen/vpi/analog.zig:240`. A copy that reads a different subset (no arms, no
  `List(Ref)`) keeps that difference as an explicit filter at its call site with a `//` reason, or,
  if the difference is a bug, gets a red test and is reported, not silently unified.
- `discrete_check.walk` (`:345`): the `skips` hook becomes a required parameter
  (`skips: fn (Inst.Tag) bool`), so a visitor without one does not compile. No `@hasDecl` on a
  visitor anywhere in `src/` (grep is the check).
- Oracle: `test` (`test-sema`, `test-vams`), `diff-astgen`, `diff-elab`, `diff-lower`, `diff-comp`,
  `diff-sim` byte-identical. Depends on DUPCLEAN (impl-lower-codes: same files). Not parallel with
  any card touching those Sema files; parallel with AA1-AA4, AA6, AA7.

**AA6. The library-map reader joins `vams` (S).**
- `git mv src/next/Compilation/libmap.zig lib/std/vams/libmap.zig`; `lib/std/vams.zig` exports
  `pub const libmap`; `src/next/Compilation.zig:50`, `Compilation/frontend.zig:32`,
  `Compilation/errors.zig:27` import `vams.libmap`. Its tests run under `test-vams` now (name
  lists before/after: `-Dtest-results`, `comm -3` empty but for the namespace prefix).
  `research/plan/switch.tsv:899` row becomes "keep" (the C5 move is done).
- Oracle: `check`, `test`, `diff-comp -Dcomp-filter='libmap|library|config'` byte-identical.
  Depends on nothing; before AA4 (same `errors.zig` import line).

**AA7. Every Air tag reaches the pass oracles (S, oracle only).**
- `tests/differential/air_passes.zig` (+ its generator file): a test that compares, by name, the
  set of `Air.Inst.Tag`s the generator emits plus a named exclusion list (each line a reason: "a
  statement the generator never forms", ...) against `std.meta.fieldNames(Air.Inst.Tag)`, and the
  same for `falsify.oracleSlice`'s handled tags. Name lists, never counts.
- Red: delete `.eload` from the generator (or from `oracleSlice`) → the test names it.
- Oracle: `diff-air-passes` exit 0. Parallel with everything (test files only).

**AA8. Lead's Legalize decision applied (S).** Per decision L: (a) one header paragraph in
`src/Air/Legalize.zig` and `src/Air.zig:32` ("tested, not in the pipeline; a perf card wires it");
or (b) delete `Legalize.zig`, its `Air.zig` export, `Air.CallFacts.first_point`'s doc line, and the
Legalize rows of `tests/differential/air_passes{.zig,/examples.zig}`. Oracle: `check`, `test`,
`diff-air-passes`. After AA2 (same `Air.zig` region), parallel with the rest.

**Order and parallel sets (disjoint files):**

| Wave | Cards (run side by side) | Shared files that force the order |
|---|---|---|
| 1 | AA1 ‖ AA3 ‖ AA6 ‖ AA7 (‖ AA5 once DUPCLEAN lands) | none among them |
| 2 | AA2 ‖ AA5 | AA2 needs AA1's `sema_root.zig` |
| 3 | AA4 ‖ AA8 | AA4 after AA2 (`air_passes.zig`), AA6 (`errors.zig`), REFUSEDW; AA8 after AA2 (`Air.zig`) |

Each card is one fresh agent's session. Practical width: three (wave 1), limited by the heavy
slots the `diff-*` runs take.

### With the switch (C2-C5) and after

| Card | Where it lands | What | Oracle |
|---|---|---|---|
| AA10 | inside C5's "backends" group | `codegen.Backend = enum { zig, exe, verilog, rtlil, digital_device, digital_exe }`; `Compilation.Backend` deleted (uses `codegen.Backend`); `Outputs.not_built: ?NotBuilt` with `NotBuilt = union(enum) { backend: codegen.Backend, digital_lowering }`, printing the same words; `link.Backend` → `link.ZigBackend` and `Config.Backend` → `Config.ZigBackend` (one rename each). Files: `src/codegen.zig`, `src/Compilation.zig` (post-Z3), `src/main.zig` (post-Z1) | `vera --help` byte-equal; `golden` IDENTICAL; `test-argv` |
| AA9 = Z6 | after C5, when no codegen lane holds `codegen/zig` | `src/codegen/zig/Liveness.zig` splits: `used`, `assigned`, `effect`, phase-free `Operands` → `src/Air/Liveness.zig` (`Air.Liveness.analyze`, plus a safety-build `Liveness.Verify`-style self-check); `masks`, `Phase`, the phase filter of `Operands.collect`, `simReads` → `src/codegen/zig/Lanes.zig`. `Setup.varies` and `Verify` read `Air.Liveness.Operands`. The spine (`Compilation.zig`'s air-passes section) computes the core body's liveness once and hands it in `codegen.Input` (Zig's `PerThread.zig:4800`) | `golden-devices` against g0 IDENTICAL; `test-air`, `test-codegen`; `diff-air-passes` |
| Z7 | after the lowering lanes (unchanged from finish.md) | `src/Type.zig`, `src/Value.zig` over `InternPool.Index`; `Sema.Ty`, `Sema.Value` go | `golden` IDENTICAL |
| Z8 | after the switch (unchanged) | per-file units; Ast unloaded after AstGen | `golden` IDENTICAL; `measure` RSS |
| AA11 | with the next card that adds a diagnostic part | `Zcu.Failure` keeps `code, file, src, message, rule, name, nums, part`; the seven sparse parts become a child table `failure_parts: MultiArrayList(FailurePart{ failure: u32, kind: enum { note, help, suggest, label, point, insert }, src: Vir.Inst.Ref, text: InternPool.String })` (Zig's `ErrorMsg.notes`); writer `Sema.failRule`, reader `errors.zig`; `Sema/dist.zig`, `Sema/lower_test.zig` reads move | `test-sema`, `diff-comp`, `diff-lower`, `diff-diag` byte-identical |

C2/C5 need these edits beyond switch.md: C5's `spine` group moves `libmap.zig` no longer (AA6
did); C5's `backends` group carries AA10; Appendix B's tree reads `sema_root.zig` (AA1),
`Air/{call_facts,filter}.zig` (AA2) and `vams/libmap.zig` (AA6).

## 4. Placement guide

Each row: where the code goes and the existing pattern to copy. "Owner" = the one file that writes
the table; everyone else reads it.

| Change | Files, in order | Pattern / rule |
|---|---|---|
| New Air instruction | `src/Air.zig` `Inst.Tag` (in its LRM group) + `tag_info` row (an `EnumArray`: no row, no build); `Air/print.zig`; `Air/Verify.zig` (operand types); `Air/interp.zig` (the oracle's semantics); `Air/Interval.zig` (a value's transfer); `Air/Float/{Walk,verdict}.zig`; `Air/Setup.zig` `varies`; `Air/Legalize.zig` (convertible?); `codegen/zig/Function.zig` (`genValue` or `genInst`), `codegen/zig/Liveness.zig` `Operands.collect` when not class-shaped; `codegen/behavioural/sample.zig` or its refusal row; the producer in `src/Sema/<transform>.zig`; `tests/differential/air_passes/` generator and `falsify.oracleSlice` (AA7 fails until both see it) | `eload`/`eassign` (7ac909f3 and its follow-ups: 23 files). Payload > 8 bytes: an `extra` struct beside `Air.Elem`, read by `extraData`. Prefer a `call` with a `SysFn.Tag` over a new tag when the backends only render it |
| New semantic check / diagnostic code | `lib/std/vams/Diag/codes.zon` row (never renumber; the `key` names the clause); the check in the `Sema/` file that owns the construct, or `lib/std/vams/AstGen/check.zig` when it needs no elaboration (Zig's AstGen errors); report with `Sema.fail`, `failRule` (a `Why` for notes/labels) or `failArg` (`Sema.zig:673-706`), never a `Wip` from Sema; the fixture in `tests/conformance` with `//! lrm` and `//! reject E….` | One writer of `zcu.failed`; the spine relocates and renders (`errors.zig`). An Air-pass diagnostic goes in that pass's own bundle (after AA4) |
| New system function / built-in | `lib/std/vams/SysFn.zig` `Tag` + `table` row (arity, family, contexts, math); `src/Sema/syscall.zig` (lowering, argument checks); `src/Air/call_facts.zig` row (range, invariant, timepoint; after AA2); `src/codegen/zig/calls.zig` (render); math → `lib/std/kernels/` with its scalar reference in `tests/differential/kernels*`; `Air/interp.zig` host call for the oracles | `SysFn` is the one table every stage switches on; no string compares past `fromName` |
| New Zig-backend lowering | an instruction's text: `codegen/zig/Function.zig`; a family of operators with state: `codegen/zig/ops/<family>.zig` (`delay`, `events`, `filter`); a device-level declaration: `DeclGen.zig`, `state.zig`, `stamps.zig`, `setup.zig`; a declaration a host reads: `lib/contract.zig` first (`api-design`), then P13a's declaration-parity row | Read analyses (`Air.Setup`, `Liveness`, `Air.call_facts`), never re-walk Air ad hoc; never `@import("sema")` for Air facts |
| New Air pass / analysis | `src/Air/<Name>.zig` (a struct file: `pub fn run(gpa, air, ip, opts) Allocator.Error!Result`), exported from `src/Air.zig`; called from the spine's air-passes job (`Compilation/air_passes.zig`, after C5 the `air_passes` section of `src/Compilation.zig`) in Zig's order: Verify → legalize → analyses → codegen; results reach the backend through `codegen.Input` | Oracle in `tests/differential/air_passes.zig` against `Air.interp` (metamorphic pair or certificate), never recomputing the pass's own way |
| New backend | `src/codegen/<lang>.zig` + `src/codegen/<lang>/`, exported from `src/codegen.zig`; a tag in `codegen.Backend` (one enum after AA10); one prong in the spine's codegen job; its refusals as coded rows (`codegen.Failure`) | `behavioural` (`--emit-verilog`) is the newest complete one |
| New CLI flag | `src/next/cli/args.zig` (parse) + `Options.zig` (field) + `usage.zig` (text); the resolved setting in `src/next/Compilation/Config.zig`; read by the job that needs it; a row in `tests/argv.zig`; a doc transcript when user-visible. After C5: `src/main.zig` (Z1) and `src/Compilation/Config.zig` | Config is resolved once at the edge; jobs never read `Options` |
| New `diff-*` oracle | `tests/differential/<name>.zig` (header names the oracle); a row in `build/rewrite.zig`'s steps table (`build/rewrite_comp.zig` when it spawns the binary), `.reads` naming every list file; `tests/differential/<name>.xfail` with named lines. `tools/gate.sh` finds it through `zig build -l`. After C6: `tests/oracles/` and `build/oracles.zig` | A step that does not spawn `zig` is a cache keyed on harness, fixtures and lists: declare every input |
| New syntax / Vir instruction | `lib/std/vams/tokenizer.zig`, `Parse.zig`/`Parse/`, `Ast.zig`, `AstGen/<area>.zig`, `Vir/Inst.zig` (tag + `Payload`); Sema walks it through `Vir.bodies`/`Vir.operands` (AA5) | Names the file resolves alone are `decl_ref`s; everything else a `str_ref` Sema resolves (`Vir.zig:1-7`) |
| New interned key | `src/InternPool.zig` `Key` variant + `Tag` + `get`/`indexToKey` prongs + a well-known index only when a constant is used by more than one stage | Keys hash by exact bits (`InternPool.zig:1-8`) |
| New Zcu or Sema table | `src/Zcu.zig` field (elaboration output) or a `Sema` field (lowering scratch, `Sema.zig:60-130`), with the six DOD answers in its doc comment and one writer file named there | Existence table, not a flag column; typed `enum(u32)` index with `none` |
| A walk over Vir or Air | Vir: `Vir.bodies`/`Vir.operands`; Air: `Air.Liveness.Operands` (after AA9) or the class switch with a `// else:` reason | No visitor hooks found by `@hasDecl`: a hook is a parameter |
| Shared data between Sema and a backend | the IR's module (`Air`, `Air.Device`, `std_sim.Program`), never `sema` | A backend may read `Zcu`/`sema.digital.Lowered` (as Zig's codegen reads `Zcu`); it never calls a Sema function |

## 5. AGENTS.md Layout, proposed (lands with C5's last group; paths per switch.md Appendix B)

```markdown
## Layout

Laid out like the Zig compiler: `src/` is the compiler, `lib/std/` is what it
ships, `tests/` the tests, `tools/` the scripts. One pipeline:
`vams` (preprocess, parse, AstGen → Vir) → `sema` (elaborate → Zcu; lower →
Air + Air.Device, or the digital `std_sim.Program`) → `Air` passes → `codegen`
(text) → `link` (spawns `zig`). `src/Compilation.zig` is the spine: it alone
reads files, owns threads and runs the jobs in order.

- `lib/std/`: everything a `vera` artifact links or a host compiles against.
  `vams.zig` + `vams/` (Zig's `lib/std/zig`): `tokenizer`, `Ast`, `Parse`,
  `Preprocessor`, `AstGen`, `Vir` (the ZIR), `Diag` (the ErrorBundle, its
  `Wip`, `codes.zon`), `SysFn` (the one system-function table), the format
  readers `spice` and `libmap`. `kernels.zig` + `kernels/` (the device math,
  over Gompute), `sim.zig` + `sim/` (the runtime of emitted executables and
  `.v` devices), `contract.zig` + `contract/` (the device ABI, installed as
  `share/vera/contract{.zig,/}`), `osdi.zig` + `osdi/`. `lib/vpi/`: the VPI
  library. The build embeds `lib/` into `vera` (`build/common.zig`
  `simSources`).
- `src/`: `main.zig` (the driver and its flags), `lsp.zig`,
  `Compilation.zig` + `Compilation/{Config,legacy}.zig` (the spine),
  `Zcu.zig` (the compilation unit's tables), `InternPool.zig`,
  `sema_root.zig` (the `sema` module's root) with `Sema.zig` + `Sema/` (one
  file per transform; `Sema/digital*` the `.v` lowering), `Air.zig` + `Air/`
  (the IR and its passes: `Verify`, `Liveness`, `Interval`, `Float`, `Setup`,
  `call_facts`, `filter`, `interp` (the oracle), `Device` (the MNA tables)),
  `codegen.zig` + `codegen/` (one directory per backend: `zig/` the contract
  device, `exe/` the analog testbench, `digital/` the `.v` executable and
  device, `rtlil/`, `verilog/`, `vpi/`), `link.zig` + `link/`,
  `vpi_host.zig`, `dynlib.zig`.
- Placement of a change (a new Air tag, diagnostic, system function,
  lowering, pass, backend, flag, oracle): `research/plan/arch-audit.md` §4.
- `tests/`: every file a root the build compiles or runs, and VerA's own
  inputs beside them: `unit.zig` + `unit/` (every module's public-API tests,
  one namespace per module), `suite.zig` + `suite/` (the fixture runner),
  `oracles/` (the differential and reference oracles, one root each, their
  `.xfail` lists), `host/`, `canary/`, `rtlil/`, `beh_verilog/`, `osdi/`,
  `vpi_*/`, `refused/`, `generators/`, `downstream/`, the roots `fuzz.zig`,
  `argv.zig`, `generators.zig`, `runners.zig`, `codegen_probe.zig`,
  `rng_reference.zig`, `printf_reference.zig`, `host.py`, and the
  `conformance/` submodule (the VAMS Conformance Suite, run through its
  `conform` harness, `tools/vera.xfail` its baseline). `src/` and `lib/`
  keep only the `test` blocks beside a private declaration they check.
- `tools/`: one file per script; `build.zig` + `build/` (`common.zig`'s
  `module_specs`, `Graph`, helpers; one file per phase: `unit`, `runs`,
  `devices`, `vpi`, `external`, `oracles`).
- Dependency direction: `module_specs` order. `lib/` imports nothing from
  `src/`; `Air` imports no `sema`; `codegen` reads `Air`, `Zcu` and
  `sema.digital`'s output types but calls no Sema function; `link` imports
  no compiler module. No two tracked paths may differ only by case.
```

The skills table's rows that name old paths (`elab/`, `ir/`, `lib/kernels`, `codegen/device`,
`codegen/verilog`) move with it: `data-oriented-design` → "`Air`, `Zcu`, `InternPool`, `Vir`
tables"; `simd-loops` → `lib/std/kernels`; `compiler-construction` → "`lib/std/vams`, `Sema/`,
`Air/`, interning, coded diagnostics"; `spice-engine` → `codegen/zig`.
