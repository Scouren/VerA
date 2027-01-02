# Charges, truncation error and state

The [minimal host](minimal-host.md) solves one static operating point of a
memoryless device. A transient analysis needs three more things from a device:
its charges, the state it carries from one accepted point to the next, and a
say in which steps are accepted. This page covers each, then the hooks that
help Newton converge.

## The call sequence

```text
card_init, card_set, card_prepare       once per card
instance_create, instance_set,
instance_init, collapse                 once per instance
init_state                              before the first solve of each analysis
  eval, limit_rhs,                      every iterate
  check_convergence, advance_iteration  ... with limiting
  update_state                          at the solution of a point: a number means
                                        "take the step back, solve this time first"
  display, op_vars, noise_psd, ...      what you want to know of the point
  state_ctl(VAMS_STATE_COMMIT)          the point is accepted
  state_ctl(VAMS_STATE_REVERT)          or the step is taken back
  bound_step, next_breakpoint           limits of the next step
instance_free                           at the end
```

## Charges

Row `i` of the circuit is `RES[i] + d/dt CHG[i]` and the currents of the other
devices at the node. The device gives `CHG` and its partials `JQ`; the rule of
integration is yours. With backward Euler, `d/dt CHG` is `(CHG − CHG_before) /
h` and its partial `JQ / h`.

`charge_sites` lists the rows that have a charge at all, one site per row.
Each has the flag `VAMS_SITE_LTE`: the charge takes part in the control of the
truncation error. Integrate and check each of these rows, then stamp its
current into the row.

Most `ddt` terms end in a charge of a node. A `ddt` whose value is used in
some other way, say as a factor, has an unknown of its own: the row of that
unknown `y` has the operand `x` as its charge and `−y` as its residual, so the
same rule of integration solves `dx/dt = y`. There is nothing special to do
for it, but its tolerance in `node_abstol` is 0: take one of your own.

`idt`, `idtmod`, `absdelay`, `transition`, `slew`, `laplace_*` and `zi_*` are
integrated or remembered inside the library, by the steps that you accept.
They have no charge site, so your truncation-error check does not see them.
Keep the steps short enough for them by a limit of your own. (In a device of
`--emit=core`, an `idt` and the nets of a `laplace_*` filter are ordinary
unknowns with charges, and the history of an `absdelay` is yours to keep.)

## A transient

This model is a resistor and a capacitor in parallel. It watches its own
voltage and notes when it passes half a volt:

```verilog
{{#include ../examples/host/rcwatch.va}}
```

The host switches a current of 1 mA into it at t = 0 and follows it for 3 µs,
by the trapezoidal rule:

```c
{{#include ../examples/host/tran.c}}
```

```console
{{#include ../examples/host/tran.out}}
```

The exact answer is V = 1 V · (1 − e<sup>−t/1 µs</sup>), which passes 0.5 V at
ln 2 · 1 µs = 693.15 ns and is 0.950213 V at 3 µs. The host stays within 1.1
mV of it, a thousandth of the final value, for a `reltol` of 1e-3. The event
is as good as the solution: near the crossing the voltage rises by 0.5 mV per
nanosecond, so half a millivolt too much is a nanosecond too early.

### The truncation error

The trapezoidal rule errs by h³/12 times the third derivative of the charge in
a step of length h. The charge's current is its first derivative, so the host
takes the second divided difference of the last three currents. It compares
the error with `reltol` times the charge, takes the step back when it is more
than twice too large, and chooses the next step by the cube root of the ratio.
In the run above the first guess for the step, 300 ns, was too long, and it
was halved three times.

### Accepted points

An evaluation leaves no trace. At the solution of a point, `update_state`
evaluates once more, notes what the point would leave behind (variables,
events, the history of operators, random numbers, text, files), and answers
NaN. `state_ctl(inst, VAMS_STATE_COMMIT)` makes that the state from which
every later evaluation starts. `VAMS_STATE_REVERT` drops it.

Do this at every accepted point of every analysis, the operating point
included: it is also how the device learns that the initial step is over.
`init_state` takes a device back to the beginning, before another analysis.

### Events inside a step

Where a `cross` or an `above` (LRM §5.10.3) fires inside the step, and the
step ends later than the tolerance of the event allows, `update_state` answers
with a time instead of NaN. Take the step back, and solve the circuit at that
time first. The time lies half the tolerance behind the crossing that the
device interpolates, so the event happens there. In the run above this took
two attempts, because the interpolation over a long step was not yet good
enough. `state_ctl(inst, VAMS_STATE_QUERY)` is 1 after such an answer.

