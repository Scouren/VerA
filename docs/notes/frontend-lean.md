# frontend-lean: the front end's counts against the first skeleton

Counts are callgrind instructions, Release (-O3, GCC 13), `vamsc-bench --count` (the gate's sections) unless a
line says otherwise. The table with the skeleton's numbers is in the commit message of the baseline.

* **Parameter set-up code** (`AmirModule::setup`) is made only for `--run`, `--emit`, `--gpu` and the kernel and
  LLVM dumps: the last argument of `lowerModuleToAmir`. A check, `--dump=amir` and a session do without;
  `AmirDevice` stops with a message if it meets a module that was lowered without it.
* **Read before assigned** (LRM 3.2): `assignedFirst` answers "no variable is" in one pass over the expression
  columns when every variable is assigned by a statement of the analog block itself before it is read.
  Otherwise the scan with conditions runs at once; the scan without conditions is gone (every published
  compact model needed the second one anyway).
* **VA0405** (a contribution that is never finite): a value can only be known to be infinite or NaN if a constant
  is, or if `+ - * /` had two constant operands. Lowering notices both while it emits; the walk over the
  instructions runs only then.
* **Lexer**: state tables and edge lists have a character-class table of their own (`kSymbolClass`), so other
  text pays no test for them. The end of a part is masked into its last bitmap word.
* **Parser**: `parse()` checks once that the stream ends with Eof; the cursor cannot pass an Eof, so
  `peek()` reads without a bound. `behind(i)` is the one look past a bracket, bounded by the final Eof.
* **Attributes** (IEEE 1364-2005 3.8): the innermost scope around an attribute comes from the sorted token
  extents of the scopes' definitions, each worked out once.
* **Tried, no gain: cold fields of `HParam` in a side table.** Making it *larger* by 184 bytes (272 -> 456) changes the
  front end at 100,000 lines by about 0.1 % of its instructions and no clear number of cache misses, so
  making it smaller by as much cannot give back more. `HVar` and `AmirModule` were not measured on their own; most of
  `AmirModule`'s cost was the second module for `setup`, which a check no longer makes.
* **Tried, not kept: `Ast::mayHave` as a memchr over the kind column** instead of notes made after parsing: 13 lines
  fewer and -340 k instructions in parse, but +100 k in hier (12 kinds are asked for) on 10,000 lines, which the speed gate refuses.
