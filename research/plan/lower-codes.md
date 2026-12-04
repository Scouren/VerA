# Plan: lower-codes (the `codes` lines of `lower.xfail`)

Planner: plan-lower-codes, 2026-12-03, tree `cand7` @ 60db6428. No build was run.
"Fresh" below means: `vera --lint` (old) and `vera-next --lint` (new) on the fixture, one at a
time, 2026-12-03. Sidecar: `research/plan/lower-codes.tsv` (list, path, task).

Scope: the 276 `codes:` lines of `tests/differential/lower.xfail`, two `tables` lines that came
over with their features (lead, 2026-12-03: C10 takes plan lower-numbers' LN12, C11 its LN11),
and the `comp.xfail` lines tagged `rw-lower (analog lowering):` with no `location`/`message`/`notes`
suffix that the same fixes clear. Out of scope: every other `tables row N`, `values`, `Air.Verify`
line (plan lower-numbers); comp.xfail text and locations (plan diag-text).

## 0. What every card shares

**Trees.** OLD (the oracle, read-only): `src/analog/`, `src/elab/`, `src/ir/`. NEW (edited):
`src/Sema.zig`, `src/Sema/*.zig`, `src/Zcu.zig`, `src/Air/Device.zig`, `lib/std/vams/`.
The new lowering's types (all in `src/Sema.zig`): `Sema` (the pass), `Unit` (one instance:
`.vir`, `.file`, `.prefix` = `"u1."` or `""`, `.binds: AutoHashMap(Vir.Inst.Index, Bind)`),
`Bind = union(enum) { node, vector{first,len,msb,lsb}, param, slot, branch, port, constant, array{slots,dims,ty} }`,
`Block` (one body: `.unit`, `.conditional`, `.runtime`, `.analog_initial`, `.in_event`, `.function`,
`.loop`, `.restricted()`), `Value{ ref: Air.Inst.Ref, ty: Ty }`, `expr.poison`.
A diagnostic is `try s.fail(.Exxxx, b.unit.file, src, "fmt", .{args})` (`Sema.fail`); it appends
to `zcu.failed`. Only the **code** is compared by diff-lower; keep the old message wording where
the card gives it, because diff-comp compares the text later (plan diag-text).
A name's declaration key is `decl.canonical(vir, decl_tok.decl)`; a payload is
`decl.payloadOf(vir, Inst.T, i)`; a constant fold in the instance is `decl.foldRef(s, unit, ref)`
(`?eval.Const`, null = not constant).

**What diff-lower compares** (`tests/differential/lower.zig` `checkFixture`): the set of codes
(E and W) the old `analog.Lower.lower` adds, less `stages.zig` `elab_codes`, against
`zcu.failed` + `vir.diag` less the same; then tables (`lower/tables.zig`: `node`, `param`,
`contrib`, `charge_sites`, `held`, `limit_slots`, `display` rows as text), then `Air.Verify`,
then values. A fixture in `lower.xfail` must still disagree; one not in it must agree.
**The reason text in `lower.xfail` is never regenerated**: 243 of the 276 match the fresh
codes exactly, 24 differ in one code (noted per card), 9 have equal codes today (their live
difference is past the codes; cards C10, C15, C20).

**Red first, every card.** (1) Add the card's `test` to `src/Sema/lower_test.zig` using the
existing helpers `expectCode(comptime module_source, .Exxxx)` (passes when the code is among
those raised) and `expectTables(comptime module_source, "node ...\nparam ...\n")` (asserts no
code and the exact rows); run `test-sema`: it must fail. (2) Make the edit: green. (3) Plant
the card's fault (one line): red again; revert. A test that stays green under the plant is a
hole: fix the test, do not ship.

**Commands** (never a bare `zig build`; gate on the exit code):
```
W=<your worktree>
tools/build-slot.sh $W check > c.log 2>&1; echo $?
tools/build-slot.sh $W test-sema > t.log 2>&1; echo $?
tools/build-slot.sh $W diff-lower -Dlower-dump='<name1>|<name2>' > l.log 2>&1; echo $?   # heavy slot; prints both sides' codes and tables for the named fixtures
tools/build-slot.sh $W diff-comp -Dcomp-filter='<name1>|<name2>' > k.log 2>&1; echo $?
nix develop -c zig fmt --check <touched files>
```
Plan lower-numbers' card **LN0** adds `-Dlower-filter='<a>|<b>'` (run only those fixtures: a small lock, seconds) and
`-Dlower-why=true` (print the present reason of each listed fixture). Once LN0 has landed, every `diff-lower -Dlower-dump='X'`
below is `diff-lower -Dlower-filter='X' -Dlower-why=true -Dlower-dump='X'`, and the whole-corpus run is needed once, at the end.
`diff-lower` prints `XPASS <path>: agrees now; delete its lower.xfail line` for each line a card
clears: delete exactly those lines from `tests/differential/lower.xfail` and rerun to exit 0.
A fixture whose codes now agree but whose tables do not prints `FAIL <path>: tables row N: ...`:
that is the next difference. If the card names the row, fix it; otherwise replace the fixture's
line in `lower.xfail` with the printed reason, keep the fixture listed, and report it (it then
belongs to plan lower-numbers). Never edit `comp.xfail`: list the comp lines cleared in the PR.
New lists that may change: `lower.xfail` (always), `lower.rulings` (only where a card says so).

**House rules that bind here** (zig-performance-fundamentals): every new function has two or
more single-condition `std.debug.assert`s; every loop over Vir has a bound (`expr.depth_max`
= 4096, or the table length); a new table is SoA or a flat `ArrayList` of a small struct with
a `comptime { assert(@sizeOf(T) == N); }`; handles are `u32` enums with a sentinel, never
`?Index`; tables are appended by one owner file; no allocation in a per-instruction loop
(use `s.arena`); `errdefer` after a table append that a later step can fail.

## 1. Coverage

Computed by `scratchpad/lc/map.py` from `lower.xfail`, `comp.xfail` and the fresh runs.
**276 of 276 `codes:` lines are assigned; nothing is left over.** With the two `tables` lines of
C10 and C11 the plan covers 278 lines of `lower.xfail`. Comp column: `rw-lower` plain lines whose
path a card owns (271 of the 486 plain lines; the other 215 are in §5).

