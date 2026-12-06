# Testing

How VerA is tested, what each layer's oracle is, and what a release has to
show. `tests/README.md` has the commands, the layout and the evidence
accounting; this file is the map.

**Input**: Verilog-AMS (Accellera VAMS-2023) and IEEE 1364-2005 source.
**Output**: Zig device code (and `.so`, OSDI, testbench executables,
behavioural Verilog, RTLIL), and the diagnostics on refused input.
**Correct**: the output behaves as the standard says, the numbers agree
with an independent reference within its own accuracy, and every refusal
names the clause behind it.

## Domains and their oracles

| Domain (owner) | Bug class | Oracle | Step, tier |
|---|---|---|---|
| Front end (`lib/std/vams`) | crash or hang on any input | no signal; a diagnostic from the declared set | `tests/fuzz.zig` (`fuzz`, nightly; replayed seeded in `test`) |
| | wrong accept or refusal | the LRM clause each fixture cites | `//! lrm` fixtures: `suite -- ams`, `suite -- devices` (code text matched), `conformance` (merge) |
| | a crash past the 65535-file table (every location's file id is 16 bits; each `` `include `` registers its file again) | the coded refusal: 65535 `` `include `` lines (one file past the table) are E0154, and one fewer is not | `tests/generators.zig` `files` (`test-generators`, in `test`) |
| Every pass | a stack overflow on wide input: a walk one call per statement, arm or term, which no parse nesting measures | the 1 MiB stack itself: N = 5000 statement chains, `case` arms, sum terms and else-if chains, and N-deep nesting, as a `.va` through `--lint`, `--emit-zig`, the `--emit-so` tree and `--emit-verilog` and as a `.v` through `--elab`, `--run` and `--emit-rtlil`, one child per row; an emitter's text must hold the last element | `tests/generators.zig` `wide` (`test-generators`, in `test`; known rows in its `known`) |
| Elaboration, lowering (`src/Sema`) | wrong value, no crash | hand-derived `CHECK` values; `.expected.txt`/`.vcd`; a check moved 0.1 % must fail | `suite`, `conformance`; `suite -- --perturb` (nightly) |
| Name resolution (`src/Sema/digital`, `lib/std/sim`, `lib/vpi`) | an escaped identifier (IEEE 1364-2005 §3.7.1: `\a[1] ` is one name) split, merged or asserted on | renaming: seeded escaped names must behave as plain names, a three-level `defparam` and hierarchical reads under `--run` printing the hand-derived `8 2 7`, and `--emit-rtlil`'s text renamed equal to the plain design's; through VPI, each object's `vpiFullName` given back to `vpi_handle_by_name` names that object | `tests/generators.zig` `escaped` (`test-generators`), `tests/vpi_escaped/` (`test-vpi-escaped`); both in `test` |
| Air passes (`src/Air`) | a wrong proof, fold or liveness | `Air.interp` over generated programs; the f128 reference | `test-air-passes` (`tools/gate.sh`; `-Dfull-oracles` nightly), `test-air-ref` |
| | a float verdict without cause | a witness input per `.strict` unit (or a named `tests/float.xfail` line), 1,000 falsification points per proved unit | `test-float` (a sample in `test`, every fixture nightly) |
| | invalid Air from Sema | `Air.Verify` | every safety-checked compile |
| Device backend (`src/codegen/zig`) | wrong derivative | central difference of the residual | `suite -- --certify` (nightly); `test-devices` |
| | a device honouring state it must not; a lane mask too small | a host write to a non-card row changes nothing; N cells = N × one cell; the #134 perturbation | `test-devices` (`tools/gate.sh`), `tests/host/field_use_check.zig` |
| | versioned unit differs from strict | bit-equal outside its box, within `tests/devices/ulps.zig` inside | `test-devices` |
| | emitted code wrong for a host | the host that drives it, hand values | `tests/host/*_host.zig` (in `test`; `test-vdev` runs `vdev_host.zig` over the `.v` devices of `lib/std/sim/Device.zig`) |
| | wrong numbers in a real simulator | ngspice on the OSDI decks | `tools/external_analog.py` (`external.yaml`) |
| | lost speed, right numbers: a vectorised loop gone scalar, a branchless ladder branching again | the x86_64_v3 ReleaseFast assembly against each probe's `expect:` line; the judge's selftest must FAIL wrong assembly; versioned never slower than strict | `tests/codegen_probe.zig`, `tools/asm_probe.py` (`test-probe`, in `test`); `bench-fast`, `bench-versions` (release) |
| Runner templates (`src/codegen/exe.zig`) | a runner that does not compile | the compiler: one emitted runner per variant (fixed, mixed, mixed with D2A events, the VPI library), built with `-fno-emit-bin` on a private cache | `tests/runners.zig` (`test-runners`, in `test`) |
| OSDI (`lib/std/osdi`) | a wrong Jacobian entry or limited RHS, no crash | the residual's central difference; a diode's closed form at the clamp and OSDI's second RHS path | `lib/std/osdi/eval.zig` (`test-osdi`, in `test`); ngspice through `tools/external_analog.py` |
| Device contract (`lib/std/contract`) | a reference family's derivative lane wrong | a central difference of the family's own value | `lib/std/contract/family.zig` (`test-contract`) |
| | wrong `%e` text, wrong special-function value | the C11 7.21.6.1 and C99 F.10.2.1 rows | `lib/std/contract/c_format.zig` (`test-contract`); Gompute's math: `test-kernels-ref`, `tests/unit/ulp_tests.zig` |
| `.v` runtime (`lib/std/sim`, `src/codegen/digital`) | wrong transcript | `.expected.txt`/`.vcd`; iverilog on ivtest; native step = interpreter; device = `--run` | `suite -- devices`, `suite -- devices --native`, `conformance`, `test-exe-native`, `exe-run`, `test-vdev-run` (nightly) |
| `--emit-verilog`, `--emit-rtlil` | text wrong for a tool | verilator, iverilog; Yosys equivalence to the recorded `.il` | `test-external`, `rtlil-equiv` (`external.yaml`) |
| Kernels (`lib/std/kernels`) | wrong math, RNG, format | f128; lane = scalar; IEEE 1364 §17.9.3's C listing; glibc `snprintf`; no optional contraction on four targets | `test-kernels-ref`, `kernels-targets`, `test-rng`, `test-printf` (both in `test`), `test-format` |
| VPI (`lib/vpi`, `src/vpi_host.zig`) | ABI or behaviour drift | the C applications' expected stdout and exit | `conformance`, `test-vpi-*` (in `test`; `suite -- vpi` compiles only); Table 12-4 text: `test-vpi-value` |
| | an unchecked C-application argument: a crash, or a quiet wrong answer, on a NULL, forged or wrong-type handle, a bad format, type, property, flag or reason, an out-of-range index | IEEE 1364-2005 §27.4 `vpi_chk_error` reports an error and the routine returns its documented failure value; each row in its own child; known rows are `known[]` in the app, an XPASS fails | `tests/vpi_negative/negative.c` (`test-vpi-negative`, in `test`) |
| | the call side: a derivtf's NULL partials, a device library calling back with no ctx, a library call name that is not a `$` name | the same: BADPARTIALS and no partials, NOCTX and 0, no call bound and the call refused | `tests/unit/vpi_negative_tests.zig` (`test-vpi_negative`, in `test`) |
| | the analog library sizing a device's arrays differently from `--emit-exe`'s | the hand count: `tbl`'s 4096 reals are 32768 bytes | `tests/vpi_mem/` (`test-vpi-mem`, in `test`) |
| Link (`src/link`) | nondeterminism, a stale library | 1 job = N jobs, bytes equal; an edit under a module root misses the cache, a changed device misses, a gone library rebuilds | `test-link-jobs`, `tests/unit/link_tests.zig` (`test-link`); `conformance.py determinism` (nightly) |
| | target-dependent output | native `vera` against `vera.wasm`, byte-identical | `cross.yaml`'s `wasm` job |
| Driver (`src/main.zig`) | a signal or silent failure on a bad command line | the exit contract in `src/main.zig`: exit 0, 1 or 2, a nonzero exit with its reason on stderr, never a signal; every flag `vera --help` documents × degenerate values | `tests/argv.zig` (`test-argv`, in `test`) |
| VerA's own refusals (`tests/refused/`) | an `--emit-*`/`--run` mode that accepts what it cannot lower, refuses with another code, or dies uncoded | the clause each file cites; the first code reported, by name | `tools/refused.py` and its `selftest` (both in `test`) |
| Diagnostic catalogue (`lib/std/vams/Diag/codes.zon`) | a dead code, an unfixtured rule, a refused clause unlisted | the AMS and IEEE 1364 LRMs' normative sentences, hash-keyed (`tools/diag_gaps.py ledger`), cross-referenced against every raise site and fixture; named gaps in `tools/diag_gaps.xfail` | `tools/diag_gaps.py check` and `selftest` (both in `test`); `diag-coverage` writes `zig-out/diag_coverage.tsv` |
| Every module | an allocation failure swallowed or leaked | `checkAllAllocationFailures` | `tests/unit/oom_tests.zig` (`test-unit`) |
| Downstream (ESPice) | a VerA change breaks a consumer | ESPice's decks and their oracle records | `test-downstream` (in `test`); `spice.yaml` runs `test-spice -Despice=PATH` on a pinned ESPice release (disabled until one exists) |
| Docs | a transcript that no longer runs | the command's own output | `tools/doctest.py` (`doctest`; `pages.yaml`) |
| Any refactor | unintended change | every fixture's five runs and every device's digest, recorded before | `golden`, `golden-devices` (by hand; `VERA_GOLDEN=DIR tools/gate.sh`) |
| Speed and size | a regression against the old compiler | `tests/baseline/*.tsv` | `measure -Dmeasure-gate`, `test-devices -Dcodegen-gate`, `tools/bench/dv0.py gate`, `tools/bench_exe.sh` (release) |
| Layout | a file in no place, an import against the direction, a second walker, a stale name | `tools/layout.py`'s table and rules, its planted faults (`selftest`) | `check` |
| The harness itself | a verdict lost from the log | the FAIL and XFAIL name lists after the summary, compared by name against `tests/suite.xfail` (an unlisted FAIL and a listed pass both fail the run); a source scan that no stdout/stderr writer is positional | `tests/suite.zig` (`test-suite`), `suite -- ams` |
| | a test that skips: green while proving nothing | zrunner fails `error.SkipZigTest` with how to fix it; `host.py` fails an assertion with no adapter or an `unavailable` answer, and its profiles run only in `test-host-profiles -Dhost-adapter=EXE`, which fails without one | `tools/zrunner.zig` (every Zig test artifact), `tests/host.py` (`selftest`, in `test`) |
| | a judge that passes everything | wrong-on-purpose fixtures must FAIL | `tests/canary/`, `host.py selftest`, `conformance.py selftest`, `tools/gate.sh selftest`, `tools/build-slot.sh selftest` (all in `test`) |

Assertions in production code multiply every layer: tests run in Debug
with safety checks on, so a broken invariant is a crash the fuzzer sees.

## Tiers

| Tier | Budget | Command | Measured |
|---|---|---|---|
| Pre-commit | under 10 s | `nix develop -c zig build check`: every root type-checked, `zig fmt --check`, `tools/layout.py` | 7 s cold, under 1 s with `--watch -fincremental` |
| Edit loop | under 60 s | `tools/quick.sh [<worktree>] [<base>]`: `check`, the `test-<module>` of every module root that reaches a changed file by relative `@import`/`@embedFile`, and, when only fixture sources changed, `suite -- ams` or `suite -- devices` on those fixtures and their includers; a source change leaves the fixtures to the gate (`quick.sh plan` prints the build) | after a one-line edit, median of 3 in the build slot (2026-12-04): `src/Sema.zig` (`check test-sema`) 19 s; `test` alone after the same edit 44 s |
| Merge (required) | under 15 min | `test.yaml` (`zig build test` on Linux, macOS, Windows), `cross.yaml` (`build-all` on five targets, wasm), `conformance.yaml` (`suite -- ams`, `devices`, `vpi`, `--native`), `external.yaml`, `nix.yaml` | `test` 73 s locally, 9-12 min in CI; `conformance` 13-21 min; `nix` 14-18 min |
| Merge, local | the merge tier | `tools/gate.sh <worktree>`: `test`, then `conformance`, `test-devices`, `test-float`, `test-exe-native`, `test-air-passes`, `test-format`, `test-vpi-value`, each its own `tools/build-slot.sh` call, two at a time; `VERA_GOLDEN=DIR` adds `golden` and `golden-devices` | |
| Nightly | hours | `nightly.yaml`: perturb, certify, fuzz, determinism, sweep, `test-vdev-run`, `test-air-passes -Dfull-oracles`, `test-float -Dfull-oracles` | 19-31 min |
| Release | unbounded | `publish.yaml`: the merge gate again, `conformance.py --check <tag>`, every target, `sources.json` through `nix flake check` | |

`conformance` and `nix` are over the merge budget; they are the first to
split when the queue backs up.

Baselines are by name, never by count: `zig build conformance` fails on any
FAIL not listed in `tools/vera.xfail` and on any listed test that passes.

## What a release shows

- The fixture suites pass, with only named expected failures (`//! xfail`,
  `tools/vera.xfail`, `tests/suite.xfail`), none of them stale.
- The CHANGELOG's measures equal the tree's (`conformance.py --check`).
- Determinism holds on every fixture; native and wasm emit the same bytes.
- Zero open crash bugs.
- The OSDI decks that need the sky130 PDK, which no pinned shell has, pass
  when run by hand: `nix develop .#external -c python3
  tools/external_analog.py --pdk-root DIR` (DIR holds `sky130A`, open_pdks
  8afc834; `tests/osdi/pdk/`, #136's `timer136.sp`). Without the flag the
  summary says `pdk decks: not requested`.

## Not yet tested

- GPU devices: NVPTX and AMDGCN objects are compiled and their kernel
  symbol checked, never run on a card. "Compiles for CUDA/HIP; untested."
- Metamorphic relations (node renumbering, impedance scaling) over the
  analog corpus.
- Mutation testing, and adversarial input sizes (deep nesting, huge counts).
- Fuzzing is bounded at 200K runs nightly; no CPU-hour floor and no
  checked-in corpus.
- `vera.wasm` in a browser: only under wasmtime, on one fixture.
- House style: `tools/check_style.py` (the code-style checklist's mechanical
  rows) runs by hand, not in `check`; the tree does not pass it yet.
