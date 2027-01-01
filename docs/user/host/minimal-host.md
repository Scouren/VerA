# A minimal host

This page builds the smallest useful simulator around a VerA device: a C
program that solves one DC operating point by Newton's method. Everything else
in this part of the book adds to this loop.

## The circuit

A 1 V source drives a diode through a 1 kΩ resistor. The resistor and the
source belong to the host; the diode is a Verilog-A model with its own series
resistance, so it has an internal node:

```text
1 V --[ R = 1 kΩ ]-- a --[ rs = 10 Ω ]-- ai --[ junction ]-- k = ground
                     \_____________ diode.va _____________/
```

```verilog
{{#include ../examples/host/diode.va}}
```

The device's unknowns are its two ports and its internal node: `a`, `k`, `ai`.
The host grounds `k` and solves for `a` and `ai`.

## Opening the library

Every program of this part begins in the same way, so the beginning is a
header of its own, `device.h`:

```c
{{#include ../examples/host/device.h}}
```

Step by step:

- **The library.** `dlopen` loads it, and `dlsym` finds the descriptor of the
  module `diode` under the name `vams_model_diode`.
- **The version.** `vams_contract_compatible` compares the library's version
  string with the one of the header this program was compiled with. On a
  difference the host stops: nothing behind it is safe to read.
- **Memory.** The host allocates a card and an instance, filled with zeros. A
  model with events, text or files keeps more behind its instance;
  `instance_free` releases that.
- **The card.** `card_init` sets every parameter to its default, `card_set`
  changes one by its index, and `card_prepare` checks the ranges and computes
  the defaults that depend on other parameters.
- **The instance.** `instance_init` computes what follows from the card and
  the temperature, which is 300.15 K unless `card_set_host` says otherwise.

## The circuit and Newton's method

```c
{{#include ../examples/host/host.c}}
```

- **One evaluation per iterate.** `eval` writes one residual per unknown: the
  current that leaves that node into the device. It writes the partials into
  an array with one element per entry of the Jacobian, and `jac_entries` says
  which row and column each belongs to. A host with a sparse matrix looks the
  places up once, when it builds the matrix.
- **Only what DC needs.** `VAMS_EVAL_RESIST_ONLY` asks for currents and
  conductances, so the two arrays of charges may be null.
- **The host's own stamp.** The 1 kΩ resistor adds its current `(V(a) − 1
  V)/R` to row `a` and its conductance to the diagonal.
- **Newton.** Solve `J·dx = −f` for the two free unknowns (Cramer's rule is
  enough for two) and stop when the step is below 1 pV.

## Running it

`vams_model.h` lies in `<prefix>/include/vera`, where the program is
`<prefix>/bin/vera`. The command finds it from there:

```console
{{#include ../examples/host/host.out}}
```

From the starting guess of 0.6 V, Newton takes seven iterates. Over the last
three the residual goes from about 1e-7 to 1e-11 to 7e-19 A: the number of
correct digits roughly doubles each time, which is Newton's quadratic
convergence with an exact Jacobian.

A card that the model does not allow is refused before anything is computed:

```console
{{#include ../examples/host/refused.out}}
```

## Checking the answer

The same circuit by hand: the junction voltage V<sub>d</sub> = V(ai) and the
current I satisfy

```text
I = is · (exp(Vd / (n · Vt)) − 1)          (the junction)
I = (1 V − Vd) / (R + rs)                  (the two resistors in series)
Vt = k·T/q = 8.617333262145179e-5 · 300.15 = 0.0258649 V
```

with `is` = 10 fA, `n` = 1, R + rs = 1010 Ω. Solving the two by bisection
(independently of VerA, in a few lines of Python) gives V<sub>d</sub> =
0.629200 V and I = 367.128 µA, so V(a) = V<sub>d</sub> + I · rs = 0.632872 V:
the host's last line.

VerA can solve it too. Here is the circuit as a Verilog-A module that
instantiates the diode, with a testbench:

```verilog
{{#include ../examples/host/circuit.va}}
```

```console
{{#include ../examples/host/circuit.out}}
```

That is a good way to test a host: `--run` is the reference that the libraries
are compared with.

## What this host leaves out

It is one DC point of one memoryless device with no limiting. The rest of this
part adds, in order of need: how to use what is known of the Jacobian
([derivatives](families.md)); charges and the transient loop, device state,
events and `$limit` ([charges, truncation error and state](state.md)); noise
and AC ([tables](tables.md)); evaluating many instances per call
([batching](batching.md)); and the other ways to put a device into a program
([linking](linking.md)).
[`tests/host/contract_host.c`](https://github.com/Scouren/VerA/blob/main/tests/host/contract_host.c)
is a longer host to read next.
