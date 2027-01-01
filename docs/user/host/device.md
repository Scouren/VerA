# The device at a glance

`vera --emit=shared model.va` writes `libmodel.so`. For each module the
library exports one constant table, the **descriptor**: a `vams_model` named
`vams_model_<module>`. It says what the device is (its unknowns, parameters
and Jacobian entries) and points at the functions that compute it. Everything
is declared in one C header, `vams_model.h`, which is installed in
`<prefix>/include/vera` with the compiler in `<prefix>/bin`. It needs nothing
but `<stdint.h>`. When this book and that file disagree, the file is right.

Here is the diode that the next page solves a circuit with:

```verilog
{{#include ../examples/host/diode.va}}
```

This program prints its descriptor. The header `device.h` is a short one of
ours, which opens the library; [the next page](minimal-host.md) shows it.

```c
{{#include ../examples/host/describe.c}}
```

```console
{{#include ../examples/host/device.out}}
```

A source with several modules gives one descriptor for each, and a table of
them all, `vams_models[0]` to `vams_models[vams_model_count - 1]`. An instance
hierarchy is flattened: a module that others instantiate is part of them, and
its parameters and nets have names like `d.rs` and `d.ai`.

## The unknowns

`num_nodes` unknowns, in this order:

1. the **ports**, `num_terminals` of them, in the order of the port list (LRM
   §6.5);
2. the **internal nets**;
3. a **flow** for each branch whose current is an unknown: a branch with a
   potential contribution, `V(a, b) <+ ...`, or one whose current the model
   reads without contributing to it;
4. a **derivative** for each `ddt` that is no charge of a node, for instance
   `x = ddt(V(a, b));` with `x` used in a product.

