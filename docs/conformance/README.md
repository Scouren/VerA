# Conformance: vamsc against the VAMS Conformance Suite

Where vamsc stands on the [VAMS Conformance Suite](https://github.com/OpenFAT/VAMS-Conformance-Suite),
the yardstick for Verilog (IEEE 1364-2005), Verilog-A and Verilog-AMS (LRM 2023), and what to build next.

**Baseline (vamsc `ff87768`, suite `c7be64c`, 2026-12-17): no fixture passes.** Of the 2,580 legal fixtures
vamsc can be given, it compiles 1; it refuses 1,290 of the 1,365 illegal ones, but never for a reason that
can be shown to be the rule under test; it accepts 70 illegal ones; and on 5 more it accepts the source and
then aborts in code generation. The numbers, the bugs and the gap list are [below](#baseline-score),
generated from `baseline.tsv`.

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

    python3 tools/conformance/run.py --vamsc build/vamsc --suite $SUITE --tsv out.tsv      # everything, 25 s on 2 cores
    python3 tools/conformance/run.py --vamsc build/vamsc --suite $SUITE --filter ch04_expressions
    python3 tools/conformance/run.py --vamsc build/vamsc --suite $SUITE --tsv out.tsv \
            --compare docs/conformance/baseline.tsv        # verdict changes by fixture name; exit 1 on a regression

    python3 tools/conformance/selftest.py                  # after any change to run.py or report.py

To move the baseline after a compiler change, review the `--compare` output, then:

    python3 tools/conformance/run.py --vamsc build/vamsc --suite $SUITE --tsv docs/conformance/baseline.tsv
    python3 tools/conformance/report.py docs/conformance/baseline.tsv --update docs/conformance/README.md --gaps docs/conformance/gaps.tsv

Options: `--jobs N` (default: all cores), `--timeout S` per vamsc invocation (default 60; the suite's own
harness uses 120), `--mem-mib N` address-space limit per invocation (default 4096), `--stdlib DIR` (default
`<vamsc>/../stdlib`), `--no-emit` (skip the code-generation step). Python 3 standard library only. The suite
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

and, when that exits 0, once more with `--emit=lib -O0 -o <scratch>/libfixture.a`, because the first run
stops before code generation. `tests/spice` is compiled as Verilog-AMS. "Nothing to generate code for"
(`VA0904`) is not held against a fixture.

| Verdict | When |
|---|---|
| `pass` | an accept-only fixture compiles; or a reject fixture is refused with a diagnostic (exit 1..125) **and** a legal twin it names with `//! neighbour` compiles, so the refusal is caused by what differs between the two, **and** the first diagnostic is not "not implemented" (`VA0208`, `VA0902`) or a missing file |
| `accepted-unverified` | a run fixture (or `reject-run`) compiles. Its behaviour was **not** checked |
| `rejected-unverified` | a reject fixture is refused, but nothing ties the refusal to the rule: no twin is named, the twin is refused too, or vamsc says "not implemented". The suite's own harness would count this a pass; it is not one |
| `fail` | legal input refused; illegal input accepted; a `reject-run` fixture refused at compile time |
| `crash` | a signal, `internal compiler error`, IR verification or code generation failure (`VA0901`, `VA0903`), in either step |
| `timeout` | no result within `--timeout` |
| `unsupported` | a VPI application (`.c`, and the design it names) or a SPICE deck (`.sp`): not an input vamsc takes. Counted against the score, as the suite counts a skip |

A `pass` on a reject fixture shows that vamsc refuses what differs from the legal twin; it does not show
that vamsc names the right rule. No fixture gets there yet: every twin is refused too.
`tools/conformance/selftest.py` drives the runner with a fake compiler through every row of this table,
including the ones vamsc cannot reach today.

**Not checked, and why.**

* *Numeric expectations.* A fixture's numbers are the `ok=` lines its `` `CHECK `` macros print with
  `$strobe` at the operating points its `//!` testbench lines name. `vamsc --eval=...` and a built executable
  print contributions and Jacobians; neither executes a system task, and vamsc does not yet parse
  `$strobe` (the largest gap below). So nothing numeric can be checked, and nothing is. Once `$strobe`
  works in `--emit=exe`, the cheap first step is the DC-only fixtures, whose only testbench lines are `bias`,
  `param`, `temp` and `checks`: 816 of the 1,335 Verilog-A run fixtures, 146 Verilog-AMS, 25 Annex E. Map
  `//! bias V(a) = v` and `//! param p = v` to the executable's `a=v p=v`, then judge as `conform` does: exit 0,
  no `ok=0`, at least one `ok=`, exactly `//! checks N` of them. The rest need `solve` (Newton), `time`/`wave`
  (transient), `analysis`, `noise` and the other directives.
* *Digital transcripts.* 745 of the 786 legal Verilog fixtures are judged against `<stem>.expected.txt`:
  the stdout of `$display` and its relatives under an event-driven simulation with time. vamsc's executable
  steps a cycle-based model and prints signal values; it cannot produce a transcript.
* *The reason for a refusal.* `//! reject` notes are VerA's codes and message text; they cannot be matched
  against vamsc's. The legal twin stands in for them. A table from VerA's `E` codes to vamsc's `VA` codes
  would allow the stronger check.
* *`//@` lines other than `files`.* vamsc has no option for `std`, `libmap`, `liblist`, `protect-keys`,
  `negative-timing`; the 54 fixtures that use them are run without (noted in `detail`). `//@ files` sources
  are passed as further inputs, which vamsc compiles as separate units, so a module defined in another file
  is not found (`VA0501`).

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
| Verilog-A | 2065 | 0 | 0 | 663 | 1400 | 2 | 0 | 0 |
| Verilog | 1274 | 0 | 1 | 435 | 796 | 0 | 0 | 42 |
| Verilog-AMS | 739 | 0 | 0 | 192 | 466 | 3 | 0 | 78 |
| SPICE | 1110 | 0 | 0 | 0 | 0 | 0 | 0 | 1110 |

By the directory a fixture is filed under, with VPI applications (`.c`) and SPICE decks (`.sp`) apart:

| suite language | total | pass | accepted-unverified | rejected-unverified | fail | crash | timeout | unsupported |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| netlist | 1110 | 0 | 0 | 0 | 0 | 0 | 0 | 1110 |
| spice | 91 | 0 | 0 | 22 | 69 | 0 | 0 | 0 |
| verilog | 1232 | 0 | 1 | 435 | 796 | 0 | 0 | 0 |
| verilog-a | 2065 | 0 | 0 | 663 | 1400 | 2 | 0 | 0 |
| verilog-ams | 570 | 0 | 0 | 170 | 397 | 3 | 0 | 0 |
| vpi | 120 | 0 | 0 | 0 | 0 | 0 | 0 | 120 |

What the 3958 fixtures vamsc can be given expect, and what vamsc did:

| expected | fixtures | accepted | refused | crashed | timed out |
|---|---:|---:|---:|---:|---:|
| accept | 0 | 0 | 0 | 0 | 0 |
| run | 2580 | 1 | 2579 | 0 | 0 |
| reject | 1365 | 70 | 1290 | 5 | 0 |
| reject-run | 13 | 0 | 13 | 0 | 0 |

### By chapter

| chapter directory | total | pass | accepted-unverified | rejected-unverified | fail | crash | timeout | unsupported |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| spice/(top) | 91 | 0 | 0 | 22 | 69 | 0 | 0 | 0 |
| verilog-a/annex_a_syntax | 93 | 0 | 0 | 41 | 52 | 0 | 0 | 0 |
| verilog-a/annex_b_keywords | 30 | 0 | 0 | 10 | 20 | 0 | 0 | 0 |
| verilog-a/annex_c_analog_subset | 19 | 0 | 0 | 8 | 11 | 0 | 0 | 0 |
| verilog-a/annex_d_standard_definitions | 31 | 0 | 0 | 6 | 25 | 0 | 0 | 0 |
| verilog-a/annex_g_change_history | 26 | 0 | 0 | 12 | 14 | 0 | 0 | 0 |
| verilog-a/annex_h_glossary | 9 | 0 | 0 | 0 | 9 | 0 | 0 | 0 |
| verilog-a/ch01_intro | 30 | 0 | 0 | 9 | 21 | 0 | 0 | 0 |
| verilog-a/ch02_lexical | 95 | 0 | 0 | 46 | 49 | 0 | 0 | 0 |
| verilog-a/ch03_data_types | 234 | 0 | 0 | 91 | 143 | 0 | 0 | 0 |
| verilog-a/ch04_expressions | 386 | 0 | 0 | 107 | 277 | 2 | 0 | 0 |
| verilog-a/ch05_analog_behavior | 263 | 0 | 0 | 90 | 173 | 0 | 0 | 0 |
| verilog-a/ch06_hierarchy | 288 | 0 | 0 | 108 | 180 | 0 | 0 | 0 |
| verilog-a/ch08_scheduling | 18 | 0 | 0 | 1 | 17 | 0 | 0 | 0 |
| verilog-a/ch09_system_tasks | 364 | 0 | 0 | 94 | 270 | 0 | 0 | 0 |
| verilog-a/ch10_directives | 112 | 0 | 0 | 40 | 72 | 0 | 0 | 0 |
| verilog-a/combined | 22 | 0 | 0 | 0 | 22 | 0 | 0 | 0 |
| verilog-a/exhaustive | 45 | 0 | 0 | 0 | 45 | 0 | 0 | 0 |
| verilog-ams/annex_a_syntax | 73 | 0 | 0 | 30 | 43 | 0 | 0 | 0 |
| verilog-ams/annex_b_keywords | 6 | 0 | 0 | 4 | 2 | 0 | 0 | 0 |
| verilog-ams/annex_c_analog_subset | 22 | 0 | 0 | 7 | 15 | 0 | 0 | 0 |
| verilog-ams/annex_f_resolution | 24 | 0 | 0 | 5 | 19 | 0 | 0 | 0 |
| verilog-ams/annex_g_change_history | 1 | 0 | 0 | 0 | 1 | 0 | 0 | 0 |
| verilog-ams/ch01_intro | 2 | 0 | 0 | 1 | 1 | 0 | 0 | 0 |
| verilog-ams/ch02_lexical | 10 | 0 | 0 | 6 | 4 | 0 | 0 | 0 |
| verilog-ams/ch03_data_types | 15 | 0 | 0 | 6 | 9 | 0 | 0 | 0 |
| verilog-ams/ch04_expressions | 7 | 0 | 0 | 6 | 1 | 0 | 0 | 0 |
| verilog-ams/ch05_analog_behavior | 29 | 0 | 0 | 11 | 18 | 0 | 0 | 0 |
| verilog-ams/ch06_hierarchy | 14 | 0 | 0 | 5 | 9 | 0 | 0 | 0 |
| verilog-ams/ch07_mixed_signal | 213 | 0 | 0 | 53 | 157 | 3 | 0 | 0 |
| verilog-ams/ch08_scheduling | 23 | 0 | 0 | 6 | 17 | 0 | 0 | 0 |
| verilog-ams/ch09_system_tasks | 48 | 0 | 0 | 13 | 35 | 0 | 0 | 0 |
| verilog-ams/ch10_directives | 19 | 0 | 0 | 2 | 17 | 0 | 0 | 0 |
| verilog-ams/ch11_vpi | 58 | 0 | 0 | 2 | 27 | 0 | 0 | 29 |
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
| 1 | 799 | 93 | system tasks as statements (`$strobe`, `$display`, `$finish`, `$fwrite`, ...) | 639 + 19 | 68 + 69 | 92 + 5 |
| 2 | 344 | 98 | vectors: ranges on nets, regs and ports (`reg [7:0] r`, `electrical [0:3] bus`) | 19 + 14 | 295 + 74 | 30 + 10 |
| 3 | 117 | 52 | based and sized integer literals (`4'b1010`, `'h3f`) | 30 + 13 | 41 + 14 | 46 + 25 |
| 4 | 83 | 44 | event control statements `@(...)` (analog events `cross`/`above`/`timer`/`initial_step`, digital `@`) | 69 + 40 | 1 + 2 | 13 + 2 |
| 5 | 67 | 57 | user-defined functions (`function` ... `endfunction`, `analog function`) | 43 + 36 | 19 + 13 | 5 + 8 |
| 6 | 84 | 21 | `string` variables and parameters | 80 + 20 | - | 4 + 1 |
| 7 | 80 | 18 | `connectmodule` and `connectrules` (LRM 7.7, 7.8) | - | - | 80 + 18 |
| 8 | 62 | 31 | named port connections, ordered parameter overrides and hierarchical names (`u (.p(a))`, `#(1, 2)`, `u.v.b`) | 30 + 17 | 6 + 7 | 26 + 7 |
| 9 | 43 | 38 | `generate` / `genvar` | 32 + 30 | 10 + 7 | 1 + 1 |
| 10 | 62 | 9 | delay control `#d` statements and intra-assignment delays | - | 39 + 5 | 23 + 4 |
| 11 | 36 | 30 | `paramset` (LRM 6.4) | 32 + 28 | - | 4 + 2 |
| 12 | 51 | 13 | ANSI-style port declarations in the module header (`module m(input a, ...)`) | 5 + 1 | 45 + 9 | 1 + 3 |
| 13 | 26 | 38 | `specparam` and `specify` blocks, timing checks (1364 clauses 14, 15) | - | 21 + 33 | 5 + 5 |
| 14 | 51 | 12 | array variables (`real x[0:3]`, `integer i[1:4]`) and memories (`reg [7:0] m [0:15]`) | 45 + 9 | 6 + 3 | - |
| 15 | 31 | 30 | user-defined primitives: `primitive` ... `table` (1364 clause 8) | - | 29 + 25 | 2 + 5 |
| 16 | 37 | 20 | assignment patterns / array literals (`'{...}`) | 35 + 20 | - | 2 + 0 |
| 17 | 29 | 20 | attribute instances `(* ... *)` | 18 + 13 | 4 + 4 | 7 + 3 |
| 18 | 32 | 12 | array parameters and ranged parameter declarations (`parameter real p[0:2]`, `parameter [3:0] p`) | 24 + 11 | 8 + 1 | - |
| 19 | 26 | 18 | loops: `for`, `while`, `repeat`, `forever` | 14 + 15 | 9 + 2 | 3 + 1 |
| 20 | 21 | 23 | operators and operand forms the expression parser lacks (`<<`, `>>`, `&`, `\|`, `^`, `~`, port access `I(<p>)`, ...) | 18 + 22 | 2 + 1 | 1 + 0 |

Per-language cells are `legal + reject`. The tables below give clauses, examples and messages.

### Verilog-A

1347 legal fixtures refused, in 61 groups; 414 reject fixtures refused at one of the same gaps, 249 refused with a diagnostic no legal fixture hits (possibly the right refusal; unverifiable until the legal twin compiles).

| # | legal | +reject | missing feature | clauses cited (fixtures) | two examples | vamsc says |
|---:|---:|---:|---|---|---|---|
| 1 | 639 | 19 | system tasks as statements (`$strobe`, `$display`, `$finish`, `$fwrite`, ...) | LRM 4.5 (91), LRM 4.2 (61), LRM 4.3 (52) | `verilog-a/annex_a_syntax/abstol_nature_identifier.va`<br>`verilog-a/ch05_analog_behavior/inductor_dc_short.va` | `` VA0205 expected a statement, found system identifier `$strobe` ``<br>merged: 581 x `` VA0205 expected a statement, found system identifier `$strobe` ``; 7 x `` VA0205 expected a statement, found system identifier `$discontinuity` ``; 7 x `` VA0205 expected a statement, found system identifier `$bound_step` ``; 6 x `` VA0205 expected a statement, found system identifier `$info` ``; and 16 more |
| 2 | 69 | 40 | event control statements `@(...)` (analog events `cross`/`above`/`timer`/`initial_step`, digital `@`) | LRM 5.10 (57), LRM 9.5 (8), LRM A.6 (4) | `verilog-a/annex_a_syntax/event_control.va`<br>`verilog-a/ch05_analog_behavior/final_step.va` | `` VA0205 expected a statement, found `@` `` |
| 3 | 80 | 20 | `string` variables and parameters | LRM 9.5 (52), LRM 9.4 (26), LRM 3.3 (16) | `verilog-a/annex_a_syntax/system_task_null_argument_space.va`<br>`verilog-a/ch09_system_tasks/l_format_library_cell.va` | `` VA0208 keyword `string` is reserved by the language but not implemented yet `` |
| 4 | 43 | 36 | user-defined functions (`function` ... `endfunction`, `analog function`) | LRM 4.7 (23), LRM 4.2 (8), LRM A.2 (6) | `verilog-a/annex_a_syntax/analog_function.va`<br>`verilog-a/ch04_expressions/own_expm1_function_warns.va` | `` VA0208 keyword `function` is reserved by the language but not implemented yet `` |
| 5 | 32 | 30 | `generate` / `genvar` | LRM 6.6 (22), LRM 6.9 (7), LRM 5.9 (4) | `verilog-a/annex_a_syntax/case_generate.va`<br>`verilog-a/ch06_hierarchy/generate_if_instantiates_one_arm.va` | `` VA0208 keyword `genvar` is reserved by the language but not implemented yet ``<br>merged: 23 x `` VA0208 keyword `genvar` is reserved by the language but not implemented yet ``; 9 x `` VA0208 keyword `generate` is reserved by the language but not implemented yet `` |
| 6 | 32 | 28 | `paramset` (LRM 6.4) | LRM 6.4 (32), LRM 3.4 (3), LRM 9.16 (3) | `verilog-a/annex_a_syntax/paramset.va`<br>`verilog-a/ch06_hierarchy/paramset_parameter_inside_range.va` | `` VA0203 expected a module, nature or discipline declaration, found keyword `paramset` `` |
| 7 | 35 | 20 | assignment patterns / array literals (`'{...}`) | LRM 4.5 (22), LRM 4.6 (8), LRM 3.4 (4) | `verilog-a/ch03_data_types/string_parameter_range.va`<br>`verilog-a/ch04_expressions/noise_table_card_knots.va` | `` VA0201 expected `)`, found an invalid token ``<br>merged: 17 x `` VA0201 expected `)`, found an invalid token `'{`  [in a statement starting with `<id>`] ``; 15 x `` VA0001 invalid character `'{` in source text ``; 3 x `` VA0201 expected `)`, found an invalid token `'{`  [in a statement starting with `parameter`] `` |
| 8 | 45 | 9 | array variables (`real x[0:3]`, `integer i[1:4]`) and memories (`reg [7:0] m [0:15]`) | LRM 9.21 (19), LRM 3.2 (14), LRM 5.7 (7) | `verilog-a/annex_a_syntax/expression_primaries.va`<br>`verilog-a/ch05_analog_behavior/held_array_after_a_pruned_held_scalar.va` | `` VA0201 expected `;`, found `[` ``<br>merged: 39 x `` VA0201 expected `;`, found `[`  [in a statement starting with `real`] ``; 6 x `` VA0201 expected `;`, found `[`  [in a statement starting with `integer`] `` |
| 9 | 30 | 17 | named port connections, ordered parameter overrides and hierarchical names (`u (.p(a))`, `#(1, 2)`, `u.v.b`) | LRM 6.2 (8), LRM 6.7 (7), LRM 6.3 (5) | `verilog-a/ch01_intro/signal_continuity_through_hierarchy.va`<br>`verilog-a/ch06_hierarchy/named_port_instantiation_unsupported.va` | `` VA0201 expected `)`, found `.` ``<br>merged: 9 x `` VA0201 expected `)`, found `.`  [in a statement starting with `<id>`] ``; 9 x `` VA0201 expected `.`, found number `<number>`  [in a statement starting with `<id>`] ``; 8 x `` VA0202 expected an expression, found `.`  [in a statement starting with `<id>`] ``; 4 x `` VA0201 expected `;`, found `.`  [in a statement starting with `<id>`] `` |
| 10 | 30 | 13 | based and sized integer literals (`4'b1010`, `'h3f`) | LRM 2.6 (12), LRM 4.2 (6), LRM 3.4 (6) | `verilog-a/annex_a_syntax/operators.va`<br>`verilog-a/ch03_data_types/dependent_control_shift_mixed_folded.va` | `` VA0001 invalid character `'` in source text ``<br>merged: 28 x `` VA0001 invalid character `'<base>` in source text ``; 1 x `` VA0201 expected `;`, found an invalid token `'<base>`  [in a statement starting with `parameter`] ``; 1 x `` VA0201 expected `;`, found an invalid token `'<base>`  [in a statement starting with `<id>`] `` |
| 11 | 18 | 22 | operators and operand forms the expression parser lacks (`<<`, `>>`, `&`, `\|`, `^`, `~`, port access `I(<p>)`, ...) | LRM 4.2 (9), LRM 5.4 (3), LRM 6.3 (3) | `verilog-a/annex_c_analog_subset/rc_34_port_access_read_accepted.va`<br>`verilog-a/ch04_expressions/constant_expression_of_parameters_and_operators.va` | `` VA0202 expected an expression, found `<` ``<br>merged: 6 x `` VA0202 expected an expression, found `<`  [in a statement starting with `<id>`] ``; 2 x `` VA0202 expected an expression, found `>`  [in a statement starting with `localparam`] ``; 2 x `` VA0202 expected an expression, found `<`  [in a statement starting with `parameter`] ``; 2 x `` VA0201 expected an identifier, found `<`  [in a statement starting with `branch`] ``; and 6 more |
| 12 | 24 | 11 | array parameters and ranged parameter declarations (`parameter real p[0:2]`, `parameter [3:0] p`) | LRM 3.4 (10), LRM 4.5 (8), LRM 4.2 (6) | `verilog-a/annex_a_syntax/expressions.va`<br>`verilog-a/ch04_expressions/assignment_pattern_group.va` | `` VA0201 expected `=`, found `[` ``<br>merged: 22 x `` VA0201 expected `=`, found `[`  [in a statement starting with `parameter`] ``; 1 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `parameter`] ``; 1 x `` VA0201 expected `;`, found `[`  [in a statement starting with `parameter`] `` |
| 13 | 19 | 14 | vectors: ranges on nets, regs and ports (`reg [7:0] r`, `electrical [0:3] bus`) | LRM 6.5 (10), LRM 3.6 (3), LRM 5.5 (3) | `verilog-a/ch03_data_types/nodeset_02_nodeset_bus_null_element.va`<br>`verilog-a/ch06_hierarchy/hierarchy_overview_instances_and_overrides.va` | `` VA0201 expected an identifier, found `[` ``<br>merged: 12 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `electrical`] ``; 6 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `inout`] ``; 1 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `input`] `` |
| 14 | 18 | 13 | attribute instances `(* ... *)` | LRM 2.9 (11), LRM 3.4 (3), LRM 3.2 (3) | `verilog-a/annex_a_syntax/attributes_comments_identifiers.va`<br>`verilog-a/ch03_data_types/desc_net_rows.va` | `` VA0204 expected a module item, found `(` ``<br>merged: 10 x `` VA0204 expected a module item, found `(*`  [in a statement starting with `(`] ``; 4 x `` VA0203 expected a module, nature or discipline declaration, found `(*`  [in a statement starting with `(`] ``; 3 x `` VA0205 expected a statement, found `(*` ``; 1 x `` VA0204 expected a module item, found `(*`  [in a statement starting with `<macro>`] `` |
| 15 | 14 | 15 | loops: `for`, `while`, `repeat`, `forever` | LRM 5.9 (10), LRM 5.11 (2), LRM 5.6 (1) | `verilog-a/ch04_expressions/noise_coefficient_beside_a_loop.va`<br>`verilog-a/ch05_analog_behavior/repeat_single.va` | `` VA0208 keyword `for` is reserved by the language but not implemented yet ``<br>merged: 9 x `` VA0208 keyword `for` is reserved by the language but not implemented yet ``; 2 x `` VA0201 expected `<+`, `=` or `<=`, found identifier `<id>`  [in a statement starting with `repeat`] ``; 2 x `` VA0208 keyword `while` is reserved by the language but not implemented yet ``; 1 x `` VA0201 expected `<+`, `=` or `<=`, found keyword `begin`  [in a statement starting with `repeat`] `` |
| 16 | 13 | 12 | `defparam` | LRM 6.3 (12), LRM 6.4 (5), 1364 12.2 (3) | `verilog-a/annex_a_syntax/defparam.va`<br>`verilog-a/ch06_hierarchy/elaboration_order_defparam_before_generate.va` | `` VA0208 keyword `defparam` is reserved by the language but not implemented yet `` |
| 17 | 10 | 9 | `aliasparam` | LRM 3.4 (9), LRM 6.3 (2), LRM 9.18 (2) | `verilog-a/annex_a_syntax/declarations.va`<br>`verilog-a/ch03_data_types/multiple_aliases_point_to_one_parameter.va` | `` VA0201 expected `;`, found `=` `` |
| 18 | 12 | 7 | declarations inside a named or unnamed block (`begin : b real x; ...`) | LRM 5.3 (5), LRM 6.8 (4), LRM 5.10 (3) | `verilog-a/annex_a_syntax/named_block_declares.va`<br>`verilog-a/ch05_analog_behavior/shadowed_block_locals_hold_independently.va` | `` VA0208 keyword `real` is reserved by the language but not implemented yet ``<br>merged: 8 x `` VA0208 keyword `real` is reserved by the language but not implemented yet ``; 2 x `` VA0208 keyword `integer` is reserved by the language but not implemented yet ``; 2 x `` VA0208 keyword `parameter` is reserved by the language but not implemented yet `` |
| 19 | 9 | 10 | derived natures (`nature child : parent`) | LRM 3.6 (6), LRM 4.5 (3), LRM 5.5 (2) | `verilog-a/annex_a_syntax/nature_declaration.va`<br>`verilog-a/ch03_data_types/idt_nature_related_overrides.va` | `` VA0201 expected a nature attribute such as `units`, `access` or `abstol`, found `:` `` |
| 20 | 15 | 4 | hierarchical system parameters on instances (`.$mfactor(...)`, `$xposition`, ...) | LRM 6.3 (15), LRM 9.18 (7), LRM 3.12 (3) | `verilog-a/ch06_hierarchy/geometric_position_sets_a_layout_dependent_value.va`<br>`verilog-a/ch06_hierarchy/mfactor_multiplies_flow_noise_power.va` | `` VA0201 expected an identifier, found system identifier `$mfactor` ``<br>merged: 9 x `` VA0201 expected an identifier, found system identifier `$mfactor`  [in a statement starting with `<id>`] ``; 5 x `` VA0201 expected an identifier, found system identifier `$xposition`  [in a statement starting with `<id>`] ``; 1 x `` VA0201 expected an identifier, found system identifier `$yposition`  [in a statement starting with `<id>`] `` |
| 21 | 9 | 9 | concatenation and replication (`{a, b}`, `{4{x}}`) | LRM 4.2 (6), LRM 6.5 (2), LRM A.8 (2) | `verilog-a/annex_a_syntax/concatenated_port.va`<br>`verilog-a/ch04_expressions/replication.va` | `` VA0201 expected `;`, found an invalid token ``<br>merged: 6 x `` VA0201 expected `;`, found an invalid token `{`  [in a statement starting with `<id>`] ``; 3 x `` VA0001 invalid character `{` in source text `` |
| 22 | 9 | 6 | escaped identifiers (`\name `) | LRM 2.8 (8), LRM B (3), LRM 10.4 (2) | `verilog-a/annex_b_keywords/escaped_keyword.va`<br>`verilog-a/ch02_lexical/escaped_keyword.va` | `` VA0001 invalid character `\` in source text `` |
| 23 | 10 | 4 | `case` statements | LRM 5.8 (5), LRM A.6 (2), LRM 5.9 (1) | `verilog-a/annex_a_syntax/behavioral_statements.va`<br>`verilog-a/ch05_analog_behavior/case_first_matching_item_wins.va` | `` VA0208 keyword `case` is reserved by the language but not implemented yet `` |
| 24 | 13 | 0 | standard constants missing from constants.vams (`` `P_H ``, `` `P_CELSIUS0 ``, ...) | LRM D.2 (13), LRM D.1 (3), LRM 10.1 (2) | `verilog-a/annex_c_analog_subset/standard_definitions.va`<br>`verilog-a/annex_d_standard_definitions/physical_constants_nist2010.va` | `` VA0101 macro or directive `P_H` is not defined ``<br>merged: 5 x `` VA0101 macro or directive `P_H` is not defined ``; 3 x `` VA0101 macro or directive `P_CELSIUS0` is not defined ``; 2 x `` VA0101 macro or directive `P_C` is not defined ``; 1 x `` VA0101 macro or directive `P_K_NIST2<n>` is not defined ``; and 2 more |
| 25 | 8 | 4 | parameter `exclude` ranges | LRM 3.4 (7), LRM 4.3 (1) | `verilog-a/ch03_data_types/parameter_range_legal_endpoints.va`<br>`verilog-a/ch03_data_types/range_card_value_inside.va` | `` VA0201 expected `;`, found keyword `exclude` `` |
| 26 | 9 | 2 | several parameters in one declaration (`parameter a = 1, b = 2;`) | LRM 6.3 (2), LRM A.6 (1), LRM 5.9 (1) | `verilog-a/annex_g_change_history/generate_replaced_by_analog_for.va`<br>`verilog-a/ch05_analog_behavior/vector_access.va` | `` VA0201 expected `;`, found `,` `` |
| 27 | 7 | 3 | VA0201 expected `<+`, `=` or `<=`, found `:`  [in a statement starting with `<id>`] | LRM 5.6 (6), LRM A.6 (1), LRM D.1 (1) | `verilog-a/annex_a_syntax/indirect_contribution.va`<br>`verilog-a/ch05_analog_behavior/indirect_contribution.va` | `` VA0201 expected `<+`, `=` or `<=`, found `:` `` |
| 28 | 9 | 1 | compiler directives not known (`` `pragma ``, `` `unconnected_drive ``, `` `__LINE__ ``, ...) | LRM 10.1 (6), LRM 6.2 (5), LRM 10.7 (3) | `verilog-a/ch10_directives/line_macro.va`<br>`verilog-a/ch10_directives/unconnected_drive_pulls_an_input_high.va` | `` VA0101 macro or directive `unconnected_drive` is not defined ``<br>merged: 5 x `` VA0101 macro or directive `unconnected_drive` is not defined ``; 3 x `` VA0101 macro or directive `__LINE__` is not defined ``; 1 x `` VA0101 macro or directive `pragma` is not defined `` |
| 29 | 6 | 4 | conditional generate constructs at module level (`if (P) begin ... end`) and other statements where a module item is expected | LRM 6.6 (5), 1364 12.4 (1), LRM 6.9 (1) | `verilog-a/ch06_hierarchy/generate_block_attribute_then_end.va`<br>`verilog-a/ch06_hierarchy/if_generate_values_drive_paramset_selection.va` | `` VA0208 keyword `if` is reserved by the language but not implemented yet `` |
| 30 | 8 | 1 | `ground` declarations | LRM 3.6 (5), LRM 1.3 (5), LRM 4.4 (1) | `verilog-a/annex_h_glossary/reference_node.va`<br>`verilog-a/ch03_data_types/domainless_discipline.va` | `` VA0208 keyword `ground` is reserved by the language but not implemented yet `` |
| 31 | 5 | 3 | VA0207 `analog` is not part of Verilog-A | LRM 10.6 (5), LRM 10.1 (1) | `verilog-a/ch10_directives/begin_keywords_1364_1995.va`<br>`verilog-a/ch10_directives/begin_keywords_region_survives_the_include_that_opened_it.va` | `` VA0207 `analog` is not part of Verilog-A `` |
| 32 | 4 | 4 | module parameter port list (`module m #(parameter ...)`) | LRM 6.2 (3), LRM A.1 (2), LRM 6.3 (2) | `verilog-a/annex_a_syntax/parameter_port_list.va`<br>`verilog-a/ch06_hierarchy/parameter_list_forms.va` | `` VA0201 expected `;`, found `#` `` |
| 33 | 4 | 3 | instance arrays (`u[3:0] (...)`), indexing and part-selects (`a[i]`, `a[3:0]`) | LRM 6.3 (3), LRM 6.2 (3), LRM 6.7 (2) | `verilog-a/ch06_hierarchy/defparam_instance_array_element.va`<br>`verilog-a/ch06_hierarchy/instance_array_range_over_parameter.va` | `` VA0201 expected `;`, found `[` ``<br>merged: 3 x `` VA0201 expected `;`, found `[`  [in a statement starting with `<id>`] ``; 1 x `` VA0201 expected `(`, found `[`  [in a statement starting with `<id>`] `` |
| 34 | 5 | 2 | net declarations with an assignment, delay, strength or initial value (`wire w = a;`, `wire #5 w;`, `electrical p = 2.75;`) | LRM 3.6 (5), LRM F.2 (1) | `verilog-a/ch03_data_types/net_nodeset.va`<br>`verilog-a/ch03_data_types/nodeset_hierarchical_declaration.va` | `` VA0201 expected `;`, found `=` `` |
| 35 | 6 | 1 | variable declaration with an initializer (`integer i = 0;`, `real x = 1.0;`, `reg r = 0;`) | LRM 3.2 (4), LRM 3.3 (2), LRM 4.2 (1) | `verilog-a/ch03_data_types/integer_negate_and_abs_wrap_in_a_constant.va`<br>`verilog-a/ch03_data_types/string_literal_to_integral.va` | `` VA0201 expected `;`, found `=` `` |
| 36 | 5 | 1 | ANSI-style port declarations in the module header (`module m(input a, ...)`) | LRM 6.5 (5), LRM A.2 (1), LRM A.1 (1) | `verilog-a/annex_a_syntax/module_ports.va`<br>`verilog-a/ch06_hierarchy/inout_port.va` | `` VA0201 expected an identifier, found keyword `input` ``<br>merged: 3 x `` VA0201 expected an identifier, found keyword `input`  [in a statement starting with `module`] ``; 1 x `` VA0201 expected an identifier, found keyword `inout`  [in a statement starting with `module`] ``; 1 x `` VA0201 expected an identifier, found keyword `output`  [in a statement starting with `module`] `` |
| 37 | 4 | 1 | VA0202 expected an expression, found `,`  [in a statement starting with `<id>`] | LRM 4.5 (2), LRM 6.2 (2), LRM 9.19 (1) | `verilog-a/ch04_expressions/filter_null_zeros_argument.va`<br>`verilog-a/ch06_hierarchy/blank_ordered_connection_unsupported.va` | `` VA0202 expected an expression, found `,` `` |
| 38 | 2 | 2 | VA0105 cannot find include file <string> | LRM D.3 (2), LRM 10.4 (1) | `verilog-a/annex_d_standard_definitions/driver_access_guard_idempotent.va`<br>`verilog-a/annex_d_standard_definitions/driver_access_include.va` | `VA0105 cannot find include file "driver_access.vams"` |
| 39 | 1 | 3 | VA0201 expected `)`, found `.`  [in a statement starting with `analog`] | LRM 5.5 (1), LRM 6.7 (1) | `verilog-a/ch05_analog_behavior/hierarchical_named_branch_access.va` | `` VA0201 expected `)`, found `.` `` |
| 40 | 3 | 1 | VA0201 expected a nature name, found `.`  [in a statement starting with `flow`] | LRM 3.6 (3), LRM 5.5 (1) | `verilog-a/ch03_data_types/derived_nature_from_discipline.va`<br>`verilog-a/ch03_data_types/discipline_override.va` | `` VA0201 expected a nature name, found `.` `` |
| 41 | 4 | 0 | VA0206 nesting is deeper than <n> levels | LRM 5.8 (1) | `verilog-a/annex_a_syntax/long_sum_under_the_nesting_limit.va`<br>`verilog-a/annex_a_syntax/sum_chain_past_the_old_parser_limit.va` | `VA0206 nesting is deeper than 1000 levels` |
| 42 | 3 | 1 | other module header forms | LRM 6.5 (3), LRM A.1 (2) | `verilog-a/annex_a_syntax/named_port.va`<br>`verilog-a/annex_a_syntax/null_port_connects_nothing.va` | `` VA0201 expected an identifier, found `.` ``<br>merged: 2 x `` VA0201 expected an identifier, found `.`  [in a statement starting with `module`] ``; 1 x `` VA0201 expected `)`, found `,`  [in a statement starting with `module`] `` |
| 43 | 1 | 2 | VA0107 macro `<id>` expands to itself | LRM 10.4 (1) | `verilog-a/ch10_directives/macro_expansion_past_the_old_128_limit.va` | `` VA0107 macro `M66` expands to itself `` |
| 44 | 1 | 2 | VA0201 expected `potential`, `flow` or `domain`, found identifier `<id>` | LRM 3.6 (1), LRM A.1 (1) | `verilog-a/ch03_data_types/discipline_user_attributes.va` | `` VA0201 expected `potential`, `flow` or `domain`, found identifier `max_voltage` `` |
| 45 | 2 | 1 | VA0202 expected an expression, found `)`  [in a statement starting with `<id>`] | LRM 6.3 (2), LRM 6.4 (1) | `verilog-a/ch06_hierarchy/hierarchy_empty_named_parameter.va`<br>`verilog-a/ch06_hierarchy/hierarchy_empty_paramset_tie.va` | `` VA0202 expected an expression, found `)` `` |
| 46 | 1 | 2 | VA0204 expected a module item, found identifier `<id>` | LRM 4.3 (1), LRM 4.7 (1) | `verilog-a/ch04_expressions/erfc_as_an_analog_function.va` | `` VA0204 expected a module item, found identifier `I` `` |
| 47 | 3 | 0 | `macromodule` | LRM A.1 (2), LRM 6.2 (1) | `verilog-a/annex_a_syntax/macromodule.va`<br>`verilog-a/annex_a_syntax/macromodule_contributes.va` | `` VA0203 expected a module, nature or discipline declaration, found identifier `macromodule` `` |

