# conf-reasons: is a source refused for the right reason?

`docs/conformance/reasons.tsv` states, for 316 reject fixtures the suite gives no usable legal twin for, the rule, the
expected diagnostic (`CODE@LINE`) and an edit that makes the source legal; `run.py` checks them (docs/conformance/README.md,
"The reason for a refusal"). Writing the rows before looking at vamsc's output found these faults, all fixed here.

**Legal source that was refused**
* An analog function with `output` or `inout` arguments in a design with a digital process (`VA0809`:
  the rule for digital functions, IEEE 1364 10.4.4, was applied to it). `tests/mixed/function_outputs.vams`.
* An analog function called above its declaration (LRM 4.7 asks for no order): `itemOrder` in `src/sema/functions.cpp`.
  `tests/run/function_order.va`.
* `wreal x;` in a Verilog-AMS design without other digital content ("cannot find discipline `wreal`").

**Illegal source that was accepted**
* A variable assigned by a digital process and through an `output` argument of an analog function (LRM 7.2.2, 4.7.2.3).
  It was hidden behind the first fault.
* `real wreal;` (Annex B).

**A wrong or unusable reason**
* Real numbers without a digit on one side of the point, and `12'dz1`: `VA0004` at the number, not "expected `;`".
* `x = ;`-like errors gave "expected `;`" just before the real one: a token is reported once (`Parser::errorTok_`).
* Mutual recursion of analog functions: "unknown function"; now `VA0638`, which names the way round.
* `$signed`, `$driver_count`, ... in an analog block: "unknown function"; now `VA0318` with the clause.
* A misspelled type string of `$rdist_*` in a paramset: "unknown function"; now `VA0622`.
* Text behind the file name of an `include`: reported as a bad item of the source; now `VA1100`, and `include ""` is `VA0102`.
* A macro call without its `)`: the rest of the file was taken as the argument.
* `child c1;`: "cannot find discipline `child`"; now `VA0813`, the parentheses are missing.
* A contribution to a branch that is assigned indirectly, to ground-ground and the like: "must be a branch access"; now
  `VA0637`. A module that instantiates itself: `VA0502` at the instance.
* After a syntax error, reserved function names (`real cos;`) are reported too, and `real endcase;` closes nothing.
* `VA1401` points at the two assignments, the uwire rule at the second driver, the signal-flow rule at `inout p;`.

Not done: analog integers above 64 bits, real degrees of freedom of `$rdist_*` (README.md of the conformance directory).
