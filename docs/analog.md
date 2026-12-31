# Verilog-A: hierarchy, the analog language, the runner

What happens to an analog source between the parser and a printed transcript, and how VerA reads the places where the LRM
(Verilog-AMS 2023) leaves a choice. The rules clause by clause, with their tests: `conformance/vams-audit.md`.

```
 syntax tree ── src/hier ──> flat syntax tree ── src/sema ──> HIR ── src/lower ──> AMIR ──┬─ src/ir/amir_eval.cpp ──> --run
                                                                                           └─ src/ir, src/backend ──> machine code
```

## Flattening (`src/hier`)

A design with instances, generate constructs, defparams or paramsets becomes one flat module per top-level instance, right after
parsing, as **tokens** that are parsed again. So every later stage sees ordinary modules, sema checks a flattened design with all its
rules, and a child's parameter that depends on one of the top still follows it. The price is one more parse, linear in the design.

* **Names**: `u1.r`, `g[2].u.x`. The top's own names are unchanged, because testbenches use them.
* **Locations**: each token keeps the place it came from. One whose meaning changed (a genvar that became a number) is a
  `hier::TokenPatch`, never a new location.
* **Ports**: a child's port *is* the net its parent connects. The nets joined this way take the most specific discipline;
  incompatible ones are `VA1301`. Vectors, part-selects and concatenations are joined bit by bit.
