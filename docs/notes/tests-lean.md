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

# Verilog-AMS libraries: one digital model (ABI 17)

Before: `--emit=shared|lib` of a Verilog-AMS source first compiled the whole source on trial; if that worked, its digital
processes became a two-state cycle model (HIR -> DMIR -> `DigitalFn`; `digital_init`, `digital_eval`). `always @(posedge clk)
q <= ~q;` gave 1, 0, 1 there; in the language, and under `--run`, q is x for ever. The tests did not see it: they build
libraries with `--testbench-device`, which always split. Now every library and every OSDI request splits.

| module of a library (without `--testbench-device`) | what it has |
|---|---|
| analog behaviour only | its analog model |
| digital behaviour only, not instantiated by another module | a model with `digital` (vams_digital) and no contract; one per top-level module, elaborated alone |
| both, sharing no signal | one descriptor with both parts; its continuous ports are not among the digital ports |
| both, sharing signals | the analog model, and the digital half as `vams_library_mixed`. One such module per library, from one input: a second one is an error (it used to be left without its digital half, silently), unless `--top` says which is wanted: then the other is no model of the library (nor is a connect module, ever) |

With `--testbench-device` nothing changed: the whole digital half beside the analog top module.
`vamsc-contract-host LIB --model M digital ACTION...` drives the digital part of a model that has both.
Gone with it: `--dump=dmir`, `./model signal=1 : ...` and `--digital` of a compiled program (it could no longer be reached:
an executable always splits), the query `module_dmir`, `tests/dmir/`, the last column of `hir_ops.def`.
A Verilog source that is only checked (`vamsc x.v`, neither `--run` nor `--emit`) no longer reports what the old lowering lacked.

README.md needs: lines 583 to 584 stay; the section on DMIR operations (`EXTEND(dmir-op)`, about line 866 to 878) and its tag in line 428
go; line 943 names ABI 17; the stage, dump and query lists (1808, 1817, 2035) lose `dmir`.
