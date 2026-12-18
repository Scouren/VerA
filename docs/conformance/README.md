# Conformance: vamsc against the VAMS Conformance Suite

Where vamsc stands on the [VAMS Conformance Suite](https://github.com/OpenFAT/VAMS-Conformance-Suite),
the yardstick for Verilog (IEEE 1364-2005), Verilog-A and Verilog-AMS (LRM 2023), and what to build next.

**State (suite `c7be64c`): see [the score](#baseline-score), generated from `baseline.tsv`.** Legal fixtures
are executed: `vamsc --run` (the reference runner, `src/run/`; README.md, "A testbench directive") runs the testbench in a
fixture's `//!` lines and its transcript is judged the way the suite's harness judges it. A `pass` therefore
means what it means in the suite's own report.

| vamsc | Verilog-A | Verilog | Verilog-AMS | what changed |
|---|---:|---:|---:|---|
| `ff87768` (first baseline, 2026-12-17) | 0 / 2065 | 0 / 1274 | 0 / 739 | compile only: nothing could print, so nothing could pass |
| `e3a2377` + the run judge | 293 / 2065 | 0 / 1274 | 30 / 739 | system tasks, the reference interpreter and runner, `run.py` executes and judges |

| File | |
|---|---|
| `baseline.tsv` | one line per fixture: `path language clause expected got verdict code stage message feature blockers detail` |
| `gaps.tsv` | every gap group of the gap list, the small ones included |
| `tools/conformance/run.py` | the runner |
| `tools/conformance/report.py` | `baseline.tsv` to the generated part of this file and `gaps.tsv` |
| `tools/conformance/selftest.py` | the judge checked against a scripted fake compiler |

## Run it

    cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j2
    SUITE=/path/to/vams-conformance-suite

    python3 tools/conformance/run.py --vamsc build/vamsc --suite $SUITE --tsv out.tsv      # everything, about a minute on 2 cores
    python3 tools/conformance/run.py --vamsc build/vamsc --suite $SUITE --filter ch04_expressions
    python3 tools/conformance/run.py --vamsc build/vamsc --suite $SUITE --tsv out.tsv \
            --compare docs/conformance/baseline.tsv        # verdict changes by fixture name; exit 1 on a regression

    python3 tools/conformance/selftest.py                  # after any change to run.py or report.py

To move the baseline after a compiler change, review the `--compare` output, then:

    python3 tools/conformance/run.py --vamsc build/vamsc --suite $SUITE --tsv docs/conformance/baseline.tsv
    python3 tools/conformance/report.py docs/conformance/baseline.tsv --update docs/conformance/README.md --gaps docs/conformance/gaps.tsv

Options: `--jobs N` (default: all cores), `--timeout S` per vamsc invocation (default 60; the suite's own
harness uses 120), `--mem-mib N` address-space limit per invocation (default 4096), `--stdlib DIR` (default
`<vamsc>/../stdlib`), `--no-emit` (skip the code-generation step), `--no-run` (compile only). Python 3 standard library only. The suite
is only read; vamsc runs in a scratch directory. Two runs of the same compiler write the same bytes.

Compare runs by fixture **name**, never by count: a count can stay put while one case is fixed and another
breaks. That is what `--compare` does.

## How the suite says what it expects

Read from `harness/conform.c`, the suite's `README.md`, `tools/*.conf`, `tools/report.py`, `tools/coverage.py`
and VerA's `docs/using/testbenches.md`.

**Layout.** `tests/<language>/<chapter>/<fixture>`. The language is the directory, not the extension:
`tests/verilog` (IEEE 1364-2005 by clause, `03_lexical_conventions` ... `A_formal_syntax`, `pli`),
`tests/verilog-a` (the Annex C analog subset; chapters follow the LRM, `ch03_data_types` ...),
`tests/verilog-ams` (anything Annex C excludes: digital, `wreal`, connect modules, VPI; its files are mostly
`.va` too), `tests/spice` (Annex E, judged in a Verilog-AMS compiler), `tests/netlist` (SPICE decks for a
simulator, not a compiler), `tests/include` (`check.vh`, `erfc.vh`; never tests). A `.c` file is a VPI
application, a `.sp` file a deck, wherever they are filed. `external/*.manifest` list upstream suites
(ivtest, sv-tests, ISP RAS, OpenVAF, gnucap, VA-Models, ngspice) kept as git submodules.

**A test** is a `.va/.vams/.v/.c/.sp` with at least one `//!` line, or with a `<stem>.expected.txt` or
`<stem>.expected.json` beside it. Fixtures have no prelude: they `` `include "disciplines.vams" `` and
`constants.vams` themselves (usually through `check.vh`), so the tool must supply Annex D's headers.

| In the fixture | Meaning | Who reads it |
|---|---|---|
| `//! lrm 4.5.7`, `//! lrm 4.5.7:2` | the LRM clause, or the clause's n-th normative sentence (`spec/vams.tsv`) | coverage only |
| `//! inherited IEEE 1364-2005 9.7.4` | the 1364 clause (`spec/ieee1364.tsv`, headings) | coverage only |
| `//! lrm-reject ...`, `//! inherited-reject ...` | the clause whose prohibition a rejection test checks | coverage only |
| `//! reject NOTE`, `//! reject-only NOTE` | **illegal input**: the tool must refuse it with a diagnostic (exit 1..125; a crash or timeout fails). NOTE is VerA's error code (`E0361`) or a piece of VerA's message; the harness does not match it | harness |
| `//! neighbour FILE` | the legal twin of a rejection test: the same source without the mistake | nobody (run.py uses it) |
| `//! reject-run NOTE` | compiles; the **run** must fail | harness |
| `//! exit N`, `//! exit any`, `//! checks N`, `//! stdout TEXT`, `//! diagnostic`, `//! expect stdout GOLD`, `//! expect vcd OUT == GOLD` | what the run must exit with and print | harness |
| `<stem>.expected.txt`, `<stem>.expected.stderr.txt` | the run's stdout, byte for byte; text its stderr must contain | harness |
| `` `CHECK(name, got, want, tol) `` and `CHECKR/CHECKX/CHECKI/CHECKEQ` (`check.vh`) | **numeric expectation**: a `$strobe` that prints `name got=G want=W ok=1\|0`. No line may say `ok=0`, at least one `ok=` must print | harness |
| `//! bias V(a) = v`, `param`, `temp`, `sweep`, `psweep`, `solve`, `time`, `wave`, `analysis`, `noise`, `acdyn`, `spice`, ... | the testbench: the operating points at which the tool must evaluate the model so that the `$strobe`s run (VerA's `--run` vocabulary) | the tool |
| `//@ files A.v B.v`, `//@ std 1364-2001`, `//@ libmap`, `//@ liblist`, `//@ protect-keys`, `//@ negative-timing` | how to invoke the tool: more sources, the keyword set, clause 13 libraries, clause 28 keys | the tool, through `CONFORM_*` variables |
| `<deck>.expected.json` | a SPICE deck's oracle: plots, columns, tolerances | `tools/rawcheck.py` |

**Kinds of test.** A fixture with only citation lines is an *accept* test (compiling decides it). `reject`
makes it a *reject* test. Anything else (a testbench directive, a `CHECK`, an `.expected.txt`) makes it a
*run* test. **This suite's `tests/` tree has no accept-only fixture**: all 2,580 legal fixtures vamsc can be
given are run tests (2,593 with the 13 `reject-run` ones). Accept-only tests exist only in the external
manifests (`want` = `compile`: 609 rows).

**The harness and a tool adapter.** `conform -t tools/<tool>.conf PATH...` runs each test in its own scratch
directory. A config is lines `stage.language = shell command`, stages `compile` and `run`, languages
`verilog`, `verilog-a`, `verilog-ams`, `spice`, `vpi`, `netlist`. The command gets `CONFORM_SRC`,
`CONFORM_DIR`, `CONFORM_INCLUDE` (`tests/include`), `CONFORM_WORK`, `CONFORM_FILES`, `CONFORM_STD` and so on.
Exit 77 means "cannot express this test" (SKIP). With a `compile` stage only, a run test that compiles is
reported *compile-only*, not passed. An adapter for vamsc therefore needs: a compile command per language
(`vamsc -x <lang> -I "$CONFORM_INCLUDE" -I "$CONFORM_DIR" -I stdlib "$CONFORM_SRC" $CONFORM_FILES`), and,
to pass anything legal, a run command that executes the testbench directives and prints the `$strobe` lines.

**Scores.** `tools/report.py`: per language, passed / every test of the language; a skip counts against the
tool. A file test's language is its directory (`tests/spice` counts as Verilog-AMS, a `.sp` as SPICE); a
manifest row's is its first column. With the manifests the denominators are Verilog 3,585, Verilog-A 2,403,
Verilog-AMS 753; `tests/` alone, which is what is measured here, has 1,274, 2,065 and 739.
`tools/coverage.py` judges per rule instead: a rule of `spec/*.tsv` is supported when every test citing it passes.

## How run.py judges

For every fixture, found and read exactly as `conform` does:

    vamsc -x <verilog|verilog-a|verilog-ams> -I $SUITE/tests/include -I <fixture dir> -I stdlib \
          --error-format=json --verify-each -j 1 <fixture> [<//@ files>...]

When that exits 0 the fixture is compiled once more with `--emit=lib -O0 -o <scratch>/libfixture.a` (the first
run stops before code generation), and it is **executed**:

    vamsc -x <language> -I ... --run <fixture> [<//@ files>...]        (in a scratch directory, stderr merged
                                                                       into stdout for the analog languages)

The run is the tool adapter the suite's `tools/vera.conf` describes for VerA: one `run` stage per language.
Its exit status and transcript are judged by a transcription of `conform.c`'s `run_test` and `judge_output`:
the status must be the one `//! exit` names (0 by default, any 1..125 for `reject-run`), the transcript must
hold no `ok=0`, at least one `ok=` where the source has self-checks, exactly `//! checks N` of them, every
`//! stdout` text and the bytes of `<stem>.expected.txt`. `tests/spice` is compiled as Verilog-AMS. "Nothing
to generate code for" (`VA0904`) is not held against a fixture.

| Verdict | When |
|---|---|
| `pass` | a run fixture compiles and its run meets every expectation the fixture states, at least one of which is evidence (an `ok=` line, a transcript, a named text, a named non-zero exit status); or a `reject-run` fixture compiles and its run ends with a diagnosed failure; or an accept-only fixture compiles; or a reject fixture is refused with a diagnostic (exit 1..125) **and** a legal twin it names with `//! neighbour` compiles, so the refusal is caused by what differs between the two, **and** the first diagnostic is not "not implemented" (`VA0208`, `VA0902`) or a missing file |
| `accepted-unverified` | a run fixture compiles but nothing was judged: the runner ended with status 77 ("cannot express this testbench": a directive or a construct it lacks, named in `detail`), or the fixture gives nothing to judge but an exit status of 0. The suite counts the first as a skip; neither is a pass |
| `rejected-unverified` | a reject fixture is refused, but nothing ties the refusal to the rule: no twin is named, the twin is refused too, or vamsc says "not implemented". The suite's own harness would count this a pass; it is not one. Also: a reject fixture the compiler accepts and only the run refuses, unless its twin passes its own run |
| `fail` | legal input refused; illegal input accepted; a `reject-run` fixture refused at compile time; a run that does not meet the fixture's expectation (`detail` says which: `run: 2 of 5 assertion(s) reported ok=0`) |
| `crash` | a signal, `internal compiler error`, IR verification or code generation failure (`VA0901`, `VA0903`), in any of the three steps |
| `timeout` | no result within `--timeout` |
| `unsupported` | a VPI application (`.c`, and the design it names) or a SPICE deck (`.sp`): not an input vamsc takes. Counted against the score, as the suite counts a skip |

A `pass` on a reject fixture shows that vamsc refuses what differs from the legal twin; it does not show
that vamsc names the right rule. `tools/conformance/selftest.py` drives the runner with a fake compiler
through every row of this table.

**What a pass does and does not cover.** The transcript comes from the reference interpreter
(`AmirMachine`), not from generated machine code. Where the back end cannot compile a module yet, `detail`
says so (`emit: back end gap (VA0902): ...`); the verdict is the reference run's either way. Comparing a
built executable with the same transcript is the back end's test, not yet part of this judge.

**Not checked, and why.**

* *Testbench directives the runner lacks.* `noise`, `acstim`, `acdyn`, `qsite`, `seed`, `meta`, `abstol`,
  `limit`, `display`, `spice` and `discipline-resolution` each assert something about the model or change how
  it is built. A fixture that uses one ends with status 77 and is `accepted-unverified`, never a pass.
* *Digital transcripts.* 745 of the 786 legal Verilog fixtures are judged against `<stem>.expected.txt`:
  the stdout of `$display` and its relatives under an event-driven simulation with time. `vamsc --run` has
  no digital simulator yet and ends with status 77 for a Verilog design.
* *The reason for a refusal.* `//! reject` notes are VerA's codes and message text; they cannot be matched
  against vamsc's. The legal twin stands in for them. A table from VerA's `E` codes to vamsc's `VA` codes
  would allow the stronger check (`research/vera_diagnostics.tsv` has the rule behind every `E` code).
* *`//@` lines other than `files`.* vamsc has no option for `std`, `libmap`, `liblist`, `protect-keys`,
  `negative-timing`; the 54 fixtures that use them are run without (noted in `detail`). `//@ files` sources
  are passed as further inputs, which vamsc compiles as separate units, so a module defined in another file
  is not found (`VA0501`).
* *`//! expect vcd`.* Not judged: a fixture that asks for it fails.

**Not run.**

* The external manifests: 2,771 rows (Verilog 2,311, Verilog-A 338, Verilog-AMS 14, SPICE 108). Their
  sources are git submodules that are empty in this checkout, and there is no network. run.py does not read
  manifests yet.
* 114 VPI applications and the 6 designs that run as one, and 1,110 SPICE decks: `unsupported`.

## VerA, the reference, on the same suite

VerA runs the suite through `conform` with one `run` stage per language (`vera --run`, or `--check` when only
compiling is judged), so its legal fixtures are executed and their `ok=` lines and transcripts judged.

| Source | Verilog | Verilog-A | Verilog-AMS |
|---|---|---|---|
| Suite `README.md`, measured 2026-12-15, VerA 0.23.0, `tests/` and manifests | 3585 / 3585 | 2402 / 2403 | 753 / 753 |
| VerA `CHANGELOG.md` at v0.23.0 (the same line on all 17 branches; an earlier suite revision) | 3611 / 3611 | 2452 / 2452 | 755 / 755 |
| **vamsc baseline, `tests/` only** | **0 / 1274** | **0 / 2065** | **0 / 739** |

Expected failures VerA still lists, by branch (entries per language; a line is one fixture):

| Branch | `tools/vera.xfail` (`conform`) | `tests/suite.xfail` (VerA's own fixture harness) | Other |
|---|---|---|---|
| `main` (v0.23.0, 2026-11-03) | 0 | 0 | |
| `transition-rm` (newest, 2026-12-06, re-architected compiler) | 3: Verilog-A 1, Verilog-AMS 2 | 16: Verilog-A 12, Verilog-AMS 4 | `tests/float.xfail` 244 (finiteness proofs, not conformance); `tools/diag_gaps.xfail` 390 (diagnostic-catalogue gates, not fixtures) |
| `lane-b` (2026-12-05) | 3: Verilog-A 1, Verilog-AMS 2 | 3 | `tests/differential/comp.xfail` 5 |
| `impl-mixed` (2026-12-04) | 3 | 3 | `tests/differential/comp.xfail` 327 (Verilog-A 213, Verilog-AMS 100, Annex E 14), `lower.xfail` 55 |
| `impl-perf-b` (2026-12-04) | 3 | 3 | `comp.xfail` 340, `lower.xfail` 57 |
| the other 12 branches | 0 on the three that sit at `main`'s code, 3 on the nine December ones | the same: 0 or 3 | |

The `tests/differential/*.xfail` files list fixtures on which a branch's new pipeline still differs from the
old one; they are not conformance failures. The three `conform` failures listed on `transition-rm` are
`verilog-ams/ch07_mixed_signal/digital_string_read_in_analog.va`,
`verilog-ams/ch07_mixed_signal/indexed_part_select_read_in_analog.va` and
`verilog-a/ch04_expressions/modulo_integer_parameter.va`. So the reference passes essentially everything, on
every branch; the suite is a complete target, and its fixtures are the specification of what "run" means.
The directive reference is `docs/using/testbenches.md` (identical on `main` and `transition-rm`).

<!-- generated:start -->
## Baseline score

One row per language as the suite's own report files a fixture (`tools/report.py`: by its directory under `tests/`, Annex E `tests/spice` with Verilog-AMS, a `.sp` deck under SPICE). `pass` is the only column that is a pass.

| language | total | pass | accepted-unverified | rejected-unverified | fail | crash | timeout | unsupported |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Verilog-A | 2065 | 1301 | 41 | 328 | 395 | 0 | 0 | 0 |
| Verilog | 1274 | 1074 | 0 | 88 | 70 | 0 | 0 | 42 |
| Verilog-AMS | 739 | 315 | 7 | 112 | 227 | 0 | 0 | 78 |
| SPICE | 1110 | 0 | 0 | 0 | 0 | 0 | 0 | 1110 |

By the directory a fixture is filed under, with VPI applications (`.c`) and SPICE decks (`.sp`) apart:

| suite language | total | pass | accepted-unverified | rejected-unverified | fail | crash | timeout | unsupported |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| netlist | 1110 | 0 | 0 | 0 | 0 | 0 | 0 | 1110 |
| spice | 91 | 66 | 7 | 7 | 11 | 0 | 0 | 0 |
| verilog | 1232 | 1074 | 0 | 88 | 70 | 0 | 0 | 0 |
| verilog-a | 2065 | 1301 | 41 | 328 | 395 | 0 | 0 | 0 |
| verilog-ams | 570 | 249 | 0 | 105 | 216 | 0 | 0 | 0 |
| vpi | 120 | 0 | 0 | 0 | 0 | 0 | 0 | 120 |

What the 3958 fixtures vamsc can be given expect, and what vamsc did:

| expected | fixtures | accepted | refused | crashed | timed out |
|---|---:|---:|---:|---:|---:|
| accept | 0 | 0 | 0 | 0 | 0 |
| run | 2580 | 2065 | 515 | 0 | 0 |
| reject | 1365 | 84 | 1281 | 0 | 0 |
| reject-run | 13 | 13 | 0 | 0 | 0 |

### By chapter

| chapter directory | total | pass | accepted-unverified | rejected-unverified | fail | crash | timeout | unsupported |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| spice/(top) | 91 | 66 | 7 | 7 | 11 | 0 | 0 | 0 |
| verilog-a/annex_a_syntax | 93 | 54 | 0 | 19 | 20 | 0 | 0 | 0 |
| verilog-a/annex_b_keywords | 30 | 6 | 0 | 19 | 5 | 0 | 0 | 0 |
| verilog-a/annex_c_analog_subset | 19 | 13 | 0 | 3 | 3 | 0 | 0 | 0 |
| verilog-a/annex_d_standard_definitions | 31 | 23 | 0 | 5 | 3 | 0 | 0 | 0 |
| verilog-a/annex_g_change_history | 26 | 16 | 0 | 6 | 4 | 0 | 0 | 0 |
| verilog-a/annex_h_glossary | 9 | 9 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-a/ch01_intro | 30 | 28 | 0 | 1 | 1 | 0 | 0 | 0 |
| verilog-a/ch02_lexical | 95 | 69 | 0 | 12 | 14 | 0 | 0 | 0 |
| verilog-a/ch03_data_types | 234 | 119 | 0 | 53 | 62 | 0 | 0 | 0 |
| verilog-a/ch04_expressions | 386 | 247 | 31 | 47 | 61 | 0 | 0 | 0 |
| verilog-a/ch05_analog_behavior | 263 | 185 | 1 | 33 | 44 | 0 | 0 | 0 |
| verilog-a/ch06_hierarchy | 288 | 204 | 5 | 43 | 36 | 0 | 0 | 0 |
| verilog-a/ch08_scheduling | 18 | 16 | 0 | 1 | 1 | 0 | 0 | 0 |
| verilog-a/ch09_system_tasks | 364 | 203 | 3 | 51 | 107 | 0 | 0 | 0 |
| verilog-a/ch10_directives | 112 | 46 | 1 | 35 | 30 | 0 | 0 | 0 |
| verilog-a/combined | 22 | 21 | 0 | 0 | 1 | 0 | 0 | 0 |
| verilog-a/exhaustive | 45 | 42 | 0 | 0 | 3 | 0 | 0 | 0 |
| verilog-ams/annex_a_syntax | 73 | 37 | 0 | 16 | 20 | 0 | 0 | 0 |
| verilog-ams/annex_b_keywords | 6 | 1 | 0 | 5 | 0 | 0 | 0 | 0 |
| verilog-ams/annex_c_analog_subset | 22 | 8 | 0 | 5 | 9 | 0 | 0 | 0 |
| verilog-ams/annex_f_resolution | 24 | 13 | 0 | 2 | 9 | 0 | 0 | 0 |
| verilog-ams/annex_g_change_history | 1 | 1 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-ams/ch01_intro | 2 | 2 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-ams/ch02_lexical | 10 | 4 | 0 | 4 | 2 | 0 | 0 | 0 |
| verilog-ams/ch03_data_types | 15 | 6 | 0 | 3 | 6 | 0 | 0 | 0 |
| verilog-ams/ch04_expressions | 7 | 3 | 0 | 3 | 1 | 0 | 0 | 0 |
| verilog-ams/ch05_analog_behavior | 29 | 5 | 0 | 8 | 16 | 0 | 0 | 0 |
| verilog-ams/ch06_hierarchy | 14 | 3 | 0 | 4 | 7 | 0 | 0 | 0 |
| verilog-ams/ch07_mixed_signal | 213 | 106 | 0 | 33 | 74 | 0 | 0 | 0 |
| verilog-ams/ch08_scheduling | 23 | 12 | 0 | 0 | 11 | 0 | 0 | 0 |
| verilog-ams/ch09_system_tasks | 48 | 8 | 0 | 10 | 30 | 0 | 0 | 0 |
| verilog-ams/ch10_directives | 19 | 6 | 0 | 3 | 10 | 0 | 0 | 0 |
| verilog-ams/ch11_vpi | 58 | 25 | 0 | 2 | 2 | 0 | 0 | 29 |
| verilog-ams/ch12_vpi_routines | 60 | 0 | 0 | 1 | 10 | 0 | 0 | 49 |
| verilog-ams/digital | 24 | 9 | 0 | 6 | 9 | 0 | 0 | 0 |
| verilog/03_lexical_conventions | 60 | 57 | 0 | 3 | 0 | 0 | 0 | 0 |
| verilog/04_data_types | 73 | 63 | 0 | 9 | 1 | 0 | 0 | 0 |
| verilog/05_expressions | 74 | 71 | 0 | 3 | 0 | 0 | 0 | 0 |
| verilog/06_assignments | 41 | 38 | 0 | 3 | 0 | 0 | 0 | 0 |
| verilog/07_gate_switch_level | 69 | 60 | 0 | 4 | 5 | 0 | 0 | 0 |
| verilog/08_udp | 47 | 43 | 0 | 4 | 0 | 0 | 0 | 0 |
| verilog/09_behavioral_modeling | 102 | 94 | 0 | 4 | 4 | 0 | 0 | 0 |
| verilog/10_tasks_functions | 68 | 58 | 0 | 6 | 4 | 0 | 0 | 0 |
| verilog/11_scheduling | 15 | 15 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/12_hierarchy | 123 | 99 | 0 | 19 | 5 | 0 | 0 | 0 |
| verilog/13_configuration | 46 | 29 | 0 | 1 | 16 | 0 | 0 | 0 |
| verilog/14_specify_blocks | 41 | 35 | 0 | 2 | 4 | 0 | 0 | 0 |
| verilog/15_timing_checks | 39 | 35 | 0 | 1 | 3 | 0 | 0 | 0 |
| verilog/16_sdf | 7 | 0 | 0 | 0 | 7 | 0 | 0 | 0 |
| verilog/17_system_tasks | 181 | 172 | 0 | 9 | 0 | 0 | 0 | 0 |
| verilog/18_vcd | 34 | 20 | 0 | 10 | 4 | 0 | 0 | 0 |
| verilog/19_compiler_directives | 56 | 51 | 0 | 2 | 3 | 0 | 0 | 0 |
| verilog/28_protected_envelopes | 20 | 5 | 0 | 5 | 10 | 0 | 0 | 0 |
| verilog/A_formal_syntax | 133 | 126 | 0 | 3 | 4 | 0 | 0 | 0 |
| verilog/B_keywords | 3 | 3 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/pli | 42 | 0 | 0 | 0 | 0 | 0 | 0 | 42 |

## Bugs to fix first: crashes, hangs and internal errors

None: vamsc neither crashed, hung nor reported an internal error on any fixture.

## The gap list

Legal fixtures vamsc refused, grouped by the feature its **first** diagnostic stands for, most fixtures first. `legal` counts the legal fixtures; `+reject` counts the `//! reject` fixtures refused at the same gap (they are `rejected-unverified`: refused, but for the gap, not for the rule they test). A fixture is counted once, under its first diagnostic, so a group's count is the number of fixtures that get *past this point* when the feature lands, not the number that then pass: most need more than one feature. Groups under 3 fixtures are in `gaps.tsv` only.

### All three languages: the largest groups

| # | legal | +reject | missing feature | Verilog-A | Verilog | Verilog-AMS |
|---:|---:|---:|---|---:|---:|---:|
| 1 | 83 | 51 | VA0902 this construct (`<id>`) is not implemented yet | 44 + 30 | - | 39 + 21 |
| 2 | 78 | 36 | built-in functions, analog operators and system functions vamsc does not know (`$limit`, `absdelay`, `transition`, ...) | 70 + 30 | 1 + 0 | 7 + 6 |
| 3 | 31 | 12 | `initial` where vamsc does not have it (analog `initial` blocks; `initial` in Verilog-A/AMS files) | 2 + 0 | - | 29 + 12 |
| 4 | 17 | 12 | `aliasparam` | 17 + 12 | - | - |
| 5 | 19 | 4 | VA0318 event function `absdelta` is not allowed in an analog block | - | - | 19 + 4 |
| 6 | 18 | 2 | VA0301 redefinition of name `<id>` | 2 + 0 | - | 16 + 2 |
| 7 | 9 | 7 | VA0313 net `<id>` has no discipline | 4 + 4 | - | 5 + 3 |
| 8 | 12 | 3 | VA0201 expected an attribute name, found keyword `units`  [in a statement starting with `(`] | 12 + 3 | - | - |
| 9 | 10 | 5 | VA0800 a protected envelope (IEEE <n>-<n> clause <n>) is not supported by the digital simulator yet | - | 10 + 5 | - |
| 10 | 11 | 3 | named port connections, ordered parameter overrides and hierarchical names (`u (.p(a))`, `#(1, 2)`, `u.v.b`) | 4 + 2 | - | 7 + 1 |
| 11 | 11 | 0 | VA0201 expected `)`, found `.`  [in a statement starting with `<macro>`] | 9 + 0 | - | 2 + 0 |
| 12 | 7 | 4 | VA0201 expected `<+`, `=` or `<=`, found `:`  [in a statement starting with `<id>`] | 7 + 4 | - | - |
| 13 | 4 | 7 | VA0600 unknown system task `<id>` | 4 + 7 | - | - |
| 14 | 4 | 7 | VA0800 the system task `$dumpports` is not supported by the digital simulator yet | - | 4 + 7 | - |
| 15 | 6 | 4 | VA1300 a part-select or concatenation as a port connection is not supported in an analog hierarchy yet | 6 + 4 | - | - |
| 16 | 8 | 2 | net declarations with an assignment, delay, strength or initial value (`wire w = a;`, `wire #5 w;`, `electrical p = 2.75;`) | 6 + 2 | - | 2 + 0 |
| 17 | 8 | 1 | VA0800 the system task `$sdf_annotate` is not supported by the digital simulator yet | - | 8 + 1 | - |
| 18 | 5 | 3 | VA0207 a `disable` statement is not part of Verilog-A | 5 + 3 | - | - |
| 19 | 7 | 1 | VA0813 instance `<id>`: no library map declares this library: without one every cell is in library `<id>` (IEEE <n>-<n> <n>.<n>) | - | 7 + 1 | - |
| 20 | 6 | 2 | VA1400 a terminal of the primitive `and` is connected to `<id>`, a net of a continuous discipline (LRM <n>: a primitive's terminals are discrete) | - | - | 6 + 2 |

Per-language cells are `legal + reject`. The tables below give clauses, examples and messages.

### Verilog-A

283 legal fixtures refused, in 69 groups; 135 reject fixtures refused at one of the same gaps, 193 refused with a diagnostic no legal fixture hits (possibly the right refusal; unverifiable until the legal twin compiles).

| # | legal | +reject | missing feature | clauses cited (fixtures) | two examples | vamsc says |
|---:|---:|---:|---|---|---|---|
| 1 | 70 | 30 | built-in functions, analog operators and system functions vamsc does not know (`$limit`, `absdelay`, `transition`, ...) | LRM 9.21 (23), LRM 9.13 (16), LRM 4.6 (12) | `verilog-a/annex_c_analog_subset/analog_context_system_functions.va`<br>`verilog-a/ch09_system_tasks/error_extrapolation_inside_is_legal.va` | `` VA0316 unknown function `$table_model` ``<br>merged: 24 x `` VA0316 unknown function `$table_model` ``; 10 x `` VA0316 unknown function `noise_table` ``; 6 x `` VA0316 unknown function `$simprobe` ``; 3 x `` VA0316 unknown function `$bitstoreal` ``; and 18 more |
| 2 | 44 | 30 | VA0902 this construct (`<id>`) is not implemented yet | LRM 4.2 (11), LRM 3.4 (10), LRM 3.3 (10) | `verilog-a/annex_a_syntax/concatenated_port.va`<br>`verilog-a/ch04_expressions/noise_table_parameter_part_select.va` | `` VA0902 this construct (`concat`) is not implemented yet `` |
| 3 | 17 | 12 | `aliasparam` | LRM 3.4 (13), LRM 6.3 (6), LRM 6.4 (4) | `verilog-a/annex_a_syntax/declarations.va`<br>`verilog-a/ch06_hierarchy/hierarchy_empty_named_semantics.va` | `` VA0201 expected `;`, found `=` ``<br>merged: 14 x `` VA0201 expected `;`, found `=`  [in a statement starting with `aliasparam`] ``; 3 x `` VA0201 expected `<+`, `=` or `<=`, found identifier `<id>`  [in a statement starting with `aliasparam`] `` |
| 4 | 12 | 3 | VA0201 expected an attribute name, found keyword `units`  [in a statement starting with `(`] | LRM 2.9 (8), LRM 3.4 (3), LRM 3.2 (3) | `verilog-a/ch02_lexical/attribute_block_item_and_function_port.va`<br>`verilog-a/ch03_data_types/desc_units_output_variable_rows.va` | `` VA0201 expected an attribute name, found keyword `units` `` |
| 5 | 7 | 4 | VA0201 expected `<+`, `=` or `<=`, found `:`  [in a statement starting with `<id>`] | LRM 5.6 (6), LRM A.6 (1), LRM D.1 (1) | `verilog-a/annex_a_syntax/indirect_contribution.va`<br>`verilog-a/ch05_analog_behavior/indirect_contribution.va` | `` VA0201 expected `<+`, `=` or `<=`, found `:` `` |
| 6 | 4 | 7 | VA0600 unknown system task `<id>` | LRM 5.11 (4), LRM 5.9 (3), LRM 4.7 (1) | `verilog-a/ch05_analog_behavior/jump_break.va`<br>`verilog-a/ch05_analog_behavior/jump_in_function_binds_function_loop.va` | `` VA0600 unknown system task `break` `` |
| 7 | 6 | 4 | VA1300 a part-select or concatenation as a port connection is not supported in an analog hierarchy yet | LRM 6.5 (6), LRM 6.6 (1), LRM 5.5 (1) | `verilog-a/ch06_hierarchy/matching_size_concatenation.va`<br>`verilog-a/ch06_hierarchy/port_select_genvar_index.va` | `VA1300 a part-select or concatenation as a port connection is not supported in an analog hierarchy yet` |
| 8 | 9 | 0 | VA0201 expected `)`, found `.`  [in a statement starting with `<macro>`] | LRM 3.6 (7), LRM 5.5 (5), LRM D.1 (2) | `verilog-a/annex_d_standard_definitions/abstol_override_branches.va`<br>`verilog-a/ch03_data_types/derived_nature_inherits_units.va` | `` VA0201 expected `)`, found `.` `` |
| 9 | 5 | 3 | VA0207 a `disable` statement is not part of Verilog-A | 1364 10.3 (4), LRM 5.3 (4), LRM 5.10 (4) | `verilog-a/ch05_analog_behavior/disable_in_analog_for_does_not_exit_the_loop.va`<br>`verilog-a/ch05_analog_behavior/disable_keeps_contributions_already_made.va` | `` VA0207 a `disable` statement is not part of Verilog-A `` |
| 10 | 4 | 4 | VA0313 net `<id>` has no discipline | LRM 1.1 (1), LRM A.2 (1), LRM 3.6 (1) | `verilog-a/annex_a_syntax/output_variable_type_unsupported.va`<br>`verilog-a/ch06_hierarchy/implicit_net_hierarchical_reference_coerced.va` | `` VA0313 net `o` has no discipline `` |
| 11 | 6 | 2 | net declarations with an assignment, delay, strength or initial value (`wire w = a;`, `wire #5 w;`, `electrical p = 2.75;`) | LRM 3.6 (6), LRM F.2 (1) | `verilog-a/ch03_data_types/net_nodeset.va`<br>`verilog-a/ch03_data_types/nodeset_hierarchical_declaration.va` | `` VA0201 expected `;`, found `=` `` |
| 12 | 2 | 5 | VA0310 analog operator `ddt` is used inside a conditionally executed statement | LRM 4.5 (2), LRM 5.8 (1) | `verilog-a/ch04_expressions/operator_in_genvar_for.va`<br>`verilog-a/ch05_analog_behavior/conditional_ddt_parameter_variable.va` | `` VA0310 analog operator `ddt` is used inside a conditionally executed statement `` |
| 13 | 5 | 1 | VA0311 function `<id>` cannot be used as a value | LRM 9.17 (5), LRM 4.5 (1) | `verilog-a/ch09_system_tasks/limit_newton_convergence.va`<br>`verilog-a/ch09_system_tasks/limit_user_function_receives_branch_value_and_state.va` | `` VA0311 function `slow_limit` cannot be used as a value `` |
| 14 | 3 | 3 | VA0800 this expression (`<id>`) is not supported by the digital simulator yet | LRM 3.4 (3) | `verilog-a/ch03_data_types/parameter_array_exact_override.va`<br>`verilog-a/ch03_data_types/parameter_array_resize_with_value.va` | `` VA0800 this expression (`pattern`) is not supported by the digital simulator yet `` |
| 15 | 4 | 2 | named port connections, ordered parameter overrides and hierarchical names (`u (.p(a))`, `#(1, 2)`, `u.v.b`) | LRM 3.6 (2), LRM 6.4 (2), LRM A.8 (1) | `verilog-a/annex_a_syntax/nature_declaration.va`<br>`verilog-a/ch06_hierarchy/paramset_output_reads_a_module_output.va` | `` VA0201 expected `;`, found `.` ``<br>merged: 3 x `` VA0201 expected `;`, found `.`  [in a statement starting with `<id>`] ``; 1 x `` VA0201 expected `)`, found `.`  [in a statement starting with `<id>`] `` |
| 16 | 5 | 0 | VA0207 `analog` is not part of Verilog-A | LRM 10.6 (5), LRM 10.1 (1) | `verilog-a/ch10_directives/begin_keywords_1364_1995.va`<br>`verilog-a/ch10_directives/begin_keywords_region_survives_the_include_that_opened_it.va` | `` VA0207 `analog` is not part of Verilog-A `` |
| 17 | 4 | 1 | VA0811 invalid generate construct: the genvar `<id>` has a value only inside its generate loop (IEEE <n>-<n> <n>.<n>) | LRM 5.9 (2), LRM G.2 (1), LRM A.6 (1) | `verilog-a/annex_g_change_history/generate_replaced_by_analog_for.va`<br>`verilog-a/ch05_analog_behavior/analog_genvar_loop.va` | `` VA0811 invalid generate construct: the genvar `i` has a value only inside its generate loop (IEEE 1364-2005 12.4.1) `` |
| 18 | 5 | 0 | compiler directives not known (`` `pragma ``, `` `unconnected_drive ``, `` `__LINE__ ``, ...) | LRM 10.7 (5) | `verilog-a/ch10_directives/file_macro.va`<br>`verilog-a/ch10_directives/line_macro.va` | `` VA0101 macro or directive `__LINE__` is not defined ``<br>merged: 3 x `` VA0101 macro or directive `__LINE__` is not defined ``; 2 x `` VA0101 macro or directive `__FILE__` is not defined `` |
| 19 | 1 | 4 | operators and operand forms the expression parser lacks (`<<`, `>>`, `&`, `\|`, `^`, `~`, port access `I(<p>)`, ...) | LRM 4.4 (1) | `verilog-a/ch04_expressions/port_access_bus_genvar_index.va` | `` VA0202 expected an expression, found `<` `` |
| 20 | 2 | 2 | VA0201 expected `=`, found `.`  [in a statement starting with `defparam`] | LRM 3.4 (2), LRM 6.3 (2), LRM 9.18 (2) | `verilog-a/ch09_system_tasks/geometry_defparam_alias.va`<br>`verilog-a/ch09_system_tasks/geometry_paramset.va` | `` VA0201 expected `=`, found `.` `` |
| 21 | 4 | 0 | VA0202 expected an expression, found keyword `potential`  [in a statement starting with `<macro>`] | LRM 5.5 (2), LRM 1.3 (1), LRM 3.13 (1) | `verilog-a/ch03_data_types/access_name_shadow.va`<br>`verilog-a/ch05_analog_behavior/generic_access.va` | `` VA0202 expected an expression, found keyword `potential` `` |
| 22 | 4 | 0 | VA0206 nesting is deeper than <n> levels | LRM 5.8 (1) | `verilog-a/annex_a_syntax/long_sum_under_the_nesting_limit.va`<br>`verilog-a/annex_a_syntax/sum_chain_past_the_old_parser_limit.va` | `VA0206 nesting is deeper than 1000 levels` |
| 23 | 1 | 3 | VA0305 nets `<id>` and `<id>` have different disciplines (`electrical` and `<id>`) | LRM 3.11 (1) | `verilog-a/ch03_data_types/compatible_flow_units.va` | `` VA0305 nets `p` and `other` have different disciplines (`electrical` and `audit_compatible_flow_disc`) `` |
| 24 | 1 | 3 | VA0613 an event control statement cannot be executed conditionally | LRM 5.9 (1), LRM 5.10 (1) | `verilog-a/ch05_analog_behavior/cross_under_genvar_condition.va` | `VA0613 an event control statement cannot be executed conditionally` |
| 25 | 3 | 1 | VA0628 invalid array value: array `<id>` has <n> dimension(s), but <n> index(es) are given | LRM 5.7 (3), LRM A.8 (2), LRM 4.7 (1) | `verilog-a/ch04_expressions/function_array_slice_actuals.va`<br>`verilog-a/ch04_expressions/partial_slice_assignment.va` | `` VA0628 invalid array value: array `m` has 2 dimension(s), but 1 index(es) are given `` |
| 26 | 1 | 2 | VA0107 macro `<id>` expands to itself | LRM 10.4 (1) | `verilog-a/ch10_directives/macro_expansion_past_the_old_128_limit.va` | `` VA0107 macro `M66` expands to itself `` |
| 27 | 1 | 2 | VA0201 expected `}`, found `<id>`  [in a statement starting with `parameter`] | LRM 3.4 (1), LRM 6.3 (1) | `verilog-a/ch06_hierarchy/string_derived_parameter.va` | `` VA0201 expected `}`, found `m` `` |
| 28 | 1 | 2 | VA0302 cannot find net `<id>` in this scope | LRM 3.12 (1), LRM A.8 (1), LRM A.2 (1) | `verilog-a/ch03_data_types/vector_branch_on_part_select.va` | `` VA0302 cannot find net `mid` in this scope `` |
| 29 | 3 | 0 | VA0304 access function `<id>` takes one branch, or one or two nets | LRM 6.7 (2), LRM 5.4 (2), LRM 5.5 (2) | `verilog-a/ch03_data_types/vector_branches.va`<br>`verilog-a/ch05_analog_behavior/port_access_hierarchical_instance.va` | `` VA0304 access function `br1` takes one branch, or one or two nets `` |
| 30 | 1 | 2 | VA0402 division by zero in a constant expression | LRM 6.3 (1), LRM 4.2 (1) | `verilog-a/ch04_expressions/modulo_integer_parameter.va` | `VA0402 division by zero in a constant expression` |

39 more group(s) with fewer than 3 fixtures each (48 legal fixtures in all): see `gaps.tsv`.


**Illegal input accepted (112 fixtures): checks vamsc does not make.** Each is a rule of its own; by chapter, with the clauses cited:

| chapter | fixtures | clauses cited (fixtures) | two examples |
|---|---:|---|---|
| verilog-a/ch09_system_tasks | 35 | LRM 9.5 (18), LRM 9.17 (7), LRM 9.4 (4), LRM 9.7 (3) | `verilog-a/ch09_system_tasks/append_writes_at_end_of_file.va`<br>`verilog-a/ch09_system_tasks/geometry_parameter_sweep.va` |
| verilog-a/ch04_expressions | 21 | LRM 4.2 (7), LRM 4.3 (7), LRM 4.7 (3), LRM 4.5 (2) | `verilog-a/ch04_expressions/ddx_two_node_probe_rejected.va`<br>`verilog-a/ch04_expressions/noise_generator_without_branch_rejected.va` |
| verilog-a/ch10_directives | 15 | LRM 10.1 (5), LRM 6.2 (5), LRM 10.4 (4), LRM 10.6 (3) | `verilog-a/ch10_directives/begin_keywords_vams.va`<br>`verilog-a/ch10_directives/the_tool_specific_predefined_macro.va` |
| verilog-a/ch05_analog_behavior | 9 | LRM A.6 (1), LRM 5.10 (1), LRM G.1 (1), LRM 5.6 (1) | `verilog-a/ch05_analog_behavior/final_step_empty_parens_rejected.va`<br>`verilog-a/ch05_analog_behavior/timer_changed_effectful_file_function_input_rejected.va` |
| verilog-a/ch03_data_types | 8 | LRM 3.4 (4), LRM 4.2 (3), LRM 6.3 (2), LRM 3.12 (2) | `verilog-a/ch03_data_types/dependent_control_shift_mixed.va`<br>`verilog-a/ch03_data_types/integer_parameter_precision_real_dependents_host.va` |
| verilog-a/ch02_lexical | 5 | LRM 2.6 (3), LRM 2.5 (1), LRM A.8 (1), LRM 2.3 (1) | `verilog-a/ch02_lexical/65b_unary_of_unary_rejected.va`<br>`verilog-a/ch02_lexical/signed_based_number.va` |
| verilog-a/annex_a_syntax | 4 | LRM A.10 (1), LRM 4.7 (1), LRM A.6 (1), LRM A.9 (1) | `verilog-a/annex_a_syntax/reject_A_10_1001_function_named_block.va`<br>`verilog-a/annex_a_syntax/reject_A_9_4_vertical_tab_is_not_white_space.va` |
| verilog-a/annex_b_keywords | 4 | LRM B (4), LRM 2.8 (1) | `verilog-a/annex_b_keywords/reserved_2023_additions.va`<br>`verilog-a/annex_b_keywords/reserved_exp.va` |
| verilog-a/ch06_hierarchy | 4 | LRM 4.2 (1), LRM 6.4 (1), LRM 6.3 (1), LRM 9.15 (1) | `verilog-a/ch06_hierarchy/mixed_sign_comparison_context.va`<br>`verilog-a/ch06_hierarchy/unnamed_generate_block_external_names.va` |
| verilog-a/annex_g_change_history | 3 | LRM A.6 (2), LRM G.1 (2), LRM 5.10 (1), LRM G.2 (1) | `verilog-a/annex_g_change_history/final_step_empty_parens_rejected.va`<br>`verilog-a/annex_g_change_history/null_statement_unconditional_rejected.va` |
| verilog-a/annex_c_analog_subset | 2 | LRM C.12 (2), LRM 10.4 (2), LRM 10.1 (1), LRM 10.5 (1) | `verilog-a/annex_c_analog_subset/compiler_directives.va`<br>`verilog-a/annex_c_analog_subset/define_vams_macro_text_rejected.va` |
| verilog-a/ch01_intro | 1 | LRM 5.4 (1) | `verilog-a/ch01_intro/probe_branch_both_quantities.va` |
| verilog-a/ch08_scheduling | 1 | LRM 4.5 (1), LRM 8.3 (1), LRM 2.6 (1) | `verilog-a/ch08_scheduling/nonlinear_safe.va` |

### Verilog

36 legal fixtures refused, in 10 groups; 16 reject fixtures refused at one of the same gaps, 72 refused with a diagnostic no legal fixture hits (possibly the right refusal; unverifiable until the legal twin compiles).

| # | legal | +reject | missing feature | clauses cited (fixtures) | two examples | vamsc says |
|---:|---:|---:|---|---|---|---|
| 1 | 10 | 5 | VA0800 a protected envelope (IEEE <n>-<n> clause <n>) is not supported by the digital simulator yet | 1364 28.4 (9), 1364 28.2 (2), 1364 28.1 (2) | `verilog/28_protected_envelopes/protect_reset_after_envelope.v`<br>`verilog/28_protected_envelopes/protected_eight_nested_envelopes.v` | `VA0800 a protected envelope (IEEE 1364-2005 clause 28) is not supported by the digital simulator yet` |
| 2 | 4 | 7 | VA0800 the system task `$dumpports` is not supported by the digital simulator yet | 1364 18.3 (3), 1364 18.4 (2) | `verilog/18_vcd/dumpports_control_tasks.v`<br>`verilog/18_vcd/dumpportslimit_stops_with_comment.v` | `` VA0800 the system task `$dumpports` is not supported by the digital simulator yet `` |
| 3 | 8 | 1 | VA0800 the system task `$sdf_annotate` is not supported by the digital simulator yet | 1364 16.2 (4), 1364 17.2 (3), 1364 16.5 (1) | `verilog/14_specify_blocks/sdf_pulse_limits_override_specparam.v`<br>`verilog/16_sdf/sdf_min_typ_max_selection.v` | `` VA0800 the system task `$sdf_annotate` is not supported by the digital simulator yet `` |
| 4 | 7 | 1 | VA0813 instance `<id>`: no library map declares this library: without one every cell is in library `<id>` (IEEE <n>-<n> <n>.<n>) | 1364 13.3 (6), 1364 13.5 (5), 1364 13.2 (1) | `verilog/13_configuration/cfg1_default_liblist.v`<br>`verilog/13_configuration/cfg4_instance_liblist.v` | `` VA0813 instance `rtlLib`: no library map declares this library: without one every cell is in library `work` (IEEE 1364-2005 13.2.1) `` |

6 more group(s) with fewer than 3 fixtures each (7 legal fixtures in all): see `gaps.tsv`.


**Illegal input accepted (34 fixtures): checks vamsc does not make.** Each is a rule of its own; by chapter, with the clauses cited:

| chapter | fixtures | clauses cited (fixtures) | two examples |
|---|---:|---|---|
| verilog/13_configuration | 9 | 1364 13.2 (7), 1364 13.7 (2), 1364 13.5 (1), 1364 13.6 (1) | `verilog/13_configuration/command_line_search_order.v`<br>`verilog/13_configuration/library_without_path_rejected.v` |
| verilog/07_gate_switch_level | 4 | 1364 7.13 (2), 1364 7.10 (2), LRM A.2 (2), 1364 4.6 (2) | `verilog/07_gate_switch_level/charge_strength_sharing.v`<br>`verilog/07_gate_switch_level/tri0_tri1_pull_strength.v` |
| verilog/A_formal_syntax | 4 | LRM A.1 (4), 1364 A.1 (4), LRM A (1) | `verilog/A_formal_syntax/b_A_1_1_incdir.v`<br>`verilog/A_formal_syntax/b_A_1_1_include_without_semicolon_rejected.v` |
| verilog/09_behavioral_modeling | 3 | 1364 9.7 (3), 1364 10.2 (2) | `verilog/09_behavioral_modeling/event_array_automatic.v`<br>`verilog/09_behavioral_modeling/event_array_native_automatic.v` |
| verilog/12_hierarchy | 3 | 1364 12.8 (1), 1364 7.1 (1), 1364 12.1 (1), LRM 6.5 (1) | `verilog/12_hierarchy/defparam_early_resolution_rejected.v`<br>`verilog/12_hierarchy/instance_array_concat_port.v` |
| verilog/14_specify_blocks | 3 | 1364 14.6 (3) | `verilog/14_specify_blocks/negative_pulse_showcancelled.v`<br>`verilog/14_specify_blocks/pulse_error_window_styles.v` |
| verilog/15_timing_checks | 3 | 1364 15.8 (2), 1364 15.5 (2), 1364 15.2 (1) | `verilog/15_timing_checks/negative_recrem_window_shifts.v`<br>`verilog/15_timing_checks/negative_setuphold_window_shifts.v` |
| verilog/10_tasks_functions | 2 | 1364 12.3 (1), 1364 10.2 (1), 1364 10.4 (1) | `verilog/10_tasks_functions/nonansi_task_complete_port_redeclared_rejected.v`<br>`verilog/10_tasks_functions/recursion_past_1024.v` |
| verilog/19_compiler_directives | 2 | 1364 19.11 (1), 1364 7.10 (1), 1364 19.9 (1), 1364 4.6 (1) | `verilog/19_compiler_directives/begin_keywords_2005_under_2001_rejected.v`<br>`verilog/19_compiler_directives/unconnected_drive_pull_meets_the_strength_model.v` |
| verilog/04_data_types | 1 | 1364 4.6 (1) | `verilog/04_data_types/capacitive_network_figure_4_2.v` |

### Verilog-AMS

196 legal fixtures refused, in 46 groups; 62 reject fixtures refused at one of the same gaps, 50 refused with a diagnostic no legal fixture hits (possibly the right refusal; unverifiable until the legal twin compiles).

| # | legal | +reject | missing feature | clauses cited (fixtures) | two examples | vamsc says |
|---:|---:|---:|---|---|---|---|
| 1 | 39 | 21 | VA0902 this construct (`<id>`) is not implemented yet | LRM 7.3 (15), LRM A.2 (12), LRM 5.10 (10) | `verilog-ams/annex_a_syntax/drive_strength_unsupported.va`<br>`verilog-ams/ch05_analog_behavior/named_event_has_no_time_duration.va` | `` VA0902 this construct (`strength`) is not implemented yet `` |
| 2 | 29 | 12 | `initial` where vamsc does not have it (analog `initial` blocks; `initial` in Verilog-A/AMS files) | LRM 9.20 (14), LRM 5.2 (8), LRM 8.2 (3) | `verilog-ams/annex_a_syntax/analog_initial.va`<br>`verilog-ams/ch09_system_tasks/alias_to_whole_vector_returns_zero.va` | `` VA0208 keyword `initial` is reserved by the language but not implemented yet `` |
| 3 | 19 | 4 | VA0318 event function `absdelta` is not allowed in an analog block | LRM 5.10 (18), LRM 8.4 (4), LRM 7.3 (3) | `verilog-ams/ch05_analog_behavior/absdelta_direction_change.va`<br>`verilog-ams/ch07_mixed_signal/absdelta_runtime_default_tolerances.va` | `` VA0318 event function `absdelta` is not allowed in an analog block `` |
| 4 | 16 | 2 | VA0301 redefinition of name `<id>` | LRM 9.22 (8), LRM 3.6 (4), LRM 5.4 (3) | `verilog-ams/ch06_hierarchy/digital_port_expression_actual.va`<br>`verilog-ams/ch09_system_tasks/driver_strength_next_strength_type.va` | `` VA0301 redefinition of name `w` `` |
| 5 | 7 | 6 | built-in functions, analog operators and system functions vamsc does not know (`$limit`, `absdelay`, `transition`, ...) | LRM 6.3 (3), LRM 5.10 (3), LRM 9.14 (2) | `verilog-ams/ch07_mixed_signal/mixed_event_parameters_defaults.va`<br>`verilog-ams/ch09_system_tasks/ieee_1364_system_functions_in_both_contexts.va` | `` VA0316 unknown function `pow` ``<br>merged: 3 x `` VA0316 unknown function `pow` ``; 1 x `` VA0316 unknown function `$bitstoreal` ``; 1 x `` VA0316 unknown function `$sampler` ``; 1 x `` VA0316 unknown function `$p03_env` ``; and 1 more |
| 6 | 5 | 3 | VA0313 net `<id>` has no discipline | LRM 10.2 (5), LRM C.4 (1), LRM 1.3 (1) | `verilog-ams/annex_c_analog_subset/default_discipline_accepted.va`<br>`verilog-ams/ch10_directives/default_discipline_reset_spares_earlier_nets.va` | `` VA0313 net `p` has no discipline `` |
| 7 | 6 | 2 | VA1400 a terminal of the primitive `and` is connected to `<id>`, a net of a continuous discipline (LRM <n>: a primitive's terminals are discrete) | LRM 3.9 (5), LRM 7.8 (4), LRM 3.8 (2) | `verilog-ams/ch03_data_types/digital_primitive_on_mixed_net_with_default_discipline.va`<br>`verilog-ams/ch07_mixed_signal/prim_connect_gate_array.va` | `` VA1400 a terminal of the primitive `and` is connected to `p`, a net of a continuous discipline (LRM 7.8: a primitive's terminals are discrete) `` |
| 8 | 6 | 2 | instantiating a module from another source file (`//@ files`) or an unknown module | LRM 6.4 (4), LRM 7.8 (3), LRM 6.9 (3) | `spice/primitive_ipwl.va`<br>`verilog-ams/ch06_hierarchy/connect_insertion_follows_paramset_selection.va` | `` VA0501 cannot find module `ipwl` to instantiate `` |
| 9 | 7 | 1 | named port connections, ordered parameter overrides and hierarchical names (`u (.p(a))`, `#(1, 2)`, `u.v.b`) | LRM F.2 (5), LRM 3.10 (4), LRM 3.6 (2) | `verilog-ams/annex_f_resolution/out_of_context_declaration.va`<br>`verilog-ams/annex_f_resolution/out_of_context_long_path.va` | `` VA0201 expected `;`, found `.` ``<br>merged: 5 x `` VA0201 expected `;`, found `.`  [in a statement starting with `<id>`] ``; 2 x `` VA0201 expected `)`, found `.`  [in a statement starting with `<id>`] `` |
| 10 | 7 | 0 | standard disciplines or natures missing from disciplines.vams (`voltage`, `current`, `rotational`, ...) | LRM 6.5 (4), LRM C.8 (3), LRM 7.4 (3) | `verilog-ams/annex_c_analog_subset/real_value_inout_port_accepted.va`<br>`verilog-ams/annex_c_analog_subset/wreal_accepted.va` | `` VA0302 cannot find discipline `wreal` in this scope `` |
| 11 | 4 | 1 | event expressions in `always @(...)` beyond a signal list (`cross(...)`, `absdelta(...)`, `driver_update`) | LRM 9.22 (3), LRM 7.8 (1), LRM 7.9 (1) | `verilog-ams/ch07_mixed_signal/driver_update_without_resolved_change.va`<br>`verilog-ams/ch07_mixed_signal/receiver_value_set_by_connectmodule.va` | `` VA0201 expected `)`, found identifier `d` `` |
| 12 | 4 | 0 | VA0902 this construct (`case`) is not implemented yet | LRM 7.3 (4), LRM C.7 (2), LRM 5.8 (2) | `verilog-ams/annex_c_analog_subset/casex_accepted.va`<br>`verilog-ams/ch07_mixed_signal/xz_casex_statement_compared.va` | `` VA0902 this construct (`case`) is not implemented yet `` |
| 13 | 3 | 0 | VA0201 expected `)`, found `.`  [in a statement starting with `analog`] | LRM 5.5 (3), LRM 7.2 (3), LRM 7.7 (2) | `verilog-ams/ch07_mixed_signal/figure_7_2_resolveto_two_levels.va`<br>`verilog-ams/ch07_mixed_signal/node_abstol_resolved_segment.va` | `` VA0201 expected `)`, found `.` `` |
| 14 | 3 | 0 | VA0304 access function `<id>` takes one branch, or one or two nets | LRM 5.5 (3), LRM 6.7 (3), LRM 5.4 (3) | `spice/mfactor_on_a_netlist_subckt.va`<br>`spice/primitive_segment_discipline.va` | `` VA0304 access function `I` takes one branch, or one or two nets `` |
| 15 | 1 | 2 | VA0902 this construct (`function`) is not implemented yet | LRM A.2 (1), LRM 4.7 (1) | `verilog-ams/annex_a_syntax/function_input_formals_only.va` | `` VA0902 this construct (`function`) is not implemented yet `` |
| 16 | 3 | 0 | system tasks as statements (`$strobe`, `$display`, `$finish`, `$fwrite`, ...) | LRM 5.2 (3), LRM 9.7 (3) | `verilog-ams/ch09_system_tasks/error_in_analog_initial_stops_after_initialization.va`<br>`verilog-ams/ch09_system_tasks/fatal_in_analog_initial_skips_simulation.va` | `` VA0204 expected a module item, found system identifier `$display` `` |

30 more group(s) with fewer than 3 fixtures each (37 legal fixtures in all): see `gaps.tsv`.


**Illegal input accepted (31 fixtures): checks vamsc does not make.** Each is a rule of its own; by chapter, with the clauses cited:

| chapter | fixtures | clauses cited (fixtures) | two examples |
|---|---:|---|---|
| verilog-ams/ch07_mixed_signal | 8 | LRM 7.3 (5), LRM 8.5 (3), LRM 8.4 (2), LRM 5.10 (1) | `verilog-ams/ch07_mixed_signal/continuous_variable_read_from_digital.va`<br>`verilog-ams/ch07_mixed_signal/nan_contribution_rejected.va` |
| verilog-ams/digital | 6 | LRM 3.7 (5), LRM 9.11 (1), LRM 10.6 (1), LRM 1.1 (1) | `verilog-ams/digital/realtobits_bitstoreal_bridge.v`<br>`verilog-ams/digital/wreal_port_round_trip.v` |
| spice/(top) | 5 | LRM 9.17 (4), LRM E.3 (3), LRM 6.5 (1), LRM E.1 (1) | `spice/limit_fetlim_missing_vth.va`<br>`spice/reject_limit_seed_reads_solution.va` |
| verilog-ams/ch03_data_types | 3 | LRM 3.6 (2), LRM 6.5 (1), LRM 3.7 (1) | `verilog-ams/ch03_data_types/discrete_domain_with_natures.va`<br>`verilog-ams/ch03_data_types/ground_non_continuous.va` |
| verilog-ams/ch08_scheduling | 3 | LRM 7.3 (3), LRM 8.5 (3), LRM 8.4 (2), 1364 17.1 (2) | `verilog-ams/ch08_scheduling/monitor_after_macro_process.va`<br>`verilog-ams/ch08_scheduling/monitor_at_analog_only_solutions.va` |
| verilog-ams/ch10_directives | 3 | LRM 10.2 (1), LRM 10.1 (1), LRM 6.2 (1), LRM 10.4 (1) | `verilog-ams/ch10_directives/default_discipline_qualifier_grammar.va`<br>`verilog-ams/ch10_directives/resetall_restores_the_unconnected_drive_default.va` |
| verilog-ams/ch09_system_tasks | 2 | LRM 9.5 (2), LRM 9.4 (1) | `verilog-ams/ch09_system_tasks/file_descriptor_shared_across_contexts.va`<br>`verilog-ams/ch09_system_tasks/r_format_in_the_digital_context.va` |
| verilog-ams/annex_a_syntax | 1 | LRM A.6 (1) | `verilog-ams/annex_a_syntax/intra_assignment_implicit_event.va` |

<!-- generated:end -->
