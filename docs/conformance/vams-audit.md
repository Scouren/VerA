# Audit of vamsc against the Verilog-AMS LRM (branch conf-ams)

What the conformance suite does not test. The suite's score no longer finds bugs, so this
audit went through its list of sentences (`spec/vams.tsv`) and through the clauses, and wrote
programs of its own. They are in `tests/lrm/`, one file per clause. An expected value comes from
the rule or from a closed form, never from a run of vamsc. Each program runs through `--run` and
through the executable, the contract library and the OSDI library (`./check.sh`; differences
that OSDI or speed impose are listed in `tests/lrm/routes.known`).

## Sentences

`spec/vams.tsv` has 1,643 sentences; tests cite 1,440. All 203 uncited ones were read. The suite
marks every one of them as not testable: 122 non-normative, 39 unspecified, 30 optional, 12 not
observable. So the deviations below are in *cited* sentences: a fixture exists, but for one form
of the rule only. Most were found where two features meet (generate and connect modules,
parameters and vector ranges, a library and an existing file).

## Clauses

| Clause | Sentences | Programs (of them illegal or failing) | Depth |
|---|---:|---:|---|
| 2 lexical | 74 | 29 (20) | numbers, strings, escapes, attributes |
| 3 types, natures, disciplines, nets, branches | 118 | 68 (38) | all sections |
| 4 expressions, operators, noise, functions | 183 | 79 (40) | operators against closed forms (step and AC), `ddx` of 35 expressions against their derivatives |
| 5 analog behaviour | 183 | 91 (32) | contributions, indirect assignment, switch branches, events, loops, jumps |
| 6 hierarchy, paramsets, generate; Annex E | 172 + 36 | 91 (36) | port expressions, instance arrays, paramset selection, hierarchical names, SPICE primitives |
| 7 mixed signal; Annex F | 94 + 34 | 151 (24) | access both ways, connect modules, x and z, selects, resolution |
| 8, 9 scheduling, system tasks | 66 + 224 | 57 (20) | `$table_model` (every control), distributions (moments), files, `$limit` |
| 10 directives | 26 | 23 (3) | keyword sets, macros, SPICE and AC odds and ends |
| 11, 12 VPI | 297 | none new | only the uncited sentences were read; `tests/vpi/` stands as it was |
| Annexes A, C, D, G | 113 | through the clauses above | no pass of their own |

## Deviations found and fixed

Silently wrong results are marked **S**.

* **Lexical, directives.** `1e1_0`; `__VAMS_COMPACT_MODELING__`; `` `begin_keywords`` of an IEEE
  1364 set leaves the AMS words free as identifiers.
* **Types.** Bit and part selects of integers; widths of concatenation operands; parameter and
  function ranges that depend on parameters; local parameters and arrays of blocks and functions;
  an alias given in two spellings; attributes without a value; `V(n, n)`; a default outside its
  range when the run gives another value; **S** `ground` of a vector net grounded nothing.
* **Operators.** `ddx` had no derivative of its own (now instructions, so nested `ddx` and
  Jacobians are right); **S** `above` located without its tolerances; `idtmod` upper bound and its
  AC gain; derivative of `absdelay` by its delay; breakpoints of Z filters; the slopes of `asinh`
  and `acosh` for large arguments.
* **Behaviour.** `@(final_step)` at the end `$finish` makes; a function outside its domain is an
  error of a solution, not of an iterate on the way to it.
* **Hierarchy.** Port expressions that name bits; connections shared out over instance arrays;
  vector ports whose bits are different nets; **S** `potential()`/`flow()` across instances;
  analog functions with output, array and string arguments; generate-block names that collide
  with a declaration; a paramset whose module has too few ports.
* **Mixed signal.** Generate blocks with probes, events and local variables; probes in tasks;
  connect modules on bits, parts, concatenations, vectors and gate terminals, and on nets that a
  generate block declares; resolved disciplines of vector nets and of nets in generate blocks;
  `wire` and discipline in two declarations; an x or z value in a solution is an error; an output
  argument counts as an assignment (both contexts: VA1401; an event for a digital `@(x)`); digital objects by hierarchical name;
  **S** run-time selects of vectors over 32 bits; **S** selects and whole reads of vectors whose
  range depends on a parameter; **S** analog arrays read by a digital process gave 0; **S** a
  connection that is a concatenation of nets was dropped; **S** `//! acdyn` and `//! noise` of a
  mixed design were ignored.
* **Compiled routes.** **S** Constant selects of discrete vectors read the whole vector in
  executables and libraries (the flag was not in the image); libraries did not report x and z reads.
* **System tasks.** `$table_model` with one two-dimensional array; `$sscanf` of an empty string;
  `$realtime`/`$abstime` exact at a tick; **S** `$fopen(..., "w")` of an existing file appended in a
  library run.
* **SPICE.** Independent sources take part in AC; the interface-only primitives (`diode`, `bjt`,
  `mosfet`, `jfet`, `mesfet`) conduct nothing: **S** before, now a warning (VA1304).

## Open

Required or useful, not done:

* A string variable assigned in one context and read in the other: refused (VA1402).
* A run-time select reaches 124 bits of a vector whose range depends on a parameter; beyond them
  the run ends with an x-value error. A whole vector over 31 bits cannot be compared with `===`
  in an analog block (LRM 7.3.2 limits groupings to 31 bits).
* A contribution to an implicit net without a discipline is accepted (LRM 5.6.1 forbids it): the
  suite's fixture `undeclared_interconnect_port_binding.va` requires it.
* Library devices without the run-time library do not report a function outside its domain or
  `x % 0`; a host may turn the report on for the others (`VAMS_HOST_DOMAIN_ERRORS`).
* `--emit=lib` (static) of a mixed design is refused (VA0902); executables and shared libraries work.
* The keyword sets `VAMS-2.3` and `VAMS-2.4` are treated as the 2023 set.
* The SPICE semiconductor primitives have no behaviour (the LRM leaves it to the implementation).
* OSDI cannot carry: the last point, a retry at an event, small-signal sources, frequency
  responses other than a charge's, a digital half.
* VPI (11, 12) got no new tests here, and the suite's VPI applications were not run.

Decisions where the LRM leaves room: `limexp` is allowed under run-time conditions; a Z filter with
a pole at z = 1 starts from 0; a table with a single isoline is held constant; surplus ordered
parameters are ignored with a warning (VA0815); `$vt` uses the 2018 constants, `P_K` and `P_Q` the
1998 ones of `constants.vams` by default.

One suite fixture pins a limit of VerA that its own header names, and vamsc now accepts the
construct: `verilog-ams/ch07_mixed_signal/prim_connect_vector_terminal_rejected.va`. It belongs in
the list "not mirrored" of README.md.
