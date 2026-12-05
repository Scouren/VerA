# G0 condition 8: the measure report (draft, 2026-12-05)

switch.md "G0. The gate", rows F5-F11, measured on `impl-mixed` at 45f6bc8c (lane-b ff05f90d
merged). The machine: 62 GB, 32 cores, the Zig fork (`0.18.0-dev.349+parallel-sema`,
ZIG_SEMA_THREADS=4, LLVM parts 1). Both drivers come from this tree:
`install vera-next -Doptimize=ReleaseFast`, so `zig-out/bin/vera` is the old pipeline and
`zig-out/bin/vera-next` the new one. **Every speed row is provisional: it was measured before CP4
(impl-perf-a) folds, and the machine was shared with other agents' builds. Rerun them after CP4.**

## Summary

| F | Criterion | Number | PASS/FAIL |
|---|---|---|---|
| F5 | compiler RSS: new ≤ old + 2 MB on every agreeing fixture; ESPice models ≤ 64 MB | suite: 6 of 1,603 over old + 2 MB; ESPice: 26 of 71 over, 10 past 64 MB (coupled_ltra 3,681 MB, ltra 715 MB) | **FAIL** |
| F6 | compiler wall: median and p90 new/old ≤ 1.0 per language; ESPice models ≤ 300 ms CPU | CPU new/old: median 1.00/1.00/1.04, p90 1.21/1.19/1.53 (va/ams/ESPice); ltra 523 s CPU | **FAIL** (provisional) |
| F7 | device text: every device ≤ 1.5× old and ≤ 1 MiB; total ≤ half | suite total 93.2 → 29.8 MB (0.32); 4 devices > 1.5×, 2 > 1 MiB; ESPice 135.9 → 84.9 MB, 15 > 1.5×, 19 > 1 MiB | **FAIL** |
| F8 | device build: new total ms ≤ old; no batch over 10 s | total old 1,504 s, new 22 s (cache-warm: 182 of 201 libraries hit); new `sequential_ifs_10000` 43 s cold | **FAIL** (the 10 s batch) |
| F9 | device speed: p90 new/old iterate ns ≤ 1.0; no device slower versioned; no RESIDUE | dv0 p90 1.30 (absdelay 2.00, diode 1.30, mos_exp 1.26); bench-fast exit 0; test-probe exit 0 | **FAIL** (provisional) |
| F10 | `.v` executable: lfsr, cpu ≤ 2× old native; des, mult16 ≤ 1× | lfsr 3.80×, cpu 4.66×, des 2.21×, mult16 3.23× | **FAIL** (provisional) |
| F11 | determinism: 1 job = N jobs | diff-comp `-Dcomp-j1=100000` over 4,171 fixtures: no `rw-comp (determinism)` line; test-link-jobs: 8 cases, 0 disagree | **PASS** |

Two wrong refusals and one link failure surfaced on the way (not threshold rows, but each blocks a
measurement): ESPice `bsim3.va` and `bsim4va.va` are refused by vera-next with E0527 "$limit seed
reads the solution" and compiled by the old driver; dv0's `inst1000` now passes codegen and fails
the OSDI link with "Unimplemented: ExportOptions.section" (`lib/osdi_dyn.zig:156`).

## F5, F6, F7: the compiler and the device text

**Command.** The `measure` step (P4) does not exist yet, so a stand-in measured the same thing:
every input through `--emit-zig -o FILE` of both drivers, old then new back to back in one job,
8 jobs at a time; peak RSS and CPU from `wait4` of a small C wrapper (so the parent's RSS is not
counted), wall from the parent, the device text's bytes. Inputs: every `.va`/`.vams` under
`tests/conformance/tests/verilog-a` and `verilog-ams` that is not `//! reject`, `//! xfail` or a
`comp.xfail` line (1,612), and the 73 models in `../ESPice/models`. Both drivers compiled 1,674 of
1,685 inputs; the other 11 fail on both, except ESPice `bsim3.va` and `bsim4va.va` (new only,
E0527). The script, the wrapper and the per-input TSV are in `research/plan/g0-measure/`
(`measure.py`, `rss.c`, `f567.tsv`); dv0's two TSVs are beside them.

| Corpus | n | RSS: over old+2 MB | RSS delta median / p90 / max | CPU new/old median / p90 | wall new/old median / p90 | text new/old median | > 1.5× | > 1 MiB | total old → new |
|---|---:|---:|---|---|---|---:|---:|---:|---|
| verilog-a | 1,251 | 6 | −0.9 / −0.5 / +23.2 MB | 1.00 / 1.21 | 1.00 / 1.27 | 0.17 | 4 | 2 | 77.1 → 26.9 MB |
| verilog-ams | 352 | 0 | −0.9 / −0.4 / +0.3 MB | 1.00 / 1.19 | 1.02 / 1.25 | 0.15 | 0 | 0 | 16.1 → 2.9 MB |
| ESPice models | 71 | 26 | −0.2 / +45.9 / +3,645 MB | 1.04 / 1.53 | 1.07 / 1.47 | 1.06 | 15 | 19 | 135.9 → 84.9 MB |

