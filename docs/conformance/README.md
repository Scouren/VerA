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
| Verilog-A | 2065 | 565 | 40 | 551 | 909 | 0 | 0 | 0 |
| Verilog | 1274 | 0 | 1 | 435 | 796 | 0 | 0 | 42 |
| Verilog-AMS | 739 | 43 | 7 | 183 | 428 | 0 | 0 | 78 |
| SPICE | 1110 | 0 | 0 | 0 | 0 | 0 | 0 | 1110 |

By the directory a fixture is filed under, with VPI applications (`.c`) and SPICE decks (`.sp`) apart:

| suite language | total | pass | accepted-unverified | rejected-unverified | fail | crash | timeout | unsupported |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| netlist | 1110 | 0 | 0 | 0 | 0 | 0 | 0 | 1110 |
| spice | 91 | 7 | 7 | 15 | 62 | 0 | 0 | 0 |
| verilog | 1232 | 0 | 1 | 435 | 796 | 0 | 0 | 0 |
| verilog-a | 2065 | 565 | 40 | 551 | 909 | 0 | 0 | 0 |
| verilog-ams | 570 | 36 | 0 | 168 | 366 | 0 | 0 | 0 |
| vpi | 120 | 0 | 0 | 0 | 0 | 0 | 0 | 120 |

What the 3958 fixtures vamsc can be given expect, and what vamsc did:

| expected | fixtures | accepted | refused | crashed | timed out |
|---|---:|---:|---:|---:|---:|
| accept | 0 | 0 | 0 | 0 | 0 |
| run | 2580 | 619 | 1961 | 0 | 0 |
| reject | 1365 | 114 | 1251 | 0 | 0 |
| reject-run | 13 | 9 | 4 | 0 | 0 |

### By chapter

| chapter directory | total | pass | accepted-unverified | rejected-unverified | fail | crash | timeout | unsupported |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| spice/(top) | 91 | 7 | 7 | 15 | 62 | 0 | 0 | 0 |
| verilog-a/annex_a_syntax | 93 | 10 | 3 | 36 | 44 | 0 | 0 | 0 |
| verilog-a/annex_b_keywords | 30 | 6 | 0 | 19 | 5 | 0 | 0 | 0 |
| verilog-a/annex_c_analog_subset | 19 | 5 | 0 | 8 | 6 | 0 | 0 | 0 |
| verilog-a/annex_d_standard_definitions | 31 | 2 | 0 | 6 | 23 | 0 | 0 | 0 |
| verilog-a/annex_g_change_history | 26 | 8 | 0 | 9 | 9 | 0 | 0 | 0 |
| verilog-a/annex_h_glossary | 9 | 8 | 0 | 0 | 1 | 0 | 0 | 0 |
| verilog-a/ch01_intro | 30 | 12 | 0 | 8 | 10 | 0 | 0 | 0 |
| verilog-a/ch02_lexical | 95 | 43 | 0 | 20 | 32 | 0 | 0 | 0 |
| verilog-a/ch03_data_types | 234 | 28 | 2 | 81 | 123 | 0 | 0 | 0 |
| verilog-a/ch04_expressions | 386 | 123 | 22 | 85 | 156 | 0 | 0 | 0 |
| verilog-a/ch05_analog_behavior | 263 | 102 | 0 | 64 | 97 | 0 | 0 | 0 |
| verilog-a/ch06_hierarchy | 288 | 26 | 9 | 102 | 151 | 0 | 0 | 0 |
| verilog-a/ch08_scheduling | 18 | 14 | 1 | 1 | 2 | 0 | 0 | 0 |
| verilog-a/ch09_system_tasks | 364 | 96 | 2 | 81 | 185 | 0 | 0 | 0 |
| verilog-a/ch10_directives | 112 | 38 | 1 | 31 | 42 | 0 | 0 | 0 |
| verilog-a/combined | 22 | 10 | 0 | 0 | 12 | 0 | 0 | 0 |
| verilog-a/exhaustive | 45 | 34 | 0 | 0 | 11 | 0 | 0 | 0 |
| verilog-ams/annex_a_syntax | 73 | 2 | 0 | 30 | 41 | 0 | 0 | 0 |
| verilog-ams/annex_b_keywords | 6 | 1 | 0 | 5 | 0 | 0 | 0 | 0 |
| verilog-ams/annex_c_analog_subset | 22 | 1 | 0 | 6 | 15 | 0 | 0 | 0 |
| verilog-ams/annex_f_resolution | 24 | 3 | 0 | 4 | 17 | 0 | 0 | 0 |
| verilog-ams/annex_g_change_history | 1 | 0 | 0 | 0 | 1 | 0 | 0 | 0 |
| verilog-ams/ch01_intro | 2 | 0 | 0 | 1 | 1 | 0 | 0 | 0 |
| verilog-ams/ch02_lexical | 10 | 0 | 0 | 6 | 4 | 0 | 0 | 0 |
| verilog-ams/ch03_data_types | 15 | 0 | 0 | 6 | 9 | 0 | 0 | 0 |
| verilog-ams/ch04_expressions | 7 | 0 | 0 | 6 | 1 | 0 | 0 | 0 |
| verilog-ams/ch05_analog_behavior | 29 | 0 | 0 | 11 | 18 | 0 | 0 | 0 |
| verilog-ams/ch06_hierarchy | 14 | 0 | 0 | 5 | 9 | 0 | 0 | 0 |
| verilog-ams/ch07_mixed_signal | 213 | 5 | 0 | 53 | 155 | 0 | 0 | 0 |
| verilog-ams/ch08_scheduling | 23 | 0 | 0 | 6 | 17 | 0 | 0 | 0 |
| verilog-ams/ch09_system_tasks | 48 | 1 | 0 | 12 | 35 | 0 | 0 | 0 |
| verilog-ams/ch10_directives | 19 | 4 | 0 | 2 | 13 | 0 | 0 | 0 |
| verilog-ams/ch11_vpi | 58 | 19 | 0 | 2 | 8 | 0 | 0 | 29 |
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

None: vamsc neither crashed, hung nor reported an internal error on any fixture.

## The gap list

Legal fixtures vamsc refused, grouped by the feature its **first** diagnostic stands for, most fixtures first. `legal` counts the legal fixtures; `+reject` counts the `//! reject` fixtures refused at the same gap (they are `rejected-unverified`: refused, but for the gap, not for the rule they test). A fixture is counted once, under its first diagnostic, so a group's count is the number of fixtures that get *past this point* when the feature lands, not the number that then pass: most need more than one feature. Groups under 3 fixtures are in `gaps.tsv` only.

### All three languages: the largest groups

