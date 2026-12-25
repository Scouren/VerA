# VPI applications in compiled programs (branch `vpi-exe`)

    cc -shared -fPIC -I include/vams/vpi app.c -o app.so
    vamsc --emit=exe -o t design.v --vpi=./app.so
    ./t                          # prints what `vamsc --run design.v --vpi=./app.so` prints
    ./t --vpi=./other.so +plus   # another application instead, and plusargs

| option of the compiler | |
|---|---|
| `--vpi=<lib.so>` (repeatable) | loaded now, for the names, types and `sizetf` of its system tasks, and by the program at every start, unless the program is given others |
| `--vpi-access=full` | a program that takes `--vpi=`, compiled without an application |
| `--vpi-systf=<file>` | instead of loading an application now: its tasks, a line each: `$name task\|int\|real\|time`, `$name sized\|sizedsigned <width>` |

The program takes `--vpi=<lib.so>`, `+plusargs`, `--protect-key=`, `--protect-keys=`, `--protect-iv=`, `--param=` and
`--tolerance=`. A library (`--emit=shared|lib|osdi`) refuses these options, a program compiled without them refuses `--vpi=`.

## How it works

An application may ask for anything of the source, at any time. So the program **carries the text of every file the
compiler read and the command line, and does what `--run` does with them**: the same front end, the same `dig::Sim`,
the same VPI hosts (`src/run/program_vpi.h`). Nothing of the object model is described in an image.

* Files: `src/source/file_table.h`. The front end reads through `readSource`, `sourceExists` and `absolutePath`; while such
  a program is compiled a table records what was read and what was looked for in vain, in the program the table answers and
  the disk is not asked. What a *run* reads (`$readmemh`, SDF, `$fopen`, `$table_model` data) comes from the disk as ever.
* A digital design: its compiled bodies replace the interpreter's when `dig::hashTables` says the tables are the ones they were
  made for (else a warning, and the interpreter runs: right, slower). The storage is laid out before an application can read a value.
* `cbStmt`: bodies test `vd_hot::stepping` where a statement begins (only in these programs) and hand over to the interpreter,
  wherever the callback came from.
* An analog or mixed design is interpreted whole (`vams_vpi_analog_main`): the application sees the interpreter's evaluations. It is
  not faster than `--run`.
* `vpi_get_vlog_info` shows the command line of the same `--run`, with the program's own name in front.
* System tasks have the number in which elaboration meets them, not the one of their registration: applications may register in any order.
* Protected envelopes stay encrypted in the program; it is given the key again.
* `libvamsvpi.a` is the compiler without `src/backend`, `src/rtlil` and the driver of the back end; `libvams.a` is the rest. No
  LLVM in it. A digital program takes the parser, the elaborator and the simulator from it, not sema and the analog half.

Where to change what: a new file that the front end opens goes through `readSource`; an option that must not reach the program is in
`kNotRun` (`src/driver/options.cpp`).

## Limits

* Every event is told of, so the static schedule and the kernels are off (specification V4 is `--vpi-access=read|write`).
* The startup routines of an application run in the compiler too; one that must not is described by `--vpi-systf` (digital tasks only).

Tests: every test of `tests/vpi` runs as a program too, elsewhere; `unittests/test_vpi_program.cpp` (source deleted, other
applications, none); `tools/digital_fuzz.py --vpi`; `run.py --vpi-apps --via=exe`.
