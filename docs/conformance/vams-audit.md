# Audit of VerA against the Verilog-AMS LRM (branch conf-ams)

What the conformance suite does not test. The suite's score no longer finds bugs, so this
audit went through its list of sentences (`$SUITE/spec/vams.tsv`) and through the clauses, and wrote
programs of its own. They are in `tests/lrm/`, one file per clause. An expected value comes from
the rule or from a closed form, never from a run of VerA. Each program runs through `--run` and
through the executable, the contract library and the OSDI library (`./check.sh`; differences
that OSDI or speed impose are listed in `tests/lrm/routes.known`).

## Sentences

`$SUITE/spec/vams.tsv` has 1,643 sentences; tests cite 1,440. All 203 uncited ones were read. The suite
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

## Second pass (branch conf-ams2)

New programs: `tests/lrm/E_spice.vams` and `E_spice_devices.vams` (Annex E), `03_strings.vams` (3.2, 3.3), additions to
`06`, `07`, `10`. The device equations are checked against a second statement of them,
`tests/lrm/inputs/spice_ref.py`: DC currents, charges and terminal admittances, both polarities, two temperatures.

* **SPICE (Annex E).** `diode`, `bjt` (Gummel-Poon), `mosfet` (Shichman-Hodges with charge-conserving gate charges), `jfet`,
  `mesfet` (Statz) and `tline` have behaviour. Cards K, T, B, `.PARAM`, `VALUE=`, AC, PWL and SFFM are read; what is not
  read is reported. **S** A SIN card gave a cosine, PWL and AC of a source card were dropped, a PULSE without a width had
  none. Without IC a capacitor is open and an inductor a short at the operating point (they were a short and an open).
* **Solver.** **S** Flow sources that read each other's flow settled on a wrong value. **S** Equations that contradict each
  other (two different potential sources in parallel, a flow into a net with no path) counted as solved.
* **Strings.** **S** A `string` in a digital process was one bit. The type now works there, is shared between the contexts
  in both directions, and arrays of variables take their initialiser in a digital context too.
* **Mixed signal.** **S** x and z in words of a discrete array read as 0. **S** Bits of a vector inside a larger operand of
  `===` were taken by position, not by declared index. Bits and parts of array words; run-time selects of vectors of any
  width; static libraries. A statement with an error that no diagnostic names is refused (it used to vanish).
* **VPI.** **S** Applications were not loaded for a Verilog-AMS design without analog blocks.
* **Clause 11, analog objects** (diagrams 11.6.1-11.6.10, 11.6.12, 11.6.20; `tests/vpi/analog_objects`): **S** a variable
  had no value, a module no variables and parameters; branches only probed or declared, vectors of nets, ports and
  branches, the nets of a child's own ports, contributions of quantities, param assigns and most properties were missing.
  **S** A named branch and the unnamed one of the same nets were one object.
* **Clause 12, analog routines** (`tests/vpi/analog_routines`): **S** the small-signal flow of a branch whose flow is no
  unknown read 0; vpi_get_real of the frequencies read 0; string arguments of an application's analog tasks and functions
  were refused; the ac points of a mixed design were not shown to applications. In a mixed design (`tests/vpi/mixed_objects`)
  **S** a variable that an analog block assigns read 0.
* **S** A mixed module with a digital declaration right before `branch (...)` did not parse; `aliasparam` was refused in
  one.
* **Annex A**: 629 legal and illegal forms of its productions, `tests/lrm/inputs/grammar_forms.py` (in `check.sh`). **S** a
  wreal port on an integer expression passed the integer's bits. New: vectors of `wreal` (3.7), wreal ports on real
  expressions, branch terminals and `ground` with every form of A.2.1.3, `[discipline] [net type]` in port declarations,
  `@e`. Refused now: a case without items, a null loop body, `analog ;`, `inf` outside a parameter's range, a port
  declared twice, two natures bound as potential or flow, `ground` of a net nobody declares, `<<<` and `>>>` in an analog
  block of Verilog-AMS too (4.2.11).
* **Annex C** (`tests/lrm/C_subset.vams`): `===`, casex, nets of discrete disciplines, net types and `reg` in port
  declarations and functions without `analog` are refused in Verilog-A; `default_discipline` is warned about (C.4 leaves
  it out, C.12 does not). `time` and `realtime` variables stay: C.4 names the data types it excludes. **Annex D**: every
  nature, discipline and constant of our headers was compared with the text. **Annex G**: obsolete forms, no deviation.
* **Several top-level modules** (6.2.1, 7.8.6): one that names what is in another (`$root.supply.vdd`, a node alias, a
  parameter) is one system with it. **S** `$analog_node_alias` in the condition of an `if`, as 7.8.6 writes it, was never
  resolved. The rules of 9.20 for its arguments are enforced in hierarchies too; a path without `$root` is searched upward (6.7).
