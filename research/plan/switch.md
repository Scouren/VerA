# Plan: switch (prerequisites, G0, C1-C8, F12, F13, release)

Planner: plan-switch. Tree read: `cand7` @ 60db6428 (2026-12-03). No build was run. The two
ready binaries (`vera`, `vera-next`) were run on single files, text emits only.
Supersedes the task tables of `research/switchover.md` §2, §9, §10 and `research/finish.md`
§2 E/F; their `Decision:` lines still bind and are restated in the card that uses them.
Sidecar: `research/plan/switch.tsv`, one row per tracked file (path, fate, to, step, card, note).

An implementer gets ONE card. Each card repeats what it needs; `W` is the worktree, every
command is `tools/build-slot.sh W <step> [args] > log 2>&1; echo $?` (gate on the exit code,
then read the log). One corpus step per call. Stage explicit paths, never `git add -A`.

## 0. One screen

What the code says that the older plans do not:

1. **The lists cannot see what a device declares.** On 17 of 17 sampled devices the new
   backend omits `u_abstol`, `sim_reads`, `lane_masks`, `jac_rows`, `jac_const`, `field_use`;
   on 11 `checkRange` and `constant`; on 8 `Setup`/`setup`/`setup_simparams`; on 5 `q_rows`,
   `q_pattern`, `q_lte`; plus `batch_ok`, `batch_inst`, `batch_lead`, `limit_sim_reads`,
   `u_kinds`, `acceptQ` (§2.1). diff-codegen compares evaluated rows and the 22 contract hosts
   (35 host and device pairs) run on old devices only, so none of it is a list line. Two of
   them change behaviour, not speed: `checkRange` (the runner and the OSDI dyn refuse an out-of-range model card through
   it: `lib/std/sim/bench.zig` `shapeCheck`, `lib/osdi_dyn/setup.zig:126`) and `u_abstol` (the
   host's and the runner's Newton tolerance, `lib/std/sim/bench/solve.zig:32`). Cards P13a-c.
2. **Nothing runs the rest of the tree on the new driver.** Hosts, the argv table, `host.py`,
   the canary, `test-external`, the suite's spawned modes and the 91 doc transcripts take a
   `vera` path and get the old one. 11 of the 15 text-only doc transcripts drift on `vera-next`
   today (§2.2). Card P0 puts the flip behind `-Dnext` now, so C2 is the removal of a flag that
   has been green, and P15 runs the doc transcripts.
3. **`--contract PATH` on the new driver looks for the kernels beside the caller's contract**
   (`src/next/Compilation/backend.zig` `engineModules`: `<dirname(dirname(contract))>/gompute/math.zig`),
   and no checkout has a `gompute/` directory. Five callers pass the checkout's
   `lib/contract.zig`, and so does ESPice's build. Card P14.
4. **`std_kernels` already has the timers** (`lib/std/kernels/ops.zig` `zNextTimer`,
   `zTimerPending`, `zTimerDue`), so P1 is a rename in 16 files and three module lists, not a
   port. The probes of `tests/codegen_probe.zig` all guard old code (P16).
5. **The golden needs no new format**: `tests/differential/comp/memo.zig` `encodeRun`/`decodeRun`
   already store a run with its paths as tokens (P5a).
6. **`link` still carries the old `.v` device's engine path** (`File.buildEngine`, `Zig.engine_root`,
   `exe.runtime_modules`, strings naming `lib/sim`, `lib/kernels`), unused by the new driver (C4b).
7. **The release chain reads `lib/contract*` out of the tag's source archive** in seven files,
   and Gompute's math is in no archive; C5 moves that path and 0.30.0 devices need the kernels
   (R1).

Order: prerequisites (parallel, §3) → G0 → C1 → C2 → C3 → C4 → C5 → C6 → C6b → C6c → C7 →
C8 (F12) → F13 green → R2 (release). C1-C6 keep `golden -Dgolden-against=g0` IDENTICAL.

**Start today, nothing needed from the list work:** P0, P1, P1b, P2+P3, P4, P5a, P7, P8, P9+P10,
P12, P13a, P14, P15, P16, R0 (lead), R1. **Start today but share files with a list lane:**
P13b, P13c (`src/codegen/zig`), P5b (after P13a, same harness files), P6a-c (`tests/suite`, no
lane edits it). **Wait:** P11 (every backend merged), G0 (lists empty), C*, F13, R2.

## 1. Coverage: every file

Computed by the script in Appendix A over `git ls-files src lib build tests tools` minus
`tests/conformance`: **1,393 files, none left over** (SW0, research/plan/rest.md, on 6b208cc0) (the script exits 1 on a path no rule matches).

| Fate | Files | Lines | By step |
|---|---:|---:|---|
| keep | 619 | 161,915 | — |
| move | 109 | 44,828 | C3 17 (Z5: test files out of `src/`, `lib/`), C5 45, C6 47 (`tests/differential` → `tests/oracles`) |
| merge | 15 | 6,044 | C1 3 (the old half goes, P8 wrote the new root), C5 9 (Z1-Z3, `src/next/cli/global_cache.zig`), C6 2 (`build/rewrite*.zig`), C7 1 (`lib/TODO.md`) |
| delete | 650 | 236,725 | P5a 1, C1 53, C3 16, C4 573, C6 1, C6c 6 |

Per directory (lines kept+moved+merged / deleted): `src` 78,529 / 118,680; `lib` 82,320 / 87,158;
`tests` 40,553 / 30,654; `build` 2,331 / 0; `tools` 9,054 / 233.

**The check (nothing kept imports anything deleted).** For every kept, moved or merged `.zig`
file the script resolves each `@import`/`@embedFile`: a relative path must not be a deleted file,
a module name must not be a deleted module (`base`, `kernels`, `diag`, `frontend`, `elab`, `ir`,
`analog`, `prove`, `zigbuild`, `verilog`, `exe`, `sim`, `digital`, `old_interp`, `old_text`,
`vera_build`, and `vera` in its OLD meaning). Today (SW0, 6b208cc0) 41 kept files do; each is owned by exactly one
card, and the script fails on an import with no owner. Result: **exit 0, every one owned**:

| Card | Kept files that must stop importing a deleted module or file |
|---|---|
| P1 | 17: `lib/std/sim/{State,display,eval,files,logic,wide}.zig`, `lib/std/sim/mixed/monitors.zig`, `lib/vpi/print.zig`, `src/Sema/{eval_1364,eval_1364_fn,format,string}.zig`, `src/Sema/digital/{decl,expr,format,sysfn,task}.zig` (`kernels`) |
| P1b | done (3ee6a016) |
| P16 | done (1c4bf98e) |
| P2 | 2: `tests/unit/exhaustive_tests.zig` (`frontend`, `ir`), `tests/unit/modules.zig` (15 old modules) |
| P5a | 3: `tests/differential/comp.zig` (`vera_build`), `tests/suite.zig` and `tests/suite/Suite.zig` (`Golden.zig`) |
| P5b | 1: `tests/differential/codegen/sides.zig` (`diag`, `frontend`, old `vera`) |
| P6a | 3: `tests/suite/{Analog,Fixtures,Suite}.zig` (`exe`, `zigbuild`, old `vera`) |
| P6b | 2: `tests/suite/{Reject,SizeSweep}.zig` (`exe`, `frontend`, `zigbuild`, old `vera`) |
| P6c | 6: `tests/fuzz.zig`, `tests/runners.zig`, `tests/generators/{escaped,files,wide}.zig`, `tests/unit/oom_tests.zig` |
| P8b | done (0354d760) |
| C1 | 2: `tests/differential/codegen.zig` (`settle.zig`), `tests/differential/comp/judge.zig` (`stages.zig`) |
| C3 | 1: `tests/unit.zig` (16 deleted namespaces) |
| C4b | 1: `src/link/Zig.zig` (`@import("sim")` inside the `engine_root` text) |
| C6c | 3: `lib/contract.zig`, `lib/contract/{family,family_check}.zig` (`gm`) |
| plan-vpi | none left today (`tests/unit/vpi_negative_tests.zig` imports no old module) |

**Stale references that are not imports** (path strings, step names, prose) in files that
stay, counted by Appendix A's second pass; the count must be 0 at C8:

| Pattern | References | Kept files | Cleared by |
|---|---:|---:|---|
| an old directory (`lib/{base,diag,frontend,kernels,sim}`, `src/{analog,elab,ir,prove,zigbuild,cli,vpi}`, `src/codegen/{device,verilog}`) | 666 | 140 | C4 and C4b (code: `build/` 46, `src/link/exe.zig` 5, `tests/` 28), C7 (prose: comments in `src/Sema` 82 and `lib/std` 28, `docs/specification/Vague_Decisions.md` 349, `TESTING.md` 24) |
| `lib/contract`, `lib/osdi_dyn` | 121 | 56 | C5 (`build/` 14, `tools/` 31, `tests/` 10), R1 (`packaging/`, `flake.nix`, `tools/install.sh`), C7 (docs 38) |
| `src/next`, `codegen/bench`, `digital_next` | 28 | 14 | C5 |
| `vera-next`, `vera_next`, `conformance-next`, `vdev-next`, `vera-verilog` | 148 | 36 | C2 (`build/` 56), C6 (`tests/differential` 25, `tools/` 22) |
| a `diff-*` step, `tests/differential`, `build/rewrite*`, `tools/gate.sh` | 316 | 74 | C1, C6 (`build/` 113, `tests/differential` 97), C7 |

## 2. What was measured for this plan

### 2.1 Contract declarations the new device does not make (VERIFIED)

`vera --emit-zig F -o o.zig` and `vera-next --emit-zig F -o n.zig`, then the `^pub (const|fn|var) NAME`
sets compared, on 17 devices: `tests/bench/{diode,mosfet,tanh_amp}.va`, `tests/osdi/{diode,resistor}.va`,
`tests/host/{q_only_latch,fmonitor_lines}.va`, conformance `ch05/timer_fixed`,
`ch04/noise_anticorrelated_coefficient`, `ch03/integer_param_low32`, `ch05/vera_reject_step_retry`,
`ch04/multiply`, `ch04/idt_hold_revert`, and `docs/examples/{limit/pnjlim,attributes/lte,noise/table,events/above,compact-model/nmos1}.va`.

| Declared by old only (devices of 17) | Reader | Kind |
|---|---|---|
| `checkRange` (11) | `lib/std/sim/bench.zig` `shapeCheck` (E0377), `lib/osdi_dyn/setup.zig:126` | **behaviour**: an out-of-range card is accepted. comp.xfail shows it twice (`range_card_value_{excluded,below_from}_rejected.va`: `exit status old 1, new 0`) |
| `u_abstol` (17), `u_kinds` (1) | `lib/std/sim/bench/solve.zig:32`, hosts | **behaviour**: the nature's `abstol` is lost; a host falls back to its default |
| `q_lte` (5), `acceptQ` (1) | hosts (LTE step control; the accepted charge) | **behaviour** in a host |
| `sim_reads` (17), `Setup`, `setup`, `setup_simparams` (8), `limit_sim_reads` (2), `field_use` (17), `lane_masks` (17), `jac_rows` (17), `q_rows` (5), `jac_const` (17), `constant` (11), `q_pattern` (5), `batch_ok` (14), `batch_inst` (2), `batch_lead` (1) | `lib/contract/{sim_state,masks}.zig` defaults (the all-read superset), `lib/std/sim/bench/{gates,batch}.zig`, ESPice's bypass and batch paths | performance facts and Debug assertions; #134's perturbation oracle (`tests/host/field_use_check.zig`) passes vacuously with no clear bit |

