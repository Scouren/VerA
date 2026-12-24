# lean: what went on December 24, and why nothing is lost

| gone | what does its work |
|---|---|
| the branch form (`--branch-form`, `eval`, `eval_batch`, `num_states`; `--branch`, `--ddt` of a program): **ABI 18** | the node form; `check: backend` compares it with the interpreter (current, charge, dI/dV, dQ/dV of every node), scalar and in a batch |
| LLVM's loop vectoriser behind `wfv.cpp` (`emitVectorLaneLoop`), and what told it of vector math (`vector-function-abi-variant`, `vamsc_masked_*`, `@llvm.used`) | `wfv.cpp` took every published model and all tests but one (strings in a phi); what it refuses runs one instance after the other |
| two searches for the noise generators, "exactly as" each other | `noiseStructure` (`include/vams/ir/noise.h`), for the interpreter and the kernels |
| two dump file writers | `DumpFile` (`vams/sim/vcd.h`), under `VcdWriter` and `EvcdWriter` |
| twins in the parser: task and function, `case` and `case generate`, `for` and `for generate` | `parseRoutineHead`, `parseCaseItems`, `parseForHeader` |
| encoders of protected envelopes | `unittests/test_protect.cpp`: only it wrote envelopes |
| `VAMSC_` `FLAT`, `CFG_LANES_LOOPS`, `BATCH_GROUPS`, `WFV`, `PREFETCH`, `ORDER`, `SPLIT_*`, `BIG_FUNCTION`, `NO_REALIGN`, `UNIT_SIZE`, `PORT_COLLAPSE`, `NO_LLD`, `LINK_DEBUG`, `WATCH_BUILDS` | the defaults they switched off |

## README

* 1140: `--nodes`, `--raw`, `--list` (no `--branch`). 1159: ABI 18, `vamsc-contract-0.18.0`. 1336, 1388 to 1390: out. 1803: "Node form, point form", without `--branch-form`.
* 1654: "the six kernels of `--branch-form` 0.42 s and 2.50 s" out. 897, 900: no `Eval`, no branch form.
* 898, 1351, 1729: every batch of a CFG module that can have lanes goes through `vectorizeLaneKernel`; LLVM's loop vectoriser has no part in it. 1737: the switch `VAMSC_WFV` is gone, the measurement stays.
* 2032, 2051: no DMIR.

## The planned kernels stay (measured again, December 24)

Each model compiled both ways by one compiler (Release, LLVM 23, `native` = AVX-512, load 5), time of the CFG kernel over the planned one.
OSDI: `ab_osdi time`, in turns, median of 3 processes; contract library: `./model --bench`, best of 7.

| | OSDI dc / tran, 1 instance | 64 | 1,024 | `eval_nodes` | `eval_nodes_batch` |
|---|---|---|---|---|---|
| EKV long channel | 0.94 / 0.93 | 1.09 / 1.09 | 1.11 / 1.11 | 0.98 | **1.37** |
| VCCS | 1.05 / 1.07 | 1.03 / 1.09 | 0.94 / 0.97 | 0.36 | 0.45 |
| current source | 1.00 / 1.00 | 1.15 / 1.08 | 1.11 / 1.04 | 2.36 | 1.62 |
| resistor | 1.00 / 1.00 | 1.05 / 1.03 | 1.04 / 1.04 | 2.70 | 1.80 |
| tests/backend/node_form_charge.va | 1.13 / 1.03 | 1.49 / 1.26 | 1.32 / 1.11 | 0.87 | 1.42 |
| tests/backend/run_options.va | 0.78 / 0.78 | 0.80 / 0.81 | 0.78 / 0.79 | 0.58 | 1.52 |
| tests/bench/ir/mos1.va | 0.92 / 0.86 | 0.87 / 0.84 | 0.87 / 0.85 | 0.75 | 1.36 |
| tests/bench/ir/coupled.va | 0.81 / 0.77 | 0.85 / 0.78 | 0.84 / 0.78 | 0.76 | 0.99 |
| tests/bench/ir/mosp60.va | 1.08 / 0.65 | 1.14 / 0.79 | 1.15 / 0.79 | 0.80 | 1.36 |

The first four are the published models that still take them. What the CFG family lacks is a batch as good as theirs; for one instance at a
time it is already the faster one on everything but the smallest models.
