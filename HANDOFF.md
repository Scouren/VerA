# Handoff: what is left, and how to build and test step by step

State of December 31, 2026. The zip is a git clone with its history. Branch: `main` (all checks passed). `handoff/` beside the sources holds the research notes the open work rests on, the full gate as a script, and working rules for Claude Code (`handoff/CLAUDE.md`: copy it to
the top of the checkout to use it).

## 1. First build on a new machine

    sudo apt install g++-13 cmake ninja-build lld ccache python3 valgrind clang-format-18 llvm-18     # Ubuntu 24.04
    cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
    cmake --build build
    build/vamsc --run docs/examples/diode.va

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
December 30 brought the event queue (steps 1 and 2 of `handoff/event-queue.md`), faster builds and checks, the flake and packages, and a pass over the whole compiler for shorter paths:
its stages take 15.9 % fewer instructions than before (hierarchy -25.5 %).
1. **The speed baseline was written anew** (`digital-Release-llvm23.txt`; the owner's yes). One count rose by more than 1 %, `cycles obs-fir:8` +4.5 %: a run of 2010 cycles less one of 10,
   and the short run became cheaper; no cycle costs more. 59 fell, and the 11 of the event queue are held for the first time.
2. **The new device output, `--emit=core`**: LLVM IR as text, without a target, that Zig 0.17.1 compiles, for the owner's circuit simulator, in place of VerA. The contract is the
   simulator's `docs/MODEL_COMPILER.md`. **It replaces the device output there is** (the owner, December 30): the contract library of analog modules (`--emit=shared`, `--emit=lib`,
   `runtime/vams_device.c`) and its GPU images (`--gpu`) go once the new one passes what they pass, **and not before devices of the new one have `$strobe` text, `absdelay` and mixed-signal
   designs** (the owner, December 31; how is being settled with the simulator's session: messages by a table and records, delays as unknowns with `$static`, events by `accept`, then the digital half).
   `--emit=osdi` stays (the owner). **The name becomes VerA, the licence is Apache 2.0** (the owner, December 31). The history is public as a branch of VerA's repository, with the owner as the only author: the same commits under other hashes than
   those of the checkout they were made in. Done (on `main` since December 31, `docs/core.md`): the output with
   limits, cold starts, noise and state; `$prev`; `$abstime`; 61 of 61 of the simulator's models come out, compared with VerA's by `tools/core_compare.py`; **kernels by shape** (`--shape`,
   `src/backend/straight/`), held to their models by `tools/core_kernel.py`. Whole models compute once in `prepare` what the card decides, and take 0.78 of VerA's cycles in the
   mean of 55 (`limit` and `linearize`; 1.94 at first). Over 1.02: vbic 1.08, r2_cmc 1.08, juncap200 1.04. A kernel's `window` runs on the host and, as an image, on an NVIDIA card
   (`--gpu=nvptx64`) with the host's bits; the one for AMD (`--gpu=amdgcn`) no card has run. **The finished set for the simulator's switch is `build-core/e6dfb895`** (made by
   `build-ref/core-set`, ignored by git; gate passed; no line of code differs from `ea7309f3`, only the layouts: `return_row`, and `constant` of `isource` and `vsource`); until the switch is on the simulator's main no other follows, but for a fault. L-UTSOI's currents are off by 4e-10, cause not looked for.
   **After the switch**, in this order (agreed with the simulator's session):
   a) *Shapes found from many cards.* No kernel admits 744 of the corpus's 3,178 cards: mos1 470 (no junction capacitance), mos2 116 (`nfs=0`; 65 of them with `vmax`), diode 79 (`rs=0`, or no
   `cjo`), bsim4va 33 (no `ad`, `as` with resistances or a body network), mos3 28 (`xj=0`), gummel_poon 7, psp103 6 (without `lov`). It needs no change of the compiler: the first card that nobody
   takes, alone in a shape file, gives a kernel; what its `admit` takes is done; and so on. Tried on 900 made-up cards of mos1, mos2 and diode: 26 shapes (2, 8, 16), no card
   left, 26 s on one thread, nearly all of it Zig. Six of the kernels compared with their models: within 1e-12 but for one card of mos2 with `vmax`, whose
   oxide was 1 m thick (`tox=1`, by the check's random settings): there the closed form of the quartic has 1 to 6 % of error in doubles, in model and kernel alike, against 50 digits. A tool in
   `tools/` is what is missing, and the cards. The simulator's session takes a shape for the devices it serves, and where its kernel needs at most two thirds of the whole model's cycles.
   b) *`admit`* is what reading a layout with thousands of unlike cards costs: 10,500 to 11,300 instructions for BSIM4 (VerA's 2,800), for it works the set-up out again before it looks. First
   what hangs on parameters alone, and out at the first no.
   c) *The order of a small kernel's operations* by a line in the shape file (see below), and `limit` of whole models, 1.18 to 1.32 of VerA's in mos1, 2, 3, 6 and 9.
   **What made whole models slow** and was found late, because default cards and a disturbed clock hid it: the derivatives of `$limit` calls in evaluations, a check of every output for
   being finite, integers kept as doubles, `$simparam` without a default taken for no number of the card, and the branch-free `pow`. Count cycles, with cards like those in use.
   **Small kernels**: `gummel_poon_npn_plain` stands at 1.16 of VerA's cycles at a width of 8, the others measured at 1.02 or less. What did not help: leaves read as late as possible;
   a bound on how far ahead `schedule` goes (bipolars 5 to 17 % faster, `diode_power`, `diode_zener` and three bipolars 15 to 23 % slower at a width of 4; a simulated window of
   48 to 224 operations does not tell which is which).
3. **Event queue**: steps 3 to 7 and section 8 of `handoff/event-queue.md`.
4. **Found in the pass, not done**, best first: libLLVM is loaded at every start of vamsc (20 M instructions); `Flow::make` makes every function twice (`digital_flow.cpp`); names are resolved
   again for every instance (`src/hier` `collect`); the digital half of a mixed design is elaborated for its messages alone (`mixed/split.cpp`); a rejected paramset leaves its scope behind;
   the small-signal kernel clears a dense matrix at every call (`reroll_point.cpp`).
5. **Designs lost to Verilator** (`handoff/lost.md`). 42 of 123 designs were raced on December 30, all known losses among them: 9 lost. Ratios, above 1 we win: xr:128 0.47,
   math_clog2 0.52, clkdiv 0.65, vcd-idle 0.70, vcd-rv32 0.87, noc:4 0.89, vcd-fir 0.90, eccmem 0.90, wallace 0.98. Next: the whole race on a quiet machine (`tools/digital_race.py`; delete its
   `--dir` first, for Verilator's programs are built for the machine), then what the note says is left.

### B. Not started
5. **Build and check on 64-bit ARM** (section 1), if that is where it is to run.
6. **Threads**: digital programs can use several (`src/dig/cycle.cpp`, `include/vams/dig/workers.h`), but only when
   told: `VAMSC_DIG_THREADS=8 ./program`; batches of device models: `VAMS_THREADS`. Two cores were all there was to measure. Measure from 4 cores
   up, then set the default by the size of the design.
7. **Compiled Verilog beside a VPI application**: `--vpi` turns the schedule and the kernels off for the whole design. Steps V4 to V7 of `handoff/vpi.md`.
8. **GPU kernels on a GPU**: their code is checked, none has ever run (`docs/gpu`).
9. **`$save` and `$restart`** are accepted and warn that they do nothing.
10. **HICUM/L2**: the weights of its branches (`docs/performance.md`).

### C. Small
* `--fast-math` changes PSP103 by up to 2e-6 (relative): cause not looked for.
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
