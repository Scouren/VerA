# Agents

VerA is a compiler whose consumers pin it (ESPice by commit and hash) or
follow `main` (`nix run github:OpenFAT/VerA`). Two rules decide everything
below: **every test names its oracle**, and **main is green by machine**.
`TESTING.md` is the oracle map and the tiers; `CONTRIBUTING.md` is the
branch, pin and release policy.

## Skills to load first

Load each with the Skill tool (other agents: read
`~/.claude/skills/<name>/SKILL.md` and the companion files it names). Source:
https://github.com/OmarSiwy/NixOSConfig/tree/main/skills

The tables are the lead's. An implementer agent loads `zig` and the one
domain skill its task names, nothing more (user, 2026-11-25;
`research/reconcile.md` §4).

| Skill | Use it for here |
|---|---|
| `data-oriented-design` | AST, `elab/` and `ir/` tables: the six questions, SoA, narrowest widths, handles |
| `codebase-clean-code` | `Compilation.zig` as the spine, owners by directory, `module_specs` dependency direction (see Layout) |
| `api-design` | Every `pub` function, `lib/contract.zig` (the device ABI), OSDI and VPI: usage code first, caller owns memory and flow |
| `code-style` | File order, `check_style.py`. No cap on file length: the skill's 500-line rule does not apply here (user) |
| `simd-loops` | `lib/kernels`: the plain-loop forms, or `@Vector` with a scalar oracle |
| `doc-comments` | Every `pub` item |
| `ponytail` (ultra) | How little code; never what shape the data takes |
| `assertions` | Contracts, capacities, bounded loops; recursion bounded on input-controlled depth |
| `test-plan`, `tdd` | `TESTING.md`: the oracle map, the tiers, a feature's definition of done |

Language:

| Skill | Use it for here |
|---|---|
| `zig` | Zig 0.18 idioms and the zero-cost probe |

Project-specific:

| Skill | Use it for here |
|---|---|
| `compiler-construction` | The whole pipeline: lexer, parser, `elab/`, `ir/`, lowering, interning, coded diagnostics, goldens |
| `writing-perfect-verilog` | `codegen/digital` and `codegen/verilog`: the Verilog VerA emits, and the IEEE 1364 fixtures |
| `spice-engine` | `codegen/device`: the stamps and derivatives a contract device hands ESPice, finite-difference Jacobian checks |

## The method

Binding on every change, in every project.

### Code

- Five commitments: lean storage, no runtime residue, cheap change,
  contained failure, proof by test.
- Answer the six data questions before writing code. Then: one array per
  field, the narrowest width the stated range allows, typed `u32` handles
  with a sentinel, existence tables instead of flags, hot/cold split, tables
  sized once from a named capacity, a compile-time size assertion on every
  hot struct.
- An abstraction on a hot path carries an assembly probe: FOLDED, IDENTICAL,
  EQUIVALENT or NEGATIVE pass; RESIDUE fails the build. A "no residue" claim
  cites the probe, a speed claim cites a benchmark. Dispatch per batch, never
  per element.
- A seam names what varies and needs a second case today; it sits on the
  cheapest rung (concrete, free function, table, closed enum with exhaustive
  switch, comptime, request table, function-pointer table, `dyn`, plugin).
- Tables, transforms, one spine per pipeline (ifs up, fors down), one owner
  writes each table and everyone else appends requests. Three likely changes
  each have a change radius of zero; the compiler lists every other site.
- APIs start from the caller's code. The caller owns memory and flow:
  requests instead of callbacks, an immediate twin for anything retained.
  Factor at the second real instance.
- Branches: delete, then branchless, then vectorize along a lane axis. The
  `W == 1` instantiation is the scalar oracle; vectorization is verified in
  the assembly.
- GPU: SoA always, the roofline ceiling named with its arithmetic before
  tuning, data kept on the device, fixed-order reductions, the dependency DAG
  recovered before porting. "This belongs on the CPU" is a valid verdict.
- An operating error returns to the caller that can decide; a bug hits an
  assertion. Two or more split, paired assertions per function, a bound on
  every loop, input validated once at the edge, fallible work before the
  commit.
- Pass order: boundary, placement, data, zero-cost proof, contracts, tests,
  branches, lanes. Data layout beats brevity. Every pass keeps NaN gates,
  allocation-failure paths, `errdefer`s, trust-boundary validation and
  tolerances.

### Testing

