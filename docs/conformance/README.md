# Conformance: vamsc against the VAMS Conformance Suite

Where vamsc stands on the [VAMS Conformance Suite](https://github.com/OpenFAT/VAMS-Conformance-Suite),
the yardstick for Verilog (IEEE 1364-2005), Verilog-A and Verilog-AMS (LRM 2023), and what to build next.

**State (suite `c7be64c`): see [the score](#baseline-score), generated from `baseline.tsv`.** Legal fixtures
are executed: `vamsc --run` runs the testbench in a fixture's `//!` lines (an analog or mixed design on the reference
interpreter under vamssim's runner; a Verilog design on the digital simulator; README.md, "Outputs") and its transcript
is judged the way the suite's harness judges it. A `pass` therefore means what it means in the suite's own report.
`--via=exe|lib|osdi` judges the analog fixtures through compiled code instead (README.md, "Conformance suite").

| vamsc | Verilog-A | Verilog | Verilog-AMS | what changed |
|---|---:|---:|---:|---|
| `ff87768` (first baseline, 2026-12-17) | 0 / 2065 | 0 / 1274 | 0 / 739 | compile only: nothing could print, so nothing could pass |
| `e3a2377` + the run judge | 293 / 2065 | 0 / 1274 | 30 / 739 | system tasks, the reference interpreter and runner, `run.py` executes and judges |
| `9251d09` ("after analog round 7") | 1849 / 2065 | 1193 / 1274 | 667 / 739 | the digital simulator, hierarchy, mixed signal, VPI (`--vpi-apps`), protected envelopes, ...; the baselines in between are in `git log docs/conformance/baseline.tsv` |

| File | |
|---|---|
| `baseline.tsv` | one line per fixture: `path language clause expected got verdict code stage message feature blockers detail` |
| `reasons.tsv` | our own table for the reject fixtures without a usable legal twin: the rule, the diagnostic it must give, a legal twin ("The reason for a refusal") |
| `gaps.tsv` | every gap group of the gap list, the small ones included |
| `tools/conformance/run.py` | the runner |
| `tools/conformance/report.py` | `baseline.tsv` to the generated part of this file and `gaps.tsv` |
| `tools/conformance/selftest.py` | the judge checked against a scripted fake compiler |
| `tools/conformance/kernels.py` | the compiled kernels against the interpreter over the run fixtures the interpreter passes |
| `tools/conformance/known_via_{exe,lib,osdi}.txt` | fixtures known to differ through a compiled route, with the reason (`--compare-via --known`) |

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
`<vamsc>/../stdlib`), `--no-emit` (skip the code-generation step), `--no-run` (compile only), `--via=run|exe|lib|osdi`
(how an analog run fixture is executed), `--compare-via` and `--known FILE` (every fixture through `--run`, then again
through `--via`; the fixtures whose verdict differs), `--vpi-apps`, `--vpi-include`, `--vpi-log DIR` (build and run the
suite's VPI applications: untrusted code, opt-in, each in a scratch directory without a network). Python 3 standard library only. The suite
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
| `pass` | a run fixture compiles and its run meets every expectation the fixture states, at least one of which is evidence (an `ok=` line, a transcript, a named text, a named non-zero exit status); or a `reject-run` fixture compiles and its run ends with a diagnosed failure; or an accept-only fixture compiles; or a reject fixture is refused with a diagnostic (exit 1..125) **and** a legal twin it names with `//! neighbour` compiles, so the refusal is caused by what differs between the two, **and** the first diagnostic is not "not implemented" (`VA0208`, `VA0902`) or a missing file; or a reject fixture that no such twin settles passes the check of `reasons.tsv` (below; counted apart) |
| `accepted-unverified` | a run fixture compiles but nothing was judged: the runner ended with status 77 ("cannot express this testbench": a directive or a construct it lacks, named in `detail`), or the fixture gives nothing to judge but an exit status of 0. The suite counts the first as a skip; neither is a pass |
| `rejected-unverified` | a reject fixture is refused, but nothing ties the refusal to the rule: no twin is named, the twin is refused too, or vamsc says "not implemented", and `reasons.tsv` has no row for it or the row's check fails (`detail` says how). The suite's own harness would count this a pass; it is not one. Also: a reject fixture the compiler accepts and only the run refuses, unless its twin passes its own run |
| `fail` | legal input refused; illegal input accepted; a `reject-run` fixture refused at compile time; a run that does not meet the fixture's expectation (`detail` says which: `run: 2 of 5 assertion(s) reported ok=0`) |
| `crash` | a signal, `internal compiler error`, IR verification or code generation failure (`VA0901`, `VA0903`), in any of the three steps |
| `timeout` | no result within `--timeout` |
| `unsupported` | a VPI application (`.c`, and the design it names) or a SPICE deck (`.sp`): not an input vamsc takes. Counted against the score, as the suite counts a skip |

A `pass` on a reject fixture shows that vamsc refuses what differs from the legal twin; it does not show
that vamsc names the right rule. `tools/conformance/selftest.py` drives the runner with a fake compiler
through every row of this table.

**What a pass does and does not cover.** With the default `--via=run` the transcript comes from `vamsc --run`, not
from generated machine code. Where the back end cannot compile a module, `detail` says so (`emit: back end gap
(VA0902): ...`); the verdict is the reference run's either way. `--via=exe|lib|osdi` judges the compiled program, or
the program running its testbench through a library, instead; `--compare-via` lists the fixtures whose verdict differs.
A Verilog fixture is compiled with `--run --stop-after=elab` and run with `--run`; through `--via=exe` it runs as a
compiled program.

**Not checked, and why.**

* *Testbench directives the runner lacks.* `qsite` and `seed` (`notImplemented` in `src/sim/testbench.cpp`), and
  `limit` of a model that calls `$limit` (below). A fixture that uses one ends with status 77 and is
  `accepted-unverified`, never a pass.
* *The reason for a refusal the suite names a twin for.* `//! reject` notes are VerA's codes and message text; they
  cannot be matched against vamsc's. The legal twin stands in for them. Where there is no twin, see the next section.
* *`//@` lines.* `files`, `std`, `libmap`, `liblist`, `protect-keys` and `negative-timing` become vamsc options
  (`at_options` in `run.py`); any other `//@` line is noted in `detail` and the fixture runs without it.

### The reason for a refusal: `reasons.tsv`

A reject fixture that names no legal twin shows nothing when it is refused: any error will do. For those, `reasons.tsv`
holds one row each:

| Column | |
|---|---|
| `path` | the fixture |
| `clause`, `rule` | the rule its source breaks, in our words |
| `expect` | `CODE@LINE`: the first error vamsc must report, and where; further ones are errors it must report too |
| `twin` | the smallest edit that makes the source legal, a JSON list of `[line, old text, new text]` (the old text occurs once in the line; `null` is the whole line) |

`run.py` counts `pass` only when the first error is the expected one, every other listed error is reported, and vamsc
accepts the edited source (and it passes its run, where it has checks). The edit is applied in the scratch directory.
**Such a pass is ours, not the suite's**: it is marked `reason checked by our table` in `detail`, counted in a column of
its own below, and `--no-reasons` turns the table off. It says that one reading of the clause and vamsc agree; it
is weaker evidence than a twin the suite wrote, because the same project wrote the row and the compiler.

How the rows were written: rule, code, line and edit were written down from the fixture and the clause before vamsc's
output for them was looked at. 200 of the 316 rows agreed at once. For the others each message was read against the rule.
Where it gave another reason, or none a reader could use, the compiler was changed (`docs/notes/conf-reasons.md` lists
them). Where it named the rule itself and only the number of the code differed (`VA0809` where `VA0201` was guessed), the
row was given vamsc's code. In the end 216 rows stand as first written and **100 took a code (98) or a line (5) from
vamsc's output**, so for those the code is not independent evidence: the rule, the fact that the message was read against
it, and the twin are. The twins of 7 rows were corrected as well (they left a second error in the source, or named a file
that is not there). A new row is written the same way: the rule first.

Three rows need a remark. `verilog-a/ch08_scheduling/digital_assignment_unsupported.va` (a
variable driven by `assign`) is compiled as Verilog-A, where any `assign` is refused first (Annex C.7); the row says so.
`verilog/28_protected_envelopes/protected_{decrypt,runtime}_license_unlicensed_rejected.v` have the source without its
envelope as their twin, because no license can be granted here.

**No row, with the reason** (6 fixtures, all still `rejected-unverified`): nothing in the standards forbids the source,
so there is no rule to check, and the refusal is a limit of vamsc.

| fixture | |
|---|---|
| `reject_clog2_wide_unsigned_carrier.va`, `reject_clog2_wide_widening.va` | analog integers of more than 64 bits are not held (`VA0902`); IEEE 1364 17.11.1 requires 63 |
| `rng_fractional_count_rejected.va`, `rng_paramset_fractional_rejected.va`, `rng_count_range_rejected.va` | a degree of freedom or `k_stage` that is fractional or above 2^31-1: the reference algorithm (IEEE 1364 17.9.3) takes a 32-bit integer and the LRM does not say what a real one means |
| `rng_paramset_nonfinite_integer_rejected.va` | vamsc refuses the call for its fourth argument; the fixture is about a result that is not finite |

**Not run.**

* The external manifests: 2,771 rows (Verilog 2,311, Verilog-A 338, Verilog-AMS 14, SPICE 108). Their
  sources are git submodules that are empty in this checkout, and there is no network. run.py does not read
  manifests yet.
* Without `--vpi-apps`, the 114 VPI applications and the 6 designs that run as one are `unsupported`; with it they
  are built and run (the baseline was made with it). The 1,110 SPICE decks are `unsupported`: they are netlists for a
  simulator.

## VerA, the reference, on the same suite

VerA runs the suite through `conform` with one `run` stage per language (`vera --run`, or `--check` when only
compiling is judged), so its legal fixtures are executed and their `ok=` lines and transcripts judged.

| Source | Verilog | Verilog-A | Verilog-AMS |
|---|---|---|---|
| Suite `README.md`, measured 2026-12-15, VerA 0.23.0, `tests/` and manifests | 3585 / 3585 | 2402 / 2403 | 753 / 753 |
| VerA `CHANGELOG.md` at v0.23.0 (the same line on all 17 branches; an earlier suite revision) | 3611 / 3611 | 2452 / 2452 | 755 / 755 |
| **vamsc at `9251d09`, `tests/` only** | **1193 / 1274** | **1849 / 2065** | **667 / 739** |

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

One row per language as the suite's own report files a fixture (`tools/report.py`: by its directory under `tests/`, Annex E `tests/spice` with Verilog-AMS, a `.sp` deck under SPICE). `pass` is the only column that is a pass. *Of them by our table*: refusals the suite names no usable legal twin for, whose reason was checked by our own table (`reasons.tsv`: rule, code, line and a legal twin of ours); they are part of `pass`, and nothing in the suite confirms them.

| language | total | pass | of them by our table | accepted-unverified | rejected-unverified | fail | crash | timeout | unsupported |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Verilog-A | 2065 | 2043 | 185 | 0 | 6 | 16 | 0 | 0 | 0 |
| Verilog | 1274 | 1273 | 79 | 0 | 0 | 1 | 0 | 0 | 0 |
| Verilog-AMS | 739 | 729 | 52 | 7 | 0 | 3 | 0 | 0 | 0 |
| SPICE | 1110 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 1110 |

By the directory a fixture is filed under, with VPI applications (`.c`) and SPICE decks (`.sp`) apart:

| suite language | total | pass | of them by our table | accepted-unverified | rejected-unverified | fail | crash | timeout | unsupported |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| netlist | 1110 | 0 | 0 | 0 | 0 | 0 | 0 | 0 | 1110 |
| spice | 91 | 84 | 5 | 7 | 0 | 0 | 0 | 0 | 0 |
| verilog | 1232 | 1231 | 79 | 0 | 0 | 1 | 0 | 0 | 0 |
| verilog-a | 2065 | 2043 | 185 | 0 | 6 | 16 | 0 | 0 | 0 |
| verilog-ams | 570 | 568 | 47 | 0 | 0 | 2 | 0 | 0 | 0 |
| vpi | 120 | 119 | 0 | 0 | 0 | 1 | 0 | 0 | 0 |

What the 3958 fixtures vamsc can be given expect, and what vamsc did:

| expected | fixtures | accepted | refused | crashed | timed out |
|---|---:|---:|---:|---:|---:|
| accept | 0 | 0 | 0 | 0 | 0 |
| run | 2580 | 2579 | 1 | 0 | 0 |
| reject | 1365 | 20 | 1345 | 0 | 0 |
| reject-run | 13 | 13 | 0 | 0 | 0 |

### By chapter

| chapter directory | total | pass | of them by our table | accepted-unverified | rejected-unverified | fail | crash | timeout | unsupported |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| spice/(top) | 91 | 84 | 5 | 7 | 0 | 0 | 0 | 0 | 0 |
| verilog-a/annex_a_syntax | 93 | 93 | 12 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-a/annex_b_keywords | 30 | 30 | 16 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-a/annex_c_analog_subset | 19 | 19 | 2 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-a/annex_d_standard_definitions | 31 | 30 | 5 | 0 | 0 | 1 | 0 | 0 | 0 |
| verilog-a/annex_g_change_history | 26 | 26 | 4 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-a/annex_h_glossary | 9 | 9 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-a/ch01_intro | 30 | 30 | 2 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-a/ch02_lexical | 95 | 95 | 10 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-a/ch03_data_types | 234 | 233 | 19 | 0 | 0 | 1 | 0 | 0 | 0 |
| verilog-a/ch04_expressions | 386 | 386 | 32 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-a/ch05_analog_behavior | 263 | 258 | 5 | 0 | 0 | 5 | 0 | 0 | 0 |
| verilog-a/ch06_hierarchy | 288 | 288 | 24 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-a/ch08_scheduling | 18 | 18 | 1 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-a/ch09_system_tasks | 364 | 351 | 23 | 0 | 6 | 7 | 0 | 0 | 0 |
| verilog-a/ch10_directives | 112 | 111 | 30 | 0 | 0 | 1 | 0 | 0 | 0 |
| verilog-a/combined | 22 | 22 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-a/exhaustive | 45 | 44 | 0 | 0 | 0 | 1 | 0 | 0 | 0 |
| verilog-ams/annex_a_syntax | 73 | 73 | 4 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-ams/annex_b_keywords | 6 | 6 | 5 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-ams/annex_c_analog_subset | 22 | 22 | 5 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-ams/annex_f_resolution | 24 | 24 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-ams/annex_g_change_history | 1 | 1 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-ams/ch01_intro | 2 | 2 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-ams/ch02_lexical | 10 | 10 | 3 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-ams/ch03_data_types | 15 | 15 | 1 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-ams/ch04_expressions | 7 | 7 | 2 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-ams/ch05_analog_behavior | 29 | 29 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-ams/ch06_hierarchy | 14 | 14 | 2 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-ams/ch07_mixed_signal | 213 | 211 | 15 | 0 | 0 | 2 | 0 | 0 | 0 |
| verilog-ams/ch08_scheduling | 23 | 23 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-ams/ch09_system_tasks | 48 | 48 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-ams/ch10_directives | 19 | 19 | 2 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-ams/ch11_vpi | 58 | 57 | 2 | 0 | 0 | 1 | 0 | 0 | 0 |
| verilog-ams/ch12_vpi_routines | 60 | 60 | 1 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog-ams/digital | 24 | 24 | 5 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/03_lexical_conventions | 60 | 60 | 3 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/04_data_types | 73 | 73 | 9 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/05_expressions | 74 | 73 | 3 | 0 | 0 | 1 | 0 | 0 | 0 |
| verilog/06_assignments | 41 | 41 | 3 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/07_gate_switch_level | 69 | 69 | 4 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/08_udp | 47 | 47 | 4 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/09_behavioral_modeling | 102 | 102 | 4 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/10_tasks_functions | 68 | 68 | 4 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/11_scheduling | 15 | 15 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/12_hierarchy | 123 | 123 | 20 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/13_configuration | 46 | 46 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/14_specify_blocks | 41 | 41 | 2 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/15_timing_checks | 39 | 39 | 1 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/16_sdf | 7 | 7 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/17_system_tasks | 181 | 181 | 9 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/18_vcd | 34 | 34 | 3 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/19_compiler_directives | 56 | 56 | 3 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/28_protected_envelopes | 20 | 20 | 5 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/A_formal_syntax | 133 | 133 | 2 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/B_keywords | 3 | 3 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |
| verilog/pli | 42 | 42 | 0 | 0 | 0 | 0 | 0 | 0 | 0 |

## Bugs to fix first: crashes, hangs and internal errors

None: vamsc neither crashed, hung nor reported an internal error on any fixture.

## The gap list

Legal fixtures vamsc refused, grouped by the feature its **first** diagnostic stands for, most fixtures first. `legal` counts the legal fixtures; `+reject` counts the `//! reject` fixtures refused at the same gap (they are `rejected-unverified`: refused, but for the gap, not for the rule they test). A fixture is counted once, under its first diagnostic, so a group's count is the number of fixtures that get *past this point* when the feature lands, not the number that then pass: most need more than one feature. Groups under 3 fixtures are in `gaps.tsv` only.

### All three languages: the largest groups

| # | legal | +reject | missing feature | Verilog-A | Verilog | Verilog-AMS |
|---:|---:|---:|---|---:|---:|---:|
| 1 | 1 | 0 | VA0301 redefinition of discipline `electrical` | 1 + 0 | - | - |

Per-language cells are `legal + reject`. The tables below give clauses, examples and messages.

### Verilog-A

1 legal fixtures refused, in 1 groups; 0 reject fixtures refused at one of the same gaps, 6 refused with a diagnostic no legal fixture hits (possibly the right refusal; unverifiable until the legal twin compiles).

| # | legal | +reject | missing feature | clauses cited (fixtures) | two examples | vamsc says |
|---:|---:|---:|---|---|---|---|

1 more group(s) with fewer than 3 fixtures each (1 legal fixtures in all): see `gaps.tsv`.


**Illegal input accepted (15 fixtures): checks vamsc does not make.** Each is a rule of its own; by chapter, with the clauses cited:

| chapter | fixtures | clauses cited (fixtures) | two examples |
|---|---:|---|---|
| verilog-a/ch09_system_tasks | 7 | LRM 9.4 (2), LRM 9.14 (2), LRM 9.5 (1) | `verilog-a/ch09_system_tasks/display_argument_runs.va`<br>`verilog-a/ch09_system_tasks/numeric_string_negation_width_rejected.va` |
| verilog-a/ch05_analog_behavior | 5 | - | `verilog-a/ch05_analog_behavior/timer_changed_effectful_file_function_input_rejected.va`<br>`verilog-a/ch05_analog_behavior/timer_changed_effectful_known_input_rejected.va` |
| verilog-a/ch03_data_types | 1 | LRM 4.2 (1), LRM 3.4 (1) | `verilog-a/ch03_data_types/integer_conversion_saturates.va` |
| verilog-a/ch10_directives | 1 | LRM 10.5 (1) | `verilog-a/ch10_directives/the_tool_specific_predefined_macro.va` |
| verilog-a/exhaustive | 1 | - | `verilog-a/exhaustive/bit_conversions.va` |

### Verilog

0 legal fixtures refused, in 0 groups; 0 reject fixtures refused at one of the same gaps, 0 refused with a diagnostic no legal fixture hits (possibly the right refusal; unverifiable until the legal twin compiles).

| # | legal | +reject | missing feature | clauses cited (fixtures) | two examples | vamsc says |
|---:|---:|---:|---|---|---|---|

**Illegal input accepted (1 fixtures): checks vamsc does not make.** Each is a rule of its own; by chapter, with the clauses cited:

| chapter | fixtures | clauses cited (fixtures) | two examples |
|---|---:|---|---|
| verilog/05_expressions | 1 | 1364 5.2 (1) | `verilog/05_expressions/native_wide_index_bound_limit.v` |

### Verilog-AMS

0 legal fixtures refused, in 0 groups; 0 reject fixtures refused at one of the same gaps, 0 refused with a diagnostic no legal fixture hits (possibly the right refusal; unverifiable until the legal twin compiles).

| # | legal | +reject | missing feature | clauses cited (fixtures) | two examples | vamsc says |
|---:|---:|---:|---|---|---|---|

**Illegal input accepted (2 fixtures): checks vamsc does not make.** Each is a rule of its own; by chapter, with the clauses cited:

| chapter | fixtures | clauses cited (fixtures) | two examples |
|---|---:|---|---|
| verilog-ams/ch07_mixed_signal | 2 | LRM 7.8 (1) | `verilog-ams/ch07_mixed_signal/prim_connect_vector_terminal_rejected.va`<br>`verilog-ams/ch07_mixed_signal/probe_in_continuous_assign_refused.va` |

<!-- generated:end -->

## Fixtures that pin a VerA implementation limit (not mirrored)

The 19 `fail`s in this table and the next were judged again on 2026-12-22 against the sentences of `spec/vams.tsv`; every
earlier decision held. (`spec/ieee1364.tsv` has headings only, so for IEEE 1364 the judgement rests on the clause as
known, not on its text.)

These fixtures expect a rejection that their own header calls a limit of VerA (the
reference compiler), not a rule of the language. vamsc accepts the source and gives it
its LRM meaning, so the suite counts them as failures; that is intended.

| fixture | why it is not mirrored |
|---|---|
| `verilog-ams/ch07_mixed_signal/prim_connect_vector_terminal_rejected.va` | its header names the refusal a limit of VerA: a primitive's terminal on an element of a vector net is legal, and vamsc compiles it |
| `verilog-a/ch05_analog_behavior/timer_changed_effectful_input_rejected.va` | LRM 5.10.3.3 allows a `timer` whose argument calls a function with an effect and reads a variable the event's statement changes: the call runs once per evaluation, and the period is computed again from the new value at the next one |
| `verilog-a/ch05_analog_behavior/timer_changed_effectful_known_input_rejected.va` | the same, with the input assigned a literal before the event |
| `verilog-a/ch05_analog_behavior/timer_changed_effectful_file_function_input_rejected.va` | the same, with a function that writes a file |
| `verilog-a/ch05_analog_behavior/timer_changed_effectful_nested_function_input_rejected.va` | the same, with the effect (an output argument) in a nested function |
| `verilog-a/ch05_analog_behavior/timer_changed_effectful_random_function_input_rejected.va` | the same, with a function that draws `$random` |
| `verilog-a/ch09_system_tasks/reject_clog2_wide_arithmetic.va` | `$clog2` of a 40-bit sum: vamsc computes integers wider than 32 bits (Type::Long), and gives 31 |
| `verilog-a/ch09_system_tasks/reject_clog2_wide_arithmetic_default.va` | the same in a localparam: the 33-bit sum wraps to 0, and `$clog2` gives 0 |
| `verilog-a/ch09_system_tasks/numeric_string_arithmetic_width_rejected.va` | `%s` of a 64-bit sum: the width of the expression is known (IEEE 1364 5.4.1), so its eight bytes are displayed |
| `verilog-a/ch09_system_tasks/numeric_string_mixed_width_rejected.va` | `%s` of a choice between an 8-bit and a 64-bit value: 64 bits (5.4.1) |
| `verilog-a/ch09_system_tasks/numeric_string_negation_width_rejected.va` | `%s` of a negated 64-bit value: computed at 64 bits |
| `verilog-a/ch09_system_tasks/numeric_string_width_rejected.va` | `%s` of a 64-bit parameter: the parameter keeps the width of its value |
| `verilog-a/ch06_hierarchy/paramset_outer_defparam_shape.va` | the paramset is selected by its string range (`from '{"low"}`); the host's refusal to change the selection at run time is VerA's (this one is a legal fixture and passes) |
| `verilog/05_expressions/native_wide_index_bound_limit.v` | a part-select bound of 2^64 is outside the declared range: the select reads x (IEEE 1364 5.2.1), not an error |
| `verilog/pli/event_array.c` | VerA refuses automatic VPI event references (26.6.20 activation frames); not run here without `--vpi-apps`, and not changed by this audit |
| `verilog-a/ch09_system_tasks/rng_count_range_rejected.va` | kept as a rejection: the count of `$rdist_t` is an integer of the IEEE 1364 17.9.3 algorithm (32 bits), and 2^31 has no value there, so vamsc refuses it as out of range (VA0622) instead of drawing with another count |
| `verilog-ams/ch11_vpi/vlog_info.c` | it checks that `vpi_get_vlog_info` names the product "VerA" (LRM 12.17: `product` is the tool's own name); vamsc says `vamsc`, and the application stops at its first failed check |
| `verilog-ams/ch07_mixed_signal/probe_in_continuous_assign_refused.va` | its header calls the refusal an engine limit of VerA, "not a rule of the LRM": vamsc evaluates `assign hi = V(a) > 0.5` again at every solution that moves `V(a)` (LRM 7.3.6.3, IEEE 1364 6.1) |
| `verilog-a/ch09_system_tasks/reject_clog2_wide_unsigned_carrier.va`, `reject_clog2_wide_widening.va` | vamsc's own limit too: an unsigned value wider than 64 bits whose bit 63 is set is not held yet (VA0902) |

## Fixtures that contradict the LRM or another fixture (not mirrored)

| fixture | why vamsc keeps its behaviour |
|---|---|
| `verilog-a/annex_d_standard_definitions/user_declared_electrical.va` | the source includes `check.vh`, which includes `disciplines.vams` (its `DISCIPLINES_VAMS` guard is not defined first), and then declares `discipline electrical` again. `` `include `` inserts the file's text (IEEE 1364 19.5, LRM 10.1), and discipline names share one scope and are unique (LRM 3.13.1): the second declaration is VA0301. The fixture assumes a per-file duplicate rule |
| `verilog-a/ch10_directives/the_tool_specific_predefined_macro.va` | it tests VerA's tool macro `__VERA__`. LRM 10.5 asks each simulator for a predefined macro of its own; vamsc's is `__VAMSC__` (docs/notes/analog3.md), and it does not define another tool's |
| `verilog-a/ch09_system_tasks/display_argument_runs.va` | `$sformat` takes only its second argument as a format (LRM 9.5.3); the fixture formats later string arguments as formats too |
| `verilog-a/ch03_data_types/integer_conversion_saturates.va` (rows 2-3), `verilog-a/exhaustive/bit_conversions.va` ("round trip of a negative") | they need integer variables wider than 32 bits; an `integer` is 32 bits and wraps (LRM 3.2, `integer_overflow_wrap.va`) |

### Contributions to nets without a declared discipline (LRM 5.6.1)

LRM 5.6.1: "There shall be no contributions to an implicit net; contributions shall be done only on analog nets declared
with a continuous discipline." These 35 fixtures contribute (most often `I(x) <+ ...` or `V(x) <+ ...` in the top module)
to an undeclared net, or to a port or `wire` declared without a discipline, and rely on discipline resolution to give it
one. vamsc refuses the contribution: VA0639. With `-Wcontribution-net` it is a warning, and then all of them give their
verdict of before (`compatible_hierarchical_override.va` is still counted as failed: the text the warning quotes holds a
second `ok=`). The rejection fixtures among them are refused for this reason first, not for the one they test.

* `verilog-a/ch03_data_types/compatible_hierarchical_override.va`
* `verilog-a/ch03_data_types/incompatible_hierarchical_override_rejected.va`
* `verilog-a/ch06_hierarchy/undeclared_interconnect_port_binding.va`
* `verilog-ams/annex_c_analog_subset/default_discipline_accepted.va`
* `verilog-ams/annex_f_resolution/conflicting_ooc_declarations.va`
* `verilog-ams/annex_f_resolution/exclude_resolution.va`
* `verilog-ams/annex_f_resolution/hierarchy_resolution.va`
* `verilog-ams/annex_f_resolution/out_of_context_declaration.va`
* `verilog-ams/annex_f_resolution/out_of_context_declaration_detail.va`
* `verilog-ams/annex_f_resolution/resolveto_resolution.va`
* `verilog-ams/annex_f_resolution/unknown_discipline_mixed_port.va`
* `verilog-ams/ch07_mixed_signal/basic_resolution_continuous_beats_discrete.va`
* `verilog-ams/ch07_mixed_signal/compatible_disciplines_without_resolveto_rejected.va`
* `verilog-ams/ch07_mixed_signal/conflicting_discipline_declaration_rejected.va`
* `verilog-ams/ch07_mixed_signal/connect_insertion_generate_block_port.va`
* `verilog-ams/ch07_mixed_signal/connect_insertion_resolved_above.va`
* `verilog-ams/ch07_mixed_signal/connect_insertion_upper_from_deep_paramset.va`
* `verilog-ams/ch07_mixed_signal/connect_insertion_upper_from_generate_block.va`
* `verilog-ams/ch07_mixed_signal/connect_insertion_upper_from_instance_array.va`
* `verilog-ams/ch07_mixed_signal/connect_insertion_upper_from_ooc_below.va`
* `verilog-ams/ch07_mixed_signal/connect_rule_exact_then_subset_resolution.va`
* `verilog-ams/ch07_mixed_signal/continuous_net_resolution_modes_agree.va`
* `verilog-ams/ch07_mixed_signal/discipline_resolution_detail_one_level.va`
* `verilog-ams/ch07_mixed_signal/figure_7_2_resolveto_two_levels.va`
* `verilog-ams/ch07_mixed_signal/local_discipline_accessors_across_hierarchy.va`
* `verilog-ams/ch07_mixed_signal/reject_mixed_port_no_connect_statement.va`
* `verilog-ams/ch07_mixed_signal/resolveto_two_exact_rules_warn.va`
* `verilog-ams/ch07_mixed_signal/resolveto_two_subset_rules_warn.va`
* `verilog-ams/ch10_directives/default_discipline_crosses_a_file_boundary.va`
* `verilog-ams/ch10_directives/default_discipline_reset_leaves_no_default.va`
* `verilog-ams/ch10_directives/default_discipline_reset_spares_earlier_nets.va`
* `verilog-ams/ch10_directives/default_discipline_two_qualifiers.va`
* `verilog-ams/ch10_directives/default_discipline_undeclared_net.va`
* `verilog-ams/ch10_directives/escaped_names_in_directives.va`
* `verilog-ams/ch10_directives/resetall_clears_default_discipline.va`

## Testbench directives that assert VerA's device contract (not implemented)

Seven `spice/limit_*.va` fixtures (`//! seed`, and `//! limit` on a model that calls `$limit`) assert the numbers of
two hooks of VerA's compiled device (`limit(x, old)`, `seed()`): VerA's limiting algorithms under names of its own
(`"pnjlimds"`, `"fetlimds"`), one limited junction per channel, and a branch seed turned into node values along a
spanning tree from the lowest seeded port. LRM 9.17.3 leaves all of it to the simulator ("the simulator is responsible
for determining if limiting should be applied and what the return value is"), and names `"pnjlim"` and `"fetlim"` only.
vamsc's runners apply no limiting (every `$limit` returns its access function, which 9.17.3 allows), so they have
nothing to compare with those numbers: status 77, `accepted-unverified`. To verify them the runner would have to
contain a copy of VerA's design that no run uses. What of these fixtures is a rule of the language is checked: a
`$limit` seed that reads the solution is VA0622.

`//! limit` on a model **without** a `$limit` call is implemented (`limitChecks`, `src/sim/runner.cpp`): it asks what
the runner's own Newton iteration does, whether the model lets the previous iterate be the solution
(`$discontinuity(-1)`, LRM 9.17.1) and which iterate comes next. That is what
`verilog-a/ch09_system_tasks/discontinuity_reject_is_limit_verdict.va` tests, and it passes.

## Legal fixtures still open in vamsc

None: every legal fixture that fails is in one of the two "not mirrored" lists above.
Two reject fixtures stay `rejected-unverified` because the refusal is a limit of vamsc and no rule of the LRM
(`reject_clog2_wide_unsigned_carrier.va`, `reject_clog2_wide_widening.va`, above): the source is legal, so VA0902 is the
right name for the refusal until values of more than 64 bits are held.
