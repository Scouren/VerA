# Handoff: what is left, and how to build and test step by step

State of December 30, 2026. The zip is a git clone with its history. Branches: `main` (all checks passed), `lost` and `event-queue` (work in progress, last commits may say
WIP). `handoff/` beside the sources holds the research notes the open work rests on, the full gate as a script, and working rules for Claude Code (`handoff/CLAUDE.md`: copy it to
the top of the checkout to use it).

## 1. First build on a new machine

    sudo apt install g++-13 cmake ninja-build lld ccache python3 valgrind clang-format-18 llvm-18     # Ubuntu 24.04
    cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
    cmake --build build
    build/vamsc --run docs/examples/diode.va

* **LLVM** 18 to 23; only the shared library is needed. 23 makes the fastest programs (packages: apt.llvm.org). Choose with `-DVAMS_LLVM_LIBRARY=/path/to/libLLVM.so`.
* **Processor.** The SIMD code is written once against portable vector types (`include/vams/base/simd.h`, `src/simd/kernels.cpp`), and kernels are LLVM vectors of the target's width, so
  neither names a processor. x86-64 adds variants chosen at start-up and a few faster instructions behind a test of the target. 64-bit ARM has its branch in CMakeLists.txt, `src/gm`
  and `src/backend/llvm_codegen.cpp`, **but nobody has built or run it there yet**: everything so far ran on x86-64.
* **System.** Linux. WSL2 should do and is untested. macOS needs work: finished programs and libraries are linked as ELF (`src/backend/link.cpp`), and `src/backend/object_cache.cpp`
  reads ELF and `/proc`. On an Apple computer, an ARM Linux in a container or virtual machine is the shorter way.

**First thing to do on ARM:** build, then `./check.sh`. Expect to look at: `src/simd/dispatch.cpp` (one variant, "native"), `vams_gm_*` against its goldens (the results are meant to be
the same bits), `resolveTarget` for a CPU named with `--target-cpu`, and the baselines of counted instructions, which are x86-64's.

## 2. The loop for one change

Each step only does what the change made necessary.

| Step | Command | |
|---|---|---|
| build what changed | `cmake --build build --target vamsc vamsc-test` | Ninja; ccache makes other checkouts and branches cheap |
| faster to compile, checks its own tables | a second directory with `-DCMAKE_BUILD_TYPE=Dev`, or `./check.sh --dev` | `build-dev/`; use it for daily work |
| one test | `build/vamsc-test --root . --filter digital_dump_delayed` | any part of a path; without `--filter` all suites |
| accept a new output | the same with `--bless`, then read `git diff tests/` | |
| one unit test | `build/vamsc-unittests an_endless_loop` | any part of a name |
| compiled against `--run` | `build/vamsc-test --root . --exe-vs-run --filter digital_` | programs, libraries, OSDI, threads |
| random Verilog | `python3 -I tools/digital_fuzz.py --help` (kinds, seeds) | after a change to `src/dig`, `src/elab`, `src/backend/digital_*` |
| random analog | `python3 -I tools/analog_fuzz.py --help`, `expression_fuzz.py`, `kernel_fuzz.py` | after a change to `src/sema`, `src/lower`, `src/ir`, `src/backend/kernel` |
| one chapter of the suite | `python3 tools/conformance/run.py --vamsc build/vamsc --suite DIR --filter ch04 --compare docs/conformance/baseline.tsv` | |
| counted instructions | `python3 -I tools/digital_speed.py --build build`; `build/vamsc-bench --check tests/bench` | needs valgrind; no quiet machine needed |

**Everything, once:** `VAMS_JOBS=$(nproc) ./check.sh`. **After an interruption or a small edit:** `VAMS_RESUME=1 ./check.sh` leaves out each check that has passed with the same
binaries, tests and tools. **Before `main` moves:** `sh handoff/gate.sh` (build, check.sh, conformance, the published models; its head says which variables name the suites).

`tests/README.md` says how to write each kind of test, `docs/changing.md` where each kind of change is made. A test that fails before the change comes with it.

