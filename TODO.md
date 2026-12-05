# TODO: the rest of the VerA rewrite

Written 2026-11-28 when the user stopped the run. It is the hand-off: what is merged, what
sits on which branch, what is left, in what order, and how to run it. The binding plans stay
where they are: `research/finish.md` (done criteria F1-F13, tracks, stages),
`research/reconcile.md` (§2 bundle verdicts, §3/§3b/§3c/§3d tasks, §4 rules, §5 order, §6
decisions), and the per-area plans listed in `research/README.md`. This file orders them and
records the state; where it and a plan disagree on a `Decision:`, the plan wins.

Stopping condition (user): run until every `tests/differential/*.xfail` is empty (F1), unless
a difference is an old-side bug (a ruling with its LRM clause). Then G0 (`research/g0.md`),
the switch C1-C8, and F1-F13. Outward actions are allowed through the repo's rules: `main`
only through a PR whose required checks passed, a release only through `publish`, a contract
change with its CHANGELOG line.

## 1. State on 2026-11-28

### Merged on `refactor` (pushed)

| Commit | What | Measured |
|---|---|---|
| c9e65c05 | DV1 = codegen T40: a declared array is one `[n]` slot | new-side build 2,212 -> 583 s; text 69.6 -> 58.4 MB |
| 0fa12902 | DV2 = M3: indentation capped at 32 levels; diff-codegen certifies no line past 128 spaces (red shown on `nested_ifs_500`, 4,004 spaces) | text 58.4 -> 35.8 MB; build 583 -> 506 s |
| e8b74984, fb6e8d3c, 24b32c12 | P1: `tools/bench/dv0.py` (OSDI eval ns + checksum per device, by-name gate, K2 method), DV-C census (`tools/bench/dv0-census.md`), K3 `tools/perf_tidy.py` vendored with provenance + `tools/bench/perf_tidy.allow` | see `reconcile.md` §3c |
| 964a1fd1 | T12: §5.10 `cross`, `above`, `timer` as operator state | codegen.xfail 461 -> 365 |
| d163e5ac | comp.xfail rebaseline after T12 | 1,579 -> 1,536 |
| 8228a21a, 7ca9d2c9, aa371fb6, 638646a3 | AGENTS.md (15 GB machines), reconcile.md §3c/§3d | — |

Lists on `refactor` now: comp 1,536, codegen 361, lower 345, digital_exe 47,
digital_device 29, sim 11, rtlil 5 (F1 total 2,334); diag_gaps 726 (F3, after the switch).

### Branches pushed but NOT merged (in merge order)

| Branch | Holds | Verified | To merge |
|---|---|---|---|
| `p2-m9` @ 5f2d030c | P2 = M9 (also covers M1/M2): Sema builds each instance's parameter layout once (`src/Sema/eval.zig`, `decl.zig`); `Air.Float.Walk` saves/joins slot state through an undo log (whole-table copy kept as the Debug reference). `--emit-zig` wide 6400: 10.2 s -> 0.12 s, 1,074 -> 39 MiB, bytes identical at 800-6400; `tools/bench/m9.md` | gate half A passed (14 steps); half B (diff-comp, diff-digital-exe, diff-native, diff-digital-device) was stopped | run gate half B, merge |
| `cand2` @ 02a1e780 | refactor + T15/T16 (strings: string slots, `$sformat`/`$swrite`/`$sscanf`, `str$cmp`, `$simparam$str`, strings as numbers) + TF harness (each side in its own directory, written files compared byte for byte; red shown) + TF (§9.5 calls are the W0850 zero answer, the device contract) | on their own branches: diff-codegen 0 failures (codegen.xfail 361 -> 227 here), diff-lower 0 failures; the cand2 gate itself was stopped before finishing half A | full gate; in half B run `diff-comp -Dcomp-rebaseline=true` and accept `zig-out/comp.xfail.new` only if `comm -13` of the sorted path columns (current vs new) prints nothing; commit as `comp.xfail after T15/T16/TF: a -> b` (TF's own run on the old base gave 1,579 -> 1,478, so expect ~1,435) |
| `t15-strings`, `tf-fileio` | the original commits of cand2's work (tf-fileio also has 376d607f, a comp.xfail rebaseline against the OLD 1,579-line list: do not merge that commit) | — | delete once cand2 is merged |
| `o23` @ 7fe3b481 (on cand2) | **WIP, stopped mid-task, unverified**: O3 (dependency masks past 64 unknowns) and O2 (`evalQ`) in progress; touches `src/codegen/zig/{Liveness,stamps,calls,...}.zig`, `tests/differential/codegen/{dyn,sides}.zig`, `tools/bench/dv0*.py`; codegen.xfail 227 -> 225 in the tree | nothing | read the diff, finish per §3 O2/O3 below, red-first, gate |
| `p3-host-literals` @ 225d9b3d | 2c8e306c = the bundle's 91870118 cherry-picked (lib side: six optional host-table declarations, records filled at load); then **WIP, stopped mid-task, unverified**: new `src/codegen/zig/host.zig`, edits to `lib/osdi_dyn/*`, `lib/contract/*`, `build/unit.zig`. The agent was mid "red run" when stopped: **check that no planted bug is left in the WIP diff** (it reported the plant reverted) | nothing | finish per §3 P3 below |
| `dv1-arrays` (remote only) | merged as c9e65c05; the proxy refused the remote delete | — | delete on GitHub |

The `bundle/*` branches on origin are inputs (`reconcile.md` §2), not work.

## 2. How to resume (environment)

- Machine: 4 CPUs, 15 GB RAM. One corpus step peaks near 7.5 GB, so **two corpus steps at
  once is the ceiling**: two implementers, one per lane, sharing the two slots through
  `tools/build-slot.sh` (it holds `~/.cache/vera-heavy.{0,1}.lock`). Any other heavy run (a
  `dv0.py` build, a census) runs under `flock ~/.cache/vera-heavy.1.lock`.
- Cloud sessions here cannot download GitHub tarballs (the proxy allows only the session's
  repo), but `git` over https to public repos works. Before the first `nix develop`, put each
  `flake.lock` github input in the store by git, which gives the same narHash:
  ```bash
  python3 -c "import json;d=json.load(open('flake.lock'))
  for k,v in d['nodes'].items():
    l=v.get('locked',{})
    if l.get('type')=='github': print(l['owner'],l['repo'],l['rev'])" | sort -u |
  while read o r rev; do d=$(mktemp -d); git -C $d init -q && git -C $d fetch -q --depth 1 https://github.com/$o/$r $rev && git -C $d checkout -q FETCH_HEAD && rm -rf $d/.git && nix store add --name source --hash-algo sha256 $d; done
  ```
  (the x86_64-darwin nixpkgs is not needed on Linux). Zig's own fetcher cannot reach GitHub
  either: clone Gompute at the `build.zig.zon` rev and `nix develop -c zig fetch <dir>`; the
  printed hash must equal `build.zig.zon`'s.
- **Sessions without the pinned Zig (2026-12-01).** `ziglang.org` is blocked in the default cloud
  environment, so `nix develop` cannot fetch the 0.18.0-dev nightly. The tree builds unchanged on
  Zig 0.17.1 from PyPI (user: allowed): `pip install ziglang==0.17.1`, a `zig` launcher on PATH
  that sets `ZIG_GLOBAL_CACHE_DIR=~/.cache/zig-0.17.1`, Gompute seeded by `git` + `zig fetch` as
  above. Measured there on `refactor` at 65886b12: `zig build check` exit 0; `diff-codegen
  -Dcodegen-filter=timer_` 38 agree, 0 failures. `tools/build-slot.sh` and `tools/gate.sh` call
  `nix develop -c`: run the same script with that prefix removed (`sed 's/nix develop -c //g'`)
  and name the gate's steps explicitly. The lists were recorded on the nightly, so a FAIL or
  XPASS that appears only on 0.17.1 is a toolchain difference to record, never a line to edit.
  No ngspice or Yosys here: the OSDI decks and diff-rtlil wait for a shell that has them.
  On 0.17.1 at refactor + p2-m9 + cand2 (2026-12-01), two failures are the toolchain's and not
  the tree's: `test`'s assembly probe (`fill_f64` and `meet_plain` report `vector=0`; the
  candidate touches nothing the probe compiles) and `diff-kernels` (`zig build-obj -target
  amdgcn-amdhsa` ends in SEGV for `kernels-amdgcn-family` and `kernels-amdgcn-fast`).
  `link.test.cache_dir` failed once inside a contended `test` (expected a library hit, got a
  miss) and passed alone: unexplained, watch it.
- **The edit loop, measured (2026-12-01, `/home/user/gate/build-research.md` in that session).**
  The cost is the wait for a heavy slot, not the compile: two 2-fixture `diff-codegen` runs
  waited 56 and 25 minutes for 12 s of work, because `tools/build-slot.sh` polls the two locks
  with no queue and treats a filtered run as a corpus step (its peak is the 0.55 GB harness
  compile). So: (1) a call with `-D<x>-filter=` takes a small lock of its own, never a heavy
  slot, and heavy waiters queue first come first served; (2) the inner loop is `zig build
  check-<module> test-<module> --watch -fincremental --cache-dir .zig-cache-watch --summary
  all > w.log 2>&1` in the background, waiting for a new `Build Summary` line after each edit
  (0.23-0.48 s against 6-11 s plain; it works on 0.17.1; the plain build is the result that
  counts); (3) `test-<module>` alone, never `check-<module>` first (6.0 s against 11.4 s);
  (4) a full `diff-codegen` on a cold library cache is 62 min (182 misses, 3303 s of old-side
  device builds), and a `src/codegen/zig` edit leaves the old side's entries valid, so the
  second gate in a container is the cheap one. Debug harness and test binaries already use the
  self-hosted backend (5.3-6.2 s against 26.5 s with `-fllvm`); `-j4` buys nothing on a
  filtered run. Open, as build tasks with their oracle: **B1** every `diff-*` run step says
  `has_side_effects` (`build/rewrite.zig:111`, `build/rewrite_comp.zig:65`), so the 11 steps a
  codegen edit cannot reach rerun for 570 s per gate: declare the fixture tree, the lists and
  the zig executable as inputs as `test_all` does (oracle: a second run prints `cached`,
  touching a fixture or a list reruns it); **B2** `tools/build-slot.sh` gets (1) above, and
  holds the slot only while the corpus runs, not while the harness compiles (9-11 s a run).
- After cloning: `git submodule update --init tests/conformance`. Each worktree symlinks
  `tests/conformance` and `.zig-cache` to the main checkout's (do not commit the
  `tests/conformance` typechange).
