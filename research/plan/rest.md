# Plan: rest (from today to the release, one ordered schedule)

Planner: plan-rest, 2026-12-04. Tree read: `lane-b` @ 1b100ad6 (C14 and C13b merged, the three
regressions of the 11:52 gate fixed by f019eb65). No build was run. Sidecar:
`research/plan/rest.tsv` (list, path, card, class), 444 rows.

What the facts below rest on:

- **Lists:** the committed `tests/differential/*.xfail` at 1b100ad6: comp 363, lower 73, render 10,
  rtlil 5, codegen 1 (counted by path, comments and blank lines out). `grep -cv '^\s*\(#\|$\)'`
  under this shell's `grep` alias reports one fewer for lower; the numbers here are Python's.
- **comp reasons:** `zig-out/comp.xfail.new` of the 11:52 gate (kept as a copy), restricted to the
  paths the committed list still has. That gate also reported 8 XPASS paths the committed list
  still carries (they agree; the next rebaseline deletes them): 363 - 8 = **355** comp lines.
- **Binaries:** old = `zig-out/gen/vera` (11:27 today). New = the gate's own
  `.zig-cache/o/c727d46f…/vera-next` (11:47 today, the binary `zig-out/gate/test.log` names), not
  the Dec 3 scratch binary. Both were run in `--lint` (old with `--unknown-bound=10`, as diff-comp
  runs it) on every listed analog fixture, and `--emit-zig`/`--emit-rtlil` on single fixtures. No
  `--run` was possible (it spawns `zig`), so a cause that only shows at run time is marked
  **HYPOTHESIS** with the one command that settles it. Everything else is **VERIFIED** on today's
  tree unless marked.

An implementer gets ONE card. `W` is its worktree; every command is
`tools/build-slot.sh W <step> [args] > log 2>&1; echo $?` (gate on the exit code, then read the
log). One corpus step per call. Stage explicit paths, never `git add -A`.

## 0. One screen

1. **444 list lines are left** (355 comp, 73 lower, 10 render, 5 rtlil, 1 codegen), every one
   mapped to a card (§2, the TSV). 115 belong to the live lower-codes cards (10 of them already
   merged and waiting for a rebaseline), 143 to work the lead does with no code once FC1, FC2 and
   RR1 are in (rebaselines and rulings), 186 to the new cards of this plan.
2. **127 comp lines are a W0650 only one side prints**, nothing else (64 old-only, 62 new-only, 1
   at the display phase; VERIFIED per fixture in lint mode). `float.certs` has 38 lines because
   the Dec 3 rebaseline was filtered (its log says `810 fixtures`). The unfiltered rebaseline
   (lead card L1) certifies them; 41 will print `UNCERTIFIED … Unsupported at callee …` until the
   oracle's host answers more calls (FC1), and 5 are known `no witness` units (FC2).
3. **53 comp lines are a W0650 both sides print with a different culprit label.** Z2's two edits
   reached 7 fixtures. diag-text's open question 2 named the fallback (a `label` certificate) and
   its trigger (more than about ten units left): card ZL.
4. **72 comp lines are one message, one location or one note each** (TX1 40, TX2 32): the tail of
   diag-text T1-T3. Each row has its site and its old text.
5. **`changed_/same_value_analog_assignment_fires` are a wrong refusal:** `always @(smpl)` with
   `smpl` assigned only inside an analog `@(timer(...))` is E0484 on the new side (VERIFIED with
   four probes, card MX2).
6. **`$clog2` of a folded argument is wrong** when an intermediate wraps at its self-determined
   width (`clog2_nested_contexts`: got 2, want 4; VERIFIED in `eval_fn.zig` `sysCall`, card WN1).
7. **A `%s` of a string variable never records on the new device,** even `s = "abc"; $strobe("%s", s)`
   (VERIFIED: old folds it to `"direct=abc\n"`, new has no `say_sites`; no warning). One list line
   shows it; the class is wider (card CG2).
8. **The switch plan is one day stale against the tree.** `tools/switch_audit.py` (switch.md
   Appendix A) run today: 1,393 files (was 1,219), 39 with no rule, 3 imports with no owner, and
   six new diff roots fall to the default "move at C6" although they have an old side (card SW0).
   Landed: P0, P1b, P8a-d, P13a-c, P15, P16, half of P12. Not landed: P1, P2+P3, P4, P5a, P5b,
   P6a-c, P7, P8e, P9+P10, P11, P12's downstream test, P14, R0, R1.
9. **`tools/diag_gaps.xfail` is 362** (726 on 12-03): DG10 280 (after C6b), DG8 39, DG7 30
   (deferred, needs four decisions), DG9 11, DG4 1, lower-codes C2 1.
10. **The 11:35 gate's `test` step was red** (`zig-out/gate/test.log`, since overwritten by the
    gate now running): the lead's first card.
11. **`test -Dnext=true` at 5392db1b fails 10 of 876 steps** (§3.6a): one wrong small-signal
    result (`acDyn` drops a delay under `ddt`), one wrong refusal (E0531), #82 back (32 KiB of
    held history on the GPU stack), `say_sites` without file and line, no `field_use`, 13 of 80
    `tests/refused` files (one of them RTLIL for a `wreal` port), three build rows.

## 1. The schedule

Five phases. At most 4 implementers and 2 heavy slots at once. A lane is one implementer and one
worktree; cards inside a lane are serial, lanes run side by side.

### Phase 0: the lead, now (no implementer needed)

| Order | Card | What | Slot |
|---|---|---|---|
| 1 | L0 | the running gate: `test` green, or its failures triaged | the gate's |
| 2 | L1 | `float.certs` full rebaseline, then the comp rebaseline (deletes the 8 XPASS lines too) | 2 corpus steps |
| 3 | L2 | the 5 rtlil rulings (`nix develop .#external`) | 1 heavy |
| 4 | L5 | four pull requests to `main` (DB1, `eea0677d`, `d557c6c8`, `5088990a`), three issues to file | none here |
| 5 | G0-early | `conformance-next` against `conformance`, `test -Dnext`, `doctest-next` (§3.6) | 1 heavy each, any idle hour |
| 6 | R0 | the draft pull request to `main` (switch.md R0; needs the user's yes) | none here |

### Phase 1: F1, every list empty (four lanes)

| Lane | Implementer | Cards, in order | Corpus steps it needs |
|---|---|---|---|
| A lowering | impl-lower-codes (has the context) | MX2 (a wrong refusal, S) → C18 → C19 → C12 with C12b → C8 → C20 → C9b → CX1 → F2a | diff-lower filtered, one full diff-lower and diff-comp at the end of each card |
| B float and text | one implementer | FC1+FC2 (one commit) → ZL → TX1 → TX2 | diff-float (3 min), diff-comp filtered |
| C codegen and run | one implementer | NX3 → NX2 → WN1 → CG2 with NX1 → CG1 → NX4 → NX5 → MX1 (NX*: §3.6a, the `-Dnext` rehearsal) | diff-codegen filtered, diff-comp filtered, `test -Dnext` |
| D switch prerequisites | one implementer | SW0 → P1 → P14 with NX7 → NX6 → NX8 → RR1 → P2+P3 → P12b → P7 → P9+P10 → P5a → P4 → P5b → P6c → P6a → P6b → P8e → the `.v` half of `--emit-osdi` (§5 Q6) → DG4's last line, DG9's 11 → R1 → P11 last | `test`, `check`, no diff step until P5a |

Lead cards that interleave: RR1 (lane D, it touches `tests/differential/render.zig` only), then
the lead writes L3's ten lines. L4 (one ruling) any time. After each lane's merge the lead runs the comp rebaseline;
after FC1+FC2 the lead reruns L1.

Phase 1 ends when `python3` counts 0 entries in every `tests/differential/*.xfail` **and**
`test -Dnext=true` exits 0 (§3.6a: ten steps failed at 5392db1b; eight cards). P11 (every
"not built" a coded refusal) runs last in lane D, when lanes A-C have merged.

### Phase 2: G0 (the lead, with lane D's implementer for fixes)

G0a (the lists, the gate, `test -Dnext` with an empty flip checklist) → G0b (conformance by name on the new driver) → G0c
(the measure report F5-F11, which also settles the speed-only declarations, card L6) → G0d (the
snapshots) → the report to the user → the user's go. Any FAIL row is a card for its lane, never a
number to explain.

### Phase 3: the switch (one implementer, strictly serial, one commit per step)

C1 → C2 → C3 (+C3b) → C4 (+C4b) → C5 → C6 → C6b (+ DG10a-f, the splits) → C6c → C7 → C8 (= F12).
`golden -Dgolden-against=g0` IDENTICAL through C6; C6b re-records. F13 (the ESPice port) starts at
G0 on its own branch in `../ESPice` and runs beside C1-C8 (a second implementer; no shared file).

### Phase 4: the tail after the switch (two lanes)

F3: DG9's last 11 lines before C4, DG10 inside C6b, DG7 and DG8's 39 after the suite pushes
(the user's). F13 to green. The S5 items of finish.md (M5-M8, Z6-Z8, DV6) are after the release.

### Phase 5: the release (the lead)

R1 merged → R2 (`publish`), a pull request to `main` through `test`, `cross`, `conformance`,
`external`, `nix`; the CHANGELOG written by hand.

## 2. Coverage of section A: every list line → one card

Computed by the planner's `join.py` + `w0650.py` + `assign.py` (scratch; they read the two lists,
every `research/plan/*.tsv`, and both drivers' `--lint` output). **444 lines, none left over.**

| Card | Root cause | comp | lower | other | Total | Owner |
|---|---|---:|---:|---:|---:|---|
| L1 | W0650 only one side prints; certificate holds with today's oracle | 83 | | | 83 | lead |
| L1+FC1 | the same; the oracle's host cannot answer a call the fixture makes | 41 | | | 41 | lead after FC1 |
| L1+FC2 | the same, new-only; no witness found on 12-03 (5 lines, 2 of them also FC1) | 3 | | | 3 | lead after FC2 |
| ZL | W0650 both print, culprit label differs (4 of them also need an L1 line) | 53 | | | 53 | lane B |
| TX1 | one message or note differs | 40 | | | 40 | lane B |
| TX2 | one location differs | 32 | | | 32 | lane B |
| C8 | §9.20 node and port aliases | 19 | 19 | | 38 | lane A (live) |
| C18 | array codes, reg selects read from analog | 16 | 16 | | 32 | lane A (live) |
| C12 | connect modules on gate terminals, E0960, E0483 | 12 | 11 | | 23 | lane A (live) |
| C12b | a connect module's own ports (C9 left them to C12) | 6 | 6 | | 12 | lane A |
| C9b | row names of ports and child nets (residue of C9, C10, C17) | 5 | 6 | | 11 | lane A |
| C14 | hierarchical names: merged at 3d0374f2, the lists not yet rebaselined | 8 | 2 | | 10 | lead (rebaseline) |
| C19 | reactive flow read back, factor over a sum of `ddt` | 4 | 4 | | 8 | lane A (live) |
| CX1 | sized concatenation; two codes C7 left | 4 | 3 | | 7 | lane A |
| C20 | run-time `$simprobe` names | 2 | 2 | | 4 | lane A (live) |
| MX2 | E0484 raised on a variable assigned only in an analog event | 2 | 2 | | 4 | lane A |
| WN1 | `$clog2`'s argument evaluated without its width | 2 | 1 | | 3 | lane C |
| CG1 | codegen-stage refusals and warnings the new side lacks or misplaces | 9 | 1 | | 10 | lane C |
| CG2 | a `%s` of a string variable records nothing | | | codegen 1 | 1 | lane C |
| MX1 | mixed-signal runs that differ after lowering (HYPOTHESIS) | 13 | | | 13 | lane C |
| L2 | rtlil rulings | | | rtlil 5 | 5 | lead |
| L3 | render rulings (after RR1) | | | render 10 | 10 | lead |
| L4 | `ac_stim_quadrature`: a last-digit ruling | 1 | | | 1 | lead |
| **Total** | | **355** | **73** | **16** | **444** | |

C13b's two lines left both lists at 3d0374f2. The three paths the 11:52 rebaseline added
(`ddx_nonprobe_argument_rejected`, `paramset_under_parameter_sweep`,
`ungetc_cancelled_by_fseek_and_gap_reads_zero`) agree again at f019eb65 and are in no list.

Per list, the lines that are a ruling and the lines that are a fix:

- **rtlil (5): all rulings,** held by each fixture's own `//! reject` (the mechanism
  `rtlil.rulings` already has). Text and proof in card L2.
- **render (10): all rulings,** held by the LRM clause each line cites; `diff-render` has no
  rulings file, so RR1 adds one that pins the two texts. Card L3.
- **codegen (1): a fix** (CG2).

## 3. Cards

Order inside each lane: wrong numbers and wrong refusals first, then lines cleared. A card that
points at an existing plan file says "still valid as of" the code it was checked against today;
the implementer gets that card from that file, plus the delta written here.

Two commands every card below uses to see one fixture's whole difference (not only the first
line diff-comp prints), after `tools/build-slot.sh W install vera-next`:

```
T=tests/conformance/tests; F=verilog-a/ch03_data_types/string_to_integral_rejected.va
zig-out/gen/vera      --lint --unknown-bound=10 --sim=verilogA --no-std-defs -I $T/include -I $T/$(dirname $F) $T/$F > o.txt 2>&1
zig-out/bin/vera-next --lint                    --sim=verilogA --no-std-defs -I $T/include -I $T/$(dirname $F) $T/$F > n.txt 2>&1
diff o.txt n.txt
```

(`--sim=verilogA` only under `verilog-a/`; a `verilog-ams/` or `spice/` fixture drops it. This is
`tests/differential/comp/fixture.zig` `argv` with `--lint` in place of `--run`/`--check`.)

### 3.1 Lead cards

#### L0. The gate's `test` step (lead; blocks every merge)

The 11:35 run of `tools/gate.sh` on lane-b ended `1 test 150s`; its log (`zig-out/gate/test.log`,
overwritten by the run in progress) listed, among others: `./zig-out/gen/vera --emit-zig
tests/host/subckt_instances.va` (E0904 `half`: fixed since by 5392db1b, the host is the new
backend's only), `vera-suite ./vera canary`, `vera-next --run --negative-timing
negative_timing_enabled.v`, `vdev_next_host`, `test_all`, `tools/diag_gaps.py selftest`,
`tools/conformance.py selftest`, and about 25 `vpi-*` application rows. Done when the running
gate's `status` line for `test` is `0`; each row still failing gets an owner by its first error
(VPI rows: the VPI lane; `diag_gaps.py selftest`: impl-fast-test's `012bea55` is not merged and
touches that script, check it first).

#### L1. `float.certs`: the full rebaseline (lead; 127 comp lines, 83 expected at once)

- **Why it is the lead's:** two corpus steps and a list acceptance, no code.
- **Root cause (VERIFIED).** `tests/differential/float.certs` holds 38 lines over 35 fixtures. The
  rebaseline that wrote it ran with `-Dfloat-filter` (its log: `diff-float: 810 fixtures`; the
  analog corpus is about 2,800). 127 listed fixtures differ in lint mode by nothing but W0650
  blocks whose unit only one side prints (`rest.tsv`, card `L1*`; computed from both drivers'
  `--lint` output with the old side at `--unknown-bound=10`).
- **Commands, in order.**
  1. `tools/build-slot.sh W diff-float -Dfloat-rebaseline=true > zig-out/float-rb.log 2>&1; echo $?`
     with **no** `-Dfloat-filter`. It writes `zig-out/float.certs.new` and prints one
     `UNCERTIFIED <path> <unit> old|new: <why>` line per unit it could not certify.
  2. Replace the body of `tests/differential/float.certs` (keep its 4 comment lines) with
     `sort zig-out/float.certs.new`. `tools/build-slot.sh W diff-float`: exit 0.
  3. `tools/build-slot.sh W diff-comp -Dcomp-rebaseline=true`; accept `zig-out/comp.xfail.new` only
     when the new-path check prints nothing:
     `comm -13 <(grep -v '^#' tests/differential/comp.xfail | grep -v '^$' | awk '{print $1}' | sort -u) <(grep -v '^#' zig-out/comp.xfail.new | grep -v '^$' | awk '{print $1}' | sort -u)`.
  4. `grep -c UNCERTIFIED zig-out/float-rb.log`, then
     `grep UNCERTIFIED zig-out/float-rb.log | sed -E 's/^UNCERTIFIED [^ ]+ [0-9]+ (old|new): //; s/\(args .*//' | sort | uniq -c`.
     `no run completed: Unsupported at callee X` → FC1. `no witness` → FC2. `a non-finite value on
     the slice inside the guard box … a soundness bug of Air.Float` → **stop**: that is a wrong
     verdict of the new prover; it gets its own card with the printed point (owner: air passes),
     and the line stays listed.
- **Expected.** 83 lines leave `comp.xfail` in step 3 (`rest.tsv` card `L1`); 41 print an
  unsupported callee (`L1+FC1`: timer 5, ddx 5, `$fopen`/`$fscanf` 5, `$arandom` 5, `$sscanf` 4,
  the `$dist_*` family 8, `$vt`, `$ftell`, `$value$plusargs`, `$random`, `idt` 2 each, others 1); 5 are the
  12-03 `no witness` units (`ddt_of_a_ramp_held_in_a_variable` 0, `noise_table_resistor_device` 0,
  `rlc` 4 and 5, `static_switch_elision` 2 and 4, `static_switch_port_probe` 1). HYPOTHESIS on
  the split (the callee scan is over source text); step 4 prints the truth. Also expected: the 8
  XPASS lines go.
- **Rerun** steps 1-3 after FC1+FC2 merge, and once more at the end of Phase 1 (a lowering card
  can move a unit's verdict).
- **Traps.** A `float.certs` line diff-comp did not use fails diff-comp (`STALE`): take the file
  from step 1 whole, never by hand. Do not accept a `.new` that adds a path.

#### L2. The five rtlil rulings (lead; `rtlil.xfail` 5 → 0)

- **Verdict per line (VERIFIED today with both binaries under `--emit-rtlil`): all five are
  rulings.** The tiebreaker is the one `rtlil.rulings` states in its header: the fixture's own
  `//! reject`, which the new side must honour. Yosys is not the tiebreaker here (no RTLIL exists
  to compare for a rejected design); `.#external` is needed only because the step links it.

  | Fixture | Old `--emit-rtlil` | New | Clause |
  |---|---|---|---|
  | `verilog/12_hierarchy/no_top_level_module_rejected.v` | writes `autoidx 1`, `module \a`, exit 0 | E1100 "found no top-level module", exit 1 | IEEE 1364-2005 12.1.1 |
  | `verilog/12_hierarchy/self_instantiation_rejected.v` | writes a module that instantiates itself, exit 0 | E1100, exit 1 | 12.1 |
  | `verilog/12_hierarchy/defparam_absolute_out_of_array_element_rejected.v` | E1251 "an initial block that is not constant assignments" (a construct it does not lower, not the clause) | E1100 "§12.2.1: a defparam inside `u[0]` cannot change a parameter outside…" | 12.2.1 |
  | `verilog/12_hierarchy/defparam_across_generate_instances_rejected.v` | E1202 "an analog block --emit-rtlil does not lower" | E1100 §12.2.1, as above | 12.2.1 |
  | `verilog/08_udp/definition_inside_module_rejected.v` | E0205 at 13:3, then E0206 on a tree that did not parse | E0205 at 13:3 only | 8.1 |

