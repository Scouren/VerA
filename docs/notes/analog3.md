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
