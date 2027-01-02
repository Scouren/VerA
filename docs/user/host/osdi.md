# OSDI interoperability

OSDI is the C interface of the compiled models that
[OpenVAF-Reloaded](https://github.com/OpenVAF/OpenVAF-Reloaded) builds: a
shared library with a descriptor of a model's nodes, parameters and Jacobian
entries, and function pointers that the simulator calls. ngspice loads such a
library with its `pre_osdi` command. If your simulator already loads `.osdi`
files, that is the shortest path to running a VerA model in it, within the
limits that [the first page](why.md#what-only-the-library-can-say) lists.

## Making a library

```sh
vera --emit=osdi model.va               # writes model.osdi
vera --emit=osdi -o lib.osdi a.va b.va  # several models in one library
```

The library has one descriptor for each module, and its name is the module's,
which is what a `.model` card uses. The default is OSDI 0.4, which ngspice 44
and later and VACASK load. `--osdi-version=0.3` is for ngspice 43 and SPICE
OPUS, `--osdi-version=0.5` the version after it. A digital or mixed design is
refused (VA0902): an OSDI device is analog only.

`vera-osdi-host`, installed beside `vera`, is a small host for such libraries.
It prints what a simulator sees, and checks the library against the rules of
the interface. Here is the diode with `$limit` and a series resistance that
can be 0 (its source is on the [state page](state.md#limiting)):

```console
{{#include ../examples/host/osdi.out}}
```

With voltages and parameters in place of `--describe`, as in `vera-osdi-host
ldiode.osdi a=0.6 rs=100`, it evaluates the model at that point and compares
the Jacobian with differences. `--limit 3` adds three iterates with limiting
and `--noise 1000` the noise at 1 kHz.

## In ngspice

The circuit of the [minimal host](minimal-host.md) as a deck:

```text
{{#include ../examples/host/ldiode.sp}}
```

```console
{{#include ../examples/host/ngspice.out}}
```

That is the host's answer, 0.632872 V and 367.128 µA; the source's current is
negative because it flows out of its positive end.

The module must not have the name of a device that ngspice has itself. The
deck fails with a module called `diode`, with "incorrect model type! Expected
OSDI device".

## What a simulator sees

| OSDI | The model |
|---|---|
| nodes | every unknown, in the order of [the device page](device.md#the-unknowns): the ports are the terminals, the flow of a branch is a flow node |
| Jacobian entries | the entries of the [library](families.md#which-entries-there-are). The flow of a branch that the card switches between a short and a current is a node that is always collapsed, and the currents are stamped into the rows of its nodes |
| parameters | each twice: as a parameter of the instance and as one of the model ([`type = "instance"`](../using/attributes.md#type--instance)). The value of an instance goes before that of its card. `$mfactor` is one of the instance |
| the structure | a value that the structure depends on is refused at set-up, with the `--param` that builds the other library |
| op-variables | the output variables of the module, LRM §3.2.1: those with a `desc` or `units` attribute |
| collapsed pairs | the shorts of a card |
| states | the previous values of the `$limit` calls. Other state lives in the instance |
| `$limit` | the simulator's own `pnjlim`, `fetlim`, `limvds` and `limitlog`. A sign behind the function's own arguments turns the voltage into its frame ([`$limit` arguments](../using/limit.md)). A name that nobody knows limits nothing |
| noise | one source for each call and branch that it reaches, with its density |
| `$bound_step`, timers | the bound of the next step |
| `$strobe` and its kind | messages through `osdi_log`, for accepted points |
| messages | of `$fatal` and the others, without the place `(at t = ...)` |

## When a point is accepted

OSDI 0.3 and 0.4 have no call for an accepted point. In a transient the
library takes the last evaluation at a time as accepted when the time moves
on, and a static analysis commits nothing. OSDI 0.5 has a call, and then
exactly those points count.

So a model whose behaviour depends on state across accepted points (events,
variables that keep their value) runs in ngspice with this rule, and an event
happens at the first time point after the crossing. Keep the steps short
around such events, by `$bound_step` in the model or the largest step of the
analysis.

## What OSDI cannot say

| | |
|---|---|
| a located event | a device cannot refuse a step and name a time. `cross` and `above` are seen late; a `timer` is met, because it bounds the step |
| `@(final_step)`, the name of the analysis | no field for them |
| `$discontinuity(0)` and above | OSDI 0.4 has no place for it: the simulator finds the jump by its own control of the steps. VerA does not warn. `$discontinuity(-1)` is told, as a limit that has moved |
| domain errors | `ln(-1)` gives NaN, as in SPICE devices |
| a response that is no charge's | `idt` and `laplace_*` with coefficients of the card are exact in `ac`, as nets of their own. `absdelay`, `zi_*`, `idtmod` and `ac_stim` are not, and VerA warns (VA0907). `--osdi-absdelay=pade` turns a delay of the card into a rational filter, which has a phase |
| correlated noise | each source stands alone |
| noise from tables | a `noise_table` source is missing, and VerA warns (VA0911; [tables](tables.md#tables)) |

## Checked against

ngspice has been run with VerA's OSDI libraries: with the circuit above, with
filters and delays against closed forms, and with published compact models
beside OpenVAF's libraries ([External accuracy
suites](../using/external-suites.md)). No other simulator has been tried.
[`docs/osdi.md`](https://github.com/Scouren/VerA/blob/main/docs/osdi.md) has
the differences that the comparison found, model by model.