- **Edit.** Append to `tests/differential/rtlil.rulings` the five lines of
  `research/plan/digital.md` DG-B (B2), "`tests/differential/rtlil.rulings`, 5 lines" (they are
  written out there in the file's wording; still valid as of `rtlil.rulings`' header and its 54
  lines), and delete the five paths from `rtlil.xfail`.
- **Command.** `cd W && flock $HOME/.cache/vera-heavy.0.lock nix develop .#external -c zig build
  diff-rtlil -j2 -Dcomp-filter='no_top_level|self_instantiation|defparam_absolute_out|defparam_across|definition_inside_module' > zig-out/ry.log 2>&1; echo $?`:
  5 `RULED`, exit 0. Then the same without the filter once (G0 condition 3 needs it anyway).
- **Red first.** A wrong clause in one line (say 12.1 for the defparam fixture) must fail: the
  ruling's clause is checked against the fixture's `//! inherited`/`//! lrm` lines.

#### L3. The ten render rulings (lead, after RR1; `render.xfail` 10 → 0)

Verdict per line: **all ten are rulings**, the LRM is the tiebreaker (IEEE 1364-2005 §26.6.26 b:
vpiDecompile gives the expression "as it appears in the source"; the old parser rewrote the
source in each case).

| Fixtures | Old text | New text | Clause that settles it |
|---|---|---|---|
| `ch03/string_comparison_context`, `ch03/string_literal_equality`, `ch03/string_nul_removal`, `ch09/numeric_string`, `ch09/sscanf_nul_is_whitespace` (all `verilog-a/`) | the literal with its `\0` bytes dropped (`"helloworld"`) | the literal as written (`"hello\000world"`) | VAMS-2023 §3.3: the NULs are ignored when a literal is **converted to the string type**; the literal's own text is the source's. The conversion is Sema's and diff-comp agrees on all five at run |
| `verilog-a/ch05_analog_behavior/parallel_instances_own_unnamed_branch.va` | `I(r1.p, r1.n)` | `I(r1.branch(p, n))` | VAMS-2023 §5.6.8.1 (the fixture's own header): the two name different branches; old decompiled the wrong one |
| `ch03/assignment_pattern_replication`, `ch04/assignment_pattern_group`, `ch04/assignment_pattern_replication` | the replication expanded (`'{a, a}`) | the pattern as written (`'{2{a}}`) | IEEE 1364-2005 §26.6.26 b; the value tiebreak cannot evaluate an untyped pattern |
| `verilog-a/ch04_expressions/replication_zero_alone_rejected.va` | `{}` | `{{0{1'b1}}}` | §26.6.26 b; the expression is the one the fixture rejects (§5.1.14), so it has no value |

Edit: ten lines in `tests/differential/render.rulings` (RR1's format), the ten paths out of
`render.xfail`. Command: `tools/build-slot.sh W diff-render`: `10 ruled by file`, 0 listed.

#### L4. One comp ruling: `ac_stim_quadrature` (lead)

`verilog-a/ch04_expressions/ac_stim_quadrature.va`: `res[q] = 1.923132e-17` old,
`6.123234e-17` new (diag-text open question 5, recommended there). `cos` of the double nearest
π/2 is 6.123233995736766e-17 (IEEE 754, correctly rounded), which is what the new device prints.
One `comp.rulings` line of kind `checks pass:` citing IEEE 754-2019 §9.2 and VAMS-2023 §4.6.4.3;
before writing it, confirm with one `--run` of each side that the two transcripts differ on that
one number only (the question: is line 18 the only differing line? the answer is the `diff` of
the two `--run` stderr streams). If another line differs, the fixture goes to CG1 instead.

#### L5. Four pull requests to `main` (lead; outward-facing)

`research/plan/drivers.md` card "PR. Three pull requests to `main`" is still valid as of
`origin/main` d26fe7f1 (the three applications were checked there): DB1
(`research/patches/vera-digital-bridge.patch`), zZiEval (`eea0677d`, two files only), #136
(`d557c6c8`). Add the fourth: **`5088990a`** (DG-C, the old `.v` device's two tick boundaries move
from `State` to `Instance`; files `lib/sim/rt/device.zig`, `tests/host/vdev/v_dff_procs.v`,
`tests/host/vdev_host.zig`, one more; apply after DB1, which edits the same `device.zig`). It
needs an issue first (ESPice `dev/digital-bridge/v4_dff_procs.{sp,v}`: 2,000 one-flip-flop
processes overflow the stack in `initState`); so do DB1 and zZiEval. Three issues to file, four
branches off `origin/main`, each through `test`, `cross`, `conformance`, `external`, `nix`, each
with its one CHANGELOG line under `## Unreleased`.

#### L6. The speed-only declarations of `codegen.decls` (lead; decided by G0c's F9 row)

(After the `-Dnext` run: `field_use` is recommended out of this rule and built by card NX5,
§5 Q12; the text below then covers the other nine names.)

Ten names are `old-only P13c: performance fact` or `setup hoisting` in
`tests/differential/codegen.decls`: `field_use`, `lane_masks`, `jac_const`, `constant`,
`batch_ok`, `batch_inst`, `batch_lead`, `Setup`, `setup`, `setup_simparams`. A host without them
takes the contract's defaults (the all-read superset, no batching, no hoisted setup): slower,
never wrong (switch.md Q4, decided: F9's measurement rules it).

- **Place in the schedule:** between G0c's F9 measurement and G0d's snapshot, because adding a
  declaration changes device text and `g0` must record the device that ships.
- **Rule (fixed now, before the numbers).** From `zig-out/dv0-old.tsv` and `zig-out/dv0-new.tsv`
  (G0c): if the p90 of new/old `iter_ns_min` by device is ≤ 1.0 and no device is slower, each of
  the ten lines becomes `<name> old-only ruling: speed only; F9 measured p90 <x> on <date>` and
  nothing is implemented. Otherwise the fact whose absence costs is implemented first, in this
  order: `Setup`/`setup`/`setup_simparams` (hoisting moves work out of every evaluation), then
  `constant` and `jac_const` (ESPice's bypass), then `field_use` and `lane_masks`, then the
  `batch_*` trio; re-measure after each; stop at the first pass. Card P13d below is written for
  that case and is not started without a FAIL.
- **Separately, not speed:** `q_only_latch_host`'s `field_use` test (#134) passes vacuously on a
  device with no clear bit. If `field_use` is ruled, that host's test must say so: it keeps its
  old-device row until C4 and its `-Dnext` row is deleted in the same commit as the ruling.

#### L7-L9. Listed under their phases: L7 = G0's report to the user (§3.6), L8 = the suite pushes
DG7/DG8 wait on (§3.8), L9 = R2 (§3.9).

### 3.2 Lane B: float certificates and diagnostic text

#### FC1. diff-float's host answers every call the corpus makes (41 comp lines after L1; S)

- **Depends on** nothing (L1's first run confirms the callee list; start at once).
- **Root cause (VERIFIED).** `tests/differential/float.zig` `hostCall` answers a fixed set
  (`transition`, `absdelay`, `slew`, `str$cmp`, `limexp`, `$mfactor`, `$hflip`, `$vflip`,
  `$xposition`, `$yposition`, `$angle`, `$temperature`, `initial_step`, `final_step`,
  `analog$initial`, `cross`, `above`, `$abstime`, `display$width`, and every task) and returns
  `error.Unsupported` for the rest. `Model.run` then reports an incomplete run, `falsifyBox`
  returns `no run completed: Unsupported at callee <name>`, and the unit is not certified. The
  12-03 log shows it for `timer` (4) and `ddx` (1); the listed fixtures also call `$fopen`,
  `$fscanf`, `$sscanf`, `$fgets`, `$feof`, `$ftell`, `$fseek`, `$random`, `$arandom`, the
  `$dist_*`/`$rdist_*` families, `$vt`, `$value$plusargs`, `$test$plusargs`, `$simparam`,
  `$simparam$str`, `$realtime`, `$clog2`, `analysis`, `idt`.
- **What the answer must be.** The oracle shares nothing with the prover, so it must not read
  `Air.CallFacts`. It answers from the LRM's value set of the function, drawing the extremes: an
  `old` certificate then fails if the prover assumed a tighter range than the LRM gives.
- **Edit, one function** (`hostCall`; keep its existing prongs, replace the final
  `else => error.Unsupported`):

  ```zig
  else => switch (SysFn.get(tag).family) {
      // §5.10.3 a monitored event fires or not.
      .event => .{ .int = @intFromBool(w.rand.boolean()) },
      // §9.13: an integer generator returns a 32-bit integer; a real one any finite real.
      .random => switch (SysFn.get(tag).ty) {
          .int => .{ .int = drawInt(w.rand) },
          else => .{ .real = drawReal(w.rand) }, // else: `$rdist_*`
      },
      else => switch (tag) {
          // §4.5.9 `analysis()`, §9.19 `$param_given`, §9.19 `$port_connected`, §9.6 plusargs: 0 or 1.
          .analysis, .@"$param_given", .@"$port_connected", .@"$test$plusargs", .@"$value$plusargs" => .{ .int = @intFromBool(w.rand.boolean()) },
          // §9.15 kT/q at a positive finite temperature.
          .@"$vt" => .{ .real = 8.617333262e-5 * (1 + 1e4 * w.rand.float(f64)) },
          // §9.18 time is non-negative and finite.
          .@"$realtime" => .{ .real = drawTime(w.rand) },
          else => switch (SysFn.get(tag).ty) {
              .int => .{ .int = drawInt(w.rand) },  // a file function's count or status, `$clog2`, a query
              .real => .{ .real = drawReal(w.rand) }, // `ddx`, `idt`, a filter's output, `$simparam`: any finite real
              .str => .{ .str = "" },
              .none => unreachable, // a task returned above
          },
      },
  },
  ```

  with three private helpers beside `sampleIn`:
  `fn drawInt(r: std.Random) i64` (one in five each: 0, 1, -1, `minInt(i32)`, `maxInt(i32)`, else
  `r.int(i32)`); `fn drawReal(r: std.Random) f64` (one in six each: 0, 1, -1, `floatMax`,
  `-floatMax`, else a uniform draw in ±1e3); `fn drawTime(r: std.Random) f64` (one in three each:
  0, `r.float(f64)`, 1e300). Change the `$abstime` prong to `drawTime` as well (FC2 needs the
  large value). A user function's callee (past `SysFn.Tag`'s range) keeps `error.Unsupported`.
  If a `SysFn.Tag` named above does not exist under that spelling, the compiler says so: take the
  spelling from `lib/std/vams/SysFn.zig` `Tag`.
- **Old-side oracle.** None; this is the oracle's own model. LRM: §5.10.3, §9.13, §9.15, §9.18.
- **Red first.** (1) A unit test in `float.zig`: a device `analog begin @(timer(1n)) x = 1; I(p,n)
  <+ V(p,n) + x; end` checked as `.old` must return null (today: `no run completed`). (2) Planted
  fault: make `$rdist_normal`'s range `.unit` in `src/Sema/call_facts.zig`; a device
  `I(p,n) <+ V(p,n) * 1e308 * $rdist_normal(seed, 0, 1)` rated `.optimized` must then fail its
  `old` certificate ("a non-finite value on the slice"). Revert.
- **Commands.** `tools/build-slot.sh W check`; `diff-float -Dfloat-rebaseline=true
  -Dfloat-filter='event_or|cross_wakeup|arandom|dist_|fscanf|sscanf|plusargs|ddx_runtime|simparam_timescale|temperature_vt'`:
  no `Unsupported at callee` line; then `diff-float` exit 0. The lead reruns L1.
- **Traps.** `float.zig` is also FC2's and ZL's: one lane, this order. Do not answer a call with
  a fixed finite constant where its value set is unbounded: that would certify what the prover
  only assumed.

#### FC2. Witness candidates: the next double inside a closed end, and a late time (5 lines; S; same commit as FC1)

- **Root cause (HYPOTHESIS, five units; settled by the command below).** `float.zig`
  `candidates` tries, per ranged parameter, a closed end itself or `nextAfter` of an open end.
  `static_switch_port_probe.va`: `if (rs > 0.0) I(p, ai) <+ V(p, ai) / rs;` with `rs` from
  `[0:inf)`: the candidates are 0 (branch not taken), `floatMax` and the default; the witness
  `rs = 5e-324` is never tried. `static_switch_elision.va` 2 and 4 and `rlc.va` 4 and 5 have the
  same shape (a divisor guarded or ranged at a closed 0). `ddt_of_a_ramp_held_in_a_variable.va`:
  `V(n) <+ 1.0e9 * $abstime`: the host draws `$abstime` in [0, 1), so 1e9·t never overflows; the
  prover is right that an unbounded time can (FC1's `drawTime` gives 1e300).
  `noise_table_resistor_device.va`: `V(p,n)/R`; read `R`'s range in the fixture first.
- **Edit** in `candidates`: for every finite end of a `from` range push both the end (when
  closed) **and** the next double inside it; when the range admits them, push
  `math.floatTrueMin(f64)` and `-math.floatTrueMin(f64)`. The dedup and `admits` filter below
  stay. `witness_points_max` stays 4,096 (the product grows by at most 2 per parameter; past it
  the seeded picks already apply).
- **Settle.** `diff-float -Dfloat-rebaseline=true -Dfloat-filter='rlc|static_switch|noise_table_resistor_device|ddt_of_a_ramp'`:
  each of the 8 units either appears in `zig-out/float.certs.new` or prints `no witness`. A unit
  that still has no witness is an imprecision of `src/Air/Interval.zig` (the prover could prove
  it and does not): it keeps its `comp.xfail` line with owner `rw-zero` and the printed unit, and
  the lead decides between a transfer fix and a `label`-free ruling. Do not widen the search to
  inputs outside the declared ranges.
- **Red first.** The planted fault diag-text Z3 names (`witness` returning false always: every
  `new` line fails) still turns red; a unit test: `parameter real r = 1 from [0:inf); analog if
  (r > 0) I(p,n) <+ V(p,n)/r;` has a witness (today: none).

#### ZL. A `label` certificate for a W0650 both sides print (53 comp lines; M)

- **Depends on** FC1+FC2 (same file). Decided by diag-text open question 2: Z2's edits, then
  count; over about ten units left, a third certificate kind instead of chasing the old walk.
- **Root cause (VERIFIED: four fixtures run on both drivers today, the other 49 by the gate's
  first differing line; the counts are by that line).** The two IRs differ (SSA values against
  slots), so "the first value the proof lost" and where it was written differ:

  | Shape | Lines | Example (old → new) |
  |---|---:|---|
  | old has no span for the culprit (a phi or probe is a block parameter: `src/prove/message.zig` `valueSpan` returns none, so `b.point`), new has one (`refLoc`, so `b.label`) | 19 | `jump_continue.va`: `^ a computed expression …` → `^` then `- a computed expression …` on its own line |
  | old names the unbounded parameter leaf, new stops at a computed value | 14 | `param_given.va`: `an expression of parameter `gain`` → `a computed expression` |
  | same text, another span (start or width) | 9 | `modulo_integer_dynamic_zero.va`: col 5 width 1 → col 15 width 9 |
  | another source line | 5 | `conditional_contribution.va`: line 29 → 30 |
  | another instance's parameter | 2 | `paramset_selected_after_generate.va`: `g1.u1.gain` → `g2.u4.gain` |
  | other (elided `...` rows, gutter width) | 4 | `rc_ac.va` |

  In every case the headline and the `-->` line of the unit agree (unit numbers are the same
  contribution on both sides: VERIFIED on `idt_integral.va`, where old prints units 0-7 and new
  0, 2, 4 with equal names); what differs is the snippet, the label and the culprit's help line.
  Four fixtures (`limit_with_derivative`, `ddt_charge`, `table_snapshot_collapse`, `sampnhold`)
  also have a unit only one side prints: they need their L1 line as well.
- **Data.** `float.certs` gains a third side word: `<path> <unit> label`. Meaning: both drivers
  print a W0650 for the contribution; only its headline and `-->` line are compared.
- **The edit.**
  1. `tests/differential/comp/judge.zig`: `pub const Side = enum(u8) { old, new, label };`
     `dropCertified` gains a second loop: for a cert `{ unit, .label }` when **both** streams
     have a block for `unit` and the two blocks' first two lines (headline, `  --> …`) are
     byte-equal, replace each block's text by those two lines and set `used`. Blocks whose first
     two lines differ are left whole (the fixture stays listed). The summary count is not
     touched (both sides keep the block).
  2. `tests/differential/comp.zig` and `float.zig` `readCerts`: accept `label`
     (`std.meta.stringToEnum(judge.Side, …)` already does once the enum has it).
  3. `float.zig` `check`, new prong `.label`: the unit must be `.strict`
     (`"the new side rates the unit .optimized"` otherwise); then the label must point into the
     unit's own slice, by an oracle that shares nothing with `Float/verdict.zig`:
     `const slice = try falsify.oracleSlice(arena, an.air, roots[c.unit].refs);` (already
     computed above), `const locs = try air_passes.instLocs(arena, comp);` (new `pub fn
     instLocs(a: Allocator, comp: *Compilation) ![]const Diag.Loc` in
     `src/next/Compilation/air_passes.zig`: the two lines of `run` that fill `locs` from
     `an.srcs`, moved into it; `run` calls it), `const d = try comp.getAllErrors();` then for
     the W0650 message whose `msg` starts `unit {c.unit} `: if `d.labels(i).len == 0` the culprit
     had no location and the certificate holds; else `d.labels(i)[0].loc` must equal `locs[k]`
     for some `k` with `slice[k]`; else `"the label points outside the unit's slice"`.
  4. `float.zig` `rebaseline`: for a unit both drivers print (`both` is true today and the loop
     `continue`s), compare the two blocks' text; when they differ and their first two lines are
     equal, run `check(.label)` and print `<path> <unit> label` or `UNCERTIFIED … label: <why>`.
- **Cannot hide.** A `label` line removes from the byte comparison only the snippet, label and
  culprit help of one unit, and only after `diff-float` showed that the new label names code
  the unit's value depends on. The headline (which unit, which contribution, the count) and the
  location stay compared byte for byte. A `label` line for a unit whose blocks agree is `STALE`
  in diff-comp, as any unused certificate.
- **Old-side oracle.** `src/prove/verdict.zig` `firstNotFinite`, `warnNotFinite`;
  `src/prove/message.zig` `valueSpan`, `unboundedLeaf`. No LRM clause: W0650 is VerA's own lint.
- **Red first.** `judge.zig` tests: "a label certificate keeps headline and location, drops the
  snippet"; "it drops nothing when the `-->` lines differ". `float.zig` planted fault: in `Air/Float/verdict.zig` `warnNotFinite` label
  `air.mainBody()[0]`'s location instead of the culprit's: every `label` line whose first
  instruction is outside the slice fails. Revert.
- **Commands.** `test-comp` (judge's tests), `check`, `diff-float -Dfloat-rebaseline=true`
  (unfiltered: it is the list's source), `diff-float`, then the lead's comp rebaseline.
  Expected: 53 lines out, or a named `UNCERTIFIED … label` per fixture left.
- **Traps.** `judge.zig` and `comp.zig` are P5a's later (lane D): ZL lands first. Do not start
  matching W0650 text loosely anywhere else. `subckt_source_card_drives_the_node.va` differs only
  under `--run` (its lint streams agree): the rebaseline's `--lint` will not list it; if it
  stays, give it a `label` line by hand only after `diff-float` checks it (run step 4's check
  through `-Dfloat-filter`).

#### TX1. Message words and notes: 40 lines, 27 rows (M; lane B, after ZL)

- **Depends on** nothing in code; lane A edits the same files (`access.zig`, `expr.zig`,
  `contrib.zig`, `hier.zig`, `op.zig`, `control.zig`): rebase before each push, the hunks are one
  `fail` call each. `hier.zig` and `access.zig` rows after the lead merged C14 (done, 3d0374f2).
- **Root cause (VERIFIED for every row: both drivers run on the fixture today).** The new side
  raises the right code where the old one did, with other words. The old text is the oracle
  (diff-comp compares bytes); none of these is an LRM question.
- **Tools.** `Sema.fail(code, file, src, fmt, args)`; `Sema.failRule(why, …)` where
  `Sema.Why{ .note, .help, .suggest, .part, .rule, .name, .nums }` puts a `= note:`/`= help:`
  line under the report and `.suggest` a did-you-mean rewrite (diag-text T3's mechanism,
  `src/Sema.zig`); `Sema.failArg(code, file, call, args, k, …)` points at argument `k`.
- **Rows.** "Site" is the `fail` call to edit, named by file and the words it prints today
  (`grep -n` the quoted words). "Must print" is the old driver's text; where a line number and
  column follow, the report must also point there (width in parentheses).

  | # | Fixtures | Site (new words) | Must print |
  |---|---|---|---|
  | 1 | `annex_a_syntax/escaped_system_identifier_rejected`, `ch02_lexical/escaped_system_identifier_rejected` | `expr.zig` E0314 (the unknown-identifier `fail`) | the name as written, with its `\`: `` `\$vt` `` |
  | 2 | `ch03/aliasparam_hierarchical_read_rejected` | `hier.zig` "`{s}` is an alias; reference the original parameter" | `` `child.alternate` is an alias; reference the original parameter `child.gain` `` at the path's first name (11:18, width 5): the path as written (no `$root.<top>.` prefix), then the original's path |
  | 3 | `ch03/aliasparam_hierarchical_system_rejected` | the same | `` … original parameter `$xposition` `` at 12:18 (5) |
  | 4 | `ch03/base_nature_missing_access`, `_missing_units`, `base_nature_required_attributes` | `nature.zig` "`{s}` has no `{s}`; or derive it…" | message `` `X` has no `access` ``; the rest as `Why.help`: ``or derive it from a base nature: `nature X : <parent>;` `` |
  | 5 | `ch03/nonconstant_replication_to_integral`, `ch03/string_to_integral_rejected`, `ch05/return_string_from_integer_function_rejected` | `control.zig` "a string value assigned to a {t}; only a string literal converts (§3.3)" | `assigning a string to integer` (the target's type word), at the assigned **value** (38:24; 33:16 width 5; 39:14) |
  | 6 | `ch03/string_arithmetic_rejected`, `ch03/string_variable_arithmetic_rejected` | `expr.zig` "a string is not a number; §3.3 Table 3-3 gives it no arithmetic" | `a string variable or parameter is not a number; §3.3 Table 3-3 gives it no arithmetic` when the operand is a variable or parameter (a literal keeps today's words: check `string_literal_arithmetic*` stays in agreement) |
  | 7 | `ch03/string_variable_compared_with_number_rejected` | the same `fail`, reached from a comparison | `§3.3 Table 3-3 compares a string only with a string or a string literal; the other operand is integer` (the other operand's type word) |
  | 8 | `ch04/transition_negative_time_rejected` | `op.zig` E0516: the bound is printed with `{t}` of `Bound` | `non-negative` (a `switch` on `Bound`: `positive`, `non-negative`, `negative`) |
  | 9 | `ch05/cross_tolerance_negative_invalid`, `ch05/reject_5_10_3_2_above_negative_time_tol` | `control.zig` "`{t}()` tolerance shall be non-negative" | the argument's LRM name: `cross`: 3rd `time_tol`, 4th `expr_tol`; `above`: 2nd `time_tol`, 3rd `expr_tol` |
  | 10 | `ch05/reject_5_5_5_hierarchical_access_to_missing_branch` | `hier.zig`/`access.zig` E0901 "`{s}` names nothing in the elaborated design" | `` `a1.nosuch` names no net in the elaborated design `` at the path (32:23, width 16): the path as written; "no net" when the path stands in an access function |
  | 11 | `ch06/generate_block_unselected_in_a_parent_module_rejected` | the same | `` `gb` is a generate block its scheme does not select (§6.6.2) `` when the first unresolved name is a generate block of a scheme with another arm selected |
  | 12 | `ch06/uncoerced_implicit_net_hierarchical_reference_rejected` | `access.zig` "the path names a net with no discipline, no analog node" | `` `implicit_link` names no net in the elaborated design `` at 24:20 |
  | 13 | `ch06/root_path_names_no_top_level_instance_rejected` | `hier.zig` E0901 | `` `u.gain` names nothing… ``: no `$root.` in the printed path |
  | 14 | `ch06/mfactor_double_scaling_rejected` | `contrib.zig` "…which every flow contribution is already scaled by (§6.3.6)" | message ``this flow contribution multiplies by `$mfactor` `` at the contribution statement (45:5); `Why.note`: `§6.3.6: every flow contribution is scaled by $mfactor automatically, and "Verilog-AMS does not provide a method to disable" it — so an explicit factor scales it twice`; `Why.help`: ``delete the `$mfactor` factor; read it in a guard if the equation needs to know the multiplicity`` |
  | 15 | `ch06/port_part_select_out_of_range_rejected` | `portbind.zig` "`{s}` is [{d}:{d}], so [{d}:{d}] is not a part of it" (`vb.name`) | the **actual**'s net name in the parent (`bus`), not the child's port (`o`) |
  | 16 | `ch06/untyped_child_port_behavioral_use_rejected` | `access.zig` "`{s}` has no discipline, so `{s}` names nothing on it" + the §3.6.2.4 note | when the net is a port of a child module with no discipline: ``` `c` is a port of `untyped_leaf` with no discipline, so `I` names nothing on it (§6.5.2.1: an untyped port is structural only); declare one, e.g. `electrical c;` ``` and no note |
  | 17 | `ch09/rdist_domain_rejected` | `dist.zig` "`{s}`'s parameter {d} shall be greater than zero" | the parameter's LRM name in backticks: `$rdist_erlang`, `$dist_erlang`: `k_stage`; `…chi_square`, `…_t`: `degree_of_freedom`; every other argument by the name the old table gives it: copy `src/elab/dist.zig`'s two tables (the function that returns `"k_stage"`/`"mean"`, and the rows `.{ "$rdist_erlang", 0, "k_stage" }`) into `dist.zig` |
  | 18 | `ch09/rng_count_range_rejected`, `ch09/rng_fractional_count_rejected`, `ch09/rng_paramset_fractional_rejected` | `dist.zig` "fractional or out-of-range count is unsupported" | ``fractional or out-of-range `degree_of_freedom` is unsupported`` (the same name table as row 17) |
  | 19 | `ch09/sscanf_uppercase_conversion_rejected` | `string.zig` "`{t}` does not support the conversion `%{c}`; §9.5.4.2's codes are …" | message ``$sscanf does not support the conversion `%D` `` (the task name without backticks); `Why.note`: `§9.5.4.2's codes are %d %o %h %x %b %c %f %e %g %s %r %m` |
  | 20 | `verilog-ams/ch02_lexical/unknown_decimal_backend_boundary` | `expr.zig` "`{d}'{s}{c}{s}`: the analog backend cannot execute this" | the literal as written, underscores kept: `` `80'sd?__` `` (print the token's text, not the normalised digits) |
  | 21 | `verilog-ams/ch06_hierarchy/genvar_loop_unknown_initial_rejected` | `genfor.zig` "the initialization of `{s}`" (the E0486 use only) | ``the initialization sets the genvar `i` `` at the assigned value (10:19, width 4) |
  | 22 | `verilog-ams/ch07/digital_function_in_cross_arguments_rejected` | `discrete_check.zig`/`func.zig` E0436 "`{s}`" | `` `dbl`, in the arguments of an analog event, which §7.3.5 puts in the continuous context `` at the call (51:18), with TX2 row n's label on the declaration |
  | 23 | `verilog-ams/ch08/blocking_assignment_to_a_net_rejected`, `nonblocking_…`, `procedural_assign_to_a_net_rejected` | `discrete_check.zig` `netWrite` "`{s}` is a net, and a procedural assignment writes a variable" | by the statement's tag, at the **target** (`lhs`): `.store`: `a blocking assignment (§8.5.3.3) updates a variable`; `.store_nb`: `a nonblocking assignment (§8.5.3.4) updates a variable`; `.proc_assign`: ``a procedural `assign` (§8.5.3.2) writes a variable`` |
  | 24 | `verilog-ams/ch07/free_variable_in_digital_event_control_rejected`, `ch08/a2d_event_on_a_probe_rejected` | `discrete_check.zig` `Digital.inst` E0484 "a probe, or a variable the analog block assigns…" | by what `probeOutside` returned: a `.decl_ref`: `` `smpl`, which the analog block assigns outside any event statement, in the event control of an always block ``; an access call: `` `V(...)` in the event control of an always block `` (the access function's name) |
  | 25 | `ch06/defparam_upward_value_cycle_rejected` | `defparam.zig` "…its value reads the cycle {s}, which no replacement ends" | each cycle member with its instance path: `` `w.y` → `w.x` → `w.y` `` |
  | 26 | `ch06/variable_name_stops_at_a_module_boundary_rejected` (E0314), `ch03/flow_on_potential_only_net` (E0501) | the two `fail`s | `Why.suggest`: ``did you mean `m.b4_vstop_shared`?`` / ``did you mean `SFV`?`` with the rewrite at the name (the old candidates: the module's variables by qualified name; the discipline's access function names). The renderer exists: `src/next/Compilation/errors.zig` turns `suggest` into `b.suggest(.{ .loc, .replacement }, "did you mean `{s}`?")` before the note |
  | 27 | `verilog-ams/annex_a_syntax/udp_declared_and_instantiated` | `walk.zig` W0252 "`{s}` primitive" | for a UDP instance the name without backticks, and one W0252 per instance in source order (`b8_udp_mux` before `b8_udp_dff`); a built-in gate keeps its backticks (`` `and` primitive ``) |

  (Paths without a prefix are under `verilog-a/`.)
- **Red first.** One `expectFailure`-style unit test per row in `src/Sema/lower_test.zig` (the
  helpers T2 added compare the whole rendered report): each fails before its edit. Planted
  fault for the batch: swap rows 17's name table entries for `erlang` and `chi_square`:
  `rdist_domain_rejected` goes red in the filtered diff-comp.
- **Commands.** `test-sema`; `diff-comp -Dcomp-filter='<the row's fixture names joined by |>'`
  (the small lock) per commit; the lead's rebaseline at the end. `diff-lower` must stay 0
  (codes do not move).
- **Traps.** Rows 10-13 share E0901's two sites with C14 (merged): read the function before
  editing, C14 added E0998 beside it. Row 6 must not change a literal operand's words. A row
  that turns out to need a code change is not this card's: stop and report it.

#### TX2. Locations: 32 lines, 19 rows (M; lane B, after TX1)

- **Root cause (VERIFIED per row).** Right code, right words, the caret on another token; or no
  location at all; or the old report's second location is missing. `Sema.failed` rows carry one
  `src` and a `part`; nothing carries a second location.
- **Step 0 (rows n, o and TX1 row 22; 6 lines): a failure may carry one label.**
  `src/Zcu.zig`: the `failed` table gains two columns, `label_src: Vir.Inst.Ref = .none` and
  `label: InternPool.String = .empty`; `Sema.Why` gains `label_src: Inst.Ref = .none`,
  `label: []const u8 = ""`; `failRule` stores them; the renderer of failures
  (`src/next/Compilation/errors.zig`, where `note`/`help` are added to the builder) calls
  `b.label(instLoc(label_src), "{s}", .{label})` when set. The label's file is the failure's.
- **Rows** (old → new position; "at" says what the old caret is on):

  | # | Fixtures | Code, site | Must point at |
  |---|---|---|---|
  | a | `annex_d/signal_flow_flow_access_rejected`, `annex_d/signal_flow_potential_access_rejected`, `ch01/sf_flow_on_inout`, `ch01/sf_potential_on_inout`, `ch03/wrong_access_function` | E0360, `net.zig` | the port's name in the module header's port list (18:40), not its `inout` declaration (19:9); and `Why.help`: ``declare `p` as `input` or `output` ``. `wrong_access_function` then shows a second report: E0501 must read `` `V` is not an access function of `p` `` with `Why.suggest` ``did you mean `RightAccess`?`` and `Why.note` `` `p` is of discipline `ch3_right_d`, whose potential nature declares `access = RightAccess` `` |
  | b | `ch03/genvar_assigned_outside_loop` | E0313, `control.zig` | the assignment's target (32:9, width 5), not 32:15 |
  | c | `ch03/genvar_nonstatic_loop_control` | E0419, `genfor.zig` | 26:31 (the step's right-hand side), not 26:20 |
  | d | `ch03/replication_nonconstant_real_multiplier_rejected`, `ch04/replication_negative_count_rejected`, `ch04/replication_real_count_negative_rejected` | E0327, `string.zig` | the count expression (one past the `{`), not the `{` |
  | e | `ch04/integer_concatenation_wider_than_32_bits_rejected` | E0217, `bits.zig` | 11:25, not 11:21 (run both to see which operand; the old caret is the operand that crosses 32 bits) |
  | f | `ch04/noise_table_part_select_out_of_range_rejected` | E0310, `aggregate.zig`/`array.zig` | the part select's first bound (16:60); today the report has **no** location (`src` is `.none` or a literal: use `failRule` with `.part`) |
  | g | `ch04/reject_absdelay_vera_interp_parameter`, `ch04/reject_absdelay_vera_interp_value` | E0524, `op.zig` | the attribute's name `vera_interp` (15:8 and 11:21, width 11), not its value |
  | h | `ch05/case_duplicate_default_invalid` | E0427, `case.zig` | the `case` keyword (22:5, width 4); today no location |
  | i | `ch05/event_on_a_system_function_rejected` | E0706, `control.zig` | the event expression (12:7, width 8), not the `@` |
  | j | `ch06/defparam_rhs_not_constant_rejected` | E0363, `defparam.zig` | the overridden parameter's declaration in the child (34:18), not the `defparam` (28:16) |
  | k | `ch06/oomr_variable_read_rejected` | E0910, `expr.zig` | the path's first name (20:18, width 6); and `Why.note`: `§6.7.1 permits a hierarchical parameter, branch probe or analog function; a variable is the one entry on that list it forbids` |
  | l | `ch09/numeric_string_real_rejected` | E0819, `format.zig` | the operand (10:26, width 3) through `failArg`; today no location |
  | m | `ch09/sscanf_from_real_rejected` | E0813, `string.zig` | the first argument (23:20, width 3) through `failArg`, not the task name |
  | n | `verilog-ams/ch07/both_contexts_assignment_rejected`, `ch07/both_contexts_output_actual_rejected` (E0432), `ch05/analog_initial_digital_access_rejected` (E0431) | `discrete_check.zig` `Analog.write`, `Initial.inst` | primary unchanged; add step 0's label on the digital process's write of the variable (`initial sampled = 1.25;`); the label's words are the old driver's (run it: the line under the second snippet) |
  | o | `verilog-ams/ch07/digital_function_from_analog_rejected`, `ch07/digital_function_from_analog_unsupported` | E0436, `func.zig` | primary at the **call** (66:9 width 10; 34:18 width 13); step 0's label on the function's declaration: `` `dig_helper` is declared here, without `analog` `` |
  | p | `verilog-ams/ch07/digital_string_read_in_analog` | E0437, `discrete.zig` | the digital write of the string (11:14), not its declaration (9:10) |
  | q | `verilog-ams/ch07/event_bounds_absdelta_negative_delta_rejected`, `…negative_expr_tol…`, `…negative_time_tol…`, `…noninteger_enable…` | E0517, `discrete_check.zig` `absdelta` | the offending argument through `failArg` (13:27, 13:37, 13:33, 14:41), not the `absdelta` name |
  | r | `verilog-ams/ch07/initial_value_does_not_fold_rejected` | E0433, `discrete.zig` | 11:11 (the target), not 11:13; and `Why.note`: `an initial block runs once, before the analysis, so a value it computes from anything the analysis produces does not exist yet` |
  | s | `ch04/access_three_nets_rejected` | E0207, `access.zig` (F1(c)'s report) | same place; add the caret text ``expected `)` `` (the builder's `point`) and `Why.help` ``insert `)` after the previous item`` with the insertion the old report draws (`+` under the column). HYPOTHESIS that `Why.suggest` can carry an insertion: read `errors.zig` where `suggest` is rendered; if it replaces a span only, pass the empty span at the `,` |

- **Red first.** A unit test per row asserting the rendered `-->` line; for step 0, a test that
  a failure with a label renders two snippets. Planted fault: `failArg` with `k + 1` in row q:
  the four absdelta fixtures go red.
- **Commands.** As TX1. **Traps.** A location change must not change the code's stage
  (`tests/differential/stages.zig`) or diff-lower's codes. Rows a and j move the caret to a
  declaration: the file may differ from the use's (an included header): pass that file.

### 3.3 Lane A: lowering (impl-lower-codes)

#### The live cards of `research/plan/lower-codes.md` (pointers; not copied)

| Card | Lines now (comp + lower) | Still valid as of | Delta since the card was written |
|---|---|---|---|
| C14 | 8 + 2 | merged at 3d0374f2 (`5a5bad21`, `6f0b98e3`) | **No code left.** The 8 comp lines are its rejected fixtures (`hierarchical_contribution_*_rejected`, `hierarchical_switch_branch_rejected`, `hierarchical_reference_to_a_variable_rejected`, `external_genblk_reference_unsupported`, `oomr_function_unsupported`, `oomr_in_parameter_declaration_rejected`, `unnamed_generate_instance_reference_rejected`); the 2 lower lines (`named_block_local_by_hierarchical_name`, `generate_block_name_found_in_a_parent_module`) left comp at the merge. The lead's next diff-lower and diff-comp rebaseline settles them; a line that stays is reported back to lane A with its printed reason |
| C13b | 0 | merged at 3d0374f2 (`6823c986`) | done; both spice lines are out of both lists |
| C18 | 16 + 16 | `src/Sema/decl.zig` `declareArray` (E0352 "an array bound is not constant", `array_cells_max = 1 << 16`); no `src/Sema/regsel.zig` yet | Two more comp lines are its rule h (E0222): `discrete_bus_over31_rejected`, `reject_clog2_reg_width` (owner tag `rw-codegen (codegen)`: the old side raises E0222 after lowering). `indexed_part_select_read_in_analog` (old E0329, new E0512 "`slice_up`") is its selects row; `tests/suite.xfail` lists that fixture as legal source both refuse, so its target is the **code** E0329, not acceptance |
| C19 | 4 + 4 | `src/Sema/access.zig` `access` (`s.react_written.contains(row)` then E0512), `src/Sema/op.zig` `checkPlace`/`isStatic`, `src/Sema/reactive.zig` `term` (E0512 "a reactive term of this shape") | `isStatic` already has `.load => s.static_loads.contains(i)` and `static_slots`: item 2(b)'s last sentence (register a parameter array's `load`) is partly in place; run the lint named there before adding anything. W0650 old-only blocks sit behind these four fixtures: the lead's L1 rerun follows the merge |
| C12 | 12 + 11 | `src/Sema/discrete.zig` `switchTerminals` exists and raises nothing; no E0960 or E0483 in `src/Sema` | The ten bridge fixtures no longer print E0512 "an access of a name with no node". They print E0315 "`cm`", E0501 "`V` is not an access function of `el`" and E0369 "case equality on a real operand": the connect module's own ports, card C12b, which lands in the same commit. `gate_generated_connect_name_defparam`'s comp line is now a run difference (old prints W0252 for the gate before W0650): after C12 it is TX1 row 27's order rule |
| C8 | 19 + 19 | no `src/Sema/alias.zig`; every fixture prints E0315 "net must be read through an access function: `local_node`" (or the alias target's name) | none; `supply_sensitive_bridge_via_connect_rule` moved to C12b (its E0315 is `vdd` on a connect module) |
| C20 | 2 + 2 | `src/Sema/simprobe.zig` `lower` (E0823 for any name that does not fold) | Only the run-time `$simprobe` edit is left. `simprobe_name_from_string_variable` (old E0817, new E0823): after the edit a name from a string variable **with no fallback** is still E0823 on the new side and E0817 on the old; `tests/suite.xfail` already says E0823 is the right code, so it becomes a `lower.rulings` + `comp.rulings` line citing §9.16 (the lead's, one line each). `function_return` and `connect_insertion_upper_from_ooc_below` left the lists. `clog2_nested_contexts` is WN1 |

Order in lane A: MX2 → C18 → C19 → C12 + C12b → C8 → C20 → C9b → CX1 → F2a (file order of
lower-codes §3: `expr.zig` C18 before C19; `access.zig` C19 before C8; `discrete.zig` C18 before
C12).

#### MX2. E0484 on a variable assigned only inside an analog event (2 comp, 2 lower; S; do it first if lane A has a free hour: it is a wrong refusal)

- **Lines.** `verilog-ams/ch07_mixed_signal/changed_analog_assignment_fires.va`,
  `same_value_analog_assignment_fires.va`: old accepts, new E0484 at `always @(smpl)`.
- **Root cause (VERIFIED symptom with four probes on today's binaries; the mechanism is the
  card's first step).** Module: `real smpl; integer n; initial n = 0; always @(smpl) n = n + 1;
  analog begin <A> <B> end`.

  | `<A>` | `<B>` | old | new |
  |---|---|---|---|
  | (nothing) | `V(out) <+ 1.0;` | E0484 | none |
  | `smpl = 2.0;` | `V(out) <+ 1.0;` | E0484 | E0484 |
  | `@(timer(5n, 10n)) smpl = 1.0;` | `V(out) <+ 1.0;` | none | **E0484** |
  | (nothing) | `V(out) <+ smpl;` | E0484 | none |

  The rule (VAMS-2023 §7.3.6.1, §8.5.1): a digital event control may wait on an analog variable
  "only assigned values in analog event statements". Old: `src/analog/discrete_check.zig`
  `freeVarOutsideEventFn`: an analog-owned name the digital side reads
  (`Lowered.discrete_reads`) whose held state is not `.event` is E0484; so a variable never
  assigned in an event is refused, one assigned only in events is accepted. New:
  `src/Sema/discrete_check.zig` `Free` collects "the variables an analog block assigns outside
  every event statement" (`skips` returns true for `.event_wait`) and `Digital.inst` refuses a
  `decl_ref` in that set. Row 3 shows the set holds a variable whose only assignment is under an
  `event_wait`; rows 1 and 4 show the rule is the complement of the old one.
- **The exact question for row 3, and where the answer is.** Does `walk` enter the body of an
  analog `@(…) stmt`? Read `lib/std/vams/AstGen/stmt.zig` `.event_stmt` (it emits
  `Inst.EventWait{ .event, .body }`) and `discrete_check.zig` `walk` (it calls `v.inst` and then
  `continue`s when `v.skips(tag)`). If the assignment is also a member of the enclosing body
  (not only of `EventWait.body`), `walk` visits it there: print `vera-next`'s Vir for the probe
  (`src/Sema/test.zig`'s dump helper) and look for the `store` twice.
- **Edit.** Replace `Free` by the old rule's set: `EventOnly` = the variables the analog block
  assigns, each with a flag "some assignment stands outside every `event_wait`". Collect with
  one walker that tracks event depth: `inst` on `.event_wait` cannot see depth, so give `walk` a
  `depth_events: u32` the walker's `enter`/`leave` hooks bump (or walk `EventWait.body` from
  `inst` itself with a second walker value `{ .in_event = true }` and `skips` it afterwards).
  `Digital.inst` then refuses a `decl_ref` of an **analog-owned** variable (one no digital
  process writes: `discrete.writes`' `owned` is its complement) unless it is in the set with the
  flag clear. A variable no analog block assigns at all is refused (rows 1 and 4).
- **Red first.** Four `lower_test.zig` tests, one per probe row, with the expected column "old";
  rows 1, 3 and 4 fail today. Planted fault: treat `initial_step` as not an event statement: a
  variable assigned under `@(initial_step)` then turns E0484 (add that as a fifth test: old
  accepts it, checked with probe `@(initial_step) smpl = 1.0;`).
- **Commands.** `test-sema`; `diff-lower -Dlower-filter='analog_assignment_fires|free_variable_in_digital|a2d_event_on_a_probe|ch07_mixed_signal|ch08_scheduling'`;
  `diff-comp` with the same filter. Lists: lower -2, comp -2.
- **Traps.** TX1 row 24 edits the same `fail`'s words: whoever lands second rebases one line.
  `free_variable_in_digital_event_control_rejected` must stay E0484.

#### C12b. A connect module's own ports (6 comp, 6 lower, and the ten bridge lines of C12; M; one commit with C12)

- **Lines.** `verilog-ams/ch03_data_types/mixed_port_with_connect_statement`,
  `ch07_mixed_signal/analog_signal_is_never_segmented`, `connect_module_manually_inserted`,
  `merged_groups_per_connect_module`, `split_segments_keep_own_state`,
  `supply_sensitive_bridge_via_connect_rule`; and C12's `prim_connect_*`,
  `gate_connect_bridge_drives_gate_input`, `default_discipline_primitive_bridge`.
- **Root cause (VERIFIED).** `src/Sema/discrete.zig` `discreteDecl`, arm `.io`:
  `if (unit.module.flags.kind == .connectmodule) return false;` with the comment "a connect
  module's ports stay its insertion's nodes (§7.8; C12 owns their bridging)". So in a connect
  module (`connectmodule d2a(cm, el); input cm; output el; logic cm; electrical el;`) the
  discrete port `cm` is never a row: reading it is E0315 "net must be read through an access
  function: `cm`" (4 fixtures, and `vdd` in the supply-sensitive one), `cm === 1'bx` is E0369
  "case equality on a real operand" (4 bridge fixtures), and where the port's resolved discipline
  is taken from the wrong end, `V(el)` is E0501 "`V` is not an access function of `el`" (5).
- **What the old side has** (VERIFIED from today's `diff-lower -Dlower-why` reasons in
  `lower.xfail`):

  | Fixture | Old table row | New table row |
  |---|---|---|
  | `mixed_port_with_connect_statement` | `node 0 d__b1_d2a__electrical.el net` | `node 0 d net` |
  | `analog_signal_is_never_segmented` | `node 0 d__m03_d2a__electrical.el net` | `node 0 d net` |
  | `connect_module_manually_inserted` | `param u.rin real local = 1e3 from(0e0:inf)` (row 1) | `node 1 d net` |
  | `merged_groups_per_connect_module` | `param a__m03_a2d__ddiscrete.rin real local = 1e3 from(0e0:inf)` (row 2) | `node 2 a__m03_d2a__ddiscrete.cm net` |

  So on the old side: an inserted bridge instance is named `<signal>__<connect module>__<discipline>`
  (`src/elab/insert.zig`, the two `a.print("{s}__{s}__{s}", …)`; the new side forms the same name
  in `src/Sema/connect.zig`); its **continuous** port is a node named `<instance>.<port>` when the
  signal it sits on is digital (the digital net `d` is no node); its **discrete** port is never a
  node (no `….cm net` row exists on the old side): it is the digital signal's value, read through
  the bridge.
- **Edit.**
  1. `discrete.zig` `discreteDecl`: delete the `connectmodule` early return. A connect module's
     port is discrete exactly as any module's: by its own declared discipline (`net.ownDiscipline`),
     which a connect module always has. `cm` then gets C9's row (`declare`) and C10's `__xz` row
     when it is read with `===` or a four-state `case`.
  2. `src/Sema/portbind.zig` `bindBridges`/`bridgeNets` (LN4(b)'s `Sema.prim_bridges` rows carry
     `.bridge`, `.unit`, `.net`): the bridge's discrete port binds to the digital signal's **row**
     (C9's `parentRow`, the value a child port reads when it is connected to a discrete parent
     net), not to a node; its continuous port binds to the signal's node when the signal is
     continuous, else to a new node named `<instance>.<port>` appended where the old side appends
     it (run the dump below on `mixed_port_with_connect_statement`: the old row index is the
     answer; HYPOTHESIS that it is "in place of the digital signal's node").
  3. `src/Sema/access.zig`: the E0501 on `V(el)`: the access's discipline must be the port's own
     declaration inside the connect module (`electrical el;`), which C9's commit already prefers
     for an own net ("an own net's declared discipline wins over its segment's resolution"):
     HYPOTHESIS that the same preference is missing for a **port**; settle with
     `vera-next --lint verilog-ams/ch07_mixed_signal/split_segments_keep_own_state.va` after
     step 1: if E0501 remains, apply `net.ownDiscipline` first in `access.zig`'s discipline
     lookup for an `.io` of a connect module.
- **Old-side oracle.** `src/elab/insert.zig` (names, where a bridge is inserted),
  `src/analog/node_discipline.zig` (which end is a node). LRM: VAMS-2023 §7.7, §7.8.
- **Red first.** `lower_test.zig` `expectTables` on a two-module source (a `connectmodule` with
  `cm`/`el`, a `connectrules`, a digital `reg d` driving an electrical port): the node row is
  `d__<cm>__electrical.el`, no `cm` node row; and `expectNoCode` for `if (cm === 1'bx)` inside the
  connect module. Planted fault: bind the discrete port as a node: the first test goes red.
- **Commands.** `test-sema`; `diff-lower -Dlower-dump='mixed_port_with_connect|never_segmented|manually_inserted|merged_groups|split_segments|supply_sensitive|prim_connect|gate_connect|default_discipline_primitive'`;
  `diff-codegen -Dcodegen-filter='connect|prim_connect|segment'`; `diff-comp` with the dump's
  filter. Expected: lower -6 and C12's 11, comp -6 and C12's 12.
- **Traps.** `discrete.zig` `mark`/`declare` row order is diff-lower's subject (C9, C10, C11
  landed there): add no row before an existing one. `prim_connect_vector_terminal_rejected` and
  `primitive_generated_ports_unsupported` keep E0929/E0907.

#### C9b. Row names of a port, a child's net and a merged wreal (5 comp, 6 lower; M)

- **Lines and today's first difference (VERIFIED: `lower.xfail`'s reasons).**

  | Fixture | Old row | New row | Reading (HYPOTHESIS until the dump) |
  |---|---|---|---|
  | `verilog-ams/annex_a_syntax/output_variable_port_written` | `node 1 o net port` | `node 1 t net port` | a top-level port keeps its **own** name; the new side names it after what it is connected to (`parentRow`'s rename applied at the root) |
  | `verilog-ams/ch03_data_types/wreal_wire_port_merge` | `param link real = 0e0` (row 1) | `node 1 link net` | a `wire` merged with a `wreal` through a port is a real-valued row, not a node (C9 made a `wreal` net no node; the merged `wire` side is not) |
  | `verilog-ams/ch07_mixed_signal/a2d_example_undriven_dnet_reads_z` | `node 0 dnet net port` | `node 0 anet net port` | two ports, row order: the old side lists the digital port first |
  | `verilog-ams/ch07_mixed_signal/x_case_equality_input_net` | `param d integer = 0` (row 2) | `param u.dnet integer = 0` | a child's digital input connected to a parent net is the **parent's** row (`d`), not a child-prefixed one |
  | `verilog-a/ch09_system_tasks/strobe_flow_read_inside_array_pattern_argument` | `contrib flow direct br1 p n` (row 2) | `node 2 flow(p,n) branch_flow` | a flow read inside an assignment pattern mints a branch-flow unknown; the old side reads the retained contribution sum (C17's residue) |
  | `verilog-a/ch04_expressions/function_array_slice_actuals` | `held m` (row 3) | `limit_slots 0` | a `held` row is missing: an array the function's slice actual writes is held on the old side |

- **The one command that turns each HYPOTHESIS into a fact:**
  `tools/build-slot.sh W diff-lower -Dlower-dump='output_variable_port_written|wreal_wire_port_merge|a2d_example_undriven_dnet_reads_z|x_case_equality_input_net|strobe_flow_read_inside_array|function_array_slice_actuals' > d.log 2>&1`:
  it prints both sides' whole tables per fixture. Each row of the table above is then one edit:
  1. `src/Sema/discrete.zig` `declare` (`parentRow`): do not rename a port of the **root** unit.
  2. `src/Sema/net.zig` `nets`/`ports`: a net merged (by a port connection) with a `wreal` net is
     `wreal` too: `discrete.isWreal` must look through `portbind`'s merge (the net's bound row).
  3. `discrete.zig` `declare`: port rows in the old order (`src/analog/` `discrete_reads`
     insertion order: digital-owned ports before analog ones of the same module; the dump shows
     the full order).
  4. `discrete.zig` `declare`: a child's input bound to a parent row takes the parent's row
     (`parentRow` exists for this; the `__xz` companion path added by C10 bypasses it:
     `addRow` is called with the child's name).
  5. `src/Sema/access.zig` `access`, arm `.flow`, when the read stands inside an aggregate
     argument (`aggregate.zig`): reuse the retained sum as a plain read does (C17 made patterns
     lower their operands through another path; find the call that passes `.unknown` where the
     plain path passes the retained row).
  6. `src/Sema/func.zig` `call` (array actuals, C17): an output slice actual marks the array
     held (`held_writes.zig`), as a whole-array actual does.
- **Old-side oracle.** The dump's left column. LRM where it matters: §3.7.1 (wreal), §7.3.2.
- **Red first.** One `expectTables` test per row with the old row text; each fails first.
- **Commands.** `test-sema`; the dump; `diff-codegen -Dcodegen-filter` on the six names;
  `diff-comp` on them. Lists: lower -6, comp -5.
- **Traps.** These six are what C9, C10 and C17 left with a printed reason; do not reopen what
  those cards cleared (run the three cards' filters: `wreal|discrete|port`, `xz_|a2d_|x_case`,
  `function_array|array_pattern`).

#### CX1. Sized concatenation at run time, and two codes C7 left (4 comp, 3 lower; M)

- **Rows.**

  | # | Fixture | Old | New (VERIFIED) | Edit |
  |---|---|---|---|---|
  | a | `verilog-a/ch04_expressions/concatenation_unsized_rejected` (`{1, 4'b0101}`) | E0216 "concatenation operand has no bit width" (title only) | E0512 "a concatenation of sized integers is not lowered by Sema yet" | `src/Sema/string.zig`, the concatenation lowering that ends in `refuse`: an operand that is an **unsized literal** is `s.fail(.E0216, file, operand, "", .{})` (the title is the whole message). Old: `lib/frontend/parser/concat.zig` |
  | b | `verilog-a/ch04_expressions/replication_zero_effect` (`{1'b1, {0{bump(count)}}, 4'b0101}`, `{4{bump(count)}}`) | accepted; prints 21, and `count == 1` for both | E0512, the same `refuse` | lower the concatenation at run time: each operand once, left to right, into a temporary; its width is the literal's size, 32 for an integer expression or an integer function's result; result = operands packed MSB first, truncated to 32 bits when assigned to an integer (so `{4{x}}` of a 32-bit `x` keeps its low word); a replication evaluates its operand **once** and repeats the bits; a zero count evaluates the operand once and contributes no bits. Emit with `iand`/`ishl`/`ior` over i64 and a final 32-bit wrap (`expr.coerce` to `.integer`). Old: `src/analog/expr_concat.zig` `lowerConcat` |
  | c | `verilog-a/ch04_expressions/constant_expression_reads_a_probe_rejected` | E0337 and E0363 | E0363 only | the parameter default `gain = V(p)` where `p` has no discipline: the old side also reports E0337 "`p` has no discipline, so `V` names nothing on it" at the access. `src/Sema/param.zig` (the E0363 site): before failing E0363 for a default that reads an access function, run the access's discipline check (`access.zig`'s E0337 `fail`) on it |
  | d | `verilog-ams/ch07_mixed_signal/probe_of_a_discrete_net_in_digital_rejected` | E0501 "`V` is not an access function of `dn`" | accepted | a `V(dn)` in a **digital** process on a discrete net: `src/Sema/discrete_check.zig` `Digital.inst`, arm `.call`: when `access.accessCall` answers and the net's discipline is discrete (`!continuous`), `s.fail(.E0501, …, "`{s}` is not an access function of `{s}`", …)`. Old: `src/analog/discrete_check.zig` |

- **Red first.** `expectCode` E0216 (a), a value test `{1'b1, {0{f(c)}}, 4'b0101} == 21` with
  `c == 1` after (b), `expectCodes` {E0337, E0363} (c), `expectCode` E0501 (d). Planted fault for
  (b): evaluate the replicated operand `count` times: `count == 1` goes red.
- **Commands.** `test-sema`; `diff-lower -Dlower-filter='concatenation|replication|constant_expression_reads|probe_of_a_discrete'`;
  `diff-codegen -Dcodegen-filter='replication|concatenation'` (row b builds); diff-comp on the
  four. Lists: lower -3, comp -4.
- **Traps.** `bits.zig` (all-literal concatenations, E0217) is not touched: (b) is the path for a
  concatenation with a non-literal operand only. `string.zig` `concat` also serves string
  concatenation: branch on the operand types before anything.

### 3.4 Lane C: codegen and run

#### WN1. `$clog2` evaluates its argument at the argument's own width (2 comp, 1 lower; M; a wrong number, first in the lane)

- **Lines.** `verilog-a/ch09_system_tasks/clog2_nested_contexts.va` (`//! param a = 7`; first
  failing check: `folded narrow intermediate got=2 want=4`), `verilog-ams/ch09_system_tasks/clog2_inferred_parameter_width.va`
  (`a card value is an unsized integer got=4 want=8`).
- **Root cause (VERIFIED in the code).** `src/Sema/eval_fn.zig` `sysCall`, the `clog2` arm:
  `const width = sign.clog2WidthGiven(env.vir, args[0], Given{ .env = env }) orelse 32;
  return .{ .int = fold.clog2(vals[0].asIntExact() …, width) };` where `vals[0]` came from
  `env.ref(a)`: the argument is evaluated as an ordinary 32-bit Verilog-AMS integer expression
  and only the **result** is masked to `width`. IEEE 1364-2005 §5.4.1: every context-determined
  operator inside the argument works at the argument's self-determined width.
  `$clog2((4'sh7 + 4'sh1) / 4'sh2)`: at 4 bits 7 + 1 wraps to -8, / 2 is -4, the bit pattern is
  1100 = 12, `$clog2(12)` = 4. The new side computes 8 / 2 = 4, masks to 4 bits, `$clog2(4)` = 2.
  The run-time call has the same shape (`src/Sema/syscall.zig`: `call_args = { refs[0], width }`:
  the value is lowered as an integer expression, the width rides beside it).
  The second fixture is the width itself: `parameter knob = 4'd1` overridden by a card value
  must be read as an unsized integer of 32 bits... want 8 says the **card value's** width wins
  (HYPOTHESIS: `sign.clog2WidthGiven`'s `given` width for a parameter overridden through the
  harness's `//! param` line, where 158f6494 handled the defparam route only; the fixture's
  header lists its `//! param` lines).
- **Edit.**
  1. Fold: in `sysCall`'s `clog2` arm evaluate the argument with the IEEE 1364 evaluator that
     already exists for digital constants: `const v = (try @import("eval_1364.zig").value(env, args[0])) orelse return null;`
     (`eval_1364.zig`: "Expressions are sized as §5.4/§5.5 size them (a self-determined type,
     then the context propagated down)"). A `Value.int` is a `kernels.Integer.Literal` of the
     argument's width: take its low 64 bits as unsigned (`Eval.intOf` or the literal's words),
     return null for an x/z bit, and call `fold.clog2(bits, width_of_the_literal)`. A `.real`
     keeps today's path (E0892 is raised elsewhere). `eval_1364.zig`'s own `$clog2` typing
     (`.{ .width = 32, .signed = true }`) is for a nested call and stays.
  2. Run time: `syscall.zig`, the `$clog2` arm: when the argument does not fold, lower it through
     a sized walk: new private `fn sizedInt(s, b, r: Inst.Ref, ty: eval_1364.Type) !Ref` in
     `src/Sema/sign.zig` that lowers `r` as today and, after every `add`, `sub`, `mul`, `div`,
     `mod`, `neg`, shift and bitwise node of the Vir expression, wraps the Air result to
     `ty.width` bits (sign-extending when `ty.signed`: `(x << (64 - w)) >> (64 - w)` on i64, or
     an `iand` mask when unsigned). `ty` is `eval_1364`'s §5.5 type of the whole argument
     propagated down (its `common` and `Eval.typeOf` give it); a self-determined operand (a
     shift count, a comparison's operands, a ternary's condition, a nested system call) gets its
     own type, as the fixture's lines 16 to 21 require. Then `call_args = { sized, width }`.
  3. The card-value width (second fixture): after 1 and 2, run it; if `got=4 want=8` remains,
     the `Given` of a `//! param` override lacks its width: `src/Sema/walk.zig` (`env.given_width.put`
     is filled from `g.expr` only): fill it for a driver-given value too (`Config.params`): an
     integer value with no size is 32 bits wide, one past 32 bits is 64 (the fixture's rows
     "a negative card value is 32 bits", "a card value past 32 bits is 64 bits").
- **Old-side oracle.** `src/analog/clog2.zig` `lowerClog2`, `constfold_size.clog2Width`. LRM:
  IEEE 1364-2005 §5.4.1, §5.5, §17.11.1; VAMS-2023 §9.14.
- **Red first.** `src/Sema/test.zig` fold tests: `$clog2((4'sh7 + 4'sh1) / 4'sh2) == 4`,
  `$clog2(8'h80 >> (4'hf + 4'h1)) == 7`, `$clog2(1'b1 ? (4'hf + 4'h1) : 8'h0) == 4` (all from the
  fixture; the first fails today). A run-time twin with a parameter operand through the value
  helper. Planted fault: propagate the context width into a shift count: line 17 goes red.
- **Commands.** `test-sema`; `diff-lower -Dlower-filter='clog2'` (values); `diff-codegen
  -Dcodegen-filter='clog2'`; `diff-comp -Dcomp-filter='clog2'`. Lists: comp -2, lower -1; no other
  `clog2` fixture may enter a list (there are about 30).
- **Traps.** P1 (lane D) renames `kernels` to `std_kernels` in `eval_1364.zig`: whoever lands
  second rebases an import line. `clog2_unsigned_width.va` and
  `reject_clog2_wide_unsigned_carrier.va` pin the wide-carrier rule in `eval.zig`: unchanged.

#### CG2. A `%s` of a string variable whose value is known records its text (1 codegen line; M)

- **Line.** `verilog-a/ch04_expressions/function_string_output_starts_empty.va`: "the display
  sites differ in number: only the old has site 3".
- **Root cause (VERIFIED with a probe on today's binaries).** Source:
  `string s, t; … s = "abc"; r = f("x", t); $strobe("direct=%s", s); $strobe("viafn=%s", t);`
  (`f` copies its input string to its output). Old `--emit-zig`: two `say_sites`,
  `"direct=abc\n"` and `"viafn=x\n"`. New: no `say_sites` at all, and no warning.
  `src/codegen/zig/say.zig` `format`: `if (conv == 's') { const text = strConst(dg, v) orelse
  return false; …}`: a `%s` operand that is not an interned string constant drops the whole
  task. A string **variable** is a run-time slot on the new side, so it is never a constant
  there, while the old lowering carried strings as compile-time values.
- **Edit (in Sema, so every backend sees it).** A read of a string variable whose last
  unconditional assignment in this evaluation was a constant is that constant:
  `src/Sema/expr.zig` `declRef`, the arm that loads a `.slot` of type `.string`: `if
  (s.slot_consts.get(bind.slot.alloc)) |c| if (c is an interned `.str`) return .{ .ref = c, .ty =
  .string };`. `Sema.slot_consts` exists (`src/Sema/control.zig` `assignTo` puts the value when
  `b.conditional == 0` and removes the entry on a conditional write). Two holes to close in the
  same commit: (1) an analog function's output copy-out (`src/Sema/func.zig` `call`) must go
  through `assignTo` (or put/remove in `slot_consts` itself) so `t` above becomes `"x"`; (2) the
  entry must be dropped where control joins: at a loop's start and after an event body
  (`control.zig` already tracks `b.conditional`; assert the map is consulted only when the read's
  `b.conditional` and loop depth are those of the write: store `(value, conditional, loop)` and
  compare, the simplest sound rule).
- **Old-side oracle.** The old device's `say_sites` for the probe above. LRM: VAMS-2023 §9.4.3.
- **Red first.** `src/codegen/test.zig`: the probe's device has two sites with those two
  formats (fails today: zero). A negative: `if (c) s = "a"; else s = "b"; $strobe("%s", s);`
  records nothing and does not fold. Planted fault: consult the map inside a loop body for a
  write before the loop: a test `s = "a"; for (…) begin $strobe("%s", s); s = "b"; end` must not
  fold (red with the plant).
- **Commands.** `test-sema`, `test-codegen`; `diff-codegen -Dcodegen-filter='string|function_string|sformat|strobe'`;
  `diff-lower -Dlower-filter='string'` (tables must not move: a folded read changes no row).
  List: codegen.xfail 1 → 0.
- **Open point for the lead (§5 Q3):** a string that is **not** known still drops the task with
  no word; the old device said W0850 for a dropped task.

#### CG1. Codegen-stage refusals and warnings (9 comp, 1 lower; M, six rows)

| # | Fixtures | Old (VERIFIED with `--emit-zig`) | New | Edit |
|---|---|---|---|---|
| a | `verilog-a/ch04_expressions/noise_generator_without_branch_rejected` (comp and its lower `tables` line) | E0520 "noise generator has no branch to sit on: this small-signal source is on a ground-ground branch, which has no row or column to export it in" at 32:34 | accepted | `src/codegen/zig/noise.zig`, where a contribution's noise sources become `noise_gens`: a source whose branch has both nodes ground → `dg.fail`-style coded refusal E0520 with that text at the source call. The lower line (`contrib flow direct br0 p gnd` old, `node 1 gnd_node net` new) is the same module's node table: a net declared `ground` must be no node row (`src/Sema/net.zig` `nets`: skip a net whose discipline row is the ground reference; HYPOTHESIS, the dump of this fixture shows the row) |
| b | `verilog-a/ch04_expressions/z_filter_period_rejected` | E0540 twice (32:23 and 33:27: one per `zi_*` call with a non-positive period) | E0540 once (32:23) | `src/Sema/filter.zig` (or where E0540 "the sampling period T" is raised: `grep -rn 'sampling period' src/Sema src/codegen/zig`): the check stops at the first refusal; report every call |
| c | `verilog-a/ch05_analog_behavior/reject_vera_timepoint_reads_iterate` | E0531 at 18:26 | E0531 at 18:28 | `src/next/Compilation/air_passes.zig` `run` (`comp.wip.build(.codegen, .E0531, locs[region])`): the primary is the `vera_timepoint` statement's assigned target (col 26), not its `=`; then L1 for the W0650 the old side prints after it |
| d | `verilog-ams/ch11_vpi/analog_system_task_registration`, `ch12_vpi_routines/analog_systf_resistor_call`, `ch12_vpi_routines/systf_devices` | W0852 "unregistered system function is left to a VPI host: `$resistor` is not a system function this compiler defines, so it is exported in `systf_calls`…" at the call (52:5), before W0650 | no W0852 | `src/Sema/syscall.zig`: fa12b8de raises W0852 at each call of an undefined `$name` **function**; a `$name(...)` **task enable** (a statement) takes another path (`control.zig` `stmt`, the system-task arm): raise it there with the same words and place |
| e | `spice/cccs_inside_a_spice_subcircuit` (`x[sns]` old, `x[x1Z2esns]` new), `spice/mfactor_on_a_netlist_subckt` (exit 0 old, 1 new) | run-time | run-time | HYPOTHESIS both: the node of a subcircuit instance is printed by its local name on the old side (`sns`) and by its mangled hierarchical name on the new (`x1.sns`); settle with `vera-next --run spice/cccs_inside_a_spice_subcircuit.va`. cc78d940 undid the first fix ("a branch on an implicit net binds that net, §3.6.5"); the name is the testbench's (`lib/std/sim/bench`, where `x[...]` is printed from `u_names`): a subcircuit's internal node that an analog statement names keeps the statement's name. The second: read its stderr first (the question: which code, at which line) |
| f | `verilog-a/ch04_expressions/ac_stim_dynamic_magnitude` | W0650 for unit 1 only; run line 10 is `res[n] = -2.002000e0` | W0650 for units 0 and 1; run line 10 is `d res[p]/d x[ctrl] = 1.000000e0` | first L1 (unit 0 is new-only; it was `no witness` on 12-03: FC2). Then the question: after the certificate, is the run output equal? `diff-comp -Dcomp-filter='ac_stim_dynamic_magnitude'` answers; if not, the residual list differs (a contribution the new device adds on `n`): that is a wrong number for the codegen lane with the two transcripts attached |

- **Red first.** (a) `src/codegen/test.zig`: a module with `I(gnd1, gnd2) <+ white_noise(1)` on
  two `ground` nets fails with E0520. (b), (d): `lower_test.zig` `expectCodes` with two E0540 /
  one W0852 for a task enable. (c): the rendered `-->` line.
- **Commands.** `test-sema`, `test-codegen`; `diff-comp -Dcomp-filter='noise_generator_without_branch|z_filter_period|reject_vera_timepoint_reads|analog_system_task_registration|analog_systf_resistor_call|systf_devices|cccs_inside|mfactor_on_a_netlist|ac_stim_dynamic'`;
  `diff-lower -Dlower-filter='noise_generator_without_branch'`.
- **Traps.** Row a's refusal is `.codegen`-staged on the old side: `tests/differential/stages.zig`
  already has E0520 there; keep the stage.

#### MX1. Mixed-signal runs that differ after lowering (13 comp lines; L; every row HYPOTHESIS)

No `--run` could be made for this plan. Each row's first step is one command,
`zig-out/bin/vera-next --run --no-std-defs -I $T/include -I $T/$(dirname $F) $T/$F` beside the old
driver's, and the row's question is answered by the `diff` of the two stderr streams.

| # | Fixtures | Known today | Question the run answers | Likely owner file |
|---|---|---|---|---|
| a | `ch07/x_case_equality_compared`, `xz_case_statement_compared`, `xz_casex_statement_compared`, `xz_casez_statement_compared`, `xz_four_state_input_compared`, `z_case_inequality_compared`, `annex_c/xz_in_the_mixed_signal_context`, `ch07/a2d_case_equality_over_x_and_z`, `a2d_case_statement_four_state_labels` (9) | lint clean on both; `--emit-zig` exits 0; `--run`: old 0, new 1. C10's commit: "now pass lowering and stop later" | which check prints `ok=0`, or which build error: is the `__xz` row driven by the digital half at run? | `lib/std/sim/mixed/` (the runner's transfer of a digital input's unknown plane into `<name>__xz`): C10 added the row in Sema; nothing writes it |
| b | `ch07/named_event_from_digital_reaches_analog` | exit 255 (a signal or the harness's timeout) | does it hang (budget) or crash (stack trace)? | C11's runner half (92fa54bc "the mixed runner wires explicit D2A terms"): a named event waking the analog side with no time advance |
| c | `annex_a/drive_strength_unsupported` | `x[w] = 1.0` old, `0.0` new: **a wrong number** | which driver's value reaches `w`: the strength-qualified `assign` is dropped? | `src/Sema/digital/` continuous assign with a drive strength; the old side ignores the strength and keeps the assign (W-coded) |
| d | `ch07/mixed_event_parameters_sweep` | `x[p] = 6.000005e-1` old, `3.750005e-1` new: **a wrong number** | at which sweep point do they part: the event's parameter is not re-read per point | the runner's parameter sweep with a timer or cross whose arguments are parameters (`src/Sema/timer.zig`, L11c's class) |
| e | `ch07/probe_in_continuous_assign_refused` | the fixture is `//! reject-run E1100` (VERIFIED: an engine limit, its header says); new prints E1100 as line 1; old prints the run's `=== … ===` header first | do both refuse with E1100, differing only in what precedes it? Then it is a ruling held by the fixture's own verdict (the lead; one `comp.rulings` line, the wording of digital.md B2), not a fix | the lead |

- **Rule.** Rows c and d go first (wrong numbers). A row whose run shows an old-side bug becomes
  a `comp.rulings` line for the lead with the clause; nothing here is ruled without the run.
- **Red first / commands.** Per row, a `tests/host` or `lib/std/sim/mixed/test.zig` case that
  reproduces the transcript's first differing line; `diff-comp -Dcomp-filter='<row's names>'`;
  `diff-digital-exe` is not affected (analog fixtures).
- **Traps.** `lib/std/sim/mixed/` was edited by five commits on 12-03/04 (Q1+Q4, Q5, card 5's
  runner half, the monitor fix, the descriptor table): read `git log -8 -- lib/std/sim/mixed`
  first; two of this card's rows may be regressions of those, and `git bisect` over them with the
  row's filtered diff-comp is cheaper than reading.

### 3.5 Two small harness cards

#### RR1. `render.rulings`: a ruling pins both texts (S; lane D, between P14 and P2+P3)

- **Root cause (VERIFIED).** `tests/differential/render.zig` rules a differing pair only by its
  three in-code rules (`sameValue`, the operand swap, `lostIndex`: "44 ruled"); a fixture whose
  difference is the old parser rewriting the source can only sit in `render.xfail`, and F1 wants
  that file empty.
- **Edit.** `render.zig` `runAll`: read `tests/differential/render.rulings` beside the xfail
  list, lines `<fixture> <clause>: old `<old text>` new `<new text>``, one line per differing
  pair (a fixture may have several). In `checkFixture`, after the in-code rulings, each pair left
  must equal one line of that fixture (both texts, byte for byte): it is ruled; a pair with no
  line fails as today; a line no pair used fails (`STALE`). Print `N ruled by file` in the
  summary. Add `.reads` of the new file to the step's row in `build/rewrite.zig` (the step is a
  cache keyed on its lists).
- **Red first.** A ruling line with one byte of the new text changed: its fixture fails. A
  ruling for a fixture that agrees: `STALE`.
- **Commands.** `tools/build-slot.sh W diff-render` (38 s): `0 listed` after L3's ten lines.
- **Traps.** `render.zig` imports old `diag`, `frontend`, `vpi`: it is deleted at C1 (SW0);
  do not move code out of it.

#### SW0. The switch audit, refreshed (S; the lead or lane D's implementer, before P1)

- **Root cause (VERIFIED: the script of switch.md Appendix A run on 1b100ad6's file list).**
  `1393 files: delete 643, keep 620, merge 14, move 116`; 39 paths match no rule (26 under
  `lib/vpi/`, 7 `src/codegen/behavioural*`, 4 `src/codegen/vpi*`, `src/next/cli/global_cache.zig`,
  `src/vpi_host.zig`); 3 imports have no owning card (`lib/vpi/print.zig` → `kernels`;
  `tests/differential/render.zig` → `diag`, `frontend`); and the rule
  `tests/differential/(.*)` → "move C6" catches roots that compare against the old side.
- **Edit: rows to add to the script's `R` table** (first match wins, so each goes **above** the
  row named):

  ```python
  # above (r"lib/std/.*", "keep", …)
  (r"lib/vpi/.*", "keep", "", "", "", "plan-vpi's library (V0a-V10); C5 does not move it"),
  # above (r"src/(Air|InternPool|Sema|Zcu|codegen|dynlib|link|sema)\.zig", "keep", …)
  (r"src/vpi_host\.zig", "keep", "", "", "", "plan-vpi's host"),
  (r"src/next/cli/global_cache\.zig", "merge", "src/main.zig", "C5", "C5", "Z1, with args/Options/usage"),
  # above (r"src/codegen/(zig|rtlil)(\.zig|/.*)", "keep", …)
  (r"src/codegen/(behavioural|vpi)(\.zig|/.*)", "keep", "", "", "", "--emit-verilog over Air; the VPI tables"),
  # above (r"tests/differential/.*\.(xfail|rulings)", "delete", …)
  (r"tests/differential/(render|float|format|behavioural|vpi_value)\.zig", "delete", "", "C1", "C1", "old against new; nothing independent to keep"),
  (r"tests/differential/.*\.(decls|certs)", "delete", "", "C1", "C1", "old-against-new lists"),
  ```

  `tests/differential/format_gen.zig` stays "move C6" only if `codegen.zig` still imports it at
  C1 (today `format.zig` and `build/rewrite_comp.zig` do): otherwise add it to the delete row.
  In the script's owner table (`# ---- the edits a kept file needs`), add `lib/vpi/print.zig` to
  P1's files (17, not 16), and `tests/unit/vpi_negative_tests.zig`'s row stays plan-vpi's.
- **Then** rerun `python3 -I <script> . research/plan/switch.tsv; echo $?`: exit 0, and commit
  the regenerated TSV with switch.md's §1 numbers (the four fates and the per-directory lines)
  replaced by the script's output. C1's card: its "Delete" list gains the five roots and the two
  list kinds above, and `build/rewrite.zig`/`rewrite_comp.zig` lose the steps `diff-render`,
  `diff-float`, `diff-format`, `diff-behavioural`, `diff-vpi-value`.
- **What replaces each retired oracle** (the lead confirms; §5 Q5): diff-render →
  `lib/std/vams` render unit tests + the VPI conformance fixtures; diff-float →
  `diff-air-passes`' falsifier (kept); diff-format → `tests/printf_reference.zig` + the
  `gen:format<k>` devices in the surviving diff-codegen; diff-behavioural → `test-external`
  (verilator, iverilog on `tests/beh_verilog`); diff-vpi-value → `lib/vpi`'s own value tests.

### 3.6 G0: what runs, the gaps to expect, who fixes what

`research/plan/switch.md` card "G0. The gate" (ten conditions, the F5-F10 table) is still valid
as of `build/rewrite_comp.zig` (`conformance-next`, `doctest-next`, `test-vdev-run`), `build.zig`
(`-Dnext`) and `tools/bench/dv0.py`, `tools/bench_exe.sh`. `research/g0.md` does not exist; that
card is G0's text. What follows splits it into four cards and adds the gaps the tree shows today.

#### G0-early. Three runs the lead makes **now**, during Phase 1 (one heavy slot each, any idle hour)

They need no list to be empty, and each turns an unknown of G0 into named cards while four lanes
are still working. Run on the trunk checkout after a merge, log kept under `zig-out/g0-early/`.

| Run | Command | What it tells | Gap to expect |
|---|---|---|---|
| the suite on the new driver | `tools/build-slot.sh W conformance > c-old.log 2>&1; tools/build-slot.sh W conformance-next > c-new.log 2>&1`; then `comm -3 <(cut -f1,2 zig-out/conformance.tsv \| sort) <(cut -f1,2 zig-out/conformance-next.tsv \| sort) > zig-out/g0-early/conformance.diff` | every suite row whose status differs between the drivers, **by name** | The differential steps cover the suite's own `tests/` tree (4,260 HDL files, the 111 `.c` applications). They do **not** run the seven `external/*.manifest` suites (2,771 rows: ivtest 1,853, ispras-1364 327, gnucap-modelgen 195, sv-tests 131, ngspice 108, va-models 92, openvaf 65) nor the 965 `.sp` decks on the new driver. Every row of the diff under `external/` is new information; expect the digital ones (ivtest, ispras, sv-tests) to follow `digital_exe`'s old classes and the analog ones (va-models, openvaf, gnucap) to show big-model build time (`-T 300`) before wrong results |
| the tree's own tests on the new driver | `tools/build-slot.sh W test -Dnext=true --summary failures > next.log 2>&1; echo $?` | the flip checklist of switch.md G0 condition 4 | **Run at 5392db1b: 10 of 876 steps fail** (43 of 811 on 12-03). §3.6a cards every one: NX1-NX8, and `paramset_host` fixed since by f019eb65. Rerun after each NX merge; a step that fails and is not in §3.6a's table is a new card |
| the doc transcripts | `tools/build-slot.sh W doctest-next` | P15's table (`research/plan/doctest-next.tsv`) refreshed | the W0650-on-a-finite-expression class (the docs' resistor with `r from (0:inf)`) is by design (the new prover's IEEE 754 intervals): its transcripts are re-blessed at C2 as `intended`, and the CHANGELOG says so |

Who fixes what: a row under `external/` or in `next.log` gets the lane whose file its first
error names (digital: lane C's implementer after MX1, or the digital implementer if one is
free; analog lowering: lane A; a build or driver row: lane D). Nothing is added to
`tools/vera.xfail`: an unexpected failure is a card.

#### G0a. The lists and the gate (lead)

Conditions 1-4 of switch.md's G0 table, unchanged (condition 4's checklist is the one G0-early
refreshed; it must be empty here), plus two lines the tree needs now:
`tests/differential/float.certs` and the `*.rulings` files are **not** required empty (they are
certificates and rulings, summarized by clause in C1's commit message); `codegen.decls` may hold
only lines whose reason starts `ruling` or `keep` (card L6 turns the ten speed lines into
rulings or implements them).

#### G0b. The specification suite, by name (lead)

- Condition 5 of switch.md, with G0-early's diff empty.
- **`tools/vera.xfail` holds 3 lines today, on both drivers** (VERIFIED):
  `digital_string_read_in_analog.va` (E0437), `simprobe_name_from_string_variable.va` (E0823),
  `indexed_part_select_read_in_analog.va` (E0329): legal source VerA refuses, each a coded
  limit with an xfailed positive fixture (added by the DG4 and DG9b suite pins). F2 says the
  file is empty. Decision needed (§5 Q1); recommended: implement the two that are features
  (card F2a below), ask the suite to re-kind the third.

##### F2a. Two limits become features, so `tools/vera.xfail` can be empty (M; lane A, after C18 and C20)

| Fixture | Today (both drivers) | What it needs | Where |
|---|---|---|---|
| `verilog-ams/ch07_mixed_signal/indexed_part_select_read_in_analog.va` | old E0329, new E0512 "`slice_up` is not lowered" | C18's `regsel.zig` (reg selects read from analog) extended to the indexed forms `d[b +: w]`, `d[b -: w]` with a constant width ≤ 31: the value is `(d >> lo) & mask`, `lo = b` or `b - w + 1` (IEEE 1364-2005 §5.2.1) | `src/Sema/regsel.zig` (C18 creates it), the `.slice_up`/`.slice_down` arms of `src/Sema/expr.zig` `inst` |
| `verilog-ams/ch07_mixed_signal/digital_string_read_in_analog.va` | E0437 "`s` is a digital `string`…: Table 7-1 converts no string" | a digital-owned `string` variable read by an analog block: a held string row transferred at each A2D point, as a digital integer is (`discrete.zig` `declare` makes the row; the mixed runner copies the bytes). VAMS-2023 Table 7-1 lists no string conversion, so first read §7.3.1 and the fixture's header: if the header itself calls the read legal only by analogy, this row is not a feature and joins the third line | `src/Sema/discrete.zig` (E0437 site), `lib/std/sim/mixed/` |
| `verilog-a/ch09_system_tasks/simprobe_name_from_string_variable.va` | old E0817, new E0823 | nothing in VerA: `s = "x"; $simprobe(s, "y")` with no fallback and no instance `x` is an error §9.16 itself requires ("an error will be raised"). After C20 and CG2 the new side folds `s` and says E0817, as the old one. The suite should mark it `//! reject` (a suite patch for the user to push, `research/plan/patches/`) | the suite |

Each landed row is an old-side limit the new side lifts: it leaves `tools/vera.xfail` and
`tests/suite.xfail`, and gets a `lower.rulings` + `comp.rulings` line held by the fixture's own
checks (`checks pass:`), since the old driver still refuses.

#### G0c. The measure report (lead; needs P4 and P5b from lane D)

The F5-F10 table of switch.md G0, unchanged, and F11 (condition 7). What is missing in the tree
to run it, and what to expect:

| F | Runs with | In the tree today | Last number | Expected gap, and whose |
|---|---|---|---|---|
| F5, F6 compiler RSS and wall | `measure` (P4) | **no** `measure` step, no `comp.agree` list (P4, P5a not landed) | 14 of 20 held, Debug, 11-11, before M9 | bsim4va/psp103/psp103_nqs were 6-12× RSS in Debug; M1/M2/M9 have landed since. A FAIL is the compiler track's (finish.md compiler §5: M5-M8 are after C8, so a FAIL here that needs them moves them before the switch: the lead's call with the number in hand) |
| F7, F8 device text and build | `diff-codegen -Dcodegen-gate` (P5b) | **no** `-Dcodegen-gate` (P5b not landed); the totals print already | 96.6 → 29.6 MB, 1,549 → 371 s (12-03) | by name, the devices larger than 1.5× old: 13 on 11-11, fewer after P4-P6 (DV3, DV5, DV8); each is a codegen card (lane C) |
| F9 device speed | `tools/bench/dv0.py ab`, `bench-fast`, `test-probe` | all three exist; `test-probe` green since `041f2a14` (`--strict-units`) | never measured old against new | the ten speed declarations (L6). A device slower versioned is a wrong `Liveness`/`Setup` choice: lane C |
| F10 `.v` executable | `tools/bench_exe.sh 5` | exists | lfsr 3.6×, cpu 5.7×, des 1.5×, mult16 2.5× (11-06) | finish.md decision 8 is fixed: lfsr or cpu > 2× after vbackends T3 → `Air/digital/Schedule.zig` (D-N3) is built before the switch, no further decision. Check first whether vbackends T3 landed: `git log --oneline --grep='T3' -- lib/std/sim` |
| F11 determinism | `diff-comp -Dcomp-j1=100000`, `test-link-jobs` | both exist; `test-link-jobs` was RED on 12-03 for the three OSDI cases at **both** job counts (`Unimplemented: ExportOptions.section`), `69c39e05` changed that path since | link: yes; compiler: not measured | if `test-link-jobs` is still red: the link/OSDI lane (lane D), before anything else in G0c |

The report goes to the user as one table (L7); "go" is the user's.

#### G0d. The snapshots and the consumer (lead)

Conditions 9 and 10 of switch.md (P5a's `golden`, P5b's `golden-devices`; F13 steps 1-6 green
with `--fork`). The snapshot is recorded **after** L6 and any FAIL fix of G0c, never before.

### 3.6a The `-Dnext` rehearsal at 5392db1b: ten failing steps, eight cards, all before C2

`tools/build-slot.sh W test -Dnext=true` (the lead's run; log `lb-test-next.log`, binary
`.zig-cache/o/c727d46f…/vera-next`): `858/876 steps succeeded (10 failed)`. The ten, from the
log's Build Summary: `run python3` (`tools/refused.py`), `absdelay_ac_phase_host`,
`fmonitor_host` (its compile), `paramset_host`, `q_only_latch_host`, `say_host`, `vera-next
(device.zig)` for `status_ops.va` (which takes `status_host` and two `status_gpu` objects with
it), `tphist_host`, `run exe vera-next`, `run exe vera-next (so)`. Every root cause below was
reproduced today with the same binary on the step's own input (text emits), unless marked.
They are G0 condition 4, so they land in Phase 1, in the lanes named; C2 only removes the
`-Dnext` flag over a tree where these are green.

| Step | Root cause | Card | Lane, order |
|---|---|---|---|
| `absdelay_ac_phase_host` | **wrong small-signal numbers**: `acDyn` has no slot for a delay under `ddt` | NX3 | C, first |
| `vera-next (device.zig)` on `status_ops.va` (+ `status_host`, 2 × `status_gpu`) | **wrong refusal**: E0531 on a `vera_timepoint` statement that assigns nothing | NX2 | C, after NX3 |
| `say_host` | `say_sites` carry `.file = ""`, `.line = 0` | NX1 | C, with CG2 (same file) |
| `tphist_host` | #82 is back: `core` copies each held array to the stack | NX4 | C, after CG1 |
| `q_only_latch_host` | no `field_use`; the test also hard-codes the old `Instance` | NX5 | C, after NX4 (decision §5 Q12) |
| `fmonitor_host` (compile) | the host hands a batch family to a device with no `batch_ok` | NX6 | D |
| `run exe vera-next`, `run exe vera-next (so)` | an old-driver row (`--state=auto`); P14, and a sentence | NX7 | D, with P14 |
| `run python3` (`tools/refused.py`) | 13 of 80 `tests/refused` files answer differently | NX8 | D (4 rows are P11's) |
| `paramset_host` | `checkShape` froze `drive` | none: fixed by f019eb65 (12:38, after the run) | rerun |

`paramset_host` (VERIFIED in the binary of the run: `checkShape` had `if (model.drive != 3e0)
return "drive";`, the old device has no such line). f019eb65 files a value that reaches a
single-member paramset as `Env.picking` (a shape for the driver's cards, not a
`Zcu.layout_params` row), which is the old rule; its message names this host. The third test of
that host (an integer shape's low 32 bits) already passes: the new `derive` truncates
`model.choice` first. HYPOTHESIS that the step is green now: the next `test -Dnext` says.

#### NX3. `acDyn` supplies the frequency-dependent part of a charge too (M; lane C, first: wrong numbers under `.ac`)

- **Step.** `absdelay_ac_phase_host--absdelay_ac_phase`: `unreachable` in the host's `slot(d, in)`.
- **Root cause (VERIFIED).** Device `absdelay_ac_phase.va`, row `d`:
  `I(d) <+ ddt(1n * absdelay(V(in), 1n));`. Old: `pub const ac_dyn_slots = [_]u32{ 5, 10, 15, 20 };`
  (rows a, b, c, d against column `in`, `n_u` = 5). New: `{ 5, 10, 15 }`: slot 20 is missing.
  `src/codegen/zig/DeclGen.zig` `genAcDyn` lists a slot only where the **resistive** pattern has
  the column (`p.row(r).words[c]`), and its body fills `out[k]` from `res[...]`'s `acRe`/`acIm`
  alone. A delay (or `laplace_*`, `zi_*`) inside a charge site reaches its row through `q`, so it
  gets no slot, and under `.ac` its partial is in neither G, C nor `acDyn`: the row's small-signal
  response through the delay is lost (§4.5.7: Output(ω) = Input(ω)·e^(−jω·td)).
- **Edit** in `genAcDyn`:
  1. Slots: also `r * n + c` when a charge site of row `r` reads column `c` and `cols` has `c`:
     the site masks are `dg.live.mask(@backingInt(sites[q.site]))` for `p.q` (as `genFacts` builds
     `q_pattern`); merge the two sets in ascending slot order.
  2. Body: run the charge rows over `K.ac.Ac` as well (`genRun(w, p, .eval_q)`'s form) and add
     jω·q to each slot: `out[k] = .{ .re = res[r].acRe(c) - omega * q[r].acIm(c), .im = res[r].acIm(c) + omega * q[r].acRe(c) }`
     (`q[r]` the row's summed sites, as `contract.qRows` sums them; zero for a row with none).
  3. `eval`/`q` under `.ac` must leave the delay's partial out of C as they leave it out of G
     (the host asserts `q_ac[d].ddxAt(in) == 0` and `q_dc[d].ddxAt(in) == 1e-9`): check with the
     host; if `q` keeps 1n under `.ac`, the operator's `.ac` branch in `src/codegen/zig/ops/`
     (the `absdelay` kind) is not applied on the `q` path: apply it there.
- **Old-side oracle.** The old device's `acDyn` for this fixture (`src/codegen/device/codegen/`,
  `grep -rn ac_dyn_slots`); `tests/host/absdelay_ac_phase_host.zig`'s hand derivation
  (A[d, in] = jω·1n·e^(−jπ/4) at 125 MHz); `tests/host/absdelay_ac_reference_host.zig` holds
  row (a, in) to an 80-digit reference.
- **Oracle hole to close in the same commit.** No list saw this: `diff-codegen`'s `Decls`
  compares the declarations' names, and `ac_dyn_slots`' value is not among the compared values.
  Add it (`tests/differential/codegen.zig` `Decls`, the value rule already used for masks: new ⊇
  old passes by itself, anything else needs a `codegen.decls` line), and in
  `tests/differential/codegen/dyn.zig` compare `acDyn`'s output on the shared slots at two ω.
- **Red first.** The host step itself (red today). Planted fault after the fix: drop the `- omega
  * q.acIm` term: the host's `dd.re` assertion goes red.
- **Commands.** `test -Dnext` narrowed: `tools/build-slot.sh W test-codegen`; then
  `tools/build-slot.sh W test -Dnext=true` (the host rows have no step of their own);
  `diff-codegen -Dcodegen-filter='absdelay|laplace|zi_|ac_'`.
- **Traps.** `status.hasStatus(dg)` returns before any slot (a device that latches a status has
  no `acDyn`): unchanged. A slot only the charge side has must still lie inside `jac_pattern` ∪
  `q_pattern` (`host.zig`'s comment says `ac_dyn_slots` lies inside `jac_pattern`: widen that
  sentence and the contract check it describes).

#### NX2. A `vera_timepoint` statement that assigns nothing is no E0531 region (S; lane C)

- **Step.** `vera-next --emit-zig tests/conformance/tests/verilog-a/ch09_system_tasks/status_ops.va`
  exits 1: E0531 at 21:26, label on `$error` ("this value can change between iterations"). The
  file has no `//!` line, so no differential step compiles it; only the hosts do.
- **Root cause (VERIFIED, ten probes on both drivers).** `(* vera_timepoint *) if (mode == 3)
  $error("…", lim);` and the same with `$fatal`: old accepts, new E0531.
  `(* vera_timepoint *) begin y = lim; if (mode == 3) $error("e"); end`: **both** E0531. Any
  other task there (`$strobe`, `$warning`, `$display`, `$finish`, `$bound_step`): both E0530.
  The old rule is in `src/analog/timepoint.zig` `lowerTimepoint`: "Nothing assigned, nothing to
  cache: the statement has no effect a later iteration could read. Lowered anyway so its
  refusals still fire": a statement that assigns no variable is lowered as a plain statement
  and never reaches the E0531 check. New: `src/Sema/control.zig` `block` wraps every
  `vera_timepoint` statement in an Air `block` and appends it to `Device.timepoints`;
  `src/next/Compilation/air_passes.zig` `run` judges each with `Air.Setup.timepoint`, where a
  `call` with `CallFacts.timepoint == false` varies, and `$error` is such a call.
- **Edit.** `control.zig` `block`, before `try s.device.timepoints.append(s.gpa, region);`:
  append only when the region assigns: `if (assignsOutside(s.air, inner.insts.items, 0))`, a new
  private `fn assignsOutside(air: *const Air, insts: []const Air.Inst.Index, depth: u32) bool`
  that returns true at the first `.assign` in `insts` or in a nested `block`/`loop`/`cond_br`
  body (bounded by `Air.nesting_max`; the walk `Air/Setup.zig` `firstIn` shows the three body
  shapes). The `block` instruction itself stays (its statements' E0530 refusals already fired
  in Sema).
- **Red first.** `lower_test.zig`: the first probe has no code (fails today with E0531); the
  second keeps E0531; `$strobe` keeps E0530. Planted fault: return false always (the second
  probe loses its E0531).
- **Commands.** `test-sema`; `test -Dnext=true` (`status_host--status_ops` and the two
  `status_gpu` CheckFiles build); `diff-codegen -Dcodegen-filter='vera_timepoint|timepoint'`
  (no fixture may change: a region with no assignment has nothing a host caches).
- **Traps.** Once the device builds, `status_host`'s own tests run for the first time on the new
  device: a failure there is a new row for this card's implementer, with its first error.

#### NX1. A display site carries its file and line (S; lane C, with CG2)

- **Step.** `say_host--say_ops`: "say_sites: one C-style format per recorded task, in source
  order" (`got.file` must end `say_ops.va`, `say_sites[0].line` must be 19).
- **Root cause (VERIFIED).** New device: `.{ .fmt = "v = %g\n", .file = "", .line = 0, .nargs = 1 }`
  for all five sites (the formats and counts agree with the old device's). `src/codegen/zig/say.zig`
  `genEntries` prints the literal `.file = \"\", .line = 0`. The row has both:
  `Air.Device.Display{ name, call, file, line, … }`, and `src/codegen/zig/status.zig` `plan`
  already reads `d.displays.items(.file)`/`(.line)` for `status_sites`.
- **Edit.** `say.zig`: `Site` gains `file: []const u8, line: u32`; `plan` iterates
  `d.displays.items(.file), d.displays.items(.line)` too and fills them
  (`dg.ip.stringToSlice(file)`); `genEntries` prints `.file = "{f}"` with `std.zig.fmtString`
  and `.line = {d}`, as `status.zig` `genEntries` does.
- **Red first.** The host step. `src/codegen/test.zig`: a device with one `$strobe` on line 7
  has `.line = 7`. Planted fault: print the call's line + 1.
- **Commands.** `test-codegen`; `test -Dnext=true`; `diff-codegen -Dcodegen-filter='say|strobe|display'`.
- **Traps.** CG2 edits `say.zig` `format`: one implementer, one rebase. The path is the one the
  driver was given (the old device prints it as given too), so two runs from two directories
  emit different text: the determinism test compares runs from one directory, keep it so.

#### NX4. A held array is read in place and written back by element (#82) (L; lane C, after CG1)

- **Step.** `tphist_host--vera_timepoint_held_history`: "largest NVPTX .local depot 32768 B"
  (the bound is a quarter of one 16,384 B history).
- **Root cause (VERIFIED in the emitted text).** `vera_timepoint_held_history.va` holds
  `real ht[0:2047], hv[0:2047]` and writes one element of each per accepted point. New `core`:
  `var s3: [2048]F.zOf(S, 0x0) = h3: { var ha: [2048]… = undefined; for (&ha, 0..) |*he, hk| he.* = F.zTo(S, 0x0, M.zInstA(S, inst, "ht__held", hk)); break :h3 ha; };`
  (`src/codegen/zig/Function.zig`, the held-array slot's initial value, the line that prints
  `M.zInstA`), twice (2 × 16,384 B = the depot), and `Core(S)` returns both arrays by value
  (`h3: [2048]F.zOf(S, 0x0), h2051: [2048]…`) for `updateState` to copy back
  (`for (&inst.ht__held, m.h3) |*e, v| e.* = v.val();`). The old device does neither (its #82 fix,
  `534bb814`: "writes a cached held array into its slot, and updateState stores it in place").
- **Edit (the simplest form that removes both copies).** For a held array slot whose every
  write in the body is an element `store` outside any loop (count the static store sites `n`,
  `n ≤ 8`):
  1. No local copy. A read `a[k]` prints
     `ld: { const k = …; break :ld if (w0 and k == k0) v0 else … else if (k >= 0 and k < N) M.zInstA(S, inst, "<field>", @intCast(k)) else zero; }`
     over the store sites that precede it (latest first).
  2. Each store site `j` becomes three locals: `var w<j> = false; var k<j>: i64 = 0; var v<j>: T = zero;`
     set at the store.
  3. `Core(S)` carries, per site, `(w, k, v)` instead of the array; `state.zig`'s accept code
     writes `if (m.w<j>) inst.<field>[@intCast(m.k<j>)] = m.v<j>.val();` in site order.
  Any other shape (a store in a loop, a whole-array assignment, more than 8 sites) keeps today's
  copy, with a `ponytail:` comment naming the ceiling. `Liveness`'s masks for the slot are the
  union of the sites' value masks.
- **Old-side oracle.** `src/codegen/device/codegen/state.zig` and the unit that emits a
  `vera_timepoint` cache write (`534bb814`'s diff); the host's hand derivation (`sumAt`).
- **Red first.** The host's #82 test (red today); its value test must stay green (the miss and
  the hit). Planted fault: read `inst` before checking the patch: "newest value hv[nh-1]" in the
  fixture's own `CHECKEQ` lines goes wrong in `diff-codegen`.
- **Commands.** `test-codegen`; `test -Dnext=true` (the PTX is built by `test`);
  `diff-codegen -Dcodegen-filter='held|history|timepoint|array'`; then the full `diff-codegen`
  once (device text shrinks: F7 moves in the right direction; no row may change).
- **Traps.** `src/codegen/zig/state.zig` is P13d's and NX5's too. DG-D made `std_sim.Device`'s
  `State` plain bytes: unrelated (that is the `.v` device). An array read by `say` uses the same
  slot: the `say` phase reads `inst` after the accept, so it needs no patch.

#### NX5. `field_use` on the new device, and the host stops counting the old `Instance` (M; lane C, after NX4)

- **Step.** `q_only_latch_host--q_only_latch`: "field_use (#134): the $prev latch is jac/q and
  w_commit — never res": `expected 4, found 2`.
- **Root cause (VERIFIED).** Two things. (1) The test asserts `uses.len == 4`: the old
  `Instance` is `{ mfactor, bound_step, discontinuity_order, pb__0 }`; the new one is
  `{ mfactor, pb__0 }` (this model has no `$bound_step` or `$discontinuity`): the count is the
  old layout's, not the contract's. (2) The new device declares no `field_use`
  (`codegen.decls`: `field_use old-only P13c: performance fact`), so `contract.fieldUse(D)` is
  the all-read superset and `!pb0.res` cannot hold.
- **Decision this card needs (§5 Q12; recommended: build it, not conditional on F9).**
  `research/switchover.md` P13 requires `field_use` parity before G0 ("so switching does not
  drop a contract fact ESPice's N6 limit stage reads"), and two hosts hold it. This is the
  `field_use` item of card P13d, taken out of L6's "only on a FAIL" rule.
- **Edit.**
  1. `tests/host/q_only_latch_host.zig`: `try std.testing.expectEqual(contract.nFields(D), uses.len);`
     (the field is still found by name, `pb__0`, which both devices use).
  2. `src/codegen/zig/`: `field_use`, one `contract.FieldUse` per `Instance` field in
     declaration order (`lib/contract/sim_state.zig` `FieldUse` documents each bit). Source of
     the bits: today `Function.Uses.inst` is one `bool` per emitted function; make it a bit set
     over the `Instance` fields (`std.DynamicBitSetUnmanaged`, sized once from the field count),
     set wherever `Function` prints `inst.<field>` or `M.zInst*(S, inst, "<field>"…)`. Then per
     field: `q` = the charge-site functions read it; `limit` = `limit` reads it; `state` =
     `updateState`/`acceptQ`'s staged values read it; `w_update`/`w_commit` = `state.zig` writes
     it in `updateState`/`acceptQ` or in `stateCtl`'s `.commit` arm (it knows which, per field
     class); `res` and `jac`: `eval` reads it, split by the liveness masks the backend already
     has: `jac` when a value that reads the field has a nonzero derivative mask
     (`dg.live.mask(i)` of some reader is not zero) or multiplies one, `res` when it reaches a
     residual value. A superset is legal (a set bit costs a host a stale replay, never a wrong
     number): when the split is not certain set both.
  3. `codegen.decls`: delete the `field_use old-only` line; `diff-codegen`'s `Decls` then compares
     the values where both declare: per field name, new ⊇ old passes.
- **Oracle.** `tests/host/field_use_check.zig` `checkClearBits` (a clear bit perturbs nothing:
  it runs in 20 hosts and is vacuous today on the new device, since no bit is clear), and this
  host's exact row for `pb__0` (`!res`, `jac`, `q`, `!w_update`, `w_commit`).
- **Red first.** The host step. Planted fault: clear `q` for `pb__0`: `checkClearBits` goes red.
- **Commands.** `test-codegen`; `test -Dnext=true`; `diff-codegen` full (the declaration is on
  every device).
- **Traps.** If the lead rules the other way (no `field_use` on new devices), this card is two
  lines instead: edit 1, and the `!pb0.res`… assertions move under
  `if (comptime @hasDecl(D, "field_use"))` with the superset asserted otherwise; that is a
  contract statement, not a skip, but #134's precision is then untested on the new backend.

#### NX6. `fmonitor_host` hands a batch only to a `batch_ok` device (S; lane D)

- **Step.** `compile test fmonitor_host--fmonitor_lines`: `lib/contract/lead.zig`: "this device
  reads per-instance state (`batch_inst`): a batch family needs `instLane(T, w)`", from
  `lib/std/kernels/math.zig` `zInst`.
- **Root cause (VERIFIED).** The host's last-but-one test builds a two-point family `Batch`
  (`Inner = Core`, `instLane` on `Core`) and calls `D.eval(Batch, …)`. The old device declares
  `batch_ok`, `batch_lead`, `batch_inst` and its `eval` runs the lead protocol on `S.Inner`
  (`S.leadBegin(); … eval(S.Inner, …); while (S.leadNext()) …`). The new device declares none of
  the three and has no protocol: `eval` calls `core` with `Batch` itself, which has a vector `V`
  and no `instLane`. The contract's rule is that a batch family is instantiated "only for a
  device that declares `batch_ok`" (`lib/std/sim/bench/batch.zig`:
  `if (comptime !(@hasDecl(D, "batch_ok") and D.batch_ok)) return;`): the host breaks it.
- **Edit.** `tests/host/fmonitor_host.zig`, the test "§9.5.5 a batch of two instances…": first
  line `if (comptime !(@hasDecl(D, "batch_ok") and D.batch_ok)) return;` with a comment citing
  the contract rule; the scalar half of the test (each point's own `eval`, the two currents
  differ) moves above that line so it runs on both devices.
- **This is L6's batch trio seen from a host.** If F9 fails and P13d builds `batch_ok`/
  `batch_lead`/`batch_inst`, the guard lets the batch half run again by itself.
- **Red first.** The compile step. Planted fault: none (a guard); instead add the same guard's
  positive check to `tests/host/` for the mock device (`lib/contract/mock_devices.zig` declares
  `batch_ok`): it must still run the batch.
- **Commands.** `tools/build-slot.sh W test` (old device: the batch half still runs) and
  `test -Dnext=true`.

#### NX7. Two driver rows of the build (S; lane D, in P14's commit)

| Row | Root cause (VERIFIED) | Edit |
|---|---|---|
| `run exe vera-next`: `--emit-zig --state=auto …/v_inv.v`, expects exit 1 and "E1103 … a contract device is 4-state: --state=auto" (`build/devices.zig`, the refusal table) | the old driver's `auto` may pick 2-state, so a contract device refuses it (`src/cli/digital.zig`); the new driver has one mode: `--state=auto` and `--state=4` build the device (exit 0), `--state=2` and `--two-state` exit 2 with "error: `--state=2`: the .v executable is IEEE 1364 §4.1 4-state; it has no 2-state mode" (drivers.md B1, intended) | in that table: `if (flip)` the row is `.{ &.{ "--emit-zig", "--state=2" }, "verilog-ams/ch07_mixed_signal/v_inv.v", 2, "error: `--state=2`: the .v executable is IEEE 1364 §4.1 4-state; it has no 2-state mode" }`, else today's row; C2 deletes the `else` |
| `run exe vera-next (so)`: `--emit-so --contract <a contract that is one @compileError> … vpi_design.va`, expects "vpi_design.va: codegen produced Zig that does not compile" and "broken contract" (`build/external.zig`) | (1) P14: the device fails on `.zig-cache/o/lib/std/kernels.zig … FileNotFound` before it ever reads the contract, because `engineModules` looks for the kernels beside the caller's contract; (2) the new driver's sentence is "the generated device did not compile:" (`src/next/Compilation/backend.zig`, the `.failed` arm of the `--emit-so` job), where `src/link/check.zig` prints the old one | P14 as written (this row is one of its listed callers and becomes its red-first); and in `backend.zig` print the same sentence as `link/check.zig` ("codegen produced Zig that does not compile — this is an engine bug, not a problem with the model:"): export that `print` from `link/check.zig` as one `pub fn` and call it from both places |

Commands: `test -Dnext=true`; `tools/build-slot.sh W test` (the old rows unchanged).

#### NX8. `tests/refused` on the new driver: 13 of 80 (M; lane D; four rows are P11's)

- **Step.** `python3 tools/refused.py <vera-next> tests/refused`: exit 1. Replayed today with
  both binaries: the old driver passes 80 of 80, the new one fails 13, all under `emit-rtlil/`.
- **Rows.**

  | Class | Files (`//! reject`) | New driver | Action |
  |---|---|---|---|
  | not built, exit 126 | `concatenation_too_wide` (E1278), `replication_too_wide` (E1235), `variable_bit_select_ascending` (E1242) ("the digital lowering …"), `real_parameter_read` (E1232) ("the RTLIL text of a shape outside the subset") | no code | P11: each prong raises the file's code at the construct (`src/Sema/digital/sites/` already walks the refusal sites for the other 67 files: add these four shapes there, so the emitter never sees them) |
  | refused earlier, by the engine's code | `connect_module` (E1203), `indexed_width_zero` (E1238), `ordered_override_of_undeclared_module` (E1271), `ordered_ports_of_undeclared_module` (E1274), `replication_count_zero` (E1234) | E1100 with the rule's own sentence (for example "§5.2.1: an indexed part-select's width is a positive constant") | the same verdict at elaboration, as `rtlil.rulings`' second kind. Until C2 the file needs both codes: `tools/refused.py` accepts an optional second line `//! reject-next CODE` and takes it when called with `--next` (one regex, one flag; `build/runs.zig` passes `--next` under `flip`). At C2 `reject-next` becomes `reject`; DG10 (the E1100 split) re-keys them |
  | accepted, and right to | `constant_select_out_of_range` (E1243; new emits `$shiftx`: an out-of-range constant select reads x, IEEE 1364-2005 §5.2.1), `constant_wider_than_fold_limit` (E1275; the new fold has no such limit), `mixed_signal_description` (E1200; the file declares a nature and a discipline and a module with no analog content) | RTLIL, exit 0 | lifted limits: the files leave `tests/refused/` for `tests/rtlil/` as positive cases of `rtlil-equiv` (Yosys reads them; needs `.#external`), and their `codes.zon` rows are retired with DG9's (E1243, E1275 raised nowhere after C4; E1200 stays for a file that has an analog block: `analog_block.v` holds it) |
  | accepted, and **wrong** | `wreal_port` (E1214): `module m(a); input a; wreal a;` | `wire width 64 signed input 1 \a`: a real-valued net emitted as a 64-bit wire | a fix: the port's net kind comes from its later `wreal a;` declaration; the site walk checks the `.net` form (`wreal_net.v` passes) and not a port completed by a second declaration. Look the kind up through the declaration chain, as `src/Sema/discrete.zig` `isWreal` does for the analog side, and raise E1214 |

- **Red first.** `tools/refused.py selftest` gains the `reject-next` case; the step itself for
  the rest. Planted fault: accept `wreal_net.v` (drop its check): the step goes red on the old
  and the new driver.
- **Commands.** `tools/build-slot.sh W test` and `test -Dnext=true`; for the three lifted
  limits `nix develop .#external -c zig build rtlil-equiv` under a heavy slot.
- **Traps.** `tests/refused/` was DG5's way out of 72 `diag_gaps` lines: a file that moves or
  changes code changes `tools/diag_gaps.py check`: run it; an `unlisted` line that appears names
  the `codes.zon` row to retire or re-point.

### 3.7 The switch: P cards, C1-C8 (pointers into `research/plan/switch.md`, each re-checked today)

| Card | State at 1b100ad6 | Still valid as of | Delta for the implementer |
|---|---|---|---|
| P0 | landed (`9dc4e76b`) | `build.zig` `-Dnext` | none |
| P1 | **not landed** | 16 files still `@import("kernels")`: `lib/std/sim/{State,display,eval,files,logic,wide}.zig`, `lib/std/sim/mixed/monitors.zig`, `src/Sema/{eval_1364,eval_1364_fn,format,string}.zig`, `src/Sema/digital/{decl,expr,format,sysfn,task}.zig`; `lib/std/kernels/ops.zig` has the timers | **17 files**: add `lib/vpi/print.zig` (`kernels.file_table.ZfTable`); rebase over WN1 (`eval_1364.zig`) |
| P1b | landed (`3ee6a016`) | | none |
| P2+P3 | **not landed** | `tests/unit/exhaustive_tests.zig` imports `frontend`, `ir`; no `certify` in `src/next` | none |
| P4 | **not landed** | no `measure` step in `build/` | blocks G0c: schedule it before the lists are empty |
| P5a | **not landed** | no `golden` step; `tests/suite/Golden.zig` still there | after ZL (both edit `tests/differential/comp.zig`, `comp/judge.zig`); GC2 (impl-gate-cache, not merged) memoizes the new driver's runs in the same file: merge GC1/GC2 first |
| P5b | **not landed** | no `-Dcodegen-gate`, no `golden-devices` | after GC1 (`tests/differential/codegen.zig`) |
| P6a, P6b, P6c | **not landed** | `tests/suite/{Analog,Fixtures,Suite,Reject,SizeSweep}.zig` import `exe`, `zigbuild`, old `vera`; `tests/{fuzz,runners}.zig`, `tests/generators/*`, `tests/unit/oom_tests.zig` likewise | impl-fast-test's three commits (`test_all` in four shards, cached VPI runs) touch `build/unit.zig` and the runner: merge them first |
| P7 | **not landed** | | none |
| P8a-d | landed | `test-air-ref`, `test-kernels-ref`, `test-link-jobs`, `test-vdev-run` | P8c's finding: see G0c F11 |
| P8e | **not landed** | `tests/rtlil/` has no `*.expected.il` | record with the **old** driver before C1; needs `.#external` |
| P9+P10 | **not landed** | `build.zig`: "-Dnext needs P9: vera-next is built for the host only" | none |
| P11 | **not landed** | five `notBuilt` call sites in `src/next/Compilation/backend.zig`: the mixed testbench's digital half (`why.text`), "a mixed-signal design under a VPI host", "the mixed-signal testbench (VAMS §8…)", "the RTLIL text of a shape outside the subset", "the digital device backend (a .v --emit-osdi)" | O1 landed only the `.va` half of `--emit-osdi`: the `.v` half is a backend to write or a coded refusal to choose (§5 Q6) |
| P12 | half landed: `Config.int_systfs` (`src/next/Compilation/Config.zig`), read in `backend.zig` and `src/Sema/syscall.zig` | | **P12b** = the rest of the card: `tests/downstream/espice.zig` and its red-first (the test with `int_systfs` dropped). Its usage code must use the VPI entry as it is now: `session.open(gpa, table)` takes the emitted `vpi_table`; `analog.Lib` is `contract.VpiLib` (CHANGELOG, Unreleased) |
| P13a, P13b, P13c | landed (`461984c8`, `03c685c4`, `863cf1a9`) | `tests/differential/codegen.decls` | ten speed lines left: L6, and P13d if F9 fails |
| P14 | **not landed** | `src/next/Compilation/backend.zig` `engineModules` still looks for `<tree>/gompute/math.zig` beside the caller's contract | none |
| P15, P16 | landed (`473c280b`, `1c4bf98e` + `041f2a14`) | `doctest-next`, `test-probe` | none |
| R0 | not done (needs the user's yes) | | the draft's base is 1b100ad6's trunk; four PRs of L5 go to `main` first so the draft does not carry them twice |
| R1 | **not landed** | the release chain reads `lib/contract*` out of the source archive | after P9+P10 |
| C1 | waits for G0 | its delete list | **stale**: SW0 adds five roots (`render`, `float`, `format`, `behavioural`, `vpi_value`), two list kinds (`.decls`, `.certs`) and five steps to drop; the rulings counts in its "Before deleting" line are old (print them fresh) |
| C2 | waits | `build/vpi_next.zig` exists (V10), so "plan-vpi's root and imports" is concrete: `build/vpi.zig` `library` takes `vpi_next.library`'s body | `tests/host/subckt_instances_host` and `noise_psd_host` are new-backend-only hosts already (`5392db1b`, `64831cb0`): their `//! device` handling in `build/devices.zig` loses its special case |
| C3, C3b | waits | 17 moves listed | new test files since: none under `src/`/`lib/` match the move rule except those listed (the audit run found no unowned test file) |
| C4, C4b | waits | | DG9's 11 remaining codes must be ported or retired **before** C4 (they exist only in the old tree) |
| C5 | waits | | `src/next/cli/global_cache.zig` joins the Z1 fold (SW0) |
| C6, C6b, C6c, C7, C8 | wait | | C6b carries DG10a-f (280 `diag_gaps` lines); C7's CHANGELOG lines: §3.9 |

##### P13d. A speed declaration on the new device (conditional: only on a FAIL of F9; size by the fact)

Not started without L6's FAIL. If started: one fact per commit, in L6's order. Each has its old
generator as the oracle and `diff-codegen`'s `Decls` as the gate (its `codegen.decls` line goes;
the values must be equal or new ⊇ old for masks): `Setup`/`setup`/`setup_simparams`:
`src/codegen/device/codegen/` (the setup hoisting unit) against `src/Air/Setup.zig`'s
solve-invariant set, which already computes what is invariant; `constant`, `jac_const`:
`cg_*const*`; `field_use`: `field_use.zig`; `lane_masks`, `batch_*`: `lib/contract/masks.zig`
readers. The #134 host (`tests/host/field_use_check.zig`) is `field_use`'s red-first: it must
fail on a device that declares a field unread which `eval` reads.

### 3.8 F2-F13

| F | What is left | Card | When |
|---|---|---|---|
| F1 | 444 lines | §2 | Phase 1 |
| F2 | the suite by name on the new driver; `tools/vera.xfail` 3 → 0 | G0-early, G0b, F2a | Phase 1-2 |
| F3 | `tools/diag_gaps.xfail` 362 | below | Phases 1, 3, 4 |
| F4 | C1-C8 | §3.7 | Phase 3 |
| F5-F11 | the report | G0c | Phase 2 |
| F12 | the layout audit | switch.md "C8 = F12", still valid as of its Appendix B once SW0 regenerates the tree list | end of Phase 3 |
| F13 | the ESPice port | switch.md "F13", still valid as of `../ESPice` @ 1e55e062 (pins VerA 0bc0092b, no `dev/vera-0.30` branch yet) | starts at G0d, ends after C6c |

**F3, refreshed** (`research/plan/diag-gaps.md`; the list was 726 on 12-03 and is 362 by path
today, grouped by the card each line names):

| Card | Lines left | State | What it waits on |
|---|---:|---|---|
| DG1, DG2, DG3, DG5, DG6 | 0 | landed | |
| DG4 | 1 (`untested E0250`) | 16 of 17 landed | open question 3 of that plan: `tests/suite/Reject.zig` `compileFixture` must pass `.sim = .verilog_a` for a fixture under `verilog-a/`; one commit, then `suite -- ams` once to see what else moves (lane D, S) |
| lower-codes C2 row c | 1 (`wording E0512`) | the list line says `src/Sema/syscall.zig` `.event` arm, retargets to E0701 | `python3 tools/diag_gaps.py check` says whether it is an xpass now (C2 landed at `2dfb8bd7`): if so the lead deletes the line; if not, the one-line retarget in that arm (E0512 → E0701) is lane A's, with C18 |
| DG7 | 30 | deferred by its implementer, accepted | four decisions (diag-gaps §5 item 10: the spice `//! spice` route, E1011's `reject-run`, the E0235/E1147 re-kinds, the ledger rows). Recommended: fold (c) into DG10, give (a) and (b) one harness key each in `tools/refused.py`, and do (d) with the suite push. Until decided the 30 lines stay `# DG7` |
| DG8 | 39 | 34 fixtures patched (`research/plan/patches/DG8.patch`), 39 reported | **the user's suite pushes** (L8): the patches under `research/plan/patches/` are applied in the submodule's remote, then the pin moves and the lines go |
| DG9 | 11 | 6 of 17 landed (E0824, E0231, E0217, E1149, E0433, E0153) | before C4: each remaining code (`untested` E0132, E0306, E0307, E0311, W1162; `unlisted` E0997, E1004, E1099, E1101, W0250, W1098) is ported with its fixture or retired with its `codes.zon` row; the card's per-row table is still valid as of `tools/diag_gaps.xfail`'s 11 `# DG9` lines (lane D, S per row) |
| DG10a-f | 280 | not started | after C6b's rename lands (the E1100 split into IEEE 1364 rule keys); still valid as written: it depends only on `codes.zon` and the fixtures |

L8 (lead, outward-facing): the suite pushes queued in `research/README.md` "Waiting on the
user" plus `research/plan/patches/DG{2,4,6,8,9,9b,9c}.patch` and F2a's re-kind. They gate DG8's
39 lines and nothing else in this plan.

### 3.9 The release

`research/plan/switch.md` cards R0, R1, R2 are still valid as of `CONTRIBUTING.md`, `packaging/`
and `.github/workflows/` (not re-read line by line today: the implementer of R1 checks the seven
files its card names). The lead-only steps, in order (L9):

1. R0: the draft pull request to `main` (now; the user's yes).
2. L5's four pull requests merged to `main` (so `main` carries the old-side fixes before 0.30).
3. The user's "go" on G0c's report.
4. The trunk's pull request marked ready after C8 and F13 step 7; the required checks `test`,
   `cross`, `conformance`, `external`, `nix` on the merge result; the user merges.
5. `release-prep` (`tools/conformance.py --changelog v0.30.0`), its pull request approved.
6. The tag; `publish` re-measures the CHANGELOG's numbers and refuses a mismatch.
7. `nix: sources.json for v0.30.0`, approved twice.
8. ESPice's own pull request (F13 step 9).

**The CHANGELOG, by hand, one line per change, each citing its issue** (the issues do not exist
yet: switchover Q1; filing them is a lead step before C7). What `## Unreleased` already has: the
VPI library for analog designs, `vera_kernels.report_domain`, `SaySite.ints`/`StatusSite.ints`.
What C7 must add, each with a measured number where it has one: the new pipeline is the
compiler (C2); the old one is gone (C4: lines before and after, from C8's audit); the layout
(C5); `gm` → Gompute (C6c, contract); the diagnostic-code renames (C6b: the alias map); device
text and build totals (F7, F8, from G0c); compiler RSS and wall (F5, F6); the rulings by clause
(C1's commit message: every old-side bug the rewrite fixed, grouped by LRM clause); W0650's new
rule (IEEE 754 intervals, a default probe bound of 10); `checkShape` (a card that moves a
structural parameter is refused by the device: a host re-elaborates, VAMS-2023 §8.2); the two
lifted limits of F2a; `--state=2` refused (4-state only).

## 4. File-conflict order

A card that edits a file listed here lands in the order given (left first). Everything not
listed is single-owner. Every lowering card also appends fields to `src/Sema.zig`: append at the
end of the struct; those merges are mechanical.

| File | Order |
|---|---|
| `tests/differential/float.zig` | FC1+FC2 → ZL |
| `tests/differential/comp.zig`, `comp/judge.zig` | ZL → merge of impl-gate-cache's GC2 → P5a |
| `tests/differential/render.zig` | RR1 only (deleted at C1) |
| `src/codegen/zig/say.zig` | NX1 only (CG2 changes what reaches `format`, not the file) |
| `src/codegen/zig/DeclGen.zig` | NX3 (`genAcDyn`) → NX5 (`field_use`) → P13d |
| `src/codegen/zig/Function.zig`, `state.zig` | NX4 (held arrays) → NX5 (`Uses.inst` as a bit set) |
| `tests/differential/codegen.zig`, `codegen/dyn.zig` | NX3 (`ac_dyn_slots`, `acDyn` compared) → merge of GC1 → P5b |
| `build/devices.zig`, `build/external.zig`, `build/runs.zig` | NX7, NX8 (`--next`), then C2 |
| `tools/refused.py`, `tests/refused/` | NX8 only |
| `src/next/Compilation/air_passes.zig` | ZL (`instLocs`) → CG1 row c (one line of `run`) |
| `src/next/Compilation/backend.zig` | P14 with NX7 (the `.failed` arm's sentence) → P2+P3 → P11 |
| `src/next/Compilation/errors.zig`, `src/Zcu.zig` (`failed`), `src/Sema.zig` (`Why`) | TX2 step 0 only |
| `src/Sema/discrete_check.zig` | MX2 (`Free`, `Digital.inst`) → TX1 rows 23, 24 → TX2 rows n, q → CX1 row d |
| `src/Sema/discrete.zig` | C18 → C12b (`discreteDecl`) → C9b (`declare`) → F2a; TX2 rows p and r are one `fail` each, any time |
| `src/Sema/expr.zig` | C18 → C19 → CG2 (`declRef`, the string arm) → TX1 rows 1, 6, 7, 20 → F2a |
| `src/Sema/access.zig` | C19 → C8 → C12b step 3 → C9b step 5 → TX1 rows 10, 12, 16 → TX2 row s |
| `src/Sema/string.zig` | P1 (an import line) → CX1 rows a, b → TX1 row 19 → TX2 rows d, m |
| `src/Sema/eval_1364.zig`, `eval_fn.zig` | WN1 and P1 in either order (P1 changes one import line) |
| `src/Sema/syscall.zig` | WN1 → C8 (alias dispatch) → CG1 row d |
| `src/Sema/control.zig` | NX2 (`block`, the region) → CG2 (`assignTo`'s map) → CG1 row d (the task arm) → TX1 rows 5, 9 → TX2 rows b, i |
| `src/Sema/func.zig` | CG2 (copy-out) → C9b step 6 → TX2 row o |
| `src/Sema/op.zig` | C19 → C20 (`select` pub) → TX1 row 8 → TX2 row g |
| `src/Sema/portbind.zig` | C12b → TX1 row 15 |
| `src/Sema/net.zig` | C9b step 2 → CG1 row a (the ground net) → TX2 row a |
| `src/Sema/hier.zig` | TX1 rows 2, 3, 10, 11, 13 (C14 is merged) |
| `lib/std/sim/mixed/*` | MX1 → F2a's string row |
| `build/rewrite.zig`, `build/rewrite_comp.zig` | RR1 (one `.reads`) → P5a → P4 → P5b → P8e; C1 rewrites both |
| `build/unit.zig` | merge of impl-fast-test → P2+P3 → P6c |

**Lanes that never meet:** lane D with lanes A and C (build, test harness and driver against
`src/Sema` and `lib/std/sim`), except P1's import lines. FC1+FC2 and ZL with everything but
lane D's P5a. **The pair to keep apart:** TX1/TX2 and lane A inside one file in the same week:
a TX row waits for the lane A card that is open on its file (the table's order), and is one
`fail` call when it lands.

**Heavy slots (two).** Lane A: a full diff-lower (4 min) and diff-comp (6 min) per card. Lane B:
diff-float (under a minute cold for a filter, 3 min full) and one full diff-comp per card. Lane
C: diff-codegen filtered (small lock). Lane D: `test` (2.5 min) and no corpus step until P5a.
The lead's L1, L2, the G0-early runs and each rebaseline take a slot between lane merges; with
`conformance` and `conformance-next` the longest (run them overnight or while lanes are on
filtered steps).

## 5. Open questions, each with the recommended decision

1. **F2 says `tools/vera.xfail` is empty; it holds three xfailed positives on both drivers.**
   Recommended: card F2a. Two become features if their LRM reading holds
   (`indexed_part_select_read_in_analog`, IEEE 1364-2005 §5.2.1; `digital_string_read_in_analog`
   only if VAMS-2023 §7.3.1 makes the read legal, else it is re-kinded), the third
   (`simprobe_name_from_string_variable`) is an error §9.16 requires, so the suite re-kinds it
   to `//! reject` (the user's push). G0b compares old and new **by name** either way; only the
   word "empty" in F2 needs the lead's sign-off if a line stays.
2. **ZL replaces 53 byte comparisons of a W0650 label by a certificate.** Recommended: yes, as
   diag-text's open question 2 decided in advance (its trigger, more than about ten units, is
   met five times over). The alternative, porting the old SSA walk's order into the slot IR
   shape by shape (seven shapes), has no bound and fixes a hint, not a verdict. What stays
   byte-compared for every unit: the headline, the unit, the contribution, the location.
3. **A `%s` of a string the compiler does not know drops the whole display task on a `.record`
   device, silently.** After CG2 that is only a string whose value really is run-time. The old
   device had no such case (its strings were compile-time). Recommended: W0850 at the task (the
   code already means "task dropped: a device does not print…"; `src/next/Compilation/backend.zig`
   raises it for file tasks and `$monitor` today), added in CG2's commit. It cannot enter a list:
   diff-comp's testbench prints through `.emit`, diff-codegen compares devices, not warnings.
4. **The ten speed-only declarations (L6).** Recommended: the rule as written there, fixed
   before the numbers: p90 ≤ 1.0 and no device slower → ten rulings, nothing built; else P13d in
   the stated order until it passes. ESPice's bypass and batch paths then run on the contract's
   defaults, which is correct and is what F13's deck oracle checks.
5. **Five differential steps added since the switch plan have an old side and retire at C1**
   (diff-render, diff-float, diff-format, diff-behavioural, diff-vpi-value; SW0). Recommended:
   retire them, with the replacement SW0 names for each. Keeping any as a golden would freeze
   today's text as the oracle, which is the thing compiler-construction rule 9 allows only for
   byte-identical refactors (C1-C6), and those already have `golden`.
6. **`.v --emit-osdi` on the new driver** exits "not built" (`backend.zig`, the
   `.digital_device` call). P11 needs every such prong to be a backend or a coded refusal.
   Recommended: build it (the `.v` half of drivers.md card O1: the `.v` contract device linked
   under `osdi_dyn.zig`, as `--emit-so` already links it), in lane D before P11: the old driver
   has it, `test -Dnext` has four rows on it, and a refusal would be a feature the release
   removes. The other four prongs are mixed-signal shapes (a mixed design under a VPI host, a
   testbench with no digital half found): coded refusals with an `unsup` row each.
7. **TX2 row s (the `expected `)`` caret text and the insertion drawn under it).** HYPOTHESIS
   that `Why.suggest` can carry an insertion. Recommended: if `errors.zig`'s `b.suggest` needs a
   non-empty span, rule the line instead (`comp.rulings`, kind `location holds:`, which
   `b6dba363` added): the report's code, place and message already agree, and the fix-it is
   advice.
8. **Two rulings wait on one `--run` each** (L4 `ac_stim_quadrature`, MX1 row e
   `probe_in_continuous_assign_refused`). Recommended: the lead makes both runs at the next
   free small lock; both are expected to be rulings (IEEE 754 for the first, the fixture's own
   `//! reject-run E1100` for the second).
9. **Run `conformance-next` and `test -Dnext` now, not at G0** (G0-early). Recommended: yes.
   2,771 external-suite rows and 965 decks have never run on the new driver under any
   differential step; finding their failures after the lists are empty would put an unknown
   amount of work between F1 and G0.
10. **Lane D is long (14 cards) and nothing else waits on most of it until G0.** Recommended:
    keep one implementer on it now; when lane B or C finishes (both are shorter), that
    implementer takes P6a-c and P7 (test harness only, file-disjoint from P4/P5).
11. **`simprobe_name_from_string_variable` after C20 and CG2.** If the new side then says E0817
    as the old one does, its `lower.xfail` and `comp.xfail` lines go by themselves and no
    ruling is needed; C20's delta in §3.3 asks for a ruling only if the codes still differ.
    Recommended: land CG2 before C20's rebaseline so the question answers itself.
12. **`field_use` on the new device: speed fact or contract parity?** L6 put it with the ten
    speed-only declarations F9 decides. `q_only_latch_host` fails on it under `-Dnext`, 20 hosts'
    `checkClearBits` are vacuous without it, and `research/switchover.md` P13 required it before
    G0. Recommended: build it now (card NX5), and leave only the other nine names to L6's rule.
    The batch trio stays L6's: no host needs it once NX6 applies the contract's own `batch_ok`
    guard.
13. **Three `tests/refused` files the new driver accepts with correct RTLIL** (NX8:
    `constant_select_out_of_range`, `constant_wider_than_fold_limit`, `mixed_signal_description`).
    Recommended: lifted limits, moved to `tests/rtlil` under Yosys; the fourth accepted file
    (`wreal_port`) is a wrong output and is fixed, never moved.
14. **Lifted (work field):** a buffer array (past 2^16 elements, ec0fa8d3) written in a loop or at
    more than 8 sites works in an `Instance` field `work<k>`, refilled from the held field each
    evaluation and committed by `updateState` (2^17 in a `for`: old `--run` 2.80 s / 165 MB, new
    0.49 s / 181 MB). One whose elements carry derivative lanes keeps a value and one `ddxAt` per
    lane of its mask per element, rebuilt from the family's `probe`/`scale`/`add` (ARR3; 2^17
    `x[i] = i * V(p)`: old 0.49 s / 164 MB, new 0.53 s / 179 MB, d res/dV 131072 on both). Left:
    the whole refill per evaluation (a per-element written mark would lift it).

## Appendix. How the coverage was computed (scratch, not committed)

`join.py`: the committed lists (comp reasons from the 11:52 gate's `comp.xfail.new`, minus the 8
XPASS paths) joined with every `research/plan/*.tsv`. `run.sh`/sweep: both drivers in `--lint`
on each listed analog fixture, old at `--unknown-bound=10`. `w0650.py`: per fixture, the W0650
units only one side prints, the units both print with different block text, and whether
anything else differs once those blocks and the warning count are gone. `assign.py`: one card
per line (explicit names for the small groups, the live card for a path a lower-codes card
names, the W0650 class otherwise), failing on a line with no card. `tag.py`: the L1 rows whose
source calls something `float.zig` `hostCall` does not answer. Output: `rest.tsv`, 444 rows.
