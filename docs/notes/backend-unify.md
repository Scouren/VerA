# backend-unify: one digital kernel for `--run` and compiled programs

Notes of the `backend-unify` branch, written to be merged into README.md.

## The problem

`runtime/vams_dig_{kernel,systf,net}.cpp` (libvamsdig.a, namespace `vd`) was a copy of the
reference simulator's kernel and system tasks (`src/run/digital_*`, namespace `dig`) made
when the compiled digital path was written. The digital track kept improving the original
(path pulses, negative timing checks, SDF, extended VCD, library maps, VPI, ...), so the
compiled path fell behind (`run.py --via=exe`: Verilog 1100 vs 1142 on main b60afb0).

## The plan (direction: the up-to-date kernel becomes AST-free; the copy goes)

The copy is the older of the two; the original is the one that works. So the original's
run-time half moves into an AST-free library that both callers link, and the copy is
deleted.

| | before | after |
|---|---|---|
| kernel, system tasks, files, assign/force, PLA/queues, switches (run time), specify (run time), dumps, SDF | `src/run/digital_*.cpp`, methods of `dig::Sim` | `src/dig/*.cpp`, methods of `dig::Kernel` (`include/vams/dig/kernel.h`) |
| run-time structures (`Thread`, `Event`, `Instr`, `SOp`, `LVal`, `Driver`, `Gate`, `ContAssign`, ...) | `src/run/digital_sim.h` | `include/vams/dig/kernel.h`, same names, same namespace `vams::dig` |
| elaboration and binding (statements -> instructions, lvalues, drivers, specify/switch binding), library maps, the VPI host, the `--run` driver | `src/run/digital_*.cpp` | unchanged place: `dig::Sim : elab::Elaborator, dig::Kernel` |
| compiled program's kernel | `runtime/vams_dig_{kernel,systf,net}.cpp` (`vd::Rt`) | deleted; `runtime/vams_dig_main.cpp` runs a `dig::Kernel` read from the image |
| image | `vd::Image` (a second set of structures, converted field by field) | the Kernel's own tables + `elab::Design` + the interner, serialized (`src/dig/image.cpp`) |

* `dig::Kernel : elab::ExprEval` holds `elab::Design&` and `StringInterner&` (both AST-free)
  and every table the binder fills. It never sees the syntax tree. What the run asks of
  the syntax goes through a few virtual hooks: `report` (a run-time diagnostic at a node),
  `isStringLiteral`, `dumpfileText`, `printtimescaleName`, `pathDelayValues` (SDF LABEL).
  `Sim` answers them from the AST; a compiled program from tables the compiler recorded.
* VPI: the kernel calls virtual hooks (`vpiChanged`, `vpiExecute`, `vpiBeginSlot`, ...,
  no-ops in the kernel) guarded by `vpiOn`; `Sim` overrides them as today
  (`digital_vpi.cpp` keeps its place and its code).
* Compiled code: `Kernel::runCode` runs a body's generated state machine when the
  program has one, else `step`; `vd_hot` (what generated code reads) lives in the kernel.
* Library: `vamsdig` = `src/dig/*.cpp` + `src/elab/{design,eval,systf}.cpp` +
  `src/base/logic.cpp`; the compiler library `vams` links it (as it links `vamssim`).
  CMake checks that `src/dig` includes no front-end header.
* The digital half of a mixed design: one `DigitalHalf` over `dig::Kernel` in `src/dig`,
  used by `src/mixed/run.cpp` (--run) and by compiled mixed programs.

For the digital-vpi track: after this lands, kernel code lives in `src/dig/`; `Sim`
member functions that are run-time behaviour are `Kernel` member functions. Code in
`digital_vpi.cpp` that calls them through `Sim` keeps compiling unchanged.
