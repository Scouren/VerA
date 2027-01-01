# Testbenches and `//!` directives

`vera --run model.va` evaluates a model at operating points and prints what
it reports. The operating points come from `//!` comment lines in the source,
so a model file carries its own test. `vera --emit=exe model.va` compiles the
model and the same testbench into a program that prints the same, to the last
byte.

A `//!` line is a comment to every other tool (LRM §2.4). VerA reads them
from the raw source of the first file, before preprocessing, and refuses an
unknown keyword, so a typo cannot silently test nothing. (`vera model.va`
without `--run` does not look at them.)

## What a testbench does

For a model with no digital half, the runner steps a fixed grid:

1. It writes the model card: every parameter at its default, then each
   `//! param` (and each `--param` from the command line, which wins).
2. For each operating point (the cartesian product of the sweeps), and at each
   `//! time` point, it sets the unknowns: a `bias` or `sweep` value where one
   is given, Newton's solution for the rest under `//! solve`, and 0 V
   otherwise.
3. It evaluates the model and prints the model's own `$strobe`/`$display`
   output, then the residual and Jacobian at that point unless `//! print
   none` says not to.

```verilog
{{#include ../examples/testbenches/residual.va}}
```

```console
{{#include ../examples/testbenches/residual.out}}
```

The residual is the current each unknown's row sums to (here 1 mA leaves `p`
and enters `n`), and the Jacobian is its derivative with respect to each
unknown. `--param` overrides a parameter for one run. Its value is a plain
number: a scale factor such as `4k` is source syntax (LRM §2.6.2), not a
command-line one, and VerA refuses it:

```console
{{#include ../examples/testbenches/param.out}}
```

In the `//!` lines themselves a number may have one of the scale factors of
LRM §2.6.2, `T G M K k m u n p f a`.

## Sweeps

`//! sweep` lists values for one unknown; several sweeps multiply, the last
varying fastest:

```verilog
{{#include ../examples/testbenches/sweep.va}}
```

```console
{{#include ../examples/testbenches/sweep.out}}
```

## Time

`//! time` lists the `$abstime` values to step through (LRM §9.10), and makes
the analysis a transient one. Between points the model's state is carried on,
so `ddt`, `idt` and the other operators of LRM §4.5 see history. `//! wave`
gives an unknown one value per time point (a short list holds its last
value). The step is fixed backward Euler, with no truncation-error control:

```verilog
{{#include ../examples/testbenches/rc.va}}
```

```console
{{#include ../examples/testbenches/rc.out}}
```

With τ = RC = 100 µs, the exact response to a step at 100 µs is 1 − e⁻¹ ≈
0.632; backward Euler with a step of one time constant gives 0.5, and the
error shrinks as the step does. A fixed grid is for checking a model's
equations, where every number can be worked out by hand, not for accurate
transients.

With `//! solve`, a run has more points than the list where the model asks
for them: at a `timer`, at a corner of a `transition`, no further apart than
`$bound_step` says, and, with or without it, at a crossing whose `cross` or
`above` gives a time tolerance. A crossing without one is seen at the next
point of the grid.

### Step control

`//! tolerance`, or the option `--tolerance`, lets the error choose the
steps. The declared times are still points of the run, and a transcript
prints every point between them unless `text=grid` asks for the declared ones
alone:

```console
{{#include ../examples/testbenches/tolerance.out}}
```

Between two points of the list a wave is a straight line, so here `in` rises
over the first 100 µs instead of being at 1 V from the first step on. For
such a ramp, as long as the time constant, the exact value at 100 µs is e⁻¹ ≈
0.36788, and at 200 µs it is 1 − (1 − e⁻¹)·e⁻¹ ≈ 0.76746: the run is within
1.1 · 10⁻⁴ of both. The operands, all of them optional:

| Operand | Default | Meaning |
|---|---|---|
| `reltol=` | 1e-3 | the relative error of each charge and integral per step |
| `trtol=` | 1 | a factor on the tolerated error |
| `chgtol=` | 1e-14 | a charge below this many coulombs is judged as if it were as large; in proportion to the tolerance of its current, which is 1 pA for `electrical` |
| `maxstep=` | a 50th of the transient | the longest step |
| `minstep=` | 1e-15 of the end time | the shortest step |
| `method=` | `trap` | `trap`, `gear` (of order 2) or `euler` |
| `text=` | `all` | `all` points print, or those of the `grid` |

Under step control every crossing is located, also without a tolerance of its
own. It needs `//! solve`.

## Small signals

With `//! analysis ac` and frequencies the run solves the operating point
first, and then the small-signal equations around it at each frequency. The
sources are the model's `ac_stim` calls (LRM §4.6.3). `//! acsol` checks a
result:

```verilog
{{#include ../examples/testbenches/ac.va}}
```

```console
{{#include ../examples/testbenches/ac.out}}
```

`//! analysis noise` solves the noise at an output from every generator of
the model (LRM §4.6.4), and integrates it over the frequencies:

```verilog
{{#include ../examples/testbenches/noise.va}}
```

```console
{{#include ../examples/testbenches/noise.out}}
```

The total is summed over 40 points a decade from 1 mHz to 1 GHz, which comes
within 10⁻⁴ of the closed form. Without `//! print none` both analyses print
every solution.

## Self-checking testbenches

A check prints its own verdict as a number, `ok=1` or `ok=0`, rather than
printing only on success, so a check that never ran cannot pass. The fixtures
of the
[VAMS Conformance Suite](https://github.com/Scouren/Conformance-Suite) use the
macros in
[`check.vh`](https://github.com/Scouren/Conformance-Suite/blob/main/tests/include/check.vh)
(`CHECK` absolute tolerance, `CHECKR` relative, `CHECKX` exact, `CHECKI`
integer, `CHECKEQ` two expressions against each other); this one defines its
own:

```verilog
{{#include ../examples/testbenches/selfcheck.va}}
```

```console
{{#include ../examples/testbenches/selfcheck.out}}
```

An `ok=0` does not change the exit status: whoever runs the testbench reads
the transcript.

## The directives

An UNKNOWN is a net, written `V(a)` or `a`, or the flow of a branch whose
flow is an unknown of the equations (one with a voltage source, say), written
`I(a,b)` or `I(a)`, or the flow into a port, `I(<p>)`.

| Directive | Meaning |
|---|---|
| `//! param NAME = v, NAME = v, ...` | model-card values (LRM §3.4). A parameter that sizes an array or picks a generate arm decides the structure of the run |
| `//! param NAME__ = v` | with two underscores behind it, a simulation parameter: what `$simparam("NAME")` reads (LRM §9.15) |
| `//! psweep NAME = v1, v2, ...` | sweep a parameter: each point gets its own card (LRM §6.3.4) |
| `//! bias UNKNOWN = v, ...` | hold unknowns at fixed values for the whole run |
| `//! sweep UNKNOWN = v1, v2, ...` | sweep an unknown. The sweeps of a source make at most 4096 points |
| `//! solve` | solve every unknown no other directive names, by Newton's method on the model's own equations. Without it, unnamed unknowns are tied to 0 |
| `//! time t0, t1, ...` | the `$abstime` grid, strictly increasing; more than one point makes it a transient |
| `//! wave UNKNOWN = v0, v1, ...` | one value per time point |
| `//! tolerance [reltol=] [trtol=] [chgtol=] [maxstep=] [minstep=] [method=] [text=]` | [step control](#step-control) |
| `//! temp K` | `$temperature`, in kelvin (default 300.15) |
| `//! analysis KIND [NAME]` | the analysis `analysis()` sees (LRM §4.6.1): `static`, `ic`, `nodeset`, `dc`, `tran`, `ac`, `noise`; NAME is LRM §9.15's `analysis_name`. Default: `tran` with a time grid, else `dc` |
| `//! frequencies f1, f2, ...` | the frequencies of an `ac` or `noise` analysis |
| `//! acsweep dec\|oct\|lin N F1 F2` | the same as SPICE's `.ac`: N points a decade, an octave, or in all. Lists and sweeps add up |
| `//! plusargs +a +b=1` | the command line, for `$test$plusargs` and `$value$plusargs` (LRM §9.12) |
| `//! print none\|residual` | whether to print the solution, the residual and the Jacobian at each point (default `residual`) |
| `//! spice <card>` | a SPICE netlist card the source is compiled against (LRM Annex E): `.SUBCKT`, `.MODEL`, `.PARAM`, `.INCLUDE`, `.LIB`, and elements. Its models and subcircuits are modules that the source can instantiate |
| `//! discipline-resolution basic\|detail` | LRM §7.4.4's mode for nets without a discipline (default `basic`) |

These solve for something and check it. Each prints `got=`, `want=` and
`ok=`:

| Directive | Checks |
|---|---|
| `//! acsol (x[,y]) f=F re=R im=I [tol=T]` | the small-signal solution of the unknown `x`, or of `x − y`, at F; needs `analysis ac` and `solve`, and adds F to the frequencies. T is absolute, and by default 10⁻⁹ of the magnitude |
| `//! noisesol V(p[,n]) [input=UNKNOWN] [f=F [psd=S] [inpsd=S]] [total=V] [rtol=R]` | the noise between two nets: its density at F, the same referred to the input, and the root of its integral over the sweep; needs `analysis noise`, `solve` and frequencies. R is 10⁻⁶ unless given |

And these assert what a device **publishes** to a simulator:

| Directive | Checks |
|---|---|
| `//! noise KIND(row,col)#SOURCE [KEY=VALUE]...` | one line per noise generator, in the order of the contributions (LRM §4.6.4). KIND is `thermal` (`white_noise`), `flicker` or `table`; generators with the same SOURCE number are one source and correlated. Keys: `name`, `white`, `flicker`, `ef`, `interp=linear\|log`, `points=f:v,...`, `psd=f:v,...`, `corr=k:rho` (the correlation with generator k, LRM §4.6.4.6) and `rtol` |
| `//! acstim (row,col) [name=ac] [mag=1] [phase=0]` | an AC stimulus that enters the equation of `row` and leaves that of `col` (LRM §4.6.3); `gnd` is ground |
| `//! acdyn (row,col) f=F re=R im=I [tol=T]` | what `ddt`, `idt`, `absdelay` and the filters add at F to the Jacobian entry d res[row] / d x[col] |
| `//! abstol NAME = v, ...` | the absolute tolerance of an unknown (LRM §3.6.1.2), or the one that a `ddt` names (LRM §4.5.3), where it is no plain term of a contribution: `ddt$0`, `ddt$1`, ... in source order |
| `//! meta KIND NAME [desc="..."] [units="..."]` | the descriptions and units a declaration publishes (LRM §2.9.2): all rows, KIND `parameter`, `variable` or `net` |
| `//! limit [UNKNOWN = v, ...] -> [UNKNOWN = v, ...][, converged = 0\|1]` | the point that `$limit` allows (LRM §9.17.3): before the arrow the unknowns of the last point where they differ from the bias, behind it what becomes of the bias, and whether it can be the solution ([`$limit`](limit.md)) |
| `//! seed UNKNOWN = v, ...` | where a cold start begins (the same page) |

`//! noise none` and `//! meta none` say that the device publishes no such
row, which is a claim, where an absent directive claims nothing. One example
of most of them:

```verilog
{{#include ../examples/testbenches/published.va}}
```

```console
{{#include ../examples/testbenches/published.out}}
```

In `acsol`, `acdyn`, `acstim`, `noise` and `abstol` an unknown has the name
that the transcript prints, `out` or `I(a,b)`. Only in `noise` is the flow of
a branch written with its punctuation spelled out, `flowZ28aZ2cbZ29`.

Two more lines are accepted and change nothing, because every run does what
they ask for: `//! display record` (display output belongs to accepted points)
and `//! breakpoints` (the run stops at the breakpoints of the model).

## Lines that only the suite reads

The VAMS Conformance Suite grades a transcript by further `//!` lines.
`vera --run` accepts and ignores them; you need them only to contribute a
fixture to the suite.

| Directive | Meaning |
|---|---|
| `//! reject NOTE`, `//! reject-only NOTE` | the source must be refused with a diagnostic |
| `//! neighbour FILE` | with a refusal: the legal variant of the same source, which must compile and pass. It tells a real restriction from a blanket refusal |
| `//! reject-run NOTE` | the source compiles, and the *run* must fail |
| `//! checks N` | exactly N `ok=` verdicts must be printed, all `ok=1` |
| `//! exit N`, `//! exit any` | the run's expected exit status |
| `//! stdout TEXT`, `//! expect stdout FILE`, `//! diagnostic` | what the run must print |
| `//! lrm 5.6.1`, `//! lrm 5.6.1:2` | the clause of the LRM the fixture tests, or one normative sentence of it |
| `//! inherited IEEE 1364-2005 9.2` | the same, for a clause the LRM inherits from IEEE 1364 |

`warn`, `nowarn`, `xfail`, `fd-exempt`, `lrm-reject` and `inherited-reject`
are ignored in the same way.

## What the runner does to find a solution

A point counts as a solution when its equations hold (LRM §8.3.3): the last
Newton step is within the tolerances, and so is what each equation is off by.
Where Newton's method fails at an operating point, the run adds conductances
to ground and takes them away in steps, and if that fails too it lets the
circuit settle with a capacitance at every node. The answer is always a
solution of the circuit itself. When nothing helps, the run ends with status
1 and names the equation that is off by the most.

`$limit` returns its first argument in a testbench
([`$limit`](limit.md#who-does-the-limiting)), and a function outside its
domain, `sqrt(-1)`, is an error at a solution and not on the way to it.

## Mixed designs

A model with a digital half (LRM chapter 7) runs under the mixed-signal
scheduler, which adds the time points that events of either half ask for; see
[Mixed signal](../learn/mixed-signal.md). `sweep` and `limit` are not
available there and end the run with status 77, as `qsite`, a line of the
suite's vocabulary, does in every run; `seed` and `noisesol` have no effect.
`psweep` works: each value is a run of its own.

## Programs and libraries

`vera --emit=exe model.va` puts the testbench into the program, which takes
`--param` and `--tolerance` itself:

```sh
vera --emit=exe -O3 -o model model.va && ./model --param r=2000
```

`./model --device=lib:./libmodel.so` and `--device=osdi:./model.osdi` drive
the same testbench through a library of the same source instead of the
program's own code. Build that library with `--testbench-device`. It is how
VerA's own tests hold its libraries to `--run`, and a way to hold a library
to your testbench.

`//! seed`, and `//! limit` of a model that calls `$limit`, ask about a device
of `--emit=core`. `vera --run` answers them; a program ends with status 77.