- The oracle is named before the code and never recomputes the answer the
  way the code does. Cheapest first: assertions, a reference
  implementation, a round trip, a certificate, a metamorphic relation, a
  model, a golden with recorded provenance, a spec example.
- The main bug class is a wrong number with no crash, which coverage and
  fuzzing cannot see. A bug found by a person is a hole in the oracle set:
  it lands with its regression test and the oracle or generator that would
  have caught its class.
- A new test goes red on the bug before it is trusted green.
- Unsupported fails and never skips. A known failure is a named marker in
  the tree; an unexpected pass fails until the marker goes. Name lists are
  compared, never counts.
- A tolerance follows the oracle's own accuracy. Determinism is a test:
  1 job and N jobs give the same bytes, and the order is fixed, not the test.
- A flaky test is fixed or quarantined the same day, never retried
  silently.
- Tiers: pre-commit under 10 s, merge under 15 min, nightly, release. A
  release ships on numbers a script checks. The map lives in `TESTING.md`.

### Builds

- A build is a cache keyed on its declared inputs. Every producing step has
  an output argument, every checking step an exit-code check, every file
  read at run time is declared (`addFileInput`) or the step says
  `has_side_effects`. Keys hash contents, never absolute paths.
- Cut the artifact graph where edits land: one object per generated unit,
  narrow imports for shared ones, kernels out of host graphs.
- Zig edit loop: `zig build check-<module> --watch -fincremental`, one watch
  per module root being edited, across all worktrees; the result that
  counts comes from a plain build. One global cache per toolchain store
  path; a worktree symlinks its `.zig-cache` to the main checkout's.
- Rust: flags live in `.cargo/config.toml`, never a one-off `RUSTFLAGS`;
  `check`, `build`, `test` and rust-analyzer agree on features, profile and
  target directory (rust-analyzer gets its own).
- Nothing collects a cache. Keep a byte budget per cache and delete old
  entries only while no build runs (the `long-term-garbage-collection`
  skill); a warm cache is kept, never wiped by routine.