Declared by new only: `osdi_*` (6, the P3 host tables), and on 12 devices `q`, `evalQ`, `n_q`,
`q_stamps`, `q_site_pattern` (an empty charge set declared where old declares none), `acStim`,
`ac_gens` (4), `noise_tables` (3). `docs/examples/ddt-idt/cap.va` does not compile on the new side
(E0512 "a read of a reactive flow source is not lowered by Sema yet": the lowering lane's class).

### 2.2 Doc transcripts on the new driver (VERIFIED, 15 of 91 run)

`docs/examples/**/*.out` whose commands only write text (`--lint`, `--emit-zig`, `--explain`,
`--help`), run with `vera` = `vera-next` in a copy of `docs/examples`: 11 of 15 drift.

| Class | Transcripts | Whose |
|---|---|---|
| W0650 on `I(p,n) <+ V(p,n)/r`, `r from (0:inf)` (old proves it finite) | `getting-started/{lint,emit}.out`, `using/json.out` text | air passes lane (comp.xfail holds 178 W0650 lines) |
| E0314 `` `rr` is not declared here `` instead of `` `rr` `` with `= help: did you mean `r`?` and the fix-it lines | `getting-started/typo.out`, `using/undeclared.out` | diag text lane (8 E0314 lines in comp.xfail; the fix-it block is in none) |
| `--diagnostics=json`: `byte_start` 161 (new, an offset in the file) against 13621 (old, an offset past the prepended prelude); the label's `byte_end` equals its `byte_start` on the new side | `using/json.out` | **no list covers JSON** (diff-comp runs text mode). Ruling: the file offset is right (old counted the prelude, an old-side bug); the zero-width label is a new-side bug |
| W0650 label wording (new: `a computed expression is not provably finite`; old: `an expression of a probe of node `n` …`) | `using/proof.out` | air passes lane |
| device text (`-1e0` for `-1.0`, `.row = 0` for `@intFromEnum(U.p)`, a `.table = null` field, a grep that no longer matches) | `host/{charges,tables,device}.out`, `noise/emit.out` | intended; re-blessed at C2 |
| `--help`: the `--state` paragraph | `using/help.out` | intended (there is no 2-state mode) |

The other 76 transcripts run `--run`, `--check`, `--emit-so`, `--emit-exe` or `zig`, and were
not run here (no builds). P15 runs all 91.

### 2.3 Status of `switchover.md`'s prerequisite tasks against the tree

| Task | State at 60db6428 | Here |
|---|---|---|
| P1 new modules off `kernels` | not done; 16 files still import it; the timers it said were missing exist | P1, P1b |
| P2 `else =>` guard over new enums | not done (`tests/unit/exhaustive_tests.zig` registry lists only `frontend`/`ir` enums; `tests/unit/modules.zig` lists no new module) | P2+P3 |
| P3 `--certify` | the runtime switch exists (`lib/std/sim/bench.zig:34` `fd_certify = cfg.certify`); no flag, no `Config` field | P2+P3 |
| P4 `measure` | not done (no `measure` step, no `comp.agree`) | P4 |
| P5 golden | not done; `tests/suite/Golden.zig` is the old in-process one | P5a, P5b |
| P6a-c harness off old modules | not done (11 files) | P6a, P6b, P6c |
| P7 harvest | not done | P7 |
| P8a-e oracles as their own roots | not done; `tests/host/vdev_run.zig` and `comp/device.zig` exist (the tiebreak), no step of its own | P8 |
| P9 `vera-next` in `build-all` | not done (`build/rewrite_comp.zig` adds it to `rewrite` only) | P9+P10 |
| P10 install kernels + Gompute, smoke, `nofast_host` | not done (`build.zig` installs `contract.zig` and `contract/` only) | P9+P10 |
| P11 not-built → coded refusals | 7 `notBuilt` sites left in `src/next/Compilation/backend.zig` (`:73, :103, :104, :112, :209, :324, :339`) | P11 |
| P12 `Config.int_systfs`, downstream test | not done (no `int_systfs` on the new side, no `tests/downstream`) | P12 |
| P13 `field_use`, `limit_sim_reads` | not done, and far wider (§2.1) | P13a, P13b, P13c |
| Q7 `gm` deleted | not done (`lib/contract/gm.zig`, `gm/` in the tree; `RefOptions.math` defaults to it) | C6c |
| Z0 strike the 500-line text | not checked (docs only, the lead's) | — |

## 3. Task cards

Order: the cards that can hide a wrong number first (P13a, P13b, P1, P14, P12, P0, P15), then
the oracles the switch stands on (P8, P5b, P5a, P4, P16), then harness and build work, then the
gate, the switch series and the release. Sizes: S under a day, M one to three days, L more.

Every implementer loads `zig` and the one skill its card names, and reads
`~/Documents/Notes/OmarSiwy.github.io/Resources/skills/zig-performance-fundamentals/SKILL.md`
first (data layout before code, `@sizeOf` assertion on a hot struct, `u32` handles, paired
single-condition asserts, a bound on every loop, buffered writers, `zig fmt --check`).

---

### P13a. The declaration-parity oracle in diff-codegen

- **Size** M. **Depends on** nothing. **Skill** `test-plan`. **Clears** no list line; it names
  §2.1's gap by fixture and declaration, which no oracle does today.
- **Root cause (VERIFIED, §2.1).** `tests/differential/codegen.zig` (`compare`) holds the two
  devices' evaluated outputs bit for bit and never asks which optional contract declarations each
  makes. `lib/contract/validate.zig` `AllowedPubDecl` is the complete list of names a device may
  declare (93).
- **Edit.**
  - `tests/differential/codegen/sides.zig`: new `pub fn declNames(arena: Allocator, text: []const u8) Allocator.Error![]const []const u8`:
    every `NAME` of a line that starts `pub const NAME`, `pub fn NAME` or `pub var NAME` (column 0;
    a name ends at the first byte outside `[A-Za-z0-9_]`), sorted, unique. Text, not `@hasDecl`:
    the two sides are built into different libraries, and the texts are already in hand
    (`Ready` holds both). Bound the loop by `text.len`; assert the result is sorted.
  - `tests/differential/codegen.zig`: after both sides generate and before the build, for each
    fixture compute `only_old = old \ new` and `only_new = new \ old` over the names and judge
    each against the new list below. An unlisted difference is the fixture's reason
    (`declaration <name>: old only` / `new only`), reported like any other disagreement; a
    listed name that no fixture differs on fails the run (an unexpected pass), by name.
  - New `tests/differential/codegen.decls`, read like `codegen.xfail` (declare it in
    `build/rewrite.zig`'s diff-codegen row, `.reads`): one line per NAME, `<name> <old-only|new-only> <card or ruling>`.
    It starts with exactly §2.1's names, each citing P13b or P13c, and the new-only ones
    (`osdi_entries`, `osdi_param_fields`, `osdi_param_kinds`, `osdi_param_names`, `osdi_param_name_at`,
    `osdi_param_flags`: `ruling: P3 host tables, additive`; `q`, `evalQ`, `n_q`, `q_stamps`,
    `q_site_pattern`: `P13b: only with a charge site`; `acStim`, `ac_gens`, `noise_tables`: `P13b:
    read one such fixture's old device and say why it declares none`).
    A name is listed once for the corpus, not per fixture: the list is the work queue, about 30 lines.
  - Values, for the names both sides declare as data: `tests/differential/codegen/dyn.zig` gains
    one exported function per device, `facts(out: *[facts_n]u64) void`, writing for each of
    `fact_names = .{ "u_abstol", "u_kinds", "u_nodeset", "q_lte", "jac_const", "constant", "sim_reads", "limit_sim_reads", "lane_masks", "jac_rows", "q_rows", "q_pattern", "jac_pattern", "q_site_pattern", "deriv_reads", "ddx_reads", "state_class", "num_ports", "batch_ok" }`
    a hash of the declaration's value when `@hasDecl(D, name)`, else 0 (`inline for`, all
    comptime-known). Hash the value's `{any}` text through a `std.Io.Writer` that feeds
    `std.hash.Wyhash` (a 256-byte buffer), not its bytes: a struct's padding is undefined and
    `std.hash.autoHash` refuses floats, while the text names enum tags and prints an `f64` by its
    shortest round trip, so two texts differ exactly when two values do. `codegen.zig` calls it
    on both libraries and names the first fact whose hashes differ while both sides declare it.
    `comptime assert(facts_n <= 32)`.
- **Old-side oracle.** The old device's declarations are the reference: every one is emitted by a
  file under `src/codegen/device/codegen/` named in P13b/P13c.
- **Red first.** Run `diff-codegen -Dcodegen-filter='bench_diode|idt_hold_revert'` with an empty
  `codegen.decls`: it must fail naming `checkRange`, `u_abstol`, `sim_reads`, `field_use` (§2.1).
  Then plant: drop `q_stamps` from `src/codegen/zig/DeclGen.zig`'s output for one device → red by name.
- **Commands.** `tools/build-slot.sh W check`; `tools/build-slot.sh W diff-codegen -Dcodegen-filter='ch03_data_types|ch04_expressions'`;
  once, the whole `diff-codegen` (a heavy slot, about 1 h cold) to write the complete name list.
  Lists expected to change: only the new `codegen.decls`.
- **Traps.** `tests/differential/codegen.zig`, `codegen/dyn.zig`, `codegen/sides.zig` are also
  P5b's: P13a lands first. Do not compare texts: the two backends spell literals differently
  (`-1e0` / `-1.0`). `codegen.decls` is deleted at C1 with the other lists, which is only allowed
  when it is empty of card names (G0 condition 1).

### P13b. The declarations that change behaviour: `checkRange`, `checkShape`, `checkCard`, `u_abstol`, `u_kinds`, `u_nodeset`, `q_lte`, `acceptQ`, and `q` declared only with a charge

- **Size** L. **Depends on** P13a. **Skill** `spice-engine`. **Clears** comp.xfail 2
  (`verilog-a/ch03_data_types/range_card_value_excluded_rejected.va`, `range_card_value_below_from_rejected.va`:
  `rw-codegen (run): exit status old 1, new 0`) and the `P13b` lines of `codegen.decls`.
- **Root cause (VERIFIED).** `src/codegen/zig/DeclGen.zig` `genFile` writes none of them (`grep -rn
  'checkRange\|u_abstol\|checkShape\|u_nodeset\|q_lte\|acceptQ' src/codegen/zig` is empty). Readers
  that go quiet: `lib/std/sim/bench.zig` `shapeCheck` (`if (comptime @hasDecl(D, "checkRange"))` →
  E0377; `checkShape` → the `--param` shape refusal), `lib/osdi_dyn/setup.zig:126`,
  `lib/std/sim/bench/solve.zig:32` (`u_abstol` default when undeclared).
- **Edit**, one declaration per commit, each with its `codegen.decls` line removed in the same
  commit; the old emitter is the specification of the text's meaning, the contract's doc comment
  of its type:

  | Declaration | Type the contract checks (`lib/contract/validate_tables.zig`) | Old emitter | Source of the data on the new side |
  |---|---|---|---|
  | `pub fn checkRange(model: *const Model) ?[]const u8` | a hook returning the first offending parameter's name | `src/codegen/device/codegen/card_checks.zig`, `model.zig` | `Air.Device.params` and `Air.Device.paramRanges(d, p)` (`src/Air/Device.zig`); `tests/differential/codegen.zig` `admits(x, ranges)` is the same predicate, written for the harness: emit its logic, do not import it |
  | `checkShape`, `checkCard` | same shape of hook | `card_checks.zig`, `model.zig` | the parameters fixed at compile time (`--param` of a size) and Table 9-29 enumerations |
  | `pub const u_abstol = [n_u]f64{…}` | `[|U|]f64` | `src/codegen/device/codegen/unknowns.zig` | each unknown's discipline nature `abstol` (potential for a node, flow for a branch current): `src/Sema/nature.zig` holds the natures, `Air.Device` the unknowns |
  | `u_kinds`, `u_nodeset` | per unknown | `unknowns.zig` | `Air.Device`'s unknown table; `u_nodeset` from §6.3's nodeset values (`tests/host/nodeset_metadata_host.zig` is the host oracle) |
  | `q_lte` | per charge site | `src/codegen/device/codegen/dispatch_q.zig` | the `(* vera_lte *)` attribute per charge site (`docs/examples/attributes/lte.va`) |
  | `acceptQ` | entry point | `src/codegen/device/codegen/accept.zig` | the accepted-point charge update; first settle by P13a's list whether the new device's `updateState` already does this work (then the line becomes a ruling citing the host test that proves it) |
  | `q`, `evalQ`, `n_q`, `q_stamps`, `q_site_pattern` when the device has no charge site | — | the old device declares none of them then | the new one declares all five with `n_q = 0` (12 of 17 sampled). Hosts key on presence: ESPice has eight `@hasDecl(D, "q")` sites (`src/device/{layout,proto_store,batch_bypass,eval,batch,batch_ac}.zig`) that build charge kernels on it. Emit them only when `n_q != 0` (`src/codegen/zig/DeclGen.zig` `genFile`, where `q_stamps` is written); `evalQ` then follows `q` |

- **Red first.** (1) `diff-comp -Dcomp-filter='range_card_value'`: both fixtures differ today;
  after `checkRange` they must XPASS, and their two comp.xfail lines go in the same commit.
  (2) New host `tests/host/range_host.zig` (`//! device tests/bench/diode.va`): a model with
  `is = 0` (outside `(0:1e-6]`) → `D.checkRange(&m).?` equals `"is"`; with defaults → null. It
  runs on the old device today (green) and on the new one under `-Dnext` (P0): red before, green after.
  (3) `u_abstol`: a host test on a thermal-discipline fixture asserts the nature's `abstol` by hand
  (e.g. `Temperature` 1e-4 K against the electrical 1e-6 V); plant the wrong nature (flow for
  potential) → red.
- **Commands.** `tools/build-slot.sh W test-codegen`; `diff-codegen -Dcodegen-filter=<the touched chapter>`;
  `diff-comp -Dcomp-filter='range_card|param'`; `test -Dnext` rows of the new hosts.
  Lists: `codegen.decls` shrinks; comp.xfail −2 (rebaseline rule: accept `zig-out/comp.xfail.new`
  only when `comm -13` of the sorted first columns, `awk '{print $1}'`, prints nothing).
- **Traps.** `src/codegen/zig/DeclGen.zig` and `state.zig` are shared with any list lane that
  touches codegen: one owner at a time. Every new declaration must pass `contract.validate`
  (diff-codegen's `dyn.zig` holds each device to it). The device text grows: re-measure F7
  (`diff-codegen`'s summary line) and keep the median within 1.5× of today's 6.9 KB.

### P13c. The performance facts: `sim_reads`, `limit_sim_reads`, `field_use`, `lane_masks`, `jac_rows`, `q_rows`, `jac_const`, `constant`, `q_pattern`, `batch_ok`, `batch_inst`, `batch_lead`, `Setup`/`setup`/`setup_simparams`

- **Size** L. **Depends on** P13a; P0 for the host oracles. **Skill** `spice-engine`.
  **Clears** the `P13c` lines of `codegen.decls`; restores #134's facts (switchover P13) and the
  runner's Debug assertions.
- **Root cause (VERIFIED).** Not emitted (§2.1). Without them `contract.simReads`, `fieldUse`,
  `limitSimReads`, `laneMasks` answer the all-read superset (`lib/contract/sim_state.zig:188-205`,
  `masks.zig:168`), which is legal and slow: ESPice's bypass keys on the clear bits, and
  `lib/std/sim/bench/gates.zig:60,109` and `batch.zig:249` skip their checks.
- **Edit.** Each fact is a superset contract: a set bit is always legal, a clear bit is a promise.
  Emit from the backend's own tables, never by scanning the emitted text (the old side's text scan
  was its weakest part, `src/codegen/device/codegen/field_use.zig` header):
  - `sim_reads`, `limit_sim_reads` (`contract.SimReads{ t, dt, iteration }`): `src/codegen/zig/Liveness.zig`
    already walks every instruction per `Phase`; add `pub fn simReads(l: Liveness, air: Air) contract.SimReads`
    (the `codegen` module imports `contract`) that ORs, over the instructions `used` in that phase, the `SimState` fields its tag reads
    (a table by `Air.Inst.Tag`, exhaustive `switch`, no `else`). A tag whose emitted call takes
    `sim` whole sets all three.
  - `field_use: [n_fields]contract.FieldUse` in `Instance` declaration order
    (`src/codegen/zig/state.zig` `genInstanceFields` fixes the order): for each field, `res`/`jac`
    from the eval-phase readers of its slot, `q` from the charge sites, `limit` from the limit
    phase, `state`, `w_update`, `w_commit` from `state.zig` `genEntries` (it writes
    `updateState`/`stateCtl`, so it knows which fields each assigns). `jac` may be set only when
    `res` is; when in doubt set the bit.
  - `lane_masks`, `jac_rows`, `q_rows`, `jac_const`, `constant`, `q_pattern`: from
    `src/codegen/zig/stamps.zig` `Plan` (it already yields `jac_pattern` and `q_site_pattern`)
    and `Liveness.masks`. `jac_const`: an entry whose value has an empty unknown mask and reads
    no `Instance` field.
  - `batch_ok`, `batch_inst`, `batch_lead`: the old rule is `src/codegen/device/codegen/file.zig`
    and `call_gate.zig` ("nothing steers on a `.val()` of an x-dependent value, draws a per-call
    scalar, or collapses an x-dependent chain": `lib/contract/validate.zig` comment on `batch_ok`).
    Emit `batch_ok = false` unless that rule is proved on the Air; a `false` is always legal.
  - `Setup`, `setup`, `setup_simparams` (8 of 17 old devices; `src/codegen/device/codegen/setup.zig`):
    the old device hoists every model-only expression into a per-model `Setup` that `setup`
    fills once; ESPice calls `D.setup(Real, m)` when declared and takes its presence as a
    recompute trigger (`ESPice/src/device/batch.zig:208,446`). The new device has `derive` and
    hoists nothing. Decide by measurement, not by symmetry: G0's F9 run (`dv0.py ab` old against
    new). If no device is slower, the three names become `ruling:` lines of `codegen.decls`
    ("nothing hoisted; F9 holds, <date>, <tsv>"); if one is, hoisting is the fix: `Air.Setup`
    (`src/Air/Setup.zig`) already classifies the model-only slots.
- **Old-side oracle.** P13a's `facts` hashes: for the superset facts the comparison is "new's
  clear bits ⊆ old's clear bits OR the perturbation oracle proves the bit": so for these names
  P13a compares with `new & ~old == 0` on the read bits (extend `facts` to return the raw bits for
  `sim_reads`, `limit_sim_reads`, and the OR over fields of `field_use`), and equality for the
  pattern tables.
- **Red first.** `tests/host/field_use_check.zig` `checkClearBits` over the new device of
  `tests/host/a04_idt_hold_revert_host.zig` (`-Dnext`): today vacuous (no clear bit). After the
  edit it must exercise at least one clear bit: add `try std.testing.expect(n_clear > 0)` to that
  host for this device (the old device has clear bits there). Plant: clear `res` on a field `eval`
  reads → the perturbation changes the residual → red.
- **Commands.** `test-codegen`; `diff-codegen -Dcodegen-filter='ch04_expressions|ch05_analog'`;
  `test -Dnext` (the a04, status, tphist, revert hosts); `python3 -I tools/bench/dv0.py ab <vera-next before> <vera-next after> a.tsv b.tsv`
  under `flock ~/.cache/vera-heavy.1.lock` and `dv0.py gate a.tsv b.tsv` (no device slower).
- **Traps.** Same files as P13b: serialize P13b → P13c. A clear bit that is wrong is a silent
  wrong number in a host that bypasses on it: every fact lands with the host test that perturbs
  what it promises.

### P1. The new modules stop importing the old `kernels`

- **Size** M. **Depends on** nothing. **Skill** `compiler-construction`. **Clears** no line;
  required before C4 (16 kept files import a deleted module).
- **Root cause (VERIFIED).** `build/common.zig` `module_specs`: `std_sim` imports `kernels`,
  `sema` imports `kernels` and `std_kernels`. Every name used has a `std_kernels` twin that
  diff-kernels holds bit for bit to the old one (737 names, list empty):

  | `@import("kernels")` | `@import("std_kernels")` |
  |---|---|
  | `.Integer` (`Literal`, `Bit`, `Reduction`, `Extension`, `parse`) | `.Integer` (same names, `lib/std/kernels/Integer.zig:50-267`) |
  | `.fmt` (`decade`, `spec`, `flagVerdict`) | `.fmt` |
  | `.fopen_types` | `.fopen_types` |
  | `.str_real` (`zcFlag`, `zcAltOk`, `zc_alt`) | `.printf.str_real` (= `contract.str_real`) |
  | `.rng_kernels.zRng*` | `.rng.zRng*` |
  | `.timer_kernels.zTimerPending`, `.zNextTimer` | `.ops.zTimerPending`, `.ops.zNextTimer` (`lib/std/kernels/ops.zig:57,110`) |
  | `.file_table.ZfTable` | `.file.ZfTable` |
  | `.file_kernels.zFErrorStr` | `.file.zFErrorStr` |
  | `.wide_kernels` | `.wide` |

- **Edit** (one commit; `Integer.Literal` crosses `sema` → `std_sim`, so every file moves together):
  - the import line and the names above in `src/Sema/eval_1364.zig`, `eval_1364_fn.zig`,
    `format.zig`, `string.zig` (the inline `@import("kernels").str_real` at `:168`),
    `src/Sema/digital/{decl,expr,format,sysfn,task}.zig`, `lib/std/sim/{logic,State,files,eval,display,wide}.zig`
    (`eval.zig:472` is a function-local import), `lib/std/sim/mixed/monitors.zig`;
  - `build/common.zig` `module_specs`: `std_sim` → `.imports = &.{ "std_kernels", "contract", "vams" }`,
    `sema` → drop `"kernels"`;
  - `src/next/Compilation/backend.zig` `simModules`: return the modules `std_sim` needs besides
    the engine's, now `std_sim` (deps `std_kernels`, `contract`, `vams`) and `vams`; `deviceModules`
    for a `.v` returns `engineModules(...)` (all three: `contract`, `std_kernels`, `gompute_math`)
    followed by those two, so `std_kernels` appears once;
  - `tests/differential/comp/device.zig`: `inputs` (`:40`) drops `"lib/kernels"`; the host's
    `zig build-exe` argv (`host`, `:110-119`) replaces `--dep kernels` / `-Mkernels=<lib>/kernels/root.zig`
    with `--dep std_kernels` and `--dep contract --dep gompute_math -Mstd_kernels=<lib>/std/kernels.zig -Mgompute_math=<gompute math.zig>`
    (the path the build passes diff-codegen as `rewrite_options.gompute_math`: add the same
    `addOptionPath` to `build/rewrite_comp.zig`'s `o`);
  - comments that say `kernels.Integer` in `lib/std/sim/wide.zig` → `std_kernels.Integer`.
- **Old-side oracle.** `lib/kernels/*` is unchanged and still what `lib/sim` runs; diff-sim
  compares the two engines on every `.v`.
- **Red first.** Plant in `lib/std/kernels/ops.zig` `zNextTimer` (return `t + period` when
  `t == start`): before P1 `test-std_sim` and diff-sim stay green (std_sim calls the old kernel);
  after P1 `tools/build-slot.sh W test-std_sim` or `diff-sim` must go red. If
  neither does, the mixed monitors have no test of a timer deadline: add one to
  `lib/std/sim/mixed/test.zig` (start 1 n, period 2 n: due at 1 n, 3 n, 5 n by hand) before the swap.
- **Commands.** `tools/build-slot.sh W test-std_kernels`; `test-std_sim`; `test-sema`; `check`;
  then one slot call each: `diff-kernels`, `diff-sim`, `diff-elab`, `diff-lower`,
  `diff-digital-exe`, `diff-digital-device`, `diff-comp -Dcomp-filter='09_behav|ch09|17_'`.
  No list may change; an XPASS or FAIL is a finding.
- **Traps.** `src/Sema/digital/*` and `lib/std/sim/*` are the digital lane's files: land in a
  gap or hand it to that lane. After P1 a `.v` device and executable need Gompute's math on the
  `zig` command line: P14 is what makes a caller's `--contract` still work, so P14 lands first
  or in the same merge.

### P1b. The kernel tests and references move to `std_kernels`

- **Size** M. **Depends on** nothing (file-disjoint from P1). **Skill** `test-plan`.
- **Root cause (VERIFIED).** `tests/unit/kernel_tests.zig` (2,044 lines), `integer_tests.zig`
  (487), `tests/rng_reference.zig` and `tests/printf_reference.zig` import `kernels`
  (`tests/codegen_probe.zig` too: P16's); after C1 they are the hand-derived oracle of the kernels (diff-kernels' old
  half is gone), so they must survive on the new names.
- **Edit.** Apply P1's name table plus: `table_kernels` → `table`, `filter_kernels` → `filter`,
  `limit_kernels` → `limit`, `hist_kernels` → `ops` (the §4.5.7 ring) or `storage`, `str_store`/
  `str_scan`/`str_format` → `str` / `printf`, `ops_kernels` → `ops`. A test whose function has no
  `std_kernels` twin is listed in the commit message with the diff-kernels name that covered it,
  then deleted. `build/unit.zig`: `rng_ref`, `rng_domains`, `printf_ref` import `std_kernels`
  (and `gompute_math` through it); `tests/unit.zig` unchanged. The probe file is P16's.
- **Red first.** Before the edit record `-Dtest-results=zig-out/t0` for `test-unit`; after, the
  set of test NAMES under `unit.kernel_tests.` and `unit.integer_tests.` equals t0's minus the
  listed deletions (`comm` on the name column). Plant: `lib/std/kernels/rng.zig` `zRngRand`
  off by one bit → `rng_reference` (the IEEE 1364 §17.9.3 C listing) red.
- **Commands.** `tools/build-slot.sh W test-unit -Dtest-results=zig-out/t1`; `tools/build-slot.sh W test`.

### P14. `--contract PATH` names the contract only; the driver's runtime is its own

- **Size** S. **Depends on** nothing. **Skill** `api-design`.
- **Root cause (VERIFIED by reading; the failing run needs `zig`).** `src/next/main.zig`
  `contractTree` returns early when `cli.contract_path != null` (no tree is written), and
  `src/next/Compilation/backend.zig` `engineModules`/`simModules` build every other root from
  `dirname(dirname(contract))`: `<tree>/lib/std/kernels.zig`, `<tree>/gompute/math.zig`,
  `<tree>/lib/std/sim.zig`. With `--contract <checkout>/lib/contract.zig` the second does not
  exist. Callers: `build/devices.zig:127`, `build/external.zig:106`, `tests/suite/SpiceDecks.zig:160`,
  `tools/report.py:277`, ESPice `build.zig:66-69`. Settle it with:
  `cd $(mktemp -d) && vera-next --emit-zig --check --contract <repo>/lib/contract.zig <repo>/tests/osdi/resistor.va -o r.zig; echo $?`
  (expected today: nonzero, naming `gompute/math.zig`).
- **Edit.**
  - `src/next/cli/Options.zig`: new field `runtime_tree: ?[]const u8 = null` (the directory
    `simTree` wrote: `<work-dir>/vera-src`).
  - `src/next/main.zig` `contractTree`: when `builds`, always call `simTree`; set
    `cli.runtime_tree = std.fs.path.dirname(std.fs.path.dirname(c).?).?`; set
    `cli.contract_path = c` only when the user gave none; the `--emit-osdi` `dyn_path` line is unchanged.
  - `src/next/Compilation/Config.zig`: `runtime: ?[]const u8 = null` (doc: "the tree the
    compiler's own `std_kernels`, `std_sim`, `vams` and Gompute math are read from; null: the
    tree `contract` sits in"); `src/next/cli/args.zig` `config`: `.runtime = cli.runtime_tree`.
  - `src/next/Compilation/backend.zig`: `engineModules(a, contract, tree)` and `simModules(a, tree)`
    take `tree = comp.config.runtime orelse <today's dirname arithmetic>`; `contract`'s own root
    stays the caller's path.
- **Why this shape.** The emitted device calls `std_kernels` functions by name; they are the
  compiler's (as `compiler_rt` is Zig's), so they must come from the compiler that emitted the
  call, never from whatever tree the host's contract happens to sit in.
- **Red first.** The command above as a new row of `tests/differential/comp_check.zig`
  (it already spawns `vera-next --emit-zig --check` in a scratch directory): exit 0 and no
  `gompute` in stderr. Red before the edit.
- **Commands.** `tools/build-slot.sh W test-vera-next`; `comp-check-race`; `diff-comp -Dcomp-filter=ch03_data_types`.
- **Traps.** `src/next/Compilation/backend.zig` is edited by P1, P2+P3 and P11 too: P14 → P1 → P2+P3 → P11.
  An in-process caller that sets `Config.contract` and no `runtime` keeps today's behaviour.

### P12. `Config.int_systfs` and the downstream usage test

- **Size** M. **Depends on** P14 (the device build's module list). **Skill** `api-design`.
- **Root cause (VERIFIED).** ESPice passes `.int_systfs = paths.int_systfs`
  (`ESPice/src/device/loader.zig`, the `fastvaf.analyze` call); the old lowering types such a call
  integer (`src/analog/sysfunc.zig:418`: `if (Mir.Callee.fromName(name) == .systf) for (self.opts.int_systfs) |n| …
  return .{ .v = try self.emit(.fi_cast, &.{v}), .ty = .integer }`, VAMS §12.32.1 `vpiIntFunc`).
  The new side has no such option: `src/Sema/syscall.zig` `lower` ends in
  `return userCall(s, b, name, args, .real);`.
- **Edit.**
  - `src/Zcu.zig`: field `int_systfs: []const []const u8 = &.{}` beside `netlist_modules`
    (borrowed; doc: "§12.32.1: user system functions whose value is an integer").
  - `src/next/Compilation/Config.zig`: `int_systfs: []const []const u8 = &.{}`;
    `src/next/Compilation/frontend.zig`, where `comp.zcu.netlist_modules` is set: `comp.zcu.int_systfs = comp.config.int_systfs;`.
  - `src/Sema/syscall.zig` `lower`: replace the `userCall(..., .real)` tail with
    ```zig
    const v = try userCall(s, b, name, args, .real);
    for (s.zcu.int_systfs) |n| if (std.mem.eql(u8, n, name))
        return .{ .ref = try expr.coerce(s, b, v, .integer), .ty = .integer };
    return v;
    ```
    (`expr.coerce` to `.integer` is `unOp(.fi_cast)`, `src/Sema/expr.zig:78`: the old `fi_cast`.)
  - New `tests/downstream/espice.zig`, written first, from ESPice's calls: compile
    `tests/bench/diode.va` through `Compilation.create(gpa, io, .{ .paths = &.{path}, .include_dirs = …, .display = .record, .int_systfs = &.{"$espice_int"}, .target = .zig })`,
    `update`, `getAllErrors` (must not `failed()`), take `comp.device.?` (a `link.Output`), build it
    with `link.File{ .kind = .so, .work_dir, .name, .optimize = .debug, .modules = <contract, std_kernels, gompute_math, dyn> }.flush(gpa, io, &q, device, 1)`
    (the `dyn` root is a ten-line module in the test's directory exporting one C function that
    returns row `x` of `eval` at given voltages: `docs/examples/host/dyn.zig` is the pattern),
    open with `dynlib`, evaluate one point, and hold the row to the model's own closed form
    (`tests/bench/diode.va`: `vt = n·0.025852`, `id = is·(exp(vd/vt) − 1) + gmin·vd`) at
    V(a) = V(x) = 0.6 with the defaults `is = 1e-14`, `n = 1.05`, `gmin = 1e-12`, so the series
    branch carries nothing: `I = 1e-14·(exp(0.6/0.0271446) − 1) + 6e-13`, within 1e-12 relative
    (`exp` within 1 ulp, condition number 22).
    A second test compiles a three-line module `x = $espice_int(1.5) / 2;` and asserts the Air
    holds an integer division. Where the test needs something the API lacks (the top module's
    name before the build: `comp.zcu.intern_pool.stringToSlice(comp.zcu.instances.items(.name)[0])`
    is what `backend.zig` uses), add `pub fn topName(comp: *const Compilation) ?[]const u8` to
    `src/next/Compilation.zig` rather than reach into fields from the test.
  - `build/unit.zig`: step `test-downstream` (root `tests/downstream/espice.zig`, imports `comp`,
    `link`, `dynlib`, `contract`, `vams`; `link_libc` on Linux), in `test`.
- **Red first.** The integer test with `int_systfs` left empty → real division → fails.
- **Commands.** `tools/build-slot.sh W test-sema`; `test-downstream`; `test-comp`.
- **Traps.** The `int_systfs` hunk (`Zcu`, `Config`, `syscall.zig`) is the same edit as
  `research/plan/vpi.md` V9c step 2: whichever card lands second drops it. plan-vpi's V4 adds
  `Config.user_systfs` in the same files: two lists, never merged (one types a call, the other
  registers it).

### P0. `-Dnext`: the flip behind a build option

- **Size** M. **Depends on** nothing (P14 makes more rows pass). **Skill** `codebase-clean-code`.
- **Root cause (VERIFIED).** `build.zig` builds one `Graph` whose `exe` is the old driver;
  `build/runs.zig` (suite, `test-spice`, `host.py` observations, the argv table, the canary),
  `build/devices.zig` (22 hosts, 35 devices, 19 refusal rows) and `build/external.zig` read `g.exe`.
  Only `tests/host/integer_param_host.zig` runs on a new device (`build/rewrite.zig` `codegenHosts`).
- **Edit.**
  - `build.zig`: `const flip = b.option(bool, "next", "Rehearse C2: every step that takes a `vera` runs vera-next") orelse false;`
    Call `rewrite.add(g)` right after `unit.add` (it needs unit's `test-<module>` steps; the diff
    steps keep the old `exe`). Then `var gt = g; if (flip) gt.exe = next;` and pass `gt` to
    `runs.add`, `devices.add`, `external.add`. `vpi.add(g, …)` stays on the old library (plan-vpi
    flips it). Under `flip` with a non-native `-Dtarget`: `b.addFail("-Dnext needs P9")` on those steps.
  - `build/devices.zig` `add(g, va_gen, next, flip: bool)`: under `flip` the generating driver is
    `next` (no cached copy: `b.addRunArtifact(next)`); a host's device module imports `contract`
    and `std_kernels` (`byName(g.mods, "std_kernels")`); a GPU twin gets a `std_kernels` built
    for its target as `build/rewrite.zig` `kernelTargets` builds one (`lib/std/kernels.zig`,
    imports that target's `contract` and `b.dependency("gompute", .{}).module("math")`); a `.v`
    device imports `std_sim` instead of `sim`; the duplicate `vdev_next_host` rows are skipped.
    The refusal and warning rows are unchanged: they are the parity statement.
  - One self-check so the flag cannot be vacuous: under `flip`, `b.addCheckFile(device, .{ .expected_matches = &.{"@import(\"std_kernels\")"} })`
    on the first host's device, a dependency of `test`.
- **Oracle.** The existing rows' own expectations (host assertions, expected stderr, exit codes).
- **Red first.** Remove `gt.exe = next` → the self-check fails (the device is the old backend's).
- **Commands.** `tools/build-slot.sh W test` (no flag: the step list of `zig build -l` is unchanged);
  `tools/build-slot.sh W test -Dnext --summary failures > next.log 2>&1; echo $?`. The card is done
  when the run completes and the failing step NAMES are sent to the lead: that list is G0
  condition 4's worklist. Then by hand, one slot call each: `suite -Dnext -- devices`,
  `suite -Dnext -- ieee1364 --native`, `suite -Dnext -- vpi`, and in `nix develop .#external`
  `test-external -Dnext`.
- **Traps.** `-Dnext` is never in the merge gate before G0. No xfail list for it: a failing row
  is fixed by its owner or it blocks G0. Two suite modes describe a 2-state mode the new driver
  refuses by design (`--state=2`, exit 2): `suite -- ieee1364 --native=two-state`
  (`tests/suite/Devices.zig:81`) and `--fuzz`'s assertion that `--state=auto` ran a 2-state phase
  (`tests/suite/Fuzz.zig:207`). Neither is among G0 condition 4's commands; C2 deletes both.

### P15. The doc transcripts on the new driver

- **Size** S to run, findings go to lanes. **Depends on** an installed `vera-next`. **Skill** `test-plan`.
- **Root cause (VERIFIED, §2.2).** `tools/doctest.py` puts `zig-out/bin` first on `PATH` and
  runs `vera`; 91 transcripts under `docs/examples`, 75 of them `vera --run` on models that are
  in no conformance directory, so no list covers them.
- **Edit.** `tools/doctest.py`: option `--vera PATH` (default: none, today's behaviour): when
  given, a temporary directory holding a symlink `vera` → PATH is put first on `PATH` instead of
  `zig-out/bin`. `build/runs.zig`: step `doctest-next` = `python3 tools/doctest.py --vera <next>`
  (`has_side_effects`), not in `test`.
- **Deliverable.** `research/plan/doctest-next.tsv`: transcript, class, owner; classes from §2.2
  (`intended: device text`, `intended: help`, or the lane that owns the bug). Each bug class gets
  a fixture in the owning lane's card (a `//! reject`/`//! warn` fixture for the conformance suite
  goes through the lead: the suite is the user's repository).
- **Red first.** `tools/doctest.py --vera zig-out/bin/vera-next docs/examples/getting-started/lint.out`
  exits 1 today (the W0650 block).
- **Commands.** `tools/build-slot.sh W vera-next` (install), then `nix develop -c python3 tools/doctest.py --vera $PWD/zig-out/bin/vera-next > doctest.log 2>&1; echo $?`
  under `flock ~/.cache/vera-heavy.1.lock` (75 testbench builds).
- **Traps.** Never `--update` before C2: the transcripts are the old driver's until then.
  The JSON finding (§2.2) is the diag text lane's: `byte_start`/`byte_end` are file offsets
  (ruled here), and a label span's `byte_end` must be past its `byte_start`.

### P8. The oracles that outlive the old side, each as its own root

- **Size** M (five parts, one commit each). **Depends on** nothing. **Skill** `test-plan`.
- **Root cause (VERIFIED).** Five `diff-*` roots hold an independent oracle inside a file that
  also imports old modules; C1 deletes the old half, so the kept half must already stand alone.
- **Edit.** New roots beside the old ones; each gets a row in `build/rewrite.zig` (a `Diff` row
  with its imports, or the `kd` pattern) and is added to `all`, not to `test`, until C6.

  | Part | New root | Keeps (from) | Imports | Step |
  |---|---|---|---|---|
  | a | `tests/differential/air_ref.zig` | `air.zig`'s three control tests unchanged (`loop over two slots sums 1..n`, `nested cond_br`, `select and block + cond_br`), and from its first test only the f128 half: for the opcodes of `judged_init` (exp, pow, tan, log10) `Air.interp`'s value within that entry's bound of `kernels/reference.zig` over `real_specials` and `random_per_opcode` draws | `air`, `intern_pool` | `test-air-ref` |
  | b | `tests/differential/kernels_ref.zig` | `kernels.zig`'s second and third tests (`fold_device.run() == 0`, `lib_err.run() == 0`); plus a new test: `gompute_math.exp`, `log`, `pow` on a `@Vector(4, f64)` equal lane for lane to the scalar call (the `W == 1` oracle; `gen.zig`'s `g.cmp` and `Real` specs). In `kernels/fold_device.zig` replace `scalar.Ref` by the local `const S = contract.RefFamily(f64, &[2]u8{ 0, 1 }, .{ .math = sk.math });` (`scalar.zig:28`'s definition) | `std_kernels`, `contract`, `gompute_math`, `sema`, `air` | `test-kernels-ref` (depends on `kernels-targets`) |
  | c | `tests/differential/link_jobs.zig` | `link.zig`'s cases and `link.File.flush` at 1 job and at N: a stripped library's bytes equal, a failing case's message texts equal; `elfExports` and its test | `link`, `dynlib`, `contract` | `test-link-jobs` |
  | d | `tests/differential/vdev_run.zig` | for every `.v` fixture whose top has no port (`comp/fixture.zig` `collect`), `comp/device.zig` `agrees(...)`: the device stepped by `tests/host/vdev_run.zig` prints what `vera-next --run` prints | none (spawns) | `test-vdev-run` (nightly size; `has_side_effects`) |
  | e | `tests/rtlil/{counter,fold_1364,null_ports}.expected.il` | recorded once by the OLD `vera --emit-rtlil`, first line `# recorded by vera <git sha> --emit-rtlil`; `tests/differential/rtlil_equiv.zig` gains a second comparison: the new text against the file, by `comp/yosys.zig` | — | `rtlil-equiv` (needs `nix develop .#external`) |

- **Red first**, one plant per part: (a) `Air/interp.zig`'s `tan` result moved one ulp → red;
  (b) a wrapper adding 2 ulp to `std_kernels.math.exp` → `lib_err` red; lane 3 of the vector
  `exp` replaced by lane 0 → the new test red; (c) a job-index byte written into one library →
  red; (d) `vdev_run.zig` returning before its last step → red; (e) the existing planted canary
  of `rtlil_equiv.zig` still fails, and one flipped cell type in an `.expected.il` → red.
- **Commands.** `tools/build-slot.sh W test-air-ref`; `test-kernels-ref`; `test-link-jobs`;
  `test-vdev-run`; `nix develop .#external -c zig build rtlil-equiv` under a heavy slot.
- **Traps.** Do not delete anything from the old roots: diff-air, diff-kernels and diff-link
  stay whole until C1. `build/rewrite.zig` is also P5b's and P13a's (one row each): rebase, no conflict
  of substance.

### P5b. `golden-devices` and the F7/F8 gate in diff-codegen

- **Size** M. **Depends on** P13a (same three files). **Skill** `spice-engine`.
- **Root cause (VERIFIED).** After C1 nothing holds a device's numbers across a refactor: the
  FD certificate bounds a derivative, the fixtures' checks print six digits. The tasks after the
  switch (M5-M8, Z6, DV6) need "device rows bit-exact" as their oracle.
- **Design (six questions).** In: every value `compare` reads from the NEW strict device, in point
  order. Out: one 32-byte digest per fixture. How many: about 1,730 fixtures × 1,000 points.
  Widths: SHA-256, hex in a text file. Access: written once, read once, by fixture name.
  Lifetime: a file. Not the rows themselves: 1.7 M evaluations of tens of values is hundreds of
  megabytes, and the question a golden answers is only "which fixture moved".
- **Edit.**
  - `tests/differential/codegen.zig` `compare` (it runs in the forked child): a
    `std.crypto.hash.sha2.Sha256` fed, for the new strict side only, with `std.mem.asBytes` of
    every value it compares (rows, Jacobian, charges and theirs, breakpoints and step bound, AC
    phasors, noise PSDs, `limit` results and verdict, each display record's bytes), any NaN first
    replaced by one quiet NaN (the comparison's own "NaN as NaN" rule). The child writes the
    digest after its `Counts` on `fd`; `child` reads it into `ChildRun`.
  - Options (in `build/rewrite.zig`'s `o`): `-Dcodegen-golden-record=FILE`, `-Dcodegen-golden-against=FILE`.
    Record: `FILE` gets one line per built fixture, sorted, `<rel>\t<64 hex>`, and a first line
    `# <zig version> <builtin.cpu.arch> <builtin.cpu.model.name> vera <contract.vera_version> <git sha> points=1000`.
    Against: a header that differs from this build's fails the step with "recorded on …;
    re-record here" (never a skip); a fixture missing on either side or with another digest
    fails by name.
  - Step `golden-devices` = the diff-codegen run with one of the two options required.
  - `-Dcodegen-gate` (F7, F8), judged in `runAll` after the summary line, names printed:
    a device whose new text is over 1.5× its old text or over 1 MiB; the new total over half the
    old total; `tally.new_ns > tally.old_ns`; a new-side batch build over 10 s.
- **Red first.** Record on a filter, flip one hex digit of one line → `golden-devices` names that
  fixture. Plant `x + 0.0` → `x - 0.0`-class change in `src/codegen/zig/Function.zig` for one tag →
  some fixture's digest moves. `-Dcodegen-gate` with the thresholds halved in a scratch build →
  fails by name (the gate is not vacuous).
- **Commands.** `tools/build-slot.sh W diff-codegen -Dcodegen-filter=ch04_expressions -Dcodegen-golden-record=zig-out/gd.tsv`;
  the same with `-Dcodegen-golden-against=zig-out/gd.tsv` → exit 0.
- **Traps.** The digest is of the strict device: the versioned device's values are only bounded.
  Digests are per CPU model and Zig: the header check is what keeps a foreign file from reading
  as a regression. `codegen-versions` (versioned against the new strict device) is C1's edit,
  not this card's: here the reference side is still the old device.

### P5a. `golden`: the driver's runs as a snapshot

- **Size** M. **Depends on** nothing. **Skill** `test-plan`.
- **Root cause (VERIFIED).** `tests/suite/Golden.zig` snapshots through the OLD modules in
  process. `tests/differential/comp.zig` already runs every fixture's harness command line and
  compares a `judge.Run` (status, stdout, stderr, files); `comp/memo.zig` `encodeRun`/`decodeRun`
  already serialize one with the work directory, fixture root and checkout as tokens.
- **Edit.**
  - `build/rewrite_comp.zig`: options `-Dgolden-record=DIR`, `-Dgolden-against=DIR` into `o`
    (`?[]const u8`); step `golden` depends on the four existing run rows (`comp`, `digital_exe`,
    `rtlil`, `digital_device`) and fails at configure time unless exactly one of the two is given.
  - `tests/differential/comp.zig`:
    - record: in `one`, after the new side's run, `memo.encodeRun(arena, new_run, &paths)` with
      `paths = .{ w_new, repo_env.fixtureRoot(), repo_env.repoRoot() }`; write
      `<DIR>/<v_run.name>/<rel>.run` (create parents); a null (`memo.storable` false: a timeout or
      signal) fails the fixture by name. The old driver is not run. At the end write
      `<DIR>/PROVENANCE`: `vera <--version> commit <sha> recorded <date> by zig build golden -Dgolden-record`,
      and the count per list.
    - against: `compared` takes its `old` from `memo.decodeRun(arena, bytes, &paths)` of that
      file instead of `oldRun`; `judge.compare(arena, old, new, digital)` non-null → FAIL by name;
      a fixture with no file, or a file with no fixture (walk `<DIR>/<list>`), → FAIL by name.
      Rulings, xfail lists and `judge.owner` are not consulted in either golden mode.
    - `report`: also write `zig-out/<v_run.name>.agree`, the sorted `rel` of every `.agree`,
      `.equivalent` and `.ruled` outcome (P4 reads it).
  - Delete `tests/suite/Golden.zig`; its namespace and `_ = Golden;` in `tests/suite.zig`; its
    dispatch in `tests/suite/Suite.zig` (the `golden` mode word now prints "use `zig build golden`"
    and exits 2); the mode in `build/runs.zig`'s `suite` description; the `digital`, `sim` imports
    of `suite_mod` in `build/unit.zig` if nothing else uses them.
- **Red first.** `golden -Dgolden-record=.zig-cache/vera-golden/t1 -Dcomp-filter=ch04` then
  `-Dgolden-against=…/t1` → exit 0; flip one byte of one recorded stdout → FAIL naming that
  fixture; delete one `.run` file → FAIL naming it.
- **Commands.** as above, each a slot call; `tools/build-slot.sh W test-suite`; `check`.
- **Traps.** `tests/differential/comp.zig` is the busiest harness file (every lane's rebaseline
  reads its output): change `one`/`compared` only under the two options, leave the default path
  byte-identical (`diff-comp -Dcomp-filter=ch04` prints the same summary before and after).
  A snapshot is a directory of about 4 × 4,300 small files: keep it under `.zig-cache/vera-golden/`,
  never in the tree.

### P4. `measure`, and the F10 line of `bench_exe.sh`

- **Size** M. **Depends on** P5a (`comp.agree`). **Skill** `test-plan`.
- **Root cause (VERIFIED).** F5/F6 have no tool: there is no `measure` step. `tools/bench_exe.sh`
  times the new binary's native step against its interpreter and never the old binary, so F10
  (`.v` executable against the old native build) is not printed.
- **Edit.**
  - New `tests/differential/measure.zig`: reads `zig-out/comp.agree`, builds each fixture's
    argv with `comp/fixture.zig` `collect` + `argv`, and runs old then new (order alternating by
    fixture index) with `std.process` spawn option `request_resource_usage_statistics = true`.
    Modes: `text` (analog: argv[0] replaced by `--emit-zig -o <work>/d.zig`; `.v`: `--elab`; VerA
    alone, no `zig` child) and `harness` (the argv unchanged). Env: `ZIG_LOCAL_CACHE_DIR=zig-out/measure/<side>-cache`,
    deleted at start; the first 5 fixtures per language run once per side unrecorded.
    ```zig
    const Row = struct { cpu_us: u64, fixture: u32, wall_us: u32, rss_kb: u32, status: u8, mode: enum(u1) { text, harness }, side: enum(u1) { old, new } };
    comptime { assert(@sizeOf(Row) <= 24); }
    ```
    A plain `ArrayList(Row)` sized once to `2 * agree.len` (cold, appended under the worker
    mutex). Asserts: one row per side per fixture; `wall_us > 0`; `agree.len <= 1 << 16`.
    Output `zig-out/measure/<mode>.tsv` and a summary per language (verilog-a, verilog-ams,
    spice, verilog): n, median and p90 of new/old for wall, CPU, RSS, and the ten worst by name.
  - `-Dmeasure-gate` (text mode): fail, by name, on a fixture whose new RSS exceeds old + 2,048 kB
    (F5); fail when a language's median or p90 wall ratio exceeds 1.0 (F6). `-Dmeasure-models=DIR`:
    every `.va` under DIR in text mode, new side only, each ≤ 64 MB and ≤ 300 ms CPU (F5/F6's
    ESPice budgets); without it those two rows print `not measured` and the gate fails.
  - `-Dmeasure-record=FILE`: the old side's rows, the baseline that survives C2.
  - `build/rewrite_comp.zig`: step `measure`, options `-Dmeasure-mode=text|harness`,
    `-Dmeasure-jobs=N` (default 1), `-Dmeasure-sample=N`; `has_side_effects`; depends on `g.exe`
    and `next`.
  - `tools/bench_exe.sh`: time `$old` as it times `$new` (`timeit "$old"`), print
    `old ${old_t}s, new/old x…` per design, and exit 1 when lfsr or cpu exceeds 2.0 or des or
    mult16 exceeds 1.0 (F10; decision 8 of finish.md reads the same two numbers).
- **Oracle of the tool itself.** Three fixtures by hand with GNU time (`/run/current-system/sw/bin/time -v`,
  `Maximum resident set size`): `measure`'s RSS within 5 %.
- **Red first.** `-Dmeasure-gate` with a wrapper script as the new side that allocates 64 MB
  before exec → the fixture is named.
- **Commands.** `tools/build-slot.sh W diff-comp -Doptimize=ReleaseFast -Dcomp-rebaseline=true`
  (writes `comp.agree`), `tools/build-slot.sh W measure -Doptimize=ReleaseFast -Dmeasure-sample=20`.
- **Traps.** F11 needs no code here: `diff-comp -Dcomp-j1=100000` reruns every fixture's new
  side at `--jobs=1` and compares the bytes (today's default samples 200).

### P16. The assembly probes point at code that survives

- **Size** S. **Depends on** nothing. **Skill** `zig`.
- **Root cause (VERIFIED).** Every `expect:` line of `tests/codegen_probe.zig` copies a loop of
  the old pipeline, and `build/unit.zig` `codegenProbe` builds it against `kernels`:

  | Probe | Guards (old) | New side |
  |---|---|---|
  | `fill_f64`, `fill_dual` | `src/codegen/device/codegen/render.zig`'s array start | the new backend writes no fill (lib/TODO.md §11.10's written-element mask): delete both |
  | `meet_plain`, `anyx_plain`, `cond_plain`, `not_vector`, `orx_vector` | `lib/sim/rt/logic.zig`, `src/codegen/digital/plan.zig` plane loops | `lib/std/sim` has no `@Vector` loop (`grep -n '@Vector' lib/std/sim` is empty): delete; the speed claim is F10's benchmark, not a probe |
  | `ident_end`, `find_stop` | `lib/frontend` lexer and preprocessor scans | `lib/std/vams/tokenizer.zig` and `Preprocessor.zig` have no `@Vector` loop: delete; the speed claim is F6 (`measure`, per language) |
  | `limit_kernels.z{Pnjlim,Fetlim,Limvds}Clamp branches==0` | `lib/kernels/limit_kernels.zig` | `lib/std/kernels/limit.zig:184,201,227` hold the same three ladders: retarget |

- **Edit.** `tests/codegen_probe.zig`: keep the three `export fn`s `pnjlim`, `fetlim`, `limvds`
  over `@import("std_kernels").limit`, their `expect:` lines renamed to the symbol the object
  now carries (`limit.zPnjlimClamp`, …: read the name from the `.s`), delete the rest with one
  header line per deleted group saying which benchmark holds its claim. `build/unit.zig`
  `codegenProbe`: import `std_kernels` (with `contract` and `gompute_math` for the probe target).
  One probe of emitted code (F9): `tools/asm_probe.py` gets a third metric, `calls` (`call`
  instructions), with selftest rows; a new build row emits `tests/bench/diode.va` with
  `vera-next --emit-zig`, compiles its strict `eval` over `contract.RefFamily(f64, …)` for
  x86_64_v3 ReleaseFast, and expects `calls<=1` (the source has one `exp`; every family helper
  must fold) — derive the bound from the source, not from what the assembly shows today.
- **Red first.** `asm_probe.py selftest` gains a body with two `call`s that `calls<=1` must FAIL.
  An `if` planted in `zFetlimClamp` → `branches==0` red.
- **Commands.** `tools/build-slot.sh W test-probe`.
- **Traps.** Do this before C4 or `test-probe` loses its module. If `calls<=1` is RESIDUE on the
  emitted diode, that is a finding for the device lane and blocks G0's F9 row: report it, do not
  relax the bound.

### P2+P3. Guards over the new modules, and `--certify` (one batch: small, test wiring)

- **Size** S. **Depends on** P14 for the `backend.zig` hunk. **Skill** `compiler-construction`.
- **Root cause (VERIFIED).** (1) `tests/unit/exhaustive_tests.zig` `registry` names only
  `frontend`/`ir` enums, so an unannotated `else =>` over a new boundary enum passes.
  (2) `tests/unit/modules.zig` lists no new module, so `refAllDecls` never type-checks an
  unreferenced `pub` of `vams`, `air`, `sema`, `std_sim`, `std_kernels`, `link`, `codegen`, `comp`.
  (3) `lib/std/sim/bench.zig:34` has `fd_certify = cfg.certify`, but no flag sets it:
  `grep -n certify src/next/cli/args.zig src/next/Compilation/Config.zig` is empty.
- **Edit.**
  - `lib/std/vams/Preprocessor.zig`: `pub const directive = @import("Preprocessor/directive.zig");`.
  - `tests/unit/exhaustive_tests.zig`: append to `registry`, in this order (first match wins, so
    the widest name set is last): `vams.Ast.Node.Tag`, `vams.Vir.Inst.Tag`, `vams.SysFn.Tag`,
    `Air.Inst.Tag`, `std_sim.Program.Inst.Tag`, `std_sim.Program.Expr.Tag`,
    `vams.Preprocessor.directive.Directive`, `vams.Token.Tag`. Then every `else =>` the scan
    reports in `lib/std` and `src/{Air,Sema,codegen/zig,codegen/bench,codegen/rtlil,link,next}`:
    make the switch exhaustive, or annotate `// else: <reason>` on the same line.
  - `tests/unit/modules.zig`: add `vams`, `intern_pool`, `air`, `std_kernels`, `std_sim`, `sema`,
    `link`, `codegen`, `comp`; fix what `refAllDecls` then refuses to compile.
  - `--certify`: `src/next/cli/args.zig` (a flag absent from `--help`, as the suite's own),
    `src/next/cli/Options.zig` (`certify: bool = false`), `src/next/Compilation/Config.zig`
    (`certify: bool = false`, doc: "the runner's finite-difference, finite-value and state gates"),
    and in `backend.zig` `testbench`, where the runner's `codegen.bench.Facts` (= `std_sim` `bench/spec.zig`
    `Config`, field `certify`) is filled: `.certify = c.certify and spec.harness.fd_exempt == null`
    (the old rule: `tests/suite/Analog.zig:403`).
- **Red first.** A scratch file with `switch (tag) { .add => {}, else => {} }` over `Air.Inst.Tag`
  → `test-unit` fails naming it. `--certify` has no canary today (`tests/canary/EXPECT.tsv`
  has `normal` and `perturb` rows only), so its red is a planted compiler fault: flip the sign of
  one derivative lane (`lib/contract/family.zig`, `RefFamily`'s `tanh`, which `lib/std/kernels/family.zig:119` forwards to) and run
  `vera-next --run --certify` on a fixture that uses `tanh` (`tests/bench/tanh_amp.va` with a
  `//! sweep` line): it must exit nonzero naming the Jacobian entry, and exit 0 without the flag.
- **Commands.** `tools/build-slot.sh W test-unit`; `test-vera-next`; `test-comp`; `check`.
- **Traps.** `tests/argv.zig` reads the flags from `--help`: an undocumented flag is not in its
  table, which is intended. The old registry rows stay until C4.

### P6a. The suite's analog mode runs `vera`, it does not link it

- **Size** L. **Depends on** P2+P3 (`--certify`). **Skill** `test-plan`.
- **Root cause (VERIFIED).** `tests/suite/Analog.zig` compiles in process through the old
  modules (`vera.analyze`, `tb.writeRunner`, `zigbuild.buildBatch`, 21 uses), `Fixtures.zig` and
  `Suite.zig` parse directives with the old `exe` module's `Spec.parse`. A harness that links
  the compiler cannot be pointed at another compiler; one that spawns it can (`-Dnext`, then C2
  for free).
- **Edit.**
  - `build/unit.zig` `suite_mod`: imports become `codegen` (for the directive parser only) and
    `suite_options`; drop `vera`, `frontend`, `exe`, `zigbuild`, `sim`, `digital` as P6b and P5a
    free them.
  - `tests/suite/{Fixtures,Suite,Analog}.zig`: `const tb = @import("codegen").bench;`
    (`src/codegen/bench/spec.zig` `Spec` has the same `Harness` fields: `expected_exit`,
    `expected_checks`, `plusargs`, `spice`, `discipline_resolution`, `display_record`, `reject`, …).
  - `tests/suite/Analog.zig` `compiler`: one fixture = one child (`Child.captureIn`), the command
    line the conformance harness uses: `<vera> --run [--sim=verilogA] --no-std-defs -I <fixtureRoot>/include -I <fixture dir> <fixture>`
    (copy `tests/differential/comp/fixture.zig` `argv`'s rules, or import that file: it has no
    module dependency). `--perturb`: add `-DVERA_PERTURB=<δ>` (`check.vh:59` reads the macro; the
    in-process `` `define `` + `` `line `` prefix at `Analog.zig:340` goes). `--certify`: add
    `--certify` unless `d.harness.fd_exempt != null`; on a driver that refuses the flag (the old
    one: usage error, exit 2) the fixture FAILs with that stderr (unsupported fails, never skips).
    The transcript on the child's stderr is judged by the existing `judge`/`decide`/`perturbed`
    functions unchanged.
  - Delete the batch path (`zigbuild.stage`, `buildBatch`, `batch_argv0`) and the per-phase
    timing columns that only an in-process compile can fill; `Suite.zig`'s timing table keeps one
    wall time per fixture. The `pass fail unasserted xfail` row keeps its exact text
    (`tools/report.py` parses it).
- **Oracle.** `tests/canary/EXPECT.tsv` (wrong-on-purpose fixtures, `normal` and `perturb` rows)
  must give the same answers before and after; `tests/suite.xfail` is unchanged.
- **Red first.** Plant "drop the last sweep point" in the runner (`lib/std/sim/bench/run.zig`'s
  point loop, new side) and run `suite -Dnext -- ams ch04` and `conformance-next` on the same
  filter: both must name the same FAIL set (this is also switchover Q2's evidence for dropping
  the plain `-- ams` pass from `conformance.yaml` at C6).
- **Commands.** `tools/build-slot.sh W test-suite`; `tools/build-slot.sh W suite -- ams ch04`;
  `suite -- --perturb ch04`; `tools/build-slot.sh W test` (the canary row).
- **Traps.** One `zig` child per fixture instead of one per batch: `suite -- ams` gets slower
  (measure and state it in the commit; the merge tier does not run the plain pass after C6).
  `tests/suite/Digital.zig`'s helpers (`errorSays`, `vcdExpectation`) stay as they are.

### P6b. The suite's reject and sweep halves read `vera`'s output

- **Size** M. **Depends on** P6a. **Skill** `test-plan`.
- **Edit.**
  - `tests/suite/Reject.zig` `compileFixture`: spawn `<vera> --lint` (the same include flags),
    read the headlines `^(error|warning)\[([^\]]+)\]: (.*)$` from stderr; `verifyRejected` and
    `warningsMet` match their substrings against the rendered diagnostic text, as the
    conformance harness does. Drop `vera.diag.*`.
  - `tests/suite/SizeSweep.zig`: write each generated source to its work directory and spawn
    `<vera> --emit-zig -o <file>`; the size table's "device bytes" is the file's length; the MIR
    columns (an old-IR size) go, and `expected` is regenerated once and reviewed. Drop `frontend`,
    `zigbuild`, old `vera`.
- **Red first.** The canary rows `reject_accepted.va`, `reject_wrong_code.va`,
  `reject_only_second_error.va` keep their `EXPECT.tsv` answers.
- **Commands.** `tools/build-slot.sh W test-suite`; `tools/build-slot.sh W test`.
- **Traps.** Match a code by its bracketed spelling, never by a fixed width: C6b renames codes.

### P6c. The in-process test roots use the new spine

- **Size** M. **Depends on** nothing (P12's `topName` helps). **Skill** `test-plan`.
- **Root cause (VERIFIED).** `tests/fuzz.zig` (`vera`, `exe`, `sim`), `tests/runners.zig` (`vera`,
  `exe`, `zigbuild`), `tests/generators/{wide,files,escaped}.zig` (`vera`, `zigbuild`, `sim`,
  `digital`), `tests/unit/oom_tests.zig` (`vera`) call the old modules.
- **Edit.** Each call site maps to `Compilation.create(gpa, io, .{ .paths = &.{path}, .target = T, .overlays = &.{.{ .path = path, .bytes = source }} })`
  + `update` + `getAllErrors` (`Config.overlays` gives a source without a file):
  `vera.analyze` → `.target = .lint`; `Result.generate` → `.zig`; `sim.digital.run` → a `.v`
  path with `.run`; `digital.elaborate` → `.elab`; `exe.Spec.parse` → `codegen.bench.Spec.parse`;
  `tb.writeRunner` + `zigbuild.buildExe` → `codegen.bench.writeRunner` + `link.buildExe`;
  `zigbuild.writeTree` → `link.writeTree`. `oom_tests.zig`: `std.testing.checkAllAllocationFailures`
  over create + update + destroy, `.lint` on the same fixtures as today and `.zig` on two.
  `build/unit.zig` (`fuzz_test`, `gen_mod`) and `build/runs.zig` (`runners_mod`): imports
  `comp`, `codegen`, `link`, `std_sim`.
- **Red first.** `generators`' `files` row: 65,535 `` `include `` lines are E0154 and one fewer is
  not (the same code number on the new side: `vams.Diag.Code.E0154`); the `wide` rows keep their
  `known` list by name. A dropped `errdefer` planted in `src/next/Compilation.zig` `create` →
  `oom_tests` red.
- **Commands.** `tools/build-slot.sh W test-generators`; `test-runners`; `test-unit`;
  `nix develop -c zig build fuzz` (stock runner, seeded replay).
- **Traps.** Before the lists are empty a generator row may hit a construct the new side does
  not lower: that row joins the root's own `known` table with the list line that covers it,
  and leaves it when that line does.

### P7. Harvest the sources embedded in the tests C3 deletes

- **Size** S (a scratch script, not committed). **Depends on** nothing. **Skill** `test-plan`.
- **Edit.** A script that walks the 16 files C3 deletes (`switch.tsv`, step C3, fate delete)
  and the in-file `test` blocks of the directories C4 deletes, and writes every `\\` multiline
  literal that holds `module` … `endmodule` to `<scratch>/harvest/{verilog-a,verilog}/<file>__<line>.{va,v}`
  with first line `//! lrm harvested from <file>:<line>`; copies `tests/conformance/tests/include`
  beside them; then both drivers on each, `--lint` for `.va` and `--elab` for `.v`, comparing exit
  status and the sorted diagnostic codes. Add `-Dcomp-root=DIR` to `build/rewrite_comp.zig` only
  if the two-command loop is not enough.
- **Deliverable.** A table to the lead: source, old codes, new codes, owner. A test that cites
  an issue or a bug (`grep -nE '#[0-9]{2,}|regress|bug' <the 16 files>`) becomes a fixture with
  its provenance before C3: a bug's regression test is never dropped (switchover Q12).
- **Traps.** Read-only on the tree. Findings are list work for their owners, not edits here.

### P9+P10. The new driver on every target, and what `install` ships

- **Size** M. **Depends on** P1 (the kernels' imports), P14. **Skill** `api-design`.
- **Root cause (VERIFIED).** `build/rewrite_comp.zig` adds `vera-next` to `rewrite` only, never to
  `build-all`, so no cross or wasm job has compiled it. `build.zig` installs `lib/contract.zig`
  and `lib/contract/`; a host that compiles a new device also needs `std_kernels` and Gompute's
  math (`src/codegen/zig/DeclGen.zig` writes `@import("std_kernels")`).
- **Edit.**
  - `build/rewrite_comp.zig`: `g.all_step.dependOn(&next.step)`. Fix what `-Dtarget=x86_64-windows`,
    `aarch64-macos`, `wasm32-wasi` then report; on wasi every path that spawns `zig` returns a
    coded refusal as the old `src/main.zig` does (text emits must work there).
  - `build.zig`: `b.installFile("lib/std/kernels.zig", "share/vera/kernels.zig")`,
    `b.installDirectory(lib/std/kernels → share/vera/kernels)`, and Gompute's `math.zig`,
    `math_data.zig`, `math_pio2.zig` → `share/vera/gompute/` (the three files `nextExe` embeds).
  - `flake.nix` `smoke`: after `vera --emit-zig r.va > r.zig`, type-check it as a host would:
    `zig build-obj -fno-emit-bin --dep contract --dep std_kernels -Mroot=r.zig -Mcontract=$share/contract.zig --dep contract --dep gompute_math -Mstd_kernels=$share/kernels.zig -Mgompute_math=$share/gompute/math.zig`;
    the import-closure loop extended to `kernels/` and `gompute/`. New step `install-smoke` runs
    the same lines on `zig build install --prefix zig-out/smoke` (it needs the new driver as
    `vera`: `-Dnext`).
  - New `tests/host/nofast_host.zig` (`//! device tests/bench/diode.va`): a family that
    re-exports `contract.RefFamily`'s declarations without `Fast`/`fromFast`; every row equals
    the strict device's. This is the path a host with no fast family takes (ESPice's today).
- **Red first.** Leave `math_data.zig` out of the install → `install-smoke` fails on the missing
  import.
- **Commands.** `tools/build-slot.sh W build-all -Dtarget=x86_64-windows`; `-Dtarget=aarch64-macos`;
  `-Dtarget=wasm32-wasi`; `tools/build-slot.sh W install-smoke -Dnext`; under a heavy slot
  `nix build .#default && nix flake check`.
- **Traps.** The installed names are the ABI a packager sees (R1 tars exactly `share/vera`):
  `kernels.zig` imports `kernels/…` beside it and `gompute_math` by module name, so the layout
  above is the whole of it.

### P11. Every "not built" becomes a coded refusal or goes

- **Size** S. **Depends on** every backend lane merged (`--emit-verilog`, `--emit-osdi`, the
  mixed testbench, VPI), P14, P2+P3. **Skill** `compiler-construction`.
- **Root cause (VERIFIED).** Seven sites in `src/next/Compilation/backend.zig` call `notBuilt`/
  `notBuiltFmt` (`:73` mixed testbench's digital half, `:103` `.verilog`, `:104` `.osdi`, `:112`
  mixed testbench, `:209` digital lowering `error.Unsupported`, `:324` RTLIL shape, `:339` `.v`
  `--emit-osdi`), exit 126 (`Compilation.not_built_status`).
- **Edit.** For each site still reachable when this card starts: the diagnostic the OLD driver
  gives the same input (run `vera` on the smallest input that reaches it; the code and text are
  the specification), raised through `frontend`'s normal error path with exit 1. Then delete
  `not_built_status`, `Outputs.not_built`, `Backend.digital_lowering`, `frontend.notBuilt`,
  the test at `src/next/Compilation/test.zig:164-172`, the header line of `src/next/main.zig`,
  and in `tests/differential/comp/judge.zig` `notBuilt` and `not_built_status`.
- **Red first.** A fixture reaching the RTLIL unsupported shape exits 126 before, and 1 with the
  old driver's E12xx code after; `diff-rtlil` on it agrees.
- **Commands.** `tools/build-slot.sh W test-comp`; `test-vera-next`; `diff-comp`; `diff-rtlil` in
  `.#external`.
- **Traps.** `tests/differential/comp.zig`'s `.not_built` outcome goes with it: by then no
  comp.xfail line starts `not built` (G0 condition 1 implies it).

### R0. A draft pull request to `main`, now (the lead; outward-facing)

- **Size** S. **Depends on** the user's yes (Q1). 
- **Why (HYPOTHESIS).** `main`'s required checks are `test` on Linux, macOS and Windows, `cross`
  (five targets and wasm), `conformance`, `external`, `nix`. The rewrite has been built on one
  Linux machine. The command that settles how far the trunk is from green elsewhere:
  `gh pr create --draft --base main --head claude/keen-brown-3l93e8 --title "rewrite: trunk (draft, CI only)"`,
  then read the five workflows' results. Each failure is a card for its owner now, not a
  surprise at the release.
- **Traps.** A draft cannot merge and bots do not push to `main`; nothing ships. Do not let
  `--auto` near it.

### R1. Release assets carry `share/vera`, not paths into the source archive

- **Size** M. **Depends on** P9+P10 (the installed layout). **Skill** `api-design`.
- **Root cause (VERIFIED).** The release tarball holds the `vera` binary alone
  (`.github/workflows/publish.yaml`: `tar czf … -C out/$t/bin $exe`). Every installer then takes
  the contract from the tag's SOURCE archive by path: `flake.nix` `fromRelease`
  (`VerA-${version}/lib/contract.zig VerA-${version}/lib/contract`), `tools/install.sh:107`,
  `tools/package.sh`, `packaging/homebrew/vera.rb.in:39`, `packaging/aur/PKGBUILD.in:24-26`,
  `packaging/nfpm.yaml:31-34`, `tools/update-sources.py` (`contract` with `"archive": true`).
  C5 moves that path, a 0.30.0 device also needs `kernels.zig`, `kernels/` and `gompute/`, and
  Gompute is a fetched dependency that is in no VerA archive.
- **Edit.**
  - `publish.yaml`, after the target loop: `tar czf "vera-${GITHUB_REF_NAME}-share.tar.gz" -C out/x86_64-linux-gnu/share vera`
    (the tree is target-independent), added to `SHA256SUMS` and to the release's `files`.
  - `tools/update-sources.py`: for a release that has that asset, `"share": { "url", "sha256" }`
    instead of `contract`; older releases keep their `contract` entry.
  - `flake.nix` `fromRelease`, `tools/install.sh`, `packaging/*`, `tools/package.sh`: when the
    entry has `share`, extract it to `$out/share` (it holds `vera/…`); else today's branch.
    `packaging/nfpm.yaml`: `pkg/share/vera` as one directory entry.
  - `tools/conformance.py` `selftest` (`test_install_cache_pin_and_hash`): a row for the `share` shape.
- **Red first.** `tools/package.sh --check` installs each x86_64 package in its distribution and
  runs `vera --version`; extend its check with the install smoke of P9+P10 (`vera --emit-zig`
  then the `zig build-obj` line against `/usr/share/vera`): red when `kernels.zig` is missing.
- **Commands.** `python3 -I tools/conformance.py selftest`; `nix flake check` (a heavy slot);
  `tools/package.sh --check <version>` needs a pushed tag: its first real run is R2's.
- **Traps.** `sources.json` is written by `publish` through a gated pull request, never by hand.
  Actions stay pinned by SHA.

---

### G0. The gate (the lead; no code)

- **Depends on** every list empty (F1), every P card above merged, plan-vpi's library switched.
- Each condition is one command and one expected result. `W` is the trunk checkout.

| # | Condition | Command | Expected |
|---|---|---|---|
| 1 | every differential list empty | `for f in tests/differential/*.xfail tests/differential/codegen.decls; do printf '%s %s\n' "$(grep -cvE '^\s*(#\|$)' "$f")" "$f"; done` | every count 0 (`codegen.decls`: no line naming a card; rulings may remain) |
| 2 | the rewrite gate | `tools/gate.sh W zig-out/gate > gate.log 2>&1; echo $?` (two halves if the 2 h limit applies: `VERA_GATE_STEPS=…`) | 0 |
| 3 | RTLIL | `nix develop .#external -c zig build diff-rtlil rtlil-equiv > rtlil.log 2>&1; echo $?` (a heavy slot) | 0 |
| 4 | the tree's own tests on the new driver | `tools/build-slot.sh W test -Dnext --summary failures > next.log 2>&1; echo $?`; then `suite -Dnext -- devices`, `suite -Dnext -- ieee1364 --native`, `suite -Dnext -- vpi`, and in `.#external` `test-external -Dnext` | 0 each |
| 5 | the specification suite, by name | `tools/build-slot.sh W conformance-next > conf.log 2>&1; echo $?` with plan-vpi's library as `VERA_VPI_LIB`; then `comm -3 <(cut -f1,2 zig-out/conformance.tsv \| sort) <(cut -f1,2 zig-out/conformance-next.tsv \| sort)` after a `conformance` run of the old driver | exit 0; `tools/vera.xfail` has 0 entries; the `comm` prints nothing (the same names with the same status: 6,818 rows, compared by name, never by count) |
| 6 | the doc transcripts | `python3 tools/doctest.py --vera $PWD/zig-out/bin/vera-next` | every drift is in `research/plan/doctest-next.tsv` with class `intended: …` |
| 7 | determinism (F11) | `tools/build-slot.sh W diff-comp -Dcomp-j1=100000`; `tools/build-slot.sh W test-link-jobs` | 0; no line `rw-comp (determinism)` |
| 8 | the measure report (F5-F10) | below | the table, each row PASS, sent to the user; the user says go |
| 9 | the snapshots | `tools/build-slot.sh W golden -Dgolden-record=.zig-cache/vera-golden/g0`; `tools/build-slot.sh W golden-devices -Dcodegen-golden-record=.zig-cache/vera-golden/g0/devices.tsv` | both exit 0; `PROVENANCE` names this commit; `tar --zstd -cf vera-golden-g0.tar.zst` kept outside the tree with its sha256 |
| 10 | the consumer builds | ESPice branch `dev/vera-0.30` (card F13, steps 1-6): `nix develop -c zig build --fork=<W> test` | 0 (Q2: recommended before C1, because C4 is the one step that cannot be undone by a revert a consumer can use) |

The measure report (condition 8), ReleaseFast, both slots idle for absolute numbers
(`flock -n ~/.cache/vera-heavy.0.lock true && flock -n ~/.cache/vera-heavy.1.lock true`):

| F | Criterion | Command | Last known |
|---|---|---|---|
| F5 | compiler RSS: new ≤ old + 2 MB on every agreeing fixture, by name; ESPice models ≤ 64 MB | `tools/build-slot.sh W measure -Doptimize=ReleaseFast -Dmeasure-mode=text -Dmeasure-gate -Dmeasure-models=../ESPice/models -Dmeasure-record=zig-out/measure/old-baseline.tsv` | 14 of 20 sampled held (Debug, 2026-11-11), before M9 |
| F6 | compiler wall: median and p90 new/old ≤ 1.0 per language; ESPice models ≤ 300 ms CPU | the same run | new 2-5× faster on 15 of 20 (same sample) |
| F7 | device text: every device ≤ 1.5× old and ≤ 1 MiB; total ≤ half | `tools/build-slot.sh W diff-codegen -Dcodegen-gate` | total 96.6 → 29.6 MB, median 43.2 → 6.9 KB (2026-12-03); by-name not yet gated |
| F8 | device build: new total ms ≤ old; no batch over 10 s | the same run | 1,549 s → 371 s (2026-12-03) |
| F9 | device speed: p90 of new/old iterate ns ≤ 1.0 by device; no device slower versioned; no RESIDUE | `python3 -I tools/bench/dv0.py ab zig-out/bin/vera zig-out/bin/vera-next zig-out/dv0-old.tsv zig-out/dv0-new.tsv` under `flock ~/.cache/vera-heavy.1.lock`, then the p90 of `iter_ns_min` new/old by name (a ten-line script over the two TSVs; a device missing on either side fails); `tools/build-slot.sh W bench-fast`; `tools/build-slot.sh W test-probe` | not measured old against new |
| F10 | `.v` executable: lfsr, cpu ≤ 2× old native; des, mult16 ≤ 1× | `tools/build-slot.sh W install vera-next -Doptimize=ReleaseFast && nix develop -c bash tools/bench_exe.sh 5; echo $?` | lfsr 3.6×, cpu 5.7×, des 1.5×, mult16 2.5× (2026-11-06, before the runtime work) |

A FAIL row is a task for its lane (finish.md decision 8 fixes what an F10 fail triggers), not
a number to explain. After the user's go, nothing merges to the trunk but the C series.

**Condition 4's flip checklist** (`test -Dnext --summary failures` on impl-switch 9dc4e76b,
2026-12-03: 43 of 811 steps fail). One line per failing step, the first error, the owner; a line
goes when its step passes under `-Dnext`.

| Step | First error | Owner |
|---|---|---|
| `python3` (`tests/host.py diagnostic_observations`) | 7 `$finish`/`$info` observations: the file stem missing from the output | diag text lane |
| `vera-argv (argv)` | 1 BAD row: `--emit-verilog` exits 126 (not built) | P11 / `--emit-verilog` backend |
| `absdelay_ac_phase_host--absdelay_ac_phase` | compile: no `ac_dyn_slots` | diag-text D4 |
| `ac_dyn_host--absdelay_ac_phase` | compile: no `ac_dyn_slots` | diag-text D4 |
| `ac_dyn_host--laplace_ac_response` | compile: no `ac_dyn_slots` | diag-text D4 |
| `ac_dyn_host--zi_ac_response` | compile: no `ac_dyn_slots` | diag-text D4 |
| `fileio_threads_host--fileio_lines` | compile: no `display`, `deinitInstance` | P13b |
| `fmonitor_host--fmonitor_lines` | compile: no `display`, `deinitInstance` | P13b |
| `nodeset_metadata_host--nodeset_02_nodeset_bus_null_element` | compile: no `u_nodeset` | diag-text D2 |
| `opvars_host--output_variables_reported` | compile: no `op_vars`, `opVars` | P13b |
| `paramset_host--paramset_outer_defparam_shape` | compile: no `checkShape` | P13b |
| `q_only_latch_host--q_only_latch` | `field_use` (#134): expected 4, found 2 | P13c |
| `say_host--say_ops` | `say_sites`: one C-style format per task, in source order | codegen (display) |
| `status_host--status_ops` | the `$error` site prints `:0` for `status_ops.va:23` (3 tests) | codegen (status sites) |
| `timer_host--timer_body_controls` | wrong number: §5.10.3.3 event-body reschedule 4e-9, want 3e-9 | lowering lane (timer) |
| `timer_host--timer_body_clog2_controls` | the same | lowering lane (timer) |
| `timer_host--timer_body_array_controls` | the same, and case 12 (final controls repeat effects) | lowering lane (timer) |
| `timer_host--timer_body_index_controls` | the same | lowering lane (timer) |
| `timer_host--timer_body_function_controls` | the same, and case 11 (16e-9 for 12e-9) | lowering lane (timer) |
| `timer_host--timer_body_context_controls` | the same | lowering lane (timer) |
| `timer_host--timer_body_array_function_controls` | `vera-next --emit-zig`: E0512 bit select of a scalar, whole array read | lowering lane (E0512) |
| `timer_host--timer_body_effect_controls` | as timer_body_controls | lowering lane (timer) |
| `timer_host--timer_body_constant_effect_controls` | as timer_body_controls | lowering lane (timer) |
| `timer_host--timer_body_precomputed_controls` | as timer_body_controls | lowering lane (timer) |
| `tphist_host--vera_timepoint_held_history` | #82: eval keeps a copy of a cached history on the stack | codegen |
| `vera-next (tq_chain.v)`, `(strongarm.v)`, `(async_ctrl.v)`, `(attrs.v)` | beh_verilog `--emit-verilog` not built (exit 126) | P11 / `--emit-verilog` backend |
| `vera-next (osdi)` ×4 | `--emit-osdi` not built (`osdi`, and `digital_device` for `v_seconds.v`) | P11 / OSDI and digital-device backends |
| `vera-next (tb)` ×2 | `--run`/`--emit-exe` W0750 rows: the clk-edge line missing from stderr | exe lane |
| `vera-next (so)` | `.v --emit-so --contract lib/contract.zig` | P14 |
| `vera-next` ×6 unnamed rows | the beh_verilog stdout checks (`rc_charge`, `async_ctrl`, `tq_chain`, `attrs`: not built) and refusal rows; read each in the log | P11 / the owning backend lane |

### C1. Retire the old-side oracles

- **Size** M. **Depends on** G0. **Skill** `test-plan`. Branch `switch` off the G0 commit; one
  commit; no golden is re-recorded.
- **Before deleting**, print the rulings by clause for the CHANGELOG (C7 needs the numbers and
  the files will be gone): `for f in tests/differential/*.rulings; do echo "$f $(grep -cvE '^\s*(#|$)' $f)"; done`
  (today: digital_exe 767, digital_device 681, rtlil 54, lower 10, elab 5, sim 5, codegen 5,
  diag 3, astgen 1, comp 1) and, per file, `awk '{ $1=""; print }' | sort | uniq -c | sort -rn`
  for the clauses. Put both tables in the commit message.
- **Add** `tools/switch_audit.py`: Appendix A, verbatim (C4, C5, C7 and C8 gate on it).
- **Delete** every `switch.tsv` row with step `C1` (53 files): the roots `tests/differential/{parse,preprocess,diag,spice,astgen,sim,elab,lower,air,kernels,link,kernels_text,stages,settle}.zig`,
  the old-against-new roots SW0 added (`render`, `float`, `format`, `format_gen`, `behavioural`,
  `vpi_value`), `lower/`, `kernels/{math,scalar,state}.zig`, every `*.xfail` and `*.rulings` except
  `air_passes.xfail` and `native.xfail`, every `*.decls` and `*.certs`, `tools/xfail_classes.py`.
- **Edit.**
  - `build/rewrite.zig`: delete the `diffs` rows `diff-parse`, `diff-pp`, `diff-diag`, `diff-air`,
    `diff-spice`, `diff-astgen`, `diff-sim`, `diff-elab`, `diff-lower`, `diff-link`; `old_interp`;
    the `kernels-text` generator, `old_text` and the old `kmod` (P8b's row stays); in the
    diff-codegen row and in `codegenHosts`/`benchFast` drop the imports `frontend`, `diag`, `vera`
    and the `.reads` of deleted lists.
  - `tests/differential/codegen/sides.zig`: drop the old side (`vera.analyze` + `Result.generate`).
    `tests/differential/codegen.zig`: the reference of `compare` becomes the NEW strict device;
    the versioned device is held to it by the same rule as today (bit for bit outside its box,
    within `fast_ulps`/`fast_rel` inside, finite there, red when no point lands inside); each
    device against itself (`dyn.zig`'s revert, central difference and `contract.validate`) stays;
    `settle.Rulings`, `readList` of `codegen.xfail`/`lower.xfail` and the declaration list go.
  - `tests/differential/comp.zig`: the default (two-driver) mode goes: `oldRun`, `Memos.old`,
    `old_inputs`, `rulings`, `frontEndTiebreak`, `remarkRuling`, the `vera_build` import and the
    `.xfail` reading for every list but `native`. What stays: the golden modes (P5a), list
    `native` (the built binary against `VERA_INTERPRET=1`), the `-Dcomp-j1` rerun.
    `comp/judge.zig`: delete `owner`, `ownerOf`, `stageOf`, `runOwner` and the `stages.zig` import.
  - `build/rewrite_comp.zig`: the steps `diff-comp`, `diff-digital-exe`, `diff-rtlil`,
    `diff-digital-device` go (their rows remain as `golden`'s four runs), and so do SW0's
    `diff-render`, `diff-float`, `diff-format`, `diff-behavioural`, `diff-vpi-value` (in
    `build/rewrite.zig` or here, wherever each is defined); `diff-native` stays;
    `o.addOptionPath("vera", …)` goes; `rtlil-equiv` compares the new text with the recorded `.il` only.
- **Gate.** `tools/build-slot.sh W test`; `golden -Dgolden-against=.zig-cache/vera-golden/g0` exit 0;
  `golden-devices -Dcodegen-golden-against=…/g0/devices.tsv` exit 0; `test-air-ref`,
  `test-kernels-ref`, `test-link-jobs`, `diff-air-passes`, `diff-native` exit 0.
- **Red first.** One byte flipped in a `g0` `.run` file → `golden` names the fixture (the gate
  still bites after the edit of `comp.zig`).
- **Traps.** Nothing under `src/` or `lib/` changes in C1. `tools/gate.sh` finds its steps from
  `zig build -l`, so it keeps working with fewer.

### C2. The flip: `vera` is the new driver

- **Size** M. **Depends on** C1; plan-vpi's library ready to be the only one. **Skill** `codebase-clean-code`.
- **Edit.**
  - `build/common.zig` `cliExe`: its body becomes `build/rewrite_comp.zig` `nextExe`'s (root
    `src/next/main.zig`; imports `comp`, `vams`, `contract`, `sim_sources`, `gompute_sources`;
    `exe.stack_size = 256 << 20`), signature `cliExe(b, target, optimize, mods, name) *Compile`;
    the `ams` parameter and `build_options` go (the new driver reads `contract.vera_version`).
  - `build.zig`: `exe = cliExe(…, "vera")`; delete `Language`, `-Dlanguage` and the early
    `return`; delete `-Dnext` and `gt` (the flipped branch is the only one); `gen_exe` for a
    cross target is `cliExe` on the host's modules; `conformance`: the `conform` built from
    `tests/conformance/harness/conform.c` (the form in `rewrite_comp.zig`), `VERA="$1"`,
    `VERA_VPI_LIB`/`VERA_VPI_INCLUDE` = plan-vpi's library and header, `-j "${CONFORM_JOBS:-$(nproc)}"`,
    output `zig-out/conformance.tsv`.
  - `build/unit.zig`: delete `other_exe` (`vera-verilog`) from `test`, `build-all` and `check`;
    `test-cli` runs the new driver's root.
  - `build/devices.zig`: delete the old branch of P0's `flip` and the `vdev_next_host` twin;
    `test-vdev` is the one `.v` host step.
  - `build/vpi.zig` `library`: plan-vpi's root and imports.
  - `build/rewrite_comp.zig`: delete the `vera-next` install step, `test-vera-next`,
    `conformance-next`, `vdev-next` and its refusal rows (now `devices.zig`'s), `doctest-next`.
  - `src/next/cli/usage.zig`: delete the words "1364-2005 under -Dlanguage=verilog" from the
    `--std` paragraph (switchover Q3).
  - `tests/suite/Devices.zig`: delete `--native=two-state`; `tests/suite/Fuzz.zig`: delete the
    2-state-phase assertion and its summary column; `tests/suite/Native.zig`: delete the
    two-state report (the new driver has one mode, 4-state).
  - C2 merges branch doctest-next-transcripts (dfcb6422).
  - Docs transcripts: `nix develop .#docs -c python3 tools/doctest.py --update`, then review
    `git diff docs/examples`: every changed transcript must be one P15 classed `intended`; any
    other is a regression and stops C2.
- **Gate.** `test` exit 0; `golden -Dgolden-against=g0` exit 0 (the product binary is now the one
  that recorded it); `conformance` exit 0 and its TSV equal by name and status to G0's
  `conformance-next.tsv`; in `.#external`: `test-external rtlil-equiv`; `suite -- devices`,
  `suite -- ieee1364 --native`, `suite -- vpi`; `python3 tools/doctest.py` exit 0.
- **Red first.** None new: P0's rows have been green under `-Dnext` since G0; C2 removes the
  other branch. The self-check row of P0 (the device imports `std_kernels`) stays as a plain row.
- **Traps.** The module named `vera` is still the OLD `src/Compilation.zig` until C4 and the new
  spine is `comp` until C5: do not rename here. `tests/argv.zig` reads `--help`: rerun
  `test-argv` after the usage edit. `tests/conformance/tools/vera.conf` needs no change (it takes `$VERA`).

### C3. Delete the old modules' tests; C3b. the public-API tests leave `src/` and `lib/`

- **Size** S + M. **Depends on** C2, P7's table accepted. **Skill** `code-style`.
- **C3.** Delete the 16 `switch.tsv` rows `C3/delete` (`tests/unit/{codegen,lower,proof,prove_oom,ssa,verilog,parser,preprocessor,diag,rtlil,sim_digital,digital,exe,vpi,zigbuild}_tests.zig`,
  `contract_names.zig`) and their namespace lines in `tests/unit.zig` (and its header's Contents).
- **C3b (Z5, finish.md decision 6).** `git mv` the 17 rows `C3/move`:

  | From | To (`tests/unit/`) | Module it imports afterwards |
  |---|---|---|
  | `src/Sema/{test,lower_test,param_test,derive_test,digital_test}.zig` | `sema_tests.zig`, `sema_lower_tests.zig`, `sema_param_tests.zig`, `sema_derive_tests.zig`, `sema_digital_tests.zig` | `sema` |
  | `src/Sema/digital/sites_test.zig` | `sema_sites_tests.zig` | `sema` |
  | `src/codegen/test.zig`, `src/codegen/bench/test.zig` | `codegen_tests.zig`, `codegen_exe_tests.zig` | `codegen` |
  | `src/link/test.zig` | `link_tests.zig` | `link` |
  | `src/next/Compilation/test.zig` | `compilation_tests.zig` | `comp` |
  | `lib/std/vams/{Ast,AstGen}/test.zig`, `lib/std/vams/{Diag,Preprocessor,spice}/tests.zig` | `vams_Ast_tests.zig`, `vams_AstGen_tests.zig`, `vams_Diag_tests.zig`, `vams_Preprocessor_tests.zig`, `vams_spice_tests.zig` | `vams` |
  | `lib/std/sim/test.zig`, `lib/std/sim/mixed/test.zig` | `std_sim_tests.zig`, `std_sim_mixed_tests.zig` | `std_sim` |

  In each: a relative import of the module's own file becomes the module import
  (`@import("../Sema.zig")` → `@import("sema").Sema`, `@import("../Zcu.zig")` → `@import("sema").Zcu`,
  `@import("../codegen.zig")` → `@import("codegen")`, …); a file the test reaches that the
  module root does not export gets one `pub const` there with its doc comment (`sema.digital.sites`,
  `vams.Preprocessor.directive` from P2+P3, `link.check`, …). Remove the `_ = @import("…test.zig");`
  lines from the module roots' `test` blocks (`src/sema.zig`, `src/codegen.zig`, `src/link.zig`,
  `src/next/Compilation.zig`, `lib/std/vams.zig`, `lib/std/sim.zig`). Add the namespaces to
  `tests/unit.zig`. `src/link/test.zig` links libc on Linux through `testRoot`'s twin: give
  `all_mod` `link_libc` on Linux in `build/unit.zig`.
- **Oracle (names, not counts).** Before: `tools/build-slot.sh W test -Dtest-results=zig-out/r0`.
  After: `-Dtest-results=zig-out/r1`. The sorted test names of the 17 files, with the old
  prefix replaced by `unit.<namespace>.`, must be equal (`comm -3` prints nothing); 310 tests today.
- **Gate.** `test` exit 0; `golden -Dgolden-against=g0` exit 0.
- **Traps.** A test that reads a private declaration cannot move: leave that one `test` block
  beside its declaration (AGENTS.md Layout allows exactly that) and say which in the commit.
  `lib/` is embedded whole into `vera` (`build/common.zig` `simSources`): after C3b the binary no
  longer carries these seven test files, so `vera`'s size drops; nothing else reads them.

### C4. Delete the old modules; C4b. `link` sheds the old `.v` device's engine

- **Size** M. **Depends on** C3. **Skill** `codebase-clean-code`.
- **Delete** the 573 `switch.tsv` rows `C4/delete`: `lib/{base,diag,frontend,kernels,sim}/`,
  `src/{analog,elab,ir,prove,zigbuild,cli,vpi}/`, `src/codegen/{device,digital,exe,verilog}/`,
  `src/Compilation/`, `src/Compilation.zig`, `src/main.zig`.
- **Edit.**
  - `build/common.zig` `module_specs`, exactly (the order is the dependency direction):
    ```zig
    .{ .name = "contract", .path = "lib/contract.zig" },
    .{ .name = "std_kernels", .path = "lib/std/kernels.zig", .imports = &.{ "contract", "gompute_math" } },
    .{ .name = "vams", .path = "lib/std/vams.zig" },
    .{ .name = "intern_pool", .path = "src/InternPool.zig" },
    .{ .name = "air", .path = "src/Air.zig", .imports = &.{ "intern_pool", "vams", "std_kernels" } },
    .{ .name = "std_sim", .path = "lib/std/sim.zig", .imports = &.{ "std_kernels", "contract", "vams" } },
    .{ .name = "sema", .path = "src/sema.zig", .imports = &.{ "vams", "intern_pool", "air", "std_sim", "std_kernels" } },
    .{ .name = "dynlib", .path = "src/dynlib.zig" },
    .{ .name = "link", .path = "src/link.zig", .imports = &.{ "contract", "dynlib" } },
    .{ .name = "codegen", .path = "src/codegen.zig", .imports = &.{ "air", "intern_pool", "vams", "sema", "std_kernels", "std_sim", "contract", "link" } },
    .{ .name = "comp", .path = "src/next/Compilation.zig", .imports = &.{ "vams", "intern_pool", "air", "sema", "std_sim", "codegen", "link" } },
    // then plan-vpi's rows (its translated header and `lib/vpi/root.zig` as `vpi`)
    ```
    `testRoot`: delete the `elab` twin (the two `addAnonymousImport` lines and the `elab` flag).
    `cliExe`: the `vpi` filter loop goes if nothing names it.
  - `build.zig`, `build/unit.zig`, `build/runs.zig`, `build/devices.zig`: every `byName(mods, "<deleted>")`
    (`vera`, `sim`, `kernels`, `frontend`, `exe`, `zigbuild`, `digital`) is gone or already
    replaced by P1b, P6, C2; the compiler lists the rest.
  - `tests/unit/modules.zig`: delete the 16 old rows. `tests/unit/exhaustive_tests.zig`: delete
    the old `registry` rows and the `frontend`, `ir` imports.
  - `setSuiteEnv`: `VERA_VPI_INCLUDE` = plan-vpi's header directory.
- **C4b (VERIFIED dead: `grep -rn 'buildEngine\|runtime_modules\|treeOf(' src/next src/codegen tests` finds
  only `src/link/test.zig`).** Delete `src/link/File.zig` `buildEngine` and the field `engine`;
  `src/link/Zig.zig` `Engine`, `engine_root`, `engine_decl`, `engineDecl` and the `engine`
  parameter of `deviceShim`/`pieceShim`/`partShim`/`chunkShim`; `src/link/tree.zig` `Tree.engine`;
  `src/link/exe.zig` `runtime_modules` and `treeOf`; their re-exports in `src/link.zig`; their
  tests in `tests/unit/link_tests.zig`.
- **Gate.** `test` exit 0; `golden -Dgolden-against=g0` exit 0; `golden-devices` against g0 exit 0;
  `vera --help` byte-equal to C3's binary; `python3 -I tools/switch_audit.py . /dev/null` exit 0
  (Appendix A: no kept file imports a deleted one); `tools/build-slot.sh W build-all -Dtarget=wasm32-wasi`.
- **Red first.** Before deleting, run Appendix A's script with the C4 rows marked deleted: it
  must print "OK"; restore one P1 import of `kernels` in a scratch copy → it names the file.
- **Traps.** If F13's port shows a `.v` device now builds slower than with the old prebuilt
  engine, that is a new task with its measurement (ESPice's loader build time, before and
  after), never a reason to keep C4b's code. `lib/TODO.md` and `docs/rewrite/` stay until C7.

### C5. The renames and the three folds

- **Size** M. **Depends on** C4. **Skill** `code-style`. `git mv` and import paths only; one
  commit per group below so a bisect lands on a group.
- **Moves** (`switch.tsv` rows `C5`: 44 moves, 8 merges):

  | Group | From → to | Edits besides the move |
  |---|---|---|
  | spine | `src/next/Compilation.zig` → `src/Compilation.zig`; `src/next/Compilation/{Config,libmap,legacy}.zig` → `src/Compilation/` | module row `comp` → `.{ .name = "vera", .path = "src/Compilation.zig", … }`; every `@import("comp")` → `@import("vera")` (`src/main.zig`, `src/lsp.zig`, `tests/unit/compilation_tests.zig`, `tests/downstream/espice.zig`, `tests/fuzz.zig`, `tests/generators/*`, `tests/unit/oom_tests.zig`, `tests/unit/modules.zig`); `build/*.zig` `byName(…, "comp")` |
  | Z3 | `src/next/Compilation/{frontend,backend,errors,air_passes}.zig` appended to `src/Compilation.zig` under `// ---- private ----`, in job order (read, spice, preprocess, astgen, sema, air passes, codegen, link, digital, errors) | their `pub fn`s become private unless a test calls them; one `const` per former import alias removed |
  | driver | `src/next/main.zig` → `src/main.zig`; `src/next/lsp.zig` → `src/lsp.zig` | the header drops "vera-next" and "at the switch-over" |
  | Z1 | `src/next/cli/{args,Options,usage}.zig` appended to `src/main.zig`: `Options.zig` (a struct file) becomes `pub const Options = struct { … };`, `usage.zig`'s text a `const usage_text`, `args.zig`'s functions private functions | `src/lsp.zig`: `const main = @import("main.zig");` and `main.Options` |
  | Z2 | `src/next/lsp_diagnostics.zig` appended to `src/lsp.zig` | — |
  | backends | `src/codegen/bench.zig`, `bench/` → `src/codegen/exe.zig`, `exe/`; `src/codegen/digital_next.zig`, `digital_next/` → `src/codegen/digital.zig`, `digital/` | `src/codegen.zig`: `pub const exe = @import("codegen/exe.zig");`, `pub const digital = @import("codegen/digital.zig");`; every `codegen.bench` → `codegen.exe`, `codegen.digital_next` → `codegen.digital` (`src/Compilation.zig`, `tests/suite/*.zig`, `tests/unit/codegen_exe_tests.zig`, `tests/runners.zig`, `tests/fuzz.zig`) |
  | lib | `lib/contract.zig`, `lib/contract/` → `lib/std/contract.zig`, `lib/std/contract/`; `lib/osdi_dyn.zig`, `lib/osdi_dyn/` → `lib/std/osdi.zig`, `lib/std/osdi/` | `module_specs` `contract` path; `build.zig` installs from the new paths to the SAME `share/vera/contract.zig` and `share/vera/contract/`; `src/main.zig` `simTree` returns `<root>/lib/std/contract.zig` and `contractTree`'s dyn is `osdi.zig` beside it; `src/Compilation.zig`'s runtime roots (`<runtime>/lib/std/…`, P14) are unchanged; `build/common.zig` `setSuiteEnv` `VERA_CONTRACT`; `build/{devices,external,runs,unit}.zig`, `build/oracles`-to-be rows, `tests/differential/comp/device.zig` `inputs`, `tools/conformance.py:136` (`ROOT / "lib" / "std" / "contract.zig"`), `tools/report.py`, `tools/bench/*.zig`, the `//! device`-free hosts that name the path |

- **Gate.** After every group: `tools/build-slot.sh W check`. At the end: `test` exit 0;
  `golden -Dgolden-against=g0` and `golden-devices` exit 0; `zig-out/bin/vera --help` byte-equal
  to C4's; `python3 tools/check_style.py` on the moved files (report); Appendix A's stale-reference
  rows `src/next (C5)` and `moved-lib (C5)` are 0 outside `docs/`, `packaging/`, `flake.nix`.
- **Red first.** `tests/argv.zig` (the degenerate-argv table) and the LSP tests of `test-cli`
  are the oracle of Z1/Z2: run them before the fold and after, same names.
- **Traps.** Rulings kept from older plans: `src/sema.zig` stays (the module root, as
  `src/link.zig` and `src/codegen.zig` are; Q5); `src/codegen/zig.zig` keeps its name (the
  language it emits); `lib/std/sim/bench*` keeps its name; `src/Sema/` is not folded. ESPice
  reads `<VerA>/lib/contract.zig` and `lib/contract/` by path (`ESPice/build.zig` `contractFiles`,
  `:30`, `:69`): F13 step 2.

### C6. Build cleanup: one oracle phase, `tests/oracles/`, the step names

- **Size** M. **Depends on** C5. **Skill** `codebase-clean-code`.
- **Edit.**
  - `git mv` the 41 `switch.tsv` rows `C6/move` (`tests/differential/*` → `tests/oracles/*`,
    same file names; `air_passes.xfail`, `native.xfail` and `native/*.v` with them).
  - New `build/oracles.zig` (`pub fn add(g: Graph) void`) holding what is left of
    `build/rewrite.zig` and `build/rewrite_comp.zig`; delete both and the `rewrite` step.
    Steps and tiers:

    | Step | Root | Tier |
    |---|---|---|
    | `test-air-ref`, `test-kernels-ref` (+ `kernels-targets`), `test-link-jobs`, `diff-air-passes`, `test-check-race` (was `comp-check-race`), `bench-run`, `exe-run`, `exe-native` (was `diff-native`), `test-downstream` | `tests/oracles/{air_ref,kernels_ref,link_jobs,air_passes,comp_check,bench_run,exe_run,comp}.zig`, `tests/downstream/espice.zig` | `test` |
    | `codegen-versions` (was `diff-codegen`: versioned against strict, each device against itself) | `tests/oracles/codegen.zig` | `test` if under the tier's budget (measure it), else nightly |
    | `golden`, `golden-devices` | `tests/oracles/{comp,codegen}.zig` | by hand; `golden-devices` nightly against the release's file |
    | `test-vdev-run`, `diff-air-passes -Dfull-oracles` | `tests/oracles/{vdev_run,air_passes}.zig` | nightly |
    | `rtlil-equiv` | `tests/oracles/rtlil_equiv.zig` | `external.yaml` |
    | `measure`, `bench-fast`, `bench-dv0-selftest`, `tidy-devices` | as today | by hand / release |

  - Delete `tools/gate.sh` and its selftest row in `build/runs.zig` (every surviving oracle is
    in `test` or nightly); `tools/build-slot.sh` stays, its heavy-step list reworded.
  - `tools/gen_native_v.py`, `tools/bench_exe.sh`, `tools/bench/{dv0,tidy_devices}.py`: paths
    and the binary's name (`vera`; `bench_exe.sh` then compares `vera` with `BEFORE` only).
  - `.github/workflows/nightly.yaml`: add `test-vdev-run`, `diff-air-passes -Dfull-oracles`,
    `golden-devices -Dcodegen-golden-against=<the last release's file>`.
    `.github/workflows/conformance.yaml`: delete the plain `suite -- ams` job (switchover Q2),
    only if P6a's planted-fault run showed `suite -- ams` and `conformance` name the same FAIL set.
- **Gate.** `test` exit 0, its wall time on a warm cache written into TESTING.md's tier table
  (under 15 min, or `codegen-versions` moves to nightly); `golden` and `golden-devices` against
  g0 exit 0; every step TESTING.md names exists in `zig build -l`; Appendix A's `diff-step` and
  `vera-next` rows are 0 outside prose.
- **Traps.** Actions stay pinned by SHA. `tools/zrunner.zig` and the `-Dtest-results` names
  change with the roots' names: `tools/report.py`'s parsers read step names, rerun `tools/report.py --selftest`.

### C6b. The diagnostic-code rename (plan-diagcodes' work; only its place is fixed here)

After C6, the first commit that changes output bytes. Its own gate (`research/diagcodes.md`):
record `g1`, and `g0` with the alias map applied equals `g1` byte for byte; `conformance` green
with old spellings accepted as aliases. `g1` replaces `g0` for every later step. Nothing in
this plan edits a diagnostic code.

### C6c. `gm` goes: Gompute is the device math (switchover Q7, the user's decision of 2026-11-11)

- **Size** M. **Depends on** C6b (or C6 if C6b is later). **Skill** `spice-engine`. A contract
  change: one CHANGELOG line.
- **Root cause (VERIFIED).** `lib/std/contract/family.zig` `RefOptions.math: type = gm` is the
  default of every `RefFamily` the runner (`lib/std/sim/bench/batch.zig:37,227`, and its direct
  `contract.gm.exp/log/…` calls at `:166-203`) and the OSDI dyn (`lib/std/osdi/tables.zig:89,91`)
  build; `family_check.zig` imports `gm/bits.zig`.
- **Edit.** `contract` gains the import `gompute_math` (`module_specs` row; every place that
  builds `contract` for a target adds it: `build/devices.zig`'s GPU twins, `build/oracles.zig`
  `kernelTargets` and `benchFast`, `src/Compilation.zig`'s `engineModules`, the install smoke's
  `-Mcontract` line, ESPice). `RefOptions.math` defaults to that module; `batch.zig`'s
  `contract.gm.X` → the same module's `X`; `family_check.zig`'s `bits` helpers move into it
  (three functions) ; delete `lib/std/contract/gm.zig` and `gm/`; `tests/unit/ulp_tests.zig`
  measures the new default against its documented bounds.
- **Oracle.** `test-kernels-ref` (every function within Gompute's documented ulps of the f128
  reference; fold equals device); `kernels-targets` (no optional contraction on x86_64, aarch64,
  NVPTX, AMDGCN); then `golden -Dgolden-record=…/g2` and `golden-devices` re-recorded, and the
  g1→g2 diff reviewed: only fixtures whose transcript prints a value past the digits `gm` and
  Gompute share may differ, each listed in the commit.
- **Red first.** The default left at `gm` in a scratch build → `ulp_tests`' new rows (written
  first, against Gompute's bounds) fail on `cosh` (0.998 against `gm`'s) or pass vacuously: if they
  pass with `gm`, the test does not distinguish the two and needs the bit-equality row
  `RefFamily(...).exp(x) == gompute_math.exp(x)` on 10^5 draws.
- **Traps.** The installed contract now needs `share/vera/gompute/` to compile at all: P9+P10
  ship it, R1 packages it. If the g1→g2 review finds a changed pass/fail verdict, stop: that is
  a wrong number, not a re-record (Q3 lets this card slip to 0.31 without blocking the release).

### C7. Docs

- **Size** M. **Depends on** C6c (or C6b). **Skill** `writing-for-agents` (AGENTS.md), `doc-comments`.
- **Edit.**
  - `AGENTS.md` "Layout" and "Building with many agents" rewritten for the tree of Appendix B
    (no `tools/gate.sh`, no `diff-*`; the corpus steps are `test`, `suite`, `conformance`,
    `codegen-versions`, `golden`). **The user approves this diff; no agent message can.**
  - `TESTING.md`: the Domains table's paths (24 stale), the tier table with C6's measured
    numbers, rows for `golden`, `golden-devices`, `test-vdev-run`, `test-downstream`; delete the
    "Rewrite gate" tier and the `src/prove/falsify.zig` row (its successor is `diff-air-passes`).
  - New `docs/ARCHITECTURE.md` from `lib/TODO.md` §2 (as built: Appendix B), §3, §11 and each
    plan's "Departures from Zig" table; then delete `lib/TODO.md` and `docs/rewrite/`.
  - `docs/host/*.md`: a host's build adds the modules `std_kernels` and `gompute_math`
    (`share/vera/kernels.zig`, `share/vera/gompute/math.zig`); `docs/using/espice-0.30.md`: F13's
    port map; `docs/specification/Vague_Decisions.md`: 349 citations of old paths become the new
    file or the clause; `tests/README.md`: the suites and steps; `README.md` if it names a step.
  - Comments that cite a deleted file (110 in `src/Sema` and `lib/std`): cite the clause, or the
    new file where one exists.
  - `CHANGELOG.md` under Unreleased, by hand, one line per change, each citing its issue (the
    lead files them, Q1): the compiler is rewritten (conformance by name; lines before and
    after from C8); devices import `std_kernels` (breaking for a host); the contract's default
    math is Gompute (C6c); `--check` scratch per invocation; `-Dlanguage` is gone; `--state=2`
    is refused; old-compiler bugs fixed, grouped by clause with C1's counts.
- **Gate.** `python3 tools/doctest.py` exit 0; Appendix A's stale-reference pass prints 0 for
  every row (with `CHANGELOG.md`, `research/` and `TODO.md` excluded, as the script does);
  `tools/build-slot.sh W test` (it reads `docs/` and `tools/diag_gaps.py check`).
- **Traps.** `tools/diag_gaps.py` reads `lib/`, `src/` and `codes.zon` paths: run its `selftest`.

### C8 = F12. The audit

- **Size** S. **Depends on** C7. **Skill** `codebase-improvement`. A report and the fixes it
  forces; no behaviour change.
- **Commands** (each printed into the report with its output):
  1. `python3 -I tools/switch_audit.py . zig-out/switch.tsv; echo $?` → 0: no kept file imports a
     deleted one, every stale-reference row is 0, and `git ls-files src lib build tests tools`
     equals Appendix B's tree (the script's rules are rewritten at C8 to state the tree as it
     is: every rule `keep`, none `delete`/`move`).
  2. Lines: `git ls-files src lib build build.zig | xargs wc -l | tail -1`, against 415,622
     tracked lines in these five directories at 60db6428 (236,285 of them deleted by this
     plan) and the §7 projection of about 123k for `src lib build`.
  3. `git ls-files src lib | grep '\.zig$' | xargs grep -c '^test ' | awk -F: '$2>0'`: every
     remaining `test` block sits beside a private declaration (C3b's exceptions, listed).
  4. `python3 tools/check_style.py src lib` (report; no length rule).
  5. One prong: `grep -n 'pub const Backend = enum' src/codegen.zig` shows `{ zig }`.
  6. `zig build -l` against TESTING.md's step list, by name.
- **Absent on purpose** (Appendix B marks them `[later]`): `src/Zcu/PerThread.zig`, `src/Type.zig`,
  `src/Value.zig`, `src/Air/Liveness.zig`, per-file units. Each is a line of the report with the
  finish.md task that owns it (Z6-Z10), not a finding.

### F13. The ESPice port (in `../ESPice`, branch `dev/vera-0.30`)

- **Size** L. **Depends on** P12 (the worked example), P14; starts at G0 (condition 10), ends
  after C6c. **Skill** `api-design`. ESPice @ 1e55e062 pins VerA 0bc0092b (v0.23.0).
- **What ESPice uses today (VERIFIED, `ESPice/build.zig`, `src/device/loader.zig`, `src/vpi_host.zig`).**

  | Today | After | Where |
  |---|---|---|
  | `vera.module("vera")` as `fastvaf`: `analyze(gpa, source, .{ .file_name, .include_dirs, .display = .record, .int_systfs }, &bag)`, `Result.mir.name`, `Result.generate(gpa, .{}, &bag)` → `Device{ .output, .refused }`, `diag.Bag`, `diag.render`, `AnalyzeError` | `vera.module("vera")` (before C5: `"comp"`): `Compilation.create(gpa, io, .{ .paths = &.{path}, .include_dirs = dirs, .display = .record, .int_systfs = …, .target = .zig, .overlays = &.{.{ .path = path, .bytes = source }} })`, `update()`, `getAllErrors()` → `vams.Diag` (`failed()`, `count()`, `Diag.render(bundle, try comp.sources(), log, .{})`), `comp.topName()`, `comp.device.?` (`link.Output`); a codegen refusal is a diagnostic in the bundle | `loader.zig` `prepareOne`, `printDiags`; the error set loses `fastvaf.AnalyzeError`, `GenerateError`, `diag.AddFileError` and gains `Compilation.UpdateError` |
  | `vera.module("zigbuild")`: `Options{ .work_dir, .name, .optimize, .backend, .modules, .zig_exe, .target }`, `buildLibrary(gpa, io, options, device, generation)`, `Module`, `Output`, `BuildError` | `vera.module("link")`: `link.File{ .kind = .so, .work_dir, .name, .optimize, .backend, .modules, .zig_exe, .target }`, a `link.Queue` (`Queue.init(slots)`), `file.flush(gpa, io, &q, device, generation)` → `link.Artifact{ .ok: []u8, .failed: std.zig.ErrorBundle }`; `link.Module{ .name, .root, .deps }`, `link.Output`, `link.Error` | `loader.zig` `buildLibrary` |
  | the module list of a device build: `contract`, `gompute`, `core`, `device_abi`, `dyn`, then `sim_modules` (`sim`, `base`, `diag`, `frontend`, `kernels` under `<VerA>/lib`) | `contract`; `std_kernels` = `<VerA>/lib/std/kernels.zig` deps `contract`, `gompute_math`; `gompute_math` = the root of ESPice's own Gompute `math` module (the same pin as VerA's `build.zig.zon`; a mismatch is a build error to add: compare the two hashes in `build.zig`); for a `.v` device also `std_sim` = `<VerA>/lib/std/sim.zig` deps `std_kernels`, `contract`, `vams`, and `vams` = `<VerA>/lib/std/vams.zig` | `loader.zig` `sim_modules`, `veraRoot` (three `dirname`s after C5: the contract is `<VerA>/lib/std/contract.zig`) |
  | `vera.module("digital")` `emitDevice(arena, source, .{ .file_name }, .static, &bag)` → `{ name, zig }`; `vera.module("sim")` `digital.Error` | the same `Compilation` with a `.v` path and `.target = .zig`: the device text is `comp.device.?.text`, the name `comp.topName()` | `loader.zig` `emitDigital`, `DeviceZig`, the `Error` set |
  | `vera.module("vpi")`: `session`, `callback_fire`, `analog`, `systf`, `Binding`, `abi`, `user` | plan-vpi's `vpi` module (`lib/vpi/root.zig`), same names; `session.open(gpa, table, lib)` takes plan-vpi's `Table` | `src/vpi_host.zig` |
  | `vera.path("lib/contract.zig")`, `contractFiles` over `lib/contract`, `vera.path("lib")` installed as `vera/lib`, `addIncludePath(vera.path("src/vpi"))` | `lib/std/contract.zig`, `lib/std/contract`, plan-vpi's header directory | `ESPice/build.zig:30,69,116,311,910-919` |
  | `vera --emit-zig --check … --contract <VerA>/lib/contract.zig` at build time | the same line with the new contract path (P14 makes the driver find its own kernels) | `ESPice/build.zig:63-69` |
  | built-in models compiled by `vera`: the device imports `contract` only | the device imports `contract` and `std_kernels`: every `createModule` over a generated device adds `std_kernels` (and `kmake` for the GPU targets builds it with `gompute_math` for that target) | `ESPice/build.zig` `graph`, `:449-482` |

- **Steps.** (1) branch; point the dependency at the VerA commit with `zig build --fork=<VerA>`;
  (2) paths and module names; (3) `loader.zig` on `Compilation` + `link` following
  `VerA/tests/downstream/espice.zig`; (4) the device module lists; (5) `vpi_host.zig` on
  plan-vpi's module; (6) `nix develop -c zig build --fork=<VerA> test > log 2>&1; echo $?` → 0;
  (7) after C5 and C6c: rename `comp` → `vera`, the contract path, `gompute_math` on `contract`,
  and ESPice's five direct `contract.gm` uses → its own Gompute `math` module; rerun (6); (8) drop `(* vera_scratch = "uninit" *)` and the `--check` race workaround
  (switchover §5.1: both fixed by the new driver); (9) after the tag:
  `zig fetch --save git+https://github.com/OpenFAT/VerA#<v0.30.0 sha>`.
- **Oracle.** ESPice's own decks and their recorded oracles; the limit stage's bypass counters
  with P13c's facts (its N6 tests) — a device that lost `field_use`/`sim_reads` passes the decks
  and fails the bypass assertions, which is what makes P13c a prerequisite and not a nicety.
- **Red first.** Before P13b: a deck with an out-of-range model card is accepted by a new
  device (no `checkRange`); ESPice's refusal test for it is the red.
- **Traps.** ESPice's `spice.yaml` twin in VerA stays disabled until ESPice releases on 0.30
  (switchover Q6). Nothing here is pushed without the user (another repository).

### R2. The release, through `publish`

- **Size** S (the lead). **Depends on** C8, F13 step 7 green, R0's draft CI green, R1.
- **Steps**, each outward-facing one named:
  1. The trunk becomes a pull request to `main` (R0's, marked ready). Required checks on the
     merge result: `test` (Linux, macOS, Windows), `cross`, `conformance`, `external`, `nix`.
     No bypass; the user merges.
  2. `gh workflow run release-prep.yaml -f version=v0.30.0`: `tools/conformance.py --changelog v0.30.0`
     bumps `build.zig.zon` and `contract.vera_version` (C5 moved the second path: `tools/conformance.py:136`),
     measures the suite, dates the Unreleased section; `tools/doctest.py --update` re-blesses the
     transcript that prints the version; it opens `release: v0.30.0`. Approve its runs, then the PR.
  3. Tag `v0.30.0` on the merge commit, push the tag. `publish.yaml`: the merge gate again,
     `conformance.py --check v0.30.0` (the CHANGELOG's score equals the tree's), every target,
     `SHA256SUMS`, the packages (`tools/package.sh --check`, now with the install smoke), the
     `share` tarball (R1), and the release asset `vera-golden-0.30.0.tar.zst` (the last snapshot,
     g1 or g2) with its sha256 in the notes.
  4. `publish` opens `nix: sources.json for v0.30.0`; approve its runs and the PR (twice, as
     CONTRIBUTING.md says).
  5. ESPice: F13 step 9, its own PR.
- **Numbers the CHANGELOG must carry, measured, none typed.** The conformance score per language
  (`conformance.py`); lines before and after (C8); G0's F5-F10 table; device text and build totals.
- **Refuses.** A version mismatch between `build.zig.zon` and `contract.vera_version`; a
  CHANGELOG score that is not the tree's; a target that does not build; a package that does not
  install and print the version.

## 4. File-conflict order

Files that more than one card edits, and the order that follows. Cards not named in a row
share no file with another card of this plan.

| File(s) | Cards, in order | Also touched by |
|---|---|---|
| `src/next/Compilation/backend.zig` | P14 → P1 → P2+P3 → P11 | every backend lane (`--emit-verilog`, `--emit-osdi`, mixed, VPI): the lead serializes |
| `src/next/Compilation/Config.zig`, `src/next/cli/{args,Options}.zig` | P14 → P12 → P2+P3 | plan-vpi V4 (`user_systfs`), plan-drivers |
| `src/Sema/syscall.zig` | P12 | plan-vpi V4, the lowering lanes |
| `src/Sema/{eval_1364,eval_1364_fn,format,string}.zig`, `src/Sema/digital/*`, `lib/std/sim/*` | P1 (one commit, import lines only) | the lowering and digital lanes: land P1 in a gap, it rebases trivially |
| `src/codegen/zig/{DeclGen,state,stamps,Liveness}.zig` | P13b → P13c | any list work that still touches codegen |
| `tests/differential/codegen.zig`, `codegen/{dyn,sides}.zig` | P13a → P5b → C1 | none (codegen.xfail is empty) |
| `tests/differential/comp.zig`, `comp/judge.zig` | P5a → P11 → C1 | every lane READS its output; only these cards edit it |
| `tests/differential/comp/device.zig` | P1 → P8 (d) | — |
| `build/rewrite.zig` | P13a, P8, P5b (one row or option each) → C1 → C6 | — |
| `build/rewrite_comp.zig` | P1, P5a, P4, P9+P10, P15 (one option or step each) → C1 → C2 → C6 | — |
| `build.zig`, `build/devices.zig` | P0 → P9+P10 → C2 → C4 → C5 | plan-vpi (the library) |
| `build/unit.zig` | P1b, P16, P12, P6a, P6c (one row each) → C2 → C3b → C4 | — |
| `build/common.zig` `module_specs` | P1 → C4 → C5 → C6c | plan-vpi (its rows) |
| `tests/suite/*` | P5a (Golden out) → P6a → P6b | — |
| `tests/unit/exhaustive_tests.zig`, `modules.zig` | P2+P3 → C4 → C5 | — |
| `tests/codegen_probe.zig` | P16 | — |
| `tools/doctest.py`, `tools/bench_exe.sh`, `tools/conformance.py` | P15; P4 → C6; R1 → C5 | — |
| `flake.nix` | P9+P10 → R1 | — |

**Can run in parallel today** (no shared file): {P13a} ‖ {P1} ‖ {P1b} ‖ {P16} ‖ {P5a} ‖ {P8} ‖
{P15} ‖ {P7} ‖ {P0}; then {P14 → P12 → P2+P3} is one chain, {P13a → P13b → P13c} another,
{P13a → P5b} a third, {P5a → P4} and {P5a → P6a → P6b} a fourth and fifth, {P0 → P9+P10 → R1} a
sixth. With the two heavy slots the practical width is two implementers; the first pair should
be **P13a** (it sizes P13b/c for everyone) and **P0** (it sizes G0 condition 4).

The switch series C1 → C2 → C3 → C3b → C4 → C4b → C5 → C6 → C6b → C6c → C7 → C8 is serial, one
agent, on branch `switch`; F13 runs beside it in another repository.

## 5. Open questions, each with the recommended decision

- **Q1. Open the draft pull request to `main` now (R0)?** It is outward-facing.
  Recommendation: yes, as a draft: it is the only way to learn what `test` says on macOS and
  Windows and what `cross` says before the release, and a draft cannot merge.
- **Q2. Is the ESPice port a G0 condition (10), or only a pre-tag condition as `switchover.md` §5.2 has it?**
  Recommendation: a G0 condition, up to "ESPice's tests pass on the G0 commit". C4 deletes the
  only compiler ESPice has run on; finding at the tag that a consumer needs something the new
  one lacks (§2.1 found a dozen such declarations by reading one emitted file) would have no
  cheap fix.
- **Q3. C6c (`gm` deleted) in 0.30.0?** The user's decision (2026-11-11) says `gm` goes; it does
  not say when. Recommendation: in 0.30.0, after C6b, because 0.30.0 already breaks every host's
  build once (the `std_kernels` module) and a second break in 0.31 costs a consumer twice; but
  it re-records the golden, so if its reviewed diff shows any changed verdict it moves to 0.31
  and the release does not wait.
- **Q4. `Setup`/`setup` (P13c).** Read in ESPice: `src/device/batch.zig:446` calls
  `D.setup(Real, m)` when declared and `:208` takes its presence as a recompute trigger;
  `src/frontend/Circuit/net_devices.zig:156` calls `D.derive` when declared. Both are optional
  to the host, so the missing `setup` is speed (hoisting), not correctness. Decided: F9's
  measurement rules it (P13c).
- **Q5. `src/sema.zig`.** finish.md's architecture §6 item 2 recommended pointing the `sema` row
  at `src/Sema.zig` and deleting the re-export root. Recommendation: keep `src/sema.zig`. Every
  `src/` module root is a lowercase re-export file (`src/link.zig`, `src/codegen.zig`); removing
  one of three changes every `sema.Sema`, `sema.Zcu`, `sema.digital` in the 18 files that
  import the module, for no change in behaviour. Record it in `docs/ARCHITECTURE.md` as a departure.
- **Q6. Declare-when-empty.** The new device declares `q`, `evalQ`, `n_q = 0`, `q_stamps`,
  `q_site_pattern` for a device with no charge (12 of 17), where the old declares none. Read
  in ESPice: eight sites key on `@hasDecl(D, "q")` and build charge kernels on it. Decided:
  the new backend omits the five when `n_q == 0`, as the old does (P13b).
- **Q7. JSON diagnostics' byte offsets (§2.2).** Decided here: offsets are into the user's file
  (the new side); the old side's count through the prelude is an old-side bug. The new side's
  zero-width label span is a bug for the diag text lane. No list sees `--diagnostics=json`:
  recommendation: `tests/host.py`'s `diagnostic_observations` (it already parses the JSON) gains
  one row asserting `0 <= byte_start < byte_end <= len(file)` for every span, which both fixes
  the hole and runs under `-Dnext`.
- **Q8. `tools/gate.sh` after C6.** Recommendation: delete (C6). If `codegen-versions` does not
  fit the merge tier it moves to nightly rather than keeping a second gate script.
- **Q9. The lists' provenance after C1.** 1,532 rulings (digital_exe 767, digital_device 681,
  rtlil 54, others 30) say "the old compiler was wrong". Recommendation as in `switchover.md`:
  delete the files, summarize by clause in the CHANGELOG; C1's commit message keeps the counts.

## Appendix A. `tools/switch_audit.py` (C1 commits it verbatim; it produced `switch.tsv`)

Run: `python3 -I tools/switch_audit.py . research/plan/switch.tsv; echo $?`. At 6b208cc0 (SW0) it
prints `1393 files: delete 650, keep 619, merge 15, move 109`, the per-card edit list of §1,
`OK: every import … has an owning card`, the five stale-reference rows of §1, and exits 0.

```python
#!/usr/bin/env python3
"""switch_audit.py REPO OUT.tsv: every tracked file of src/ lib/ build/ tests/ tools/ (not
tests/conformance) -> fate, destination, step, card (research/plan/switch.md). Then two checks:
(1) no kept, moved or merged .zig file imports a deleted file or a deleted module, except the
imports a named card removes (printed by card); (2) the path strings and step names that go
stale, counted per pattern over every tracked file that stays. Exit 1 on a path no rule
matches or an import no card owns. At C8 the rules are rewritten to state the tree as it is
(every rule `keep`), and then any stale reference is exit 1 too (pass --final)."""
import re, subprocess, sys, os, collections
from pathlib import Path

final = "--final" in sys.argv
args = [a for a in sys.argv[1:] if a != "--final"]
repo = Path(args[0]); out = Path(args[1])
files = [f for f in subprocess.run(["git", "-C", str(repo), "ls-files", "src", "lib", "build", "tests", "tools"],
                                   capture_output=True, text=True, check=True).stdout.split("\n")
         if f and not f.startswith("tests/conformance")]

# (regex, fate, to, step, card, note). First match wins. `to` may use \1.
OLD = "old pipeline"
R = [
    # ---- lib ----
    (r"lib/TODO\.md", "merge", "docs/ARCHITECTURE.md", "C7", "C7", "its sections 2, 3, 11 as built; the rest goes (Q9)"),
    (r"lib/contract/gm(\.zig|/.*)", "delete", "", "C6c", "C6c", "Q7: Gompute is the device math (a contract change, its CHANGELOG line); moves with lib/contract at C5, deleted at C6c from lib/std/contract"),
    (r"lib/contract\.zig", "move", "lib/std/contract.zig", "C5", "C5", "installed path unchanged (share/vera/contract.zig)"),
    (r"lib/contract/(.*)", "move", r"lib/std/contract/\1", "C5", "C5", ""),
    (r"lib/osdi_dyn\.zig", "move", "lib/std/osdi.zig", "C5", "C5", ""),
    (r"lib/osdi_dyn/(.*)", "move", r"lib/std/osdi/\1", "C5", "C5", ""),
    (r"lib/(base|diag|frontend|kernels|sim)/.*", "delete", "", "C4", "C4", OLD),
    (r"lib/std/vams/(Ast|AstGen)/test\.zig", "move", r"tests/unit/vams_\1_tests.zig", "C3", "C3b", "Z5: public-API tests leave lib/ (and the embedded tree)"),
    (r"lib/std/vams/(Diag|Preprocessor|spice)/tests\.zig", "move", r"tests/unit/vams_\1_tests.zig", "C3", "C3b", "Z5"),
    (r"lib/std/sim/test\.zig", "move", "tests/unit/std_sim_tests.zig", "C3", "C3b", "Z5"),
    (r"lib/std/sim/mixed/test\.zig", "move", "tests/unit/std_sim_mixed_tests.zig", "C3", "C3b", "Z5"),
    (r"lib/vpi/.*", "keep", "", "", "", "plan-vpi's library (V0a-V10); C5 does not move it"),
    (r"lib/std/.*", "keep", "", "", "", ""),
    # ---- src, old ----
    (r"src/(analog|elab|ir|prove|zigbuild|cli)/.*", "delete", "", "C4", "C4", OLD),
    (r"src/vpi/.*", "delete", "", "C4", "C4", OLD + "; plan-vpi's lib/vpi + src/vpi_host.zig replace it at C2 (vpi_user.h, varargs.c are copied there by its V0a)"),
    (r"src/codegen/(device|digital|exe|verilog)/.*", "delete", "", "C4", "C4", OLD),
    (r"src/Compilation\.zig", "delete", "", "C4", "C4", OLD + " spine; src/next/Compilation.zig takes the path at C5"),
    (r"src/Compilation/.*", "delete", "", "C4", "C4", OLD),
    (r"src/main\.zig", "delete", "", "C4", "C4", OLD + " driver; unused from C2"),
    # ---- src, new ----
    (r"src/next/main\.zig", "move", "src/main.zig", "C5", "C5", ""),
    (r"src/next/cli/(args|Options|usage)\.zig", "merge", "src/main.zig", "C5", "C5", "Z1 (V1): a pure move, `vera --help` byte-equal"),
    (r"src/next/lsp\.zig", "move", "src/lsp.zig", "C5", "C5", ""),
    (r"src/next/lsp_diagnostics\.zig", "merge", "src/lsp.zig", "C5", "C5", "Z2 (V4)"),
    (r"src/next/Compilation\.zig", "move", "src/Compilation.zig", "C5", "C5", "module row `comp` becomes `vera`"),
    (r"src/next/Compilation/(frontend|backend|errors|air_passes)\.zig", "merge", "src/Compilation.zig", "C5", "C5", "Z3 (V2, V3)"),
    (r"src/next/Compilation/test\.zig", "move", "tests/unit/compilation_tests.zig", "C3", "C3b", "Z5"),
    (r"src/next/Compilation/(Config|libmap|legacy)\.zig", "move", r"src/Compilation/\1.zig", "C5", "C5", ""),
    (r"src/codegen/bench\.zig", "move", "src/codegen/exe.zig", "C5", "C5", "C4 freed the path"),
    (r"src/codegen/bench/test\.zig", "move", "tests/unit/codegen_exe_tests.zig", "C3", "C3b", "Z5"),
    (r"src/codegen/bench/(.*)", "move", r"src/codegen/exe/\1", "C5", "C5", ""),
    (r"src/codegen/digital_next\.zig", "move", "src/codegen/digital.zig", "C5", "C5", ""),
    (r"src/codegen/digital_next/(.*)", "move", r"src/codegen/digital/\1", "C5", "C5", ""),
    (r"src/codegen/test\.zig", "move", "tests/unit/codegen_tests.zig", "C3", "C3b", "Z5; the old file of that name is deleted first in C3"),
    (r"src/link/test\.zig", "move", "tests/unit/link_tests.zig", "C3", "C3b", "Z5"),
    (r"src/Sema/(test|lower_test|param_test|derive_test|digital_test)\.zig", "move", r"tests/unit/sema_\1s.zig", "C3", "C3b", "Z5"),
    (r"src/Sema/digital/sites_test\.zig", "move", "tests/unit/sema_sites_tests.zig", "C3", "C3b", "Z5; goes with sites/ if plan-digital's T8 removes the walk (vbackends Z4)"),
    (r"src/Sema/digital/sites(\.zig|/.*)", "keep", "", "", "", "plan-digital's T8 removes this walk when the RTLIL emitter owns its refusal sites (vbackends Z4); not a switch step"),
    (r"src/vpi_host\.zig", "keep", "", "", "", "plan-vpi's host"),
    (r"src/next/cli/global_cache\.zig", "merge", "src/main.zig", "C5", "C5", "Z1, with args/Options/usage"),
    (r"src/(Air|InternPool|Sema|Zcu|codegen|dynlib|link|sema)\.zig", "keep", "", "", "", ""),
    (r"src/(Air|Sema|link)/.*", "keep", "", "", "", ""),
    (r"src/codegen/(behavioural|vpi)(\.zig|/.*)", "keep", "", "", "", "--emit-verilog over Air; the VPI tables"),
    (r"src/codegen/(zig|rtlil)(\.zig|/.*)", "keep", "", "", "", ""),
    (r"src/codegen/examples\.zig", "keep", "", "", "", "exported test support (AGENTS.md Layout)"),
    # ---- build ----
    (r"build/rewrite(_comp)?\.zig", "merge", "build/oracles.zig", "C6", "C6", "C1 drops the old-side rows; C6 moves the survivors"),
    (r"build/.*", "keep", "", "", "", ""),
    # ---- tests/differential ----
    (r"tests/differential/(parse|preprocess|diag|spice|astgen|sim|elab|lower)\.zig", "delete", "", "C1", "C1", "old-side oracle retired"),
    (r"tests/differential/lower/.*", "delete", "", "C1", "C1", "old-side oracle retired"),
    (r"tests/differential/(kernels_text|stages|settle)\.zig", "delete", "", "C1", "C1", "serve only the old side, its owners and its rulings"),
    (r"tests/differential/kernels/(math|scalar|state)\.zig", "delete", "", "C1", "C1", "old against new; P8b keeps the f128 and vector==scalar halves"),
    (r"tests/differential/air\.zig", "merge", "tests/oracles/air_ref.zig", "C1", "P8a", "P8a writes air_ref.zig (f128 + control models); C1 deletes this file"),
    (r"tests/differential/kernels\.zig", "merge", "tests/oracles/kernels_ref.zig", "C1", "P8b", "P8b writes kernels_ref.zig; C1 deletes this file"),
    (r"tests/differential/link\.zig", "merge", "tests/oracles/link_jobs.zig", "C1", "P8c", "P8c writes link_jobs.zig (1 job = N jobs); C1 deletes this file"),
    (r"tests/differential/(air_passes|native)\.xfail", "move", r"tests/oracles/\1.xfail", "C6", "C6", "a kept oracle keeps its list"),
    (r"tests/differential/(render|float|format|behavioural|vpi_value)\.zig", "delete", "", "C1", "C1", "old against new; nothing independent to keep"),
    (r"tests/differential/.*\.(decls|certs)", "delete", "", "C1", "C1", "old-against-new lists"),
    (r"tests/differential/.*\.(xfail|rulings)", "delete", "", "C1", "C1", "empty at G0; rulings are summarized by clause in CHANGELOG first"),
    (r"tests/differential/(.*)", "move", r"tests/oracles/\1", "C6", "C6", "survivor; C1 edits out its old side where it has one"),
    # ---- tests/unit ----
    (r"tests/unit/(codegen|lower|proof|prove_oom|ssa|verilog|parser|preprocessor|diag|rtlil|sim_digital|digital|exe|vpi|zigbuild)_tests\.zig", "delete", "", "C3", "C3", "old modules' tests; P7 harvests their embedded sources first (vpi_tests: plan-vpi ports what its lib/vpi keeps)"),
    (r"tests/unit/contract_names\.zig", "delete", "", "C3", "C3", "every device is compiled by conformance and the hosts"),
    (r"tests/unit/.*", "keep", "", "", "", ""),
    # ---- tests/suite ----
    (r"tests/suite/Golden\.zig", "delete", "", "P5a", "P5a", "replaced by `zig build golden` (tests/differential/comp.zig)"),
    (r"tests/.*", "keep", "", "", "", ""),
    # ---- tools ----
    (r"tools/xfail_classes\.py", "delete", "", "C1", "C1", "classifies the differential lists C1 deletes"),
    (r"tools/gate\.sh", "delete", "", "C6", "C6", "the rewrite gate; every surviving oracle is in `test` or nightly"),
    (r"tools/.*", "keep", "", "", "", ""),
]
R = [(re.compile(p + r"\Z"), *rest) for p, *rest in R]

rows = {}
for f in files:
    for rx, fate, to, step, card, note in R:
        m = rx.match(f)
        if m:
            rows[f] = (fate, m.expand(to) if to else "", step, card, note)
            break
    else:
        print("UNCLASSIFIED", f); sys.exit(1)

# ---- the edits a kept file needs: who removes each import of a deleted module ----
DELETED_MODS = {"base", "kernels", "diag", "frontend", "elab", "ir", "analog", "prove", "zigbuild", "verilog",
                "exe", "sim", "digital", "old_interp", "old_text", "vera_build",
                # the OLD `vera` module's API (`vera.analyze`, `vera.diag`): the name returns at C5 as the new spine
                "vera"}
# `device` is two things: the old codegen module (tests/differential/kernels_text.zig, tests/unit) and the
# generated device a host imports (tests/host, tests/suite templates). `vpi` and `vera` keep their names.
def device_is_old(f): return f.startswith("tests/unit/") or f == "tests/differential/kernels_text.zig"

def owner(f, mod):
    """The card that removes kept file `f`'s import of deleted module `mod`."""
    if f.startswith(("src/Sema/", "lib/std/sim/")) or f in ("src/Sema.zig", "lib/vpi/print.zig"): return "P1"
    if f == "tests/codegen_probe.zig": return "P16"
    if f in ("tests/rng_reference.zig", "tests/printf_reference.zig",
             "tests/unit/integer_tests.zig", "tests/unit/kernel_tests.zig"): return "P1b"
    if f == "tests/unit/exhaustive_tests.zig": return "P2"
    if f == "tests/unit/modules.zig": return "P2"
    if f in ("tests/suite/Analog.zig", "tests/suite/Fixtures.zig", "tests/suite/Suite.zig"): return "P6a"
    if f in ("tests/suite/Reject.zig", "tests/suite/SizeSweep.zig"): return "P6b"
    if f in ("tests/fuzz.zig", "tests/runners.zig", "tests/unit/oom_tests.zig") or f.startswith("tests/generators/"): return "P6c"
    if f.startswith("tests/differential/codegen"): return "P5b"
    if f.startswith("tests/differential/comp"): return "P5a"
    if f == "tests/unit/vpi_negative_tests.zig": return "plan-vpi"
    if f.startswith("src/link/"): return "C4b"
    if f == "tests/differential/kernels/fold_device.zig": return "P8b"
    return None

imp = re.compile(r'@(?:import|embedFile)\("([^"]+)"\)')
problems = []; edits = collections.defaultdict(list)
kept = [f for f, r in rows.items() if r[0] in ("keep", "move", "merge")]
gone = {f for f, r in rows.items() if r[0] == "delete"}
# A merged file's content survives only where its card says; these three are rewritten by P8 and
# then deleted at C1, so their imports of old modules die with them.
rewritten = {"tests/differential/air.zig", "tests/differential/kernels.zig", "tests/differential/link.zig"}
for f in kept:
    if not f.endswith(".zig") or f in rewritten: continue
    text = (repo / f).read_text(errors="replace")
    for m in imp.finditer(text):
        t = m.group(1)
        if t.endswith((".zig", ".zon", ".txt", ".vams", ".xfail")) or "/" in t:
            tgt = os.path.normpath(os.path.join(os.path.dirname(f), t))
            if tgt in gone:
                step = rows[tgt][2]
                # the importer is edited by the step that deletes the target
                edits["P8b" if tgt.endswith("kernels/scalar.zig") else step].append((f, "file " + tgt))
        else:
            if t in DELETED_MODS or (t == "device" and device_is_old(f)):
                o = owner(f, t)
                if o is None: problems.append((f, t))
                else: edits[o].append((f, "module " + t))

with out.open("w") as w:
    w.write("path\tfate\tto\tstep\tcard\tnote\n")
    for f in files:
        w.write(f + "\t" + "\t".join(rows[f]) + "\n")

c = collections.Counter(r[0] for r in rows.values())
print(f"{len(files)} files:", ", ".join(f"{k} {v}" for k, v in sorted(c.items())))
bystep = collections.Counter((r[2] or "-", r[0]) for r in rows.values())
for (step, fate), n in sorted(bystep.items()): print(f"  {step:4} {fate:7} {n}")
print("\nedits owed by a card (kept file -> what it must stop importing):")
for card in sorted(edits):
    byfile = collections.defaultdict(set)
    for f, what in edits[card]: byfile[f].add(what)
    print(f"  {card}: {len(byfile)} files")
    for f in sorted(byfile): print(f"    {f}: {', '.join(sorted(byfile[f]))}")
if problems:
    print("\nNO OWNER:")
    for f, t in sorted(set(problems)): print("  ", f, "imports deleted module", t)
    sys.exit(1)
print("\nOK: every import of a deleted file or module from a kept file has an owning card")

# ---- (2) references that are not imports: path strings, step names, prose ----
STALE = {
    "an old directory": r"(?<![\w/])(lib/(base|diag|frontend|kernels|sim)\b(?!\.)|src/(analog|elab|ir|prove|zigbuild|cli|vpi)\b|src/codegen/(device|verilog)\b)",
    "lib/contract, lib/osdi_dyn": r"(?<![\w/])lib/(contract|osdi_dyn)\b",
    "src/next, codegen/bench, digital_next": r"src/next\b|codegen/(bench|digital_next)\b|digital_next\b|codegen\.bench\b",
    "vera-next and its steps": r"vera-next|vera_next|conformance-next|vdev-next|vdev_next|test-vera-next|vera-verilog",
    "a diff-* step, tests/differential, build/rewrite*": r"\bdiff-(parse|pp|diag|air\b(?!-)|spice|astgen|sim|elab|lower|codegen|link|kernels|comp|digital-exe|digital-device|rtlil|native)|tests/differential|build/rewrite|\brewrite(_comp)?\.zig|tools/gate\.sh|xfail_classes",
}
tracked = [f for f in subprocess.run(["git", "-C", str(repo), "ls-files"], capture_output=True, text=True, check=True).stdout.split("\n")
           if f and not f.startswith("tests/conformance")]
stale_total = 0
print("\nstale references in files that stay (history excluded: CHANGELOG.md, TODO.md, research/, docs/rewrite/, lib/TODO.md):")
for name, pat in STALE.items():
    rx = re.compile(pat); hits = collections.Counter()
    for f in tracked:
        if f in rows and rows[f][0] == "delete": continue
        if f.endswith((".pdf", ".xfail", ".rulings", ".tsv", ".patch")) or f.startswith(("research/", "docs/rewrite/")) or f in ("TODO.md", "CHANGELOG.md", "lib/TODO.md", "tools/switch_audit.py"): continue
        n = len(rx.findall((repo / f).read_text(errors="replace")))
        if n: hits[f] = n
    stale_total += sum(hits.values())
    print(f"  {name}: {sum(hits.values())} in {len(hits)} files; most: " + ", ".join(f"{f} {n}" for f, n in hits.most_common(6)))
if final and stale_total: sys.exit(1)
```

## Appendix B. The tree at C8 (what F12 audits)

`[later]` = after the release, owned by a finish.md task, absent on purpose. Paths of other
plans' new files (`lib/vpi/`, `src/vpi_host.zig`, `src/codegen/{verilog,vpi,osdi}*`) are theirs
to state; they join the audit's rules when they land.

```
lib/std/
  vams.zig vams/            tokenizer, number_literal, Ast(+Ast/{full,errors,sites}), Parse(+Parse/),
                            AstGen(+AstGen/), Vir(+Vir/), Diag(+Diag/, codes.zon), Preprocessor(+Preprocessor/),
                            spice(+spice/), SysFn, *.vams               no test.zig/tests.zig (C3b)
  kernels.zig kernels/      math, family, ac, storage, ops, limit, filter, table, rng, wide, str, printf, file,
                            fmt, fold, Integer(+Integer/)               installed: share/vera/kernels{.zig,/}
  sim.zig sim/              the runtime of emitted executables and .v devices (bench*, mixed/, Device*)
  contract.zig contract/    from lib/contract (C5); no gm (C6c)         installed: share/vera/contract{.zig,/}
  osdi.zig osdi/            from lib/osdi_dyn (C5)
lib/vpi/                    plan-vpi
src/
  main.zig                  from src/next/main.zig + cli/{args,Options,usage} (C5, Z1)
  lsp.zig                   from src/next/lsp.zig + lsp_diagnostics.zig (C5, Z2)
  Compilation.zig           from src/next/Compilation.zig + Compilation/{frontend,backend,errors,air_passes} (C5, Z3)
  Compilation/{Config,libmap,legacy}.zig
  Zcu.zig  InternPool.zig  dynlib.zig
  Sema.zig Sema/  sema.zig  (module root, kept: Q5)                     no *_test.zig (C3b)
  Air.zig Air/{Legalize,print,Verify,Interval,Float,Float/,Setup,Device,interp,tan}.zig
  codegen.zig
  codegen/zig.zig codegen/zig/        the one device backend (`Backend = enum { zig }`)
  codegen/exe.zig codegen/exe/        from codegen/bench (C5)
  codegen/digital.zig codegen/digital/  from codegen/digital_next (C5)
  codegen/rtlil.zig codegen/rtlil/
  codegen/examples.zig                exported test support
  link.zig link/{File,Queue,Server,Zig,tree,exe,check}.zig             no engine path (C4b), no test.zig (C3b)
  [later] Zcu/PerThread.zig (Z9, dropped unless measured), Type.zig Value.zig (Z7), Air/Liveness.zig (Z6)
build.zig  build/{common,unit,runs,devices,vpi,external,oracles}.zig    no rewrite*.zig (C6)
tests/
  unit.zig unit/            contract, ulp, integer, kernel, exhaustive, oom, vpi_negative, modules,
                            and C3b's 17 namespaces
  suite.zig suite/          no Golden.zig (P5a); spawns `vera` (P6a, P6b)
  oracles/                  from tests/differential (C6): air_ref, kernels_ref (+kernels/), link_jobs,
                            air_passes (+air_passes/, .xfail), codegen (+codegen/), comp (+comp/),
                            comp_check, bench_run, exe_run, rtlil_equiv, vdev_run, kernels_targets,
                            measure, repo_env, native/ (+native.xfail)
  downstream/espice.zig     (P12)
  host/ canary/ bench/ osdi/ rtlil/ (+*.expected.il) beh_verilog/ generators/ vpi_*/
  argv.zig bench_fast.zig codegen_probe.zig fuzz.zig generators.zig runners.zig host.py
  printf_reference.zig rng_reference.{zig,c} repo_options.zig suite_options.zig suite.xfail README.md
tools/                      as today, minus gate.sh and xfail_classes.py, plus switch_audit.py
```
