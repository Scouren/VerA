# The outputs: what each is, does and does not do

| Output | Option | Made from | Held to |
|---|---|---|---|
| transcript | `--run` | the AMIR interpreter, the digital kernel | goldens checked by hand, both standards clause by clause, the conformance suite |
| program | `--emit=exe` | the point form with the same runner; compiled processes with the same kernel | `--run`, byte for byte |
| contract library | `--emit=shared`, `--emit=lib` | the node form, `runtime/vams_device.c` | the interpreter; a C host; `--run` |
| device for a simulator | `--emit=core` | the node form as LLVM IR text, or with `--shared` as a library that needs no other | `--run`; VerA 0.23.0 beside it |
| digital file for a simulator | `--emit=core --digital` | the compiled processes as LLVM IR text, `libvamscore.a` with the digital kernel | `--run`; circuits with closed forms |
| OSDI library | `--emit=osdi` | the node form, `runtime/vams_osdi.c` | the same, and ngspice 47 beside openvaf-r |
| RTLIL | `--emit=rtlil` | the elaborated design, no LLVM | `--run`, Yosys 0.72 |
| GPU image | `--gpu=nvptx64`, `--gpu=amdgcn` | the node form | the CPU's bits, on a CPU and on an NVIDIA card; **no AMD card has run one** |

Their own documents: [core.md](core.md) and [core-mixed.md](core-mixed.md), [osdi.md](osdi.md), [rtlil.md](rtlil.md), [gpu/README.md](gpu/README.md), Verilog programs in [digital.md](digital.md), programs with
VPI applications in [vpi.md](vpi.md).

## The transcript (`--run`)

Exit status of an analog or mixed run: 0; 1 a failed run or an error in the source; 2 wrong options or an unknown testbench line; 77 the testbench asks for
something the runner cannot express. Of a Verilog run: 0; 1 an error in the source; 3 an error at run time. `$fatal(2)` ends with 2.

## The program (`--emit=exe`)

* **Of an analog or mixed source with a testbench**: `./model [--param NAME=VALUE]... [--tolerance=...]` runs the testbench and prints what `vera --run`
  prints, standard error and exit status included. The point form does the interpreter's operations in the same order, so it gives the same doubles. A parameter the
  structure depends on is fixed when the program is built; the program holds one structure per value that a `//! psweep` asks for (at most 64).
* **Over a library**: `./model --device=lib:./libmodel.so` or `--device=osdi:./model.osdi` drives the same testbench through a library built from the
  same source with `--testbench-device`. That is how the libraries are compared with `--run`.
* **Of an analog source without a testbench**, or with other arguments: `./model a=0.6 c=0` prints the node form at a point; `--batch N` checks the batch
  kernel, `--bench N [--instances K] [--threads T]` times the kernels, `--list` lists the models.
* **Of Verilog**: takes `+plusargs`, prints what `--run` prints.

## The contract library (`--emit=shared`, `--emit=lib`)

**To be replaced by [`--emit=core`](core.md)** for analog modules, once that passes what this passes.

One C header, `runtime/vams_model.h`, is the whole interface: a table `vams_models` of descriptors (`vams_model_<module>`) with names, parameters, the pattern of the
Jacobian, and a table of functions. A host must compare `VAMS_CONTRACT_VERSION` exactly: **the interface is versioned, not stable, and no program outside
this repository uses it.** `tests/host/contract_host.c` is a complete host and the best place to read how to call it.

* **Unknowns**: ports first, internal nets, one per branch flow that is an unknown, implicit unknowns for `ddt`s that are no charge of a node; with
  tolerances and nodesets.
* **Card and instances**: `card_set`, `card_prepare` (types, ranges, dependent defaults), `instance_create`, `instance_set`, `instance_init`.
* **Evaluation**: `eval` per instance; `eval_nodes_batch` for n instances as a struct of arrays; `batch_parallel` over threads.
* **State** across accepted points (`init_state`, `update_state`, `state_ctl`), a retry time for located events, `next_breakpoint`, `bound_step`.
* **`$limit`**, collapsible branches, noise sources, AC stimuli and frequency-dependent terms, op-variables, display text, a status latch.
* **Verilog**: a model of kind `vams_digital`: the design as `--run` simulates it (`create`, `set`, `run_until`, `get`, `transcript`), and a two-state batch of n copies
  where the result cannot depend on the order of processes (`batch_refused` says why not).
* **Mixed designs**: the analog models with their digital half.
* `--emit=lib` links nothing: the host links `libvamsdev.a`, `libvamssim.a`, for Verilog `libvamsdig.a`.

### The node form

What a circuit simulator stamps, per node instead of per contribution:

* `RES[node]`: the current out of the node into the device; `I(p, n) <+ i` adds `+i` to `RES[p]`, `-i` to `RES[n]`; ground has no row. The row of a branch flow is
  its branch equation.
* `CHG[node]`: the charge behind the `ddt` terms. The simulator differentiates: row k is `RES[k] + d/dt CHG[k] = 0`.
* `jac_entries[k] = {row, col, flags}`, sorted: `JR[k]` is dRES/dV (if `VAMS_JAC_RESIST`), `JQ[k]` dCHG/dV (if `VAMS_JAC_REACT`), each with the time it is known:
  constant, by the card, by the temperature, by the bias.
* `eval_nodes_noise` fills `vams_env.noise` for the point just evaluated; `eval_nodes`, `_resist` and `_batch` leave it alone. Through the contract: `noise_psd`.
* `$mfactor` multiplies every row.

`vera --dump=kernel model.va` prints it for a model:

    node form: 10 Jacobian entries (10 resistive, none depends on the bias, 2 reactive, none depends on the bias)
      current into: a b n1 n2
      charge into: n1 n2
      (n1, n1)  resist:param  react:param

### What a library does differently from `--run`

* `ac_stim` and noise are small-signal sources: 0 in a large-signal evaluation, where the reference evaluates a value in an `ac` analysis.
* What OSDI cannot say is in [osdi.md](osdi.md).

## Which libraries a result needs

The run-time archives stand next to the compiler (or in `$VERA_RUNTIME_DIR`, `--runtime-dir`):

| Archive | From | In |
|---|---|---|
| `libvamsrt.a` | `runtime/vams_main.c` | programs |
| `libvamstb.a` | `runtime/vams_tb.cpp`, `vams_tb_lib.cpp` | programs with a testbench |
| `libvamsdev.a` | `runtime/vams_device.c`, `vams_owned.c`, `vams_limit.c`, `vams_calls.c`, `vams_batch.c`, `vams_pool.c`, `src/gm` | programs, shared and OSDI libraries |
| `libvamsosdi.a` | `runtime/vams_osdi.c` | OSDI libraries |
| `libvamssim.a` | `src/sim` | all, the members that are used |
| `libvamsdig.a` | `src/dig`, parts of `src/elab`, `runtime/vams_dig*.cpp` | whatever has digital behaviour |
| `libvamsvpi.a` | the front end without LLVM, `src/vpi` | programs that take VPI applications |
