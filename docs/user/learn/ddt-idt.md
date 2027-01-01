# Time: ddt and idt

Resistors relate a voltage to a current at the same instant. Capacitors and
inductors relate a voltage to how fast a current changes, or the reverse.
Verilog-AMS writes them with two **analog operators**: `ddt`, the time
derivative, and `idt`, the time integral (LRM §4.5.3, §4.5.4). An analog
operator keeps state from one time point to the next, which is new: until
now, every model computed its outputs from the present solution alone.

## A capacitor

The current into a capacitor is `c · dV/dt`:

```verilog
{{#include ../examples/ddt-idt/cap.va}}
```

```console
{{#include ../examples/ddt-idt/cap.out}}
```

`//! time` lists the time points, which makes the run a transient analysis,
and `//! wave V(p) = 0, 1, 2, 3` gives `p` one value per point. Between
points, the testbench lets the device record its state, so `ddt` can see where
`V(p, n)` was at the previous point.

The first point is the start of the analysis. There is no history yet, and
`ddt` returns 0, as it does in any DC analysis (LRM §4.5.3): in DC, a
capacitor is an open circuit. After that, each 1 V step over 1 µs gives 1 mA.

How a simulator turns `ddt` into numbers is its choice. The testbench uses
backward Euler, `(V_now − V_before)/dt`, at the step you give it, which is
exact for this ramp. A circuit simulator picks its own steps and method, and
checks its truncation error as it goes. The testbench can do that too, as the
inductor below shows.

## What the simulator sees

A device that VerA compiles for a simulator does not compute `ddt` itself. It
hands the simulator the **charge**, `c · V(p, n)`, and the rows it enters
(+ on `p`, − on `n`), and the simulator differentiates it in time with its
own integration method:

```verilog
{{#include ../examples/ddt-idt/charge.va}}
```

```console
{{#include ../examples/ddt-idt/charge.out}}
```

`--dump=kernel` prints what a device is made of, and the end of it is what a
simulator sees. `charge into: p n` names the rows with a charge. Each
`react:param` line is a derivative of a charge, a capacitance, that depends on
the parameters only: here `c` or `−c`. The run tests the same thing in
numbers. A small-signal analysis replaces `d/dt` by `j·2πf`, so at 1 MHz the
1 nF capacitor is an admittance of `j·6.283` mS. [Charges, truncation error
and state](../host/state.md) describes the interface in full.

`charge.va` has the factor inside, `ddt(c * V(p, n))`, where `cap.va` has
`c * ddt(V(p, n))`. With a constant `c` the two mean the same, but the first
is the better habit. "Occasionally, analog operators require new equations
and new unknowns be introduced by the simulator" (LRM §4.5.2): the device of
`cap.va` has a third unknown, `ddt0`, for the derivative before it is
multiplied. The one of `charge.va` needs none, because its derivative goes
into the current as it is.

## An inductor

An inductor's voltage is `l · dI/dt`: a potential source whose value
depends on its own current (LRM §5.6.4). In DC it is a short circuit. Here
it is driven through a resistor by a step:

```verilog
{{#include ../examples/ddt-idt/inductor.va}}
```

```console
{{#include ../examples/ddt-idt/inductor.out}}
```

The step is one time constant, `l/r` = 100 µs, and backward Euler halves the
remaining distance to the final 1 mA at each point: 0.5, 0.75, 0.875 mA, as
the header derives. The exact solution would be 1 − e⁻¹ ≈ 0.632 mA after one
time constant: a step that large is too coarse for accuracy, and a simulator
would take smaller ones. `//! tolerance` makes the testbench do the same. It
estimates the error of each step and chooses the next one by it:

```verilog
{{#include ../examples/ddt-idt/inductor_fine.va}}
```

```console
{{#include ../examples/ddt-idt/inductor_fine.out}}
```

0.632, 0.865 and 0.950 mA are the exact values to three digits.

## An integrator

`idt(x, ic)` integrates `x` over time, starting from `ic` (LRM §4.5.4). In a
DC analysis, and at the first point of a transient, it returns `ic`:

```verilog
{{#include ../examples/ddt-idt/integrator.va}}
```

```console
{{#include ../examples/ddt-idt/integrator.out}}
```

Without an initial condition, `idt` returns whatever value makes its argument
zero in DC, so it must sit inside a feedback loop that drives its argument to
zero; otherwise its output is undefined (LRM §4.5.4). The testbench then
stops with an error, because no output satisfies the equations. Give an
initial condition unless that loop exists.

## Restrictions

Because they keep state, analog operators must run at every evaluation (LRM
§4.5.15). So they may not appear under a condition that can change during the
simulation, inside an ordinary `for`, `while` or `repeat` loop, inside an
event-triggered statement, or in a user-defined function. VerA reports an
operator under a condition on a voltage as VA0310. A condition built only from
parameters is fine; so is the analog `for` of LRM §5.9.3, over a `genvar`.

## Exercises

1. In `cap.va`, change the wave to `0, 1, 1, 1`. What current flows at each
   point?
2. Write `V(out) <+ idt(k * V(in), ic)` with `ic = 0` and `V(in) = -1`. What
   is `V(out)` at 3 ms?
3. Why does an inductor need to be a potential source, while a capacitor can
   be a flow source?

<details>
<summary>Solutions</summary>

1. 0 at the first point (DC), 1 mA while the voltage rises, then 0 once it
   stops changing: a capacitor passes current only while its voltage moves.

```verilog
{{#include ../examples/ddt-idt/cap_step.va}}
```

```console
{{#include ../examples/ddt-idt/cap_step.out}}
```

2. The integral of −1000 V/s over 3 ms is −3 V, from 0: `V(out)` = −3 V.

```verilog
{{#include ../examples/ddt-idt/integrator_neg.va}}
```

```console
{{#include ../examples/ddt-idt/integrator_neg.out}}
```

3. A capacitor's current is a function of its voltage, which the simulator
   solves for, so `I <+ c*ddt(V)` is a flow source like any conductance. An
   inductor's voltage is a function of its current; the branch current must
   be an unknown of the system, and only a potential source makes it one.
   (A flow-source inductor would need `I = (1/l)·idt(V)`, which LRM §4.5.4
   allows, but which leaves the DC solution undefined without an initial
   condition.)

</details>