This needs a tolerance in the source: `cross(V(p, n) - vth, +1, 1n)`. An event
function without one happens at the first accepted point after the crossing.
The LRM leaves the tolerance to the simulator then, and `vams_sim_state` has
no field to say it.

If something outside the device answers an event at the same time, such as a
digital half that resets an integrator, solve that time again, and say
`VAMS_STATE_KEEP_EVENTS` before you do. What has happened at a time stays
happened: the events of the solution before stay events until the commit, also
where the new solution lies far from the crossing, and each happens once. If
that time is not accepted after all, `VAMS_STATE_REVERT` takes them back.

### Breakpoints and the length of a step

After `update_state`, two functions limit the next step:

| Function | Meaning |
|---|---|
| `bound_step(inst)` | the smallest `$bound_step` of the point (LRM §9.17.2), or infinity |
| `next_breakpoint(inst, t)` | the next time after `t` at which the device changes course, or infinity: a `timer`, a corner of a `transition`, a sample of a `zi_*` filter |

End a step on each breakpoint. To restart your integration at a discontinuity
(LRM §8.4.5), solve a point just before it and commit that one with
`VAMS_STATE_COMMIT_WAVEFORMS`: the operators that hold a waveform take their
state from it, events and variables do not. Then solve the time of the
discontinuity, with the short step from there as `dt`, and commit as usual.

## Output variables

`op_vars` writes the variables of the module at the last accepted point, in
the order of `opvars`. First come the output variables of LRM §3.2.1, those
with a `desc` or `units` attribute, then every other real or integer that the
device keeps from point to point. The program above printed `tx`. The values
are those of one device, without `$mfactor`.

## Limiting

`$limit` (LRM §9.17.3, and [its arguments](../using/limit.md)) keeps an
exponential from overflowing between two iterates. This is the diode with
SPICE's limiter for junctions:

```verilog
{{#include ../examples/host/ldiode.va}}
```

`limits` lists the calls. In the library each call limits its own argument
against the value it had at the iterate before:

1. At the first iterate, `eval` with `VAMS_EVAL_INIT_LIM`: every `$limit`
   gives its starting value. At every later one, `VAMS_EVAL_LIMIT`.
2. The residual is then that of the limited voltages, not of `x`. `limit_rhs`
   gives, per row, the partials times what the limiter moved. Subtract it, and
   the residual is carried back to `x` along the tangent. This is what SPICE's
   companion model stamps.
3. `check_convergence` is 0 when a limiter moved something, or the model
   called `$discontinuity(-1)`: iterate again, however small the step was.
4. `advance_iteration` makes the limited values the ones to limit against.

```c
{{#include ../examples/host/limit.c}}
```

```console
{{#include ../examples/host/limit.out}}
```

From 0 V, limiting takes 9 iterates where the plain method takes 21. Both find
the solution of the [minimal host](minimal-host.md), because at a solution
nothing is limited.

The library limits by VerA's `pnjlim`, `fetlim`, `limvds` and `limitlog`. A
device of `--emit=core` has two entries instead: `limit` maps the point before
and the proposed point to the one to evaluate at, and `seed` gives the
unknowns of a cold start.

## Shorts

The last run above has `rs = 0`, which turns the series resistance into `V(a,
ai) <+ 0`, a short (LRM §5.6.5). `collapse(inst, into)` says for every unknown
which one stands for it with this card: itself, a lower one, or `VAMS_GROUND`.
Here `ai` is `a`, and the flow of the short is 0. A simulator can leave both
out of its matrix, and save the work of two unknowns.

That is an offer and no duty. `limit.c` prints the answer and then solves the
whole system, with the flow as an unknown, and finds `V(ai) = V(a)`. The value
is the solution with 1 kΩ alone: bisection gives 0.629441 V and 370.559 µA.
`collapsible` lists the pairs that some card may join.

## Text, errors and the end of a run

A device cannot print or stop its host. What the last evaluation printed by
`$strobe`, `$display` and the other display tasks (LRM §9.4) is in
`display(inst, &length)`. Print it when you accept the point, as `tran.c`
does. `set_where` tells the device the text that `$finish` and the severity
tasks name as their place, for instance `t = 1e-09`.

`$fatal`, `$error`, `$finish` and `$stop` are bits in the result of `eval`
(LRM §9.7). `status(inst, clear)` has all bits since it was last cleared, so a
host may look once per point. The message of a `$fatal` is in the text of
`display`. Why an evaluation could not be completed, say an array index
outside its variable, is `eval_text(inst, VAMS_TEXT_FAILURE, 0, &length)`.
