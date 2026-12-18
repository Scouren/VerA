# lang-analog: the analog language, the reference interpreter and the runner

Branch `lang-analog` owns the analog language (Verilog-A, LRM 2023 Annex C, and the
single-module analog parts of Verilog-AMS): semantic rules (`src/sema`, diagnostics
VA0600-VA0799), lowering to AMIR (`src/lower/lower_amir.cpp`), the reference interpreter
`AmirMachine` (`include/vams/ir/amir_machine.h`, `src/ir/amir_eval.cpp`), and the run-time
library `vamssim` (`src/sim/`, `include/vams/sim/`, `runtime/vams_sim.h`).

## `vamsc --run`

    build/vamsc --run model.va [--param NAME=VALUE ...]

reads the `//!` testbench of the file (grammar: `research/interfaces.md` section 5,
reader: `src/sim/testbench.cpp`), builds the device of the top module (the interpreter
behind `include/vams/sim/device.h`, adapter `src/run/amir_device.cpp`) and runs it with
the reference runner (`src/sim/runner.cpp`). Exit status 0 ok, 1 failed run, 2 usage,
77 the testbench uses a directive or construct the runner cannot express.

## Layers

    compiler (libvams)                         vamssim (standard library only)
    ------------------                         -------------------------------
    sema -> HIR -> lower -> AMIR               sim/testbench.h   //! lines -> Testbench (plain data)
    AmirMachine (ir/amir_machine.h)  --calls-> runtime/vams_sim.h vams_op_* / vams_sys_* / vams_ctx_*
    AmirDevice  (run/amir_device.h)  --is a--> sim/device.h       Device
    run/run.cpp: Compilation -> AmirDevice ->  sim/runner.h       runDevice(Device&, Testbench, ...)
                                               sim/format.h       $display formatting

`vamssim` is a static library (`CMakeLists.txt`, target `vamssim`) whose sources may
include only `vams/sim/*.h`, `vams_sim.h`, a few standard-library-only base headers and
the standard library; the configure step fails otherwise. An emitted testbench executable
links the same library: it implements `Device` over the compiled kernels, parses (or
embeds) the same `Testbench`, and calls `runDevice`, so its transcript is the transcript
of `--run` byte for byte.

### The device interface (`include/vams/sim/device.h`)

* `unknowns()`: name, kind (potential of a net / flow of a branch), nets, abstol (from the
  nature), nodeset (start value).
* `params()`: name, type (real, integer, string), default, current value and text, given.
* `bind(settings)`: the card (defaults, then settings; dependent defaults again; ranges).
* `setSimParams(table)`: what `$simparam` / `$simparam$str` answer.
* `eval(point) -> result`: residual per equation, dense Jacobian, text, `$debug` text,
  warnings, `$finish`/`$stop`/`$fatal`, `$error` count, `$discontinuity`, `$bound_step`,
  `retryAt` (an event inside the step: accept a point there first), `breakpoint` (next
  timer event or transition corner), `limited` (`$limit` changed an argument: not
  converged), `failure`.
* `accept()`: the last evaluation is the solution; `reset()`: before an analysis. A point
  that is not accepted leaves no trace (that is how a step is rejected).

### The runner (`src/sim/runner.cpp`)

VerA's semantics (`research/interfaces.md` 5.3): card; operating points (cartesian product
of `sweep`/`psweep`); for each point and grid time: held unknowns, Newton with dense LU,
backward Euler, accept. An event located inside a step (`retryAt`, from a `cross` with its
own tolerances) inserts a point: `--- point N: crossing located at T ---`, the held
unknowns interpolated linearly, then the grid time again (16 levels at most).

## Arrays and assignment patterns (lang-analog2)

* `'{a, b}` and `'{n{a, b}}` (token `AposBrace`, AST `AssignPattern` / `PatternRepeat`,
  Verilog-A and AMS only) are array values. Sema flattens every array value row-major
  (`ArrayVal`) and checks its shape against the destination (VA0628); a pattern anywhere
  a single value is expected is VA0628 too. No HIR operation carries an array: whole-array
  assignment becomes one `AssignIndex` per cell (through temporaries), an array argument
  of an analog function one actual per cell (`UserCall` extra = one entry per cell of each
  formal, in order), an initialiser per-cell constants (`HVar::inits`).
