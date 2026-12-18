# Conformance: vamsc against the VAMS Conformance Suite

Where vamsc stands on the [VAMS Conformance Suite](https://github.com/OpenFAT/VAMS-Conformance-Suite),
the yardstick for Verilog (IEEE 1364-2005), Verilog-A and Verilog-AMS (LRM 2023), and what to build next.

**State (suite `c7be64c`): see [the score](#baseline-score), generated from `baseline.tsv`.** Legal fixtures
are executed: `vamsc --run` (the reference runner, `docs/notes/lang-analog.md`) runs the testbench in a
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
| Verilog-A | 2065 | 293 | 11 | 604 | 1155 | 2 | 0 | 0 |
| Verilog | 1274 | 0 | 1 | 435 | 796 | 0 | 0 | 42 |
| Verilog-AMS | 739 | 30 | 0 | 187 | 441 | 3 | 0 | 78 |
| SPICE | 1110 | 0 | 0 | 0 | 0 | 0 | 0 | 1110 |

By the directory a fixture is filed under, with VPI applications (`.c`) and SPICE decks (`.sp`) apart:

| suite language | total | pass | accepted-unverified | rejected-unverified | fail | crash | timeout | unsupported |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| netlist | 1110 | 0 | 0 | 0 | 0 | 0 | 0 | 1110 |
| spice | 91 | 2 | 0 | 21 | 68 | 0 | 0 | 0 |
| verilog | 1232 | 0 | 1 | 435 | 796 | 0 | 0 | 0 |
| verilog-a | 2065 | 293 | 11 | 604 | 1155 | 2 | 0 | 0 |
| verilog-ams | 570 | 28 | 0 | 166 | 373 | 3 | 0 | 0 |
| vpi | 120 | 0 | 0 | 0 | 0 | 0 | 0 | 120 |

What the 3958 fixtures vamsc can be given expect, and what vamsc did:

| expected | fixtures | accepted | refused | crashed | timed out |
|---|---:|---:|---:|---:|---:|
| accept | 0 | 0 | 0 | 0 | 0 |
| run | 2580 | 310 | 2270 | 0 | 0 |
| reject | 1365 | 74 | 1286 | 5 | 0 |
| reject-run | 13 | 8 | 5 | 0 | 0 |

### By chapter

| chapter directory | total | pass | accepted-unverified | rejected-unverified | fail | crash | timeout | unsupported |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| spice/(top) | 91 | 2 | 0 | 21 | 68 | 0 | 0 | 0 |
| verilog-a/annex_a_syntax | 93 | 1 | 2 | 40 | 50 | 0 | 0 | 0 |
| verilog-a/annex_b_keywords | 30 | 3 | 0 | 9 | 18 | 0 | 0 | 0 |
| verilog-a/annex_c_analog_subset | 19 | 4 | 0 | 8 | 7 | 0 | 0 | 0 |
| verilog-a/annex_d_standard_definitions | 31 | 2 | 0 | 6 | 23 | 0 | 0 | 0 |
| verilog-a/annex_g_change_history | 26 | 5 | 0 | 10 | 11 | 0 | 0 | 0 |
| verilog-a/annex_h_glossary | 9 | 8 | 0 | 0 | 1 | 0 | 0 | 0 |
| verilog-a/ch01_intro | 30 | 9 | 0 | 8 | 13 | 0 | 0 | 0 |
| verilog-a/ch02_lexical | 95 | 34 | 0 | 29 | 32 | 0 | 0 | 0 |
| verilog-a/ch03_data_types | 234 | 22 | 2 | 82 | 128 | 0 | 0 | 0 |
| verilog-a/ch04_expressions | 386 | 59 | 0 | 104 | 221 | 2 | 0 | 0 |
| verilog-a/ch05_analog_behavior | 263 | 52 | 0 | 80 | 131 | 0 | 0 | 0 |
| verilog-a/ch06_hierarchy | 288 | 13 | 4 | 105 | 166 | 0 | 0 | 0 |
| verilog-a/ch08_scheduling | 18 | 7 | 1 | 1 | 9 | 0 | 0 | 0 |
| verilog-a/ch09_system_tasks | 364 | 26 | 2 | 90 | 246 | 0 | 0 | 0 |
| verilog-a/ch10_directives | 112 | 30 | 0 | 32 | 50 | 0 | 0 | 0 |
| verilog-a/combined | 22 | 4 | 0 | 0 | 18 | 0 | 0 | 0 |
| verilog-a/exhaustive | 45 | 14 | 0 | 0 | 31 | 0 | 0 | 0 |
| verilog-ams/annex_a_syntax | 73 | 0 | 0 | 30 | 43 | 0 | 0 | 0 |
| verilog-ams/annex_b_keywords | 6 | 0 | 0 | 4 | 2 | 0 | 0 | 0 |
| verilog-ams/annex_c_analog_subset | 22 | 0 | 0 | 7 | 15 | 0 | 0 | 0 |
| verilog-ams/annex_f_resolution | 24 | 3 | 0 | 4 | 17 | 0 | 0 | 0 |
| verilog-ams/annex_g_change_history | 1 | 0 | 0 | 0 | 1 | 0 | 0 | 0 |
| verilog-ams/ch01_intro | 2 | 0 | 0 | 1 | 1 | 0 | 0 | 0 |
| verilog-ams/ch02_lexical | 10 | 0 | 0 | 6 | 4 | 0 | 0 | 0 |
| verilog-ams/ch03_data_types | 15 | 0 | 0 | 6 | 9 | 0 | 0 | 0 |
| verilog-ams/ch04_expressions | 7 | 1 | 0 | 5 | 1 | 0 | 0 | 0 |
| verilog-ams/ch05_analog_behavior | 29 | 1 | 0 | 10 | 18 | 0 | 0 | 0 |
| verilog-ams/ch06_hierarchy | 14 | 0 | 0 | 5 | 9 | 0 | 0 | 0 |
| verilog-ams/ch07_mixed_signal | 213 | 4 | 0 | 53 | 153 | 3 | 0 | 0 |
| verilog-ams/ch08_scheduling | 23 | 0 | 0 | 6 | 17 | 0 | 0 | 0 |
| verilog-ams/ch09_system_tasks | 48 | 1 | 0 | 12 | 35 | 0 | 0 | 0 |
| verilog-ams/ch10_directives | 19 | 4 | 0 | 2 | 13 | 0 | 0 | 0 |
| verilog-ams/ch11_vpi | 58 | 14 | 0 | 2 | 13 | 0 | 0 | 29 |
| verilog-ams/ch12_vpi_routines | 60 | 0 | 0 | 1 | 10 | 0 | 0 | 49 |
| verilog-ams/digital | 24 | 0 | 0 | 12 | 12 | 0 | 0 | 0 |
| verilog/03_lexical_conventions | 60 | 0 | 0 | 28 | 32 | 0 | 0 | 0 |
| verilog/04_data_types | 73 | 0 | 0 | 31 | 42 | 0 | 0 | 0 |
| verilog/05_expressions | 74 | 0 | 0 | 16 | 58 | 0 | 0 | 0 |
| verilog/06_assignments | 41 | 0 | 0 | 9 | 32 | 0 | 0 | 0 |
| verilog/07_gate_switch_level | 69 | 0 | 0 | 20 | 49 | 0 | 0 | 0 |
| verilog/08_udp | 47 | 0 | 0 | 23 | 24 | 0 | 0 | 0 |
| verilog/09_behavioral_modeling | 102 | 0 | 0 | 24 | 78 | 0 | 0 | 0 |
| verilog/10_tasks_functions | 68 | 0 | 0 | 26 | 42 | 0 | 0 | 0 |
| verilog/11_scheduling | 15 | 0 | 0 | 2 | 13 | 0 | 0 | 0 |
| verilog/12_hierarchy | 123 | 0 | 1 | 58 | 64 | 0 | 0 | 0 |
| verilog/13_configuration | 46 | 0 | 0 | 19 | 27 | 0 | 0 | 0 |
| verilog/14_specify_blocks | 41 | 0 | 0 | 21 | 20 | 0 | 0 | 0 |
| verilog/15_timing_checks | 39 | 0 | 0 | 13 | 26 | 0 | 0 | 0 |
| verilog/16_sdf | 7 | 0 | 0 | 0 | 7 | 0 | 0 | 0 |
| verilog/17_system_tasks | 181 | 0 | 0 | 40 | 141 | 0 | 0 | 0 |
| verilog/18_vcd | 34 | 0 | 0 | 16 | 18 | 0 | 0 | 0 |
| verilog/19_compiler_directives | 56 | 0 | 0 | 26 | 30 | 0 | 0 | 0 |
| verilog/28_protected_envelopes | 20 | 0 | 0 | 5 | 15 | 0 | 0 | 0 |
| verilog/A_formal_syntax | 133 | 0 | 0 | 56 | 77 | 0 | 0 | 0 |
| verilog/B_keywords | 3 | 0 | 0 | 2 | 1 | 0 | 0 | 0 |
| verilog/pli | 42 | 0 | 0 | 0 | 0 | 0 | 0 | 42 |

## Bugs to fix first: crashes, hangs and internal errors

5 fixture(s). `SUITE` is the suite checkout; run from the vamsc tree.

* `verilog-a/ch04_expressions/modulus_by_zero_rejected.va` (verilog-a, expects reject): **crash:SIGABRT**, in code generation (the check-only run passed). vamsc: internal compiler error: codegen: an AMIR value is used before it was emitted at src/backend/llvm_codegen.cpp:329 in LLVMOpaqueValue* vams::{anonymous}::KernelFn::num(uint32_t)

      build/vamsc -x verilog-a -I $SUITE/tests/include -I $SUITE/tests/verilog-a/ch04_expressions -I stdlib --verify-each $SUITE/tests/verilog-a/ch04_expressions/modulus_by_zero_rejected.va --emit=lib -O0 -o /tmp/fixture.a

* `verilog-a/ch04_expressions/real_modulus_zero_rejected.va` (verilog-a, expects reject): **crash:SIGABRT**, in code generation (the check-only run passed). vamsc: internal compiler error: codegen: an AMIR value is used before it was emitted at src/backend/llvm_codegen.cpp:329 in LLVMOpaqueValue* vams::{anonymous}::KernelFn::num(uint32_t)

      build/vamsc -x verilog-a -I $SUITE/tests/include -I $SUITE/tests/verilog-a/ch04_expressions -I stdlib --verify-each $SUITE/tests/verilog-a/ch04_expressions/real_modulus_zero_rejected.va --emit=lib -O0 -o /tmp/fixture.a

* `verilog-ams/ch07_mixed_signal/inf_contribution.va` (verilog-ams, expects reject): **crash:SIGABRT**, in code generation (the check-only run passed). vamsc: internal compiler error: codegen: an AMIR value is used before it was emitted at src/backend/llvm_codegen.cpp:329 in LLVMOpaqueValue* vams::{anonymous}::KernelFn::num(uint32_t)

      build/vamsc -x verilog-ams -I $SUITE/tests/include -I $SUITE/tests/verilog-ams/ch07_mixed_signal -I stdlib --verify-each $SUITE/tests/verilog-ams/ch07_mixed_signal/inf_contribution.va --emit=lib -O0 -o /tmp/fixture.a

* `verilog-ams/ch07_mixed_signal/nan_contribution_rejected.va` (verilog-ams, expects reject): **crash:SIGABRT**, in code generation (the check-only run passed). vamsc: internal compiler error: codegen: an AMIR value is used before it was emitted at src/backend/llvm_codegen.cpp:329 in LLVMOpaqueValue* vams::{anonymous}::KernelFn::num(uint32_t)

      build/vamsc -x verilog-ams -I $SUITE/tests/include -I $SUITE/tests/verilog-ams/ch07_mixed_signal -I stdlib --verify-each $SUITE/tests/verilog-ams/ch07_mixed_signal/nan_contribution_rejected.va --emit=lib -O0 -o /tmp/fixture.a

* `verilog-ams/ch07_mixed_signal/neg_inf_contribution_rejected.va` (verilog-ams, expects reject): **crash:SIGABRT**, in code generation (the check-only run passed). vamsc: internal compiler error: codegen: an AMIR value is used before it was emitted at src/backend/llvm_codegen.cpp:329 in LLVMOpaqueValue* vams::{anonymous}::KernelFn::num(uint32_t)

      build/vamsc -x verilog-ams -I $SUITE/tests/include -I $SUITE/tests/verilog-ams/ch07_mixed_signal -I stdlib --verify-each $SUITE/tests/verilog-ams/ch07_mixed_signal/neg_inf_contribution_rejected.va --emit=lib -O0 -o /tmp/fixture.a

## The gap list

Legal fixtures vamsc refused, grouped by the feature its **first** diagnostic stands for, most fixtures first. `legal` counts the legal fixtures; `+reject` counts the `//! reject` fixtures refused at the same gap (they are `rejected-unverified`: refused, but for the gap, not for the rule they test). A fixture is counted once, under its first diagnostic, so a group's count is the number of fixtures that get *past this point* when the feature lands, not the number that then pass: most need more than one feature. Groups under 3 fixtures are in `gaps.tsv` only.

### All three languages: the largest groups

| # | legal | +reject | missing feature | Verilog-A | Verilog | Verilog-AMS |
|---:|---:|---:|---|---:|---:|---:|
| 1 | 344 | 98 | vectors: ranges on nets, regs and ports (`reg [7:0] r`, `electrical [0:3] bus`) | 19 + 14 | 295 + 75 | 30 + 9 |
| 2 | 285 | 85 | built-in functions, analog operators and system functions vamsc does not know (`$limit`, `absdelay`, `transition`, ...) | 269 + 62 | 9 + 16 | 7 + 7 |
| 3 | 134 | 53 | based and sized integer literals (`4'b1010`, `'h3f`) | 31 + 12 | 57 + 16 | 46 + 25 |
| 4 | 84 | 41 | event control statements `@(...)` (analog events `cross`/`above`/`timer`/`initial_step`, digital `@`) | 70 + 37 | 1 + 2 | 13 + 2 |
| 5 | 67 | 57 | user-defined functions (`function` ... `endfunction`, `analog function`) | 43 + 36 | 19 + 13 | 5 + 8 |
| 6 | 84 | 21 | `string` variables and parameters | 80 + 20 | - | 4 + 1 |
| 7 | 71 | 31 | named port connections, ordered parameter overrides and hierarchical names (`u (.p(a))`, `#(1, 2)`, `u.v.b`) | 25 + 17 | 6 + 7 | 40 + 7 |
| 8 | 79 | 18 | `connectmodule` and `connectrules` (LRM 7.7, 7.8) | - | - | 79 + 18 |
| 9 | 71 | 12 | delay control `#d` statements and intra-assignment delays | - | 44 + 8 | 27 + 4 |
| 10 | 43 | 39 | `generate` / `genvar` | 32 + 30 | 10 + 8 | 1 + 1 |
| 11 | 36 | 30 | `paramset` (LRM 6.4) | 32 + 28 | - | 4 + 2 |
| 12 | 26 | 39 | `specparam` and `specify` blocks, timing checks (1364 clauses 14, 15) | - | 21 + 34 | 5 + 5 |
| 13 | 51 | 12 | ANSI-style port declarations in the module header (`module m(input a, ...)`) | 5 + 0 | 45 + 9 | 1 + 3 |
| 14 | 51 | 12 | array variables (`real x[0:3]`, `integer i[1:4]`) and memories (`reg [7:0] m [0:15]`) | 45 + 9 | 6 + 3 | - |
| 15 | 31 | 30 | user-defined primitives: `primitive` ... `table` (1364 clause 8) | - | 29 + 25 | 2 + 5 |
| 16 | 37 | 20 | assignment patterns / array literals (`'{...}`) | 35 + 20 | - | 2 + 0 |
| 17 | 29 | 21 | attribute instances `(* ... *)` | 18 + 13 | 4 + 5 | 7 + 3 |
| 18 | 27 | 22 | operators and operand forms the expression parser lacks (`<<`, `>>`, `&`, `\|`, `^`, `~`, port access `I(<p>)`, ...) | 23 + 21 | 3 + 1 | 1 + 0 |
| 19 | 32 | 12 | array parameters and ranged parameter declarations (`parameter real p[0:2]`, `parameter [3:0] p`) | 24 + 11 | 8 + 1 | - |
| 20 | 27 | 17 | loops: `for`, `while`, `repeat`, `forever` | 14 + 14 | 10 + 2 | 3 + 1 |

Per-language cells are `legal + reject`. The tables below give clauses, examples and messages.

### Verilog-A

1059 legal fixtures refused, in 79 groups; 486 reject fixtures refused at one of the same gaps, 118 refused with a diagnostic no legal fixture hits (possibly the right refusal; unverifiable until the legal twin compiles).

| # | legal | +reject | missing feature | clauses cited (fixtures) | two examples | vamsc says |
|---:|---:|---:|---|---|---|---|
| 1 | 269 | 62 | built-in functions, analog operators and system functions vamsc does not know (`$limit`, `absdelay`, `transition`, ...) | LRM 4.5 (60), LRM 4.6 (34), LRM 9.14 (33) | `verilog-a/annex_a_syntax/identifier_details_positive.va`<br>`verilog-a/ch09_system_tasks/ceil.va` | `` VA0316 unknown function `ddx` ``<br>merged: 20 x `` VA0316 unknown function `ddx` ``; 17 x `` VA0316 unknown function `transition` ``; 15 x `` VA0316 unknown function `white_noise` ``; 14 x `` VA0316 unknown function `absdelay` ``; and 81 more |
| 2 | 70 | 37 | event control statements `@(...)` (analog events `cross`/`above`/`timer`/`initial_step`, digital `@`) | LRM 5.10 (57), LRM 9.5 (8), LRM A.6 (4) | `verilog-a/annex_a_syntax/event_control.va`<br>`verilog-a/ch05_analog_behavior/final_step_on_finish.va` | `` VA0205 expected a statement, found `@` `` |
| 3 | 80 | 20 | `string` variables and parameters | LRM 9.5 (52), LRM 9.4 (26), LRM 3.3 (16) | `verilog-a/annex_a_syntax/system_task_null_argument_space.va`<br>`verilog-a/ch09_system_tasks/l_format_library_cell.va` | `` VA0208 keyword `string` is reserved by the language but not implemented yet `` |
| 4 | 43 | 36 | user-defined functions (`function` ... `endfunction`, `analog function`) | LRM 4.7 (23), LRM 4.2 (8), LRM A.2 (6) | `verilog-a/annex_a_syntax/analog_function.va`<br>`verilog-a/ch04_expressions/own_expm1_function_warns.va` | `` VA0208 keyword `function` is reserved by the language but not implemented yet `` |
| 5 | 32 | 30 | `generate` / `genvar` | LRM 6.6 (22), LRM 6.9 (7), LRM 5.9 (4) | `verilog-a/annex_a_syntax/case_generate.va`<br>`verilog-a/ch06_hierarchy/generate_if_instantiates_one_arm.va` | `` VA0208 keyword `genvar` is reserved by the language but not implemented yet ``<br>merged: 23 x `` VA0208 keyword `genvar` is reserved by the language but not implemented yet ``; 9 x `` VA0208 keyword `generate` is reserved by the language but not implemented yet `` |
| 6 | 32 | 28 | `paramset` (LRM 6.4) | LRM 6.4 (32), LRM 3.4 (3), LRM 9.16 (3) | `verilog-a/annex_a_syntax/paramset.va`<br>`verilog-a/ch06_hierarchy/paramset_parameter_inside_range.va` | `` VA0203 expected a module, nature or discipline declaration, found keyword `paramset` `` |
| 7 | 35 | 20 | assignment patterns / array literals (`'{...}`) | LRM 4.5 (22), LRM 4.6 (8), LRM 3.4 (4) | `verilog-a/ch03_data_types/string_parameter_range.va`<br>`verilog-a/ch04_expressions/noise_table_card_knots.va` | `` VA0201 expected `)`, found an invalid token ``<br>merged: 17 x `` VA0201 expected `)`, found an invalid token `'{`  [in a statement starting with `<id>`] ``; 15 x `` VA0001 invalid character `'{` in source text ``; 3 x `` VA0201 expected `)`, found an invalid token `'{`  [in a statement starting with `parameter`] `` |
| 8 | 45 | 9 | array variables (`real x[0:3]`, `integer i[1:4]`) and memories (`reg [7:0] m [0:15]`) | LRM 9.21 (19), LRM 3.2 (14), LRM 5.7 (7) | `verilog-a/annex_a_syntax/expression_primaries.va`<br>`verilog-a/ch05_analog_behavior/held_array_after_a_pruned_held_scalar.va` | `` VA0201 expected `;`, found `[` ``<br>merged: 39 x `` VA0201 expected `;`, found `[`  [in a statement starting with `real`] ``; 6 x `` VA0201 expected `;`, found `[`  [in a statement starting with `integer`] `` |
| 9 | 23 | 21 | operators and operand forms the expression parser lacks (`<<`, `>>`, `&`, `\|`, `^`, `~`, port access `I(<p>)`, ...) | LRM 4.2 (10), LRM 5.4 (7), LRM 6.3 (3) | `verilog-a/annex_c_analog_subset/rc_34_port_access_read_accepted.va`<br>`verilog-a/ch04_expressions/port_access.va` | `` VA0202 expected an expression, found `<` ``<br>merged: 7 x `` VA0202 expected an expression, found `<`  [in a statement starting with `<macro>`] ``; 4 x `` VA0202 expected an expression, found `<`  [in a statement starting with `<id>`] ``; 2 x `` VA0202 expected an expression, found `>`  [in a statement starting with `localparam`] ``; 2 x `` VA0202 expected an expression, found `<`  [in a statement starting with `parameter`] ``; and 7 more |
| 10 | 31 | 12 | based and sized integer literals (`4'b1010`, `'h3f`) | LRM 2.6 (12), LRM 4.2 (6), LRM 3.4 (6) | `verilog-a/annex_a_syntax/operators.va`<br>`verilog-a/ch03_data_types/dependent_control_shift_mixed_folded.va` | `` VA0001 invalid character `'` in source text ``<br>merged: 29 x `` VA0001 invalid character `'<base>` in source text ``; 1 x `` VA0201 expected `;`, found an invalid token `'<base>`  [in a statement starting with `parameter`] ``; 1 x `` VA0201 expected `;`, found an invalid token `'<base>`  [in a statement starting with `<id>`] `` |
| 11 | 25 | 17 | named port connections, ordered parameter overrides and hierarchical names (`u (.p(a))`, `#(1, 2)`, `u.v.b`) | LRM 6.2 (8), LRM 6.3 (5), LRM 5.6 (4) | `verilog-a/ch01_intro/signal_continuity_through_hierarchy.va`<br>`verilog-a/ch06_hierarchy/multiple_instances_unsupported.va` | `` VA0201 expected `.`, found number `3.0` ``<br>merged: 9 x `` VA0201 expected `.`, found number `<number>`  [in a statement starting with `<id>`] ``; 8 x `` VA0202 expected an expression, found `.`  [in a statement starting with `<id>`] ``; 6 x `` VA0201 expected `)`, found `.`  [in a statement starting with `<id>`] ``; 2 x `` VA0201 expected `;`, found `.`  [in a statement starting with `<id>`] `` |
| 12 | 24 | 11 | array parameters and ranged parameter declarations (`parameter real p[0:2]`, `parameter [3:0] p`) | LRM 3.4 (10), LRM 4.5 (8), LRM 4.2 (6) | `verilog-a/annex_a_syntax/expressions.va`<br>`verilog-a/ch04_expressions/assignment_pattern_group.va` | `` VA0201 expected `=`, found `[` ``<br>merged: 22 x `` VA0201 expected `=`, found `[`  [in a statement starting with `parameter`] ``; 1 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `parameter`] ``; 1 x `` VA0201 expected `;`, found `[`  [in a statement starting with `parameter`] `` |
| 13 | 19 | 14 | vectors: ranges on nets, regs and ports (`reg [7:0] r`, `electrical [0:3] bus`) | LRM 6.5 (10), LRM 3.6 (3), LRM 5.5 (3) | `verilog-a/ch03_data_types/nodeset_02_nodeset_bus_null_element.va`<br>`verilog-a/ch06_hierarchy/hierarchy_overview_instances_and_overrides.va` | `` VA0201 expected an identifier, found `[` ``<br>merged: 12 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `electrical`] ``; 6 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `inout`] ``; 1 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `input`] `` |
| 14 | 18 | 13 | attribute instances `(* ... *)` | LRM 2.9 (11), LRM 3.4 (3), LRM 3.2 (3) | `verilog-a/annex_a_syntax/attributes_comments_identifiers.va`<br>`verilog-a/ch03_data_types/desc_net_rows.va` | `` VA0204 expected a module item, found `(` ``<br>merged: 10 x `` VA0204 expected a module item, found `(*`  [in a statement starting with `(`] ``; 4 x `` VA0203 expected a module, nature or discipline declaration, found `(*`  [in a statement starting with `(`] ``; 3 x `` VA0205 expected a statement, found `(*` ``; 1 x `` VA0204 expected a module item, found `(*`  [in a statement starting with `<macro>`] `` |
| 15 | 14 | 14 | loops: `for`, `while`, `repeat`, `forever` | LRM 5.9 (10), LRM 5.11 (2), LRM 4.6 (1) | `verilog-a/ch04_expressions/noise_coefficient_beside_a_loop.va`<br>`verilog-a/ch05_analog_behavior/repeat_single.va` | `` VA0208 keyword `for` is reserved by the language but not implemented yet ``<br>merged: 9 x `` VA0208 keyword `for` is reserved by the language but not implemented yet ``; 2 x `` VA0201 expected `<+`, `=` or `<=`, found identifier `<id>`  [in a statement starting with `repeat`] ``; 2 x `` VA0208 keyword `while` is reserved by the language but not implemented yet ``; 1 x `` VA0201 expected `<+`, `=` or `<=`, found keyword `begin`  [in a statement starting with `repeat`] `` |
| 16 | 9 | 16 | standard disciplines or natures missing from disciplines.vams (`voltage`, `current`, `rotational`, ...) | LRM 1.3 (5), LRM D.1 (4), LRM 5.4 (3) | `verilog-a/annex_d_standard_definitions/literal_electrical_disciplines.va`<br>`verilog-a/ch01_intro/flow_signal_flow.va` | `` VA0302 cannot find discipline `voltage` in this scope ``<br>merged: 5 x `` VA0302 cannot find discipline `voltage` in this scope ``; 1 x `` VA0302 cannot find discipline `kinematic` in this scope ``; 1 x `` VA0302 cannot find discipline `magnetic` in this scope ``; 1 x `` VA0302 cannot find discipline `rotational` in this scope ``; and 1 more |
| 17 | 12 | 12 | `defparam` | LRM 6.3 (11), LRM 6.4 (5), 1364 12.2 (2) | `verilog-a/annex_a_syntax/defparam.va`<br>`verilog-a/ch06_hierarchy/hierarchy_defparam_source_order.va` | `` VA0208 keyword `defparam` is reserved by the language but not implemented yet `` |
| 18 | 19 | 0 | VA0201 expected `)`, found `.`  [in a statement starting with `<macro>`] | LRM 6.7 (10), LRM 5.5 (8), LRM 3.6 (4) | `verilog-a/annex_c_analog_subset/spice_primitive.va`<br>`verilog-a/ch05_analog_behavior/parallel_instances_own_unnamed_branch.va` | `` VA0201 expected `)`, found `.` `` |
| 19 | 10 | 9 | `aliasparam` | LRM 3.4 (9), LRM 6.3 (2), LRM 9.18 (2) | `verilog-a/annex_a_syntax/declarations.va`<br>`verilog-a/ch03_data_types/multiple_aliases_point_to_one_parameter.va` | `` VA0201 expected `;`, found `=` `` |
| 20 | 12 | 7 | declarations inside a named or unnamed block (`begin : b real x; ...`) | LRM 5.3 (5), LRM 6.8 (4), LRM 5.10 (3) | `verilog-a/annex_a_syntax/named_block_declares.va`<br>`verilog-a/ch05_analog_behavior/shadowed_block_locals_hold_independently.va` | `` VA0208 keyword `real` is reserved by the language but not implemented yet ``<br>merged: 8 x `` VA0208 keyword `real` is reserved by the language but not implemented yet ``; 2 x `` VA0208 keyword `integer` is reserved by the language but not implemented yet ``; 2 x `` VA0208 keyword `parameter` is reserved by the language but not implemented yet `` |
| 21 | 9 | 10 | derived natures (`nature child : parent`) | LRM 3.6 (6), LRM 4.5 (3), LRM 5.5 (2) | `verilog-a/annex_a_syntax/nature_declaration.va`<br>`verilog-a/ch03_data_types/idt_nature_related_overrides.va` | `` VA0201 expected a nature attribute such as `units`, `access` or `abstol`, found `:` `` |
| 22 | 15 | 4 | hierarchical system parameters on instances (`.$mfactor(...)`, `$xposition`, ...) | LRM 6.3 (15), LRM 9.18 (7), LRM 3.12 (3) | `verilog-a/ch06_hierarchy/geometric_position_sets_a_layout_dependent_value.va`<br>`verilog-a/ch06_hierarchy/mfactor_multiplies_flow_noise_power.va` | `` VA0201 expected an identifier, found system identifier `$mfactor` ``<br>merged: 9 x `` VA0201 expected an identifier, found system identifier `$mfactor`  [in a statement starting with `<id>`] ``; 5 x `` VA0201 expected an identifier, found system identifier `$xposition`  [in a statement starting with `<id>`] ``; 1 x `` VA0201 expected an identifier, found system identifier `$yposition`  [in a statement starting with `<id>`] `` |
| 23 | 9 | 8 | concatenation and replication (`{a, b}`, `{4{x}}`) | LRM 4.2 (6), LRM 6.5 (2), LRM A.8 (2) | `verilog-a/annex_a_syntax/concatenated_port.va`<br>`verilog-a/ch04_expressions/replication.va` | `` VA0201 expected `;`, found an invalid token ``<br>merged: 6 x `` VA0201 expected `;`, found an invalid token `{`  [in a statement starting with `<id>`] ``; 3 x `` VA0001 invalid character `{` in source text `` |
| 24 | 10 | 4 | `case` statements | LRM 5.8 (5), LRM A.6 (2), LRM 5.1 (1) | `verilog-a/annex_a_syntax/behavioral_statements.va`<br>`verilog-a/ch05_analog_behavior/case_first_matching_item_wins.va` | `` VA0208 keyword `case` is reserved by the language but not implemented yet `` |
| 25 | 9 | 5 | escaped identifiers (`\name `) | LRM 2.8 (8), LRM B (3), LRM 10.4 (2) | `verilog-a/annex_b_keywords/escaped_keyword.va`<br>`verilog-a/ch02_lexical/escaped_keyword.va` | `` VA0001 invalid character `\` in source text `` |
| 26 | 13 | 0 | standard constants missing from constants.vams (`` `P_H ``, `` `P_CELSIUS0 ``, ...) | LRM D.2 (13), LRM D.1 (3), LRM 10.1 (2) | `verilog-a/annex_c_analog_subset/standard_definitions.va`<br>`verilog-a/annex_d_standard_definitions/physical_constants_nist2010.va` | `` VA0101 macro or directive `P_H` is not defined ``<br>merged: 5 x `` VA0101 macro or directive `P_H` is not defined ``; 3 x `` VA0101 macro or directive `P_CELSIUS0` is not defined ``; 2 x `` VA0101 macro or directive `P_C` is not defined ``; 1 x `` VA0101 macro or directive `P_K_NIST2<n>` is not defined ``; and 2 more |
| 27 | 7 | 5 | VA0600 unknown system task `$discontinuity` | LRM 9.17 (6), LRM 9.7 (3), LRM 4.2 (1) | `verilog-a/ch04_expressions/discontinuity_real_degree.va`<br>`verilog-a/ch09_system_tasks/fatal_on_vetoed_iterate_terminates.va` | `` VA0600 unknown system task `$discontinuity` `` |
| 28 | 8 | 4 | parameter `exclude` ranges | LRM 3.4 (7), LRM 4.3 (1) | `verilog-a/ch03_data_types/parameter_range_legal_endpoints.va`<br>`verilog-a/ch03_data_types/range_card_value_inside.va` | `` VA0201 expected `;`, found keyword `exclude` `` |
| 29 | 9 | 2 | VA0308 type mismatch: expected a number, found a string | LRM 2.7 (6), LRM 2.3 (4), LRM A.8 (1) | `verilog-a/annex_a_syntax/string_literal.va`<br>`verilog-a/ch02_lexical/string_escapes.va` | `VA0308 type mismatch: expected a number, found a string` |
| 30 | 10 | 1 | compiler directives not known (`` `pragma ``, `` `unconnected_drive ``, `` `__LINE__ ``, ...) | LRM 10.1 (6), LRM 6.2 (5), LRM 10.7 (4) | `verilog-a/ch10_directives/file_macro.va`<br>`verilog-a/ch10_directives/unconnected_drive_pulls_an_input_high.va` | `` VA0101 macro or directive `unconnected_drive` is not defined ``<br>merged: 5 x `` VA0101 macro or directive `unconnected_drive` is not defined ``; 3 x `` VA0101 macro or directive `__LINE__` is not defined ``; 1 x `` VA0101 macro or directive `__FILE__` is not defined ``; 1 x `` VA0101 macro or directive `pragma` is not defined `` |
| 31 | 9 | 2 | several parameters in one declaration (`parameter a = 1, b = 2;`) | LRM 6.3 (2), LRM A.4 (1), LRM G.2 (1) | `verilog-a/annex_g_change_history/generate_replaced_by_analog_for.va`<br>`verilog-a/ch05_analog_behavior/vector_access.va` | `` VA0201 expected `;`, found `,` `` |
| 32 | 6 | 4 | conditional generate constructs at module level (`if (P) begin ... end`) and other statements where a module item is expected | LRM 6.6 (5), 1364 12.4 (1), LRM 6.4 (1) | `verilog-a/ch06_hierarchy/generate_block_attribute_then_end.va`<br>`verilog-a/ch06_hierarchy/if_generate_values_drive_paramset_selection.va` | `` VA0208 keyword `if` is reserved by the language but not implemented yet `` |
| 33 | 7 | 2 | VA0201 expected `<+`, `=` or `<=`, found `:`  [in a statement starting with `<id>`] | LRM 5.6 (6), LRM D.1 (1), LRM A.6 (1) | `verilog-a/annex_a_syntax/indirect_contribution.va`<br>`verilog-a/ch05_analog_behavior/indirect_contribution.va` | `` VA0201 expected `<+`, `=` or `<=`, found `:` `` |
| 34 | 8 | 1 | `ground` declarations | LRM 1.3 (5), LRM 3.6 (5), LRM H (1) | `verilog-a/annex_h_glossary/reference_node.va`<br>`verilog-a/ch03_data_types/domainless_discipline.va` | `` VA0208 keyword `ground` is reserved by the language but not implemented yet `` |
| 35 | 5 | 3 | VA0207 `analog` is not part of Verilog-A | LRM 10.6 (5), LRM 10.1 (1) | `verilog-a/ch10_directives/begin_keywords_1364_1995.va`<br>`verilog-a/ch10_directives/begin_keywords_region_survives_the_include_that_opened_it.va` | `` VA0207 `analog` is not part of Verilog-A `` |
| 36 | 6 | 2 | VA0309 `ddt` takes <n> argument(s), but <n> were given | LRM 4.5 (6), LRM A.8 (1), LRM D.1 (1) | `verilog-a/annex_a_syntax/abstol_nature_identifier.va`<br>`verilog-a/ch04_expressions/ddt_forms_are_the_time_derivative.va` | `` VA0309 `ddt` takes 1 argument(s), but 2 were given `` |
| 37 | 4 | 4 | module parameter port list (`module m #(parameter ...)`) | LRM 6.2 (3), LRM A.1 (2), LRM 6.3 (2) | `verilog-a/annex_a_syntax/parameter_port_list.va`<br>`verilog-a/ch06_hierarchy/parameter_list_forms.va` | `` VA0201 expected `;`, found `#` `` |
| 38 | 5 | 2 | VA0600 unknown system task `$bound_step` | LRM 9.17 (4) | `verilog-a/ch05_analog_behavior/spice_sine_source.va`<br>`verilog-a/ch09_system_tasks/bound_step_infinite_is_no_bound.va` | `` VA0600 unknown system task `$bound_step` `` |
| 39 | 4 | 3 | instance arrays (`u[3:0] (...)`), indexing and part-selects (`a[i]`, `a[3:0]`) | LRM 6.3 (3), LRM 6.2 (3), LRM 6.7 (2) | `verilog-a/ch06_hierarchy/defparam_instance_array_element.va`<br>`verilog-a/ch06_hierarchy/instance_array_range_over_parameter.va` | `` VA0201 expected `;`, found `[` ``<br>merged: 3 x `` VA0201 expected `;`, found `[`  [in a statement starting with `<id>`] ``; 1 x `` VA0201 expected `(`, found `[`  [in a statement starting with `<id>`] `` |
| 40 | 5 | 2 | net declarations with an assignment, delay, strength or initial value (`wire w = a;`, `wire #5 w;`, `electrical p = 2.75;`) | LRM 3.6 (5), LRM F.2 (1) | `verilog-a/ch03_data_types/net_nodeset.va`<br>`verilog-a/ch03_data_types/nodeset_hierarchical_declaration.va` | `` VA0201 expected `;`, found `=` `` |
| 41 | 6 | 1 | variable declaration with an initializer (`integer i = 0;`, `real x = 1.0;`, `reg r = 0;`) | LRM 3.2 (4), LRM 3.3 (2), LRM 4.2 (1) | `verilog-a/ch03_data_types/integer_negate_and_abs_wrap_in_a_constant.va`<br>`verilog-a/ch03_data_types/string_literal_to_integral.va` | `` VA0201 expected `;`, found `=` `` |
| 42 | 6 | 0 | VA0902 this analog operator is not implemented yet | LRM 4.5 (5), LRM 3.6 (1), LRM 5.6 (1) | `verilog-a/ch03_data_types/idt_nature_self_reference.va`<br>`verilog-a/ch05_analog_behavior/rlc.va` | `VA0902 this analog operator is not implemented yet` |
| 43 | 5 | 0 | ANSI-style port declarations in the module header (`module m(input a, ...)`) | LRM 6.5 (5), LRM A.1 (1), LRM A.2 (1) | `verilog-a/annex_a_syntax/module_ports.va`<br>`verilog-a/ch06_hierarchy/inout_port.va` | `` VA0201 expected an identifier, found keyword `input` ``<br>merged: 3 x `` VA0201 expected an identifier, found keyword `input`  [in a statement starting with `module`] ``; 1 x `` VA0201 expected an identifier, found keyword `inout`  [in a statement starting with `module`] ``; 1 x `` VA0201 expected an identifier, found keyword `output`  [in a statement starting with `module`] `` |
| 44 | 4 | 1 | VA0202 expected an expression, found `,`  [in a statement starting with `<id>`] | LRM 4.5 (2), LRM 6.2 (2), LRM 9.19 (1) | `verilog-a/ch04_expressions/filter_null_zeros_argument.va`<br>`verilog-a/ch06_hierarchy/blank_ordered_connection_unsupported.va` | `` VA0202 expected an expression, found `,` `` |
| 45 | 4 | 1 | VA0309 `idt` takes <n> to <n> argument(s), but <n> were given | LRM 4.5 (4) | `verilog-a/ch04_expressions/idt.va`<br>`verilog-a/ch04_expressions/idt_hold_revert.va` | `` VA0309 `idt` takes 1 to 2 argument(s), but 3 were given `` |
| 46 | 2 | 2 | VA0105 cannot find include file <string> | LRM D.3 (2), LRM 10.4 (1) | `verilog-a/annex_d_standard_definitions/driver_access_guard_idempotent.va`<br>`verilog-a/annex_d_standard_definitions/driver_access_include.va` | `VA0105 cannot find include file "driver_access.vams"` |
| 47 | 1 | 3 | VA0201 expected `)`, found `.`  [in a statement starting with `analog`] | LRM 5.5 (1), LRM 6.7 (1) | `verilog-a/ch05_analog_behavior/hierarchical_named_branch_access.va` | `` VA0201 expected `)`, found `.` `` |
| 48 | 3 | 1 | VA0201 expected a nature name, found `.`  [in a statement starting with `flow`] | LRM 3.6 (3), LRM 5.5 (1) | `verilog-a/ch03_data_types/derived_nature_from_discipline.va`<br>`verilog-a/ch03_data_types/discipline_override.va` | `` VA0201 expected a nature name, found `.` `` |
| 49 | 4 | 0 | VA0202 expected an expression, found keyword `potential`  [in a statement starting with `<macro>`] | LRM 5.5 (2), LRM 3.13 (1), LRM 1.3 (1) | `verilog-a/ch03_data_types/access_name_shadow.va`<br>`verilog-a/ch05_analog_behavior/generic_access.va` | `` VA0202 expected an expression, found keyword `potential` `` |
| 50 | 4 | 0 | VA0206 nesting is deeper than <n> levels | LRM 5.8 (1) | `verilog-a/annex_a_syntax/long_sum_under_the_nesting_limit.va`<br>`verilog-a/annex_a_syntax/sum_chain_past_the_old_parser_limit.va` | `VA0206 nesting is deeper than 1000 levels` |
| 51 | 2 | 2 | VA0302 cannot find net `<id>` in this scope | LRM 1.3 (1), LRM 3.6 (1), LRM 6.5 (1) | `verilog-a/ch03_data_types/implicit_net_solution.va`<br>`verilog-a/ch06_hierarchy/undeclared_interconnect_port_binding.va` | `` VA0302 cannot find net `implicit_link` in this scope `` |
| 52 | 1 | 3 | VA0310 analog operator `ddt` is used inside a conditionally executed statement | LRM 4.5 (1), LRM 5.8 (1) | `verilog-a/ch05_analog_behavior/conditional_ddt_parameter_variable.va` | `` VA0310 analog operator `ddt` is used inside a conditionally executed statement `` |
| 53 | 1 | 3 | VA0313 net `<id>` has no discipline | LRM 6.5 (1), LRM 3.6 (1) | `verilog-a/ch06_hierarchy/untyped_child_port_passed_to_an_instance.va` | `` VA0313 net `c` has no discipline `` |
| 54 | 3 | 1 | other module header forms | LRM 6.5 (3), LRM A.1 (2) | `verilog-a/annex_a_syntax/named_port.va`<br>`verilog-a/annex_a_syntax/null_port_connects_nothing.va` | `` VA0201 expected an identifier, found `.` ``<br>merged: 2 x `` VA0201 expected an identifier, found `.`  [in a statement starting with `module`] ``; 1 x `` VA0201 expected `)`, found `,`  [in a statement starting with `module`] `` |
| 55 | 1 | 2 | VA0107 macro `<id>` expands to itself | LRM 10.4 (1) | `verilog-a/ch10_directives/macro_expansion_past_the_old_128_limit.va` | `` VA0107 macro `M66` expands to itself `` |
| 56 | 1 | 2 | VA0201 expected `potential`, `flow` or `domain`, found identifier `<id>` | LRM A.1 (1), LRM 3.6 (1) | `verilog-a/ch03_data_types/discipline_user_attributes.va` | `` VA0201 expected `potential`, `flow` or `domain`, found identifier `max_voltage` `` |
| 57 | 2 | 1 | VA0202 expected an expression, found `)`  [in a statement starting with `<id>`] | LRM 6.3 (2), LRM 6.4 (1) | `verilog-a/ch06_hierarchy/hierarchy_empty_named_parameter.va`<br>`verilog-a/ch06_hierarchy/hierarchy_empty_paramset_tie.va` | `` VA0202 expected an expression, found `)` `` |
| 58 | 2 | 1 | VA0502 module `<id>` instantiates itself | LRM 6.2 (2) | `verilog-a/ch06_hierarchy/instance_tree_64_levels.va`<br>`verilog-a/ch06_hierarchy/instance_tree_65_levels.va` | `` VA0502 module `e64` instantiates itself `` |
| 59 | 3 | 0 | `macromodule` | LRM A.1 (2), LRM 6.2 (1) | `verilog-a/annex_a_syntax/macromodule.va`<br>`verilog-a/annex_a_syntax/macromodule_contributes.va` | `` VA0203 expected a module, nature or discipline declaration, found identifier `macromodule` `` |