* **Interactions** (end of `tests/lrm/07_mixed.vams`): supply-sensitive connect modules, arrays of instances, paramsets in
  generate loops, two continuous disciplines on one net, names both ways, `$table_model`, restarts of
  transition/slew/idtmod, event lists of both contexts.
* **Libraries** report domain errors and `x % 0` when built with `--domain-errors`.
* **Keyword sets** VAMS-2.3 and VAMS-2.4 are their own (what changed is in Annex G); 2.4's printing also listed `assert`,
  which this LRM does not mention: it stays an identifier.
* **5.6.1** A contribution to a net that only discipline resolution gives a discipline is warned about (VA0639), an error
  with `--strict-lrm`; 35 fixtures of the suite rely on it, and 7.4 and Annex F say what the net is.
* OSDI cannot carry: the last point, a retry at an event, small-signal sources, frequency
  responses other than a charge's, a digital half.
* The suite's VPI applications were not run by this pass.

## Third pass (branch conf-rest)

* **Digital values in analog expressions (7.3.1, 7.3.2)**, every way in: `tests/lrm/07_values.vams`. **S** x and z in an array
  passed whole (functions, `$table_model`). **S** `{w[1], w[0]}` of array words took 32 bits for each; a concatenation of more
  than 32 bits lost its upper bits, also in Verilog-A (now up to 64, more is an error unless an integer variable takes it).
  **S** A signed vector was read as signed: Table 7-1 sets the sign bit to 0. **S** `===` on a concatenation, or an operand
  with arithmetic, compared x as 0. **S** Bits past the end of a vector read 0 in a run-time select. **S** Bits of a range
  written with an expression (`d[W:4]`) were taken by position. **S** A `time` beyond 31 bits was cut (now an error of the run).
  **S** Selects by a hierarchical name were not checked for x. **S** A digital value in the argument of an analog event a
  digital process waits for (`@(cross(V(p) - d))`) was not either. New: words, bits, arrays and `===` by hierarchical names, bits
  of words whose range depends on a parameter, run-time selects inside operands of `===`, x in concatenated labels.
* **S A digital port without a discipline on an electrical net was left out without a word** (`output reg q;`, `buf(q, ...)`):
  F.2.1 step 4.a makes it digital, so it gets a connect module, or an error (VA1404) if no rule names one.
* **S** A variable read only through a 64-bit operation (`$realtobits(x)`, `{i, j}`) was 0 at every point (Verilog-A too).
* **4.2.4** `%` with a real operand in digital processes; a zero second operand is an error. **6.5.2.2** differing ranges of
  a port's two declarations are an error that names both (VA0641); a range that only one of them has is a warning (VA0640, group
  `port-range`, an error with `--strict-lrm`).
* **Several top-level modules (6.2.1)** (`tests/lrm/06_hierarchy.vams` `tops_*`, `tests/run/tops.va`): **S** only one of them was
  simulated. A run (`--run`, an executable, a library with a testbench) has them all; a testbench's lines are of the last one
  with analog behaviour that has every net they name, another top is addressed by path (`V(probe.p)`). A library of devices
  still has a device per top.
* **Digital events (8.4, 8.5)** (`left_limit*` in `07_mixed.vams`, closed forms with the order of convergence): the step that
  ends at an event was integrated with the new value of the digital signal. Now the left limit is solved with the old one, and
  the solution restarts from it.
* A top module whose port list selects bits (`module m(p[1:0], p[2]);`) works as an instance of it does.
* **VPI scopes (11.6.3; 1364 26.6.3, 26.6.44)** (`tests/vpi/scopes`, `mixed_scopes`): generate blocks, the arrays loops make of
  them, and named blocks are objects of analog and mixed designs, with what they declare; nets of generate blocks were listed
  under the module. Contributions in generate blocks are listed. **S** Which instance a contribution belongs to was counted by
  source position, and wrong where an analog loop repeats it: with two instances a branch flow read the other one's value.
  Not listed: parameters declared in a named block.
* **S `ground` declared in an instance or a generate block (3.6.4)** (`ground_*` in `06_hierarchy.vams`) was lost: the net floated, and what
  flowed into it had nowhere to go. A port declared so makes the net it is connected to the reference node, also one bit of a vector.
  `ground g;` of a vector net was refused in Verilog-AMS (not in Verilog-A).
* The warnings the LRM only suggests are groups that are off by default: see the end of `ieee1364-audit.md`.

Decisions where the LRM leaves room: `limexp` is allowed under run-time conditions; a Z filter with
a pole at z = 1 starts from 0; a table with a single isoline is held constant; surplus ordered
parameters are ignored with a warning (VA0815); `$vt` uses the 2018 constants, `P_K` and `P_Q` the
1998 ones of `constants.vams` by default.

One suite fixture pins a limit of VerA 0.23 that its own header names, and VerA now accepts the
construct: `verilog-ams/ch07_mixed_signal/prim_connect_vector_terminal_rejected.va`. It belongs in
the list "not mirrored" of README.md.