* Parameter arrays (`parameter real p[0:3] = '{...}`, LRM 3.4.4; a type is required):
  `HParam::dims/elems/values`. An element with constant indices is its own expression; a
  run-time index selects among the elements (0 outside). The array keeps one AMIR
  parameter slot (its first element), which the card cannot set yet.
* Multi-dimensional variables: `HVar::dims`, stored row-major from 0; sema computes the
  flat cell (-1 if any index is outside its dimension).
* Value ranges (LRM 3.4.2): any number of `from` / `exclude` intervals, `exclude value`,
  and string sets `from '{"a"}` / `exclude '{""}` (`HParam::ranges`, `fromStrings`,
  `excludeStrings`, `allows()`; VA0629 for a set of numbers or an interval on a string).
  AST: `ParamDecl.rhs` is a single `ParamRange` (one `from` interval, as before) or a
  `ParamSpec` list (dimensions `Range`, `ParamRange` with flag bit 2 = exclude,
  `ParamValueSet`).
* Parser/lexer changes (the digital track's files, minimal): `tokens.def` `'{`;
  `parser_expr.cpp` `parseAssignPattern`; `parser_decl.cpp` `parseParamAssignment`
  (dimensions, several ranges). For the hierarchy flattener: a parameter declaration can
  now have dimensions between its name and `=` (flatten.cpp assumes `name =`).

### For the back end (arrays)

| op | change |
|---|---|
| `load M, index` | an index outside the variable reads the element type's default (0, or the empty string) with tangent 0; no longer a run failure (IEEE 1800 7.4.6, which LRM 5.7 adopts) |
| `store M, index, v` | an index outside the variable is dropped |
| `param_check P, ok` | `ok` is now the full value-range condition (one `from` of several, no `exclude`, string sets compared with `eq` on strings) |

## Laplace and Z filters (lang-analog2)

`laplace_zp/zd/np/nd` and `zi_zp/zd/np/nd` (LRM 4.5.11, 4.5.12) are class `AnalogOp`
builtins. Sema takes arguments 2 and 3 as arrays (`'{...}`, an array parameter or
variable; a scalar or a concatenation is VA0628) and checks them (VA0622/VA0624: only a
zero vector may be null; root vectors hold (re, im) pairs and every complex root its
conjugate; a denominator is not zero, a Z denominator's first coefficient not zero;
T > 0, tau >= 0; an explicit tau of 0 directly in a contribution is VA0625). The HIR call
then carries the vectors flattened: `x, n1, v1..., n2, v2..., rest`.

| op | meaning | state | implemented by |
|---|---|---|---|
| `callop laplace_* / zi_*, args, S` | the filter; args as above (doubles; an omitted control NaN) | `hist`: the transfer function sampled at the first point of the analysis (`acc->valid == 0`; LRM 4.5.14), then the filter's state | `vams_op_laplace_zp` ... `vams_op_zi_nd` (src/sim/filters.cpp). Laplace: common powers of s cancelled, controllable canonical states stepped by the trapezoidal rule (polynomial part of an improper H: trapezoidal differentiators); a static solve gives H(0) u (0 for a pole at s = 0) and seeds the steady state. Z: samples at t0 + kT (eps 1e-9 T) taken at the first evaluation at or after them with the input of that evaluation, output held or ramped linearly over tau from the value it had; a static solve gives H(1) u. partials[0] = dy/dx; the coefficients have partial 0 |

## Nets and branches (lang-analog2)

* `ground [discipline] a, b;` (LRM 3.6.4): `HNet::ground`; every access maps such a net
  to ground (kNone32). The net stays a device unknown with an empty equation.
* Vector nets (LRM 3.6.3): `electrical [3:0] b;` (and `inout [3:0] b; electrical b;`) are
  the scalar nets `b[3]` ... `b[0]` (HNet names with the brackets, which testbench
  directives use as written); the first element keeps the net index of `b`, the others are
  appended. An access names an element with a constant index (`V(b[i])`, also in branch
  declarations); the whole vector is VA0304. Not done: vector branches and part selects
  (`branch (a[1:0], b[1:0]) br`), indices from a genvar loop, digital vector ports
  (VA0902).
* Branches by declaration (LRM 3.12): a pair of nets used by more than one branch (two
  named branches, or a named one and the unnamed one with contributions of its own) gets
  keyed branches, `AmirModule::keyed`; an access on nets is an alias of the one named
  branch over them otherwise (`HModule::accessBranch` says which accesses were written on
  a named branch). Pairs used by one branch keep the net-keyed operations.
* Port branches (LRM 5.4.3): `I(<p>)` and `branch (<p>) b;` are HIR `PortFlow`, a flow
  unknown `FlowBranch::port` named `I(<p>)` (the runner resolves `I(<p>)` and
  `flow(<p>)` to it). Rules: VA0630 (not a port, a second terminal, a contribution).

### For the back end (branches)

| op / table | meaning | implemented by |
|---|---|---|
| `contrib_keyed K, kind, v` | a contribution (kind 1 flow, 0 potential) to `keyed[K]`: into the branch equation of `keyed[K].flow` if its flow is an unknown, else stamped into the node rows of its nets and summed for its probe | interpreter (`contributeKeyed`); refused by `cfgKernelGap` |
| `flow_probe_keyed K` | the flow of keyed flow source K: what was contributed to it (the same fixed point as `flow_probe`) | interpreter; refused by `cfgKernelGap` |
| `FlowBranch::port` | unknown `nets + k` is the flow into the module through port `pos`; it is not stamped into any node row; its row is `x[k] - residual[pos]` (the node row of `pos` after every other contribution and flow), Jacobian `e_k - J[pos,:]` | interpreter (`finishRun`); refused by `cfgKernelGap` |

## Parameters: aliases, attributes, output variables; genvar loops (lang-analog2)

* `aliasparam alias = p;` / `= $mfactor;` (LRM 3.4.7): `HModule::aliases`; the alias is
  declared in scope as Entity::Alias, so reading it is VA0631 (also: target not a
  parameter, a system parameter other than $mfactor/$xposition/.../$vflip). The device
  lists each alias as a `DeviceParam` with `aliasOf` set; the runner's card maps it to its
  parameter and refuses the parameter given twice under two names; `$mfactor` given
  through an alias sets `AmirMachine::mfactor`, which `$mfactor` returns.
  Not done (other owners): an instance override through an alias (`#(.alias(v))`) needs
  the elaborator; the flattener drops the `aliasparam` keyword when it re-emits a module
  (any module that uses `$mfactor` is flattened); paramset bodies refuse `aliasparam`.
* Attributes kept in HIR (LRM 3.2.1, 3.4.1): `HParam::desc/units/instance`
  (`type = "instance"`), `HVar::desc/units/output`. A module-level variable with desc or
  units is an output variable: lowering keeps it in memory and lists it in
  `AmirModule::outputs` (name, desc, units, memory index); after an evaluation its value
  is `AmirMachine::evaluatedMemory()[memory[m].first ...]`. Parser: `units` (a keyword) is
  accepted as an attribute name in analog languages.
* Genvar loops (LRM 3.5, 5.9.3): `for (g = a; cond; g = step)` with a genvar `g` is
  unrolled by sema (at most 65536 iterations (analog3)), the body analysed once per value with `g`
  an integer constant, so analog operators, contributions and `V(b[g])` are allowed in
  it; VA0632 for a genvar assigned or read outside its loop, a loop nested on the same
  genvar, a step that does not assign it, a bound that is not constant. Note for the
  flattener: it turns `genvar g;` into `integer g;` when it re-emits a module (any module
  with a genvar is flattened), which turns these loops back into run-time loops.

## For the back end

AMIR ops that only the interpreter executes today (`amirKernelGap` names the first one a
module has; `defs/amir_ops.def`). For each: what it means, what state it has, when that
state is committed or reverted, and which `vamssim` function implements it. "Accept" is
`Device::accept()`; every evaluation starts from the state of the last accepted point,
so a rejected iteration or step needs no explicit revert.

Operations that can fail at run time (`mod`, `pow`, and `call`/`calln` of `sqrt`, `ln`,
`log`, `ln1p`, `pow`, `asin`, `acos`, `acosh`, `atanh`; not autodiff's `kTangent`
instructions) are kept by `dce` (pinned) even when nothing reads their value: the failure
(`vams_sys_domain_error`) is their effect, the same in `--run` (unoptimised AMIR) and in
compiled code (analog3, `runDce`).

| op | meaning | state | commit / revert | implemented by |
|---|---|---|---|---|
| `flow F` | the flow of branch `AmirModule::flows[F]`, an unknown (index `nets.size() + F`) | none | - | read `x`; its row: `V(pos)-V(neg) - contributed` (potential source) or `I - contributed` (flow source); the flow is stamped into the node rows of `pos`/`neg` (`finishRun`) |
| `flow_probe pos, neg` | `I(pos,neg)` of a flow source: everything contributed to that branch in this evaluation, wherever in the body | per probe: the sum and its tangent from the previous pass | the body is run again until a pass reproduces the sums (at most 8 passes); reset by `reset()` | interpreter only (`AmirMachine::eval`); a compiled body can sum the contributions to the branch first and read them after |
| `calln B, args` | a pure built-in of any arity: class MathN (`sinh` ... `$clog2`, `$rtoi`), SysFunc, Noise | none | - | MathN: `evalBuiltinN` (libm); `$vt`: `vams_sys_vt`; `analysis(...)`: `vams_sys_analysis`; `$simparam`, `$simparam$str`: `vams_sys_simparam(_str)` over the context; `$param_given`: the instance's given flags; `$port_connected`: the port mask; `$mfactor`, `$hflip`, `$vflip` = 1, `$xposition`, `$yposition`, `$angle` = 0; `ac_stim`, `white_noise`, `flicker_noise`: `vams_op_ac_stim` etc. (0 in large-signal analyses) |
| `callop B, args, S` (AnalogOp, Event) | analog operator / event function at call site `S` (`AmirModule::numStates` slots) | one `vams_op_state` per site, two copies: `acc` (last accepted point) and `next` (this evaluation) | at the start of every evaluation `next = acc` and `next.flags = 0`; the operator reads `acc`, writes `next`; on accept `vams_op_state_copy(acc, next)` per site; `reset()` frees both | `vams_op_idt`, `vams_op_idtmod`, `vams_op_absdelay`, `vams_op_transition`, `vams_op_slew`, `vams_op_last_crossing`, `vams_op_limit`, `vams_op_cross`, `vams_op_above`, `vams_op_timer`, `vams_op_absdelta` (table `runtimeOp`, `ir/runtime_calls.h`). Arguments are doubles in source order, an omitted one NaN, a string NaN. Result derivative = sum of `partials[k] * d(args[k])`. After the call: `flags & VAMS_OP_RETRY` -> `DeviceResult::retryAt = min(retry_at)`, `flags & VAMS_OP_BREAKPOINT` -> `breakpoint = min(breakpoint)`. `initial_step`/`final_step`: `vams_op_initial_step`/`vams_op_final_step` with the string arguments. `ddx(e, V(n))`: argument 1 is the index of the unknown; the value is the tangent of `e` along it (the back end: its autodiff) |
| `callop B, args, S` (Impure) | a function with an effect or one that fills variables: `$sformat`, `$swrite`, `$sscanf`, `$fopen`, `$fgets`, `$fscanf`, `$feof`, `$ftell`, `$fseek`, `$rewind`, `$ferror`, `$random`, `$arandom`, `$rdist_*`, `$dist_*` (IEEE 1364 17.9.3's listing, `vams::dist`; a mean or count outside its domain fails the evaluation) | the `vams_ctx` (files, random sequence, last scan) | `vams_ctx_begin` at the start of an evaluation discards what the previous unaccepted evaluation did; `vams_ctx_accept` writes files and commits; `vams_ctx_reset` in `reset()` | `vams_sys_sformat`, ... (table `runtimeFn`); arguments as tagged `vams_arg` cells; a string result is interned in the context. `$scan$item(k)` (internal) hands out item k of the last scan: `vams_sys_scan_real/integer/string` by the type of the variable assigned |
| `load M [, index]` | a memory variable (`AmirModule::memory[M]`): a variable whose value can be read before the evaluation assigns it (LRM 3.2) | the cells, plus their tangents | at the start of every evaluation the cells are the accepted ones (tangents 0); accept copies the evaluation's cells; `reset()` restores `MemoryVar::init` | interpreter only; an index outside the array is a run failure |
| `store M, index, v` | writes a memory variable cell | as `load` | as `load` | interpreter only |
| `arg v, rest, class` | one cell of an argument list: a value, the next cell, and its format class (`argclass`: integer width and signedness, string literal, omitted) | none | - | converted to `vams_arg` (`argOf`) or to a double (operators) |
| `systask T, args` | a system task | the `vams_ctx` | text belongs to the evaluation (`vams_ctx_begin` clears it); `$strobe` text is appended after the rest at `vams_ctx_end`; files as above | `vams_sys_display`, `vams_sys_fdisplay`, `vams_sys_severity`, `vams_sys_control`, `vams_sys_file`, `vams_sys_solver` with `what` (table `runtimeTask`) |
| `ddt v, S` (compiled already) | d/dt of `v` | per slot: the charge at the last accepted point | backward Euler `(v - q_acc)/dt`; 0 when `dt == 0` or the slot has no accepted point; accept copies; `reset()` clears | interpreter `AOp::Ddt`; the kernels take DDT in, give Q out |
| `param P` of type string | a string parameter | none | - | `AmirMachine::paramText[P]`, set by `AmirDevice::bind` |
| `param_in P` (set-up only) | the value the card gives P (meaningful where `$param_given(P)`) | none | - | `AmirMachine::paramIn` / `paramTextIn` |
| `param_set P, v` (set-up only) | P takes v; a later `param P` (set-up or main body) reads it | the parameter vector | written once per card | `AmirMachine::params` / `paramText` |
| `param_check P, ok` (set-up only) | ok == 0: the card is refused, P is outside its declared range | - | - | `AmirMachine::paramRangeFailures`; the device reports `error[VA0403]: value V of parameter `P` is outside its declared range R` |

| `calln $analog_initial$` (analog3) | the guard of `analog initial` (LRM 5.2.1): 1 until the first accepted point after `reset()` or after a new card (`Device::bind`), else 0. Sema wraps each analog initial block as `if ($analog_initial$) body` and puts these blocks, in source order, before every analog block | `AmirMachine::analogInitialPending` (set by `reset()` and `AmirDevice::bind`, cleared by `accept()`) | - | interpreter (`AmirMachine::Impl`, `Builtin::AnalogInitial`) |
| `systask` with `ir::kInitialTask` in `flags` (analog3) | a task inside an analog initial block: reports name initialization; a $finish/$stop/$fatal/$error there ends the run after the point (strobes dropped, $error fatal) (LRM 5.2.1, 9.7.1, 9.7.3) | the context | `vams_ctx_end` applies the rule | call `vams_sys_initial_task(ctx, fn, what, args, n)` in place of `fn(ctx, what, args, n)` |
| `systask` with `ir::kMonitorEmit` (analog3) | the end-of-evaluation check of an armed `$monitor`/`$fmonitor`: prints when a non-time argument changed | the files (accepted points) | as files | the task's function with a site number (1..65535, stable per site) in bits 16..31 of `what`; time arguments flagged `VAMS_ARG_TIME` |
| math call, `mod` (analog3) | in runner evaluations: `vams_sys_domain_error(ctx, fn, x, y)` before the operation (sqrt, ln, log, ln1p, pow, asin, acos, acosh, atanh, mod) | - | - | vamssim; not in OSDI / device-library evaluations |

| `callop $str$repeat, (s, n), S` (Impure, analog3) | `{n{s}}` with a run-time count: s repeated n times, "" for n <= 0 | the `vams_ctx` (the result is interned) | - | `vams_sys_str_repeat` (table `runtimeFn`) |

| `callop absdelta, args, S` (Event, analog3) | a digital process's `absdelta` run by the analog half (sema accepts it only as `absdelta$a2d`, which the splitter writes): see docs/notes/analog3.md | a, b, hist[0..3] | as every operator site | `vams_op_absdelta` (src/sim/analog_ops.cpp) |

| `callop $table_model, args, S` (Impure with state and derivative, analog3) | LRM 9.21 table lookup: args (N, mode, M, inputs, file or arrays, control) as `vams_arg`; result derivative = sum partials[3+k] * d(input k) | hist: the data captured at the site's first executed call | as every operator site (the capture is committed on accept) | `vams_op_table_model` (src/sim/table_model.cpp); a failure goes to the context's `failure` |

| `contrib_indirect pos, neg, v` (analog3) | `V/I(pos,neg) : f == g` (LRM 5.6.7): v = f - g is the equation (row) of the branch's flow unknown, which enters the node rows of pos/neg | none | - | interpreter (`contributeIndirect`, `finishRun` mode 3); refused by `cfgKernelGap` |
| small-signal evaluation (analog3) | `DevicePoint::smallSignal` 1 (2: static part only) at `freq`, analysis `Ac`: the Jacobian becomes n rows of 2(n+1) columns, d res/d x and d res/d stimulus (column n: the ac_stim phasors mag e^(j phase)), real parts then imaginary parts. ddt multiplies by j omega; idt/idtmod by 1/(j omega); absdelay by e^(-j omega td); laplace_* by H(j omega); zi_* by H(e^(j omega T)) (no hold factor); composition is exact (complex tangents). Mode 2: every such operator 0 (`//! acdyn` reads mode 1 minus mode 2) | none (the operating point's accepted state) | not accepted | interpreter: complex tangents (`AmirMachine::Impl::acGain`); gains `vams_op_ac_gain`, phasor `vams_op_ac_phasor` (vamssim). The compiled adapters (runtime/vams_tb.cpp, vams_tb_lib.cpp) do not implement it yet: the runner then exits 77 (tools/conformance/known_via_*.txt) |
| analysis `AcOp` = `VAMS_ANALYSIS_AC_OP` (analog3) | the operating point of an ac analysis with `//! frequencies`: analysis("ac") and analysis("static") are 1, ac_stim is 0, `$simparam$str("analysis_type")` "ac" | - | - | `analysisIs` (src/sim/analog_ops.cpp); OSDI flags `ANALYSIS_AC \| ANALYSIS_STATIC` |
| jump statements, analog `disable` (analog3) | no new op: sema lowers `break`/`continue`/`return`/`@(e) disable b` to hidden integer flags and `if (!flag)` guards (docs/notes/analog3.md) | - | - | plain HIR |

| `Type::Long` values (analog3) | an integer wider than 32 bits: a sized literal of more than 32 bits, an unsized number beyond 32 bits, a 64-bit parameter (`parameter p = 64'h...`, its card value converted by `realToInt64`), `$realtobits`. The value slot holds the 64 bits of the two's complement integer (`std::bit_cast<double>(int64)`, base/int_semantics.h `longOf`/`longSlot`); a wider value is those bits sign-extended. Every arithmetic, comparison, logic and bitwise op of type Long takes Long operands and wraps at 64 bits (`div`/`mod` by 0 give 0, `x / -1` is `0 - x`, `pow` as `powInt64`); a comparison of type Long yields Long 0/1. `cvt` converts the operand's type to the instruction's (Integer -> Long: the low 32 bits sign-extended; Long -> Integer: the low 32 bits; Long -> Real: the signed value; Real -> Long: rounded half away from zero, saturating, NaN 0). `bitcast` Real <-> Long keeps the bits. `shl`/`lshr`/`ashr`: Long only, the count unsigned (64 or more: 0, or the sign for `ashr`). No tangents (an integer on one side). An `arg` of type Long is a `vams_arg` integer with the 64 bits and its width/signedness from the argument class | none | - | interpreter (`evalArith`, `evalConvert` in src/ir/amir.cpp); refused by `amirKernelGap` and `cfgKernelGap` ("a 64-bit integer value") |

### Parameter set-up code

`AmirModule::setup` (0 or 1 element) is a module of its own (same nets and parameters,
its own body and constant table) whose body computes the card, in declaration order:

    for each parameter P:
      g  = calln $param_given(P)            ; argument: the index of P
      in = param_in P
      d  = <the default expression of P>    ; `param Q` reads Q as already set
      v  = select g, in, d
      param_set P, v
      param_check P, (lo <(=) v) && (v <(=) hi)   ; only if P has a range
    ret

It runs once per card (`Device::bind`: `--param`, `//! param`, a psweep point, an
instance's overrides), before any evaluation; the main body's `param P` then reads the
values it set. Inputs: the card values (`param_in`, integers already reduced to 32 bits:
a whole number keeps its low 32 bits, a fraction rounds and saturates) and the given
flags. Outputs: the parameter vector, the string parameters, and the list of refused
parameters. `AmirDevice::bind` (src/run/amir_device.cpp) is the reference.

Strings in the interpreter are indices into `AmirMachine::strs_` (constants first, then
what was built at run time; equal texts share an index, so `==` compares indices). The
run-time library takes and returns `vams_str` (pointer + length); a string it returns
lives in the context until `vams_ctx_reset`.