14 more group(s) with fewer than 3 fixtures each (18 legal fixtures in all): see `gaps.tsv`.


**Illegal input accepted (53 fixtures): checks vamsc does not make.** Each is a rule of its own; by chapter, with the clauses cited:

| chapter | fixtures | clauses cited (fixtures) | two examples |
|---|---:|---|---|
| verilog-a/annex_b_keywords | 15 | LRM B (15), LRM 2.8 (5) | `verilog-a/annex_b_keywords/07b_switch_primitive_keywords.va`<br>`verilog-a/annex_b_keywords/macromodule_keyword.va` |
| verilog-a/ch03_data_types | 12 | LRM 3.6 (8), LRM 3.13 (2), LRM 3.4 (2) | `verilog-a/ch03_data_types/annex_d_access_v_included_rejected.va`<br>`verilog-a/ch03_data_types/idt_nature_not_a_nature.va` |
| verilog-a/ch10_directives | 12 | LRM 10.6 (3), LRM 10.4 (3), LRM 10.1 (3), LRM 10.3 (2) | `verilog-a/ch10_directives/begin_keywords_vams.va`<br>`verilog-a/ch10_directives/directive_name_is_not_a_macro_name.va` |
| verilog-a/ch04_expressions | 4 | LRM 4.3 (2), LRM 4.1 (1), LRM 4.5 (1), LRM 4.4 (1) | `verilog-a/ch04_expressions/limexp_not_a_constant_expression_rejected.va`<br>`verilog-a/ch04_expressions/same_flow_terminals.va` |
| verilog-a/ch06_hierarchy | 3 | LRM 6.3 (1), LRM A.4 (1), LRM 6.5 (1) | `verilog-a/ch06_hierarchy/hierarchy_duplicate_parameter_rejected.va`<br>`verilog-a/ch06_hierarchy/parameter_list_empty_override_rejected.va` |
| verilog-a/annex_g_change_history | 2 | LRM 3.6 (1), LRM G.1 (1), LRM A.6 (1), LRM G.2 (1) | `verilog-a/annex_g_change_history/max_nature_attribute_rejected.va`<br>`verilog-a/annex_g_change_history/null_statement_unconditional_rejected.va` |
| verilog-a/ch02_lexical | 2 | LRM 2.5 (1), LRM 2.3 (1) | `verilog-a/ch02_lexical/65b_unary_of_unary_rejected.va`<br>`verilog-a/ch02_lexical/vertical_tab_is_not_white_space.va` |
| verilog-a/annex_a_syntax | 1 | LRM A.9 (1), LRM 2.3 (1) | `verilog-a/annex_a_syntax/reject_A_9_4_vertical_tab_is_not_white_space.va` |
| verilog-a/annex_c_analog_subset | 1 | LRM 10.4 (1), LRM C.12 (1) | `verilog-a/annex_c_analog_subset/define_vams_macro_text_rejected.va` |
| verilog-a/ch05_analog_behavior | 1 | LRM 5.5 (1) | `verilog-a/ch05_analog_behavior/reject_5_5_1_parameter_V_hides_access_function.va` |

