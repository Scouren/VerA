# Derivatives and the Jacobian

Newton's method needs the partial of every residual by every unknown. A VerA
device gives them with the residual, from the same evaluation. This page says
which partials there are, how good they are, and which of them you can keep
from one iterate to the next.

## Exact by construction

The compiler differentiates the source: every operation that computes a value
also computes its derivatives by the chain rule (forward-mode automatic
differentiation). Nothing is a difference quotient and nobody writes a
derivative by hand, so the Jacobian is that of the residual to rounding. Where
the source branches, the partials are those of the arm that was taken.

Take the diode with a junction capacitance added:

```verilog
{{#include ../examples/host/cdiode.va}}
```

This program prints each entry beside a central difference of the residual,
which is the check to run on a new model:

```c
{{#include ../examples/host/jacobian.c}}
```

```console
{{#include ../examples/host/jacobian.out}}
```

The two columns agree in every digit shown. One of them by hand: the
junction's conductance is `is / Vt · exp(V / Vt)`, which at V(ai, k) = 0.62 V
and Vt = 25.8649 mV is 9.9455 mS. Row `ai` has it beside the 0.1 S of `rs`.

## Which entries there are

`jac_entries` lists the places that can be something else than 0, sorted by
row and then by column. Its flags say what each has:

| Flag | Meaning |
|---|---|
| `VAMS_JAC_RESIST` | a partial of `RES`, a conductance: `JR[k]` |
| `VAMS_JAC_REACT` | a partial of `CHG`, a capacitance: `JQ[k]` |

An entry without a flag never has that part, and `eval` does not touch the
element: fill both arrays with zeros once. A place that is not in the list is
always 0, so the list is the sparsity pattern of your matrix. The reverse does
not hold: a listed entry may be 0 at a point, or with a card.

A row can have a residual and no entry at all, for instance the constant
current of `I(p, n) <+ 1m`. `node_flags` says which rows are written:
`VAMS_NODE_RESIST` and `VAMS_NODE_REACT`.

## When a value is known

Most entries of a compact model do not depend on the bias. Each has the time
at which its value is known, `VAMS_JAC_RESIST_TIME(flags)` and
`VAMS_JAC_REACT_TIME(flags)`:

| Time | The value |
|---|---|
| `VAMS_TIME_CONST` | is a constant of the model |
| `VAMS_TIME_PARAM` | follows from the card |
| `VAMS_TIME_TEMP` | follows from the card and the temperature |
| `VAMS_TIME_BIAS` | may change at every evaluation |

An entry of the first three kinds is the same at every point of this instance
until its card or temperature changes. `const_jacobian(inst, JR, JQ)` writes
those entries and no others, so you can stamp them once and add only the rest
at each iterate. The program above checks that they equal what `eval` gives.
In the listing, the entries of `rs` and of `cj` are known by the card; the
junction's conductance is known by the bias.

Two flags of the whole model save you the search. `node_form_flags` has
`VAMS_NODES_CONST_RESIST` when no conductance depends on the bias, and
`VAMS_NODES_CONST_REACT` when no capacitance does. With both the device is
linear, and a transient with a constant step needs one factorisation.

## The core's outputs

A device of `--emit=core` has no separate residual and Jacobian. Its layout
lists the outputs of an evaluation, each with a plane: `VAMS_CORE_F` a
current, `VAMS_CORE_G` its partials, `VAMS_CORE_Q` a charge, `VAMS_CORE_C` its
partials. You give a pointer for every output, so an evaluation can write
straight into your matrix. Three more answers help:

- `linearize_static` computes the first two planes alone, for DC.
- `dc_pattern` says for a card which unknowns the current of each row depends
  on: with this card, not for the model at large. The gate of a transistor
  without leakage has none.
- `constant` in the layout is 1 for a device whose whole answer is one
  evaluation at 0: a resistor, a capacitor, a source.

With an `iterate` in the call, the currents come back carried along their
tangents to that point, which is what a companion model stamps after limiting.
[`docs/core.md`](https://github.com/Scouren/VerA/blob/main/docs/core.md) has
the rules in full.

## Arithmetic

Values and partials are doubles everywhere. VerA brings its own `exp`, `ln`,
`pow` and the rest, one implementation for the interpreter of `--run`, every
library and every width of vector, so a result does not depend on the C
library of your machine or on the size of a batch. Operations are not
reordered either. `--fast-math` gives that up for some speed.

## The width of a batch

`eval_nodes_batch` computes several instances side by side, one in each lane
of the processor's vector registers. How many is `vector_width` in the
descriptor: what the processor has, or what you ask for with
`--vector-width=2`, `4` or `8`. It changes the speed and no number.
[Batching](batching.md) shows the arrays.