20 more group(s) with fewer than 3 fixtures each (24 legal fixtures in all): see `gaps.tsv`.


**Illegal input accepted (96 fixtures): checks vamsc does not make.** Each is a rule of its own; by chapter, with the clauses cited:

| chapter | fixtures | clauses cited (fixtures) | two examples |
|---|---:|---|---|
| verilog-a/ch03_data_types | 17 | LRM 3.6 (8), LRM 3.4 (4), LRM 3.13 (2), LRM 4.2 (2) | `verilog-a/ch03_data_types/annex_d_access_v_included_rejected.va`<br>`verilog-a/ch03_data_types/idt_nature_string_rejected.va` |
| verilog-a/annex_b_keywords | 15 | LRM B (15), LRM 2.8 (5) | `verilog-a/annex_b_keywords/07b_switch_primitive_keywords.va`<br>`verilog-a/annex_b_keywords/macromodule_keyword.va` |
| verilog-a/ch04_expressions | 15 | LRM 4.3 (8), LRM 4.2 (5), LRM 4.6 (1), LRM 3.2 (1) | `verilog-a/ch04_expressions/dc_sweep_variables_carry_to_next_point.va`<br>`verilog-a/ch04_expressions/pow_negative_base_fractional_exponent_rejected.va` |
| verilog-a/ch10_directives | 15 | LRM 10.4 (4), LRM 10.6 (3), LRM 10.1 (3), LRM 10.5 (3) | `verilog-a/ch10_directives/begin_keywords_vams.va`<br>`verilog-a/ch10_directives/end_keywords_unmatched.va` |
| verilog-a/ch05_analog_behavior | 11 | LRM 5.4 (8), LRM 5.6 (3), LRM 3.2 (1), LRM 4.6 (1) | `verilog-a/ch05_analog_behavior/conditional_variable_retains.va`<br>`verilog-a/ch05_analog_behavior/implicit_flow_equation_is_solved.va` |
| verilog-a/ch09_system_tasks | 7 | LRM 9.7 (5), LRM 9.15 (2) | `verilog-a/ch09_system_tasks/fatal_finish_number_2_exit_status.va`<br>`verilog-a/ch09_system_tasks/info_in_dc_sweep_reports_swept_value.va` |
| verilog-a/ch01_intro | 4 | LRM 1.3 (3), LRM 5.4 (3), LRM 3.6 (1), LRM 3.4 (1) | `verilog-a/ch01_intro/flow_antisymmetry.va`<br>`verilog-a/ch01_intro/potential_and_flow.va` |
| verilog-a/ch06_hierarchy | 3 | LRM 6.3 (1), LRM A.4 (1), LRM 6.5 (1) | `verilog-a/ch06_hierarchy/hierarchy_duplicate_parameter_rejected.va`<br>`verilog-a/ch06_hierarchy/parameter_list_empty_override_rejected.va` |
| verilog-a/annex_a_syntax | 2 | LRM 2.3 (1), LRM A.9 (1), LRM 3.13 (1), LRM A.1 (1) | `verilog-a/annex_a_syntax/reject_A_9_4_vertical_tab_is_not_white_space.va`<br>`verilog-a/annex_a_syntax/source_text.va` |
| verilog-a/annex_c_analog_subset | 2 | LRM 10.4 (2), LRM C.12 (2), LRM 10.1 (1), LRM 10.5 (1) | `verilog-a/annex_c_analog_subset/compiler_directives.va`<br>`verilog-a/annex_c_analog_subset/define_vams_macro_text_rejected.va` |
| verilog-a/annex_g_change_history | 2 | LRM 3.6 (1), LRM G.1 (1), LRM G.2 (1), LRM A.6 (1) | `verilog-a/annex_g_change_history/max_nature_attribute_rejected.va`<br>`verilog-a/annex_g_change_history/null_statement_unconditional_rejected.va` |
| verilog-a/ch02_lexical | 2 | LRM 2.5 (1), LRM 2.3 (1) | `verilog-a/ch02_lexical/65b_unary_of_unary_rejected.va`<br>`verilog-a/ch02_lexical/vertical_tab_is_not_white_space.va` |
| verilog-a/exhaustive | 1 | - | `verilog-a/exhaustive/real_arithmetic.va` |