- Background commands are killed at 2 h. The full gate takes longer, so run it in two halves:
  ```bash
  VERA_GATE_STEPS="diff-parse diff-pp diff-diag diff-air diff-spice diff-astgen diff-air-passes diff-sim diff-elab diff-lower diff-codegen diff-link diff-kernels" tools/gate.sh <wt> <logdir>-A
  ```
  ```bash
  VERA_GATE_STEPS="diff-comp diff-digital-exe diff-digital-device" tools/gate.sh <wt> <logdir>-B
  ```
  Half A ~1.5 h, half B ~1 h on a warm cache. `diff-rtlil` needs `nix develop .#external`.
  `diff-native` is an alias of `diff-digital-exe`, whose one pass grades both lists.
- Every codegen merge moves comp.xfail: a fixture codegen stopped refusing either agrees
  (XPASS: its line must go) or first differs later (its reason changes). So half B runs
  `diff-comp -Dcomp-rebaseline=true` and the lead accepts the new list only when it adds no
  path. A FAIL on an unlisted path is a real regression and blocks the merge.

## 3. The work left, in order

### 3.0b Hand-off, 2026-12-04 evening (START HERE; supersedes §3.0a's state)

**Plans (read these, not the old ones):** `research/plan/rest.md` (F1 → release, 444/444
lines carded, §3.6a NX1-NX8 for `test -Dnext`), `research/plan/codegen-perf.md` (CP1-CP9:
the new device is 1.3-2x slower than the old on PSP103/EKV today; F9 fails until they land).

**Integration lane:** worktree `.claude/worktrees/lane-b`, branch `lane-b`, tip `bf6b2d76`
(pushed). Everything below "folded" is in it. NOT yet merged into `claude/keen-brown-3l93e8`.
- Last full gate (24 steps, scratchpad `gate.sh <wt>` default list incl. `diff-rtlil` and
  `test-external`) on `d719e131`: 22/24 green; the two reds are fixed since (`8def9b70`
  render clause re-cites, `d4438b8e` digital-device host path). A full gate on `bf6b2d76`
  was running at hand-off: read `lane-b/zig-out/gate/status`.
- To finish: gate green → `cp zig-out/comp.xfail.new tests/differential/comp.xfail` only if
  `comm -13` of the path columns is empty → commit → merge `lane-b` into
  `claude/keen-brown-3l93e8` → push (`GIT_CONFIG_GLOBAL=/dev/null git -c
  credential.helper='!gh auth git-credential' push https://github.com/Scouren/VerA.git <branch>`).
- `test` green on `5f30bce4`; `test -Dnext` 3 red: tphist_host (NX4, fixed in d4031551, not
  folded), q_only_latch (NX5, in progress), refused.py --next (4 rows wait on P11).

**Lists on lane-b:** rtlil 0, render 0, codegen 0, comp 340, lower ~55.

**Not yet folded (fold with `scratchpad/fold.sh <lane-b> <hash>`, then check, then gate):**
`impl-say-int` d4031551 (NX4; also has NX3/NX2/W0852/NX1 folded), `impl-mixed` 9d3c76f1
(the two E0512 shapes: all 6 external models old accepts now build), `impl-perf-b` b0a8181c
(CP2). WIP commits (`WIP …`) are checkpoints, not folds.

