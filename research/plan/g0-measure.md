# G0 condition 8: the measure report (rerun after CP4, 2026-12-05)

switch.md "G0. The gate", rows F5-F11. Measured on `impl-dig-a` at 84d358de: lane-b 562f3c98 (CP3,
CP4, WRONG1 d1510e92, the OSDI init fix 75cb2d23) plus 71afb53d (PARTIAL) and 84d358de (UDPBR),
neither of which touches a measured path. The machine: 62 GB, 32 cores, the Zig fork
(`0.18.0-dev.349+parallel-sema`, ZIG_SEMA_THREADS=4, LLVM parts 1). Both drivers come from this
tree, ReleaseFast (`install vera-next -Doptimize=ReleaseFast`): `zig-out/bin/vera` is the old
pipeline and `zig-out/bin/vera-next` the new one. **The machine was shared with other agents' builds
throughout**: no idle-machine window was available, so every time ratio carries that noise (the
first draft's two same-build runs moved one device's min by 22 %). The draft's numbers (7dc68800)
are in git history.

## Summary

| F | Criterion | Number | PASS/FAIL |
|---|---|---|---|
| F5 | compiler RSS: new ≤ old + 2 MB on every agreeing fixture; ESPice models ≤ 64 MB | `measure`: 13 of 4,037 fixtures over old + 2 MB (5 va, 1 ams, 7 `.v`); ESPice: 8 of 73 past 64 MB (bsimsoi 142 MB), 28 over old + 2 MB | **FAIL** |
| F6 | compiler wall: median and p90 new/old ≤ 1.0 per language; ESPice models ≤ 300 ms CPU | wall median/p90: va 0.96/1.13, ams 0.97/1.19, spice 1.01/1.16, `.v` 0.74/0.97; ESPice CPU new/old median 1.21, p90 1.67; 5 models over 300 ms (bsimsoi 404 ms) | **FAIL** |
| F7 | device text: every device ≤ 1.5× old and ≤ 1 MiB; total ≤ half | suite 98.7 → 29.1 MB (0.29); 3 devices > 1.5×, 2 > 1 MiB; ESPice 137.5 → 76.8 MB (0.56), 11 > 1.5×, 20 > 1 MiB | **FAIL** |
| F8 | device build: new total ms ≤ old; no batch over 10 s | both cold (`-Dcodegen-gate`, empty cache): new 533 s against old 1,466 s, holds; one new batch over 10 s (generate_loop_4097_instances 133 s) | **FAIL** (the 10 s batch) |
| F9 | device speed: p90 new/old iterate ns ≤ 1.0; no device slower versioned; no RESIDUE | dv0 (16 devices, inst1000 now measured) median 1.03, p90 1.24 (absdelay 2.14, inst1000 1.24, diode 1.20); bench-fast: mosfet versioned 61 % slower; test-probe exit 0 | **FAIL** |
| F10 | `.v` executable: lfsr, cpu ≤ 2× old native; des, mult16 ≤ 1× | lfsr 3.62×, cpu 4.77×, des 2.21×, mult16 3.14× | **FAIL** |
| F11 | determinism: 1 job = N jobs | diff-comp `-Dcomp-j1=100000` over 4,171 fixtures: no `rw-comp (determinism)` line; test-link-jobs: 8 cases, 0 disagree | **PASS** |

Moved since the draft: the transmission-line models are no longer outliers (ltra 715 MB / 523 s
→ 58 MB / 91 ms CPU; coupled_ltra 3,681 MB → 50 MB); ESPice bsim3 and bsim4va now compile on both
sides (1ecbbc94); inst1000 is measured (see F9's correction); the suite's F5 count is lower (the
`measure` step, not the stand-in, now holds it).

## F5, F6: the compiler

**Command.** `build.sh W diff-comp -Doptimize=ReleaseFast -Dcomp-j1=100000` (writes
`zig-out/comp.agree`, and is F11), then `build.sh W measure -Doptimize=ReleaseFast
-Dmeasure-models=../ESPice/models` (text mode, one fixture at a time, sides alternating). Rows:
`g0-measure/measure-text.tsv`. ESPice's both-sides numbers (the step measures the new side only
there): `measure.py` over the 73 models, 4 jobs (`g0-measure/f567-espice.tsv`).

