# Notes: language corners (branch language, December 2026)

What was refused, ignored or computed wrongly by main 7c1f484 (specification: 19 items, 265 programs), and how each
works now. Tests: `tests/lrm/{04,05,06}*.vams`, `07_shared.vams`, `1364_names.v`, `tests/run/ieee1364_genblk_names.v`.

## Hierarchy

* **Terminals tied together or to ground** (a diode-connected transistor). LRM 4.4 refuses `V(n, n)` as a module writes it,
  not what a connection makes of `V(d, g)`. `Flattener::accessCall` compares the nets as written: if they differ and the
  flat nets do not (or both are ground), the access names a branch of its own, `branch (n, n) \u.tied(d,g) ;`
  (`TiedBranch`). One direction is declared; an access written the other way is negated.
* **Parameters the structure depends on**: `collectShapeNames` (src/hier/shape_params.cpp) finds them by module and name, over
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

* Width and signedness follow IEEE 1364-2005 5.4 and 5.5 (`src/sema/integers.cpp`): an operation is computed at the shape
  of its operands, and again from its operands where a wider or an unsigned expression, or an assignment to an integer,
  gives them another context. `tools/expression_fuzz.py` compares random expressions with digital code, whose rules are
  implemented apart (`src/elab/bind.cpp`), and run time with parameters.
* **Decision: is the result of a comparison unsigned?** IEEE 1364-2005 5.5.1: "Comparison results (1, 0) are unsigned,
  regardless of the operands"; so `x = -5 * (a > b)` is 4294967291 in digital code, and we print that there. The analog
  text differs: LRM 4.2.1 says the result of a relational or logical operator on reals "is an integer value 0 (false) or
  1 (true)" (1364 has "a single-bit scalar value" in the same sentence), and its example in 4.2.5 subtracts "zero (0) or
  one (1)" from `foo` in `foo - (1 < a)`; with an unsigned result, an integer `foo` of 0 would give a real 4294967295. In
  analog arithmetic the result is therefore an integer value: -5. The LRM says it of real operands only; taking integer
  operands the same way is our reading, since a model cannot be expected to change sign with the type of `a`.
  Compared itself, a comparison stays one unsigned bit (1364 5.5.1, LRM 4.2.9: `(a < 0) < a` is 1 for a = -2), as the
  conformance suite has it (`unsigned_operand_makes_the_expression_unsigned.va`); so it is in a concatenation and a
  display field.
* Beyond 32 bits the LRM and 1364 part again: LRM 4.2.9 extends "the smaller operand", which for an operation on
  integers is its 32-bit value (`(a << k) == 40'h00_FFFF_FFF0`), where 1364 5.4.1 would widen the shift. As the suite has it.
* More than 64 bits: a concatenation or a literal as an operand is pieces of 32 bits (`wide_`): exact in comparisons, `&&`
  and `||`; with a real it is its value.
* `a[i] = v` on an integer: the variable with that bit replaced; the index is evaluated once.
