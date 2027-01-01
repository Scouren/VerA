# VPI applications

A VPI application (IEEE 1364-2005 clauses 26 and 27, Verilog-AMS clauses 11 and 12) is C code built as a shared library and
loaded into a run or into a program:

    cc -shared -fPIC -I include/vams/vpi app.c -o app.so
    vera design.v --run --vpi=./app.so                          # repeatable
    vera design.va --run --vpi=./app.so --vpi-testbench=app.c   # the banner of the application (` *! ` lines) is the testbench
    vera design.v --emit=exe -o t --vpi=./app.so && ./t         # the same from a program; ./t --vpi=./other.so loads another

`vlog_startup_routines` run before elaboration (before semantic analysis of an analog design), so the system tasks and functions
they register are known when calls are bound. The transcript is written as it happens, between the application's own output; an analog
run's transcript goes to the standard error.

## Where what is

| | | |
|---|---|---|
| header | `include/vams/vpi/vpi_user.h` | Annex G, and the analog values, callbacks and object types of Verilog-AMS |
| core | `src/vpi/vpi.cpp`, `vpi.h` | the C entry points (exported through `vpi.dynlist`), handles (`vpi::Obj`), error status, string buffers, callbacks, registration, files; it asks the current `vpi::Host` |
| digital objects | `src/run`, `Sim::VpiHost` | scopes, declarations, primitives, statements and expressions (bound when asked for), paths and timing checks, attributes, drivers and loads; values, scheduled puts, force; every callback of 27.33 |
| analog objects | `src/vpi/analog_host.cpp` | instances, nets, branches, natures, analog statements as written, quantities, `acb*` callbacks. It sees the runner through `RunObserver` (`include/vams/sim/run_observer.h`) |
| mixed runs | `src/vpi/mixed_host.cpp` | passes a handle to the half that made it |
| analog system functions | `src/vpi/analog_systf.cpp` | `vpi_register_analog_systf`: sema binds the call (`Analyzer::userSystf`), the interpreter calls `calltf` in every evaluation, and the partials of `derivtf` go into the Jacobian |

The kernel tells of events through virtual functions that run only under `Kernel::vpiOn`. Analog designs keep the tokens and the tree from before
flattening, because the application sees the design as written.

## Programs

An application may ask for anything of the source at any time. So a program made with `--vpi`, `--vpi-access=full` or
`--vpi-systf` **carries the text of its source files** and the command line, and does at every start what `--run` does with them
(`src/run/program_vpi.h`, library `vamsvpi`: the compiler without its back end). Consequences:

* who has the program can read the source; protected envelopes stay encrypted and need their key again;
* a digital design runs its compiled bodies if the tables hash to those they were made for, but without the static schedule and the kernels,
  because every event is told of; an analog or mixed design is interpreted, no faster than `--run`;
* every file the front end reads goes through `readSource` (`include/vams/source/file_table.h`), so the program answers from its copy.
  What the *run* reads (`$readmemh`, SDF, `$fopen`) comes from the disk.

A program made without these options contains none of this and refuses `--vpi`; so does every library.

## What an application costs

A run beside an application keeps every value, thread and driver where a routine can find it: no static schedule and no kernels ([digital.md](digital.md)), which can take a hundred times as long. An application that
nothing calls costs nothing: once the design is elaborated no callback of it is left (but `cbEndOfCompile`), and no call of its system tasks stands in the design. Then `vera --run` elaborates again without it, and a
program compiled with `--vpi` or `--vpi-access=full` runs the ordinary program, which it has beside the other one. Only the channels of `$fopen` stay those of a run beside an application (1364 27.22). Which of the
two it is, is decided when the applications have been loaded, by what they have registered.

There is no going over later. At the moment an application asks for something, it wants what a run with kernels has not kept, and to have it the run would have to begin again, without them.

## Limits

* `vpiReset` works in a digital `--run` only. Beside an application `$save` saves nothing and `$restart` is an error, so `vpi_put_data` and `vpi_get_data` refuse.
* `vpiInterModPath` keeps delays without effect on timing.
* The startup routines of an application run in the compiler too; an application for which that is wrong is described by `--vpi-systf`.
* `vpi_get_vlog_info` calls the product `vera`.

Tests: `tests/vpi` (`check: vpi`; `check.h` is the self-check of the applications), each as a run and as a program;
`unittests/test_vpi_program.cpp`. The conformance suite's own applications: `run.py --vpi-apps`, which compiles and runs them without a
network (`docs/conformance/README.md`).

`python3 tools/vpi_walk.py --vera build/vera [--filter F] [--every N]` loads an application into the sources of `tests/run` and
`tests/mixed` that asks every object for every property, relation, value and delay, and expects answers or errors, never a crash. It
takes hours on a sanitizer build (`--every 3`).
