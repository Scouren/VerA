# backend-unify: one digital kernel for `--run` and compiled programs; exe == run

Notes of the `backend-unify` branch, written to be merged into README.md.

## The problem

`runtime/vams_dig_{kernel,systf,net}.cpp` (libvamsdig.a, namespace `vd`) was a copy of the
reference simulator's kernel and system tasks (`src/run/digital_*`, namespace `dig`) made
when the compiled digital path was written. The digital track kept improving the original
(path pulses, negative timing checks, SDF, extended VCD, library maps, VPI, ...), so the
compiled path fell behind (`run.py --via=exe`: Verilog 1100 vs 1142 on main b60afb0).

## M1: one kernel (direction: the up-to-date kernel became AST-free; the copy is gone)

| | before | after |
|---|---|---|
| kernel, system tasks, files, assign/force, PLA/queues, switches (run time), specify (run time), dumps, SDF | `src/run/digital_*.cpp`, methods of `dig::Sim` | `src/dig/*.cpp`, methods of `dig::Kernel` (`include/vams/dig/kernel.h`) |
| run-time structures (`Thread`, `Event`, `Instr`, `SOp`, `LVal`, `Driver`, `Gate`, `ContAssign`, ...) | `src/run/digital_sim.h` | `include/vams/dig/kernel.h`, same names, same namespace `vams::dig` |
| elaboration and binding, library maps, the VPI host, the `--run` driver | `src/run/digital_*.cpp` | same place: `dig::Sim : elab::Elaborator, dig::Kernel` |
| compiled program's kernel | `runtime/vams_dig_{kernel,systf,net}.cpp` (`vd::Rt`) | deleted; `runtime/vams_dig_main.cpp` runs a `dig::ProgramKernel` read from the image |
| image | `vd::Image` (a second set of structures, converted field by field) | the Kernel's own tables + `elab::Design` + the interner (`src/dig/image.cpp`, `include/vams/dig/image.h`) |
| mixed digital half | `DigitalAdapter` (src/mixed) and `RtHalf` (runtime), two copies | `dig::KernelHalf` (`include/vams/dig/half.h`), used by both |
| mixed links | planned twice (src/mixed/run.cpp, src/backend/digital_exe.cpp, the second without planes, selects, absdelta) | `mixed::mixedLinkPlan`, `mixedLinks`, `keepDigitalOutputs` (src/mixed), the plan travels in the image |
| options of a Verilog run | built twice (runDigital, buildDigitalExecutable; the second without libmap, --std, negative timing) | `digitalParseOptions`, `digitalRunOptions` (include/vams/run/digital_run.h) |

* `dig::Kernel : elab::ExprEval` holds `elab::Design&` and `StringInterner&` (both AST-free)
  and every table the binder fills. What the run asks of the syntax goes through virtual
  hooks: `report`, `reportNoProgress`, `isStringLiteral`, `nodeText`, `printtimescaleName`,
  `ensureCompiled`. `Sim` answers them from the AST; `ProgramKernel` (runtime/vams_dig.h)
  from `ProgramInfo`, which the compiler records for every node a run can ask about.
* SDF LABEL: path delays are bound as constant expressions whose parameter reads are
  recorded (`Elaborator::paramConstsOut`, `Kernel::paramConsts`); `Kernel::pathDelayValues`
  refreshes those constants and evaluates again, in both callers.
* VPI: the kernel calls virtual hooks (`vpiChanged`, `vpiExecute`, `vpiBeginSlot`,
  `vpiReadWrite`, `vpiReadOnly`, `vpiStatement`, `vpiStartOfSimulation`,
  `vpiEndOfSimulation`, `vpiCallTask`, `vpiCallFunction`), guarded by `Kernel::vpiOn`;
  `Sim` overrides them (`digital_vpi.cpp`). Keep these signatures stable.