**Agents and their next cards** (worktree `.claude/worktrees/<name>`, brief scratchpad `IMPL.md`):
| Agent | Done today | Next |
|---|---|---|
| impl-lower-codes (lane A) | C14, C13b, C18 | C19 (WIP), MX2, C12, C8, C20 (+ rest.md C12b/C9b) |
| impl-p13 (lane B) | P13b/c, RSS fix 880cd544, interp c6b3b7eb, FC1+FC2 | ZL (WIP 1b5592bf), TX1 (WIP 391f8236), TX2 |
| impl-say-int (lane C) | WN1, CG2, CG1 a-d, NX3, NX2, NX1, status %d, NX4 | NX5 (field_use, decided: build it), then CG1 e/f |
| impl-switch (lane D) | SW0, P1, P14+NX7, NX6, NX8, RR1, clause check, P2+P3, d4438b8e | P12b, then rest.md lane D |
| impl-mixed | MX1-d, folded-param refusal, BSIM-CMG E0514, stamp crash, instance_params, E0512 shapes | MX1 rows a, b (+ evidence for row e) |
| impl-perf-a | — | CP1 (WIP) → CP3a (merge CP2 b0a8181c first) → CP3b → CP4 → CP6 → CP7 |
| impl-perf-b | CP2 b0a8181c | CP5 (WIP) → CP8 → CP9 (if it can land pre-switch) |
| impl-gate-cache | GC1 36a3a29d, GC2 87c528b1 (not folded) | (b): root the libraries' math module at kernels/math.zig only; unconfirmed |
| impl-fast-test | done, folded (test 145 s → 44 s, tools/quick.sh) | — |

