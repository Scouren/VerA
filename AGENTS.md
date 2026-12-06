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
| `data-oriented-design` | `Air`, `Zcu`, `InternPool`, `Vir` tables: the six questions, SoA, narrowest widths, handles |
| `codebase-clean-code` | `Compilation.zig` as the spine, `tools/layout.py`'s table, `module_specs` dependency direction (see Layout) |
| `api-design` | Every `pub` function, `lib/std/contract.zig` (the device ABI), OSDI and VPI: usage code first, caller owns memory and flow |
| `code-style` | File order, `check_style.py`. No cap on file length: the skill's 500-line rule does not apply here (user) |
| `simd-loops` | `lib/std/kernels`: the plain-loop forms, or `@Vector` with a scalar oracle |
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
| `compiler-construction` | `lib/std/vams`, `Sema/`, `Air/`, interning, coded diagnostics, goldens |
| `writing-perfect-verilog` | `codegen/verilog`, `codegen/rtlil`, `codegen/digital`: the Verilog VerA emits, and the IEEE 1364 fixtures |
| `spice-engine` | `codegen/zig`, `lib/std/sim/bench`: the stamps and derivatives a contract device hands ESPice, finite-difference Jacobian checks |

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
- The steps are the tiers (`TESTING.md`): `check` (pre-commit: type-check,
  `zig fmt --check`, `tools/layout.py`), `test` (the merge gate's fast part),
  `suite -- <mode>` (`ams`, `devices`, `ieee1364`, `vpi`), `conformance`,
  `test-devices`, `test-float`, `test-external` (in `nix develop .#external`),
  `golden`, `measure`, `fuzz`, `build-all`, `test-spice`, and `test-<module>`
  for one module's tests.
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
- **Memory, not CPU, is the limit.** One corpus step (`suite`, `conformance`,
  `test-devices`, `test-float`, `test-unit`, `golden`, `measure`, `bench-*`)
  peaks near 7.5 GB. Seven at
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
   only fixtures changed, `suite -- ams|devices` filtered to them; `quick.sh
   plan` prints the build without running it). Pass `<base>`, the commit
   your branch left from: the default, the merge base with `main`, maps
   almost every module on a long-lived branch. It does not run the tests
   of modules that import the one you touched; `test` does. Then the full
   gate once, at the end: `tools/gate.sh <worktree>` (`test`, then
   `conformance`, `test-devices`, `test-float`, `test-exe-native`,
   `test-air-passes`, `test-format`, `test-vpi-value`, each as its own slot
   call, two at a time; it names each failing step and leaves its log under
   `zig-out/gate/`). A refactor also holds `golden -Dgolden-against=DIR` and
   `golden-devices` to a snapshot recorded before it (`VERA_GOLDEN=DIR` adds
   both to the gate): byte-identical, or the diff is the change you meant.
5. **Gate on the exit code** (the Builds rule): `tools/build-slot.sh … > log 2>&1; echo $?`.

## Layout

Laid out like the Zig compiler: `src/` is the compiler, `lib/` is what it
ships, `tests/` the tests, `tools/` the scripts. One pipeline, in this order:
`vams` (preprocess, parse, AstGen → Vir) → `sema` (elaborate → Zcu; lower →
Air + Air.Device, or the digital `std_sim.Program`) → the `Air` passes →
`codegen` (text) → `link` (spawns `zig`). `tools/layout.py` (in `check`)
holds this section as a table: a file it cannot place fails the build.

- `lib/std/`: every module a `vera` artifact links or a host compiles against.
  `vams.zig` + `vams/` (Zig's `lib/std/zig`): `tokenizer`, `Ast`, `Parse`,
  `Preprocessor`, `AstGen`, `Vir`, `Diag` (the bundle, `Wip`, `codes.zon`),
  `SysFn` (the one system-function table), the readers `spice` and `libmap`.
  `kernels.zig` + `kernels/` (the device math, over Gompute), `sim.zig` +
  `sim/` (the runtime of emitted executables and `.v` devices),
  `contract.zig` + `contract/` (the device ABI, installed as
  `share/vera/contract{.zig,/}`), `osdi.zig` + `osdi/`. `lib/vpi/`: the VPI
  library a C application links. The build embeds `lib/` into `vera`.
- `src/`: `main.zig` (the driver and its flags), `lsp.zig`,
  `Compilation.zig` + `Compilation/{Config,legacy}.zig` (the spine: the only
  reader of files, the only owner of threads, the jobs and the passes in
  order, `getAllErrors`), `Zcu.zig`, `InternPool.zig`, `Type.zig`,
  `Value.zig`, `sema_root.zig` (the `sema` module's root), `Sema.zig` +
  `Sema/` (one file per construct; `Sema/digital/` the `.v` lowering),
  `Air.zig` + `Air/` (the IR; `Verify`, `Liveness`, `Setup`, `Interval`,
  `Float`, `call_facts`, `filter`, `interp` (the oracle), `Device`),
  `codegen.zig` + `codegen/<backend>{.zig,/}` (`zig` the contract device,
  `exe` the analog testbench, `digital` the `.v` executable and device,
  `verilog`, `rtlil`, `vpi`), `link.zig` + `link/`, `vpi_host.zig`,
  `dynlib.zig`.
- One mechanism per job. A walk over Vir calls `Vir.bodies`/`Vir.operands`;
  over Air, `Air.operands`. A diagnostic from Sema goes through `Sema.fail*`
  into `zcu.failed`; a pass returns its own `Diag`; the spine merges them. A
  construct VerA does not implement is an `unsup` row of `codes.zon` raised
  where it would be lowered. A pass runs from `Compilation`'s `air_passes`
  job and hands its result to a backend in `codegen.Input`. Where a change
  goes: `docs/ARCHITECTURE.md`.
- `tests/`: one root per build step, `tests/<root>.zig` with its support in
  `tests/<root>/` and its named failures in `tests/<root>.xfail`: `unit`
  (every module's public-API tests, one namespace per module), `suite` (the
  fixture runner; it spawns `vera`), `fuzz`, `argv`, `generators`, `runners`,
  `codegen_probe`, `rng_reference`, `printf_reference`, `bench_fast`,
  `air_ref`, `air_passes`, `kernels_ref`, `kernels_targets`, `link_jobs`,
  `devices` (a device against itself, and its digests), `float` (the
  verdict's certificates), `format`, `vpi_value`, `golden` (every fixture's
  run as a snapshot; also `test-exe-native`), `check_race`, `bench_run`,
  `exe_run`, `vdev_run`, `rtlil_equiv`, `measure`, `host.py`. Inputs beside
  them: `host/`, `canary/`, `bench/`, `osdi/`, `rtlil/`, `beh_verilog/`,
  `refused/`, `exe_native/`, `vpi_*/`, `downstream/`, `baseline/` (the old
  compiler's frozen numbers). `conformance/` is the VAMS Conformance Suite,
  a submodule, run through its own `conform` harness with `tools/vera.xfail`
  as its baseline. `src/` and `lib/` keep only the `test` blocks beside a
  private declaration. `tests/README.md` lists the suites.
- `tools/`: one file per script. `build.zig` + `build/` (`common.zig`'s
  `module_specs`, `Graph`, helpers; one file per phase: `unit`, `runs`,
  `devices`, `vpi`, `external`, `oracles`).
- Direction: `module_specs` order. `lib/` imports nothing from `src/`; `Air`
  imports no `sema`; `codegen` reads `Air`, `Zcu` and `sema.digital`'s
  output types and calls no Sema function; `link` imports no compiler module.
