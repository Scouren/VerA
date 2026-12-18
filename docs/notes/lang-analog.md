# lang-analog: the analog language, the reference interpreter and the runner

Branch `lang-analog` owns the analog language (Verilog-A, LRM 2023 Annex C, and the
single-module analog parts of Verilog-AMS): semantic rules (`src/sema`, diagnostics
VA0600-VA0799), lowering to AMIR (`src/lower/lower_amir.cpp`), the reference interpreter
`AmirMachine` (`include/vams/ir/amir_machine.h`, `src/ir/amir_eval.cpp`), and the run-time
library `vamssim` (`src/sim/`, `include/vams/sim/`, `runtime/vams_sim.h`).

## `vamsc --run`

    build/vamsc --run model.va [--param NAME=VALUE ...]

reads the `//!` testbench of the file (grammar: `research/interfaces.md` section 5,
reader: `src/sim/testbench.cpp`), builds the device of the top module (the interpreter
behind `include/vams/sim/device.h`, adapter `src/run/amir_device.cpp`) and runs it with
the reference runner (`src/sim/runner.cpp`). Exit status 0 ok, 1 failed run, 2 usage,
77 the testbench uses a directive or construct the runner cannot express.
