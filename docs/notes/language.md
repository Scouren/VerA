# Notes: language corners (branch language, December 2026)

What was refused, ignored or computed wrongly by main 7c1f484 (specification: 19 items, 265 programs), and how each
works now. Tests: `tests/lrm/{04,05,06}*.vams`, `07_shared.vams`, `1364_names.v`, `tests/run/ieee1364_genblk_names.v`.

## Hierarchy

* **Terminals tied together or to ground** (a diode-connected transistor). LRM 4.4 refuses `V(n, n)` as a module writes it,
  not what a connection makes of `V(d, g)`. `Flattener::accessCall` compares the nets as written: if they differ and the
  flat nets do not (or both are ground), the access names a branch of its own, `branch (n, n) \u.tied(d,g) ;`
  (`TiedBranch`). One direction is declared; an access written the other way is negated.
* **Parameters the structure depends on**: `collectShapeNames` (src/hier/flatten.cpp) finds them by module and name, over
  the source as written: generate conditions, genvar loops, ranges, the path of `$analog_node_alias`, and what these are
  computed from. `HParam::shape`, `VAMS_PARAM_STRUCTURE`. A library refuses a card that changes one; `--param` with any
  `--emit` builds the other. A `//! psweep` of one: `StructuredDevice` (sim/structures.h) is a device that chooses by the
  card; `--run` compiles a structure when a point asks for it (`compileStructure`), a program holds one model per value
  (`addStructures`, `vams_testbench.structures`, symbols with a suffix).
* **Paramsets select alike in both halves**: `elab::ParamsetElab` was part of the flattener's elaborator; the digital
  simulator derives from it too. The digital program keeps of a paramset its parameters, aliases and `.name = value;`.
* **Names**: the first of several names looks for a scope that holds the next one (1364 12.6), an object of that name does
  not end the search; an unnamed block avoids a name declared after it, too (12.4.3, `declaredGenblks`).
* **An out-of-context declaration** (`electrical u.a;`, LRM 3.10) means what the same declaration in the module of `u` means:
  a port above gets its connect module, the net's own digital children get theirs at their ports, and the module's own
  processes, assignments and primitives may not use it (`VA1400`, `usesDigitally`), only through an access function. A connect
  module is written into the text of a module, for all its instances; if only some of them need it: `VA1402`.

## One file table in a mixed design (LRM 9.5.1, 9.5.1.2)

The digital `FileTable` owns every file. An analog evaluation may be repeated or thrown away, so the analog half has a view:
`vams_files::open` and `content` are taken anew from the table by each evaluation (`openFile`: `stale`), and what the
evaluation does is a list of operations (`vams_files::log`) that `vams_ctx_accept` plays on the table. `$fopen` reserves a
descriptor (`FileTable::reserve`), the same one at each iterate; the file opens when the point is accepted, or before, when the
digital half uses the descriptor it was given. `$fdebug` writes at once. The run-time library calls the table through
virtual functions, so a library of an analog model does not contain it. Before: two tables, and the analog one rewrote the
whole file at each accepted point, over what the digital half had written.

## The mixed runner

* A solution that prints, writes or ends the run becomes final before the digital half goes on to a later time. So a
  transcript is in the order of time, and `$finish` of an analog block ends the digital half in its slot.
* Two explicit events of one slot (LRM 8.5.3.6): what the earlier statement printed, did to files, and whether it ends the
  run are the entries an evaluation without the event does not have (`entriesBeyond`, `Kept`).

## Integers in analog code

* Unsigned `/`, `%` and conversion to real: `toLong` at the width of the expression, then 64-bit arithmetic; `udiv` and
  `umod` (HIR, AMIR, the CFG kernels) where the width is 64. A width of the context wider than the expression's is not
  given to its operands beyond 32 bits: sized bottom-up, as the suite has it.
* More than 64 bits: a concatenation or a literal as an operand is pieces of 32 bits (`wide_`): exact in comparisons, `&&`
  and `||`; with a real it is its value.
* `a[i] = v` on an integer: the variable with that bit replaced; the index is evaluated once.