| Language | n | wall new/old median / p90 | CPU median / p90 | RSS median / p90 | RSS delta median / p90 / max | over old + 2 MB |
|---|---:|---|---|---|---|---:|
| verilog-a | 2,103 | 0.958 / 1.133 | 0.958 / 1.112 | 0.951 / 1.048 | −0.3 / +0.3 / +5.3 MB | 5 |
| verilog-ams | 569 | 0.971 / 1.191 | 0.957 / 1.142 | 0.939 / 1.052 | −0.4 / +0.3 / +2.6 MB | 1 |
| spice | 100 | 1.009 / 1.164 | 1.007 / 1.154 | 0.964 / 1.037 | −0.2 / +0.3 / +0.6 MB | 0 |
| verilog (`.v`, `--elab`) | 1,265 | 0.740 / 0.968 | 0.714 / 0.863 | 1.129 / 1.246 | +0.5 / +0.9 / +214 MB | 7 |

- **F5 over old + 2 MB:** va `generate_loop_4097_instances` (+5.3 MB), `nesting_past_the_old_parser_limit`,
  `nested_ifs_500`, `vera_timepoint_held_history`, `concatenation_unsized_rejected`; ams
  `a2d_example_undriven_dnet_equality_rejected`; `.v` `scalar_element_part_select_rejected`
  (255 MB against 83), `literal_size_over_2_24` (239 against 20), `generate_past_65536_iterations`,
  `instance_array_width_product_rejected` (87 against 4), `generate_loop_repeated_genvar_rejected`,
  `element_selects`, `memory_indirection`. Four of the seven `.v` rows are refusals the new side
  reaches after building more.
- **F6 worst wall ratios:** va `sum_chain_past_the_old_parser_limit` 47.8×,
  `generate_nonterminating_rejected` 7.1×, `long_sum_under_the_nesting_limit` 5.2×; `.v`
  `instance_array_width_product_rejected` 70.4×, `generate_loop_repeated_genvar_rejected` 27.5×,
  `literal_size_over_2_24` 12.7×. The p90s (1.13-1.19) are what fails F6 for va, ams and spice; the
  medians pass.
- **ESPice past 64 MB or 300 ms CPU** (new / old MB; new / old CPU ms): bsimsoi 140 / 32, 450 / 274;
  bsimcmg 123 / 28, 291 / 188; psp104_nqs 106 / 34, 348 / 233; hisimhv 93 / 54, 362 / 438;
  psp103_nqs 85 / 28, 313 / 190; psp104 77 / 29, 276 / 171; psp104t 79 / 29, 254 / 182; asmhemt
  65 / 18, 229 / 108. (The step's own runs put hisimhv, bsimsoi, psp104_nqs, psp103_nqs and bsimcmg
  over 300 ms, and psp104t, psp104 and asmhemt under it, but over 64 MB.) ltra 58 / 11 MB, 116 / 31 ms;
  coupled_ltra 48 / 35 MB, 221 / 281 ms; psp103 60 / 25 MB, 220 / 169 ms.

## F7: device text

