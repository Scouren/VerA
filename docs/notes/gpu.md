# Notes: GPU kernels (branch mathlib)

Design: `/home/claude/research/gpu_kernels.md` sections 3 and 6 (steps 3 to 6). For users: `docs/gpu/README.md`.

| File | What |
|---|---|
| `src/backend/gpu_kernel.cpp` | targets, the entries, refusals (`gpuGaps`), compile, `ld.lld`, cache, the object that carries an image (`compileGpuBlob`) |
| `src/backend/llvm_codegen.cpp` | `emitGpuLaneKernels`: the planned kernels for one lane of a struct of arrays (`KernelFn` with `lane`); the descriptor's ABI 14 fields |
| `src/backend/cfg_kernel.cpp` | `emitCfgLaneKernel`: the control-flow graph's lane kernels, also for a branch whose current is an unknown; integer `**` as IR |
| `src/driver/compilation.cpp` | one task per module and target on the units' queue; VA0905, VA0906 |
| `runtime/vams_model.h` | `vams_gpu_image`, `gpu_images`, `gpu_missing` (ABI 14); `vams_lane_env`, `simparams` (ABI 15, contract 0.15.0) |
| `unittests/test_gpu.cpp`, `tests/backend/gpu_*.va` | the checks below |
| `docs/gpu/launch_*.c` | launchers that compare a card with the CPU |

Three entries per module: `eval_nodes`, `eval_nodes_resist`, and `setup` for a planned module. A GPU thread is the lane
kernel at instance i; the math is the library's one-lane IR (mathlib.md), a call where a kernel has more than 16.
`--gpu=host` is the same device code as an object for this machine, with (first, count) in place of the thread number.

## Checked here, without a GPU

* The device code computes the CPU's bits: `a_gpu_thread_computes_the_bits_of_eval_nodes` runs `--gpu=host` for five models (three
  planned; a Newton loop; a potential contribution with integer arithmetic), 301 instances in scrambled groups of 7 with 5
  shared cards: every double of both kernels, the cache `setup` fills and the statuses equal eval_nodes; nothing is
  written past the last instance. With the card map broken on purpose all five models fail.
* The images: PTX has the three `.entry`, no `.extern`, and no f64 add, sub, mul, div or mad without a rounding modifier
  (an assembler may fuse those); the AMD image is an ET_DYN ELF for EM_AMDGPU with a `.kd` per entry. A second compile from
  the object cache gives the same library. A library's CPU code is the same with and without `--gpu` (compared once by
  hand: disassembly of gpu_mos).
* What a kernel reads and writes besides the numbers: `a_gpu_thread_has_the_limits_sources_and_tasks_of_eval_nodes`, three models
  (`kEnvModels`), eight analyses and ways to limit, against `eval_nodes` with a `vams_env` and what its context recorded: 0 values and
  0 statuses differ, and every status bit occurs. Eight deliberate errors in the device forms (one at a time) were each found by it.
* The suite's 2,106 Verilog-A sources and the 178 of `tests/`, compiled only. The rest of the suite are 713 sources vamsc refuses in this
  set-up anyway and 61 without analog behaviour. No back-end error, no crash; nothing accepted before is refused now.

  | Images | before `vams_lane_env` | now |
  |---|---|---|
  | suite, nvptx64 | 4 | 983 |
  | suite, nvptx64, `--skip-systasks` | 857 | 985 |
  | suite, amdgcn:gfx906 | not run | 982 |
  | `tests/`, nvptx64 | 71 | 107 |

  Not done after 60 s: `generate_loop_4097_instances.va` (both targets, with its tasks), `vector_port_past_256_unknowns.va` (amdgcn).
  Still refused, by number of sources: `$sformat` and `$fopen` 46 each, `timer` 44, `cross` 29, `transition` 27, `$table_model` 25, comparisons of
  strings 16, `absdelay` 15, `idt` 14, `laplace_nd` 13. No real compact model (BSIM, HICUM, PSP) is on this machine: not tried.