### Verilog

785 legal fixtures refused, in 45 groups; 381 reject fixtures refused at one of the same gaps, 54 refused with a diagnostic no legal fixture hits (possibly the right refusal; unverifiable until the legal twin compiles).

| # | legal | +reject | missing feature | clauses cited (fixtures) | two examples | vamsc says |
|---:|---:|---:|---|---|---|---|
| 1 | 295 | 74 | vectors: ranges on nets, regs and ports (`reg [7:0] r`, `electrical [0:3] bus`) | 1364 17.2 (58), 1364 5.2 (21), 1364 9.7 (18) | `verilog/03_lexical_conventions/case_item_statement_attribute.v`<br>`verilog/11_scheduling/auto_state_never_written.v` | `` VA0201 expected an identifier, found `[` ``<br>merged: 241 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `reg`] ``; 21 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `wire`] ``; 16 x `` VA0201 expected `;`, found `[`  [in a statement starting with `reg`] ``; 9 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `input`] ``; and 3 more |
| 2 | 68 | 69 | system tasks as statements (`$strobe`, `$display`, `$finish`, `$fwrite`, ...) | 1364 17.1 (12), 1364 5.1 (8), 1364 17.2 (7) | `verilog/03_lexical_conventions/ams_lexical_long_distinct.v`<br>`verilog/17_system_tasks/fscanf.v` | `` VA0205 expected a statement, found system identifier `$display` ``<br>merged: 46 x `` VA0205 expected a statement, found system identifier `$display` ``; 7 x `` VA0205 expected a statement, found system identifier `$fwrite` ``; 5 x `` VA0205 expected a statement, found system identifier `$q_initialize` ``; 4 x `` VA0205 expected a statement, found system identifier `$printtimescale` ``; and 5 more |
| 3 | 41 | 14 | based and sized integer literals (`4'b1010`, `'h3f`) | LRM 8.5 (8), LRM A.3 (6), LRM 1.1 (6) | `verilog/03_lexical_conventions/unsized_signed_32bit_constant.v`<br>`verilog/09_behavioral_modeling/concatenation_targets.v` | `` VA0001 invalid character `'` in source text ``<br>merged: 40 x `` VA0001 invalid character `'<base>` in source text ``; 1 x `` VA0201 expected `;`, found an invalid token `'<base>`  [in a statement starting with `<id>`] `` |
| 4 | 45 | 9 | ANSI-style port declarations in the module header (`module m(input a, ...)`) | 1364 12.3 (8), 1364 15.3 (6), 1364 14.6 (5) | `verilog/04_data_types/type_net_array.v`<br>`verilog/15_timing_checks/fullskew_checks_both_orders.v` | `` VA0201 expected an identifier, found keyword `input` ``<br>merged: 36 x `` VA0201 expected an identifier, found keyword `input`  [in a statement starting with `module`] ``; 7 x `` VA0201 expected an identifier, found keyword `output`  [in a statement starting with `module`] ``; 2 x `` VA0201 expected an identifier, found keyword `inout`  [in a statement starting with `module`] `` |
| 5 | 21 | 33 | `specparam` and `specify` blocks, timing checks (1364 clauses 14, 15) | 1364 14.2 (5), 1364 14.3 (4), 1364 A.7 (4) | `verilog/04_data_types/specparam_module_body_delay.v`<br>`verilog/14_specify_blocks/x_transition_delays.v` | `VA0207 a net declaration with a discipline is not part of Verilog`<br>merged: 14 x `` VA0207 a net declaration with a discipline is not part of Verilog  [in a statement starting with `specify`] ``; 6 x `` VA0204 expected a module item, found identifier `specify` ``; 1 x `` VA0207 a net declaration with a discipline is not part of Verilog  [in a statement starting with `specparam`] `` |
| 6 | 29 | 25 | user-defined primitives: `primitive` ... `table` (1364 clause 8) | 1364 8.1 (16), LRM A.5 (11), 1364 8.5 (4) | `verilog/08_udp/definition_placement.v`<br>`verilog/08_udp/udp_65_inputs.v` | `` VA0203 expected a module, nature or discipline declaration, found identifier `primitive` `` |
| 7 | 39 | 5 | delay control `#d` statements and intra-assignment delays | 1364 15.5 (11), 1364 15.2 (6), 1364 17.7 (5) | `verilog/03_lexical_conventions/unsized_wide_constant.v`<br>`verilog/15_timing_checks/recrem.v` | `` VA0205 expected a statement, found `#` `` |
| 8 | 16 | 20 | tasks (`task` ... `endtask`) | 1364 10.2 (10), LRM 1.1 (5), 1364 10.3 (3) | `verilog/10_tasks_functions/automatic_activation_events.v`<br>`verilog/10_tasks_functions/static_task_item_hierarchical.v` | `VA0207 a net declaration with a discipline is not part of Verilog`<br>merged: 14 x `` VA0207 a net declaration with a discipline is not part of Verilog  [in a statement starting with `task`] ``; 2 x `` VA0202 expected an expression, found keyword `input`  [in a statement starting with `task`] `` |
| 9 | 30 | 5 | net types beyond `wire` (`tri`, `wand`, `wor`, `supply0/1`, `trireg`, `uwire`, ...) and `time` variables | 1364 4.6 (9), LRM A.2 (8), LRM 1.1 (8) | `verilog/04_data_types/capacitive_network_figure_4_2.v`<br>`verilog/07_gate_switch_level/tranif0_rtranif0_weak_reduction.v` | `` VA0204 expected a module item, found identifier `trireg` ``<br>merged: 5 x `` VA0204 expected a module item, found identifier `trireg` ``; 5 x `` VA0207 a net declaration with a discipline is not part of Verilog  [in a statement starting with `supply1`] ``; 4 x `` VA0207 a net declaration with a discipline is not part of Verilog  [in a statement starting with `wand`] ``; 3 x `` VA0207 a net declaration with a discipline is not part of Verilog  [in a statement starting with `time`] ``; and 7 more |
| 10 | 18 | 16 | `config` blocks and library map files (1364 clause 13) | 1364 13.3 (16), 1364 13.5 (5), 1364 13.4 (3) | `verilog/13_configuration/cell_use_binds_named_cell.v`<br>`verilog/13_configuration/config_named_like_module.v` | `` VA0203 expected a module, nature or discipline declaration, found identifier `config` `` |
| 11 | 19 | 13 | user-defined functions (`function` ... `endfunction`, `analog function`) | 1364 10.4 (11), 1364 A.2 (4), 1364 4.10 (2) | `verilog/03_lexical_conventions/subroutine_statement_attribute.v`<br>`verilog/10_tasks_functions/disable_block_in_function.v` | `` VA0208 keyword `function` is reserved by the language but not implemented yet `` |
| 12 | 21 | 7 | compiler directives not known (`` `pragma ``, `` `unconnected_drive ``, `` `__LINE__ ``, ...) | 1364 28.4 (14), 1364 28.3 (6), 1364 19.9 (4) | `verilog/19_compiler_directives/pragma_unrecognized_no_effect.v`<br>`verilog/28_protected_envelopes/protect_encrypt_agent_metadata.v` | `` VA0101 macro or directive `pragma` is not defined ``<br>merged: 17 x `` VA0101 macro or directive `pragma` is not defined ``; 4 x `` VA0101 macro or directive `unconnected_drive` is not defined `` |
| 13 | 13 | 13 | gate and switch primitives (`and`, `nand`, `pullup`, `tran`, ...) | 1364 7.1 (4), 1364 7.14 (3), LRM A.3 (3) | `verilog/07_gate_switch_level/every_primitive.v`<br>`verilog/07_gate_switch_level/primitive_pull_ignored_polarity.v` | `` VA0208 keyword `or` is reserved by the language but not implemented yet ``<br>merged: 2 x `` VA0208 keyword `or` is reserved by the language but not implemented yet ``; 2 x `` VA0204 expected a module item, found identifier `pullup` ``; 1 x `` VA0204 expected a module item, found identifier `and` ``; 1 x `` VA0201 expected `.`, found number `<number>`  [in a statement starting with `and`] ``; and 7 more |
| 14 | 14 | 10 | named events and event arrays (`event e;`) | 1364 9.7 (9), 1364 A.2 (2), 1364 10.2 (2) | `verilog/09_behavioral_modeling/event_array.v`<br>`verilog/09_behavioral_modeling/named_event_silent_always.v` | `VA0207 a net declaration with a discipline is not part of Verilog` |
| 15 | 10 | 7 | `generate` / `genvar` | 1364 12.4 (6), 1364 12.5 (2), 1364 A.9 (2) | `verilog/12_hierarchy/generate_block_continuous_assign.v`<br>`verilog/12_hierarchy/instance_select.v` | `` VA0208 keyword `genvar` is reserved by the language but not implemented yet ``<br>merged: 8 x `` VA0208 keyword `genvar` is reserved by the language but not implemented yet ``; 2 x `` VA0208 keyword `generate` is reserved by the language but not implemented yet `` |
| 16 | 9 | 5 | net declarations with an assignment, delay, strength or initial value (`wire w = a;`, `wire #5 w;`, `electrical p = 2.75;`) | 1364 7.14 (3), 1364 6.1 (3), LRM A.2 (3) | `verilog/04_data_types/net_declaration_drive_strength.v`<br>`verilog/07_gate_switch_level/unordered_delay_triples.v` | `` VA0201 expected an identifier, found `#` ``<br>merged: 4 x `` VA0201 expected an identifier, found `#`  [in a statement starting with `wire`] ``; 3 x `` VA0201 expected an identifier, found `(`  [in a statement starting with `wire`] ``; 2 x `` VA0201 expected `;`, found `=`  [in a statement starting with `wire`] `` |
| 17 | 6 | 7 | named port connections, ordered parameter overrides and hierarchical names (`u (.p(a))`, `#(1, 2)`, `u.v.b`) | 1364 13.2 (3), 1364 A.1 (2), LRM A.1 (2) | `verilog/13_configuration/command_line_search_order.v`<br>`verilog/13_configuration/resolution_order.v` | `` VA0201 expected `.`, found number `1` `` |
| 18 | 9 | 2 | continuous assignment forms (`assign (strong0, weak1) ...`, lists, vector targets) | 1364 7.10 (6), LRM A.6 (5), LRM A.2 (5) | `verilog/06_assignments/assign_drive_strength.v`<br>`verilog/07_gate_switch_level/highz_half_strength.v` | `` VA0201 expected an identifier, found `(` `` |
| 19 | 9 | 2 | delays on continuous assignments and instances (`assign #d`, `#(...)` on a gate) | 1364 6.1 (6), LRM A.6 (4), LRM 8.5 (4) | `verilog/04_data_types/net_x_before_delayed_driver.v`<br>`verilog/06_assignments/assign_delay_turnoff.v` | `` VA0201 expected `;`, found `#` `` |
| 20 | 9 | 2 | loops: `for`, `while`, `repeat`, `forever` | 1364 9.8 (3), 1364 9.7 (2), LRM 1.1 (2) | `verilog/09_behavioral_modeling/named_block_reg.v`<br>`verilog/09_behavioral_modeling/sched_wait_expression.v` | `` VA0201 expected `<+`, `=` or `<=`, found keyword `begin` ``<br>merged: 2 x `` VA0201 expected `<+`, `=` or `<=`, found keyword `begin`  [in a statement starting with `repeat`] ``; 2 x `` VA0201 expected `<+`, `=` or `<=`, found system identifier `$display`  [in a statement starting with `wait`] ``; 2 x `` VA0201 expected `<+`, `=` or `<=`, found identifier `<id>`  [in a statement starting with `disable`] ``; 1 x `` VA0201 expected `<+`, `=` or `<=`, found identifier `fork`  [in a statement starting with `repeat`] ``; and 2 more |
| 21 | 8 | 1 | array parameters and ranged parameter declarations (`parameter real p[0:2]`, `parameter [3:0] p`) | 1364 4.10 (3), 1364 5.2 (2), 1364 12.2 (2) | `verilog/04_data_types/parameter_range_selects.v`<br>`verilog/12_hierarchy/override_type_and_range.v` | `` VA0201 expected an identifier, found `[` ``<br>merged: 5 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `parameter`] ``; 2 x `` VA0201 expected `;`, found `[`  [in a statement starting with `localparam`] ``; 1 x `` VA0201 expected `;`, found `[`  [in a statement starting with `parameter`] `` |
| 22 | 6 | 3 | array variables (`real x[0:3]`, `integer i[1:4]`) and memories (`reg [7:0] m [0:15]`) | 1364 4.8 (3), 1364 9.2 (2), 1364 9.7 (2) | `verilog/04_data_types/native_real_arrays.v`<br>`verilog/10_tasks_functions/native_real_subroutines.v` | `` VA0201 expected `;`, found `[` ``<br>merged: 3 x `` VA0201 expected `;`, found `[`  [in a statement starting with `real`] ``; 3 x `` VA0201 expected `;`, found `[`  [in a statement starting with `integer`] `` |
| 23 | 6 | 3 | several parameters in one declaration (`parameter a = 1, b = 2;`) | LRM 5.10 (1), 1364 9.7 (1), LRM 6.9 (1) | `verilog/09_behavioral_modeling/event_arrays.v`<br>`verilog/12_hierarchy/parameter_assignment_forms.v` | `` VA0201 expected `;`, found `,` `` |
| 24 | 4 | 4 | attribute instances `(* ... *)` | 1364 3.8 (3), 1364 A.9 (1) | `verilog/03_lexical_conventions/attribute_positions.v`<br>`verilog/03_lexical_conventions/examples.v` | `` VA0203 expected a module, nature or discipline declaration, found `(` ``<br>merged: 3 x `` VA0203 expected a module, nature or discipline declaration, found `(*`  [in a statement starting with `(`] ``; 1 x `` VA0205 expected a statement, found `(*` `` |
| 25 | 6 | 2 | declarations inside a named or unnamed block (`begin : b real x; ...`) | 1364 9.8 (2), 1364 A.6 (2), 1364 12.5 (1) | `verilog/09_behavioral_modeling/block_name_reference.v`<br>`verilog/12_hierarchy/scope_lexical_shadow.v` | `` VA0208 keyword `integer` is reserved by the language but not implemented yet ``<br>merged: 3 x `` VA0208 keyword `integer` is reserved by the language but not implemented yet ``; 2 x `` VA0208 keyword `reg` is reserved by the language but not implemented yet ``; 1 x `` VA0208 keyword `parameter` is reserved by the language but not implemented yet `` |
| 26 | 6 | 2 | escaped identifiers (`\name `) | 1364 3.7 (5), LRM 2.8 (4), 1364 B (1) | `verilog/03_lexical_conventions/ams_lexical_escaped_ascii.v`<br>`verilog/03_lexical_conventions/ams_lexical_punctuation_identity.v` | `` VA0001 invalid character `\` in source text `` |
| 27 | 5 | 3 | other module header forms | 1364 A.1 (4), 1364 12.3 (1), 1364 12.1 (1) | `verilog/12_hierarchy/explicit_port_names.v`<br>`verilog/A_formal_syntax/b_A_1_3_null_port.v` | `` VA0201 expected an identifier, found `.` ``<br>merged: 2 x `` VA0201 expected an identifier, found `.`  [in a statement starting with `module`] ``; 2 x `` VA0201 expected `)`, found `,`  [in a statement starting with `module`] ``; 1 x `` VA0201 expected `)`, found `[`  [in a statement starting with `module`] `` |
| 28 | 3 | 4 | module parameter port list (`module m #(parameter ...)`) | 1364 4.10 (2), 1364 4.8 (1), 1364 A.1 (1) | `verilog/04_data_types/port_list_parameter_defparam.v`<br>`verilog/04_data_types/time_parameter_is_unsigned_64.v` | `` VA0201 expected `;`, found `#` `` |
| 29 | 1 | 5 | conditional generate constructs at module level (`if (P) begin ... end`) and other statements where a module item is expected | 1364 9.3 (1) | `verilog/09_behavioral_modeling/assignment_assign_deassign.v` | `` VA0208 keyword `assign` is reserved by the language but not implemented yet `` |
| 30 | 2 | 2 | other characters the lexer refuses | 1364 19.5 (1), 1364 19.3 (1) | `verilog/19_compiler_directives/include_relative_file.v`<br>`verilog/19_compiler_directives/macro_text_1800_forms_warn.v` | `` VA0201 expected `)`, found an invalid token ``<br>merged: 1 x `` VA0201 expected `)`, found an invalid token `)`  [in a statement starting with `initial`] ``; 1 x `` VA0001 invalid character ``` in source text `` |
| 31 | 1 | 3 | other declarations vamsc parses as a discipline net in Verilog | 1364 12.5 (1), 1364 3.7 (1), LRM 6.7 (1) | `verilog/03_lexical_conventions/ams_lexical_escaped_hierarchy.v` | `VA0207 a net declaration with a discipline is not part of Verilog` |
| 32 | 1 | 3 | typed port declarations (`output reg q`, `input integer i`, `input real x`) | 1364 A.2 (1) | `verilog/A_formal_syntax/b_A_2_2_1_net_and_variable_types.v` | `` VA0201 expected an identifier, found keyword `integer` `` |
| 33 | 1 | 2 | `case` statements | 1364 A.6 (1) | `verilog/A_formal_syntax/grammar_nullable_statement.v` | `` VA0208 keyword `case` is reserved by the language but not implemented yet `` |
| 34 | 2 | 1 | concatenation and replication (`{a, b}`, `{4{x}}`) | 1364 12.3 (1), 1364 A.1 (1) | `verilog/12_hierarchy/select_and_concatenation_ports.v`<br>`verilog/A_formal_syntax/b_A_1_3_concat_port.v` | `` VA0001 invalid character `{` in source text `` |
| 35 | 1 | 2 | event control statements `@(...)` (analog events `cross`/`above`/`timer`/`initial_step`, digital `@`) | LRM 8.5 (1), 1364 9.7 (1) | `verilog/09_behavioral_modeling/sched_implicit_event_exclusion.v` | `` VA0205 expected a statement, found `@` `` |
| 36 | 2 | 1 | operators and operand forms the expression parser lacks (`<<`, `>>`, `&`, `\|`, `^`, `~`, port access `I(<p>)`, ...) | 1364 4.10 (1), 1364 5 (1) | `verilog/04_data_types/localparam_from_parameter.v`<br>`verilog/05_expressions/constant_operands.v` | `` VA0202 expected an expression, found `<` `` |

9 more group(s) with fewer than 3 fixtures each (9 legal fixtures in all): see `gaps.tsv`.


**Illegal input accepted (11 fixtures): checks vamsc does not make.** Each is a rule of its own; by chapter, with the clauses cited:

| chapter | fixtures | clauses cited (fixtures) | two examples |
|---|---:|---|---|
| verilog/12_hierarchy | 3 | 1364 12.3 (3) | `verilog/12_hierarchy/input_declared_reg_rejected.v`<br>`verilog/12_hierarchy/output_to_variable_rejected.v` |
| verilog/13_configuration | 3 | 1364 13.2 (3) | `verilog/13_configuration/config_in_map_rejected.v`<br>`verilog/13_configuration/library_without_path_rejected.v` |
| verilog/09_behavioral_modeling | 2 | 1364 9.9 (2) | `verilog/09_behavioral_modeling/always_without_statement_rejected.v`<br>`verilog/09_behavioral_modeling/initial_without_statement_rejected.v` |
| verilog/A_formal_syntax | 2 | 1364 A.1 (2), LRM A.1 (2) | `verilog/A_formal_syntax/b_A_1_1_include_without_path_rejected.v`<br>`verilog/A_formal_syntax/b_A_1_1_include_without_semicolon_rejected.v` |
| verilog/19_compiler_directives | 1 | 1364 19.11 (1) | `verilog/19_compiler_directives/begin_keywords_2005_under_2001_rejected.v` |

### Verilog-AMS

460 legal fixtures refused, in 49 groups; 140 reject fixtures refused at one of the same gaps, 52 refused with a diagnostic no legal fixture hits (possibly the right refusal; unverifiable until the legal twin compiles).

| # | legal | +reject | missing feature | clauses cited (fixtures) | two examples | vamsc says |
|---:|---:|---:|---|---|---|---|
| 1 | 80 | 18 | `connectmodule` and `connectrules` (LRM 7.7, 7.8) | LRM 7.8 (46), LRM F.2 (24), LRM 7.7 (17) | `verilog-ams/annex_a_syntax/connectrules_declaration.va`<br>`verilog-ams/ch07_mixed_signal/discipline_resolution_basic_figure_7_3.va` | `` VA0203 expected a module, nature or discipline declaration, found keyword `connectmodule` ``<br>merged: 66 x `` VA0203 expected a module, nature or discipline declaration, found keyword `connectmodule` ``; 14 x `` VA0203 expected a module, nature or discipline declaration, found keyword `connectrules` `` |
| 2 | 92 | 5 | system tasks as statements (`$strobe`, `$display`, `$finish`, `$fwrite`, ...) | LRM E.2 (19), LRM E.3 (15), LRM 6.7 (13) | `spice/cccs_inside_a_spice_subcircuit.va`<br>`verilog-ams/ch07_mixed_signal/discrete_discipline.va` | `` VA0205 expected a statement, found system identifier `$strobe` ``<br>merged: 80 x `` VA0205 expected a statement, found system identifier `$strobe` ``; 3 x `` VA0204 expected a module item, found system identifier `$display`  [in a statement starting with `<macro>`] ``; 2 x `` VA0205 expected a statement, found system identifier `$display` ``; 2 x `` VA0205 expected a statement, found system identifier `$resistor` ``; and 5 more |
| 3 | 46 | 25 | based and sized integer literals (`4'b1010`, `'h3f`) | LRM 7.3 (26), LRM 8.5 (14), LRM 8.4 (12) | `verilog-ams/annex_a_syntax/case_equality_in_analog.va`<br>`verilog-ams/ch07_mixed_signal/kcl_node_solved_at_every_mixed_point.va` | `` VA0001 invalid character `'` in source text `` |
| 4 | 30 | 10 | vectors: ranges on nets, regs and ports (`reg [7:0] r`, `electrical [0:3] bus`) | LRM 7.3 (15), LRM 8.4 (4), LRM A.2 (3) | `verilog-ams/annex_a_syntax/digital_declaration_forms_in_va.va`<br>`verilog-ams/ch07_mixed_signal/guarded_d2a_holds.va` | `` VA0201 expected an identifier, found `[` ``<br>merged: 24 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `reg`] ``; 2 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `wire`] ``; 2 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `electrical`] ``; 1 x `` VA0201 expected `;`, found `[`  [in a statement starting with `reg`] ``; and 1 more |
| 5 | 26 | 7 | named port connections, ordered parameter overrides and hierarchical names (`u (.p(a))`, `#(1, 2)`, `u.v.b`) | LRM E.3 (18), LRM 6.7 (18), LRM E.2 (18) | `spice/passive_named_ports.va`<br>`spice/primitive_vccs.va` | `` VA0202 expected an expression, found `.` ``<br>merged: 19 x `` VA0202 expected an expression, found `.`  [in a statement starting with `<id>`] ``; 4 x `` VA0201 expected `;`, found `.`  [in a statement starting with `<id>`] ``; 2 x `` VA0201 expected `.`, found number `<number>`  [in a statement starting with `<id>`] ``; 1 x `` VA0201 expected `)`, found `.`  [in a statement starting with `<id>`] `` |
| 6 | 23 | 8 | `initial` where vamsc does not have it (analog `initial` blocks; `initial` in Verilog-A/AMS files) | LRM 9.20 (10), LRM 5.2 (8), LRM 9.13 (3) | `verilog-ams/annex_a_syntax/analog_initial.va`<br>`verilog-ams/ch09_system_tasks/analog_node_alias.va` | `` VA0208 keyword `initial` is reserved by the language but not implemented yet `` |
| 7 | 23 | 7 | event expressions in `always @(...)` beyond a signal list (`cross(...)`, `absdelta(...)`, `driver_update`) | LRM 5.10 (22), LRM 8.4 (5), LRM 7.3 (5) | `verilog-ams/ch05_analog_behavior/absdelta_direction_change.va`<br>`verilog-ams/ch07_mixed_signal/absdelta_runtime_reversal.va` | `` VA0201 expected `)`, found `(` `` |
| 8 | 23 | 4 | delay control `#d` statements and intra-assignment delays | LRM 5.10 (7), LRM 7.3 (5), LRM A.7 (3) | `verilog-ams/annex_a_syntax/child_output_reg_drives_parent_wire.va`<br>`verilog-ams/ch07_mixed_signal/absdelta_runtime_enable.va` | `` VA0205 expected a statement, found `#` `` |
| 9 | 13 | 2 | event control statements `@(...)` (analog events `cross`/`above`/`timer`/`initial_step`, digital `@`) | LRM 5.10 (9), LRM 7.3 (6), LRM A.6 (1) | `verilog-ams/annex_a_syntax/named_event_trigger.va`<br>`verilog-ams/ch07_mixed_signal/analog_event_variable_drives_wreal_assign.va` | `` VA0205 expected a statement, found `@` `` |
| 10 | 5 | 8 | user-defined functions (`function` ... `endfunction`, `analog function`) | LRM 4.7 (5), LRM A.2 (1), LRM 7.3 (1) | `verilog-ams/annex_a_syntax/function_input_formals_only.va`<br>`verilog-ams/ch11_vpi/function_call_object.va` | `` VA0208 keyword `function` is reserved by the language but not implemented yet `` |
| 11 | 5 | 5 | `specparam` and `specify` blocks, timing checks (1364 clauses 14, 15) | LRM 1.1 (3), LRM A.2 (3), LRM A.7 (2) | `verilog-ams/annex_a_syntax/specify_block_unsupported.va`<br>`verilog-ams/annex_a_syntax/specparam_module_item_value.va` | `` VA0201 expected `;`, found `=` ``<br>merged: 2 x `` VA0201 expected `;`, found `=`  [in a statement starting with `specparam`] ``; 1 x `` VA0201 expected `;`, found identifier `<id>`  [in a statement starting with `specparam`] ``; 1 x `` VA0201 expected an identifier, found `[`  [in a statement starting with `specparam`] ``; 1 x `` VA0201 expected an identifier, found system identifier `$setup` `` |
| 12 | 7 | 3 | attribute instances `(* ... *)` | LRM E.3 (6), LRM 6.7 (5), LRM 2.9 (4) | `spice/attribute_ignored_on_ordinary_instances.va`<br>`spice/primitive_mixed_discipline_override.va` | `` VA0204 expected a module item, found `(` ``<br>merged: 6 x `` VA0204 expected a module item, found `(*`  [in a statement starting with `(`] ``; 1 x `` VA0201 expected an identifier, found `(*`  [in a statement starting with `module`] `` |
| 13 | 3 | 6 | gate and switch primitives (`and`, `nand`, `pullup`, `tran`, ...) | LRM A.3 (3), LRM 1.1 (1) | `verilog-ams/annex_a_syntax/gate_instantiation_truth_table.va`<br>`verilog-ams/annex_a_syntax/primitive_strengths_unsupported.va` | `` VA0208 keyword `or` is reserved by the language but not implemented yet ``<br>merged: 1 x `` VA0208 keyword `or` is reserved by the language but not implemented yet ``; 1 x `` VA0204 expected a module item, found identifier `pulldown` ``; 1 x `` VA0204 expected a module item, found identifier `pullup` `` |
| 14 | 6 | 3 | net declarations with an assignment, delay, strength or initial value (`wire w = a;`, `wire #5 w;`, `electrical p = 2.75;`) | LRM A.2 (5), LRM 1.1 (2), 1364 6.1 (1) | `verilog-ams/annex_a_syntax/drive_strength_unsupported.va`<br>`verilog-ams/annex_a_syntax/net_delay_unsupported.va` | `` VA0201 expected an identifier, found `(` ``<br>merged: 2 x `` VA0201 expected an identifier, found `(`  [in a statement starting with `wire`] ``; 2 x `` VA0201 expected an identifier, found `#`  [in a statement starting with `wire`] ``; 1 x `` VA0201 expected `;`, found `=`  [in a statement starting with `electrical`] ``; 1 x `` VA0201 expected `;`, found `=`  [in a statement starting with `wreal`] `` |
| 15 | 7 | 2 | several parameters in one declaration (`parameter a = 1, b = 2;`) | LRM 9.17 (7) | `spice/limit_pnjlimds_bsim_pmos_von_at_old.va`<br>`spice/limit_seed_bsim3_pmos_initjct.va` | `` VA0201 expected `;`, found `,` `` |
| 16 | 7 | 1 | `ground` declarations | LRM 3.6 (4), LRM 5.4 (2), LRM 6.7 (1) | `verilog-ams/ch06_hierarchy/hierarchical_analog_probes_from_digital.va`<br>`verilog-ams/ch12_vpi_routines/env_probe.va` | `` VA0208 keyword `ground` is reserved by the language but not implemented yet `` |
| 17 | 6 | 2 | derived natures (`nature child : parent`) | LRM 5.5 (4), LRM 7.2 (4), LRM 7.7 (2) | `verilog-ams/ch07_mixed_signal/figure_7_2_resolveto_two_levels.va`<br>`verilog-ams/ch07_mixed_signal/node_abstol_vector_ports.va` | `` VA0201 expected a nature attribute such as `units`, `access` or `abstol`, found `:` `` |
| 18 | 2 | 5 | user-defined primitives: `primitive` ... `table` (1364 clause 8) | LRM 1.1 (1), LRM A.1 (1), LRM A.5 (1) | `verilog-ams/annex_a_syntax/udp_declaration_unsupported.va`<br>`verilog-ams/digital/digital_delay_primitive_notation.v` | `` VA0203 expected a module, nature or discipline declaration, found identifier `primitive` `` |
| 19 | 4 | 2 | `paramset` (LRM 6.4) | LRM E.3 (4), LRM 6.4 (2), LRM E.4 (1) | `spice/spice_binning.va`<br>`spice/spice_paramset_shadow_warning.va` | `` VA0203 expected a module, nature or discipline declaration, found keyword `paramset` `` |
| 20 | 2 | 4 | typed port declarations (`output reg q`, `input integer i`, `input real x`) | LRM A.2 (2), LRM A.6 (1) | `verilog-ams/annex_a_syntax/output_variable_port_written.va`<br>`verilog-ams/annex_a_syntax/task_declaration_enabled_from_initial.va` | `` VA0201 expected an identifier, found keyword `integer` ``<br>merged: 1 x `` VA0201 expected an identifier, found keyword `integer`  [in a statement starting with `output`] ``; 1 x `` VA0201 expected an identifier, found keyword `integer`  [in a statement starting with `input`] `` |
| 21 | 3 | 2 | VA0202 expected an expression, found `=`  [in a statement starting with `<id>`] | LRM 4.2 (2), LRM 7.3 (2), LRM C.5 (2) | `verilog-ams/annex_c_analog_subset/case_equality_accepted.va`<br>`verilog-ams/annex_c_analog_subset/case_inequality.va` | `` VA0202 expected an expression, found `=` `` |
| 22 | 4 | 1 | `string` variables and parameters | LRM 9.5 (4), LRM 7.3 (1), LRM 9.4 (1) | `verilog-ams/ch07_mixed_signal/display_binary_operand_analog.va`<br>`verilog-ams/ch09_system_tasks/file_descriptor_shared_across_contexts.va` | `` VA0208 keyword `string` is reserved by the language but not implemented yet `` |
| 23 | 2 | 3 | delays on continuous assignments and instances (`assign #d`, `#(...)` on a gate) | LRM A.6 (1), LRM A.2 (1), LRM A.8 (1) | `verilog-ams/annex_a_syntax/mintypmax_delay_takes_typical.va`<br>`verilog-ams/ch08_scheduling/blocking_assignment_delay.va` | `` VA0201 expected `;`, found `#` ``<br>merged: 1 x `` VA0201 expected `;`, found `#`  [in a statement starting with `assign`] ``; 1 x `` VA0201 expected `;`, found `#`  [in a statement starting with `<id>`] `` |
| 24 | 5 | 0 | escaped identifiers (`\name `) | LRM 6.7 (4), LRM E.2 (4), LRM 2.8 (3) | `spice/spice_digit_names.va`<br>`spice/spice_keyword_names.va` | `` VA0001 invalid character `\` in source text `` |
| 25 | 1 | 3 | ANSI-style port declarations in the module header (`module m(input a, ...)`) | LRM 7.2 (1) | `verilog-ams/ch07_mixed_signal/analog_port.va` | `` VA0201 expected an identifier, found keyword `input` `` |
| 26 | 3 | 1 | loops: `for`, `while`, `repeat`, `forever` | LRM A.6 (1), LRM G.2 (1), LRM 5.9 (1) | `verilog-ams/annex_g_change_history/forever_is_a_digital_loop.va`<br>`verilog-ams/ch11_vpi/assignment_loop_objects.va` | `` VA0208 keyword `for` is reserved by the language but not implemented yet ``<br>merged: 2 x `` VA0208 keyword `for` is reserved by the language but not implemented yet ``; 1 x `` VA0201 expected `<+`, `=` or `<=`, found `#`  [in a statement starting with `forever`] `` |
| 27 | 1 | 2 | `defparam` | LRM F.2 (1), LRM A.9 (1), LRM A.2 (1) | `verilog-ams/annex_a_syntax/root_anchored_paths.va` | `` VA0208 keyword `defparam` is reserved by the language but not implemented yet `` |

22 more group(s) with fewer than 3 fixtures each (31 legal fixtures in all): see `gaps.tsv`.


**Illegal input accepted (6 fixtures): checks vamsc does not make.** Each is a rule of its own; by chapter, with the clauses cited:

| chapter | fixtures | clauses cited (fixtures) | two examples |
|---|---:|---|---|
| verilog-ams/ch10_directives | 2 | LRM 10.2 (1), LRM 10.1 (1) | `verilog-ams/ch10_directives/default_discipline_qualifier_grammar.va`<br>`verilog-ams/ch10_directives/default_nettype_value_grammar.va` |
| verilog-ams/annex_b_keywords | 1 | LRM B (1) | `verilog-ams/annex_b_keywords/net_strength_keywords.va` |
| verilog-ams/annex_c_analog_subset | 1 | LRM B (1), LRM C.16 (1) | `verilog-ams/annex_c_analog_subset/connect_reserved.va` |
| verilog-ams/ch03_data_types | 1 | LRM 3.6 (1) | `verilog-ams/ch03_data_types/discrete_domain_with_natures.va` |
| verilog-ams/digital | 1 | LRM 10.6 (1) | `verilog-ams/digital/std_1364_analog_block_rejected.v` |

<!-- generated:end -->