**Command.** `measure.py` (both drivers' `--emit-zig`, 8 jobs) over the 1,726 `.va`/`.vams` of
`comp.agree` that both compile (`g0-measure/f7-suite.tsv`), and the ESPice run above.

| Corpus | n | text new/old median | > 1.5× | > 1 MiB | total old → new |
|---|---:|---:|---:|---:|---|
| verilog-a | 1,353 | 0.16 | 3 | 2 | 81.8 → 26.3 MB (0.32) |
| verilog-ams | 373 | 0.15 | 0 | 0 | 16.9 → 2.8 MB (0.17) |
| ESPice models | 73 | 0.84 | 11 | 20 | 137.5 → 76.8 MB (0.56) |

- **Suite over 1.5×:** `genvar_loop_4097_iterations` and `genvar_loop_at_unroll_limit` 4.23× (were
  8.36×), `nested_ifs_500` 3.47× (was 6.9×); `vector_port_past_256_unknowns` is no longer over.
  **Over 1 MiB:** `generate_loop_4097_instances` 9.0 MB, `sequential_ifs_10000` 3.5 MB.
- **ESPice over 1.5×:** asmhemt 2.64×, diode_cmc 2.54×, mvsg_cmc 1.82×, bsimsoi 1.78×, bsimbulk 1.71×,
  psp104_nqs 1.64×, bsim4va 1.60×, bsimcmg 1.57×, and 3 more; 20 past 1 MiB (bsimsoi 7.6 MB,
  hisimhv 6.6, asmhemt 4.8, psp104_nqs 4.7, bsimcmg 4.5, …). "Total ≤ half" holds on the suite and not
  on the ESPice models (0.56; 0.62 in the draft).
- The diff-codegen total (F8's gated run) agrees: device text old 106.7 MB, new 30.9 MB (0.29), median per
  device 43,321 → 7,202 B.

## F8: device build

**Command.** `build.sh W diff-codegen -Dcodegen-gate=true -Dcodegen-cache=<an empty directory>`
(the gate is d55cc8e1, on impl-say-int, cherry-picked onto this tree for the run only; both sides
cold: library cache 0 hit, 206 miss). Exit 1, on the gate's F7/F8 lines only (0 failures).

`diff-codegen: 2905 fixtures (975 the old side refused), 1930 built and compared at 1000 points,
1930 agree (16 by a ruling), 0 failures; device text old 106,732,992 B, new 30,934,890 B; build old
1,466,393 ms, new 533,340 ms; library cache 0 hit, 206 miss.`

- **Total:** new 533 s against old 1,466 s, both cold: holds (0.36). The old side's
  `sequential_ifs_10000` alone is 1,076 s.
- **No batch over 10 s:** the gate names one new-side batch, `generate_loop_4097_instances`
  (133.2 s, 9.0 MB of device text): **FAIL**. The step's slowest new builds: that one,
  `sequential_ifs_10000` 25.4 s (3.5 MB), `many_timers_instance_defaults` 12.1 s; the two largest are
  F7's devices over 1 MiB, one LLVM function each (research/zig-fork.md).
- The gate's five F7 lines are F7's suite rows above (nested_ifs_500, the two genvar loops over
  1.5×; sequential_ifs_10000 and generate_loop_4097_instances over 1 MiB).
- A first run without the gate (82 of 206 libraries memoised, mostly old-side) gave old 5.9 s
  against new 508.8 s; a cache-mixed total compares nothing, which is why the gate counts only
  batches both sides built fresh.

## F9: device speed

**Command.** `nix develop -c python3 -I tools/bench/dv0.py ab zig-out/bin/vera zig-out/bin/vera-next
dv0-old.tsv dv0-new.tsv` (every device, 5 rounds × 4 alignments), then new/old of `iter_ns_min`;
`build.sh W bench-fast`; `build.sh W test-probe`.

| Device | old ns | new ns | new/old | OSDI bytes old → new | checksum |
|---|---:|---:|---:|---|---|
| abs | 14 | 15 | 1.07 | 11,616 → 11,648 | same |
| absdelay | 14 | 30 | **2.14** | 214,560 → 31,064 | same |
| addc | 8 | 9 | 1.12 | 9,360 → 9,344 | same |
| card | 14 | 14 | 1.00 | 13,040 → 13,248 | same |
| card256 | 8 | 9 | 1.12 | 44,424 → 59,112 | same |
| diode | 20 | 24 | **1.20** | 15,504 → 15,984 | differs |
| ekv26 | 531 | 512 | 0.96 | 82,824 → 84,984 | same |
| inst1000 | 29,700 | 36,828 | **1.24** | 15,315,624 → 1,795,872 | same |
| inst62 | 1,442 | 1,246 | 0.86 | 111,312 → 107,856 | same |
| mos_exp | 32 | 32 | 1.00 | 19,520 → 20,464 | differs |
| mosfet | 20 | 20 | 1.00 | 15,888 → 15,744 | same |
| psp103 | 1,503 | 1,341 | 0.89 | 5,863,512 → 925,864 | differs |
| tanh_amp | 41 | 43 | 1.05 | 13,696 → 14,768 | differs |
| wide1600 | 19,452 | 20,099 | 1.03 | 572,184 → 582,808 | same |
| wide256 | 3,226 | 3,286 | 1.02 | 107,800 → 111,640 | same |
| wide64 | 793 | 799 | 1.01 | 42,936 → 44,136 | same |

Median 1.03, p90 1.24: **FAIL**. The small devices' ratios (8-15 ns) move by one ns of
`osdi_host`'s resolution.

- **inst1000, corrected:** the draft said vera-next's device failed the OSDI link
  ("Unimplemented: ExportOptions.section"). It was the old driver's: src/zigbuild built the split
  `.setup` part self-hosted, and that part held the `.init_array` export the self-hosted backend
  does not implement; dv0's `ab` builds the old side first, so the run died there. Fixed in osdi_dyn
  (75cb2d23: a `linksection` entry, aligned to its size), and dv0 now records a failed device as a
  `failed` row (70fc099b). Both sides build, load and agree on the checksum (after WRONG1 d1510e92,
  which made inst62's and inst1000's equal); new is 1.24× old.
- **absdelay** (2.14) stays after CP4: a new card (the draft's condition). **diode** (1.20): CP6.
- **Checksums that differ:** diode, mos_exp, tanh_amp (the fast-math units, values within ulps,
  as the draft found) and now **psp103**, which the draft did not run. Not compared entry by entry
  here: `OSDI_HOST_DUMP=1 osdi_host` (0684cf25) is the tool; a psp103 difference outside the
  fast-math units would be a wrong number (WRONG1's class) and is worth a card.
- bench-fast (exit 0; median ns strict / versioned / versioned+Fast, gain, noise): diode 11.40 /
  10.82 / 7.28 (36.1 %), mosfet 6.16 / 9.86 / 10.00 (**−61.4 %**, noise 9.9 %), abs 6.97 / 6.78 /
  7.02, tanh_amp 21.76 / 22.27 / 19.49, mos_exp 19.83 / 21.23 / 14.67. mosfet's versioned run is
  60 % slower than strict, beyond its noise: F9's "no device slower versioned" fails on mosfet.
- test-probe: exit 0 (no RESIDUE).

## F10: the `.v` executable

**Command.** `nix develop -c bash tools/bench_exe.sh 5` after the ReleaseFast install (it now times
old vera's native binary itself; exit 1 on an F10 row).

| Design | old native s | new native s | new/old | threshold |
|---|---:|---:|---:|---|
| lfsr | 0.42 | 1.52 | **3.62** | ≤ 2 |
| cpu | 0.26 | 1.24 | **4.77** | ≤ 2 |
| pic | 0.88 | 5.15 | 5.85 | (none) |
| des | 0.66 | 1.46 | **2.21** | ≤ 1 |
| mult16 | 0.14 | 0.44 | **3.14** | ≤ 1 |
| div16 | 0.09 | 0.29 | 3.22 | (none) |

New native against new interpreted, geomean 1.487× (des 4.64×); new's `--emit-exe` build 22-26 s
per design, des 199 s. **FAIL**, unchanged in substance from the draft (vbackends D-N3, finish.md
decision 8).

## F11: determinism (PASS)

- `build.sh W diff-comp -Doptimize=ReleaseFast -Dcomp-j1=100000`: 4,171 fixtures, every one's new
  side also run at -j1; no `rw-comp (determinism)` line. The step exits 1 on one fixture that is not
  about determinism: `modulo_integer_parameter` (rw-codegen run: new exits 1 with E0601 where old
  exits 0; lane-b's own gate log fails it too). Two comp.xfail lines report XPASS
  (`analysis_or_constant_primaries`, `net_read_by_digital_code_resolves_digital`).
- `build.sh W test-link-jobs`: 8 cases (unit whole/units/parts/broken/broken-parts, OSDI
  resistor/diode/mixed), 0 disagree; exit 0.

## New cards this rerun suggests

- psp103's dv0 checksum differs old against new: compare entry by entry (`OSDI_HOST_DUMP`), as WRONG1.
- mosfet versioned 61 % slower than strict in bench-fast (F9's "no device slower versioned").
- absdelay 2.14× after CP4.
- modulo_integer_parameter: new E0601 at run time where old exits 0 (`overridden`'s default is
  `11 % zero_divisor`, and the card names `overridden`).
