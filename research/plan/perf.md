# List: performance upgrades

Planner: transition. Numbers: `g0-measure.md` (c67e5998, measured 2026-12-05 at 84d358de on a
SHARED machine), `f5.md`, `f7.md`, `codegen-perf.md` §5-§6, `zig-fork.md`, `scratchpad/f10/`
(callgrind, 12-05). Starts after `transition.md` Wave 3; paths are TARGET paths (§1.4 there).

**Acceptance.** Every target below is a number against the old compiler, read from
`tests/baseline/*.tsv` (`transition.md` B1; the tag `old-final` re-measures anything missing).
RSS, bytes and counts gate exactly; times gate only on the recording machine, interleaved, at
`dv0.py`'s tolerance (two runs of the same build moved one device's min by 22 %). Re-measure a
row before working it: FRAMES, FLOATMEM, F8 (905b37f5), FLAT, NARGS, CP6-Q2, CP7 and SAYHOIST
landed after the table was measured.

| F | Target | Gate | Measured (new / old) | State |
|---|---|---|---|---|
| F5 | compiler RSS ≤ old + 2 MB on every fixture, by name; every ESPice model ≤ 64 MB | `measure -Doptimize=ReleaseFast -Dmeasure-gate -Dmeasure-models=../ESPice/models` | 13 of 4,037 fixtures over; 8 of 73 models past 64 MB (bsimsoi 142) | FAIL |
| F6 | compiler wall: median and p90 new/old ≤ 1.0 per language; every model ≤ 300 ms CPU | the same run | p90 va 1.13, ams 1.19, spice 1.16, `.v` 0.97; 5 models past 300 ms (bsimsoi 404) | FAIL |
| F7 | device text ≤ 1.5× old and ≤ 1 MiB each; total ≤ half | `test-devices -Dcodegen-gate` | suite 29.1 / 98.7 MB (0.29), 3 over 1.5×, 2 over 1 MiB; ESPice 76.8 / 137.5 MB (0.56), 11 and 20 | FAIL |
| F8 | device build: total ≤ old; no batch over 10 s | the same run, empty `-Dcodegen-cache` | 533 / 1,466 s; one batch 133 s | FAIL (the batch) |
| F9 | device speed: p90 new/old iterate ns ≤ 1.0; no device slower versioned; no RESIDUE | `dv0.py run` + `gate tests/baseline/dv0-old.tsv`; `bench-fast`; `bench-versions`; `test-probe` | median 1.03, p90 1.24; mosfet versioned −61 % | FAIL |
| F10 | `.v` executable: lfsr, cpu ≤ 2× old native; des, mult16 ≤ 1× | `tools/bench_exe.sh 5` | 3.62×, 4.77×, 2.21×, 3.14× | FAIL |
| F11 | 1 job = N jobs, same bytes | `golden -Dgolden-j1=100000`; `test-link-jobs` | 4,171 fixtures, 0 differ | PASS (keep) |

