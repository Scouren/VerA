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

## One generator of device-model kernels

The planned kernels, kept here until December 24 for their batches, are gone: docs/notes/one-kernel.md.