- **F5 suite, the six over:** `generate_loop_4097_instances` +23.2 MB, `sequential_ifs_10000`
  +6.1, `nesting_past_the_old_parser_limit` +4.1, `genvar_loop_4097_iterations` +3.7,
  `genvar_loop_at_unroll_limit` +3.1, `nested_ifs_500` +2.7: the scale fixtures, where the new
  pipeline holds more per instance or per statement.
- **F5/F6 ESPice past 64 MB or 300 ms CPU** (new MB / old MB; new ms / old ms): coupled_ltra
  3,681 / 35 MB, 173,704 / 418 ms; ltra 715 / 23 MB, 522,596 / 42 ms; txl 166 / 23 MB,
  39,317 / 69 ms; bsimsoi 133 / 31 MB, 422 / 315 ms; bsimcmg 121 / 29 MB; psp104_nqs 101 / 34 MB,
  314 / 288 ms; hisimhv 92 / 55 MB, 357 / 513 ms; psp103_nqs 82 / 27 MB, 316 / 244 ms;
  psp104t 76 / 30 MB; psp104 74 / 30 MB.
- **F7 suite over 1.5×:** `genvar_loop_4097_iterations` and `genvar_loop_at_unroll_limit` 8.36×,
  `nested_ifs_500` 6.9×, `vector_port_past_256_unknowns` 1.77×. Over 1 MiB:
  `generate_loop_4097_instances` 8.4 MB, `sequential_ifs_10000` 3.9 MB. **ESPice over 1.5×:**
  diode_cmc 3.08×, asmhemt 2.83×, mvsg_cmc 2.06×, bsimbulk 2.03×, bsimsoi 1.92×, psp103_nqs 1.90×,
  bsimcmg 1.89×, bsimimg 1.88×, and 7 more; 19 devices past 1 MiB (bsimsoi 8.2 MB, bsimcmg 5.4 MB,
  asmhemt 5.1 MB, hisim2 5.1 MB, psp103_nqs 4.8 MB, …). F7's "total ≤ half" holds on the suite
  (0.32) and not on the ESPice models (0.62).

**Causes and cards.**

- The transmission-line models (ltra, coupled_ltra, txl: history buffers walked by `for` loops)
  take minutes and gigabytes in vera-next where the old driver takes milliseconds. Not profiled
  (ptrace is not permitted on this machine). **New card (compiler track).** It is the largest
  single FAIL in this report.
- The big compact models' text (> 1.5×, > 1 MiB): CP3 (slot liveness, corpus −21.7 %), CP4
  (`Setup`, PSP103 toward the old 6.5 s / 431 MB), CP5, CP7 (EKV −17 % text). Remeasure after
  CP3/CP4 fold; what is left is a new card.
- The scale fixtures (generate/genvar loops, nested and sequential ifs): unrolling cost per
  instance; **new card** if CP3 does not move them.
- E0527 on bsim3/bsim4va: `src/codegen/zig/limit.zig` `genSeed` refuses a `$limit` seed that reads
  the solution, which the old device accepts (diag-text C2 gave the refusal its code; it did not
  decide it). **New card, lane C**: a real ESPice model refused.

## F8: device build

**Command.** `build.sh W diff-codegen` (the `-Dcodegen-gate` option, P5b, does not exist yet; the
totals and the slowest devices are in the step's summary line).

`diff-codegen: 2905 fixtures (53 named in lower.xfail, 963 the old side refused), 1889 built and
compared at 1000 points, 1888 agree (11 by a ruling), 1 failure; device text old 104,791,576 B,
new 32,503,084 B (median per device old 43,255 B, new 7,505 B); build old 1,504,437 ms, new
22,254 ms; library cache 182 hit, 19 miss.` The one failure is `dynamic_multidim_parameter_index`
(C18: "unused function parameter").

- **Total:** new ≤ old holds by far (22 s against 1,504 s), but the new side's number is
  cache-warm: 182 of its 201 batch libraries were cache hits from earlier runs on this machine, and
  the old side's builds are not cached the same way. A cold new total needs the codegen cache empty,
  which this card did not do (caches are never wiped by routine); the lead's next cold gate run is
  the number to record.
- **No batch over 10 s:** the five slowest batches in this run are all the old side's (their bytes
  are the old devices': `sequential_ifs_10000` 1,084 s, `real_engineering_notation` 14.0 s,
  `vector_port_past_256_unknowns` 13.8 s, `absdelay_ac_phase` 13.3 s, `timer_effectful_file_leaf`
  11.6 s). The new side's `sequential_ifs_10000` (3.9 MB of device text) built in **43 s** in the
  cold filtered run of the same day (`-Dcodegen-filter=ch03_data_types|annex_c_analog_subset|ch05_analog_behavior`,
  645 fixtures): **FAIL**. Cause: one 3.9 MB device in one LLVM function; the split of `device.run`
  (research/zig-fork.md: parts help only once the generator splits it; codegen-perf.md) is the
  card. The device-text total row is F7's: 104.8 → 32.5 MB (0.31), held.

## F9: device speed (provisional: before CP4)

