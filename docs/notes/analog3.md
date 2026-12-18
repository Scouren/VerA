# analog3: remaining Verilog-A / Verilog-AMS conformance gaps

Branch `analog3` took over the areas of lang-analog, analog-hier and mixed (their notes:
`lang-analog.md`, `analog-hier.md`, `mixed.md`). Back-end-facing semantics are in
`lang-analog.md`, "For the back end" (rows marked analog3).

## `analog initial` (LRM 5.2.1, 8.2, 8.4.1)

* Parser: `analog initial statement` is an `AnalogBlock` whose token after the main token
  is `initial` (no new node kind, so the flattener and the splitter copy it unchanged).
* Sema (`Analyzer::analogInitial`): the body is analysed with `Ctx::initialTok`; access
  functions, analog operators, event and small-signal functions, contributions, event
  controls and `$stop` are VA0318. The process is `if ($analog_initial$) body`, inserted
  before every analog block (several initial blocks keep their source order).
* Interpreter: `$analog_initial$` is `AmirMachine::analogInitialPending` (1 until the first
  accepted point after a reset or a new card), so a psweep re-runs the block (5.2.1:2).
  Variables it assigns are read before assigned in the rest of the body, so lowering keeps
  them in memory (they persist).
* Mixed: reading a digital value in an analog initial block is VA1400 (5.2.1); the
  splitter's `v = v;` keep statements go into the first analog block that is not an
  initial block; the mixed runner writes the analog variables a digital process reads
  right after the first (tentative) DC solution, so digital initial blocks see what the
  analog initial blocks assigned (8.4.1).

## Concatenation and replication (LRM 4.2.12, 4.2.13), sized literals

* `{a, b}` / `{n{a, b}}` in analog code (`Analyzer::concatExpr`): with a string operand
  that is not a literal, a string (`$sformat("%s%s..", ...)`); of literals only, a folded
  string literal (an empty literal is one zero byte when it is not alone, so
  `integer x = {"H", ""}` is 0x4800); otherwise an integer of the operands' bits
  (sized literals keep their width, integers are 32 bits, string literals 8 bits per
  character), folded when constant, else `(acc * 2^w) | (x & mask)`. Rules: VA0633
  (unsized constant, real operand, negative count, zero width, a run-time count of an
  integer replication or a real run-time count). A count that reads a parameter is a
  run-time count (the card can change it); a string replication with one is the internal
  `$str$repeat(s, n)` (Impure, `vams_sys_str_repeat`).
* Sized literals: digits beyond 64 bits wrap (the low bits are kept); a signed literal
  narrower than 32 bits is sign-extended; a literal wider than 32 bits is accepted only
  when its value is below 2^16 (wide arithmetic is not modelled: VA0902 otherwise).
* Not done: concatenations as assignment targets, bit/part selects of integers, 64-bit
  integer parameters (`integer_parameter_precision*`), a zero replication's operand
  evaluated once.
