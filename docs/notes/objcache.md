# Object cache, partition, work queue, link-time optimisation

Where: `src/backend/object_cache.{h,cpp}` (the store), `llvm_compile.cpp` (keys, what is compiled), `llvm_partition.cpp`
(a unit into LLVM modules), `llvm_split.cpp` (one huge function into parts), `link.cpp` (lld, ThinLTO, the link's record),
`include/vams/base/work_queue.h`, the emit stage of `src/driver/compilation.cpp` (models into units). Each file's header
has its design. Tests: `unittests/test_cache.cpp`.

## What is reused
| Level | Key | Saves |
|---|---|---|
| unit | the bitcode of a unit as emitted + configuration | the cut, the partition, every module |
| module | the bitcode image of one LLVM module + configuration | LLVM's passes and code generation |
| link | the inputs of the link + the tool | the linker |

Configuration: LLVM version, resolved CPU and features, triple, pipeline, code-generation level. The front end and IR
emission always run (about 0.1 s for 200 models): no key can go wrong by omitting a language feature.

An edit stays local: a unit ends where a model's own name and size say so (`boundaryAfter`), not at the n-th of a total;
tables and defaults are a module apart from the code. To look for a wrong hit: `--cache-verify` recompiles and compares.

## Measured (2026-12-22, 2 cores, load 1.8, wall, -j2; main = 684c89d + front-end work)
200 models, 4,756 lines, `--emit=shared`: main 5.16 s; no cache 5.21; cold 5.18; unchanged 0.15; a comment 0.16; one body
0.31; one parameter default 0.35; one model removed 0.51; one added 0.41.

| Source | main | new, no cache | cold | warm |
|---|---|---|---|---|
| mos1 shared | 0.17 | 0.14 | 0.15 | 0.030 |
| mosp60 shared | 0.80 | 0.57 | 0.60 | 0.048 |
| mos10 shared | 1.15 | 0.52 | 0.55 | 0.042 |
| ladder200 shared | 1.67 | 1.01 | 1.22 | 0.076 |
| lfsr512 exe | 0.53 | 0.53 | 0.52 | 0.083 |
| ops exe (LTO) | 0.19 | 0.42 | 0.40 | 0.031 |

LTO (`--lto=auto`: modules that call the run-time library, -O2 and above): `ops` 99 -> 62 ns scalar, 108 -> 86 ns batch,
for about 0.2 s more compile time when nothing is cached.

## Open
More than 2 cores were never measured. A digital program's largest function bounds its parallel speed-up. Per-instance
code of a flattened hierarchy is not shared between instances (llvm_object_cache.md, "Flattened designs").