- Gate on the command's own exit code: `cmd > log 2>&1; echo $?`, then read
  the log. A pipe reports its last stage (`cmd | tail` is `tail`'s 0), and
  `${PIPESTATUS[0]}` recovers it in bash only: zsh spells it
  `${pipestatus[1]}` and leaves the bash name empty, so `exit
  "${PIPESTATUS[0]}"` exits 0 there.

### Maintaining

- `main` is green by machine: work lands through a pull request whose merge
  result passed the required checks. No `dev` branch; topic branches are
  deleted after the merge.
- Bots never push to `main`. Generated output ships as a release asset or
  through a gated pull request.
- Every dependency is pinned by commit and content hash, the toolchain by
  `flake.lock`, actions by SHA. A third-party input you hash is mirrored
  somewhere you control.
- The changelog is written by hand, one line per change citing its issue,
  every number in it measured. A release refuses a version mismatch, builds
  every target, checks every artifact and smokes the bundle.
- CI holds: the merge gate, every target compiled, docs that execute,
  reference suites gated by name, a nightly, the downstream contracts, the
  release job.

## Testing

- An oracle is the independent thing that says "this output is wrong". A
  check that recomputes the answer the way the code does passes by
  construction: it is not a test. Name the oracle in the fixture or test
  (`//! lrm` clause, reference tool, certificate, canary) before writing code.
- The main bug class is a wrong number or wrong text with no crash. Coverage
  and fuzzing cannot see it, so reach for a certificate, a reference tool or
  a metamorphic relation first, and an example test last.
- A bug found by a developer, a user or a review is evidence that the oracle
  set is incomplete. Fix it with a new oracle or a new generator feature that
  would have caught its whole class, plus the fixture that reproduces it.
- A known failure is a named, inline marker: `//! xfail` in the fixture, a
  line of `tools/vera.xfail` or of `tests/suite.xfail`. An
  unexpected pass fails the run until the marker goes. Never a skip, never a
  silent retry, never a count.
- A flaky test is fixed or quarantined the same day. A tolerance follows the
  oracle's own accuracy (ngspice at `reltol=1e-3` is not a `1e-6` oracle).
- Nondeterminism is fixed at its order, never in the test: two runs of the
  same command write the same bytes.
- Gate on the exit code, as the method's Builds rule says: `zig build test 2>&1 | tail` swallows it.

## Maintaining

- `main` is the only long-lived branch and it is always green: work lands
  through a pull request whose merge result passed `test`, `cross`,
  `conformance`, `external` and `nix`. No `dev` branch.
- Nothing reaches `main` but a pull request whose required checks passed:
  the ruleset "main is green" has no bypass. Charts go to the site as an
  artifact; the release job's `sources.json` goes through `nix flake check`
  and then a pull request it dispatches the checks on and auto-merges.
- The changelog is written by hand, one line per change, each fix citing its
  issue. Its numbers are measured: `publish` re-measures them and refuses
  the tag on a mismatch.
- The toolchain is a pinned dependency: the Zig in `flake.nix`,
  `.github/workflows/*` and `sources.json` move together. Actions are pinned
  by SHA; Dependabot moves them.

## Building

- Run every `zig build` inside `nix develop -c …`. The shell gives each Zig store path its own global cache (`ZIG_GLOBAL_CACHE_DIR=~/.cache/zig-<store path>`). ESPice pins a different build of the same Zig version, so with a shared `~/.cache/zig` the two evict each other's build runner and every `zig build`, even `--help`, takes about 2 minutes. The first build in a fresh cache pays a one-time compile of about 70 s.
- The dev shells' Zig is the parallel fork of the pinned snapshot (`flake.nix` `zig-parallel`, `zig version` prints `0.18.0-dev.349+parallel-sema`; same language and std, no source changes). The shell sets `ZIG_SEMA_THREADS=4`: analysis on 4 threads per compile, which halves an edit's `check` (8.9 s → 4.4 s, 32 cores, 2026-12-05) and never changes the bytes of an LLVM compile. The shell sets `ZIG_LLVM_PARTS=4`: the fork's 5566c95a joins the parts in a fixed order, so an `-Ofast` LLVM compile is byte-identical at 1, 4 and 8 parts (PSP103's `eval` object, 6 runs each, 2026-12-05) and the old fork (162eb6cb) gave the same bytes there. Parts do not speed a generated device (4.15 s at 1 part, 4.20 s at 4, PSP103 `eval`), because it is mostly one function. The self-hosted backend (`-fno-llvm`, the `setup*` objects of an `--emit-osdi`/`--emit-so` build) is not deterministic under `ZIG_SEMA_THREADS=4` (PSP103 `setup0`: 4 runs, 4 hashes; at 1 thread identical): a test that compares bytes sets `ZIG_SEMA_THREADS=1`. Never pass the fork's flags (`--sema-threads`, `-fllvm-parts`) on a compile VerA spawns: consumers build devices with stock Zig, which rejects them. Measurements: `research/zig-fork.md`.
- The steps are the tiers (`TESTING.md`): `check` (pre-commit: type-check and `zig fmt --check`), `test` (the merge gate's fast part), `suite -- <mode>` (the fixture runner: `ams`, `devices`, `ieee1364`, `vpi`, `golden`; no mode runs every fixture, timed), `test-spice`, `test-external` (in `nix develop .#external`), `conformance`, `fuzz`, `build-all`, and `test-<module>` for one module's tests.
- Edit loop: keep `zig build check-<module> --watch -fincremental --cache-dir .zig-cache-watch` running for each module root you are editing (see "Building with many agents" for why the private cache dir and why not the full `check`). `check-<module>` type-checks only that root without emitting or running anything, so an edit is re-checked in under a second while holding one root's memory instead of every root's. `test-<module>` works the same way, but each rerun costs the tests' run time. The full `check` stays the pre-commit gate over every root.
- After cloning, run `git submodule update --init tests/conformance`: every fixture lives in that submodule. `--recursive` adds the suite's external suites, which only `zig build conformance` runs.
- `zig build -Dtarget=wasm32-wasi` builds `vera.wasm`. The front end and every `--emit-*` that only writes text run there; anything that spawns `zig` cannot. Size budgets are asserted with `<=` so they hold on 32-bit targets.
- VerA does not depend on ESPice; ESPice depends on VerA. `zig build test-spice -Despice=PATH` runs the `.sp` decks on an espice it is handed (an ESPice release, a nix profile or a local build) and grades each against its oracle. That espice compiles the decks' devices with its own VerA, so the step checks compatibility with that release, not this tree; `.github/workflows/spice.yaml` imports a pinned ESPice release and runs it (disabled, by hand only, until ESPice publishes one). Without `-Despice` the step fails.
- One dependency is fetched: Gompute (the device math), pinned in `build.zig.zon` by commit and content hash. A first `zig build` in a fresh clone fetches it once into the global cache; `nix build` gets it through `fetchFromGitHub` with the same pin and stays offline in the sandbox. Nothing else is fetched. Bump it by tag (`zig fetch --save git+https://github.com/OmarSiwy/Gompute?ref=vX.Y.Z`) together with `flake.nix`'s hash.

## Building with many agents

Several agents build at once, each in its own worktree. Three facts decide how:

- **Debug is the fast mode.** On x86_64 Linux a Debug build uses Zig's
  self-hosted backend and linker, about 5× faster than LLVM (0.15 release
  notes). Never pass `-fllvm` or set `use_llvm = true` in Debug. LLVM and
  ReleaseFast are only for steps that measure or probe optimized code
  (`bench-*`, `codegen_probe`, the devices' `-Ofast`).
- **Incremental state cannot be shared.** `-fincremental` keys its output
  directory on the options and module paths, not on file contents (pinned
  Zig `src/Compilation.zig:1348` `CacheMode.incremental`, `:2271`). Module
  paths are relative to the build root, so two worktrees on one `.zig-cache`
  get the same `o/<hash>` and overwrite each other's state. A plain build
  (whole mode) hashes contents, so it is safe and useful to share.
- **Memory, not CPU, is the limit.** One corpus step (`diff-*`, `rewrite`,
  `test-comp`, `test-unit`, `bench-*`, `suite`) peaks near 7.5 GB. Seven at
  once ran a 15 GB machine out of memory. `tools/build-slot.sh` sizes its
  heavy slots from RAM: one per 8 GB above 6 GB, 2 to 6 (6 on the 62 GB
  build machine, 2026-12-05; `VERA_HEAVY_SLOTS` overrides).

So:

1. **Set up a worktree:** `ln -s <main>/.zig-cache <worktree>/.zig-cache`.
   Every plain build then shares the main checkout's results.
2. **Edit loop, one per agent, in its own worktree:**
   `nix develop -c zig build check-<module> --watch -fincremental --cache-dir .zig-cache-watch`
   for each module root you are editing, never the full `check`: that watch
   alone holds all 38 roots' compiler processes resident (6.4-6.5 GB), and
   six agents on it would need about 39 GB, which competes with the heavy
   slots' memory even on the 62 GB machine. The private
   `--cache-dir` keeps your incremental state from colliding with other
   worktrees. A re-check takes under a second; a cold `check-<module>` holds
   only that root's memory (0.14-0.56 GB). Use `test-<module>` the same way
   to run one module's tests. An agent without a terminal drives it from a
   log: `zig build check-<module> test-<module> --watch -fincremental
   --cache-dir .zig-cache-watch --summary all > w.log 2>&1` in the
   background, then after each edit wait for a new "Build Summary" line in
   `w.log` and read the lines above it.
3. **Everything that counts is a plain build through the slots:**
   `tools/build-slot.sh <worktree> <step> [args]`. This covers gates, list
   rebaselines and anything you report. Never run `-fincremental` here: it
   has known miscompilations. The script sorts a call into three classes:
   `check` and `test-<module>` run at once; a call with `-D<x>-filter=`
   (peak 0.55 GB) takes one of two small locks and never waits for a corpus
   step; a whole corpus step takes one of the heavy slots (2 to 6, from RAM) at `-j2`, and its
   waiters queue, so the first to wait is the first to run.
   Never start a corpus step with a bare `zig build`.
   Pass one corpus step per call: the slot is one process, and six corpus
   steps in one `zig build` run side by side and ran the machine out of
   memory.
4. **Narrow before you widen:** first the quick build,
   `tools/quick.sh <worktree> <base>` (under 60 s: `check` plus the
   `test-<module>` of every module that reaches a changed file, and, when
   only fixtures changed, the `diff-*` steps filtered to them; `quick.sh
   plan` prints the build without running it). Pass `<base>`, the commit
   your branch left from: the default, the merge base with `main`, maps
   almost every module on a long-lived branch. It does not run the tests
   of modules that import the one you touched; `test` does. Then
   `diff-comp -Dcomp-filter='a|b'` on the fixtures you touched, then the
   full gate once, at the end: `tools/gate.sh <worktree>` (`test`, then
   every `diff-*` as its own slot call, two at a time; it names each
   failing step and leaves its log under `zig-out/gate/`). A `diff-*` step
   that does not spawn `zig` is a cache keyed on its harness, fixtures and
   lists, so a gate after a narrow edit reruns only the steps it reaches.
5. **Gate on the exit code** (the Builds rule): `tools/build-slot.sh … > log 2>&1; echo $?`.

## Layout

Laid out like the Zig compiler: `src/` is the compiler, `lib/` is what it
ships, `tests/` the tests, `tools/` the scripts.

- `lib/`: everything a `vera` artifact links or a host compiles against, and
  nothing else. `contract.zig` and `contract/` (the device ABI, installed as
  `share/vera/contract.zig` and `share/vera/contract/`), `osdi_dyn.zig` and
  `osdi_dyn/` (the OSDI 0.4 dyn), `sim/` (the
  runtime of `--emit-exe` executables and `.v` devices) and the modules the
  runtime imports: `base/`, `diag/`, `frontend/`, `kernels/`. The build
  embeds the whole of `lib/` into `vera` (`build/common.zig`'s `simSources`), which writes it out
  beside a build (`src/main.zig`'s `simTree`); `src/zigbuild/exe.zig`'s
  `runtime_modules` names the module roots inside it.
- `src/`: `main.zig` and `cli/` (the driver), `Compilation.zig` (the `vera`
  module: the spine), `elab/`, `ir/`, `analog/`, `prove/` (the analog
  pipeline), `codegen/` (one directory per backend: `device/` the contract
  device for `--emit-zig`/`--emit-so`/`--emit-osdi`, `exe/` the analog
  testbench, `digital/` the `.v` executable, device and `--emit-rtlil`,
  `verilog/` the behavioural `--emit-verilog`), `zigbuild/` (drives `zig`),
  `vpi/` (the VPI library), `dynlib.zig`.
- `tests/`: every file a root the build compiles or runs, and VerA's own
  test inputs in directories beside them: `host/` (the hosts that drive a
  device), `canary/` (the wrong-on-purpose fixtures), `rtlil/`,
  `beh_verilog/` and `osdi/` (the `--emit-rtlil`, `--emit-verilog` and
  `--emit-osdi` inputs), `vpi_negative/`, `vpi_escaped/` and `vpi_mem/`
  (VerA's own VPI applications and designs), `refused/` (the inputs each
  `--emit-*`/`--run` mode must refuse, by code; the directory name is the
  flag), `suite.xfail` (the fixture runner's known
  failures) and the `conformance/` submodule. The roots: `unit.zig` (every module's public-API tests,
  one namespace per module, each in `unit/<namespace>.zig`), `suite.zig`
  (the fixture runner, one namespace per mode over the shared harness, each
  in `suite/<Namespace>.zig`), `fuzz.zig`, `rng_reference.zig` (+ `.c`),
  `printf_reference.zig`, `codegen_probe.zig`, `argv.zig` (the
  degenerate-argv table), `generators.zig` (generated inputs through every
  pass, one child per row), `runners.zig` (one runner per template variant,
  compiled), `host.py` (the host
  observation runners and their `selftest`). A nested namespace may not
  redeclare a file-scope name, so a merged root's file scope declares only
  its namespaces, `main` and the test that references them. `src/` and
  `lib/` keep only the `test` blocks beside the private declaration they
  check, as in Zig's std, and the test support a module exports for the unit
  namespaces (`Lower.Harness`, `codegen.Harness`, `elab/fixture.zig`,
  `prove/fixture.zig`). `conformance/` is the VAMS Conformance Suite, a
  submodule: its `tests/` holds the HDL, C and SPICE inputs by language
  (`verilog-a/`, `verilog-ams/`, `verilog/`, `spice/`, `include/`) and
  chapter. The suite is tool-neutral: VerA runs it through its `conform`
  harness like any other tool, with `tools/vera.xfail` as its baseline.
  `tests/README.md` lists the suites.
- `tools/`: one file per script (`conformance.py`: the release measures and
  fixture-maintenance signals, `report.py`, `doctest.py`, `external_analog.py`
  (the OSDI decks in ngspice), `update-sources.py`, `asm_probe.py` (the
  `codegen_probe.zig` assembly against its `expect:` lines), `refused.py`
  (the `tests/refused/` runner)), `vera.xfail` and
  `zrunner.zig`.
- `build.zig` and `build/`: the build's spine (the options, the modules,
  `vera`) and its phases, one file each (`unit.zig`, `runs.zig`, `vpi.zig`,
  `devices.zig`, `external.zig`), over `common.zig`'s `module_specs`,
  `Graph` and helpers.
- A module imports `lib/` freely and `src/` never imports a module above it in
  `build/common.zig`'s `module_specs`; `lib/` imports nothing from `src/`.