**Lead queue (mine):**
1. Rulings batch, each checked against its fixture's `//! lrm`/`//! inherited` (the clause
   check enforces it): clog2_nested_contexts W0653 (old warns on a constant divisor);
   drive_strength_unsupported (unforced unknown's start value); noise_generator_without_branch
   (new keeps a ground net's row, §3.6.4); reject_vera_timepoint_reads_iterate (after L1);
   ac_stim_quadrature (L4, one `--run` diff first); impl-lower-codes' two lower rulings
   (named_block_local_by_hierarchical_name, generate_block_name_found_in_a_parent_module).
2. L1: unfiltered `diff-float -Dfloat-rebaseline=true` (needs c6b3b7eb, folded), accept certs.
3. L5: four PRs to `main` (DB1 patch, eea0677d, d557c6c8, 5088990a + an issue).
4. Early `conformance-next` (2,771 external rows and 965 decks never run on the new driver).
5. Zig fork (`github:OmarSiwy/Temp_Zig_Fork/parallel-sema-0.18-d924f83bf`, CI green, no
   prebuilt yet): build it in a free heavy slot (`flock ~/.cache/vera-heavy.0.lock nix build`,
   ~30 min, 8 GB), then measure on a branch: PSP103/EKV/1,024-instance device builds with
   pinned vs `-fllvm-parts=8` vs `+ -fllvm-split=thin` (build s, RSS, iterate ns, and bytes
   identical across runs: the fork had one unreproduced threaded symbol-name flake).

**Rules learned today:** agents drift off order (say "do X now, nothing first"); they idle
on builds (watch their logs yourself); never rewrite a reported commit; `pgrep -f` matches
its own command line; fold only when no gate runs in that worktree; heavy-slot locks are
`~/.cache/vera-heavy.{0,1}.lock` (build-slot.sh), other sessions use them to share memory.

### 3.0a Hand-off, 2026-12-03 (historical; superseded by §3.0b)

**Current trunk:** `claude/keen-brown-3l93e8` (will become `main` after switchover C1–C8; old `main` is kept untouched for now).
**Saved WIP branch:** `l11b-timer-tol` @ `46f128a3` (unverified 11-file implementation of L11b / Issue #136 timer deadline tolerance — do NOT merge before verifying!).
**All other obsolete rewrite/bundle branches have been deleted locally and on `origin`.**

#### What landed & passed on pinned Zig `0.18.0-dev.349+d924f83bf` (2026-12-02..03)
1. **cand5 gated & fixed (`38f7d580`)**: merged all 37 `cand5` commits (`flaky-link`, L1 O3+O2, DB1 a+b, L2 T18, L3 T10, L4 R12, L5 T17, L6 T13, P4/P5/P6) + fixed K6 `[N]bool` `layTerm` panic (`state.zig`) + replaced `.none` operands in `Sema/filter.zig` with `has_ramp` flag so `Air.Verify` passes. Full gate passed on Zig 0.18 (including `test` asm probe, `diff-kernels` amdgcn, `test-vdev`, `test-vdev-next`). `comp.xfail` 1,430 → 1,412.
2. **cand6 merged & gated (all steps passed EXCEPT 1 harness bug in `diff-digital-device`, see Step 1 below)**:
   - `halfb-verify` (`bc25e3a3`, plus fixes `7bcd34ee`, `eeedb866`, `40df3d37`): `diff-native` folded into `diff-digital-exe`, old-side & device tiebreaker memos (`vera-comp-memo`, dirty-subtree `conformancePin`, concurrent `evict` fix, 64 KiB buffered `Memo.put`, zero-copy `encodeText`/`decodeText`).
   - **L7 (`T20` user systf, `58620c70`)**: new `src/codegen/zig/systf.zig`, `$systf$out` task outputs, `dyn.zig` `stubOut`. **10/10** cleared (`codegen.xfail` 78 → 68).
   - **L8 (`T14` random family, `4d5406ec`)**: new `src/codegen/zig/random.zig` (all 3 §9.13 seed kinds, rollback-tested). **25/25** cleared (`codegen.xfail` 68 → 43).
   - **L10 (`l10-noise-build`, `77d4495b`)**: noise-table card/array knots (`noiseTablePoints` + `derive`), `noiseCore` stack `table_probe` copy (`table_status`), phase-aware `Liveness.Phase`, `untaintedResistAssigns`. **16** cleared (11 target + 5 bonus 1-ulp noise/AC; `codegen.xfail` 43 → 27).
   - **L9 + T19 (`l9-paths-wn`, `edf3e63e`)**: new `src/codegen/zig/paths.zig` (§5.6.1.2 path latch, 2 lines) + 5 wrong-number/fold fixes (`$clog2` + `Model` host fields before `derive`, per-dim runtime array bounds, `$simparam$str("path")` with generate-block scopes [**covers SW2**], untyped 64-bit `localparam` width [**covers SW1**], `$simparam("timeUnit"/"timePrecision")`). **7/7** cleared (`codegen.xfail` 27 → 20; also cleared 1 bonus `lower.xfail` XPASS `integer_parameter_precision_conditional.va`: **343 → 342**).
   - **L9b (`l9b-collapse-init`, `d6b8ac0a`)**: `Node.flow_only` signal-flow ports (3), new `src/codegen/zig/collapse.zig` §5.6.5 collapsible switches (3), `dyn.zig` `sim.analog_initial` card-rerun/abort protocol (3), block-local scalar var initializers `white_noise_declaration_initializer.va` (1). **10/10** cleared (`codegen.xfail` 20 → **10**).
   - **Gate results on `cand6`**:
     - `test` (826/826): **PASS (exit 0)**
     - `diff-parse`, `diff-pp`, `diff-diag`, `diff-air`, `diff-spice`, `diff-astgen`, `diff-air-passes`, `diff-sim`, `diff-elab`, `diff-link`, `diff-kernels`: **ALL 11 PASS (exit 0)**
     - `diff-lower`: **PASS (exit 0)** — 2,629 compared, 2,287 agree, **342** in `lower.xfail`, 0 failures
     - `diff-codegen`: **PASS (exit 0)** — 1,730 built, 1,720,699 evals bit-for-bit, 1,720 agree, **10** in `codegen.xfail`, 0 failures (device text 96.6 MB old → 29.6 MB new; median 43.2 KB → 6.9 KB; build 1,549 s → 371 s)
     - `diff-digital-exe` (+ `native`): **PASS (exit 0)** — `digital_exe` 47 xfail / 0 failures; `native` 1,268/1,268 agree / 0 xfail / 0 failures
     - `diff-comp -Dcomp-rebaseline=true`: **PASS (exit 0)** — 0 new paths, 18 clean XPASSes, `comp.xfail` **1,412 → 1,394** (committed!)
     - `diff-digital-device`: **1 harness bug remaining** (see Step 1 below)

#### Current `.xfail` scoreboard (F1 target: 0 across all 18 lists)
11 of 18 lists are **0** (`parse`, `preprocess`, `astgen`, `diag`, `air`, `air_passes`, `elab`, `spice`, `kernels`, `link`, `native`).
| List | Remaining | Notes |
|---|---:|---|
| `codegen.xfail` | **10** | 3 noise 1-ulp + 2 Q2 `abs` + 5 settled rulings (Step 2 takes this to **0**) |
| `lower.xfail` | **342** | 276 `codes`, 60 `tables row N`, 5 `values`, 2 `Air.Verify` (Step 5) |
| `comp.xfail` | **1,394** | 488 `rw-lower`, 398 `rw-zero`, 114 `not built` (VPI), ~100 `rw-codegen`, etc. |
| `digital_exe.xfail` | **47** | Step 8 (L15) |
| `digital_device.xfail` | **29** | Step 1 fixes harness, Step 8 (L15) clears list |
| `sim.xfail` | **11** | Step 8 (L15) |
| `rtlil.xfail` | **5** | Needs `nix develop .#external` (Yosys) |
| **Total (F1)** | **1,838** | Down from 2,770 (`finish.md`) / 2,135 (`2026-12-02`) |

#### Mandatory Rules & Environment Recipes (read before running anything!)
- **Mandatory Zig skill:** For EVERY Zig implementation task, ALWAYS read `~/Documents/Notes/OmarSiwy.github.io/Resources/skills/zig-performance-fundamentals/SKILL.md` first (data layout first, `@sizeOf` assertions on hot structs, narrow `u32` handles, paired single-condition `std.debug.assert`, bounded loops, buffered writers, `zig fmt --check`).
- **Toolchain:** This machine has Nix + pinned Zig `0.18.0-dev.349+d924f83bf`. Always run builds through `tools/build-slot.sh <worktree> <step> [args]` (it wraps `nix develop -c zig build`). Light steps (`check`, `test-<module>`) run immediately; filtered steps (`-D<x>-filter=...`) take a small lock; full corpus steps take one of two heavy slots.
- **Creating a worktree cleanly:**
  ```bash
  git worktree add -b <branch> .claude/worktrees/<branch> claude/keen-brown-3l93e8
  rm -rf .claude/worktrees/<branch>/tests/conformance
  ln -s "$(pwd)/tests/conformance" .claude/worktrees/<branch>/tests/conformance
  ln -s "$(pwd)/.zig-cache" .claude/worktrees/<branch>/.zig-cache
  ```
  **CRITICAL GOTCHA:** **NEVER run `git add -u` or `git add -A` inside a worktree!** That stages the `tests/conformance` symlink as mode `120000` (overwriting the `160000` submodule gitlink), which `tools/build-slot.sh` rejects. Always stage explicit paths (`git add src/... tests/differential/...`). If `error: NotDir` hits `.zig-cache`, run `mkdir -p .zig-cache` in the main checkout.
- **Git fetch/push without SSH passphrase prompt:** Global gitconfig rewrites `https://github.com/` to `git@github.com:`. Use:
  ```bash
  GIT_CONFIG_GLOBAL=/dev/null git -c credential.helper='!gh auth git-credential' push https://github.com/Scouren/VerA.git claude/keen-brown-3l93e8
  ```
- **Accepting `comp.xfail.new`:** `comp.xfail` is SPACE-separated (`<path> <reason>`), NOT tab-separated! Always check for new paths with `awk '{print $1}'` (never `cut -f1`):
  ```bash
  comm -13 <(grep -v '^#' tests/differential/comp.xfail | grep -v '^$' | awk '{print $1}' | sort -u) <(grep -v '^#' zig-out/comp.xfail.new | grep -v '^$' | awk '{print $1}' | sort -u)
  ```
  Accept `zig-out/comp.xfail.new` ONLY when that command prints NOTHING.

#### Exact Pick-Up Order (do in this exact sequence)

1. **Step 1 (FIRST, ~5–10 min): Fix the 1 remaining harness bug in `diff-digital-device` (`tests/differential/comp/device.zig:keyOf`)**
   - **What fails:** `tools/build-slot.sh . diff-digital-device` fails with `error.StreamTooLong` (or `RssBudget: 674 MiB > 640 MiB`).
   - **Exact root cause:** `device.zig:69` reads `work/dev.zig` with `.limited(1 << 30)`, then `device.zig:147` calls `judge.written(arena, io, work)`, which walks `work` and re-reads `work/dev.zig` a SECOND time with `.limited(1 << 26)` (64 MiB) — throwing `StreamTooLong` when `dev.zig > 64 MiB` and holding two copies of `dev.zig` in RAM!
   - **Exact fix:**
     1. In `tests/differential/comp/device.zig:keyOf`, skip `"dev.zig"` when hashing files written by `--run` (either pass a `skip_name` or write a small helper in `device.zig` that skips `std.mem.eql(u8, e.path, "dev.zig")` since `dev` is already hashed on line 146!).
     2. Scope `dev` and `keyOf`'s temporary allocations to a dedicated sub-arena (or free `dev` before calling `host()`) so peak RSS stays well below `640 MiB`.
     3. Verify: `tools/build-slot.sh <wt> diff-digital-device` exits `0` (29 xfail, 0 failures, RSS < 640 MiB; ~2.5 min on warm memo), plus `tools/build-slot.sh <wt> check`. Commit & merge to `claude/keen-brown-3l93e8`.

2. **Step 2 (~20–30 min): Drive `codegen.xfail` from 10 → 0!**
   The ONLY 10 lines left in `tests/differential/codegen.xfail`:
   - **(2a) 3 noise-PSD 1-ulp cancellation lines** (`src/codegen/zig/noise.zig` / `Function.zig`):
     - `netlist/noise/va_noise.assets/coeff_res.va`
     - `verilog-a/ch04_expressions/noise_coefficient_through_a_conditional.va`
     - `verilog-a/ch04_expressions/noise_kinds_in_ternary.va`
     - *Cause:* Same `<+` expression adds a deterministic term and a scaled/ternary noise term (`D + coeff * white_noise(...)`), so `(D + coeff) - D` loses 1 ulp in `noiseCore`. In `noiseCore`, drop/zero untainted additive operands of `.fadd`/`.fsub` feeding a pure-accum resist slot (inspect old `src/codegen/device/codegen/noise.zig` as oracle).
   - **(2b) 2 Q2 `abs(-0.0)` lines** (`research/codegen.md` §10 Q2):
     - `verilog-a/ch04_expressions/abs.va` (`point 0: display record value 9: old 0e0, new -0e0`)
     - `verilog-a/exhaustive/rounding_selection.va` (`point 0: display record value 29: old 0e0, new -0e0`)
     - *Check first:* Read `tests/differential/lower/values.zig` (which marks `abs.va` and `rounding_selection.va` as `OLD-BUG`) AND `research/codegen.md` §10 Q2 before editing `lib/std/kernels/fold.zig` or `family.zig` so `diff-lower` stays green!
   - **(2c) 5 already-decided rulings** (`tests/differential/codegen.rulings` + `tests/differential/codegen.zig` using `settle.Rulings`, declared in `build/rewrite.zig`):
     - `verilog-a/ch04_expressions/hypot_fmod_extreme_magnitude.va` (`research/codegen.md` §10 Q3a: C `fmod`, Table 4-14)
     - `verilog-a/ch04_expressions/cosh.va` and `verilog-a/exhaustive/hyperbolic.va` (`research/codegen.md` §10 Q3b: correctly rounded Gompute `cosh` vs `std.math.cosh`)
     - `verilog-a/ch06_hierarchy/generate_if_instantiates_one_arm.va` and `verilog-a/ch06_hierarchy/if_generate_values_drive_paramset_selection.va` (`elab.rulings` + `lower.rulings`: VAMS-2023 §6.6.2/§6.9.2)
     - *Oracle:* Ensure a mismatching reason or unexpected pass on a ruled fixture still FAILS (plant a wrong reason -> red, revert -> green).
   - *Verify:* `diff-codegen` exits `0` with **`0 in codegen.xfail, 0 failures`**!

3. **Step 3 (~20–30 min): Verify, rebase & land `l11b-timer-tol` (`46f128a3`, Issue #136 timer deadline tolerance)**
   - Branch `l11b-timer-tol` ALREADY contains a 482-line WIP commit across 11 files (`lib/kernels/timer_kernels.zig`, `lib/osdi_dyn/eval.zig`, `lib/std/kernels/ops.zig`, old & new timer codegen, `tests/unit/kernel_tests.zig`, `tests/differential/kernels*`).
   - Rebase onto `claude/keen-brown-3l93e8`, audit against `zig-performance-fundamentals`, run red-first proofs for BOTH oracles in §3.2 L11b (OSDI `nextAfter(bp, -inf)` bound + ulp-jitter step-sequence generator), then run `test-std_kernels`, `test-codegen`, `diff-codegen -Dcodegen-filter='timer_'`, `diff-kernels`, and full gate.

   - **Done 2026-12-03** (Steps 2 and 3, `cand7`): `codegen.xfail` 0; #136's tolerance is `contract.timeTol(t, dt)`. Found on the way:
   - **L11c (in progress, `l11c-timer-rearm`, wrong numbers)**: the new `updateState` schedules a timer from the controls read before its event body; the old side re-reads them after it (`finishTimers`). Hidden because `diff-codegen` never ran a device with every parameter at its default: 18 `timer_body_*` and `va_tick.va` differ there.
   - **`fold.math.sinh`**: old and new differ by 1 ulp on 4 of 100,000 draws `diff-kernels` does not make today; rule it or fix it with the draws that show it.
   - The ngspice deck of #136 has not been run (`nix develop .#external`, with L17).

4. **Step 4: Finish L11 remaining oracle holes (`T12b`, `T16b`)**
   - `SW1` and `SW2` are ALREADY DONE (`l9-paths-wn`). Remaining: `T12b` (`dt = 0` point and `stateCtl(.query)` comparison in `tests/differential/codegen/dyn.zig`) and `T16b` (format generator: flags × width × conversion, zero-fill).

5. **Step 5+: Remaining F1 lists in order (see §3.2 below & `research/lower.md`, `research/airpasses.md`, `research/vpi.md`):**
   - **L12 (`lower.xfail` 342 lines):** Start with wrong numbers (`5 values`, `2 Air.Verify`, `60 tables row N`), then top `codes` clusters (`276 codes`) per `research/lower.md` §3 Phase 1 → Phase 2.
   - **L13 (`comp.xfail` `rw-zero` 398 + `rw-lower` text/locations):** Diagnostic culprit labels, messages, notes (`research/airpasses.md`, `research/zero.md`).
   - **L14 (VPI V0–V10):** 114 `not built` fixtures (`research/vpi.md`).
   - **L15 (Digital):** `digital_exe.xfail` (47), `digital_device.xfail` (29), `sim.xfail` (11), `rtlil.xfail` (5, in `nix develop .#external`).
   - **L15b (ESPice session, 2026-12-03)**: a `.v` device of 2,000 one-flip-flop processes overflows the stack in `initState`: `State` holds two `[cap]u8` snapshot buffers and is returned by value (`lib/sim/rt/device.zig`, same shape in `lib/std/sim/Device.zig`). Reproducer: ESPice `dev/digital-bridge/v4_dff_procs.{sp,v}`. `State` must stay a plain value for hosts.
   - **L16 (`TD1`)**: `--display=emit` on new driver.
   - **L17 (`O1`)**: `vera-next --emit-osdi` over `lib/osdi_dyn` + 30/30 ngspice decks (`nix develop .#external`).
   - **L18**: Any remaining tail to 0 → **G0** (`research/g0.md`, conformance 6,818/6,818 + `measure` F5–F11) → **C1–C8** (delete old pipeline, Zig layout audit F12) → **F3** (`diag_gaps.xfail` 726) → **F13** (ESPice port) → release via `publish`.
   - **Standalone `main` PRs still to open:** DB1 old-side patch (`research/patches/vera-digital-bridge.patch`), L5 `zZiEval` derivative bug fix (`eea0677d`), and L11b `#136` once verified.

---

### 3.0 Hand-off, 2026-12-02 (historical; superseded by §3.0a above)

**Merged and pushed on `claude/keen-brown-3l93e8`** (each gated on Zig 0.17.1; the only failures
were the toolchain's: the `fill_f64`/`meet_plain` asm probe and the `amdgcn` SEGV in diff-kernels):
p2-m9 (M9) + cand2 (T15/T16 strings, TF file I/O), P3 host literal tables, B1 (nine `diff-*` steps
cached on declared inputs; diff-lower keeps `has_side_effects` for its undeclared fallback read),
B2 (`tools/build-slot.sh`: light / filtered / heavy classes, heavy waiters queue). comp.xfail
1536 -> 1471.

**Pushed, NOT gated: `claude/keen-brown-3l93e8-cand5`** (merge it after one full gate; its last gate
was stopped). Contents, each with its own red-first evidence from its implementer:
- flaky-link: `link.test.cache_dir` flake fixed in `src/link/File.zig` (Zig 0.17.1's cache distrusts a
  root written in the same mtime tick; roots now hashed into the key, `vera-link-2`).
- L1 O3+O2: Liveness masks past 64 unknowns (`Mask = struct { words }`), `evalQ` from one core
  evaluation (`checkFused` in dyn.zig). codegen.xfail -2.
- DB1 a+b: the digital bridge on both pipelines (`git am` of the patch + `lib/std/sim/Device.zig`);
  beyond the patch: a printing tick is visible, no look-ahead for file/dump designs, the look-ahead
  writes no stderr (`v_tell.v`, `v_stop.v`, `test-vdev-next`). diff-digital-device unchanged (29).
- L2 T18 contributions (switch rows, flow on a potential branch, indirect): codegen.xfail -48.
- L3 T10 small arms (`analog$initial`, `$port_connected`, plusargs, `$limit` phase A, B2 unused
  params); dyn.zig now varies the port mask and plusargs. `$value$plusargs` leaves the destination
  alone on no match (§17.10.2, Sema). -54 lines, 16 reasons moved.
- L4 R12 phase B: the `$limit` host hook (`limit`, masks, seed) from Sema's facts
  (`src/Sema/limit.zig`, `src/codegen/zig/limit.zig`); dyn.zig settles limiters before the FD check
  (`settle`, at most 256 iterates; an unsettled point fails by name). 7 old-side "FD" fixtures were the
  check's error, not the old side's.
- L6 T13: `idt` with assert (hold slot `off`; dyn.zig releases at points 4-6 of 8), absdelay
  `vera_interp` quadratic (call attributes reach Sema: `Vir.callAttrs`); the quad flag is the last
  operand (Air.Verify rejects `.none`). codegen -9, lower.xfail -2.
- L5 T17 laplace/zi filters (`src/codegen/zig/ops/filter.zig`), -29; dyn.zig compares
  parameter-array defaults every 8th point (NaN == NaN had hidden broken conjugate pairs); **old-side
  bug fixed in both kernels**: `zZiEval` replays carried no derivative when one step spans k > 1
  samples (also belongs on `main` as its own PR, with a CHANGELOG line).
- P5/P6: DV3 emit less (device text 31.3 -> 14.8 MB over the corpus; `sequential_ifs_10000` 12.5 ->
  3.7 MB), K6 `@sizeOf` assertions on `Model`/`Instance`, the harness `set()` quadratic in field count
  (`generate_loop_4097_instances`: sema 51.6 -> 7.4 s). DV8/DV8b dropped (nothing to save: `device.run`
  is already in one object). P4: K4 `noalias` (no effect on the bench models: byte-identical .osdi),
  K5 select off the chain in `.optimized` units (no corpus fixture has the pattern; its two fixtures
  are in `/home/user/gate/fixtures/k5/` of that container, lost with it: recreate from the commit's
  test in `src/codegen/test.zig`).
- comp.xfail 1471 -> 1430 at the state before L6's fix, P4-P6 and L5 were merged: the next gate's
  `diff-comp -Dcomp-rebaseline=true` moves it again (accept only with no new path).

**Pushed, unfinished: `claude/keen-brown-3l93e8-halfb`** (gate cost, from measurements in this
session: the second half is ~2 h because nothing is cached; new side 3.3-4.5 s per fixture, old side
1.2-1.9 s). Commits: diff-native folded into diff-digital-exe (alias kept), the device tiebreaker memo,
the old-side memo. Stopped mid-way: none of the three is verified. Oracle to finish it: on ~40 mixed
fixtures, every `<x>.xfail.new` and summary line byte-identical with the memos off, then on twice;
plants (a key missing an input still hits; an I/O-error result is never served). Not started: a
prebuilt new-side runtime (~1,200-1,600 s per gate, a product change).

**Open decisions and findings**
- DV7 (P4 packing) blocked: bit-for-bit packing needs a contract trait (e.g. `S.Pack(W)`), a device ABI
  change, plus an Air isomorphism pass (inst62's cells differ in masks and lane order). User's call.
- 18 `timer_body_*` fixtures disagree at point 18 when every parameter takes its default (old
  1.8000000000000004e-5, new 1.8002e-5): hidden by the random draws today; belongs with L11b (#136).
- `zi_np_parameter_roots_dc_gain` still agreed with the 3b plant in: unexplained.
- New side emits no W0853/W0854/E0527 for declined `$limit` sites; `limit_sim_reads` not emitted.
- Three `analog initial` fixtures: the old side reruns it per card, the new side once (L9/L10).
- `codegen.xfail` lines still open after cand5: `static_switch_*`/`table_snapshot_collapse` (the old
  side's collapse split), `binding_detection`/`optional_port_environment` (say-body liveness),
  `table_status` (noise body writes `inst` through a const pointer), `status_ops` (noise PSD 1 ulp),
  `sampnhold` (user function call), `va_limit_state` (§5.6.1.2 path latch, T19).
- Container facts: the disk allows ~69 GB; `tools/cache-budget.sh`'s 80 GiB default never rotates
  there (use `VERA_BUDGET_ZIG_CACHE=30G`), and a rotation leaves the worktrees' `.zig-cache` link
  dangling (`mkdir -p` its target before a build); `.gitignore` should cover `.zig-cache.evicted.*`.
- Next lists task after cand5: L7 (T20 user systf, 9), then L8-L18 as in §3.2.


Two lanes at once (reconcile.md §5), one implementer each (Opus, medium effort, `zig` plus
the one domain skill the task names), each in a temporary worktree, gated, merged into
`refactor`, branch deleted. Each brief is one task row: goal and exit lines, the files it
may edit, the old-side files that are the oracle (read-only), the oracle named first and a
planted bug shown red, the narrow commands (`test-<module>`, `diff-<x> -D<x>-filter=`), the
slot rule, the commit trailer, no push or merge.

### 3.1 Merge queue (lead, first)
1. `p2-m9`: gate half B, merge.
2. `cand2`: full gate with the comp rebaseline, merge; delete `t15-strings`, `tf-fileio`.
3. `o23` and `p3-host-literals`: finish (below), gate, merge.

### 3.2 Lists lane (codegen first, by lines per task; counts are cand2's codegen.xfail)

| # | Task | Lines (codegen) | Oracle / note |
|---|---|---|---|
| L1 | **O3** masks past 64 unknowns (a regression, never a ruling) + **O2** `evalQ` = one core evaluation (WIP on `o23`) | 2 + inst >= 63 models; unblocks osdi_dyn | diff-codegen; ladder70 red with a mask that drops word 2; `dv0.py` checksums unchanged with `tools/bench/dv0_zig.py`'s evalQ patch removed; stale-q plant red |
| L2 | **T18** flow contribution to a potential source's branch (27), potential contribution under a condition / switch branch (17), §5.6.7 indirect contribution (8) | 52 | `research/codegen.md` R-section for T18; FD Jacobian (T0b); unblocks VPI G8/G9 |
| L3 | **T10** small arms: `analog$initial` (22), `$port_connected` (8, needs T3 for children), `$test$plusargs`/`$value$plusargs` (5), `$limit` with >1 argument; B2 unused-parameter line (`the new device does not build: unused function parameter/local` 13) | ~48 | `codegen.md` "R2, R6-root, R9, R12-A, B2 small arms (T10)" |
| L4 | **R12** `$limit` string form, the host's `limit` hook | 26 | `codegen.md` R12 phase B |
| L5 | **T17** filters `laplace_nd/zp/np`, `zi_nd/zp/np` (`ops/filter.zig`) | 28 | `codegen.md` R4; after T13 |
| L6 | **T13** `idt$hold` and absdelay leftovers | 7 | `codegen.md` R7/R3 |
| L7 | **T20** user systf calls (`a call of a user function (callee 4294967295)`) | 9 | unblocks VPI G8/G9 |
| L8 | random family: `$random`, `$arandom`, `$rdist_*`, `$dist_normal` | ~14 | rollback oracle (seed committed, T14) |
| L9 | the 21 "point N" wrong numbers (silent wrong numbers: first by the method's rule) | 21 | each: name the oracle, find the class, add the generator that catches it |
| L10 | tail: noise tables with parameter-array knots (3), path latch T19 (2), display-site count (2), `amount`'s default does not fold (1) | ~8 | per plan |
| L11 | **oracle holes** (`reconcile.md` §3d): T12b (`dt = 0` point and `stateCtl(.query)` comparison in `dyn.zig`), T16b (format generator: flags x width x conversion, zero-fill), SW1 (`intSize` of an unranged `localparam` = its value's width, IEEE 1364 §12.2), SW2 (`$simparam$str("path")` in a generate block) | moves lines | each lands with its oracle; expect T12b to move other operators' lines |
| L11b | **#136** (old side too): the OSDI step bound collapses to a rounding residue just short of a timer deadline (`lib/osdi_dyn/eval.zig` `boundStep`, shared by both pipelines), and `zTimerDue` (`lib/kernels/timer_kernels.zig`, `lib/std/kernels/ops.zig`) is `t >= pending` with no tolerance, so the event is not due on the point that landed short. One tolerance in three places: due (`zTimerDue`), the next deadline after a fire (`zNextTimer` at accept, `pendingBreakpoint`: no second fire of the same deadline), and the bound (a deadline within the tolerance is due now, never a step). The tolerance is the call's `time_tol` (§5.10.3.3) when given; the default is the task's first, written decision (the issue: tie it to the step, not to absolute time) | F2 (O1's decks), `main` | before L17. Red first, no PDK needed: `Eval(fixture.Ev)` at `sim.t = nextAfter(bp, -inf)` asserts the bound is never a residue; a generator over random step sequences that land within k ulps either side of each deadline asserts every deadline fires exactly once and on the first point within the tolerance (the count equals the ideal grid's). Both kernels change together (diff-codegen compares them); the old-side half also goes to `main` as its own PR citing #136, with its CHANGELOG line |
| L12 | lowering (`research/lower.md`, 345 lines): tables row N (104 lines / 60 fixtures), a net or branch read as a value (66/33), "not lowered by Sema yet" (selects, port access, task enable, hierarchical names: ~66), four-state/wide literals (18), E-code gaps (E0926, E0528, E0501, E0706 ...) | 345 + ~750 comp | `lower.md` task order; wrong numbers first |
| L13 | text and locations (`zero.md`): location without a code (zero 214 + lower 112), W0650 label/extra/message (~120), notes (54), message text | ~500 comp | `airpasses.md` J0-J3/T23 (W0650 label is one fix for ~260 lines), `diagcodes.md` |
| L14 | VPI (`research/vpi.md` V0-V10): the 114 "backend vpi / not built" | 114 + F2's VPI fixtures | after T18, T20, T11, T22 |
| L15 | digital (`dlower.md`, `vbackends.md`, `libmap.md`): dlower T3/T4/T6b, digital_exe 47, digital_device 29, sim 11, rtlil 5 | ~92 | Yosys tiebreaker for rtlil (`nix develop .#external`) |
| L16 | **TD1** `--display=emit` devices: the new driver has no `--display`; the old emit mode prints §9.4 text and does real §9.5 I/O (`plan/args.zig:27`, `call_gate.zig:52-57,104,143,189`, `cg_file_io.zig`) | switch prerequisite | harness `sides.old` at `.emit` for §9.4/§9.5 fixtures, stdout + written files compared (TF's harness does the files), `dyn.zig` drives `displayPass` as the old runner |
| L17 | **O1** `vera-next --emit-osdi` (exits 126 today) over `lib/osdi_dyn` | F2 | OSDI decks in ngspice 30/30 (`tools/external_analog.py`); `osdi_host` checksum equal to `--emit-so` + osdi_dyn |
| L18 | the rest, re-measured with `tools/xfail_classes.py . out.tsv` after each merge: batch by root cause; a cause under ~10 lines waits for its batch | to 0 | — |

### 3.3 Perf lane (each lands before G0: it changes device text)

| # | Task | Premise (P1's numbers) | Oracle |
|---|---|---|---|
| P3 | host literals: lib side (on `p3-host-literals`) + `codegen/zig` emits the six tables (WIP `src/codegen/zig/host.zig`); CHANGELOG line under Unreleased (the contract version is the release's `vera_version`) | old side: 1,600 params 549 -> 174 KB, build 0.71 -> 0.46 s | `dv0.py` checksums unchanged; carried tables equal the derived ones element for element (planted swapped entry red); diff-codegen 0 failures; OSDI decks if `.#external` builds |
| P4 | DV7 for instance-array models only (`@Vector`, power-of-two zero-padded, vectors across calls, never a struct or a 3-lane vector from memory) + K4 `noalias` + K5 (`.optimized` units only) | inst62: eval 2,478 of 8,553 ns per iterate (29 % ceiling); wide models are one serial chain, nothing to pack | `W == 1` bit for bit; DV0 eval ns down, none slower; diff-codegen identical |
| P5 | DV8 bound each emitted function (32 stages per `noinline` chunk) + DV8b one unit owns `device.run` in a split build | `device.run` is 90-97 % of LLVM's IR; LLVM 0.95 -> 2.23 -> 7.24 s at wide 800/1600/3200; split build sends `device.run` to all 3 units (21.8 of 39.8 s at wide3200) | diff-codegen identical rows; DV0 build ms and peak down, eval ns within noise |
| P6 | DV3 emit less (branch on the comparison, no empty `else`, no unused labels, slot reads in place), DV5 one function per child module, K6 `@sizeOf` assertions on `Model`/`Instance` | `sequential_ifs_10000` 12.5 MB / 59 s build; `generate_loop_4097_instances` 8.4 MB / 50 s | diff-codegen rows identical; DV0 bytes, build ms, eval ns no slower |
| — | DV9 (cold code as tables): **dropped**, cold code is 1-2 % of instructions | — | — |
| P7 | **DB1, the digital bridge** (user, 2026-11-28; `research/patches/vera-digital-bridge.patch`, 2 commits on 0bc0092, applies cleanly to `main` and `refactor`). See §3.5 | old side, 2,000-flip-flop design in ESPice (Debug): arena 105,912 -> 9,358 B per active step; (rebuild + restore + save) / run 3.93 -> 1.30 | the patch's `tests/host/vdev_host.zig` tests (red on 0bc0092) against both devices; diff-digital-device unchanged; a 2,000-flip-flop bench row |

### 3.5 DB1: the digital bridge patch, on both pipelines

What the patch does (old side, `lib/sim/rt`):
1. `device.zig`: after each saved boundary the engine runs on with inputs held (`look`, at most
   `look_cap` = 1,024 event ticks) to the first tick an **output pin's** level or drive
   changes, or the engine stops. `pendingBreakpoint` reports that time (merged with any
   further visible change less than `ttol` after it), not the next internal event; a step
   that reaches neither it nor an input crossing runs no engine. `wakes` is the union over
   the ticks `look` ran; a crossing past them wakes conservatively.
2. `device.zig`: a crossing more than `ttol` late in a step that wakes a process returns
   `.request_reject_at` (its secant time + `ttol`/2), so a host re-lands once; `late_cross`
   stays for hosts that query. A `profile` debug flag prints each active step's cost split.
3. `State.zig`/`transcript.zig`: `quietState` no longer builds the 64 KiB stdout buffer a
   quiet engine never writes (`initTo` prints into the quiet sink; the buffer only for a
   real run), so the device's per-step arena stays inside the allocator's size classes.
4. Tests: `tests/host/vdev/v_edge_clock.v` (metamorphic with `v_edge`), the one-retry, and
   `v_skew.v`'s merge window in `tests/host/vdev_host.zig`; `test-vdev` runs the host alone
   (`build/devices.zig`); a TESTING.md line.

Integration (one lane task, one branch, one gate; the old side is diff-digital-device's
oracle, so both halves land together or the digital_device list grows):
- **DB1a, old side:** `git am research/patches/vera-digital-bridge.patch` on the task branch.
  Separately, the same two commits go to `main` as their own PR (consumers following `main`
  and ESPice get it now; required checks must pass).
- **DB1b, new side:** the same semantics in `lib/std/sim/Device.zig` (already has
  `late_cross`, `pendingBreakpoint`, `updateState`'s `.request_reject_at` on a moved pin, in
  the old shape) and the quiet-state change in `lib/std/sim/State.zig` (or wherever its quiet
  engine allocates its transcript buffer): look-ahead to the first visible output change
  with a named `look_cap`, the `ttol` merge window, no engine run on a step that reaches
  neither, the `wakes` union, and the secant + `ttol`/2 re-land request.
- **Oracle:** the patch's three host tests run against both the old device and the new
  `--check` device (extend `tests/host/vdev_host.zig` or its new-side twin), each shown red
  on the pre-patch code first; diff-digital-device with no list change; a bench row in
  `lib/std/sim/bench` over a 2,000-flip-flop design recording arena bytes per active step
  and (rebuild + restore + save) / run, held by name like DV0.
- **Order:** after the `cand2` merge, before L15 (the digital lists), since it changes what
  diff-digital-device compares.

### 3.4 After F1: G0 and the switch (`research/switchover.md`, `finish.md` §1)

1. **G0** (`research/g0.md`): every differential list empty; `conformance` 6,818/6,818 by name
   on the new driver with the new VPI library; `measure` report (F5-F11: compiler RSS and
   speed, device text/build/speed, `.v` executable speed, determinism 1 job = N jobs).
2. **C1-C8**: the switch, one agent per step (switchover.md), the old pipeline deleted;
   Z1-Z3 folds as pure moves inside C5; AGENTS.md Layout rewrite at C7.
3. **F2-F13**: F3 diag gaps (726 lines; B3 after C6b), F12 the Zig layout audit at C8, F13
   the ESPice port on `dev/vera-0.30` (green with `zig build --fork=<VerA>`).
4. Release through `publish`, a PR to `main` whose required checks pass; CHANGELOG by hand,
   one line per change citing its issue, numbers measured.

## 4. External blockers and questions

- **`.record` integers past 2^53** (found 2026-12-03, plan-drivers): `contract.Say.buf` is `[]f64` (`lib/contract/display_records.zig`), so every host of a `.record` device, old or new, sees a `%d` of a 64-bit integer rounded (`integer_parameter_precision_conditional.va`: ...289928 prints ...290112). The testbench stops showing it once it prints through `.emit` (drivers D2). **Done** (impl-say-int): `SaySite.ints` flags a value whose 8 bytes are an i64; the new device records integers so, `formatSay` prints them exactly; the old device still rounds (codegen.rulings).
- Gompute PR #5 (asinh/acosh/atanh/atan2, 2.1.0) waits on CI, blocked by the account's billing
  lock; the `v2.1.0` tag waits until every pending Gompute PR is merged.
- The conformance-suite pushes queued in `research/README.md` "Waiting on the user" (fixture
  flips, stale headers, native markers, `integer_conversion_low32.va`, strings R1-R5,
  expectations.tsv BSIM rows) are allowed (reconcile.md §6 Q6) and not yet done.
- GitHub issues for the changelog (switchover Q1) not yet filed.
- `dv1-arrays` remote branch: delete on GitHub (the session's proxy refused the delete).

## 5. Lessons from this run (keep them in the briefs)

- A planted bug that stays green is a hole in the oracle, not a pass: T12's `dt > 0` plant
  stayed green because `dyn.zig` never runs at `dt = 0` (now L11/T12b).
- Check what the oracle actually builds before trusting agreement: diff-codegen's old side is
  the `.record` display build, so §9.5 calls are the W0850 zero answer there; real I/O is a
  different mode (TD1), not a bug in TF.
- A codegen merge always needs the comp rebaseline in the same gate (§2).
- Profile before fixing: M9's cost was the fold environment rebuilt per fold, not the
  fixpoints the plan named.
