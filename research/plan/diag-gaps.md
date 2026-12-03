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
| DG7 | 31 shared fixtures that demand refusal of legal source: flip or re-kind | | | | 31 | | | | **31** | M | today, user's push |
| DG8 | 71 fixtures cite beside their rule's clause: citation lines | | | | | 71 | | | **71** | M | after DG3, user's push |
| DG9 | 17 codes only the old pipeline raises and no fixture names: port or retire | | 10 | 7 | | | | | **17** | L | before C4 |
| DG10 | the splits (E1100 and 18 coarse codes) | | | | 183 | 92 | 2 | | **277** | L | **after C6b** |
| | **total** | 29 | 36 | 78 | 253 | 285 | 44 | 1 | **726** | | |

449 lines can start today (DG1-DG9); 277 wait for the switch (DG10 = `finish.md`'s B3; its
count is 277, not 274, because DG3 moves three lines in). `tools/vera.xfail`: 0 entries.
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
- **35 have none**, so no oracle anywhere asks for them: DG9 decides each (port + fixture, or
  retire). 24 hold a line today (`untested` 11, `unlisted` 13); 11 hold none and would arrive
  as new `dead` lines at C4: E1016 E1019 E1020 E1021 E1022 E1235 E1275 E1276 E1277 E1278
  W1050.
- E0216, E0217 and E0231 look raised on the new side only because `lib/std/vams/Ast/test.zig:25`
  spells them in a file-scope table. DG1 skips test roots, so they count as not raised.

### F. Codes that need a fixture (114 lines today)

| where the fixture goes | codes | card |
|---|---|---|
| shared suite, an existing fixture gains the code on its directive | E0402 E0431 E0530 E0708 W1150 W1156 W1199 | DG4 |
| shared suite, a new fixture (texts in the card, VERIFIED on both drivers) | E0147 E0152 E0245 E0250 E0374 E0375 E0486 W1151 W1160; E0153 (HYPOTHESIS) | DG4 |
| VerA's own `tests/refused/` (no submodule push) | the 77 `--emit-rtlil` refusals | DG5 |
| shared suite, `//! warn` on a positive fixture, or an xfailed positive | E0437 E0706 E0823 E1103 E1104 W0252 W1051 W1105 | DG6 |

### U. Codes that cannot be reached (DG9 retires them)

| code | why no source reaches it | status |
|---|---|---|
| E0132 `8'h;` | the tokenizer refuses a base with no digit first (E0209, both drivers) | VERIFIED by probe; old site `lib/frontend/parser/literal.zig` `error.MissingDigits` |
| E0307 array with no dimensions | `real a[];` is a parse error (E0209); `dimsBounds` is only called with `dims.len != 0` | VERIFIED by probe |
| E0306 select of a non-name as a net | `V((n)[0])` is a parse error (E0208) | VERIFIED by probe, one form |
| E0231 hierarchical index not constant | `u[i].x` is E0207 (old) / E0512 (new) | VERIFIED by probe, one form |
| E0433 non-constant `initial` assignment | 11 probes (variable, array element, `$random`, probe, timed, local declaration, system task) compile on both drivers: every such body makes the module mixed first | HYPOTHESIS; DG9 names the one read that settles it |
| E1101 `--two-state` | the new driver has no 2-state mode (`--two-state` → usage error, exit 2) | VERIFIED |
| E1271, E1274 rtlil: ordered override/ports of an undeclared module | the new front end refuses an undeclared module first (E1100) | VERIFIED |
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

### DG7 — 31 shared fixtures demand that every tool refuse legal source (31 `misuse` lines, +2 from DG3) · M · submodule patch · depends on DG5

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
| E0205 (`unsup`, A.1.4) | 3 | `ch06_hierarchy/paramset_misspelled_item_rejected.va`, `ch06_hierarchy/recover_to_paramset_after_error.va`, `verilog/08_udp/definition_inside_module_rejected.v` | all three sources are illegal (a misspelled item, a UDP inside a module: IEEE 8.1 "outside modules"); E0205 is two rules in one code (diagcodes D5) | wait for DG10's E0205 split; lines stay until then (count them in DG10 if the lead prefers) |
| E0146 (`unsup`, IEEE 28) | 2 | `verilog/28_protected_envelopes/protect_{decryption,encryption}_envelope_rejected.v` | 28.2 obliges decryption; VerA decrypts since E0152/E0153 exist. Question: does `vera --run` still raise E0146 on the first file? (run it.) If no: the fixture is stale, delete its `reject` and record its transcript; if yes for encryption only: 28.2:2 obliges only tools "that perform envelope encryption" → M | per answer |
| E0235 (`unsup`, 6.6.2) | 1 | `ch05_analog_behavior/event_trigger_global_event_rejected.va` | 5.10.2:1002 "The user model cannot generate these events" is a prohibition | K: `rule`, `AMS-5.10.2a` (std ams, clause 5.10.2) |
| E0828 (`limit`), E1011 (`limit`), E1014 (`limit`) | 3 | `ch09_system_tasks/format_field_past_its_limit_rejected.va`, `…/sformat_runtime_width_past_its_row_rejected.va`, `…/reserved_system_function_name_rejected.va` | an engine capacity is no LRM rule | M |
| E0929 (`unsup`, 7.8.4), E0829 (`unsup`, 9.2), E1147 (`unsup`, IEEE 15.5), E1102 (`unsup`, IEEE 17.2.10) | 4 | `verilog-ams/ch07_mixed_signal/prim_connect_vector_terminal_rejected.va`, `verilog-ams/digital/vams_digital_temperature_refused.v`, `verilog/15_timing_checks/notifier_net_rejected.v`, `verilog/17_system_tasks/sdf_annotate_rejected.v` | each needs one reading: is the construct legal under the cited clause? (`ledger --show 7.8.4`, `9.2`; `--std V2005 --show 15.5`, `17.2.10`.) `notifier_net_rejected.v`: IEEE 15.5.1 makes the notifier "a reg" → K (`rule`); `$sdf_annotate` is legal → P | per reading; default P |
| E0515 (after DG3: `unsup`) | 2 | `ch04_expressions/{ddt,idt}_abstol_dynamic_rejected.va` | 4.5.14: a dynamic expression in a constant slot is sampled | P |

**Oracle.** The LRM sentence named in the ruling; `conform` treats a positive fixture the same
for every tool, which is the point of the gate.

**Red first.** For a P flip: with the `reject` line gone and no xfail line, `suite` FAILs the
file by name; with the line, XFAIL. For an M move: the file under `tests/refused/lint/` with
its code changed → `BAD`.

**Commands.** `suite -- <substring>`, `conformance` (XFAIL names added, moved names gone:
compare the name lists, `tools/conformance.py`), `tools/refused.py`, the common ones. List: 28
lines out in this card (31 + 2 − 3 E0205 − up to 2 E0146 pending its answer).

**Traps.** `diff-comp`/`diff-lower` list these paths: a moved or renamed fixture leaves a
stale `comp.xfail`/`lower.xfail` line, which fails as an XPASS: delete those lines in the same
VerA commit (grep the old path in `tests/differential/*.xfail`). `external/expectations.tsv`
is not involved. E0528, E0893, E0828, E1014 are raised only by the old pipeline today: their
moved fixtures run on the product driver, so they hold until C2 and then need the port
(lowering planners) or a `KNOWN` row.