| # | legal | +reject | missing feature | Verilog-A | Verilog | Verilog-AMS |
|---:|---:|---:|---|---:|---:|---:|
| 1 | 795 | 259 | VA0902 this construct (`<id>`) is not implemented yet | 120 + 59 | 528 + 137 | 147 + 63 |
| 2 | 84 | 57 | built-in functions, analog operators and system functions vamsc does not know (`$limit`, `absdelay`, `transition`, ...) | 68 + 40 | 13 + 13 | 3 + 4 |
| 3 | 91 | 22 | `string` variables and parameters | 87 + 21 | - | 4 + 1 |
| 4 | 59 | 41 | user-defined functions (`function` ... `endfunction`, `analog function`) | 54 + 36 | - | 5 + 5 |
| 5 | 79 | 18 | `connectmodule` and `connectrules` (LRM 7.7, 7.8) | - | - | 79 + 18 |
| 6 | 79 | 13 | VA0902 this construct (`delay-stmt`) is not implemented yet | - | 60 + 10 | 19 + 3 |
| 7 | 49 | 37 | `paramset` (LRM 6.4) | 45 + 35 | - | 4 + 2 |
| 8 | 45 | 20 | assignment patterns / array literals (`'{...}`) | 43 + 20 | - | 2 + 0 |
| 9 | 29 | 26 | standard disciplines or natures missing from disciplines.vams (`voltage`, `current`, `rotational`, ...) | 10 + 17 | - | 19 + 9 |
| 10 | 19 | 33 | VA0902 a system task in a digital process is not implemented yet | - | 19 + 33 | - |
| 11 | 21 | 28 | `specparam` and `specify` blocks, timing checks (1364 clauses 14, 15) | - | 19 + 28 | 2 + 0 |
| 12 | 27 | 18 | VA0902 this construct (`genvar`) is not implemented yet | 19 + 15 | 8 + 3 | - |
| 13 | 33 | 9 | compiler directives not known (`` `pragma ``, `` `unconnected_drive ``, `` `__LINE__ ``, ...) | 10 + 1 | 21 + 8 | 2 + 0 |
| 14 | 26 | 15 | vectors: ranges on nets, regs and ports (`reg [7:0] r`, `electrical [0:3] bus`) | 22 + 14 | - | 4 + 1 |
| 15 | 19 | 21 | tasks (`task` ... `endtask`) | - | 18 + 20 | 1 + 1 |
| 16 | 25 | 12 | VA0902 this construct (`event-decl`) is not implemented yet | - | 14 + 10 | 11 + 2 |
| 17 | 26 | 10 | `initial` where vamsc does not have it (analog `initial` blocks; `initial` in Verilog-A/AMS files) | 2 + 0 | - | 24 + 10 |
| 18 | 20 | 14 | VA0902 this construct (`function`) is not implemented yet | - | 19 + 11 | 1 + 3 |
| 19 | 23 | 10 | array parameters and ranged parameter declarations (`parameter real p[0:2]`, `parameter [3:0] p`) | 23 + 10 | - | - |
| 20 | 13 | 14 | VA0902 this construct (`generate`) is not implemented yet | 10 + 10 | 2 + 4 | 1 + 0 |

Per-language cells are `legal + reject`. The tables below give clauses, examples and messages.

### Verilog-A

766 legal fixtures refused, in 70 groups; 396 reject fixtures refused at one of the same gaps, 155 refused with a diagnostic no legal fixture hits (possibly the right refusal; unverifiable until the legal twin compiles).

| # | legal | +reject | missing feature | clauses cited (fixtures) | two examples | vamsc says |
|---:|---:|---:|---|---|---|---|
| 1 | 120 | 59 | VA0902 this construct (`<id>`) is not implemented yet | LRM 4.2 (28), LRM 3.2 (18), LRM 9.21 (18) | `verilog-a/annex_a_syntax/concatenated_port.va`<br>`verilog-a/ch04_expressions/white_noise_declaration_initializer.va` | `` VA0902 this construct (`concat`) is not implemented yet `` |
| 2 | 87 | 21 | `string` variables and parameters | LRM 9.5 (54), LRM 9.4 (30), LRM 3.3 (17) | `verilog-a/annex_a_syntax/system_task_null_argument_space.va`<br>`verilog-a/ch09_system_tasks/ftell.va` | `` VA0208 keyword `string` is reserved by the language but not implemented yet `` |
| 3 | 68 | 40 | built-in functions, analog operators and system functions vamsc does not know (`$limit`, `absdelay`, `transition`, ...) | LRM 9.13 (26), LRM 9.5 (22), LRM 9.12 (5) | `verilog-a/annex_c_analog_subset/analog_context_system_functions.va`<br>`verilog-a/ch09_system_tasks/fwrite.va` | `` VA0316 unknown function `$fopen` ``<br>merged: 21 x `` VA0316 unknown function `$fopen` ``; 4 x `` VA0316 unknown function `$arandom` ``; 4 x `` VA0316 unknown function `$rdist_exponential` ``; 3 x `` VA0316 unknown function `$bitstoreal` ``; and 22 more |
| 4 | 54 | 36 | user-defined functions (`function` ... `endfunction`, `analog function`) | LRM 4.7 (30), LRM 4.2 (8), LRM A.2 (6) | `verilog-a/annex_a_syntax/analog_function.va`<br>`verilog-a/ch04_expressions/noise_source_inside_array_pattern_argument.va` | `` VA0208 keyword `function` is reserved by the language but not implemented yet `` |
| 5 | 45 | 35 | `paramset` (LRM 6.4) | LRM 6.4 (45), LRM 6.3 (11), LRM 6.9 (4) | `verilog-a/annex_a_syntax/paramset.va`<br>`verilog-a/ch06_hierarchy/paramset_outer_defparam_selection_parameter.va` | `` VA0203 expected a module, nature or discipline declaration, found keyword `paramset` `` |
| 6 | 43 | 20 | assignment patterns / array literals (`'{...}`) | LRM 4.5 (24), LRM 4.6 (8), LRM 3.4 (6) | `verilog-a/annex_a_syntax/parameter_declarations.va`<br>`verilog-a/ch04_expressions/laplace_zd_dc_gain.va` | `` VA0201 expected `)`, found an invalid token ``<br>merged: 19 x `` VA0201 expected `)`, found an invalid token `'{`  [in a statement starting with `<id>`] ``; 15 x `` VA0001 invalid character `'{` in source text ``; 4 x `` VA0201 expected `)`, found an invalid token `'{`  [in a statement starting with `parameter`] ``; 3 x `` VA0201 expected `;`, found an invalid token `'{`  [in a statement starting with `real`] ``; and 1 more |
| 7 | 22 | 14 | vectors: ranges on nets, regs and ports (`reg [7:0] r`, `electrical [0:3] bus`) | LRM 6.5 (11), LRM 5.5 (4), LRM 3.6 (3) | `verilog-a/annex_g_change_history/generate_replaced_by_analog_for.va`<br>`verilog-a/ch06_hierarchy/hierarchy_overview_instances_and_overrides.va` | `` VA0201 expected an identifier, found `[` `` |
| 8 | 19 | 15 | VA0902 this construct (`genvar`) is not implemented yet | LRM 6.6 (13), LRM 6.9 (4), LRM 3.5 (2) | `verilog-a/annex_a_syntax/generate.va`<br>`verilog-a/ch06_hierarchy/generate_loop_4097_instances.va` | `` VA0902 this construct (`genvar`) is not implemented yet `` |
| 9 | 23 | 10 | array parameters and ranged parameter declarations (`parameter real p[0:2]`, `parameter [3:0] p`) | LRM 3.4 (10), LRM 4.5 (8), LRM 4.2 (6) | `verilog-a/annex_a_syntax/expressions.va`<br>`verilog-a/ch04_expressions/assignment_pattern.va` | `` VA0201 expected `=`, found `[` `` |
| 10 | 10 | 17 | standard disciplines or natures missing from disciplines.vams (`voltage`, `current`, `rotational`, ...) | LRM 1.3 (6), LRM D.1 (4), LRM 5.4 (3) | `verilog-a/annex_d_standard_definitions/literal_electrical_disciplines.va`<br>`verilog-a/ch01_intro/mixed_conservative_signal_flow.va` | `` VA0302 cannot find discipline `voltage` in this scope ``<br>merged: 6 x `` VA0302 cannot find discipline `voltage` in this scope ``; 1 x `` VA0302 cannot find discipline `kinematic` in this scope ``; 1 x `` VA0302 cannot find discipline `magnetic` in this scope ``; 1 x `` VA0302 cannot find discipline `rotational` in this scope ``; and 1 more |
| 11 | 10 | 12 | operators and operand forms the expression parser lacks (`<<`, `>>`, `&`, `\|`, `^`, `~`, port access `I(<p>)`, ...) | LRM 5.4 (7), LRM 3.12 (2), LRM 4.4 (2) | `verilog-a/annex_c_analog_subset/rc_34_port_access_read_accepted.va`<br>`verilog-a/ch05_analog_behavior/port_branch_own_port_inside_instance.va` | `` VA0202 expected an expression, found `<` ``<br>merged: 6 x `` VA0202 expected an expression, found `<`  [in a statement starting with `<macro>`] ``; 2 x `` VA0202 expected an expression, found `<`  [in a statement starting with `<id>`] ``; 2 x `` VA0201 expected an identifier, found `<`  [in a statement starting with `branch`] `` |
| 12 | 11 | 10 | `aliasparam` | LRM 3.4 (10), LRM 6.3 (3), LRM 9.18 (2) | `verilog-a/annex_a_syntax/declarations.va`<br>`verilog-a/ch03_data_types/multiple_aliases_point_to_one_parameter.va` | `` VA0201 expected `;`, found `=` `` |
| 13 | 10 | 10 | VA0902 this construct (`generate`) is not implemented yet | LRM 6.6 (9), LRM 6.9 (2), LRM A.4 (2) | `verilog-a/annex_a_syntax/case_generate.va`<br>`verilog-a/ch06_hierarchy/generate_direct_nesting.va` | `` VA0902 this construct (`generate`) is not implemented yet `` |
| 14 | 9 | 10 | derived natures (`nature child : parent`) | LRM 3.6 (6), LRM 4.5 (3), LRM 5.5 (2) | `verilog-a/annex_a_syntax/nature_declaration.va`<br>`verilog-a/ch03_data_types/idt_nature_related_overrides.va` | `` VA0201 expected a nature attribute such as `units`, `access` or `abstol`, found `:` `` |
| 15 | 15 | 3 | hierarchical system parameters on instances (`.$mfactor(...)`, `$xposition`, ...) | LRM 6.3 (15), LRM 9.18 (7), LRM 3.12 (3) | `verilog-a/ch06_hierarchy/geometric_position_sets_a_layout_dependent_value.va`<br>`verilog-a/ch06_hierarchy/mfactor_multiplies_flow_noise_power.va` | `` VA0201 expected an identifier, found system identifier `$mfactor` ``<br>merged: 9 x `` VA0201 expected an identifier, found system identifier `$mfactor`  [in a statement starting with `<id>`] ``; 5 x `` VA0201 expected an identifier, found system identifier `$xposition`  [in a statement starting with `<id>`] ``; 1 x `` VA0201 expected an identifier, found system identifier `$yposition`  [in a statement starting with `<id>`] `` |
| 16 | 10 | 5 | VA0304 access function `<id>` takes one branch, or one or two nets | LRM 5.5 (5), LRM 6.7 (4), LRM 5.6 (3) | `verilog-a/ch03_data_types/net_and_branch_hierarchical_reference.va`<br>`verilog-a/ch05_analog_behavior/hierarchical_named_branch_access.va` | `` VA0304 access function `V` takes one branch, or one or two nets `` |
| 17 | 11 | 3 | VA0201 expected an attribute name, found keyword `units`  [in a statement starting with `(`] | LRM 2.9 (7), LRM 3.4 (3), LRM 3.2 (3) | `verilog-a/ch02_lexical/attribute_keyword_name_escaped.va`<br>`verilog-a/ch03_data_types/desc_units_output_variable_rows.va` | `` VA0201 expected an attribute name, found keyword `units` `` |
| 18 | 12 | 2 | VA0308 type mismatch: expected a number, found a string | LRM 2.7 (7), LRM 2.3 (4), LRM 3.4 (2) | `verilog-a/annex_a_syntax/string_literal.va`<br>`verilog-a/ch02_lexical/string_whitespace_significant.va` | `VA0308 type mismatch: expected a number, found a string` |
| 19 | 8 | 6 | VA0902 this construct (`for`) is not implemented yet | LRM 5.9 (5), LRM 5.11 (2), LRM 5.6 (1) | `verilog-a/ch04_expressions/noise_coefficient_beside_a_loop.va`<br>`verilog-a/ch05_analog_behavior/jump_continue.va` | `` VA0902 this construct (`for`) is not implemented yet `` |
| 20 | 8 | 5 | VA0600 unknown system task `$discontinuity` | LRM 9.17 (7), LRM 9.7 (3), LRM 4.2 (1) | `verilog-a/ch04_expressions/discontinuity_real_degree.va`<br>`verilog-a/ch09_system_tasks/finish_in_rejected_iteration_has_no_effect.va` | `` VA0600 unknown system task `$discontinuity` `` |
| 21 | 11 | 2 | VA0902 this construct (`case`) is not implemented yet | LRM 5.8 (5), LRM A.6 (3), LRM 2.9 (2) | `verilog-a/annex_a_syntax/behavioral_statements.va`<br>`verilog-a/ch05_analog_behavior/case_default_only.va` | `` VA0902 this construct (`case`) is not implemented yet `` |
| 22 | 13 | 0 | standard constants missing from constants.vams (`` `P_H ``, `` `P_CELSIUS0 ``, ...) | LRM D.2 (13), LRM D.1 (3), LRM 10.1 (2) | `verilog-a/annex_c_analog_subset/standard_definitions.va`<br>`verilog-a/annex_d_standard_definitions/physical_constants_nist2010.va` | `` VA0101 macro or directive `P_H` is not defined ``<br>merged: 5 x `` VA0101 macro or directive `P_H` is not defined ``; 3 x `` VA0101 macro or directive `P_CELSIUS0` is not defined ``; 2 x `` VA0101 macro or directive `P_C` is not defined ``; 1 x `` VA0101 macro or directive `P_K_NIST2<n>` is not defined ``; and 2 more |
| 23 | 8 | 4 | parameter `exclude` ranges | LRM 3.4 (7), LRM 4.3 (1) | `verilog-a/ch03_data_types/parameter_range_legal_endpoints.va`<br>`verilog-a/ch03_data_types/range_card_value_inside.va` | `` VA0201 expected `;`, found keyword `exclude` `` |
| 24 | 7 | 4 | VA0201 expected `<+`, `=` or `<=`, found `:`  [in a statement starting with `<id>`] | LRM 5.6 (6), LRM D.1 (1), LRM A.6 (1) | `verilog-a/annex_a_syntax/indirect_contribution.va`<br>`verilog-a/ch05_analog_behavior/indirect_contribution.va` | `` VA0201 expected `<+`, `=` or `<=`, found `:` `` |
| 25 | 10 | 1 | compiler directives not known (`` `pragma ``, `` `unconnected_drive ``, `` `__LINE__ ``, ...) | LRM 10.1 (6), LRM 6.2 (5), LRM 10.7 (4) | `verilog-a/ch10_directives/file_macro.va`<br>`verilog-a/ch10_directives/unconnected_drive_pulls_an_input_high.va` | `` VA0101 macro or directive `unconnected_drive` is not defined ``<br>merged: 5 x `` VA0101 macro or directive `unconnected_drive` is not defined ``; 3 x `` VA0101 macro or directive `__LINE__` is not defined ``; 1 x `` VA0101 macro or directive `__FILE__` is not defined ``; 1 x `` VA0101 macro or directive `pragma` is not defined `` |
| 26 | 7 | 3 | VA0902 this construct (`defparam`) is not implemented yet | LRM 6.3 (6), 1364 12.2 (2), 1364 12.6 (2) | `verilog-a/annex_a_syntax/defparam.va`<br>`verilog-a/ch06_hierarchy/defparam_upward_collect_first.va` | `` VA0902 this construct (`defparam`) is not implemented yet `` |
| 27 | 7 | 2 | VA0600 unknown system task `$bound_step` | LRM 9.17 (5) | `verilog-a/ch05_analog_behavior/spice_sine_source.va`<br>`verilog-a/ch09_system_tasks/bound_step_infinite_is_no_bound.va` | `` VA0600 unknown system task `$bound_step` `` |
| 28 | 8 | 1 | `ground` declarations | LRM 3.6 (5), LRM 1.3 (5), LRM 4.4 (1) | `verilog-a/annex_h_glossary/reference_node.va`<br>`verilog-a/ch03_data_types/domainless_discipline.va` | `` VA0208 keyword `ground` is reserved by the language but not implemented yet `` |
| 29 | 8 | 0 | VA0201 expected `)`, found `.`  [in a statement starting with `<macro>`] | LRM 5.5 (5), LRM 6.7 (4), LRM 3.6 (3) | `verilog-a/annex_d_standard_definitions/abstol_override_branches.va`<br>`verilog-a/ch05_analog_behavior/parallel_instances_own_unnamed_branch.va` | `` VA0201 expected `)`, found `.` `` |
| 30 | 5 | 3 | VA0207 a `disable` statement is not part of Verilog-A | LRM 5.10 (4), LRM 5.3 (4), 1364 10.3 (4) | `verilog-a/ch05_analog_behavior/disable_in_analog_for_does_not_exit_the_loop.va`<br>`verilog-a/ch05_analog_behavior/disable_keeps_contributions_already_made.va` | `` VA0207 a `disable` statement is not part of Verilog-A `` |
| 31 | 4 | 3 | VA0302 cannot find net `<id>` in this scope | LRM 3.6 (1), LRM 1.3 (1), LRM 3.9 (1) | `verilog-a/ch03_data_types/implicit_net_solution.va`<br>`verilog-a/ch06_hierarchy/implicit_net_hierarchical_reference_coerced.va` | `` VA0302 cannot find net `implicit_link` in this scope `` |
| 32 | 4 | 3 | VA0902 this construct (`param-ports`) is not implemented yet | LRM 6.2 (3), LRM A.1 (2), LRM 6.3 (2) | `verilog-a/annex_a_syntax/parameter_port_list.va`<br>`verilog-a/ch06_hierarchy/parameter_list_forms.va` | `` VA0902 this construct (`param-ports`) is not implemented yet `` |
| 33 | 5 | 2 | net declarations with an assignment, delay, strength or initial value (`wire w = a;`, `wire #5 w;`, `electrical p = 2.75;`) | LRM 3.6 (5), LRM F.2 (1) | `verilog-a/ch03_data_types/net_nodeset.va`<br>`verilog-a/ch03_data_types/nodeset_hierarchical_declaration.va` | `` VA0201 expected `;`, found `=` `` |
| 34 | 5 | 1 | VA0902 this construct (`gen-if`) is not implemented yet | LRM 6.6 (5), 1364 12.4 (1), LRM 6.7 (1) | `verilog-a/ch06_hierarchy/generate_block_attribute_then_end.va`<br>`verilog-a/ch06_hierarchy/generate_implicit_region_unsupported.va` | `` VA0902 this construct (`gen-if`) is not implemented yet `` |
| 35 | 6 | 0 | VA0902 this construct (`real`) is not implemented yet | LRM 6.2 (4), LRM 6.3 (3), LRM 4.2 (1) | `verilog-a/ch06_hierarchy/header_parameter_list_is_ordered.va`<br>`verilog-a/ch06_hierarchy/parameter_in_ternary_else_arm.va` | `` VA0902 this construct (`real`) is not implemented yet `` |
| 36 | 3 | 3 | VA0902 this construct (`repeat`) is not implemented yet | LRM 5.9 (3) | `verilog-a/ch05_analog_behavior/repeat_count_evaluated_once.va`<br>`verilog-a/ch05_analog_behavior/repeat_loop.va` | `` VA0902 this construct (`repeat`) is not implemented yet `` |
| 37 | 5 | 0 | VA0207 `analog` is not part of Verilog-A | LRM 10.6 (5), LRM 10.1 (1) | `verilog-a/ch10_directives/begin_keywords_1364_1995.va`<br>`verilog-a/ch10_directives/begin_keywords_region_survives_the_include_that_opened_it.va` | `` VA0207 `analog` is not part of Verilog-A `` |
| 38 | 3 | 2 | VA0309 `timer` takes <n> to <n> argument(s), but <n> were given | LRM 5.10 (3) | `verilog-a/ch05_analog_behavior/event_timer_enable.va`<br>`verilog-a/ch05_analog_behavior/timer_enable_integer.va` | `` VA0309 `timer` takes 1 to 3 argument(s), but 4 were given `` |
| 39 | 2 | 3 | VA0313 net `<id>` has no discipline | LRM 1.1 (1), LRM A.2 (1), LRM 6.5 (1) | `verilog-a/annex_a_syntax/output_variable_type_unsupported.va`<br>`verilog-a/ch06_hierarchy/untyped_child_port_passed_to_an_instance.va` | `` VA0313 net `o` has no discipline `` |
| 40 | 2 | 3 | VA0902 this construct (`while`) is not implemented yet | LRM 5.9 (2) | `verilog-a/ch05_analog_behavior/while_false.va`<br>`verilog-a/ch05_analog_behavior/while_loop.va` | `` VA0902 this construct (`while`) is not implemented yet `` |
| 41 | 3 | 2 | named port connections, ordered parameter overrides and hierarchical names (`u (.p(a))`, `#(1, 2)`, `u.v.b`) | LRM 3.6 (1), LRM F.2 (1), LRM A.8 (1) | `verilog-a/ch03_data_types/compatible_hierarchical_override.va`<br>`verilog-a/ch05_analog_behavior/hierarchical_unnamed_branch_reference.va` | `` VA0201 expected `)`, found `.` ``<br>merged: 2 x `` VA0201 expected `)`, found `.`  [in a statement starting with `<id>`] ``; 1 x `` VA0201 expected `;`, found `.`  [in a statement starting with `<id>`] `` |
| 42 | 1 | 4 | number forms the lexer refuses | LRM 10.3 (1), LRM 2.6 (1) | `verilog-a/ch02_lexical/macro_based_number_tokens.va` | `` VA0004 malformed number literal `'h` `` |
| 43 | 2 | 2 | VA0105 cannot find include file <string> | LRM D.3 (2), LRM 10.4 (1) | `verilog-a/annex_d_standard_definitions/driver_access_guard_idempotent.va`<br>`verilog-a/annex_d_standard_definitions/driver_access_include.va` | `VA0105 cannot find include file "driver_access.vams"` |
| 44 | 3 | 1 | VA0201 expected a nature name, found `.`  [in a statement starting with `flow`] | LRM 3.6 (3), LRM 5.5 (1) | `verilog-a/ch03_data_types/derived_nature_from_discipline.va`<br>`verilog-a/ch03_data_types/discipline_override.va` | `` VA0201 expected a nature name, found `.` `` |
| 45 | 4 | 0 | VA0202 expected an expression, found keyword `potential`  [in a statement starting with `<macro>`] | LRM 5.5 (2), LRM 1.3 (1), LRM 3.13 (1) | `verilog-a/ch03_data_types/access_name_shadow.va`<br>`verilog-a/ch05_analog_behavior/generic_access.va` | `` VA0202 expected an expression, found keyword `potential` `` |
| 46 | 4 | 0 | VA0206 nesting is deeper than <n> levels | LRM 5.8 (1) | `verilog-a/annex_a_syntax/long_sum_under_the_nesting_limit.va`<br>`verilog-a/annex_a_syntax/sum_chain_past_the_old_parser_limit.va` | `VA0206 nesting is deeper than 1000 levels` |
| 47 | 1 | 3 | other characters the lexer refuses | LRM 10.4 (1) | `verilog-a/ch10_directives/escaped_macro_name.va` | `` VA0001 invalid character ``` in source text `` |
| 48 | 1 | 2 | VA0107 macro `<id>` expands to itself | LRM 10.4 (1) | `verilog-a/ch10_directives/macro_expansion_past_the_old_128_limit.va` | `` VA0107 macro `M66` expands to itself `` |
| 49 | 1 | 2 | VA0201 expected `potential`, `flow` or `domain`, found identifier `<id>` | LRM A.1 (1), LRM 3.6 (1) | `verilog-a/ch03_data_types/discipline_user_attributes.va` | `` VA0201 expected `potential`, `flow` or `domain`, found identifier `max_voltage` `` |
| 50 | 3 | 0 | VA0302 cannot find name `Current` in this scope | LRM 4.5 (3) | `verilog-a/ch04_expressions/ddt_forms_are_the_time_derivative.va`<br>`verilog-a/ch04_expressions/ddt_idt_nature_tolerance.va` | `` VA0302 cannot find name `Current` in this scope `` |
| 51 | 2 | 1 | VA0502 module `<id>` instantiates itself | LRM 6.2 (2) | `verilog-a/ch06_hierarchy/instance_tree_64_levels.va`<br>`verilog-a/ch06_hierarchy/instance_tree_65_levels.va` | `` VA0502 module `e64` instantiates itself `` |

19 more group(s) with fewer than 3 fixtures each (23 legal fixtures in all): see `gaps.tsv`.


**Illegal input accepted (143 fixtures): checks vamsc does not make.** Each is a rule of its own; by chapter, with the clauses cited:

| chapter | fixtures | clauses cited (fixtures) | two examples |
|---|---:|---|---|
| verilog-a/ch04_expressions | 49 | LRM 4.5 (27), LRM 4.3 (14), LRM 4.2 (7), LRM 4.6 (3) | `verilog-a/ch04_expressions/abs_zero_derivative.va`<br>`verilog-a/ch04_expressions/modulo_real_dynamic_zero.va` |
| verilog-a/ch10_directives | 19 | LRM 10.3 (5), LRM 10.4 (5), LRM 10.6 (3), LRM 10.1 (3) | `verilog-a/ch10_directives/begin_keywords_vams.va`<br>`verilog-a/ch10_directives/end_keywords_unmatched.va` |
| verilog-a/ch03_data_types | 17 | LRM 3.6 (9), LRM 3.4 (4), LRM 3.13 (2), LRM 4.2 (2) | `verilog-a/ch03_data_types/annex_d_access_v_included_rejected.va`<br>`verilog-a/ch03_data_types/idt_nature_string_rejected.va` |
| verilog-a/ch05_analog_behavior | 17 | LRM 5.10 (11), LRM 5.6 (5), LRM 5.4 (3), LRM A.6 (1) | `verilog-a/ch05_analog_behavior/above_noninteger_enable_rejected.va`<br>`verilog-a/ch05_analog_behavior/final_step_empty_parens_rejected.va` |
| verilog-a/ch09_system_tasks | 11 | LRM 9.15 (3), LRM 9.17 (3), LRM 9.7 (2), LRM 9.14 (2) | `verilog-a/ch09_system_tasks/fatal_finish_number_2_exit_status.va`<br>`verilog-a/ch09_system_tasks/limit_pnjlim_missing_vcrit_rejected.va` |
| verilog-a/ch02_lexical | 8 | LRM 2.9 (6), LRM 2.5 (1), LRM A.9 (1), LRM 2.3 (1) | `verilog-a/ch02_lexical/65b_unary_of_unary_rejected.va`<br>`verilog-a/ch02_lexical/nested_attribute_rejected.va` |
| verilog-a/annex_g_change_history | 5 | LRM G.1 (4), LRM A.6 (2), LRM 5.10 (1), LRM 3.6 (1) | `verilog-a/annex_g_change_history/final_step_empty_parens_rejected.va`<br>`verilog-a/annex_g_change_history/null_statement_unconditional_rejected.va` |
| verilog-a/annex_b_keywords | 4 | LRM B (4), LRM 2.8 (1) | `verilog-a/annex_b_keywords/reserved_2023_additions.va`<br>`verilog-a/annex_b_keywords/reserved_exp.va` |
| verilog-a/ch06_hierarchy | 4 | LRM 6.3 (2), LRM A.4 (1), LRM 6.5 (1) | `verilog-a/ch06_hierarchy/hierarchy_duplicate_parameter_rejected.va`<br>`verilog-a/ch06_hierarchy/parameter_list_empty_override_rejected.va` |
| verilog-a/annex_a_syntax | 3 | LRM A.6 (1), LRM 5.6 (1), LRM 5.10 (1), LRM A.9 (1) | `verilog-a/annex_a_syntax/contribution_in_event_rejected.va`<br>`verilog-a/annex_a_syntax/reject_A_9_4_vertical_tab_is_not_white_space.va` |
| verilog-a/annex_c_analog_subset | 2 | LRM C.12 (2), LRM 10.4 (2), LRM 10.1 (1), LRM 10.5 (1) | `verilog-a/annex_c_analog_subset/compiler_directives.va`<br>`verilog-a/annex_c_analog_subset/define_vams_macro_text_rejected.va` |
| verilog-a/combined | 2 | - | `verilog-a/combined/noise_and_analysis.va`<br>`verilog-a/combined/noise_temperature_analysis.va` |
| verilog-a/ch01_intro | 1 | LRM 5.4 (1) | `verilog-a/ch01_intro/probe_branch_both_quantities.va` |
| verilog-a/ch08_scheduling | 1 | LRM 2.6 (1), LRM 8.3 (1), LRM 4.5 (1) | `verilog-a/ch08_scheduling/nonlinear_safe.va` |

### Verilog

785 legal fixtures refused, in 41 groups; 311 reject fixtures refused at one of the same gaps, 124 refused with a diagnostic no legal fixture hits (possibly the right refusal; unverifiable until the legal twin compiles).

| # | legal | +reject | missing feature | clauses cited (fixtures) | two examples | vamsc says |
|---:|---:|---:|---|---|---|---|
| 1 | 528 | 137 | VA0902 this construct (`<id>`) is not implemented yet | 1364 17.2 (64), 1364 6.1 (36), LRM 1.1 (28) | `verilog/03_lexical_conventions/attribute_positions.v`<br>`verilog/11_scheduling/auto_state_two.v` | `` VA0902 this construct (`port`) is not implemented yet `` |
| 2 | 60 | 10 | VA0902 this construct (`delay-stmt`) is not implemented yet | 1364 15.5 (11), 1364 8.1 (10), LRM A.5 (6) | `verilog/03_lexical_conventions/ams_lexical_escaped_hierarchy.v`<br>`verilog/13_configuration/every_instance_bound.v` | `` VA0902 this construct (`delay-stmt`) is not implemented yet `` |
| 3 | 19 | 33 | VA0902 a system task in a digital process is not implemented yet | 1364 13.3 (4), LRM A.5 (3), 1364 8.1 (3) | `verilog/03_lexical_conventions/block_comment_no_nest.v`<br>`verilog/13_configuration/config_default_liblist.v` | `VA0902 a system task in a digital process is not implemented yet` |
| 4 | 19 | 28 | `specparam` and `specify` blocks, timing checks (1364 clauses 14, 15) | 1364 14.3 (4), 1364 14.2 (4), 1364 A.7 (4) | `verilog/09_behavioral_modeling/specify_block_specparam.v`<br>`verilog/15_timing_checks/timing_check_forms.v` | `` VA0902 this construct (`specify`) is not implemented yet `` |
| 5 | 18 | 20 | tasks (`task` ... `endtask`) | 1364 10.2 (10), LRM 1.1 (5), 1364 10.3 (3) | `verilog/10_tasks_functions/automatic_activation_events.v`<br>`verilog/10_tasks_functions/task_concurrent_storage.v` | `` VA0902 this construct (`task`) is not implemented yet `` |
| 6 | 19 | 11 | VA0902 this construct (`function`) is not implemented yet | 1364 10.4 (11), 1364 A.2 (4), 1364 4.10 (2) | `verilog/03_lexical_conventions/subroutine_statement_attribute.v`<br>`verilog/10_tasks_functions/disable_block_in_function.v` | `` VA0902 this construct (`function`) is not implemented yet `` |
| 7 | 21 | 8 | compiler directives not known (`` `pragma ``, `` `unconnected_drive ``, `` `__LINE__ ``, ...) | 1364 28.4 (14), 1364 28.3 (6), 1364 19.9 (4) | `verilog/19_compiler_directives/pragma_unrecognized_no_effect.v`<br>`verilog/28_protected_envelopes/protect_encrypt_agent_metadata.v` | `` VA0101 macro or directive `pragma` is not defined ``<br>merged: 17 x `` VA0101 macro or directive `pragma` is not defined ``; 4 x `` VA0101 macro or directive `unconnected_drive` is not defined `` |
| 8 | 13 | 13 | built-in functions, analog operators and system functions vamsc does not know (`$limit`, `absdelay`, `transition`, ...) | 1364 17.2 (7), 1364 17.9 (2), LRM 9.5 (2) | `verilog/03_lexical_conventions/system_task_forms.v`<br>`verilog/17_system_tasks/fscanf.v` | `` VA0316 unknown function `$fopen` ``<br>merged: 7 x `` VA0316 unknown function `$fopen` ``; 1 x `` VA0316 unknown function `$time` ``; 1 x `` VA0316 unknown function `$dist_exponential` ``; 1 x `` VA0316 unknown function `$dist_uniform` ``; and 3 more |
| 9 | 14 | 10 | VA0902 this construct (`event-decl`) is not implemented yet | 1364 9.7 (10), LRM 5.10 (3), 1364 10.2 (2) | `verilog/09_behavioral_modeling/event_array.v`<br>`verilog/09_behavioral_modeling/named_event_has_no_memory.v` | `` VA0902 this construct (`event-decl`) is not implemented yet `` |
| 10 | 13 | 2 | VA0902 assigning a variable in a digital process is not implemented yet | 1364 3.7 (6), LRM 2.8 (5), 1364 17.1 (2) | `verilog/03_lexical_conventions/ams_lexical_escaped_ascii.v`<br>`verilog/05_expressions/expression_deeper_than_256.v` | `VA0902 assigning a variable in a digital process is not implemented yet` |
| 11 | 8 | 3 | VA0902 this construct (`genvar`) is not implemented yet | 1364 12.4 (5), 1364 12.5 (2), 1364 A.9 (2) | `verilog/12_hierarchy/generate_block_variables.v`<br>`verilog/17_system_tasks/scope_name_past_64_levels.v` | `` VA0902 this construct (`genvar`) is not implemented yet `` |
| 12 | 5 | 5 | VA0600 unknown system task `$q_initialize` | 1364 17.6 (5), LRM 9.9 (3) | `verilog/17_system_tasks/q_exam.v`<br>`verilog/17_system_tasks/queue_capacity_stats.v` | `` VA0600 unknown system task `$q_initialize` `` |
| 13 | 4 | 4 | VA0902 this construct (`param-ports`) is not implemented yet | 1364 4.10 (2), 1364 4.8 (1), 1364 12.1 (1) | `verilog/04_data_types/port_list_parameter_defparam.v`<br>`verilog/12_hierarchy/module_header_forms.v` | `` VA0902 this construct (`param-ports`) is not implemented yet `` |
| 14 | 2 | 4 | VA0902 this construct (`generate`) is not implemented yet | 1364 12.4 (1), 1364 12.1 (1), LRM 6.2 (1) | `verilog/12_hierarchy/generate_block_continuous_assign.v`<br>`verilog/12_hierarchy/hierarchy_unselected_instance_not_top.v` | `` VA0902 this construct (`generate`) is not implemented yet `` |
| 15 | 4 | 1 | VA0600 unknown system task `$printtimescale` | 1364 17.3 (4) | `verilog/17_system_tasks/printtimescale_current_scope.v`<br>`verilog/17_system_tasks/printtimescale_names_parameter.v` | `` VA0600 unknown system task `$printtimescale` `` |
| 16 | 1 | 4 | VA0902 this construct (`defparam`) is not implemented yet | 1364 12.2 (1), LRM 6.3 (1) | `verilog/12_hierarchy/parameter_dependence.v` | `` VA0902 this construct (`defparam`) is not implemented yet `` |
| 17 | 2 | 3 | VA0902 this construct (`gen-if`) is not implemented yet | LRM 6.9 (1), 1364 12.8 (1), 1364 12.4 (1) | `verilog/12_hierarchy/defparam_before_generate.v`<br>`verilog/12_hierarchy/direct_nesting_and_recursion.v` | `` VA0902 this construct (`gen-if`) is not implemented yet `` |
| 18 | 3 | 1 | VA0302 cannot find signal `<id>` in this scope | 1364 19.2 (2), 1364 4.5 (1) | `verilog/12_hierarchy/scope_implicit_net_lhs.v`<br>`verilog/19_compiler_directives/default_nettype_trireg.v` | `` VA0302 cannot find signal `q` in this scope `` |
| 19 | 4 | 0 | VA0902 this construct (`repeat`) is not implemented yet | 1364 9.8 (3), 1364 9.6 (1) | `verilog/09_behavioral_modeling/loop_rules.v`<br>`verilog/09_behavioral_modeling/named_block_variables.v` | `` VA0902 this construct (`repeat`) is not implemented yet `` |
| 20 | 1 | 2 | VA0502 module `<id>` instantiates itself | 1364 12.1 (1) | `verilog/12_hierarchy/hierarchy_deeper_than_64.v` | `` VA0502 module `m64` instantiates itself `` |
| 21 | 2 | 1 | VA0600 unknown system task `$timeformat` | 1364 17.3 (2), LRM 9.6 (2) | `verilog/17_system_tasks/timeformat_default_call.v`<br>`verilog/17_system_tasks/timeformat_runtime_arguments.v` | `` VA0600 unknown system task `$timeformat` `` |
| 22 | 2 | 1 | VA0902 this construct (`named-port`) is not implemented yet | 1364 12.3 (1), 1364 A.1 (1) | `verilog/12_hierarchy/explicit_port_names.v`<br>`verilog/A_formal_syntax/b_A_1_3_ports.v` | `` VA0902 this construct (`named-port`) is not implemented yet `` |
| 23 | 1 | 2 | other characters the lexer refuses | 1364 19.3 (1) | `verilog/19_compiler_directives/macro_text_1800_forms_warn.v` | `` VA0001 invalid character ``` in source text `` |

18 more group(s) with fewer than 3 fixtures each (22 legal fixtures in all): see `gaps.tsv`.


**Illegal input accepted (11 fixtures): checks vamsc does not make.** Each is a rule of its own; by chapter, with the clauses cited:

| chapter | fixtures | clauses cited (fixtures) | two examples |
|---|---:|---|---|
| verilog/12_hierarchy | 3 | 1364 12.3 (3) | `verilog/12_hierarchy/input_declared_reg_rejected.v`<br>`verilog/12_hierarchy/output_to_variable_rejected.v` |
| verilog/13_configuration | 3 | 1364 13.2 (3) | `verilog/13_configuration/config_in_map_rejected.v`<br>`verilog/13_configuration/library_without_path_rejected.v` |
| verilog/09_behavioral_modeling | 2 | 1364 9.9 (2) | `verilog/09_behavioral_modeling/always_without_statement_rejected.v`<br>`verilog/09_behavioral_modeling/initial_without_statement_rejected.v` |
| verilog/A_formal_syntax | 2 | LRM A.1 (2), 1364 A.1 (2) | `verilog/A_formal_syntax/b_A_1_1_include_without_path_rejected.v`<br>`verilog/A_formal_syntax/b_A_1_1_include_without_semicolon_rejected.v` |
| verilog/19_compiler_directives | 1 | 1364 19.11 (1) | `verilog/19_compiler_directives/begin_keywords_2005_under_2001_rejected.v` |

### Verilog-AMS

414 legal fixtures refused, in 46 groups; 148 reject fixtures refused at one of the same gaps, 35 refused with a diagnostic no legal fixture hits (possibly the right refusal; unverifiable until the legal twin compiles).

| # | legal | +reject | missing feature | clauses cited (fixtures) | two examples | vamsc says |
|---:|---:|---:|---|---|---|---|
| 1 | 147 | 63 | VA0902 this construct (`<id>`) is not implemented yet | LRM 7.3 (48), LRM 5.10 (28), LRM E.2 (25) | `spice/instance_override_beats_the_model_card.va`<br>`verilog-ams/ch07_mixed_signal/a2d_case_statement_four_state_labels.va` | `` VA0902 this construct (`member`) is not implemented yet `` |
| 2 | 79 | 18 | `connectmodule` and `connectrules` (LRM 7.7, 7.8) | LRM 7.8 (45), LRM F.2 (24), LRM 7.7 (17) | `verilog-ams/annex_a_syntax/connectrules_declaration.va`<br>`verilog-ams/ch07_mixed_signal/discipline_and_direction_overrides.va` | `` VA0203 expected a module, nature or discipline declaration, found keyword `connectmodule` ``<br>merged: 65 x `` VA0203 expected a module, nature or discipline declaration, found keyword `connectmodule` ``; 14 x `` VA0203 expected a module, nature or discipline declaration, found keyword `connectrules` `` |
| 3 | 24 | 10 | `initial` where vamsc does not have it (analog `initial` blocks; `initial` in Verilog-A/AMS files) | LRM 9.20 (10), LRM 5.2 (8), LRM 8.2 (3) | `verilog-ams/annex_a_syntax/analog_initial.va`<br>`verilog-ams/ch09_system_tasks/analog_node_alias.va` | `` VA0208 keyword `initial` is reserved by the language but not implemented yet `` |
| 4 | 19 | 9 | standard disciplines or natures missing from disciplines.vams (`voltage`, `current`, `rotational`, ...) | LRM 3.7 (8), LRM 6.5 (5), LRM 7.4 (4) | `spice/primitive_discipline.va`<br>`verilog-ams/ch03_data_types/wreal_wire_port_merge.va` | `` VA0302 cannot find discipline `wreal` in this scope ``<br>merged: 9 x `` VA0302 cannot find discipline `wreal` in this scope ``; 5 x `` VA0302 cannot find discipline `voltage` in this scope ``; 2 x `` VA0302 cannot find discipline `rotational` in this scope ``; 2 x `` VA0302 cannot find discipline `ddiscrete` in this scope ``; and 1 more |
| 5 | 19 | 3 | VA0902 this construct (`delay-stmt`) is not implemented yet | LRM 5.10 (4), LRM A.7 (3), LRM 7.3 (3) | `verilog-ams/annex_a_syntax/child_output_reg_drives_parent_wire.va`<br>`verilog-ams/ch07_mixed_signal/absdelta_runtime_dynamic_controls.va` | `` VA0902 this construct (`delay-stmt`) is not implemented yet `` |
| 6 | 11 | 5 | VA0302 cannot find net `<id>` in this scope | LRM E.2 (7), LRM 6.7 (6), LRM E.3 (5) | `spice/cccs_inside_a_spice_subcircuit.va`<br>`spice/vcvs_inside_a_spice_subcircuit.va` | `` VA0302 cannot find net `out` in this scope `` |
| 7 | 11 | 2 | VA0902 this construct (`event-decl`) is not implemented yet | LRM 5.10 (11), LRM 7.3 (4), LRM A.2 (1) | `verilog-ams/annex_a_syntax/named_event_trigger.va`<br>`verilog-ams/ch07_mixed_signal/named_event_from_analog_reaches_digital.va` | `` VA0902 this construct (`event-decl`) is not implemented yet `` |
| 8 | 9 | 1 | VA0902 assigning a variable in a digital process is not implemented yet | LRM 7.2 (7), LRM C.7 (3), LRM 7.3 (3) | `verilog-ams/annex_c_analog_subset/digital_initial_accepted.va`<br>`verilog-ams/ch07_mixed_signal/analog_read_of_digital_variable.va` | `VA0902 assigning a variable in a digital process is not implemented yet` |
| 9 | 5 | 5 | user-defined functions (`function` ... `endfunction`, `analog function`) | LRM 4.7 (4), LRM A.4 (1), LRM A.2 (1) | `verilog-ams/annex_a_syntax/mintypmax_constant_takes_typical.va`<br>`verilog-ams/ch11_vpi/function_call_object.va` | `` VA0208 keyword `function` is reserved by the language but not implemented yet `` |
| 10 | 9 | 0 | VA0304 access function `<id>` takes one branch, or one or two nets | LRM 6.7 (8), LRM E.2 (7), LRM 6.5 (5) | `spice/attribute_ignored_on_ordinary_instances.va`<br>`spice/spice_keyword_names.va` | `` VA0304 access function `V` takes one branch, or one or two nets `` |
| 11 | 6 | 3 | VA0313 net `<id>` has no discipline | LRM 10.2 (5), LRM 1.3 (1), LRM C.4 (1) | `verilog-ams/annex_c_analog_subset/default_discipline_accepted.va`<br>`verilog-ams/ch10_directives/default_discipline_reset_spares_earlier_nets.va` | `` VA0313 net `p` has no discipline `` |
| 12 | 8 | 1 | `ground` declarations | LRM 3.6 (4), LRM 5.4 (3), LRM 6.7 (1) | `verilog-ams/ch06_hierarchy/hierarchical_analog_probes_from_digital.va`<br>`verilog-ams/ch12_vpi_routines/ramp_load.va` | `` VA0208 keyword `ground` is reserved by the language but not implemented yet `` |
| 13 | 2 | 7 | instantiating a module from another source file (`//@ files`) or an unknown module | LRM E.2 (2), LRM E.3 (1), LRM E.1 (1) | `spice/spice_module_shadow_warning.va`<br>`spice/spice_supported_model_type_neighbour.va` | `` VA0501 cannot find module `plain_card` to instantiate `` |
| 14 | 6 | 2 | derived natures (`nature child : parent`) | LRM 5.5 (4), LRM 7.2 (4), LRM 7.7 (2) | `verilog-ams/ch07_mixed_signal/figure_7_2_resolveto_two_levels.va`<br>`verilog-ams/ch07_mixed_signal/node_abstol_vector_ports.va` | `` VA0201 expected a nature attribute such as `units`, `access` or `abstol`, found `:` `` |
| 15 | 7 | 1 | named port connections, ordered parameter overrides and hierarchical names (`u (.p(a))`, `#(1, 2)`, `u.v.b`) | LRM 3.10 (4), LRM F.2 (4), LRM 6.7 (2) | `spice/primitive_segment_discipline.va`<br>`verilog-ams/annex_f_resolution/out_of_context_internal_net.va` | `` VA0201 expected `;`, found `.` ``<br>merged: 4 x `` VA0201 expected `;`, found `.`  [in a statement starting with `<id>`] ``; 3 x `` VA0201 expected `)`, found `.`  [in a statement starting with `<id>`] `` |
| 16 | 3 | 4 | built-in functions, analog operators and system functions vamsc does not know (`$limit`, `absdelay`, `transition`, ...) | LRM 9.1 (1), LRM 9.14 (1), LRM 9.11 (1) | `verilog-ams/ch09_system_tasks/ieee_1364_system_functions_in_both_contexts.va`<br>`verilog-ams/ch09_system_tasks/ungetc_cancelled_by_fseek_and_gap_reads_zero.va` | `` VA0316 unknown function `$bitstoreal` ``<br>merged: 1 x `` VA0316 unknown function `$bitstoreal` ``; 1 x `` VA0316 unknown function `$fopen` ``; 1 x `` VA0316 unknown function `$sampler` `` |
| 17 | 4 | 2 | `paramset` (LRM 6.4) | LRM E.3 (4), LRM 6.4 (2), LRM 6.7 (1) | `spice/spice_binning.va`<br>`spice/spice_paramset_shadow_warning.va` | `` VA0203 expected a module, nature or discipline declaration, found keyword `paramset` `` |
| 18 | 4 | 1 | `string` variables and parameters | LRM 9.5 (4), LRM 7.3 (1), LRM 9.4 (1) | `verilog-ams/ch07_mixed_signal/display_binary_operand_analog.va`<br>`verilog-ams/ch09_system_tasks/file_descriptor_shared_across_contexts.va` | `` VA0208 keyword `string` is reserved by the language but not implemented yet `` |
| 19 | 4 | 1 | vectors: ranges on nets, regs and ports (`reg [7:0] r`, `electrical [0:3] bus`) | LRM 9.20 (3), LRM 3.6 (1), LRM A.6 (1) | `verilog-ams/ch07_mixed_signal/ddiscrete_net_continuously_assigned.va`<br>`verilog-ams/ch09_system_tasks/alias_to_whole_vector_returns_zero.va` | `` VA0201 expected an identifier, found `[` ``<br>merged: 3 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `electrical`] ``; 1 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `ddiscrete`] `` |
| 20 | 1 | 3 | VA0902 this construct (`function`) is not implemented yet | LRM 4.7 (1), LRM A.2 (1) | `verilog-ams/annex_a_syntax/function_input_formals_only.va` | `` VA0902 this construct (`function`) is not implemented yet `` |
| 21 | 2 | 1 | VA0318 variable `<id>` is not allowed in an event list | LRM 7.3 (2) | `verilog-ams/ch07_mixed_signal/changed_analog_assignment_fires.va`<br>`verilog-ams/ch07_mixed_signal/same_value_analog_assignment_fires.va` | `` VA0318 variable `smpl` is not allowed in an event list `` |
| 22 | 3 | 0 | VA0902 this construct (`case`) is not implemented yet | LRM 5.8 (3), LRM 7.3 (2), LRM C.7 (2) | `verilog-ams/annex_c_analog_subset/casex_accepted.va`<br>`verilog-ams/annex_c_analog_subset/casez_accepted.va` | `` VA0902 this construct (`case`) is not implemented yet `` |
| 23 | 3 | 0 | system tasks as statements (`$strobe`, `$display`, `$finish`, `$fwrite`, ...) | LRM 5.2 (3), LRM 9.7 (3) | `verilog-ams/ch09_system_tasks/error_in_analog_initial_stops_after_initialization.va`<br>`verilog-ams/ch09_system_tasks/fatal_in_analog_initial_skips_simulation.va` | `` VA0204 expected a module item, found system identifier `$display` `` |

