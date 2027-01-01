# Noise, AC and tolerances

Some of what a device knows is not a residual: the noise sources a
small-signal analysis needs, the AC stimuli, the tolerance of each unknown.
The descriptor lists the sources and their places; their values at a point
come from a few functions.

## A small-signal analysis

This model is a resistor with its thermal noise and a capacitor. A stimulus
source of its own drives it in an `ac` analysis:

```verilog
{{#include ../examples/host/nres.va}}
```

An `ac` analysis linearises the circuit at the operating point and solves `(G
+ jωC) · v = −i`. `G` and `C` are the partials that `eval` gives. This host
has the device alone, between `p` and ground, so the matrix is one number:

```c
{{#include ../examples/host/small.c}}
```

```console
{{#include ../examples/host/tables.out}}
```

By hand: the stimulus of 1 mA gives 1 V across 1 kΩ at low frequencies and
1/√2 of it at the corner, 1/(2π·RC) = 159.155 kHz. The resistor's noise
current of 4kT/R gives 4kTR = 1.65761e-17 V²/Hz at low frequencies, and half
of it at the corner.

## Noise

`noise` has one row per source and branch that it reaches (LRM §4.6.4):

| Field | Meaning |
|---|---|
| `name` | the label of the call, or `noise<k>` without one |
| `pos`, `neg` | the unknowns whose rows it enters: the current leaves `pos` and enters `neg`, which is `VAMS_GROUND` for a source to ground. A source in a potential contribution enters the row of its branch's flow |
| `kind` | `VAMS_NOISE_WHITE` or `VAMS_NOISE_FLICKER` |
| `site` | which call of the source it is |

`noise_psd(inst, f, density)` gives each row's density at `f` hertz, in A²/Hz
(V²/Hz in the row of a branch's flow), for the point evaluated last. All
factors are in it: that of the contribution, squared, the `1/f^ef` of a
flicker source and `$mfactor`.

### Correlated sources

Rows with the same `site` are one generator that reaches several branches (LRM
§4.6.4.6). Their amplitudes add with their signs, not their powers. The
densities of such rows do not say the sign, so there is a second way to ask.
This source enters one node once and another one −2 times:

```verilog
{{#include ../examples/host/twonoise.va}}
```

```c
{{#include ../examples/host/noise.c}}
```

```console
{{#include ../examples/host/noise.out}}
```

`noise_probe` adds up the contributions while one call gives 1 and the others
nothing, so a sum is the amplitude of that call with its sign. The cross
spectrum of the two nodes is −2 · 1e-20 A²/Hz. `args` has the arguments of the
calls: a `white_noise` has its power there, a `flicker_noise` its power and
its exponent. `noise_sites[k]` says what kind of call number `k` is and where
its arguments begin.

### Tables

The spectrum of a `noise_table` or `noise_table_log` (LRM §4.6.4.3 and
§4.6.4.4) is not a row of `noise`, and `noise_psd` does not know it. It is in
`noise_gens` and `noise_sites`, with its pairs of frequency and power among
the arguments. **A device of `--emit=osdi` has no such source**, and `vera`
warns about it (VA0911). Use `white_noise` and `flicker_noise` in a model for
those. A device of `--emit=core` has the knots in an entry of its own
([below](#the-cores-noise)).

## AC stimuli

`ac` lists the `ac_stim` calls (LRM §4.6.3): the name of the analysis that
each belongs to, and its branch. After an evaluation, `ac_stim(inst, values)`
gives two numbers for each, a magnitude and a phase in radians. The magnitude
may be negative. The stimulus is a current out of `pos` like any other
contribution, so it goes to the right-hand side with a minus. A large-signal
evaluation has 0 in its place.

## Partials that depend on the frequency

`G + jωC` is exact for what has a charge. An `absdelay` (LRM §4.5.7) has none:
its gain is e<sup>−jω·td</sup>. `ac_dyn` lists the entries of the matrix that
such a delay reaches, and `ac_dyn(inst, omega, re, im)` gives for each what to
add:

```text
A(ω) at (row, col) = G + jω·C + re + j·im
```

A library also integrates `idt`, `idtmod`, `laplace_*` and `zi_*` inside, and
for a model with one of them the matrix is not `G + jωC` either. Build the
library with `--small-signal`. Then `small_signal(inst, x, sim, freq, 1,
residual, jac)` gives the whole complex admittance at a frequency, with the
response of every operator: a row of `jac` has the real parts by each of the
`U = num_nets + num_flows` unknowns and by the stimulus, then the imaginary
parts in the same order. Without the option the function answers
`VAMS_STATUS_FATAL`.

The other two outputs turn `idt` and `laplace_*` into unknowns with charges,
and need no such call for them.

## Tolerances

| Table | Meaning |
|---|---|
| `node_abstol` | the absolute tolerance of each unknown, that of its nature (LRM §3.6.1.2): 1e-6 for a voltage and 1e-12 for a current with the standard disciplines. 0 for the derivative of a `ddt`, which has no nature |
| `ddt_abstol` | the tolerance that the source gives a `ddt` itself (LRM §4.5.3), NaN where it gives none |
| `node_nodeset` | a start value from the declaration, `electrical n = 5.0;` (LRM §3.6.3.2), NaN where there is none. A first guess, not a condition that the solution must meet |

What `$simparam` and `$vt` read belongs to the host. `card_set_host` sets it
before `card_prepare`:

| Field | Default |
|---|---|
| `VAMS_HOST_TEMPERATURE` | 300.15 K |
| `VAMS_HOST_TNOM` | 27 °C |
| `VAMS_HOST_RELTOL`, `_ABSTOL`, `_VNTOL`, `_GMIN` | what `$simparam("reltol")` and the others answer |
| `VAMS_HOST_SOURCE_SCALE` | the factor of a source-stepping run |
| `VAMS_HOST_PORTS` | which ports are connected, a bit each |
| `VAMS_HOST_DOMAIN_ERRORS` | 0. With 1, and a library made with `--domain-errors`, a function outside its domain such as `ln(-1)` fails the evaluation, as under `vera --run`. Else it gives a NaN |

`set_simparam(inst, name, value)` publishes a parameter of any other name.
`simparams` lists the names that the model reads.

## The core's noise

A device of `--emit=core` lists `generators`: a name, the two rows and its
kind, white, flicker or a table. Its entry `noise` writes for each the density
at 1 Hz and then the exponent, and the simulator computes the spectrum. For a
table the density is a factor, and `noise_knots(card, generator, pairs)` gives
the frequencies and densities that it multiplies, in ascending order. Between
two knots the spectrum is a straight line, of a `noise_table_log` one between
the logarithms; beyond the ends it stays as it is there. `first` is the number of the first generator of the same source, which tells correlated ones
from independent ones. Output variables come from a second text, made with
`vera --emit=core --values`, so that the evaluations of a run do not carry
them.