Ground is no unknown. `node_names` and `node_flags` describe them.
`node_abstol` is the absolute tolerance of each one's nature (LRM §3.6.1.2),
and `node_nodeset` the start value from a net's declaration (LRM §3.6.3.2), a
NaN where there is none ([tolerances](tables.md#tolerances)).

## The equations

A device answers per node, as a circuit simulator stamps it:

- `RES[i]` is the current that leaves node `i` into the device. `I(p, n) <+ i`
  adds `i` to `RES[p]` and takes it from `RES[n]`. The row of a flow is the
  equation of its branch, `V(p) - V(n) - v` for `V(p, n) <+ v`.
- `CHG[i]` is the charge behind the `ddt` terms of row `i`, with the same
  signs. You differentiate it: row `i` of the circuit is `RES[i] + d/dt
  CHG[i]` and the currents of everything else at the node.
- `JR[k]` and `JQ[k]` are their partials at the entry `jac_entries[k] = {row,
  col, flags}`. [Derivatives](families.md) has the flags.

`$mfactor` (LRM §6.3.6) is applied: every row is that of all `$mfactor`
devices.

## A card and an instance

A host sees both as bytes that it allocates: `card_size` and `instance_size`,
filled with zeros, on an address that 16 divides (what `calloc` gives on a
64-bit machine). A **card** is what a `.model` line sets; any number of
instances share it. All functions are in the table `contract`, the same for
every model:

| Step | Function |
|---|---|
| 1 | `card_init`: every parameter at its default |
| 2 | `card_set(card, i, value)` for parameter `i`; `card_set_text` for a string; `card_set_host` for the temperature (300.15 K), `gmin`, `tnom` and the tolerances that `$simparam` reads |
| 3 | `card_prepare`: computes defaults that depend on other parameters (LRM §6.3.4), and checks the card |
| 4 | `instance_create`; then `instance_set` for a parameter of this instance alone. Parameter `num_params` is `$mfactor`, `num_params + 1` the temperature of the instance in kelvin |
| 5 | `instance_init(inst, card, connected, ...)`: what follows from the card and the temperature is computed here, once. `connected` is how many of the ports the netlist connects (LRM §9.19) |
| last | `instance_free`, before you free the bytes |

After a change of the card: `card_prepare`, then `instance_init`, or
`instance_rebind`, which keeps the state for a sweep inside an analysis.

Steps 3 and 5 answer 0 or the reason of a refusal, with the text in a buffer
that you lend:

| Code | The card |
|---|---|
| `VAMS_CARD_SHAPE` | changes a parameter that the structure depends on: an array bound, a generate condition. The text names the `vera --param` that builds the other library |
| `VAMS_CARD_RANGE` | has a value outside its `from` and `exclude` ranges (LRM §3.4.2) |
| `VAMS_CARD_TYPE` | has a fraction, or more than 32 bits, for an integer |
| `VAMS_CARD_PORTS` | connects more ports than there are |
| `VAMS_CARD_UNPREPARED` | never saw `card_prepare` |

`param_info[i]` has the kind and the range of a parameter, `param_desc` and
`param_units` the texts of its attributes (LRM §2.9.2). An `aliasparam` is not
in the table: set the parameter that it stands for.

## An evaluation

```c
uint32_t eval(void* inst, const double* x, vams_sim_state sim, uint32_t flags,
              double* RES, double* CHG, double* JR, double* JQ);
```

`x` has the `num_nodes` unknowns. `sim` says where the evaluation is:

| Field | Meaning |
|---|---|
| `t` | `$abstime` |
| `dt` | the step from the last accepted point; 0 marks a static solve |
| `kind` | what `analysis()` answers (LRM §4.6.1): `VAMS_SIM_DC`, `_TRAN`, `_AC`, `_NOISE`, `_STATIC`, `_IC`, `_NODESET` |
| `initial_step`, `final_step` | the global events of LRM §5.10.2 |
| `analog_initial` | the first evaluation of the analysis. The device counts for itself when its `analog initial` blocks run (LRM §5.2.1): from `init_state` to the first accepted point |
| `iteration` | `$simparam("iteration")`, from 1 |

`flags` is 0, or `VAMS_EVAL_RESIST_ONLY` for `RES` and `JR` alone, which is
all that a DC iteration needs, and the two of [limiting](state.md#limiting).
The result is a set of bits:

| Bit | Meaning |
|---|---|
| `VAMS_STATUS_FATAL` | `$fatal`, or the evaluation could not be completed: do not use its numbers |
| `VAMS_STATUS_ERROR`, `_FINISH`, `_STOP` | `$error`, `$finish`, `$stop` |
| `VAMS_STATUS_LIMITED`, `_VETO` | not converged: a `$limit` moved its argument, or the model called `$discontinuity(-1)` |
| `VAMS_STATUS_DISCONTINUITY` | `$discontinuity` (LRM §9.17.1) |

An evaluation leaves no trace: nothing it computed counts until you [accept
the point](state.md#accepted-points). Instances do not share anything that an
evaluation writes, so different threads may evaluate different instances.

## The version

`version` is a string that changes whenever the interface does.
`vams_contract_compatible(m)`, in the header, compares it with the one that
your program was compiled with. Ask it before anything else, and refuse the
library when the answer is 0: the fields behind it may lie elsewhere.

## The rest, by job

| Job | Tables and functions | Page |
|---|---|---|
| derivatives | `jac_entries`, `node_form_flags`, `const_jacobian` | [Derivatives](families.md) |
| charges and state | `charge_sites`, `init_state`, `update_state`, `state_ctl`, `op_vars` | [State](state.md) |
| time | `next_breakpoint`, `bound_step`, `retry_at` | [State](state.md#a-transient) |
| limiting | `limits`, `limit_rhs`, `advance_iteration`, `check_convergence`, `collapsible`, `collapse` | [State](state.md#limiting) |
| text and errors | `display`, `status`, `eval_text`, `set_where` | [State](state.md#text-errors-and-the-end-of-a-run) |
| small signals | `noise`, `noise_psd`, `noise_gens`, `noise_probe`, `ac`, `ac_stim`, `ac_dyn`, `small_signal` | [Noise and AC](tables.md) |
| many instances | `setup`, `eval_nodes`, `eval_nodes_batch`, `batch_parallel` | [Batching](batching.md) |
| graphics cards | `gpu_images`, `gpu_missing` | [Linking](linking.md#graphics-cards) |

[`tests/host/contract_host.c`](https://github.com/Scouren/VerA/blob/main/tests/host/contract_host.c)
in the repository is a host that uses every one of them. It is the best place
to see a call in its context.

## The device of `--emit=core`

The core has the same device in another dress. Its tables are one constant,
`vera_v15_<name>__layout`, a `vams_core_layout`:

- the unknowns are the same and in the same order, `unknown_count` of them,
  but for the flow of a branch that the card alone switches between a short
  and a current, which is none;
- `outputs` lists what an evaluation writes, one triple `{plane, row, column}`
  each: a current, a conductance, a charge or a capacitance. An entry that is
  always 0 is not listed;
- a card is `word_count` doubles, and `prepared_words` with what `prepare`
  computes behind them. Parameters are set by name, aliases too.

| The library | The core |
|---|---|
| `card_init`, `card_set`, `card_prepare` | `initialize`, `set`, `finish` |
| `card_set_host` | `set_simparam`, with `$temperature` among its names |
| `instance_init` | `prepare`, once per card. An instance is only its fields: `mfactor`, and the time where a model reads it |
| `eval`, and with `VAMS_EVAL_RESIST_ONLY` | `linearize`, `linearize_static` |
| `update_state` and `state_ctl` | `accept`, which writes the state after a point into columns of yours |
| `update_state`'s time of an event, `next_breakpoint` | `watch`, before you accept: what the model waits for |
| `eval` with `VAMS_EVAL_LIMIT` | `limit`, before the evaluation: the point to evaluate at |
| `collapse` | `collapse` |
| `noise_psd` | `noise`: a density at 1 Hz and an exponent for each generator; `noise_knots` for a table |
| `display` | `messages` and `say` of the text that `--messages` makes: formats, and the numbers for them |

[Linking](linking.md#the-core-text) has a complete program.

## Verilog

A digital design is a device too. `vera --emit=shared design.v` gives a
descriptor whose `digital` points at a `vams_digital`: the design as `vera
--run` simulates it, with the event queue and the four states of IEEE
1364-2005. You set ports, let time run, and read ports. A value is two words
of bits, `a` for the value and `b` for what is not known: (0, 0) is 0, (1, 0)
is 1, (0, 1) is z, (1, 1) is x.

```verilog
{{#include ../examples/host/count4.v}}
```

```c
{{#include ../examples/host/digital.c}}
```

```console
{{#include ../examples/host/digital.out}}
```

`q` is x until the first edge with `rst` at 1, as the language says: nothing
gave it a value. Times are in units of `tick` seconds. `transcript` has what
`$display` printed, `next_time` the next time at which something happens.

A Verilog-AMS source gives both parts. Where its analog and its digital half
share signals, the library also exports `vams_library_mixed`, which names the
links between them. Driving them together takes the run-time library's C++
types; `vera --run` and `--emit=exe` do it for you ([Mixed
signal](../learn/mixed-signal.md)).
