# accuracy: what a solution is, and where the points of a run are

Both runners (`vams/sim/runner_core.h`, `src/sim/runner.cpp`, `src/sim/mixed_runner.cpp`), so `--run`, programs and `--device=` alike.

## A point is a solution when its equations hold (LRM 8.3.3)
* Newton's method ends when the step is within the tolerances of the unknowns **and** what every equation is off by is explained by
  errors of the unknowns within tolerance: `|res_i| <= sum_j |J_ij| (abstol_j + 1e-6 |x_j|)` (`RunnerCore::satisfied`). It needs no
  tolerance of the equations. One pass over the rows per solution, and mostly one entry of each.
* Before, a circuit whose derivative vanishes "converged" anywhere: `1e-3*tanh(5*(V-3))` to 5.3e11 V with status 0.
* "The equations have no solution" (a loop of potential sources) is said only of a linear device: its Jacobian elsewhere is the same, bit
  for bit. In a nonlinear one a contradiction at an iterate says nothing (a thyristor was refused so); it goes on and ends in "did not converge".

## Points of a transient
* A step ends at the breakpoints the device asks for (the events of `timer`, LRM 5.10.3.3; the corners of `transition`, 4.5.8; the
  samples of `zi_*`) and is no longer than the smallest `$bound_step` in force (9.17.2), in every mixed run and every analog one with
  `//! solve` (without it the testbench lists the points at which the model is evaluated, and those are all). `//! breakpoints` says nothing any more. A pulse between two times of the grid was not seen before. `RunnerCore::stepEnd`.
* The shortest step `$bound_step` can ask for, `$bound_step(0)` too, is 1e-9 of the transient. The host of a library is told nothing of a
  bound of 0 (ngspice would stop).
* A mixed design in which nothing digital reads the analog half goes to the breakpoints before a digital event with the digital values of
  before (`Mixed::walk`).
* `timer`: an event time is met to 1e-12 of itself, not to 1 ps: `timer(0.4p)` fired at 0.
* The digital half learns of a solution once it is chosen: the times tried on the way to a located crossing are no time slots (they
  became 13 points each).
* The last point of a mixed run that a digital `$finish` ends is at that time, once. Where nothing digital reads the analog half it was the
  point before, printed twice, with the digital values of `$finish`.

## `$random` without a seed
The position in the sequence is state like any other: an evaluation that is not accepted gives its numbers back (`vams_ctx::random`,
`randomAccepted`). Before, the numbers of a run depended on the iterations, on rejected steps and on whether a file was open.

## Operating points (`RunnerCore::solve`)
Newton's method first. Where it does not converge at a static point: conductances from every node to ground from 10 mS down to 0.1 pS, in factors
that adapt (`gminSteps`), then the transient of the circuit with 1 uF at every node (`pseudoTransient`). The answer is always Newton's on the
circuit itself. A point that Newton finds costs what it did. `tests/run/dc_*.va`: a latch, a bandgap loop, flat tanh and atan, a thyristor;
ngspice 47 gives the same bandgap (1.1173 V, ours 1.1174) and thyristor (0.8119, 0.7830, 0.0289 V). A circuit without a solution ends in the message of the plain method.

## Step control: `//! tolerance` (`vams/sim/step_control.h`, off without it)
    //! tolerance [reltol=1e-3] [trtol=1] [chgtol=1e-14] [maxstep=T] [minstep=T] [method=trap|gear|euler] [text=all|grid]
    vamsc --run --tolerance=reltol=1e-4 model.va        ./model --tolerance=reltol=1e-4        (wins over the directive)
* `ddt` and `idt` by the trapezoidal rule (or Gear 2, or backward Euler) with steps that follow the error, estimated per charge from divided differences.
  The kernels are unchanged: every method is `(q - q*) / he`, and the runner hands them q* for the last charge and he for the step (`Device::chargeHistory`,
  `DevicePoint::dtInt`).
* Every declared time, breakpoint and located event is a point. After a discontinuity (start, breakpoint, event, corner of a wave,
  `$discontinuity`, a reset of `idt`) two unseen solutions a very short time later give the slopes behind it, and tell a charge that jumps from one
  that moves fast. `cross` without tolerances is located to reltol of the step. A step without a solution is tried shorter.
