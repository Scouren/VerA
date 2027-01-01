# `$limit` arguments

`$limit` (LRM §9.17.3) lets a model recommend how the solver should limit
the change of a nonlinear argument between Newton iterations, the way SPICE
limits junction voltages. The LRM names the arguments a built-in algorithm
*requires* (for `"pnjlim"`, `vte` and `vcrit`; for `"fetlim"`, the threshold
voltage) and leaves the rest to the implementation. This page is what VerA
does with them.

## The algorithms

| Algorithm | Limits | Required arguments |
|---|---|---|
| `"pnjlim"` | a pn-junction voltage (ngspice `DEVpnjlim`) | `vte`, `vcrit` |
| `"pnjlimds"` | a MOS bulk junction, in the drain/source mode (VerA's own name; below) | `vte`, `vcrit` |
| `"fetlim"` | a MOS gate voltage (ngspice `DEVfetlim`) | `vto` |
| `"fetlimds"` | a MOS gate voltage, in the drain/source mode (VerA's own name; below) | `vto` |
| `"limvds"` | a drain-source voltage (ngspice `DEVlimvds`); also written `"vdslim"` | none |
| `"steplim"` | any voltage, to at most `step` per iteration | `step` |
| `"limitlog"` | any voltage: beyond `tol` per iteration only the logarithm counts (ngspice `DEVlimitlog`) | `tol` |

Not every output knows all of them ([below](#who-does-the-limiting)). With a
name that an output does not know, and with a user-defined analog function
as the second argument, the call returns its first argument unlimited. The LRM
allows that ("the simulator may simply choose to have `$limit()` return the
value of its first argument"), and the solutions are the same: only the way
to them differs.

`fetlimds` and `pnjlimds` exist because ngspice's MOS loads (of the level 1
and the BSIM models) do not limit both gate legs. They `fetlim` the gate voltage
that controls the channel in the present mode (`vgs` when the old `vds` is
non-negative, `vgd` otherwise), run `limvds` on the channel and derive the
other leg; the bulk is limited the same way. Write both gate legs as
`fetlimds` (and both bulk legs as `pnjlimds`) next to a `limvds` on the
channel, and the device of `--emit=core` limits them as that one mode-aware
ladder. A static both-legs clamp limits the wrong frame at a `vds = 0`
crossing, and Newton can cycle between two points.

## VerA's extra arguments

After the algorithm's own arguments, VerA reads up to two more:

- a frame **sign**, `type`: the clamp runs on `sign · v` (so a PMOS model can
  limit in its own polarity, as SPICE's `type` does), and
- a **seed**: the value the branch starts from on a cold start (SPICE's
  `MODEINITJCT`), in the frame of the sign. A seed needs a sign before it;
  write `1` for none.

| Algorithm | Full call | Seed position |
|---|---|---|
| `pnjlim`, `pnjlimds` | `$limit(V(a,k), "pnjlim", vte, vcrit, sign, seed)` | 6 |
| `fetlim`, `fetlimds` | `$limit(V(g,s), "fetlim", vto, sign, seed)` | 5 |
| `steplim`, `limitlog` | `$limit(V(a,b), "steplim", step, sign, seed)` | 5 |
| `limvds` | `$limit(V(d,s), "limvds", sign, seed)` | 4 |

Without the sign, `fetlim` and `limvds` take every transistor for an NMOS one.
The seed may read values derived from the model card but never the solution
(VA0622). A drain-source voltage is limited in the frame it was in at the
last point, whatever the sign, because the two ends of a channel change
places.

## Who does the limiting

Limiting needs the previous iterate, and only the simulator has it. So each
output leaves the work to the one that runs the iteration:

| Output | Who limits | Algorithms |
|---|---|---|
| `--run`, `--emit=exe` | nobody: `$limit` returns its first argument. The runner has other ways to find an operating point ([Testbenches](testbenches.md#what-the-runner-does-to-find-a-solution)) | |
| `--emit=osdi` | each call for itself, with the functions that the simulator gives the library | `pnjlim`, `fetlim`, `limvds`, `limitlog`; the `ds` names are the plain ones |
| `--emit=shared`, `--emit=lib` and GPU kernels | each call for itself, with functions of the library, when the host asks | the same |
| `--emit=core` | the device's entry `limit`, which maps the point before and the proposed one to the limited one, and `seed` for a cold start; the simulator calls them between iterations | all but `limitlog` |

`pnjlim` is not the same function everywhere. The device of `--emit=core`
compresses a large step as ngspice does, `vold + vte·(2 + ln(arg − 2))` with
`arg = (vnew − vold)/vte`. The libraries of `--emit=shared` and `--emit=lib`
have SPICE3f5's older `vold + vte·ln(1 + arg)`, and an OSDI library whatever
its simulator has. The iterates differ, the solution does not.

## The limited point of a device

A device of `--emit=core` is given a point of node voltages, not one value
per call, so its clamps have to agree on where each node goes. In the order of
the source, each call moves the second node of its branch, together with
everything the calls before have tied to it; where a port or ground hangs on
that side, it moves the first node's side. Ports stay where they are, for a
limiter that moved one would fight the sources and the other devices on it.
The bulk of a MOS transistor is the exception, as in SPICE.

A call that no point can meet beside the ones before it is left out, and
warning VA0909 names it with the reason: no node of the device's own can move
for it, the limits before it have fixed its branch, it has more arguments than
the table above, its algorithm is unknown, or it limits something else than
the potential of a branch.

On a cold start the device places its nodes along the branches that have a
seed, and then along the junctions (`pnjlim`, `pnjlimds`) without one, which
begin at `vcrit`. It starts at 0 V from ground, else from the port with the
lowest number. The gate's and the bulk's leg to the drain are never seeded:
they follow from the channel.

## Checking a limiter

`//! limit` and `//! seed` ask what a device of `--emit=core` would do, and
`vera --run` answers them without building one:

```verilog
{{#include ../examples/limit/pnjlim.va}}
```

```console
{{#include ../examples/limit/pnjlim.out}}
```

Before the arrow stand the unknowns of the point before, where they differ
from the bias; the bias is the point that Newton proposes; behind the arrow
stands what the device makes of it, and `converged = 0` where it changed
something. A `seed` line prints two verdicts: the value, and that the device
sets this unknown.

A whole transistor, with a sign, seeds and the ladder:

```verilog
{{#include ../examples/limit/pfet.va}}
```

```console
{{#include ../examples/limit/pfet.out}}
```