| card | root cause (one line) | lower | comp | size | kind |
|---|---|---:|---:|---|---|
| C1 | system-call argument checks not ported (`$limexp`, reserved names, `analysis`, `$param_given`, descriptors, `$fopen` type, `$fatal`, `$stop`, empty slot, `$clog2` type/width, `$limit` user formal, two digital-context rules) | 18 | 18 | M | accepts illegal |
| C2 | control, event and expression rules not ported or under the wrong code (`return`/`break`, event as a value, `@` in a function, undeclared event, `absdelta`, deep left spine, static-condition indirect, string/real operand codes, timer E0528) | 21 | 21 | M | accepts illegal / wrong code |
| C3 | analog-operator, contribution and statement-attribute rules (operator arity code, null-zeros slot, E0572, E0518, E0424, attributes on `<+` dropped by AstGen, `vera_lte`, `vera_scratch` owners) | 15 | 15 | M | accepts illegal |
| C4 | parameter and name rules (E0314 forward/non-local/genvar reads, E0312, E0362, E0363 overrides, E0331/E0303 aliasparam) | 12 | 12 | M | accepts illegal |
| C5 | module-level generate schemes never judged (E0417-E0420, E0428, E0486); defparam under a paramset (E0926); paramset variable in an override (E0237) | 16 | 17 | M | accepts illegal |
| C6 | net and branch declarations: nodeset/ground/implicit-net rules (E0365, E0366, E0344, E0367), vector branches and branch arrays (§3.12), port branch on a non-port (E0372), vector index codes | 17 | 17 | L | mixed |
| C7 | access functions: generic `potential`/`flow`, discipline-relative access names, discrete or natureless nets (E0501), E0337, a `ground` net in an access | 22 | 18 | M | mixed |
| C8 | §9.20 `$analog_node_alias` / `$analog_port_alias` not lowered | 20 | 20 | L | refuses legal |
| C9 | a discrete, `wreal` or variable **port** read in an analog block is bound as a node (E0315) | 10 | 10 | L | refuses legal |
| C10 | §7.3.2 four-state: `===`/`!==` and `case`/`casex`/`casez` over x/z, the `<name>__xz` plane row (absorbs plan lower-numbers' LN12: +1 `tables` line) | 15 | 15 | L | refuses legal |
| C11 | §7.3.4 explicit D2A: a digital term in an analog event control (`@(d)`, `@(posedge clk)`, a digitally triggered event), rows `__d2a<k>` and `<name>__1b` (absorbs plan lower-numbers' LN11: +1 `tables` line) | 11 | 11 | L | refuses legal |
| C12 | §7.8.5.1 a connect module inserted on a gate terminal gets no nodes (the edit is plan lower-numbers' LN4(b)); E0960, E0483 | 12 | 12 | M | refuses legal |
| C13 | §5.4.3 port flow of an instance port (`I(<u.p>)`), of a child's own port, of a port-bus element | 8 | 8 | L | refuses legal |
| C14 | hierarchical names: unnamed branch of an instance, block/generate scope names, E0998, hierarchical function call, nature attribute of an implicit net, E0477, E0439, E0924 | 17 | 17 | L | mixed |
| C15 | block-level parameters: no card row (old gives one), generate-block localparams unbound | 5 | 1 | M | wrong rows |
| C16 | aggregates: assignment patterns, whole-array assignment, slices, sized concatenation, their codes | 22 | 23 | L | refuses legal |
| C17 | array formals and array actuals of analog functions (§4.7.2.3), E0511 | 14 | 12 | L | refuses legal |
| C18 | array declaration and subscript codes; reg bit/part selects and wide regs read from analog (E0222) | 15 | 13 | L | mixed |
| C19 | reactive flow source read back; reactive sum under a factor | 4 | 4 | M | refuses legal |
| C20 | three lines whose codes agree today (re-measure after plan lower-numbers' LN2/LN6/LN8); run-time `$simprobe` names refused | 4 | 2 | S | stale / refuses legal |
| C21 | (comp only) the new driver never fills `Zcu.File.decl_files`, so E0335/E0336/E0342 are never judged | 0 | 5 | S | accepts illegal |
| | **total** | **278** | **271** | | |

Fixtures that need more than one card are counted once, at the last card they need; the
dependency is on the card ("depends on"). The per-fixture mapping is the TSV.

## 2. Task cards

Order rule. No line of this category is a pure wrong number (those are plan lower-numbers').
The nearest class here is "the new side compiles what the LRM refuses" (no crash, wrong
result): C1-C5 and C21 go first; they are also the cheapest. Then the features, by lines
cleared and by their dependencies (§3).

Path shorthand: `va/` = `tests/conformance/tests/verilog-a/`, `ams/` = `.../verilog-ams/`,
`spice/` = `.../spice/`. `-Dlower-dump` and `-Dcomp-filter` take the bare fixture names.

---

### C1. System-call argument checks (18 lower, 18 comp; size M; depends on: none)

**Lines.** va/annex_g `limexp_v1_spelling_rejected` (E0808); va/ch09 `reserved_system_function_name_rejected`
(E1014), `fatal_finish_number_3_rejected` (E0824), `file_output_real_descriptor_rejected`,
`fscanf_real_descriptor_rejected` (E0888), `fopen_type_not_in_table_9_24_rejected` (E0889),
`limit_omitted_algorithm_rejected` (E0894), `limit_user_function_output_arg_rejected` (E0814),
`reject_clog2_real`, `reject_clog2_real_default` (E0892), `reject_clog2_wide_arithmetic`,
`reject_clog2_wide_arithmetic_default`, `reject_clog2_wide_widening` (E0893),
`param_given_variable_rejected`; va/ch06 `param_given_of_a_variable_rejected` (E0822);
va/ch04 `analysis_numeric_argument_rejected` (E0574); ams/ch09 `stop_in_analog_initial_rejected`
(E0807), `r_format_in_the_digital_context_without_argument_rejected` (E0810),
`kernel_control_in_digital_context_rejected` (old E0484,E0821; new E0821).

**Root cause (VERIFIED, fresh: old raises the code, new raises nothing or another code).**
`src/Sema/syscall.zig` `lower` and `task` dispatch on `SysFn.Tag` and never run the old
per-call argument rules. Each rule, its new site and its old oracle:

| # | rule | new site (function) | what to add | old oracle |
|---|---|---|---|---|
| a | `$limexp` is the retired v1.0 spelling (Annex G Table G.1) | `syscall.zig` `refuseForeign` (both `lower` and `task` call it for a spelling with no `Tag`) | first line: `if (std.mem.eql(u8, name, "$limexp")) { try s.fail(.E0808, b.unit.file, src, "`$limexp`", .{}); return true; }` | `src/analog/sysfunc.zig` `lowerCall` (the `$limexp` arm) |
| b | a source call spells a name VerA mints (E1014) | same function, second line | `if (SysFn.reserved.has(name)) { fail(.E1014, "`{s}`", name); return true; }` (`lib/std/vams/SysFn.zig` `reserved` already exists, 50 names) | `sysfunc.zig` `refuseReserved` |
| c | A.8.2 `analysis ( "id" {, "id"} )`: at least one argument, each a string **literal** | `syscall.zig` `lower`, in the `.query, .convert, .random, .file_func` arm before `lowerArgs`, when `@tagName(tag)` is `analysis` | `args.len == 0` -> E0574 "`analysis()` names no analysis"; an argument that is `.none` or whose Vir tag is not `.str` -> E0574 "each argument of `analysis()` is a quoted analysis name"; return `expr.poison` | `sysfunc.zig` `refuseAnalysisArgs` |
| d | §9.19 `$param_given(x)`: `x` is a parameter identifier | `syscall.zig` `lower`, the line `if (tag == .@"$param_given") if (try paramGiven(s, b, args)) \|v\| return v;` | before it: if `args.len != 1`, or `args[0]` is not a `.decl_ref`, or the tag of `decl.canonical(vir, ...)` is not `.param`, `.aliasparam` or `.genvar` -> E0822 "$param_given requires a parameter identifier", return poison | `sysfunc.zig` line 177 (`ok = param_index.contains(id) or consts.contains(id)`) |
| e | §9.5.1/§9.5.2 the descriptor argument is an integer | new private `fn checkDescriptor(s, b, tag, args, src) Allocator.Error!bool` in `syscall.zig`, called at the top of `task` and of `lower` right after the arity check | `const k = SysFn.get(tag).fd; if (k == SysFn.no_arg or k >= args.len or args[k] == .none) return false;` the argument's static type: a `.real` Vir literal is real; a name is `string.zig` `slotType(b, args[k])` (make it `pub`); real or string -> E0888 "`{t}`'s descriptor argument is {s}" with "a real"/"a string"; return true (caller returns poison / returns) | `src/analog/sysfunc_args.zig` `checkDescriptor` |
| f | §9.5.1 Table 9-24 the `$fopen` type string | `syscall.zig` `lower`, same arm, `tag == .@"$fopen"` | `if (args.len == 2 and args[1] != .none) if (try decl.foldRef(s, b.unit, args[1])) \|c\| if (c == .str and !fopen_types.has(c.str))` -> E0889 "`\"{s}\"`"; `fopen_types` is `@import("std_kernels")`'s if it exports one, else `@import("kernels").fopen_types` (the `sema` module imports both: `build/common.zig` `module_specs`) | `sysfunc_args.zig` `checkFopenType` |
| g | §9.7.3 `finish_number ::= 0 \| 1 \| 2` | `syscall.zig` `task`, after the arity check, for `.@"$fatal"` and `.@"$finish"` | `if (args.len != 0 and args[0] != .none) if (try decl.foldRef(s, b.unit, args[0])) \|c\| if (c != .str) { const n = c.asIntExact() orelse -1; if (n < 0 or n > 2) fail(.E0824, "`{t}`'s finish_number shall be 0, 1 or 2", tag) }`; `$fatal`'s first argument is the finish_number only when it folds to a number (a leading string is the message) | `src/analog/systask.zig` line 238, `src/analog/status.zig` line 39 |
| h | §9.7.2 "The $stop task shall not be used within an analog initial block" | `syscall.zig` `task`, before the arity check | `if (tag == .@"$stop" and b.analog_initial) return s.fail(.E0807, b.unit.file, src, "$stop shall not be used within an analog initial block", .{});` | `systask.zig` line 94 |
| i | A.8.2: an empty slot before a written argument, or a dropped trailing slot the arity does not admit (E0894) | new private `fn writtenArgs(s, b, tag, args, src) Allocator.Error!?usize` in `syscall.zig`, called in `lower` for every family except `.display`, `.file_out`, `.analog_op`, `.event` (IEEE 1364 §17.1.1.1 gives a display's empty argument a meaning; operators and events judge their own) | `n = args.len` less trailing `.none`; an inner `.none` at position `pos` -> E0894 "argument {d} of `{t}` is empty"; `n != args.len and !SysFn.get(tag).args.admits(n)` -> E0894 with position `n + 1`; null after a diagnostic | `sysfunc_args.zig` `writtenArgs` |
| j | §9.17.3 the `$limit` user function's formals are all `input` | `src/Sema/kernel.zig`, the function that lowers `$limit` with a function name as its second argument (it calls `func.call` with `pre`; find it by the string `limit$old`) | before inlining: `for (vir.body(fd.formals)) \|f\| if (decl.payloadOf(vir, Inst.Io, f).flags.dir != .input)` -> E0814 "formal `{s}` of the `$limit` limiter `{s}` is declared `{t}`", return poison. Today the write-back in `func.call` raises E0316 instead (fresh: new E0316) | `sysfunc.zig` `lowerLimitUser` |
| k | §9.14 / IEEE 1364 §17.11.1 `$clog2` takes an integral argument (E0892) and its intermediates must fit VerA's carriers (E0893) | new `pub fn clog2Check(s: *Sema, unit: *Sema.Unit, call: Inst.SysCall, src: Inst.Ref) Allocator.Error!bool` in `src/Sema/sign.zig` (true when it raised). Called (1) from `syscall.zig` `lower` where `tag == .@"$clog2"` before `lowerArgs`; (2) from `src/Sema/param.zig` `declare` for every `call_sys` named `$clog2` inside a parameter's default body (walk the body's instructions; a body is a flat list) | E0892 "got {t}" when the argument's static type is real or string (a `.real`/`.str` literal, or a name whose bind is a real/string slot or a real/string parameter). E0893 by the old plan rule, with `W(node)` = `max(parent context width, sign.clog2Width(vir, node))` walked top-down from the argument: unary `-`: `W <= 32`; unary `+`, `~`: `W <= 64`; `+ - * / %`: `W <= 32`; `& \| ^ ~^`: `W <= 64`; `** << >> <<< >>>`: `W <= 32`; a comparison: `max(width of both operands) <= 64`; `?:`: `W <= 64`; a failing node -> E0893 "this intermediate needs {d} bits". The whole argument wider than 64 and not a literal or a parameter read of that same width -> E0893 "the {d}-bit operand has no exact wide carrier" | `src/analog/clog2.zig` `lowerClog2`; `lib/frontend/constfold_size.zig` `measuredPlan` (`plan.supported`, lines 250-300); `src/analog/constfold.zig` `clog2WideCarrier` |
| l | §9.4.3 one argument per consuming conversion, in a **digital** process too (`$fwrite(fd, "%r")` in `initial`) | `src/Sema/discrete_check.zig`, the pass that walks `initial`/`always` bodies (it already raises E0821 at line 72): for a `call_sys` of family `.display`/`.file_out` whose format argument is a `.str` literal | count the consuming conversions with the helper `src/Sema/format.zig` already uses for E0810 (line 144; make it `pub` if private) and raise E0810 "the format string has {d} consuming format specifiers but {d} arguments follow it" | `src/analog/systask.zig` line 249, `src/analog/format.zig` line 82 |
| m | §7.3: a variable the analog block assigns outside an event statement, named in an `always` event control (E0484) | `discrete_check.zig`, where E0484 is raised today (line 67) | HYPOTHESIS: today's rule skips an event control whose statement is a system task. Fresh: `always @(clk) $bound_step(1.0e-6);` gives old E0484+E0821, new E0821 only. The question: does the `Pass.phase == .digital` walk return after raising E0821 for the statement before it judges the `event_wait`'s own event expression? Answer in `discrete_check.zig` lines 55-80: if yes, judge the event first | `src/analog/discrete_check.zig` lines 134-161 |

**Red first** (`src/Sema/lower_test.zig`, one `test "C1: ..."` with one `expectCode` per row a-k):
e.g. `try expectCode("module m(p); inout p; electrical p; analog I(p) <+ $limexp(V(p)); endmodule", .E0808);`,
`... real r; analog begin r = $held_real(1.0); end ...` (.E1014), `integer k; analog k = analysis(1);`
(.E0574), `real x; analog I(p) <+ ($param_given(x) ? x : 1.0) * V(p);` (.E0822),
`real w; analog $fwrite(w, "%g\n", V(p));` (.E0888), `integer fd; analog @(initial_step) fd = $fopen("f.dat", "x");`
(.E0889), `analog $fatal(3, "x");` (.E0824), `analog initial begin $stop; end analog I(p) <+ V(p);` (.E0807),
`real vd; analog vd = $limit(V(p), , 0.025, 0.6);` (.E0894), `integer r; analog r = $clog2(8.5);` (.E0892),
`parameter [39:0] q = 1; integer r; analog r = $clog2(q + 40'h1);` (.E0893), and the accept side
`analog r = $clog2((64'h100000000 ^ 64'h1) & 64'h1ffffffff);` through `expectTables` (no code).
Planted fault: drop the `return true` after E0808 (the user-call path then also runs: a second row appears) /
make row k's arithmetic bound 64 (the `q + 40'h1` test goes green-to-red).

**Commands.** `test-sema`; `diff-lower -Dlower-dump='limexp_v1|reserved_system|fatal_finish_number_3|real_descriptor|fopen_type_not|limit_omitted|limit_user_function_output|reject_clog2|param_given|analysis_numeric|stop_in_analog_initial|r_format_in_the_digital_context_without|kernel_control_in_digital'`; expect 18 XPASS; then `diff-comp -Dcomp-filter=` the same names.

**Traps.** `syscall.zig` is shared with C7 (generic access), C8 (alias dispatch) and C3 (operator arity):
serialize C1 -> C3 -> C7 -> C8 on that file. Row i must not judge `$display("a", , "b")` (legal).
Row k: `va/ch09 clog2_nested_contexts.va` holds 30 legal calls (63-bit `~63'h0`, `33'h1ffffffff`,
64-bit bitwise carriers): none may raise E0893. Row e is a deliberate shortcut: mark it
`// ponytail: a descriptor that is a real-valued expression (not a name or a literal) is not judged; thread the lowered Value if a fixture needs it`.

---

### C2. Control, event and expression rules (21 lower, 21 comp; size M; depends on: none)

**Lines.** va/annex_a `jump_statements`, va/ch05 `return_outside_analog_function_rejected` (E0403);
va/ch05 `jump_in_function_outside_loop_invalid`, `jump_outside_loop_invalid` (E0404);
`cross_used_as_a_value_rejected`, `monitored_event_timer_used_as_a_value_rejected` (E0701);
va/ch04 `function_event_ban`, ams/ch05 `analog_initial_event_rejected` (E0702);
va/ch05 `event_control_undeclared_event_rejected` (E0705), `absdelta_digital_only` (E0513);
va/annex_a `sum_chain_past_the_old_parser_limit` (new raises E0241, old accepts);
va/ch05 `indirect_under_parameter_condition` (new raises E0412, old accepts);
va/ch03 `string_variable_bitwise_rejected` (old E0322, new E0321); va/ch04 `reduction_on_real_rejected`
(old E0319, new E0348), `select_on_probe_call_rejected` (old E0330, new E0512);
va/ch05 `timer_changed_effectful_{file_function_,,known_,nested_function_,random_function_}input_rejected` (5 x E0528).

**Root cause (VERIFIED by fresh runs and by reading the named functions).**

| # | rule | new site | edit | old oracle |
|---|---|---|---|---|
| a | §5.11 `return` outside an analog function | `src/Sema/control.zig` `stmt`, arm `.ret` | the `orelse return s.fail(.E0512, ..., "`return` outside a function", ...)` becomes `.E0403` with message "`return` outside an analog function" | `src/analog/stmt.zig` `lowerJump` |
| b | §5.11 `break`/`continue` outside a loop | same function, arm `.brk, .cont` | the `.E0512 ... outside a loop` becomes `.E0404` with message "`{s}`" (`break`/`continue`) | `stmt.zig` `lowerJump` |
| c | an event function (`cross`, `above`, `timer`, `absdelta`) or `driver_update` read as a value | `src/Sema/syscall.zig` `lower`, arm `.event` (today E0512 "`{s}` is not lowered by Sema yet") | `.E0701`, message "event expression outside '@()'" | `src/analog/expr.zig` line 222 |
| d | §4.7.1/§5.2.1 an event control in an analog function or an `analog initial` block | `control.zig` `eventWait`, first line | `if (b.restricted()) \|ctx\| return s.fail(.E0702, file, src, "not allowed in {s}", .{ctx});` **before** the E0703 and E0707 checks (today an `analog initial @(initial_step)` gets E0707 because the initial guard counts as a condition, and a function body gets nothing) | `src/analog/event.zig` `lowerEventControl` |
| e | §5.10.4 an event control naming an undeclared event | `control.zig` `eventExpr`: the `else =>` arm (E0512 "this event expression is not lowered by Sema yet") and the `.decl_ref, .elem` arm's `if (!named)` | add an arm `.str_ref => { try s.fail(.E0705, file, src, "`{s}`", .{vir.string(data.str_tok.start)}); return null; }` (AstGen leaves an undeclared name a `str_ref`); keep the `else` arm | `event.zig` `eventRef` |
| f | §5.10.3.4 `absdelta` is "only allowed in an initial or always block" | `control.zig` `eventExpr`, arm `.call_sys`: after `Tag.fromName` | `if (tag == .absdelta) { fail(.E0513, "absdelta() is only allowed in an initial or always block"); return null; }` before the `family != .event` test (fresh: new E0706). If `absdelta` has no `SysFn.Tag`, test the name string before `fromName` | `event.zig` line 182 |
| g | a left-leaning chain of 5,000 `+` is legal: no recursion per term | `src/Sema/expr.zig` `inst`, the arm of the binary operators, and `binary` | split `binary(s, b, tag, bin, src)` into `binaryOf(s, b, tag, lx: Value, ly: Value, bin: Inst.Bin, src) Value` (everything after the two `lower` calls) and a driver: in `inst`, for a binary tag, walk `bin.lhs` down while it is itself one of the binary tags, pushing each `Inst.Index` on an `ArrayList(Inst.Index)` in `s.arena` (bounded by `vir.instructions.len`); lower the leftmost operand with `lower`, then pop: for each node `v = try binaryOf(s, b, node_tag, v, try lower(s, b, node_bin.rhs), node_bin, node.toRef())`. `s.expr_src` must be set to each node's ref while its `binaryOf` runs (as `lower` does today). The chain no longer counts toward `expr_depth` | old: accepts (`lib/frontend/parser.zig` raises E0241 only at its own nesting cap; the fixture's chain is flat) |
| h | §5.6.7 an indirect contribution under a **constant** condition is legal | `src/Sema/indirect.zig` `lower`: `if (b.conditional != 0 or b.loop != null) return s.fail(.E0412, ...)` | `if (b.runtime != 0 or b.loop != null)`: `Block.runtime` counts only the enclosing conditions that are not static (`op.isStatic`), `conditional` counts all. HYPOTHESIS on one point: the fixture's condition reads a parameter; `condbr.lower` must leave `runtime` unchanged for it. Settle: `vera-next --lint va/ch05/indirect_under_parameter_condition.va` after the edit prints no E0412 | `src/analog/indirect.zig` line 52 (`cond_depth != 0`, which a constant-folded `if` never raises) |
| i | §4.2 a string operand of a bitwise operator is E0322, of arithmetic E0321 | `expr.zig` `binary`: the check `if (x.ty == .string or y.ty == .string) { E0321 }` runs before the operator switch | for the tags `.bit_and, .bit_or, .bit_xor, .bit_xnor, .shl, .shr` raise `.E0322` "got {t} and {t}" there instead; other tags keep E0321 | `src/analog/expr_op.zig` lines 149, 239, 323 |
| j | a reduction operator on a real is E0319 | `expr.zig` `inst`, arms `.red_and ... .red_nor` (E0348) and `.red_xor, .red_xnor` (E0320) | lower the operand first; `if (v.ty == .real)` -> `.E0319` "got a real"; else today's code | `expr_op.zig` lines 90, 326 |
| k | a select of something that is not a name (`V(p, n)[0]`) is E0330 | `src/Sema/array.zig` `element`, the `else =>` arm of the base walk ("a select of this is not lowered by Sema yet") | `.E0330` "only `name[<index>]` is supported" | `src/analog/expr_select.zig` line 52 |
| l | §5.10.3.3 a timer whose control reads a variable its own body changes, where recomputing the control would repeat a side-effecting call (E0528) | `control.zig` `eventWait`, after `eventExpr` returned for a `timer` call | new private `fn timerRepeatsEffect(s, b, call: Inst.SysCall, body: Vir.Body) Allocator.Error!bool`: true when (1) some argument of the `timer` call contains a `call` of a user function whose body (transitively, bounded by `s.inlining` depth 64) holds a `call_sys` with `SysFn.get(tag).writes` non-empty, of family `.file_func`, `.file_out`, `.display`, `.random`, or any user system function, **and** (2) a name read inside that argument (`control.operands` gives the reads) is in the body's write set (`discrete.writes(vir, body, &out, s.arena, 0)`, the existing helper). Raise `.E0528` "changed timer control would repeat a side-effecting call" and still lower the event | `src/analog/timer.zig` line 500 and the function around it |

Row l is specified from the five fixtures' shapes (`@(timer(0, 2 * effect(rate))) rate = 1.5;` with
`effect` calling `$fopen`/`$random`/a nested function/an `inout` formal). HYPOTHESIS: the exact
old predicate. The one question: what does `src/analog/timer.zig` test at line ~480-500 to
call a control "side-effecting", and "changed"? Read that one function (40 lines) and mirror
its two predicates; the five fixtures plus `va/ch05 timer_body_effect_controls.va` (must stay
clean) are the vectors.

**Red first.** `expectCode` for a-f, i-l, e.g. `"module m(p); inout p; electrical p; real y; analog begin @(tick) y = 1.0; I(p) <+ y; end endmodule"` (.E0705);
`... analog function real f; input x; real x; begin @(cross(x, 1)) f = 1.0; end endfunction ...` (.E0702).
Row g: a `comptime` string of 5,000 `+ 1.0` terms through `expectTables` (no code). Row h: an indirect contribution under
`if (sel)` with `parameter integer sel = 1` through `expectTables`. Planted fault: row g, call `lower` on `bin.lhs`
instead of the loop (E0241 returns); row d, move the check below the E0707 line (analog-initial test goes red).

**Commands.** `test-sema`; `diff-lower -Dlower-dump='jump_statements|return_outside|jump_in_function|jump_outside_loop|used_as_a_value|function_event_ban|analog_initial_event|undeclared_event|absdelta_digital|sum_chain|indirect_under_parameter|string_variable_bitwise|reduction_on_real|select_on_probe|timer_changed_effectful'`; 21 XPASS.

**Traps.** `control.zig`: C11 (D2A) rewrites `eventExpr`'s `.decl_ref`/`.posedge` arms: C2 lands first.
`expr.zig` `binary`: C10 (four-state) edits the `.case_eq` arm: C2 first. Row g must keep
`sign.compareOperands`' use of `bin.lhs`/`bin.rhs` (it reads the Vir operands, so pass the node's own `bin`).
Row b: a jump inside an unrolled analog `for` stays E0440 (the line above).

---

### C3. Analog operators, contributions, statement attributes (15 lower, 15 comp; size M; depends on: none)

**Lines.** va/ch04 `absdelay_missing_td_rejected`, `operator_missing_mandatory_argument` (old E0505, new E0506),
`laplace_zd_dc_gain` (new E0505, old accepts), `filter_scalar_coefficient_rejected`,
`reject_4_5_11_concatenation_coefficients` (E0572), `z_filter_zero_transition_branch_rejected` (E0518),
`reject_vera_nodiff_contribution` (E0526); va/ch05 `reject_vera_timepoint_contribution` (E0530),
`reject_charge_site_lte_parameter` (E0523); spice `reject_limit_vera_seed_attr_not_constant` (E0357);
va/ch03 `reject_vera_scratch_on_genvar` (E0535); ams/ch07 `reject_vera_scratch_digital_variable` (E0537),
`inf_contribution`, `nan_contribution_rejected`, `neg_inf_contribution_rejected` (E0424).

**Root causes.**

| # | rule | status | new site and edit | old oracle |
|---|---|---|---|---|
| a | too few arguments of a §4.5 operator is E0505, too many E0506 | VERIFIED: `syscall.zig` `lower` runs the generic `if (!info.args.admits(args.len)) { try arity(...) }` before the family switch, so `op.zig` `lower`'s own E0505 ("needs {d} argument(s), got {d}") is never reached | in `syscall.zig` `arity`: `.analog_op => if (n < a.min) try s.fail(.E0505, ..., "`{t}()` needs {d} argument(s), got {d}", .{ tag, a.min, n }) else try s.fail(.E0506, ...)` | `src/analog/analog_op.zig` lines 182, 206 |
| b | §4.5.11 "The zeros argument may be represented as a null argument": only the root forms `*_zp`, `*_zd` | VERIFIED bug: `src/Sema/op.zig` `lower` accepts an empty slot 1 for `laplace_zp, laplace_np, zi_zp, zi_np`; it must be `laplace_zp, laplace_zd, zi_zp, zi_zd` (so `laplace_np(x, , d)` is wrongly accepted today and `laplace_zd(x, , d)` wrongly refused) | change the four tags in the `if (k == 1 and (...))` test | `analog_op.zig` `nullZerosOk` and line 201 |
| c | A.8.2 a coefficient slot (arguments 2 and 3 of a Laplace or Z filter) takes an array name, a part of one, or an assignment pattern; a `{...}` concatenation or a scalar is E0572 | VERIFIED missing | `op.zig` `lower`, inside `if (coef and (k == 1 or k == 2))` before `vectorArg`: Vir tag `.concat` or `.replicate` -> E0572 "`{t}()` argument {d} is a concatenation `{{...}}`: write the assignment pattern `'{{...}}`"; after `vectorArg` returned false: unless the argument is an `.elem` or a `decl_ref` bound `.array` -> E0572 "`{t}()` argument {d} is a scalar" | `analog_op.zig` lines 225, 239 |
| d | §4.5.12 a `zi_*` filter with a constant zero transition time (argument 5) directly as a `<+` right-hand side | VERIFIED missing | `src/Sema/contrib.zig` `contribute`, before `reactive.split`: if `x.rhs` is a `call_sys` whose name starts `zi_`, has at least 5 arguments, `args[4] != .none` and `decl.foldRef` of it is a number equal to 0 -> E0518 "a Z-filter with zero (0) transition time shall not be directly assigned to a branch" (still lower) | `src/analog/contrib.zig` `checkZeroTransitionZFilter` |
| e | §7.3.2.1 a constant NaN or infinity contributed to a branch | VERIFIED missing | new table on `Sema`: `slot_consts: std.AutoHashMapUnmanaged(Air.Inst.Index, InternPool.Index) = .empty` (a slot whose last assignment in straight-line code was an interned constant). Writer: `control.zig` `assignTo`, at the scalar `assign`: `if (b.conditional == 0 and r.toInterned() != null) put(slot, r.toInterned().?) else _ = remove(slot)`. Reader: new `src/Sema/finite.zig` `pub fn check(s: *Sema, b: *Block, v: Air.Inst.Ref, src: Inst.Ref) Allocator.Error!void`, called in `contribute` on `split.resist` and `split.react` right after `reactive.split`: an explicit stack walk (bound 4096 nodes) over `fadd, fsub, fmul, fdiv, fneg` operands; an interned float that is NaN or infinite, or a `load` of a slot in `slot_consts` holding one, raises E0424 "contribution of a NaN" / "contribution of an infinite value" once | `src/analog/finite.zig` `checkFiniteContribution`, called from `src/analog/contrib.zig` line 172 |
| f | a §2.9 attribute instance on a `<+` (or any statement that starts with a call) is dropped | VERIFIED by probe: `(* vera_nodiff *) I(p, n) <+ ...;` raises nothing, `(* vera_nodiff *) begin I(p, n) <+ ...; end` raises E0526. `lib/std/vams/AstGen/stmt.zig` `leftmost` returns a `call` node's main token, which is its `(` (`lib/std/vams/Ast.zig`: "`callee ( args )`; main_token the `(`"), so `decl.prefixAttrs` looks before the `(` and finds no `(* *)` | in `leftmost`'s switch add `.call => data.node_and_extra[0],` (descend to the callee). This alone clears `reject_vera_nodiff_contribution` (E0526 in `contribute`) and `reject_vera_timepoint_contribution` (E0530 via `timepoint.refuse` in `control.stmt`) | `src/analog/stmt.zig` lines 93-96, 353 |
| g | `(* vera_lte = <expr> *)` on a contribution needs a constant value | after f | `contrib.zig` `contribute`: read the enclosing statement's attributes. `Block` gets no new field: `control.zig` `block` already walks `x.attrs`; add there, beside the `vera_nodiff` loop, `for attrs: name == "vera_lte"`: `if ((try decl.foldBody(s, b.unit, a.value)) == null) try s.fail(.E0523, file, src, "vera_lte needs a constant value", .{});` | `src/analog/reactive.zig` line 121 |
| h | `(* vera_seed = <expr> *)` on a `$limit` statement needs a constant value (E0357) | after f (the statement is `v = $limit(...)`: an assignment, whose attributes already arrive, so HYPOTHESIS that only the judgement is missing). Settle: `grep -n vera_seed src/Sema/*.zig`; no hit means no site judges it | `control.zig` `block`, same loop: name `vera_seed` whose value does not fold -> E0357 "`vera_seed`" | `src/analog/param.zig` lines 328, 843 |
| i | `(* vera_scratch *)` decorates something other than a variable (a genvar) | VERIFIED missing: `src/Sema/attr.zig` `check` reads attributes of `.variable, .param, .net, .io, .instance` only (its switch at lines 37-41) | a genvar is `Inst.Name{ name, prev, dims }`, which carries no attributes: add `attrs: List(Attr) = .empty` to `Inst.Name` (`lib/std/vams/Vir/Inst.zig`; the struct is `extern`, the field goes last) and fill it in `lib/std/vams/AstGen/decl.zig` where a genvar (and an event) is declared, with the same `prefixAttrs` call a variable uses; add `.genvar => decl.payloadOf(vir, Inst.Name, i).attrs` to the switch; then in `attr.check`: `vera_scratch` on a non-variable -> E0535 "vera_scratch decorates something other than a variable" | `src/analog/var.zig` lines 510, 794 |
| j | `(* vera_scratch *)` on a variable a digital process owns | VERIFIED missing: `src/Sema/variable.zig` line 75 raises E0537 only on its own path | in `variable.declare`, where E0537 is raised today: also when the variable is in `unit.discrete` or written by a digital process (`discrete.mark`'s `owned` list; expose it as `Unit.digital_owned: AutoHashMapUnmanaged(Inst.Index, void)` filled in `discrete.mark`) -> E0537 "`{s}`" | `var.zig` line 698 (`checkScratchOwners`) |

**Red first.** `expectCode` per row: a `"... analog I(p) <+ absdelay(V(p)); ..."` (.E0505); b `laplace_np(V(p), , '{1.0, 1n})` (.E0505)
and `laplace_zd(V(p), , '{4.0, 1.0})` clean via `expectTables`; c `laplace_nd(V(p), {6.0}, {3.0, 1n})` (.E0572);
d `zi_zp(V(p), '{0.0, 0.0}, '{0.5, 0.0}, 1u, 0.0)` as a `<+` rhs (.E0518); e `real bad; analog begin bad = 1.0/0.0; I(p) <+ bad + 0.0*V(p); end` (.E0424)
and `bad = 1.0/2.0` clean; f `(* vera_nodiff *) I(p) <+ V(p);` (.E0526). AstGen change f also gets a test in
`lib/std/vams/AstGen` tests: the Vir of `(* a *) I(p) <+ 1.0;` holds a `block` whose `attrs.len == 1`.
Planted fault: e, test `b.conditional != 0` instead of `== 0` (the clean case turns red or the dirty case green: one of the two tests fails).

**Commands.** `tools/build-slot.sh $W test-vams`, `test-sema`, `diff-astgen` (row f changes Vir: `astgen.xfail` must stay empty; if a fixture's Vir text gains a `block`, the old side's golden already has the attribute, so it should newly agree, not differ); `diff-lower -Dlower-dump='absdelay_missing|operator_missing_mandatory|laplace_zd_dc_gain|filter_scalar|reject_4_5_11|z_filter_zero|vera_nodiff_contribution|vera_timepoint_contribution|charge_site_lte|vera_seed_attr|vera_scratch|inf_contribution|nan_contribution'`; 15 XPASS.

**Traps.** `lib/std/vams/` is the front end's package: row f and row i touch it; tell the lead (one owner per
package). Row f changes every attributed contribution in the corpus: `vera_interp`, `vera_lte`, `vera_timepoint`
attributes that were silently ignored now take effect: expect value changes in fixtures that carry them
(`grep -rl '(\* *vera_' tests/conformance/tests | xargs grep -l '<+'`), and run `diff-lower` whole, not only the dump.
Row e's table must be cleared for a slot when `assignTo` runs under a condition (the `remove`).
`contrib.zig` is shared with C7 (E0408 for generic access) and C19: C3 first.

---

### C4. Parameter and name rules (12 lower, 12 comp; size M; depends on: none)

**Lines.** va/ch03 `forward_parameter_reference` (E0314), `variable_in_parameter_initializer` (old E0314,E0363; new E0363),
`parameter_assigned_at_runtime` (old E0312, new E0313), `alias_identifier_collision` (E0331),
`aliasparam_target_must_be_a_parameter_rejected` (E0303); va/ch04 `function_nonlocal_variable`,
`function_reads_genvar_rejected` (E0314); va/ch06 `genvar_outside_loop_rejected` (old E0314, new E0512),
`paramset_generate_localparam_out_of_scope_rejected` (E0314), `duplicate_parameter_rejected` (E0362),
`defparam_rhs_not_constant_rejected` (E0363); va/ch09 `geometry_state_read_rejected` (E0363).

**Root causes (VERIFIED by fresh runs; each new site read).**

| # | rule | new site and edit | old oracle |
|---|---|---|---|
| a | §3.4 a parameter default reads a parameter declared **later** (`parameter real slope = offset; parameter real offset = ...`) | `src/Sema/param.zig` `declare`, beside the line `if (try @import("param_check.zig").stateRead(s, unit, p.value)) \|what\| try s.fail(.E0363, ...)`: new `pub fn forwardRead(unit: *const Unit, b: Vir.Body, self: Inst.Index) ?[]const u8` in `src/Sema/param_check.zig` (same loop shape as `stateRead`): the name of the first `decl_ref` whose `decl.canonical` declaration is a `.param` with `@backingInt(d) > @backingInt(self)`; non-null -> E0314 "`{s}`" | `src/analog/expr_name.zig` line 180 (a name not yet in scope) |
| b | a default that reads a variable is E0363 **and** E0314 | same line of `param.zig` `declare`: `stateRead` returns the variable's name from its `.decl_ref` arm; make it return `struct { name: []const u8, variable: bool }` and, when `variable`, also raise `.E0314` "`{s}`" (the variable's name) | `src/analog/param.zig` line 167 + `expr_name.zig` line 180 |
| c | §4.7.1 an analog function reads only its own formals, locals, its name, and module **parameters**: a module variable (`outer`) or a genvar is E0314 | `src/Sema/expr.zig` `declRef`: `if (b.function != null)` and the canonical declaration is a `.variable` or `.genvar` declared at module level (its instruction is in `vir.body(b.unit.module.body)`, not in the function's `formals`/`body`: test "the declaration index is outside the instruction range of the function being inlined", `s.inlining.items[len-1]` gives the `function` instruction; its payload `Inst.Function` has `formals` and `body` bodies whose instruction ranges are contiguous) -> E0314 "`{s}`", return poison | `expr_name.zig` line 180 (function scope lookup) |
| d | §6.6.1 a genvar read outside a loop generate | `expr.zig` `declRef`: `b.unit.binds.get(first) orelse` -> if the declaration's tag is `.genvar` raise `.E0314` "`{s}`" instead of the E0512 refusal | `expr_name.zig` line 180 |
| e | §3.4.5 an assignment to a parameter | `src/Sema/control.zig` `assignTo`: `if (bind != .slot) return s.fail(.E0313, ...)` -> when `bind == .param` (or the declaration's tag is `.param`) raise `.E0312` "`{s}`" | `src/analog/assign.zig` lines 136, 205 |
| f | §6.8 two parameters of one name in a module | `src/Sema/variable.zig` `checkRedeclared` covers variables only (E0362 at line 137); call the same check from `param.zig` `declare` for each `.param`: a `.param` whose `canonical` is not itself and whose first declaration is a `.param`, `.variable` or `.net` -> E0362 "`{s}`" | `src/analog/var.zig` lines 555, 748 |
| g | §6.3 an override expression that is not constant: a `defparam` right-hand side reading `$abstime`, a `#(.$xposition(V(p)))` | the override fold in `src/Sema/walk.zig` (instance overrides) and `src/Sema/defparam.zig` `collect` (defparam value): when the value body does not fold (`env.body(...) == null`) raise E0363 "`{s}` reads `{s}`" naming the target and the first non-constant leaf (a `call_sys` name or `call` callee name). HYPOTHESIS on the site: today the unfolded value is dropped silently. Settle: `grep -n 'orelse continue\|orelse return' src/Sema/defparam.zig` in `collect` (lines 158-245) and `walk.zig` near its `Given` list building: the `orelse` that drops a null fold is the site | `src/elab/override.zig` line 220, `src/analog/param.zig` line 719 |
| h | §3.4.7 `aliasparam a = t;`: `a` is already a parameter (E0331); `t` is not a parameter (E0303) | `src/Sema/param.zig` `declare`, the arm `if (tag == .aliasparam) { try systemAlias(s, unit, i); continue; }`: before `systemAlias`, with `a = decl.payloadOf(vir, Inst.Aliasparam, i)`: a `.param` of the alias's name in the module -> E0331 "`{s}`"; the target's canonical declaration is not a `.param` (and the target is not a hierarchical system parameter spelling, `Zcu.SystemParam.fromName`) -> E0303 "`{s}`" | `src/analog/param.zig` lines 86, 117, 127 |
| i | §6.6.2 a paramset override reads a generate block's localparam from outside that block (`#(.w(ww))` where `ww` lives in another arm) | the same override fold as g: a `str_ref` (unresolved name) in an override value -> E0314 "`{s}`" (AstGen leaves an out-of-scope name a `str_ref`; `expr.zig` already raises E0314 for one in an analog body) | `expr_name.zig` line 180 |

**Red first.** One `expectCode` per row, e.g. a `"module m(p); inout p; electrical p; parameter real slope = offset; parameter real offset = 1.0; analog I(p) <+ slope*V(p); endmodule"` (.E0314);
c `real outer; analog function real f; input x; real x; begin f = x + outer; end endfunction` (.E0314);
e `parameter real gain = 1.0; analog begin gain = 3.0; ... end` (.E0312). Planted fault: row c, drop the `b.function != null`
guard (every module variable read then raises E0314: the suite of existing tests goes red).

**Commands.** `test-sema`; `diff-lower -Dlower-dump='forward_parameter|variable_in_parameter_init|parameter_assigned_at_runtime|alias_identifier_collision|aliasparam_target|function_nonlocal|function_reads_genvar|genvar_outside_loop|paramset_generate_localparam_out|duplicate_parameter|defparam_rhs_not_constant|geometry_state_read'`; 12 XPASS.

**Traps.** `param.zig` `declare` is also edited by C15 (block parameter rows) and C1 row k: order C1 -> C4 -> C15.
Row c must not fire for a function's own locals, formals, return name, or for a `$limit` user function's `pre` formals.
Row a must not fire for a default reading an earlier parameter or a later **localparam** only if the old side accepts it:
keep the rule to "declared later" for both kinds (the old scope is build order) and watch the whole `diff-lower` for new FAILs.
Stage ownership: E0314/E0363 raised during elaboration (`walk.zig`) are `sema`-owned codes (`tests/differential/stages.zig`), which diff-elab tolerates only "where the old side did": run `diff-elab` too.

---

### C5. Generate schemes, defparam under a paramset, paramset variables (16 lower, 17 comp; size M; depends on: none)

**Lines.** va/ch06 `generate_mismatched_genvar_rejected`, `genvar_iteration_assigns_another_genvar_rejected`,
`nested_loop_generates_share_genvar_rejected` (E0419), `generate_nonconstant_init_rejected`,
`genvar_init_self_reference_rejected` (E0417), `generate_nonconstant_condition_rejected` (E0418),
`generate_nonterminating_rejected` (E0420), `generate_nonconstant_rejected` (E0428);
ams/ch06 `genvar_set_to_x_rejected` (E0486); va/ch06 `paramset_defparam_{chain,descendant,direct,generated_descendant,generated_instance}_rejected`,
`paramset_outer_defparam_forbidden_body_rejected` (E0926), `reject_6_4_1_paramset_variable_assigns_parameter` (E0237);
comp only: `reject_6_4_1_paramset_access_function` (E0237).

**Root cause 1 (VERIFIED): module-level generate schemes are unrolled silently.** `src/Sema/decl.zig` `eachItem`
`.gen_for` arm: every failure is `orelse continue` / `orelse break` with no diagnostic; `.gen_if` and `.gen_case`:
`(try env.body(g.cond)) orelse continue`. The analog `for` already has the rules (`src/Sema/genfor.zig` `unroll`).

Edit (`decl.zig`):
```zig
/// Whether `eachItem` reports a scheme it cannot follow (§6.6): one walk per
/// unit reports, every other walk of the same body is silent.
pub const Report = enum(u1) { silent, report };
pub fn eachItem(s: *Sema, unit: *Unit, env: *eval.Env, body: Vir.Body, visitor: anytype, report: Report, depth: u32) Allocator.Error!void
```
All callers pass `.silent` except `decl.zig` `lowerUnit` (`.report`): `portbind.zig` `foldConn`, `discrete_check.zig`
(3 calls), `discrete.zig` `mark` (2 calls). The recursive calls pass `report` on. In the `.gen_for` arm, when
`report == .report`, in this order (each ends the arm with `continue`):
1. the step's last store assigns another name than the init's genvar (compare the two `decl.canonical` results; `lastStore(vir, g.step)` gives the store) -> E0419 "the iteration assigns `{s}`, and the initialization the genvar `{s}`: both shall assign the same genvar";
2. the init value does not fold -> E0486 "the initialization sets the genvar `{s}`" when `genfor.hasUnknown(vir, init.rhs, 0)` (make `hasUnknown` `pub`), else E0417 "initial value of `{s}`". Before folding the init, **remove** the genvar from `env.genvars` and `unit.binds` (an enclosing loop over the same genvar must not make `i = i + 1` fold: `genvar_init_self_reference_rejected`; and for `nested_loop_generates_share_genvar_rejected` the inner loop's step then reads a genvar the inner init rebound: the old side reports E0419 "genvar loop step is not a constant expression" there: after the inner loop ends it removes the binding (`defer _ = env.genvars.remove(gv)`), so the outer step no longer folds: raise E0419 at an unfolded **step**, see 5);
3. a first pass over the scheme with a `std.AutoHashMapUnmanaged(i64, void)` of seen values (bounded by `gen_loop_max`): a value met twice while the condition holds -> E0420 "`{s}` repeats the value {d}, so the loop never ends" and no body is visited;
4. in the visiting loop, a condition that does not fold -> E0418 "genvar loop condition is not a constant expression";
5. a step that does not fold -> E0486 if `hasUnknown` else E0419 "genvar loop step is not a constant expression".
`.gen_if`: `(try env.body(g.cond)) orelse { if (report == .report) try s.fail(.E0428, unit.file, i.toRef(), "a generate scheme is not a constant expression", .{}); continue; }`; `.gen_case` the same on `g.operand`.
Old oracle: `src/analog/loop.zig` `tryUnrollFor` (lines 130-220), `src/analog/control.zig` `checkGenScheme`.

**Root cause 2 (VERIFIED: no site raises E0926).** §6.3.1/§6.4: a `defparam` written in a module that is, or is
below, a paramset instance. Edit `src/Sema/defparam.zig` `collect(w, env, index, file, i, prefix)` (called once per
`defparam` instruction the walk reaches, so an unselected generate arm never reaches it), first lines:
```zig
var up = index;
for (0..Zcu.instances_max) |_| {
    if (zcu.instances.items(.paramset)[@backingInt(up)] != Zcu.Decl.none)
        return w.s.fail(.E0926, file, i.toRef(), "a defparam in the hierarchy of paramset instance `{f}`", .{zcu.fmtPathBelowRoot(up)});
    up = zcu.instances.items(.parent)[@backingInt(up)];
    if (up == .none) break;
}
```
(the defparam is then not collected: it overrides nothing). Old oracle: `src/elab/defparam.zig` `collectDefparams`
(records `paramset_defparams`), `src/analog/control.zig` `checkParamsetDefparams`. Check `Zcu.Decl.none`'s exact
spelling and `fmtPathBelowRoot`'s signature in `src/Zcu.zig` before use.

**Root cause 3 (VERIFIED: no site raises E0237).** §6.4.1 "these variables shall not be used to assign values to the
module's parameters": a paramset's `.name = expr` whose `expr` reads a variable declared in the paramset, or (comp
line) calls an access function. Edit `src/Sema/paramset.zig` `resolve`, the loop
`for (vir.body(decl.body)) |i| if (tag == .ps_override)` (line ~87): walk the override's value body; a `decl_ref`
whose canonical declaration is a `.variable` of the paramset -> E0237 "`.{s} = ...` reads the paramset variable `{s}`, and paramset variables shall not assign the module's parameters";
a `call` whose callee `str_ref` is an access name (`access.loadDisciplines(s)` then `s.access_kind.get(name) != null`) -> E0237
"a paramset statement uses what 6.4.1 forbids: an access function: found {s}"; skip the override.
Old oracle: `src/elab/paramset.zig` lines 125-147 (`readsVar`), `lib/frontend/parser/paramset.zig` line 197.

**Red first.** `expectCode`: `"module m(p); inout p; electrical p; genvar i, j; for (i = 0; i < 2; j = j + 1) begin end analog I(p) <+ V(p); endmodule"` (.E0419);
`real rv; ... for (i = rv; i < 3; i = i + 1) begin end` (.E0417); `for (i = 0; i < 3; i = (i + 1) % 3) begin end` (.E0420);
`if (rv) ;` at module level (.E0428); `for (i = 1'bx; ...)` (.E0486); a paramset instance whose module holds a `defparam` (.E0926).
A count test: the E0419 fixture raises the code **once** (`o.codes` holds one E0419), which is what `Report` is for.
Planted fault: pass `.report` from `discrete.mark`: the count test sees two.

**Commands.** `test-sema`; `diff-elab` (E0926/E0237 are raised during elaboration; they are `sema`-owned in `stages.zig`);
`diff-lower -Dlower-dump='generate_mismatched|genvar_iteration_assigns|nested_loop_generates_share|generate_nonconstant|genvar_init_self|generate_nonterminating|genvar_set_to_x|paramset_defparam|paramset_outer_defparam|paramset_variable_assigns'`; 16 XPASS;
`diff-comp -Dcomp-filter='...|reject_6_4_1_paramset_access_function'`.

**Traps.** `va/ch06 paramset_defparam_hierarchy_legal.va` is a ruled fixture (`lower.rulings`): it must stay settled
(its defparams are in arms that are not selected or outside the paramset instance). `src/Sema/walk.zig` has its own
`genFor`/`genCase` for the instance tree: do not report there (the lowering walk reports once per unit).
`decl.zig` `eachItem` is also touched by C15 (generate-block localparams): C5 first.

---

### C21. The new driver never fills `Zcu.File.decl_files` (0 lower, 5 comp; size S; depends on: none)

**Lines (comp.xfail, `exit status old 1, new 0`).** va/ch03 `duplicate_nature_name`, `duplicate_discipline_name` (E0342),
`duplicate_access_name`, `annex_d_access_v_included_rejected` (E0335), `nature_discipline_namespace_collision` (E0336).

**Root cause (VERIFIED).** `src/Sema/nature.zig` judges E0335/E0336/E0342 only when `zcu.files.items(.decl_files)`
is non-empty ("Empty when the caller does not know: the per-file ... rules are then not judged", `src/Zcu.zig`
`File.decl_files`). The only writer in the tree is the diff-lower harness (`tests/differential/lower.zig`
`checkFixture`: `zcu.files.items(.decl_files)[...] = try declFiles(...)`, copied from the old side). The driver
(`src/next/Compilation/frontend.zig` `semaTop`, the line `const file = try comp.zcu.addFile(...)`) sets neither
`decl_files` nor `annex_d_included`. So diff-lower agrees (no `lower.xfail` line) and `vera-next` accepts all five.

**Edit.** `src/next/Compilation/frontend.zig` `semaTop`, right after `addFile`:
```zig
const files = try comp.arena().alloc(u32, u.vir.decls().len);
for (u.vir.decls(), files, 0..) |d, *f, k| f.* = if (k < u.builtins) 0 else 1 + <the source file id of declaration d>;
comp.zcu.files.items(.decl_files)[@backingInt(file)] = files;
comp.zcu.files.items(.annex_d_included)[@backingInt(file)] = <the preprocessor output's annex_d_included>;
```
The file id: `errors.relocate(out, at, at)` (already used in `preprocess` for E0250) maps a position in the
preprocessed text to its source location; take its file index for the declaration's first token offset
(`declSource(comp, u, d)` in the same file shows how a `Vir.Decl` is mapped back to text). The preprocessor output
must be kept on the unit (`comp.units` rows hold `.text`, `.tree`, `.vir`, `.builtins`): add the two facts needed,
`annex_d: bool` and the `out` handle or a precomputed `[]u32`, in `preprocess` where `out` is in hand. The
prelude's natures and disciplines are file 0 (the rule `k < seed count` in the harness's `oldSide`: "the seeded
prelude's are 0"): if the new driver prepends Annex D as text and not as builtins, 0 is "the declaration's
position is inside the prelude's byte range".
**Oracle:** the harness's `declFiles` contract (file 0 = tool prelude, else `1 + file`), and the five fixtures.
**Red first:** a `tests/differential/comp` run is the red test: `diff-comp -Dcomp-filter='duplicate_nature_name|duplicate_discipline_name|duplicate_access_name|annex_d_access_v_included|nature_discipline_namespace'`
shows 5 XPASS after the edit; before it, add a driver unit test beside `frontend.zig`'s that compiles
`nature a; access = X; ... endnature nature a; ... endnature` and expects E0342. Planted fault: fill every entry with 0
(everything is "the prelude", nothing is judged: the test goes red).
**Traps.** This is the driver, not Sema: tell the lead (owner `rw-comp`). `va/ch03 annex_d_access_v_without_include.va`
must stay accepted (its natures collide with the prelude's only when Annex D is `included`, hence `annex_d_included`).

---

### C7. Access functions: generic spelling, discipline match, discrete and undisciplined nets (22 lower, 18 comp; size M; depends on: C1 and C3 only for file order)

**Lines.** generic (5): va/ch03 `access_name_shadow`, va/ch04 `13b_generic_access`, va/ch05 `generic_access`,
`one_unnamed_branch_under_every_spelling`, `parameter_V_with_generic_access`.
E0501 missing or under another code (11): va/annex_d `discrete_disciplines`, `literal_logic_discipline`,
`unbound_nature_charge_rejected`; va/ch03 `domainless_net_behavioral`, `natureless_net_behavioral`;
va/ch04 `port_access_wrong_discipline_rejected`; va/ch05 `contribution_to_discrete_net_rejected`,
`reject_5_5_1_parameter_V_hides_access_function`, `reject_5_5_1_probe_of_discrete_net`;
ams/ch07 `probe_of_a_discrete_net_in_digital_rejected`, `child_wrong_flow_rejected`, `child_wrong_potential_rejected`.
E0501 raised where the old side accepts (1): ams/ch07 `local_discipline_accessors_across_hierarchy`.
E0337 (3): va/ch04 `constant_expression_reads_a_probe_rejected`, va/ch06 `untyped_child_port_behavioral_use_rejected`,
ams/ch03 `wire_without_discipline_in_analog_rejected`. A `ground` net (1): va/ch04 `noise_generator_without_branch_rejected`.

**Root causes (each VERIFIED by a fresh run or a probe; the function was read).**

1. *Generic access.* `potential(...)`/`flow(...)` reach `src/Sema/syscall.zig` `lower` as `call_sys` with
   `SysFn.Tag` `.potential`/`.flow`, where the `.query` arm refuses them (`if (tag == .potential or tag == .flow) { E0512 }`).
   `src/Sema/contrib.zig` `contribute` requires the left side to be a `.call` (else E0408), and
   `src/Sema/access.zig` `accessCall` (used by `indirect.zig`, `param_check.zig`) also only reads `.call`.
   Edit:
   - `access.zig` `accessOf`: before the map lookup, `if (std.mem.eql(u8, name, "potential")) return .potential; if (std.mem.eql(u8, name, "flow")) return .flow;`.
     `accessOn` then returns `global` for them and `accessMatches` already lets the two generic names through.
   - `syscall.zig` `lower`: replace the E0512 with `return @import("access.zig").access(s, b, name, args, src);`.
   - `access.zig` `accessCall`: also accept `.call_sys` whose name is `potential` or `flow`: return `.{ .name = name, .args = vir.list(Inst.Ref, sys.args) }`.
   - `contrib.zig` `contribute`: replace the two `!= .call` / `!= .str_ref` tests by one call:
     `const ac = (try access.accessCall(s, b.unit, x.lhs)) orelse return s.fail(.E0408, file, src, "", .{});` then use `ac.name`, `ac.args`.
     A left side that is a `.call` of a non-access name stays E0408.
   Old oracle: `src/analog/branch.zig` `generic_potential`/`generic_flow`, `checkAccessMatch` (the generic names skip only the name match).
2. *A discipline that binds no nature for the half read.* `access.zig` `accessMatches` returns true early:
   `if (pair[0].len == 0 and pair[1].len == 0) return true;` ("judged nowhere"). The old rule (`branch.zig` `checkAccessMatch`):
   `want = the discipline's access name for this half; if (want.len == 0)` -> E0501 "`{s}` is not an access function of `{s}`".
   Edit: delete that early return; after `const want = pair[@backingInt(a)];` add `if (want.len == 0) { E0501; return false; }`
   before the name comparison. Clears `discrete_disciplines`, `literal_logic_discipline`, `natureless_net_behavioral`,
   `contribution_to_discrete_net_rejected`, `port_access_wrong_discipline_rejected` (its `I(<p>)` goes through `portFlow`: add the
   same `accessMatches(s, b, name, .flow, p, src)` call there before the E0507 test).
3. *A net that never became a node* (a discrete net, a net with no discipline). `access.zig` `terminalBind` (`.decl_ref` arm) and
   `nodeOf` (the `else` of the bind switch) raise E0512 "an access of a name with no node". Edit, one private helper in `access.zig`:
   ```zig
   /// The diagnostic for an access of declaration `first`, which is no node: E0337 for a net no
   /// discipline reaches, E0501 for one whose discipline is discrete or binds no such nature.
   fn failNoNode(s: *Sema, unit: *const Sema.Unit, first: Inst.Index, name: []const u8, src: Inst.Ref) Allocator.Error!void
   ```
   `net.netDiscipline(s, unit, first)` empty -> E0337 "`{s}` has no discipline, so `{s}` names nothing on it"; else E0501
   "`{s}` is not an access function of `{s}`". It needs the access name: thread `name` into `nodeOf`/`terminalBind`
   (they are private; `target`, `portOf` and `nodeOf` are the callers). A declaration that is a `.variable` or `.param` keeps E0512's
   replacement E0501 as well (the old `branchOf` reports E0501 for any non-net). The `.field` arm with `hit != .bind`:
   E0901 "`{s}` names no net in the elaborated design" (clears C14's `hierarchical_reference_to_a_variable_rejected`; it is counted there).
   Clears `domainless_net_behavioral`, `reject_5_5_1_probe_of_discrete_net`, `wire_without_discipline_in_analog_rejected`,
   `probe_of_a_discrete_net_in_digital_rejected` (HYPOTHESIS for the last: its `r = V(dn)` is in an `always` block; the digital
   route must reach the same check. Settle: after the edit, `vera-next --lint ams/ch07/probe_of_a_discrete_net_in_digital_rejected.va`;
   if clean, the rule belongs in `src/Sema/discrete_check.zig`'s walk of digital bodies: a `call` of an access name there whose
   argument is a discrete net -> E0501).
4. *A module name hides the access function (§5.5.1).* `src/Sema/expr.zig` `callExpr`, arm `.decl_ref`:
   `if (tag(f) != .function) return refuse(s, b, src, "a call of a name that is no function");`. Edit: before the refuse,
   `if (try access.accessOf(s, b, vir.string(decl.nameOf(vir, f)))) |_|` -> E0501 "`{s}` is not an access function here: this module declares `{s}`, which hides it (§5.5.1)".
   The same test in `contrib.zig` `contribute` when the callee is a `.decl_ref` (E0501, not E0408).
5. *An access name no discipline binds (`Q` of nature `Charge`).* `expr.zig` `callExpr`, arm `.str_ref`: `return refuse(s, b, src, name)` (E0512).
   The old side raises E0501 "`{s}`" for **every** unknown callee spelled like an access (`branch.zig` line 100: `access_kind.get(name) orelse E0501`)
   only on the access path; an unknown *function* is E0512. The distinction is the grammar: the old parser makes `name(net, ...)` a
   branch access when `name` is some nature's `access`. Edit: `access.zig` `loadDisciplines` also fills
   `Sema.nature_access: std.StringHashMapUnmanaged(void)` with the `access` attribute of every nature in `zcu.natures`
   (`natureAccess(s, name, 0)`); `callExpr`: `if (s.nature_access.contains(name))` -> E0501 "`{s}`", else today's E0512.
6. *The port's own discipline decides (§3.6.2, `child_wrong_*`, `local_discipline_accessors_across_hierarchy`).* A child's port
   is the parent's node; `accessMatches` reads `s.device.nodes.items(.discipline)[node]`, the node's (resolved) discipline. The old
   side judges an access of a module's own port against the discipline **that module declares for it** (`branch.zig`
   `portDiscipline` and `design.local_accesses`). Edit `accessMatches`: take the declaration too:
   `fn accessMatches(s, b, name, a, node, first: ?Inst.Index, owner: *const Sema.Unit, src)`; `dname` is
   `net.netDiscipline(s, owner, first.?)` when `first != null` and that is non-empty, else the node's. `terminalBind` already
   returns the bind and its unit: return the canonical declaration as a third field and pass it through `nodeOf` to `target`.
7. *E0337 inside a parameter default* (`parameter real gain = 2.0 * V(p, n) + 1.0;`, `p` with no discipline): `param.zig`
   `declare` raises E0363 from `param_check.stateRead` and stops. Edit: when `stateRead` reports an access call, also run
   `access.target(s, &blk, name, args, src)` with a scratch `Block{ .parent = null, .unit = unit }` and discard the result (its
   E0337/E0501 are the old side's second code). `untyped_child_port_behavioral_use_rejected` (`analog I(c) <+ V(c);` in a child whose
   port `c` has no discipline, connected to an `electrical` net): cleared by item 6 (the child's own declaration has no discipline -> E0337;
   `netDiscipline` empty **and** `first` is a port of `owner` -> E0337 "`{s}` is a port of `{s}` with no discipline, so `{s}` names nothing on it").
8. *A net declared `ground g; electrical g;` (ground first) gets no node.* VERIFIED by probe: that order raises E0512 "an access of a
   name with no node", the reverse order compiles. `src/Sema/discrete.zig` `continuous(s, unit, d)` reads
   `decl.payloadOf(unit.vir, Inst.Net, d).discipline` of the **first** declaration only; `ground g;` has none, so the net is taken
   for discrete and never declared. Edit: `continuous` becomes
   `return s.zcu.continuousDiscipline(s.zcu.intern_pool.stringToSlice(try net.netDiscipline(s, unit, d)));` (`net.zig` `netDiscipline`
   walks the whole `prev` chain and the `default_discipline` in force). Check `netDiscipline`'s return type (`InternPool.String`) and
   that `.empty` maps to `""`.

**Red first.** `expectTables` for 1: `"module m(p, n); inout p, n; electrical p, n; analog flow(p, n) <+ potential(p, n) / 1e3; endmodule"`
gives the same rows as the `I`/`V` spelling (copy the expected text from the existing resistor test). `expectCode`: 2
`discipline dd; domain discrete; enddiscipline module m(p); inout p; electrical p; dd n; analog begin V(n) <+ 0.0; I(p) <+ V(p); end endmodule` (.E0501);
3 `wire w; analog I(p) <+ V(w);` (.E0337); 4 `parameter real V = 1.0; analog I(p) <+ V(p);` (.E0501); 5 `analog I(p) <+ Q(p);` (.E0501) and
`analog I(p) <+ foo(p);` stays .E0512; 8 `ground g; electrical g; analog I(p) <+ V(p, g);` via `expectTables`.
Planted fault: item 2, restore the early `return true` (test 2 red); item 8, read the first declaration again (test 8 red).

**Commands.** `test-sema`; `diff-lower -Dlower-dump='access_name_shadow|13b_generic|generic_access|one_unnamed_branch|parameter_V_with_generic|discrete_disciplines|literal_logic|unbound_nature_charge|domainless_net|natureless_net|port_access_wrong_discipline|contribution_to_discrete_net|reject_5_5_1|probe_of_a_discrete_net|child_wrong|local_discipline_accessors|constant_expression_reads_a_probe|untyped_child_port|wire_without_discipline|noise_generator_without_branch'`.
After the codes agree, the generic-access fixtures reach the table and value checks for the first time: read the dump.

**Traps.** Item 2 removes an exemption every fixture has lived with: run the whole `diff-lower`, not only the dump, and report any
new `FAIL ... codes: old {}, new E0501`: that is a discipline the old side does not judge (`self.out.disciplines.get(dname) orelse return`
in the old code: a discipline with no entry in the old table). If one appears, the entry rule is in `src/analog/discipline.zig`
(which disciplines get an `out.disciplines` row); mirror it rather than restoring the blanket return.
Item 8 changes which nets are discrete for **every** mixed fixture: a net whose first declaration is a bare `wire`/`ground` and whose
later declaration gives a continuous discipline becomes a node. Expected: only fixes. `discrete.zig` is shared with C9, C10, C11, C12: C7's item 8 lands first.
`access.zig` is shared with C6, C13, C14: order C7 -> C6 -> C13 -> C14.

---

### C9. Discrete, `wreal` and variable ports read by an analog block (10 lower, 10 comp; size L; depends on: C7 item 8; plan lower-numbers' LN4(a) and LN5)

**Lines.** ams/annex_a `output_variable_port_written`; ams/annex_c `real_value_port_accepted`; ams/ch03
`mixed_port_with_connect_statement`, `wreal_wire_port_merge`; ams/ch06 `real_valued_wreal_port`,
`digital_port_expression_actual` (also needs the `V(w)` of an expression-connected net, below); ams/ch07
`analog_signal_is_never_segmented`, `connect_module_manually_inserted`, `merged_groups_per_connect_module`,
`split_segments_keep_own_state`. All: new E0315 "a net or branch is not a value" where the old side lowers.

**Root cause (VERIFIED by reading `src/Sema/discrete.zig`).** `mark` finds the digital-owned values an analog block reads and
`declare` gives each a host-written card row (`Bind.param`). Three tests look at the declaration's **first** instruction and only
accept `.net` or `.variable`: `analogReads` (`.variable, .net => try out.put(...)`), `mark`
(`if (tag == .net and !try continuous(...)) try owned.append(...)`) and `isMixed` (the same two loops). A port's first instruction is
its `.io` direction (`input wreal p;`, or `input p; ... logic p;`), so a discrete port is never a discrete read; `net.zig` `ports`
(root) or `portbind.zig` `bindChild` (child) binds it as a node; `expr.zig` `bindValue` then raises E0315.

**The edit.**
1. `discrete.zig`: one private predicate replaces the three tag tests:
   ```zig
   /// Whether declaration `d` (its first instruction) is a value of the discrete domain: a
   /// variable, a `wreal`, or a net or port whose discipline is not continuous (§7.2, §3.7).
   fn discreteDecl(s: *Sema, unit: *const Unit, d: Inst.Index) Allocator.Error!bool
   ```
   `.variable` -> true; `.net`, `.io` -> `isWreal(unit, d) or !try continuous(s, unit, d)` where `isWreal` walks the chain
   (`for (vir.body(unit.module.body)) |i| if (decl.canonical(vir, i) == d)`: a `.net` with `Inst.Net.flags.net == .wreal`, or an
   `.io` with `Inst.Io.flags.net == .wreal`) and a variable port is an `.io` with `Inst.Io.flags.storage != .none` (-> true); and
   `continuous` is C7's chain-walking form; a port (`.io`) with **no** discipline and no `wreal`/variable declaration is **not**
   discrete here unless a digital process writes it (then it is already in `owned`).
   `analogReads`: `.variable, .net, .io => try out.put(s.arena, d, {})`. `mark` and `isMixed`: use `discreteDecl`.
2. `discrete.zig` `declare`: the type switch's `else => .integer` arm (a port) becomes: real when `isWreal` or a `.variable`
   declaration of storage `real`/`realtime` is in the chain, else integer. A **child's** discrete port does not get a row of its own
   when its connection names a parent value that already has one. Before appending the row:
   ```zig
   if (unit.prefix.len != 0) if (try parentRow(s, unit, d)) |row| { try unit.binds.put(s.arena, d, .{ .param = row }); continue; }
   ```
   `fn parentRow(s, unit, d) Allocator.Error!?Air.Device.Param.Index`: find `d` among the unit's header ports
   (`zcu.instances.items(.ports)[unit.instance]` -> `zcu.ports.items(.formal/.actual)`, as `portbind.bindChildren` does); the actual is a
   `.decl_ref` in the parent's Vir; the parent unit's `binds.get(canonical)` is `.param` -> that row. (Units are declared in preorder,
   so the parent's rows exist.) Any other actual (an expression, `.none`) falls through to the child's own row, named
   `<prefix><port>` as today. Old oracle: `src/elab/ports.zig` `bindNet` (the port is renamed onto the parent's net) and the function
   above it at lines 125-145 (an `input` of a discrete discipline connected to an expression gets a net `<path><port>` and a
   continuous assignment from the expression).
3. `src/Sema/net.zig` `ports` (the root's header): skip a port that is in `unit.discrete`
   (`if (std.mem.findScalar(Inst.Index, unit.discrete.items, first) != null) continue;`, the test `nets` already makes), so a discrete
   port is not also a `node ... port` row. `s.device.num_ports` then counts analog ports only, as the old `lw.num_ports` does.
4. `src/Sema/portbind.zig` `bindChild`: plan lower-numbers' **LN4(a)** already makes a child port whose connection is a parent
   variable or a digital-owned parent value return **unbound** (no node `u.p`). This card adds the other half in the same function,
   first line after `portDecl`: `if (std.mem.findScalar(Inst.Index, unit.discrete.items, first) != null) return;` (a port the child
   itself reads as a discrete value is bound by `discrete.declare`, step 2, whatever its connection). Do not repeat LN4(a)'s edit;
   if LN4 has not landed, land it first.
5. `digital_port_expression_actual` also raises E0512 at `V(out) <+ V(w);` where `w` is a parent net connected to a child's
   discrete port through an expression: HYPOTHESIS that after 1-4 `w` is an ordinary node. Settle with the dump.

**Row order (the tables check).** `discrete.declare` appends after every parameter of every unit (`decl.run`:
`for units: param.declare` then `for units: discrete.declare`): unchanged. Within a unit the order is `unit.discrete`'s: continuous
assignment targets, then process writes, then discrete nets and ports read by name (`mark`). The old order is
`src/analog/discrete_input.zig` `declareDiscreteInputs`' `owned_names` (assign targets, process writes, task writes, switch terminals,
analog-read discrete nets, then every `wreal` net). HYPOTHESIS that a read-only discrete **port** sorts with the analog-read nets;
settle with the dump of `real_value_port_accepted` (old rows vs new rows are both printed).

**Red first.** `expectTables`: `"module top(out); output out; voltage out; wreal w; assign w = 0.375; kid u(w, out); endmodule module kid(p, out); input wreal p; output out; voltage out; analog V(out) <+ p; endmodule"`
-> one `node out`, one `param w` row, no `param u.p`, one potential contribution. `expectTables` for a root
`output integer o; initial o = -7; ... analog ... o ...`. Planted fault: drop step 4's early return (a `node u.p` row appears).

**Commands.** `test-sema`; `diff-lower -Dlower-dump='output_variable_port_written|real_value_port_accepted|mixed_port_with_connect_statement|wreal_wire_port_merge|real_valued_wreal_port|digital_port_expression_actual|analog_signal_is_never_segmented|connect_module_manually_inserted|merged_groups_per_connect_module|split_segments_keep_own_state'`;
`diff-digital-exe` and `diff-sim` (the digital half reads `Analysis.mixed` and the same rows) on a slot each.

**Traps.** Several of these fixtures also use `(cm == 1'b1)` (two-state `==` on a discrete port: fine) and three use connect
modules: they may next fail on C10 (`===`) or C12 (gate bridges); a fixture that still differs after C9 keeps its line with the new
printed reason. `discrete.zig` `mark`/`declare` are also edited by C10, C11: order C9 -> C10 -> C11.
The digital lowering (`src/Sema/digital/*.zig`) reads module ports itself; it must not be changed here.

---

### C10. §7.3.2 four-state comparison and the `<name>__xz` row (15 lower, 15 comp; size L; depends on: C2, C9; plan lower-numbers' LN5; absorbs its LN12)

**Lines.** 14 `codes` lines: ams/annex_c `xz_in_the_mixed_signal_context`; ams/ch02 `xz_digit_width_and_padding`; ams/ch07
`a2d_case_equality_over_x_and_z`, `a2d_case_statement_four_state_labels`, `a2d_example_undriven_dnet_equality_rejected`
(old E0130; new E0130+E0315), `a2d_example_undriven_dnet_reads_z`, `x_case_equality_compared`, `x_case_equality_input_net`,
`xz_case_statement_compared`, `xz_casex_statement_compared`, `xz_casez_statement_compared` (codes equal today; the
`d__xz` row is missing), `xz_four_state_input_compared`, `xz_ordinary_equality_rejected` (old E0130; new E0130+E0315),
`z_case_inequality_compared`. One `tables` line, taken over from plan lower-numbers (its LN12, which that plan no longer
implements): ams/ch07 `receiver_reads_loaded_analog_state` (`tables row 3: old param node__loaded_state_bridge__ddiscrete.drive__xz integer = 0`).

**Root cause (VERIFIED).** `src/Sema/expr.zig` `binary`, arm `.lt ... .case_neq`: `===`/`!==` lower as `==`/`!=`; a real operand
is E0369; an x/z literal goes through `bigInt`, whose `eval.Env` returns null for an x/z digit -> E0130. `src/Sema/case.zig`
`caseFrom` compares a label with `==`, except a `casez`/`casex` label with x/z digits against a **two-state** subject, which its
private `wild` already masks correctly (so `xz_casex/casez_statement_compared` raise no code today). No `<name>__xz` row exists
anywhere under `src/Sema`. The four fixtures with E0315 read a discrete **port** (C9).
`receiver_reads_loaded_analog_state`: a connect module's `reg drive`, written by an `always`, is read by its analog block only as
`drive === 1'b1` (no x/z literal at all). Fresh `--emit-zig`: old `Model` fields `<bridge>.drive`, `<bridge>.drive__xz`; new
`<bridge>.drive` only.

**Old design (the oracle): `src/analog/expr_case.zig` (112 lines), `src/analog/discrete_mark.zig` `Reads` (`caseOperand`, `fourStateOnly`), `src/analog/discrete_input.zig` (the last block of `declareDiscreteInputs`).**
A four-state operand is two integers, `Planes{ value, unknown }` (IEEE 1364 §5.1.8: z is value 0 / unknown 1, x is 1 / 1):
- an x/z literal of width <= 63: `value` = its 0/1 bits with each x bit set and each z bit clear, `unknown` = the mask of x and z bits
  (a wider one keeps E0130);
- a digital input that is not real and **all of whose unguarded analog reads** are an operand of `===`/`!==` or the subject of a
  `case`/`casex`/`casez` (`fourStateOnly`: the count of such reads equals the count of all its reads by name, and is not zero):
  `value` = its card row, `unknown` = a second card row `<name>__xz` (integer, default 0, not local), declared right after the
  name's own row (and after its `__w<k>` word rows, C18). An x or z in it is then a value, not §7.3.2's error;
- anything else is two-state: `value` = its integer value, `unknown` = 0; a real there is E0369 (as today).
`a === b` when either side is four-state = `(a.value == b.value) && (a.unknown == b.unknown)`; `!==` is its `lognot`.
When neither is four-state, the ordinary `==` path (today's code).
`case` item match = `===`. `casez`: `dont_care = (a.unknown & ~a.value) | (b.unknown & ~b.value)`; `casex`:
`dont_care = a.unknown | b.unknown`; match = `((a.value ^ b.value) | (a.unknown ^ b.unknown)) & ~dont_care == 0`.
`==` (not `===`) against an x/z literal stays E0130 (`xz_ordinary_equality_rejected`, `a2d_example_undriven_dnet_equality_rejected`: old E0130 only).
Row order, VERIFIED with the old binary (`vera --emit-zig`, 2026-12-03) on a two-module design (root: `parameter g`, `reg q` read
only as `q === 1'b1`, `integer n` read under `@(posedge c1)` and outside it; child `u`: `parameter h`, `integer m` read only under
`@(posedge c2)`): `g, u.h, __d2a0, __d2a1, __d2a2, n__1b, n, q, q__xz, u.m__1b`.

**The edit.**
1. New file `src/Sema/case_eq.zig` (register it where `src/sema.zig` or `Sema.zig` lists its files, as `case.zig` is):
   ```zig
   pub const Planes = struct { value: Air.Inst.Ref, unknown: Air.Inst.Ref };
   pub const Kind = @FieldType(@FieldType(Inst.Case, "flags"), "kind"); // case, casex, casez
   /// The planes of Vir operand `r` when it is four-state, else null.
   pub fn fourState(s: *Sema, b: *Block, r: Inst.Ref) Allocator.Error!?Planes
   /// `l === r` as an integer 0/1 when either side is four-state, else null (the caller lowers `==`).
   pub fn equality(s: *Sema, b: *Block, l: Inst.Ref, r: Inst.Ref, src: Inst.Ref) Allocator.Error!?Air.Inst.Ref
   /// One `case`/`casez`/`casex` item: `subject` is the subject's planes (a two-state subject: its integer value and a
   /// zero unknown plane), `four` whether the subject is four-state. Null when `label` has no x/z digit and `!four`,
   /// and for a `casez`/`casex` label against a two-state subject (`case.zig`'s `wild` already matches those).
   pub fn match(s: *Sema, b: *Block, kind: Kind, subject: Planes, four: bool, label: Inst.Ref, src: Inst.Ref) Allocator.Error!?Air.Inst.Ref
   ```
   `fourState`: (a) a `.big_int` (`Inst.BigInt{ size: u32, flags: { signed, radix: u8 }, digits: String }`) whose digits hold
   `x`, `z` or `?` (the test `genfor.zig` `hasUnknown` makes) and whose `size` is <= 63: build the two i64 planes from the digit
   string and `flags.radix` (2, 8, 16: each digit is 1, 3 or 4 bits; a decimal x/z literal is all-x or all-z over `size` bits;
   `?` is z; a `size` wider than the digits pads with the leftmost digit when it is x or z, else with 0: IEEE 1364 §3.5.1) and
   intern both with `decl.intern`. (b) a `.decl_ref` whose `decl.canonical` declaration is a key of `b.unit.xz` (step 4):
   `value = s.param_args.items[<the name's own row>].ref` (the bind is `.param`: `b.unit.binds.get(d).?.param`),
   `unknown = s.param_args.items[@backingInt(b.unit.xz.get(d).?)].ref`; assert the row is not `discrete.xz_pending`. Else null.
   A two-state side: `expr.lower`; real -> E0369 (today's message) and a zero; else `expr.coerce(s, b, v, .integer)`, unknown `.zero`.
   Combine with `expr.binOp(s, b, .ieq, ...)`, `.logand`, `.bitand`, `.bitor`, `.bitxor` and `expr.unOp(s, b, .bitnot, ...)`
   (constants fold in `binOp`, so a two-state value against an x/z literal folds to 0).
2. `src/Sema/expr.zig` `binary`: `if (tag == .case_eq or tag == .case_neq) if (try case_eq.equality(s, b, bin.lhs, bin.rhs, src)) |eq| return .{ .ref = if (tag == .case_eq) eq else try unOp(s, b, .lognot, eq), .ty = .integer };`
   **before** `lower(bin.lhs)`/`lower(bin.rhs)` run (they would raise E0130 on the literal). C2's row g splits `binary` into a
   left-spine driver and `binaryOf`: make this test the driver's first statement for these two tags (a `===` node is then lowered
   by `equality` alone, never pushed on the spine stack).
3. `src/Sema/case.zig`: `lower`: after `const subject = try expr.lower(s, b, x.operand);` add
   `const four = try case_eq.fourState(s, b, x.operand);` and pass to `caseFrom` (new parameter) the planes
   `four orelse Planes{ .value = <subject coerced to integer, when it is not real>, .unknown = .fromIntern(.zero) }` and
   `four != null`. `caseFrom`, first statement of the label loop:
   `if (subject.ty != .real) if (try case_eq.match(s, b, kind, planes, is_four, label, src)) |eq| { hit = if (hit) |h| try expr.binOp(s, b, .logor, h, eq) else eq; continue; }`.
   The existing `wild` branch and the `==` path stay for what `match` returns null on. `src` is the `case` statement's ref
   (`lower` has no `src` today: pass `x.operand` as the diagnostic site).
4. `src/Sema/discrete.zig` (the shape plan lower-numbers' LN5 leaves: `mark` fills `unit.discrete` in per-kind runs,
   `declare(s, unit, kind)` declares one run, `decl.run` calls `for kinds: for units`):
   - `analogReads`' `out` becomes `*std.AutoArrayHashMapUnmanaged(Inst.Index, ReadCount)` with
     `const ReadCount = struct { n: u32 = 0, xz: u32 = 0 };` (8 bytes): at a `.decl_ref` of a `.variable`/`.net` (`.io` after C9)
     `n += 1` (each `decl_ref` instruction is visited once: the `seen` set); at a `.case_eq`/`.case_neq`, for each of
     `Inst.Bin.lhs`/`.rhs` that is itself a `.decl_ref` instruction, `xz += 1` on its declaration; at a `.case`, the same for
     `Inst.Case.operand`. Both callers (`mark`'s `Reads`, `isMixed`) only ask `contains`/`keys` otherwise.
   - `src/Sema.zig` `Unit`: `xz: std.AutoHashMapUnmanaged(Inst.Index, Air.Device.Param.Index) = .empty` ("§7.3.2 the digital
     inputs read four-state only, each to its `<name>__xz` row; `discrete.xz_pending` until `declare` makes the row").
     `pub const xz_pending: Air.Device.Param.Index = @fromBackingInt(std.math.maxInt(u32));` in `discrete.zig`.
     `mark`, after the reads are known: for each declaration of `unit.discrete` with `n != 0 and n == xz`:
     `try unit.xz.put(s.arena, d, xz_pending)`.
   - `declare`: factor its row-append block (the `s.device.params.append(...)` with `.local = false`, the type's zero default,
     no ranges, `.derive = .none`; the `arg` instruction; `s.setSrc`; `s.prologue.append`; `s.param_args.append`) into
     `fn addRow(s: *Sema, unit: *Unit, src: Inst.Index, name: []const u8, ty: Air.Device.Param.Type) Allocator.Error!Air.Device.Param.Index`
     (`name` is the whole row name; it asserts `s.param_args.items.len == s.device.params.len` on exit). `declare` calls it for
     the name's own row (`<prefix><name>`), binds `.{ .param = row }` as today, then
     `if (ty == .integer) if (unit.xz.getPtr(d)) |p| p.* = try addRow(s, unit, d, <prefix><name> ++ "__xz", .integer);`
     and for a real one `_ = unit.xz.remove(d)` (the old `!real` test). C11 and C18 reuse `addRow`.

**Red first** (`src/Sema/lower_test.zig`). `expectTables`: mixed module
`reg d; initial d = 1'bx; always #1 d = ~d; real r; analog begin r = (d === 1'bx) ? 1.0 : 0.0; I(p) <+ r; end` -> param rows `d`, `d__xz` in
that order. The absorbed fixture's shape: `reg drive; initial drive = 0; always #1 drive = ~drive; analog I(p) <+ (V(p) - ((drive === 1'b1) ? 2.0 : 0.0))/1000.0;`
-> rows `drive`, `drive__xz`; value test with the file's `Out` helper: `drive = 1, drive__xz = 0` takes the 2.0 arm,
`drive = 1, drive__xz = 1` (an x) takes the 0.0 arm. A name read both ways (`q === 1'b1` and `q * 1.0`) -> a `q` row and **no**
`q__xz`. `expectCode` for `(d == 1'bx)` (.E0130, unchanged). A `casez` test: label `1'b?` matches any `d`; a `case` test with labels
`1'bx`, `1'bz` raises no code. Planted faults: drop the `same_unknown` conjunct (the x value test goes red); count `.case_eq`
only and not `.case_neq` (a `d !== 1'bz` module loses its `__xz` row).

**Commands.** `test-sema`; `diff-lower -Dlower-filter='xz_|a2d_case|a2d_example|x_case_equality|z_case_inequality|receiver_reads_loaded_analog_state' -Dlower-why=true`
(15 lines; the four that read a discrete port also need C9); the whole `diff-lower` once (the read counts touch every mixed
design: no agreeing fixture may gain a row); `diff-digital-exe`. Lists: `lower.xfail` only.

**Traps.** A discrete input read both ways gets **no** `__xz` row and compares two-state (the old comment: "A name also read any
other way keeps the x/z error at every solve"). Reads inside a D2A event body (C11) count in neither total: C11's site walk keeps
`analogReads` out of such a body, so nothing here changes then; C11 also adds `if (b.in_d2a) return null;` to `fourState`'s
`.decl_ref` arm (old `in_d2a_body`). `ams/ch09 clog2_*` and the digital route also parse x/z literals: `eval.zig`'s refusal of an
x/z `big_int` stays for every other context. `src/Sema/format.zig` `declSize` (plan lower-numbers' LN8 edits it) needs nothing
here: a plane row is never a display operand. The host must write the plane row; if the mixed runner of the new driver does not
know `__xz`, `receiver_reads_loaded_analog_state`'s comp line (`exit status old 0, new 1`) stays: report it to plan `digital`.
`discrete.zig` `mark`/`declare`: after LN5 and C9, before C11 and C18.

---

### C11. §7.3.4 explicit D2A event sites (11 lower, 11 comp; size L; depends on: C2, C10 (and C9 for file order); plan lower-numbers' LN5; absorbs its LN11)

**Lines.** 10 `codes` lines: ams/ch07 `bare_signal_change_event_in_analog`, `comparator_dac_feedback`,
`explicit_d2a_per_delta_cycle`, `glitch_absorbed_at_one_tick`, `unit_delay_tick_alignment`, `zero_delay_d2a_roundtrip` (new E0706),
`explicit_d2a_reads_post_active`, `guarded_d2a_holds`, `posedge_in_an_analog_event_control` (new E0704),
`contribution_under_a_digital_event_rejected` (old E0406, new E0704). One `tables` line, taken over from plan lower-numbers (its
LN11, which that plan no longer implements): ams/ch07 `named_event_from_digital_reaches_analog`
(`tables row 1: old param __d2a0 integer = 0`).

**Root cause (VERIFIED).** `src/Sema/control.zig` `eventExpr`: `.posedge, .negedge` are E0704; a `.decl_ref` that is not a named
event is E0706; a named event is read as its analog flag whatever triggers it. No `__d2a` anywhere under `src/Sema`.
Syntax 7-2 lets an analog event control name a digital value: `@(d)`, `@(posedge clk)`, `@(negedge clk)`, and a named event a
digital process triggers. In `named_event_from_digital_reaches_analog`, `event dig_event;` is triggered by an `initial`
(`#10 -> dig_event;`) and the analog block waits `@(dig_event) n = n + 1;`: fresh `--emit-zig`: the old `Model` has `__d2a0`, the
new one no field, and the new `n` never counts. In the ten `codes` fixtures every term names a `reg` or `integer` an
`initial`/`always` writes.

**Old design (oracle): `src/analog/discrete_mark.zig` `Reads.stmt`/`eventTerms`/`expr`, `src/analog/context.zig` `d2aTerm` and `EventRefs` (`triggers_only`), `src/analog/discrete_input.zig` (the `reads.sites` loop and the `owned_names` loop), `src/analog/event.zig` `lowerEventExpr` (its first statement), `src/ir/Lowered.zig` `DiscreteEvent`, `discrete_snaps`.**
- A term of an analog event control (an `or` list is searched term by term) is a **D2A site** when it is `posedge d`, `negedge d`
  or a bare `d`, and `d` is in the module's *digital set*: every digital-owned value (a continuous assignment's target, a
  process's or task's write, a switch terminal, a discrete net the analog block reads, a `wreal`: before any "is it read" filter)
  and every named event an `initial`/`always` triggers (`-> e`).
- Sites are numbered over the **whole flattened design**, in the order its analog blocks are lowered (children before the root),
  source order inside a block. Site `k` is a card row `__d2a<k>`: **no instance prefix**, integer, not local, default 0. All
  `__d2a` rows come after every parameter of every instance and before every digital input row. The host sets the row nonzero
  for the solve at the tick the event occurred; the term's value is the row's value.
- The statement a site guards is a *guarded* context: a digital value read there is read from its region-1b snapshot, a second
  card row `<prefix><name>__1b` of the value's type (old `ir.names.snapField`), declared just **before** the value's own row.
  A guarded read is not an ordinary read: a value read only under a guard has the snapshot row and no row of its own; the
  site's own term (`clk` in `@(posedge clk)`) is not a read at all.
- A contribution in the body is E0406 (already so: `contrib.zig` `contribute` tests `b.in_event`).
VERIFIED with the old binary on the two-module design of C10's row-order note: rows
`g, u.h, __d2a0, __d2a1, __d2a2, n__1b, n, q, q__xz, u.m__1b`; in the device text `__d2a0` selects the **child's**
`@(posedge c2)` body and `__d2a1`, `__d2a2` the root's `@(posedge c1)`, `@(negedge c1)` in source order; `c1`, `c2` have no row.
So the sites follow the lowering order (child first) while the value rows follow the unit order (root first).

**The edit.**
1. `src/Sema.zig`:
   - `d2a_sites: std.AutoArrayHashMapUnmanaged(D2aKey, Air.Device.Param.Index) = .empty` with
     `pub const D2aKey = struct { instance: Zcu.Instance.Index, term: Inst.Index };` and `comptime { assert(@sizeOf(D2aKey) == 8); }`
     (one row per site; written by `discrete.sites`, read by `control.eventExpr`/`discrete.hasSite`; an array hash map, so its
     count is the next site number).
   - `Unit`: `owned: std.AutoHashMapUnmanaged(Inst.Index, void) = .empty` (the unit's digital set), `d2a_terms: std.ArrayList(Inst.Index) = .empty`
     (its site terms in source order), `guarded: std.AutoHashMapUnmanaged(Inst.Index, bool) = .empty` (a declaration read inside
     a D2A body, to whether it is also read outside one), `snaps: std.AutoHashMapUnmanaged(Inst.Index, Air.Device.Param.Index) = .empty`
     (a guarded value to its `__1b` row). `mark` writes the first three, `declare` the last.
   - `Block`: `in_d2a: bool = false` ("inside a statement a D2A site guards"), added to `Block.child`'s field list.
2. `src/Sema/discrete.zig` `mark` (after LN5's per-kind owned lists are computed, before the reads):
   a. `unit.owned`: every declaration of every kind's owned list, unfiltered, plus the digitally triggered events: a private
      visitor `Triggers` through `decl.eachItem`: for an `.initial`/`.always` item walk its body with the nested-body recursion
      `writes` uses (bound `depth_max`); a `.trigger` instruction (`un_node`; `lib/std/vams/AstGen/stmt.zig` lowers `-> e` to it)
      whose operand's `base(vir, operand)` is an `.event` declaration puts that declaration.
   b. The site walk, a private visitor `Sites` through `decl.eachItem` for `.analog`/`.analog_initial` items, calling
      `fn siteWalk(s: *Sema, unit: *Unit, body: Vir.Body, skip: *std.AutoHashMapUnmanaged(Inst.Index, void), depth: u32) Allocator.Error!void`:
      the instructions of `body` **in order**; `.block`, `.condbr` (then, else), `.case` (arms in order), `.loop`, `.repeat`
      recurse into their bodies (`depth + 1`, return past `depth_max`); an `.event_wait` `x`: split `x.event` at `.event_or`
      (`Inst.Bin`, left before right, an explicit stack bounded by 4096 terms); for a term `t`: `o` is
      `un_node.operand` when `t` is `.posedge`/`.negedge`, else `t`; when `o` is a `.decl_ref` whose `decl.canonical`
      declaration is in `unit.owned`: a site: append `t` to `unit.d2a_terms` unless it is already there
      (`// ponytail: one site per Vir term per instance; an analog block a loop generate unrolls shares its sites across iterations, where the old flattener has one per copy. Key the site on (term, gen_iter) when a fixture needs it.`),
      and put `t` and `o` in `skip`. When the wait has a site: put the wait's own instruction in `skip`, and collect its body
      with `fn guardedReads(unit: *Unit, arena: Allocator, body: Vir.Body, depth: u32) Allocator.Error!void`: every `.decl_ref`
      instruction of the body and of its nested bodies whose declaration is a `.variable`, `.net` or `.io`:
      `unit.guarded.put(arena, d, false)`. (A Vir body lists its statements' operand instructions too, so walking the body lists
      reaches every read.)
   c. `Reads` and `analogReads` take `skip: *const std.AutoHashMapUnmanaged(Inst.Index, void)`: an instruction in `skip` is not
      a read (`continue` at the top of the loop), except an `.event_wait` in `skip`: its operands (the event expression, whose
      non-site terms are ordinary reads) are still pushed, its **body is not**. `isMixed` passes an empty map.
   d. After the reads: for each key `d` of `unit.guarded`, set its value to `reads.contains(d)`. LN5's per-kind filter
      ("the declaration is in `reads`") becomes "in `reads` or in `unit.guarded`", so a value read only under a guard keeps its
      place in `unit.discrete`; a discrete net read only under a guard joins the `.read` kind's run as an unguarded one does.
3. `src/Sema/discrete.zig`, new:
   ```zig
   /// §7.3.4 the `__d2a<k>` rows: every unit's site terms, units in lowering order, numbered over the design.
   pub fn sites(s: *Sema, order: []const *Unit) Allocator.Error!void
   /// Whether a term of event expression `event` is a D2A site of `unit`.
   pub fn hasSite(s: *const Sema, unit: *const Unit, event: Inst.Ref) bool
   ```
   `sites`: `for (order) |u| for (u.d2a_terms.items) |t| { const k = s.d2a_sites.count(); const row = try addRow(s, u, t, try std.fmt.allocPrint(s.arena, "__d2a{d}", .{k}), .integer); try s.d2a_sites.put(s.arena, .{ .instance = u.instance, .term = t }, row); }`
   (`addRow` is C10's; the name carries no prefix). `hasSite`: split at `.event_or` as in 2b, `s.d2a_sites.contains(...)`.
4. `src/Sema/decl.zig` `run`: build the lowering order once, `order: []*Unit` in `s.arena`: the non-root units whose
   `zcu.instances.items(.src)` is not `.none` in `s.units` order, then the other non-root units (the inserted connect
   instances), then the root: the three loops at the end of `run` today. Replace those loops by
   `for (order) |u| try lowerUnit(s, &main, u, 0);`, and call `try discrete.sites(s, order);` right before the
   `discrete.declare` loops (after every unit's `param.declare`). Assert `order.len == s.units.items.len`.
5. `discrete.declare(s, unit, kind)`, per declaration `d` of the kind's run, after its type is known (the E0437 tests stay first):
   ```zig
   if (unit.guarded.get(d)) |also_plain| {
       const snap = try addRow(s, unit, d, <prefix><name> ++ "__1b", ty);
       try unit.snaps.put(s.arena, d, snap);
       if (!also_plain) { try unit.binds.put(s.arena, d, .{ .param = snap }); continue; } // read only under a guard: no row of its own
   }
   ```
   then the own row and C10's `__xz` row as before. Row order per name: `[__1b]`, name, `[__w<k>]` (C18), `[__xz]`.
6. `src/Sema/control.zig` `eventExpr`, first statement once `i` is known:
   `if (s.d2a_sites.get(.{ .instance = b.unit.instance, .term = i })) |row| return try expr.toBool(s, b, s.param_args.items[@backingInt(row)]);`
   The `.posedge, .negedge` arm keeps E0704 and the non-event `.decl_ref` keeps E0706 for a term that is no site.
   `eventWait`: `then_b.in_d2a = @import("discrete.zig").hasSite(s, b.unit, x.event);`.
7. `src/Sema/expr.zig` `declRef`, after `first` is computed:
   `if (b.in_d2a) if (b.unit.snaps.get(first)) |row| return s.param_args.items[@backingInt(row)];`
   (a value read only under a guard is bound to its snapshot row already, step 5).
8. `src/Sema/case_eq.zig` `fourState`, `.decl_ref` arm: `if (b.in_d2a) return null;`.

**Red first** (`src/Sema/lower_test.zig`; each fails today with E0704/E0706 or a missing row).
(1) The absorbed fixture's module: `event e; integer n; initial begin #10 -> e; end analog begin @(e) n = n + 1; I(p) <+ 1m * n; end`
-> exactly one param row, `__d2a0`, no code; with the `Out` helper: `__d2a0 = 1` adds 1 to `n`, `__d2a0 = 0` leaves it.
(2) `reg clk, d; initial begin clk = 0; d = 0; end always #1 clk = ~clk; real x; analog begin @(posedge clk) x = d; I(p) <+ x; end`
-> param rows `__d2a0`, `d__1b`; no `clk` row, no `d` row; no E0704.
(3) The two-module design of the VERIFIED note (root `top(p)`: `parameter real g = 1.0; reg c1, q; integer n; real x, z;`
`initial begin c1 = 0; n = 5; q = 0; end always #1 c1 = ~c1; kid u(p);`
`analog begin @(posedge c1) x = n; @(negedge c1) x = 2 * n; z = (q === 1'b1) ? g : 0.0; I(p) <+ x * 1e-3 + n * 1e-6 + z; end`;
`kid(a)`: `parameter real h = 2.0; reg c2; integer m; real y; initial begin c2 = 0; m = 3; end always #2 c2 = ~c2;`
`analog begin @(posedge c2) y = m; I(a) <+ y * 1e-3; end`) -> param rows, in order,
`g, u.h, __d2a0, __d2a1, __d2a2, n__1b, n, q, q__xz, u.m__1b`; and with only `__d2a0` set and `u.m__1b = 3` the child's `y`
becomes 3 while the root's `x` keeps its value.
(4) `@(posedge clk) I(p) <+ 1m;` -> `expectCode` .E0406, and E0704 is not among the codes.
Planted faults: number sites per unit (test 3 has two rows `__d2a0`); walk `s.units` order in `sites` (test 3's value
assertion: `__d2a0` then guards the root's body); read the live row under the guard (test 2 gains a `d` row).

**Commands.** `test-sema`;
`diff-lower -Dlower-filter='named_event_from_digital_reaches_analog|bare_signal_change|comparator_dac|explicit_d2a|glitch_absorbed|guarded_d2a|posedge_in_an_analog|unit_delay_tick|zero_delay_d2a|contribution_under_a_digital_event' -Dlower-why=true`
(11 lines), then the whole `diff-lower` once (step 2c changes which names count as read in a design with a digital event term;
none of those lowered before, so no agreeing fixture should move); `diff-digital-exe`, `diff-sim`. Lists: `lower.xfail` only.

**Traps.** The devices of these fixtures then need their host to set `__d2a<k>` and `<name>__1b`: `diff-codegen` draws every card
value, so both sides see the same flags; the mixed runner of the new driver is plan `digital`'s, so a comp line that is run output
(`named_event_from_digital_reaches_analog`: `t = ... dt = ...`) may stay: report it, do not fix it here. The held analysis
(`src/Sema/held.zig`) treats an `@(...)` body's writes as held: a D2A body is an event body like any other (`then_b.in_event = true`
stays). An element of an event array as a term (`@(ev[2])`) is not a site (`// ponytail:` scalar names only, as `d2aTerm`'s
`.ident` test). `decl.zig` `run` is also edited by plan lower-numbers' LN7a, LN3, LN5 (all before this card) and by C13, C14
(after). `control.zig` `eventExpr` was edited by C2 (rows e, f): the site test goes above them.

---

### C12. Connect modules on gate terminals; E0960, E0483 (12 lower, 12 comp; size M; depends on: plan lower-numbers' LN4(b), C9, C10)

**Lines.** ams/ch07 `gate_connect_bridge_drives_gate_input`, `gate_generated_connect_name_defparam`, `prim_connect_enable_gate`,
`prim_connect_gate_array`, `prim_connect_mos_switch`, `prim_connect_noutput_gate`, `prim_connect_pass_switch`, `prim_connect_pull`,
`prim_connect_unnamed`; ams/ch08 `default_discipline_primitive_bridge` (all: new E0512 "an access of a name with no node");
ams/ch03 `digital_primitive_on_mixed_net_rejected` (E0960); ams/ch08 `switch_terminal_is_a_variable_rejected` (E0483).
(The fresh old run also prints W0252 for each gate; that warning is raised after `Lower.lower` and is not in diff-lower's old set.)

**Root cause 1 (VERIFIED).** Elaboration inserts the bridge instance for a gate terminal on a continuous net
(`src/Sema/connect.zig` `gateTerminals` -> `Zcu.Insert{ .instance = the module holding the gate, .port = the gate's `instance`
instruction, .bridge, .terminal = k }`). Lowering then skips it: `src/Sema/portbind.zig` `bridgeNets`:
`// A primitive's terminal (its `instance` instruction) binds no port here.` + `continue`. The connect module's ports get no bind,
so its `analog I(el) <+ ...` raises E0512.

**Edit: none here; it is plan lower-numbers' LN4(b).** LN4(b) measured the old rows (the bridge's **discrete** port is a net of
its own, `<signal>__<connect module>__<discipline>.<port>`, e.g. `p__ch03_and_bridge__logic.d`, after the declared nets; its
continuous port joins the terminal's net in `bindBridges` through a new `Sema.prim_bridges` table) and owns that edit in
`portbind.zig` `bridgeNets`/`bindBridges`. With it the connect module's `el` has a node and the ten `prim_connect_*` /
`gate_*` / `default_discipline_primitive_bridge` lines lose their E0512. What they need next is in this plan: the connect
module reads its discrete port (`cm`) in its analog block (C9) and compares it with `===` (C10). So this card's work on those
ten lines is: land after LN4(b), C9 and C10, run the dump, delete the lines that agree, and give any line that still differs
its printed reason. An implicit net on a gate terminal (`default_discipline_primitive_bridge`) is plan lower-numbers' LN3's
`implicitNets` order.

**Root cause 2 (VERIFIED missing).** E0960: a gate terminal on a net of a continuous discipline when no connect rule gives a bridge
(`and g1(p, a, b);` with `p` electrical). `connect.zig` `gateTerminals`/`judge` finds no rule and says nothing. Edit: in
`gateTerminals`, after `judge` for a terminal whose `up` discipline is continuous: if `hits.items.len` did not grow for this
terminal -> `try s.fail(.E0960, module.file, g.toRef(), "`{s}` is of continuous discipline `{s}` and a terminal of a digital gate", .{ ip.stringToSlice(sig), up });`.
Check that `judge` does not already raise another code when no rule matches (read `judge`, 25 lines). Old oracle: `src/analog/node_discipline.zig` lines 218, 250.
E0483: a **variable** on a switch terminal (`tran t0(r, w);` with `reg r`). Edit: `discrete.zig` `switchTerminals` (it already walks
each gate's connections): `if (tag(d) == .variable) try s.fail(.E0483, unit.file, i.toRef(), "`{s}` is a variable, on a terminal of `{s}`", .{ name, vir.string(in.target) });`
only for the switch types (`tran`, `tranif0/1`, `rtran*`, `nmos`, `pmos`, `cmos`, `rnmos`, `rpmos`, `rcmos`): `connect.zig`
`terminal(ty, k, n)` returns `.switch_ = true` for them (make it `pub`). Old oracle: `src/analog/context.zig` lines 295, 311.

**Red first.** `expectCode` for E0960 (`electrical p; reg a, b; and g1(p, a, b);` with no connect rules) and E0483 (`reg r; wire w; tran t0(r, w);`),
and `expectTables` for the accept side of each (the same gate on a `wire`; a `tran` between two wires). Planted fault: raise E0483
for every gate type (an `and` with a `reg` input turns red).

**Commands.** `test-sema`; `diff-elab` (E0960 is raised in elaboration; `sema`-owned); `diff-lower -Dlower-dump='gate_connect_bridge|gate_generated_connect|prim_connect|default_discipline_primitive_bridge|digital_primitive_on_mixed|switch_terminal_is_a_variable'`.

**Traps.** `ams/ch07 prim_connect_vector_terminal_rejected.va` and `primitive_generated_ports_unsupported.va` already raise E0929/E0907
on purpose: unchanged. E0960 must not fire where a rule did insert a bridge (the `hits` test), nor for a terminal on a net with no
discipline. `connect.zig` and `discrete.zig` only; `portbind.zig` is LN4's here.

---

### C8. §9.20 `$analog_node_alias` / `$analog_port_alias` (20 lower, 20 comp; size L; depends on: C7; C9 and C13 for two lines)

**Lines.** ams/ch09 `alias_incompatible_discipline_returns_zero`, `alias_to_vector_element_resolves`,
`alias_to_whole_vector_returns_zero`, `analog_node_alias`, `analog_port_alias`, `node_alias_calls`, `node_alias_last_call_wins`,
`node_alias_resolves`, `node_alias_status_is_integer`, `node_alias_whole_vector_reference`, `port_alias_resolves` (also C13),
`port_alias_to_a_net_returns_zero` (old accepts; new E0315); `node_alias_bit_select_rejected`, `node_alias_duplicate_target_rejected`,
`node_alias_nonconstant_conditional_rejected`, `node_alias_nonconstant_string_rejected`, `node_alias_port_reference_rejected`,
va/ch09 `node_alias_outside_initial_rejected` (old E0812; new E0315 or E0512); ams/ch05
`node_alias_reevaluated_when_a_parameter_changes` (step 2); ams/ch07 `supply_sensitive_bridge_via_connect_rule` (also C9).

**Root cause (VERIFIED).** Both functions have a `SysFn.Tag` (`.query`, exactly 2 arguments) and nothing else:
`src/Sema/syscall.zig` `lower` reaches `lowerArgs`, which lowers the net name as a value -> `expr.bindValue` E0315.

**Old design (oracle): `src/analog/hier_name.zig` `checkAliasCall`, `bindAlias`, `aliasVector`, `resolveAliasNode`, `lookupFlatNode`, `aliasProbe`; `src/analog/sysfunc.zig` `lowerCall` (the call's value: 1 bound, 0 unresolved, poison refused).**
The call is resolved **at compile time** and never reaches codegen: it rebinds the net's name to the target's unknown for every
later read ("the last evaluated call shall take precedence" = source order), and returns the constant 1; if the string names
nothing valid it returns 0 and the net stays "a normal continuous node". The aliased net keeps its node row.

**Step 1: the static alias (18 lines).** New file `src/Sema/alias.zig`:
```zig
/// §9.20 one alias call: E0812 for the clause's six errors, else the net rebound and the constant 1, or 0.
pub fn lower(s: *Sema, b: *Block, tag: SysFn.Tag, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!Value
```
New tables on `Sema` (written only by `alias.zig`): `alias_home: std.AutoHashMapUnmanaged(struct { Zcu.Instance.Index, Inst.Index }, void) = .empty`
(every analog_net_reference aliased so far, by unit instance and declaration). Dispatch: `syscall.zig` `lower`, in the
`.query, .convert, .random, .file_func` arm before anything else: `if (tag == .@"$analog_node_alias" or tag == .@"$analog_port_alias") return @import("alias.zig").lower(s, b, tag, args, src);`.
The rules, in the old order, every one `.E0812` and `return expr.poison`:
1. `!b.analog_initial` -> "`{t}` is used outside an analog initial block".
2. `b.runtime != 0` -> "`{t}` is used inside conditional statement whose condition can change during the simulation"
   (`Block.runtime` counts the enclosing conditions that are not static; the `analog initial` guard itself raises only `conditional`:
   `decl.zig` `Lowering.item`).
3. `args[0]`: `.none` -> "`{t}` needs an analog_net_reference and a hierarchical_reference_string"; an `.elem`, `.slice`, `.slice_up`,
   `.slice_down` -> "a vector analog_net_reference must be the whole vector, not a bit select or part select"; anything but a
   `.decl_ref` whose bind is `.node` (not `.ground`) or `.vector` -> "the analog_net_reference of `{t}` is not a continuous node declared in this module".
4. the declaration is one of the unit's header ports (`for (vir.body(unit.module.ports)) |p| if (decl.portDecl(vir, p) == first)`)
   -> "§9.20 does not allow the analog_net_reference to be a port: `{s}`".
5. `args[1]`: `decl.foldRef(s, b.unit, args[1])` is not a `.str` -> "the hierarchical_reference_string of `{t}` is not a constant string (a string literal or a string parameter)".
6. the string holds no `.`, differs from the reference's own name, and names a declaration of this unit that is in `alias_home`
   -> "`\"{s}\"` is already the analog_net_reference of another $analog_node_alias/$analog_port_alias call".
Resolution (`fn resolveNode(s, unit, path) ?struct { node: Node.Index, direct: bool }`), first hit wins:
(a) `s.node_rows.get(intern(unit.prefix ++ path))` then `s.node_rows.get(intern(path))` (a node's flat name; `direct = true`);
(b) the same after stripping a leading `$root.`, then after stripping `<root module name>.` (the root's `Unit.module` name);
(c) a child's **port**: split the (stripped) path at its last `.`; the unit whose `prefix` equals `head ++ "."` (scan `s.units`);
its header port named `tail`: `unit.binds.get(first)` when `.node` (`direct = false`).
Scalar element strings (`"top.bus[1]"`) are flat names already (`net.zig` `declareNet` names vector rows `name[i]`); a whole
vector's base name resolves to nothing (returns 0: `alias_to_whole_vector_returns_zero`).
Unresolved (return the integer constant 0, bind nothing): no hit; the two nodes' disciplines are incompatible (use
`src/Sema/connect.zig` `compat(s, a, b)` on the two discipline names; make it `pub`) or the target's discipline is discrete
(`!zcu.continuousDiscipline(name)`); for `$analog_port_alias`: `!direct`, or the target is ground, or
`@backingInt(node) >= s.device.num_ports` (only a port of the device).
Bound: `try s.alias_home.put(s.arena, .{ b.unit.instance, first }, {})`; a scalar: `try b.unit.binds.put(s.arena, first, .{ .node = target })`;
a whole vector: every `b.unit.vec_rows.items[v.first + k] = target` (all elements alias the one node, `aliasVector`). Return the
integer constant 1 (`.fromIntern(.one)`, `.ty = .integer`).

**Step 2: an alias a parameter chooses (`node_alias_reevaluated_when_a_parameter_changes`; `if (sel) alias(n1, "...b"); else alias(n1, "...a");`).**
Old: a call under a static condition (`b.conditional > 1` once the initial guard is discounted, `b.runtime == 0`) does **not** rebind;
it records `(net's declared node, target, the enclosing conditions)` and every later potential probe of the net is a select chain
re-evaluating those conditions (`aliasProbe`); a contribution, a flow access or `ddx` on such a net is E0812
(`refuseRuntime`: "`{s}` is aliased under a parameter condition; VerA answers only a potential probe of it, not a contribution, a flow or a ddx").
New: `Block` gains `conds: []const Cond = &.{}` with `pub const Cond = struct { e: Inst.Ref, pol: bool }` (8 bytes), appended by
`src/Sema/condbr.zig` `lower` for each arm **only when `b.analog_initial`** (a slice in `s.arena`: `parent.conds ++ .{ cond, true/false }`),
copied by `Block.child`. `Sema.alias_runtime: std.AutoHashMapUnmanaged(Node.Index, std.ArrayList(struct { target: Node.Index, unit: *Sema.Unit, conds: []const Block.Cond }))`.
`alias.lower` with `b.conds.len != 0` appends an entry keyed by the net's declared node instead of rebinding. `access.zig` `access`,
arm `.potential`: replace the two `probe(s, n)` calls by a private `probeOf(s, b, n)`: no entry -> `probe(s, n)`; else
`v = probe(base)`, then per entry in order `c = and of (toBool(expr.lower(s, b, cond.e)) or its lognot)` (re-lowered in the reading
block: the conditions are parameters and `analysis()`, the same value anywhere), `v = select(c, probe(entry.target), v)` (Air
`.select` with an `Air.Bin` payload, as `array.zig` `element` builds one). `contrib.zig` `contribute` and the `.flow` arm: a node
in `alias_runtime` -> E0812 with the `refuseRuntime` text. `case` arms inside `analog initial` are not recorded (ponytail; the
old `Cond.labels` form): an alias under a `case` there falls back to step 1's rebind; say so in a `// ponytail:` comment.

**Red first.** `expectTables` (root with an internal net): `electrical local, other; integer st; analog initial st = $analog_node_alias(local, "other"); analog begin V(other) <+ 2.0; I(p) <+ V(local); end`
-> the flow contribution's value reads `other`'s probe (assert through the value helper `Out` that `I(p)` is 2.0 at `V(other) = 2`), rows unchanged
(`node local` still present). `expectCode` (.E0812) for each of the six rules. A test that an unresolvable string gives `st == 0` and leaves
`V(local)` its own probe. Planted fault: rebind before rule 4 is checked and return 1 for a port reference.

**Commands.** `test-sema`; `diff-lower -Dlower-dump='alias_|node_alias|analog_node_alias|analog_port_alias|port_alias|supply_sensitive_bridge'`.

**Traps.** Binding happens while lowering, so only reads lowered **after** the `analog initial` block see the alias: units lower
children first (`decl.run`), a module's own blocks in source order. A hierarchical read of the net from a module lowered earlier
keeps the declared node (the old side has the same order). `port_alias_resolves` then reads `I(<n2>)` of an aliased net: old gives
the port's flow; new raises E0508 at `portFlow` because the declaration is not a port: after step 1 the bind is the port's node, so
`portOf` must accept a `.node` bind whose row is `< num_ports` (C13 touches the same function: do that line there and list the fixture in C13's dump).
`syscall.zig` order: after C1, C3, C7.

---

### C13. §5.4.3 port flow below the root and through an instance port (8 lower, 8 comp; size L; depends on: C7, C6)

**Lines.** va/ch05 `port_access_own_port_inside_instance`, `port_branch_own_port_inside_instance` (new E0512 "a port access in an
instance below the root"); `port_access_hierarchical_instance`, `port_access_hierarchical_potential_source`; spice
`primitive_segment_discipline`, `spice_passive_primitives` (new E0512 "a port access of an instance's port (`<u.p>`)");
va/ch04 `port_access_bus_genvar_index` (same message: the operand is `<pb[g]>`, an element, not an instance port),
`port_access_bus_variable_index_rejected` (old E0352).

**Root cause (VERIFIED).** `src/Sema/access.zig` `portOf`: any `<...>` operand that is not a plain `decl_ref` is refused;
`portFlow`: `if (b.unit.prefix.len != 0)` refused ("the old flattener's ammeter split, which Sema does not make yet").

**Old design (oracle).** `src/elab/ports.zig` `bindNet` + `portFlowRead`: a **module** instance's scalar port whose flow is read
(by the child, `I(<a>)` or a port branch `branch (<a>) pb; I(pb)`; or by its parent, `I(<u1.a>)`) is not merged into the parent's
net: it keeps a net of its own named `<instance path>.<port>` (`u1.a`), recorded as `PortAmmeter{ internal, bound }`.
`src/analog/module.zig` line 206: before any analog block, `for (port_ammeters) ammeterFlow(internal)`;
`src/analog/expr_access.zig` `ammeterFlow`: the pair (`bound`, `internal`) ordered by row gets a §5.4.2 flow unknown
(`flowUnknown`), nothing contributes to it, and the port's flow is that unknown's probe, negated when `internal` has the lower row.
A **primitive** instance (Annex E Table E.1: `resistor`, ...) is never split: `instancePortFlow` sums what the instance's own units
contributed as flow to branches touching the port's node (resistive sum, plus the reactive sum through one `ddt`); a potential
source or indirect branch of that instance at the node is E0997; reading before the instance's blocks are lowered is E0997.

**The edit.**
1. Detection, before nodes are bound. New `Sema.port_reads: std.AutoHashMapUnmanaged(struct { Zcu.Instance.Index, Inst.Index }, void)`
   (child instance, canonical port declaration), filled by a new `pub fn markPortReads(s: *Sema) Allocator.Error!void` in
   `access.zig`, called from `decl.zig` `run` right after `units(s)`: for every unit, walk its analog blocks' instructions (a flat
   scan of `vir.instructions` tags restricted to each analog block's body is enough: `.port_branch` nodes and `.branch` declarations
   are leaves): (a) `.port_branch` whose operand is a `decl_ref` to one of the unit's own header ports, in a unit with `prefix.len != 0`
   -> `(unit.instance, port)`; (b) a `.branch` declaration of the port-branch form in such a unit (`Bind.port` is made for it in
   `src/Sema/branch.zig` `declare`; test the Vir shape that function tests) -> same; (c) `.port_branch` whose operand is a `.field`
   `inst.port`: resolve `inst` among this unit's children by name (`zcu.instances.items(.parent/.name)`), `port` among that child
   module's header ports -> `(child, port)`; skip a child whose module `zcu.isBuiltin(...)` (primitive: no split).
2. `src/Sema/portbind.zig` `bindChild`: after the connection's `node` is computed and before the bridged/plain binds:
   ```zig
   if (s.port_reads.contains(.{ unit.instance, first })) {
       const own = try net.internNode(s, unit, try std.fmt.allocPrint(s.arena, "{s}{s}", .{ unit.prefix, name }), try net.netDiscipline(s, unit, first));
       try s.ammeters.append(s.arena, .{ .internal = own, .bound = node });
       try unit.binds.put(s.arena, first, .{ .node = own });
       return;
   }
   ```
   `Sema.ammeters: std.ArrayList(struct { internal: Node.Index, bound: Node.Index })` (8 bytes a row). Scalar ports only
   (`bindVector` unchanged; the old side has the same limit: `p.range == null`).
3. `decl.zig` `run`, after `for units: variable.declare` and before the first `lowerUnit`: `for (s.ammeters.items) |am| _ = try access.ammeterUnknown(s, am);`
   where `pub fn ammeterUnknown(s, am) Allocator.Error!struct { unknown: Node.Index, neg: bool }` orders the pair by row and calls
   the existing private `flowUnknown(s, unit, lo_row, hi_row)` (it names the row `flow(a,b)`, appends `device.flows` `.kind = .branch`,
   and dedups in `s.flow_rows`). `flowUnknown` takes a unit only for the row's `instance` column: pass the child's unit.
4. `access.zig` `portFlow`: replace the `prefix.len != 0` refusal: `p` (the port's node, now the internal one) is in an ammeter row
   -> `const u = try ammeterUnknown(s, am); const v = try probe(s, u.unknown); return .{ .ref = if (u.neg) try expr.unOp(s, b, .fneg, v) else v, .ty = .real };`
   (`neg` when the internal node has the lower row: the old `!from_first`). No `$mfactor` division here (HYPOTHESIS: the old
   `ammeterFlow` returns the raw probe; the root's `portFlow` also does. Settle with the values check on `port_access_own_port_inside_instance`).
5. `access.zig` `portOf`: the `<...>` operand cases: a `decl_ref` (today); an `.elem` over the unit's own vector port ->
   `nodeOf(s, b, operand, src)` (it already folds the index and raises E0352 for one out of range; a run-time index must be
   E0352 "index into `{s}` is not a constant expression" instead of the E0512 at `nodeOf`'s `foldRef` failure: clears
   `port_access_bus_variable_index_rejected` and C6's two vector-index lines); a `.field` `u.p`: (i) `(child, port)` in `port_reads`
   -> the child's internal node, then as step 4; (ii) a builtin child -> the sum of contributions:
   `fn instanceFlow(s, b, child: Zcu.Instance.Index, node: Node.Index, src) Allocator.Error!Value`: every unit in the child's subtree
   must be `lowered` (else E0997 "`{s}(<{s}>)` is read before `{s}`'s own analog blocks are lowered"); for each
   `device.contributions` row with `.instance` in the subtree and `hi == node or lo == node`: not (`.kind == .direct` and
   `.access == .flow`) -> E0997 "`{s}` drives `{s}` through a potential source"/"§5.6.7 indirect branch"; else add
   `load(row.resist)` with sign `+` when `hi == node` else `-` (flow leaves `hi`), and collect `load(row.react)` the same way into one
   sum passed through `op.zig`'s `ddt` lowering once. Divide by nothing; the rows already hold the `$mfactor`-scaled values, so the
   read divides the sum by `mfactor.mfactorRef(s, b, <child unit>)` when the old side does: HYPOTHESIS, settle on
   `spice_passive_primitives` values.
   The module's own port must still pass E0507/E0508 (`portFlow`'s tests) before any of this.

**Row order (tables).** Old: the internal net `u1.a` is declared where the child's nets are (elaboration order), and the ammeter's
`flow(a,u1.a)` unknown right after the declarations, before any block's operator or flow unknown. New step 2 interns the internal node
during `bindChildren` (after every unit's own nets): HYPOTHESIS that this matches; if the dump shows the old row earlier, intern
it in `net.nets(child)` instead (skip the port there today via `child_ports`; add the internal node for a `port_reads` port).

**Red first.** `expectTables`: `module top(p); inout p; electrical p; kid u1(p); kid u2(p); endmodule module kid(a); inout a; electrical a; parameter real r = 1k; analog begin I(a) <+ V(a)/r; $strobe("%g", I(<a>)); end endmodule`
-> nodes `p`, `u1.a`, `u2.a`, `flow(p,u1.a)`, `flow(p,u2.a)`. `expectCode`: `I(<pb[k]>)` with `integer k` (.E0352).
Planted fault: drop the `neg` (a value test on the sign goes red).

**Commands.** `test-sema`; `diff-lower -Dlower-dump='port_access_own_port|port_branch_own_port|port_access_hierarchical|primitive_segment_discipline|spice_passive_primitives|port_access_bus|port_alias_resolves'`.

**Traps.** Splitting a port changes the topology of every design that reads a child's port flow: only those eight fixtures do today
(the refusal proves it). The split must not happen for a port nobody reads (the rows of every other fixture would move).
`va/ch05 port_flow_includes_the_reactive_part.va` (root port, already lowered) must not change. `portbind.zig`: after C9, C12.
Fixture headers that still say E0997 for the instance form are stale (lead's conformance branch); the old **code** is the oracle here.

---

### C14. Hierarchical names (17 lower, 17 comp; size L; depends on: C7, C13, C15; plan lower-numbers' LN6 for rows e and h)

Rows e and h (E0901 on an implicit or out-of-context net, E0924; old T26b/T27) are written on top of plan lower-numbers' **LN6**
(an out-of-context declaration is no node; an escaped name interned whole): start them after LN6 has landed and re-run the two
binaries on their fixtures first, because LN6 changes which names resolve.

**Lines and root causes** (fresh codes in brackets; each new site VERIFIED by the message it prints):

| # | fixtures | construct | new site | edit | old oracle |
|---|---|---|---|---|---|
| a | va/ch05 `hierarchical_unnamed_branch_reference`, `parallel_instances_own_unnamed_branch`; va/ch06 `hierarchical_contributions_to_named_and_unnamed_branches` [new E0512 "an access of a select or a hierarchical name"] | §6.7.1 `I(u.branch(x, y))`: the unnamed branch between two nets **of instance `u`** | `src/Sema/access.zig` `terminalBind`, the `else` arm: the argument is a `.call` whose callee is a `.field` ending in `branch` | in `access.zig` `target`: before the `args.len == 1` branch test, `if (args.len == 1) if (try instanceBranch(s, b, args[0], src)) \|ib\| ...`: `instanceBranch` recognises a `.call` with a `.field` callee `<inst path>.branch` and two arguments; resolves the instance (`hier.zig`'s path walk) to its unit `cu`; resolves the two arguments as nets **of `cu`** (`nodeOf` with a scratch `Block{ .unit = cu }`); returns the canonical `Target` with `.branch = .unnamed` plus `owner = cu.instance`. The contribution row key must tell instances apart when the fixture needs it: `Sema.ContribKey` gains `instance: Device.Instance` **only for a hierarchical unnamed branch and for the instance's own unnamed branch on the same pair** (old `unit_accum`, §5.6.8.2: "an instance's own share of a row several instances share"). HYPOTHESIS on the exact row structure: the old side keeps **one** contribution row per pair and a per-unit accumulator beside it. Settle before coding: `diff-lower -Dlower-dump=parallel_instances_own_unnamed_branch` and read the old `contrib` rows: one row per pair means "keep `ContribKey` as is and add `Sema.unit_sums: AutoHashMapUnmanaged(struct { Contribution.Index, Device.Instance }, Air.Inst.Index)` (a per-instance resistive slot written beside the shared row's in `contrib.contribute`, read by a flow access through `u.branch(...)`)" | `src/analog/branch.zig` `branchOf` (the `hier` forms), `src/analog/contrib.zig` `unit_accum`, `src/analog/expr_access.zig` `flowAccum` |
| b | va/ch05 `named_block_local_by_hierarchical_name` [new E0901 `myscope.p2`] | §6.7 a named block's **parameter** by `block.name` | `src/Sema/hier.zig` `resolve` (the `.local` hit covers block variables through `s.block_locals`) | block parameters: after C15 a named block's parameter has a card row; register it in a sibling map `Sema.block_params: StringHashMapUnmanaged(Air.Device.Param.Index)` under `<prefix><block path><name>` in `variable.localParam`, and in `hier.resolve` try it where `block_locals` is tried, returning `.bind = .{ .param = row }` | `src/analog/expr_name.zig` (flat-name lookup of `myscope.p2`) |
| c | va/ch06 `generate_block_name_found_in_a_parent_module` [E0901 `gb.k`], `unnamed_generate_reference_from_within` [E0901 `u1.gain`] | §6.7 upward name resolution: a generate block's name looked up from a module instantiated inside it; an instance of the **enclosing unnamed generate block** named without the block prefix | `hier.zig` `resolve`: the head segment is looked up among the unit's own declarations and children only | (i) head not found in the unit: walk `zcu.instances.items(.parent)` upward (bound `Zcu.instances_max`) and retry in each ancestor unit (§6.7 "upwards name referencing"); (ii) a child instance whose `zcu.instances.items(.name)` is `genblk<n>.<head>` or `<block>[k].<head>` when the reading analog block is itself inside that generate scope: compare against `s.gen_path ++ "." ++ head` (`Sema.gen_path` is the enclosing generate scopes of the item being lowered, set by `decl.eachItem`) | `src/elab/lookup.zig`, `src/analog/expr_name.zig` |
| d | va/ch06 `external_genblk_reference_unsupported` [old E0998, new E0901], `unnamed_generate_instance_reference_rejected` [old E0998, new {}] | a name that reaches **into** an unnamed generate block from outside (`genblk1.tag`, `genblk1.u1.gain`) | `hier.zig` `resolve`, where the head is matched | a head segment spelled `genblk<digits>` that does not come from the reader's own `s.gen_path` -> E0998 "`{s}` reaches into `{s}`, an unnamed generate block" and null, before any resolution (today the second fixture resolves and compiles: silently accepted) | `src/analog/expr_name.zig` line 139 |
| e | va/ch06 `implicit_net_hierarchical_reference_coerced` [E0901], ams/ch07 `continuous_net_resolution_modes_agree`, `figure_7_2_resolveto_two_levels` [E0901 `undec.potential.abstol`] | a hierarchical name whose target is an **implicit** net (made by an instance connection, no declaration), and a nature attribute read through one | `hier.zig` `resolve`: a segment that names no declaration | when the last net segment names no declaration of unit `u`: `s.node_rows.get(intern(u.prefix ++ name))` (implicit nets are interned by flat name in `net.zig` `nets`); a hit -> `.bind = .{ .node = n }` with that unit; for `.potential.<attr>`/`.flow.<attr>` use the node's discipline (`s.device.nodes.items(.discipline)[n]`) exactly as the declared-net path does | `src/analog/expr_name.zig`, `src/analog/node_discipline.zig` |
| f | va/ch06 `oomr_function_unsupported` [new E0512 "`a call`"; old lowers] | §6.7 a child's analog function called by hierarchical name `u.half(x)` | `src/Sema/expr.zig` `callExpr`, `else => refuse(s, b, src, "a call")` | arm `.field`: resolve all but the last segment to a child unit `cu` (the helper item a uses), find the `.function` named by the last segment in `cu.vir.body(cu.module.body)`; inline it with the callee's scope: `func.call` reads `b.unit` for the function's Vir, so lower the **arguments in the caller** first (`expr.lower(s, b, arg)` -> `pre: []const Value`), then call `func.call(s, &cb, f, pre, &.{}, src)` with `var cb = b.child(); cb.unit = cu;` and append `cb.insts` to `b.insts`. `output`/`inout` formals through a hierarchical call are refused: E0316 "a hierarchical call cannot write its arguments" (ponytail) | `src/analog/func.zig` `lowerUserCall` (the flat name `u.half`) |
| g | va/ch05 `hierarchical_reference_to_a_variable_rejected` [old E0901, new E0512] | `V(c.r)` where `c.r` is a variable | `access.zig` `terminalBind`, `.field` arm, `if (hit != .bind)` and the `.bind` whose bind is not a node | E0901 "`{s}` names no net in the elaborated design" (C7 item 3 makes this edit; counted here) | `src/analog/node_ref.zig` |
| h | va/ch06 `oomr_in_parameter_declaration_rejected` [old E0901,E0924; new {}] | §6.4.1/§3.4: a hierarchical name in a parameter **default** | `src/Sema/param.zig` `declare`, beside `stateRead` | a `.field` instruction in the default body -> E0924 "`{s}` in the default of `{s}`"; and when `hier.resolve` (scratch block) finds nothing, its own E0901. Render the dotted name with the helper `hier.zig` uses for its E0901 message | `src/analog/param.zig` line 170 |
| i | va/ch05 `hierarchical_contribution_closes_a_source_triangle_rejected`, `hierarchical_contribution_voltage_loop_rejected` [old E0477] | §5.6.8.1 a potential contribution through a hierarchical name that closes a loop of potential sources with another instance's | new `src/Sema/source_check.zig` `pub fn check(s: *Sema) Allocator.Error!void`, called from `decl.zig` `run` after `probe.checkProbes` | union-find over `device.nodes` (ground is one more element): every `.potential` `.direct` unnamed-branch row is an edge `(hi, lo)` tagged with its `instance`; adding an edge whose ends are already joined closes a loop: if the loop holds edges of two different instances -> E0477 "`V({s},{s})` closes a loop of potential sources with a contribution from another module instance" at the row's source (`s.inst_srcs` of the row's `resist` slot, set by `contrib.rowOf`). `parent: []u32` sized `nodes.len + 1` once in `s.arena`; path halving; bounded by `contributions.len` | `src/analog/source_check.zig` `checkSourceLoops` (lines 130-215) and `checkHierPotential` (lines 100-125) |
| j | va/ch05 `hierarchical_switch_branch_rejected` [old E0439] | §5.6.5/§6.7.1: a hierarchical contribution that turns another instance's branch into a switch branch (a flow contribution through `drv.br` onto a branch `drv` contributes potential to, or the reverse) | `src/Sema/contrib.zig` `contribute`, at `discardOpposite` | `discardOpposite` returns early when the opposite row belongs to another instance; there: if the contribution's target came through a hierarchical name (the branch argument is a `.field`) -> E0439 "hierarchical contribution changes the branch into a switch branch" | `src/analog/contrib.zig` line 157 |

**Red first.** One `expectCode`/`expectTables` per row with two-module sources, e.g. d
`module top(p); inout p; electrical p; parameter integer s = 1; if (s) begin localparam real tag = 2.0; end analog I(p) <+ genblk1.tag * V(p); endmodule` (.E0998);
f a child with `analog function real half; input x; real x; half = x / 2; endfunction` called as `u.half(V(p))` through `expectTables`;
i two instances each `V(x, y) <+ ...` on the same pair, one through `drv.x` (.E0477). Planted fault for i: tag every edge with instance 0 (no loop is "across instances": the test goes red).

**Commands.** `test-sema`; `diff-lower -Dlower-dump='hierarchical_|named_block_local_by|generate_block_name_found|unnamed_generate|external_genblk|implicit_net_hierarchical|continuous_net_resolution_modes|figure_7_2|oomr_'`.

**Traps.** Row a is the one design decision in this card: measure the old rows first (the command in the row). Row c's upward walk
must not make a typo resolve to an ancestor's declaration where the old side raises E0901: the old rule is name lookup by the
elaborated flat name, so restrict the walk to instance and generate-block **scope** names (not nets or variables of ancestors).
Row i must not fire for two potential sources of the **same** instance in a loop (that is the solver's problem, not E0477) nor for
named branches. `hier.zig` is edited by rows b-e only here; `access.zig` after C7, C6, C13.

---

### C15. Block-level parameters and generate-block localparams (5 lower, 1 comp; size M; depends on: C4, C5)

**Lines.** va/ch02 `attribute_block_item_and_function_port`, va/ch03 `desc_units_parameter_rows`, `parameter_units_are_documentation`,
va/ch05 `named_block_locals` (codes equal today; the stale reason says E0512); va/ch06 `generate_blocks_same_localparam_name`
(new E0512 "`a name with no analog binding`").

**Root cause 1 (VERIFIED with `--emit-zig`: the old `Model` has a field for the block parameter, the new one has none).**
A `parameter` declared in an analog block (`analog begin : blk parameter real vb = 0.5; ...`) is a card parameter on the old side: a
row named by its bare name (`vb`, `scale`, `g`, `p2`), overridable, after the module's parameters. On the new side
`src/Sema/control.zig` `stmt`, arm `.param`, calls `src/Sema/variable.zig` `localParam`, which folds the default and binds a
**constant**: no row, and a card override cannot reach it.
Edit: `variable.localParam(s, unit, i)`: for a declaration that is not `localparam` (read `Inst.Param.flags` for the local flag; the
`param.zig` `addRow` call shows which field the row's `.local` comes from) and is not inside an analog function
(`s.inlining.items.len == 0`; a function's parameter stays a constant): append a card row with the existing
`param.zig` `addRow(s, unit, name, p, ty, value, src)` (make it `pub`; it appends `device.params`, the prologue `arg` and
`s.param_args`, and returns the row), bind `.{ .param = row }`, run `param.zig`'s `checkRange` (make `pub`). The value is the folded
default (`decl.foldBody`), `.undef` when it does not fold. Idempotent: `if (unit.binds.contains(first)) return;` stays first (a block
is lowered once per instance, but an unrolled analog `for` lowers its body per iteration).
HYPOTHESIS on two details, both settled by one dump (`diff-lower -Dlower-dump='desc_units_parameter_rows|named_block_locals|attribute_block_item'`):
(1) the row's position: the old rows print `... plain, vb` (after every module parameter); the new row is appended when the
block is lowered, i.e. after **every** unit's parameters and discrete rows: for a single-module fixture that is the same place;
in a hierarchy it may not be. If the dump shows the old row inside the unit's own parameter run, declare block parameters in
`param.zig` `declare` instead (walk the analog blocks' bodies for `.param` instructions, depth-bounded) and leave `localParam` to
find the existing bind. (2) the name when two blocks declare the same parameter: the old flat name (observed for generate-block
localparams: first `ww`, later `off.ww`, `alt.ww`): first bare, a later one `<block>.<name>`; mirror with `net.zig`'s
`s.spellings`-style check only if a fixture needs it.
A named block's parameter is also reachable as `block.name` (C14 row b reads `Sema.block_params`; fill it here).

**Root cause 2 (VERIFIED).** A `localparam` declared inside a **generate block** (`if (sel) begin : on localparam real ww = 2.0; analog ... ww ... end`)
is never declared: `param.zig` `declare` walks only `unit.module.params` and the top-level `unit.module.body`; `expr.zig` `declRef`
finds no bind -> E0512. Edit: `src/Sema/decl.zig` `Lowering.item` (the visitor `eachItem` calls for each item of the **selected**
arm): add an arm `.param => try @import("variable.zig").localParam(s, unit, i)` restricted to items met inside a generate scope
(`s.gen_path.len != 0`); for a `localparam` that binds the folded constant (today's `localParam` behaviour; no row). The fold must
see the genvar of an enclosing loop (`decl.foldBody` builds a fresh `envOf`; use `decl.foldRef` on the default's last instruction,
which copies the unit's genvar binds). The bind is keyed by the declaration, and two arms declare different instructions, so
"same name in two blocks" needs nothing more.
Then the tables differ by the old side's rows for **every** arm's localparam (`ww`, `off.ww`, `other.ww`, `alt.ww`; the old
flattener keeps both arms): this is the ruled class `lower.rulings` already holds for
`paramset_selected_by_generate_localparam.va` (§6.6.2: a generate block is a scope of its own; only the selected arm exists; no
card row for a block localparam). Add one line to `tests/differential/lower.rulings` for `generate_blocks_same_localparam_name.va`
in the same form: `<path> | 6.6.2 | new | -param ww real local = 2e0; -param off.ww real local = 3e0; -param other.ww real local = 7e0; -param alt.ww real local = 5e0 | <the same why>`;
take the exact `-<row>` list from the run's `tables row` message (the harness prints the expected string when a ruling does not
settle). The fixture must cite §6.6.2 in a `//! lrm` line for the ruling to hold; if it does not, report to the lead (conformance
submodule edit), do not rule.

**Red first.** `expectTables`: `module m(p); inout p; electrical p; analog begin : calc parameter real scale = 2.0; I(p) <+ scale * V(p); end endmodule`
-> a `param scale` row. `expectTables` for the generate-block localparam (no `param` row, no code). Planted fault: bind the block
parameter as a constant again (the `param scale` row disappears).

**Commands.** `test-sema`; the dump above plus `generate_blocks_same_localparam_name`; `diff-comp -Dcomp-filter='desc_units_parameter_rows'`.

**Traps.** A block parameter with a row changes `$param_given`, `Param.derive` and the `Model` struct of the device: codegen reads
`device.params` generically, but run `diff-codegen -Dcodegen-filter='named_block_locals|desc_units_parameter_rows|parameter_units_are_documentation'`
to see the device still builds and agrees. Paramset-scope parameters (`unit.paramset`) must keep today's early return.

---

### C6. Net and branch declarations (17 lower, 17 comp; size L; depends on: C7; plan lower-numbers' LN6, LN4, LN3 for `net.zig`)

**Lines.** nodeset and net rules (7): va/ch03 `nodeset_not_constant`, `nodeset_hierarchical_not_constant_rejected` (E0365);
ams/ch03 `nodeset_non_continuous` (E0366), `ground_non_continuous` (E0344); va/ch10 `default_nettype_crosses_a_file_boundary`,
`default_nettype_none_rejects_an_implicit_net` (E0367), `default_nettype_none_rejects_an_undeclared_probe` (old E0367, new E0512).
Branch declarations (7): va/annex_a `branch_array`, va/ch03 `vector_range_past_65535_elements` (new E0351), `vector_branches`,
`vector_branch_on_part_select` (new E0512 "no node"), `vector_branch_part_select_reversed_rejected` (E0352),
`vector_branch_size_mismatch` (E0353), `port_branch_on_internal_net_rejected` (E0372).
Vector index codes (3): va/ch04 `access_bus_variable_index_rejected`, va/ch05 `vector_net_index_not_constant_rejected` (old E0352,
new E0512), `access_function_on_whole_vector_rejected` (old E0351, new E0512).

Plan lower-numbers' **LN6** lands `Inst.Net.flags.out_of_context` and the escaped-name spelling and rewrites the head of
`net.zig` `nets`; LN4 and LN3 follow it in the same function. This card's E0367 rule (old T26b) sits in that function's
implicit-net loop, which LN3 moves into `net.implicitNets`: write site (1) of E0367 there, after all three have landed.

**Root causes and edits.**

*A. Vector index codes (VERIFIED: the three messages come from `src/Sema/access.zig` `nodeOf`).* Change the code and text only:
"an access of a vector element at a run-time index" (E0512) -> `.E0352` "index into `{s}` is not a constant expression";
"an access of a whole vector" (E0512) -> `.E0351` "`{s}` is a vector [{d}:{d}]; name one element of it". Old: `src/analog/node_ref.zig` lines 132-201.

*B. Net rules (VERIFIED missing: no file under `src/Sema/` raises E0344, E0365, E0366, E0367).* All in `src/Sema/net.zig`:
- E0365, §3.6.3.2 "The initializer shall be a constant_expression": in `declareNet`, for each declaration in the chain that is a
  `.net` with a non-empty `Inst.Net.init` body, `(try decl.foldBody(s, unit, n.init)) == null`
  -> E0365 "the initializer of `{s}` is not a constant expression" (`{s}` is the flat name: `unit.prefix ++ name`, which gives the
  old `u.w` for the hierarchical fixture). A net of `unit.discrete` never reaches `declareNet`: see E0366.
- E0366: a net with an initializer whose discipline is discrete: in `nets`, at the `unit.discrete` skip
  (`if (std.mem.findScalar(Inst.Index, unit.discrete.items, first) != null) continue;`) and for any net with `!continuous`: an
  initializer present -> E0366 "`{s}` is of discipline `{s}`, whose domain is discrete". Old: `src/analog/node_discipline.zig` line 104.
- E0344: `ground g;` on a net whose discipline is discrete: in `declareNet` where `isGround(unit, first)` is tested:
  `if (isGround and disc != .empty and !try zcu.continuousDiscipline(name))` -> E0344 "`{s}` is of discipline `{s}`, whose domain is discrete". Old: `src/analog/node.zig` line 166.
- E0367, IEEE 1364 §19.2 `` `default_nettype none``: an undeclared name is no implicit net. Two sites: (1) `nets`, the implicit-net
  loop over instance connections (`tags[a] == .str_ref`): before `internNode`, if the `nettypes` directive in force at the
  connection is `none` -> E0367 "`{s}` was never declared, and `default_nettype none is in force" and skip. (2) `access.zig`
  `terminalBind`, arm `.str_ref`: same test before the E0512. The directive in force is already in Vir, per module:
  `unit.module.stamp.flags.nettype` (`Inst.Module.stamp`, filled by `lib/std/vams/AstGen.zig` from the last `default_nettype` before
  the module); the test is `unit.module.stamp.flags.nettype == .none`. (The old side tests the directive at the **use**'s token;
  a `default_nettype` cannot stand inside a module, IEEE 1364 §19.2, so the module's stamp is the same answer.) Old: `src/analog/node_discipline.zig` `rejectImplicitNet`.

*C. Branch declarations (VERIFIED: `src/Sema/branch.zig` `declare` handles one scalar pair or a port; `nodeOfBody` returns null for
anything else and the branch is silently not declared).* Old design: `src/analog/node_ref.zig` lines 60-130 (`declareBranches`),
`declareVectorBranch`, `vecTerminal`, `partSelect`.
- `Sema.Bind` gains one variant, the same size as `vector` (no growth of the union):
  `/// §3.12 a vector branch or a branch array: `len` rows from `first` in `device.branches`, element `msb` first.`
  `branches: struct { first: u32, len: u32, msb: i64, lsb: i64 },` (`first` is the 1-based `Device.Branch.Index` integer of element 0).
- Branch array `branch (p, n) pair[0:1];` (`Inst.Branch.range` non-empty): fold the range; one `device.branches` row per element,
  all over the same `(hi, lo)`, named `<prefix><name>[<i>]`; bind `.branches`. Each element is its own branch identity (its own
  contribution row): `Sema.ContribKey.branch` already separates them.
- Vector branch (a terminal that is a vector net, or a part-select `a[2:1]` of one): `fn terminalNodes(s, unit, body, out: *ArrayList(Node.Index)) !?enum { scalar, vector }`:
  a `decl_ref` bound `.node` -> one node; bound `.vector` -> its `unit.vec_rows` run; a `.slice` over a `.vector` with folded bounds
  -> the sub-run, after `net.partOf(decl_range, r)` (it exists): false -> E0352 "`{s}` is [{d}:{d}], so [{d}:{d}] is not a part of it"
  (the reversed part-select fixture). Both terminals vectors of different sizes -> E0353 "`{s}` joins a size-{d} vector to a size-{d} one".
  One vector and one scalar (or ground): the scalar fans out. One row per element, named `<name>[k]` with `k` counting from 0
  ("an unranged vector branch is indexed from 0": `vector_branches.va`), `msb = 0, lsb = len - 1`.
- Port branch `branch (<mid>) probe;`: in `portOfBody`'s caller: the `<...>` operand's declaration is not a header port of the unit
  (`decl.portDecl` over `unit.module.ports`) -> E0372 "`{s}` is declared over `{s}`, which is not a port of `{s}`". Old: `node_ref.zig` line 124.
- Reads: `access.zig` `branchOf` gains an `.elem` arm: base `decl_ref` bound `.branches`; index `decl.foldRef` (null -> E0352 "index
  into `{s}` is not a constant expression"); outside `[msb, lsb]` -> E0352; else `@fromBackingInt(first + offset)`. A bare name bound
  `.branches` (the whole vector) -> E0351. `vector_range_past_65535_elements`: the element count is a `u32`; nothing in this path
  may cap at 65,535 (the fixture indexes `pair[65536]`).

**Red first.** `expectTables`: `branch (p, n) pair[0:1]; analog begin I(pair[0]) <+ V(pair[0]); I(pair[1]) <+ 2*V(pair[1]); end` -> two
`contrib flow p n` rows. `expectCode`: `electrical [3:0] a; electrical z; branch (a[1:2], z) bad;` (.E0352); `electrical [3:0] a; electrical [1:0] c; branch (a, c) bad;` (.E0353);
`electrical mid; branch (<mid>) pb;` (.E0372); `real v; electrical q = v;` (.E0365); `integer k; ... I(v[k]) <+ V(p);` (.E0352).
Planted fault: give every element of a branch array the same `Device.Branch.Index` (the two-row test collapses to one row).

**Commands.** `test-sema`; `diff-lower -Dlower-dump='nodeset_|ground_non_continuous|default_nettype|branch_array|vector_range_past|vector_branch|port_branch_on_internal|access_bus_variable_index|vector_net_index_not_constant|access_function_on_whole_vector'`.

**Traps.** `src/Sema.zig` `Bind` is switched on exhaustively in `expr.zig` `bindValue`, `access.zig`, `portbind.zig`, `hier.zig`: the
compiler lists every site; `.branches` read as a value is E0315 like `.branch`. `access.zig` after C7. Nodeset **values** (the
`nodeset` table, comp lines `nodeset_01...`) are not this card: only the codes.

---

### C16. Aggregates: assignment patterns, whole-array assignment, slices, sized concatenation (22 lower, 23 comp; size L; depends on: C2)

**Lines.** va/annex_a `pattern_empty_element_rejected` (E0894); va/ch03 `assignment_pattern_replication`, `assignment_pattern_variable`,
`dynamic_multidim_order`; va/ch04 `array_assignment`, `assignment_pattern_as_scalar_operand_rejected` (E0509), `assignment_pattern_group`,
`assignment_pattern_replication`, `assignment_pattern_replication_count_over_parameter`,
`assignment_pattern_replication_count_variable_rejected` (E0223), `concatenation_real_operand_rejected` (E0327),
`noise_table_parameter_part_select`, `noise_table_part_select_out_of_range_rejected` (E0310), `partial_slice_assignment`,
`replication_lhs_rejected` (E0317; fresh new E0316), `replication_zero_effect`, `slice_index_is_dynamic`; va/ch05
`array_assignment_compatible`, `array_assignment_element_types_differ_rejected`, `assignment_array_mismatch_invalid` (E0429),
`array_parameter_assigned_outside_default_rejected` (E0312); ams/ch05 `array_assignment_from_packed_vector_rejected` (E0429).
Comp only: va/ch04 `concatenation_unsized_rejected` (E0216).

**Root cause (VERIFIED: each message's site).** A §3.2.2 array is `Bind.array{ slots, dims, ty }`: one slot per element,
row-major. Only one element at a time is supported: `expr.zig` `bindValue` refuses a whole array ("a whole array read as a value"),
`expr.zig` `inst` refuses `.slice`, `.slice_up`, `.slice_down`, `.pattern`, `.pattern_repl`; `control.zig` `assignTo` sends a whole-array
target to "an assignment to a name that is not a variable" (E0313) and a `.slice` target to E0316; `param.zig` `declareArray` refuses a
replication initialiser (E0349); `array.zig` `element` raises E0309 for fewer subscripts than dimensions; `string.zig` `concat`'s
`refuse` gives E0512 for a non-string concatenation.

**Old design (oracle).** `src/analog/slice.zig` (`arrayRef`, `copyArraySlice`, `readSliceCells`, `writeSliceCells`),
`src/analog/shape.zig` (`flattenPattern`, `patternElems`, `dimsBounds`), `src/analog/assign.zig` `lowerAssign`,
`src/analog/expr_concat.zig` `lowerConcat`.

**The edit.** New file `src/Sema/aggregate.zig` (the only owner of the new logic; the other files call it):
```zig
/// A run of array cells: `slots.len` elements, row-major, of shape `dims` (empty for a scalar run).
pub const Cells = struct { slots: []const Air.Inst.Index, dims: []const [2]i64, ty: Sema.Ty };
comptime { std.debug.assert(@sizeOf(Cells) <= 40); }

/// The cells `r` names: an array's name (all of it), an `elem` chain with fewer subscripts than
/// dimensions (the leading ones constant: the sub-array), or a constant `[a:b]` / `[a+:w]` / `[a-:w]`
/// slice of the last named dimension. Null when `r` is none of these (no diagnostic).
pub fn cellsOf(s: *Sema, b: *Block, r: Inst.Ref, src: Inst.Ref) Allocator.Error!?Cells
/// The values of an aggregate right-hand side or actual, flattened row-major to `want.slots.len`
/// values coerced to `want.ty`: another array or slice (its cells loaded), or an assignment pattern
/// `'{a, b}`, `'{n{a, b}}`, nested per dimension. Null after a diagnostic.
pub fn valuesOf(s: *Sema, b: *Block, r: Inst.Ref, want: Cells, src: Inst.Ref) Allocator.Error!?[]const Air.Inst.Ref
/// `lhs = rhs` when `lhs` names more than one cell: true when it was an aggregate assignment.
pub fn assign(s: *Sema, b: *Block, lhs: Inst.Ref, rhs: Inst.Ref, src: Inst.Ref) Allocator.Error!bool
```
Rules inside (each with the old message):
- pattern element count != the target's count along that dimension, or two arrays of different shapes ->
  E0429 "dimension {d} of array `{s}` holds {d} elements and `{s}` holds {d}"; element types differ (integer array from a real array,
  or the reverse: §5.7 "of the same type") -> E0429 "array `{s}` holds `{t}` and `{s}` holds `{t}`"; a scalar or a packed vector
  assigned to an array -> E0429 "`{s}` is an unpacked array and the right-hand side is not";
- a pattern element that is `.none` -> E0894 "an element of this assignment pattern is empty (A.8.1)";
- a replication count that does not fold (`decl.foldRef`) to a non-negative integer -> E0223 "replication count in an assignment
  pattern is not a non-negative constant" (a parameter folds: `..._count_over_parameter.va` is legal);
- a slice bound outside the declared range -> E0310 "index {d} is outside `{s}[{d}:{d}]`";
- the target is an array **parameter** (`Bind` of a `.param` declaration with `dims`) -> E0312 "array parameter `{s}`";
- a run-time **leading** subscript of a sub-array (`slice_index_is_dynamic`: `A[i]` of a 2-D `A`): each of the `n` result cells is
  the existing `array.zig` run-time element (`Element{ .at = .runtime }` with the flat index `i_off * n + k`), built by calling
  `array.element`'s index arithmetic per cell; writes the same through `array.store`.
A whole-array read loads every slot (`.load`), a write assigns every slot; values are computed **before** any slot is written
(so `A = '{A[1], A[0]}` swaps: lower all `valuesOf` first).
Call sites:
1. `control.zig` `stmt`, arm `.store`: `if (try aggregate.assign(s, b, x.lhs, x.rhs, src)) return;` before today's path
   (decide by the **target**: `cellsOf(lhs)` non-null with more than one cell or with `dims.len != 0`).
2. `control.zig` `assignTo`: target tag `.replicate` -> E0317 (today only `.concat`); `.slice*` reaching here (a write-back of a
   function output, C17) -> `aggregate`.
3. `expr.zig` `inst`: `.pattern`, `.pattern_repl` in a scalar position -> E0509 "assignment pattern is only legal where an array is
   expected" (replaces the E0512 refusal); `.slice*` in a scalar position: a one-cell slice is its element, else E0509-class refusal
   stays E0512 only if the old side accepts it: the old `lowerIndex` (`src/analog/expr_select.zig`) raises E0330 for a non-name base.
4. `param.zig` `declareArray`: the initialiser through `aggregate.valuesOf`-style flattening over **constants**: replace the
   pattern walk that raises E0349 with: flatten the pattern with replication (`'{3{1.0}}`, `'{2{'{1.0, 2.0}}}`), counts folded in
   the instance; E0349 stays for an initialiser that is not a pattern at all.
5. `op.zig` `vectorArg` (filter coefficients and `noise_table`'s vector): accept a `.slice*` of a parameter array through
   `cellsOf` (E0310 when out of range).
6. `string.zig` `concat`: the non-string forms. `{a, b}` of sized integer constants and `{n{...}}` fold to one integer
   (IEEE 1364 §5.1.14; `src/Sema/bits.zig` already computes a sized concatenation's width for `$display`): value = the operands'
   bits concatenated msb first when every operand is a sized literal or a folded sized constant; a real operand -> E0327 "only sized
   constants and strings can be concatenated"; an unsized operand (`{1, 2}`) -> E0216 "concatenation operand has no bit width"
   (`bits.checkSized` raises E0216 already on the print path: call it); a zero replication `{0{x}}` contributes no bits
   (`replication_zero_effect.va`). Result wider than 63 bits -> today's E0130-class refusal (keep E0512 with the same text until a fixture needs it).

**Red first.** `expectTables` + the value helper: `real A[0:1], B[0:1]; analog begin B = '{1.0, 2.0}; A = B; I(p) <+ A[1] * V(p); end` (conductance 2);
`parameter real c[0:2] = '{3{1.5}};` (rows `param c[0]..c[2]` as today's array parameters print); `expectCode` for E0429, E0894, E0223, E0509, E0312, E0317, E0327, E0310.
Planted fault: write slots as the values are computed (the swap test `A = '{A[1], A[0]}` goes red).

**Commands.** `test-sema`; `diff-lower -Dlower-dump='pattern_empty|assignment_pattern|dynamic_multidim_order|array_assignment|concatenation_real|noise_table_p|partial_slice|replication_|slice_index|array_parameter_assigned|assignment_array_mismatch'`; `diff-comp -Dcomp-filter='concatenation_unsized'`.

**Traps.** The held analysis (`src/Sema/held.zig`, plan lower-numbers') walks `.store` targets through `discrete.base`: a whole-array
store writes every element; check `held.zig` treats a `decl_ref` target bound `.array` as a write of the array (it should, by name).
`control.operands` (the Vir operand iterator used by `hasFamily`, `discrete.analogReads`) must yield a pattern's elements
(it does for `Refs` lists per its doc). `control.zig`: after C2, C3.

---

### C17. Array formals and actuals of analog functions (14 lower, 12 comp; size L; depends on: C16)

**Lines.** va/ch04 `function_array_inout_pattern`, `function_array_inout_pattern_actual`, `function_array_output_pattern`,
`function_array_slice_actuals`, `noise_source_inside_array_pattern_argument`; va/ch05 `ddt_inside_array_pattern_argument`,
`timer_body_array_function_controls`; ams/ch05 `timer_body_array_function_controls`; va/ch09
`strobe_flow_read_inside_array_pattern_argument`, `table_snapshot_function` (legal: new E0512, some with E0316/E0313/E0309/E0815);
va/ch04 `function_array_inout_pattern_size_rejected`, `function_array_inout_scalar_actual_rejected`,
`function_array_output_pattern_size_rejected`, `function_array_output_scalar_actual_rejected` (old E0511).

**Root cause (VERIFIED by reading `src/Sema/func.zig` `call`).** Every formal gets **one** slot (`slot.* = .{ .alloc = try decl.addAlloc(s, ty), .ty = ty }`)
whatever its declaration; an array formal (`input [0:1] a; real a[0:1];` / `real a[0:1]`) is then a scalar: the body's `a[0]` raises
"a bit or part select of a scalar", a pattern actual raises "`pattern` is not lowered", the write-back of an `output` raises E0316.

**Old design (oracle).** `src/analog/func.zig` `inlineUserFuncPre` (array formals: one cell per element, the actual's cells copied
in for `input`/`inout`, copied back for `output`/`inout`; §4.7.2.3 "the actual shall be an array of the same size or an assignment
pattern"), E0511 "`{s}()` argument `{s}` needs {d} elements".

**The edit (`func.zig` `call`).**
1. A formal's shape: `fn formalDims(vir, fd: Inst.Function, formal: Inst.Index) Vir.Body`: the `dims` of the formal's own `Inst.Io`,
   else of the `.variable` in `fd.body` whose `decl.canonical` is the formal (the function declares `real a[0:1];` after
   `input a;`). Non-empty -> an **array formal**.
2. For an array formal, instead of one slot: `try decl.declareArray(s, unit, decl.canonical(vir, formal), dims, ty)` (it mints
   contiguous slots, registers `device.arrays` and binds `.array`); note `declareArray` binds under the key passed: use the formal's
   canonical declaration, the same key `call` binds scalars under. Because the function is inlined at every call, the bind is
   replaced per call (as scalars are today).
3. The actual, for `input`/`inout`: `const cells = unit.binds.get(key).?.array` as `aggregate.Cells`;
   `const vals = (try aggregate.valuesOf(s, b, args[k], cells, src)) orelse return expr.poison;` then assign each slot. The actual is
   an array name, a slice, or a pattern (C16 handles all three and lowers a `ddt(...)`, a noise source or a flow read **inside** a
   pattern element as an ordinary expression in the caller's block: the three `*_inside_array_pattern_argument` fixtures).
   A scalar actual, or an element count that differs -> E0511 "`{s}()` argument `{s}` needs {d} elements" (not E0429: catch the
   mismatch here before `valuesOf`, by comparing `aggregate.cellsOf(actual)` / the pattern's flattened length with the formal's).
4. Write-back for `output`/`inout`: the actual must be an lvalue aggregate: `aggregate.cellsOf(s, b, args[k], src)` non-null of the
   same count -> assign each actual cell from the formal's slot; a pattern actual for an `output`/`inout` formal is a list of
   lvalues (`'{x, y}`): `function_array_output_pattern.va` is legal on the old side, so write element `j` of the formal to pattern
   element `j` through `control.assignTo` (each element must be a name or an element; a non-lvalue element -> E0316).
5. `output` array formals start at zero per element (today's `zeroOf(ty)` per slot; a string array's zero is `""`: plan lower-numbers
   owns the `zeroOf(.string)` fix, do not duplicate it here).
`table_snapshot_function` (new E0815 + E0512): `$table_model(x, arr_x, arr_y, "1L")` whose data arrays are a function's array
formals; after 1-4 the arrays are `.array` binds and `src/Sema/table.zig`'s array-source path applies. HYPOTHESIS; settle with the dump.
`timer_body_array_function_controls` (both): arrays passed to a function inside a timer body; after 1-4 no code remains
(HYPOTHESIS; the held rows for arrays are one row with a count, already normalised by the harness).

**Red first.** `expectTables` + value: `analog function real sum2; input a; real a[0:1]; sum2 = a[0] + a[1]; endfunction ... real v[0:1]; analog begin v[0] = 1; v[1] = 2; I(p) <+ sum2(v) * V(p); end` (conductance 3);
the same with the actual `'{1.0, 2.0}`; an `output` array formal written back. `expectCode`: a scalar actual (.E0511); a 3-element pattern for a 2-element formal (.E0511).
Planted fault: copy the actual's cells in reverse order.

**Commands.** `test-sema`; `diff-lower -Dlower-dump='function_array_|inside_array_pattern_argument|timer_body_array_function_controls|table_snapshot_function'`.

**Traps.** `s.device.arrays` gains a row per array formal per inlined call (slots are minted per call today for scalars too):
a function called in a loop body is inlined once (the loop is an Air loop), so the count is bounded by call sites.
`func.zig` is also edited by C14 row f (hierarchical call): C17 first.

---

### C18. Array declaration and subscript codes; reg selects read from analog (15 lower, 13 comp; size L; depends on: C9, C16)

**Lines and edits.**

| # | fixture | fresh | new site | edit | old oracle |
|---|---|---|---|---|---|
| a | va/ch03 `array_bound_not_constant_rejected`, `nonconstant_array_dimension` | old E0308 (+E0309); new E0352 (+E0512) | `src/Sema/decl.zig` `declareArray`: `return s.fail(.E0352, ..., "an array bound is not constant", ...)` (two sites) | `.E0308` "in the bounds of `{s}`"; and bind **nothing**: a later `vals[k]` then reaches `array.zig` `element`'s "a select of a name with no slot" (E0512): there, when the base declaration is a `.variable` or `.param` with `dims.len != 0` (an array whose declaration failed) -> E0309 "`{s}`" instead | `src/analog/shape.zig` `dimsBounds` |
| b | va/ch03 `array_extra_subscript_rejected` | old E0356, new E0309 | `array.zig` `element`: `if (n != arr.dims.len) E0309 "{d} subscripts for {d} dimensions"` | `n > arr.dims.len` -> `.E0356` "`{s}` is declared with {d} dimension(s) and is indexed with {d}"; `n < arr.dims.len` in a scalar position stays E0309 (C16 handles the sub-array positions before this is reached) | `src/analog/lvalue.zig` `checkSubscriptCount` |
| c | va/ch03 `real_scalar_is_not_indexable_rejected` | old E0309, new E0512 | `array.zig` `element`: `if (bind != .array)` "a bit or part select of a scalar" | when the bind is a `.slot` of type real or string, or a `.param` that is not an integer/reg vector -> `.E0309` "`{s}`" ("identifier is not an array"). An **integer** variable's bit select and a reg's select are row g | `src/analog/expr_select.zig` `lowerIndex` |
| d | va/ch04 `nonfinite_array_subscript_rejected` | old E0310, new {} | `array.zig` `element`, the constant-subscript branch: `const k = c.asIntExact() orelse return null;` returns **silently** | a constant subscript with no integer value (inf, NaN) -> E0310 "subscript {d} of `{s}` has no integer value, so it lies outside every dimension" | `lvalue.zig` `checkSubscripts` |
| e | va/ch03 `array_past_2_20_elements` | old {}, new E1015 (+E0512) | `decl.zig`: `const array_cells_max: u64 = 1 << 16;` in `declareArray` | the recorded decision (research/lower.md §10 Q8): lift the cap; cells are `u32`. Simplest correct form now: `array_cells_max = 1 << 24` (16.7M slots; each slot is one Air `alloc`), E1015 past it. The fixture needs 1,048,577. HYPOTHESIS that codegen and `Air.interp` handle a 1M-slot array in the gate's memory budget: measure `vera-next --emit-zig` on the fixture (wall time and RSS, `/usr/bin/time -v`) before raising the cap; if it does not fit, keep the cap and report: the memory-backed `Bind.mem` is a separate feature, not this card | old: no cap |
| f | va/ch03 `dynamic_multidim_parameter_index` | old {}, new E0512 "an array of more than 8 dimensions" | `array.zig` `element`: `var subs: [8]Inst.Ref` | the old limit is the same 8 (`shape.max_stack_dims = 8`) for the **stack** buffer, with an arena fallback (`shape.subscriptBuf`): use `s.arena.alloc(Inst.Ref, depth)` when the chain is longer than 8 (count the chain first; bound `expr.depth_max`) | `src/analog/shape.zig` `subscriptBuf` |
| g | ams/ch07 `discrete_bus_part_select_31`, `discrete_bus_part_select_above_31`, `wide_reg_part_select_above_31`; ams/ch08 `delayed_blocking_assignment_target_at_resume` | old {}, new E0512 ("`slice` is not lowered", "a bit or part select of a scalar") | `expr.zig` `inst` (`.slice*` refused) and `array.zig` `element` (`bind != .array`) for a **reg** or integer the digital side owns, read by the analog block | new file `src/Sema/regsel.zig`: `pub fn read(s: *Sema, b: *Block, r: Inst.Ref, src: Inst.Ref) Allocator.Error!?Value`: `r` is `.elem`/`.slice*` over a `decl_ref` whose bind is `.param` of a `.variable` with storage `reg` (or `integer`) in `unit.discrete`: with the declared packed range `[msb:lsb]` (`Inst.Variable.range`, folded) and constant select bounds: value = `(word >> pos) & mask` built with `.shr`, `.bitand` on the card row's value (`s.param_args.items[row].ref`); a select entirely outside the range reads 0 with E0310 as the old `outsideRange`; a reg wider than 32 bits is carried in extra card rows `<name>__w<k>` (`k >= 1`, 32 bits each, old `ir.names.wordField` = "{s}__w{d}"), declared in `discrete.zig` `declare` right after the name's row and before its `__xz` row: `Unit.words: AutoHashMapUnmanaged(Inst.Index, struct { first: Air.Device.Param.Index, n: u32 })`; a select spanning words combines them. Called from `expr.inst` for `.elem` (before `array.element`) and `.slice*` | `src/analog/expr_select.zig` `lowerIndex`, `regWordValue`, `selectPos`, `outsideRange`; `src/analog/discrete_input.zig` lines 200-218 |
| h | ams/ch07 `discrete_bus_over31_rejected`, `discrete_bus_part_select_32_rejected`; ams/ch09 `reject_clog2_reg_width` | old E0222, new {} / E0512 | a whole reg wider than 31 bits, or a select of 32 or more bits, read as an analog integer | in `regsel.read` and in `expr.zig` `bindValue` for a `.param` bind of a discrete reg: the read's width (the reg's declared width for a whole read; the select's width) `>= 32` -> E0222 "this analog access reads {d} bits" (§7.3.1 Table 7-1: a bit grouping converts to an integer; VerA's integer is 32-bit; the fixture names say 31 is the last legal width). E0222 is listed under `.codegen` in `tests/differential/stages.zig`: move it to the `.sema` list (the recorded decision, research/lower.md §10 Q10) in the same commit | `expr_select.zig` (grep `E0222`) |
| i | ams/ch09 `clog2_reg_analog_conversion` | old {}, new E0512 "a digital array the analog block reads" | `discrete.zig` `declare`: the `dims.len != 0` refusal | one card row per element, named `<name>[k]` for each declared `k` of a **one-dimensional** digital array (constant bounds, at most 4096 elements: old `max_discrete_elems`), bound as `Bind.array`-like read-only cells: simplest is a second `Unit` map `discrete_arrays: AutoHashMapUnmanaged(Inst.Index, struct { first: Air.Device.Param.Index, lo: i64, len: u32 })` read by `regsel.read`/`array.element` for a `.param`-array base: a constant index is that row's value, a run-time index a `select` chain over the rows (bounded by 4096); a second dimension -> E0437 as the old side | `src/analog/discrete_input.zig` `declareDiscreteArray` |

**Red first.** `expectCode` for a-d, h (`reg [31:0] r; initial r = 1; analog I(p) <+ r;` -> .E0222); `expectTables` for g
(`reg [39:0] w; ...; analog I(p) <+ w[35:33] * V(p);` -> rows `param w`, `param w__w1`) and f (a 9-dimensional array element read).
Planted fault: g, shift by `pos + 1`.

**Commands.** `test-sema`; `diff-lower -Dlower-dump='array_bound_not_constant|array_extra_subscript|array_past_2_20|dynamic_multidim_parameter|nonconstant_array_dimension|real_scalar_is_not_indexable|nonfinite_array_subscript|discrete_bus|wide_reg_part_select|delayed_blocking_assignment|reject_clog2_reg_width|clog2_reg_analog'`; `diff-digital-exe` (rows g, i add card rows the mixed runner must write: if the runner does not know `__w<k>`, the fixture moves to the digital lists; report).

**Traps.** Row a's rename must not turn a **net** range's E0352 (`net.zig` `vectorRange`) into E0308: only `declareArray`.
`discrete.zig` `declare`'s row order per name is now: `[__1b]` (C11), name, `__w1..`, `[__xz]` (C10): keep that order; it is the old one
(`discrete_input.zig` lines 180-226). `stages.zig`'s table is exhaustive by construction: moving E0222 is a one-token edit in two lists.

---

### C19. Reactive flow source read back; a factor over a sum of `ddt` (4 lower, 4 comp; size M; depends on: C3)

**Lines.** va/ch05 `branch_flow_probe_includes_the_reactive_part` (new E0512 "a read of a reactive flow source"),
`analysis_or_constant_primaries`, `conditional_ddt_contribution_static` (new E0514 "`ddt`" + that E0512),
`reactive_sum_under_a_factor` (new E0512 "a reactive term of this shape").

**Root causes (VERIFIED: each message's site was read).**
1. `src/Sema/access.zig` `access`, arm `.flow`: a flow read of a branch this instance contributes flow to returns the retained
   resistive sum, and refuses when the row has a reactive half (`if (s.react_written.contains(row)) { E0512 }`). §5.4.2.2: the flow of
   a source branch is its whole value: `resist + ddt(react)`. Edit: `const r = load(row.resist); const q = load(row.react);`
   `value = r + op.ddt(s, b, q)` (`src/Sema/op.zig` private `fn ddt(s: *Sema, b: *Block, x: Ref) Allocator.Error!Ref` mints the
   operator unknown from an Air operand: make it `pub`), then today's `mfactor.scaled(...)` and sign. Old: `src/analog/expr_access.zig`
   `flowAccum` and its caller ("the reactive half through one `ddt`").
2. E0514 under a **static** condition. `op.zig` `checkPlace` raises E0514 when `b.runtime != 0`; `runtime` grows when a condition is
   not `op.isStatic`. Two holes in `isStatic`: (a) `.block => false`: `a && b` and `c ? x : y` lower as an Air `block`
   (`expr.zig` `shortCircuit`, `ternary`), so `use_cap && analysis("tran")` is "not static" although both operands are.
   Edit: `Sema.static_blocks: std.AutoHashMapUnmanaged(Air.Inst.Index, void) = .empty`; `shortCircuit` puts `blk` when
   `isStatic(s, a, 0) and isStatic(s, r, 0)`; `ternary` when the condition and both arm values are static; `isStatic`:
   `.block => s.static_blocks.contains(i)`. (b) the static calls: today `analysis`, `$param_given`, `$port_connected`; the old list
   (`src/analog/static.zig` `static_calls`) also has `$temperature`, `$vt`, `$mfactor`, `$xposition`, `$yposition`, `$angle`,
   `$hflip`, `$vflip`: add them (compare `x` against each `SysFn.Tag`'s integer, or build a comptime `std.EnumSet(SysFn.Tag)`).
   `p.potential.abstol` (a nature attribute) is already a constant. An array **parameter** element `ca[1]` must be static:
   `.load => s.static_loads.contains(i)`; `array.zig` `load` of a parameter array's slot is not registered. HYPOTHESIS; settle:
   after (a) and (b), `vera-next --lint va/ch05/analysis_or_constant_primaries.va`; if E0514 remains, register the `load` in
   `s.static_loads` in `array.load` when the array is a parameter's (its slots are assigned once in the prologue from card rows).
3. `src/Sema/reactive.zig` `term`: `c * (ddt(a) + ddt(b))` and `c * -(ddt(a) - ddt(b))` hit the `else` refusal: a `.mul` whose
   `ddt`-holding operand is a sum. Edit in `reactive.split` (the caller that walks the `+`/`-`/unary-minus spine and calls `term` per
   addend): thread a pending coefficient: `fn splitScaled(s, b, r, negate, coeff: ?Ref, out)`; at a `.mul` whose one operand
   contains a `ddt` (`containsDdt`) and is itself `.add`/`.sub`/`.neg`/`.pos`, lower the other operand once as a real, multiply it into
   `coeff`, and recurse into the sum with it; at a leaf term apply `coeff` with the existing `mulCoeff(s, b, &t, coeff, .fmul)`;
   a resistive addend under a coefficient is `coeff * value`. Same for `.div` with the sum on the left (`.fdiv`).
   Depth-bound the recursion with `expr.depth_max`. Old: `src/analog/reactive.zig` (the distribution of a factor over a reactive sum).

**Red first.** `expectTables` + value: `branch (p, n) cap; analog begin I(cap) <+ 1n * ddt(V(cap)); $strobe("%g", I(cap)); end`
(no code; one extra `ddt$` operator unknown for the read); `parameter integer use = 1; analog if (use && analysis("tran")) I(p) <+ 1n * ddt(V(p));` (no E0514);
`I(p) <+ 1p * (ddt(V(p)) + ddt(V(q)));` -> `charge_sites` 2 (compare with the hand-distributed form's rows through `expectTables`).
Planted fault: 2(a), put every `shortCircuit` block in `static_blocks` (a run-time `&&` then hides E0514: the existing E0514 test at
`lower_test.zig` "an analog operator under a condition that moves is E0514" goes red).

**Commands.** `test-sema`; `diff-lower -Dlower-dump='branch_flow_probe_includes|analysis_or_constant_primaries|conditional_ddt_contribution_static|reactive_sum_under_a_factor'`.

**Traps.** `op.isStatic` also decides `Block.runtime` for C2 row h and C8 rule 2: widening it changes those verdicts in the legal
direction only; run the whole `diff-lower`. Item 1 adds an operator unknown per reactive flow **read**: the old side adds one too
(HYPOTHESIS on the row name and position; the dump shows it).

---

### C20. Three stale lines to re-measure; run-time `$simprobe` names (4 lower, 2 comp; size S; depends on: plan lower-numbers' LN0, LN2, LN6, LN8)

The reason text of these lines is stale or the difference is a ruling. One slot settles all four:
`tools/build-slot.sh $W diff-lower -Dlower-dump='function_return|clog2_nested_contexts|connect_insertion_upper_from_ooc_below|simprobe_runtime_name_resolves' > u.log 2>&1; echo $?`
(the dump prints both sides' codes and tables; a values difference is printed as the fixture's reason in the summary only when the
fixture is **removed** from `lower.xfail`: remove the four lines for this run and read the four `FAIL` lines).

| fixture | fresh | hypothesis | then |
|---|---|---|---|
| va/ch04 `function_return` | codes equal (old {}, new {}) | `Air.Verify: types`: the fixture declares `analog function string untouched_string` with an empty body; `src/Sema/func.zig` `zeroOf` returns the **integer** zero for `.string` (`.string => .zero`) | plan lower-numbers' LN2(c) fixes `zeroOf`: run after it; agreement -> delete the line; else replace the reason with the printed one |
| va/ch09 `clog2_nested_contexts` | codes equal | a `values:` difference in one of the 30 `$clog2` display operands (context-determined widths, `sign.clog2Width`) | run after plan lower-numbers' LN8 (integer widths, `$clog2`); then as above |
| ams/ch07 `connect_insertion_upper_from_ooc_below` | codes equal; no `Model` field differs | a `tables` difference in node rows (an out-of-context discipline declaration `cuo_d l1.port;` moves which port the bridge sits on) | plan lower-numbers' LN6 (an out-of-context declaration is no node) is the likely fix: run after it; then as above |
| va/ch09 `simprobe_runtime_name_resolves` | old {}, new E0823 | VERIFIED: `src/Sema/simprobe.zig` `lower` refuses any name that does not fold (E0823, "fallback or not") | the edit below |

**Run-time `$simprobe` names (the LRM and the old side agree, so this is a fix, not a ruling).** §9.16: "The arguments inst_name
and param_name are string values, either a string literal, string parameter, or a string variable"; "If the optional expression
is supplied, its value will be returned in lieu of raising an error". Old oracle: `src/analog/hier_name.zig`
`lowerSimprobeRuntime`: the design is flat, so the names a run-time string can resolve to are finite; the probe is a `select`
chain comparing the string with each candidate, the fallback last; with **no** fallback a run-time name is E0823 (kept).
Edit `src/Sema/simprobe.zig` `lower`, replacing the E0823 block:
1. For each of `args[0]`, `args[1]` that does not fold to a string: `const v = try expr.lower(s, b, arg);` `v.ty != .string` ->
   E0823 (today's text). No third argument (`args.len < 3 or args[2] == .none`) -> E0823 (today's text): a miss would be a
   run-time error VerA cannot raise.
2. Candidates: the caller's siblings are the units whose `prefix` is `parentPrefix(unit.prefix) ++ <name> ++ "."` with no further
   `.` in `<name>` (scan `s.units`; a folded `inst` keeps only that one). For each, the names `resolve(s, b, path)` can answer:
   a folded `param` gives the one path; a run-time `param` enumerates the sibling's module-level `.param` and `.variable`
   declarations (`for (u.vir.body(u.module.params)) ...` and `u.module.body`). Collect `struct { inst: []const u8, param: []const u8, value: Value }`
   for every path `resolve` answers, then sort by `(inst, param)` (`std.mem.sort`; the chain must be the same every run).
3. `var out = try expr.coerce(s, b, try expr.lower(s, b, args[2]), .real);` then per candidate:
   `var hit = try expr.coerce(s, b, c.value, .real);` a run-time `param`: `hit = select(strEq(param_v, c.param), hit, out)`; a
   run-time `inst`: `hit = select(strEq(inst_v, c.inst), hit, out)`; `out = hit`. `strEq` is `string.zig` `compare(s, b, .eq, x, const_str)`;
   `select` is `op.zig`'s private `select(s, b, c, x, y)` (make it `pub`). No candidate at all: return the fallback.
The pinned unit test `lower_test.zig` "§9.16 a `$simprobe` name a string variable holds is known only at run time: E0823, fallback or not"
changes with it: with a fallback the probe lowers (assert the select chain's value for a matching and a missing name through the
value helper); without one it is still E0823. Red first: that rewritten test fails before the edit. Planted fault: sort the
candidates descending (two runs of the test compare the Air text: must be identical; and a two-candidate value test catches a
swapped arm). Commands: `test-sema`; the dump of `simprobe_runtime_name_resolves`; `diff-codegen -Dcodegen-filter='simprobe'`
(string compares at run time must build). Traps: `va/ch09 reject_9_16_simprobe_unresolved_without_fallback.va` stays E0817;
a paramset output variable shadows a module variable of the same name (`s.ps_outputs`, `s.ps_hidden`): `resolve` already orders them.

Traps for the three re-measured lines: do not delete a line whose fixture still differs.

## 3. File-conflict order

Cards that edit the same file serialize in the order given (left lands first). `LNx` is a card of
`research/plan/lower-numbers.md`. Every card also appends fields to `src/Sema.zig` (`Sema`, `Unit`, `Block`, `Bind`): append at the end
of the struct and rebase; those merges are mechanical.

| file | order |
|---|---|
| `src/Sema/syscall.zig` | C1 -> C2 (one arm, row c) -> C3 (`arity`) -> C7 (`potential`/`flow`) -> C8 (alias dispatch) |
| `src/Sema/control.zig` | LN2 (`assignTo`, `local`) -> C2 (`stmt`, `eventWait`, `eventExpr`: no function of LN2's) -> C3 (`assignTo` slot_consts, `block` attributes) -> C4 (`assignTo` E0312) -> C11 (`eventExpr`, `eventWait`) -> C16 (`stmt` `.store`) |
| `src/Sema/expr.zig` | C2 (`binary` split, reductions) -> C4 (`declRef`) -> C7 (`callExpr`) -> C10 (`===` hook) -> C11 (`declRef`, one line) -> C14 (`callExpr` `.field`) -> C16 (`inst` patterns) -> C18 (`inst` selects) -> C19 (`shortCircuit`, `ternary`) |
| `src/Sema/access.zig` | C7 -> C6 (`nodeOf` codes, `branchOf`) -> C13 (`portOf`, `portFlow`) -> C14 (`target`) -> C19 (`access` flow arm) -> C8 (`probeOf`) |
| `src/Sema/contrib.zig` | C3 -> C7 -> C14 (row j) -> C8 (step 2) |
| `src/Sema/discrete.zig` | LN5 (`mark`, `declare`, `isMixed`, `plain`) -> C9 -> C10 -> C11 -> C18 (words, digital arrays), all in `mark`/`declare`; C7 (`continuous`) and C12 (`switchTerminals`) are functions of their own and merge either way |
| `src/Sema/portbind.zig` | LN4 -> C9 -> C13 |
| `src/Sema/net.zig` | LN6 -> LN4 -> LN3 -> C6 (`declareNet`, `nets`) -> C9 (`ports`) |
| `src/Sema/param.zig` | LN8, LN7a -> C1 (row k) -> C4 -> C7 (item 7) -> C14 (row h) -> C15 (`addRow` pub) -> C16 (`declareArray`) |
| `src/Sema/decl.zig` | `run`: LN7a -> LN3 -> LN5 -> C11 (the lowering order, `discrete.sites`) -> C13 -> C14; other functions, any time: C5 (`eachItem`), C15 (`Lowering.item`, after C5), C18 (`declareArray`) |
| `src/Sema/variable.zig` | LN2 -> C3 (row j) -> C15 |
| `src/Sema/func.zig` | LN2 (`zeroOf`) -> C17 -> C14 (row f) |
| `src/Sema/array.zig` | C2 (row k) -> C16 -> C18 |
| `src/Sema/op.zig` | C3 -> C16 (`vectorArg`) -> C19 (`ddt` pub, `isStatic`) -> C20 (`select` pub) |
| `src/Sema/string.zig` | C1 (`slotType` pub) -> C16 (`concat`) |
| `lib/std/vams/` (`AstGen/stmt.zig`, `AstGen/decl.zig`, `Vir/Inst.zig`) | C3 only; LN6 edits `AstGen/decl.zig` and `Inst.Net.flags`: LN6 -> C3 |
| single-owner files | `hier.zig` C14; `paramset.zig`, `defparam.zig`, `genfor.zig` C5; `kernel.zig`, `sign.zig`, `discrete_check.zig` C1; `indirect.zig` C2; `reactive.zig` C19; `case.zig`, new `case_eq.zig` C10 (C11 adds one line to `case_eq.zig`); `branch.zig` C6; `connect.zig` C12 (C8 makes `compat` pub); `condbr.zig` C8; `simprobe.zig` C20; new `alias.zig` C8, `aggregate.zig` C16, `regsel.zig` C18, `finite.zig` C3, `source_check.zig` C14; `tests/differential/stages.zig` C18; `tests/differential/lower.rulings` C15; `src/next/Compilation/frontend.zig` C21 |

**Waves** (cards in one wave touch disjoint functions and can run in parallel, one worktree each; a wave starts when the cards it
depends on have merged):

| wave | cards | note |
|---|---|---|
| 1 | C1, C2, C5, C21 | C1 and C2 both touch `syscall.zig`: C2's row c is one line in the `.event` arm; let C1's implementer apply it, then the two are disjoint |
| 2 | C3, then C4 | both edit `control.zig` `assignTo`: serialize; C15 may start beside C4 (it needs C4's `param.zig` and C5's `decl.zig`) |
| 3 | C7, C15 | |
| 4 | C6, C16, C9 | C9 needs LN4(a), LN5 and C7's `continuous`; C6 needs LN6, LN4, LN3 (`net.zig` `nets`); C6 and C9 touch different functions of `net.zig` |
| 5 | C10, C13, C17 | |
| 6 | C11, C14, C18, C19 | C11 needs LN5 and C10; C14 needs C13, C15, C17 and LN6; C18 needs C10's row order in `discrete.declare` |
| 7 | C12 (needs LN4(b), C9, C10), C8 (needs C7, C13), C20 (needs LN0, LN2, LN6, LN8) | |

Two cards that are always safe together: **C21** with anything (the driver only); **C5** with **C1** (elaboration and generate
walk against system calls: no shared file). The pair to keep apart: **C9/C10/C11** (one lane, `discrete.zig` `mark`/`declare`,
whose row order is the oracle's subject).

**Against plan lower-numbers' implementer** (its order: LN0, LN8, LN2, LN7a, LN6, LN4, LN3, LN1, LN7b, LN5, LN13; it no longer
has LN11 or LN12). Its files: `tests/differential/lower.zig`, `lower/tables.zig`, `build/rewrite.zig`, and under `src/Sema/`:
`net.zig`, `portbind.zig`, `decl.zig` (`run`), `param.zig`, `paramset.zig`, `param_paramset.zig`, `format.zig`, `eval.zig`,
`eval_fn.zig`, `walk.zig`, `control.zig` (`assignTo`, `local`), `variable.zig`, `func.zig` (`zeroOf`), `discrete.zig`,
`resolve.zig`; `src/Zcu.zig`, `connect.zig` (`preorder`), `lib/std/vams/Vir/Inst.zig`, `AstGen/decl.zig`.
- Touches none of them: **C21**. Start at once.
- Share a file but no function, so they also start at once and rebase mechanically: **C1** (`param.zig`: a `$clog2` walk in
  `declare`; LN8 edits `asType`, LN7a the alias rows), **C2** (`control.zig` `stmt`/`eventWait`/`eventExpr`), **C5** (`decl.zig`
  `eachItem`; `paramset.zig` `resolve`'s `ps_override` loop, which LN7b's `Picked.levels` change also passes through: whichever
  lands second re-reads that loop), **C7** (`discrete.zig` `continuous` only), **C19**, **C16**, **C17** (`func.zig` `call`, not
  `zeroOf`) once their own dependencies are in.
- Wait for a named lower-numbers card: **C3** and **C4** for LN2 (`control.zig` `assignTo`), **C15** for LN2 (`variable.zig`),
  **C6** for LN6, LN4, LN3, **C13** for LN4, **C14** rows e, h for LN6, **C9**, **C10**, **C11**, **C18** for LN5 (C9 also LN4),
  **C12** for LN4(b), **C20** for LN0, LN2, LN6, LN8. Every card uses LN0's `-Dlower-filter`/`-Dlower-why` once it is in.

## 4. Open questions (each with the recommended decision)

1. **`lib/std/vams/` edits from a lowering card (C3 rows f, i).** `leftmost` gains `.call => data.node_and_extra[0]` (an attribute
   on a `<+` is dropped today) and `Inst.Name` gains `attrs` (a genvar's attributes). The package is the front end's.
   Recommendation: C3's implementer makes both (4 lines of AstGen, one field), gated by `test-vams` and `diff-astgen`; the lead
   tells the front-end owner. Row f changes behaviour for every attributed contribution in the corpus (`vera_interp`, `vera_lte`,
   `vera_timepoint`, `vera_nodiff` on a `<+` start to apply), so C3 runs the whole `diff-lower` and `diff-codegen`, not a filter.
2. **Array cell cap (C18 row e).** research/lower.md §10 Q8 decided "u32 cells and a memory-backed `Bind.mem`". The one fixture
   needs 1,048,577 cells. Recommendation: first raise `decl.zig` `array_cells_max` to `1 << 24` if `vera-next --emit-zig` on the
   fixture stays inside the gate's RSS budget (measure; one Air `alloc` per cell); do `Bind.mem` only if it does not. The decision
   stands either way; this only orders the work.
3. **An instance's own unnamed branch (C14 row a).** Two table shapes are possible (one contribution row per pair with a
   per-instance sum beside it, as the old `unit_accum`; or one row per instance). Recommendation: the old shape, confirmed by one
   dump (`parallel_instances_own_unnamed_branch`) before any code; the card names the table (`Sema.unit_sums`) for it.
4. **Generate-block localparams have no card row (C15).** The old side prints a `param` row for every arm's localparam, selected or
   not. `lower.rulings` already rules this for `paramset_selected_by_generate_localparam.va` (§6.6.2). Recommendation: the same
   ruling line for `generate_blocks_same_localparam_name.va`; no new rows.
5. **D2A and four-state ownership: decided (lead, 2026-12-03).** C11 is the whole D2A feature and C10 the whole four-state
   feature; plan lower-numbers' LN11 and LN12 are absorbed (their fixtures `named_event_from_digital_reaches_analog.va` and
   `receiver_reads_loaded_analog_state.va` are in C11's and C10's lines) and are not implemented from that plan. LN4, LN5,
   LN6, LN7a, LN7b stay there. Two facts the cards now carry from experiments with the old binary: site numbers follow the
   lowering order over the whole design (child before root) and carry no instance prefix; value rows follow the unit order.
6. **215 `rw-lower` plain comp lines are not lowering-code lines (§5).** Recommendation: the lead retags them at the next
   rebaseline (the classes and owners are in §5 and in the TSV), so the `rw-lower` count means what it says.
7. **C21 is the driver's.** `Zcu.File.decl_files` is filled only by a test harness. Recommendation: give C21 to the driver lane
   (plan `drivers`), first wave; it clears 5 comp lines and closes a silent-accept hole (duplicate natures and disciplines compile).
8. **`E0222` owner stage (C18 row h).** Already decided (research/lower.md §10 Q10: `.sema`); listed so the `stages.zig` edit is
   not a surprise in review.

## 5. The `rw-lower` comp lines this plan does not clear (215 of 486 plain lines)

Classified by the line's own text and a fresh `--lint` of a sample; paths are in the TSV with task `not-lower-codes: <class>`.
Partition agreed with plan diag-text: a comp line whose path has a `codes:` line in `lower.xfail` is this plan's; a path in
`lower.xfail` without `codes:` is plan lower-numbers' (except the two fixtures of C10 and C11); every other path is plan
diag-text's to route, and the owner column below names the lane the fix lives in. Seven comp lines whose path is **not** in
`lower.xfail` are nevertheless cleared by cards here and are not in the 215: the five of C21 (E0335 x2, E0342 x2, E0336),
`reject_6_4_1_paramset_access_function` (C5, E0237) and `concatenation_unsized_rejected` (C16, E0216). Plan diag-text's
batch S1 keeps the E0337 x3 and E0519 x3 lines.

| n | class | evidence | suggested owner |
|---:|---|---|---|
| 56 | the new side prints a W0650 the old does not (`old ``, new `warning[W0650]: unit is not provably finite...``) | the line itself | plan diag-text / air passes (`rw-zero`) |
| 50 | §9.4/§9.5 run output differs (`$fopen`, `$fgets`, `$fscanf`, `$fwrite`, monitor, `%h` padding): the device is built with the recording display mode; real I/O is the emit mode | the lines print `got=0 want=...` for descriptors and counts | codegen: TD1 `--display=emit` (TODO.md L16) |
| 28 | the fixture has a `tables` (24) or `values` (4) line in `lower.xfail` that plan lower-numbers owns (the two `tables` fixtures of C10 and C11 are counted in §1) | by path | plan lower-numbers |
| 20 | `exit status old 0, new 1` where `--lint` is clean on both sides (12 are `ch04` relational/logical fixtures, 2 SPICE decks, switch-branch fixtures) | fresh lint: no code on either side | codegen (build or run) |
| 17 | `W0252` gate notice missing because the new parser stops at the gate statement | the line itself (`old warning[W0252] ..., new error[E0207/E0209]`) | front end (`gate_notices`) |
| 11 | per-node `abstol`, nodeset values, `desc`/`units` meta rows (`abstol[p] got=1e-6 want=1e-3`, `meta count got=0 want=3`) | the line itself | `Air.Device` node schema + codegen (research/lower.md T33): unowned today, the lead assigns |
| 9 | run values (`x[k]`, `res[p]`, `t = ... dt = ...`): timers in mixed designs, a digital value's derivative | the line itself | codegen / L11c (timer re-arm) |
| 8 | §9.7 text (`INFO: t=0 ...` prefix, `$finish`/`$stop` report lines) | the line itself | codegen (run) |
| 3 | exit status of a run that ends by `$fatal`/`$error` | by name | codegen (run) |
| 13 | other: `no_discipline_rejected` and two `default_discipline` fixtures (note text of E0337: diag-text), `noise_table_*` duplicate/variable (E0519 missing at run: codegen noise tables), `idt_is_a_charge_site` (lte flag), `vera_scratch_uninit_reads_nan_when_safe`, `integer_parameter_precision_conditional`, `string_replication_parameter_multiplier`, `limit_constant_history`, `reject_A_4_1_module_instance_without_name`, `drive_strength_unsupported`, `receiver_value_set_by_connectmodule`, `analog_initial_before_digital_initial` | read each line | by line: diag-text (3), codegen (5), lower-numbers (3), digital (2) |
