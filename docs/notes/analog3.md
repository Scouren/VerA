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

## absdelta (LRM 5.10.3.4), tasks that end an analog initial block

* `absdelta` stays VA0318 in an analog block. In a digital process the splitter moves it
  into the analog program as `@(absdelta$a2d(...)) mx$e<k> = mx$e<k> + 1;` (sema takes
  `absdelta$a2d` as the builtin), the digital values in its arguments read through their
  D2A cells, and a time_tol argument becomes `max(time_tol, <time precision>)`
  (5.10.3.4:1002). Counters `mx$e<k>` (`MixedLinks::Link::sameTime`) are delivered also
  from a solution again at the same time, so an enable that turns non-zero fires at once.
* `vams_op_absdelta` (src/sim/analog_ops.cpp; state a = x at the last event, b = its
  time, hist = direction, extreme, enable, last x): events at the first point, at dc
  sweep points, when enable turns non-zero, when x moved by more than delta from its value
  at the last event (not within time_tol of it; located inside the step by a retry at the
  interpolated time, half an expr_tol past the threshold), and when x turns back by
  expr_tol from its extreme; delta = 0: every point at which x changed. Only a change of
  x triggers (changing delta or the tolerances does not). expr_tol absent or 0: 1e-12.
* Value checks (constants): delta, time_tol, expr_tol >= 0, enable an integer (VA0622).
* `$finish`, `$stop`, `$fatal` or `$error` in an analog initial block: the analog block's
  `$strobe` output of that evaluation is dropped and the run ends after the point
  (`$error`: as a failure, exit 1) (LRM 9.7.1:4, 9.7.3:7, 9.7.3:1003).
