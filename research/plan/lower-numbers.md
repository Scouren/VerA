# Plan: lower-numbers (wrong numbers and malformed Air in `lower.xfail`, L11's oracle holes)

Planner: lower-numbers, 2026-12-03, tree `cand7` @ 60db6428. No build and no test was run. Every
finding is from the source and from the two ready binaries (`vera`, `vera-next`, `--emit-zig`,
one fixture at a time; their `U` enum and `Model` struct stand in for the node and param rows).

Scope: the 66 lines of `tests/differential/lower.xfail` whose reason is not `codes:` (60
`tables row N`, 4 `values:`, 2 `Air.Verify:`), TODO.md L11's T12b and T16b, and three leftovers
(`fold.math.sinh`, the noise-PSD number oracle, `linearOnly`'s guard).

Words used below. OLD = `src/analog`, `src/elab`, `lib/kernels` (the oracle). NEW = `src/Sema`,
`src/Air`, `src/codegen/zig`, `lib/std`. A "row" is one text line of
`tests/differential/lower/tables.zig` (`node`, `param`, `contrib`, `charge_sites`, `held`,
`limit_slots`, `display`). `WT` is the implementer's worktree. `F` is
`tests/conformance/tests`.

**The reasons in `lower.xfail` are stale.** They are written once and never regenerated, and a
reason names only the first differing row. Where a card says STALE, the row the list names no
longer differs and the present difference is unknown until LN0's `-Dlower-why` prints it.

**A line that leaves `lower.xfail` enters diff-codegen.** `tests/differential/codegen.zig` skips
every fixture `lower.xfail` names. So each card ends with a filtered `diff-codegen` on its
fixtures. A new device difference there is a wrong number to fix in the same branch, or, when
it is another card's cause, a `codegen.xfail` line naming that card. Never a silent pass.

## 1. Coverage

66 lines, 66 mapped, 0 left over (`research/plan/lower-numbers.tsv`, columns list, path, task;
made by a script over `lower.xfail`, each line matched by exactly one task's pattern).

| Task | Root cause | Lines | Kind |
|---|---|---:|---|
| LN1 | OLD keeps a constant-seeded `$random` site's seed as hidden held variables `$rng.N.seed`/`.ready`; NEW keeps it per call site in codegen. Same behaviour, different table | 7 | oracle |
| LN2 | variable batch: no `$assigned.<x>` counter (7); a named block's array is never held and its initializer is dropped (1); a string function's return and outputs start as integer 0 (2) | 10 | wrong number, Air.Verify |
| LN3 | an implicit net becomes a row at its parent, not where the first disciplined port reaches it | 7 | row order |
| LN4 | port binding batch: a child port on a parent variable or digital-owned net mints a node (6); a primitive terminal's connect module gets no lower net (2) | 8 | wrong rows |
| LN5 | digital-half batch: digital rows not in OLD's kind order (1); `isMixed` does not look inside generate blocks (1); `plain` refuses an `initial` whose value calls `$clog2` (1) | 3 | wrong rows |
| LN6 | an out-of-context declaration becomes a node (5); an escaped net name collides with a hierarchical or vector-element name (2) | 7 | wrong rows, wrong number |
| LN7a | parameter rows: empty override counted in the §6.4.2 tie-break (1), a defparam'd root parameter stays on the card (1), root system-alias row order (2 + 1 STALE) | 5 | wrong number, row order |
| LN7b | paramset chain levels past the first have no rows (3); a system `aliasparam` below the root has no row (3) | 6 | missing rows |
| LN8 | integer width batch: real to integer saturates where OLD wraps (3), array elements not wrapped (same 3), an untyped parameter's `%d` width (3), `$clog2` of an overridden parameter (1), a discrete net's `%d` width (2) | 9 | wrong number |
| LN11 | no explicit D2A event sites (`__d2a{k}` rows) | 1 (+4 `codes`) | missing feature |
| LN12 | no §7.3.2 x/z plane row (`<name>__xz`) | 1 | missing feature, rides the codes plan's four-state card |
| LN13 | no code: one ruling (1), one STALE line waiting on L11c (1) | 2 | ruling, re-measure |
| **Total** | | **66** | |

Harness and oracle cards with no `lower.xfail` line: LN0 (`-Dlower-filter`, `-Dlower-why`),
H1 (T12b), H2 (T16b), H3 (`fold.math.sinh` draws), H4 (noise-PSD number oracle and
`linearOnly`'s guard).

`codes` lines other cards clear (owned by the codes planner, listed so they are not planned
twice): LN11 clears the four `new E0704` lines `explicit_d2a_reads_post_active.va`,
`guarded_d2a_holds.va`, `posedge_in_an_analog_event_control.va`,
`contribution_under_a_digital_event_rejected.va` (all `verilog-ams/ch07_mixed_signal/`).

## 2. Order

Wrong numbers first, then lines cleared per card.

| # | Card | Lines | Size | Depends on |
|---|---|---:|---|---|
| 0 | LN0 harness filter and why | 0 | S | none; first, every other card uses it |
| 1 | LN8 integer widths | 9 | M | LN0 |
| 2 | LN2 variable batch | 10 | M | LN0 |
| 3 | LN7a parameter rows | 5 | S | LN0 |
| 4 | LN6 out-of-context and escaped names | 7 | M | LN0 |
| 5 | LN4 port binding batch | 8 | M | LN0 |
| 6 | LN3 implicit net order | 7 | M | LN0, after LN6 (both edit `net.zig` `nets`) |
| 7 | LN1 `$rng` oracle | 7 | S | LN0 |
| 8 | LN7b paramset levels and alias rows | 6 | L | LN7a |
| 9 | LN5 digital-half batch | 3 | M | LN0 |
| 10 | LN11 D2A sites | 1 + 4 codes | L | LN5 |
| 11 | LN12 x/z plane row | 1 | S on top of the codes plan's four-state card | codes plan |
| 12 | LN13 ruling and re-measure | 2 | S | LN0; L11c for the timer line |
| H | H1, H2, H3, H4 | 0 | M, M, S, S | none |

## 3. Task cards

Every card: load skill `zig` and the one domain skill the card names; read
`~/Documents/Notes/OmarSiwy.github.io/Resources/skills/zig-performance-fundamentals/SKILL.md`;
stage explicit paths only (never `git add -u`/`-A` in a worktree); gate on the exit code
(`cmd > log 2>&1; echo $?`); builds go through `tools/build-slot.sh WT <step> [args]`.
Common commands, called "the usual gate" below:

```
tools/build-slot.sh WT check
tools/build-slot.sh WT test-sema
tools/build-slot.sh WT diff-lower -Dlower-filter='<a|b>' -Dlower-dump='<a|b>'   # LN0 gives -Dlower-filter
tools/build-slot.sh WT diff-codegen -Dcodegen-filter='<a|b>'
tools/build-slot.sh WT diff-lower            # once, at the end: 0 failures, the XPASS lines deleted
```

`diff-lower` prints `XPASS <path>: agrees now; delete its lower.xfail line` for a cleared line;
delete exactly those lines. The agree count rises by the lines deleted and no new path appears.

---

### LN0. diff-lower: run named fixtures only, and print each listed fixture's present reason

- Lines: 0. Size S. Depends on: nothing. Skill: `test-plan`.
- Why: `diff-lower` runs all 2,629 fixtures (240 s, a heavy slot) whatever `-Dlower-dump`
  names, and the listed reasons are stale. `diff-codegen` already has both switches
  (`-Dcodegen-filter`, `-Dcodegen-why`); this mirrors them. VERIFIED: `build/rewrite.zig:53`
  declares only `lower_dump`; `tests/differential/lower.zig` `runAll` has no filter.
- Edit `build/rewrite.zig`, beside the `lower_dump` option (line 53), two more options on `o`:
  `lower_filter` (`[]const u8`, flag `lower-filter`, "diff-lower: only the fixtures whose path
  holds one of these `|`-separated substrings", default `""`) and `lower_why` (`bool`, flag
  `lower-why`, "diff-lower: print why each fixture lower.xfail names still differs", default
  false).
- Edit `tests/differential/lower.zig` `runAll`:
  - `const filter = options.lower_filter;`. In the fixture loop, first statement:
    `if (filter.len != 0 and !dumped(rel, filter)) continue;` (`dumped` is the existing
    `|`-substring matcher).
  - The STALE loop over `xfail.keyIterator()`: skip a key the filter leaves out
    (`if (filter.len != 0 and !dumped(k.*, filter)) continue;`).
  - Before the loop, drop the rulings the filter leaves out, as `codegen.zig` `runAll` does:
    walk `rulings.map` backwards and `orderedRemoveAt` each key not picked, so
    `rulings.finish` does not call them unused.
  - Where a listed fixture still disagrees (`if (listed) { tally.xfailed += 1; }`): when
    `options.lower_why`, also `try out.writer.print("LISTED {s} {s}\n", .{ rel, why });`.
    The line is `<path> <reason>`, the list's own format, so
    `diff-lower -Dlower-why | grep '^LISTED ' | cut -c8-` is a regenerated `lower.xfail`.
  - Module doc: one sentence each for the two switches.
- Oracle: the harness's own counts. Red first: with `-Dlower-filter=arandom_negative_seed`
  the summary line reads `1 fixtures compared ... 1 listed in lower.xfail, ... 0 failures`
  (before the edit the option is unknown and the build fails). Planted fault: remove the
  filter test from the STALE loop; the same command must fail with 341 `STALE` lines.
- Commands: `tools/build-slot.sh WT check`; `tools/build-slot.sh WT diff-lower
  -Dlower-filter=arandom_negative_seed -Dlower-why` (takes a small lock, not a heavy slot:
  `tools/build-slot.sh` sorts any `-D*-filter=` call that way); then one full
  `tools/build-slot.sh WT diff-lower -Dlower-why > zig-out/lower-why.log 2>&1` and commit a
  regenerated `tests/differential/lower.xfail` (same 342 paths, compare with
  `awk '{print $1}'`, reasons refreshed). Lists expected to change: `lower.xfail` reasons
  only, no path added or removed.
- Traps: shares `tests/differential/lower.zig` and `build/rewrite.zig` with nobody in this
  plan; the codes plan's implementers want it too, so it lands first and alone.

---

### LN8. Integer widths: real to integer, array elements, `%d` width, `$clog2` of an override

- Lines (9): `verilog-a/ch03_data_types/integer_parameter_precision{,_derive,_host,_override,_real_dependents,_real_dependents_host}.va`,
  `verilog-ams/ch09_system_tasks/clog2_inferred_parameter_width.va`,
  `verilog-ams/ch07_mixed_signal/{ddiscrete_net_continuously_assigned,onebit_dac_reads_a_discrete_wire}.va`.
- Size M. Depends on LN0. Skill: `compiler-construction`.
- Five causes, one batch because they share `src/Sema/eval.zig`, `param.zig`, `format.zig`.

**(a) A real given to an `integer` parameter saturates at 32 bits; OLD rounds and wraps.**
VERIFIED. `src/Sema/eval.zig` `toInteger` returns `maxInt(i32)` for any real at or above 2^31.
OLD `lib/frontend/constfold.zig` `parameterValue`: a real that is an exact `i64` after
rounding is `wrap32` of it; one that is not stays real (the case `lower.rulings` already rules
for `integer_conversion_saturates.va`). Spot check, `vera` against `vera-next` on
`integer_parameter_precision_derive.va`: `realwide` (`parameter integer realwide =
4294967297.0`) is 1 OLD and 2147483647 NEW; the fixture's own check wants 1 ("real initializer
rounds and wraps32"). The LRM is silent, so OLD decides.
Edit `toInteger`'s `.real` arm to:

```zig
if (!std.math.isFinite(r)) break :blk null;
const v = @round(r);
// No i64 holds it: VerA's defined answer is the 32-bit ceiling or floor
// (integer_conversion_saturates.va). Anything an i64 holds is exact here,
// and the caller's wrap32 keeps its low 32 bits, as the old parameterValue does.
if (v >= 9223372036854775808.0) break :blk std.math.maxInt(i32);
if (v < -9223372036854775808.0) break :blk std.math.minInt(i32);
break :blk @intFromFloat(v);
```

Update the doc comment (it says "saturated at the 32-bit ceiling/floor for a real too large":
now "for a real no i64 holds"). Callers: `eval.zig` typed-parameter arm `.integer => .{ .int =
fold.wrap32(toInteger(c) ...) }` (already wraps) and `.time` (now keeps 64 bits, which is
`time`'s width); `param.zig` `asType` (cause b).

**(b) An `integer` array parameter's elements are not wrapped to 32 bits.** VERIFIED.
`src/Sema/param.zig` `asType`: `.integer => decl.intern(s, .{ .int = eval.toInteger(c) orelse
0 })` has no `wrap32`. OLD `src/analog/param.zig:660` passes each element through
`parameterConst(ty, c)` (= `parameterValue`). Spot check: `words[0]` (`parameter integer
words[0:2] = '{64'h4142434445464748, ...}`) is 1162233672 OLD, 4702394921427289928 NEW.
Edit: `.integer => decl.intern(s, .{ .int = fold.wrap32(eval.toInteger(c) orelse 0) })`, with
`const fold = @import("std_kernels").fold;` at the top of `param.zig`. Fix its comment.

**(c) `%d` width of an untyped, unranged parameter.** VERIFIED by reading; the two `values:`
lines are this. OLD `src/analog/param.zig` (end of `lowerParamDecl`) sets
`row.source_width = clog2Width(decl.default)` (IEEE 1364-2005 §5.4.1 self-determined width,
the widest operand) and `src/analog/format.zig` `identSize` returns it for every parameter
that is not `hostSizedParam`. NEW `src/Sema/format.zig` `declSize` sizes the default with
`intSize`, the display-operand rule, whose `narrow` answers null for `base & 64'h...` (an
operand wider than 32), so the width falls back to 32.
`integer_parameter_precision_host.va` display 1 operand 2 is `low` (`localparam low = base &
64'h00000000ffffffff`): OLD 64, NEW 32. `_override.va` display 0 operand 2 is `code`
(`parameter code = 1` given `64'h4142434445464748` by the instance): OLD 64 because the
flattened declaration's default IS the override expression.
Edit `declSize`, the `.param` arm's untyped branch (`p.range.len == 0 and p.flags.storage ==
.none`). Keep the first test (a root `parameter` a card can set, whose default folds to an
integer: `return null`, VD-089) but make it root-only: add `unit.prefix.len == 0 and` to its
condition. Replace the `else if (b.len != 0)` body with, in this order:
  1. The instance gave this parameter a value (non-root unit; `given` is
     `s.zcu.instances.items(.given)[@backingInt(unit.instance)]`, an aggregate of `.one`/`.zero`
     per parameter in declaration order; `.none` means nothing given): width 64 when the
     folded value (`decl.foldRef` of the parameter's own `decl_ref`, or its entry of
     `unit.values`) fits neither `i32` nor `u32`, else 32; signed.
     `// ponytail: the override's value, not its expression's width (#(.p(64'h1)) reads 32);
     carry walk.Given.expr's sign.clog2Width on the instance when a fixture needs it.`
  2. The default is one `decl_ref` to another parameter: `return declSize(s, unit, that, depth
     + 1)` (so `copy = code` follows `code`'s instance width). Bound: `depth > depth_max`
     returns `integer`.
  3. Else `w = sign.clog2Width(vir, last) orelse 32` and `signed = if (p.flags.signed) true else
     (sign.signed(vir, last) orelse true)`, where `last = b[b.len - 1].toRef()` and `sign` is
     `@import("sign.zig")` (both functions are pub there and are the ports of OLD's
     `clog2Width`/`clog2Signed`).
The position of the parameter in declaration order, for step 1: count the `.param`
instructions of `unit.module.params` then `unit.module.body` before it, as `param.declare`'s
`at` does (a specify block's specparams are not counted).

**(d) A discrete net read in the analog block prints at its range's width.** VERIFIED.
`declSize`'s `.net` arm returns the declared range's width. Table 7-1 reads a discrete net or
bus as an integer, and OLD `identSize` sizes only a `reg` (`reg_ranges`) and a parameter by
their range; a net falls to the default 32. Fixtures: `ddiscrete [3:0] code;` read as `code`:
OLD width 32, NEW 4. Edit: delete the `.net` arm of `declSize` (the `else => {}` arm then gives
`integer`). Update the function's doc comment ("a net's or parameter's range" becomes "a
parameter's range").

**(e) `$clog2` of an untyped parameter the instance overrides folds at the default's width.**
VERIFIED by reading plus spot check: `clog2_inferred_parameter_width.va` `child.derived`
(`localparam integer derived = $clog2(code)`, `code` given `64'h8000000000000001`) is 64 OLD
and 0 NEW. `src/Sema/eval_fn.zig` `sysCall` uses `sign.clog2Width(env.vir, args[0]) orelse 32`,
which for a `decl_ref` to `code` is its written default `4'h1`, 4 bits.
Edit:
  - `src/Sema/eval.zig` `Env`: new field `given_width: std.AutoHashMapUnmanaged(Inst.Index,
    u8) = .empty` ("IEEE 1364-2005 §12.2: the self-determined width of the expression each
    `given` value was written as, when the instance wrote one"); `deinit` frees it wherever
    `given` is freed.
  - `src/Sema/walk.zig` `applyGivens`: where it puts `g.value` into `env.given` for parameter
    `p`, also, when `g.expr != .none`,
    `if (sign.clog2Width(s.zcu.fileVir(file), g.expr)) |w| try env.given_width.put(s.gpa, p, @intCast(@min(w, 255)));`
    (`file` is the instance's parent file, where `g.expr` lives; `walk.Given.expr` is set for
    an instance's own values at `walk.zig` near line 558).
  - `src/Sema/eval_fn.zig` `sysCall`, the `clog2` arm: before `sign.clog2Width`, if `args[0]`
    is a `.decl_ref` whose canonical declaration is in `env.given_width`, use that width.
    `// ponytail: a bare parameter name only; an expression over an overridden parameter
    reads the Vir default's width.`
  - Then the fixture's remaining difference is one the LRM settles for NEW: `parameter [3:0]
    packed_tiny = 8'hff` is 255 OLD and 15 NEW (and `child.packed_child` the same). The
    fixture's own header says "ff is truncated to f"; IEEE 1364-2005 §4.10.1 (inherited): a
    ranged parameter "shall be the range of the parameter declaration". Add one line to
    `tests/differential/lower.rulings`, clause `3.4.1` (the fixture cites it), expected text
    copied from the FAIL line `diff-lower` prints after the fold fix (it is `-param packed_tiny
    integer = 255; -param child.packed_child integer local = 255; +param packed_tiny integer =
    15; +param child.packed_child integer local = 15` if nothing else differs; the same shape
    as the existing `specparam_range_and_select.va` ruling).

- OLD-side oracle: `lib/frontend/constfold.zig` `parameterValue`; `src/analog/param.zig`
  `lowerParamDecl` (source_width) and line 660 (array elements); `src/analog/format.zig`
  `identSize`; `src/analog/constfold.zig` `nameWidthFor`.
- Red first: in `src/Sema/param_test.zig` (it has `expectDefaults` rows) add rows, each red
  before its edit: `parameter integer a = 4294967297.0` gives 1; `parameter integer n =
  4294967295.0` gives -1; `parameter integer big = 1e300` gives 2147483647 (stays green: the
  guard); `parameter integer w[0:1] = '{64'h4142434445464748, 4294967297.0}` gives 1162233672
  and 1; a child `#(.code(64'h8000000000000001))` with `localparam integer d = $clog2(code)`
  gives 64. For (c) and (d) extend the existing `display$width` test at the bottom of
  `format.zig` (it reads the recorded bits out of the finished `Air`): `localparam low = base
  & 64'h00000000ffffffff` with `parameter base = 64'h0020000000000001` records 64; `ddiscrete
  [3:0] code; assign code = b;` read in `$display("%d", code)` records 32.
  Planted faults (each must turn its row red): put the `>= 2147483648.0` saturation back;
  drop `wrap32` in `asType`; restore the `.net` arm.
- Commands: the usual gate with filter
  `integer_parameter_precision|clog2_inferred_parameter_width|ddiscrete_net_continuously|onebit_dac_reads`;
  `tools/build-slot.sh WT test-sema`. Lists: `lower.xfail` minus 9, `lower.rulings` plus 1.
  `integer_parameter_precision.va`'s listed reason is STALE (`param base unspecified` no longer
  prints); (c) is the expected cause (`lowmask`, `textcopy`), confirm with `-Dlower-why`.
  `_real_dependents*.va` and `dynamic_multidim_scope.va`: `vera-next --emit-zig` answers
  "codegen refused a construct" today, so expect a diff-codegen difference after they leave
  the list; report it, it is codegen's.
- Traps: `integer_conversion_saturates.va` must stay agreeing (its ruling names 2147483647).
  `format.zig` `declSize` is also LN12's and the codes plan's; `eval.zig` is the codes plan's
  too (constant evaluator). Do not touch `intSize`.

---

### LN2. Variable batch: `$assigned.<x>`, a named block's array, a string function's zero

- Lines (10): `$assigned`: `verilog-a/ch08_scheduling/continuous_variable_interpolation_host.va`,
  `verilog-ams/ch08_scheduling/continuous_variable_interpolation_host.va`,
  `verilog-ams/ch07_mixed_signal/{analog_event_variable_drives_continuous_assign,analog_event_variable_drives_wreal_assign,changed_analog_assignment_fires,same_value_analog_assignment_fires,continuous_variable_read_from_digital}.va`;
  array: `verilog-a/ch03_data_types/dynamic_multidim_scope.va`; string:
  `verilog-a/annex_a_syntax/analog_function_integer_string.va`,
  `verilog-a/ch04_expressions/function_string_output_starts_empty.va`.
- Size M. Depends on LN0. Skill: `compiler-construction`.

**(a) §7.3.6.1 assignment counter.** VERIFIED: no `assigned` in `src/Sema`. OLD
`src/analog/var.zig` (end of the module-variable declaration): a variable that is held with
why `.event`, is a module-level variable, and is in `discrete_reads` (a digital expression
reads it) gets a hidden held integer `$assigned.<flat name>`, declared right after the
variable's own held row; `countAssign` adds 1 to it at every assignment of the variable
(`src/analog/lvalue.zig` `writeLvalue`, `src/analog/assign.zig`). The mixed runner tells "an
event occurs whenever a value is assigned, whether it changes or not" by this count.
Edits:
  - `src/Sema.zig` `Unit`: `counted: std.AutoHashMapUnmanaged(Inst.Index, Air.Inst.Index) =
    .empty` ("§7.3.6.1 the event-assigned variables a digital process reads: declaration to
    its assignment counter's slot (variable.zig writes, control.assignTo reads)").
    `Air.Inst.Index` has no sentinel, so the map holds only variables that have a counter.
  - `src/Sema/variable.zig` `declare`: first statement,
    `const a2d = try @import("held_writes.zig").a2dReads(s, unit);` (the declarations a
    digital expression reads and no digital process writes; empty for a module that is not
    mixed). `held.zig` is not edited.
  - `src/Sema/variable.zig` `declare`, in the `if (unit.held.contains(first))` branch, after
    `addHeld(...)`, when `bind == .slot and unit.held.get(first).? == .event and
    std.mem.findScalar(Inst.Index, a2d, first) != null`:

    ```zig
    const c = try decl.addAlloc(s, .integer);
    try addHeld(s, try std.fmt.allocPrint(s.arena, "$assigned.{s}{s}", .{ unit.prefix, vir.string(v.name) }), .{ .slot = .{ .alloc = c, .ty = .integer } }, .zero);
    try unit.counted.put(s.arena, first, c);
    ```

    The name is `$assigned.` then the flat name (OLD prints `$assigned.smpl`; under an
    instance, `$assigned.u.x`).
  - `src/Sema/control.zig` `assignTo`, after the final `.assign` of the scalar path (the last
    statement of the function), using the `first` already computed there:

    ```zig
    if (b.unit.counted.get(first)) |c| {
        const n = try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = .fromIndex(c) } });
        const n1 = try expr.binOp(s, b, .iadd, n, .fromIntern(.one));
        _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(c), .rhs = n1 } } });
    }
    ```

    Every analog write of a variable goes through `assignTo` (statement, `->` trigger,
    `string.zig`'s destinations, `func.zig`'s output actuals, `syscall.zig`), so this one site
    is OLD's `countAssign`. An array element store is not counted on either side.
  - Spot check that fixes the row: `same_value_analog_assignment_fires.va` has `real smpl;
    always @(smpl) n = n + 1; analog @(timer(5n, 10n)) ... smpl = 1.0;`. OLD rows 4 and 5 are
    `held smpl`, `held $assigned.smpl`; NEW has only `held smpl`.

**(b) A named block's array.** VERIFIED: `src/Sema/control.zig` `local` returns right after
`decl.declareArray` for `v.dims.len != 0`: no held row and no initializer. In
`dynamic_multidim_scope.va`, `begin : inner real a[-1:0][7:6] = '{'{10,11},'{20,21}}; ...
a[i][j] ... a[i][j] = 33; end` reads before it writes, so `held.mark` puts it in `unit.held`
(`.retained`), and OLD prints `held inner.a` (row 4). NEW has no row and reads zeros (the
fixture expects 11).
Edit `local`, the `v.dims.len != 0` branch, after `declareArray` (keep the `if (!fresh)
return;` before it):

```zig
const bind = b.unit.binds.get(first) orelse return;
if (bind != .array) return;
if (b.path.len != 0 and b.unit.held.contains(first))
    return variable.addHeld(s, try std.fmt.allocPrint(s.arena, "{s}{s}{s}", .{ b.unit.prefix, b.path, vir.string(v.name) }), bind, try variable.arrayPatternInit(s, b.unit, v.init, bind.array.slots.len));
if (v.init.len != 0) try variable.initLocalArray(s, b, v, bind.array);
```

In `src/Sema/variable.zig`: make `arrayPatternInit` pub; move the body of `declare`'s last
branch ("a non-held array's `'{...}` initializer: one store per element") into a new
`pub fn initLocalArray(s: *Sema, b: *Block, v: Inst.Variable, a: <the Bind.array payload type>) Allocator.Error!void`
that appends to `b` (not to `s.entry`), and have `declare` call it with its `eb` and then
append `eb.insts.items` to `s.entry` as it does now. Add both to the file's Contents list.

**(c) A string function's return value and `output` formals start as the integer 0.**
VERIFIED: `src/Sema/func.zig` `zeroOf` returns `.zero` for `.string`, so the `assign` into a
string `alloc` breaks `Air.Verify`'s `types` rule (the two listed instructions). §4.7.2.3: an
unassigned string is the empty string.
Edit: `fn zeroOf(s: *Sema, ty: Sema.Ty) Allocator.Error!Air.Inst.Ref`, `.string =>
.fromIntern(try decl.intern(s, .{ .str = "" }))`, the two call sites in `call` become `try
zeroOf(s, ty)` and `try zeroOf(s, ret_ty)`.

- OLD-side oracle: `src/analog/var.zig` (`countAssign`, `hiddenHeldInt`), `src/analog/func.zig`
  (a string return starts `""`); the fixtures' own checks (`spare == ""`, `a[i][j]` is 11).
- Red first, in `src/Sema/lower_test.zig` (its helpers build a module and read
  `Air.Device`): (a) the `same_value` module above expects held names `smpl`,
  `$assigned.smpl` in that order and one `iadd` on the counter's slot; (b) the `inner` block
  above expects a held row `inner.a` of count 4 whose init aggregate is 10, 11, 20, 21;
  (c) `analog function string f; input x; real x; begin end endfunction` called once:
  `Air.Verify.verify` returns null. Planted faults: skip the increment in `assignTo` (a);
  pass `.undef` as the held init (b); `.string => .zero` (c).
- Commands: the usual gate with filter
  `assignment_fires|analog_event_variable_drives|continuous_variable_|dynamic_multidim_scope|analog_function_integer_string|function_string_output_starts_empty`.
  Lists: `lower.xfail` minus 10.
- Traps: `vera-next --emit-zig` of `changed_analog_assignment_fires.va` and
  `same_value_analog_assignment_fires.va` exits 1 today with E0484 from the driver's digital
  half (`always @(smpl)`), which diff-lower does not see; that is a comp line, not this
  card's. `control.zig` and `variable.zig` are shared with the codes plan (assignments,
  attributes): rebase before starting. `held.zig` is not changed.
  `dynamic_multidim_scope.va`: `vera-next --emit-zig` answers "codegen refused a construct"
  today (a run-time-indexed string array); expect a diff-codegen difference once it leaves
  this list and report it, it is codegen's.

---

### LN7a. Parameter rows: tie-break, a defparam'd root parameter, root system-alias order

- Lines (5): `verilog-a/ch06_hierarchy/hierarchy_empty_paramset_tie.va`,
  `verilog-a/ch06_hierarchy/defparam_upward_collect_first.va`,
  `verilog-a/ch02_lexical/operating_point_report_attributes.va`,
  `verilog-ams/ch02_lexical/operating_point_report_attributes.va`,
  `verilog-a/ch09_system_tasks/geometry_top_alias_host.va` (STALE).
- Size S. Depends on LN0. Skill: `compiler-construction`.

**(a) §6.4.2 tie-break counts an empty override as an override: wrong paramset, wrong
number.** VERIFIED. `src/Sema/paramset.zig` `tieBreak`, rule `.un_overridden`: `given` is true
when a named given has the parameter's name, whatever its value. `walk.Given.value` is
`.none` for an empty `.a()`. The fixture (`audit_empty_bin #(.a(),.b(4.0)) u(p)`, two
paramsets of that name) says in its header: counting the empty `a` "would wrongly select
first and return 10 instead 20". Spot check: `u.k` is 20 OLD, 10 NEW.
Edit, in that arm: a parameter is overridden when OLD's `parameterBinding`
(`src/elab/override.zig`) finds a binding for it: an ordered or named value that is there
(`o.value == .none` is skipped), a named value under an ALIAS of it (§3.4.7), or a defparam.
NEW compares the given's name with the parameter's name only, and has no defparams here.
  - `tieBreak` gains `dps: []const defparam.Dp` (its caller `select` has them; pass them at
    the one call site).
  - In the `.un_overridden` arm build the paramset's environment as `admits` does (`var env:
    Env = try .init(s.gpa, s.arena, &zcu.intern_pool, vir, &.{decl.body}); defer
    env.deinit();`) and a set `bound: std.AutoHashMapUnmanaged(Inst.Index, void)`:
    for each given with `g.value != .none`: an ordered one (`g.name == .empty`) binds the
    k-th overridable parameter of `env.positions.keys()` (k counts every ordered given,
    empty ones too, so positions do not shift); a named one binds `env.named(name) orelse
    continue` (which resolves an alias to its parameter); each `dp` binds
    `env.named(dp.name) orelse continue`.
  - The score is the number of overridable parameters (`walk.isOverridable`) not in `bound`.
OLD oracle: `src/elab/paramset_select.zig`, rule `.un_overridden`, and
`src/elab/override.zig` `parameterBinding`.

**(b) A root parameter a defparam sets stays a card value.** VERIFIED. OLD
`src/elab/defparam.zig` `applyTopDefparams` sets `p.is_local = true`. NEW `src/Sema/param.zig`
`addRow`: `.local = p.flags.local or p.flags.kind != .parameter or unit.prefix.len != 0`.
Rows: OLD `param gt real local = 2e0`, NEW `param gt real = 2e0`.
Edit `addRow`: `.local` also when a defparam set the declaration:
`or s.zcu.defparams.contains(.{ .instance = unit.instance, .name = try ip.getString(s.gpa, decl_name) })`.
`zcu.defparams` is keyed `Zcu.Defparam{ instance, name }`, `name` the parameter's name as
`walk.zig` interned it. `addRow`'s `name` is an element label (`w[1]`) for an array, so add
a parameter `decl_name: []const u8`, the declaration's own name: the scalar and specparam
paths pass `name`, `declareArray` passes the array's name. Spot check: the fixture's
`defparam defparam_upward_collect_first.gt = 2.0;` (written in a grandchild) is the only
difference in its tables.

**(c) Root system aliases sit at their source position.** VERIFIED. OLD
`src/analog/param.zig` `lowerParams` declares every root `aliasparam` of a system parameter
other than `$mfactor` FIRST, before any parameter; `declareAliasParams` declares the
`$mfactor` alias LAST, after the digital rows (it runs after `declareDiscreteInputs` and the
nets in `src/analog/module.zig` `lowerModule`). NEW `param.declare` calls `systemAlias` where
the `aliasparam` is written. `operating_point_report_attributes.va` has `aliasparam m =
$mfactor;` before `parameter real resistance`: OLD rows `param resistance`, `param m`; NEW the
other way round (`Model` field order confirms).
Edit `src/Sema/param.zig`:
  - `systemAlias(s, unit, i, which: enum { geometry, mfactor })`: return early unless
    `(k == .mfactor) == (which == .mfactor)`.
  - `declare`: for the root (`unit.prefix.len == 0`), before the main loop, one pass over
    `unit.module.params` then `unit.module.body` calling `systemAlias(..., .geometry)` on each
    `.aliasparam`. In the main loop the `.aliasparam` arm only `continue`s.
  - New `pub fn mfactorAlias(s: *Sema, unit: *Unit) Allocator.Error!void`: the same pass with
    `.mfactor`. Call it from `src/Sema/decl.zig` `run` right after the
    `for (s.units.items) |*u| try discrete.declare(s, u);` loop, on `&s.units.items[0]`.
    Add it to the Contents list. `assert(s.param_args.items.len == s.device.params.len)`
    after it.

**(d) `geometry_top_alias_host.va`, STALE.** The list says row 0 is missing on the NEW side;
today both sides have the five rows `placement_x, placement_y, rotation, horizontal,
vertical` in the same order. The question for the implementer, answered by
`tools/build-slot.sh WT diff-lower -Dlower-filter=geometry_top_alias_host
-Dlower-dump=geometry_top_alias_host -Dlower-why`: which row or value differs now. If it is a
display operand value (the fixture checks `$xposition` under a card value of the alias, at
the top and in a child), the cause is the child's read of a card-set alias
(`src/Sema/mfactor.zig` `hierRef`), outside this card: leave the line with its refreshed
reason and say so. If it agrees after (c), delete the line.

- Red first: `src/Sema/param_test.zig`: (a) the fixture's two paramsets, expect
  `u.audit_empty_bin.b`, `.c`, `.selector` rows and `u.k = 20`; (b) a child `defparam top.gt
  = 2.0;` expects `gt` local; (c) `aliasparam m = $mfactor; parameter real r = 1k; aliasparam
  x = $xposition;` expects rows `x`, `r`, `m`. Planted faults: drop `g.value != .none`; drop
  the `defparams.contains`; call `mfactorAlias` before `discrete.declare`.
- Commands: the usual gate with filter
  `hierarchy_empty_paramset_tie|defparam_upward_collect_first|operating_point_report_attributes|geometry_top_alias_host`.
  Lists: `lower.xfail` minus 4 or 5.
- Traps: `param.zig`, `paramset.zig`, `decl.zig` are LN7b's too: LN7a lands first.
  `hierarchy_empty_paramset_tie.va` after (a) selects the second paramset, whose rows are `b`,
  `c`, `selector`; OLD's list also shows an alias `a` only as a `Model` alias field, not a
  row.

---

### LN6. An out-of-context declaration is no node; an escaped name keeps its own row

- Lines (7): `verilog-a/ch03_data_types/{compatible_hierarchical_override,nodeset_hierarchical_declaration}.va`,
  `verilog-ams/annex_f_resolution/{out_of_context_declaration,out_of_context_declaration_detail}.va`,
  `verilog-ams/annex_a_syntax/root_anchored_paths.va`,
  `verilog-a/ch06_hierarchy/{escaped_name_vs_vector_element,escaped_period_is_not_a_path}.va`.
- Size M. Depends on LN0. Skill: `compiler-construction`. Lands before LN3.
- Root cause, VERIFIED. `lib/std/vams/AstGen/decl.zig` (the net declaration, where `dotted`
  is computed: a name followed by `.` or starting with `$`) joins a dotted out-of-context
  name with `.` into `Inst.Net.name` and keeps no mark. An escaped identifier `\x.y ` is
  interned as `x.y` too (`AstGen.zig` `identText` drops only the `\`). So Sema cannot tell
  them apart: `src/Sema/resolve.zig` `collectOoc` tests `std.mem.findAny(u8, text, ".$")`, and
  `src/Sema/net.zig` `nets` declares every `.net`, the dotted ones included.
  Spot checks (`U` enums): `out_of_context_declaration.va` OLD `a, b`; NEW `a, b, ca.p, cb.p`.
  `escaped_period_is_not_a_path.va` OLD `a, u.x y, u.x.y, flow(a,gnd)`; NEW `a, u.x.y,
  flow(a,gnd)`: the escaped net `\x.y ` of `u` and net `y` of `u.x` are ONE node on the new
  side, a wrong number. `escaped_name_vs_vector_element.va` OLD has `\bus[0]` beside
  `bus[0]`; NEW merges them.
- OLD-side oracle: `src/elab/ooc.zig` `isOoc` and `resolve.addNets` (a dotted declaration
  adds no net); `lib/frontend/parser.zig` `internTok` (each `.` of an escaped identifier
  becomes a space, so `.` in a name is always a hierarchy separator); `src/analog/node_ref.zig`
  `netKey` (an escaped net name ending in `]` is spelled with its `\`).
- Edits:
  1. `lib/std/vams/Vir/Inst.zig` `Net.flags`: `packed struct(u32) { net: NetKind, signed:
     bool, vectored: bool, scalared: bool, out_of_context: bool = false, _: u23 = 0 }` (one
     bit out of the padding; the struct stays 32 bits, which the `packed struct(u32)` checks).
     Doc: "Annex F.2.1 step 3: the name is a hierarchical path (`u.w`, `$root.top.u.q`): the
     declaration gives a segment below a discipline and declares no net here".
  2. `lib/std/vams/AstGen/decl.zig`, the net declaration: `.flags = .{ .net = t.net, .signed =
     t.signed, .vectored = t.vectored, .scalared = t.scalared, .out_of_context = dotted }`.
  3. `src/Sema/resolve.zig` `collectOoc`: replace the `findAny(u8, text, ".$") == null` test
     with `!net.flags.out_of_context`.
  4. `src/Sema/net.zig` `nets`: after `if (tag != .net and tag != .io) continue;` add
     `if (tag == .net and payloadOf(vir, Inst.Net, i).flags.out_of_context) continue;`.
     Then run `grep -n 'tag == .net\|\.net =>' src/Sema/*.zig` and apply this rule to each
     hit: where nets are enumerated to declare, bind or count them as this module's nets,
     skip a flagged one; `resolve.zig` reads them for the discipline and keeps them.
     (`net.zig` `hasNet`, `isGround`, `disciplineOf`, `defaultOf` compare `canonical(vir, i)`
     with a declaration, and a flagged net has `prev == .none`, so they need no change.)
  5. `src/Sema/net.zig` `declareNet`: the leaf name as OLD spells it, by a private
     `fn leafName(s: *Sema, name: []const u8) Allocator.Error![]const u8`: when `name` holds
     no `.` and does not end in `]`, return `name`; else a copy with each `.` replaced by a
     space and, when it ends in `]`, a leading `\`. Only an escaped identifier can hold a `.`
     or end in `]` here (a flagged net never reaches `declareNet`; a vector's elements are
     spelled `name[k]` after this point). Use it for `name` in both branches (scalar and
     vector base). Asserts: `assert(name.len != 0)`, `assert(out.len >= name.len)`.
- Red first: `src/Sema/lower_test.zig`: (1) the `escaped_period` three modules: expect node
  names `a`, `u.x y`, `u.x.y`; (2) `electrical [0:1] bus; electrical \bus[0] ;` expects
  `bus[0]`, `bus[1]`, `\bus[0]`; (3) parent with `child ca(a); annex_y ca.p;` expects no
  node `ca.p`. An AstGen test beside the existing ones in `lib/std/vams/AstGen` tests:
  `electrical u.w;` sets `out_of_context`, `electrical \u.w ;` does not. Planted faults:
  `.out_of_context = false` in AstGen (3 goes red); return `name` from `leafName` (1 and 2 go
  red).
- Commands: `tools/build-slot.sh WT test-vams`, `test-sema`, `diff-astgen` (whole step, it is
  light), then the usual gate with filter
  `compatible_hierarchical_override|out_of_context_declaration|nodeset_hierarchical_declaration|root_anchored_paths|escaped_name_vs_vector_element|escaped_period_is_not_a_path`.
  Lists: `lower.xfail` minus 7; `astgen.xfail` must not change.
- Traps: `lib/std/vams` is the frontend's package: this is the smallest part of the old
  plan's TV2 and must not grow (no `call_attrs`, no `Name.attrs`). If a Vir text printer
  prints `Net.flags` field by field, snapshot tests in `test-vams` change by one field: update
  them, nothing else. `tests/differential/{astgen,elab,parse}.zig` already map a new name's
  `.` to OLD's space themselves and are not touched. `nodeset_hierarchical_declaration.va`:
  the node order `g, n, u.w` comes right only because the flagged `electrical u.w = 2.75;`
  no longer interns `u.w` early at the top. `net.zig` `nets` is LN3's and LN4's too.

---

### LN4. Port binding batch: a port on a variable or digital net; a primitive's bridge

- Lines (8): `verilog-ams/annex_a_syntax/{specify_path_delay_mintypmax_list,specify_path_delays_design_runs,specify_paths_design_runs,timing_checks_design_runs}.va`,
  `verilog-ams/annex_c_analog_subset/{real_value_inout_port_accepted,real_value_output_port_accepted}.va`,
  `verilog-ams/ch03_data_types/digital_primitive_on_mixed_net_with_default_discipline.va`,
  `verilog-ams/ch08_scheduling/switch_primitive_accepted.va`.
- Size M. Depends on LN0. Skill: `compiler-construction`.

**(a) A child port whose connection is a parent variable, or a net the digital half owns,
mints a node `<child>.<port>`.** VERIFIED. `src/Sema/portbind.zig` `bindChild`, `.decl_ref`
arm: when the parent's declaration has no `.node`/`.vector` bind it falls out of the switch
to the "unconnected" tail and calls `net.internNode` with the child's own name. Spot checks:
`specify_paths_design_runs.va` (`reg a, b, en;` on `b8_sp_cell u(a, b, en, ...)`): NEW has
extra nodes `u.a, u.b, u.en`; `real_value_inout_port_accepted.va` (`wreal w;` read by the
analog block, on `annex_c_rvp_io u(w)`): NEW has extra node `u.p`. OLD renames the port to
the parent's name (`src/elab/ports.zig` `bindNet`), and a variable or a discrete input is
never a row (`src/analog/node.zig` `declareNets` skips `discrete_inputs`).
Edit `bindChild`, at the end of the `.decl_ref` arm (after the `if (pu.binds.get(d)) |b|
switch`):

```zig
// §7.2.2 the port is the parent's variable or digital-owned value, never a node
// (the old flattener renames it): it stays unbound.
const dtag = pu.vir.instructions.items(.tag)[@backingInt(d)];
if (dtag == .variable) return;
if (std.mem.findScalar(Inst.Index, pu.discrete.items, d) != null) return;
// The parent's own port, left unbound by this rule one level up.
if (pu.prefix.len != 0 and !pu.binds.contains(d) and isHeaderPort(pu, d)) return;
```

with a private `fn isHeaderPort(u: *const Unit, d: Inst.Index) bool` that scans
`u.vir.body(u.module.ports)` for `portDecl(u.vir, p) == d`. `bindChildren` runs parents
before children (preorder), so the third test sees the parent's final state.

**(b) A §7.8.5.1 primitive terminal's connect module gets no lower net.** VERIFIED.
`portbind.zig` `bridgeNets`: "A primitive's terminal (its `instance` instruction) binds no
port here" and `continue`. OLD `src/elab/insert.zig` `plan` adds the segment net for a
primitive hit like any other (`resolve.addNet`), so `and g1(p, a, b)` on electrical `p`
gives node `p__ch03_and_bridge__logic.d` after the declared nets (OLD `p, n, a, b,
p__ch03_and_bridge__logic.d`; NEW `p, n, a, b`), and `tran (a, b)` gives
`a__ch8_sw_bridge__logic.d`, `b__ch8_sw_bridge__logic.d`.
Edits:
  - `src/Sema.zig`: `prim_bridges: std.ArrayList(PrimBridge) = .empty` with
    `pub const PrimBridge = struct { bridge: Zcu.Instance.Index, unit: Zcu.Instance.Index, net: Inst.Index };`
    (12 bytes, `comptime assert(@sizeOf(PrimBridge) == 12)`; written by `bridgeNets`, read by
    `bindBridges`, one row per bridged primitive terminal, arena lifetime).
  - `bridgeNets`: iterate `zcu.inserts.items(.terminal)` too. Replace the primitive
    `continue` with:

    ```zig
    if (cu.vir.instructions.items(.tag)[@backingInt(port)] == .instance) {
        const conns = cu.vir.list(Inst.Arg, payloadOf(cu.vir, Inst.Instance, port).conns);
        assert(terminal < conns.len);
        const value = cu.vir.body(conns[terminal].value);
        assert(value.len != 0);
        // The bridge's discrete port is a net of its own; its continuous port
        // joins the terminal's net once every unit's ports are bound (bindBridges).
        for (bu.vir.body(bu.module.ports)) |p| {
            const first = portDecl(bu.vir, p) orelse continue;
            const disc = try net.netDiscipline(s, bu, first);
            if (try continuous(s, disc)) continue;
            if (!bu.binds.contains(first)) try bu.binds.put(s.arena, first, .{ .node = try net.internNode(s, bu, try std.fmt.allocPrint(s.arena, "{s}{s}", .{ bu.prefix, bu.vir.string(nameOf(bu.vir, first)) }), disc) });
            break;
        }
        if (@import("discrete.zig").base(cu.vir, value[value.len - 1].toRef())) |d|
            try s.prim_bridges.append(s.arena, .{ .bridge = bridge, .unit = child, .net = canonical(cu.vir, d) });
        continue;
    }
    ```

    (`child` is the instance whose module holds the primitive, `Zcu.Insert`'s doc; a merged
    bridge shared by two terminals hits `bu.binds.contains(first)` the second time.
    `portbind.zig` has no `assert` yet: add `const assert = std.debug.assert;`.)
  - `bindBridges`, after its existing loop: for each `prim_bridges` row, `pu = unitOf(s,
    row.unit)`, `bu = unitOf(s, row.bridge)`; if `pu.binds.get(row.net)` is a `.node`, bind
    every still-unbound header port of `bu` to it.
- Red first: `src/Sema/lower_test.zig`: (a) `module top(p); ... reg a; kid u(a); ...` with
  `module kid(a); input a; ...`: no node named `u.a`; the `wreal w` shape: no node `u.p`,
  one param row `w`. (b) the `and g1(p, a, b)` fixture text with its connect module and
  rules: last node is `p__ch03_and_bridge__logic.d`. Planted faults: remove the `.variable`
  test (a); restore the bare `continue` (b).
- Commands: the usual gate with filter
  `specify_path|specify_paths|timing_checks_design_runs|real_value_|digital_primitive_on_mixed_net|switch_primitive_accepted`.
  Lists: `lower.xfail` minus 8.
- Traps: a child whose ANALOG block reads such a port as a value is not handled here (the
  port is unbound; a read is E0512 today and stays so): that is the codes plan's "child port
  on a parent variable" lines, which build on this edit in the same function. Vector ports
  (`bindVector`) are not touched: `input [3:0] v` on `reg [3:0] v` already makes no rows.
  `portbind.zig` is shared with the codes plan (vector child ports).

---

### LN3. An implicit net becomes a row where the first disciplined port reaches it

- Lines (7): `verilog-ams/ch07_mixed_signal/auto_insertion_figure_7_6_{basic_merged,case2_detail_merged,detail_merged,detail_split}.va`,
  `verilog-ams/ch07_mixed_signal/discipline_resolution_{basic_figure_7_3,detail_figure_7_4}.va`,
  `verilog-ams/annex_f_resolution/detail_top_down_parent_before_child.va`.
- Size M. Depends on LN0; after LN6 and LN4 (same function, `net.zig` `nets`). Skill:
  `compiler-construction`.
- Root cause, VERIFIED by experiment with both binaries. OLD never declares a §3.6.5 implicit
  net at its parent. `src/elab/resolve.zig` `resolveDiscipline` adds it (`addNet`) at the
  moment the depth-first walk binds the first port that DECLARES a discipline to it, which
  can be several levels down (an undeclared port passes the name through). NEW
  `src/Sema/net.zig` `nets` interns every implicit net of a unit at the end of that unit's
  own nets. Three experiments (`U` enums, OLD then NEW):
  - `top: leaf u1(n1); leaf u2(n2);`, `leaf(out)` has `electrical out, x`:
    OLD `n1, u1.x, n2, u2.x`; NEW `n1, n2, u1.x, u2.x`.
  - `top: mid m(n1);`, `mid(out)` has an undeclared port, `electrical y`, `leaf l(out)`:
    OLD `m.y, n1, m.l.x`; NEW `n1, m.y, m.l.x`.
  - `auto_insertion_figure_7_6_basic_merged.va`: OLD `netd__f76bm_d2a__cmos1.d,
    m.out__f76bm_d2a__cmos1.d, netd`; NEW `netd__f76bm_d2a__cmos1.d, netd,
    m.out__f76bm_d2a__cmos1.d`. All seven fixtures have this one shape.
  The row order is not an LRM matter; it is the unknowns' order, which diff-codegen compares
  index by index, so NEW takes OLD's.
- OLD's order, per unit U in preorder: (1) U's ports are bound, each port with a declared
  discipline first adding the implicit net it reaches; (2) U's declared nets; (3) U's
  connect-module segments; (4) U's children. NEW already does (2) then (3).
- Edit `src/Sema/net.zig`:
  - New private function:

    ```zig
    /// The §3.6.5 implicit net port `formal` of `unit` reaches through its ancestors'
    /// undeclared ports: the unit that owns it and its name there. Null when the chain
    /// ends at a declared net, a bridged port (§7.8.4) or the root.
    fn implicitAbove(s: *Sema, unit: *const Unit, formal: Inst.Index) Allocator.Error!?struct { owner: *const Unit, name: []const u8 }
    ```

    Loop, bounded by `s.units.items.len` passes (assert it): with `(u, f)` starting at
    `(unit, formal)`: if `u.prefix.len == 0` return null; if `s.bridged.contains(.{
    u.instance, f })` return null; find `f`'s row in `zcu.ports` (the run
    `zcu.instances.items(.ports)[@backingInt(u.instance)]`, compare `portDecl(u.vir,
    formal_k) == f`), take its `actual`; `pu` is the unit of `u`'s parent (the loop
    `portbind.bindChildren` uses). If `actual` is a `.str_ref`, return `.{ pu, its text }`.
    If it is a `.decl_ref` whose canonical declaration `d` is a header port of `pu` (scan
    `pu.module.ports` with `portDecl`), continue with `(pu, d)`. Anything else: null.
  - `nets`, first statement after `child_ports` is built, for a non-root unit: for each
    header port `p` of the unit in order, `first = portDecl(vir, p) orelse continue`; skip
    it when `disciplineOf(unit, first) == .empty` (the port's own declared discipline, the
    private function already in this file; not `netDiscipline`, which also answers a
    resolved one); `if (try implicitAbove(s, unit, first)) |n|` intern it exactly as the
    loop at the end of `nets` does today: name `n.owner.prefix ++ n.name`, discipline
    `zcu.net_discipline.get(.{ .instance = n.owner.instance, .net = <interned n.name> })
    orelse .empty`, through `internNode(s, n.owner, ...)` (it returns the existing row when
    the name is taken).
    `// ponytail: a port given its discipline only out of context (ooc.oocDiscipline on the
    old side) does not count here; add resolve.zig's Oocs lookup when a fixture needs it.`
  - Move the existing implicit-net loop at the end of `nets` into
    `pub fn implicitNets(s: *Sema, unit: *Unit) Allocator.Error!void` and call it from
    `src/Sema/decl.zig` `run` in a second loop right after `for (s.units.items) |*u| try
    net.nets(s, u);`: `for (s.units.items) |*u| try net.implicitNets(s, u);`. It now interns
    only what no disciplined port reached (a net only primitives or undeclared ports touch).
    OLD interns those lazily at their first analog read, which is also after every declared
    net. Contents list updated.
- Walk-through that the edit gives OLD's rows for `basic_merged` (units in preorder: top,
  d, d.b1, d.b2, d.t, d.t.b3, d.t.b4, m, m.b2, m.a, then the two connect instances):
  `nets(top)` interns the bridge net `netd__f76bm_d2a__cmos1.d`; `d`'s port is undeclared;
  `d.b1.out` (`cmos1`) chases to `d.out`, which is bridged, so null; `nets(m)` interns
  `m.out__f76bm_d2a__cmos1.d`; `m.b2.out` is bridged; `m.a.out` (`electrical`) chases
  `m.out` then the root's `netd`: interned third. OLD's order exactly.
- Red first: `src/Sema/lower_test.zig`, the three experiment sources above with their OLD
  node lists as the expectation (the oracle is the old binary's output recorded here, and
  diff-lower on the seven fixtures). Planted fault: call `implicitNets` inside `nets` again
  (the first experiment goes back to `n1, n2, u1.x, u2.x`).
- Commands: the usual gate with filter
  `auto_insertion_figure_7_6|discipline_resolution_basic_figure_7_3|discipline_resolution_detail_figure_7_4|detail_top_down_parent_before_child`,
  then, because this moves node rows of every hierarchical design with an implicit net, the
  whole `diff-lower` and `diff-codegen` once: no new FAIL may appear, and any XPASS on a
  `codes`-reason line is reported to the lead. Lists: `lower.xfail` minus 7.
- Traps: a port connected by name in an order other than the header's is bound in header
  order here and in connection order on the old side; no fixture of the seven does it.
  `bindChild`'s `.str_ref` arm finds the net by `s.node_rows`, which is unchanged.

---

### LN1. The `$rng.N` hidden seed rows: read the old table as the new side writes it

- Lines (7): `verilog-a/ch04_expressions/revert_ops.va`, `verilog-ams/ch04_expressions/revert_ops.va`,
  `verilog-a/ch09_system_tasks/{arandom_negative_seed,arandom_parameter_seed}.va`,
  `verilog-ams/ch09_system_tasks/{arandom_constant_seed_stream,arandom_execution_paths,rng_constant_distribution_stream}.va`.
- Size S. Depends on LN0. Skill: `test-plan`.
- Root cause, VERIFIED. For a §9.13 call whose seed is a constant or a parameter, OLD
  `src/analog/random.zig` `internalSeed` mints two hidden held integers per call site,
  `$rng.<k>.seed` and `$rng.<k>.ready` (`lower_var.hiddenHeldInt`), so they print as `held`
  rows. NEW keeps the same state per call site in codegen: `src/codegen/zig/random.zig`
  `SeedKind.internal`. Spot check, `arandom_negative_seed.va` (`a = $arandom(-7); c =
  $arandom(-7);`): the old device has `Instance` fields `..held__$rng.0.seed`, `.0.ready`,
  `.1.seed`, `.1.ready`; the new one `rng0__seed: i32`, `rng0__ready: bool`, `rng1__seed`,
  `rng1__ready`, with the same first-call latch (`if (rng0__r) rng0__s else -7`), the same
  `zRngRandNext` write-back, and `stateCtl` commit and revert of both. The LRM names no such
  variable (§9.13.1: the internal seed "is not visible"), so neither table is the LRM's; the
  behaviour is what counts and diff-codegen compares it once the fixtures leave this list.
- The edit: `tests/differential/lower/tables.zig` `oldTables`, in the `lw.held_vars` loop,
  first statement of the body:
  `if (std.mem.startsWith(u8, h.name, "$rng.")) continue;`
  and one sentence in the file's module doc and in `tests/differential/lower.zig`'s ("an
  old `held $rng.<k>.seed`/`.ready` pair, the §9.13 seed of a constant-seeded call site, is
  left out: the new device keeps that state per call site, `codegen/zig/random.zig`, and
  diff-codegen compares it"). No identifier starts with `$`, so no user variable matches.
- Oracle for the state itself: diff-codegen (old device against new at 1,000 points, with
  every 7th step rejected and reverted). This card is not done until
  `tools/build-slot.sh WT diff-codegen
  -Dcodegen-filter='revert_ops|arandom_negative_seed|arandom_parameter_seed|arandom_constant_seed_stream|arandom_execution_paths|rng_constant_distribution_stream'`
  exits 0. These seven are the first constant-seeded fixtures diff-codegen has ever built
  (every one was in `lower.xfail`), so `SeedKind.internal` is untested against the old
  device today: a difference there is a real finding. Where to look first if one shows: OLD
  keys a site by unit, scope and source token (`internalSeed`'s `key`), so one source call
  inlined twice from a function has two seeds and one in a loop has one; NEW keys by `Air`
  call (`random.zig` `plan`).
- Red first: after the edit the seven lines print `XPASS`. Planted fault: change the prefix
  to `"$rng.0"`: `arandom_negative_seed.va` (two sites) must FAIL again on `held $rng.1.seed`.
- Commands: `tools/build-slot.sh WT diff-lower -Dlower-filter='revert_ops|arandom_|rng_constant'
  -Dlower-why`, the diff-codegen call above, then the whole `diff-lower`. Lists: `lower.xfail`
  minus 7. `revert_ops.va` holds many operators: if `-Dlower-why` shows a second difference
  after this one, keep its line with the new reason.
- Traps: do not add `$rng` rows to `Air.Device.held` to make the tables agree: that would
  give codegen two owners of one seed.

---

### LN7b. Paramset chain levels and system-alias rows below the root

- Lines (6): `spice/spice_paramset_shadow_warning.va`,
  `verilog-a/ch06_hierarchy/{paramset_outer_defparam_chain,rc_h01_paramset_chain_far_link_parameter,paramset_aliasparam_names_a_system_parameter}.va`,
  `verilog-a/ch09_system_tasks/{geometry_paramset,geometry_defparam_alias}.va`.
- Size L. Depends on LN7a (same files). Skills: `compiler-construction`,
  `data-oriented-design` (one new table).
- Root cause, VERIFIED. `src/Sema/paramset.zig` `resolve` walks the whole §6.4 chain but keeps
  only the first level (`Picked.paramset`, `Picked.own`); `src/Sema/param_paramset.zig` `rows`
  prints only that level's parameters; `src/Sema/param.zig` `systemAlias` returns for any
  unit but the root. OLD `src/elab/paramset.zig` `paramsetOverrides` calls
  `clone_decl.cloneParams` once per chain link, near to far, then the module's;
  `cloneParams` (`src/elab/clone_decl.zig`) appends, after a level's parameters, one local
  real row per `aliasparam` of a system parameter, holding that level's resolved value
  (`self.unit.hier.get(kind)`, or the kind's initial value).
  Spot checks (`Model` fields, OLD then NEW):
  `paramset_outer_defparam_chain.va`: `u.ps_chain_near.w, u.ps_chain_far_high.unused_item,
  u.gain` against `u.ps_chain_near.w, u.gain`.
  `paramset_aliasparam_names_a_system_parameter.va`: `u.ch6_ps_alias.m, u.tag` against
  `u.tag`.
  `geometry_paramset.va`: `leaf.geometry_ps.dx, leaf.geometry_ps.placement_x, leaf.seen_x,
  leaf.seen_angle, leaf.placement_y` against `leaf.geometry_ps.dx, leaf.seen_x,
  leaf.seen_angle`.
  `geometry_defparam_alias.va`: `outer.leaf.placement_x = -1` against nothing.
- Row order to produce, per instance: for each chain level near to far: its parameters in
  declaration order (`<prefix><paramset>.<name>`, local), then its system aliases
  (`<prefix><paramset>.<alias>`, real, local, the level's value); then the module's
  parameters; then, for a non-root unit, the module's system aliases (`<prefix><alias>`,
  real, local, the instance's value), `$mfactor` included. The root's own aliases are LN7a.
- Data (the six questions): `Zcu.ps_levels`, one row per paramset level of an instance.
  In: `paramset.resolve`'s per-level fold. Out: `param_paramset.rows`. Count: the chain
  length for a paramset instance (1 to 3 in the suite), 0 for any other. Width 40 bytes.
  Read once per unit at row declaration, cold. Lifetime: the `Zcu`.

  ```zig
  /// §6.4 one level of an instance's paramset chain, near to far: the paramset §6.4.2
  /// selected there, its own parameters folded at that level (an aggregate with no
  /// type, declaration order) and the §9.18 values in force at it.
  pub const PsLevel = struct { instance: Instance.Index, paramset: Decl, params: InternPool.Index, hier: Hier };
  comptime { assert(@sizeOf(PsLevel) == 40); }
  ps_levels: std.MultiArrayList(PsLevel) = .empty,
  ```

  in `src/Zcu.zig` (field list in the Contents comment, `deinit` frees it). Rows of one
  instance are contiguous and in chain order because `walk.zig` appends them when it appends
  the instance. `Instance.paramset` and `.paramset_params` stay (level 0 again):
  `simprobe.zig`, `walk.zig` and `Sema/test.zig` read them.
  `// ponytail: level 0 is stored twice; drop the two Instance columns when their three readers move.`
- Edits:
  1. `src/Sema/paramset.zig`: `Picked` gains `levels: []const Level = &.{}` with
     `pub const Level = struct { paramset: Zcu.Decl, params: InternPool.Index, hier: Zcu.Hier };`.
     In `resolve`'s loop, after `base = env.hier;`, for EVERY level (today only `if (own ==
     .none)`): fold all (`for (env.positions.keys()) |p| _ = try env.param(p);`), intern the
     aggregate of `env.values.items`, append `.{ ps, that, env.hier }` to an arena list; keep
     setting `own` from the first. Return the list in each `Picked` the function returns.
  2. `src/Sema/walk.zig`, right after the `zcu.instances.append` that uses `picked`: `for
     (picked.levels) |l| try zcu.ps_levels.append(s.gpa, .{ .instance = index, .paramset =
     l.paramset, .params = l.params, .hier = l.hier });`.
  3. `src/Sema/connect.zig` `preorder` (it renumbers instances): beside the `defparams`
     remap, `for (zcu.ps_levels.items(.instance)) |*i| i.* =
     @fromBackingInt(new_of[@backingInt(i.*)]);`. A missing remap is a wrong row with no
     crash: add `assert(@backingInt(i.*) < n)` before it.
  4. `src/Sema/param.zig`: factor the four steps `systemAlias` and `param_paramset.rows` both
     do (append the `device.params` row, add the `arg`, append to `s.prologue` and
     `s.param_args`) into
     `pub fn addValueRow(s: *Sema, unit: *Unit, name: []const u8, ty: Device.Param.Type, value: InternPool.Index, src_file: Zcu.File.Index, src: Inst.Ref) Allocator.Error!Device.Param.Index`
     (local, no ranges). In `declare`, after the main loop, for a non-root unit: for each
     `.aliasparam` of `unit.module.params` then `unit.module.body` whose target is a system
     parameter `k` (`Zcu.SystemParam.fromName(vir.string(a.target))`): `row = addValueRow(...,
     prefix ++ alias, .real, zcu.instances.items(.hier)[@backingInt(unit.instance)].get(k),
     ...)` and `unit.binds.put(s.arena, decl.canonical(vir, i), .{ .param = row })`.
  5. `src/Sema/param_paramset.zig` `rows`: loop over the instance's `ps_levels` rows (scan
     `items(.instance)` for `unit.instance`; the table is tiny) instead of the single
     `instances.paramset`/`paramset_params` pair. Per level: the existing parameter loop
     with that level's Vir, declaration and `params` aggregate; then that level's system
     aliases through `param.addValueRow` with `level.hier.get(k)`, bound in the level's
     scope unit. `unit.paramset` (the scope `simprobe.zig` reads) stays the first level's.
- `spice_paramset_shadow_warning.va` then differs in one value the LRM settles for NEW: the
  far link's own row `chained.pmodel.gain` is 2 OLD (OLD leaves a far link at its defaults
  and applies every link's statements to the module) and 6 NEW (the near link's `.gain = 2 *
  scale` is the far paramset's parameter `gain`'s value, as §6.4 "The second identifier may
  instead be the name of a second paramset" with a paramset "instantiated exactly like a
  module" reads). Both give the module `gain` 6, the fixture's check. Add the ruling line to
  `tests/differential/lower.rulings`, clause `6.4` (cited by the fixture), expected text
  from the FAIL line (`-param chained.pmodel.gain real local = 2e0; +param
  chained.pmodel.gain real local = 6e0` if nothing else differs). `research/lower.md` §10 Q4
  already decided this ruling.
- OLD-side oracle: `src/elab/paramset.zig` `paramsetOverrides` (lines 37 to 176),
  `src/elab/clone_decl.zig` `cloneParams`.
- Red first: `src/Sema/param_test.zig`: the three-paramset chain of
  `rc_h01_paramset_chain_far_link_parameter.va` expects rows `u.rc_h01p_slow.jval`, `u.j`; a
  paramset with `aliasparam m = $mfactor; .tag = 1;` expects `u.<ps>.m real local = 1e0`
  before `u.tag`; a child module with `aliasparam placement_x = $xposition;` instantiated
  with `.$xposition(2)` under a parent given `.$xposition(-3)` expects `<path>.placement_x =
  -1e0`. A test with a connect-module insertion and a paramset instance in one design holds
  step 3 (the level rows follow the renumbered instance). Planted faults: stop after the
  first level in step 1; skip the remap in step 3.
- Commands: the usual gate with filter
  `spice_paramset_shadow_warning|paramset_outer_defparam_chain|rc_h01_paramset_chain_far_link|paramset_aliasparam_names_a_system|geometry_paramset|geometry_defparam_alias`;
  `tools/build-slot.sh WT diff-elab` (the instance table's writer changed). Lists:
  `lower.xfail` minus 6, `lower.rulings` plus 1.
- Traps: the codes plan's E0926/E0237/E0314 paramset lines share `paramset.zig` and
  `param_paramset.zig`. `Zcu.zig` is shared with the codes plan's locations work. Do not
  change WHICH paramset a level selects.

---

### LN5. Digital-half batch: row order by kind, generate blocks, a constant `initial`

- Lines (3): `verilog-ams/ch02_lexical/attributes_on_module_items.va`,
  `verilog-ams/ch06_hierarchy/generate_block_event_declaration.va`,
  `verilog-ams/ch09_system_tasks/ieee_1364_system_functions_in_both_contexts.va`.
- Size M. Depends on LN0. Skill: `compiler-construction`. File: `src/Sema/discrete.zig`
  (and two lines of `src/Sema/decl.zig`).

**(a) The digital rows are not in OLD's order.** VERIFIED by experiment. OLD
`src/analog/discrete_input.zig` `declareDiscreteInputs` builds one list over the FLATTENED
design: every continuous assignment's target, then every process's writes, then every
task's writes, then every switch terminal, then the discrete nets the analog block reads,
then the `wreal` nets; a row per name the analog block reads, in that order. NEW
`discrete.mark` walks one unit's items in source order, and `decl.run` declares unit by
unit. Experiment (`Model` fields): top `reg a` written by `initial`, child `kid u` with
`assign w = r` and `reg r` written by `initial`, all read by analog: OLD `u.w, a, u.r`; NEW
`a, u.w, u.r`. Fixture: OLD `w, gw, q, t2`; NEW `w, q, t2, gw` (`gw` is assigned inside a
generate loop, after the processes in source order).
Edit:
  - `pub const Kind = enum(u8) { assign, process, task, gate, read };` in `discrete.zig`.
  - `Owned` gains `kind: Kind` and each arm of its `item` returns unless it is the arm of
    that kind (`.assign` for `.assign`; `.process` for `.initial, .always`; `.task` for a
    `.function` with `flags.task`; `.gate` for a `.instance` of `flags.kind == .gate`).
  - `src/Sema.zig` `Unit`: `discrete_ends: [5]u32 = @splat(0)` ("`discrete`'s runs by
    `discrete.Kind`, in the old flattened order: run k is
    `discrete.items[ends[k-1]..ends[k]]`").
  - `mark`: compute `reads` once; for each kind in enum order run `decl.eachItem` with
    `Owned{ .out = &owned, .kind = k }` into a cleared `owned` (kind `.read`: no walk, the
    existing loop that appends each read discrete net), then the existing filter loop
    (in `reads`, not already in `unit.discrete`), then `unit.discrete_ends[@intFromEnum(k)]
    = @intCast(unit.discrete.items.len)`. A name two kinds own keeps its first position, as
    OLD's `discrete_inputs.contains` skip does.
  - `declare(s: *Sema, unit: *Unit, kind: Kind)`: declares only that kind's run. `decl.run`:
    `for (std.enums.values(discrete.Kind)) |k| for (s.units.items) |*u| try
    discrete.declare(s, u, k);`. The closing assert stays.

**(b) `isMixed` looks only at the module's top-level items.** VERIFIED: it loops
`vir.body(unit.module.body)`; in `generate_block_event_declaration.va` the only `always` is
inside `generate if (1) begin : g ... end`, so the module is judged not mixed, `initial hits =
0;` becomes a constant initial, and `hits` (which that `always` increments and the analog
block reads) gets no row: OLD `param hits integer = 0`, NEW none. Edit: `isMixed`'s first
loop runs through `decl.eachItem` with a private visitor `Mixed{ hit: *bool }` whose `item`
sets `hit` for `.assign`, `.always`, a `wreal` `.net`, and an `.initial` that is not `plain`
(the same four tests); build the env as `mark` does (`decl.envOf`, `defer env.deinit()`).
The second half (a discrete net read by name) is unchanged. `mark` already walks generate
items (`eachItem`).

**(c) `plain` refuses an `initial` whose value is a call.** VERIFIED. `plain` switches on
every instruction of the body, operands included, and `.call, .call_sys => return false`
fires on the `$clog2(9)` operand of `from_digital = $clog2(9);`, before `constant` (which
accepts `$clog2`, `$rtoi`, `$itor` and §4.3 math) is asked. So the module is judged mixed
and `from_digital` becomes a host-written row (NEW has `param from_digital integer = 0`, OLD
has none and holds the folded 4). Edit `plain`: collect the body's operands first, as
`held.zig` `Walk.body` does (`var used: std.AutoHashMapUnmanaged(Inst.Index, void) = .empty;
for (vir.body(b)) |i| try @import("control.zig").operands(s.arena, vir, i, &used);`), and
make the arm `.call, .call_sys => if (!used.contains(i)) return false,` (a call nothing
reads is a task enable, which the kernel runs; a call an expression reads is judged by
`constant`).

- OLD-side oracle: `src/analog/discrete_input.zig` lines 58 to 110 (the order),
  `src/analog/context.zig` `isMixed`, `src/analog/initial_state.zig` (`constantShape`).
- Red first: `src/Sema/digital_test.zig` or `lower_test.zig`: (a) the experiment source,
  rows `u.w, a, u.r`; (b) the generate fixture body, one row `hits`; (c) `integer k; initial
  k = $clog2(9);` read by analog: no param row, and the variable starts at 4. Planted
  faults: one `eachItem` pass with no kind filter (a); loop `unit.module.body` directly (b);
  drop the `used` test (c).
- Commands: the usual gate with filter
  `attributes_on_module_items|generate_block_event_declaration|ieee_1364_system_functions_in_both`;
  then the whole `diff-lower` once (the order change touches every mixed design). Lists:
  `lower.xfail` minus 3.
- Traps: `unit.discrete` is read by `variable.zig`, `format.zig`, `net.zig`, `portbind.zig`
  (LN4) as a set; only `declare` reads the runs. LN11 and LN12 add rows in this same
  function and land after this card.

---

### LN11. Explicit D2A event sites (`__d2a{k}`)

- Lines: 1 (`verilog-ams/ch07_mixed_signal/named_event_from_digital_reaches_analog.va`) plus
  the codes plan's four `new E0704` lines (§1). Size L. Depends on LN5. Skill:
  `compiler-construction`.
- Root cause, VERIFIED. `src/Sema/control.zig` `eventExpr`: `.posedge, .negedge` are E0704,
  and a bare name is read as an analog named event's flag whatever triggers it. No
  `__d2a` anywhere in `src/Sema`. In the fixture, `event dig_event;` is triggered by an
  `initial` (`#10 -> dig_event;`) and the analog block waits `@(dig_event) n = n + 1;`: OLD
  has the row `param __d2a0 integer = 0`, NEW none, and NEW's `n` never counts.
- OLD mechanism to port (all in `src/analog`):
  - A term of an analog event control is a D2A site when it is `posedge d`, `negedge d` or
    a bare `d`, and `d` is digital: a digital-owned value (LN5's owned list, before the
    reads filter) or a named event a digital process triggers (`context.zig` `d2aTerm`,
    `EventRefs` with `triggers_only`). An `or` list is searched term by term
    (`discrete_mark.zig` `Reads.eventTerms`).
  - Sites are numbered in the order the analog statements are walked; site k is a card row
    `__d2a<k>` (no instance prefix), integer, not local, default 0, declared BEFORE every
    digital input row (`discrete_input.zig` line 157). The host sets it nonzero for the solve
    at the tick the event occurred.
  - The term's value is that row's value (`event.zig` `lowerEventExpr`, first statement).
  - A digital value read INSIDE a statement a D2A term guards is read from a snapshot row
    `<name>__1b` (declared just before the value's own row), not the live row
    (`Reads.guarded`, `discrete_input.zig` lines 179 to 185).
- Edits:
  1. `src/Sema.zig`: `d2a_sites: std.AutoArrayHashMapUnmanaged(D2aKey, Air.Device.Param.Index)
     = .empty` with `pub const D2aKey = struct { instance: Zcu.Instance.Index, term:
     Inst.Index };` (8 bytes; written by `discrete.sites`, read by `control.eventExpr`; one
     row per site; array-hash so the order is the insertion order). `Unit`: `snaps:
     std.AutoHashMapUnmanaged(Inst.Index, Air.Device.Param.Index) = .empty` (a guarded
     value's `__1b` row). `Block`: `in_d2a: bool = false`.
  2. `src/Sema/discrete.zig`: `pub fn sites(s: *Sema, unit: *Unit) Allocator.Error!void`:
     walk the unit's analog blocks (through `decl.eachItem`, bodies recursively, bounded by
     `depth_max`) for `.event_wait`; split its event at `.event_or`; a term whose operand
     (under `.posedge`/`.negedge`, or itself) is a `.decl_ref` to a declaration in the
     unit's digital set is a site: append the `__d2a<k>` row (k =
     `s.d2a_sites.count()`, through LN7b's `param.addValueRow` with `.integer`, `.zero`, then
     set the row's `local` to false, or give `addValueRow` a `local: bool` argument) and
     `s.d2a_sites.put`. While inside the body of an `event_wait` that has a site, every
     `.decl_ref` read of a digital-owned declaration is recorded in a per-unit `guarded`
     set. The digital set: keep `mark`'s per-kind `owned` lists in the unit (`Unit.owned:
     std.ArrayList(Inst.Index)`, all kinds, unfiltered) plus the `.event` declarations a
     `.trigger` statement inside an `.initial`/`.always` body names (one more `eachItem`
     visitor).
     Call order in `decl.run`: units in the order the analog blocks are lowered (the three
     loops near the end of `run`: placed children, inserted connect instances, the root),
     because OLD numbers sites over the flattened analog blocks and NEW's lowering order
     already mirrors that; run it once, before the `discrete.declare` loops.
  3. `discrete.declare`: before a guarded name's own row, its snapshot row `<prefix><name>__1b`
     (same type, zero default, not local), into `unit.snaps`.
  4. `src/Sema/control.zig` `eventExpr`: first statement, `if (s.d2a_sites.get(.{ .instance =
     b.unit.instance, .term = i })) |row| return try expr.toBool(s, b, .{ .ref =
     s.param_args.items[@backingInt(row)].ref, .ty = .integer });`. `eventWait`: set
     `then_b.in_d2a = true` when any term of `x.event` is a site. `src/Sema/expr.zig`, the
     `decl_ref` read of a `.param` bind: when `b.in_d2a` (walk `b.parent` for an inherited
     flag, or copy it in `Block.child`) and `b.unit.snaps.get(d)` is set, read that row.
     The E0704 arm stays for a `posedge`/`negedge` whose operand is not digital.
- OLD-side oracle: the four functions named above; `ir/Lowered.zig` `DiscreteEvent`,
  `discrete_snaps`.
- Red first: `src/Sema/digital_test.zig`: the fixture's module: one row `__d2a0` before any
  other digital row, and `n`'s increment guarded by a load of that row; `always @(posedge
  clk)` is not involved, but `analog @(posedge clk) x = d;` with `reg clk, d` written by
  `initial`: rows `__d2a0`, `d__1b`, and no row `d` (it is read only under the guard), no
  E0704. Planted faults: number sites per unit (two units with a site each both get
  `__d2a0`: a duplicate row name, red); read the live row inside the guard.
- Commands: the usual gate with filter
  `named_event_from_digital_reaches_analog|explicit_d2a_reads_post_active|guarded_d2a_holds|posedge_in_an_analog_event_control|contribution_under_a_digital_event_rejected`.
  Lists: `lower.xfail` minus 1 to 5. `contribution_under_a_digital_event_rejected.va` wants
  E0406 after its E0704 goes; if it is not raised, leave that line to the codes plan with
  its refreshed reason.
- HYPOTHESIS (one of two): that a `-> e` inside `initial` is the Vir tag `.trigger` with the
  event's `decl_ref` as operand. Settle with `grep -n 'trigger' lib/std/vams/Vir/Inst.zig
  src/Sema/control.zig` (`control.zig` `trigger` lowers the analog one). The second: the
  site walk order equals OLD's for a design with sites in more than one unit; no fixture of
  the five has that, so the planted-fault test above is the only check.
- Traps: the new devices of these fixtures then need the host to set `__d2a<k>`; diff-codegen
  draws every card value, so both sides see the same flag. The mixed runner on the new
  driver is not this card.

---

### LN12. The §7.3.2 x/z plane row (`<name>__xz`)

- Lines: 1 (`verilog-ams/ch07_mixed_signal/receiver_reads_loaded_analog_state.va`). Size S
  on top of the codes plan's four-state card (the `new E0130,E0369` lines; old plan T11a).
  Do not start it alone: a row without the comparison is a wrong number waiting.
- Root cause, VERIFIED. The connect module reads `drive === 1'b1` in its analog block. OLD
  `src/analog/discrete_input.zig` (last block of `declareDiscreteInputs`): a digital input
  that is not real and whose every unguarded analog read is an operand of `===`/`!==` or a
  `case` subject (`Reads.fourStateOnly`) gets one more integer row `<name>__xz` (0 default,
  not local) right after its own row and its `__w<k>` word rows; an x or z in it is then a
  value, not §7.3.2's error. OLD rows: `...drive`, `...drive__xz`; NEW: `...drive` only.
- The row half, to add in `discrete.declare` when the four-state card lands: count, per
  digital-owned declaration, the analog reads and the reads that are a `.case_eq`/`.case_neq`
  operand or a `case` operand (outside a D2A guard, LN11); when the two counts are equal and
  nonzero and the type is not real, append `<prefix><name>__xz` and keep it in
  `Unit.xz: std.AutoHashMapUnmanaged(Inst.Index, Air.Device.Param.Index)`. The comparison
  half (`a === b` is `(a == b) and (a__xz == b__xz)` for a two-state literal, x/z literals,
  `casex`/`casez`) is the codes plan's.
- Question for the lead (also §5): one owner for both halves. Recommendation: the codes
  plan's four-state card takes this line and this paragraph.
- Red first and commands: with that card. Filter `receiver_reads_loaded_analog_state`.

---

### LN13. No code: one ruling, one line waiting on another branch

- Lines (2). Size S. Depends on LN0.
- `verilog-a/ch06_hierarchy/unnamed_generate_block_external_names.va`: a ruling. The
  fixture has six `analog` blocks that exist (`//! checks 6`) and two that do not (`if
  (genblk2) analog ...` with `parameter integer genblk2 = 0`, the then-arms). Device texts:
  OLD holds seven `$strobe` formats (the six less "inside g1 the numbering starts again",
  plus the two unselected then-arms); NEW holds exactly the six. §6.6.2: only the selected
  arm of a conditional generate is instantiated, and the nested `if (1)` inside loop `g1`
  is. Add to `tests/differential/lower.rulings`, clause `6.6.2` (cited):
  `verilog-a/ch06_hierarchy/unnamed_generate_block_external_names.va | 6.6.2 | new |
  -display $strobe | <why>`. HYPOTHESIS: that `-display $strobe` (one row, the multiset
  difference of 7 against 6) is the whole difference; the FAIL line of `diff-lower
  -Dlower-filter=unnamed_generate_block_external_names -Dlower-dump=unnamed_generate_block`
  prints the exact text to paste. The why: "§6.6.2 instantiates only the selected arm: the
  old side lowers both unselected `if (genblk2)` arms (two `$strobe`) and drops the `if (1)`
  nested in loop `g1` (one); the fixture counts six checks, the new side's six".
  Planted fault: change the expected text to `-display $strobe; -display $strobe`: the run
  must fail on a ruling that does not hold.
- `verilog-a/ch05_analog_behavior/timer_effectful_file_leaf.va`: STALE. The list says `held
  line` is missing; both devices now hold `rate, fd, fires, line`. The fixture's subject is
  how often a timer's period argument (`one_write(fd)`, which `$fwrite`s) is evaluated per
  event, which is L11c's subject (`l11c-timer-rearm`: OLD re-reads a timer's controls after
  its body, `src/analog/timer.zig` `finishTimers`). Do nothing until L11c is merged; then
  `diff-lower -Dlower-filter=timer_effectful_file_leaf -Dlower-why`: an XPASS deletes the
  line, anything else is L11c's remaining difference and keeps the line with the new reason.

---

### H1. T12b: a `dt = 0` point and `stateCtl(.query)` in diff-codegen's host

- Lines: 0 (it will move lines: expect new diff-codegen differences). Size M. Skill:
  `spice-engine`. Files: `tests/differential/codegen/dyn.zig`, `tests/differential/codegen.zig`.
- The hole, VERIFIED. `dyn.zig` `Run.run` builds every `SimState` as `.{ .t = t, .dt = 1e-9,
  .kind = .tran, ... }` and calls `stateCtl` only with `.commit` and `.revert`. The new
  codegen has `sim.dt > 0.0` and `sim.dt == 0.0` guards (`src/codegen/zig/ops/events.zig`
  cross and timer, `ops.zig`, `ops/filter.zig`, `calls.zig`) that no point ever takes the
  other way, and the new `stateCtl(.query)` answers false always while nothing compares it.
  TODO §5: the `dt > 0` plant stayed green.
- Edit `dyn.zig` `Run`:
  - `extras` becomes `4 + ...` (one more real: the query's answer), doc comment updated.
  - In `run`: `const fresh = step == 0 or !started;` computed before `started` is set; `const
    dt: f64 = if (fresh or step % 8 == 5) 0 else 1e-9;` and `.dt = dt` in `sim`. A fresh
    instance's first point is a transient's operating point, which a host runs at `dt = 0`;
    the points at `step % 8 == 5` are `dt = 0` with history present, which is what the
    guards protect (a kind of `.tran` keeps `kind == .tran and dt > 0` conjunctions honest).
  - After `updateState` and before the `.commit`: `e[3] = if (@hasDecl(D, "stateCtl"))
    @floatFromInt(@intFromBool(D.stateCtl(&m, &inst, &state, .query))) else 0;` and shift
    `smallSignal`'s and `limiting`'s slices by one (`e[4..]`, and the `e[extras - limit_len
    ..]` slice follows `extras`). When there is no `updateState`, `e[3] = 0`.
  - `checkRevert`, `checkJacobian`, `checkFused` take `sim` already, so they run at the same
    `dt`.
- Edit `codegen.zig` `compare`: `const len = rows_len + 4 + 5 * n * n + 3 * n + 1;` and
  wherever it names the extras by offset (the three breakpoint values are `rows_len + 0..3`),
  name the fourth "stateCtl(.query)" in the difference message.
- Oracle: old device against new, bit for bit, at the same points. Red first, two plants on
  the NEW side, each must turn a named fixture red and neither does today: (1) in
  `src/codegen/zig/ops/events.zig` delete `sim.dt > 0.0 and ` from the cross condition (both
  sites): `tools/build-slot.sh WT diff-codegen -Dcodegen-filter='cross'` must fail; (2) make
  the generated `stateCtl`'s `.query` arm return true. Revert both.
- Commands: `tools/build-slot.sh WT diff-codegen -Dcodegen-filter='cross|timer|transition|slew|idt|absdelay|laplace|zi_'`
  first, then the whole `diff-codegen` (a heavy slot, about 40 minutes cold). Lists:
  `codegen.xfail` gains a named line per fixture that now differs (it is 0 today); each new
  line is a wrong number found, to fix on the new side or, when OLD breaks the contract's
  `dt = 0` rule, to rule in `codegen.rulings`. Report the count in the PR body.
- Traps: `dyn.zig` and `codegen.zig` are H2's too (serialize H1 then H2). The old device is
  built `.record`; nothing here changes that.

---

### H2. T16b: a format generator through both devices

- Lines: 0. Size M. Skill: `test-plan`. Files: `tests/differential/codegen.zig`, new
  `tests/differential/codegen/format_gen.zig`.
- The hole, VERIFIED as far as the source shows. The run-time formatter is already held:
  diff-kernels compares `lib/kernels/str_format.zig` `zSFormatRt` with
  `lib/std/kernels/printf.zig` `zSFormatRt` on 10^5 random formats (`tests/differential/
  kernels/state.zig` `runFormat`), and it passes. What nothing generates inputs for is the
  compile-time half: a `$swrite`/`$sformat`/`$strobe` with a LITERAL format is translated to
  a run-time format by `src/codegen/zig/strings.zig` `translate` and `conv` (the port of
  OLD's `translateFormat`/`appendConv` in `src/codegen/device/cg_display.zig`), which
  decides flags and fill per operand type. `research/reconcile.md` §3d: `%-08h`, `%0Nc`,
  `%0Ns` on a string pad with spaces NEW, zeros OLD; no fixture has them.
- Design: diff-codegen already builds both devices of a source and compares the display
  records and written files byte for byte. Feed it generated sources.
  - `format_gen.zig`: `pub const count = 3;` and `pub fn source(arena: Allocator, k: u32)
    ![]const u8` returning one module per operand type (0 integer, 1 real, 2 string): a
    module with one electrical port pair, `integer i; real x; string s, t;` set from `V(p,
    n)` so nothing folds (`i = V(p, n) * 1000; x = V(p, n) * 1e3; s = (V(p, n) > 0) ? "ab" :
    "wxyz";`), and one statement per format: `$swrite(t, "<fmt>", <operand>);
    $strobe("%s|", t);`. The formats are the full product, in a fixed order: flags (every
    subset of `-`, `+`, space, `0`: 16) times width (none, 1, 8) times precision (none,
    `.0`, `.3`) times conversion (`d h x o b c s e f g r` and their capitals). A conversion
    the operand type refuses on BOTH sides is still emitted: both sides must refuse alike.
    Statement count per module is 16 * 3 * 3 * 22 = 3,168; if a device of that size builds
    slower than 60 s, split each type into three modules by width (then `count = 9`).
  - `codegen.zig` `runAll`: the fixture list is `collect(...)` plus `gen:format<k>` for k in
    `0..format_gen.count`; where the loop reads `source` from `path`, a `gen:` name takes
    `format_gen.source` instead (and `path` is the name, the include list unchanged). The
    filter, `codegen.xfail` and the rulings treat it as any other name.
- Oracle: old device against new, bytes. Red first: the three generated devices differ
  today if the reconcile note holds (that is the red run; paste its first FAIL line into the
  PR). Then fix `strings.zig` `conv` until they agree, each fix checked against OLD's
  `appendConv` for the same (letter, operand type, flags). If they already agree, the note
  is out of date: plant the fault instead (drop `zc.zc_zero` for a string operand in
  `conv`) and it must go red.
- Commands: `tools/build-slot.sh WT diff-codegen -Dcodegen-filter='gen:format'`, then
  `tools/build-slot.sh WT test-codegen`. Lists: none expected to change at the end.
- Traps: a `gen:` name must never reach `lower.xfail` handling as a path on disk
  (`codegen.zig` reads `lower.xfail` only as a set of names: safe). Serialize after H1.

---

### H3. `fold.math.sinh`: draws that can show a difference, judged by the f128 reference

- Lines: 0. Size S. Skill: `test-plan`. File: `tests/differential/kernels/math.zig`.
- State, VERIFIED. OLD `lib/kernels/fold.zig` folds `sinh` with `std.math.sinh`; NEW
  `lib/std/kernels/fold.zig` with Gompute's. `folds()` draws each operand with `constDraw`
  (any magnitude), so almost every draw overflows on both sides: the last gate's log reads
  `old-side bug: fold.math.sinh: 4 of 100000 differ; against f128 the old side is strictly
  farther on 3 (old max 0.744 ulp), the new one on 1, within its bound (new max 0.663
  ulp)`. Four draws are not a sample.
- Edit `folds()`: for the one-argument real functions, draw from the function's own range,
  the table `scalar()` already uses a few lines above (`sinh`, `cosh`: `g.Real(-720, 720)`;
  `exp`: `(-750, 750)`; `tanh`: `(-40, 40)`; `log`, `ln`: `(1e-300, 1e300)`; any function
  not in the table keeps `constDraw`). Write the table once as a comptime
  `std.StaticStringMap` of `{lo, hi}` keyed by the `MathFn` tag name and read it in both
  places. Half the draws from the range, half `constDraw` as now (so the specials stay).
- Decision: rule it, do not change the fold. The reference is the tiebreaker the harness
  already uses (`judgeAt`, `bounds`: `sinh` 1.75 ulp): the run passes when the new side
  stays inside its bound on every draw and prints the old-side line with the new counts. If
  a draw puts the new side outside 1.75 ulp, that is a kernel bug: report the draw, do not
  list it.
- Red first: plant `.sinh => .{ .real = math_k.sinh(x) * (1.0 + 4.0 * std.math.floatEps(f64))
  }` in `lib/std/kernels/fold.zig`: `diff-kernels` must fail on `fold.math.sinh` (it would
  pass today on the 4 in-range draws only by luck of where they fall; with the ranged draws
  it must fail). Revert.
- Commands: `tools/build-slot.sh WT diff-kernels`. Lists: `kernels.xfail` unchanged (empty).

---

### H4. A noise-PSD number oracle, which also holds `linearOnly`'s guard

- Lines: 0. Size S. Skill: `spice-engine`. Files: new `tests/host/noise_psd.va`, new
  `tests/host/noise_psd_host.zig`, one row in `build/rewrite.zig` `codegenHosts`.
- The hole, VERIFIED. Commit 1b88b3c1 made `noiseCore` compute the linear part alone
  (`src/codegen/zig/noise.zig` `linearAir`, guarded by `linearOnly`: an addend is zeroed
  only where the sum goes to linear readers; a sum a PSD argument, a condition or a kernel
  reads keeps its whole value). Its test (`src/codegen/test.zig`, "noiseCore drops a
  contribution's deterministic addend, and keeps the one a PSD reads") looks for the text
  `x[0]` in the emitted function: a shape, not a number. A wrong PSD that still mentions
  `x[0]` passes, and diff-codegen sees this only if a suite fixture has the shape.
- The oracle: numbers derived by hand, on the device the new backend emits.
  - `tests/host/noise_psd.va`:

    ```verilog
    `include "disciplines.vams"
    module noise_psd(p, n);
      inout p, n; electrical p, n;
      parameter real r = 1k;
      real y;
      analog begin
        y = V(p, n) / r + 2.0 * white_noise(1e-18, "a");
        I(p, n) <+ y + 3.0 * white_noise(y, "b");
      end
    endmodule
    ```

  - `tests/host/noise_psd_host.zig`, shaped as `tests/host/integer_param_host.zig` (imports
    `contract` and `device`; `S = contract.RefFamily(f64, ...)` with no lanes; `D.derive`
    and `D.setup` when declared): set `x[p] = 2.0`, `x[n] = 0`, call `D.noisePsd(S, x,
    &model, &inst, sim)` with `sim.kind = .noise`, and for the two entries of `D.noise_gens`
    (find each by its `(row, col)` and by the white level) expect, with `expectEqual` (bit
    for bit, no tolerance: the factor is exact by construction):
    generator a: `coeff == 2.0`, `white == 1e-18`, `flicker == 0`;
    generator b: `coeff == 3.0`, `white == 2.0e-3` (`y` at the point is `V/r = 2/1000`; the
    noise term of `y` is zero in the deterministic body), `flicker == 0`.
    A second test at `x[p] = 3.0` expects b's `white == 3.0e-3`: the PSD follows the
    unknown.
  - `build/rewrite.zig` `codegenHosts`: add `.{ .host = "tests/host/noise_psd_host.zig", .va
    = "tests/host/noise_psd.va" }` to `hosts`. The step is then `codegen-noise_psd_host`,
    run wherever `codegen-integer_param_host` runs today.
- Red first, two plants in `src/codegen/zig/noise.zig`, each must fail the host test and
  both pass the existing text test or fail it for the wrong reason: (1) `linearOnly`: set
  every mark true and return (the guard removed): b's `white` reads 0, not 2e-3; (2)
  `linearAir`: return `dg.air.*` unchanged (the addend kept): a's `coeff` is `(V/r + 2) -
  V/r`, which is not 2.0 bit for bit at `V = 3` (if it happens to round to 2.0 at both
  points, add a third point `x[p] = 0.7`). Revert both.
- Commands: `tools/build-slot.sh WT check`, then the step that holds
  `codegen-integer_param_host` (read `codegenHosts`'s caller in `build/rewrite.zig` for its
  name; it is the diff-codegen group), filtered so only the hosts run if a filter exists,
  else whole. Lists: none.
- Traps: `tests/host/*.va` are VerA's own inputs, not the conformance submodule: no
  submodule push. If `white_noise(y, ...)` with a `y` that holds a noise term is refused by
  the new front end, use the unit test's exact second body (it is this one) and report.

## 4. File conflicts and what can run side by side

| File | Cards | Order |
|---|---|---|
| `tests/differential/lower.zig`, `build/rewrite.zig` | LN0, (H4 adds one row to `rewrite.zig`) | LN0 first, alone |
| `src/Sema/net.zig` (`nets`, `declareNet`) | LN6, LN3 | LN6 then LN3 |
| `src/Sema/portbind.zig` | LN4 (LN3 only reads it) | LN4 before LN3 |
| `src/Sema/decl.zig` `run` | LN7a (one call), LN3 (one loop), LN5 (the declare loops), LN11 (one call) | LN7a, LN3, LN5, LN11 |
| `src/Sema/param.zig`, `paramset.zig`, `param_paramset.zig` | LN7a, LN7b; `param.zig` also LN8 (`asType` only) | LN8 and LN7a touch different functions and can merge either way; LN7b after LN7a |
| `src/Sema/format.zig` `declSize` | LN8, later LN12 | LN8 first |
| `src/Sema/eval.zig`, `eval_fn.zig`, `walk.zig` (`applyGivens`) | LN8; `walk.zig` also LN7b (one loop elsewhere) | independent hunks |
| `src/Sema/control.zig`, `variable.zig`, `func.zig` | LN2; `control.zig` also LN11 (`eventExpr`) | LN2 then LN11 |
| `src/Sema/discrete.zig` | LN5, LN11, LN12 | in that order |
| `src/Sema.zig` (`Unit`, fields) | LN2, LN4, LN5, LN11 | small additive hunks; rebase |
| `src/Zcu.zig`, `connect.zig` `preorder` | LN7b | alone |
| `lib/std/vams/Vir/Inst.zig`, `AstGen/decl.zig`, `src/Sema/resolve.zig` | LN6 | alone; tell the frontend owner |
| `tests/differential/lower/tables.zig` | LN1 | alone |
| `tests/differential/lower.rulings` | LN8, LN7b, LN13 | one line each; rebase |
| `tests/differential/lower.xfail` | every card | delete own lines only; rebase |
| `tests/differential/codegen/dyn.zig`, `codegen.zig` | H1, H2 | H1 then H2 |
| `tests/differential/kernels/math.zig` | H3 | alone |
| `tests/host/*`, `build/rewrite.zig` `codegenHosts` | H4 | alone |

Two that can always run in parallel with anything: LN1 and H3. Good pairs after LN0:
LN8 with LN2; LN7a with LN6; LN4 with LN1; then LN3 with LN7b; then LN5; then LN11.
H1 to H4 touch no `src/Sema` file and run beside the LN cards (H1 and H2 serialize; H1
needs a heavy slot for its whole `diff-codegen`).

## 5. Open questions, each with a recommendation

1. **`$rng.N` rows (LN1): filter the old rows in the harness, or mint hidden held rows in
   Sema as `research/lower.md` T3 planned?** Recommendation: filter. Codegen already owns
   the seed per call site (L8), the LRM calls the seed invisible, and a second owner would
   be a regression in design. The price is that diff-lower no longer counts internal-seed
   sites; diff-codegen compares their behaviour instead, for the first time.
2. **Real to `integer` past 32 bits (LN8a): wrap as OLD does, or keep NEW's saturation?**
   Recommendation: wrap whenever an `i64` holds the rounded value, saturate only past it.
   The LRM is silent, so OLD decides, and two fixtures' own checks want the wrap
   (`realwide == 1`, `a == 1`) while `integer_conversion_saturates.va` (1e300) keeps its
   ruling unchanged.
3. **Paramset chains (LN7b): is NEW's reading (each link's statements are the next link's
   overrides) the LRM's, so `chained.pmodel.gain = 6` is ruled?** Recommendation: yes, as
   `research/lower.md` §10 Q4 already decided; the module's value is 6 either way. If the
   lead prefers OLD's reading (every link assigns the module, far links keep defaults),
   LN7b's step 1 must fold each far level with no givens: say so before LN7b starts.
4. **Who owns the x/z plane (LN12) and with it the four-state compare?** Recommendation:
   the codes plan's four-state card takes `receiver_reads_loaded_analog_state.va` and
   LN12's row rule; this plan keeps LN11 (D2A sites) and its four `E0704` lines.
5. **`Inst.Net.flags.out_of_context` (LN6) edits the frontend's package.** Recommendation:
   allow it as written (one bit, one line in AstGen); it is the smallest piece of the old
   TV2 and seven wrong-row lines hang on it, two of them merged nodes.
6. **H1's `dt = 0` points beyond the first: realistic?** A transient host passes `dt = 0`
   only at its operating point. Recommendation: keep the extra `step % 8 == 5` points; both
   devices get the same `SimState`, the contract does not forbid it, and without history
   present the guards the hole is about are not exercised.
7. **`unnamed_generate_block_external_names.va` (LN13): a ruling although OLD is wrong in
   two directions (two rows too many, one missing)?** Recommendation: yes; the fixture's own
   `checks 6` and §6.6.2 both side with NEW, and the ruling text states both halves.