### Verilog

785 legal fixtures refused, in 55 groups; 370 reject fixtures refused at one of the same gaps, 65 refused with a diagnostic no legal fixture hits (possibly the right refusal; unverifiable until the legal twin compiles).

| # | legal | +reject | missing feature | clauses cited (fixtures) | two examples | vamsc says |
|---:|---:|---:|---|---|---|---|
| 1 | 295 | 75 | vectors: ranges on nets, regs and ports (`reg [7:0] r`, `electrical [0:3] bus`) | 1364 17.2 (58), 1364 5.2 (21), 1364 9.7 (18) | `verilog/03_lexical_conventions/case_item_statement_attribute.v`<br>`verilog/11_scheduling/auto_state_never_written.v` | `` VA0201 expected an identifier, found `[` ``<br>merged: 241 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `reg`] ``; 21 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `wire`] ``; 16 x `` VA0201 expected `;`, found `[`  [in a statement starting with `reg`] ``; 9 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `input`] ``; and 3 more |
| 2 | 57 | 16 | based and sized integer literals (`4'b1010`, `'h3f`) | 1364 17.1 (10), LRM 8.5 (8), 1364 5.1 (7) | `verilog/03_lexical_conventions/lexical_decimal_unknown.v`<br>`verilog/07_gate_switch_level/switch_mos.v` | `` VA0001 invalid character `'` in source text ``<br>merged: 55 x `` VA0001 invalid character `'<base>` in source text ``; 1 x `` VA0201 expected `)`, found an invalid token `'<base>`  [in a statement starting with `$display`] ``; 1 x `` VA0201 expected `;`, found an invalid token `'<base>`  [in a statement starting with `<id>`] `` |
| 3 | 21 | 34 | `specparam` and `specify` blocks, timing checks (1364 clauses 14, 15) | 1364 14.2 (5), 1364 14.3 (4), 1364 A.7 (4) | `verilog/04_data_types/specparam_module_body_delay.v`<br>`verilog/14_specify_blocks/x_transition_delays.v` | `VA0207 a net declaration with a discipline is not part of Verilog`<br>merged: 14 x `` VA0207 a net declaration with a discipline is not part of Verilog  [in a statement starting with `specify`] ``; 6 x `` VA0204 expected a module item, found identifier `specify` ``; 1 x `` VA0207 a net declaration with a discipline is not part of Verilog  [in a statement starting with `specparam`] `` |
| 4 | 45 | 9 | ANSI-style port declarations in the module header (`module m(input a, ...)`) | 1364 12.3 (8), 1364 15.3 (6), 1364 14.6 (5) | `verilog/04_data_types/type_net_array.v`<br>`verilog/15_timing_checks/fullskew_checks_both_orders.v` | `` VA0201 expected an identifier, found keyword `input` ``<br>merged: 36 x `` VA0201 expected an identifier, found keyword `input`  [in a statement starting with `module`] ``; 7 x `` VA0201 expected an identifier, found keyword `output`  [in a statement starting with `module`] ``; 2 x `` VA0201 expected an identifier, found keyword `inout`  [in a statement starting with `module`] `` |
| 5 | 29 | 25 | user-defined primitives: `primitive` ... `table` (1364 clause 8) | 1364 8.1 (16), LRM A.5 (11), 1364 8.5 (4) | `verilog/08_udp/definition_placement.v`<br>`verilog/08_udp/udp_65_inputs.v` | `` VA0203 expected a module, nature or discipline declaration, found identifier `primitive` `` |
| 6 | 44 | 8 | delay control `#d` statements and intra-assignment delays | 1364 15.5 (11), 1364 15.2 (6), 1364 17.7 (5) | `verilog/03_lexical_conventions/directive_takes_effect_when_read.v`<br>`verilog/15_timing_checks/removal.v` | `` VA0205 expected a statement, found `#` `` |
| 7 | 16 | 20 | tasks (`task` ... `endtask`) | 1364 10.2 (10), LRM 1.1 (5), 1364 10.3 (3) | `verilog/10_tasks_functions/automatic_activation_events.v`<br>`verilog/10_tasks_functions/static_task_item_hierarchical.v` | `VA0207 a net declaration with a discipline is not part of Verilog`<br>merged: 14 x `` VA0207 a net declaration with a discipline is not part of Verilog  [in a statement starting with `task`] ``; 2 x `` VA0202 expected an expression, found keyword `input`  [in a statement starting with `task`] `` |
| 8 | 18 | 17 | `config` blocks and library map files (1364 clause 13) | 1364 13.3 (16), 1364 13.5 (5), 1364 13.4 (3) | `verilog/13_configuration/cell_use_binds_named_cell.v`<br>`verilog/13_configuration/config_named_like_module.v` | `` VA0203 expected a module, nature or discipline declaration, found identifier `config` `` |
| 9 | 30 | 5 | net types beyond `wire` (`tri`, `wand`, `wor`, `supply0/1`, `trireg`, `uwire`, ...) and `time` variables | 1364 4.6 (9), LRM A.2 (8), LRM 1.1 (8) | `verilog/04_data_types/capacitive_network_figure_4_2.v`<br>`verilog/07_gate_switch_level/tranif0_rtranif0_weak_reduction.v` | `` VA0204 expected a module item, found identifier `trireg` ``<br>merged: 5 x `` VA0204 expected a module item, found identifier `trireg` ``; 5 x `` VA0207 a net declaration with a discipline is not part of Verilog  [in a statement starting with `supply1`] ``; 4 x `` VA0207 a net declaration with a discipline is not part of Verilog  [in a statement starting with `wand`] ``; 3 x `` VA0207 a net declaration with a discipline is not part of Verilog  [in a statement starting with `time`] ``; and 7 more |
| 10 | 19 | 13 | user-defined functions (`function` ... `endfunction`, `analog function`) | 1364 10.4 (11), 1364 A.2 (4), 1364 4.10 (2) | `verilog/03_lexical_conventions/subroutine_statement_attribute.v`<br>`verilog/10_tasks_functions/disable_block_in_function.v` | `` VA0208 keyword `function` is reserved by the language but not implemented yet `` |
| 11 | 13 | 18 | gate and switch primitives (`and`, `nand`, `pullup`, `tran`, ...) | 1364 7.1 (4), 1364 7.14 (3), LRM A.3 (3) | `verilog/07_gate_switch_level/every_primitive.v`<br>`verilog/07_gate_switch_level/primitive_pull_ignored_polarity.v` | `` VA0208 keyword `or` is reserved by the language but not implemented yet ``<br>merged: 2 x `` VA0208 keyword `or` is reserved by the language but not implemented yet ``; 2 x `` VA0204 expected a module item, found identifier `pullup` ``; 1 x `` VA0204 expected a module item, found identifier `and` ``; 1 x `` VA0201 expected `.`, found number `<number>`  [in a statement starting with `and`] ``; and 7 more |
| 12 | 12 | 16 | VA0902 a system task in a digital process is not implemented yet | 1364 17.1 (3), 1364 19.3 (3), 1364 3.3 (1) | `verilog/03_lexical_conventions/block_comment_no_nest.v`<br>`verilog/17_system_tasks/string_parameter_prints_decimal.v` | `VA0902 a system task in a digital process is not implemented yet` |
| 13 | 21 | 7 | compiler directives not known (`` `pragma ``, `` `unconnected_drive ``, `` `__LINE__ ``, ...) | 1364 28.4 (14), 1364 28.3 (6), 1364 19.9 (4) | `verilog/19_compiler_directives/pragma_unrecognized_no_effect.v`<br>`verilog/28_protected_envelopes/protect_encrypt_agent_metadata.v` | `` VA0101 macro or directive `pragma` is not defined ``<br>merged: 17 x `` VA0101 macro or directive `pragma` is not defined ``; 4 x `` VA0101 macro or directive `unconnected_drive` is not defined `` |
| 14 | 9 | 16 | built-in functions, analog operators and system functions vamsc does not know (`$limit`, `absdelay`, `transition`, ...) | 1364 17.2 (5), 1364 17.9 (2), LRM 9.5 (2) | `verilog/17_system_tasks/append_writes_at_end.v`<br>`verilog/17_system_tasks/fscanf.v` | `` VA0316 unknown function `$fopen` ``<br>merged: 5 x `` VA0316 unknown function `$fopen` ``; 1 x `` VA0316 unknown function `$dist_exponential` ``; 1 x `` VA0316 unknown function `$dist_uniform` ``; 1 x `` VA0316 unknown function `$sqrt` ``; and 1 more |
| 15 | 14 | 10 | named events and event arrays (`event e;`) | 1364 9.7 (9), 1364 A.2 (2), 1364 10.2 (2) | `verilog/09_behavioral_modeling/event_array.v`<br>`verilog/09_behavioral_modeling/named_event_silent_always.v` | `VA0207 a net declaration with a discipline is not part of Verilog` |
| 16 | 10 | 8 | `generate` / `genvar` | 1364 12.4 (6), 1364 12.5 (2), 1364 A.9 (2) | `verilog/12_hierarchy/generate_block_continuous_assign.v`<br>`verilog/12_hierarchy/instance_select.v` | `` VA0208 keyword `genvar` is reserved by the language but not implemented yet ``<br>merged: 8 x `` VA0208 keyword `genvar` is reserved by the language but not implemented yet ``; 2 x `` VA0208 keyword `generate` is reserved by the language but not implemented yet `` |
| 17 | 9 | 5 | net declarations with an assignment, delay, strength or initial value (`wire w = a;`, `wire #5 w;`, `electrical p = 2.75;`) | 1364 6.1 (3), 1364 7.14 (3), LRM A.2 (3) | `verilog/04_data_types/net_declaration_drive_strength.v`<br>`verilog/07_gate_switch_level/unordered_delay_triples.v` | `` VA0201 expected an identifier, found `#` ``<br>merged: 4 x `` VA0201 expected an identifier, found `#`  [in a statement starting with `wire`] ``; 3 x `` VA0201 expected an identifier, found `(`  [in a statement starting with `wire`] ``; 2 x `` VA0201 expected `;`, found `=`  [in a statement starting with `wire`] `` |
| 18 | 6 | 7 | named port connections, ordered parameter overrides and hierarchical names (`u (.p(a))`, `#(1, 2)`, `u.v.b`) | 1364 13.2 (3), LRM A.1 (2), 1364 A.1 (2) | `verilog/13_configuration/command_line_search_order.v`<br>`verilog/13_configuration/resolution_order.v` | `` VA0201 expected `.`, found number `1` `` |
| 19 | 10 | 2 | loops: `for`, `while`, `repeat`, `forever` | 1364 9.8 (3), 1364 9.7 (2), 1364 10.3 (2) | `verilog/09_behavioral_modeling/named_block_reg.v`<br>`verilog/09_behavioral_modeling/untimed_loop_under_budget.v` | `` VA0201 expected `<+`, `=` or `<=`, found keyword `begin` ``<br>merged: 2 x `` VA0201 expected `<+`, `=` or `<=`, found keyword `begin`  [in a statement starting with `repeat`] ``; 2 x `` VA0201 expected `<+`, `=` or `<=`, found system identifier `$display`  [in a statement starting with `wait`] ``; 2 x `` VA0201 expected `<+`, `=` or `<=`, found identifier `<id>`  [in a statement starting with `disable`] ``; 2 x `` VA0208 keyword `for` is reserved by the language but not implemented yet ``; and 2 more |
| 20 | 9 | 2 | continuous assignment forms (`assign (strong0, weak1) ...`, lists, vector targets) | 1364 7.10 (6), LRM A.2 (5), 1364 6.1 (5) | `verilog/06_assignments/assign_drive_strength.v`<br>`verilog/07_gate_switch_level/highz_half_strength.v` | `` VA0201 expected an identifier, found `(` `` |
| 21 | 9 | 2 | delays on continuous assignments and instances (`assign #d`, `#(...)` on a gate) | 1364 6.1 (6), LRM A.6 (4), LRM 8.5 (4) | `verilog/04_data_types/net_x_before_delayed_driver.v`<br>`verilog/06_assignments/assign_delay_turnoff.v` | `` VA0201 expected `;`, found `#` `` |
| 22 | 9 | 1 | VA0902 assigning a variable in a digital process is not implemented yet | 1364 3.7 (2), 1364 17.1 (2), 1364 A.9 (2) | `verilog/03_lexical_conventions/ams_lexical_long_distinct.v`<br>`verilog/17_system_tasks/real_c_flags.v` | `VA0902 assigning a variable in a digital process is not implemented yet` |
| 23 | 4 | 5 | VA0600 unknown system task `$q_initialize` | 1364 17.6 (4), LRM 9.9 (3) | `verilog/17_system_tasks/q_full.v`<br>`verilog/17_system_tasks/queue_order_payload.v` | `` VA0600 unknown system task `$q_initialize` `` |
| 24 | 8 | 1 | array parameters and ranged parameter declarations (`parameter real p[0:2]`, `parameter [3:0] p`) | 1364 4.10 (3), 1364 5.2 (2), 1364 12.2 (2) | `verilog/04_data_types/parameter_range_selects.v`<br>`verilog/12_hierarchy/override_type_and_range.v` | `` VA0201 expected an identifier, found `[` ``<br>merged: 5 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `parameter`] ``; 2 x `` VA0201 expected `;`, found `[`  [in a statement starting with `localparam`] ``; 1 x `` VA0201 expected `;`, found `[`  [in a statement starting with `parameter`] `` |
| 25 | 6 | 3 | array variables (`real x[0:3]`, `integer i[1:4]`) and memories (`reg [7:0] m [0:15]`) | 1364 4.8 (3), 1364 9.2 (2), 1364 9.7 (2) | `verilog/04_data_types/native_real_arrays.v`<br>`verilog/10_tasks_functions/native_real_subroutines.v` | `` VA0201 expected `;`, found `[` ``<br>merged: 3 x `` VA0201 expected `;`, found `[`  [in a statement starting with `real`] ``; 3 x `` VA0201 expected `;`, found `[`  [in a statement starting with `integer`] `` |
| 26 | 4 | 5 | attribute instances `(* ... *)` | 1364 3.8 (3), 1364 A.9 (1) | `verilog/03_lexical_conventions/attribute_positions.v`<br>`verilog/03_lexical_conventions/examples.v` | `` VA0203 expected a module, nature or discipline declaration, found `(` ``<br>merged: 3 x `` VA0203 expected a module, nature or discipline declaration, found `(*`  [in a statement starting with `(`] ``; 1 x `` VA0205 expected a statement, found `(*` `` |
| 27 | 6 | 3 | several parameters in one declaration (`parameter a = 1, b = 2;`) | 1364 9.7 (1), LRM 5.10 (1), 1364 12.8 (1) | `verilog/09_behavioral_modeling/event_arrays.v`<br>`verilog/12_hierarchy/parameter_assignment_forms.v` | `` VA0201 expected `;`, found `,` `` |
| 28 | 6 | 2 | declarations inside a named or unnamed block (`begin : b real x; ...`) | 1364 9.8 (2), 1364 A.6 (2), 1364 12.5 (1) | `verilog/09_behavioral_modeling/block_name_reference.v`<br>`verilog/12_hierarchy/scope_lexical_shadow.v` | `` VA0208 keyword `integer` is reserved by the language but not implemented yet ``<br>merged: 3 x `` VA0208 keyword `integer` is reserved by the language but not implemented yet ``; 2 x `` VA0208 keyword `reg` is reserved by the language but not implemented yet ``; 1 x `` VA0208 keyword `parameter` is reserved by the language but not implemented yet `` |
| 29 | 6 | 2 | escaped identifiers (`\name `) | 1364 3.7 (5), LRM 2.8 (4), 1364 B (1) | `verilog/03_lexical_conventions/ams_lexical_escaped_ascii.v`<br>`verilog/03_lexical_conventions/ams_lexical_punctuation_identity.v` | `` VA0001 invalid character `\` in source text `` |
| 30 | 5 | 3 | other module header forms | 1364 A.1 (4), 1364 12.3 (1), 1364 12.1 (1) | `verilog/12_hierarchy/explicit_port_names.v`<br>`verilog/A_formal_syntax/b_A_1_3_null_port.v` | `` VA0201 expected an identifier, found `.` ``<br>merged: 2 x `` VA0201 expected an identifier, found `.`  [in a statement starting with `module`] ``; 2 x `` VA0201 expected `)`, found `,`  [in a statement starting with `module`] ``; 1 x `` VA0201 expected `)`, found `[`  [in a statement starting with `module`] `` |
| 31 | 3 | 4 | module parameter port list (`module m #(parameter ...)`) | 1364 4.10 (2), 1364 4.8 (1), 1364 A.1 (1) | `verilog/04_data_types/port_list_parameter_defparam.v`<br>`verilog/04_data_types/time_parameter_is_unsigned_64.v` | `` VA0201 expected `;`, found `#` `` |
| 32 | 1 | 5 | conditional generate constructs at module level (`if (P) begin ... end`) and other statements where a module item is expected | 1364 9.3 (1) | `verilog/09_behavioral_modeling/assignment_assign_deassign.v` | `` VA0208 keyword `assign` is reserved by the language but not implemented yet `` |
| 33 | 3 | 1 | concatenation and replication (`{a, b}`, `{4{x}}`) | 1364 4.8 (1), 1364 5.1 (1), 1364 12.3 (1) | `verilog/05_expressions/real_operand_results.v`<br>`verilog/12_hierarchy/select_and_concatenation_ports.v` | `` VA0001 invalid character `{` in source text ``<br>merged: 2 x `` VA0001 invalid character `{` in source text ``; 1 x `` VA0201 expected `)`, found an invalid token `{`  [in a statement starting with `$display`] `` |
| 34 | 3 | 1 | operators and operand forms the expression parser lacks (`<<`, `>>`, `&`, `\|`, `^`, `~`, port access `I(<p>)`, ...) | 1364 4.10 (1), 1364 5 (1), 1364 5.1 (1) | `verilog/04_data_types/localparam_from_parameter.v`<br>`verilog/05_expressions/constant_operands.v` | `` VA0202 expected an expression, found `<` ``<br>merged: 2 x `` VA0202 expected an expression, found `<`  [in a statement starting with `localparam`] ``; 1 x `` VA0202 expected an expression, found `<`  [in a statement starting with `$display`] `` |
| 35 | 2 | 2 | other characters the lexer refuses | 1364 19.5 (1), 1364 19.3 (1) | `verilog/19_compiler_directives/include_relative_file.v`<br>`verilog/19_compiler_directives/macro_text_1800_forms_warn.v` | `` VA0201 expected `)`, found an invalid token ``<br>merged: 1 x `` VA0201 expected `)`, found an invalid token `)`  [in a statement starting with `initial`] ``; 1 x `` VA0001 invalid character ``` in source text `` |
| 36 | 1 | 3 | other declarations vamsc parses as a discipline net in Verilog | 1364 12.5 (1), LRM 2.8 (1), 1364 3.7 (1) | `verilog/03_lexical_conventions/ams_lexical_escaped_hierarchy.v` | `VA0207 a net declaration with a discipline is not part of Verilog` |
| 37 | 1 | 3 | typed port declarations (`output reg q`, `input integer i`, `input real x`) | 1364 A.2 (1) | `verilog/A_formal_syntax/b_A_2_2_1_net_and_variable_types.v` | `` VA0201 expected an identifier, found keyword `integer` `` |
| 38 | 1 | 2 | VA0201 expected `)`, found `.`  [in a statement starting with `initial`] | 1364 17.3 (1) | `verilog/17_system_tasks/printtimescale_names_parameter.v` | `` VA0201 expected `)`, found `.` `` |
| 39 | 1 | 2 | VA0502 module `<id>` instantiates itself | 1364 12.1 (1) | `verilog/12_hierarchy/hierarchy_deeper_than_64.v` | `` VA0502 module `m64` instantiates itself `` |
| 40 | 2 | 1 | VA0600 unknown system task `$timeformat` | 1364 17.3 (2), LRM 9.6 (2) | `verilog/17_system_tasks/timeformat_default_call.v`<br>`verilog/17_system_tasks/timeformat_runtime_arguments.v` | `` VA0600 unknown system task `$timeformat` `` |
| 41 | 1 | 2 | `case` statements | 1364 A.6 (1) | `verilog/A_formal_syntax/grammar_nullable_statement.v` | `` VA0208 keyword `case` is reserved by the language but not implemented yet `` |
| 42 | 1 | 2 | event control statements `@(...)` (analog events `cross`/`above`/`timer`/`initial_step`, digital `@`) | 1364 9.7 (1), LRM 8.5 (1) | `verilog/09_behavioral_modeling/sched_implicit_event_exclusion.v` | `` VA0205 expected a statement, found `@` `` |

13 more group(s) with fewer than 3 fixtures each (15 legal fixtures in all): see `gaps.tsv`.


**Illegal input accepted (11 fixtures): checks vamsc does not make.** Each is a rule of its own; by chapter, with the clauses cited:

| chapter | fixtures | clauses cited (fixtures) | two examples |
|---|---:|---|---|
| verilog/12_hierarchy | 3 | 1364 12.3 (3) | `verilog/12_hierarchy/input_declared_reg_rejected.v`<br>`verilog/12_hierarchy/output_to_variable_rejected.v` |
| verilog/13_configuration | 3 | 1364 13.2 (3) | `verilog/13_configuration/config_in_map_rejected.v`<br>`verilog/13_configuration/library_without_path_rejected.v` |
| verilog/09_behavioral_modeling | 2 | 1364 9.9 (2) | `verilog/09_behavioral_modeling/always_without_statement_rejected.v`<br>`verilog/09_behavioral_modeling/initial_without_statement_rejected.v` |
| verilog/A_formal_syntax | 2 | LRM A.1 (2), 1364 A.1 (2) | `verilog/A_formal_syntax/b_A_1_1_include_without_path_rejected.v`<br>`verilog/A_formal_syntax/b_A_1_1_include_without_semicolon_rejected.v` |
| verilog/19_compiler_directives | 1 | 1364 19.11 (1) | `verilog/19_compiler_directives/begin_keywords_2005_under_2001_rejected.v` |

### Verilog-AMS

431 legal fixtures refused, in 61 groups; 159 reject fixtures refused at one of the same gaps, 28 refused with a diagnostic no legal fixture hits (possibly the right refusal; unverifiable until the legal twin compiles).

| # | legal | +reject | missing feature | clauses cited (fixtures) | two examples | vamsc says |
|---:|---:|---:|---|---|---|---|
| 1 | 79 | 18 | `connectmodule` and `connectrules` (LRM 7.7, 7.8) | LRM 7.8 (45), LRM F.2 (24), LRM 7.7 (17) | `verilog-ams/annex_a_syntax/connectrules_declaration.va`<br>`verilog-ams/ch07_mixed_signal/discipline_and_direction_overrides.va` | `` VA0203 expected a module, nature or discipline declaration, found keyword `connectmodule` ``<br>merged: 65 x `` VA0203 expected a module, nature or discipline declaration, found keyword `connectmodule` ``; 14 x `` VA0203 expected a module, nature or discipline declaration, found keyword `connectrules` `` |
| 2 | 46 | 25 | based and sized integer literals (`4'b1010`, `'h3f`) | LRM 7.3 (26), LRM 8.5 (14), LRM 8.4 (12) | `verilog-ams/annex_a_syntax/case_equality_in_analog.va`<br>`verilog-ams/ch07_mixed_signal/kcl_node_solved_at_every_mixed_point.va` | `` VA0001 invalid character `'` in source text `` |
| 3 | 40 | 7 | named port connections, ordered parameter overrides and hierarchical names (`u (.p(a))`, `#(1, 2)`, `u.v.b`) | LRM E.2 (29), LRM 6.7 (27), LRM E.3 (23) | `spice/cccs_inside_a_spice_subcircuit.va`<br>`spice/primitive_vpulse.va` | `` VA0202 expected an expression, found `.` ``<br>merged: 19 x `` VA0202 expected an expression, found `.`  [in a statement starting with `<id>`] ``; 15 x `` VA0201 expected `)`, found `.`  [in a statement starting with `<id>`] ``; 4 x `` VA0201 expected `;`, found `.`  [in a statement starting with `<id>`] ``; 2 x `` VA0201 expected `.`, found number `<number>`  [in a statement starting with `<id>`] `` |
| 4 | 30 | 9 | vectors: ranges on nets, regs and ports (`reg [7:0] r`, `electrical [0:3] bus`) | LRM 7.3 (15), LRM 8.4 (4), LRM A.2 (3) | `verilog-ams/annex_a_syntax/digital_declaration_forms_in_va.va`<br>`verilog-ams/ch07_mixed_signal/guarded_d2a_holds.va` | `` VA0201 expected an identifier, found `[` ``<br>merged: 24 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `reg`] ``; 2 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `wire`] ``; 2 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `electrical`] ``; 1 x `` VA0201 expected `;`, found `[`  [in a statement starting with `reg`] ``; and 1 more |
| 5 | 23 | 8 | `initial` where vamsc does not have it (analog `initial` blocks; `initial` in Verilog-A/AMS files) | LRM 9.20 (10), LRM 5.2 (8), LRM 9.13 (3) | `verilog-ams/annex_a_syntax/analog_initial.va`<br>`verilog-ams/ch09_system_tasks/analog_node_alias.va` | `` VA0208 keyword `initial` is reserved by the language but not implemented yet `` |
| 6 | 27 | 4 | delay control `#d` statements and intra-assignment delays | LRM 5.10 (7), LRM 7.3 (6), LRM A.7 (3) | `verilog-ams/annex_a_syntax/child_output_reg_drives_parent_wire.va`<br>`verilog-ams/ch07_mixed_signal/explicit_d2a_per_delta_cycle.va` | `` VA0205 expected a statement, found `#` `` |
| 7 | 23 | 7 | event expressions in `always @(...)` beyond a signal list (`cross(...)`, `absdelta(...)`, `driver_update`) | LRM 5.10 (22), LRM 8.4 (5), LRM 7.3 (5) | `verilog-ams/ch05_analog_behavior/absdelta_direction_change.va`<br>`verilog-ams/ch07_mixed_signal/absdelta_runtime_reversal.va` | `` VA0201 expected `)`, found `(` `` |
| 8 | 13 | 2 | event control statements `@(...)` (analog events `cross`/`above`/`timer`/`initial_step`, digital `@`) | LRM 5.10 (9), LRM 7.3 (6), LRM A.6 (1) | `verilog-ams/annex_a_syntax/named_event_trigger.va`<br>`verilog-ams/ch07_mixed_signal/analog_event_variable_drives_wreal_assign.va` | `` VA0205 expected a statement, found `@` `` |
| 9 | 7 | 7 | built-in functions, analog operators and system functions vamsc does not know (`$limit`, `absdelay`, `transition`, ...) | LRM E.3 (3), LRM 9.17 (3), LRM 9.18 (2) | `spice/limit_fet.va`<br>`spice/mfactor_subcircuit.va` | `` VA0316 unknown function `$limit` ``<br>merged: 3 x `` VA0316 unknown function `$limit` ``; 2 x `` VA0316 unknown function `$mfactor` ``; 1 x `` VA0316 unknown function `$clog2` ``; 1 x `` VA0316 unknown function `$sampler` `` |
| 10 | 5 | 8 | user-defined functions (`function` ... `endfunction`, `analog function`) | LRM 4.7 (5), LRM A.2 (1), LRM 7.3 (1) | `verilog-ams/annex_a_syntax/function_input_formals_only.va`<br>`verilog-ams/ch11_vpi/function_call_object.va` | `` VA0208 keyword `function` is reserved by the language but not implemented yet `` |
| 11 | 5 | 6 | gate and switch primitives (`and`, `nand`, `pullup`, `tran`, ...) | LRM A.3 (5), LRM 1.1 (3) | `verilog-ams/annex_a_syntax/gate_instantiation_one_input.va`<br>`verilog-ams/annex_a_syntax/gate_instantiation_unsupported.va` | `` VA0501 cannot find module `and` to instantiate ``<br>merged: 2 x `` VA0501 cannot find module `and` to instantiate ``; 1 x `` VA0208 keyword `or` is reserved by the language but not implemented yet ``; 1 x `` VA0204 expected a module item, found identifier `pulldown` ``; 1 x `` VA0204 expected a module item, found identifier `pullup` `` |
| 12 | 9 | 1 | VA0902 assigning a variable in a digital process is not implemented yet | LRM 7.2 (7), LRM C.7 (3), LRM 7.3 (3) | `verilog-ams/annex_c_analog_subset/digital_initial_accepted.va`<br>`verilog-ams/ch07_mixed_signal/analog_read_of_digital_variable.va` | `VA0902 assigning a variable in a digital process is not implemented yet` |
| 13 | 5 | 5 | `specparam` and `specify` blocks, timing checks (1364 clauses 14, 15) | LRM 1.1 (3), LRM A.2 (3), LRM A.7 (2) | `verilog-ams/annex_a_syntax/specify_block_unsupported.va`<br>`verilog-ams/annex_a_syntax/specparam_module_item_value.va` | `` VA0201 expected `;`, found `=` ``<br>merged: 2 x `` VA0201 expected `;`, found `=`  [in a statement starting with `specparam`] ``; 1 x `` VA0201 expected `;`, found identifier `<id>`  [in a statement starting with `specparam`] ``; 1 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `specparam`] ``; 1 x `` VA0201 expected an identifier, found system identifier `$setup` `` |
| 14 | 7 | 3 | attribute instances `(* ... *)` | LRM E.3 (6), LRM 6.7 (5), LRM 2.9 (4) | `spice/attribute_ignored_on_ordinary_instances.va`<br>`spice/primitive_mixed_discipline_override.va` | `` VA0204 expected a module item, found `(` ``<br>merged: 6 x `` VA0204 expected a module item, found `(*`  [in a statement starting with `(`] ``; 1 x `` VA0201 expected an identifier, found `(*`  [in a statement starting with `module`] `` |
| 15 | 8 | 1 | `ground` declarations | LRM 3.6 (4), LRM 5.4 (3), LRM 6.7 (1) | `verilog-ams/ch06_hierarchy/hierarchical_analog_probes_from_digital.va`<br>`verilog-ams/ch12_vpi_routines/ramp_load.va` | `` VA0208 keyword `ground` is reserved by the language but not implemented yet `` |
| 16 | 6 | 3 | net declarations with an assignment, delay, strength or initial value (`wire w = a;`, `wire #5 w;`, `electrical p = 2.75;`) | LRM A.2 (5), LRM 1.1 (2), 1364 6.1 (1) | `verilog-ams/annex_a_syntax/drive_strength_unsupported.va`<br>`verilog-ams/annex_a_syntax/net_delay_unsupported.va` | `` VA0201 expected an identifier, found `(` ``<br>merged: 2 x `` VA0201 expected an identifier, found `(`  [in a statement starting with `wire`] ``; 2 x `` VA0201 expected an identifier, found `#`  [in a statement starting with `wire`] ``; 1 x `` VA0201 expected `;`, found `=`  [in a statement starting with `electrical`] ``; 1 x `` VA0201 expected `;`, found `=`  [in a statement starting with `wreal`] `` |
| 17 | 7 | 2 | several parameters in one declaration (`parameter a = 1, b = 2;`) | LRM 9.17 (7) | `spice/limit_pnjlimds_bsim_pmos_von_at_old.va`<br>`spice/limit_seed_bsim3_pmos_initjct.va` | `` VA0201 expected `;`, found `,` `` |
| 18 | 5 | 3 | VA0313 net `<id>` has no discipline | LRM 10.2 (4), LRM 1.3 (1), LRM C.4 (1) | `verilog-ams/annex_c_analog_subset/default_discipline_accepted.va`<br>`verilog-ams/ch10_directives/default_discipline_crosses_a_file_boundary.va` | `` VA0313 net `p` has no discipline `` |
| 19 | 6 | 2 | derived natures (`nature child : parent`) | LRM 7.2 (4), LRM 5.5 (4), LRM 7.7 (2) | `verilog-ams/ch07_mixed_signal/figure_7_2_resolveto_two_levels.va`<br>`verilog-ams/ch07_mixed_signal/node_abstol_vector_ports.va` | `` VA0201 expected a nature attribute such as `units`, `access` or `abstol`, found `:` `` |
| 20 | 2 | 6 | instantiating a module from another source file (`//@ files`) or an unknown module | LRM E.2 (2), LRM E.3 (1), LRM E.1 (1) | `spice/spice_module_shadow_warning.va`<br>`spice/spice_supported_model_type_neighbour.va` | `` VA0501 cannot find module `plain_card` to instantiate `` |
| 21 | 2 | 5 | VA0302 cannot find net `<id>` in this scope | LRM 4.4 (1), LRM 7.4 (1), LRM 6.5 (1) | `verilog-ams/ch07_mixed_signal/local_discipline_accessors_across_hierarchy.va`<br>`verilog-ams/ch10_directives/resetall_restores_the_default_nettype.va` | `` VA0302 cannot find net `plain` in this scope `` |
| 22 | 5 | 2 | standard disciplines or natures missing from disciplines.vams (`voltage`, `current`, `rotational`, ...) | LRM 3.7 (4), LRM 6.5 (2), LRM 7.4 (2) | `verilog-ams/annex_c_analog_subset/wreal_accepted.va`<br>`verilog-ams/ch03_data_types/wreal_wire_port_merge.va` | `` VA0302 cannot find discipline `voltage` in this scope ``<br>merged: 3 x `` VA0302 cannot find discipline `voltage` in this scope ``; 2 x `` VA0302 cannot find discipline `wreal` in this scope `` |
| 23 | 2 | 5 | user-defined primitives: `primitive` ... `table` (1364 clause 8) | LRM A.1 (1), LRM A.5 (1), LRM 1.1 (1) | `verilog-ams/annex_a_syntax/udp_declaration_unsupported.va`<br>`verilog-ams/digital/digital_delay_primitive_notation.v` | `` VA0203 expected a module, nature or discipline declaration, found identifier `primitive` `` |
| 24 | 6 | 0 | VA0201 expected `)`, found `.`  [in a statement starting with `<macro>`] | LRM E.2 (6), LRM E.3 (5), LRM 6.7 (5) | `spice/model_card_capacitor_c_and_ic.va`<br>`spice/spice_passive_primitives.va` | `` VA0201 expected `)`, found `.` `` |
| 25 | 4 | 2 | `paramset` (LRM 6.4) | LRM E.3 (4), LRM 6.4 (2), LRM 6.7 (1) | `spice/spice_binning.va`<br>`spice/spice_paramset_shadow_warning.va` | `` VA0203 expected a module, nature or discipline declaration, found keyword `paramset` `` |
| 26 | 2 | 4 | typed port declarations (`output reg q`, `input integer i`, `input real x`) | LRM A.2 (2), LRM A.6 (1) | `verilog-ams/annex_a_syntax/output_variable_port_written.va`<br>`verilog-ams/annex_a_syntax/task_declaration_enabled_from_initial.va` | `` VA0201 expected an identifier, found keyword `integer` ``<br>merged: 1 x `` VA0201 expected an identifier, found keyword `integer`  [in a statement starting with `output`] ``; 1 x `` VA0201 expected an identifier, found keyword `integer`  [in a statement starting with `input`] `` |
| 27 | 4 | 1 | `string` variables and parameters | LRM 9.5 (4), LRM 7.3 (1), LRM 9.4 (1) | `verilog-ams/ch07_mixed_signal/display_binary_operand_analog.va`<br>`verilog-ams/ch09_system_tasks/file_descriptor_shared_across_contexts.va` | `` VA0208 keyword `string` is reserved by the language but not implemented yet `` |
| 28 | 2 | 3 | delays on continuous assignments and instances (`assign #d`, `#(...)` on a gate) | LRM A.6 (1), LRM A.8 (1), LRM A.2 (1) | `verilog-ams/annex_a_syntax/mintypmax_delay_takes_typical.va`<br>`verilog-ams/ch08_scheduling/blocking_assignment_delay.va` | `` VA0201 expected `;`, found `#` ``<br>merged: 1 x `` VA0201 expected `;`, found `#`  [in a statement starting with `assign`] ``; 1 x `` VA0201 expected `;`, found `#`  [in a statement starting with `<id>`] `` |
| 29 | 5 | 0 | escaped identifiers (`\name `) | LRM E.2 (4), LRM 6.7 (4), LRM 2.8 (3) | `spice/spice_digit_names.va`<br>`spice/spice_keyword_names.va` | `` VA0001 invalid character `\` in source text `` |
| 30 | 1 | 3 | ANSI-style port declarations in the module header (`module m(input a, ...)`) | LRM 7.2 (1) | `verilog-ams/ch07_mixed_signal/analog_port.va` | `` VA0201 expected an identifier, found keyword `input` `` |
| 31 | 2 | 2 | VA0202 expected an expression, found `=`  [in a statement starting with `<id>`] | LRM 4.2 (1), LRM C.5 (1), LRM 7.3 (1) | `verilog-ams/annex_c_analog_subset/case_equality_accepted.va`<br>`verilog-ams/ch03_data_types/integer_real_default_init.va` | `` VA0202 expected an expression, found `=` `` |
| 32 | 3 | 1 | loops: `for`, `while`, `repeat`, `forever` | LRM G.2 (1), LRM A.6 (1), LRM 5.9 (1) | `verilog-ams/annex_g_change_history/forever_is_a_digital_loop.va`<br>`verilog-ams/ch11_vpi/assignment_loop_objects.va` | `` VA0208 keyword `for` is reserved by the language but not implemented yet ``<br>merged: 2 x `` VA0208 keyword `for` is reserved by the language but not implemented yet ``; 1 x `` VA0201 expected `<+`, `=` or `<=`, found `#`  [in a statement starting with `forever`] `` |
| 33 | 1 | 2 | `defparam` | LRM A.2 (1), LRM 6.2 (1), LRM F.2 (1) | `verilog-ams/annex_a_syntax/root_anchored_paths.va` | `` VA0208 keyword `defparam` is reserved by the language but not implemented yet `` |
| 34 | 3 | 0 | system tasks as statements (`$strobe`, `$display`, `$finish`, `$fwrite`, ...) | LRM 5.2 (3), LRM 9.7 (3) | `verilog-ams/ch09_system_tasks/error_in_analog_initial_stops_after_initialization.va`<br>`verilog-ams/ch09_system_tasks/fatal_in_analog_initial_skips_simulation.va` | `` VA0204 expected a module item, found system identifier `$display` `` |