* `maxstep` is a 50th of the transient by default: an oscillation about zero that nothing drives needs a bound (`$bound_step`, or `maxstep=`), as in any simulator: a
  `cross` on `idtmod` whose cycle is shorter than the step sees every other one.
* The tolerance of a `ddt` is its own (LRM 4.5.3), or that of the nature it is contributed to, divided by the factors before it that the default card gives (`1e-12*ddt(V(a))`).
* Error against closed forms (ring, rectifier, van der Pol: Radau at 1e-10), largest over all points or, for those three, over the ten declared times:

| circuit | reltol 1e-3 | 1e-4 | backward Euler, 20,000 steps |
|---|---|---|---|
| RC step | 58 points, 2.6e-4 | 68, 1.6e-4 | 4.6e-5 |
| RLC, Q = 100, 20 periods | 797, 0.18 | 1,763, 0.036 | 0.17 |
| rectifier | 190, 4.7e-3 | 336, 1.3e-3 | 1.4e-3 |
| ring oscillator | 854, 0.059 | 1,868, 0.010 | 0.19 |
| 1 ns and 1 ms | 103, 4.4e-4 | 128, 1.1e-4 | 2.0e-3 |
| 1 us pulse every 100 us | 424, 8.6e-4 | 718, 2.2e-4 | pulses missed |
| van der Pol, mu = 100 | 572, 7.4e-3 | 1,230, 1.6e-3 | run ended at 184 us of 300 |

  ngspice 47 at its reltol 1e-3 / 1e-4: RLC 187 points 1.56 / 427 points 0.64; ring 168 points 1.1 / 461 points 0.26; pulse 215 points 1.3e-2 / 278 points 3.2e-3.
* Libraries (`--device=`): the charges of each equation, as the interface returns them. A model with `idt`, `laplace_*` or `absdelay` integrates inside: exit 77 with the
  reason. OSDI gives no event times, only a bound: no restart there.
* `tools/analog_fuzz.py`: random ladders; the program prints what `--run` prints, with and without control, and 1e-3 agrees with 1e-6. 160 seeds.
* Not done: an improper `laplace_*` (more zeros than poles) still answers a jump of its input with a finite spike over the first step.

## Step control in mixed runs
The analog half solves towards the next digital event, may refuse its solution, and tells the digital half only of one it keeps (LRM 8.4.4). No digital state is
ever taken back. Where nothing digital reads the analog half it goes to the time of a digital change with the values of before, then restarts.
`relax3.vams` (an RC between two thresholds that a digital process switches; the acceptance case, `tests/mixed/tol_relax.vams`), largest relative
error of the crossing times in 10 time constants, on a grid of one:

| | points | crossings (11 are right) | error |
|---|---|---|---|
| before `crossing_points` was fixed (points nobody asked for refined the grid) | 103 | 8 | 0.38 (first 1.675, eighth 9.24 us) |
| now, without control | 23 | 8 | 0.38 (first 1.675 for 1.214 us, eighth 9.43 for 7.15) |
| reltol 1e-3 | 180 | 11 | 1.6e-3 |
| reltol 1e-4 | 302 | 11 | 4.9e-4 |
| reltol 1e-5 | 404 | 11 | 1.2e-4 |

## Frequency sweeps and noise
    //! acsweep dec|oct|lin N F1 F2
    //! noisesol V(p[,n]) [input=UNKNOWN] [f=F psd=S [inpsd=S]] [total=V] [rtol=R]        (with `analysis noise`, `solve` and frequencies)
The noise at an output from all generators by one solution of the transposed system a frequency; generators of one source add as amplitudes with
their signs. Printed per frequency (V^2/Hz) with the part of each source, referred to an input, and integrated over the sweep (a power law between two
frequencies). The runs are of one instance: `$mfactor` scales nothing in them, as in every other analysis here.

## What a point costs (`tools/digital_speed.py`, rows `tran-*`)
Instructions of three programs (-O3, x86-64-v3), before the first milestone, after it, now: RC, 4,000 points 23.15 / 23.59 / 22.10 M; ladder of 20
diodes, 1,000 points 52.00 / 52.68 / 52.10 M; mixed, 4,000 points 43.75 / 44.23 / 42.95 M.