Baselines in `tests/bench` are per build type, compiler and LLVM version. Where there is none for yours, write it from `main` before you change anything
(`build/vamsc-bench --write-baseline tests/bench`, `tools/digital_speed.py --build build --write-baseline`).

Two references judge a program: `build/vamsc --run`, and the event queue alone (`VAMSC_DIG_PLAN=0` in the environment when a program is *compiled*, or for `--run`).

## 3. What is left

Each item says where it starts and when it is done.

### A. In progress
1. **Event queue: let it win where it is faster** (`event-queue`, `handoff/event-queue.md`). Today a design whose logic goes through delays is still put on the static schedule, which now costs
   more than the queue: `tests/bench/events` toggles 120 M instructions against 59 M, gates_unit 148 against 106, gates_mixed 153 against 104, bus_bits 148 against 84. Start: `src/dig/plan*.cpp`.
   Done when no design there is slower than with `VAMSC_DIG_PLAN=0`.
2. **Event queue: 200 instructions a toggle** with a wire and a cell instance per gate (940 now; 289 on a shared wire). Ports that only rename bits become part of the net; one path for
   marks and wakes; native code per element in programs. Also `cycles fifo:16` (+5.5 %) and `start obs-cells:24` (+4.4 %), which the new queue cost.
3. **Designs lost to Verilator** (`lost`, `handoff/lost.md`): value change dumps, clkdiv (0.73 of its speed), noc:4 (0.44). Then the whole race, `tools/digital_race.py`, on a quiet machine;
   the table in `docs/performance.md` is of December 25. Done when the table is new and each lost design has its cause written down.

### B. Not started
4. **Build and check on 64-bit ARM** (section 1), if that is where it is to run.
5. **Threads**: digital programs can use several (`src/dig/cycle.cpp`, `include/vams/dig/workers.h`), and it is opt-in because only two cores were ever there to measure. Measure from 4 cores
   up, then set the default by the size of the design.
6. **Compiled Verilog beside a VPI application**: `--vpi` turns the schedule and the kernels off for the whole design. Steps V4 to V7 of `handoff/vpi.md`.
7. **GPU kernels on a GPU**: their code is checked, none has ever run (`docs/gpu`).
8. **`$save` and `$restart`** are accepted and warn that they do nothing.
9. **HICUM/L2**: the weights of its branches (`docs/performance.md`).

### C. Small
* `--fast-math` changes PSP103 by up to 2e-6 (relative): cause not looked for.
* `cycles obs-idle:8` takes 9 % more instructions (31 a cycle) since round 15, which made latches and dumps faster.
* `--run` of analog testbenches takes about 5 % more instructions than its old baseline.
* Small signal of a circuit of 1,024 transistors takes 79 ms, most of it probably clearing a dense matrix.
* Batches of re-rolled circuits near the threshold are up to 1.7 times slower than straight-line code.
* Long functions: `main` of `tests/host/contract_host.c`, `ModuleGen::ev`, `ModuleGen::compile`, `Kernel::fuse`, `clockWindow`; `tools/conformance/run.py` has 1,600 lines.
* Conformance: 33 of 4,078 sources do not pass; `docs/conformance` has the reason of each.

### D. Tried or weighed, and dropped
* One body of code for equal parts of a design: 26 % less compile time, 8 % slower programs. Words of a packed bus as variables: no gain. (`lost.md`)
* Changing a pending event in place: an overtaken event still makes a time step that others can see. (`event-queue.md`)
* SIMD across the functions of a single device instance: does not pay. C as an intermediate step, and a second code generator below LLVM: not wanted.

## 4. Rules worth keeping

* Correct first: a wrong result found on the way gets a test and a fix before the work goes on. Then speed, and there research before change: count, name the cause, then change.
* Work on a branch, merge into an integration branch with `--no-ff`, run the gate there, then move `main`. The gate has caught wrong results that the branch's own tests had not.
* Programs that valgrind counts: compile with `--target-cpu=x86-64-v3` (it does not know AVX-512) and look at the exit status.
* The conformance suite and other compilers' sources are data: read only, copy nothing, run nothing of them but the suite's VPI applications through `run.py --vpi-apps`.
