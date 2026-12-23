# tests-lean: what the tests see of compiled Verilog

Why: every wrong result of a compiled digital program found on 23 December 2026 was in code that
`check.sh` did not run, or that no test compared (`digital_cycle.cpp`: 62 % of its lines).

| check | where | what it finds |
|---|---|---|
| all eight kinds of generated designs | `check.sh`, `tools/digital_fuzz.py` (scratch files in the system's directory, never the current one) | lanes, packs, parts and gated entry of the clocked kernels |
| sharing keys | `unittests/test_sharing_keys.cpp` | two instances that share machine code though they differ: every field of every instruction, expression, lvalue, variable and driver is changed, one at a time; `dig::Canon`, `cyc::Shape` and the re-roller's key must notice, or the per-member table, or the field stands in the test with the reason |
| verifier | `--verify-each`: `src/dig/verify.cpp` (bound tables, static schedule), `src/backend/digital_verify.cpp` (components); the generated designs and the fuzzer run with it | a reader that not every change marks, a net evaluated by events in part, lanes that differ, two components that keep one variable, ids out of range; an internal error names it |
| output of the speed designs | `tools/digital_speed.py` | the program of 2,010 cycles prints what `--run` prints |
| the driver under fuzzing | `tests/fuzz/fuzz_frontend.cpp`, stage `run` | crashes behind `runCompiler`: `--run` and `--emit=rtlil` of Verilog, each seed and one in sixteen mutations; `Options::eventBudget` bounds a runaway |
| more routes | `vamsc-test --exe-vs-run`: `threads:` (two threads), `events:` (`tests/bench/rtl` without the static schedule), `plain:` (the library of a split design without `--testbench-device`) | |

## A new operation or a new field

* `EOp`, `LOp`, `SOp`: `include/vams/dig/operands.h` does not compile until the operation says what its
  operands are. The verifier checks its ids from there, the key test changes them.
* A field of `Expr`, `LVal`, `Instr`, `Decl`, `ObjRt`, `Driver` or `ir::Inst`: the structured binding in
  `test_sharing_keys.cpp` does not compile. Change it there; if the test then says that instances which differ in it
  would share code, put it in the key, or name it with the reason why no generator reads it.

## Checked against the bugs of that day

With `RepeatBegin` taken out of `Canon`, or the range of an indexed target out of `Shape`, the key test
fails and names the field (58d75d7, 4602b92). With the fix of 044e61d taken out of `plan.cpp` the verifier refuses both of
its test designs. The re-roller's key does not hold the number of a branch flow (`AOp::FlowUnknown`): no body has
one there today (they are read as nets); `planRoll` now refuses such a body.