**Command.** `flock ~/.cache/vera-heavy.1.lock nix develop -c python3 -I tools/bench/dv0.py ab
zig-out/bin/vera zig-out/bin/vera-next dv0-old.tsv dv0-new.tsv --only <every device but
inst1000>`, then new/old of `iter_ns_min` by name; `build.sh W bench-fast`; `build.sh W test-probe`.

| Device | old ns | new ns | new/old | OSDI bytes old → new |
|---|---:|---:|---:|---|
| abs | 15 | 15 | 1.00 | 11,648 → 11,648 |
| absdelay | 16 | 32 | **2.00** | 247,408 → 63,864 |
| addc | 9 | 9 | 1.00 | 9,376 → 9,344 |
| diode | 20 | 26 | **1.30** | 15,536 → 15,984 |
| inst62 | 1,531 | 1,290 | 0.84 | 111,328 → 105,744 |
| mos_exp | 31 | 39 | **1.26** | 19,536 → 20,688 |
| mosfet | 20 | 21 | 1.05 | 15,920 → 15,616 |
| tanh_amp | 43 | 46 | 1.07 | 13,728 → 14,800 |
| wide64 | 837 | 856 | 1.02 | 42,952 → 43,240 |
| wide256 | 3,421 | 3,486 | 1.02 | 107,832 → 108,552 |
| wide1600 | 20,648 | 21,253 | 1.03 | 572,216 → 564,312 |

p90 1.30, median 1.03: **FAIL**. `inst1000` is not measured: vera-next's device fails the OSDI link
("Unimplemented: ExportOptions.section", `lib/osdi_dyn.zig:156`, the `.init_array` export), the
same message test-link-jobs once had (rest.md G0c F11); dv0 dies on it instead of recording a row.
The checksums of inst62, mos_exp and tanh_amp differ old against new (the fast-math units:
values within ulps, not compared by this harness).

- **diode** (1.30) and **mos_exp** (1.26): the versioned unit checks the card on every evaluation:
  **CP6** (diode `eval` 13 → about 10-11 ns).
- **absdelay** (2.00): **CP4** (`setup` once per card) is the likely one; CP9 (W1051's formatter)
  shrinks its library, not its iterate. Remeasure after CP4; if it stays, a new card.
- bench-fast (exit 0; median ns strict / versioned / versioned+Fast): diode 12.72 / 11.27 / 9.64,
  mosfet 12.78 / 15.34 / 15.24, abs 8.25 / 8.27 / 8.45, tanh_amp 30.81 / 28.03 / 25.96, mos_exp
  23.73 / 26.03 / 20.58. mosfet's versioned run is 18 % slower than strict with no point moved
  (noise 5.5 %, measured while other builds ran): rerun on an idle machine before calling it.
- test-probe: exit 0 (no RESIDUE).

## F10: the `.v` executable (provisional: before CP4)

**Command.** `nix develop -c bash tools/bench_exe.sh 5` after the ReleaseFast install. The script
no longer times the old binary (its rows are new native against new interpreted); the old
binaries it builds (`zig-out/bench/w/old/<design>`) were timed against `w/new/<design>` by hand,
median of 5 wall-clock runs each.

| Design | old native s | new s | new/old | threshold |
|---|---:|---:|---:|---|
| lfsr | 0.44 | 1.67 | **3.80** | ≤ 2 |
| cpu | 0.29 | 1.35 | **4.66** | ≤ 2 |
| pic | 0.91 | 5.50 | 6.04 | (none) |
| des | 0.73 | 1.61 | **2.21** | ≤ 1 |
| mult16 | 0.13 | 0.42 | **3.23** | ≤ 1 |
| div16 | 0.10 | 0.34 | 3.40 | (none) |

bench_exe.sh's own rows: new native against new interpreted, geomean 1.475× (des 4.63×); new's
`--emit-exe` build 25-27 s per design, des 211 s. **FAIL.** Owner: vbackends D-N3 / finish.md
decision 8: lfsr and cpu over 2× after vbackends T3 means `Air/digital/Schedule.zig` is built
before the switch (the D-N3 report to the user goes with these numbers). Whether vbackends T3
has landed could not be settled from the log (`git log --grep=T3 -- lib/std/sim` finds dlower's
T3 and libmap T3 only).

## F11: determinism (PASS)

- `build.sh W diff-comp -Dcomp-j1=100000`: 4,171 fixtures, every one's new side also run at -j1;
  no `rw-comp (determinism)` line. The step exits 1 on four list lines that are not about
  determinism: `dynamic_multidim_parameter_index` (C18, no comp.xfail line) and three ch07 lines
  (`a2d_case_equality_over_x_and_z`, `a2d_case_statement_four_state_labels`,
  `x_case_equality_input_net`) whose comp.xfail text is stale (W0650 only now).
- `build.sh W test-link-jobs`: 8 cases (unit whole/units/parts/broken/broken-parts, OSDI
  resistor/diode/mixed), 0 disagree; exit 0.

## Rerun after CP4

F6, F9, F10 (and F5/F7 for the compact models, which CP3/CP4 move) on an idle machine:
`flock -n ~/.cache/vera-heavy.0.lock true && flock -n ~/.cache/vera-heavy.1.lock true` first.
