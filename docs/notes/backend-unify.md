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
