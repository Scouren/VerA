# Handoff: what is left, and how to build and test step by step

State of version 0.30.0, the first release of this program, on `main`. `handoff/` beside the sources holds the research notes the open work rests on, and the full gate as a script.

**A release**: the version in `CMakeLists.txt`, its section in `CHANGELOG.md`, a pull request to `main` (`.github/workflows/ci.yml` runs all checks, builds the packages and installs each of
them in its own distribution), then the tag `vX.Y.Z` on `main`: `release.yml` runs the same again and publishes. `tools/release/` is what builds the packages, here as there.

## 1. First build on a new machine

    sudo apt install g++-13 cmake ninja-build lld ccache python3 valgrind clang-format-18 llvm-18     # Ubuntu 24.04
    cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
    cmake --build build
    build/vera --run docs/examples/diode.va

* **Nix**: `nix develop` instead of the first line; it has GCC 13 and LLVM 23, which the baselines in `tests/bench` are for.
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
| build what changed | `cmake --build build --target vera vera-test` | Ninja; ccache makes other checkouts and branches cheap |
| faster to compile, checks its own tables | a second directory with `-DCMAKE_BUILD_TYPE=Dev`, or `./check.sh --dev` | `build-dev/`; use it for daily work |
| one test | `build/vera-test --root . --filter digital_dump_delayed` | any part of a path; without `--filter` all suites |
| accept a new output | the same with `--bless`, then read `git diff tests/` | |
| one unit test | `build/vera-unittests an_endless_loop` | any part of a name |
| compiled against `--run` | `build/vera-test --root . --exe-vs-run --filter digital_` | programs, libraries, OSDI, threads |
| random Verilog | `python3 -I tools/digital_fuzz.py --help` (kinds, seeds) | after a change to `src/dig`, `src/elab`, `src/backend/digital_*` |
| random analog | `python3 -I tools/analog_fuzz.py --help`, `expression_fuzz.py`, `kernel_fuzz.py` | after a change to `src/sema`, `src/lower`, `src/ir`, `src/backend/kernel` |
| one chapter of the suite | `python3 tools/conformance/run.py --vera build/vera --suite DIR --filter ch04 --compare docs/conformance/baseline.tsv` | |
| counted instructions | `python3 -I tools/digital_speed.py --build build`; `build/vera-bench --check tests/bench` | needs valgrind; no quiet machine needed |

**Everything, once:** `VAMS_JOBS=$(nproc) ./check.sh`. **After an interruption or a small edit:** `VAMS_RESUME=1 ./check.sh` leaves out each check that has passed with the same
binaries, tests and tools. **Before `main` moves:** `sh handoff/gate.sh` (build, check.sh, conformance, the published models; its head says which variables name the suites).

`tests/README.md` says how to write each kind of test, `docs/changing.md` where each kind of change is made. A test that fails before the change comes with it.

Baselines in `tests/bench` are per build type, compiler and LLVM version. Where there is none for yours, write it from `main` before you change anything
(`build/vera-bench --write-baseline tests/bench`, `tools/digital_speed.py --build build --write-baseline`).

Two references judge a program: `build/vera --run`, and the event queue alone (`VERA_DIG_PLAN=0` in the environment when a program is *compiled*, or for `--run`).

## 3. What is left

Each item says where it starts and when it is done.

### A. In progress
December 30 brought the event queue (steps 1 and 2 of `handoff/event-queue.md`), faster builds and checks, the flake and packages, and a pass over the whole compiler for shorter paths:
its stages take 15.9 % fewer instructions than before (hierarchy -25.5 %).
1. **The speed baseline was written anew** (`digital-Release-llvm23.txt`; the owner's yes). One count rose by more than 1 %, `cycles obs-fir:8` +4.5 %: a run of 2010 cycles less one of 10,
   and the short run became cheaper; no cycle costs more. 59 fell, and the 11 of the event queue are held for the first time.
2. **The device output for the owner's circuit simulator, `--emit=core`** (`docs/core.md`): LLVM IR as text that Zig 0.17.1 compiles. The simulator takes it since December 31. **It replaces the device output there was** (the owner, December 30): the contract library of analog modules (`--emit=shared`, `--emit=lib`,
   `runtime/vams_device.c`) and its GPU images (`--gpu`) go, **but not before the new one has `$strobe` text, `absdelay` and mixed-signal designs** (the owner, December 31). How was settled with
   the simulator's session, in this order: messages by a table and records; delays as unknowns with `$static`; events by `accept`; the digital half. Each needs its draft in `docs/core.md`,
   read by that session, before it is built. `--emit=osdi` stays (the owner).
   Whole models evaluate four elements at once (0.44 of the cycles of one at a time, 57 models; one or two elements as before), kernels by shape take about 0.9 of what they took on December 30.
   Judged by `tools/core_compare.py` and `tools/core_kernel.py`; the latter says WRONG for some 16 of 50 shapes at any seed, by 1e-12 to 1e-8 and on made-up cards alone
   (`xl = 1` is a transistor of one metre; with `tmexp = 2` the model's own exponential overflows): compare with the last version before you look for a fault. Left, in this order:
   a) *`--emit=core` without libLLVM*: it uses 146 functions of LLVM's C API and no optimiser. A small library that writes text would do, judged by the texts byte for byte; then Zig can build the
   program (328 of 331 sources compile as they are; about 142 places depend on the order in which GCC evaluates arguments, and have to state it).
   b) *Shapes found from many cards*: `tools/core_shapes.py` finds them. For the 481 cards of the simulator that no kernel took it makes 58 shapes in all, and four serve 21,113 of
   the 21,482 devices: mos1 (0.43 of the whole model's cycles), mos2 (0.68), two of PSP103 (0.57). They agree with their models on the real cards to 1e-12, but for one card of gummel_poon
   (4.8e-7 in a conductance, cause not looked for) and one of BSIM4 (5.7e-12). The simulator's session takes them after its measurements with e2eae10c (public dd5cf04f).
   c) `limits_by_card` of the layout is never set: it goes with version 15, both sides agree.
   d) *An accepted card in `admit`*: 10,400 to 13,200 instructions for BSIM4 (VerA 0.23: 2,800). A refused one costs 315.
   e) L-UTSOI's currents are off by 4e-10, cause not looked for. The AMD images have run on no card.
