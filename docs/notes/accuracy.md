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