* The launchers: C syntax against stub declarations written for the purpose, not against the vendors' headers.

* Conformance suite, all 5,188 fixtures, on d39f5ae (before the last change to the wording of VA0905): no verdict worse than the baseline except the 119
  VPI applications, which were not run (`--vpi-apps` was not given: it executes the suite's C code).

## Only hardware can verify

That a driver accepts the PTX and a ROCm loader the code object; the launch ABI (15 arguments, 64-bit integers); AMD's thread
number (`workgroup_size_x` at byte 4 of the dispatch packet, from memory of the HSA header); IEEE results of AMD's f64 division and
square-root sequences, of conversions, `round` and `trunc`, and of subnormal numbers on both; that a driver's compiler keeps `.rn`
operations apart; and any speed. Nothing below is a measurement of speed on a GPU.

## Compile time, and what LLVM's AMD target needs to be told

CPU seconds of `vamsc MODEL --gpu=T --no-cache` (three kernels, or two), one run each, LLVM 18.1.3:

| Model (AMIR instructions) | nvptx64 | amdgcn first | amdgcn now | registers spilled, first / now |
|---|---|---|---|---|
| gpu_mos (466) | 0.10 | 0.38 | 0.44 | 166 / 0 |
| mosp60 | 0.20 | 5.9 | 1.6 | 1,401 / 291 |
| gpu_big25 (4,820) | 0.24 | 4.0 | 2.4 | 3,383 / 1,156 |
| gpu_big100 (19,295) | 0.97 | 21.9 | 28.7 | 15,139 / 7,409 |

* `amdgpu-flat-work-group-size` = 1,256. Unsaid, LLVM allows for blocks of 1,024 threads and so gives a thread 64 of the
  256 vector registers. This is why a launch may not use larger blocks.
* `-vgpr-regalloc=basic`: with all registers the basic allocator took 3.5 s where the greedy one took 12.6 s, and spilled 856
  against 910 (big25, eval_nodes). A process-wide LLVM option, read by the AMDGPU target only.
* Math stays calls above 16 of them: mosp60 7.2 -> 2.0 s; its PTX 660 -> 423 KB.

Not solved: a very large kernel on AMD. 84 % of big100's time is the machine scheduler. Tried and dropped: scheduling
barriers every 200 to 2,000 instructions (no effect); a scheduling strategy per function (LLVM 18 ignores the attribute);
cutting the kernel into parts as on a CPU (28.8 -> 17.5 s, but 2.4 times the scratch memory per thread and 20 % more code,
with no way here to see what that costs a card). `VAMSC_LLVM_ARGS=-enable-misched=false` makes it 5.7 s for one compile; it
also applies to the CPU code of that compile, so it is not the default. The object cache covers the images.

## Without the run-time library

`cfg_kernel.cpp`, "a GPU's kernels": each function of the library a kernel may need has a device form with the same bits (`deviceLimit`,
`deviceTask`, `deviceCall`), chosen by `cfgDeviceGap`, which also names what has none. Decisions:

* One more argument, a structure in device memory, not thirteen more arguments: a new field then changes no launcher.
* Names are resolved by the compiler: `analysis("tran", "ic")` is a mask over the analyses, made by asking the library's own `vams_sys_analysis` for
  each; `$simparam` names are indices into `vams_model.simparams`.
* A task that prints sets `VAMS_STATUS_TEXT`. Nothing is lost silently: the host evaluates that instance on the CPU at the accepted point.
  That gives the same text because everything a GPU kernel may hold depends on its arguments only (random numbers, files and operators
  with a history are refused).
* Effects of a pass that a flow probe repeats are forgotten, as `vams_ctx_begin` does; that a `$limit` moved is not.

## Not done

Strings that are computed or parameters; `idt` with an initial condition and the event operators (state of fixed size: possible); a
buffer for text. SPIR-V, `--gpu-math=vendor`: not begun.
