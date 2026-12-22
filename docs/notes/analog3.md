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

## `$table_model` (LRM 9.21)

* Sema (`Analyzer::tableModelCall`): the inputs are the arguments before the first
  string (a file name) or array (a variable or parameter array, an assignment pattern or
  a `{...}` concatenation of numbers). The HIR call carries `(N, mode, M, inputs...,
  file | (length, elements...) per array, control)`, control "" when omitted. VA0634: no
  inputs or no source, arrays of different lengths, too few arrays, and for a literal
  control string: a sub-string longer than 3 characters, an unknown character,
  dimensions that do not match the inputs, a dependent selector beyond the columns (for a
  file found at compile time next to the root source or in the working directory, its
  first sample line gives the column count).
* `$table_model` is class Impure with a state slot (one per HIR call, so a site in an
  analog function inlined several times is one site); the interpreter calls
  `vams_op_table_model` (src/sim/table_model.cpp) with the arguments as `vams_arg` and
  gives the result the derivative `sum partials[3+k] * d(input k)`.
* Run time: the data is captured at the site's first executed call (file: whitespace
  separated numbers, `#` comments, blank lines skipped); identical duplicate points are
  dropped, a duplicate with another dependent value, a non-numeric entry, a missing file
  and `E` extrapolation outside the table are run failures. Schemes: `D` closest point
  (a tie snaps away from zero), `1` linear, `2` C1 quadratic spline (its one end
  condition at the low end: `C` S' = 0, else the first piece is the secant), `3` cubic
  spline (`C` end clamped S' = 0, else natural); extrapolation `C` the end value, `L`
  linear with the interpolant's end slope. Columns: one per control sub-string (`I`
  included), or N without sub-strings; the dependent is that count plus the selector.

## Nature attributes of nets, nodesets, out-of-context declarations

* `net.potential.attr` / `net.flow.attr` (LRM 3.6.1.3; parser: a Member whose main token
  is `potential`/`flow`, then the attribute): `abstol` and `units` from the nature the
  discipline binds (with the discipline's overrides), a user attribute from the
  discipline's `potential.attr = v` override, else the nature's (or its parent's)
  declaration, evaluated as a constant. `access`, `ddt_nature`, `idt_nature` are names,
  not values: VA0317.
* Nodesets (LRM 3.6.3.2): the parser makes `electrical n = v;` a Declarator child of the
  NetDecl (an assignment pattern for a bus; a blank pattern element is an EmptyArg, VA0628
  anywhere else). Sema stores `HNet::hasNodeset/nodeset` (a constant; per bus element);
  `AmirDevice` gives the unknown `hasNodeset`, the runners start Newton there. Rules: a
  list mixing names with and without nodesets, a nodeset on a discrete discipline
  (VA0318), a non-constant value (VA0401). The elaborator ignores a NetDecl's nodeset (no
  continuous assignment).
* Out-of-context declarations (LRM 3.10, F.2): `electrical inst.net [= v];` (parser: a
  Member chain, in a Declarator with a value). The flattener (`readOutOfContext`) gives
  the instance's net that discipline (it decides the net class, over its own declaration;
  two different ones on a net: VA1303); a value is a hierarchical nodeset: the one written
  highest in the hierarchy wins, over the net's own. Such declarations are not copied into
  the flat module. Not done for connect-module insertion (`src/mixed/connect.cpp`).

## Indirect branch assignments (LRM 5.6.7)

* Parser: `target : f == g;` is a Contribution whose main token is the `:` (its rhs the
  `==` expression). Sema (`indirectStmt`): HIR `Contribute` with c = 1 and value `f - g`.
  Rules: the target is `V(...)`/`I(...)` (VA0306); the left side of the equation is a
  branch probe or ddt/idt of one, the right side any expression (VA0318); not under an
  event control, a loop, a run-time condition or a condition that calls analysis()
  (VA0625); a branch assigned indirectly takes no direct contribution (VA0306).
* Lowering: the branch gets a flow unknown (as for a potential source) and
  `contrib_indirect pos, neg, value`; the interpreter makes `value` the equation of that
  unknown (BranchSum mode 3), its flow entering the node equations. The back end refuses
  the op (cfgKernelGap: "an indirect branch assignment").

## `ground` of a declared net; `$analog_node_alias`, `$analog_port_alias` (LRM 9.20)

* `electrical g; ground g;`: the elaborator no longer declares `g` twice, and a `ground`
  declaration names no discipline (`ground electrical g;` takes the Modifier's); the
  flattener does not replace the `ground` keyword by a resolved discipline.
* Sema (`aliasCall`): only in an analog initial block, not under a run-time condition,
  the first argument a local scalar or vector net name (no select, not a port), the path a
  string literal or string parameter, a path naming a local net that is itself aliased:
  VA0318. Where the flattener has not resolved it the call is 0 (`calln`, no arguments).
* Flattener (`resolveAliases`, before net classes are formed): for each instance, the
  calls in its analog initial blocks (a constant `if` picks its arm; a run-time one hides
  its calls): the path is `[$root.]top.inst...net` or `net[k]`; it resolves to 1 when it
  names a scalar net (or one element of a vector) of a compatible discipline (a port for
  `$analog_port_alias`) and the local net is a scalar; the local net then joins that node
  (the last call for a net wins), and the call is replaced by its value. `I(<p>)` is
  renamed like any name, so a net aliased to a top port reads that port's flow.
  Not done: a whole local vector joined to a scalar node, re-resolution on a psweep of a
  parameter the path depends on.

## Legality rules added in M8

`$fopen` type outside table 9-24, `$limit` with a numeric algorithm or too few arguments
for pnjlim (4) / fetlim (3), `$discontinuity` degree not a constant integer >= -1,
`$bound_step` negative, `ddx` with respect to a two-node potential, `final_step()` /
`initial_step()` with empty parentheses (VA0622, VA0309); a real file descriptor, a real
`$clog2` argument (VA0308); `$realtime` in the analog context, a declaration in an
unnamed block, a null statement executed unconditionally, a parameter that hides an
access function (`parameter real V` then `V(p)`), reading the potential and the flow of
one probe branch (LRM 5.4.2; checked only in a module without other errors) (VA0318);
an upper-case scan conversion (VA0604); an analog function without formals, with an
untyped formal, or with a named block (VA0614); a branch from a net to itself (VA0306);
an untyped parameter with a string default (VA0308); a declaration named by an Annex B keyword (VA0635; escaped identifiers and an own function `expm1`/`ln1p` excepted). `tests/backend/point_calln.va`
reads `$abstime` where it read `$realtime`.

## Hierarchy: parameter aliases, genvar loops

* Instance overrides through an alias (`#(.alias(v))`, LRM 3.4.7): the elaborator renames
  the override to the alias's target (VA0812 when the target is overridden directly too).
  The flattener copies the top's `aliasparam`s (with their keyword) and drops the
  instances'.
* The flattener re-emits a genvar that indexes an analog `for` as `genvar` (no longer
  `integer`), so sema unrolls the loop (contributions and analog operators in it, `V(b[g])`);
  the unroll limit is 65536 iterations. An access's index that is no elaboration constant
  (such a genvar) is left to sema. Constant string `==`/`!=` fold (const_eval).

## Run-time domain errors (LRM 4.2.4, 4.3.2)

`vams_sys_domain_error(ctx, fn, x, y)` (vamssim) decides: sqrt, ln/log, ln1p, pow,
asin/acos, acosh or atanh outside its domain, or a modulus by zero, sets the context's
failure and returns 1. It is an error of a *solution*: an iterate of Newton's method on the
way there may leave the domain (`outsideDomain`, `VAMS_STATUS_DOMAIN`; `usable` in the runners),
and one whose residual is not finite is halved back as before. Rule: every evaluation a runner makes calls it before
the operation (`vamsc --run`, an emitted testbench executable); OSDI and device-library
evaluations do not. `AmirMachine::domainErrors` is that switch (the `--run` runners set it;
the kernel-comparison tests leave it off). Only executed code counts (a `?:` arm with work
in it is lowered as control flow).

## Analog initial tasks in vamssim; `$monitor`

* `vams_sys_initial_task(ctx, fn, what, args, n)`: the call of a task of an analog
  initial block (AMIR `systask` with `ir::kInitialTask`): "initialization" in place of the
  time; a $finish/$stop/$fatal or $error is recorded in the context, and `vams_ctx_end`
  drops the evaluation's strobes and makes an $error fatal. The interpreter calls it.
* `$monitor` / `$fmonitor` in an analog block (LRM 9.4.1): the statement arms a hidden
  flag; sema appends to the (last) analog block `if (flag) <the task>` with HIR c = 2,
  lowered as `systask` with `ir::kMonitorEmit`. The interpreter passes a site number in
  bits 16..31 of `what`; `vams_sys_display`/`vams_sys_fdisplay` then print only when an
  argument other than `$abstime`/`$realtime` (`VAMS_ARG_TIME`, argclass `kTime`) differs
  from what the site printed last (kept with the files: accepted points only); `$monitor`
  text comes with the strobes.

## Branches to a ground net across instances

`Flattener::isolateBranches` treats a branch to an explicit `ground` net as the branch to
the reference: `(out, gnd)` and `(out)` are one pair (`pairKey`, `groundNets_`, computed
per top), so one instance's potential source and another's flow contribution no longer
meet on one branch; the other instance's ground side is its own net tied by a 0 V source.

## File I/O (vamssim, LRM 9.5)

Closed descriptors and channels are reused (the lowest free one); a 31st multichannel
channel fails (0); `"a"` writes always go to the end; `$fgets` on a write-only descriptor
fails and `$ferror` then reports a nonzero code (and `$ferror(0, s)` after a failed `$fopen`
a "no such file" error); `$fscanf` that finds the end of the input before any field
returns EOF (-1) after consuming the white space; `$feof` of an unknown descriptor is 0.
Lowering: string handle 0 is always "" (a string variable read before it is assigned).

## `$simprobe`, `noise_table`

* `$simprobe(inst, name [, fallback])` (LRM 9.16): the flattener resolves a call naming a
  sibling instance (of the caller's parent) and its parameter or variable to that flat
  name; what reaches sema is the fallback, an error without one.
* `noise_table` / `noise_table_log` (LRM 4.6.4.3-4): sema checks the table (array
  parameter, part-select of one, pattern, or a file named by a string literal or
  parameter; pairs; no repeated frequency; positive frequencies for the log form; not in
  an analog initial block) and makes the call 0.0, its value in every large-signal analysis.

## Unregistered analog system tasks and functions (rule)

LRM 2.8.3 makes any `$name` grammatical (a user-defined system task or function, which
an application registers with `vpi_register_analog_systf`, 12.32); no clause makes an
unregistered one an error or fixes a value for it. In an analog block, a `$name` that
no loaded application registered (`vpi::findAnalogSystf`), that is not a built-in, and
that no standard defines (`standardSystfName`: Verilog-AMS built-ins and analog tasks,
IEEE 1364 clause 17 (`elab::sysTaskId/sysFuncId`), timing checks, `$driver_*`, 1364
Annex C, and Verilog-A 1.0's `$limexp`) compiles with warning VA0636 naming it, once per
call site (`-Werror=unregistered-systf` refuses it):

* a function call is 0.0 (a stand-in: the warning says so); its arguments are checked;
* a task enable does nothing; its arguments are checked, its variables keep their values,
  and the block runs on past it (LRM 5.3.1).

A standard name outside its context stays an error (VA0316/VA0600), and so does a name an
application registered as a digital system task or function (`vpi::isDigitalSystf`).
With an application loaded, the rule applies to the names it did not register. Digital
processes are not covered (the digital elaborator's rule).

## Operations that can fail are not dead code

`runDce` pins (`ir::kPinned`) `mod`, `pow` and the domain-checked math calls before
removing dead code, so an unused `11 % d` with `d == 0` fails the compiled program as it
fails `--run` (LRM 4.2.4); tests/amir/dce_may_fail.va.

## Rejected steps (VPI acbConvergenceTest / vpiRejectTransientStep)

tests/vpi/reject_state.va: in the analog runner (`--run`), a rejected solution leaves no
trace: a `$sformat`-held string, an event's counter, the first `$table_model` call's
capture (9.21.1) and a `$fscanf` read position are the last accepted point's at the retry
(the accept model: `Device::accept`, `vams_ctx_begin/accept`). The mixed runner
(src/mixed/run.cpp) has no VPI observer yet, so no application can reject a step of a
mixed design (reject_step_cross_event, reject_step_absdelta_events).

## Random functions (LRM 9.13)

All of Table 9-10 in the analog context: `$random`, `$arandom`, `$dist_*` (integers) and
`$rdist_*` (reals: the listing's doubles before rounding, Table 9-26), on IEEE 1364
17.9.3's algorithm (`vams::dist`, shared with the digital simulator; `vams_sys_random`,
`vams_sys_rdist_*`, `vams_sys_dist_*`). A seed variable takes the advanced seed; a
literal seed draws from a hidden integer of the call, initialised to it, and a
parameter-expression seed from one assigned in an `analog initial` of its own (so a
constant seed gives the stream a variable would). Sema: a count (degrees of freedom,
Erlang's k) is an integer 32 bits hold, wherever the call is; a constant mean or count
that is not positive is an error where the call surely runs (not in a dead operand or arm
— a constant `if` condition now makes the other arm dead —, a conditional, a loop or an
event); at run time it fails the evaluation (LRM 9.13.2), as does an `$dist_*` draw no
integer holds. Not done: the random functions in paramset statements (evaluated by the
digital elaborator, src/elab: `$arandom`/`$rdist_*` and the "global"/"instance" type
strings there).

## Breakpoints in transient grids

The runner (src/sim/runner.cpp) cuts a step at the breakpoint the last accepted point
asked for (`DeviceResult::breakpoint`, e.g. a timer's next event, LRM 5.10.3.3), as it
does for a located event: the event happens at its time, and a step rejected after it
(VPI) backs up between the breakpoint and the rejected time.

## Block and function parameters, typed declarations, plusargs

* A `parameter` in a named block or an analog function is a constant of that scope
  (`Entity::Const`, `localConsts_`): it shadows the module's and no card or instance sets
  it; `block.name` reads a named block's variable or parameter from outside the block
  (`blockMembers_`, LRM 6.7). EXTEND: ranges and arrays of such parameters.
* `inout electrical p;` gives the port its discipline (scalar ports); `time` is an
  integer and `realtime` a real (parameters and variables; EXTEND: 64-bit `time`);
  `parameter signed p = 5` is an integer (EXTEND: with a range, its width). Verilog (.v)
  files keep these for the digital lowering.
* `$test$plusargs` / `$value$plusargs` (LRM 9.12) in analog blocks:
  `vams_sys_test_plusargs` / `vams_sys_value_plusargs` read the simulation-parameter
  string `$plusargs` (one per line) that the runner publishes from `//! plusargs`; the
  value is item 0 of the scan list (the variable is left alone when nothing matched).
* Testbench directive `//! breakpoints` (emitted by a VPI banner's `tran`): see
  "Breakpoints in transient grids" — without it a grid's points are the testbench's alone.
* Not done: `pow` and the other analog math functions in digital expressions (the digital
  elaborator, src/elab/bind.cpp, does not know the source language).

## `default_discipline, $limit with a function

* `default_discipline [discipline [qualifier [scope]]] (Verilog-AMS 10.2): the
  preprocessor records a `DefaultDiscipline` mark (names in `TokenStream::markTexts`; a
  qualifier that is no net type or integer/real/reg/wreal is VA1100); sema gives a net
  declared without a discipline (undeclared, or `wire`) the default in force at its
  declaration (`defaultDiscipline`: the `wire`-qualified one for a wire, else the
  unqualified one); the bare directive and `resetall clear every default. Not done: the
  flattener's flat module (hierarchies) and the mixed split's discrete/continuous choice
  do not apply defaults; `wire`/`tri` declarations in .va files stay VA0207.
* `$limit(access, fn, args...)` with an analog function (LRM 9.17.3): checked (an input
  for vnew, vold and each further argument), then the access itself, as for "pnjlim"
  (the reference runner does not limit).
* Not done: analog event arrays (`-> ev[k]`, `@(ev[k])`): the split counts every
  trigger of an array in one `ev$mxe` and the mixed runner triggers element 0; per-element
  triggers need an element index in `MixedLinks` and `DigitalHalf::trigger`.

## Jump statements, analog `disable`, string functions (LRM 5.11, 5.3, A.6.4, A.2.6)

* Parser: `break;`, `continue;` and `return [expr];` (names, not keywords of IEEE 1364; Annex B
  reserves them) are a `Jump` node in Verilog-A/AMS; `Disable` is no longer digital-only;
  `analog function string f;` (A.2.6 analog_function_type).
* Sema (`jumpStmt`, `disableStmt`, `guardSeq`, `jumpLoop`): a jump assigns 1 to a hidden
  integer flag of its target (the innermost loop for break/continue, the function for
  return, the named enclosing block for disable); in every block the statements after one
  that may set a pending flag run under `if (!flags)`; a loop's condition becomes `!flags &&
  cond`; flags are reset where their target starts (break before the loop, continue at each
  iteration, before the step, disable at the block's entry, return at the function's entry).
  Plain HIR, so the interpreter and compiled code agree.
* Rules (VA0318 unless said): break/continue outside a loop, or with an analog for (genvar
  loop) as the innermost loop (reported once, not per unrolled iteration); return outside an
  analog function, without a value; a string returned from a numeric function or the reverse
  (VA0308); `disable` not under an event control (A.6.4), or naming no enclosing named block.
* The flattener renames a `disable` target like the block's label; the mixed splitter no
  longer rejects `disable` in analog blocks.
* Flattener fix: `itemStart` of an analog function whose first token is `analog` (was the
  whole file when no `function` token preceded it).

## AC analysis, `//! frequencies`, `//! acdyn`, `//! acstim` (LRM 4.5.7, 4.5.11, 4.5.12, 4.6.3)

* `//! analysis ac` with `//! frequencies f1, f2, ...`: each operating point is solved as
  the ac analysis's operating point (`AnalysisKind::AcOp`: analysis("ac") and ("static")
  true, ac_stim 0) and printed and accepted as usual; then per frequency the runner asks the
  device for its small-signal admittance (`DevicePoint::smallSignal`, see lang-analog.md "For
  the back end") and solves Y(j w) X = -stimulus for the free unknowns (held unknowns are
  sources without an ac part). Transcript: `--- ac f = F ---` and `x[u] = (re, im)` per
  unknown (print residual); `RunObserver::smallSignal(f, re, im)` gives a client (the VPI) the
  complex solution. Without `frequencies`, `analysis ac` is as before (the bias point
  evaluated as the small-signal analysis: ac_stim mag cos(phase)).
* `//! acdyn (row,col) f= re= im= [tol=]`: the frequency-dependent part of d res[row]/d x[col]
  (mode 1 minus mode 2), two `ok=` lines (re, im); default tol 1e-9 max(1, |want|).
* `//! acstim (row,col) name= mag= phase=`: the stimulus column must hold the listed sources
  (+phasor in row, -phasor in col; a name that is no unknown, `gnd`, is skipped); one `ok=`
  line per source.
* Limits: noise analysis (`//! noise`) is not done; transition/slew/cross keep their
  large-signal partials in a small-signal evaluation; the compiled adapters lack the mode.
* For the VPI host (src/vpi/analog_host.cpp, not this branch's): the banner's `ac fstart fstop
  points` can emit `//! frequencies ...` and implement `smallSignal` for
  vpi_get_analog_freq()/the imaginary half of vpi_get_analog_value().

## Port connections bit by bit, port expressions (LRM 6.5.1, 6.5.7)

* An actual that is a part-select (`[a:b]`, `[b +: w]`, `[b -: w]`), a concatenation, or a
  whole vector of another range than the port's connects the port bit by bit
  (`Flattener::actualBits`: the bits most significant first; `elems_`: per port bit, by its
  offset from the LSB, the net bit it is). `elemTarget(obj, index)` follows whole aliases,
  scalar-to-bit aliases and `elems_`; `netTarget` is its whole-object case. A bit `o[k]` of
  such a port (constant k) is emitted as its target (`collect`, `accessCall`); the port is
  not declared in the flat module; each bit's net class takes the port's discipline. Using
  such a port whole in analog behaviour is VA1300. Rules (VA1302): width mismatch, bounds
  outside the net, a select against the net's direction, a select of a scalar.
* Port expressions in a module header (`module m({a, b}, .x(n), , c)`): sema declares the
  nets they name as ports; the flattener binds a child's port expression bit by bit to the
  actual (VA1300 for a bit of a vector inside one); a null port or `.x()` connects nothing;
  a top module's port list lists the nets.
* The access function a child applies to its port is checked against the discipline the
  child declares (VA0303), unless an out-of-context declaration decides the class
  (`ownAccess` accepts the accesses of derived natures' roots).

## Generic access functions (LRM 5.4.1); `__LINE__`, `__FILE__` (LRM 10.7)

* `potential(...)`, `flow(...)` in expressions and as contribution targets (parser: an
  Ident/Call whose token is the keyword); sema maps them to the net discipline's access.
  The flattener's branch bookkeeping (isolateBranches) does not see them in a child yet.
* Preprocessor: `line directives are recorded per file (`lineRemaps_`); `__LINE__ and
  `__FILE__ (unless the user defined them) are defined afresh at each use: the physical line
  renumbered by the last `line before it, the path the file was opened by (or the `line
  file name).
* Two string literals compared with ==/!= are compared at their full width (IEEE 1364 3.6),
  i.e. as texts up to leading NULs, no longer by their low 32 bits.

## VPI: ac analysis

`*! analysis ac <fstart> <fstop> <points>` emits `//! frequencies` (points evenly spaced);
`AnalogHost::smallSignal` fires acbAcceptedPoint per frequency with vpi_get_analog_freq() the
frequency and vpi_get_analog_value() real and imaginary parts (tests/vpi/ac.c). EXTEND: the
flow of a branch that is no unknown reads 0 in a small-signal point.

Open: analog event arrays (`-> ev[k]`, `@(ev[k])`) need a per-element trigger in
`DigitalHalf::trigger` (src/dig, back end) and in the split's `$mxe` links.

## `begin_keywords in Verilog-A/AMS files; preprocessor and lexical rules

* In a .va/.vams file an IEEE 1364 keyword set (`begin_keywords "1364-2005"`) keeps the
  analog keywords and `<+` (LRM 10.6: the directive does not affect tokens) and frees the
  Verilog-AMS function names: the preprocessor emits `Mark::KeywordSet` (a = 0 for a 1364
  set), and sema's Annex B check (`reservedName`) allows `sin` there. In .v files the sets
  switch the reserved words as before; `<+` splits by the file's language. (Unit test
  `begin_keywords_switches_the_reserved_words` and tests/preproc/begin_keywords.vams updated.)
* `end_keywords without a `begin_keywords, a `begin_keywords inside a paramset, `define
  formals not separated by commas or escaped, a sized number whose size starts with 0, a
  unary operator applied to a unary expression (also in Verilog-A/AMS, A.8.3): errors.
* The child access-function check skips SPICE primitives (their body serves any discipline).

## Analog math and random functions in digital and paramset expressions

* `elab::Options::analogMath` (set for Verilog-A/AMS by the flattener, connect-module
  insertion, the mixed split's digital check and the mixed runner; `DigitalRunOptions::
  analogMath`): `pow`, `sqrt`, `exp`, `ln`, `log`, `floor`, `ceil`, the trigonometric and
  hyperbolic functions, `atan2`, `hypot` in a digital expression are the IEEE 1364 system
  functions of the same meaning (`$pow`, ..., `log` is `$log10`). EXTEND: `abs`, `min`, `max`;
  the compiled mixed program (src/backend/digital_exe.cpp) does not set the option.
* `$arandom(seed [, type])` and `$rdist_*(seed, ... [, type])` with a constant seed, where the
  elaborator evaluates (paramset statements, parameter values): the first draw of the seed
  (vams::dist), "global"/"instance" select no other stream for one trial; a fractional count
  or a mean that is not positive is VA0622. The flattener emits such a parameter's elaborated
  value as a literal.

## Parallel instances' own unnamed branches

`isolateBranches` also separates a pair of nets on which two or more instances contribute
flows and one of them reads the flow back (`I(p, n)` inside the instance): each contributor
but one gets its own branch (LRM 5.4.2: the unnamed branch is the module's), so its probe
reads its own flow; `I(inst.branch(p, n))` from above reads that instance's. A flow read only
from outside (the top's `I(p, n)` over parallel instances) still reads the sum.

An instance whose port flow is read, `I(<a>)` inside it or `I(u1.branch(<a>))` from above
(LRM 5.4.3, 5.5.5), keeps port `a` as a net of its own (`portFlowIso_`, bindPorts), joined to
the net outside by `V(outside, u1.a) <+ 0`; the read becomes `I(outside, u1.a)`, the flow
of that source: what flows into the instance through the port.

## `aliasparam` in a paramset (LRM 3.4.7, 6.4, A.1.9)

The parser takes `aliasparam` among a paramset's items; it counts as an item declaration. In
selection (`instantiateParamset`) an override through one of the candidate's aliases names
its target (both: VA0812; an empty `.a()` overrides nothing); an alias of a system parameter
(`aliasparam m = $mfactor;`) names the instance's own. The flattener copies no alias of a
paramset (a paramset statement `.alias = v` reaches the module's alias through the
elaborator's override renaming). Open: a defparam through a paramset's alias
(paramset_outer_defparam_alias), the tie rule of hierarchy_empty_paramset_tie.

## casex / casez in analog blocks (Verilog-AMS, Annex C)

In Verilog-AMS (not Verilog-A) `casex`/`casez` are accepted in analog code. A label that is a
based literal with don't-care digits (z and ?; in casex also x) compares `(selector & care)
== value` (`wildcardLabel`); the selector must then be an integer (VA0308); a casez label
with an x digit never matches; other labels compare as in `case`. tests/run/casez.vams.

## Integers wider than 32 bits (Type::Long)

* `Type::Long` (base/types.h; ConstValue::wide, InternPool Tag::Long): AMIR values hold the
  64 bits in their double slot; ops in lang-analog.md "For the back end" (`cvt`, `bitcast`,
  `shl`, `lshr`, `ashr`, the arithmetic ops of type Long). HIR: `Cvt`, `Bitcast`, `Shl`,
  `Shr`, `AShr`, `LongNorm` (a = operand, b = width | 0x10000 signed: the low bits,
  extended; no-op from 64 bits on).
* Sema: an integer expression has a shape (width, signedness; `shapeOf`). A sized literal
  of more than 32 bits (up to 128 bits held as 64 bits sign-extended; others VA0902), an
  unsized decimal beyond 2^32 (2147483648 .. 4294967295 stay 32-bit), an untyped parameter
  with such a default (`HParam::longShape`) are Long. An operation with a Long operand is
  computed at the larger width, each operand extended from its own width (zero-extended
  unless both are signed; an unsized number always sign-extends), bottom-up as the suite's
  model has it; the result is reduced to the width (`LongNorm`). Unsigned comparisons of
  64 bits and more flip the sign bits. Assignment to an integer keeps the low 32 bits;
  conversion to real is exact up to rounding (unsigned 64-bit values are not negative).
  Constant Long expressions without parameters fold (`fold`).
* `$realtobits(r)` (64 bits, unsigned), `$bitstoreal(i)` (LRM 9.11); `$clog2` takes its
  argument as an unsigned number of its own width (`$clog2(4'shf)` is 4; a Long one by a
  binary search of its bit length). `%s` of a Long shows the bytes of its width.
* Parameter defaults: a real converted to an integer parameter is rounded and keeps its
  low 32 bits (constant: folded; dependent on parameters: `cvt` through Long at set-up).
* The back end refuses Long (known_via_*.txt, tests/exe_vs_run.known).
* Open: four-state digits (`4'hx`), sub-32-bit widths in arithmetic (`4'hf + 4'h1`
  outside `$clog2`), IEEE context propagation into operands, unsigned 64-bit division.

## `unconnected_drive in an analog hierarchy; contributions that are never finite

* The flattener holds an input port of an instance left unconnected, of a module declared
  under `` `unconnected_drive pull1 `` / `pull0` (IEEE 1364 19.9, `elab::Scope::
  unconnectedDrive`), at 1 / 0 of its potential nature: `analog V(<u.a>) <+ 1.0;` is
  emitted into the flat module (scalar input ports with a discipline; inouts are not pulled).
* VA0405 (lowering, `lowerModuleToAmir`): a contribution that every evaluation makes (its
  block is on every path from the entry to the return) whose value is infinite or NaN at
  every point: a non-finite constant (variables are SSA values, so `bad = 1.0/0.0` is
  traced) reaching it through + - * negation or the numerator of / (LRM 7.3.2.1).

## Unsigned 32-bit comparisons; paramset string ranges; vertical tab

* A comparison of Integer operands of which one is unsigned (a sized literal without `s`,
  a comparison result, a sum with one, IEEE 1364 5.5.1) compares the unsigned numbers:
  each operand as a real, 2^w added when negative (w: a literal's or variable's own
  width, else the comparison's: an operation is context-determined). Analog code only.
* Paramset selection (src/hier/paramset.cpp `inRange`) checks every value-range clause of
  a candidate's parameter: intervals, `exclude`, and string sets `from '{"a"}`.
* The digital elaborator gives a part-select whose constant bounds do not fit 64 bits
  (outside every declared range) the value x in each bit (IEEE 1364 5.2.1).
* Fixtures that pin a VerA limit are listed in docs/conformance/README.md; vamsc accepts them.
* The lexer reports each vertical tab (U+000B) as VA0001 (IEEE 1364 3.2, LRM A.9.4): a
  memchr before the SIMD stage, which still classifies it as white space.

## Noise generators (`//! noise`, VerA's export claims)

* `Device::noise(point, gens, why)` (include/vams/sim/device.h, `NoiseGen`): the generators
  at a point. `AmirDevice::noise`: structure from the AMIR (each contribution, in body
  order, names the noise calls its value depends on, left to right, through arguments,
  selects, phis and memory variables; a (branch, call) pair is a generator, a call is a
  source numbered by first appearance); values by probing (`AmirMachine::noiseProbe`: that
  call is 1, the others 0; the change of each branch's contributions is the coefficient).
  white = coeff^2 pwr, flicker = coeff^2 pwr (ef its exponent), a table's points times
  coeff^2 (sorted; a file is read as (f, p) pairs, `#` comments). A flow contribution's
  generator is (pos, neg) (`gnd` for ground); a potential one's is its flow unknown
  `flow(pos,neg)`, row == col; names Z-escaped (`(` is Z28).
* `noise_table` / `noise_table_log` are now calls (name, file | f0, p0, ...) of class Noise,
  0 in every large-signal analysis (src/backend/cfg_kernel.cpp: `cfgCallN`, value 0).
* An instance with `$mfactor` m divides each noise call by sqrt(m) (flattener): m times the
  power of a flow source (the contribution is scaled by m), 1/m of a potential source's.
* The runner (`noiseChecks`) prints one `ok=` line for the generator count, then per claim
  one for `kind(row,col)#source` and one per attribute (name, white, flicker, ef, interp,
  points, psd, each corr=k:v; rtol= is the tolerance, default 1e-9). A correlation is the
  sign of the two coefficients' product within one source, 0 across sources. Compiled
  devices do not implement `Device::noise` (exit 77; known_via_*.txt).

## Nesting depth

The LRM states no nesting depth. `vamsc` runs the compiler on a thread with a 512 MiB stack
(tools/vamsc/main.cpp, as `runDigital` does for the digital simulator), and the parser's
limit follows the stack of the thread that parses (`Parser::maxDepth`): 16000 levels on
256 MiB or more, else 1000 (in-process callers such as vamsc-test keep the old limit and
tests/parser/deep_nesting.va). Later stages run on the pool's default stacks; 16000 levels
of a sum or of parentheses were checked to compile and run.

## NUL characters in strings

A string literal keeps its `\0` bytes as an argument of a display or format task (`%s` pads
them, `%h` shows them, `$fwrite` writes them); as a string value, stored in a variable or
compared, it is the text without them (`storedString` in lowering). `$sformat` and `$swrite`
drop NUL bytes from what they store, after padding (src/sim/sys_tasks.cpp).

## Array parameters in a hierarchy; `$mfactor` as a constant

* The elaborator does not evaluate an assignment-pattern value of a parameter (an analog
  array parameter, LRM 3.4.4; src/elab/elaborate.cpp `declareParams`); the flattener copies
  the pattern of the final value and the parameter's declared dimensions, so an override
  `#(.c('{4.0, 5.0, 6.0}))` reaches sema, which checks the element count.
* `$mfactor` counts as a constant in a condition (sema `isConstant`): the card fixes it, so
  an analog operator may sit under `if (... && $mfactor > 0.0)` (LRM 5.8.1, 6.3.6).

## Compatible disciplines; implicit nets

* A branch or an access between nets of two disciplines is allowed when the disciplines
  are compatible (LRM 3.11.1, `compatibleDisciplines`): same domain, and each of the
  potential and flow natures absent from both or of equal units.
* An implicit net used in analog behaviour takes the discipline discipline resolution gives
  it from the ports it connects (the flattener's net classes); only a net that gets none is
  refused (VA0313).

## Reductions and arithmetic shifts in parameter values; ranged parameters

* A reduction operator (&, ~&, |, ~|, ^, ~^, ^~) in a constant expression (a parameter's
  value) reduces the bits of its operand at its own width (`reductionExpr`); inside an
  analog block it stays refused (LRM 4.2.10). `<<<` and `>>>` are refused in a Verilog-A
  analog block only (LRM 4.2.11), not in a parameter's value.
* `parameter [msb:lsb] p` / `parameter signed [msb:lsb] p`: an integer of the range's width
  (unsigned unless `signed`; `HParam::longShape` holds the shape for an Integer too), its
  value reduced to that width; wider than 32 bits it is a Long. EXTEND: more than 64 bits;
  a card value is not reduced to the range's width yet.

## Branch lists

`branch (a, b) x, y;` (A.2.1.3): the parser makes one BranchDecl per name, each with
terminal nodes of its own (the terminals are parsed again from the same tokens); all but the
last are pushed into the enclosing item list directly. The flattener copies the whole
declaration once, from the first item, renaming every name in it. EXTEND: a branch list as the
only item of a generate arm without begin/end; the mixed splitter's copy of a list
(src/mixed/split.cpp); a list whose names carry ranges in a child module (the flattener
renames the names after the first only when they follow a comma directly).

## Branch arrays and vector branches (LRM 3.12, A.2.1.3, A.2.3)

* Parser: `branch (p, n) b[l:r];` is a `BranchArray` node (main = name, lhs = the
  BranchDecl, rhs = Range); the elaborator, flattener and splitter treat it as the
  BranchDecl (the flattener copies the range text, renaming parameters in it).
* Sema (`branchDecl`): a terminal that is a whole vector net or a part of one (`a[2:1]`,
  `a[0 +: 2]`, `a[3 -: 2]`, read in the vector's declared direction, IEEE 1364 5.2.1) makes
  a vector branch: one element per terminal element, a scalar other end shared, two
  vectors of one size (VA0628); indexed from 0, or by the range when one is given (its
  size must match). A range over scalar terminals is that many branches over one pair.
  The name is an `Entity::Branch` with `kBranchArrayBit`; `V(b[i])` (a constant index in
  the range, VA0628) makes the element, an HBranch named `b[i]`, on first use
  (`branchElement`), so 65537 elements cost nothing until named. `V(b)` of a whole array
  is VA0304. Elements over a shared pair are keyed branches like any named branches.

## Driver access functions, `driver_update`, receiver segregation (LRM 9.22, 9.23)

* `$driver_count`, `$driver_state`, `$driver_strength`, `$driver_delay`, `$driver_next_state`,
  `$driver_next_strength`, `$driver_type`, `$receiver_count` are digital system functions
  (include/vams/defs/digital_systf.def) of Verilog-AMS only (`elab::Options::analogMath`),
  callable only in a connect module (`Elaborator::inConnectModule`: the module's keyword),
  on a signal: a net of the connect module named plainly (VA0806). In an analog block they
  stay unknown (VA0316). `driver_update` is a keyword (Annex B); `@(driver_update s)` is a
  digital event control of a connect module (VA0809 elsewhere; VA0611 in an analog event).
* The kernel (src/dig/driver_access.cpp; binder part src/run/digital_driver_access.cpp):
  the signal is the net outside the connect module's port; its drivers are the net's
  drivers whose origin (an output port connection: the child module; else the assignment's
  or gate's scope) is not inside a connect module, in elaboration order, fixed for the run.
  A port connection from a variable stands for the process that assigns the variable:
  state = the variable's bit, pending = an NBA scheduled onto it (`EventQueue::
  forEachPending`), type 16 (DRIVER_BEHAVIORAL); a continuous assignment's pending value
  is its live `DriveAssign` event (8, +1 delayed), a gate's its `DriveGate` (2, UDP 4);
  wor/wand nets add 512/1024. `$driver_strength`: |low end| << 3 | |high end| of the
  driver's strength range; `$driver_delay` in the caller's time unit, -1 with nothing
  pending. Receivers: input-port connections of ordinary instances reading the net, and
  inout ports collapsed into it.
* `driver_update`: each item is a wait on a hidden 32-bit counter variable (the binder
  makes it); the kernel advances it on every write to a driving variable (`writeBits`,
  also without a change) and every evaluation of a driving continuous assignment
  (`evalAssign`). The compiled code writes such variables through the kernel
  (src/backend/digital_codegen.cpp `directTarget`).
* 9.22.6: a connect module that drives its own input port (`assign d = out;`) segregates
  the receivers at binding (`segregateReceivers`): the port's connection from the signal no
  longer drives it, and every ordinary receiver of the signal reads the port. Without such
  a driver the receivers read the net.
* Image: `connectScope`, `driverUpdates`, `segregated` (src/dig/image.cpp).
* EXTEND: a connect module's inout port collapsed into the net (no segregation), gates as
  driver_update sources, signals that are vectors (bit 0 is reported).

## Event arrays in mixed designs (LRM 5.10.4)

`-> ev[i];` of a one-dimensional named event array in an analog block counts in an integer
array `ev$mxe` declared with the event's dimension (`ev$mxe[i] = ev$mxe[i] + 1`); the link
plan makes one event link per cell (`MixedLinks::Link::elem`, counted from the left bound
as the digital kernel stores elements) and `DigitalHalf::trigger(sig, at, elem)` triggers
that element. An analog `@(ev[k])` waits in the digital half (`always @(ev[k])`): the split
marks the index's variables as read by the digital half, so they are A2D values. EXTEND:
multi-dimensional event arrays (one counter for the whole array).

## Four-state literals in `===`; zero replications; cross direction; absdelay maxdelay

* Verilog-AMS (`fourStateCaseEquality`): `===` / `!==` with a sized or based literal that
  has x or z digits folds: both literals are compared plane by plane (`literalPlanes`: an
  x/z digit is as many bits as the base's digit, one decimal x/z digit is every bit, a
  leftmost x/z digit pads the literal's width; up to 64 bits); against any other operand
  (two-state in an analog block) it is never equal (the operand is still checked). In a
  split design the discrete reads keep their plane cells (docs/notes/mixed.md).
* `{0{f(x)}}`: the operands of a zero replication are evaluated once for their effects and
  give no bits (`CatItem::noBits`, ANDed with 0 into the value; IEEE 1364 5.1.14).
* `cross` (LRM 5.10.3.1): the direction is an integer (VA0622 otherwise); values other than
  -1, 0, +1 generate no event (vams_op_cross). `last_crossing` keeps -1, 0, +1 (4.5.10).
* `absdelay(x, td, maxdelay)`: maxdelay may be dynamic (LRM 4.5.14): its value at the first
  evaluation of the analysis is kept (state `a`, vams_op_absdelay).
* Not mirrored (contradict the LRM or each other): `display_argument_runs.va` ($sformat
  takes only its second argument as a format, LRM 9.5.3); `integer_conversion_saturates.va`
  rows 2-3 and `exhaustive/bit_conversions.va` "round trip of a negative" need integer
  variables wider than 32 bits, which `integer_overflow_wrap.va` (LRM 3.2) excludes.

## Generate constructs in a split design; `$abstime`, `$ln1p`, `$expm1` in digital code

* The splitter reads the items inside generate constructs (`genLeaves`: generate regions,
  if/case/for arms, blocks, with their tokens): their declarations, digital behaviour and
  analog blocks count as the module's (analysis, VA14xx rules); the analog program drops
  their digital behaviour, events, tasks, digital functions and instances of digital-only
  modules and rewrites their analog blocks; the digital program drops their analog blocks.
* Connect module insertion (src/mixed/connect.cpp): a port of an instance in a generate
  block, on a net its module declares, gets its connect module in the module.
* `$abstime` (seconds), `$ln1p`, `$expm1` are digital system functions of Verilog-AMS
  (Table 9-7, 9.10, 9.14; `elab::Options::analogMath`); unknown in Verilog.

## Parameter defaults through parameters; block initializers; abs/min/max in the elaborator

* A parameter default that divides by zero only through another parameter (`11 %
  zero_divisor`) is no compile-time error: a card or an override may replace either, and
  the set-up computes the default where it is used (LRM 4.2.4, 6.3.4). A literal division
  by zero stays VA0402.
* A declaration of a named analog block with an initializer known only during simulation
  (`real w = white_noise(p, "n");`) is an assignment where the declaration stands (LRM 5.3,
  4.6.4.6: the variable carries the generator); a constant initializer is the initial
  value as before.
* The elaborator (constant expressions of a hierarchy, Verilog-AMS) knows `abs`, `min`,
  `max` (as conditional expressions), `ln1p`, `expm1` besides the math functions of M21.
* An analog array may hold up to 2^24 elements (was 2^20).

## min:typ:max, specparams, digital variable ports and reg initializers in mixed designs

* `a : b : c` is the typical value `b` in a constant expression (IEEE 1364 5.3); in an
  analog expression it is VA0318 (LRM A.8.4).
* Verilog-AMS: a `specparam` is a constant of the module, read like a localparam (IEEE 1364
  4.10.3); Verilog-A keeps refusing it.
* The splitter's analog program declares `output integer o;` / `output reg [3:0] r;` of
  variables the digital half assigns as plain port nets (`output o;`); a `reg r = v;`
  declaration counts as a digital assignment (IEEE 1364 6.2.1), so the analog half reads
  `r` through its cell.
* The splitter's item ranges start at a task's or function's keyword (`itemFirst`); what
  the body of a digital task or function assigns counts as a digital assignment.
* Verilog-AMS: a digital function in a module that is not split is skipped by sema (an
  analog block cannot call it: VA1400); `domain discrete` with a potential or flow nature
  is VA0317 (LRM 3.6.2.2).
* `$root.top.x` (Verilog-AMS 6.7): the parser reads `$root` as the first component of a
  hierarchical name (Verilog-A/AMS only), `resolvePath` resolves the next component among
  the top-level modules only, the flattener reports a `$root` path that names nothing
  (VA0810); sema reads `$root.m.x` in top-level module `m` itself as its net `x`.

## Conditions on parameter-valued variables (LRM 4.5.15); ddx of a non-unknown flow

* An `if` whose condition is not constant but reads only constants and variables every
  assignment of which (so far) is a constant (`td = ptf * tf;`) is provisional: analog
  operators under it are allowed, and at the end of the module, when a variable of the
  condition turns out to be assigned anything else anywhere (any HIR `Assign` or
  `AssignIndex`), each of those operators is VA0310 after all. (Event functions and
  indirect contributions under such a condition are not rechecked.)
* `ddx(e, I(a, b))` where that flow is no unknown of the system (only flow contributions)
  is 0 (LRM 4.5.6).

## SPICE `vpwl`, `ipwl` (Annex E, Table E.1)

stdlib/spice_primitives.vams declares `vpwl` and `ipwl`: (time, value) pairs in `wave`,
linear between them, `wave[1]` before `wave[0]`, `wave[n-1]` after `wave[n-2]`, `dc` in a
static analysis that is not a transient's. `nwave` (not in Table E.1) sizes `wave` (an array
parameter has a range, LRM 3.4.4).

## Preprocessor: macro arguments, escaped macro names, split numbers, tool macro (LRM 10, 2.6.1)

* A macro call written in an actual argument is expanded as it would be where it was
  written (IEEE 1364 19.3.1 follows the C preprocessor: actuals are expanded before they
  are substituted), so the called macro's recursion guard does not apply to it:
  `` `MAX(`MAX(a, b), c) `` expands; `` `define R `R `` is still VA0107.
* Commas inside `{}` and `[]` of an actual do not separate actuals (`` `F({a, b}, c) ``).
* `` `\name `` is a macro use by an escaped identifier (text_macro_identifier ::=
  identifier); the lexer ends the name at white space; `` `define \n `` defines `n`.
* A based number whose base and digits come from different macros (`` 8 `BASE `DIGITS ``,
  LRM 2.6.1) is joined into one token when the digits are emitted after a digitless base.
* `include in a macro's text includes the file where the macro is used (the file's
  `` `__LINE__ `` numbers its own lines, LRM 10.7).
* `` `resetall `` takes no operand: the rest of its line is source text.
* Limits: includes nest up to 1024 levels, a chain of distinct macros up to 4096.
* `__VAMSC__` (value 1) is vamsc's tool-specific predefined macro (LRM 10.5, last
  paragraph), defined in Verilog-A and Verilog-AMS like `__VAMS_ENABLE__`.
  `ch10_directives/the_tool_specific_predefined_macro.va` tests VerA's spelling
  (`__VERA__`) and stays failing: vamsc does not claim to be VerA.

## Published tolerances and descriptions (`//! abstol`, `//! meta`); segment attributes

* `Device::abstolOf(name)` (include/vams/sim/device.h): the tolerance a device publishes
  for an unknown (its printed name: `p`, `I(p)`) or, in `AmirDevice`, `ddt$k`: the k-th
  `ddt()` (source order) whose value is not a term of a contribution (LRM 4.5.3: the
  tolerance "applies to the output of the ddt operator"): the explicit abstol, or the
  named nature's; NaN (printed `got=none`) without one.
* LRM 7.2.4: a node joined by segments of several continuous disciplines takes the
  smallest potential abstol of them; a flow unknown the smallest flow abstol at its nets.
  The flattener lists each flat net's segment disciplines (`Compilation::netSegments`,
  `hier::NetSegments`, from `segDisc_` in bindPorts); `AmirDevice` takes the minimum.
* A child's `p.potential.attr` / `p.flow.attr` reads its own segment's discipline, not the
  flat net's: the flattener replaces `p` by `\x01<discipline>` (`hier::
  kSegmentDisciplinePrefix`, a name no source can spell) when they differ; sema's
  `natureAttribute` reads that discipline.
* `Device::declMeta`: rows `parameter|variable|net NAME [desc="..."] [units="..."]`
  (parameters with desc/units, output variables, nets with a desc: `HNet::desc`, the last
  attribute on its port or net declaration; LRM 2.9.2, 3.2.1, 3.4.3, 3.6.3.1), in that order.
* The runners (`publishedChecks`, src/sim/testbench.cpp) print `abstol[NAME] got= want=
  ok=` (relative 1e-9) and `meta count ...`, `meta[i] got=<row> want=<row> ok=`, after the
  run; the mixed runner too. `//! meta none` claims no rows.
* `//! display record` is accepted without effect (the device shows the accepted point's
  display output and `$debug` per iteration already, LRM 9.4.6); `//! discipline-resolution
  basic|detail` is accepted by the analog runner (no discrete half: both resolve alike,
  7.4.5); connect-module insertion reads it as before.

## Array slices and part-selects as array values (LRM 5.7, 4.7.2, 4.5.11)

* `m[i]` of an array variable with more dimensions than indices is an array value (`sliceCells`:
  the row-major cells of the remaining dimensions; a leading index outside its dimension
  gives cell -1): as a right-hand side, a function actual (input, output, inout: copied in
  and out element by element) or a filter's coefficient vector; `m[i] = value;` assigns the
  slice (the value is read into temporaries first). The index may be a run-time value.
* `a[l:r]` of a one-dimensional array parameter or variable with constant bounds (in the
  array's direction) is an array value (`laplace_nd(x, k[0:0], k[1:2])`).

## Port branches of vector bits; the run's module; `$simparam` time scale

* `I(<pb[i]>)` (LRM 5.4.3 on a bit of a vector port; i a constant or genvar): the parser
  keeps the index as the PortBranch's lhs; sema `netElementAt`.
* `vamsc --run` runs the last root of the hierarchy that has an analog block (a portless
  module written after the device no longer takes its place), else the last root.
* `$simparam("timeUnit")` / `("timePrecision")` are the `timescale in force at the module
  (seconds; 1 without one): `RunOptions::timeUnit/timePrecision`. `//! param NAME__ = v`
  (VerA's testbench form) sets simulator option NAME (`applySimParamOverrides`), not a
  module parameter.

## The compiled side of `//! abstol` / `//! meta` (vams_model ABI 13)

`vams_model` gains `num_ddt_abstol`, `num_meta`, `ddt_abstol` and `meta` (4 strings per
row: kind, name, desc, units; null where absent), filled from `AmirDevice::ddtAbstols()` /
`declMeta` (`ModelInput::ddtAbstol/meta`, src/driver/compilation.cpp; emitted in
llvm_codegen.cpp); the testbench adapters (runtime/vams_tb.cpp `CompiledDevice`,
vams_tb_lib.cpp `ContractDevice`) answer `abstolOf`/`declMeta` from them
(`tb::modelDdtAbstol`, `tb::modelDeclMeta`). The segment minimum of LRM 7.2.4 reaches the
compiled model through `ModelInput::abstol` as before. OSDI 0.4 has no place for either:
`osdi:tests/run/published.va` is in tests/exe_vs_run.known.

## `$fatal` exit status and iterations; `$simparam("iteration")`; `$sscanf` %m and NUL

* `$fatal(2, ...)` ends the run with exit status 2, any other finish number with 1 (LRM
  9.7.3: "implementation-specific"; `vams_ctx::fatalCode`, `DeviceResult::fatalCode`,
  `VAMS_STATUS_FATAL2` for compiled devices). A `$fatal` executed at a Newton iterate that
  is no solution (not converged, or vetoed by `$discontinuity(-1)`) ends the run there,
  printing its line (`DeviceResult::fatalText`) and not that iterate's other output.
* `$simparam("iteration")` counts the solver's iterations over the run (1, 2, ...; one per
  evaluation of a point that is not solved by Newton), not per point.
* `$sscanf`/`$fscanf` `%m` assigns the hierarchical name and reads no input; for `$sscanf` a
  NUL is white space (LRM 9.5.4.2).

## Hierarchy: generate loops over a bare conditional; paramset selection; paramset outputs

* A generate `for` whose body is an `if`/`case` without begin/end: each iteration is its own
  scope (`genblk4[0].genblk1`), the flattener walks the conditional in it.
* Paramset selection (LRM 6.4.2:7-10): after the fewest un-overridden parameters, the most
  local parameters with value ranges, then the fewest open ports. `.a()` names the parameter
  without overriding it; through an alias of the candidate it fits.
* Inside the module behind a paramset, a name is the module's own declaration even where a
  paramset variable of that name hides it from outside (6.4.3).
* Paramset statements may read the module's output variables as `.name` (6.4.1; parser
  `inParamset_`, flattener `psModule_`); they run after the module's behaviour.

## Defparams reached after their targets; defparams through aliases; paramset tops

* IEEE 1364 12.8.1 b): a defparam whose target was elaborated before the defparam was
  reached (an instance written before the one holding the defparam, the defparam's own
  ancestors) no longer "names no parameter": with `Elaborator::collectLateDefparams` the
  elaboration records its value (`lateDefparams`, evaluated where it is written), and
  `hier::flatten` elaborates again with them as `presetDefparams` (the target takes the
  value from the start, `Param::presetDefparam`; the flat module states it as a literal), up
  to 16 rounds. Digital elaboration is unchanged (the flag is off).
* `defparam dpc_mid.k = 3` names an enclosing instance by its module's name (12.5).
* A defparam through a parameter alias (`defparam u.alias = v`, LRM 3.4.7) sets its target,
  in a module (elaborate.cpp) and in a paramset, before selection (paramset.cpp); a parameter
  overridden by its name and by its alias, by an instance's `#()` and a defparam, is VA0812.
* `addTestbenchOverrides`: the module a paramset leads to is not a top (`//! param` reaches
  the real top, so selection sees the testbench's value).

## More hierarchy rules (M53)

* `$simprobe(inst, name, fallback)` with a name known only during simulation (a string
  variable or parameter): a choice, compared by name at run time, among the siblings'
  numeric parameters and variables; the fallback when none matches (LRM 9.16).
* An analog function is called hierarchically (`u.half(x)`, LRM 6.7.1:1003): the child's
  function under its flat name. A task stays refused.
* A paramset statement may read a localparam of another module (`h01_lib.tox`, 6.4.1; the
  flat module gets the elaborated value); a non-local parameter there is VA1303. A top-level
  module of parameters only is elaborated first, so such values exist when read.
* LRM 5.6.8.1: a hierarchical potential contribution that closes a loop of potential sources
  is refused only when the loop holds a source of another instance (a loop whose sources one
  module writes is its own, the clause's own example).
* `branch.potential.attr` / `branch.flow.attr` of a named branch: its discipline's natures.
* `output integer o;` / `output time` / `output reg` in a Verilog-A port declaration (A.2.1.2):
  a variable port of the digital world (`NetKind::Reg`); analog code does not use it.
* A net declared without a discipline (a top port `inout a;`) may be used in analog behaviour
  when one of its lower connections has a discipline (Annex F.2 step 4; an out-of-context
  declaration counts); a child's own untyped port stays refused (6.5.2.1). An out-of-context
  declaration that gives a net declared with a discipline an incompatible one is VA1303
  (3.6.2:4, 3.11.1).

## Defaults, segments and connect modules (M54)

* `default_discipline` per net type (Verilog-AMS 10.2): `defaultDisciplineAt(ts, tok,
  netType)` (include/vams/lex/token_stream.h) gives the default qualified by the net's
  declaration keyword (`wire`, `tri`, ...), else the unqualified one; sema (also `tri` and
  the other net types when a default covers them) and the mixed split (`netDomain`; a `wire`
  that a continuous default makes analog is no digital content) use it.
* A child's access function on a port segment of a compatible discipline other than the flat
  net's (`V(port)` of an electrical port on a net of another discipline): renamed to the flat
  net's discipline's access function (flattener `accessCall`).
* Annex E.3.2.2: an attribute on a positional connection (`(* port_discipline = "..." *)
  net`, kept beside the tree in `Ast::sideAttributes`) sets that port's discipline; an
  instance's own copy of a primitive's port whose flow it reads takes the outside net's
  discipline (`netClassDisc`), and an undeclared net only primitives reach is electrical.
* The run's module (`testbenchModule`, src/run/run.cpp; the executable's testbench uses the
  same): among the roots with analog behaviour, the last one that has every net the testbench
  biases, sweeps or waves; a connect module is never one (also in the mixed runner). An
  access function with a hierarchical name in a connect module no rule inserts is 0 (the
  module is no part of the elaborated design, LRM 7.6).

## M55: whole vectors aliased to a node; `$limit` seeds; named-block shadowing in a split

* `$analog_node_alias(bus, "top.a")` with a local vector and a scalar node: every bit of the
  vector joins the node (`elems_` of the local net); a vector target stays 0.
* `$limit(access, "pnjlim", vt, vcrit, sign, seed)` / `"fetlim", vto, sign, seed`: a seed that
  reads the solution (a probe, an analog operator, or a variable assigned from one so far,
  `Analyzer::readsSolution`/`solutionVars_`) is VA0622.
* The mixed split's analog legality walk (`checkAnalog`) sees a named block's own
  declarations: `integer value;` in the block hides the module's `reg value`.
* $fdebug: its text also goes into the accepted files (it survives a rejected iterate).
  Open: an `analog initial` `$fopen(..., "w")` runs again at every iterate until the first
  accepted point, so what earlier iterates wrote is truncated
  (`fdebug_writes_in_rejected_iterations.va` still fails).

## Arrays of paramset instances (M56)

`ps #(...) u[1:0](...)` (IEEE 1364 7.1.5 with LRM 6.4): each element `u[i]` selects its own
paramset under its own defparams (`defparam u[0].w = ...`), as an element of an array of
module instances (arrayIndex/arrayCount/arrayPos, `HierElab::externalInstance`). Open: a
connect module for one element of such an array (connect.cpp rewrites whole instances):
`paramset_outer_defparam_connect_array.va`.

## `$clog2` of a sized expression (IEEE 1364 5.4, M57)

The argument of `$clog2` is self-determined: when it is an operation with an operand that is
not a 32-bit signed integer (a sized literal, a ranged parameter, a Long), sema evaluates it
from the AST with IEEE 1364's bit lengths (`selfShape`, `sized`): operands extended to the
context width (sign-extended only in a signed context), context-determined operations at
that width, self-determined ones (shift count, exponent, comparison and logical operands,
a condition) at their own, comparisons of 64-bit unsigned operands with the sign bits
flipped; the result is the unsigned value of the expression's width. Elsewhere integer
expressions keep their 32-bit evaluation (open: `clog2_inferred_parameter_width.va`, a
parameter whose width comes from a 64-bit instance override).

## `idt(x)` without an initial condition (LRM 4.5.4, M58)

In an analog block, `idt(x)` with no initial condition is the potential of an internal net
`idt$k` (electrical, or the first continuous discipline) with the contribution
`I(idt$k) <+ ddt(V(idt$k)) - x;` placed before the statement holding the call
(`Analyzer::pendingStmts_`, `stmt` wraps them in a block): in DC the net's equation forces
x = 0 and the value is what the surrounding feedback loop gives it ("generally the DC
value", Table 4-18); in time dV/dt = x; in a small-signal analysis 1/(j w). Plain HIR, so the
interpreter, the compiled kernels and OSDI agree (no new operation). An `idt(x)` that no loop
constrains leaves that unknown undetermined in DC (as the LRM says it must be in a loop); a
run without `//! solve` holds it at 0, as the old 0 answer did. tests/run/ac_sweep.out.golden
gained the unknown.

## M59: not-implemented refusals become rule diagnostics

Seven VA fixtures that were refused with VA0902 now get the rule's own error: zero-size
sized literal (VA0004), reduction operator in analog (VA0318), analog `generate` statement
and `branch` declaration in a block (VA0205), non-input digital/analog function formal
(VA0318), literal in a port expression (VA0318), and a hierarchical name whose next
component a found scope does not declare, e.g. a deselected generate block (VA0810).

## M60: `$root` declarations, `reg logic`, string alias paths, digital reads of the analog half

- `electrical $root.top.u.q;` (A.9.3) and `defparam $root.top.u.g = ...`: resolved from the
  top-level instance; a net given its discipline by an out-of-context declaration is no
  discipline-less net for LRM 3.6.2.4's check.
- `reg logic [3:0] r;`, `wire electrical w;` (A.2.1.3): the discipline is a Modifier of the
  WireDecl (as in a port declaration); the split drops it from the digital program and
  declares `logic r;` in the analog one; an unknown name is VA0302. `\logic` is `logic`.
- `$analog_node_alias(n, s)` with a constant string expression `s` (a string parameter a
  connect rule sets), not only a literal.
- Mixed runner: a digital slot between the last final solution and the tentative one reads
  probes interpolated to its time, and continuous variables of the tentative solution at
  its own time (LRM 7.3.3, 7.3.6.3); events of a solution again at the same time are
  delivered for every analog event, not only absdelta (a timer whose controls the digital
  half changed). A timer requests its grid times as breakpoints also while disabled, so a
  later enable never fires an event the step passed.
- Open: explicit D2A region 1b (explicit_d2a_*): the event statement would have to read
  the digital values after region 1 while a region 3b solve at the same time re-runs it.

## M61: the last "not implemented" refusals of the AMS and spice suites

- `output real r` of a module: VA1400 (output_variable_type is integer or time, A.2.2.1).
- `reg r;` (any net, reg or event declaration) in an analog function: VA0614 (A.2.6, A.2.8).
- A user task declaration in an analog-only module is accepted (A.2.7); its enable in an
  analog block is VA0318 (A.6.4 has system task enables only).
- A configuration keyword (`cell`, `config`, `library`, ...) at a module item: VA0204, not
  "reserved but not implemented".
- A reg no process assigns is still a variable of the digital half: the analog block reads
  it through its cell (x reads 0). The 31-bit rule of an analog read (LRM 7.3.2) evaluates
  range bounds of literals, + - * and parameters nothing overrides.
- A runtime index into a one-dimensional reg array read by an analog block: the cell array
  `name$mxd[dims]`, one link per element (DigitalHalf::readElement).

## M62: intra-assignment `@*`, wreal declaration values, `$simparam` defaults, card-sized arrays

- `x = @* a + b;`, `y = repeat (2) @(*) b;` (IEEE 1364 9.7.5): the implicit list is what the
  assignment reads (src/run/digital_stmt.cpp, a minimal edit of a digital file).
- `wreal w = 2.5;` in the digital program: the declaration value goes through `$realtobits`.
- `$simparam("minr", 1e-3)` in a constant expression (a parameter default, HICUM/L2): a name
  the runner does not publish yields its default; a published one (gmin, tnom, ...) stays
  VA0401, a simulator option. A testbench that publishes such a name (`NAME__`) does not
  reach a parameter default.
- A module alone (no flattening) run with `//! param` values for parameters that an array
  dimension names: those values become the defaults at elaboration (as flatten() does for
  hierarchies); the rest are bound with the card, whose range check stays at run time.

## M63: geometry system parameters as defparam/paramset targets; one `$simparam` list

- `defparam u.$angle = 90;` (LRM 6.3.6): the parser takes a system identifier after the last
  dot of a defparam target (Analog languages only). The elaborator records per module or
  paramset scope what each instance level gives the six system parameters
  (`Elaborator::sysAssigns`, `systemAssigns`): the instance's `#(.$x(v))` or a paramset's
  `.$x = v;`, directly or through an alias the target declares (`aliasparam px =
  $xposition;`), and the defparams of that path, which win (6.3). Two spellings of one
  system parameter across `#()` and defparam (or two defparams) are VA0812 (3.4.7); an
  unknown system name in a `#()` is VA0812.
- Paramset levels: level 0 takes the instance's `#()` and defparams, level k the
  statements of level k-1, the module the last level's statements; each level's own reads
  (`.seen = $angle;`) see the composition down to it (the elaborator's constant value for
  range checks, `bind.cpp`; the flattener's expression in the flat module).
- Flattener (`computeSystemParams`, `emitGeo`): Table 9-29 per scope as a constant plus
  terms; a value that reads a parameter stays an expression, so a card or a psweep point
  recomputes it (`(c + t1 + ...)`, the angle `s - 360*floor(s/360)`, flips and `$mfactor`
  products; a dynamic `$mfactor` also scales flows and noise as an expression).
- The top-level module's geometry: an alias of `$xposition` (`$yposition`, `$angle`,
  `$hflip`, `$vflip`) declares a real parameter named `$xposition` (Table 9-29's range), which
  the module's reads of the system function read (sema `geometryParam`), so a card sets it
  in every output; its children's values add to it. `$mfactor` keeps vams_env.mfactor.
- `$simparam`: `kPublishedSimParams` (include/vams/sim/device.h) is the one list of the
  names the runners publish (`publishedSimParams`, sim/testbench.cpp builds both runners'
  tables) and that sema consults for a constant `$simparam("name", default)`.
- sema `callExpr` takes an identifier's name from its symbol (a name the flattener wrote has
  the text of another token at its location); an escaped identifier keeps its spelling.

## M64: damped Newton, files across iterates and halves, conditional aliases, parameter widths; loose ends

- Runners (`solvePoint`, sim/runner.cpp and sim/mixed_runner.cpp): a Newton step whose residual
  is non-finite or more than 1e6 times the last good iterate's (max norm over the solved rows)
  is halved back towards that iterate (up to 60 times; a finite one is then taken). An
  exponential junction driven from 0 V (`strobe_writes_once_per_accepted_solution.va`) now
  converges in a few iterations; `limexp` stays exp at every point (LRM 4.5.13:
  `limexp_is_exp_at_a_converged_point.va` asserts e^100).
- `$fopen(f, "w")`: the first "w" of the run empties the file at once and for good (also in
  the accepted state), so an `analog initial` / `@(initial_step)` open that runs again at
  every iterate until the first accepted point appends instead of emptying what `$fdebug`
  wrote at the rejected ones; a second "w" in one evaluation empties it again. `$fdebug`
  appends to the file each descriptor names in the accepted state even when that state does
  not have the descriptor open yet (LRM 9.5.9).
- Mixed designs: one descriptor table (LRM 9.5.1). `vams_ctx::foreignFile/foreignClose`
  (include/vams/sim/context.h): a descriptor the analog half does not have is looked up in
  the digital half's `FileTable` (`FileTable::file`), taken over (writes at the end), and
  an analog `$fclose` of it closes it there when the point is accepted. Not done: the
  digital half using a descriptor the analog half opened. The compiled program has no
  digital half (known_via_exe.txt).
- `$analog_node_alias` under an `if` whose condition reads a parameter (LRM 9.20:10): both
  arms are resolved, and each call that resolves ties its local net to the target with
  `analog if (cond...) V(local, target) <+ 0.0;` (flattener `condTies_`), so a card or a
  psweep point that changes the parameter changes the node; an unconditional call for the
  same net wins. A literal condition still picks its arm and joins the nodes.
- `Ast::firstToken` of a sized literal is its size token: the flattener copied `64'h...` as
  `'h...` (an unsized value) into the flat module. A parameter without a type or range takes
  its value's width when the value is a sized integer narrower than 32 bits (IEEE 1364 12.2:
  `parameter p = 4'shf;` is 4'hf to `$clog2`). For a module run without flattening, a card
  value does not widen such a parameter (flattened designs take the card as the default).
- The autodiff pass gives the MathN built-ins (sinh, cosh, asin, acos, asinh, acosh, atanh,
  atan2, hypot, ln1p, expm1, $itor) their slopes in Math-class ops (`--eval` printed
  d/dV = 2 for sinh(V) + 2V); `runIfConvert` leaves a body with an interpreter-only op
  (amirKernelGap) alone (`--passes=simplify,if-convert` crashed on load/store).
- `--help` lists `--vpi-testbench` and `--keep-trivia`, says what `--emit=exe` and `--run` do
  with a testbench, and that RTLIL goes to standard output unless `-o`; `--version` drops
  "(skeleton)"; `VAMS_CONTRACT_VERSION` is `vamsc-contract-0.13.0` with ABI 13 (README.md
  still names 0.12.0: the main session owns it). An executable's testbench embeds the
  diagnostics only, not the `--time`/`--stats` report (unit test: the same bytes).
