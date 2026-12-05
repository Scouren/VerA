# Plan: transition (delete the old compiler and `diff-*`, then make the architecture Zig's)

Planner: transition. Tree read: `transition` @ 89406dba (= lane-b, 2026-12-05). No build was run;
`tools/switch_audit.py` (switch.md Appendix A) was run read-only for the counts. `Z:` =
`/home/omare/Documents/Projects/Zig/Temp_Zig_Fork`. Paths in §3-§5 are the TARGET paths; §1.4 is
the rename map.

Supersedes: `switch.md`'s G0 and its order (the old side goes now, not after F5-F10 pass);
`arch-audit.md`'s "before G0" split (eeb6609f; every AA card is re-based in §4). Still binding
and not restated: the card BODIES of switch.md P6a-c, P8e, C2-C5, C6c (cited by name, with the
deltas), arch-audit §4 (the placement guide), and every `Decision:` of finish.md, switchover.md.
The work after this plan is three lists: `features.md`, `perf.md`, `fixes.md`.

## 0. One screen

- **Order.** Wave 0 freeze (old alive, parallel) → Wave 1 removal (serial) → Wave 2 one place per
  kind of code (moves) → Wave 3 one mechanism per job → Wave 4 close. Then the lists.
- **Size of the removal.** 650 files, 236,525 lines go; 767 files, 224,064 lines stay
  (`switch_audit.py` on this tree; this plan keeps `float`, `format`, `vpi_value` and drops
  `clause`). 40 named build steps go or lose a `-next`/`diff-` name, and the `test-`/`check-`
  steps of 16 old modules (§1.2).
- **Three things block deleting the old source that switch.md's finished cards did not clear.**
  1. The fixture runner and five test roots still LINK the old compiler (P6a-c not done:
     `tests/suite/{Analog,Fixtures,Suite,Reject,SizeSweep}.zig`, `tests/fuzz.zig`,
     `tests/runners.zig`, `tests/generators/{escaped,files,wide}.zig`, `tests/unit/oom_tests.zig`).
     So `suite -- ams`, the stricter of the two judges, has never judged the new compiler.
     Cards H1-H3.
  2. `test -Dnext` had 3 failing steps on 2026-12-04 (`lb-next2.log`: `refused.py --next`,
     `q_only_latch_host`, `tphist_host`); the suite's spawned modes, `test-external -Dnext` and
     the doc transcripts have no recorded run. Card F0, then `fixes.md` FX1-FX3.
  3. PSP103's dv0 checksum differs old against new and was never compared entry by entry
     (g0-measure.md F9). Only the old binary can settle it. Card B3.
- **The last differential gate** (lane-b 89406dba, `zig-out/gate/status`): `test` and every
  `diff-*` exit 0 except `diff-comp`, which fails on a list-format error (comp.xfail names
  `reject_vera_timepoint_reads_iterate.va` twice). comp.xfail holds 5 fixtures; every other
  `.xfail` is empty. K0 fixes the line and reruns once: that run is the record.
- **What the product loses on the day of the flip** (each is a list item, none is hidden):
  `.v --emit-osdi` (FE1), a mixed-signal design under the VPI host (FE5), 2-state `.v`
  executables (decided gone), three fixtures (FE2-FE4), F5-F10 (perf.md), 7 codes only the old
  compiler raises (FX9).
- **Decisions needed from the user:** §6 (five, each with a recommendation).

## 1. Inventory: what is deleted, what is renamed

Machine form: `tools/layout.py` (card L0, from switch.md Appendix A). It classifies every
tracked file of `src lib build tests tools` and fails on a file no row names; its TSV is the
per-file list. The tables below are its totals.

### 1.1 Files

| Path | Files | Lines | Card |
|---|---:|---:|---|
| `lib/{base,diag,frontend,kernels,sim}/` | 217 | 85,252 | R3 |
| `src/{analog,elab,ir,prove,zigbuild,cli,vpi}/` | 204 | 75,968 | R3 |
| `src/codegen/{device,digital,exe,verilog}/` | 141 | 40,520 | R3 |
| `src/Compilation.zig`, `src/Compilation/`, `src/main.zig` (old spine and driver) | 11 | 2,192 | R3 |
| `tests/unit/{codegen,lower,proof,prove_oom,ssa,verilog,parser,preprocessor,diag,rtlil,sim_digital,digital,exe,vpi,zigbuild}_tests.zig`, `contract_names.zig` | 16 | 20,022 | R3 |
| `tests/differential/`: roots `parse preprocess diag spice astgen sim elab lower air kernels link kernels_text stages settle render behavioural clause`, `lower/`, `kernels/{math,scalar,state}.zig`, every `*.xfail` but `air_passes` and `native`, every `*.rulings`, `codegen.decls`, `float.certs` | 51 | about 9,500 | R1 |
| `tools/xfail_classes.py`, `tools/bench/dv0-baseline.tsv` | 2 | 191 | R1 |
| `lib/contract/gm.zig`, `gm/` | 6 | 1,906 | C6c (decision 3) |
| `src/Air/Legalize.zig` (no product caller; decided) | 1 | 342 | AA78 |
| `lib/TODO.md`, `docs/rewrite/` (19 files) → `docs/ARCHITECTURE.md` | 20 | — | D1 |

The rest of `tests/differential/` survives without an old side and leaves the directory (M4).

### 1.2 Build steps

| Step today | After | Card |
|---|---|---|
| `diff-parse diff-pp diff-diag diff-air diff-spice diff-astgen diff-sim diff-elab diff-lower diff-link diff-kernels diff-comp diff-digital-exe diff-digital-device diff-rtlil diff-render diff-behavioural`, `rewrite` | gone | R1 |
| `diff-air-passes` | `test-air-passes` (passes against `Air.interp`; never had an old side) | R1 |
| `diff-native` (alias of `diff-digital-exe`) | `test-exe-native` (list `native` only) | R1 |
| `diff-codegen` | `test-devices` (§2), `golden-devices` | R1 |
| `diff-float` | `test-float` (certificates over the new verdict alone) | R1 |
| `diff-format`, `diff-vpi-value` | `test-format`, `test-vpi-value` (the new side against a digest file recorded in B1) | R1 |
| `comp-check-race` | `test-check-race` | R1 |
| `vera-next`, `test-vera-next`, `conformance-next`, `vdev-next`, `test-vdev-next`, `test-emit-next[-*]`, `test-next-flip`, `doctest-next`, `vera-vpi-next`, `test-vpi-{escaped,negative,mem,app}-next` | the name without `-next` (`test-vera-next` → `test-cli`); the old twin is deleted | R2 |
| `-Dnext`, `-Dlanguage`, `vera-verilog`/`vera-ams` (`build/unit.zig:73`), `-Dcomp-rebaseline`, `-Dlower-*`, `-Delab-filter`, `-Dfloat-rebaseline`, `-Dmeasure-new` | gone; `-Dcomp-{filter,jobs,j1,memo}` → `-Dgolden-{filter,jobs,j1,memo}`; `-Dcodegen-*` keep their names | R1, R2 |
| `test-<module>` / `check-<module>` for `base kernels diag frontend elab ir analog prove zigbuild device verilog exe vera(old) sim digital vpi(old)` | gone; `comp` → `vera` | R3, M1 |
| `test-osdi_dyn` | `test-osdi` | M3 |
| `golden measure bench-fast bench-versions bench-dv0-selftest tidy-devices bench-run exe-run test-vdev-run rtlil-equiv test-air-ref test-kernels-ref kernels-targets test-link-jobs test-probe test-downstream` and every step of `build/{unit,runs,devices,external}.zig` not named above | stay | — |

### 1.3 Scripts, CI, docs

