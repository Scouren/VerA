# Plan: the generated device's build time, memory and speed (`codegen-perf`)

Planner `plan-cg-perf`, 2026-12-04, on `lane-b` at `d1c69f84`, binaries built that day from it
(`vera` = the frozen old backend, `vera-next` = `src/codegen/zig`). Zig `0.18.0-dev.349+d924f83bf`.
Scope: the Zig text `vera-next --emit-zig` writes, the `zig` child that compiles it, and the
library a host loads. Priority, as asked: build time, then peak RSS of that build, then run time
and data size.

Rules this plan is held to: `zig-performance-fundamentals` (D1-D5 layout, A2/A5 control and
dispatch, C1-C5 what the compiler is told, B1-B4 branches, M4 no print on a path, K1-K6), the
`zig` skill (residue: an abstraction leaves no run-time work behind; a "no residue" claim cites a
probe), AGENTS.md's method (every oracle named, a speed claim cites a benchmark).

How it was measured (§1.4 has the log): 25 device compiles, one at a time under
`flock ~/.cache/vera-heavy.1.lock nix develop -c /usr/bin/time -v zig …`, on the driver's own
command line (captured from `--emit-osdi` with a logging stand-in for `zig`); one build of
`tools/bench/osdi_host.zig`; no `zig build` step. Text numbers come from `vera-next --emit-zig`
alone. Scripts and logs: `/tmp/claude-1000/-home-omare-Documents-Projects-EDA-Tools-Simulator-VerA/94cd16b9-c4d5-4e00-b4c0-04e34460b492/scratchpad/cgperf/`
(`prep.sh`, `cc.sh`, `bench.sh`, `dce.py`, `transform.py`, `corpus_*.py`, `logs/compiles.log`,
`logs/bench.raw`; `scratchpad/cgperf/` below).

---

## 0. The answer in ten lines

1. **The new device is slower than the old one on every model measured** (OSDI host, min of 20
   interleaved samples): PSP103 iterate 1,294 → 2,562 ns (1.98×), EKV 2.6 368 → 468 ns (1.27×),
   the bench diode 13 → 18 ns (1.38×). F9 ("p90 of new/old ≤ 1.0, no device slower") fails
   today; its bench set holds no model that shows the two largest causes.
2. **It also builds slower and larger on a real model**: PSP103 20.9 s / 904 MB / 1.22 MB library
   against the old 6.5 s / 431 MB / 0.66 MB. Analysis is 2.6 s of the 20.9 s: the cost is the
   code handed to LLVM, three copies of a body that recomputes the card.