* **Parameters** carry the expression of their final value, so the range check points at the override. A value that decides the
  *structure* (a generate condition, a range, an analog loop's bound: `collectShapeNames`, `src/hier/shape_params.cpp`) is fixed when
  a library is built; a card that changes it is refused with the `--param` that builds the other one. A `//! psweep` of one makes a
  structure per value.
* **Branches**: lowering names an unnamed branch by its two nets. Where one instance forces a potential between nets that others use
  too, or reads its own flow there, the instances get nets of their own, tied by 0 V sources (`Flattener::isolateBranches`).
* **`$mfactor` and the geometry parameters** (Table 9-29) multiply and add down the hierarchy; every flow contribution is scaled once.
* **Paramsets** (6.4, `src/elab/paramset.cpp`): of the candidates whose ranges and ports fit, the one with the fewest parameters left at
  their defaults wins, then the most local parameters with ranges, then the fewest open ports.
* **SPICE** (Annex E): `stdlib/spice_primitives.vams` has the primitives of Table E.1; `src/hier/spice.cpp` reads `//! spice` netlist lines
  (`.SUBCKT`, `.MODEL`, `.INCLUDE`, `.LIB`).

`--dump=flat` prints the result as source text. Rules that keep it linear: tables by top-level module (`ByTop`), dominators as a tree
(`ir::Dominators`), never a loop over all variables of the design per statement (`VarSet`, `src/lower/assigned.h`).

**Why not one body per class of instances.** Of the compile time of 1,000 MOS-like cells the front end is 16 %; a shared body would save
about 15 % for 1,500 lines and a way to be silently wrong. The back end finds equal cells itself ([backend.md](backend.md)). What would speak
for it again is memory: 10,000 cells take 0.9 GB.

## The reference (`--run`)

`AmirMachine` (`src/ir/amir_eval.cpp`) interprets the AMIR as lowering made it, with derivatives of its own, so neither the optimiser nor the
autodiff pass is part of the reference. `AmirDevice` (`src/run`) makes it a `vams::Device` (`include/vams/sim/device.h`), and
the runner (`src/sim`, library `vamssim`) drives any `Device`: the interpreter, a compiled point form, a contract library, an OSDI library. The runner
is one piece of code for all of them, which is why their transcripts can be compared byte for byte.

* **A point is a solution when its equations hold** (8.3.3): the Newton step is within the tolerances *and* what each equation is off by is
  explained by errors of the unknowns within tolerance (`RunnerCore::satisfied`). Without the second part, `1e-3*tanh(5*(V-3))` "converged" at
  5e11 V.
* **Operating points**: Newton's method; where it fails, conductances to ground from 10 mS down to 0.1 pS, then the transient of the circuit with 1 uF
  at every node. The answer is always Newton's on the circuit itself.
* **Transient steps** end at the declared times, at the breakpoints the device asks for (`timer`, corners of `transition`, samples of `zi_*`)
  and at located events, and are no longer than `$bound_step` says.
* **Step control** is off without `//! tolerance [reltol=] [trtol=] [chgtol=] [maxstep=] [minstep=] [method=trap|gear|euler]` or `--tolerance=`.
  Libraries refuse it for models that integrate inside (`idt`, `laplace_*`, `absdelay`).
* **An evaluation that is not accepted leaves no trace**: text, files, random numbers and operator states belong to the evaluation
  and are committed with the point (`vams_ctx_begin`, `vams_ctx_accept`).
* **Domain errors** (`sqrt(-1)`) are errors of a *solution*; an iterate on the way may leave the domain.
* **Small signals**: `//! acsweep dec|oct|lin N F1 F2`, `//! noisesol V(p[,n]) ...` (one solution of the transposed system per frequency), and
  checks of a device's own claims (`//! noise`, `//! acdyn`, `//! acstim`, `//! abstol`, `//! meta`).
* **The linear solver** (`src/sim/linear_solve.cpp`) is a sparse LU: one order per pattern (Markowitz), then flat arrays. It is as
  fast as a dense one at n = 2 and ten times faster at n = 32; the dense one is kept to decide and word the diagnosis of singular systems.

Largest error against closed forms, over all points or ten declared times (reltol 1e-3 / 1e-4): RC step 2.6e-4 / 1.6e-4 in 58 / 68 points; a series RLC
with Q = 100 over 20 periods 0.18 / 0.036 in 797 / 1,763; a ring oscillator 0.059 / 0.010 in 854 / 1,868. ngspice 47 at the same settings: RLC 1.56 / 0.64 in
187 / 427 points, ring 1.1 / 0.26 in 168 / 461.

## Choices the LRM leaves, and what VerA does

| Subject | Here |
|---|---|
| a comparison as a number (4.2.1, 1364 5.5.1) | in analog arithmetic an integer 0 or 1 (`-5 * (a > b)` is -5); in digital code unsigned, as 1364 says |
| integers | the width and sign rules of 1364 5.4 and 5.5 up to 65,535 bits (`src/sema/integers.cpp`); `tools/expression_fuzz.py` (`--wide`) compares them with the digital evaluator, written apart. Beyond 64 bits an expression is still one operation in the HIR; the arithmetic on pieces of 32 bits (`base/wide_ops.h`) is one text for constants and for generated code (`sema/wide_expr.h`, `lower/wide.cpp`) |
| a parameter of more than 32 bits | a real to a card, an OSDI host and a caller of a library (their interfaces have nothing wider), and words of 32 bits to the module (`Analyzer::declareWords`): a default and a value of an instance keep every bit, a card's number has the 53 of a real |
| `idt(x)` without an initial condition (4.5.4), `laplace_*` with a pole at s = 0, `zi_*` with one at z = 1 (4.5.11, 4.5.12) | an unknown of its own whose equation at DC is x = 0, solved for also without `//! solve`. Outside a feedback loop it is undetermined: a simulator finds the matrix singular. `--run` refuses an `idt` whose x is not 0 there (it can be given an initial condition) and starts a filter at 0 (`RunnerCore::holdOpenLevels`) |
| a filter whose poles depend on a parameter | has such an unknown too: a card may move a pole to DC (`Analyzer::poleAtDc`) |
| `$arandom`, `$rdist_*` with a constant seed (9.13.1) | the state belongs to the call as it is written, per module instance, also in the body of a function |
| `$prev(e)`, VerA 0.23's, not in the LRM | the value of `e` at the last accepted point, 0 before the first, kept also where the call does not run; what follows from parameters and the temperature is itself (`src/ir/previous.cpp`) |
| `(* vera_scratch *)` before a declaration, VerA 0.23's | the variables begin every evaluation with their initial value, 0 without one: nothing is kept from point to point |
| `limexp` (4.5.13) | the exponential, at every converged point |
| an unknown `$name` (2.8.3) | legal; warning `VA0636`; a function is 0, a task does nothing |
| `$fatal(n)` | exit status 2 for n = 2, else 1 |
| `$simparam` | the names the runner publishes are one list (`kPublishedSimParams`). In a parameter's default a number of that list is a parameter of the module, `$simparam.tnom`, which the runner or the host gives when a card is set up (`Analyzer::declareSimParams`); another name gives its second argument |
| `analog initial` | runs again until the first accepted point; what it assigns stays; its strobes are dropped when it ends the run |
| op-variables a bias did not assign | keep their last value (3.2) |
| two instances' sources over the same nets | parallel branches; a probe from outside reads the sum |
| `$table_model` | read once per call site, at its first evaluation; ties of the closest point snap away from zero |
| `$random` without a seed | the position in the sequence is state: rejected evaluations give their numbers back |
| nesting | 16,000 levels on the driver's 512 MB stack |

## Testbench lines

`vera --run` executes the lines of the root file that start with `//!`. They are the vocabulary of the VAMS Conformance Suite, read by
`src/sim/testbench.cpp`; the table with every directive is in `conformance/README.md`. The ones used daily:

```
//! param NAME = V             a parameter of the top module (also --param NAME=V)
//! bias V(p) = 0.7            an unknown held at a value          //! sweep V(p) = 0, 0.5, 1
//! solve                      find the others by Newton's method   //! psweep NAME = 1, 2, 3
//! time 0, 1n, 2n             a transient                          //! wave V(p) = 0, 1, 1
//! temp 398.15                kelvin                               //! print none | residual | all
```

A directive the runner cannot express ends the run with status 77, an unknown one with status 2.

## Known limits

* An operation on wide integers that would take more than 16,777,216 instructions (a division of 3,000 bits by a value known only at run time) is refused (`VA0902`).
* An improper `laplace_*` (more zeros than poles) answers a jump of its input with a finite spike over one step.
* Noise and small signals are of one instance: `$mfactor` scales nothing in `//! noisesol`.