| File | Lines tied to the old side | Card |
|---|---|---|
| `tools/gate.sh` | step list `awk '$1 ~ /^diff-/'` → the fixed list of §5.2; selftest's planted names | R1 |
| `tools/quick.sh:84-93` | the four filtered `diff-*` → `suite -- ams <stems>`, `suite -- devices <stems>` | R1 |
| `tools/build-slot.sh:6-9,47,57,68` | the words "diff-*, rewrite, test-comp"; selftest's `diff-codegen`, `diff-parse`, `diff-comp` stand-ins | R1 |
| `tools/bench_exe.sh`, `tools/bench/{dv0,tidy_devices,dv0_zig}.py`, `tools/gen_native_v.py`, `tools/refused.py` (`--next`), `tools/doctest.py` (`--vera`) | `vera-next` → `vera`; `bench_exe.sh` and `dv0.py ab` read §2's baselines, not an old binary | R1, R2 |
| `tools/{report,conformance,update-sources,install,package}.py/.sh`, `tools/bench/*.zig`, `packaging/homebrew/vera.rb.in`, `flake.nix` | `lib/contract`, `lib/osdi_dyn` paths (62 files, 128 references) | M3 |
| `.github/workflows/*.yaml` | none names `diff-*` or `vera-next`. `nightly.yaml` gains `test-vdev-run`, `test-air-passes -Dfull-oracles`, `test-float -Dfull-oracles`; `external.yaml` gains `rtlil-equiv`. `test.yaml:22` (macOS, Windows) is why AA1 is first | M4 |
| `AGENTS.md` Layout, Building (3 bullets), Building with many agents (fact 3, items 3-4), the skills tables' paths; `TESTING.md` Domains (25 old paths), tier "Rewrite gate"; `tests/README.md` (the `golden` row, Layout); `CONTRIBUTING.md` unchanged | §5 | D1 (the user approves AGENTS.md) |
| `docs/specification/Vague_Decisions.md` (349 citations of old paths), comments citing a deleted file (110 in `src/Sema`, `lib/std`) | cite the clause, or the new file | D1 |
| Doc transcripts: branch `doctest-next-transcripts` dfcb6422 (60 files, 57 classed intended) | merged by R2 | R2 |

### 1.4 Renames (the rename map; one `git mv` each)