3. Four causes carry almost all of it, each with a small or already-specified fix:
   the carried Jacobian entry table is dense (PSP103 361 entries against the old 57; corpus
   86,847 against 7,108 needed); nothing is hoisted to `setup` (1,251 of PSP103's 1,774 slots
   never read an unknown); the noise factor is probed by re-running the body once per generator
   (PSP103: 18 body evaluations per `load_noise` call, per frequency point) because a
   contribution written twice defeats the static ±1; every second body (`say`, `noiseCore`,
   `noiseArgs`) keeps every assignment of the first (`say` is 34.8 % of the corpus's device text).
4. Two regressions against the old emitter's own rules: constants reach `add`/`sub` as family
   values instead of `addC` (the old `render_op.zig` comment names the lane add `.strict` cannot
   fold), and a versioned unit checks card parameters on every evaluation (the diode's eval:
   13 ns versioned, 9 ns strict, 8 ns old).
5. Side findings, not performance (§2.3): an `aliasparam` is missing from the carried OSDI
   parameter table (a Debug OSDI build of EKV 2.6 is refused at compile time; a ReleaseFast one
   silently loses the parameter), and the new device declares no `instance_params`.

---

## 1. Measured baseline

### 1.1 Prior work, checked against the tree

| Item | Where | State on `lane-b` | Evidence |
|---|---|---|---|
| P3 host literals | TODO §3.3; `src/codegen/zig/host.zig` | **landed, wrong on real models**: the entry table is dense and omits the patterns, collapse and aliases | §2.1 F1, §2.3; card CP1 |
| P4: K4 `noalias` | TODO §3.0 | landed, no measured effect (byte-identical `.osdi` on the bench models) | `DeclGen.genCore` |
| P4: K5 select off the chain | TODO §3.0 | landed (`Function.genCondAcc`); no corpus fixture has the pattern | `src/codegen/test.zig:576` |
| P4: DV7 `@Vector` packing | TODO "Open decisions" | **blocked** on a contract trait (`S.Pack(W)`); unchanged here | — |
| P5: DV8 bounded functions, DV8b | TODO §3.0 | **dropped**; nothing here revives it: an instance-array device builds linearly under the OSDI host (256 instances 0.29 s, 1,024 instances 1.01 s) | §1.2 |
| P6: DV3 emit less | TODO §3.0 | landed (`Function.planFlow`, `canSink`, `omit_br`) | corpus 31.3 → 14.8 MB then |
| P6: K6 `@sizeOf` assertions | TODO §3.0 | landed (`DeclGen.genLayout`) | every sample |
| P6: DV5 one function per child module | finish.md §6 | **not done**; still the only fix that stops text scaling with the instance count | §2.1 F9, §4 |
| DV1 held-history arrays, DV2 indentation cap | finish.md §6 | landed (`vera_timepoint_held_history` 9.7 MB → 20.7 KB; `nested_ifs_500` 24.4 MB → 0.73 MB) | corpus sweep |
| DV4 fold constant slots | finish.md §6 | not done (`genvar_loop_4097_iterations` 382 KB); CP3b removes its `core` half | §2.1 F4 |
| DV9 cold code as tables | TODO §3.3 | dropped; still right | — |
| builds.md R2 (library cache), R3 (giants alone, `slow` lines) | research/builds.md | landed (`library cache 159 hit, 43 miss`; `isGiant`) | `zig-out/gate/diff-codegen.log` |
| P16 device probe | switch.md | landed (`tests/codegen_probe_device.zig`: `probe_diode_eval calls<=1`, strict units only) | CP5, CP6 add rows |
| P13b: `q`, `evalQ`, `n_q`, `q_stamps`, `q_site_pattern` only with a charge site (switch.md Q6, decided) | switch.md P13b | **not done**: every sample without a charge site still declares all five; five `codegen.decls` lines name it | folded into CP1 |
| P13c/P13d, L6: `Setup`/`setup`/`setup_simparams`, `constant`, `jac_const`, `field_use`, `lane_masks`, `batch_*` "only on a FAIL of F9" | rest.md §L6, P13d | **the FAIL is measured here** (§1.3); L6's order (setup first) is right, and CP4 is that card written out | §1.3, CP4 |
| F9 `dv0.py ab old new` | switch.md G0 | never run old against new; its set (`tests/bench/*.va`, `wide`, `inst`) has no card-only code, no noise and no sparse Jacobian | CP4 adds the model |

### 1.2 Per fixture: text, build, library

New device under the OSDI host (`lib/osdi_dyn.zig`, the `--emit-osdi` line: `zig build-lib
-dynamic -Ofast -lc -fllvm -fstrip`, modules `contract`, `std_kernels`, `gompute_math`, `dyn`),
whole build, cold private cache. Old figures in brackets where built. Text is each driver's
`--emit-zig` output. `Model`/`Instance` are the bytes the new device's own K6 assertion lays out.

| Fixture | New text B (lines) | Old text B | Build wall s | Peak RSS MB | Library B (`.text`) | `Model` / `Instance` B |
|---|---|---|---|---|---|---|
| `tests/bench/diode.va` | 7,944 (199) | 41,669 | 0.18 [0.17] | 126 [120] | 18,288 [17,504] | 40 / 8 |
| `ch09/limit_newton_convergence.va` ($limit) | 10,352 (262) | 45,746 | 0.18 | 125 | 15,840 | 8 / 16 |
| `combined/noise_and_analysis.va` | 11,795 (286) | 45,140 | 0.17 | 124 | 13,760 | 16 / 8 |
| `ch04/laplace_ac_response.va` (8 filters) | 27,523 (504) | 96,263 | 0.40 | 134 | 35,896 | 8 / 192 |
| `exhaustive/absdelay.va` (7 sites) | 26,844 (503) | 97,012 | 2.13 | 183 | **350,896** | 8 / **114,824** |
| `ch05/many_timers_instance_defaults.va` (80 timers) | 209,722 (3,649) | 392,149 | 0.98 | 191 | 113,360 | 8 / 2,584 |
| `ch05/nested_ifs_500.va` | 727,739 (5,147) | 104,595 | 0.24 | 149 | 11,456 | 8 / 8 |
| instance array, 256 leaves (the 4,097 fixture scaled) | 503,973 (10,426) | 552,556 | 0.29 | 145 | 28,968 | 2,056 / 8 |
| instance array, 1,024 leaves | 2,046,071 (41,306) | 2,127,121 | 1.01 | 242 | 75,384 | 8,200 / 8 |
| the same under the differential host (`tests/differential/codegen/dyn.zig`, which also compiles `say`) | 2,046,071 | — | **8.88** | **614** | 755,776 | — |
| `ch06/generate_loop_4097_instances.va` | 8,282,459 (164,866) | 9,537,131 | 514 (gate log, differential host, shared machine) | 4,277 MiB (gate log; over the 640 MiB budget, so the step fails) | — | 32,784 / 8 |
| EKV 2.6 (`external/VA-Models/code/ekv/vacode/ekv26.va`) | 222,667 (4,175) | 199,463 | 1.17 [0.74] | 218 [158] | 112,392 [83,288] | 664 / 144 |
| PSP103 (`…/psp103/vacode/psp103.va`) | 3,603,298 (54,578) | 1,917,878 | **20.89 [6.50]** | **904 [431]** | **1,222,144 [655,792]** | 7,080 / 8 |

Debug. Analysis only (`-ODebug -fno-emit-bin`) of the whole PSP103 library with the carried host
tables removed: **2.63 s, 154 MB**. So analysis is about one eighth of the ReleaseFast build and
one sixth of its memory: the build cost of a large device is LLVM's, and scales with the code
handed to it, not with what Sema reads. A Debug OSDI library could not be built for either real
model: `lib/osdi_dyn.zig` `exportDescriptor` refuses the device at compile time (`device:
osdi_param_fields: 79 parameters, the Model has 80`, §2.3), and the self-hosted backend has no
`ExportOptions.section` for the host's `.init_array` export (the known P8c item).

Shares of the device text (bytes by top-level declaration):

| Device | `core` | `say` | `noiseCore` | `noiseArgs` | tables and the rest |
|---|---|---|---|---|---|
| PSP103 | 31 % | — | 31 % | 31 % | 7 % (`decl_meta` 4 %) |
| EKV 2.6 | 28 % | — | 27 % | 27 % | 18 % |
| `generate_loop_4097_instances` | 24 % | 54 % | — | — | `say_sites` 16 %, `Model` and the OSDI tables 6 % |
| `nested_ifs_500`, `sequential_ifs_10000`, `genvar_loop_*` | 50 % | 50 % | — | — | — |
| **corpus** (1,892 devices, 33.9 MB; median 7,543 B, p90 14,895 B) | 23.8 % | **34.8 %** | 0.2 % | 0.1 % | `say_sites` 7.4 %, `osdi_entries` 6.0 %, the rest 27.7 % |

The 14 largest devices are 49.2 % of the corpus's text; the two largest
(`generate_loop_4097_instances` 8.28 MB, `sequential_ifs_10000` 4.15 MB) are 36.7 %.

### 1.3 Speed: old against new, the first such numbers

`tools/bench/osdi_host.zig` (one transient iterate = `eval` + `load_spice_rhs_tran` +
`load_jacobian_tran`), each library run 20 times interleaved at four stack offsets on a loaded
machine; the minimum is reported (the medians are 1.2-1.9× the minima and rank the same way).
Checksums were the same in all 20 runs of each library.

| Device | Entries old → new | OSDI parameters old → new | Host instance B old → new | Iterate ns old → new | `eval` ns old → new | rhs / jac load ns old → new |
|---|---|---|---|---|---|---|
| diode (new: versioned unit) | 4 → 4 | 9 → 9 | 440 → 392 | 13 → **18** | 8 → **13** | 5 / 2 → 5 / 3 |
| diode, `--strict-units` | 4 | 9 | 392 | 14 | 9 | 5 / 3 |
| EKV 2.6 | 16 → 16 | 92 → 159 | 2,520 → 2,440 | 368 → **468** | 354 → **449** | 7 / 7 → 7 / 7 |
| PSP103 | **57 → 361** | 917 → 1,761 | 14,760 → 27,512 | 1,294 → **2,562** | 1,218 → **2,213** | 29 / 20 → **160 / 136** |

Other new devices, for scale: laplace 61 ns eval, absdelay 41, limit 15, 80 timers 254,
1,024-instance array 607.

### 1.4 The compiles used

25 device compiles (three failed: the Debug EKV build refused by the host, §2.3; a planner error
in a text rewrite; a wrong command template) and one build of `osdi_host`. In order: diode new;
EKV Debug analysis (refused); EKV new; PSP103 `setup` part analysis; PSP103 new whole; EKV old;
diode old; EKV with CP7's rewrite; PSP103 with it (planner error); PSP103 old (wrong template);
256 instances; 1,024 instances; the same with dead stores removed; `nested_ifs_500`; the same
with dead stores removed; limit; laplace; absdelay; noise; timers; PSP103 old whole; diode
`--strict-units`; 1,024 instances under the differential host; the same with dead stores removed;
PSP103 Debug analysis without the carried tables.

---

## 2. Findings

Ranked by expected gain per unit of work. "Rule" names the `zig-performance-fundamentals` rule
(or the method's) the emitted code breaks.

### 2.1 Findings that become cards

**F1. The carried Jacobian entry table is dense: n² entries, every one flagged reactive.**
Card CP1.

- Evidence (PSP103, 19 unknowns): `osdi_entries` holds 361 rows, 270 of them `.{ r, c, 2 }`
  (no resistive half) where `jac_pattern | q_pattern` has 94 bits and the old library reports
  57 entries after collapse. The host stamps every entry on every iterate: `load_spice_rhs_tran`
  29 → 160 ns, `load_jacobian_tran` 20 → 136 ns, 247 ns of the 2,562 ns iterate; the simulator
  allocates 361 matrix elements per transistor instead of 57.
  Corpus: 86,847 carried entries where the patterns need 7,108 (8.2 %); `ladder70` 4,900 against
  208 (a ladder is tridiagonal); `vector_port_past_256_unknowns` 66,564 against 772, which is
  80 % of that device's 1.76 MB text. Entry text is 1.79 MB of the corpus's 33.9 MB.
- Root cause (VERIFIED by reading): `src/codegen/zig/host.zig` `genTables` loops
  `for (0..n) |r| for (0..n) |c|` and writes every pair with `entry_react` set. Its doc comment
  states the premise ("`q` always and no `q_pattern`, so every column of every row has a
  reactive half; no `jac_const` or `collapse`"); since then `DeclGen.genFacts` emits `q_pattern`
  and `collapse.zig` emits `collapse`/`collapse_full`. `lib/osdi_dyn/tables.zig`
  `derived_entries` (what the host computes for a device that carries no table, and what the
  old device gets) is `jac_pattern | q_pattern`, plus `ac_dyn_slots`, less each collapsed
  short's flow row and column. A device with no charge site still declares `q` with no
  `q_pattern`, so even the derived table is dense for it (the open P13b item).
- Why no test saw it: carried against derived is compared only by `Tables(D).literal_error`,
  read only in a Debug build of the OSDI library, and no gate builds one for a device with a
  charge site, a collapse or an alias.
- Rule: D2 (existence instead of flags: an entry exists when a pattern bit does), D4/lean
  storage, "no runtime residue" (270 stamps of zero per PSP103 iterate).

**F2. A contribution written more than once defeats the static noise factor, so the body is
re-run once per generator.** Card CP2.

- Evidence (PSP103 `noisePsd`, generated): `const base = noiseCore(…, 4294967295); const args =
  noiseArgs(…);` then for 16 of 17 rows `const hot = noiseCore(S, xs, model, inst, sim, <call>);
  const coeff = (hot.r1.sub(base.r1)).val();`: 17 runs of `noiseCore` and one of `noiseArgs`,
  each the whole body (16,497 lines). `lib/osdi_dyn/load.zig` `loadNoise` calls `D.noisePsd` on
  every frequency point. The old device runs one pruned noise unit and writes `.coeff = -1` /
  `.coeff = 1` as constants.
  Every one of those rows is a plain `I(a, b) <+ white_noise(…)` or `flicker_noise(…)`
  (`PSP103_module.include:1901-1914`): the factor is ±1.
- Root cause (VERIFIED by reading): `src/codegen/zig/noise.zig` `additiveSign` starts from
  `assignedValue(air, slot)`, which returns null "when zero or more than one write it". A branch
  with two `<+` statements has two assigns to its `resist` slot, so `rowSign` is null and
  `genCoeff` falls back to the hot/base probe. Only PSP103's `I(NOII)` (one statement) resolves.
- Cost: build (`noiseCore` is one of three bodies LLVM compiles, and exists only for the probe),
  text (31 % of PSP103, 27 % of EKV 2.6), run time (18 body evaluations per `load_noise` call
  where one suffices).
- Rule: A2 (the decision is static: lift it out of the run), "dispatch per batch, never per
  element", no runtime residue.

**F3. Nothing is hoisted: every evaluation recomputes the card.** Card CP4 (rest.md P13d's first
item, made unconditional).

- Evidence: in PSP103's `core`, 1,251 of 1,774 slots are declared `F.zOf(S, 0x0)` (no unknown
  reaches them: geometry and temperature scaling); EKV 2.6: 90 of 294. The old device's `core`
  unit for PSP103 is 349 KB against the new `core`'s 1,104 KB, and its `Model` carries `su:
  Setup` filled once by `setup`. Measured against the old device: PSP103 `eval` 1.82×, build
  3.2×, RSS 2.1×, library 1.86×; EKV 2.6 `eval` 1.27×, build 1.58×.
  The card-only part is emitted three times (`core`, `noiseCore`, `noiseArgs`) and compiled by
  LLVM three times, at full optimization, although it runs once per card.
- Root cause: by decision (switch.md Q4, "F9's measurement rules it"). `src/Air/Setup.zig`
  `invariance` already computes the set (`invariant`, `placeable`); `src/codegen/zig/limit.zig`
  already calls it. Nothing emits `Setup`/`setup`/`setup_simparams`; every host calls `D.setup`
  when declared (`lib/osdi_dyn/setup.zig`, `tests/differential/codegen/dyn.zig:290`,
  `lib/std/sim/bench/{run,mixed,vpi}.zig`).
- Rule: the working order's step 1 (the hot loop is the host's Newton loop; card arithmetic is
  outside it), A2, M1 (compute by lifetime).

**F4. Every body but `core` keeps every assignment and every branch of `core`.** Card CP3.

- Evidence (`limit_newton_convergence.va`, generated `say`, 39 lines): the whole limiter, the
  `exp` and the contribution sum are written again, then

  ```zig
  const v47 = (v3).sub(v4);
  const v51 = @as(i64, @intFromBool(M.zCmp(S, .lte, F.zAbs(S, ((v3).sub(v4)).sub(S.con(2e0))), S.con(1e-6))));
  out.put(0, &.{ (v47).val(), (S.con(2e0)).val(), @as(f64, @bitCast(@as(i64, v51))) });
  ```

  which reads `x[0]` and `x[1]` only. In `generate_loop_4097_instances` each of the 4,097
  instances repeats in `say` the four statements of its contribution, and in `core` two `if`s
  with empty bodies and two stores nothing reads:

  ```zig
  { if ((@as(i64, @intFromBool((v684) == (@as(i64, 0)))) != 0)) { } }
  …
  s23959 = F.zTo(S, 0x1, (s23959).add(v23955));
  s4119 = F.zTo(S, 0x0, S.con(1e0));
  ```

- Root cause (VERIFIED by reading): `src/codegen/zig/Liveness.zig` `effect` answers true for
  `.assign`, `.block`, `.loop`, `.cond_br`, `.br`, `.repeat` in every phase, so `markUsed` marks
  every right-hand side and every condition used; `say.genBody` and `noise.genOne` then write
  the whole `mainBody` under that liveness.
- Estimate by a text-level pass that keeps a statement only when a kept statement reads what it
  defines (`scratchpad/cgperf/dce.py`; the same over-approximation the Air pass would compute):
  corpus 33.9 → 26.6 MB (−21.7 %): `core` 7.75 → 2.48 MB, `say` 11.39 → 9.34 MB; median device
  7,544 → 6,819 B. Real models gain little (PSP103 −6 %, EKV 2.6 −12 %): their bodies are live.
- Measured on the pruned text: 1,024 instances under the OSDI host 1.01 → 0.52 s (−49 %),
  242 → 182 MB (−25 %); under the differential host 8.88 → 7.28 s (−18 %), 614 → 541 MB (−12 %);
  `nested_ifs_500` 0.24 → 0.15 s. **The library is byte-identical in all three pairs.**
- Rule: "every pass keeps … " is about what stays; this is the method's lean-storage and
  no-residue commitments applied to text the compiler must parse, analyse and delete.

**F5. Constants reach `add` and `sub` as family values, not through `addC`.** Card CP5.

- Evidence (new diode, `core`): `((v0).mul((((s4).div(s5)).exp()).sub(S.con(1e0)))).add((v3).mul(s4))`.
  The old diode: `((((x.div(S.con(model.su.r[3]))).exp()).addC(-1.0)).scale(model.su.r[0])).add(…)`.
  PSP103's `core` has 2,681 `add`/`sub` with a constant side and 1,574 `mul` with one, in each of
  three bodies.
- Root cause: `Function.genValue`'s `.fadd, .fsub, .fmul, .fdiv` arm always writes
  `(a).op(b)`. The old `src/codegen/device/codegen/render_op.zig` `arithOpen`/`arithClose` has
  the rule and its reason: "With one operand derivative-free, `scale` and `addC` skip the
  zero-lane multiply and add that `.strict` will not fold." `RefSparse.add` computes
  `a.spread(r) + b.spread(r)`, and a lane-free `b` spreads to `@splat(0.0)`: `d + 0.0` is not
  `d` under strict IEEE (−0), so LLVM keeps one packed add per lane group per constant add.
  (`mul` already special-cases a lane-free operand; `a − k` folds; `k − b` keeps `0.0 − d`.)
- Size of the effect on a large strict body: HYPOTHESIS (not measured: the compile budget was
  spent). The command that settles it is CP5's bench row.
- Rule: no runtime residue; C3 (one fewer generic call per constant operand: `S.con` + `add`
  becomes `addC`).

**F6. A versioned unit pays its whole guard box on every evaluation, and loses on the OSDI
host.** Card CP6.

- Evidence: diode `eval` 13 ns versioned, 9 ns under `--strict-units`, 8 ns old (min of 20).
  The assembly of the versioned `eval`: twelve `vucomisd` + `jb`/`jbe` pairs (the generator's
  `&` chain of `u1`s is turned back into branches), eight of them on `Model` fields that no
  evaluation changes, then `call` for `exp`, which the strict build inlines (the fast and the
  strict body are two call sites of one `exp`):

  ```
  3c38: vmovsd 0x28(%rbx),%xmm2        ; model.gmin
  3c41: vucomisd %xmm0,%xmm2
  3c45: jb     3d4c
  …                                     ; ten more compare-and-branch pairs
  3ce3: vdivsd %xmm0,%xmm3,%xmm0
  3ce7: call   4560                    ; exp, not inlined
  ```

  `zig build bench-fast` rates the same diode faster versioned (4.4 against 5.8 ns), on its own
  host with `.math = std_kernels.math`; `lib/osdi_dyn/tables.zig` builds its families with the
  default `gm`.
- Root cause: `DeclGen.genCore` writes every guard of `box()` into `run`, card leaves
  (`.arg`) and unknowns (`.probe`) alike; `box()` concatenates the roots' boxes without removing
  repeats (`x[1]` is tested twice in the text).
- Rule: A2 and "dispatch per batch, never per element" (the card half of the box is per card),
  B4 (a predictable branch is kept, twelve are a cost), and the measurement protocol (the rule
  that chose versioning was measured on one host only).

**F7. Sema work the generator can spare: a comptime call pair per slot, an identity `F.zTo` per
assignment.** Card CP7.

- Evidence: every slot is `var s126: F.zOf(S, 0x0) = F.zTo(S, 0x0, S.con(0.0)); _ = &s126;`
  (PSP103 `core`: 1,774 lines, 17 distinct masks; 12 % of the body's bytes), and every assignment
  is `s86 = F.zTo(S, 0xf, <expr>);` although 74 % of them wrap an expression that already has
  that type (PSP103: 4,165 of 5,591 by a text inference; 12,487 of 16,773 over the three bodies).
- Measured on EKV 2.6 with both rewritten in the text (`transform.py`): 222.7 → 185.6 KB
  (−16.6 %), build 1.17 → 1.01 s (−14 %), RSS 218 → 191 MB (−12 %); `osdi_host` checksum equal,
  `eval` equal within noise (449 against 461 ns min), library 80 B smaller (not byte-identical).
- Bound on a large model: analysis is 2.6 s of PSP103's 20.9 s, so this card cannot buy more
  than about an eighth there. It is cheap, and it is ranked accordingly.
- Root cause: `Function.genInst`'s `.alloc` arm and `realStart`; `Function.widened` (always
  wraps); `TypeText.format`.
- Rule: C3 (keep generic work thin: `zOf` is re-evaluated at every site that names it, the
  comment on `RefSparse.Of` records the 39 % it once cost PSP103).

**F8. `load_noise` recomputes frequency-independent PSD terms on every frequency point.**
Card CP8 (host library, no device text).

- Evidence: `lib/osdi_dyn/load.zig` `loadNoise(ip, _, freq, dens)` calls `D.noisePsd(T.Val,
  self.x, …)` and only then applies `freq`; `contract.PsdTerm` (`white`, `flicker`, `ef`,
  `coeff`) does not depend on `freq`. After CP2 this is one body evaluation per instance per
  frequency point instead of 18; with a cache it is one per operating point.
- Rule: M1 (compute by lifetime), P1 of the method ("dispatch per batch").

**F9. An absdelay device links the standard library's formatting to print one warning.**
Card CP9 (after the switch).

- Evidence: `exhaustive/absdelay.va`: library 350,896 B (`.text` 149,929, `.rodata` 152,236,
  `.tbss` 262,165) and 2.13 s to build, against 35,896 B and 0.40 s for the eight-filter laplace
  device. `strings` finds `warning[W1051]: absdelay …`.
- Root cause: `lib/std/kernels/ops.zig` `zHistThin` calls `std.debug.print` once per site
  (behind a `struct { var warned }`), which pulls `std.Io`'s writer and float formatting into
  every such device.
- Rule: M4 (no `std.debug.print` on a path a host runs), C5 (size), contained failure (a device
  reports through its host, as `vera_status__` does).

### 2.2 Findings recorded without a card

- **Instance arrays and the differential host.** The same 1,024-instance device builds in
  1.01 s / 242 MB under the OSDI host and 8.88 s / 614 MB under `tests/differential/codegen/dyn.zig`,
  which compiles `say` (2,048 `out.put` blocks) and its own per-`Model`-field code (1,024 fields).
  From 1,024 to 4,097 instances the gate's figures (514 s, 4.3 GB) are 58× and 7× for 4× the
  size. Which of the two parts is superlinear was not separated; the command is one build of the
  1,024 device under that host with `say` emptied. CP3 takes 18 % off at 1,024. See §4 Q3.
- **`Core(S)` carries what only one entry reads.** PSP103's has 236 output-variable fields, the
  80-timer device 240 operator fields. Pruning the statements only `opVars` needs would remove
  6 % of PSP103's `core` and 11 % of EKV's; LLVM already drops them where `run` has one caller
  (the OSDI host). Not worth a card.
- **absdelay's `Instance` is 114,824 B** (seven sites × two `[1024]f64`). The capacity is the
  operator's (`hist_len`), and `State` saves two samples per site, not the ring. Left alone.
- **Operator state is one named scalar per site, mirrored in `State`** (80 timers: 324 fields,
  `stateCtl` 30 KB of field-by-field copies). An array per operator kind and one struct copy
  would make the text O(1) per kind. It is text on a stress fixture only, and it renames
  `Instance` fields a host reads by name; not before the switch, and not without a second case.
- **`eval`'s first stamp of each row is `0 + r`** (`res = D.zRowsZero(S); res[k] =
  D.zRow(S, …, res[k].add(m.r0))`): four dead adds in the diode's `eval`. The old device writes
  the same lines, so it is parity, and removing it changes a −0 residual: after the switch, if at
  all.

### 2.3 Side findings (correctness; for the lead to route)

1. **`aliasparam` is missing from `osdi_param_fields`.** `host.zig` `genParams` walks
   `Device.params` only; `DeclGen.genModel` also writes one `Model` field per `Device.aliases`
   row. EKV 2.6 (`aliasparam Trise = DTEMP;`): the Debug OSDI build stops with `device:
   osdi_param_fields: 79 parameters, the Model has 80`; the ReleaseFast one builds and has no
   `Trise` parameter, where the old library has it. PSP103 has two such aliases. Folded into CP1
   because CP1's oracle (`literal_error`) cannot run until it is fixed.
2. **No `instance_params`.** The old device lists the parameters marked `(* type = "instance" *)`
   and an OSDI host then offers only those on an instance line; the new device declares none,
   so every parameter is listed twice (EKV 2.6: 159 OSDI parameters against 92; PSP103 1,761
   against 917). No conformance fixture uses the attribute, so `codegen.decls` has no line for
   it. Question for the lead: does Sema carry the attribute to `Air.Device.params` (`grep -n
   '"instance"' src/Sema`)? If not, this is a Sema card before it is a codegen one.
3. **`lane-b`'s last `diff-codegen` failed its RSS budget** (`4277 MiB > 640 MiB`) on the
   4,097-instance fixture's batch; see §2.2 and §4 Q3.

---

## 3. Task cards

Order: gain per unit of work. Every card but CP8 and CP9 changes device text, so it lands
**before G0** (g0 records the device that ships); CP8 changes no device text and can land any
time; CP9 waits for the switch (it edits a kernel the old pipeline's oracle shares).

| Card | What | Size | Build time / RSS | Run time, data | Lists that move | When |
|---|---|---|---|---|---|---|
| CP1 | host tables from the patterns; `q` family only with a charge site; aliases | M | corpus text −4.8 % | PSP103 entries 361 → ≤ 94, loads −220 ns per iterate; corpus entries 12× fewer | `codegen.decls` −5 | before G0 |
| CP2 | static noise factor on a branch contributed to twice | S | PSP103 text −31 %, one of three bodies no longer compiled | `noisePsd` 18 → 1 body run | none | before G0 |
| CP3 | slot liveness (a: second bodies, b: `core`) | M + M | corpus text −21.7 %; 1,024 instances −49 % build, −25 % RSS (OSDI), −18 % / −12 % (differential host) | none (library byte-identical) | none | before G0 |
| CP4 | `Setup`/`setup`/`setup_simparams` | L | PSP103 toward the old 6.5 s / 431 MB (20.9 s / 904 MB today) | PSP103 `eval` 2,213 → about 1,218 ns; EKV 449 → about 354 ns | `codegen.decls` −3 | before G0 |
| CP5 | `addC`/`scale` for a lane-free operand | S | PSP103 text −3 % | one packed add less per constant add (size unmeasured) | none | before G0 |
| CP6 | versioned unit: card guards in `setup`; `dv0.py versions` | S | — | diode `eval` 13 → about 10-11 ns | none | before G0 |
| CP7 | per-mask aliases; identity `F.zTo` dropped | S | EKV −14 % build, −12 % RSS, −17 % text | none | none | before G0 |
| CP8 | OSDI host caches the PSD terms per operating point | S | — | noise sweep: one `noisePsd` per instance, not one per frequency | none (no device text) | any time |
| CP9 | W1051 without `std.debug.print` | S | absdelay device 2.13 → about 0.5 s | library 351 → about 45 KB | `comp.rulings` only if the text's digits move | after the switch |

Common to every card that changes device text:

- **Numbers do not move.** `diff-codegen` stays bit for bit with no new `codegen.xfail` or
  `codegen.rulings` line; a line that appears is the card's bug, never a ruling.
- **Determinism.** Nothing a card emits may follow a hash map's order. The check is the
  existing one: `vera-next --emit-zig` twice gives the same bytes, and `test-link-jobs` (1 job
  against N) stays green.
- **What moves besides the device:** the text expectations of `src/codegen/test.zig` (72
  `expect` lines; each card names the ones it changes), `tests/codegen_probe_device.zig`'s
  build, one cold `diff-codegen` (the library cache keys on the device bytes) and one cold
  device memo of `diff-digital-device`. `comp.xfail`, `lower.xfail` and the digital lists do not
  read analog device text.
- **Commands.** `tools/build-slot.sh W check`, `tools/build-slot.sh W test-codegen`, then
  `tools/build-slot.sh W diff-codegen -Dcodegen-filter='<filter>'`, then `tools/gate.sh W` once.
  Speed: `flock ~/.cache/vera-heavy.1.lock nix develop -c python3 -I tools/bench/dv0.py ab
  <vera-next before> <vera-next after> a.tsv b.tsv`, then `dv0.py gate a.tsv b.tsv`.
- **Text delta check** (cheap, no `zig`): emit every fixture with the binary before and after
  and compare by declaration, e.g. `for f in $(find -L tests/conformance/tests -name '*.va'); do
  vera-next --emit-zig -I tests/conformance/tests/include -o new/$(echo $f | tr / _).zig $f;
  done`, then `diff -rq old new`. Each card says which declarations may differ.

### CP1. Host tables from the patterns: sparse `osdi_entries`, the `q` family only with a charge site, aliases in the parameter tables

- **Size** M (three small edits and one oracle). **Depends on** nothing. **Skill** `api-design`.
  **Clears** five `codegen.decls` lines (`q`, `evalQ`, `n_q`, `q_stamps`, `q_site_pattern`:
  switch.md Q6, decided, not done) and side finding §2.3.1.
- **Root cause (VERIFIED).** §2.1 F1 and §2.3.1: `src/codegen/zig/host.zig` `genTables` writes
  n² entries with the reactive flag; `genParams`, `recordName`, `recordFlags` and `kindOf` walk
  `Device.params` only; `DeclGen.genEntries` writes `q` and `evalQ`, and `DeclGen.genTables`
  writes `n_q`, `q_site_pattern` and `q_stamps`, whether or not `Device.charge_sites` is empty.
- **Edit.**
  1. `DeclGen.genTables` and `DeclGen.genEntries`: write `n_q`, `q_site_pattern`, `q_stamps`,
     `q` and `evalQ` only when `d.charge_sites.len != 0` (`genFacts` already writes `q_rows` and
     `q_pattern` only then). Delete the five `codegen.decls` lines in the same commit.
  2. `host.zig` `genTables(dg, w, p)`: the rule of `lib/osdi_dyn/tables.zig` `derived_entries`,
     from the tables this backend already holds:

     ```
     has_q     = d.charge_sites.len != 0
     q_row(r)  = OR of dg.live.mask(charge_sites.slot[s.site]) over p.q with s.row == r   (genFacts' q_pattern row)
     short(u)  = u is the flow_u of a dg.collapse_pairs row                             (tables.zig shortFlow)
     dyn(r, c) = r * n + c is an ac_dyn_slots entry                                     (the predicate genAcDyn writes its list with: factor it out)
     for r in 0..n, not short(r):  for c in 0..n, not short(c):
         resist = bit(p.row(r), c) or dyn(r, c)
         react  = (has_q and bit(q_row(r), c)) or dyn(r, c)
         if (resist or react) write .{ r, c, @intFromBool(resist) | @as(u16, @intFromBool(react)) << 1 }
     ```

     Replace the function's doc comment (its premise is stale) and assert `entries <= n * n`.
     When `jac_const` is ever emitted (rest.md P13d), its entries join here: say so in the comment.
  3. `host.zig` `genParams`: the records are every `Device.params` row, then every
     `Device.aliases` row (the order `DeclGen.genModel` writes `Model`'s fields in): `np =
     d.params.len + d.aliases.len`; an alias's field and C name are its own name, its kind its
     original's (`d.params.items(.ty)[@backingInt(alias.param)]`, as `genModel` types the field).
  4. The corpus oracle. `lib/osdi_dyn.zig`: `pub const tables = @import("osdi_dyn/tables.zig");`.
     `tests/differential/codegen.zig` `buildOne`: add module `osdi_dyn` (root
     `lib/osdi_dyn.zig`, deps `contract`; it sits in `lib/`, so `cache_dirs_max` still holds) to
     `dyn`'s deps. `tests/differential/codegen/dyn.zig`: beside `cg_<n>_site`, export
     `cg_<n>_literal` returning `?[*:0]const u8`: `comptime` `Tables(D).literal_error` when `D`
     declares `osdi_entries` or `osdi_param_fields`, else null. `codegen.zig`: read it after
     loading the library; a non-null text is the fixture's disagreement (`carried host table:
     <text>`), reported like any other.
- **Expected effect.** PSP103: entries 361 → at most 94 (the old library has 57), so
  `load_spice_rhs_tran` + `load_jacobian_tran` 296 → about 49-80 ns per iterate (the old device's
  49 ns at 57 entries; the two loads are linear in the entries): about −220 ns of 2,562 (−9 %),
  and the simulator's matrix holds a quarter of the elements per instance; the host's instance
  (27,512 B) shrinks with them (the old one is 14,760 B at 57 entries). Corpus: 86,847 entries → 7,108; entry text 1.79 MB → about 0.15 MB
  (−4.8 % of all device text; `vector_port_past_256_unknowns` 1.76 MB → about 0.37 MB).
- **Oracle.** `literal_error` over every built fixture (new, above): the host's own derivation,
  written independently of `host.zig`. `diff-codegen`'s `Decls` (the five names gone on both
  sides alike). `tools/bench/dv0.py`'s checksum covers the descriptor's sizes.
- **Red first.** Land step 4 alone first: it must fail by name on every fixture with an
  `aliasparam` (`osdi_param_fields: N parameters, the Model has N+1`: seen on EKV 2.6), on every
  fixture with a charge site whose `jac_pattern | q_pattern` is not all ones (`osdi_entries: X
  entries, the patterns give Y`: HYPOTHESIS for the message, VERIFIED for the counts, §2.1 F1)
  and on every `collapse` fixture. Then steps 1-3 turn each green. Plant after: drop the
  `short(c)` test → the collapse fixtures go red.
- **Commands.** `test-codegen`; `diff-codegen -Dcodegen-filter='ladder70|vector_port|collapse|alias|ch05_analog'`;
  `dv0.py ab` (iterate ns of `wide*` and `inst62` must not rise; `osdi_bytes` falls).
- **Traps.** `src/codegen/test.zig:238` expects `pub const n_q: usize = 1;` (a charge fixture:
  unchanged) but any test that greps `n_q: usize = 0` or `pub fn q(` on a charge-free device
  changes. `tests/host/*_host.zig` that call `D.q` or `D.evalQ` unconditionally on a charge-free
  new device (`-Dnext` rows) need `@hasDecl`, as they already have for the old device. ESPice's
  eight `@hasDecl(D, "q")` sites then take the charge-free path, which is the old device's.
  Text delta: `osdi_*`, `q`, `evalQ`, `n_q`, `q_stamps`, `q_site_pattern` only.

### CP2. The static noise factor survives a branch contributed to twice

- **Size** S. **Depends on** nothing. **Skill** `spice-engine`.
- **Root cause (VERIFIED).** §2.1 F2: `src/codegen/zig/noise.zig` `additiveSign` →
  `assignedValue` is null for a slot with more than one `.assign`.
- **Edit** (`noise.zig` only).
  1. `additiveSign(dg, reach, slot, gen)`: walk every `.assign` whose `lhs` is `slot` (set
     `visiting[slot]` first, as today). Each must be an accumulation: its `rhs` is
     `fadd(load(slot), t)`, `fadd(t, load(slot))` or `fsub(load(slot), t)` (a small
     `accumulates(air, rhs, slot)` here; `Function.isLoadOf` shows the `load` test). Any other write (a
     reset, a `select`) → return null, the probe stays. Fold `combineSign` over
     `signOf(air, reach, rhs, gen, visiting)` of each: exactly one write may carry the call
     (`.absent` for the rest; two carriers give `.complex`, which is the correlated or doubled
     case and keeps the probe). Keep `assignedValue` for its other callers (`.load` in `signOf`).
  2. `genEntries`: write `NoiseCore` and `noiseCore` only when something names them: a row
     whose `rowSign` is null (`psd_base_used`, `ac_base_used`), or `!has_args` (the arguments
     are then read from `base`). Today an unread `base` is already not written.
- **Why the value is the same.** The probe computes `(0 + 1) − 0` on these rows: exactly ±1. A
  skipped conditional contribution keeps `g<k>a = 0`, so the PSD is 0 either way; the `coeff`
  field itself then reads ±1 where the probe read 0, which is what the old device writes
  (`.coeff = -1` constants in its `noisePsd`).
- **Expected effect.** PSP103: 16 of 17 rows become constants, `noisePsd` runs one body
  (`noiseArgs`) instead of 18, and `noiseCore` (1,101 KB of text, one of the three bodies LLVM
  compiles) is neither written nor compiled: text 3.60 → 2.50 MB (−31 %); build and RSS fall by
  that body's share (ESTIMATE: 20.9 s → 14-16 s; the lane-free noise bodies are cheaper per line
  than `core`; settle with `dv0.py` on PSP103, CP4's bench row). EKV 2.6: both generators
  constant, text −27 %.
- **Oracle.** `diff-codegen -Dcodegen-filter='noise|ac_stim'` (the harness compares
  `D.noisePsd` with the old device's, whose factors are folded constants);
  `tests/host/noise_psd_host.zig`.
- **Red first.** A `src/codegen/test.zig` case: `I(a,b) <+ V(a,b)/r; I(a,b) <+
  white_noise(4*`P_K*$temperature/r, "th");` must emit `const coeff: f64 = 1e0;` and no
  `noiseCore(`: red today (it emits `const hot = noiseCore(`). Plants: `x = white_noise(1,"n");
  I(a,b) <+ x; I(a,b) <+ x;` must keep the probe (two carriers); a branch reset between the two
  statements must keep it.
- **Traps.** If a noise fixture's `coeff` differs from the old device's in a point where the
  contribution is skipped, compare against the old device's text before touching the list: the
  old constant is the reference. Text delta: `noisePsd`, `acStim`, `NoiseCore`, `noiseCore`.

### CP3. Slot liveness: a store is written when its slot is read

Two commits, same machinery. CP3a prunes the second bodies (a wrong prune is a loud
display-record or PSD mismatch); CP3b prunes `core`, where a wrong prune is a silent stale
number, so it lands with a paired assertion.

- **Size** M + M. **Depends on** nothing (`say.plan` and `noise.plan` already pass their roots).
  **Skill** `compiler-construction`.
- **Root cause (VERIFIED).** §2.1 F4: `Liveness.effect` makes every `.assign` and every control
  instruction a root in every phase.
- **Edit, CP3a.**
  1. `src/codegen/zig/Liveness.zig`: two new columns, written by `init`:

     ```zig
     /// Per instruction: the statement is written. An `assign` when its slot is read; a
     /// `cond_br`, `block` or `loop` when a statement inside it is; a `br` or `repeat` when the
     /// construct it leaves is; `ret`, a path latch and an effect call always.
     kept: []bool,
     /// Per `alloc`: a used `load` reads the slot, or a root names it (a phase output).
     slot_read: []bool,
     ```

     Replace the `while (l.markUsed(...))` loop by one fixpoint (every rule only sets bits):
     - a value's operands are used when the value is used, or when it is a kept statement or a
       root (today's `markUsed` with `kept[i]` where it says `effect(...)`);
     - `slot_read[s]` when a used `load` reads `s`, when `opts.roots[s]` (a root on an `alloc`
       means "this slot is an output": `noise.plan` already roots the resist slots that way), or
       when `s` is not a scalar real or integer (`opts.ip` gives the type: an array, a string;
       and every slot of `opts.arrays`): those are never pruned;
     - `kept`: `.assign` when `slot_read[lhs]`; `.cond_br` when either body holds a kept
       instruction; `.block` when it yields a value that is used, or its body holds a kept
       instruction; `.loop` likewise; `.br` when its block is kept; `.repeat` when its loop is;
       `.ret`, `.path_prev`, `.path_acc` always; `.call` when `effect(air, tag, data)` or
       `opts.roots[i]`.
       "A body holds a kept instruction" tests the body's own instructions only (a nested
       construct is kept exactly when something in it is).
     - When `opts.phase == .core`, seed `kept[i] = effect(...)` and `slot_read = true` for every
       reachable instruction: `core` is written as today (CP3b lifts this).
     Bound each sweep as `markUsed` is today (`assert(sweep <= n)`).
  2. `src/codegen/zig/Function.zig` `genInst`: return at once for an `.alloc` whose slot is not
     read (`!live.slot_read[i]`), and for `.assign`, `.block`, `.loop`, `.cond_br`, `.br`,
     `.repeat` with `!live.kept[i]`. `fallsOnly(body)` becomes "no instruction of `body` is
     kept, or it is one omitted `br`" so an arm that writes nothing is the empty arm the
     `cond_br` arm already handles (`then_empty`/`else_empty`).
  3. `need_label`/`omit_br` (`planFlow`) stay as they are: a kept block keeps every `br` that
     names it, so a written label always has its `break`.
- **Edit, CP3b.**
  1. `DeclGen`: `ret_slot: []bool` (per instruction), set by one helper every `genReturn` uses:
     `pub fn retSlot(dg, w, comptime fmt, args, slot: Air.Inst.Index)` writes the field and
     `assert(dg.live.slot_read[@backingInt(slot)])`. Route through it every slot the return
     names today: `DeclGen.genReturn` (`resist`, `wrote`, `charge_sites.slot`, held slots,
     `limit_slots.slot`, `output_vars.slot`), `limit.genReturn` (`.k<slot>`, `.rj`),
     `ops.genReturn` (`.o<k>s`, `.o<k>p`, `.bound_step`, `.reject_step`), `vpi.genReturn`
     (`.x<k>`, `.pr<j>`, `.px<j>`).
  2. The roots are known only after the plans (`limit.plan`, `ops.plan`, …), which need the
     masks first. So `genFile` keeps `Liveness.init` where it is (masks, `assigned`, and
     today's `used`), and after `random.plan` calls a new `dg.live.prune(air, roots)` that
     reruns the fixpoint with `ret_slot` as roots and the `.core` seed removed. `planFlow` and
     the body follow it.
- **Expected effect.** Corpus text 33.9 → 26.6 MB (−21.7 %; `say` 11.39 → 9.34 MB with CP3a,
  `core` 7.75 → 2.48 MB with CP3b). Build, measured on the pruned text with a byte-identical
  library: 1,024 instances 1.01 → 0.52 s and 242 → 182 MB (OSDI host), 8.88 → 7.28 s and
  614 → 541 MB (differential host); `nested_ifs_500` 0.24 → 0.15 s. On the gate's giant, 18 %
  of 514 s is about 90 s per cold `diff-codegen`. Real models: PSP103 −6 %, EKV 2.6 −12 % text.
- **Oracle.** The library bytes: for `tests/bench/*.va` and the generated `wide`/`inst` models,
  `dv0.py ab` before and after must give equal `osdi_bytes` and checksums (the three pairs
  measured here were byte-identical: pruning a store LLVM already deletes changes no code).
  `diff-codegen` whole (display records at 1,000 points per fixture are `say`'s oracle;
  `noisePsd` is the noise bodies'). CP3b's paired assertion: `retSlot` in the emitter,
  `slot_read` in `Liveness`.
- **Red first.** CP3a: a `src/codegen/test.zig` case on the `$limit` fixture's shape (a
  `$strobe` of `V(p,n)` beside a contribution through `exp`): the `say` text must not contain
  `.exp()`: red today. CP3b: `nested_ifs_500`'s `core` must be under 1 KB (361 KB today).
  Plants: (a) drop `opts.roots` for the display calls → `say` records nothing →
  `diff-codegen` red on every fixture with a check; (b) CP3b: leave `limit.genReturn` on a
  bare `s{d}` print with its slot unrooted → `retSlot`'s assertion must be what catches it in
  `test-codegen`, so first make the assertion fire by unrooting one slot on purpose.
- **Commands.** `test-codegen`; `diff-codegen -Dcodegen-filter='ch09_system_tasks|ch05_analog|ch06_hierarchy'`;
  the text delta check (CP3a: only `say`, `noiseCore`, `noiseArgs` and the display body may
  differ; CP3b: only `core`); then the whole gate.
- **Traps.** A plan that numbers sites by walking calls must not assume a pure call is written
  in `core`: after CP3b a `$table_model` or `ddx` that only a print reads is not. Check every
  `plan` for a read of `live.used` taken before `prune` (`array.plan`, `state.plan`,
  `ops.plan`, `status.plan`, `systf.plan`, `random.plan`) and move the read or the call.
  `Liveness.simReads` must read the pruned columns (a call no longer written reads nothing).
  `Function.canSink`/`reaches` may stay conservative (they stop at any `effect`).
  `genCondAcc` is `core`-only and reads `tags`, not liveness: after CP3b, `condAcc` returns null
  unless the block and every assign of its then-body are kept (it writes each of them). Do not prune array, string or fused slots in this card.

### CP4. `Setup`, `setup`, `setup_simparams`: the card is computed once (rest.md P13d, first item, unconditional)

- **Size** L. **Depends on** CP3b (it reuses the fixpoint: a hoisted value is a leaf of the
  evaluation bodies and a root of `setup`'s). **Skill** `spice-engine`.
  **Clears** three `codegen.decls` lines (`Setup`, `setup`, `setup_simparams`).
- **Why now and not "on a FAIL of F9".** The FAIL is measured (§1.3): PSP103 1.98×, EKV 2.6
  1.27×. F9's own set would not show it: no `tests/bench` or generated model has card-only
  arithmetic. L6's order puts this fact first; this card is that step.
- **Root cause (VERIFIED).** §2.1 F3.
- **Edit.**
  1. `DeclGen.genFile`, after `prune`: `var inv = try Air.Setup.invariance(dg.gpa, dg.air.*,
     dg.ip, &@import("sema").call_facts.table)` (as `limit.zig` calls it). A value is
     **hoisted** when `inv.invariant` and `inv.placeable` are both set for it, its type is real
     or integer, and it is neither an `.arg` nor a constant (those are already one load).
  2. `Liveness`: one more input, `leaf: ?[]const bool` (the hoisted values). In an evaluation
     phase a used leaf's operands are not marked used and a leaf `load` does not make its slot
     read: the body reads the value from `Model`, so everything only hoisted values read falls
     out of `core`, `say` and the noise bodies by CP3's rules. The **frontier** is every
     hoisted value some evaluation body still uses after that; number it in instruction order,
     reals `su.r[k]`, integers `su.i[k]`. A fourth phase, `.setup`, has the frontier as its
     roots, no leaves, and keeps a statement by CP3's rules.
  3. `Function`: an operand that is a frontier value renders `S.con(model.su.r[k])` (real) or
     `model.su.i[k]` (integer) and sets `uses.model`. The `.setup` body writes, after each
     frontier value's own statement, `model.su.r[k] = (v<i>).val();` (or `.i[k] = v<i>;`).
  4. `DeclGen.genModel`: when the frontier is not empty, `Model` gains `su: Setup = .{}` and
     the old device's `su_ok` field (copy its declaration and its two uses: `setup` sets it,
     `core` asserts it under `std.debug.runtime_safety and contract.validating`), before
     `given__`; `lay(.model, 8 * (n_r + n_i))` and a `layTerm` for `su_ok`.
     Emit `pub const Setup = struct { r: [n_r]f64 = @splat(nan), i: [n_i]i64 = @splat(0) };`
     (each array only when non-empty), `pub const setup_simparams` (the name of every
     `$simparam` call that is hoisted, in instruction order) and
     `pub fn setup(comptime S: type, model: *Model) void` with `@setFloatMode(.strict)`.
     Every host already calls it when declared (`lib/osdi_dyn/setup.zig`,
     `tests/differential/codegen/dyn.zig:290`, `lib/std/sim/bench/{run,mixed,vpi}.zig`).
  5. `tools/bench/gen_models.py`: a third kind, `card N`: `N` parameters, `N` chained card-only
     stages with one `exp` every eighth, and one stage that reads `V(a)`. `dv0.py`'s `GENERATED`
     gains `card256`. EKV 2.6 and PSP103 (`tests/conformance/external/VA-Models`) are rows too:
     without the checkout a row reads `absent` and the gate compares that word by name, as it
     does `refused`, so a baseline taken with the models fails a run without them.
- **Expected effect.** PSP103: 1,251 of 1,774 slots leave each evaluation body. Text: three
  bodies × 1.10 MB × 0.30 + one `setup` of about 0.77 MB + 0.3 MB of tables ≈ 2.1 MB (3.60 MB
  today, old 1.92 MB). Build, RSS and library toward the old device's 6.5 s / 431 MB / 0.66 MB
  (it compiles the same three slices and one `setup`); `eval` toward its 1,218 ns (2,213 today).
  EKV 2.6: 90 of 294 slots; `eval` 449 → about 354 ns. With CP2 the PSP103 text is about 1.4 MB.
- **Oracle.** The old device hoists the same set (`src/codegen/device/codegen/setup.zig`), and
  `diff-codegen` compares rows, Jacobians, charges, PSDs and display records after `derive` and
  `setup` on both. `codegen.decls`: the three lines go; `setup_simparams` is compared by value.
  Bench: `dv0.py ab old new` on `card256`, EKV 2.6 and PSP103: `iter_ns_min` new/old ≤ 1.0.
  Probe: `tests/codegen_probe_device.zig` gains `probe_card_eval` over a two-line fixture
  `I(a) <+ exp(p1) * exp(V(a));` with `// expect: probe_card_eval calls<=1` (the source makes
  one transcendental call per evaluation; `exp(p1)` is the card's).
- **Red first.** The probe row is red today (`calls` is 2). `dv0.py gate` on `card256` against
  the old device's row fails today. Plant: mark a value under a varying `if` hoisted (ignore
  `placeable`) → `diff-codegen` red on `ch05_analog_behavior` conditionals.
- **Traps.** `setup`'s family is the host's value family; it must compute as `eval`'s does
  (same `S.con`, same kernels): write its statements with the same `Function` code, never a
  second renderer. A hoisted value that reads `Model.temperature__` or a `calls.host_params`
  field is fine (hosts rerun `setup` after writing them: `lib/contract/host_fields.zig`); one
  that reads `inst` or `sim` is not hoisted by `Air.Setup` (verify with a held-variable fixture),
  nor is a value inside a loop whose body is not hoisted whole (`placeable`; verify with a
  `for` over a `genvar` and one over a variable).
  A versioned unit's fast body then reads card values computed strictly, as the old device's
  does: its points inside the box stay within `diff-codegen`'s ulp bound, not bit for bit with
  today's fast body. `checkCard`/`checkRange`/`derive` are untouched. A device with an empty frontier declares
  none of the three (as the old one). Serialize with CP3b and CP6 in `DeclGen.zig`. The split
  build (`link.File`, devices over 768 KB) can later build `setup` as its own self-hosted piece
  as the old `.osdi` flush does (`coldSelfHosted`): not in this card.

### CP5. One-sided arithmetic as the old device spells it: `addC` and `scale`

- **Size** S. **Depends on** nothing (same arm of `genValue` as nothing else). **Skill** `zig`.
- **Root cause (VERIFIED).** §2.1 F5. The rule and its reason are in
  `src/codegen/device/codegen/render_op.zig` (`Form`, `arithOpen`, `arithClose`, `writeConst`,
  `writeNegConst`).
- **Edit.** `src/codegen/zig/Function.zig` `genValue`, the `.fadd, .fsub, .fmul` prong (`.fdiv`
  stays `div`: `a * (1/k)` is not `a / k`). With `la`/`lb` = the operand's
  `f.dg.live.maskOf(...).isZero()`:

  | Case | Emit |
  |---|---|
  | `lb` (also when both are lane-free) | `(a).addC(k)`, `(a).scale(k)`; `a - k` is `(a).addC(-k)` |
  | `la` only | `(b).addC(k)`, `(b).scale(k)`; `k - b` is `(b).neg().addC(k)` |
  | neither | as today |

  `k` is an `f64`: a float or integer constant as its literal (`Real`; for `a - k` the negated
  literal, never a `-( )` wrapper), a real `.arg` as `model.<name>`, anything else as
  `(<real operand>).val()`, negated as `-((…).val())`: `writeConst` and `writeNegConst` of the
  old file. `sinkable` and `sinkReader` are unchanged: the operand that stays a family value is
  rendered through `f.real` as today.
- **Why the numbers are the old device's.** Values: `a + k`, `a + (−k)`, `k·a` are the same
  IEEE operations with operands swapped. Lanes: `scale` is the product `mul` already computes
  for a lane-free operand; `addC` copies the lanes where `add` computes `d + 0.0`, which
  differs only for a −0 lane, and there the old device (the oracle) has `addC`.
- **Expected effect.** Text: PSP103 has 4,255 such sites per body; each loses `S.con(` … `)`
  (about 8 B) and one generic call: about −100 KB and that many fewer instantiation lookups.
  Run time: one packed add per lane-carrying constant add in a strict body is no longer
  emitted (HYPOTHESIS for the size on PSP103; the diode's `eval` shows the form). The bench row
  below settles it.
- **Oracle.** `diff-codegen` whole (bit for bit against the device that already spells it so).
  `dv0.py ab` before/after: no device slower, checksums equal. Probe: `tools/asm_probe.py`
  gains a metric `fadd` (instructions `vaddsd`, `vaddpd`, `vsubsd`, `vsubpd`), with selftest
  rows; `tests/bench/addc.va` is `I(a) <+ V(a) + 1.0;` and `tests/codegen_probe_device.zig`
  gains `probe_addc_eval` with `// expect: probe_addc_eval fadd<=5`. The bound from the source,
  one unknown, strict: the value add `x + 1.0` (1), the contribution's accumulation `0 + t`
  (value and lane: 2), the row stamp `0 + r` (value and lane: 2). The lane add of the constant
  is the sixth, and must be gone.
- **Red first.** The probe row (6 today). `asm_probe.py selftest`: a body with two `vaddpd`
  must fail `fadd<=1`.
- **Traps.** `src/codegen/test.zig:576-577` (K5's text) names `F.zTo(S, 0x3, …)` forms around
  an `add`: re-read after the change. CP7's exactness rule must know `addC`/`scale`/`neg` keep
  the operand's type. `zPowK` already takes `.val()` of a lane-free exponent the same way.

### CP6. A versioned unit checks the card once, and the rule that versions is measured on the host that ships

- **Size** S. **Depends on** CP4 (the card's half needs `setup`). **Skill** `spice-engine`.
- **Root cause (VERIFIED).** §2.1 F6: `DeclGen.genCore` writes all of `box()` into `run`.
- **Edit.**
  1. `DeclGen.box`: drop a guard equal to an earlier one (same leaf kind, index and interval).
  2. `DeclGen.genCore`: split the guards by `g.leaf`. `.probe` guards stay in `run`. `.arg`
     guards move to `setup`: `Setup` gains `box: u1 = 0`, `setup` ends with `model.su.box =
     zIn(model.p, …) & …;`, and `run` tests `(model.su.box & zIn(x[u], …) & …) != 0`. A
     versioned unit with card guards therefore always declares the `Setup` trio, even with an
     empty frontier.
  3. `tools/bench/dv0.py`: a mode `versions VERA_NEXT OUT.tsv`: each `tests/bench/*.va` built
     twice (default and `--strict-units`), interleaved as `ab` does; `gate` fails a device
     whose versioned `eval_ns_min` is above its strict one by more than the tolerance.
- **Expected effect.** Diode: the entry check falls from twelve compare-and-branch pairs to
  four and one byte test; `eval` 13 → about 10-11 ns (strict 9, old 8). The `exp` call that
  versioning leaves out of line remains, so the versioned unit may still lose on this host:
  step 3 is what says so by name, and §4 Q2 is the decision it feeds.
- **Oracle.** `diff-codegen`'s versioned run (points inside the box within the ulp bound,
  outside bit for bit: unchanged). `dv0.py versions`. Probe: a second export in
  `tests/codegen_probe_device.zig` over the versioned diode,
  `// expect: probe_diode_fast_eval branches<=5` (two unknowns × two bounds, and the card bit).
- **Red first.** The probe row (12 or more today); `dv0.py versions` fails on `diode` today
  (13 against 9 ns).
- **Traps.** A host that writes a card field and does not call `setup` again would keep a stale
  `box`: the contract already requires the call (`lib/contract/validate.zig`, the order
  comment), and `su_ok` asserts it in safe builds. `bench-fast` (its own host) must stay green.

### CP7. One alias per mask, and no `F.zTo` around a value that already has the type

- **Size** S. **Depends on** CP3, CP4, CP5 (it rewrites the lines they touch; last in
  `Function.zig`). **Skill** `zig`.
- **Root cause (VERIFIED).** §2.1 F7.
- **Edit.**
  1. Aliases. `Function` collects the masks it writes a type or a zero for (`masks:
     std.AutoArrayHashMapUnmanaged`, keyed by the mask's words; insertion order is first use,
     which is deterministic). `TypeText.format` writes `T_<hex>` and `realStart`'s zero
     `Z_<hex>`; the caller that wraps the body (`DeclGen.genCore`, `say.genEntries`,
     `emit.genEntries`, `noise.genEntries`, `genDerive`/`genCheckCard` where they use `S`)
     prepends, per mask in ascending order, `const T_f = F.zOf(S, 0xf); const Z_f: T_f =
     F.zTo(S, 0xf, S.con(0.0)); _ = &Z_f;`. `Core(S)`'s field types stay spelled out.
  2. Identity wraps. `DeclGen.exact: []bool`, filled once in `planFlow` in instruction order: an
     instruction's rendered Zig type is exactly `F.zOf(S, live.mask(i))` when it is a `.probe`,
     a real `.arg`, a `.load` of a scalar real slot, `.fadd/.fsub/.fmul/.fdiv` and the unary
     family methods (`.fneg, .exp, .sin, .cos, .tanh, .sinh, .cosh, .atan, .expm1`) over exact
     operands, a `.select` or a value `.block` (both are written with their type), `.if_cast`,
     `.opt_barrier` over an exact operand, and every form written through `kernel` (`F.zLu`
     returns the mask's type). Everything else (a `.call`, `.pow`, `.sqrt/.ln/.ln1p`, `.fabs`,
     `.dstop`, `.fload`) is not exact until someone proves it. A constant operand is exact with
     mask 0. `Function.widened(to, ref)` writes `f.real(ref)` alone when `ref` is exact and
     `live.maskOf(ref).eql(live.mask(to))`, else the wrap as today.
- **Expected effect.** EKV 2.6, measured on the rewritten text: 222.7 → 185.6 KB, build
  1.17 → 1.01 s, RSS 218 → 191 MB. PSP103: text −10 % (3.60 → 3.24 MB by the same rewrite);
  build by at most the analysis share (2.6 of 20.9 s).
- **Oracle.** Zig's type checker: a wrap dropped where the types differ does not compile
  (`expected type …OfCarried(0xcc0), found …`: the planner's own text rewrite hit exactly this
  on a `ddx` value, which is why a `.call` is not exact), and `diff-codegen` then names the
  fixture ("the new device does not build"). `dv0.py ab`: checksums equal, no device slower
  (EKV: equal checksum, 449 against 461 ns min, inside the spread).
- **Red first.** `src/codegen/test.zig`: the diode's `core` must contain no `F.zTo(S, 0x2, v9)`
  (it does today: `s4 = F.zTo(S, 0x2, v9);`). Plant: call a `.call` exact → a `ddx` fixture
  (`ch04_expressions/ddx*`) fails to build.
- **Traps.** `src/codegen/test.zig:576-577` expect two `F.zTo(S, 0x3, …)` spellings in K5's
  text: both are real widenings or zeros; update to the alias where it applies. An alias name
  must not meet an emitted name: `T_`/`Z_` plus hex is none of `v<i>`, `s<i>`, `o<k>`, `pl<k>`,
  `g<k>a`, `st__`. A mask wider than 64 unknowns prints its long hex: fine.

### CP8. `lib/osdi_dyn`: the PSD terms once per operating point

- **Size** S. **Depends on** nothing; no device text. Either pipeline's device gains.
  **Skill** `api-design`.
- **Root cause (VERIFIED).** §2.1 F8: `lib/osdi_dyn/load.zig` `loadNoise` calls `D.noisePsd`
  per frequency point.
- **Edit.** The host instance (`I` in `lib/osdi_dyn/eval.zig`) gains `psd: [T.gens.len]
  contract.PsdTerm` and `psd_ok: bool = false` when `T.gens.len != 0`. `loadNoise`: `if
  (!self.psd_ok) { self.psd = D.noisePsd(T.Val, self.x, &self.row, &self.inst, self.sim);
  self.psd_ok = true; }` and read `self.psd`. `evaluate` (every `eval`) and the setup path
  (`setup.zig`, where the row is rebuilt) clear `psd_ok`.
- **Expected effect.** A noise sweep of F points costs one `noisePsd` per instance instead of
  F: on PSP103 today 18 body evaluations per point per transistor, one after CP2, none after
  the first point with this card.
- **Oracle.** `lib/osdi_dyn/fixture.zig`'s device counts its `noisePsd` calls: N `load_noise`
  calls at one point → 1; after an `eval` → 2. The OSDI noise decks in ngspice
  (`tools/external_analog.py`, `nix develop .#external`) unchanged.
- **Red first.** The counting test fails today (N).
- **Traps.** `sizeof` the host instance grows by 32 B per generator: `osdi_host`'s
  `instance_bytes` moves, its checksum does not (it mixes the library's numbers, and PSD terms
  are the same). `psd_ok` must be cleared wherever `self.x` or `self.row` is written.

### CP9. W1051 without the standard library's formatter (after the switch)

- **Size** S. **Depends on** the switch (C4: `lib/kernels`' copy goes). **Skill** `zig`.
- **Root cause (VERIFIED).** §2.1 F9: `lib/std/kernels/ops.zig` `zHistThin` →
  `std.debug.print`.
- **Edit.** Format the one line with the contract's own formatter (`contract.formatC`,
  `lib/contract/c_format.zig`, already what a host prints display records with) into a 256-byte
  stack buffer and write it with one `std.posix.write(2, …)`, in a `noinline` function whose
  first statement is `@branchHint(.cold)`. No `std.Io` writer, no lock.
- **Expected effect.** The absdelay library 350,896 → about 40-50 KB and its build 2.13 →
  about 0.5 s (HYPOTHESIS: `strings` and the section sizes say the formatter is the bulk;
  `nm --size-sort` on an unstripped build settles which symbols).
- **Oracle.** The text of W1051 as a golden line in a host test that fills a ring (the message
  must be byte-equal to today's); `dv0.py` gains `absdelay` (a copy of
  `exhaustive/absdelay.va` under `tests/bench/`) and its gate compares `osdi_bytes` with a
  `<=` budget.
- **Red first.** The budget (`osdi_bytes <= 65536`) fails today.
- **Traps.** `contract.formatC` takes `f64` arguments and a C format: `%d` of the sample count
  goes through its integer flag (`SaySite.ints`); check `%e` prints as `{e}` does, or pin the
  new text in `comp.rulings` where a fixture expects W1051's digits.

---

## 4. File conflicts and order

| File | Cards, in order |
|---|---|
| `src/codegen/zig/host.zig` | CP1 |
| `src/codegen/zig/noise.zig` | CP2 → CP3a (roots only) → CP4 (bodies read `su`) |
| `src/codegen/zig/Liveness.zig` | CP3a → CP3b → CP4 |
| `src/codegen/zig/Function.zig` | CP5 (the arithmetic prong) ‖ CP3a (`genInst`); then CP3b → CP4 → CP7 |
| `src/codegen/zig/DeclGen.zig` | CP1 → CP3b → CP4 → CP6 → CP7 |
| `src/codegen/zig/{limit,ops,vpi}.zig` | CP3b (`genReturn` through `retSlot`) |
| `tests/differential/codegen/dyn.zig`, `codegen.zig`, `codegen.decls` | CP1 → CP4 (decls lines) |
| `tests/codegen_probe_device.zig`, `tools/asm_probe.py`, `build/unit.zig` | CP4 → CP5 → CP6 (one probe row each) |
| `tools/bench/dv0.py`, `gen_models.py` | CP4 → CP6 → CP9 |
| `lib/osdi_dyn/{load,eval}.zig` | CP8 |
| `lib/osdi_dyn.zig` | CP1 (one `pub`) |
| `lib/std/kernels/ops.zig` | CP9 |

Parallel from the start: CP1 ‖ CP2 ‖ CP5 ‖ CP8. Then one implementer takes the chain CP3a →
CP3b → CP4 → CP6 → CP7. Every card's gate is `tools/gate.sh` once at its end; the cold
`diff-codegen` each pays (device text changed) is about 370-640 s of new-side builds today.

---

## 5. What not to do

| Idea | Verdict | Number |
|---|---|---|
| Spend the first effort on Sema-side text (aliases, wraps) | no: CP7 is last | analysis is 2.6 s of PSP103's 20.9 s; the rewrite buys 14 % on EKV 2.6 and at most an eighth on PSP103 |
| DV8 again (bound each emitted function) | no | under the OSDI host an instance-array device is linear: 256 leaves 0.29 s / 145 MB, 1,024 leaves 1.01 s / 242 MB; PSP103's 20.9 s is three bodies of card arithmetic, which CP2 and CP4 remove |
| A dedicated body for output variables | no | they are 6 % of PSP103's `core` and 11 % of EKV's, and LLVM drops them where `run` has one caller |
| Narrow `Model`'s fields (`i64` → `i32`, `f64` → `f32`) | no | `Model` is per card and cold: PSP103 7,080 B, read once per `setup` after CP4 |
| Shrink absdelay's ring | no | 16 KB per site is the operator's capacity (`hist_len`); commit and revert copy two samples, not the ring |
| Change `RefSparse.add`/`sub` to copy lanes for a lane-free operand | no | CP5 gets the same code by spelling `addC`, as the old device does, with no contract change and no new numerics |
| Remove `eval`'s `0 + r` first stamp per row | not now | four adds on the diode; the old device writes the same, and the change moves a −0 residual |
| Arrays for operator state (`timer_next: [80]f64`) before the switch | no | text only, on one stress fixture (210 KB), and it renames `Instance` fields hosts read |
| Build the differential host's libraries at a lower optimization to make the gate cheaper | no | builds.md §4 stands: the oracle compares devices built the way users get them |
| Treat `diff-codegen`'s 514 s on `generate_loop_4097_instances` as LLVM's cost of the device | no | the same shape at 1,024 leaves builds in 1.0 s under the OSDI host and 8.9 s under the differential host: the cost is in `say` and the harness's per-field code (§6 Q3) |
| Split `device.run` by line count | no | PSP103 1/2/4/8 chunks: build 28.4/35.6/42.1/59.2 s, eval 3.5/3.96/7.6/15.1 µs (EKV 2.6: build 1.88 → 2.55 s, eval 618 → 2,203 ns at 8); checksums identical. About 1,300 live duals cross each cut, and no top-level cut exists through 35-65 % of the lines; the win is phase cuts (CP4's setup). Scripts: the session scratchpad's `cp11/split.py`, `cp11/livecut.py` (2026-12-05) |

---

## 6. Open questions, with a recommendation each

1. **Does F9 run on a model that can fail it?** Today's `dv0` set cannot show F3 (no card-only
   code), F1 (no sparse pattern past the ladder) or F2 (no noise). Recommendation: CP4's
   `card256` joins `GENERATED` now, before G0c, and EKV 2.6 and PSP103 join as optional rows;
   record the old-against-new table of §1.3 in G0c's report as the starting point.
2. **Should a unit be versioned for a host whose family math is `gm`?** On the OSDI host the
   versioned diode loses (13 against 9 ns). After CP6 the guard is a third of what it is; if
   `dv0.py versions` still names a device, the choices are (a) the OSDI host builds its families
   with `.math = std_kernels.math`, which moves the last ulp of every OSDI device's
   transcendentals and is a release note, or (b) `DeclGen.box` versions nothing unless a root's
   body has more transcendentals than a threshold measured on that host. Recommendation: (b),
   decided by the `versions` rows, because (a) changes numbers a consumer pins.
3. **What is superlinear in the 4,097-instance fixture under the differential host?** 1,024
   leaves: 8.9 s / 614 MB; 4,097: 514 s / 4.3 GB on a loaded machine. One build settles it: the
   1,024 device under `tests/differential/codegen/dyn.zig` with `say`'s body emptied. If `say`
   (two `out.put` blocks per instance) carries it, DV5 (one function per child module, called
   per instance) is the fix and is an L card for lane C; if the harness's per-`Model`-field code
   does, it is a 20-line harness fix (iterate `osdi_param_fields`/field names as data, not
   `inline for`). Recommendation: make that one build before scheduling DV5; CP3 already takes
   18 % of it.
4. **`instance_params`** (§2.3.2): parity or a ruling? Recommendation: parity (an OSDI host's
   instance line changes meaning without it), as a Sema card that carries `(* type = "instance"
   *)` to `Air.Device.params`, then four lines in `DeclGen.genModel`'s neighbourhood and
   `host.zig`'s record flags (`para_kind_inst` only on the listed ones).
5. **After CP2, is a lane-per-generator noise pass worth building** for the rows that still
   probe (a scaled or correlated source)? Recommendation: count them first (`grep -c 'const hot
   = noiseCore' ` over the corpus and the external models after CP2); with CP8 a probe costs
   once per operating point, so the answer is probably no.
