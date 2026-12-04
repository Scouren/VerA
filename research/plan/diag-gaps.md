# Plan: diag-gaps (F3) — `tools/diag_gaps.xfail` to empty

Read at `cand7` 60db6428 (conformance submodule a763eee). No build was run. Every count
comes from `tools/diag_gaps.py` itself (`check`, `report`, and its `Model` imported by a
read-only script); every fixture marked VERIFIED was run on the two ready drivers
(`vera` = old, `vera-next` = new), one file at a time. Sidecar: `research/plan/diag-gaps.tsv`
(`list gate subject task codes`, 726 rows, written by a script over the script's own `Model`).

`tools/vera.xfail` (6 lines) and `tests/suite.xfail` (3 lines) hold comments only: 0 entries
each. Nothing to clear there; DG1 changes which of them the script reads.

## 0. What a line means

`tools/diag_gaps.xfail` is read by `read_diag_xfail` (`tools/diag_gaps.py`): each non-comment
line is `<gate> <subject> # reason`; only the first two words count. `python3
tools/diag_gaps.py check` (in `zig build test`, `build/runs.zig` `diag_gaps_check`) builds a
`Model` and computes `Model.gates()`: for each gate a set of subjects that fail it **today**.
`gate_delta` then compares sets by name:

- a subject a gate names today that the file does not list → `FAIL <gate>: new subject`;
- a listed line whose subject the gate no longer names → `FAIL xpass` (delete the line).

So a line is **not** old-vs-new. It says "this named gap exists in the catalogue, the fixtures
or the ledgers", and it goes away only when the gap does. No ruling can clear one.

| gate | subject | the line is true while | lines |
|---|---|---|---:|
| `dead` | a code | a live `codes.zon` row has no raise site (a `.E0123` token, or `[E0123]`/`"E0123"` in a string, in `lib/**`, `src/**` `.zig`/`.zig.txt`, outside `test {}` blocks and outside `RAISE_SKIP`), **or** a `kind = .retired` row has one | 29 |
| `untested` | a code | a `rule`/`syntax` row is named by no fixture directive (`//! reject`, `reject-only`, `reject-run`, `warn`) under the fixture roots | 36 |
| `unlisted` | a code | an `unsup` row is named by no fixture directive **and** by no xfail reason whose path exists | 78 |
| `misuse` | a fixture path | a file under the shared `tests/conformance/tests/` names an `unsup`/`limit`/`lint`/`ice` row in one of those four directives | 253 |
| `cite` | a fixture path | the file names a `rule` row whose `clause`/`also` is not equal to, above or below any clause the file cites (`//! lrm X` = AMS, `//! inherited … X` = IEEE 1364) | 285 |
| `nospec` | a code | a `rule`/`syntax` row's clause has no ledger sentence whose `pol` contains `-` (and the clause is not marked `no-prohibition` in `vera/clauses/*/CLAUSES.tsv`); or an `unsup` row's clause does not exist | 44 |
| `ledger` | `v2005` | `tests/conformance/vera/ledger/OBLIGATIONS-1364.tsv` does not exist | 1 |
| `unknown`, `wording` | — | (0 lines today) | 0 |
| | | **total** | **726** |

Three facts about the script that the old plans did not have (all VERIFIED by reading
`tools/diag_gaps.py` and running it):

1. `dead` is blind today. `lib/diag/code.zig` (the OLD catalogue table, lines 67-178) spells
   every code as `"E0123"`, so every row "has a raise site". The 29 `dead` lines are the 29
   retired rows, whose only site is that table. The gate starts to work the day `lib/diag` is
   skipped (DG1) or deleted (switch C4). On that day every live code the surviving tree does
   not raise becomes a `dead` line: **95 codes today** (§2, group N).
2. `unlisted`'s xfail route cannot work. `listed_unsup` reads
   `tests/conformance/vera/xfail` (a stale copy nothing else reads; VerA's harness reads
   `tests/suite.xfail`, `tests/suite/Walk.zig` `xfailList`) and resolves `tools/vera.xfail`
   names against the repo root, while `conform` prints them relative to
   `tests/conformance/tests/`. No line of either file can ever satisfy it. Fixed in DG1.
3. `misuse` is wider than its own definition. `research/diagcodes.md` §1.7 defines it over
   `//! reject*` ("the tool-neutral suite demands that every tool refuse legal code"); the
   script also counts `//! warn`, which `conform` never reads (suite README, "Writing a
   test": the harness reads only the verdict lines, and `warn` is not one). 39 of the 253
   lines are `warn`-only. Fixed in DG1.

## 1. Coverage: 726 lines → 10 cards, nothing left over

Computed by replaying `Model.gates()` with DG1's script fixes and DG3's catalogue rulings
applied in memory (no file touched), then assigning each of today's 726 lines to the card that
removes it. Row per line in `research/plan/diag-gaps.tsv`.

| card | what | dead | untested | unlisted | misuse | cite | nospec | ledger | **lines** | size | starts |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|---|
| DG1 | `tools/diag_gaps.py`: six corrections + their selftests | 29 | | | 39 | 56 | 16 | | **140** | S | today |
| DG2 | ledgers (submodule): the IEEE seed with 17 clauses classified, 15 AMS rows | | | | | | 15 | 1 | **16** | S | today, user's push |
| DG3 | `codes.zon` rulings: 14 clause/kind moves, 26 `also` | | | | | 66 | 11 | | **77** | S | today |
| DG4 | 17 rule codes get a fixture or a directive (suite) | | 17 | | | | | | **17** | S | today, user's push |
| DG5 | `tests/refused/` (77 `--emit-rtlil` fixtures, 2 more) + its runner | | 9 | 63 | | | | | **72** | M | today (after DG1, DG3) |
| DG6 | 8 `unsup` codes outside rtlil: `//! warn` lines and xfailed positives | | | 8 | | | | | **8** | S | after DG1 |
| DG7 | 28 shared fixtures that demand refusal of legal source: move, flip or re-kind | | | | 28 | | | | **28** | M | today, user's push |
| DG8 | 71 fixtures cite beside their rule's clause: citation lines | | | | | 71 | | | **71** | M | after DG3, user's push |
| DG9 | 17 codes only the old pipeline raises and no fixture names: port or retire | | 10 | 7 | | | | | **17** | L | before C4 |
| DG10 | the splits (E1100 and 19 coarse codes) | | | | 186 | 92 | 2 | | **280** | L | **after C6b** |
| | **total** | 29 | 36 | 78 | 253 | 285 | 44 | 1 | **726** | | |

446 lines can start today (DG1-DG9); 280 wait for the switch (DG10 = `finish.md`'s B3; 280,
not its 274: that count was an estimate, this one is the replay's). `tools/vera.xfail`: 0 entries.
`tests/suite.xfail`: 0 entries.

Lines DG3 creates on the way (each cleared by a later card, named there): `unlisted E1272`
(DG5), `misuse` ×2 for E0515's fixtures (DG7), `cite` ×2 (`limexp_v1_spelling_rejected.va`,
`operator_missing_mandatory_argument.va`: DG8).

Lines that appear on their own, outside this file's 726:

| when | what | lines | owner |
|---|---|---:|---|
| DG2's IEEE seed lands without its classification | V2005 `nospec` wakes on unreviewed `pol` | +29 | DG2 carries the classification, so +0 |
| switch C4 deletes the old modules | every live code only the old tree raises turns `dead` | up to +95 | §2 group N: 60 are forced by F1/G0 (a fixture names them), 35 are DG9's |
| a new `unsup` row lands with no fixture (vpi Q5) | `unlisted` | +1 each | the PR that adds the row |

## 2. The groups

### N. Codes the new pipeline never emits (95 live codes; not a gate today)

"New" = what survives C4 (`research/switchover.md` §4.1): `lib/std/`, `lib/contract*`,
`lib/osdi_dyn*`, `src/InternPool.zig`, `src/Air*`, `src/sema.zig`, `src/Sema*`, `src/link*`,
`src/codegen.zig`, `src/codegen/{zig,bench,rtlil,digital_next}*`, `src/next/`.

- **60 have a fixture.** The conformance run on the new driver (G0) and the `codes` lines of
  `lower.xfail`/`comp.xfail` force each one: they belong to the lowering planners, not here.
  Listed so nobody retires them: E0216 E0223 E0303 E0308 E0312 E0319 E0330 E0331 E0344 E0353
  E0356 E0365 E0366 E0367 E0372 E0403 E0404 E0424 E0428 E0429 E0439 E0477 E0483 E0509 E0513
  E0518 E0520 E0523 E0527 E0528 E0531 E0540 E0572 E0574 E0701 E0702 E0705 E0807 E0808 E0812
  E0814 E0888 E0889 E0892 E0893 E0894 E0924 E0926 E0960 E0998 E0222 E1014 W0149 W0251 W0253
  W0259 W0850 W0852 W0853 W0854.
- **35 have none**, so no oracle anywhere asks for them. 11 are `--emit-rtlil` codes (E1200
  E1232 E1234 E1235 E1238 E1242 E1243 E1271 E1274 E1275 E1278): DG5 gives each a fixture, which
  the product driver must pass, so the switch forces them. The other 24 are DG9's: 16 hold a
  line today (`untested` 9, `unlisted` 7) and 8 hold none and would arrive as new `dead` lines
  at C4 (E1016 E1019 E1020 E1021 E1022 E1276 E1277 W1050).
- E0216, E0217 and E0231 look raised on the new side only because `lib/std/vams/Ast/test.zig:25`
  spells them in a file-scope table. DG1 skips test roots, so they count as not raised.

### F. Codes that need a fixture (114 lines today)

| where the fixture goes | codes | card |
|---|---|---|
| shared suite, an existing fixture gains the code on its directive | E0402 E0431 E0530 E0708 W1156 W1199 | DG4 |
| shared suite, a new fixture (texts in the card, VERIFIED on both drivers) | E0147 E0152 E0245 E0250 E0374 E0375 E0486 W1150 W1151 W1160; E0153 (HYPOTHESIS); E0433 (DG9) | DG4 |
| VerA's own `tests/refused/` (no submodule push) | the 77 `--emit-rtlil` refusals | DG5 |
| shared suite, `//! warn` on a positive fixture, or an xfailed positive | E0437 E0706 E0823 E1103 E1104 W0252 W1051 W1105 | DG6 |

### U. Codes that cannot be reached (DG9 retires them)

| code | why no source reaches it | status |
|---|---|---|
| E0132 `8'h;` | the tokenizer refuses a base with no digit first (E0209, both drivers) | VERIFIED by probe; old site `lib/frontend/parser/literal.zig` `error.MissingDigits` |
| E0307 array with no dimensions | `real a[];` is a parse error (E0209); `dimsBounds` is only called with `dims.len != 0` | VERIFIED by probe |
| E0306 select of a non-name as a net | `V((n)[0])`, `V(abs(1.0)[0])`, `V({n[0], n[1]}[0])` are parse errors (E0208) | VERIFIED by probe, three forms |
| E1101 `--two-state` | the new driver has no 2-state mode (`--two-state` → usage error, exit 2) | VERIFIED |
| E1271, E1274 rtlil: ordered override/ports of an undeclared module | reached on the old driver (DG5's fixtures); on the new one the front end refuses the undeclared module first (E1100) | VERIFIED; retire at C2 (DG9) |
| E1020 (`ice`), E1277 (stack) | a defect and a stack bound: no fixture can demand them | by kind |

## 3. Task cards

Common to every card. Gate commands, in this order, each gated on its own exit code
(`cmd > log 2>&1; echo $?`): `python3 tools/diag_gaps.py selftest`, `python3
tools/diag_gaps.py check`, then `tools/build-slot.sh <worktree> check`. A card that edits
`codes.zon` adds `tools/build-slot.sh <wt> test-vams` and `tools/build-slot.sh <wt> diff-diag`.
A card that edits `tests/conformance/**` delivers a patch for the user's submodule branch
(`research/README.md` "Waiting on the user"): its `tools/diag_gaps.xfail` lines are deleted in
the VerA commit that moves the submodule pin, never before (an early delete is a `FAIL new
subject`, a late one a `FAIL xpass`). The lines a card deletes are exactly
`awk -F'\t' '$4=="DGn"{print $2" "$3}' research/plan/diag-gaps.tsv`; `check` must print that
set as `FAIL xpass` lines before the delete and `check: clean` after. Never use `git add -u`
in a worktree (the `tests/conformance` symlink).

---

### DG1 — `tools/diag_gaps.py`: six corrections (140 lines) · S · depends on nothing

Clears `dead` 29, `misuse` 39, `cite` 56, `nospec` 16. Adds no line (replayed).

**Root causes (all VERIFIED by reading the script and replaying its gates):**

| # | defect | where (`tools/diag_gaps.py`) | lines |
|---|---|---|---:|
| a | the old catalogue table `lib/diag/code.zig` spells every code, so every row has a "raise site"; `RAISE_SKIP` skips only `lib/diag/codes` | `RAISE_SKIP`, `source_files` | dead 29 |
| b | a file-scope table in a test root (`lib/std/vams/Ast/test.zig:25`) counts as a raise site | `source_files` | 0 today (E0216, E0217, E0231 at C4) |
| c | `misuse` counts `//! warn`, which no tool but VerA reads; diagcodes.md §1.7 defines it over `//! reject*` | `scan_fixtures`, `Model.gates` | misuse 39 |
| d | `NUMBERED = ^[0-9A-H](?:\.[0-9]+)*$` matches only a one-character chapter, so `//! inherited IEEE 1364-2005 17.2.9` records no citation (967 of the suite's 1,606 `inherited` clauses are two-digit); and only the last clause of a line is kept | `NUMBERED`, `scan_fixtures` | cite 36 |
| e | VERA rows (`std = .vera`) have no ledger and no citation word, by design (diagcodes.md §1.2 "VERA: no denominator"), yet `cite` and `nospec` judge them | `Model.gates` | nospec 16, cite 20 |
| f | `listed_unsup` reads a file no harness reads and resolves `tools/vera.xfail` against the wrong root (§0 fact 2) | `VERA_XFAIL`, `listed_unsup` | 0 (DG6 needs it) |

**The edit, one file (`tools/diag_gaps.py`) plus the list:**

```python
# constants
FIXTURE_ROOTS = (SUBMODULE / "tests", SUBMODULE / "vera/rtlil", SUBMODULE / "vera/osdi",
                 SUBMODULE / "vera/beh_verilog", SUBMODULE / "vera/host",
                 ROOT / "tests/refused")            # DG5's directory; absent today: fixture_files skips it
RAISE_SKIP = (ROOT / "lib/std/vams/Diag", ROOT / "lib/diag")   # both catalogues (the old one until C4)
TEST_ROOT = re.compile(r"(?:^|_)tests?\.zig$")            # test.zig, tests.zig, x_test.zig
VERA_XFAIL = ROOT / "tests/suite.xfail"                   # suite-root paths: tests/verilog/16_sdf/x.v
NUMBERED = re.compile(r"^(?:[0-9]+|[A-H])(?:\.[0-9]+)*$")

# source_files(): after the RAISE_SKIP test
            if TEST_ROOT.search(path.name):
                continue

# scan_fixtures(): returns (uses, cites, demands)
    demands = collections.defaultdict(list)     # reject/reject-only/reject-run only: what `conform` judges
    ...
            if word in ("reject", "reject-only", "reject-run", "warn"):
                for token in rest.split():
                    if CODE_RE.match(token):
                        uses[token].append(rel)
                        if word != "warn":
                            demands[token].append(rel)
    ...
            elif word in ("inherited", "inherited-reject"):
                for token in rest.replace(",", " ").split():
                    token = token.partition(":")[0]
                    if NUMBERED.match(token) and token != "1364":
                        cites[rel].append(("v2005", token))
    return uses, cites, demands

# listed_unsup(): the second base
    for xfail, base in ((vera_xfail, SUBMODULE), (tools_xfail, SUBMODULE / "tests")):

# Model: __init__ takes and stores `demands` (after `cites`); build() unpacks three values and passes it.
# Model.gates():
        for name, paths in self.demands.items():          # was self.uses.items(): the misuse loop
        ...
            if row.kind != "rule" or name not in self.uses or row.std == "vera":   # the cite loop
                continue
        ...
            for s, c in row_clauses(row):                 # the nospec loop
                if s == "vera" or s in self.ledger_missing:
                    continue
```

Update the module docstring (`tests/suite.xfail` in place of `tests/conformance/vera/xfail`) and
`scan_fixtures`'s. `SyntheticWorld.setUpClass` patches the constants by name: add
`"TEST_ROOT"` only if the synthetic tree needs another value (it does not).

**Oracle.** The script's own `selftest` (hand-written expectations) and
`research/diagcodes.md` §1.2, §1.4, §1.7, whose wording each fix restores. Not old-vs-new.

**Red first** (each test added to `selftest`, run before its fix, must fail):

| fix | test | fails before because |
|---|---|---|
| a | `RealTreePlantedGaps`: no subject of `gates()["dead"]` is a `kind == "retired"` row | 29 retired rows are there |
| b | `SyntheticWorld`: `lib/x_test.zig` spelling `.E9003` at file scope, row E9003 live → `dead` holds E9003 | the scan counts it |
| c | `SyntheticWorld`: `tests/w.va` with `//! warn W9001` (a `lint` row) → not in `misuse`; a sibling with `//! reject W9001` → in `misuse` | both are in |
| d | `SyntheticWorld`: `tests/v.v` with `//! inherited IEEE 1364-2005 17.2 19.4` and `//! reject E9004` (rule, `v2005`, clause `17.2`) → not in `cite` | nothing is cited |
| e | `SyntheticWorld`: a `rule` row with `std = .vera`, a fixture rejecting it that cites `lrm 2.9` → in neither `cite` nor `nospec` | in both |
| f | `SyntheticWorld`: `VERA_XFAIL` file with `tests/u.va # needs E9005` (an `unsup` row, the path exists) → E9005 not in `unlisted` | (add the file; today the constant points at a missing one) |

Planted fault after the fix: revert `NUMBERED` → test d red; drop `ROOT / "lib/diag"` → test a red.

**Then** delete the 140 `tools/diag_gaps.xfail` lines (TSV rows with task DG1) and rewrite the
file's header comment: lines are no longer "auto-seeded"; each remaining line names its card
(`# DG7`, `# DG10`, …; take the card from the TSV).

**Commands.** The common ones. Expected `check` summary after: `dead 0, unknown 0, untested 36,
unlisted 78, misuse 214, cite 229, nospec 28, wording 0, ledger 1`.

**Traps.** `tools/xfail_classes.py:145` reads the list's rows (gate, subject): unchanged
format. `build/runs.zig` wiring is untouched. The `report` verdicts `positive-only`/`uncited`
for V2005 move with fix d: report-only, not gated. Do not point `FIXTURE_ROOTS` at VerA's own
`tests/{rtlil,osdi,beh_verilog,host}` (they hold no directive; a later card can).

---

### DG2 — the ledgers (16 lines) · S · submodule patch · depends on DG1 (same list file)

Clears `ledger v2005` 1 and `nospec` 15; prevents +29 `nospec`.

**Root cause, VERIFIED.** (1) `tests/conformance/vera/ledger/OBLIGATIONS-1364.tsv` does not
exist (`Model.build` → `ledger_missing = {"v2005"}`). Regenerated here with `pdftotext` on
`PATH`: 1,700 rows, `pol` `?` except the regex-seeded `-`. With the bare seed `check` names 29
new `nospec` subjects (E0101 E0104-E0108 E0121-E0126 E0128 E0140 E0141 E0144 E0147 E0152 E0153
E0243 E0244 E0245 E1247 E1272 W1150 W1151 W1156 W1160 W1199). With the 18 `pol` values and 4
manual rows below, `check` reports only `xpass: ledger v2005` and `ledger --update --std V2005`
(dry run) reports `1704 match, 0 moved, 0 new, 0 vanished` (both run in scratch). (2) 15 AMS
rule rows cite a clause whose ledger rows carry no `-`.

**The edit.**

1. `python3 tools/diag_gaps.py ledger --update --std V2005 --write` (checks the PDF's sha256;
   `docs/specification/1364-2005.pdf` is local, never committed).
2. In `OBLIGATIONS-1364.tsv` set columns 4 (`pol`) and 5 (`kind` = `-`) of these rows (find by
   id; the hash is there to confirm the row). Read each with
   `python3 tools/diag_gaps.py ledger --std V2005 --show <clause>` first: the oracle is the
   sentence, and a row whose sentence does not state what the "because" column says stays `?`
   and is reported back, not flipped.

   | id | hash | pol | because (the codes that cite the clause) |
   |---|---|---|---|
   | 19.4:1 | 63598334 | `-` | `` `else``/`` `elsif`` "shall be preceded by an `` `ifdef `` or `` `ifndef ``" (E0101, E0104-E0108) |
   | 19.5:1 | d413837a | `+-` | only white space or a comment beside `` `include `` (E0121-E0126, E0144) |
   | 19.5:3 | c3410a1c | `+-` | include nesting "shall be finite" |
   | 19.7:4 | a302ea69 | `-` | "Comments are not allowed on the same line as a `` `line ``" (E0128) |
   | 19.7:5, 19.7:6, 19.7:7 | 68546888, 82e1527e, fc362212 | `+-` | number positive, filename a string, level 0, 1 or 2 |
   | 19.2:1 | 39d06b0b | `+-` | under `none` "all nets shall be explicitly declared" (E0140) |
   | 19.9:1 | 7cb762e4 | `+-` | "specified in pairs outside of the module declarations" (E0141) |
   | 28.2:1 | e009688b | `+-` | decryption "where the proper key is supplied" (E0152, E0153) |
   | 14.2:2 | 3580a55d | `+-` | a module path joins a source and a destination (E0245) |
   | 9.2:1 | e7efeb94 | `+-` | "The lefthand side shall be a variable" (E1247) |
   | 12.2.2.1:1 | 906485bb | `+-` | ordered overrides follow declaration order (E1271, E1272) |
   | 17.2.9:1 | ba565ccb | `+-` | the file "shall contain only" numbers (W1157, W1156) |
   | 17.2.9:11 | b35a78dc | `+-` | file addresses "shall be within the address range … otherwise, an error message is issued" (W1157) |
   | 17.2.9:12 | 9f1ea782 | `+-` | "A warning message shall be issued" on a word-count mismatch (W1150) |
   | 17.9.2:1 | 9dfbe609 | `+-` | mean, degree of freedom, k_stage "shall be greater than 0" (W1151) |
   | 12.3.10:4 | 111dd4bb | `+-` | Table 12-1's `warn` cells (W1160) |

   and append four manual rows (same seven columns, `text` is `-` as on every IEEE row):

   ```
   13.2:1000	manual	declar.	-	-	?	-
   13.3:1000	manual	declar.	-	-	?	-
   15.2:1000	manual	declar.	-	-	?	-
   19.10:1000	manual	declar.	-	-	?	-
   ```

   (13.2 and 13.3 are headings whose rules sit in 13.2.1.1:1, 13.3.1.4:1, 13.3.2:2, already
   `-`: E0244, E0243. 15.2 heads the stability-window checks of 15.2.1-15.2.6: W1199, and E1148
   after DG3. 19.10: Syntax 19-10 gives `` `pragma `` a pragma_name: E0147.)
3. In `OBLIGATIONS.tsv` (AMS; `text` is kept there), 15 rulings. A flip edits column 4 of an
   existing row; a new row is appended in id order with hash `manual`, modal `declar.`, kind
   `-`, oracle `?`:

   | code | row | change | text of a new row (quote the LRM, as the file's other `declar.` rows do) |
   |---|---|---|---|
   | E0250 | C.7:1000 | pol `0` → `-` | — (Annex C is normative; the row already says "no digital behavior or events, no casex/casez") |
   | E0982 | 7.6:1001 | `+` → `+-` | — (Table 7-2 lists the supported direction pairs) |
   | W0951 | E.3.3:3 | `+` → `+-` | — ("shall issue an warning message") |
   | E0901 | 6.7:1003 | `+` → `+-` | — ("Every identifier … has a unique hierarchical path name": a path that names nothing is none) |
   | E0826 | 9.4.2:1000 | `+` → `+-` | — (Table 9-21 lists `%%` as two characters) |
   | E0367 | 3.6.5:1001 new | `-` | `` `default_nettype none``: "all nets shall be explicitly declared" (IEEE 1364-2005 19.2, which 10.1 imports) |
   | E0368 | 4.2.1.1:1003 new | `-` | An infinity or a NaN has no nearest integer: 4.2.1.1 defines the conversion by rounding only |
   | E0512 | 4.7:1001 new | `-` | A function call names an analog function defined in the module (4.7.1), a math function (4.3) or an analog operator (4.5) |
   | E0520 | 4.6.4:1001 new | `-` | A noise function contributes to a branch (5.6.1); between ground and ground there is none (1.3.1.1) |
   | E0704 | 5.10.1:1002 new | `-` | posedge/negedge take a digital operand in an analog event control (7.3.4); the analog form is cross (5.10.3.1) |
   | E0827 | 9.4.7:1000 new | `-` | The C flags of IEEE 1364-2005 17.1.1.2 Table 17-3 belong to the real conversions %e %f %g (%r) |
   | E0887, E0808 | 9:1001 new | `-` | A system task or function is one Clause 9 lists, called with the argument list its Syntax 9-n box prints |
   | E0892 | 9.14:1002 new | `-` | $clog2's argument is an integer or a vector (IEEE 1364-2005 17.11.1) |
   | E0907 | 6.3:1002 new | `-` | An override names a parameter of the module it overrides (6.3.3 "The name shall be the name specified in the instantiated module") |

   E0887 and E0808 need DG3's clause move to `9` as well; either order, the line clears when
   both are in.

**Oracle.** The two PDFs through `ledger --show`; `ledger --update` (dry run) must report zero
moved/new/vanished for both standards after the edit.

**Red first.** Before step 2, with the bare seed: `python3 tools/diag_gaps.py check` lists the
29 `nospec` subjects above (that list is the test). Planted fault after: set 19.4:1 back to `?`
→ `check` names E0101 and E0104-E0108.

**Commands.** `python3 tools/diag_gaps.py ledger --update --std AMS` and `--std V2005` (dry
runs, exit 0); the common ones. List: 16 lines out (TSV task DG2).

**Traps.** No IEEE sentence text goes into the submodule (diagcodes Q9). The `report` header
keeps "PROVISIONAL" until no `?` is left: that is A1b's 1,680-row reading, which no gate needs.
DG3 and DG2 both touch the facts for E0887/E0808.

---

### DG3 — `codes.zon` rulings (77 lines) · S · depends on DG1

Clears `nospec` 11 and `cite` 66. Creates `unlisted E1272` (DG5 clears it), `misuse` ×2 (DG7),
`cite` ×2 (DG8). No rendered byte changes: `key`, `kind`, `std`, `clause`, `also` are not
rendered before C6b (codes.zon header; `diff-diag` compares title, `lrm`, explain and rendered
text).

**Root cause, VERIFIED per row** by the replay: a row's clause names a heading with no
prohibition while the sentence sits one level down (or in the other standard), or its kind is
wrong.

**The edit**, one file, `lib/std/vams/Diag/codes.zon`. `specRow` (`code.zig`) fails the build
when `key` disagrees with `kind`/`std`/`clause`, so change them together. Letters are the next
free ones for each clause as of 60db6428; a duplicate key is a compile error naming both rows.

| row | key was | key becomes | other columns | the sentence (ledger id) |
|---|---|---|---|---|
| E0214 | `AMS-5.6a` | `AMS-A-g` | `kind = .syntax`, `clause = "A"` | "expected `<+` or `=`" is a parse error of A.6.10, as E0201/E0207-E0210/E0240 are |
| E0318 | `AMS-4.2.9a` | `AMS-4.2.1b` | `clause = "4.2.1"` | 4.2.1:1 "All other operators are considered illegal when used with real operands." |
| E0322 | `AMS-4.2.9b` | `AMS-4.2.1c` | `clause = "4.2.1"` | same |
| E0408 | `AMS-5.6b` | `AMS-5.6.1a` | `clause = "5.6.1"` | 5.6.1:2 "It shall consist of a signal access function applied to a branch." |
| E0502 | `AMS-4.5.3a` | `AMS-4.5.15b` | `clause = "4.5.15"` | 4.5.15:4 "It is illegal to specify a null argument in the argument list of an analog operator" |
| E0505 | `AMS-4.5.14a` | `AMS-4.5.15c` | `clause = "4.5.15"` | same |
| E0573 | `AMS-4.6.4b` | `AMS-4.6.4.1a` | `clause = "4.6.4.1"` | 4.6.4.1:1000 "name, if given, is a string label" |
| E0103 | `AMS-10a` | `AMS-10.1a` | `clause = "10.1"` | 10.1:1000 "Directives start with accent grave" |
| E0540 | `AMS-4.5.11a` | `AMS-4.5.11.1a` | `clause = "4.5.11.1"`, `also = "AMS-4.5.11.3"` | 4.5.11.1:2 / 4.5.11.3:2 "its conjugate shall also be present" |
| E0815 | `AMS-9.21a` | `AMS-9.21.2a` | `clause = "9.21.2"` | 9.21.2:1001 "at most 3 characters", :1002 selector range |
| E0887 | `AMS-9.5a` | `AMS-9a` | `clause = "9"` | DG2's 9:1001 |
| E0808 | `AMS-G.1a` | `AMS-9b` | `clause = "9"` | DG2's 9:1001 (Annex G is not normative; `$limexp` is no Clause 9 name) |
| E1148 | `V2005-15.1a` | `V2005-15.2b` | `clause = "15.2"` | its six fixtures cite 15.2.1-15.2.5; DG2's 15.2:1000 |
| W1157 | `lint-readmem-stopped` | `V2005-17.2.9c` | `kind = .rule` | 17.2.9:11 "an error message is issued, and the load operation is terminated" (its own explain quotes it) |
| E1272 | `V2005-12.2.2.1a` | `unsup-V2005-12.2.2.1b` | `kind = .unsup` | VD-139 (`specification/Vague_Decisions.md`) rules a longer ordered list legal (W1161, as iverilog); `--emit-rtlil` refusing it is a backend gap. This is diagcodes Q6's ruling. |
| E0515 | `AMS-4.5a` | `unsup-AMS-4.5.14a` | `kind = .unsup`, `clause = "4.5.14"` | 4.5.14:1001 a dynamic expression in a constant slot is sampled at the start of the analysis; the row's own explain says VerA cannot (open question 2) |

`also` (a second clause, `"<STD>-<clause>"`, one per row; none of these rows has one today):

| rows | `also` | why |
|---|---|---|
| E0233 | `V2005-8.1.6` | the same rule in each standard: `.v` fixtures cite IEEE |
| E0290 | `V2005-9.8.3` | |
| E0232 | `V2005-A.1.2` | |
| E0228 | `V2005-A.4.2` | |
| E0133 | `V2005-3.5.1` | |
| E0357 | `V2005-3.8` | |
| E0138 | `V2005-3.6` | |
| E0244 | `V2005-A.1.1` | library source text |
| E0115, E0117, E0118, E0143, E0145 | `V2005-19.3` | `` `define `` in `.v` fixtures |
| E0135 | `V2005-19.11` | |
| E0826 | `V2005-17.1.1.1` | |
| E0827 | `V2005-17.1.1.2` | its explain quotes 17.1.1.2 |
| E0140, E0142, E0144, E0236 | `AMS-10.1` | 10.1 imports the IEEE directive (10.1:1000 is `+-`) |
| E0511 | `AMS-4.7.2` | the declared formals |
| E0707 | `AMS-5.10.3.1` | its explain quotes 5.10.3.1:7 |
| E0514 | `AMS-4.5.15` | its explain quotes 4.5.15:1 |
| E0361 | `AMS-6.4.2` | a paramset's override of a ranged parameter |
| E0904 | `AMS-E.3.1` | SPICE name resolution |

Each `also` must cite a clause with a `-` sentence or `nospec` names the row: the replay shows
none does. Not on the list on purpose: E0128 → `AMS-10.7` (10.7 has no `-` row: the replay
adds `nospec E0128`; its one fixture is DG8's), E0907 → 6.3.3 and E0816 → 9.13.2 (each breaks
more citations than it fixes: +5 and +2).

**Oracle.** `nospec` (the ledger's sentences) and `cite` (the fixtures' hand-written
citations): two independent readings of the clause, neither derived from the row.

**Red first.** `check` before the edit lists the 77 lines as present; after, as `xpass`.
Planted fault: give E0318 the key `AMS-4.2.1a` (taken) → `test-vams` fails to compile naming
both rows; give E0408 `clause = "5.6.2"` with its key unchanged → compile error "disagrees
with its std and clause columns".

**Commands.** `tools/build-slot.sh <wt> test-vams`; `tools/build-slot.sh <wt> diff-diag`
(compared count and list unchanged); the common ones. Expected `check` after DG1+DG3:
`untested 35, unlisted 79, misuse 216, cite 165, nospec 17, ledger 1` (513 lines). List: 77
out, 5 in (`unlisted E1272`; `misuse` `…/ch04_expressions/ddt_abstol_dynamic_rejected.va`,
`…/idt_abstol_dynamic_rejected.va`; `cite`
`…/ch04_expressions/limexp_v1_spelling_rejected.va`,
`…/ch04_expressions/operator_missing_mandatory_argument.va`: take the full paths from `check`).

**Traps.** `lib/diag/codes/*.zig` (the old catalogue) has no such columns: do not touch it.
Before changing W1157's kind, answer one question: does anything read `kind == .lint` to pick
a default level? (`grep -n "\.lint" lib/std/vams/Diag/*.zig src/next/cli/*.zig`.) If a default
level would change, keep `severity = .warning` and add the row to that table so W1157's
rendered output and exit status do not move. `tests/unit/codegen_tests.zig:2700` names E0515
by code only: unaffected. Shared with DG9 and DG10 (`codes.zon`): serialize.

---

### DG4 — 17 rule codes get a fixture (17 `untested` lines) · S · submodule patch · depends on DG1

**Root cause, VERIFIED.** The codes are raised by both pipelines and no fixture directive
names them. Six are already exercised by a fixture that pins the message text, not the code.

**The edit, part 1: one line added to an existing fixture** (each run on both drivers: the
code fires on both).

| fixture (`tests/conformance/tests/…`) | add under its `//!` lines |
|---|---|
| `verilog-a/ch05_analog_behavior/disable_target_must_name_a_block_rejected.va` | `//! reject-only E0402` |
| `verilog-ams/ch05_analog_behavior/analog_initial_digital_access_rejected.va` | `//! reject-only E0431` |
| `verilog-a/ch05_analog_behavior/reject_vera_timepoint_probe.va` | `//! reject-only E0530` |
| `verilog-ams/ch05_analog_behavior/initial_step_in_digital_context_rejected.va` | `//! reject-only E0708` |
| `verilog/17_system_tasks/readmem_address_outside_memory.v` | `//! warn W1156` |
| `verilog/15_timing_checks/hold.v` | `//! warn W1199` |

**Part 2: new fixtures.** Each body below was run as written on `vera` and `vera-next`
(`--lint` for `.va`, `--run` for `.v`): both report the code, and the `.v` ones print the same
stdout. Write the comment header in the suite's style (the clause quoted, the legal neighbour
named); the `//!` lines are the contract.

```verilog
// ==== verilog/19_compiler_directives/pragma_without_name_rejected.v        (E0147)
//! inherited IEEE 1364-2005 19.10
//! reject E0147
//! neighbour pragma_unrecognized_no_effect.v
`pragma
module pragma_without_name_rejected;
endmodule

// ==== verilog/14_specify_blocks/specify_path_source_not_input_rejected.v   (E0245)
//! inherited IEEE 1364-2005 14.2.1
//! reject E0245
module specify_path_source_not_input_rejected(input a, output y);
  wire t;
  assign y = a;
  specify
    (t => y) = 1;
  endspecify
endmodule

// ==== verilog-a/ch03_data_types/ddt_nature_unrelated_to_parent_rejected.va (E0374)
//! lrm 3.6.1.2
//! reject-only E0374
`include "disciplines.vams"
nature Other;
  units = "X";
  access = Xx;
  abstol = 1u;
endnature
nature Volt2 : Voltage;
  ddt_nature = Other;
endnature
module m(p);
  inout p; electrical p;
  analog I(p) <+ V(p);
endmodule

// ==== verilog-a/ch03_data_types/out_of_context_discipline_conflict_rejected.va (E0375)
//! lrm 3.6.2
//! reject-only E0375
`include "disciplines.vams"
discipline other;
  potential Current;
  flow Voltage;
enddiscipline
module child(a);
  inout a;
  electrical a;
  electrical n;
  analog V(a, n) <+ I(a, n);
endmodule
module top(p);
  inout p; electrical p;
  child c(p);
  other c.n;
endmodule

// ==== verilog-ams/ch06_hierarchy/genvar_loop_unknown_initial_rejected.va   (E0486)
//! lrm 6.6.1
//! reject-only E0486
`include "disciplines.vams"
module m(p);
  inout p; electrical p;
  genvar i;
  analog for (i = 1'bx; i < 2; i = i + 1) I(p) <+ V(p);
endmodule

// ==== verilog/17_system_tasks/readmem_fewer_words_than_range_warns.v       (W1150)
//      beside it: two_words.hex = "a\nb\n"; readmem_fewer_words_than_range_warns.expected.txt = "a b\n"
//! inherited IEEE 1364-2005 17.2.9
//! warn W1150
module readmem_fewer_words_than_range_warns;
  reg [3:0] m [0:7];
  initial begin
    $readmemh("two_words.hex", m, 0, 3);
    $display("%h %h", m[0], m[1]);
  end
endmodule

// ==== verilog/17_system_tasks/dist_exponential_mean_not_positive_warns.v   (W1151)
//      .expected.txt = "0 1\n"
//! inherited IEEE 1364-2005 17.9.2
//! warn W1151
module dist_exponential_mean_not_positive_warns;
  integer seed, r;
  initial begin
    seed = 1;
    r = $dist_exponential(seed, 0);
    $display("%0d %0d", r, seed);
  end
endmodule

// ==== verilog/12_hierarchy/port_joins_dissimilar_net_types_warns.v         (W1160)
//      .expected.txt = "ok\n"
//! inherited IEEE 1364-2005 12.3.10
//! warn W1160
module child(p);
  inout p;
  wand p;
endmodule
module port_joins_dissimilar_net_types_warns;
  wor n;
  child c(n);
  initial $display("ok");
endmodule
```

- **E0152** (VERIFIED): copy `verilog/28_protected_envelopes/protected_des_base64.v` to
  `protected_envelope_without_key_rejected.v`, delete its `//@ protect-keys known_keys.json`
  line and its `.expected.txt`, replace the verdict lines with `//! inherited IEEE 1364-2005
  28.2` and `//! reject E0152`. Both drivers: `error[E0152]: no key for a protected envelope`.
- **E0153** (HYPOTHESIS): the same copy as `protected_envelope_wrong_key_rejected.v` with
  `//@ protect-keys wrong_key.json`, where `wrong_key.json` is `known_keys.json` with only the
  DES entry's `key_hex` changed (same owner and name; a different owner is E0152, tried), and
  `//! reject E0153`. Settle: `vera --run --protect-keys wrong_key.json <file>` prints
  `error[E0153]`. If the padding check lets a wrong key through, change `iv_hex` instead; the
  four E0153 sites are `lib/std/vams/Preprocessor/protect.zig` `decrypt` (`:334-:395`).
- **E0250** needs `--sim=verilogA`. `conform` passes it for `tests/verilog-a/` (`vera.conf`
  `run.verilog-a`), VerA's in-process suite does not (`tests/suite/Reject.zig`
  `compileFixture` sets no `.sim`). Fixture (VERIFIED with the flag, both drivers):

  ```verilog
  // ==== verilog-a/annex_c_analog_subset/default_discipline_under_verilog_a_rejected.va
  //! lrm C.7
  //! reject E0250
  `default_discipline electrical
  `include "disciplines.vams"
  module m(p);
    inout p; electrical p;
    analog I(p) <+ V(p);
  endmodule
  ```

  It lands only together with open question 3's harness line; without it the fixture fails
  `suite -- ams` ("expected a diagnostic, but it compiled cleanly") and E0250's line stays.

**Oracle.** Each fixture's `//! lrm` / `//! inherited` clause (DG2 classifies the IEEE ones);
the legal neighbour is the same source with the one construct removed.

**Red first.** Each new fixture is first written with a neighbouring wrong code (`E0401` for
E0402's, …): `tools/build-slot.sh <wt> suite -- ams` / `-- ieee1364` filtered to the file
(`-- <substring of the path>`) must print `FAIL … diagnostic substring not found`. Then the
right code: green. For the `warn` lines: remove the construct (give `$dist_exponential` mean 1)
→ the suite reports the missing warning.

**Commands.** `tools/build-slot.sh <wt> suite -- <path substring>` per fixture, then
`suite -- ams`, `suite -- ieee1364`; `conformance` at the gate (the new files are 9 more
passing tests: 6,818 → 6,827 by name; `tools/vera.xfail` unchanged); the common ones. List: 17
`untested` lines out (16 if E0250 waits).

**Traps.** After DG1, `cite` judges the new `reject` lines: the clauses above are each equal
to or below the row's (`check` says so if one is not; then the fixture cites the row's clause
too). `diff-comp`/`diff-lower` read the suite: nine new fixtures agree on both sides (run
here), so no differential list changes; a list that does change is a real difference to
report, not to list. Do not add `//! warn W1150` to `readmem_address_restart.v` (it mentions
the code and does not raise it).

---

### DG5 — `tests/refused/`: VerA's own refusals, by name (72 lines) · M · depends on DG1, DG3

Clears `untested` 9 (E1224 E1234 E1238 E1240 E1244-E1247, and E1272 once DG3 re-kinds it) and
`unlisted` 63 (every `--emit-rtlil` `unsup` row).

**Root cause, VERIFIED.** `--emit-rtlil` refuses by 77 codes (E1200-E1278 less E1276, E1277)
and no fixture anywhere names one: `tests/rtlil/` holds three accepted designs, the old
emitter's rules are checked only by `src/Sema/digital/sites_test.zig` (8 kinds). A refusal of
legal Verilog cannot live in the shared suite (`misuse`), so it lives in VerA's tree.

**The edit.**

1. `tests/refused/emit-rtlil/*.v`: the 77 files of Appendix A, byte for byte. Each was run on
   both drivers; the old one reports the named code first on all 77.
2. `tests/refused/emit-zig/pass_switch_device.v` (E1103, VERIFIED on both; also clears nothing
   here: DG6 counts it) and `tests/refused/run/systemverilog_source.sv` (E1104, VERIFIED on
   both, exit 2): texts in DG6.
3. `tools/refused.py` (new, about 50 lines), the runner. The directory name is the flag.

   ```python
   #!/usr/bin/env python3
   """tests/refused/<mode>/*: each file names, on a `//! reject CODE` line, the diagnostic
   `vera --<mode>` must refuse it with. In: the vera executable and the directory. Out: one
   BAD line per file that is accepted, refused with another first code, or dies; exit 1 on any.
   Oracle: the clause each file cites; VerA refusing it is a recorded gap (an `unsup` row),
   or a rule only this backend checks.   refused.py <vera> <dir> | refused.py selftest"""
   import re, subprocess, sys
   from pathlib import Path

   KNOWN = {}   # "emit-rtlil/x.v": "why the product driver misses it"; a known row that passes fails the run
   CODE = re.compile(r"(?:error|warning)\[([EW][0-9]{4})\]")
   WANT = re.compile(r"^//! reject ([EW][0-9]{4})$", re.M)

   def verdict(want, returncode, stderr):
       """None when the run refused with `want` first, else the reason."""
       if returncode not in (1, 2):
           return f"exit {returncode}, a refusal exits 1 (2 on the command line)"
       got = CODE.search(stderr)
       if got is None or got.group(1) != want:
           return f"first code {got.group(1) if got else 'none'}, want {want}"
       return None

   def main(vera, root):
       bad = 0
       files = sorted(p for p in Path(root).glob("*/*") if p.suffix in (".v", ".sv", ".va", ".vams"))
       assert files, f"no fixture under {root}"
       for p in files:
           name = f"{p.parent.name}/{p.name}"
           want = WANT.search(p.read_text())
           assert want, f"{name}: no `//! reject CODE` line"
           r = subprocess.run([vera, f"--{p.parent.name}", str(p)], capture_output=True, text=True, timeout=120)
           why = verdict(want.group(1), r.returncode, r.stderr)
           if (why is None) == (name in KNOWN):
               print(f"BAD {name}: {why or 'passes, drop its KNOWN row'}")
               bad += 1
       for name in KNOWN.keys() - {f"{p.parent.name}/{p.name}" for p in files}:
           print(f"BAD {name}: a KNOWN row names no file"); bad += 1
       return 1 if bad else 0

   def selftest():
       assert verdict("E1206", 1, "error[E1206]: a task") is None
       assert verdict("E1206", 1, "error[E1224]: x\nerror[E1206]: y") is not None   # another code first
       assert verdict("E1206", 0, "") is not None                                    # accepted
       assert verdict("E1206", 126, "error: not built") is not None                  # no code
       assert verdict("E1104", 2, "error[E1104]: a SystemVerilog source") is None
       return 0

   if __name__ == "__main__":
       sys.exit(selftest() if sys.argv[1:] == ["selftest"] else main(*sys.argv[1:]))
   ```

4. `build/runs.zig`, beside `diag_gaps_check` (same shape: `b.addSystemCommand(&.{"python3"})`,
   `addFileArg(b.path("tools/refused.py"))`, then `addArtifactArg(exe)` and
   `addDirectoryArg(b.path("tests/refused"))`, `PYTHONUTF8=1`, `expectExitCode(0)`,
   `has_side_effects = true` (it reads a directory), `test_step.dependOn`), and a second
   command for `selftest`. `TESTING.md`: one row in the merge tier ("`tests/refused`: VerA's
   own refusals by code; oracle: the cited clause; `tools/refused.py`").
5. `AGENTS.md` Layout, `tests/` bullet: add `refused/` ("the inputs each `--emit-*`/`--run`
   mode must refuse, by code"), and `tools/` bullet: `refused.py`.

**Oracle.** Per file, the clause on its `//! inherited` / `//! lrm` line (what makes the
source legal, or the rule it breaks); the runner compares the first reported code by name.

**Red first.** `python3 tools/refused.py selftest` is written first (it fails while `verdict`
is a stub returning `None`). Then one file with its code changed to a neighbour (`E1206` →
`E1207` in `task.v`) → `BAD emit-rtlil/task.v: first code E1206, want E1207`. Then green.

**Commands.** `python3 tools/refused.py zig-out/bin/vera tests/refused` (after
`tools/build-slot.sh <wt> install`, or let `test` run it); the common ones;
`tools/build-slot.sh <wt> test`. List: 72 lines out.

**Traps.**
- The step runs the product `vera`, which is the old driver until C2. On the new driver 13 of
  the 77 differ today (Appendix A's table): E1200, E1214, E1243, E1275 are **accepted** (wrong
  text, no crash); E1232, E1235, E1242, E1278 exit 126 with an uncoded "not built in
  vera-next yet"; E1203, E1234, E1238, E1271, E1274 report E1100. None is in `rtlil.xfail`,
  because `diff-rtlil` has never seen such a source. At C2 each is either fixed (plan-digital)
  or a `KNOWN` row with that reason; an empty `KNOWN` is the goal. Tell the lead when this
  lands so `diff-rtlil` gets the directory as input too.
- `wreal_port.v` (E1214) uses the non-ANSI form because the old driver accepts the ANSI one
  (`module m(input wreal a)`) and the new driver refuses only the ANSI one: a bug on each side.
- A `.va` under `tests/refused/` needs `-I tests/conformance/tests/include`; no file needs it
  today. Add the flag to the runner with the first such file (DG7 moves some in).
- `build/external.zig` globs `tests/rtlil/*.v` for Yosys: `tests/refused/` is outside it.

---

### DG6 — 8 `unsup` codes outside rtlil (8 `unlisted` lines) · S · depends on DG1, DG5

| code | evidence | status |
|---|---|---|
| E1103 | `tests/refused/emit-zig/pass_switch_device.v`: `//! inherited IEEE 1364-2005 7.6`, `//! reject E1103`, body `module t(inout a, inout b);` / `  tran sw(a, b);` / `endmodule` | VERIFIED both: "design cannot be a contract device: module `t`: a §7.6 pass switch" |
| E1104 | `tests/refused/run/systemverilog_source.sv`: `//! reject E1104`, body `module t;` / `  initial $display("x");` / `endmodule` | VERIFIED both (exit 2) |
| W0252 | add `//! warn W0252` to `tests/conformance/tests/verilog-ams/annex_a_syntax/gate_instantiation_truth_table.va` | VERIFIED old (11 warnings); the new driver prints none there: a `comp.xfail` difference that already exists, now also pinned by code |
| E0437 | re-kind is wrong, keep `unsup`: a positive fixture `verilog-ams/ch07_mixed_signal/digital_string_read_in_analog.va` (`//! lrm 7.3.2`, no `reject`), body below, plus one line in each of `tests/suite.xfail` (`tests/verilog-ams/ch07_mixed_signal/digital_string_read_in_analog.va # E0437: Table 7-1 converts no string`) and `tools/vera.xfail` (`verilog-ams/ch07_mixed_signal/digital_string_read_in_analog.va # E0437 …`) | VERIFIED both refuse with E0437 |
| E0706 | re-kind to `rule` (`AMS-5.10` next free letter; `grep -c '"AMS-5.10[a-z]"' codes.zon`), then `verilog-a/ch05_analog_behavior/event_on_a_system_function_rejected.va`: `//! lrm 5.10`, `//! reject-only E0706`, body below | VERIFIED both. Question to answer first: does any **legal** §5.10 event expression reach `eventExpr`'s two E0706 arms (`src/Sema/control.zig` `eventExpr`: a ref that is no instruction; a `call_sys` whose name is no `SysFn.Tag`)? If one does, keep `unsup` and make that source the xfailed positive instead |
| E0823 | positive fixture `verilog-a/ch09_system_tasks/simprobe_name_from_string_variable.va` (`//! lrm 9.16`), xfail lines naming E0823 as for E0437 | new driver VERIFIED (E0823); the old one says E0817 on this body: land it after C2, or find the old trigger in `src/analog/hier_name.zig:551` |
| W1051 | `absdelay` history thinning is printed by the built device at run time, not by the compiler. `<stem>.expected.stderr.txt` beside `verilog-a/ch04_expressions/absdelay_history_past_capacity.va` containing `warning[W1051]` if the run prints it; the script then reads codes from `*.expected.stderr.txt` too (5 lines in `scan_fixtures`: a `[EW]dddd` in that file is a `uses` entry of the fixture beside it, never a `demands` one) | HYPOTHESIS: `vera --run` of that fixture prints `warning[W1051]` on stderr (needs a build; the suite run settles it) |
| W1105 | same mechanism on an SDF fixture under `verilog/16_sdf/` whose annotation holds a construct `lib/std/sim/sdf.zig:45` skips | HYPOTHESIS: `grep -rl W1105 tests/conformance/tests/verilog/16_sdf` is empty today; pick the fixture whose run prints it (`suite -- 16_sdf` output) |

```verilog
// digital_string_read_in_analog.va (E0437)                 // event_on_a_system_function_rejected.va (E0706)
`include "disciplines.vams"                                 `include "disciplines.vams"
module m(p);                                                module m(p);
  inout p; electrical p;                                      inout p; electrical p;
  string s;                                                   real x;
  real x;                                                     analog begin
  initial #1 s = "a";                                           @($abstime) x = 1.0;
  analog begin                                                  I(p) <+ x * V(p);
    x = (s == "a") ? 1.0 : 0.0;                               end
    I(p) <+ x * V(p);                                       endmodule
  end
endmodule
// simprobe_name_from_string_variable.va (E0823): as the left one with `string s; analog begin s = "x"; I(p) <+ $simprobe(s, "y") * V(p); end`
```

**Oracle.** The clause on each fixture; for the xfailed positives the oracle is the LRM saying
the source is legal, and the xfail line is the named known failure (an unexpected pass fails
both `suite` and `conformance`).

**Red first.** With DG1's fix f in, a `tests/suite.xfail` line whose path does not exist must
leave the code `unlisted` (selftest f's negative half); an xfailed positive is first run
without its xfail line → `suite` FAILs it by name.

**Commands.** `tools/build-slot.sh <wt> suite -- <path substring>`; `conformance` (two new
XFAIL names); `python3 tools/refused.py …`; the common ones. List: 8 lines out (the two
run-time warnings last).

**Traps.** `tools/vera.xfail` names are relative to `tests/conformance/tests/`,
`tests/suite.xfail` names to `tests/conformance/` (`Walk.zig` `listedXfail`). A `//! warn` in
a shared fixture is not `misuse` only after DG1's fix c.

---

### DG7 — 28 shared fixtures demand that every tool refuse legal source (28 `misuse` lines, +2 from DG3) · M · submodule patch · depends on DG5

**Root cause, VERIFIED.** A file under the tool-neutral `tests/conformance/tests/` carries
`//! reject* <code>` where the code's kind is `unsup` or `limit`: `conform` then fails any
tool that accepts the source. Three actions, by what the LRM says about the source:

- **M (move):** the source is legal or implementation-defined, and refusing it is VerA's own
  choice or limit → `git mv` it to VerA's `tests/refused/lint/` (mode `--lint`; `.va` needs the
  include flag, DG5 trap) keeping its `//!` lines. `conformance` loses that test name
  (6,818 → fewer, by name): the count in `TESTING.md`/`research/g0.md` moves with it.
- **P (positive + xfail):** the source is legal and VerA should run it → delete the `reject`
  line, add the xfail line to `tests/suite.xfail` and `tools/vera.xfail` naming the code.
- **K (kind):** the LRM does forbid it → the code becomes `rule` in `codes.zon` (key by DG3's
  rules), the fixture stays.

| code (kind today) | n | fixtures | ruling | action |
|---|---:|---|---|---|
| E0928, E0952, E0953 (`unsup`, E.1.2/E.2) | 10 | `spice/reject_spice_*.va` (8), `spice/spice_unsupported_model_type_rejected.va`, `spice/reject_spice_fet_card_model_has_no_behaviour.va` | E.1.2 makes the primitive set implementation-defined: no tool is obliged either way | M |
| E0528 (`unsup`, 5.10.3.3) | 5 | `verilog-a/ch05_analog_behavior/timer_changed_effectful_*_rejected.va` | the row's own explain: "an implementation limit, not illegal AMS" | P (drop `_rejected` from the names) |
| E0893 (`unsup`, 9.14) | 3 | `verilog-a/ch09_system_tasks/reject_clog2_wide_*.va` | `$clog2` of a wide vector is legal (IEEE 17.11.1 "arbitrary sized vector") | P |
| E0205 (`unsup`, A.1.4) | 3 | `ch06_hierarchy/paramset_misspelled_item_rejected.va`, `ch06_hierarchy/recover_to_paramset_after_error.va`, `verilog/08_udp/definition_inside_module_rejected.v` | all three sources are illegal (a misspelled item; IEEE 8.1 a UDP "shall not appear between the keywords module and endmodule"); the code also refuses legal items, so its kind cannot be right for both | **not this card**: DG10's E0205 split (the 3 lines are DG10's in the TSV) |
| E0146 (`unsup`, IEEE 28) | 2 | `verilog/28_protected_envelopes/protect_{decryption,encryption}_envelope_rejected.v` | VERIFIED by running both on both drivers: the first is refused for `data_method="x-caesar"` ("VerA decrypts \"des-cbc\" only": a cipher choice, not a rule), the second for `begin` (28.2:2 obliges only tools "that perform envelope encryption") | M, both, to `tests/refused/run/` |
| E0235 (`unsup`, 6.6.2) | 1 | `ch05_analog_behavior/event_trigger_global_event_rejected.va` | 5.10.2:1002 "The user model cannot generate these events" is a prohibition | K: `rule`, `AMS-5.10.2a` (std ams, clause 5.10.2) |
| E0828 (`limit`), E1011 (`limit`), E1014 (`limit`) | 3 | `ch09_system_tasks/format_field_past_its_limit_rejected.va`, `…/sformat_runtime_width_past_its_row_rejected.va`, `…/reserved_system_function_name_rejected.va` | an engine capacity is no LRM rule | M |
| E0929 (`unsup`, 7.8.4) | 1 | `verilog-ams/ch07_mixed_signal/prim_connect_vector_terminal_rejected.va` | its own header: 7.8.4 selects a connect module per mixed port and VerA "does not insert a connect module on a bit of a vector": legal source | P (rename `…_unsupported.va`) |
| E0829 (`unsup`, 9.2) | 1 | `verilog-ams/digital/vams_digital_temperature_refused.v` | Table 9-12: `$temperature` "Supported in digital context: Yes" | P |
| E1147 (`unsup`, IEEE 15.5) | 1 | `verilog/15_timing_checks/notifier_net_rejected.v` | IEEE 15.5 "The notifier is a reg"; A.7.5.2 `notifier ::= variable_identifier`: the source is illegal | K: `kind = .rule`, key `V2005-15.5a` (no `V2005-15.5` letter is taken), and one more manual row in DG2's file: `15.5:1000	manual	declar.	-	-	?	-` (the seed has no 15.5 row) |
| E1102 (`unsup`, IEEE 17.2.10) | 1 | `verilog/17_system_tasks/sdf_annotate_rejected.v` | its own header: "The clause names no behaviour for a file that is not there": stopping is VerA's choice | M, to `tests/refused/run/` |
| E0515 (after DG3: `unsup`) | 2 | `ch04_expressions/{ddt,idt}_abstol_dynamic_rejected.va` | 4.5.14: a dynamic expression in a constant slot is sampled | P |

**Oracle.** The LRM sentence named in the ruling; `conform` treats a positive fixture the same
for every tool, which is the point of the gate.

**Red first.** For a P flip: with the `reject` line gone and no xfail line, `suite` FAILs the
file by name; with the line, XFAIL. For an M move: the file under `tests/refused/lint/` with
its code changed → `BAD`.

**Commands.** `suite -- <substring>`, `conformance` (XFAIL names added, moved names gone:
compare the name lists, `tools/conformance.py`), `tools/refused.py`, the common ones. List: 30
lines out in this card (28 of today's + the 2 DG3 creates).

**Traps.** `diff-comp`/`diff-lower` list these paths: a moved or renamed fixture leaves a
stale `comp.xfail`/`lower.xfail` line, which fails as an XPASS: delete those lines in the same
VerA commit (grep the old path in `tests/differential/*.xfail`). `external/expectations.tsv`
is not involved. E0528, E0893, E0828, E1014 are raised only by the old pipeline today: their
moved fixtures run on the product driver, so they hold until C2 and then need the port
(lowering planners) or a `KNOWN` row.

---

### DG8 — 71 fixtures cite beside their rule's clause (71 `cite` lines, +2 from DG3) · M · submodule patch · depends on DG1, DG3

**Root cause, VERIFIED** (the replay after DG1 and DG3; table below generated from it). The
fixture rejects a `rule` row and none of its `//! lrm` / `//! inherited` clauses is equal to,
above or below the row's `clause` or `also`. 57 codes, one or two fixtures each: too thin for
a split (those are DG10's), so the fix is a citation.

**The edit, per row of the table.** One question, answered from the ledger:
`python3 tools/diag_gaps.py ledger --std AMS --show <row clause>` (or `--std V2005`) prints
the clause's sentences. Does the fixture's source break one of its `-` sentences?

- **yes** (the expected answer: the row's clause is where the rule is written, and the fixture
  cites the clause of the construct it uses): add the last column's line under the fixture's
  other `//!` citations. A fixture may cite several clauses; nothing is removed.
- **no, the row's clause is wrong for every fixture of that code** (candidates, where both of
  a code's fixtures agree on another clause: E0403 and E0404 → 5.11; E0321 → 4.3; E0362 →
  2.8.1; E0243 → IEEE 13.4): do not edit the fixtures. Report the code to the lead with the
  sentence; the correction is a DG3-style row (`clause` or `also`) in `codes.zon`.
- **no, and only this fixture disagrees:** the code is two rules; report it for DG10's queue
  and leave the line.

Four E0819 fixtures cite nothing at all: each gets `//! lrm 9.4.3` only after the same
question (E0819 is on diagcodes' D5 split list; if the fixture's rule is not 9.4.3:1 it joins
DG10).

**Oracle.** The ledger sentence, read by a person, against the fixture's source: the two
independent readings `cite` compares. Adding the row's clause without reading it recomputes
the answer the way the catalogue does, and is not this card.

**Red first.** `python3 tools/diag_gaps.py check` before: the 73 paths are listed lines.
After each batch of edits: they print as `FAIL xpass`. Planted fault: add a wrong clause
(`//! lrm 9.9`) to one fixture → its line stays (no xpass).

**Commands.** `tools/build-slot.sh <wt> suite -- <path substring>` for three edited fixtures
(a `//!` citation is read by nobody: verdicts must not move), the common ones. List: up to 73
lines out; every line left is named in the report with its outcome above.

**Traps.** A file may hold several rejected codes (the table's second column lists the ones
that fail); a line clears only when all of them are cited. `//! lrm` takes one clause per
line; `//! inherited IEEE 1364-2005` takes several on one line (after DG1). Shared with DG4
and DG7 only through the submodule branch: disjoint files, except the two DG3 creates
(`limexp_v1_spelling_rejected.va` → `//! lrm 9`; `operator_missing_mandatory_argument.va` →
`//! lrm 4.5.15`), which are this card's.

| fixture (under `tests/conformance/tests/`) | code: its clause | the fixture cites | line to add if the sentence fits |
|---|---|---|---|
| `verilog-a/ch10_directives/line_directive_requires_every_operand.va` | E0128: IEEE 19.7 | 10.7 | `//! inherited IEEE 1364-2005 19.7` |
| `verilog/19_compiler_directives/ignored_group_lexical_rejected.v` | E0138: 2.7 | IEEE 19.4 | `//! lrm 2.7` |
| `verilog/A_formal_syntax/b_A_8_8_string_across_newline_rejected.v` | E0138: 2.7 | IEEE A.8.8 | `//! lrm 2.7` |
| `verilog-a/ch06_hierarchy/port_direction_not_a_port_rejected.va` | E0206: 6.5.1 | 6.2, 6.5.2 | `//! lrm 6.5.1` |
| `verilog-a/ch03_data_types/nature_parent_access_must_be_potential_or_flow_rejected.va` | E0211: 3.6.2.1 | 3.6.2.6, A.1.6 | `//! lrm 3.6.2.1` |
| `verilog/12_hierarchy/port_declared_twice_rejected.v` | E0218: 6.2 | IEEE 12.3.3 | `//! lrm 6.2` |
| `verilog-a/ch06_hierarchy/generate_undeclared_index_rejected.va` | E0238: A.4.2 | 6.6.1 | `//! lrm A.4.2` |
| `verilog/13_configuration/every_config_referenced_rejected.v` | E0243: IEEE 13.3 | IEEE 13.4.4 | `//! inherited IEEE 1364-2005 13.3` |
| `verilog/13_configuration/two_unreferenced_configs_rejected.v` | E0243: IEEE 13.3 | IEEE 13.4.4 | `//! inherited IEEE 1364-2005 13.3` |
| `verilog/13_configuration/undeclared_library_rejected.v` | E0244: IEEE 13.2 | IEEE 13.7.1 | `//! inherited IEEE 1364-2005 13.2` |
| `verilog-a/ch05_analog_behavior/delay_control_in_analog_rejected.va` | E0254: A.6.5 | 5.2 | `//! lrm A.6.5` |
| `verilog-a/ch05_analog_behavior/wait_statement_in_analog_rejected.va` | E0255: A.6.5 | 5.2 | `//! lrm A.6.5` |
| `verilog-a/annex_g_change_history/obsolete_forever.va` | E0256: A.6.8 | 5.9, G.2.1 | `//! lrm A.6.8` |
| `verilog-a/ch04_expressions/noise_table_part_select_out_of_range_rejected.va` | E0310: 3.2 | 4.6.4.3 | `//! lrm 3.2` |
| `verilog-a/ch05_analog_behavior/array_parameter_assigned_outside_default_rejected.va` | E0312: 3.4 | 5.7 | `//! lrm 3.4` |
| `verilog-a/ch03_data_types/genvar_assigned_outside_loop.va` | E0313: 6.8 | 3.5, 6.6.1 | `//! lrm 6.8` |
| `verilog-a/ch03_data_types/bare_net_name_not_a_value.va` | E0315: 4.4 | 3.13.3 | `//! lrm 4.4` |
| `verilog-a/ch04_expressions/replication_lhs_rejected.va` | E0317: 5.7 | 4.2.13 | `//! lrm 5.7` |
| `verilog-a/ch04_expressions/ln_string_operand_rejected.va` | E0321: 3.3 | 4.3.1 | `//! lrm 3.3` |
| `verilog-a/ch04_expressions/sin_string_operand_rejected.va` | E0321: 3.3 | 4.3.2 | `//! lrm 3.3` |
| `verilog-a/ch03_data_types/string_variable_bitwise_rejected.va` | E0322: 4.2.1 | 3.3 | `//! lrm 4.2.1` |
| `verilog-a/ch04_expressions/select_on_probe_call_rejected.va` | E0330: 3.2 | A.8.4 | `//! lrm 3.2` |
| `verilog-a/ch03_data_types/discipline_nonconstant_user_attribute_rejected.va` | E0340: 3.6.1.2 | 3.6.1.3, 3.6.2.7 | `//! lrm 3.6.1.2` |
| `verilog-a/ch06_hierarchy/port_select_of_a_scalar_net_rejected.va` | E0351: 5.5.2 | 6.5.1, 6.5.5 | `//! lrm 5.5.2` |
| `verilog-a/ch05_analog_behavior/return_string_from_integer_function_rejected.va` | E0354: 3.3 | 5.11 | `//! lrm 3.3` |
| `verilog-a/ch05_analog_behavior/reject_5_5_1_unnamed_branch_mixed_disciplines.va` | E0355: 3.11.1 | 5.5.1 | `//! lrm 3.11.1` |
| `verilog-a/ch06_hierarchy/reject_6_5_7_incompatible_analog_port_discipline.va` | E0355: 3.11.1 | 6.5.7 | `//! lrm 3.11.1` |
| `verilog-a/ch01_intro/sf_flow_on_inout.va` | E0360: 1.3.4.1 | 1.3.4.2 | `//! lrm 1.3.4.1` |
| `verilog-a/ch02_lexical/duplicate_identifier_rejected.va` | E0362: 6.8 | 2.8 | `//! lrm 6.8` |
| `verilog-a/ch02_lexical/escaped_and_plain_same_name_rejected.va` | E0362: 6.8 | 2.8.1 | `//! lrm 6.8` |
| `verilog-ams/annex_a_syntax/reg_undeclared_discipline_rejected.va` | E0371: 3.6.3 | 3.6.2, A.2.1.3 | `//! lrm 3.6.3` |
| `verilog-a/annex_a_syntax/jump_statements.va` | E0403: 4.7.1 | 5.11, 5.9.3, A.6.4, A.6.5 | `//! lrm 4.7.1` |
| `verilog-a/ch05_analog_behavior/return_outside_analog_function_rejected.va` | E0403: 4.7.1 | 5.11 | `//! lrm 4.7.1` |
| `verilog-a/ch05_analog_behavior/jump_in_function_outside_loop_invalid.va` | E0404: 5.9 | 4.7.1, 5.11 | `//! lrm 5.9` |
| `verilog-a/ch05_analog_behavior/jump_outside_loop_invalid.va` | E0404: 5.9 | 5.11 | `//! lrm 5.9` |
| `verilog-a/ch04_expressions/function_contribution_ban.va` | E0405: 5.2.1 | 4.7.1 | `//! lrm 5.2.1` |
| `verilog-ams/ch07_mixed_signal/contribution_under_a_digital_event_rejected.va` | E0406: 5.10 | 7.3.4, 7.3.6.2 | `//! lrm 5.10` |
| `verilog-a/ch05_analog_behavior/hierarchical_contribution_to_indirect_branch_rejected.va` | E0409: 5.6.7.2 | 5.6.8.2 | `//! lrm 5.6.7.2` |
| `verilog-a/ch05_analog_behavior/indirect_contribution_in_function_rejected.va` | E0410: 5.2.1 | 4.7.1, 5.6.7 | `//! lrm 5.2.1` |
| `verilog-a/ch05_analog_behavior/hierarchical_direct_contribution_to_indirect_branch_rejected.va` | E0415: 5.6.7.2 | 5.6.8.2 | `//! lrm 5.6.7.2` |
| `verilog-a/ch05_analog_behavior/genvar_loop_condition_reads_a_probe_rejected.va` | E0418: 6.6.1 | 5.9.3 | `//! lrm 6.6.1` |
| `verilog-a/ch03_data_types/genvar_nonstatic_loop_control.va` | E0419: 6.6.1 | 3.5 | `//! lrm 6.6.1` |
| `verilog-ams/ch05_analog_behavior/analog_initial_access_rejected.va` | E0421: 4.7.1 | 5.2.1 | `//! lrm 4.7.1` |
| `verilog-a/ch04_expressions/function_filter_ban.va` | E0422: 4.5.15 | 4.7.1 | `//! lrm 4.5.15` |
| `verilog-ams/ch05_analog_behavior/analog_initial_operator_rejected.va` | E0422: 4.5.15 | 5.2.1 | `//! lrm 4.5.15` |
| `verilog-a/ch01_intro/sf_flow_contribution_to_input.va` | E0425: 1.3.4.1 | 1.3.4.2 | `//! lrm 1.3.4.1` |
| `verilog-ams/ch01_intro/reject_1_2_contribution_from_always_block.va` | E0435: 7.3 | 1.2 | `//! lrm 7.3` |
| `verilog-a/ch04_expressions/absdelay_missing_td_rejected.va` | E0505: 4.5.15 | 4.5.7, A.8.2 | `//! lrm 4.5.15` |
| `verilog-a/ch04_expressions/transition_six_arguments_rejected.va` | E0506: 4.3 | 4.5.8, A.8.2 | `//! lrm 4.3` |
| `verilog-a/ch04_expressions/port_access_not_a_port_rejected.va` | E0508: 5.4.3 | 4.4, A.8.9 | `//! lrm 5.4.3` |
| `verilog-a/annex_g_change_history/delay_v1_spelling_rejected.va` | E0512: 4.7 | 4.5.7, G.1 | `//! lrm 4.7` |
| `verilog-a/ch05_analog_behavior/loop_filter_invalid.va` | E0514: 5.8.1 | 5.9 | `//! lrm 5.8.1` |
| `verilog-a/ch05_analog_behavior/reject_5_9_2_analog_operator_in_integer_for.va` | E0514: 5.8.1 | 5.9.2 | `//! lrm 5.8.1` |
| `verilog-a/ch04_expressions/reject_4_6_4_4_noise_table_log_duplicate_frequency.va` | E0519: 4.6.4.3 | 4.6.4.4 | `//! lrm 4.6.4.3` |
| `verilog-a/ch04_expressions/zi_negative_transition_time_rejected.va` | E0540: 4.5.11.1 | 4.5.12 | `//! lrm 4.5.11.1` |
| `verilog-a/ch04_expressions/function_event_ban.va` | E0702: 5.2.1 | 4.7.1 | `//! lrm 5.2.1` |
| `verilog-ams/annex_c_analog_subset/digital_event_control_rejected.va` | E0704: 5.10.1 | 5.10.5, C.7 | `//! lrm 5.10.1` |
| `verilog-a/ch05_analog_behavior/loop_event_control_invalid.va` | E0707: 5.8 | 5.9 | `//! lrm 5.8` |
| `verilog-a/ch09_system_tasks/swrite_s_without_argument_rejected.va` | E0810: 9.4.3 | 9.4.5 | `//! lrm 9.4.3` |
| `verilog-a/ch09_system_tasks/numeric_string_arithmetic_width_rejected.va` | E0819: 9.4.3 | nothing | `//! lrm 9.4.3` |
| `verilog-a/ch09_system_tasks/numeric_string_mixed_width_rejected.va` | E0819: 9.4.3 | nothing | `//! lrm 9.4.3` |
| `verilog-a/ch09_system_tasks/numeric_string_negation_width_rejected.va` | E0819: 9.4.3 | 9.4.5 | `//! lrm 9.4.3` |
| `verilog-a/ch09_system_tasks/numeric_string_real_rejected.va` | E0819: 9.4.3 | nothing | `//! lrm 9.4.3` |
| `verilog-a/ch09_system_tasks/numeric_string_width_rejected.va` | E0819: 9.4.3 | nothing | `//! lrm 9.4.3` |
| `verilog-a/ch09_system_tasks/fscanf_real_descriptor_rejected.va` | E0888: 9.5.2 | 9.5.4, 9.5.4.2 | `//! lrm 9.5.2` |
| `verilog-a/annex_a_syntax/pattern_empty_element_rejected.va` | E0894: A.8.2 | 3.4.4, A.8.1 | `//! lrm A.8.2` |
| `verilog-a/ch03_data_types/conflicting_disciplines_in_context_rejected.va` | E0902: 7.4.4 | 3.10, F.2.1, F.2.2 | `//! lrm 7.4.4` |
| `verilog-a/ch06_hierarchy/paramset_outer_defparam_local_rejected.va` | E0911: 6.4.2 | 3.4.5 | `//! lrm 6.4.2` |
| `verilog-ams/annex_f_resolution/unknown_discipline_mixed_port.va` | E0922: 7.8.4 | F.2.1, F.2.2 | `//! lrm 7.8.4` |
| `verilog-ams/ch07_mixed_signal/compatible_disciplines_without_resolveto_rejected.va` | E0922: 7.8.4 | 7.2.4, 7.4.1, F.2.1 | `//! lrm 7.8.4` |
| `verilog-ams/ch03_data_types/mixed_port_without_connect_statement_rejected.va` | E0927: 7.8.4 | 3.11 | `//! lrm 7.8.4` |

---

### DG9 — codes only the old pipeline raises, with no fixture (17 lines; 8 more codes at C4) · L as a whole, S per row · before C4

Clears `untested` 10 and `unlisted` 7. Also decides the 8 codes that hold no line today and
would each become a `dead` line in C4's commit.

**Root cause, VERIFIED** (raise sites by side from the script's own scan; behaviour by running
both drivers). A code raised nowhere under the surviving tree and named by no fixture has no
oracle asking for it: `diff-lower` and `conformance` never see it. Each row below is one of
three things, and the card decides which.

**Two rules that bind every row.**

- A **port** lands as one PR: the new raise site, the fixture, and the deleted list line. The
  fixture alone would clear the line (the old driver passes it) and open a new `lower.xfail`
  or `comp.xfail` line (old refuses, new accepts): never land it alone.
- A **retirement cannot land before C4.** The old raise site still spells the code (`dead`
  fails a retired row that has a raise site) and `diff-diag` compares the two catalogues'
  titles. So "retire" means: in **C4's commit** the row becomes
  `.key = "<name>", .tag = "<name>", .kind = .retired, .title = "(retired)", .lrm = "",
  .explain = <one paragraph: what it was, why nothing reaches it, what is reported instead>`
  with `std`, `clause`, `also`, `severity` removed (model: row `E0114`), and its
  `tools/diag_gaps.xfail` line is deleted in the same commit. Hand the retire list to the C4
  implementer; nothing is edited for these rows before then.

**Part A — port, today** (fixture text VERIFIED on the old driver unless marked):

| code | old site (the oracle) | new driver today | the new raise site | fixture and its oracle clause |
|---|---|---|---|---|
| E0433 | `src/analog/initial_state.zig` `collectInitialStmt` | **already raises it** (`src/Sema/discrete.zig` `initialBody`: a `plain` store whose value `decl.foldRef` cannot fold) | none needed | `verilog-ams/ch07_mixed_signal/initial_value_does_not_fold_rejected.va`: `//! lrm 7.2.2`, `//! lrm 7.3.2`, `//! reject-only E0433`; body F1. VERIFIED on both drivers. Oracle: IEEE 5.1.5 an integer division by zero is x; AMS 7.3.2 an x read by the analog block is an error |
| E0824 | `src/analog/status.zig` `badFinishNumber`: the folded first argument of `$fatal` is 0, 1 or 2, or it is the format string | accepts `$fatal(3, "x")` | `src/Sema/control.zig` `task`, the `$fatal` arm: fold `args[0]` with `decl.foldRef`; an int outside 0..2 or a real other than 0, 1, 2 → `s.fail(.E0824, b.unit.file, <arg ref>, "`$fatal`'s finish_number shall be 0, 1 or 2", .{})` | `verilog-a/ch09_system_tasks/fatal_finish_number_out_of_range_rejected.va`: `//! lrm 9.7.3`, `//! reject-only E0824`; body F2. Oracle: 9.7.3:2 with IEEE 17.4.1 (`$finish`'s argument is 0, 1 or 2) |
| E0231 | `lib/frontend/parser/hier.zig` `parseHierIdent` (index of a path segment that `constIndex` cannot fold) | accepts `defparam u[v].r = 2.0;` silently (`lib/std/vams/Ast/test.zig:70` records that the check moved out of the parser and has no home yet) | `src/Sema/defparam.zig` `collect` (it builds each defparam's target path from `prefix` and the segments): a segment index that `decl.foldRef` cannot fold → `s.fail(.E0231, file, i.toRef(), "", .{})` | `verilog-a/ch06_hierarchy/defparam_instance_index_not_constant_rejected.va`: `//! lrm A.9.3`, `//! reject-only E0231`; body F3. Oracle: A.9.3 `hierarchical_identifier ::= … identifier [ [ constant_expression ] ]` |
| E0217 | `lib/frontend/parser/concat.zig` `foldBitConcat` (the integer concatenation's total width past 32) | accepts | the function that ports E0216 (raised by the same `foldBitConcat`; E0216 has a fixture, so plan-lower-codes owns it): two lines beside it | `verilog-a/ch04_expressions/integer_concatenation_wider_than_32_bits_rejected.va`: `//! lrm 4.2.13`, `//! lrm 3.2.1`, `//! reject-only E0217`; body F4. Open question 5 |
| E0311 | `src/analog/expr_select.zig` `discreteElem` (a run-time index that is not an integer) | E0512 "not lowered" | with plan-lower-codes' select lowering (the "not lowered by Sema yet: selects" batch): the index's type check | `verilog-ams/ch07_mixed_signal/digital_array_real_index_rejected.va`: `//! lrm 3.2`, `//! reject-only E0311`; body F5. Oracle: 3.2:1 indices "shall evaluate to a positive integer, a negative integer, or zero" |
| E1149 | `lib/sim/digital/tchk_build.zig:339` | exit 126, uncoded "the digital lowering of §15.3.6 a $nochange with a … is not built" | `src/Sema/digital/tchk.zig`: that `refuse(` becomes a coded refusal (`Why.code = .E1149`, as the 13 sites that set `.code` do) | `tests/refused/run/nochange_negative_end_offset.v` (VerA's own: the source is legal): `//! inherited IEEE 1364-2005 15.3.6`, `//! reject E1149`; body F6 |
| W1162 | `lib/sim/digital/tchk_build.zig:217` (under `--negative-timing`: the limits cannot all be met, the most negative becomes 0) | silent | plan-digital's timing-check lowering; needs open question 4's `//@ negative-timing` first, since no fixture can pass the flag today | `verilog/15_timing_checks/negative_limits_cannot_all_be_met_warns.v`: `//@ negative-timing`, `//! inherited IEEE 1364-2005 15.5.1`, `//! warn W1162`; body F7 (old: W1162 with the flag) |
| E1099, W1098 | `src/Compilation/osdi.zig:24,26` | `--emit-osdi` exits 126 (not built) | the `--emit-osdi` card (TODO L17/O1) carries both lines: E1099 before the build; W1098 after it | E1099: `tests/refused/emit-osdi/reject_step.va`, `//! reject E1099`, a module whose analog block calls `$vera_reject_step` (HYPOTHESIS: the old driver refuses before it spawns `zig`; settle with `vera --emit-osdi` on it). W1098: `//! warn W1098` on the `tests/conformance/vera/osdi/` model with correlated noise, or one added there |

```verilog
// F1 (E0433)                                   // F2 (E0824)
`include "disciplines.vams"                     `include "disciplines.vams"
module m(p);                                    module m(p);
  inout p; electrical p;                          inout p; electrical p;
  integer d;                                      analog begin
  initial d = 1 / 0;                                if (V(p) > 10.0) $fatal(3, "x");
  analog I(p) <+ d * V(p);                          I(p) <+ V(p);
endmodule                                         end
                                                endmodule
// F3 (E0231)                                   // F4 (E0217)
`include "disciplines.vams"                     `include "disciplines.vams"
module c(a);                                    module m(p);
  inout a; electrical a;                          inout p; electrical p;
  parameter real r = 1.0;                         parameter integer k = {32'd1, 1'b1};
  analog I(a) <+ V(a) / r;                        analog I(p) <+ k * V(p);
endmodule                                       endmodule
module m(p);
  inout p; electrical p;                        // F6 (E1149)
  parameter integer i = 0;                      module t;
  integer v;                                      reg clk, d;
  c u[1:0](p);                                    specify
  defparam u[v].r = 2.0;                            $nochange(posedge clk, d, 0, -1);
endmodule                                         endspecify
                                                  initial begin clk = 0; d = 0; #5 clk = 1; #5 $finish; end
// F5 (E0311)                                   endmodule
`include "disciplines.vams"
module m(p);                                    // F7 (W1162): F6 with the specify line
  inout p; electrical p;                        //   $setuphold(posedge clk, d, -10, -10);
  reg [3:0] mem [0:3];
  integer k;
  initial begin for (k = 0; k < 4; k = k + 1) mem[k] = k; end
  always #1 mem[0] = mem[0] + 1;
  analog I(p) <+ mem[V(p)] * 1.0;
endmodule
```

**Part B — re-kind, today** (`codes.zon`, DG3's rules; then an xfailed positive):

| code | ruling | edit |
|---|---|---|
| E0329 | 7.3.1's one prohibition ("greater than 31 bits") is E0222's. E0329's triggers are legal selects VerA "cannot size" (an indexed part-select `d[0+:4]` of a `reg` read by the analog block: VERIFIED old E0329, new E0512) | `kind = .unsup`, key `unsup-AMS-7.3.1a`. Evidence: positive fixture `verilog-ams/ch07_mixed_signal/indexed_part_select_read_in_analog.va` (`//! lrm 7.3.1`; body: F1's module with `reg [7:0] d; initial d = 8'h5a; analog I(p) <+ d[0+:4] * V(p);`) and one line in `tests/suite.xfail` and `tools/vera.xfail` whose reason names E0329. The list line changes name once (`untested E0329` out; nothing in) |

**Part C — retire in C4's commit** (nothing before):

| code | why nothing reaches it | status |
|---|---|---|
| E0132 | the tokenizer refuses a base with no digit first: `8'h;` is E0209 on both drivers | VERIFIED |
| E0307 | `real a[];` is E0209; `dimsBounds` (`src/analog/shape.zig`) is only called with dimensions | VERIFIED |
| E0306 | three select-of-a-non-name forms in a net position are E0208 (parser) | VERIFIED, three forms |
| E1101 | the new driver has no 2-state mode: `--two-state` is a usage error (exit 2) | VERIFIED |
| E1271, E1274 | the new front end refuses the undeclared module first (E1100); delete DG5's two fixtures in the same commit | VERIFIED |
| E1020 | an `ice`: its site becomes `unreachable` behind an assertion (diagcodes D6) | by kind |
| E1004 | the old device codegen's card-time check renderer could fail (`card_checks.zig` `emitCardCheck`); the new pipeline composes §9.18 in Sema (`src/Sema/walk.zig`, E0890) and `src/codegen/zig` has no such renderer (`grep -rn checkCard src/codegen/zig` is empty) | VERIFIED absent |
| E0997 | an instance reading the flow into its own port. Decided by plan-lower-codes' port-access batch: if the new lowering sums it, retire; if it refuses, it refuses with E0997 and adds an xfailed positive (`I(<a>)` inside a child, `//! lrm 5.4.3`) | default: retire |
| W0250 | a switch primitive in a non-mixed module. On every source tried the old driver prints it only beside E0960 errors (`tran` between two electrical nets), or not at all (between wires; the suite fixtures that mention it print none) | HYPOTHESIS. Settle: is there a source where old `vera --lint` prints W0250 and no error? Read `checkSwitchTerminals` in `src/analog/context.zig` for what it lets through. If none: retire. If one: port to `src/Sema/walk.zig` beside W0252's site and add `//! warn W0250` to that source |
| E1016, E1019, E1021, E1022 | capacities of old tables (array elements past a 32-bit index, a literal size past 2^32 − 1 bits, call operands past a 24-bit count, `$fatal`/`$error` sites past the status code). For each, one question: what does the new table do at that size? (`lib/std/vams/number_literal.zig` for E1019; the `Air` status-site table for E1022; `src/Sema` array shapes for E1016; `Air` call operands for E1021.) An assertion on input-controlled size is a bug: it becomes `s.fail(.<code>, …)` and the row stays. A table with no such bound: retire | question per row |
| E1276, E1277 | `--emit-rtlil`'s fold depth and stack bound; the new emitter's are in `src/Sema/digital/sites/Walk.zig`. Same question; plan-digital answers it with DG5's E1235/E1275/E1278 fixtures at C2 | question |
| W1050 | "parameter default has no compile-time value" (old `src/codegen/device/codegen/model.zig:428`). Question: does `src/codegen/zig` emit a default it cannot evaluate at compile time without a word? If yes, port the lint there; else retire | question |

**Oracle.** Part A: the clause on each fixture, and the old driver's verdict (it is the frozen
oracle and agrees). Part C: the probes above; a retirement with a HYPOTHESIS status needs its
question answered first.

**Red first.** Each Part A fixture fails on `vera-next` before its raise site exists (`suite`
through the new driver, or `vera-next --lint <file>`: accepted or E0512) and passes after.
Planted fault: make the new check accept 3 (`n <= 3`) → F2 red.

**Commands.** Per port: `tools/build-slot.sh <wt> test-sema` (or `test-std_sim` for the
digital rows), `tools/build-slot.sh <wt> diff-lower -Dlower-filter='<fixture stem>'`,
`tools/build-slot.sh <wt> diff-comp -Dcomp-filter='<fixture stem>'` (0 new lines in either
list), `suite -- <stem>`, the common ones. Lists: `tools/diag_gaps.xfail` one line out per
row; no differential list may grow.

**Traps.** `src/Sema/control.zig` and `src/Sema/defparam.zig` are edited by plan-lower-codes'
cards: these two ports are a few lines each, land them between their commits. E0329's re-kind
shares `codes.zon` with DG3. Do not retire a code of group N's 60: a fixture names each.

---

### DG10 — the splits (280 lines) · L, six sub-cards · **after C6b**

Clears `misuse` 186 (E1100's 183 fixtures, E0205's 3), `cite` 92 (16 coarse rule codes),
`nospec` 2 (E0516, E0816).

**Why it waits (VERIFIED).** A split changes the code a diagnostic prints. Until the switch
`diff-comp` compares stderr byte for byte and the golden `g0` pins it, and
`src/next/Compilation/legacy.zig` exists to print the old driver's code and words on the
IEEE 1364 route. After C6b (the spelling flip) `codes.zon` rows are keyed by tag, each with
`key` and `aliases`, a top-level `groups` maps an old spelling to its member tags, and
`tools/diagcodes_rewrite.py` has the modes this card uses (`golden --expect-split <map>`,
`fixtures`). None of that exists today. Nothing here starts before C6b.

**Root cause, VERIFIED.** One code stands for many rules, so its row can carry one clause and
one kind:

- E1100 "digital source execution failed" is `unsup` at AMS 8.5 and is named by 183 shared
  fixtures that cite 15 IEEE chapters. On the new side it is the default of three functions.
- 16 rule codes are rejected by fixtures citing 3 to 9 different clauses each.
- E0516 and E0816 cite a heading (4.5, 9.13) because their rules sit in several subclauses;
  E0205 is a parse error for some sources and a refusal of a legal item for others.

**The method, for every sub-card** (one commit each):

1. Append the new rows to `codes.zon`: tag, `key = "<STD>-<clause><next free letter>"`, kind,
   title, explain quoting the sentence. A `rule` needs a `-` ledger sentence at its clause
   (`nospec` says so); a refusal of a legal construct is `unsup-<STD>-<clause><letter>`.
2. Add the members to `groups` under the old spelling (`.E1100 = .{ .tag_a, .tag_b, … }`):
   `--explain E1100` and `--allow=E1100` then reach every member.
3. Each raise site names its tag.
4. Suite patch: `python3 tools/diagcodes_rewrite.py fixtures` replaces the old spelling on
   each fixture's `//! reject*` line by the key the driver now prints for that file.
5. Gate: golden re-recorded and `tools/diagcodes_rewrite.py golden <before> <after>
   --expect-split <map>` exits 0; `conformance` by name; `python3 tools/diag_gaps.py check`
   prints the sub-card's lines as `FAIL xpass`; delete them.

**Oracle and red first.** `cite`: after step 4 each fixture names a `rule` key, and the gate
compares that key's clause with the fixture's own `//! inherited` / `//! lrm` line, written by
hand long before. A key one clause off names the fixture. Before the split the same fixture is
a `misuse` (or `cite`) line: that is the red.

| sub-card | emitting function (new side) | sites | lines | the edit |
|---|---|---:|---:|---|
| a | `Zcu.Rule.code` (`src/Zcu.zig`): 12 of 17 rules fall into `else => .E1100` | 12 | part of 183 | the switch becomes exhaustive, one tag per rule (table a). `src/Sema/defparam.zig` `:189`, `:210` pass `.E1100` beside the rule: pass `rule.code()` |
| b | `Lower.reject`, `Lower.rejectArg`, `Lower.rejectArgFmt` (`src/Sema/digital.zig`); `Why.code` defaults to `.E1100` | 130 calls in 20 files | most of 183 | the three take the code: `pub fn reject(l: *Lower, f: u32, r: Inst.Ref, comptime code: vams.Diag.Code, comptime msg: []const u8) error{Rejected}`; `Why.code` loses its default, so the compiler lists every site. Four file-disjoint batches (table b) |
| c | `State.fail(.E1100, …)` (`lib/std/sim/`) | 22 | part of 183 | per site (table c) |
| d | `lib/std/vams/AstGen/udp.zig:67` (UDP table rules, IEEE 8.1.x), `src/next/Compilation/frontend.zig:230` ("no top-level module", 12.1.1), `legacy.zig` `code` (E0376 reworded to E1100) | 3 | part of 183 | udp: one key per checked 8.1.x rule; `legacy.byCode`/`code` deleted, E0376 prints its own key |
| e | the 16 coarse rule codes | table e | 92 | per code, one new row per clause its fixtures cite; the site that already tells the cases apart picks the row |
| f | E0516, E0816, E0205 | | 5 | below |

Table a (the words are `legacy.rule`'s; each clause is the one its message cites):

| rule | clause (IEEE 1364-2005) | kind |
|---|---|---|
| `port_count`, `port_mixed`, `port_unknown`, `port_twice` | 12.3.6 | rule |
| `param_twice`, `param_unknown` | 12.2.2.2 | rule |
| `param_local` | 12.2 | rule |
| `udp_delay` | 8.6 | rule |
| `cell_unbound` | 13.5.1 (the search order) | rule |
| `design_cell` | 13.3.1 (the text is passed in: read `src/Sema` for who raises it and cite that sentence) | rule |
| `defparam_early` | 12.8.2 | rule |
| `defparam_outside` | 12.2.1 | rule |

Table b (calls per file under `src/Sema/digital/`; the fixtures' directories say which
chapters; a message that starts with `§x.y` names its clause, one that says "not implemented"
or "is not built" is `unsup`):

| batch | files (calls) | fixture directories (count) |
|---|---|---|
| b1 declarations | `place.zig` 18, `redecl.zig` 7, `decl.zig` 5, `vars.zig` 5, `nets.zig` 5 | `verilog/04_data_types` 23, `12_hierarchy` 31 (shared with a), `03_lexical_conventions` 2 |
| b2 expressions and nets | `expr.zig` 11, `sub.zig` 10, `drivers.zig` 8, `holds.zig` 3, `gates.zig` 2, `ports.zig` 2 | `05_expressions` 13, `06_assignments` 6, `07_gate_switch_level` 3 |
| b3 statements | `stmt.zig` 12, `task.zig` 11, `digital.zig` 7, `tchk.zig` 1, `link.zig` 1, `hier.zig` 1 | `09_behavioral_modeling` 19, `10_tasks_functions` 16, `11_scheduling` 2 |
| b4 system tasks | `sysfn.zig` 14, `vcd.zig` 10, `format.zig` 6 | `17_system_tasks` 32, `18_vcd` 13 |

`A_formal_syntax` 9, `08_udp` 7, `13_configuration` 4, `19_compiler_directives` 2 and
`verilog-ams/ch07_mixed_signal` 1 fall to whichever site their message comes from (run the
fixture; the message's text is unique in the tree).

Table c:

| file (sites) | what | key shape |
|---|---|---|
| `evcd.zig` 2 (`:59`, `:62`), `vcd.zig` 1 (`:68`) | "§18.x: … shall execute at the same simulation time", "the same file_pathname shall not be given" | rule, V2005 18.3.1 / 18.1.2 |
| `display.zig` 4 (`:235`, `:236`, `:249`, `:254`) | format rules of 17.1.1.x | rule, V2005 17.1.1.2 (and Table 9-22 for `:254`) |
| `display.zig` 2 (`:241`, `:242`), `calls.zig:43`, `Interp.zig` `:75`, `:397`, `:145` | a width past u32, the reserved stack, the event budget, a delay wider than 64 bits | `limit-<slug>` |
| `Interp.zig` `:142`, `:147` | "digital delay cannot be represented" | `limit-<slug>` |
| `evcd.zig` 3 (`:105`, `:106`, `:142`), `vcd.zig:142`, `State.zig:674`, `eval.zig:308`, `mixed/coordinator.zig:335` | the host could not create or write a file; a scheduling failure; no mixed-signal kernel | open question 6 |

Table e (generated; "lines" are fixtures on today's list):

| code (row clause) | lines | the clauses its fixtures cite (count) | new-side raise sites |
|---|---:|---|---|
| E0501 (3.6.1.2) | 20 | 4.4 (9), D.1 (7), 3.6.3 (5), 6.5.8 (3), 5.5.1 (2), 3.13.3 (2), 3.6.2.3 (2), 7.3.3 (1), 7.3.6.3 (1) | `src/Sema/access.zig` ×3 |
| E0130 (2.6.1) | 9 | 7.3.2 (7), C.3 (4), 4.2.1.2 (1), 9.14 (1) | `src/Sema/expr.zig` ×1 |
| E0906 (6.2.2) | 7 | 6.5.5 (2), E.2 (1), E.2.2.2 (1), E.1.2 (1), E.2.2.3 (1), E.3 (1), 6.5.4 (1), 6.5 (1), A.4.1 (1) | `src/Sema/walk.zig` ×4, `src/Sema/connect.zig` ×3 |
| E0314 (6.8) | 7 | 2.8.1 (2), 2.8.3 (2), A.10 (2), 4.7.1 (2), 3.4 (1), 6.6.1 (1), 6.6.2 (1), 6.9.2 (1), 3.5 (1) | `src/Sema/expr.zig` ×1 |
| E0907 (6.3) | 7 | 3.4.5 (3), IEEE 12.2.1 (1), 7.8.5 (1), 7.8.5.1 (1), C.9 (1), 5.3.2 (1), 6.2 (1), 6.4.1 (1) | `src/Sema/defparam.zig` ×3, `src/Sema/walk.zig` ×3, `src/Sema/checks.zig` ×3, `src/Zcu.zig` ×1 |
| E0352 (3.6.3) | 6 | 6.5.5 (2), 4.4 (2), 5.5.2 (1), 3.12 (1), A.2.1.3 (1), 6.5.1 (1) | `src/Sema/portbind.zig` ×3, `src/Sema/decl.zig` ×2, `src/Sema/access.zig` ×1 |
| E0115 (10.4) | 4 | IEEE 3.7.4 (1), 2.8.4 (1), 10.2 (1), G.1 (1), G.2.4 (1) | `lib/std/vams/Preprocessor/macro.zig` ×2 |
| E0363 (3.4) | 4 | 4.1 (2), 6.3.1 (1), 6.3.3 (1), 6.3.6 (1), 4.5 (1) | `src/Sema/param.zig` ×1 |
| E0230 (6.6.1) | 4 | 6.6.2 (3), 6.8 (2), IEEE 12.4.2 (1), IEEE 12.7 (1), IEEE 12.4.1 (1), IEEE 4.11 (1) | `lib/std/vams/AstGen/check.zig` ×1 |
| E0337 (3.6.3) | 4 | 10.2 (2), 3.6.1 (2), 7.4 (2), 6.5.2.1 (2), 3.6.2.4 (1) | `src/Sema/access.zig` ×1 |
| E0813 (9.5.3) | 4 | 9.5.4.2 (2), 9.5.7 (1), 9.5.4.1 (1) | `src/Sema/string.zig` ×7 |
| E0202 (10.6) | 4 | IEEE 19.11 (1), IEEE 19.2 (1), IEEE 19.9 (1), 10.3 (1) | `lib/std/vams/Ast/errors.zig` ×1 |
| E0246 (A.1.3) | 4 | IEEE A.1.3 (2), IEEE A.4.1 (1), IEEE 12.2.2 (1), IEEE 12.2.2.2 (1) | `lib/std/vams/Ast/errors.zig` ×2, `lib/std/vams/Ast/sites.zig` ×1 |
| E0316 (5.7) | 3 | 5.3.2 (1), 4.7.2.3 (1), 4.7.3 (1), 4.7.2.4 (1) | `src/Sema/control.zig` ×3 |
| E0901 (6.7) | 3 | IEEE 12.2.1 (1), 5.5.5 (1), 6.6.2 (1), 6.8 (1) | `src/Zcu.zig` ×1, `src/Sema/hier.zig` ×1, `src/Sema/defparam.zig` ×1, `src/Sema/access.zig` ×1 |
| E0904 (6.2.2) | 2 | E.2.1 (1), E.3.3 (1), 6.4 (1) | `src/Sema/paramset.zig` ×3, `src/Sema/library.zig` ×1 |

For each code: one new row per cited clause that holds a `-` sentence the fixtures break; the
old spelling becomes the group. E0501 is the largest (20): its three `src/Sema/access.zig`
sites already separate "names no nature/discipline" (3.6.x), "an access of something that is
no net or branch" (4.4) and the Annex D names. E0246 keeps `also` until then.

Sub-card f:

| code | split |
|---|---|
| E0516 (`AMS-4.5b`, 7 fixtures) | one row per operator bound, at the clause that states it: 4.5.5 (`idtmod` modulus positive; 4.5.5 has the `-` sentence), and the others its explain lists (read `ledger --show 4.5.8`, `4.5.9`, `4.5.11`, `4.5.12`: a bound with a `-` sentence gets a row there) |
| E0816 (`AMS-9.13a`, 15 fixtures) | the argument rules → rule rows at 9.13.2 (9.13.2:1, :3, :5) and 9.13.1 (:6, the type_string outside a paramset); the refusals at `src/Sema/dist.zig` (`:112`, `:207`, the sites diagcodes §4.4 names) → `unsup-AMS-9.13…` with an xfailed positive each |
| E0205 (`unsup-AMS-A.1.4a`, 3 fixtures) | the unexpected token in a module, paramset or UDP position → `syntax` (`AMS-A-<letter>`; its three fixtures then stop being `misuse`); what is left (a legal module item VerA does not take) stays `unsup` and needs its own xfailed positive |

**Commands.** Per sub-card: `zig build test` through the slot, `golden` with `--expect-split`,
`conformance`, `suite -- ieee1364` (a, b, c, d) or `suite -- ams` (e, f), the common ones.
Lists: only `tools/diag_gaps.xfail` (the differential lists are gone after C1).

**Traps.** `codes.zon` is append-only per sub-card: sub-card a owns the E1100 block and b, c,
d append to it in turn (serialize the catalogue commits; the source edits are file-disjoint).
`legacy.zig`'s words stay unless the user drops them (switchover Q8): a split changes the code
on the line, never the message. `tests/suite/Reject.zig` resolves any spelling through
`Diag.lookup` after P6b, so the harness is untouched. The E1100 `refuse(` calls (259,
`error.Unsupported`, exit 126) are not this card: they are the "not built yet" path the
digital planner drains before G0.

## 4. File-conflict order

| file | cards | order |
|---|---|---|
| `tools/diag_gaps.py` | DG1; DG6 (5 lines for `*.expected.stderr.txt`) | DG1 first |
| `tools/diag_gaps.xfail` | every card deletes its own lines | any order: deletions of different lines; rebase, never merge by hand |
| `lib/std/vams/Diag/codes.zon` | DG3, DG6 (E0706), DG7 (E0235, E1147), DG9 part B (E0329); other planners' new rows | DG3 first; the rest are one-row edits: serialize in merge order. DG10 after C6b |
| `tests/conformance` (submodule branch) | DG2 (ledgers), DG4, DG6, DG7, DG8, DG9's fixtures | disjoint files, except DG2's IEEE ledger, which DG7 appends one row to. One branch, one push per card; each VerA commit moves the pin and deletes its lines |
| `tests/suite.xfail`, `tools/vera.xfail` | DG6, DG7, DG9 part B | append-only lines |
| `build/runs.zig`, `TESTING.md`, `AGENTS.md` | DG5 | alone |
| `tests/refused/**` | DG5 creates; DG6, DG7, DG9 add files | DG5 first |
| `src/Sema/control.zig`, `src/Sema/defparam.zig`, `src/Sema/digital/tchk.zig` | DG9 part A; plan-lower-codes and plan-digital edit the same files | DG9's rows are a few lines each: give them to those planners' implementers as riders, or land between their commits |

Parallel today: **DG1 ‖ DG2** (script against ledger data), then **DG3 ‖ DG4 ‖ DG5** (catalogue,
suite fixtures, VerA's own tree), then **DG6 ‖ DG7 ‖ DG8 ‖ DG9-A**. DG9 part C rides in C4's
commit. DG10 a-f after C6b: b1-b4, c and e are file-disjoint and run in parallel once a has
created the E1100 block.

## 5. Open questions, each with a recommendation

1. **`misuse` and `//! warn`.** DG1 narrows the gate to `reject*`. Recommendation: yes. The
   suite's README says the harness reads only the verdict lines and `warn` is not one, and
   diagcodes §1.7 defines the gate over `//! reject*`: the script was wider than its spec.
2. **E0515's kind.** Recommendation: `unsup` (DG3). §4.5.14 says a dynamic expression in a
   constant slot is sampled at the start of the analysis, and the row's own explain says VerA
   cannot do that. Cost: its two fixtures become xfailed positives (DG7).
3. **E0250 needs `--sim=verilogA` in VerA's in-process suite.** `conform` passes it for
   `tests/verilog-a/` (`vera.conf`); `tests/suite/Reject.zig` `compileFixture` does not.
   Recommendation: set `.sim = .verilog_a` there for a fixture under `verilog-a/`, in DG4,
   after running `suite -- ams` once with it to see what else moves. If more than a handful of
   fixtures change verdict, that is a finding for the lead (the two harnesses disagree about
   the suite today), not a reason to drop it.
4. **`--negative-timing` has no fixture route**, so W1162 and every negative-limit behaviour
   is unpinned. Recommendation: one `//@ negative-timing` key (the suite's `vera.conf` adds
   `${CONFORM_NEGATIVE_TIMING:+--negative-timing}`; `tests/suite/Digital.zig` reads it where
   it reads `//@ protect-keys`), landed with W1162's fixture (DG9).
5. **E0217: rule or limit.** No AMS sentence forbids a concatenation wider than 32 bits; the
   row cites 3.2.1 (an `integer` is 32 bits). The old side refuses and is the oracle, and the
   new tree already records the check as owed (`lib/std/vams/Ast/test.zig:70`'s table).
   Recommendation: port it as it is (DG9) and leave the kind; truncating instead would be a
   behaviour change with no fixture behind it.
6. **Run-time host failures under E1100** (cannot create a dump file, no filesystem, a
   scheduling failure). They are operating errors, not source rules. Recommendation: one
   `limit-digital-host` row for all of them in DG10c; no shared fixture can demand them.
7. **The IEEE ledger's remaining 1,680 `?` rows** (diagcodes A1b). No gate needs them: DG2
   classifies the 17 clauses the catalogue cites. Recommendation: leave the report's
   "PROVISIONAL" header and do A1b only if `unchecked` is ever gated (diagcodes Q10 says no).
8. **`tests/conformance/vera/xfail`** is read by nothing after DG1. Recommendation: delete it
   in the suite (its README section too) with DG6's push, so two lists cannot drift.
9. **The count at the switch.** At C4, `dead` gains every live code the new tree does not
   raise. Recommendation: G0's checklist gets one line: `python3 tools/diag_gaps.py check`
   with `lib/frontend`, `lib/sim`, `lib/kernels`, `src/analog`, `src/elab`, `src/ir`,
   `src/prove`, `src/codegen/{device,exe,digital,verilog}`, `src/Compilation*`, `src/cli`,
   `src/vpi`, `src/zigbuild` added to `RAISE_SKIP` in a scratch copy must name no `dead`
   subject outside DG9's retire list. That turns the 60 forced codes into a checked list
   before the old side is deleted.

10. **DG7 deferred** (implementer, accepted by the lead). Each action needs a decision the card
    does not hold: (a) the 10 spice M moves rely on their `//! spice` cards, which `vera --lint`
    never reads, so `tools/refused.py` has no route for them; (b) E1011's fixture is `reject-run`
    with a `//! bias`: a run-time refusal that needs a host, not a `--lint`; (c) the K re-kinds of
    E0235 and E1147 would re-kind every site of an overloaded code (E0235 also refuses legal
    instances in loop generates, E1147 includes a 64-bit capacity), which is DG10's split; (d) the
    moves and renames also change the suite's `vera/ledger/VERDICTS.tsv` and
    `vera/clauses/ieee1364/{ICARUS,VERILATOR}.tsv` rows. Its 30 lines stay `# DG7`.

## Appendix A — DG5's fixtures (`tests/refused/emit-rtlil/`)

77 files. Each was run on both drivers with `vera --emit-rtlil <file> -o <out>`; the column is
the first code reported. A citation line is the row's own clause: for the nine `rule` rows
(E1224, E1234, E1238, E1240, E1244-E1247, and E1272 until DG3) read the sentence
(`ledger --show`) before trusting it, since `cite` then compares the row with itself.

| code | kind | file | old `vera` | new `vera-next` |
|---|---|---|---|---|
| E1200 | unsup | `mixed_signal_description.v` | ok | **accepts** |
| E1201 | unsup | `udp.v` | ok | ok |
| E1202 | unsup | `analog_block.v` | ok | ok |
| E1203 | unsup | `connect_module.v` | ok | **E1100** |
| E1204 | unsup | `genvar.v` | ok | ok |
| E1205 | unsup | `defparam.v` | ok | ok |
| E1206 | unsup | `task.v` | ok | ok |
| E1207 | unsup | `analog_function.v` | ok | ok |
| E1208 | unsup | `named_event.v` | ok | ok |
| E1209 | unsup | `pullup.v` | ok | ok |
| E1210 | unsup | `switch_primitive.v` | ok | ok |
| E1211 | unsup | `analog_branch.v` | ok | ok |
| E1212 | unsup | `port_expression.v` | ok | ok |
| E1213 | unsup | `port_part_select.v` | ok | ok |
| E1214 | unsup | `wreal_port.v` | ok | **accepts** |
| E1215 | unsup | `wreal_net.v` | ok | ok |
| E1216 | unsup | `net_array.v` | ok | ok |
| E1217 | unsup | `memory.v` | ok | ok |
| E1218 | unsup | `real_variable.v` | ok | ok |
| E1219 | unsup | `string_variable.v` | ok | ok |
| E1220 | unsup | `range_not_constant.v` | ok | ok |
| E1221 | limit | `range_offset_past_32_bits.v` | ok | ok |
| E1222 | limit | `range_too_wide.v` | ok | ok |
| E1223 | unsup | `parameter_default_not_constant.v` | ok | ok |
| E1224 | rule | `undeclared_name.v` | ok | ok |
| E1225 | unsup | `real_literal.v` | ok | ok |
| E1226 | unsup | `string_literal.v` | ok | ok |
| E1227 | unsup | `hierarchical_reference.v` | ok | ok |
| E1228 | unsup | `function_call.v` | ok | ok |
| E1229 | unsup | `assignment_pattern_expression.v` | ok | ok |
| E1230 | unsup | `system_function.v` | ok | ok |
| E1231 | unsup | `clog2_of_non_constant.v` | ok | ok |
| E1232 | unsup | `real_parameter_read.v` | ok | **exit 126, no code** |
| E1233 | unsup | `replication_count_not_constant.v` | ok | ok |
| E1234 | rule | `replication_count_zero.v` | ok | **E1100** |
| E1235 | limit | `replication_too_wide.v` | ok | **exit 126, no code** |
| E1236 | unsup | `part_select_bound_not_constant.v` | ok | ok |
| E1237 | unsup | `indexed_width_not_constant.v` | ok | ok |
| E1238 | rule | `indexed_width_zero.v` | ok | **E1100** |
| E1239 | unsup | `indexed_variable_base.v` | ok | ok |
| E1240 | rule | `select_of_expression.v` | ok | ok |
| E1241 | unsup | `select_of_parameter.v` | ok | ok |
| E1242 | unsup | `variable_bit_select_ascending.v` | ok | **exit 126, no code** |
| E1243 | unsup | `constant_select_out_of_range.v` | ok | **accepts** |
| E1244 | rule | `target_hierarchical_name.v` | ok | ok |
| E1245 | rule | `target_not_a_name.v` | ok | ok |
| E1246 | rule | `assignment_to_parameter.v` | ok | ok |
| E1247 | rule | `procedural_assignment_to_net.v` | ok | ok |
| E1248 | unsup | `target_select_of_select.v` | ok | ok |
| E1249 | unsup | `target_indexed_part_select.v` | ok | ok |
| E1250 | unsup | `target_variable_bit_select.v` | ok | ok |
| E1251 | unsup | `initial_not_assignments.v` | ok | ok |
| E1252 | unsup | `initial_timed_assignment.v` | ok | ok |
| E1253 | unsup | `initial_assignment_to_select.v` | ok | ok |
| E1254 | unsup | `initial_value_not_constant.v` | ok | ok |
| E1255 | unsup | `block_local_declarations.v` | ok | ok |
| E1256 | unsup | `fork_join.v` | ok | ok |
| E1257 | unsup | `always_without_event_control.v` | ok | ok |
| E1258 | unsup | `always_delay_control.v` | ok | ok |
| E1259 | unsup | `mixed_edges_and_levels.v` | ok | ok |
| E1260 | unsup | `intra_assignment_delay.v` | ok | ok |
| E1261 | unsup | `procedural_continuous_assign.v` | ok | ok |
| E1262 | unsup | `casez.v` | ok | ok |
| E1263 | unsup | `loop.v` | ok | ok |
| E1264 | unsup | `nested_event_control.v` | ok | ok |
| E1265 | unsup | `event_trigger.v` | ok | ok |
| E1266 | unsup | `disable.v` | ok | ok |
| E1267 | unsup | `jump.v` | ok | ok |
| E1268 | unsup | `contribution.v` | ok | ok |
| E1269 | unsup | `gate_array.v` | ok | ok |
| E1270 | unsup | `instance_array.v` | ok | ok |
| E1271 | unsup | `ordered_override_of_undeclared_module.v` | ok | **E1100** |
| E1272 | rule | `too_many_ordered_overrides.v` | ok | ok |
| E1273 | unsup | `override_not_integer.v` | ok | ok |
| E1274 | unsup | `ordered_ports_of_undeclared_module.v` | ok | **E1100** |
| E1275 | limit | `constant_wider_than_fold_limit.v` | ok | **accepts** |
| E1278 | limit | `concatenation_too_wide.v` | ok | **exit 126, no code** |

````verilog
// ==== tests/refused/emit-rtlil/mixed_signal_description.v
// --emit-rtlil: an analog or mixed-signal description --emit-rtlil does not lower.
//! lrm 7
//! reject E1200
nature Voltage;
  units = "V";
  access = V;
  abstol = 1u;
endnature
discipline electrical;
  potential Voltage;
enddiscipline
module m(input a);
endmodule
// ==== tests/refused/emit-rtlil/udp.v
// --emit-rtlil: a user-defined primitive --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 8
//! reject E1201
primitive p(o, i);
  output o;
  input i;
  table
    0 : 1;
    1 : 0;
  endtable
endprimitive
module m(input a, output y);
  p u(y, a);
endmodule
// ==== tests/refused/emit-rtlil/analog_block.v
// --emit-rtlil: an analog block --emit-rtlil does not lower.
//! lrm 5.2
//! reject E1202
module m(input clk, output reg q);
  analog begin end
  always @(posedge clk) q <= ~q;
endmodule
// ==== tests/refused/emit-rtlil/connect_module.v
// --emit-rtlil: a connect module --emit-rtlil does not lower.
//! lrm 7.8
//! reject E1203
connectmodule c(a, d);
  input a;
  output d;
endmodule
// ==== tests/refused/emit-rtlil/genvar.v
// --emit-rtlil: a generate construct --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 12.4
//! reject E1204
module m(input clk, output reg q);
  genvar i;
  always @(posedge clk) q <= ~q;
endmodule
// ==== tests/refused/emit-rtlil/defparam.v
// --emit-rtlil: a defparam --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 12.2.1
//! reject E1205
module c;
  parameter P = 1;
endmodule
module m;
  c u();
  defparam u.P = 2;
endmodule
// ==== tests/refused/emit-rtlil/task.v
// --emit-rtlil: a task --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 10.2
//! reject E1206
module m(input clk, output reg q);
  task t; begin end endtask
  always @(posedge clk) q <= ~q;
endmodule
// ==== tests/refused/emit-rtlil/analog_function.v
// --emit-rtlil: a function --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 10.4
//! reject E1207
module m(input clk, output reg q);
  analog function real f;
    input x;
    real x;
    f = x;
  endfunction
  always @(posedge clk) q <= ~q;
endmodule
// ==== tests/refused/emit-rtlil/named_event.v
// --emit-rtlil: a named event --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 9.7.3
//! reject E1208
module m(input clk, output reg q);
  event ev;
  always @(posedge clk) q <= ~q;
endmodule
// ==== tests/refused/emit-rtlil/pullup.v
// --emit-rtlil: a pullup or pulldown --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 7.8
//! reject E1209
module m(inout a);
  pullup p(a);
endmodule
// ==== tests/refused/emit-rtlil/switch_primitive.v
// --emit-rtlil: a switch primitive --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 7.5
//! reject E1210
module m(inout a, inout b);
  tran t(a, b);
endmodule
// ==== tests/refused/emit-rtlil/analog_branch.v
// --emit-rtlil: an analog branch --emit-rtlil does not lower.
//! lrm 3.12
//! reject E1211
module m(a, b);
  inout a, b;
  branch (a, b) br;
endmodule
// ==== tests/refused/emit-rtlil/port_expression.v
// --emit-rtlil: a port expression --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 12.3.1
//! reject E1212
module m(.p(w[0]));
  input [1:0] w;
endmodule
// ==== tests/refused/emit-rtlil/port_part_select.v
// --emit-rtlil: a header port that selects part of its net.
//! lrm A.1.3
//! reject E1213
module m(a[0]);
  input [1:0] a;
endmodule
// ==== tests/refused/emit-rtlil/wreal_port.v
// --emit-rtlil: a wreal port --emit-rtlil does not lower.
//! lrm 3.7
//! reject E1214
module m(a);
  input a;
  wreal a;
endmodule
// ==== tests/refused/emit-rtlil/wreal_net.v
// --emit-rtlil: a wreal net --emit-rtlil does not lower.
//! lrm 3.7
//! reject E1215
module m(input a);
  wreal w;
endmodule
// ==== tests/refused/emit-rtlil/net_array.v
// --emit-rtlil: a net array --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 4.9
//! reject E1216
module m(input a);
  wire w [0:1];
endmodule
// ==== tests/refused/emit-rtlil/memory.v
// --emit-rtlil: a memory --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 4.9.3
//! reject E1217
module m(input a);
  reg [3:0] mem [0:1];
endmodule
// ==== tests/refused/emit-rtlil/real_variable.v
// --emit-rtlil: a real variable --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 4.8
//! reject E1218
module m(input a);
  real r;
endmodule
// ==== tests/refused/emit-rtlil/string_variable.v
// --emit-rtlil: a string variable --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 3.6
//! reject E1219
module m(input a);
  string s;
endmodule
// ==== tests/refused/emit-rtlil/range_not_constant.v
// --emit-rtlil: a range --emit-rtlil cannot fold to a constant.
//! inherited IEEE 1364-2005 4.3.1
//! reject E1220
module m(input a);
  wire [$random:0] w;
endmodule
// ==== tests/refused/emit-rtlil/range_offset_past_32_bits.v
// --emit-rtlil: a range whose bounds do not fit RTLIL's 32-bit wire offset.
//! inherited IEEE 1364-2005 4.3.1
//! reject E1221
module m(input a);
  wire [34'h3_0000_0001:34'h3_0000_0000] w;
endmodule
// ==== tests/refused/emit-rtlil/range_too_wide.v
// --emit-rtlil: a range wider than RTLIL's 2^31 - 1 bits.
//! inherited IEEE 1364-2005 4.3.1
//! reject E1222
module m(input a);
  wire [32'h7fff_ffff:0] w;
endmodule
// ==== tests/refused/emit-rtlil/parameter_default_not_constant.v
// --emit-rtlil: a parameter default --emit-rtlil cannot fold to a constant.
//! inherited IEEE 1364-2005 12.2
//! reject E1223
module m(input a);
  parameter P = $random;
endmodule
// ==== tests/refused/emit-rtlil/undeclared_name.v
// --emit-rtlil: a name not declared in its module.
//! inherited IEEE 1364-2005 4.5
//! reject E1224
module m(input a, output y);
  assign y = nope;
endmodule
// ==== tests/refused/emit-rtlil/real_literal.v
// --emit-rtlil: a real literal --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 3.5.2
//! reject E1225
module m(input a, output y);
  assign y = 1.5;
endmodule
// ==== tests/refused/emit-rtlil/string_literal.v
// --emit-rtlil: a string literal --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 3.6
//! reject E1226
module m(input a, output [7:0] y);
  assign y = "a";
endmodule
// ==== tests/refused/emit-rtlil/hierarchical_reference.v
// --emit-rtlil: a hierarchical reference --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 12.5
//! reject E1227
module c(output w);
  assign w = 1'b0;
endmodule
module m(output y);
  wire t;
  c u(t);
  assign y = u.w;
endmodule
// ==== tests/refused/emit-rtlil/function_call.v
// --emit-rtlil: a function call --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 10.4
//! reject E1228
module m(input a, output y);
  assign y = f(a);
endmodule
// ==== tests/refused/emit-rtlil/assignment_pattern_expression.v
// --emit-rtlil: an expression no synthesizable design has here.
//! inherited IEEE 1364-2005 5
//! reject E1229
module m(input a, output y);
  assign y = '{a};
endmodule
// ==== tests/refused/emit-rtlil/system_function.v
// --emit-rtlil: a system function --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 17
//! reject E1230
module m(input a, output [31:0] y);
  assign y = $random;
endmodule
// ==== tests/refused/emit-rtlil/clog2_of_non_constant.v
// --emit-rtlil: a `$clog2` of a non-constant.
//! inherited IEEE 1364-2005 17.11.1
//! reject E1231
module m(input [3:0] a, output [31:0] y);
  assign y = $clog2(a);
endmodule
// ==== tests/refused/emit-rtlil/real_parameter_read.v
// --emit-rtlil: a real parameter read in an expression.
//! inherited IEEE 1364-2005 12.2
//! reject E1232
module m(input a, output y);
  parameter real R = 1.5;
  assign y = R;
endmodule
// ==== tests/refused/emit-rtlil/replication_count_not_constant.v
// --emit-rtlil: a replication count --emit-rtlil cannot fold to a constant.
//! inherited IEEE 1364-2005 5.1.14
//! reject E1233
module m(input [1:0] a, output [3:0] y);
  assign y = {a{1'b1}};
endmodule
// ==== tests/refused/emit-rtlil/replication_count_zero.v
// --emit-rtlil: a replication count that is zero or negative.
//! inherited IEEE 1364-2005 5.1.14
//! reject E1234
module m(input a, output [3:0] y);
  assign y = {0{a}};
endmodule
// ==== tests/refused/emit-rtlil/replication_too_wide.v
// --emit-rtlil: a replication wider than --emit-rtlil's constant limit.
//! inherited IEEE 1364-2005 5.1.14
//! reject E1235
module m(input a, output y);
  assign y = {32'h7fff_ffff{2'b01}};
endmodule
// ==== tests/refused/emit-rtlil/part_select_bound_not_constant.v
// --emit-rtlil: a part-select bound --emit-rtlil cannot fold to a constant.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1236
module m(input [3:0] a, input [1:0] i, output [1:0] y);
  assign y = a[i:0];
endmodule
// ==== tests/refused/emit-rtlil/indexed_width_not_constant.v
// --emit-rtlil: an indexed part-select width --emit-rtlil cannot fold to a constant.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1237
module m(input [3:0] a, input [1:0] i, output [1:0] y);
  assign y = a[0+:i];
endmodule
// ==== tests/refused/emit-rtlil/indexed_width_zero.v
// --emit-rtlil: an indexed part-select width that is zero or negative.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1238
module m(input [3:0] a, output y);
  assign y = a[0+:0];
endmodule
// ==== tests/refused/emit-rtlil/indexed_variable_base.v
// --emit-rtlil: an indexed part-select with a variable base.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1239
module m(input [3:0] a, input [1:0] i, output [1:0] y);
  assign y = a[i+:2];
endmodule
// ==== tests/refused/emit-rtlil/select_of_expression.v
// --emit-rtlil: a select of something that is not a declared name.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1240
module m(input [3:0] a, output y);
  assign y = {a, a}[0];
endmodule
// ==== tests/refused/emit-rtlil/select_of_parameter.v
// --emit-rtlil: a select of a parameter.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1241
module m(input a, output y);
  parameter [3:0] P = 4'b1010;
  assign y = P[1];
endmodule
// ==== tests/refused/emit-rtlil/variable_bit_select_ascending.v
// --emit-rtlil: a variable bit select of an ascending vector.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1242
module m(input [0:3] a, input [1:0] i, output y);
  assign y = a[i];
endmodule
// ==== tests/refused/emit-rtlil/constant_select_out_of_range.v
// --emit-rtlil: a constant select outside the declared range.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1243
module m(input [3:0] a, output y);
  assign y = a[7];
endmodule
// ==== tests/refused/emit-rtlil/target_hierarchical_name.v
// --emit-rtlil: an assignment target that is not a declared name.
//! lrm A.8.5
//! reject E1244
module c;
  reg r;
endmodule
module m(input clk);
  c u();
  always @(posedge clk) u.r <= 1'b0;
endmodule
// ==== tests/refused/emit-rtlil/target_not_a_name.v
// --emit-rtlil: an assignment target that is not a name, a select or a concatenation.
//! lrm A.8.5
//! reject E1245
module m(input a, output y);
  assign f(y) = a;
endmodule
// ==== tests/refused/emit-rtlil/assignment_to_parameter.v
// --emit-rtlil: an assignment to a parameter.
//! inherited IEEE 1364-2005 4.10
//! reject E1246
module m(input clk, output reg q);
  parameter P = 1;
  always @(posedge clk) P <= 0;
endmodule
// ==== tests/refused/emit-rtlil/procedural_assignment_to_net.v
// --emit-rtlil: a procedural assignment to a net.
//! inherited IEEE 1364-2005 9.2
//! reject E1247
module m(input clk, output q);
  always @(posedge clk) q <= 1'b0;
endmodule
// ==== tests/refused/emit-rtlil/target_select_of_select.v
// --emit-rtlil: a select of a select as an assignment target.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1248
module m(input clk);
  reg [3:0] r;
  always @(posedge clk) r[1][0] <= 1'b0;
endmodule
// ==== tests/refused/emit-rtlil/target_indexed_part_select.v
// --emit-rtlil: an indexed part-select as an assignment target.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1249
module m(input clk);
  reg [3:0] r;
  always @(posedge clk) r[0+:2] <= 2'b0;
endmodule
// ==== tests/refused/emit-rtlil/target_variable_bit_select.v
// --emit-rtlil: a variable bit select as an assignment target.
//! inherited IEEE 1364-2005 5.2.1
//! reject E1250
module m(input clk, input [1:0] i);
  reg [3:0] r;
  always @(posedge clk) r[i] <= 1'b0;
endmodule
// ==== tests/refused/emit-rtlil/initial_not_assignments.v
// --emit-rtlil: an initial block that is not constant assignments.
//! inherited IEEE 1364-2005 9.9.1
//! reject E1251
module m(input clk, output reg q);
  initial $display("x");
  always @(posedge clk) q <= ~q;
endmodule
// ==== tests/refused/emit-rtlil/initial_timed_assignment.v
// --emit-rtlil: an initial assignment with a delay or event control.
//! inherited IEEE 1364-2005 9.9.1
//! reject E1252
module m(input clk, output reg q);
  initial q = #1 1'b0;
  always @(posedge clk) q <= ~q;
endmodule
// ==== tests/refused/emit-rtlil/initial_assignment_to_select.v
// --emit-rtlil: an initial assignment to a select.
//! inherited IEEE 1364-2005 9.9.1
//! reject E1253
module m(input clk);
  reg [3:0] r;
  initial r[0] = 1'b0;
  always @(posedge clk) r <= ~r;
endmodule
// ==== tests/refused/emit-rtlil/initial_value_not_constant.v
// --emit-rtlil: an initial value --emit-rtlil cannot fold to a constant.
//! inherited IEEE 1364-2005 9.9.1
//! reject E1254
module m(input clk, input a, output reg q);
  initial q = a;
  always @(posedge clk) q <= ~q;
endmodule
// ==== tests/refused/emit-rtlil/block_local_declarations.v
// --emit-rtlil: a block with local declarations.
//! inherited IEEE 1364-2005 9.8
//! reject E1255
module m(input clk, output reg q);
  always @(posedge clk) begin : b
    reg t;
    q <= ~q;
  end
endmodule
// ==== tests/refused/emit-rtlil/fork_join.v
// --emit-rtlil: a fork-join block --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 9.8.2
//! reject E1256
module m(input clk, output reg q);
  always @(posedge clk) fork q <= ~q; join
endmodule
// ==== tests/refused/emit-rtlil/always_without_event_control.v
// --emit-rtlil: an always block without an event control.
//! inherited IEEE 1364-2005 9.9.2
//! reject E1257
module m(input clk, output reg q);
  always q = ~q;
endmodule
// ==== tests/refused/emit-rtlil/always_delay_control.v
// --emit-rtlil: an always block that waits on a delay or a level.
//! inherited IEEE 1364-2005 9.7
//! reject E1258
module m(input clk, output reg q);
  always #1 q = ~q;
endmodule
// ==== tests/refused/emit-rtlil/mixed_edges_and_levels.v
// --emit-rtlil: an event control mixing edges and levels.
//! inherited IEEE 1364-2005 9.7.2
//! reject E1259
module m(input clk, input a, output reg q);
  always @(posedge clk or a) q <= a;
endmodule
// ==== tests/refused/emit-rtlil/intra_assignment_delay.v
// --emit-rtlil: an intra-assignment delay or event control.
//! inherited IEEE 1364-2005 9.7.7
//! reject E1260
module m(input clk, output reg q);
  always @(posedge clk) q <= #1 ~q;
endmodule
// ==== tests/refused/emit-rtlil/procedural_continuous_assign.v
// --emit-rtlil: a procedural continuous assignment.
//! inherited IEEE 1364-2005 9.3
//! reject E1261
module m(input clk, output reg q);
  always @(posedge clk) assign q = 1'b0;
endmodule
// ==== tests/refused/emit-rtlil/casez.v
// --emit-rtlil: a casex or casez --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 9.5.1
//! reject E1262
module m(input clk, input [1:0] a, output reg q);
  always @(posedge clk) casez (a) 2'b1?: q <= 1'b1; default: q <= 1'b0; endcase
endmodule
// ==== tests/refused/emit-rtlil/loop.v
// --emit-rtlil: a loop --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 9.6
//! reject E1263
module m(input clk, output reg [3:0] q);
  integer i;
  always @(posedge clk) for (i = 0; i < 4; i = i + 1) q[i] <= 1'b0;
endmodule
// ==== tests/refused/emit-rtlil/nested_event_control.v
// --emit-rtlil: a nested event or delay control.
//! inherited IEEE 1364-2005 9.7
//! reject E1264
module m(input clk, output reg q);
  always @(posedge clk) begin @(posedge clk); q <= ~q; end
endmodule
// ==== tests/refused/emit-rtlil/event_trigger.v
// --emit-rtlil: an event trigger --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 9.7.3
//! reject E1265
module m(input clk, output reg q);
  always @(posedge clk) begin -> ev; q <= ~q; end
endmodule
// ==== tests/refused/emit-rtlil/disable.v
// --emit-rtlil: a disable statement --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 10.3
//! reject E1266
module m(input clk, output reg q);
  always @(posedge clk) begin : b q <= ~q; disable b; end
endmodule
// ==== tests/refused/emit-rtlil/jump.v
// --emit-rtlil: a jump statement --emit-rtlil does not lower.
//! lrm A.6.5
//! reject E1267
module m(input clk, output reg q);
  always @(posedge clk) begin q <= ~q; return; end
endmodule
// ==== tests/refused/emit-rtlil/contribution.v
// --emit-rtlil: an analog contribution --emit-rtlil does not lower.
//! lrm 5.6
//! reject E1268
module m(input clk, output reg q);
  always @(posedge clk) V(q) <+ 1.0;
endmodule
// ==== tests/refused/emit-rtlil/gate_array.v
// --emit-rtlil: an array of gate instances --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 7.1.5
//! reject E1269
module m(input [1:0] a, output [1:0] y);
  not g [1:0] (y, a);
endmodule
// ==== tests/refused/emit-rtlil/instance_array.v
// --emit-rtlil: an array of module instances --emit-rtlil does not lower.
//! inherited IEEE 1364-2005 12.1.2
//! reject E1270
module c(input a);
endmodule
module m(input [1:0] a);
  c u [1:0] (a);
endmodule
// ==== tests/refused/emit-rtlil/ordered_override_of_undeclared_module.v
// --emit-rtlil: an ordered parameter override of a module this source does not declare.
//! inherited IEEE 1364-2005 12.2.2.1
//! reject E1271
module m(input a);
  ext #(1) u(a);
endmodule
// ==== tests/refused/emit-rtlil/too_many_ordered_overrides.v
// --emit-rtlil: more ordered parameter overrides than the module declares.
//! inherited IEEE 1364-2005 12.2.2.1
//! reject E1272
module c(input a);
  parameter P = 1;
endmodule
module m(input a);
  c #(1, 2) u(a);
endmodule
// ==== tests/refused/emit-rtlil/override_not_integer.v
// --emit-rtlil: a parameter override --emit-rtlil cannot fold to an integer.
//! inherited IEEE 1364-2005 12.2.2
//! reject E1273
module c(input a);
  parameter P = 1;
endmodule
module m(input a);
  c #(.P(1.5)) u(a);
endmodule
// ==== tests/refused/emit-rtlil/ordered_ports_of_undeclared_module.v
// --emit-rtlil: an ordered port connection to a module this source does not declare.
//! inherited IEEE 1364-2005 12.3.6
//! reject E1274
module m(input a);
  ext u(a);
endmodule
// ==== tests/refused/emit-rtlil/constant_wider_than_fold_limit.v
// --emit-rtlil: a constant wider than --emit-rtlil's fold limit.
//! reject E1275
module m(input a, output y);
  parameter P = {1048577{1'b1}} == 0;
  assign y = P;
endmodule
// ==== tests/refused/emit-rtlil/concatenation_too_wide.v
// --emit-rtlil: a concatenation wider than --emit-rtlil's constant limit.
//! inherited IEEE 1364-2005 5.1.14
//! reject E1278
module m(input a, output y);
  wire [16777215:0] w = {16777216{a}};
  assign y = ^{w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w, w};
endmodule
````