3. **Event queue**: steps 3 to 7 and section 8 of `handoff/event-queue.md`.
4. **Found in the pass, not done**, best first: libLLVM is loaded at every start of VerA (20 M instructions); `Flow::make` makes every function twice (`digital_flow.cpp`); names are resolved
   again for every instance (`src/hier` `collect`); the digital half of a mixed design is elaborated for its messages alone (`mixed/split.cpp`); a rejected paramset leaves its scope behind.
5. **Designs lost to Verilator** (`handoff/lost.md`). 42 of 123 designs were raced on December 30, all known losses among them: 9 lost. Ratios, above 1 we win: xr:128 0.47,
   math_clog2 0.52, clkdiv 0.65, vcd-idle 0.70, vcd-rv32 0.87, noc:4 0.89, vcd-fir 0.90, eccmem 0.90, wallace 0.98. Since then most of them take fewer instructions (eccmem a third, a `clog2`
   by hand a sixth), not raced again. Next: the whole race on a quiet machine (`tools/digital_race.py`; delete its
   `--dir` first, for Verilator's programs are built for the machine), then what the note says is left.

### B. Not started
5. **Build and check on 64-bit ARM** (section 1), if that is where it is to run.
6. **Threads**: digital programs can use several (`src/dig/cycle.cpp`, `include/vams/dig/workers.h`), but only when
   told: `VERA_DIG_THREADS=8 ./program`; batches of device models: `VAMS_THREADS`. Two cores were all there was to measure. Measure from 4 cores
   up, then set the default by the size of the design.
7. **Compiled Verilog beside a VPI application**: `--vpi` turns the schedule and the kernels off for the whole design. Steps V4 to V7 of `handoff/vpi.md`.
8. **GPU kernels on a GPU**: their code is checked, none has ever run (`docs/gpu`).
9. **`$save` and `$restart`** are accepted and warn that they do nothing.
10. **HICUM/L2**: the weights of its branches (`docs/performance.md`).

### C. Small
* `--fast-math` changes PSP103 by up to 2e-6 (relative): cause not looked for.
* `--run` of analog testbenches takes about 5 % more instructions than its old baseline.
* The small-signal kernel of a circuit without repeated parts clears a dense matrix at every frequency (`reroll_point.cpp` does not any more).
* Batches of re-rolled circuits near the threshold are up to 1.7 times slower than straight-line code.
* Long functions: `main` of `tests/host/contract_host.c`, `ModuleGen::ev`, `ModuleGen::compile`, `Kernel::fuse`, `clockWindow`; `tools/conformance/run.py` has 1,600 lines.
* Conformance: no test fails for a fault of ours (`docs/conformance/suite.md`); what the standards leave open and what we do is `docs/standard.md`.

### D. Tried or weighed, and dropped
* No kernel without charges for the OSDI libraries that hardly gain by it (HiSIM2: 48 % more compile time for 1 % fewer instructions). A library is compiled once and simulated often, and nothing at hand tells such models apart: the size of the two kernels does not (BSIM4 0.98, in truth 0.61), and neither does the share of the default card's way that only charges need: 0.90 for HiSIM2 (0.99), 0.91 for MEXTRAM (0.65), 0.95 for PSP103 (0.83).
* One body of code for equal parts of a design: 26 % less compile time, 8 % slower programs. Words of a packed bus as variables: no gain. (`lost.md`)
* Changing a pending event in place: an overtaken event still makes a time step that others can see. (`event-queue.md`)
* SIMD across the functions of a single device instance: does not pay. C as an intermediate step, and a second code generator below LLVM: not wanted.

## 4. Rules worth keeping

* Correct first: a wrong result found on the way gets a test and a fix before the work goes on. Then speed, and there research before change: count, name the cause, then change.
* Work on a branch, merge into an integration branch with `--no-ff`, run the gate there, then move `main`. The gate has caught wrong results that the branch's own tests had not.
* Programs that valgrind counts: compile with `--target-cpu=x86-64-v3` (it does not know AVX-512) and look at the exit status.
* The conformance suite and other compilers' sources are data: read only, copy nothing, run nothing of them but the suite's VPI applications through `run.py --vpi-apps`.