* Compiled code: `Kernel::runCode` runs a body's generated state machine when the program
  has one, else `step`; `vd_hot` (what generated code reads) lives in the kernel; the
  `vd_*` entries are `src/dig/compiled.cpp`. A compiled delay passes its value's planes to
  the kernel (`vecDelayTicks`, `delayThread`: the signed/unknown rules are the kernel's).
* Storage: `Kernel::allocateStorage` gives every non-automatic declaration a slot before
  code is generated; the image carries the slots and the values elaboration initialised.
* Library: `vamsdig` = `src/dig/*.cpp`, `src/elab/{design,eval,systf}.cpp`,
  `src/base/logic.cpp`, `src/simd/dispatch.cpp` and the SIMD kernels (the interner's
  hash), `runtime/vams_dig_{main,mixed,lib}.cpp`; the compiler library `vams` links it.
  CMakeLists.txt checks that `src/dig` and the runtime entries include no front-end header.
  `build.sh` builds the same archive (not run on this branch).

## Keeping it so

* `vamsc-test --exe-vs-run` (a step of check.sh): every source of tests/run,
  tests/backend, tests/mixed and tests/vpi that runs (Verilog, or a `//!` testbench)
  through `vamsc --run` and through `vamsc --emit=exe` + the program; stdout, stderr and
  exit status must be equal. `tests/exe_vs_run.known` lists the known differences with
  their reason; a listed source that agrees again fails the step too.
* `run.py --compare-via`: the suite through `--run`, then every accepted fixture again
  through the program; lists the fixtures whose verdict differs (exit 1 if any).

## M2: the analog compiled path catches up

| | where |
|---|---|
| `$table_model` compiled: `vams_dev_table` (runtime/vams_device.c) calls vamssim's `vams_op_table_model` with the site's state and partials | cfg_kernel.cpp `tableModel` |
| `$analog_initial$`: `vams_env.analog_initial` (ABI 7, contract 0.7.0); set by a new card and a reset, cleared by an accepted point (vams_tb.cpp, vams_device.c), as AmirDevice/AmirMachine do | cfg_kernel.cpp `callN` |
| port branch flows `I(<p>)` and keyed branches (several branches over one pair of nets, LRM 3.12) in the point form (`eval_point`, executables); the node form still refuses them (`cfgKernelGap(m, skip, pointForm)`) | cfg_kernel.cpp `contributeTo`, `finish` |
| aliasparam names in testbench cards (and `aliasparam m = $mfactor`) | `TestbenchEmbed::aliases`, `vams_testbench.alias_names` |
| the runner's names of the unknowns (`I(<p>)` by "<p>") from the interpreter's device | `TestbenchEmbed::unknownNames`, `vams_testbench.unknown_names` |
| an array element outside its variable reads 0 / a write is dropped (no error), as lang-analog2 made the interpreter | cfg_kernel.cpp `memoryCell` |
| a loop past 200 000 000 instructions ends the evaluation ("evaluation did not finish ...", `VAMS_STATUS_RUNAWAY`) | cfg_kernel.cpp `backEdge` |
| an executable takes every analog module, contributions or not (VA0904 only for libraries) | src/driver/compilation.cpp |
| the batch lane loop copies its columns in a loop (a module with 8 876 memory cells took minutes in GVN) | cfg_kernel.cpp `emitLaneLoop` |

## M3: the interpreter's remaining rules through vamssim (analog3 M12)

| | where |
|---|---|
| domain errors (`sqrt`, `ln`, `log`, `ln1p`, `pow`, `asin`, `acos`, `acosh`, `atanh` outside their domain, `%` by 0): `vams_sys_domain_error` before the operation, in the point form, when `vams_env.domain_errors` is set (libvamstb sets it; OSDI and the contract do not) | cfg_kernel.cpp `domain`, `domainCall` |
| a task of an analog initial block: `vams_sys_initial_task` (through `vams_dev_task_wrapped`) | cfg_kernel.cpp `sysTask` |
| `$monitor` / `$fmonitor` end-of-body checks: the site in `what` bits 16..31, as AmirMachine::sysTask numbers it | cfg_kernel.cpp `sysTask` |
| an effect keeps its flags when a pass rebuilds the body (`kInitialTask`, `kMonitorEmit` reached only the interpreter, which runs the unoptimised AMIR) | src/ir/amir_rebuild.h |

## Scores

`run.py --compare-via` (all fixtures through `--run`, every accepted one again through
`--emit=exe` and its program; pass counts with the program's verdict where it ran):

| | b60afb0 (before) | f609e86 (M1) | final (main 9a0bea5 merged) |
|---|---|---|---|
| Verilog | run 1142, exe 1100 | 1142 / 1142, 0 differ | 1142 / 1142, 0 differ |
| Verilog-A | run 1369, exe 1340 | 1396 / 1340, 64 differ | 1506 / 1505, 1 differs (below) |
| Verilog-AMS | run 385, exe 313 | 385 / 373, 14 differ | 415 / 415, 0 differ |
| SPICE | 66 / 66 | | 68 / 68, 0 differ |

(The final Verilog-A row is the snapshot run, 1506 / 1503 with 3 differing, plus the two
fixes made after it, checked fixture by fixture: `pow_negative_base_runtime_exponent.va`
and `monitor_ignores_abstime.va`.)

The one fixture that differs: `verilog-a/ch04_expressions/modulo_integer_unused_zero.va`.
An integer `%` by zero whose result nobody reads: `--run` interprets the AMIR as lowering
produced it and fails the run (vams_sys_domain_error); the back end compiles the
optimised AMIR, where DCE removed the `%` (it is `Pure`). The fix belongs to the AMIR
passes: an op that can fail at run time (`%`, the domain-checked math functions, as the
abi-osdi note says of `$simparam`) must not be removed as dead.

## Limits

* Node form (OSDI, the device contract library): port branch flows, keyed branches and
  indirect branch assignments are still refused there (`cfgKernelGap(m, skip, false)`);
  only executables (`eval_point`) have them.
* A compiled program cannot load a VPI application (`--vpi` with `--emit=exe` is refused).
* `build.sh` was updated for the new library layout but not run.

## Changes outside the files of this branch's ownership

| File | Change |
|---|---|
| `src/elab/design.cpp`, `include/vams/elab/design.h`, `src/elab/bind.cpp` | `collectReads` moved to `Design` (the kernel needs it without the elaborator) |
| `include/vams/elab/systf.h`, `elaborator.h` | `kUserSys` at namespace scope |
| `include/vams/elab/elaborator.h`, `src/elab/bind.cpp` | `paramConstsOut`: the binder records the parameter reads it folds (SDF LABEL) |
| `src/mixed/run.cpp`, `mixed_impl.h` | `DigitalAdapter` over `dig::KernelHalf`; `mixedLinkPlan`, `mixedLinks`, `keepDigitalOutputs` shared with the back end |
| `src/driver/compilation.cpp` | testbench embed: aliases, unknown names, nodesets; executables take every analog module |
| `src/ir/amir_rebuild.h` | effects keep their flags |
| `CMakeLists.txt`, `build.sh`, `check.sh` | `vamsdig` (with the SIMD hash kernels), `--exe-vs-run` step |
| `tools/vamsc-test/main.cpp`, `tools/conformance/run.py` | `--exe-vs-run`; `--compare-via` |