| From | To | Card |
|---|---|---|
| binary and step `vera-next` | `vera` | R2 |
| `src/sema.zig` | `src/sema_root.zig` (module name `sema` unchanged) | AA1 |
| `src/next/main.zig`, `src/next/cli/*` | `src/main.zig` (one file, Z1) | M1 |
| `src/next/lsp.zig`, `lsp_diagnostics.zig` | `src/lsp.zig` (one file, Z2) | M1 |
| `src/next/Compilation.zig`, `src/next/Compilation/*` | `src/Compilation.zig`, `src/Compilation/*`; module `comp` → `vera` | M1 |
| `src/next/Compilation/libmap.zig` | `lib/std/vams/libmap.zig` (AA6) | M1 |
| `src/codegen/bench{.zig,/}` | `src/codegen/exe{.zig,/}` | M2 |
| `src/codegen/digital_next{.zig,/}` | `src/codegen/digital{.zig,/}` | M2 |
| `src/codegen/behavioural{.zig,/}` | `src/codegen/verilog{.zig,/}` | M2 |
| `lib/contract{.zig,/}`, `lib/osdi_dyn{.zig,/}` | `lib/std/contract{.zig,/}`, `lib/std/osdi{.zig,/}` (installed paths unchanged) | M3 |
| `tests/differential/<survivor>` | `tests/<root>.zig` + `tests/<root>/` (table in M4) | M4 |
| `build/rewrite.zig`, `rewrite_comp.zig` | `build/oracles.zig`; `build/vpi_next.zig` into `build/vpi.zig` | M4 |
| 17 public-API test files in `src/`, `lib/` | `tests/unit/<namespace>.zig` (switch.md C3b's table) | M4 |
| `src/Sema/call_facts.zig`, half of `src/Sema/filter.zig`, `src/codegen/zig/Liveness.zig` (its Air half) | `src/Air/{call_facts,filter,Liveness}.zig` | AA2, AA9 |

## 2. What replaces each check the diff gave

The old compiler was one oracle: "an independent implementation agrees". What remains are the
oracles that never needed it. A golden is "unchanged", not "right": it guards refactors only, and
its provenance is the last differential gate (K0).

| Old step | The class it caught | Oracle that remains | Gap accepted |
|---|---|---|---|
| `diff-parse`, `-pp`, `-astgen`, `-elab`, `-lower`, `-sim`, `-comp`, `-digital-exe`, `-digital-device` | wrong accept, refusal, value or transcript on a fixture | `conformance` (`//! reject`, `ok=` lines, `.expected.txt/.vcd`); `suite -- ams/devices` (the stricter judge: code text, tautologies, asserts-nothing, after H1-H2); `golden` for refactors | a wrong value no fixture checks |
| `diff-diag`, `diff-render` | diagnostic text and locations | doc transcripts (`doctest`); `suite`'s reject substrings; `golden`; `tools/refused.py` | wording no transcript shows |
| `diff-codegen` | a device's rows, Jacobian, charges, bit for bit at 1,000 points | `test-devices`: the new strict device against itself (`dyn.zig`: revert, central difference, `contract.validate`), versioned against strict, **and the metamorphic relations below**; `tests/host/*_host.zig` hand values; `suite -- --certify` (FD); `golden-devices` digests (P5B2); `dv0.py gate` against frozen checksums | a value wrong the same way at every point, with a consistent derivative |
| `diff-float` | a W0650 printed or withheld without cause | `test-float`: every `.strict` unit has a witness input (`Air.interp` sees ±inf/NaN) or a named `float.xfail` line; every proved unit survives 1,000 falsification points | — (stronger: all units, not the 251 that differed) |
| `diff-kernels`, `diff-air`, `diff-link` | kernel math, folds, link jobs | `test-kernels-ref` (f128, lane = scalar), `kernels-targets`, `test-air-ref`, `test-link-jobs` (P8a-c, landed) | — |
| `diff-format` | every `$swrite` conversion | `test-format`: `format_gen.zig`'s 27 modules against `tests/format.sha256` (B1); `tests/printf_reference.zig` (glibc) | the 15 ruled conversions rest on §9.4.3 alone |
| `diff-behavioural` | `--emit-verilog` text | `test-external` (verilator, iverilog read it), `tests/beh_verilog` pinned text, a fifth `golden` row | — |
| `diff-rtlil` | `--emit-rtlil` equivalence | `rtlil-equiv` against `tests/rtlil/*.expected.il` recorded by the old driver (B2) | fixtures outside `tests/rtlil` |
| `diff-vpi-value` | Table 12-4 value text, random four-state | the suite's `.c` applications; `tests/vpi_value.sha256` over the same seeded draws (B1) | — |
| `diff-native` | native step against interpreter | `test-exe-native` (unchanged) | — |
| `measure`, dv0 `ab`, `bench_exe.sh`, `-Dcodegen-gate` | F5-F10 against old | the same tools against `tests/baseline/*.tsv` (B1) | time baselines hold on the recording machine only |

**The diff-only catch that matters most (WRONG1, d1510e92).** dv0's old-against-new checksum
found a wrong number on inst62 and inst1000: the new device honoured a host write to a non-card
row (`c0.r` = 1030 where the design says 1000). diff-codegen missed it because its card wrote
only the root's rows. The class is "the device honours state it must not". What covers it with
no old side (R1 lands all three):
1. `test-devices`: *a host write to a non-card row changes nothing*: `Card.host_only` rows
   perturbed against unperturbed, every output equal bit for bit (VAMS §3.4.5, VD 2.9; the
   relation d1510e92 names).
2. `dv0.py`: *every cell of inst-N stamps what the one cell of inst-1 stamps*, at a bias that
   gives each cell the same branch voltage (over `OSDI_HOST_DUMP`, N = 1, 4, 62).
3. `dv0.py gate tests/baseline/dv0-old.tsv`: 12 of 16 devices had old = new checksums; those 12
   are frozen with that provenance. The 4 that differ (diode, mos_exp, tanh_amp in fast-math
   units; psp103 unexplained) are frozen only after B3 rules each.

**First card (B1): freeze the old compiler's numbers.** Tag `old-final` on the freeze commit, so
anything B1 misses is re-measurable from history. Files, each with a header line (commit, Zig,
CPU model, date, command):

| File | From | Read by |
|---|---|---|
| `tests/baseline/measure-old.tsv` | `measure -Doptimize=ReleaseFast -Dmeasure-mode=text -Dmeasure-record=…` (old rows: fixture, lang, wall, CPU, RSS), idle machine; ESPice's 73 models from `g0-measure/measure.py` | `measure -Dmeasure-gate` (F5, F6) |
| `tests/baseline/text-old.tsv` | `g0-measure/f7-suite.tsv`, `f567-espice.tsv` (`old_bytes`), re-run at the freeze commit | `test-devices -Dcodegen-gate` (F7) |
| `tests/baseline/build-old.tsv` | `diff-codegen -Dcodegen-gate -Dcodegen-cache=<empty>`: old ms per batch (1,466,393 ms total at 84d358de) | the same gate (F8) |
| `tests/baseline/dv0-old.tsv` | `dv0.py ab` old side, 16 devices, with B3's ruling column | `dv0.py gate` (F9) |
| `tests/baseline/exe-old.tsv` | `bench_exe.sh 5`: old native seconds and stdout sha256 per design | `bench_exe.sh` (F10) |
| `tests/baseline/conformance-old.tsv` | `zig build conformance` (old `vera`): name, status | R2's gate (same names, same status) |
| `tests/format.sha256`, `tests/vpi_value.sha256` | the NEW side of `diff-format`, `diff-vpi-value` at their last green run | `test-format`, `test-vpi-value` |
| `research/baseline/rulings.tsv` | every `*.rulings`: file, count, clause histogram (1,724 lines) | the CHANGELOG (D1) |

## 3. The target architecture

### 3.1 Components against Zig's

`M` = matches; the card is what makes it match. Kept deviations are in 3.5.

| Zig (`Z:`) | VerA, target | Owner (the one writer) | Card |
|---|---|---|---|
| `lib/std/zig/tokenizer.zig`, `Ast.zig`, `Parse.zig` | `lib/std/vams/{tokenizer,Ast,Parse}.zig` + `Ast/`, `Parse/` | Parse writes `Ast` | M |
| (none) | `lib/std/vams/Preprocessor.zig` + `/` (request-driven, no I/O) | — | kept |
| `AstGen.zig` → `Zir.zig` | `lib/std/vams/AstGen.zig` + `AstGen/` → `Vir.zig`, `Vir/Inst.zig` | AstGen writes `Vir`; `Vir` exports its own iteration (`bodies`, `operands`) | AA5 |
| `BuiltinFn.zig` | `lib/std/vams/SysFn.zig` (`EnumArray` table) | — | M |
| `ErrorBundle.zig` + `Wip` | `lib/std/vams/Diag.zig`, `Diag/{Wip,codes.zon,render,suggest,Levels}.zig` | `Wip` appends; one dedupe key | AA4 |
| manifest readers in `lib/std/zig` | `lib/std/vams/{spice,libmap}.zig` | — | M1 |
| `InternPool.zig` | `src/InternPool.zig` | — | M |
| `Type.zig`, `Value.zig` | `src/Type.zig`, `src/Value.zig` over `InternPool.Index`; `Sema.Ty`, `Sema.Value` gone | InternPool | Z7a |
| `Zcu.zig` (`failed_*`) | `src/Zcu.zig` (`failed`, one writer: `Sema.fail*`) | Sema | M (AA11 deferred) |
| `Sema.zig` + `Sema/` | `src/Sema.zig` + `src/Sema/<transform>.zig`, `src/Sema/digital/` | one file per construct (`docs/ARCHITECTURE.md` table) | kept split |
| `Air.zig` | `src/Air.zig`: tags, `tag_info`, `operands`, `bodies`, `typeOf` | Sema writes `Air`; nobody reflects over payloads | AA9 |
| `Air/Verify.zig`, `Air/Liveness.zig` | `src/Air/{Verify,Liveness}.zig` | the spine runs them | AA3, AA9 |
| `Air/Legalize.zig` | deleted | — | AA78 |
| (none) | `src/Air/{Interval,Float,Float/,Setup,call_facts,filter,Device,interp,tan}.zig` | each pass returns its result and its own `Diag` | AA2, AA4 |
| `Zcu/PerThread.zig:4786-4810` (the pass order) | `src/Compilation.zig` `airPasses` (§3.2) | the spine | AA3 |
| `codegen.zig` `importBackend` | `src/codegen.zig`: one `Backend` enum, `generate` | — | M2 |
| `codegen/c.zig` (`DeclGen`, `Function`) | `src/codegen/zig{.zig,/}`: `DeclGen`, `Function`, `Lanes`, `ops/` | reads `Air`, `Air.Device` and `Input`'s analyses only | AA2, AA9 |
| other backends | `src/codegen/{exe,digital,verilog,rtlil,vpi}{.zig,/}` | a backend = a `Backend` tag = one file + one directory | M2 |
| `link.zig`, `link/` | `src/link.zig`, `src/link/` (spawns `zig`; imports no compiler module) | — | M (R3 sheds the old engine path) |
| `Compilation.zig` | `src/Compilation.zig` (+ `Compilation/Config.zig`, `legacy.zig`): jobs in order, the one reader, `getAllErrors` | the spine | M1, Z3 |
| `main.zig` | `src/main.zig` (flags inline), `src/lsp.zig` | — | M1 |
| `lib/std` (shipped) | `lib/std/{vams,kernels,sim,contract,osdi}`; `lib/vpi/` (the C-ABI library) | — | M3 |
| `test/` | `tests/<root>.zig` + `tests/<root>/`; fixtures in the `conformance` submodule | one root per step | M4 |

### 3.2 The fixed order

One function per row, called from `Compilation.runJob` and nowhere else. A stage is a pure
function of its input; only the spine reads files or owns threads.

```
read_inputs → spice → preprocess → astgen (one per unit, parallel) → sema_top (Sema.elaborate → Zcu)
analog : sema_analog (Sema.analyze → Air, Air.Device)
         → airPasses:  Air.Verify.check          (safety builds; Z:PerThread.zig:4788)
                       Air.Liveness.analyze      (core body, once)
                       Air.Setup                 (invariance: E0531, hoisting, $limit)
                       Air.Float.analyze         (Interval inside; verdict + its own Diag)
         → codegen(Backend, Input{air, ip, device, liveness, setup, verdict}) → link → run
digital: sema_digital (→ std_sim.Program) → codegen(.digital_exe | .digital_device | .rtlil) → link → run_digital
errors : getAllErrors = each stage's own diagnostics (preprocessor, spice, Vir.diag per unit, zcu.failed,
         float.diag, the spine's), merged in source order into one fresh bundle per call
```

### 3.3 The rules, and the check that enforces each

`tools/layout.py` runs in `check` (under 1 s: `git ls-files` and regexes). A rule that is not
true yet is a `pending <card>` line in it; a pending rule that passes fails the run, so the card
that makes it true deletes its line. That deletion is each card's red-first test.

| # | Rule | Check | Card |
|---|---|---|---|
| RL1 | No two tracked paths differ only by case | fold and compare `git ls-files` | AA1 |
| RL2 | Every tracked file of `src lib build tests tools` matches exactly one row of the path table (the Layout, as regexes) | unmatched path fails | L0 |
| RL3 | Imports follow `module_specs` order; a relative `@import` stays inside its owner's files (`src/Air*`, `src/Sema*`+`Zcu`+`sema_root`, `src/codegen*`, `src/link*`, spine) | the build (module rows) + a resolve of every relative import | L0 |
| RL4 | `codegen` reads `sema` only as data: `sema.Zcu`, `sema.digital.{Lowered,Port,Vpi}`, `sema.Sema.{Analysis,Vpi,VpiAttr,Bind}` | any other `sema.` token under `src/codegen/` (tests excepted) fails | AA2 |
| RL5 | One Vir walker: payload reflection (`Inst.Payload(`, `inline else => \|t\|` over `Inst.Tag`) only in `lib/std/vams/Vir.zig`; no `@hasDecl(@TypeOf(` on a visitor in `src/` | grep | AA5 |
| RL6 | One Air walker: operand enumeration only in `src/Air.zig` (`operands`, `bodies`); passes and backends call it | `else => switch (class)` operand loops outside `Air.zig` fail (named allowlist) | AA9 |
| RL7 | One diagnostics path: Sema reports through `Sema.fail`, `failRule`, `failArg` (the only `zcu.failed.append`); a pass returns its own `Diag`; `Diag.Wip` is built only in `lib/std/vams/`, `src/Compilation.zig`, `src/Air/Float*`, `src/vpi_host.zig` | grep `failed.append`, `Wip.init`, `.build(` outside the allowlist | AA4 |
| RL8 | One dedupe rule: `Wip.Key`; no `seen` map and no `dedupe` flag elsewhere | grep `dedupe` outside `Diag/Wip.zig` | AA4 |
| RL9 | Passes run from `Compilation.airPasses` only | `Air.(Setup\|Float\|Interval\|Liveness\|Verify).` followed by `analyze\|check\|init\|dataInvariance\|timepoint` under `src/codegen/` or `src/Sema` fails | AA3, AA9 |
| RL10 | One refusal path: a refused source is a coded diagnostic in the bundle; no `not_built`, no `error.Unsupported` crossing a module boundary uncoded | grep `not_built\|notBuilt`; `error.Unsupported` only inside `src/Sema/digital/`, `src/codegen/rtlil/` and one mapping site each | AA12 |
| RL11 | Tests of a public API live in `tests/unit/`; `src/` and `lib/` hold no `test.zig`, `tests.zig`, `*_test.zig` | path regex | M4 |
| RL12 | No stale name: `vera-next`, `diff-<step>`, `tests/differential`, `src/next`, `digital_next`, `codegen/bench`, an old directory, `lib/contract`, `lib/osdi_dyn` (history excluded: `research/`, `CHANGELOG.md`, `TODO.md`) | Appendix A's second pass, `--final` | each wave; D1 |
| RL13 | Every `Air.Inst.Tag` and `SysFn.Tag` has its table rows (`tag_info`, `SysFn.table`, `Air.call_facts.table` as `EnumArray`) and reaches the pass oracles | the compiler; AA78's name-list test | AA78 |
| RL14 | One type system: a lowered value's type is a `Type` (a view of an `InternPool.Index`); `Sema.Ty` does not exist | grep `\bTy\b` under `src/Sema*` | Z7a |

### 3.4 Placement

arch-audit §4 is the guide (new Air tag, check, system function, lowering, pass, backend, flag,
oracle, syntax, interned key, table, walk). D1 moves it into `docs/ARCHITECTURE.md` with these
changes: paths per §1.4; "new `diff-*` oracle" becomes "new oracle: `tests/<name>.zig`, a row in
`build/oracles.zig`, a line in §5.3's map"; "a walk over Air: `Air.operands`"; a new row:

| Change | Where | Rule |
|---|---|---|
| A construct VerA does not implement yet | its `unsup` row in `codes.zon` (key `unsup-<std>-<clause><letter>`), raised by `Sema.fail` at the place the construct would be lowered; a fixture under `tests/refused/<flag>/` | The feature backlog is `tools/diag_gaps.py report`'s "refused" column; implementing it deletes the raise site and moves the fixture into the suite |
| A baseline or digest | `tests/baseline/<what>-old.tsv` (frozen) or `tests/<root>.sha256`, with the header line | never edited by hand; re-recorded by its step's `-D…-record` |

### 3.5 Kept deviations (do not copy Zig)

The Preprocessor; the module split (`check-<module>`, an enforced direction); `Sema/` split by
construct; `Air.Device`, `Float`, `Setup`, `Interval`, `interp` (the oracle); the digital IR
being `std_sim.Program`; serial jobs (Z9 dropped); `link` spawning `zig`; lint levels and the
coded catalogue; `src/Sema/digital/sites*` until the RTLIL emitter owns its refusal order
(vbackends T8; not a card here); `Compilation/legacy.zig` until the code rename (`fixes.md` FX21).
Not audited by this plan: whether the four constant evaluators (`Sema/eval*.zig`,
`eval_1364*.zig`, `Sema/fold.zig`, `Air/interp.zig`) can share a table.

## 4. Cards

Every card: one agent, one session, one worktree (`ln -s <main>/.zig-cache`), the build through
`$S/build.sh W <step> > log 2>&1; echo $?`. "IDENTICAL" = `golden -Dgolden-against=<g0>` and
`golden-devices -Dcodegen-golden-against=<g0>/devices.tsv` exit 0. From R1 on the gate is
`tools/gate.sh W` (§5.2). Sizes: S under a day, M one to three days, L more. Skills: `zig` plus
the one named.

### Wave 0: freeze (the old side alive; all parallel, disjoint files)

AA1 lands first: it is what lets the tree check out on macOS and Windows. B1-B4 land before
anything of Wave 1. One shared file: `build/unit.zig` (L0 adds `check`'s dependency; H1 and H2
edit `suite_mod`'s imports; H3 `fuzz_test` and `gen_mod`): one row each, rebased.

| Card | What, exactly | Oracle | Size, skill |
|---|---|---|---|
| **K0** (lead) | (1) Delete comp.xfail's duplicate line 4; (2) fold, all BEFORE the removal: impl-say-int 037e9809's two commits 77ea2010 (P5B2: B4 needs it) and 31411505 (FRAMES), impl-p13's 4c952b36 (FLOATMEM), impl-perf-b's 504b7845 (`getAllErrors` twice), c67e5998 (g0-measure + TSVs: B1 starts from them), eeb6609f (arch-audit.md; already cherry-picked onto `transition`). dfcb6422 is folded AFTER, by R2; (3) one full `tools/gate.sh`: the last differential gate; (4) save each stopped agent's uncommitted work as `research/plan/patches/wip/<CARD>.patch` (`git -C <wt> diff -- . ':!tests/conformance'`): SAYHOIST2 (impl-harvest, 209 lines), DUPCLEAN (impl-lower-codes), REFUSEDW (impl-p13), F10 (impl-tx3), F9ABS, F8GEN, SEMAHEAP (impl-perf-a), TOOLCHAIN; (5) tag `old-final` | gate exit 0 | — |
| **L0** | `tools/layout.py`: switch.md Appendix A verbatim, plus RL1-RL14 with `pending` lines, plus `selftest` (plants: a case twin, an unmatched path, `sema.Sema.analyze` under `src/codegen/zig/`, a `test.zig` under `src/`, a pending rule that passes). `build/unit.zig` `check` depends on `python3 -I tools/layout.py . --check` and on `selftest` | selftest names each plant; `check` exit 0 | S, `codebase-clean-code` |
| **AA1** | `git mv src/sema.zig src/sema_root.zig`; `build/common.zig:59` path; grep `sema.zig` in `build/ tools/ tests/` | `git ls-files \| sort -f \| uniq -di` prints `src/sema.zig` before and nothing after (L0 then holds it as RL1); `check`, `test` | S |
| **B1** | §2's table: record the nine files on an idle machine at K0's commit (ReleaseFast both drivers); each with its header. `tests/format.sha256` and `vpi_value.sha256` need a `-Dformat-record` / `-Dvpi-value-record` option in their roots (the P5B2 pattern: sorted `<name>\t<sha256>`, header, fail by name) | re-run each recorder twice: RSS, bytes, digests equal; times within `dv0.py`'s TOL | M, `test-plan` |
| **B2** | switch.md P8e: `tests/rtlil/{counter,fold_1364,null_ports}.expected.il` from the old `vera --emit-rtlil` (first line `# recorded by vera <sha>`); `tests/differential/rtlil_equiv.zig` compares the new text with the file through `comp/yosys.zig` | planted canary still fails; one flipped cell type → red (`nix develop .#external`) | S, `writing-perfect-verilog` |
| **B3** | `OSDI_HOST_DUMP=1 osdi_host` (0684cf25) on psp103, diode, mos_exp, tanh_amp, old against new, entry by entry. Each differing entry: inside a fast-math unit and within `ulps.zig`'s bound → a ruling column in `dv0-old.tsv`; else a wrong number → reduce, decide by an oracle independent of both (hand value, OpenVAF `psp103.snap`), red test, `fixes.md` line | every entry ruled or carded; nothing "differs" unexplained | M (opus), `spice-engine` |
| **B4** (lead) | After K0 and 77ea2010: `golden -Dgolden-record=.zig-cache/vera-golden/g0`, `golden-devices -Dcodegen-golden-record=…/g0/devices.tsv`; `PROVENANCE`; `tar --zstd` outside the tree with its sha256 | record twice: IDENTICAL | — |
| **H1** | switch.md P6a unchanged: `tests/suite/{Analog,Fixtures,Suite}.zig` spawn `vera --run` (one child per fixture, `comp/fixture.zig` `argv`'s rules), `--certify`, `-DVERA_PERTURB`; the batch path and per-phase timing columns go. Run with `-Dnext` | `tests/canary/EXPECT.tsv` same 20 answers; then `suite -Dnext -- ams`: every FAIL becomes a named `tests/suite.xfail` line and a `fixes.md` item, compared by name with `conformance-next` | L, `test-plan` |
| **H2** | switch.md P6b: `tests/suite/Reject.zig` (`--lint`, headlines by bracketed code), `SizeSweep.zig` (`--emit-zig -o`, file length). Includes DG4: `--sim=verilogA` for fixtures under `verilog-a/` (clears `untested E0250`) | canary rows `reject_*` unchanged; `diag_gaps.py check` | M, after H1 |
| **H3** | switch.md P6c: `tests/fuzz.zig`, `tests/runners.zig`, `tests/generators/{wide,files,escaped}.zig`, `tests/unit/oom_tests.zig` on `Compilation.create/update/getAllErrors` with `Config.overlays`; `build/unit.zig`, `build/runs.zig` imports `comp codegen link std_sim` | `files` row: 65,535 includes are E0154, one fewer is not; a dropped `errdefer` in `Compilation.create` → `oom_tests` red | M, `test-plan` |
| **F0** | Run and tabulate (step, first error, owner) into `research/plan/flip.tsv`: `test -Dnext --summary failures`; `suite -Dnext -- devices`; `-- ieee1364 --native`; `-- vpi`; `.#external` `test-external -Dnext`; `doctest-next` on a scratch merge of dfcb6422. Known on 12-04: 3 steps (FX1-FX3) | every failing step has a `fixes.md` id marked "flip blocker" | S |

### Wave 1: the removal (serial: R1 → R2 → R3; one agent each; branch `transition-rm`)

Needs K0, B1-B4. R2 needs H1-H3 and every F0 row fixed or a named marker. Each keeps IDENTICAL.

| Card | What, exactly | Oracle | Size |
|---|---|---|---|
| **R1** retire the differential | switch.md C1's delete and edit lists (the 51 files of §1.1; `build/rewrite.zig` rows; `sides.zig` old side; `comp.zig` `oldRun`, `Memos.old`, rulings, `frontEndTiebreak`; `judge.zig` `owner*`, `stageOf`), plus: (a) §1.2's renames so no step is named `diff-*`; (b) `tests/differential/codegen.zig` `compare`: the reference is the new strict device; add §2's relation 1 as a failing-by-name check (relation 2 is (e)'s, in `dv0.py`); `Decls`, `settle`, the list readers go; (c) `float.zig`: every unit of every fixture, verdict against certificate, list `float.xfail` (`<path> <unit> no-witness <why>`), sampled in `test`, `-Dfull-oracles` nightly; (d) `measure.zig`: old rows from `tests/baseline/measure-old.tsv` (`-Dmeasure-baseline`, default that file), no old exe; (e) `-Dcodegen-gate` reads `text-old.tsv`, `build-old.tsv`; `dv0.py ab` → `run` + `gate`; `bench_exe.sh` reads `exe-old.tsv`; (f) `golden` gains the `--emit-verilog` row (`.va`, `.vams`); (g) §1.3's `gate.sh`, `quick.sh`, `build-slot.sh` lines; (h) layout.py pending lines for these names | `test`; IDENTICAL; `test-air-ref test-kernels-ref test-link-jobs test-air-passes test-exe-native test-devices test-float test-format` exit 0. Red: one byte flipped in a g0 `.run` → `golden` names it; `host_only` write honoured in a scratch `DeclGen` (revert d1510e92's reset) → `test-devices` names inst fixtures; a `.strict` verdict forced to proved → `test-float` names the unit | M-L, `test-plan` |
| **R2** the flip | switch.md C2 unchanged (`cliExe` = `nextExe`; `-Dnext`, `-Dlanguage`, `gt`, `other_exe`, the `*-next` twins and the old `vpi.library` go; `conformance` builds `conform` from the submodule; `tests/suite/{Devices,Fuzz,Native}.zig` drop two-state; merge dfcb6422; `doctest.py --update` reviewed). Also `tools/refused.py --next`, `runs.zig:132-133` | `test`; IDENTICAL; `conformance` TSV equal by name and status to `conformance-old.tsv` except the lines `fixes.md`/`features.md` name; `suite -- ams`, `devices`, `ieee1364 --native`, `vpi`; `.#external` `test-external rtlil-equiv`; `doctest.py` exit 0 | M, `codebase-clean-code` |
| **R3** delete the old source | switch.md C3 (16 test files, their `tests/unit.zig` namespaces), C4 (573 files; `module_specs` exactly as C4 lists, with `sema_root.zig`; `testRoot`'s `elab` twin; `modules.zig`, `exhaustive_tests.zig` old rows), C4b (`link`'s engine path: `File.buildEngine`, `Zig.Engine*`, `tree.Tree.engine`, `exe.runtime_modules`, `treeOf`). Codes left with no raise site (E1004, E1016, E1020, E1021, E1022, E1101, W0250): one `dead <code> FX9` line each in `tools/diag_gaps.xfail`; never renumbered | `test`; IDENTICAL; `vera --help` byte-equal to R2's; `layout.py` exit 0 (nothing kept imports anything deleted); `build-all -Dtarget=wasm32-wasi`; `diag_gaps.py selftest` | M |

### Wave 2: one place per kind of code (moves only; M1 ‖ M3, then M2, then M4)

`git mv` and import paths; a commit per group; IDENTICAL and `vera --help` byte-equal after each.
M1 and M3 share only `build/common.zig` (one `module_specs` row each); M2 edits what M1 moved;
M4 rewrites `build/`, so it is last.

| Card | What, exactly | Size |
|---|---|---|
| **M1** spine and driver | switch.md C5 groups `spine`, `driver`, Z1 (`cli/{args,Options,usage,global_cache}.zig` into `src/main.zig`), Z2 (`lsp_diagnostics` into `lsp.zig`); AA6 (`libmap.zig` → `lib/std/vams/libmap.zig`, exported by `vams.zig`; its tests run under `test-vams`, names compared with `comm -3`). `src/Compilation/{frontend,backend,errors,air_passes}.zig` move as files (Z3 folds them in Wave 4, after the cards that edit them) | M |
| **M3** lib | C5 group `lib`: `lib/contract*` → `lib/std/contract*`, `lib/osdi_dyn*` → `lib/std/osdi*`; installed paths and `--contract` semantics unchanged; the 62 files of §1.3 | M |
| **M2** backends | C5 group `backends` (`bench` → `exe`, `digital_next` → `digital`), `behavioural` → `verilog`; AA10: `codegen.Backend = enum { zig, exe, verilog, rtlil, digital_device, digital_exe }`, `Compilation.Backend` deleted, `link.Backend` → `link.ZigBackend`, `Config.Backend` → `Config.ZigBackend` | M |
| **M4** tests and build | C3b's 17 test moves (name lists before and after equal); `tests/differential/` emptied: `air_ref air_passes(+/,.xfail) kernels_ref(+kernels/ → kernels_ref/) kernels_targets link_jobs bench_run exe_run vdev_run rtlil_equiv measure measure_spawn format format_gen vpi_value float(+float.xfail)` keep their names under `tests/`; `comp.zig`+`comp/` → `golden.zig`+`golden/`; `native/`+`native.xfail` → `exe_native/`+`exe_native.xfail`; `comp_check.zig` → `check_race.zig`; `codegen.zig`+`codegen/` → `devices.zig`+`devices/`; `repo_env.zig`, `tests/repo_options.zig`, `tests/suite_options.zig` → one `tests/env.zig`. `build/oracles.zig` replaces `rewrite*.zig`; `vpi_next.zig` folds into `vpi.zig`. §1.3's workflow lines. Delete RL11's pending line | M |

### Wave 3: one mechanism per job

Chain A (`Compilation/air_passes.zig`, `errors.zig`, `codegen/zig`): AA2 → AA3 → AA4, then AA9
beside AA12 (AA12 shares `errors.zig` with AA4 and nothing with AA9). Chain B (the Sema files):
AA5 → Z7a. Alone: AA78. A, B and AA78 run side by side; shared one-line edits: `src/Air.zig`'s
exports (AA2, AA78, AA9), `tools/layout.py`'s pending lines. Each card keeps IDENTICAL, `test`,
`conformance`.

| Card | What, exactly | Red first | Size |
|---|---|---|---|
| **AA2** Air owns what passes and backends share | arch-audit AA2 unchanged: `Sema/call_facts.zig` → `Air/call_facts.zig` (table an `EnumArray` over `SysFn.Tag`); `codegen.floatRoots` → `Air.Float.roots`; `Sema/filter.zig:47-158` → `Air/filter.zig`; callers `codegen/zig/{setup,state,limit}.zig`, `ops/filter.zig`, `Compilation/air_passes.zig`, tests | RL4 | M |
| **AA3** the order in one place | `Compilation/air_passes.zig` `run`: §3.2's order, `Air.Verify.check` first under `std.debug.runtime_safety`. Measure first on `test`, `conformance`, `test-devices` in Debug: a violation is a Sema bug → a `fixes.md` line, the call lands only green. `src/Air.zig:10` then tells the truth | a hand-built invalid Air through `airPasses` → Verify names it | S |
| **AA4** one diagnostic owner, one dedupe rule | arch-audit AA4: `Air.Float.analyze` returns `diag: Diag` (no `wip` parameter); `errors.bundle` copies it; `Wip.Key = enum { none, place, place_and_message }` replaces `Builder.dedupe`, the W0650 branch and `errors.zig`'s `seen`; `getAllErrors` builds a fresh bundle each call (504b7845's test stays) | RL7, RL8; d443a48b's two tests unchanged | M |
| **AA9** Air owns liveness and operand iteration | `src/Air.zig` `operands`, `bodies`; `src/Air/Liveness.zig` (`used`, `assigned`, `effect`) from `codegen/zig/Liveness.zig`; lanes, `Phase`, `simReads` → `codegen/zig/Lanes.zig`; `Setup`, `Verify`, `Float/Walk` iterate through `Air.operands`; `airPasses` computes core liveness and `Setup.dataInvariance` once into `codegen.Input{ liveness, setup }` (`limit.zig:512`'s call goes) | RL6, RL9; a planted dead read → a `Liveness` self-check names it | L |
| **AA5** one Vir walker | arch-audit AA5: `Vir.bodies`, `Vir.operands`; the ten Sema copies, `digital/vpi.zig` `operandsOf` and `codegen/vpi/analog.zig:240` call them; `discrete_check.walk`'s `skips` hook a required parameter. Starts from `patches/wip/DUPCLEAN.patch` (same files) | RL5; a copy that read a different subset keeps it as an explicit filter with a reason, or gets a red test | M-L |
| **Z7a** one type system | `src/Type.zig`, `src/Value.zig` (views over `InternPool.Index`; well-known `real_type`, `integer_type`, `string_type`); `Sema.Value.ty: Type`; `Sema.Ty` deleted in its 42 files. Mechanical: no new type is formed (sized integers are `features.md` FE15) | compile; a `Sema.Ty` token fails layout.py | M |
| **AA78** the Air oracles | Delete `src/Air/Legalize.zig`, its export, its rows in `tests/air_passes{.zig,/examples.zig}`. arch-audit AA7: a name-list test of `Air.Inst.Tag` against the generator's tags plus a reasoned exclusion list, and against `falsify.oracleSlice`'s | delete `.eload` from the generator → named | S |
| **AA12** one refusal path | The six `notBuilt` sites of `Compilation/backend.zig` (:78, :129, :131, :274, :411, :470) and `vpi_host.zig:488` raise coded `unsup` diagnostics through the bundle (new `codes.zon` rows; the digital lowering's `why.text` is the message of one row until FX16c splits it); `Outputs.not_built`, `not_built_status`, `Backend.digital_lowering`, `frontend.notBuilt` go; the exit status stays 126 for a bundle whose errors are all among these new rows (one comptime set beside `errors.bundle`, the only place a status is set; FX17 widens it to every `unsup` and `limit` row and deletes the set); a `tests/refused/` row per site | RL10; `refused.py` rows red before | M |

### Wave 4: close

| Card | What | Oracle | Size |
|---|---|---|---|
| **Z3** | Fold `Compilation/{frontend,backend,errors,air_passes}.zig` into `src/Compilation.zig` in job order (switch.md C5's Z3 row) | IDENTICAL; `test-vera` names equal | S |
| **C6c** | switch.md C6c: `gm` deleted, `RefOptions.math` defaults to Gompute; re-records the goldens (decision 3) | `test-kernels-ref`, `kernels-targets`; g0→g1 diff reviewed by fixture | M |
| **D1** | §5's text into `AGENTS.md` (the user approves the diff), `TESTING.md`, `tests/README.md`; `docs/ARCHITECTURE.md` from `lib/TODO.md` §2, §3, §11 and arch-audit §1, §4; delete `lib/TODO.md`, `docs/rewrite/`; the CHANGELOG lines (by hand, from `rulings.tsv`); `layout.py --final`: RL12 is 0 | `doctest.py`; `layout.py --final` exit 0; `test` | M |

Counts: Wave 0: 9 agent cards + 2 lead; Wave 1: 3; Wave 2: 4; Wave 3: 8; Wave 4: 3. Width:
three heavy slots (the build machine's cap), so three implementers at once in Waves 0 and 3.

**Deferred, on purpose:** AA11 (`Zcu.Failure` parts as a child table) lands with the first
`fixes.md` item that adds a diagnostic part; `Sema/digital/sites*` (vbackends T8); Z8 (per-file
units), Z10 (dependency tracking) are perf.md items, measure-gated.

## 5. Text for after the transition

### 5.1 AGENTS.md "Layout" (replaces the section; lands with D1)

```markdown
## Layout

Laid out like the Zig compiler: `src/` is the compiler, `lib/` is what it
ships, `tests/` the tests, `tools/` the scripts. One pipeline, in this order:
`vams` (preprocess, parse, AstGen → Vir) → `sema` (elaborate → Zcu; lower →
Air + Air.Device, or the digital `std_sim.Program`) → the `Air` passes →
`codegen` (text) → `link` (spawns `zig`). `tools/layout.py` (in `check`)
holds this section as a table: a file it cannot place fails the build.

- `lib/std/`: every module a `vera` artifact links or a host compiles against.
  `vams.zig` + `vams/` (Zig's `lib/std/zig`): `tokenizer`, `Ast`, `Parse`,
  `Preprocessor`, `AstGen`, `Vir`, `Diag` (the bundle, `Wip`, `codes.zon`),
  `SysFn` (the one system-function table), the readers `spice` and `libmap`.
  `kernels.zig` + `kernels/` (the device math, over Gompute), `sim.zig` +
  `sim/` (the runtime of emitted executables and `.v` devices),
  `contract.zig` + `contract/` (the device ABI, installed as
  `share/vera/contract{.zig,/}`), `osdi.zig` + `osdi/`. `lib/vpi/`: the VPI
  library a C application links. The build embeds `lib/` into `vera`.
- `src/`: `main.zig` (the driver and its flags), `lsp.zig`,
  `Compilation.zig` + `Compilation/{Config,legacy}.zig` (the spine: the only
  reader of files, the only owner of threads, the jobs and the passes in
  order, `getAllErrors`), `Zcu.zig`, `InternPool.zig`, `Type.zig`,
  `Value.zig`, `sema_root.zig` (the `sema` module's root), `Sema.zig` +
  `Sema/` (one file per construct; `Sema/digital/` the `.v` lowering),
  `Air.zig` + `Air/` (the IR; `Verify`, `Liveness`, `Setup`, `Interval`,
  `Float`, `call_facts`, `filter`, `interp` (the oracle), `Device`),
  `codegen.zig` + `codegen/<backend>{.zig,/}` (`zig` the contract device,
  `exe` the analog testbench, `digital` the `.v` executable and device,
  `verilog`, `rtlil`, `vpi`), `link.zig` + `link/`, `vpi_host.zig`,
  `dynlib.zig`.
- One mechanism per job. A walk over Vir calls `Vir.bodies`/`Vir.operands`;
  over Air, `Air.operands`. A diagnostic from Sema goes through `Sema.fail*`
  into `zcu.failed`; a pass returns its own `Diag`; the spine merges them. A
  construct VerA does not implement is an `unsup` row of `codes.zon` raised
  where it would be lowered. A pass runs from `Compilation.airPasses` and
  hands its result to a backend in `codegen.Input`. Where a change goes:
  `docs/ARCHITECTURE.md`.
- `tests/`: one root per build step, `tests/<root>.zig` with its support in
  `tests/<root>/` and its named failures in `tests/<root>.xfail`: `unit`
  (every module's public-API tests, one namespace per module), `suite` (the
  fixture runner; it spawns `vera`), `fuzz`, `argv`, `generators`, `runners`,
  `codegen_probe`, `rng_reference`, `printf_reference`, `bench_fast`,
  `air_ref`, `air_passes`, `kernels_ref`, `kernels_targets`, `link_jobs`,
  `devices` (a device against itself, and its digests), `float` (the
  verdict's certificates), `format`, `vpi_value`, `golden` (every fixture's run as a
  snapshot), `exe_native`, `check_race`, `bench_run`, `exe_run`, `vdev_run`,
  `rtlil_equiv`, `measure`, `host.py`. Inputs beside them: `host/`,
  `canary/`, `bench/`, `osdi/`, `rtlil/`, `beh_verilog/`, `refused/`,
  `vpi_*/`, `downstream/`, `baseline/` (the old compiler's frozen numbers).
  `conformance/` is the VAMS Conformance Suite, a submodule, run through its
  own `conform` harness with `tools/vera.xfail` as its baseline. `src/` and
  `lib/` keep only the `test` blocks beside a private declaration.
- `tools/`: one file per script. `build.zig` + `build/` (`common.zig`'s
  `module_specs`, `Graph`, helpers; one file per phase: `unit`, `runs`,
  `devices`, `vpi`, `external`, `oracles`).
- Direction: `module_specs` order. `lib/` imports nothing from `src/`; `Air`
  imports no `sema`; `codegen` reads `Air`, `Zcu` and `sema.digital`'s
  output types and calls no Sema function; `link` imports no compiler module.
```

Skills tables: `data-oriented-design` → "`Air`, `Zcu`, `InternPool`, `Vir` tables";
`codebase-clean-code` → "`Compilation.zig` as the spine, `tools/layout.py`'s table";
`simd-loops` → `lib/std/kernels`; `api-design` → "`lib/std/contract.zig` (the device ABI)";
`compiler-construction` → "`lib/std/vams`, `Sema/`, `Air/`, interning, coded diagnostics,
goldens"; `writing-perfect-verilog` → "`codegen/verilog`, `codegen/rtlil`, `codegen/digital`";
`spice-engine` → "`codegen/zig`, `lib/std/sim/bench`".

### 5.2 AGENTS.md "Building" and "Building with many agents" (the lines that change)

```markdown
- The steps are the tiers (`TESTING.md`): `check` (pre-commit: type-check,
  `zig fmt --check`, `tools/layout.py`), `test` (the merge gate's fast part),
  `suite -- <mode>` (`ams`, `devices`, `ieee1364`, `vpi`), `conformance`,
  `test-devices`, `test-float`, `test-external` (in `nix develop .#external`),
  `golden`, `measure`, `fuzz`, `build-all`, and `test-<module>`.
- **Memory, not CPU, is the limit.** One corpus step (`suite`, `conformance`,
  `test-devices`, `test-float`, `test-unit`, `golden`, `measure`, `bench-*`)
  peaks near 7.5 GB. […unchanged…]
4. **Narrow before you widen:** `tools/quick.sh <worktree> <base>` (`check`
   plus the `test-<module>` of every module that reaches a changed file, and,
   when only fixtures changed, `suite -- ams|devices` filtered to them); then
   the full gate once, at the end: `tools/gate.sh <worktree>` (`test`, then
   `conformance`, `test-devices`, `test-float`, `test-exe-native` each as its
   own slot call, two at a time). A refactor also holds
   `golden -Dgolden-against=DIR` and `golden-devices` to a snapshot recorded
   before it: byte-identical, or the diff is the change you meant.
```

### 5.3 TESTING.md: the oracle map (replaces "Domains and their oracles" rows that name an old path; the harness rows stay)

| Domain (owner) | Bug class | Oracle | Step, tier |
|---|---|---|---|
| Front end (`lib/std/vams`) | crash, hang | no signal; a diagnostic from the declared set | `tests/fuzz.zig` (`fuzz`, nightly) |
| | wrong accept or refusal | the LRM clause each fixture cites | `suite -- ams/devices` (code text matched), `conformance` (merge) |
| | wide or deep input | the 1 MiB stack; E0154 at the 65,535th file | `tests/generators.zig` (`test`) |
| Elaboration, lowering (`src/Sema`) | wrong value, no crash | hand-derived `CHECK` values; `.expected.txt/.vcd`; a check moved 0.1 % must fail | `suite`, `conformance`; `suite -- --perturb` (nightly) |
| Air passes (`src/Air`) | a wrong proof, fold or liveness | `Air.interp` over generated programs; the f128 reference | `test-air-passes`, `test-air-ref` (`test`; `-Dfull-oracles` nightly) |
| | a float verdict without cause | a witness input per `.strict` unit, 1,000 falsification points per proved unit | `test-float` (sample in `test`, all nightly) |
| | invalid Air from Sema | `Air.Verify` | every Debug compile |
| Device backend (`src/codegen/zig`) | wrong derivative | central difference of the residual | `suite -- --certify` (nightly); `test-devices` |
| | a device honouring state it must not; a lane mask too small | a host write to a non-card row changes nothing; N cells = N × one cell; the #134 perturbation | `test-devices` (merge), `tests/host/field_use_check.zig` |
| | versioned unit differs from strict | bit-equal outside its box, within `ulps.zig` inside | `test-devices` |
| | emitted code wrong for a host | the host that drives it, hand values | `tests/host/*_host.zig` (`test`) |
| | wrong numbers in a real simulator | ngspice on the OSDI decks | `tools/external_analog.py` (`external.yaml`) |
| | lost speed, right numbers | assembly `expect:` lines; versioned never slower than strict | `test-probe` (`test`), `bench-fast`, `bench-versions` (release) |
| `.v` runtime (`lib/std/sim`, `codegen/digital`) | wrong transcript | `.expected.txt/.vcd`; iverilog on ivtest; native step = interpreter; device = `--run` | `suite -- devices --native`, `conformance`, `test-exe-native`, `exe-run`, `test-vdev-run` (nightly) |
| `--emit-verilog`, `--emit-rtlil` | text wrong for a tool | verilator, iverilog; Yosys equivalence to the recorded `.il` | `test-external`, `rtlil-equiv` (`external.yaml`) |
| Kernels (`lib/std/kernels`) | wrong math, RNG, format | f128; lane = scalar; §17.9.3's C listing; glibc `snprintf`; no optional contraction on four targets | `test-kernels-ref`, `kernels-targets`, `test-rng`, `test-printf`, `test-format` |
| VPI (`lib/vpi`, `src/vpi_host.zig`) | ABI or behaviour drift | the `.c` applications' expected stdout; `vpi_chk_error` per invalid argument | `conformance`, `test-vpi-*` (`test`) |
| Link (`src/link`) | nondeterminism, a stale library | 1 job = N jobs, bytes equal | `test-link-jobs`; `conformance.py determinism` (nightly) |
| Driver (`src/main.zig`) | a signal or silent failure on a bad command line | the exit contract | `tests/argv.zig` (`test`) |
| VerA's own refusals | accepts what it cannot lower; wrong code | the clause each `tests/refused/` file cites, the first code by name | `tools/refused.py` (`test`) |
| Diagnostic catalogue | a dead code, an unfixtured rule, a refused clause unlisted | the LRMs' sentence ledgers | `tools/diag_gaps.py check` (`test`) |
| Docs | a transcript that no longer runs | the command's own output | `tools/doctest.py` (`pages.yaml`) |
| Any refactor | unintended change | every fixture's five runs and every device's digest, recorded before | `golden`, `golden-devices` (by hand; nightly against the release's) |
| Speed and size | a regression against the old compiler | `tests/baseline/*.tsv` | `measure -Dmeasure-gate`, `test-devices -Dcodegen-gate`, `dv0.py gate`, `bench_exe.sh` (release) |
| Layout | a file in no place, an import against the direction, a second walker | `tools/layout.py`'s table and rules, its planted faults | `check` |

Tiers: delete the "Rewrite gate" row; `check` gains `layout.py`; the merge row gains
`test-devices` and `test-float` if R1 measures them under the budget, else nightly.

## 6. Decisions for the user

1. **Fold FRAMES (31411505), FLOATMEM (4c952b36), P5B2 (77ea2010), 504b7845 before the removal?**
   Recommended: yes, all four, then one last full gate (K0). They are new-side only; after the
   removal nothing but a golden could vouch for them, and the golden must be recorded after them.
2. **Keep the suite runner and port it (H1, H2: L + M), or delete its fixture modes and rely on
   `conform`?** Recommended: port. `conform` judges exit status, `ok=` lines and expected
   output, and skips `reject`'s code text, `reject-only`, `neighbour`, `warn`/`nowarn` as
   metadata (`harness/conform.c:291`); the suite judges those and also fails tautologies,
   computed wants and loose tolerances (at least 9 of the canary's 20 rows). One runner would be
   fewer degrees of freedom, but `conform` would have to grow first, in the suite's repository.
3. **`gm` out (C6c) inside the transition?** Recommended: yes, as Wave 4's card: two math
   libraries is two mechanisms. It is a contract change (one CHANGELOG line) and re-records the
   goldens; if its reviewed diff changes a verdict it stops and becomes a `fixes.md` item.
4. **Z7a (one type system) before the lists?** Recommended: yes. It is mechanical, and FE2, FE8,
   FE15 need a sized integer type that `Sema.Ty` cannot say.
5. **When does the tree go to `main`?** Recommended: open the draft pull request after R3 (the
   only way to see `test` on macOS and Windows; AA1 makes the checkout possible), merge after
   Wave 4 and after ESPice's port branch (switch.md F13 steps 1-6) builds against it, since
   consumers who follow `main` get the new compiler and its perf.md state that day.

## 7. The queue's open cards, mapped (queue.md is superseded by this plan and the lists)

| Queue card | Here |
|---|---|
| FOLD, LAYOUT, SUITE (lead) | K0; D1; `fixes.md` FX29 |
| ARCHAUDIT's phase gate, DUPCLEAN | Waves 2-3; AA5 (from the saved patch) |
| REFUSEDW, MODZERO, JACBITS | `fixes.md` FX1, FX5, FX4 |
| F10, F9ABS, F8GEN, SEMAHEAP, F5ESP, SAYHOIST2, TOOLCHAIN | `perf.md` PF10-PF12, PF1-PF2, PF15, PF22, PF23, PF19, PF18 |
| UDPCM, OSDICORR | `features.md` FE9a, FE19a |
| switch.md P6a-c, P8e, P11 (rest), C1-C5, C6, C6c, C7, C8 | H1-H3, B2, AA12, R1-R3 and M1-M3, M4, C6c, D1, `layout.py --final` |
| switch.md G0, R0, R1 (release assets), F13, R2 (release); C6b | decision 5; after Wave 4, the lead's; `fixes.md` FX21 |
| finish.md Z1-Z3, Z5, Z6, Z7, Z4/Z8/Z10, M4-M8, DV4-DV6, D-N3 | M1 and Z3, M4, AA9, Z7a, `perf.md` PF23, PF28, PF29, PF20, PF15, PF6, PF11 |

Not verified by this plan (no build was run): every "verify first" in the lists; the state of
`suite -Dnext`, `test-external -Dnext` and the doc transcripts (F0 measures them); whether the
time baselines of c67e5998 need re-recording on an idle machine (B1 does it either way).