23 more group(s) with fewer than 3 fixtures each (28 legal fixtures in all): see `gaps.tsv`.


**Illegal input accepted (14 fixtures): checks vamsc does not make.** Each is a rule of its own; by chapter, with the clauses cited:

| chapter | fixtures | clauses cited (fixtures) | two examples |
|---|---:|---|---|
| spice/(top) | 5 | LRM 9.17 (4), LRM E.3 (2), LRM 2.9 (1) | `spice/limit_fetlim_missing_vth.va`<br>`spice/reject_attribute_value_not_constant.va` |
| verilog-ams/ch07_mixed_signal | 3 | LRM 7.3 (3) | `verilog-ams/ch07_mixed_signal/inf_contribution.va`<br>`verilog-ams/ch07_mixed_signal/nan_contribution_rejected.va` |
| verilog-ams/ch10_directives | 3 | LRM 10.2 (1), LRM 10.1 (1), LRM 10.5 (1), LRM 10.4 (1) | `verilog-ams/ch10_directives/default_discipline_qualifier_grammar.va`<br>`verilog-ams/ch10_directives/default_nettype_value_grammar.va` |
| verilog-ams/annex_c_analog_subset | 1 | LRM C.16 (1), LRM B (1) | `verilog-ams/annex_c_analog_subset/connect_reserved.va` |
| verilog-ams/ch03_data_types | 1 | LRM 3.6 (1) | `verilog-ams/ch03_data_types/discrete_domain_with_natures.va` |
| verilog-ams/digital | 1 | LRM 10.6 (1) | `verilog-ams/digital/std_1364_analog_block_rejected.v` |

<!-- generated:end -->
