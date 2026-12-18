# backend-digital: compiled digital Verilog (and the hooks it needs)

Notes of the `backend-digital` branch, written to be merged into README.md.

## M1: executables are elaborated with the testbench's structural parameters

`vamsc --run` elaborates a source with a `//!` testbench with the values of `//! param`
(the first value of each) as the top module's parameter defaults (`addTestbenchOverrides`,
src/hier/flatten.cpp), so a generate construct or an instance that depends on one is the
one the run sees. `--emit=exe` builds a program that runs the same testbench, so it now
does the same. Fixed: `verilog-a/ch06_hierarchy/{generate_if,generate_case_unsupported,
generate_implicit_region_unsupported,generate_loop_count_parameter_override}.va` via exe.
Limit: a structural parameter is fixed when the program is built; `./model --param` cannot
change which generate arm exists.

## Hooks in other tracks' files

| File | Hook |
|---|---|
| `src/hier/flatten.cpp` | `addTestbenchOverrides` also for `--emit=exe` |