Order: device speed and the `.v` executable first (what a user of the product feels), then
device build and text (what ESPice's loader pays), then the compiler. Sizes: S, M, L as in
`transition.md`.

## F9: device speed (`src/codegen/zig`, `lib/std/kernels`, the contract)

| ID | What, measured | Where the code goes | Acceptance (red first) | Size, deps |
|---|---|---|---|---|
| PF1 | absdelay iterates 2.14× old (30 against 14 ns) after CP4 | `src/codegen/zig/ops/delay.zig`, `lib/std/kernels/ops.zig` (the ring's commit and read); start from `patches/wip/F9ABS.patch` (`ops.zig`, a `tests/codegen_probe_device.zig` probe) | `dv0.py gate`: absdelay ≤ 1.0 + TOL; the probe's `expect:` line red before | M (opus) |
| PF2 | mosfet versioned is 61 % slower than strict in `bench-fast` (6.16 / 9.86 ns), and `bench-versions` did not fail on it | first: why the gate passes (`tools/bench/dv0.py` `versions` runs the OSDI host, which versions nothing since f08cbdc2; `tests/bench_fast.zig`'s tolerance). Then `src/codegen/zig/DeclGen.zig` (the unit's version test): a polynomial unit is not versioned unless the batch entry exists (PF6) | `bench-fast` fails on a planted slow versioned unit, then passes with none slower | S + M |
| PF3 | inst1000 1.24× (36,828 / 29,700 ns), diode 1.20× (24 / 20 ns) | profile per device (`tools/bench/iso_asm.py`, `origin_census.py`); candidates: `F.zTo` on a typed value (CP7's residue), the first stamp's `0 + r`, per-instance `derive` resets (d1510e92) in the hot path | `dv0.py gate` both ≤ 1.0 + TOL | M (opus) |
| PF4 | The performance facts the old device declared and the new omits (`codegen.decls:10-18`, rest.md L6): `lane_masks`, `jac_const`, `constant`, `batch_ok`, `batch_inst`, `batch_lead`. The contract answers the all-read superset, so a host's bypass and batch paths do nothing | `src/codegen/zig/{DeclGen,stamps,field_use}.zig` over `Lanes` (masks) and `Air.Setup` (constancy); the declarations are `lib/std/contract/{masks,sim_state}.zig`'s | `tests/host/field_use_check.zig` (the #134 perturbation: a clear bit must not change the output) per declaration; ESPice's batch path measured on its decks | M each (3 cards: masks; `jac_const`/`constant`; `batch_*`) |
| PF5 | A `vera_timepoint` statement is recomputed every evaluation; the old device cached it (`setupInstance`, `mutable_eval`; `codegen.decls:30-31, 93, 94, 100`) | `src/codegen/zig/state.zig` (a per-instance cache row written at the first iterate of a timepoint), read through `Air.Setup`'s timepoint invariance | `tests/host/tphist_host.zig`; `vera_timepoint_cache.va`'s `sim_reads`; `dv0` on a timepoint device | M, after FX3 |
| PF6 | `evalBatch(S, xs, …)` beside the per-point entry, instance-axis `@Vector` lanes (finish.md decision 9: yes, additive) | `lib/std/contract.zig`, `lib/std/contract/family.zig`, `src/codegen/zig/DeclGen.zig`; `W == 1` is the scalar oracle | `W == 1` against `W == 4` bit for bit; `bench-fast` gain on the polynomial devices; a contract minor version and a CHANGELOG line | L, outward-facing (ESPice adopts it) |
| PF7 | A buffer array's work field is refilled whole on every evaluation (`Function.zig:1187`; rest.md Q14; lib/TODO §11.10) | `src/codegen/zig/Function.zig` `genArraySlot`: a per-element written mark (the mask `array.zig` already keeps for ≤ 64 elements, as a bitset past it) | `tests/host/buffer_loop_host.zig` unchanged; `dv0` gains a 2^17-element row | M |
| PF8 | Units the prover cannot prove compile `.strict`: every `float.xfail` "no-witness" line is speed lost (two today: `system_identifiers.va`, `temperature_vt.va` unit 0 `I(p,n)`; a string compare costs a W0650, p7-harvest) | `src/Air/Float/{Walk,verdict,domain}.zig`, `src/Air/call_facts.zig` (a callee's range row) | the line leaves `tests/float.xfail`; `test-float`'s 1,000 falsification points still pass | S each |
| PF9 | `say` and noise bodies compute discarded operands (`status.zig:220`); a transition's fall time re-evaluates operands (`ops.zig:389`); `zFinish` once per process (`emit.zig:225`) | the files named | `test-probe` `calls<=` lines | S each |

## F10: the `.v` executable (`src/codegen/digital`, `lib/std/sim`)

| ID | What, measured | Where | Acceptance | Size, deps |
|---|---|---|---|---|
| PF10 | On `cpu`, 92 % of instructions are in `lib/std/sim/Interp.zig` (`runFrom` 73 %) in the "native" build: the native step covers ≤ 64-bit pure assignments, branches, forward jumps and `case` only (`digital_next/native.zig:1-15`); native over interpreted is 1.12-1.21× on lfsr, cpu, pic | `src/codegen/digital/native.zig`: widen the compiled subset in the order callgrind ranks the interpreted tags (nonblocking stores and edge-triggered processes first) | `bench_exe.sh`: lfsr, cpu ≤ 2×; `test-exe-native` (native = interpreter, byte for byte) on every `.v` fixture | L (opus) |
| PF11 | finish.md decision 8's trigger is met (lfsr 3.62×, cpu 4.77× > 2×): levelized combinational logic and compiled wake lists | new `src/codegen/digital/Schedule.zig` (vbackends A.6 named `Air/digital/`; the digital IR is `std_sim.Program`, so the analysis lives with its one consumer); `lib/std/sim/scheduler.zig` reads the levels | des, mult16 ≤ 1×; `test-exe-native`; `suite -- devices --native` | L, after PF10's re-measure (vbackends Q5: report the numbers to the user first) |
| PF12 | Event rows: `Scheduler.allocate` + `State.claim` + `enqueueBuf` ≈ 8-10 % (vbackends §40, §241) | `lib/std/sim/{scheduler,State,queues}.zig`; start from `patches/wip/F10.patch` (`Interp`, `State`, `resolve`, `small`) | `bench_exe.sh` medians; `test-std_sim` | M |
| PF13 | `--emit-exe` builds in 22-26 s per design and des in 199 s | `src/codegen/digital/native.zig` (the size of the one emitted function; split per process) and `src/link/exe.zig` | des build ≤ 30 s; F8's rule (no batch over 10 s) extended to `.v` | M |
| PF14 | Past 4,096 bits the allocating operator path runs (`wide.zig:25`); `$fscanf` reads the rest of the file per call (`scan.zig:321`); one-byte file reads (`kernels/file.zig:191`) | the files named | a bench design per item in `tools/bench_exe.sh` | S each |

## F8: device build time (`src/codegen/zig`, `src/link`)

| ID | What, measured | Where | Acceptance | Size |
|---|---|---|---|---|
| PF15 | `generate_loop_4097_instances` builds in 133 s (9.0 MB of text; 1,024 instances 8.9 s under the differential host, 1.0 s under the OSDI host: codegen-perf §6 Q3) | first settle Q3: build the 1,024-instance device under `tests/devices/dyn.zig` with `say` emptied. If `say` carries it: DV5, one function per child module, in `src/codegen/zig/DeclGen.zig`; if the harness's per-field code does: `tests/devices/dyn.zig`. Start from `patches/wip/F8GEN.patch` | the F8 gate names no batch; F7's 1 MiB line for the fixture | S + L |
| PF16 | `sequential_ifs_10000` 25.4 s (3.5 MB; `say`'s 10,000 live ifs at about 1 ms of LLVM each), `many_timers_instance_defaults` 12.1 s | PF19 (the hoist) first; a `say` split per piece in `src/codegen/zig/say.zig` only if they do not reach 10 s (codegen-perf §5 item 11: never split `device.run` by line count: PSP103 at 8 chunks builds 2.1× slower and evaluates 4.3× slower) | the gate | M |
| PF17 | PSP103 `--emit-osdi` builds in 9.4 s against old 5.0: `core` (about 1 MB) is compiled in both the setup and eval units | `src/link/tree.zig` (which unit holds `core`), `src/codegen/zig/DeclGen.zig` (the unit split); re-measure after f08cbdc2 (an OSDI library versions nothing) | `dv0` `build_ms` psp103 ≤ old + TOL | M |
| PF18 | LLVM parts stay 1 because the fork's module order is nondeterministic past 1 (zig-fork.md gap 3.1); 4 parts gave PSP103 22.6 → 19.2 s | `flake.nix` `zig-parallel` (queue card TOOLCHAIN, `patches/wip/TOOLCHAIN.patch`): the fork's release with deterministic parts, then `ZIG_LLVM_PARTS` in the dev shell and AGENTS.md's Building rule | the same `-Ofast` build twice, byte-identical, at 4 parts; `test-link-jobs` | S |

## F7: device text (`src/codegen/zig`, `src/Air/Setup.zig`)

| ID | What, measured | Where | Acceptance | Size |
|---|---|---|---|---|
| PF19 | `say` and the noise bodies are near-full copies of `core` where a print's condition reads a reused scratch slot (bsimsoi `say` 1.66 MB; noise bodies diode_cmc 0.37, asmhemt 1.1 MB): the hoist needs per-load reaching definitions (queue card SAYHOIST2) | `src/Air/Setup.zig` `dataInvariance` (reuse it; 1ecbbc94), read through `codegen.Input.setup`; `src/codegen/zig/{setup,say,noise}.zig`. Start from `patches/wip/SAYHOIST2.patch`, rebased on AA9 | asmhemt ≤ 1.5× old; ESPice total ≤ half; IDENTICAL device digests (`golden-devices`) | L (opus), after AA9 |
| PF20 | `genvar_loop_4097_iterations`, `genvar_loop_at_unroll_limit` 4.23× old: `x = x + 1.0` stays 4,097 statements (DV4) | `src/Sema/fold.zig` at emit, or a constant-slot fold in `src/Air/Setup.zig`: a slot whose every write is a constant folds | both ≤ 1.5×; `test-air-passes` gains the fold's oracle against `Air.interp` | M |
| PF21 | `nested_ifs_500` 3.47× after FLAT; the ESPice models still over 1.5× (asmhemt 2.64, diode_cmc 2.54, mvsg_cmc 1.82, bsimsoi 1.78, bsimbulk 1.71, psp104_nqs 1.64, bsim4va 1.60, bsimcmg 1.57) | re-measure after PF19; then by cause as `f7.md`'s table does (bytes per body, indentation, wrappers) | the F7 gate, by name | M |

## F5, F6: the compiler (`src/Sema`, `src/Air`, `lib/std/vams`, `src/Compilation.zig`)

| ID | What, measured | Where | Acceptance | Size |
|---|---|---|---|---|
| PF22 | `Sema.analyze` keeps about 1.1 KB of heap per unrolled statement (genvar 4,097: +4.5 MB; likely `Block.insts` doubling in the arena) | `src/Sema.zig` (`Block`), `src/Sema/{control,genfor}.zig`; start from `patches/wip/SEMAHEAP.patch` | `genvar_loop_4097_iterations`, `genvar_loop_at_unroll_limit` ≤ old + 2 MB | M (opus) |
| PF23 | ESPice models: bsimsoi 140 MB / 450 ms (old 32 / 274), bsimcmg 123 / 291, psp104_nqs 106 / 348, hisimhv 93 / 362, psp103_nqs 85 / 313, psp104 77, psp104t 79, asmhemt 65 (queue card F5ESP) | re-measure after FLOATMEM; attribute per phase (`getrusage` after elaborate, `analyze`, `Float.analyze`, codegen: `f5.md`'s method); then M4: `src/Air/Float.zig` keeps `verdict` and `error_count`, the `iv`/`nan`/`domain` columns in the scratch arena (finish.md §M4); M6: `src/Compilation.zig` frees `analysis` and `float` once `device` is set | every model ≤ 64 MB and ≤ 300 ms | M + M |
| PF24 | Seven `.v` refusals reached after building more: `scalar_element_part_select_rejected` 255 MB (old 83), `literal_size_over_2_24` 239 (20), `instance_array_width_product_rejected` 87 (4) and 70.4× wall, `generate_past_65536_iterations`, `generate_loop_repeated_genvar_rejected` 27.5× | `src/Sema/digital/{vars,ports,decl}.zig`: the width and count checks before the allocation they bound (the 2^24 and 2^30 limits exist at `vars.zig:526`, `ports.zig:642`) | each ≤ old + 2 MB and ≤ 1.0× wall | M |
| PF25 | Long chains: `sum_chain_past_the_old_parser_limit` 47.8× wall, `long_sum_under_the_nesting_limit` 5.2×, `generate_nonterminating_rejected` 7.1×; recursion costs stack per level (FRAMES fixed `control.block`; `Float.Walk.transfer` 1,432 B, `Walk.body` 968 B remain) | `src/Sema/expr.zig` (the binary chain walked iteratively), `src/Air/Float/Walk.zig` (cold paths out of the recursive frame, as 31411505 did) | each ≤ 1.0× wall; `nesting_past_the_old_parser_limit`, `nested_ifs_500` ≤ old + 2 MB | M |
| PF26 | The p90s (1.13-1.19) that fail F6 with passing medians; ESPice CPU median 1.21 | profile three p90 fixtures per language under `perf`; known scans: `Sema/attr.zig:66`, `resolve.zig:113`, `control.zig:104`, `walk.zig:301` (linear or quadratic), `codegen/zig/noise.zig:72` (O(n²) generators), `link/tree.zig:261` (O(files × units)) | F6's gate | M |
| PF27 | The preprocessor restarts per include request, O(requests × text) (`Preprocessor.zig:260`); nested macros holding a backtick use quadratic memory (`macro.zig:188`) | `lib/std/vams/Preprocessor.zig` (resume at the request's offset: the state is `Pass`'s), `Preprocessor/macro.zig` | `tests/generators.zig` `files` row timed; a 10,000-include input linear | M |
| PF28 | One unit per compilation; the Ast lives to the end (Z8, M7, M8) | `lib/std/vams/Preprocessor.zig` (directives per unit), `src/Compilation.zig` (`units` per path; `Unit.text` borrows `pp.output().text`; `tree.deinit` after a clean AstGen, reparse for a located diagnostic), `src/Zcu.zig` (`File`) | IDENTICAL; `measure` RSS −2-3 MB on psp103 (est.) | L, measure-gated |
| PF29 | The LSP lints the whole file per keystroke (`lsp.zig:383`); dependency tracking (Z10) | `src/lsp.zig` (debounce, cancel), then finish.md decision 7's rule: Z10 only past 200 ms edit-to-diagnostics on a conformance model | the LSP session test's latency row | S; Z10 gated |

## The repository's own build and test time (`build/`, `tools/`)

| ID | What, measured | Where | Acceptance | Size |
|---|---|---|---|---|
| PF30 | The gate was `test` (95 s) plus 22 diff steps (8,429 s of step time on lane-b's last run, `zig-out/gate/status`). After R1 it is `test`, `conformance`, `test-devices`, `test-float`, `test-exe-native`: measure it, and put each step in the tier its time allows | `TESTING.md` tier table; `tools/gate.sh` | the merge tier under 15 min; numbers written in the table | S (with R1) |
| PF31 | `test-devices` builds every device (diff-codegen was 1,026 s with both sides); its library cache key | `tests/devices.zig`, `build/oracles.zig` (`-Dcodegen-cache`) | warm rerun after a one-fixture edit rebuilds one library | S |
| PF32 | Dropping `-fincremental` adds 34 exported symbols in a Debug whole build, cause unknown (builds.md R7, reverted twice) | `build/common.zig`; research first | the two builds export the same symbols | S (research) |
| PF33 | `conformance` 13-21 min and `nix` 14-18 min are over the merge budget (TESTING.md) | `.github/workflows/{conformance,external,nix}.yaml`: split by language as the matrix | each job under 15 min | S |

## Do not do (measured, `codegen-perf.md` §5; the numbers are there)

Split `device.run` by line count; bound each emitted function (DV8); a dedicated body for output
variables; narrower `Model` fields; a smaller absdelay ring; `RefSparse` lane copies; removing
`eval`'s first `0 + r` stamp (it moves a −0 residual); arrays for operator state (renames
`Instance` fields hosts read); a lower optimization level for the oracle's libraries; more Sema
text work before the device's three bodies shrink.
