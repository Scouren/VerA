# The parallel Zig fork in the dev shells (2026-12-05)

`flake.nix` input `zig-parallel` = `github:OmarSiwy/Temp_Zig_Fork/parallel-sema-0.18-d924f83bf`:
the pinned snapshot (0.18.0-dev.349+d924f83bf) plus parallel analysis (`ZIG_SEMA_THREADS`) and
LLVM parts (`ZIG_LLVM_PARTS`, `-fllvm-split=thin`). Same language and std: VerA builds
unchanged. Prebuilt by the fork's CI; `zig version` prints `0.18.0-dev.349+parallel-sema`.
The packaged `vera` (what consumers get) keeps the pinned Zig.

Machine: 32 cores, 62 GB. Scripts: scratchpad `zm/grid1.sh`, `zm/grid2.sh`, `cgperf/cc.sh`.

## Analysis threads (fresh global and local caches per row; Debug never reaches LLVM)

| Zig | cold `check` | `check` after a one-line `src/Sema.zig` edit | `test-sema` after it |
|---|---:|---:|---:|
| pinned | 79.9 s | 8.9 s | 19.4 s |
| fork, threads unset (8) | 77.3 s | 4.7 s | 17.7 s |
| fork, 1 | 78.4 s | 9.2 s | 19.4 s |
| fork, 2 | 77.8 s | 6.1 s | 18.0 s |
| fork, 4 | 75.6 s | 4.4 s | 17.7 s |

Chosen: `ZIG_SEMA_THREADS=4` in the dev shells' hook. Cold `check` is dominated by the build
system's own ReleaseSafe compile ("maker"), single-threaded LLVM, cached per compiler.

## LLVM parts (`ZIG_SEMA_THREADS=4`; each device compile with a private cache)

| | parts 1 | 4 | 8 |
|---|---:|---:|---:|
| PSP103 device `-Ofast` | 22.6 s | 19.2 s | 19.2 s |
| EKV 2.6 device `-Ofast` | 1.37 s | 1.20 s | 1.19 s |
| `vera-next` ReleaseFast, cold | 255 s, 2.5 GB | 222 s, 4.1 GB | 217 s, 4.3 GB |

Determinism (sha256 of PSP103's library): parts 1, 6 of 6 identical; parts 4, two hashes in 6
runs; parts 8, sizes differ between runs. The fork's known gap 3.1: with more than one part the
joined module's order depends on thread timing. So `ZIG_LLVM_PARTS` stays 1 until it is fixed
(VerA's tests require 1 job = N jobs byte-identical). Parts gain little here because a generated
device is mostly one function (`device.run`, 90-97 % of the IR) and LLVM handles one function on
one thread: the lever is the generator splitting `device.run` (research/plan/codegen-perf.md).

## Release zig-n4z0i09xs… (2026-12-05, same day)

The build system's own compile (the "maker", ReleaseSafe through LLVM) now uses LLVM parts with
the thin split; it is a cached tool, so its bytes need not repeat. Our compiles are unchanged.
Cold `zig build check` (fresh global and local cache): 77.3 s → 37 s. Note from the fork: with LLVM
and one part, analysis runs on one thread whatever ZIG_SEMA_THREADS says, so the thread setting
speeds analysis-only builds (`check`) and nothing that reaches LLVM at parts = 1.