27 more group(s) with fewer than 3 fixtures each (36 legal fixtures in all): see `gaps.tsv`.


**Illegal input accepted (10 fixtures): checks vamsc does not make.** Each is a rule of its own; by chapter, with the clauses cited:

| chapter | fixtures | clauses cited (fixtures) | two examples |
|---|---:|---|---|
| verilog-ams/ch10_directives | 3 | LRM 10.2 (1), LRM 10.1 (1), LRM 10.4 (1), LRM 10.5 (1) | `verilog-ams/ch10_directives/default_discipline_qualifier_grammar.va`<br>`verilog-ams/ch10_directives/default_nettype_value_grammar.va` |
| verilog-ams/ch11_vpi | 3 | LRM 5.4 (3), LRM 5.6 (1) | `verilog-ams/ch11_vpi/branch_quantity.va`<br>`verilog-ams/ch11_vpi/potential_contribution_object.va` |
| verilog-ams/annex_b_keywords | 1 | LRM B (1) | `verilog-ams/annex_b_keywords/net_strength_keywords.va` |
| verilog-ams/annex_c_analog_subset | 1 | LRM B (1), LRM C.16 (1) | `verilog-ams/annex_c_analog_subset/connect_reserved.va` |
| verilog-ams/ch03_data_types | 1 | LRM 3.6 (1) | `verilog-ams/ch03_data_types/discrete_domain_with_natures.va` |
| verilog-ams/digital | 1 | LRM 10.6 (1) | `verilog-ams/digital/std_1364_analog_block_rejected.v` |

<!-- generated:end -->
