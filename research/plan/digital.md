# Plan: digital (the `.v` lists of L15, and L15b)

Planner: plan-digital, 2026-12-03, tree `cand7` @ 60db6428. No build was run. Every finding is from
the source, from the two ready binaries on one fixture at a time (`--run`, `--emit-rtlil`,
`--emit-zig`: none spawns `zig`), and from the old side's memoized runs under
`~/.cache/zig-<store>/vera-comp-memo/old` (the last gate's `--emit-exe` and `--check` results of the
frozen `vera`, read as stored). What needs a build to settle is marked HYPOTHESIS with its command.

Words used below. OLD: `lib/sim/digital` (the `--run` interpreter), `lib/sim/rt` and
`src/codegen/digital` (the native `.v` executable and device). NEW: `src/Sema/digital*`,
`lib/std/sim`, `src/codegen/digital_next*`. "Ruling": a line of `<list>.rulings`; the old side is
wrong or outside the contract and a tiebreaker in the harness holds the new side to an independent
verdict. `<wt>`: the implementer's worktree.

## 1. Coverage

Scope: `digital_exe.xfail` 47, `digital_device.xfail` 29, `sim.xfail` 11, `rtlil.xfail` 5, and the 12
`comp.xfail` lines whose fixture is a `.v` and whose reason is not `not built: backend vpi` (those 5
are plan-vpi's). Total 104, computed by a script over the five lists
(`research/plan/digital.tsv`: list, path, task; 104 rows). Nothing is left over: the script exits 1
on a line no rule matches, and it exits 0.

| Task | Root cause | digital_exe | digital_device | sim | rtlil | comp | total |
|---|---|---:|---:|---:|---:|---:|---:|
| A1 | §18.3.1: the same literal file name in two `$dumpports` is found only when the second runs | 1 | 1 | 1 | 0 | 1 | 4 |
| A2 | §3.8: a non-constant attribute value is accepted (Vir drops a process's attributes; no check at all) | 1 | 1 | 1 | 0 | 1 | 4 |
| A3 | W1153 with arguments left over blames the format, not the first leftover | 2 (then B1) | 0 | 2 | 0 | 2 | 4 (+2) |
| A4 | E0247 on a UDP delay underlines the whole literal on the 1364 route | 0 | 0 | 0 | 0 | 1 | 1 |
| B1 | the old native runtime prints a run diagnostic as one line; the new executable prints `--run`'s | 35 (+2 after A3) | 0 | 0 | 0 | 0 | 35 (+2) |
| B2 | old-side shapes and bugs with a fixture verdict to hold the new side to (rulings never written) | 8 | 27 | 0 | 5 | 7 | 47 |
| B3 | a library-map refusal (E0244) is the driver's; diff-sim has no driver | 0 | 0 | 7 | 0 | 0 | 7 |
| total | | 47 | 29 | 11 | 5 | 12 | 104 |

B2 by kind: 25 pinless tops whose old `--check` does not compile (digital_device); 5 "old shape"
fixtures already ruled in `sim.rulings` (G13 of `research/dlower.md`) x 2 lists (comp,
digital_exe) + `forward_reference_reg_rejected.v` in digital_device = 11; `stop_suspends.v` x 2;
`definition_inside_module_rejected.v` x 4; `macro_text_1800_forms_warn.v` x 1 (digital_exe; comp
already rules it); 4 rtlil lines.

Not in the 104, reported so they are not lost:
- `comp.xfail` has 4 lines tagged `digital_exe (build remarks)` on `.va` fixtures
  (`verilog-a/ch09_system_tasks/{fdebug,fmonitor,fstrobe,fwrite}.va`: "the runs wrote 1 and 0
  files"). They are analog `--run` decks whose `$fopen`/`$fwrite` writes a file on the old side
  only: L16/TD1, not a `.v` backend. The tag is the judge's fallback
  (`tests/differential/comp/judge.zig` `owner`: status, stderr and stdout equal). B2 makes that
  fallback digital-only so the four lines are re-owned `rw-codegen (run)`.
- `verilog-ams/ch09_system_tasks/r_format_in_the_digital_context_without_argument_rejected.va` and
  `verilog-ams/digital/bare_event_trigger_in_analog_rejected.va` are `.va` lines owned
  `rw-lower`: plan-lower-codes / plan-diag-text.
- `verilog/08_udp/definition_inside_module_rejected.v` shares its root cause with two `.va` lines
  (`keyword_function_name_rejected.va`, `reject_4_7_2_1_analog_function_with_range.va`): the old
  parser reports E0206 itself, so it fires on a tree with other parse errors; the new E0206 is
  AstGen's and AstGen does not run on a tree that did not parse. plan-diag-text was told; B2
  rules the `.v` one.

## 2. Task cards

Order: wrong accepts and wrong text first (A), then the crash and the contract hole (C, D), then
the lists that are rulings (B). B does not wait for C or D.

| Card | Title | Lines cleared | Size | Depends on |
|---|---|---|---|---|
| DG-A | Four fixes in Sema's digital lowering and std_sim (A1-A4) | comp 5, digital_exe 2, digital_device 2, sim 4 = 13 | M | none |
| DG-B | The rulings and their two tiebreakers (B1-B3) | comp 7, digital_exe 45, digital_device 27, sim 7, rtlil 5 = 91 | M | A3 for 2 of B1's lines |
| DG-C | L15b old side: the two boundaries move from `State` to `Instance` | none (a crash; `main` PR) | M | DB1 on the same file |
| DG-D | L15b new side: `std_sim.Device`'s `State` becomes plain bytes | none (a contract hole) | L | DG-C (same test file, same shape) |

---

### DG-A. Four fixes in Sema's digital lowering and std_sim

Lines cleared: comp 5, digital_exe 2, digital_device 2, sim 4. Size M (about 150 lines of code and
80 of tests). Depends on: nothing. One branch, four commits, each with its own red test.

#### A1. §18.3.1: a literal file name given to two `$dumpports` calls (4 lines)

Fixture: `verilog/18_vcd/dumpports_same_file_rejected.v` in comp, digital_exe, digital_device, sim.

Root cause, VERIFIED. Old: `lib/sim/digital/evcd.zig` `check` (called when a statement is
compiled, before any process runs) keeps the literal names in `Run.dumps.ports_check.files` and
fails with `r.exprFail(a, "§18.3.1: the same file_pathname shall not be given to two $dumpports
calls")` at the name argument: a compile error (E1100 at 28:19, then `error: could not compile due
to 1 previous error(s)`). New: `src/Sema/digital/vcd.zig` `ports` checks the scope rules only; the
same-name rule exists only at run time (`lib/std/sim/evcd.zig`, `s.fail(.E1100, "§18.3.1: the same
file_pathname …")`). So `--run` prints the error with no summary line (comp line 10), `--check`
and `--emit-exe`'s build exit 0 (digital_device, digital_exe), and diff-sim sees "0 run
diagnostics old, 1 new". Spot check: `vera-next --emit-zig` of the fixture exits 0 and writes a
device; `vera --run` ends with the summary line and `vera-next --run` does not.

The edit.
- `src/Sema/digital.zig`, `pub const Lower = struct`, after the field `dumps: bool = false,`:
  ```zig
  /// §18.3.1 the literal file names `$dumpports` calls gave so far, in walk
  /// order. ponytail: a linear scan, a design holds a handful of calls.
  dumpports_files: std.ArrayList([]const u8) = .empty,
  ```
- `src/Sema/digital/vcd.zig`, `pub fn ports`, in `for (args, 0..) |e, k|`, between the
  `if (k + 1 != args.len) return …;` statement and `l.b.setSite(l.argSite(l.frame, i, k));`:
  ```zig
  // §18.3.1 "Specifying the same file_pathname multiple times is not
  // allowed": a literal name is judged here, before any process runs
  // (lib/sim/digital's `evcd.check`); a computed one when it runs.
  if (e.toIndex()) |ei| if (Lower.tag(l.virOf(l.frame), ei) == .str) {
      const vir = l.virOf(l.frame);
      const sd = vir.instructions.items(.data)[@backingInt(ei)].str;
      const name = vir.string_bytes[@backingInt(sd.start)..][0..sd.len];
      for (l.dumpports_files.items) |seen| if (std.mem.eql(u8, seen, name))
          return l.rejectArg(l.frame, i, k, "§18.3.1: the same file_pathname shall not be given to two $dumpports calls");
      try l.dumpports_files.append(l.a, name);
  };
  ```
  `Lower.rejectArg(l, f, call, k, msg)` sets `why_at` to argument `k`'s first token
  (`Lower.argSite`), the byte the old side blames; `Why.code` stays its default E1100.

Old-side oracle: `lib/sim/digital/evcd.zig` `check`, the `.ports` arm (the `str_literal` branch).
No LRM disagreement.

Red first. In `src/Sema/digital_test.zig`, with the existing helper `rejection1364(a, src)`:
```zig
test "§18.3.1: a literal file_pathname given to two $dumpports calls is rejected at the second, before the run" {
    // arena as the neighbouring tests
    const src =
        \\module dev(a, y); input a; output y; assign y = ~a; endmodule
        \\module top;
        \\  reg a; wire y, w;
        \\  dev u(a, y);
        \\  dev v(a, w);
        \\  initial begin
        \\    $dumpports(u, "same.evcd");
        \\    $dumpports(v, "same.evcd");
        \\  end
        \\endmodule
    ;
    const why = try rejection1364(a, src);
    try std.testing.expectEqualStrings("§18.3.1: the same file_pathname shall not be given to two $dumpports calls", why.text);
    try std.testing.expectEqual(@as(u32, @intCast(std.mem.lastIndexOf(u8, src, "\"same.evcd\"").?)), why.at);
}
```
It fails today with `error.TestExpectedError` (the lowering accepts). Second test: the same source
with `"other.evcd"` in the second call lowers (`lowerSource1364`). Planted fault after the fix:
delete the `append` line; the first test must go red.

#### A2. §3.8: an attribute value is a constant expression (4 lines)

Fixture: `verilog/03_lexical_conventions/attribute_value_is_constant_rejected.v`
(`(* attr = N *) initial $display(N);` with `integer N`) in comp, digital_exe, digital_device, sim.

Root cause, VERIFIED. Old: `lib/sim/digital/elab_declare.zig` calls `compile.checkAttributes(r,
m.attrs, scope)` once per instance unless `r.analog.mixed`; `lib/sim/digital/constness.zig`
`checkAttributes` fails at the value with "§3.8: an attribute value must be a constant
expression". `m.attrs` is every attr_spec of the module, flattened by the old parser. New: no
check anywhere under `src/Sema/digital*`, and `lib/std/vams/Vir/Inst.zig` `Process` is `{ body }`
only, so an attribute before `initial`/`always` never reaches Sema. Probed with both binaries
(`--run`, old exit 1 with the §3.8 error, new exit 0) on an attribute before: `initial`, `always`,
a `reg` declaration, a module instance, a statement, a continuous assignment. The class is wider
than the fixture. Old accepts a value naming a parameter, a genvar, a constant function call and
a name the module scope does not hold (its `.ident` arm in attribute mode); so must new.

The edit.
- `lib/std/vams/Vir/Inst.zig`:
  ```zig
  /// `analog`, `initial`, `always`, `specify`: one body. `attrs`: the §2.9
  /// attribute specs of the instances prefixing an `initial` or `always`.
  pub const Process = extern struct { body: Body, attrs: List(Attr) = .empty };
  ```
  Every reader takes the payload by field (`payloadOf(vir, Inst.Process, i).body`), and
  `AstGen/prim.zig`'s `Inst.Process{ .body = b }` keeps the default.
- `lib/std/vams/AstGen/stmt.zig`, `pub fn process`: before the `const analog = ag.analog;` line add
  `const attrs: Vir.List(Inst.Attr) = if (tag == .initial or tag == .always) try decl.prefixAttrs(ag, scope, tree.nodeMainToken(node)) else .empty;`
  and build `Inst.Process{ .body = b, .attrs = attrs }`. `decl.prefixAttrs` already serves
  declarations, statements and instances; the analog tags are left out so no analog device's Vir
  moves.
- `src/Sema/digital/decl.zig`: add `const constness = @import("constness.zig");`, the function
  below, and in `fn items`, directly before the loop whose arm is `.initial, .always => {` (the
  third `for (all) |i| switch`), one loop:
  ```zig
  // §3.8, judged once the scope's names are bound, for every item Vir
  // keeps attributes on.
  for (all) |i| try attrValues(l, f, vir, switch (Lower.tag(vir, i)) {
      .initial, .always => Lower.payload(vir, Inst.Process, i).attrs,
      .io => Lower.payload(vir, Inst.Io, i).attrs,
      .net => Lower.payload(vir, Inst.Net, i).attrs,
      .variable => Lower.payload(vir, Inst.Variable, i).attrs,
      .param => Lower.payload(vir, Inst.Param, i).attrs,
      .instance => Lower.payload(vir, Inst.Instance, i).attrs,
      else => continue, // else: an item Vir keeps no attributes on
  });
  ```
  ```zig
  /// IEEE 1364-2005 §3.8 `attr_spec ::= attr_name [ = constant_expression ]`:
  /// rejects the first spec of `attrs` whose value is no constant, at the
  /// value, as lib/sim/digital's `constness.checkAttributes`. A mixed
  /// design's are the analog compile's to judge.
  fn attrValues(l: *Lower, f: u32, vir: *const Vir, attrs: Vir.List(Inst.Attr)) Error!void {
      if (l.options.mixed) return;
      for (vir.list(Inst.Attr, attrs)) |a| {
          const b = vir.body(a.value);
          if (b.len == 0) continue;
          const value = b[b.len - 1].toRef();
          const o = (try constness.offender(l, vir, value, true)) orelse continue;
          // A name no scope here holds is taken as constant, as the old
          // side's attribute mode does.
          if (Lower.tag(vir, o.inst) == .str_ref) continue;
          return l.reject(f, value, "§3.8: an attribute value must be a constant expression");
      }
  }
  ```
  Leave a `// ponytail:` line above `attrValues`: a statement's attributes (`Inst.Block.attrs`), a
  call's (`Vir.callAttrs`) and a continuous assignment's (Vir keeps none) are not judged; add each
  with its fixture.

Old-side oracle: `lib/sim/digital/constness.zig` `checkAttributes` and `isConstantExpression(…,
attribute = true)`. LRM: IEEE 1364-2005 §3.8, Syntax 3-3.

Red first.
- `lib/std/vams/AstGen/test.zig`, with its `dump` helper: the dump of
  `module m; integer N; (* a = N *) initial ; endmodule` holds an `initial(` line whose `attrs=`
  list is not empty. Red today (the field does not exist: write the test against the field name
  so it fails to compile first, then passes).
- `src/Sema/digital_test.zig`, `rejection1364`, one test over four sources, each expecting
  `why.text` = the §3.8 message and `why.at` = the byte of the `N` inside `(* a = N *)`:
  `module m; integer N; (* a = N *) initial $display(N); endmodule`;
  `… (* a = N *) always @(N) ; …`; `… (* a = N *) reg r; …`;
  `module c; endmodule module m; integer N; (* a = N *) c u(); endmodule`.
  And `lowerSource1364` accepts `module m; parameter P = 1; (* a = P + 1 *) initial ; endmodule`
  and `module m; (* a = nowhere *) initial ; endmodule`.
- Planted fault after the fix: make `attrValues` return at once; the four rows go red.

Traps. `tests/conformance/tests/verilog/pli/attributes.v` uses parameters and a genvar in
attribute values on a wire, instances, a function and ports: it must still lower (`offender`
treats `.param`, `.genvar`, `.function` as constant). The AstGen tests that print a Vir dump now
print `attrs=[…]` on every process: update any expected text there. `diff-astgen` hashes the Vir
of both thread counts only, no golden moves.

#### A3. W1153 with arguments left over blames the first leftover (4 lines, and 2 for B1)

Fixtures: `verilog/17_system_tasks/sformat_excess_argument_warning.v` (old 20:25, new 20:17) and
`native_sformat_dynamic.v` (third warning: old 31:22, new 31:17) in comp and sim; their
digital_exe lines need B1 as well.

Root cause, VERIFIED. Old: `lib/sim/digital/display.zig` `walk` with `only_first`: when the
format is used up and arguments remain it calls `sformatMismatch(self, if (e != .none) e else
args[0])`, `e` the first leftover ("W1153 points at the first leftover, or the format past a null
one"); a format short of arguments calls `short` at the format. New: one static site per
instruction (`Builder.setSite`); `src/Sema/digital/task.zig`, the `.swrite, .sformat` arm, sets
it to the format argument for both cases, and `lib/std/sim/display.zig` `dynamic` ends with `if
(next != args.len) try mismatch(s);`, which warns at `State.pc`. Which argument is left over is
known only when the format is read, so the site must be picked at run time. Spot check: the two
fixtures' `--run` output on both binaries, positions as listed.

Design (the six questions for the one new table). In: one source byte per argument after the
format of each `$swrite`/`$sformat` whose format is no literal. Out: a `Diag.Loc` on report. Count:
the sum of those argument counts, a few per design; read only when a W1153 is reported (cold).
Width: `u32` byte. Written once, by Sema. Lifetime: the compilation, or an executable's constant
data. It rides as a tail of `Lowered.pc_sites` after the `insts.len` instruction rows, so no
signature changes anywhere (`exe.report`, `exe.Config`, `writeExe`, `runSites` and diff-sim's
`diagOf` already index `pc_sites` by `Diag.at`).

The edit.
- `lib/std/sim/Program.zig`:
  ```zig
  /// … (keep the existing sentence) … `sites`: the row of its first
  /// argument's blame byte in the argument tail of `pc_sites` (row
  /// `insts.len + sites + k` for `args[k]`), `no_sites` when none was written.
  pub const Dynamic = struct {
      format: u32, args: List, nets: List, pc: u32, lib: List, sites: u32 = no_sites,
      pub const no_sites: u32 = std.math.maxInt(u32);
  };
  ```
- `lib/std/sim/Builder.zig`: field `arg_sites: std.ArrayList(u32) = .empty,` documented "the
  argument tail of `pc_sites` (`Program.Dynamic.sites`): Sema appends, `digital.lower`
  concatenates".
- `src/Sema/digital/format.zig`: `fn dynamic(l: *Lower, call: Inst.Index, at: usize, args:
  []const Inst.Ref, pc: u32)`; before its loop `const sites: u32 =
  @intCast(l.b.arg_sites.items.len);`; the loop becomes `for (args[1..], 1..) |v, k|` and appends
  `try l.b.arg_sites.append(l.a, l.argSite(l.frame, call, at + k));`; the `Program.Dynamic`
  literal gains `.sites = sites`. Its one caller in `show` passes `call, at` (`at` is already
  "the format's argument position").
- `src/Sema/digital.zig`, `lower`'s return value: `.pc_sites = try std.mem.concat(l.a, u32, &.{
  l.b.pc_sites.items, l.b.arg_sites.items }),` (the assert two statements above, on
  `l.b.pc_sites`, stays). `Lowered.pc_sites`' doc comment: one row per `Program.insts` row, then
  the argument tail.
- `lib/std/sim/State.zig`: `Diag.Of.pc` documents "a `pc_sites` row: an instruction's pc, or a
  row of its argument tail"; add
  ```zig
  /// `warn` blamed at row `at` of `pc_sites`' argument tail, not at the
  /// current pc (asserts `at >= p.insts.len`).
  pub fn warnAt(s: *State, code: vams.Diag.Code, at: u32, comptime f: []const u8, args: anytype) Error!void {
      assert(@tagName(code)[0] == 'W');
      assert(at >= s.p.insts.len);
      try s.record(code, .pc, at, try std.fmt.allocPrint(s.arena, f, args));
  }
  ```
- `lib/std/sim/display.zig`, `fn dynamic`, its last statement:
  ```zig
  if (next != args.len) {
      // W1153 points at the first leftover, or at the format past a null one.
      if (args[next] == none or d.sites == Program.Dynamic.no_sites) return mismatch(s);
      try s.warnAt(.W1153, @intCast(p.insts.len + d.sites + next), mismatch_text, .{});
  }
  ```
  with `mismatch_text` the string `mismatch` prints today, named once.
- `lib/std/sim/exe.zig` `report` and `src/codegen/digital_next.zig` `writeExe`: the assert
  `pc_sites.len == 0 or pc_sites.len == …insts.len` becomes `>=`.
- `src/Sema/digital/task.zig`, the `.swrite, .sformat` arm: the comment now says the leftover
  case is blamed through `Dynamic.sites`; the `setSite` line stays (the short case).

Old-side oracle: `lib/sim/digital/display.zig` `walk` (the `only_first and arg != 0` branch),
`operand`, `short`, `sformatMismatch`. The LRM (§17.2.3) fixes only "issue a warning and
continue", so the old side decides the byte.

Red first. `src/Sema/digital_test.zig`:
```zig
test "W1153: arguments left over blame the first leftover, a format short of arguments blames the format" {
    const src =
        \\module top;
        \\  reg [8*8:1] s;
        \\  reg [8*5:1] fmt;
        \\  initial begin
        \\    fmt = "%0d";
        \\    $sformat(s, fmt, 1, 22);
        \\    fmt = "%h+%h";
        \\    $sformat(s, fmt, 4'hc);
        \\  end
        \\endmodule
    ;
    const lowered = try lowerSource1364(a, src);
    var out: std.Io.Writer.Allocating = .init(a);
    var st: std_sim.State = try .init(a, &lowered.program, &out.writer);
    try std_sim.Interp.run(&st);
    try std.testing.expectEqual(@as(usize, 2), st.diags.items.len);
    try std.testing.expectEqual(@as(u32, @intCast(std.mem.indexOf(u8, src, "22").?)), lowered.pc_sites[st.diags.items[0].at]);
    try std.testing.expectEqual(@as(u32, @intCast(std.mem.indexOf(u8, src, "fmt, 4'hc").?)), lowered.pc_sites[st.diags.items[1].at]);
}
```
Red today on the first position (it is the byte of `fmt`). Planted fault after the fix: use
`next + 1` in `warnAt`'s row; red.

Traps. `Dynamic` lives in `Program.extra` as raw words (`Builder.extraOf`, `Program.extraData`),
so `serial.zig` needs no edit; `src/codegen/digital_next/native.zig` does not read it. A literal
`$sformat` format with leftovers is still `l.refuse("a $sformat argument its format leaves
over")` in `format.show`: no fixture has one, leave it.

#### A4. E0247 on a UDP delay: one caret on the IEEE 1364 route (1 line)

Fixture: `verilog-ams/digital/scaled_delay_udp_rejected.v` (comp; `#(1, 2u)` at 18:25: old `^`,
new `^^`).

Root cause, VERIFIED with both binaries on the same text under two names: as `x.vams` both print
`^^` (old: `src/elab/walk.zig`, `self.err(tok, .E0247, …)`, a token span); as `x.v` old prints
`^` (`lib/sim/digital/elab_udps.zig`, `r.failWith(.E0247, scaled_tok, …)`, a point) and new
prints `^^`. New has one site for both routes: `src/Sema/walk.zig` (`if (in.flags.scaled) try
s.failRule(.{ .part = .scaled }, .E0247, …)`), resolved by `src/Sema/locate.zig` `part` as a
whole token.

The edit.
- `src/Zcu.zig`: `pub const Part = union(enum) { whole, conn: u32, param: u32, value: u32,
  target, rhs, attr: u32, rule: u32, scaled, scaled_point };` and one clause in its doc comment:
  "`scaled_point`: the same literal's first byte, as the IEEE 1364 route reports it".
- `src/Sema/locate.zig`, `part`'s switch: `.scaled_point => return .{ .token = scaled(tree, vir,
  src) orelse return inst(tree, vir, src), .point = true },`.
- `src/Sema/walk.zig`: `.{ .part = if (s.config.ieee1364) .scaled_point else .scaled }`.

Red first. `src/Sema/test.zig`, beside the test "§2.6.2 a scale factor in a UDP's delay is E0247
…": elaborate its `.ieee1364 = true` source, take the E0247 row of `zcu.failed`, and assert
`locate.part(tree, vir, src, part).?.bytes(tree)` has `start == end` (and `end == start + 2` for
the `.{}` config). Planted fault: drop `.point = true`.

#### DG-A commands

Run each as `tools/build-slot.sh <wt> <step> [args] > log 2>&1; echo $?` and read the log.
1. Edit loop: `check-sema`, `check-std_sim`, `check-vams` (one watch each, AGENTS.md).
2. `test-vams`, `test-std_sim`, `test-sema`, `test-codegen` (A3 touches `digital_next.zig`).
3. `diff-sim` (23 s whole; it has no filter). Expect XPASS for the four A1/A2/A3 sim fixtures:
   delete their `sim.xfail` lines, rerun, exit 0.
4. `diff-comp -Dcomp-filter='dumpports_same_file|attribute_value_is_constant|sformat|scaled_delay_udp'`:
   five XPASS; delete the five `comp.xfail` lines (it is space separated: path, then reason).
5. `diff-digital-exe -Dcomp-filter='dumpports_same_file|attribute_value_is_constant|sformat'`
   and `diff-digital-device -Dcomp-filter='dumpports_same_file|attribute_value_is_constant'`:
   two XPASS each; delete those lines. The two sformat lines of `digital_exe.xfail` stay (B1): if
   the run says their line "names another owner", replace the two lines with the ones
   `-Dcomp-rebaseline` writes to `zig-out/digital_exe.xfail.new`.
6. `diff-astgen`, `diff-elab` (A2 and A4 touch their inputs), then `tools/gate.sh <wt>` once.

Lists expected to change: `comp.xfail` -5, `sim.xfail` -4, `digital_exe.xfail` -2,
`digital_device.xfail` -2. Never accept a `.xfail.new` that adds a path.

Traps for the whole card. `src/Sema/digital.zig` and `lib/std/sim/{State,Program}.zig` are also
edited by plan-vpi's cards (new `Lowered` fields, new `Program` rows): edits here are additive
(one field, one function); rebase, do not reorder. No message text moves except where a card says
so: the comp lists compare stderr byte for byte.

---

### DG-B. The rulings and their two tiebreakers

Lines cleared: comp 7, digital_exe 45 (43 before A3), digital_device 27, sim 7, rtlil 5 = 91.
Size M: about 60 lines of harness, the rest are list lines a script writes. Depends on: A3 for
the two `sformat` lines of B1 (leave them out until A3 has merged). Touches no product code.

Every line below is a decision already taken in this repository, never written into the lists:
`research/dlower.md` §8 Q3 (five "old shape" rulings, each held by the fixture's own `//!
reject`), G9 (`$stop`'s byte), G10 (RTLIL of a rejected design), G11 and `research/vbackends.md`
T7 (the pinless top), G14 (library maps are a `Compilation` input), `research/vbackends.md` §2
Decision B (the `--emit-exe` contract). B1's `run form:` kind is new: Open question Q1.

#### B1. `run form:` rulings for the `.v` executable (35 lines, +2 after A3)

Fixtures: in `digital_exe.xfail`, every path under `verilog/17_system_tasks/` except
`stop_suspends.v`, plus `verilog/18_vcd/dumpvars_later_time_rejected.v`
(`grep -c` gives 37; 35 without `native_sformat_dynamic.v` and
`sformat_excess_argument_warning.v`).

Root cause, VERIFIED from the old side's stored runs and the code. The old native executable
reports a run diagnostic through `lib/sim/rt/diagnostics.zig` `diagnose`: one line, `head ++
message`, e.g.
```
note: verilog/17_system_tasks/readmem_warn_empty.v: 4-state: nothing delays, so the run never leaves time 0
warning[W1150]: memory file data word count does not match load range: found 0, expected 4
```
The new executable's `main` (`lib/std/sim/exe.zig` `go`) renders the run's bundle with
`Diag.render`, the bytes `--run` prints: the code's title, the site and snippet, the notes and
the summary line. The existing `build remark:` ruling strips the `note:` line and then demands
equal stderr, so it cannot hold. For all 35 fixtures old `vera --run` and `vera-next --run` agree
on status, stdout, stderr and files (checked one by one with both binaries; none is in
`comp.xfail`). HYPOTHESIS: the new executable's four results equal `vera-next --run`'s for each
(the file's own claim, "the two print the same bytes by construction"; no build was run here).
Settled by command 2 below: a fixture that does not hold prints why and keeps its xfail line.

The edit, `tests/differential/comp.zig`.
- Beside `build_remark_ruling`:
  ```zig
  /// A digital_exe.rulings clause whose old side differs by the form of its
  /// run diagnostics: the old native runtime prints each as one line
  /// (lib/sim/rt/diagnostics.zig `diagnose`), the new executable prints what
  /// `--run` prints. Held to old `vera --run` (`runFormTiebreak`).
  const run_form_ruling = "run form:";
  ```
- In `compared`, in the `if (s.rulings.get(f.rel)) |clause|` chain, a new arm after the
  `build_remark_ruling` one:
  ```zig
  else if (std.mem.startsWith(u8, clause, run_form_ruling))
      try runFormTiebreak(arena, s, f, new, try std.fmt.allocPrint(arena, "{s}/{d}-r", .{ s.work, k }))
  ```
  (`worker` already deletes the `-r` directory.)
- The function, beside `frontEndTiebreak`, which it mirrors:
  ```zig
  /// `run_form_ruling`'s tiebreaker: old `vera` on the fixture's own `--run`
  /// line and the new executable agree on everything `judge.compare`
  /// compares (status, stderr, stdout, files). Null when it holds, else why not.
  fn runFormTiebreak(arena: Allocator, s: *Shared, f: Fixture, new: judge.Run, work: []const u8) !?[]const u8 {
      if (!comptime std.mem.eql(u8, v_run.flag, "--emit-exe")) return "a `run form:` ruling outside diff-digital-exe";
      const run_args = try fixture.argv(arena, f, repo_env.fixtureRoot());
      if (!std.mem.eql(u8, run_args[0], "--run")) return "the fixture's own line is no --run";
      var ref = try oldRun(arena, s, run_args, work, false);
      const root = try std.fmt.allocPrint(arena, "{s}/", .{repo_env.fixtureRoot()});
      ref.stderr = try std.mem.replaceOwned(u8, arena, ref.stderr, root, "");
      const why = (try judge.compare(arena, ref, new, true)) orelse return null;
      return try std.fmt.allocPrint(arena, "old --run and the new executable differ: {s}", .{why});
  }
  ```
  `new.stderr` already has the fixture root stripped by `compared`. `oldRun` serves the `--run`
  result from the memo diff-comp filled.
- The file's `//!` header and `digital_exe.rulings`' header comment: one sentence each naming the
  second clause kind and its tiebreaker.

The lines, appended to `tests/differential/digital_exe.rulings`, one per fixture:
`<path> run form: lib/sim/rt/diagnostics.zig prints a run diagnostic as one line, with no title, site or summary; the new executable prints what --run prints (lib/std/sim/exe.zig), held to old vera --run byte for byte`
Then delete the same paths from `digital_exe.xfail`.

Red first. (a) Add the function and ONE line (`readmem_warn_empty.v`), run command 2 with
`-Dcomp-filter='17_system_tasks/readmem_warn_empty'`: `RULED`. (b) The plant: give
`verilog/17_system_tasks/stop_suspends.v` a `run form:` line (its `--run` differs: byte 107 and
797); the run must print `the ruling (run form: …) does not hold: old --run and the new executable
differ: stderr: …`. Remove the plant. (c) Before A3, a `run form:` line for
`sformat_excess_argument_warning.v` must fail the same way: that is why the two wait.

#### B2. Rulings held by the fixture's own verdict (47 lines)

No harness change: every clause here falls to the existing tiebreakers (`tiebreak`: a `//!
reject` fixture exits 1 to 125, else the new stdout equals the `.expected.txt` gold;
`deviceTiebreak` for diff-digital-device). A clause must not start with `build remark:`, `run
form:` or `front end:`.

`tests/differential/comp.rulings`, 7 lines (delete the same 7 paths from `comp.xfail`):
```
verilog/03_lexical_conventions/forward_reference_reg_rejected.v IEEE 1364-2005 §4.11: a use before declaration is a compile error, reported under the summary line; the old side binds names while running (lib/sim/digital/name_search.zig) and reports the same E1100 as a run failure with no summary
verilog/10_tasks_functions/recursion_without_end_rejected.v IEEE 1364-2005 §10.4.1: the message names the stack the side reserved; the old side's is a sixteenth of the machine's memory (lib/base/deep_stack.zig, 971 MiB on the gate's host), so its number is the host's; the fixture's //! reject pins the words
verilog/09_behavioral_modeling/forever_without_timing_rejected.v IEEE 1364-2005 §9.6: a budget-exceeded run failure; the old side blames the file's first token (lib/sim/digital/run_until.zig fail(0, …)), which names nothing; the new side blames the looping statement
verilog/09_behavioral_modeling/zero_delay_always_rejected.v IEEE 1364-2005 §9.6: a budget-exceeded run failure; the old side blames the file's first token (lib/sim/digital/run_until.zig fail(0, …)), which names nothing; the new side blames the looping statement
verilog/11_scheduling/zero_delay_loop_rejected.v IEEE 1364-2005 §11.4: a budget-exceeded run failure; the old side blames the file's first token (lib/sim/digital/exec.zig fail(0, …)), which names nothing; the new side blames the looping statement
verilog/17_system_tasks/stop_suspends.v IEEE 1364-2005 §17.4.2 ($stop prints the simulation time and location): the old side's byte 107 lies inside the header comment; $stop is at byte 797 of the file, as the new side prints
verilog/08_udp/definition_inside_module_rejected.v IEEE 1364-2005 §8.1: both sides refuse the definition with the fixture's own E0205 at 13:3; the old parser also reports §6.5.2's E0206 on two port declarations of a tree that did not parse (lib/frontend/parser/net.zig parsePortDecl), and the new side runs AstGen only on a tree that parsed
```
Checked for each: the first six `//! reject` fixtures exit 1 on `vera-next --run`;
`stop_suspends.v` exits 0 and its stdout equals `stop_suspends.expected.txt` (`before\n`).

`tests/differential/digital_exe.rulings`, 8 lines: the seven above with the same clause and why,
and `verilog/19_compiler_directives/macro_text_1800_forms_warn.v` with `comp.rulings`' existing
line for it, copied whole. Delete the 8 paths from `digital_exe.xfail`.

`tests/differential/digital_device.rulings`, 27 lines (delete the 27 paths from
`digital_device.xfail`):
- 25 pinless tops, each with the file's existing clause, copied from any of its 639 lines of
  that kind: `VAMS-2023 §7.8 (a design with no ports is a device of no pins): the old device of a
  pinless top does not compile (lib/sim/rt/device.zig indexes an empty `spec.pins`), an engine bug
  by its own message`. The 25: `verilog/12_hierarchy/{extra_ordered_parameter_value_ignored,
  extra_ordered_value_ignored, port_input_width_extends, port_output_width_truncates}.v`,
  `verilog/13_configuration/{cfg1_default_liblist, cfg2_gate_first, cfg3_cell_use,
  cfg4_instance_liblist, cfg6_hierarchical, command_line_search_order,
  config_overrides_command_line, default_search_order, include_map, parent_library_by_map,
  resolution_order}.v`, `verilog/19_compiler_directives/ams_keywords_instance_names.v`,
  `verilog/28_protected_envelopes/{protected_des_base64, protected_des_uuencode,
  protected_eight_nested_envelopes, protected_md5_digest, protected_session_key_block,
  protected_sha1_digest}.v`, `verilog/A_formal_syntax/{b_A_1_1_incdir, b_A_1_1_library_text}.v`,
  `verilog/B_keywords/b_B_keywords.v`.
  VERIFIED: the old `--check` of each ends in `the generated device does not compile — this is an
  engine bug: …device.zig:403:39: error: indexing into empty slice` (stored runs), and for each
  `vera-next --emit-zig` exits 0, the text holds `num_ports: usize = 0;`, and `vera-next --run`
  exits 0. HYPOTHESIS: the host built over each device commits `--run`'s transcript (the
  tiebreaker's last step needs a build): command 4. A fixture whose tiebreak fails keeps its
  xfail line and is reported with the tiebreaker's reason; do not weaken the tiebreak.
- `verilog/03_lexical_conventions/forward_reference_reg_rejected.v IEEE 1364-2005 §4.11: old --check refuses the design as a device first (E1103, "a name the engine resolves only at run time") and then reports the use before declaration; the new side reports the §4.11 error the fixture's //! reject names`
- `verilog/08_udp/definition_inside_module_rejected.v` with the clause of `comp.rulings` above.

`tests/differential/rtlil.rulings`, 5 lines (delete the 5 paths from `rtlil.xfail`), in the
file's existing wordings:
```
verilog/12_hierarchy/no_top_level_module_rejected.v IEEE 1364-2005 12.1.1: old --emit-rtlil built RTLIL of a design the clause rejects; the new side rejects it
verilog/12_hierarchy/self_instantiation_rejected.v IEEE 1364-2005 12.1: old --emit-rtlil built RTLIL of a design the clause rejects; the new side rejects it
verilog/12_hierarchy/defparam_absolute_out_of_array_element_rejected.v IEEE 1364-2005 12.2.1: old --emit-rtlil refused it for a construct it does not lower, not for the clause; the new side rejects it at elaboration with the error --run gives
verilog/12_hierarchy/defparam_across_generate_instances_rejected.v IEEE 1364-2005 12.2.1: old --emit-rtlil refused it for a construct it does not lower, not for the clause; the new side rejects it at elaboration with the error --run gives
verilog/08_udp/definition_inside_module_rejected.v IEEE 1364-2005 8.1: both sides refuse the definition with the fixture's own E0205; the old parser also reports E0206 on a tree that did not parse
```
VERIFIED with both binaries under `--emit-rtlil`: old writes `autoidx 1` and a module at exit 0
for the first two; old exits 1 with E1251 and E1202 for the two defparam fixtures; the new side
exits 1 on all five with the error `--run` gives.

Optional, same commit as the `comp.rulings` lines (drop it if the lead owns `comp.xfail`):
`tests/differential/comp/judge.zig` `owner` returns `"digital_exe (build remarks)"` for any
fixture whose status, stdout and remark-stripped stderr agree, analog ones too. Make that line
`if (digital and old.status == new.status and …)`, and before the final `return` add
`if (old.status == new.status and std.mem.eql(u8, old.stderr, new.stderr) and std.mem.eql(u8,
old.stdout, new.stdout)) return runOwner(digital);` (only the written files differ: the run's).
The four `.va` lines of `comp.xfail` tagged `digital_exe (build remarks)` become `rw-codegen
(run): the runs wrote 1 and 0 files`: rewrite those four lines by hand. Red first: a `judge.zig`
test with two `Run`s equal but for `files`, expecting `rw-codegen (run)` for `digital = false`
and `digital_exe (build remarks)` for `true` with a remark line added to old's stderr.

#### B3. `driver:` rulings in diff-sim (7 lines)

Fixtures: `verilog/13_configuration/{config_in_map_rejected, library_without_path_rejected,
source_text_in_map_rejected, two_libraries_match_rejected, undeclared_library_rejected}.v`,
`verilog/A_formal_syntax/{b_A_1_1_include_without_path_rejected,
b_A_1_1_include_without_semicolon_rejected}.v`.

Root cause, VERIFIED. Each fixture's verdict is `//! reject E0244` (library map refused). With
the harness's command line both drivers print the same E0244 and exit 1 (run with both binaries;
none is in `comp.xfail`). diff-sim has no driver: `tests/differential/sim.zig` `options` reads
the map with the old reader and returns null for six of them ("a `//@` line the cli refuses"),
and for `undeclared_library_rejected.v` (`//@ liblist nosuch`) it hands `-L nosuch` to both
engines, where old fails with E1100 and new completes. Neither path is what either product does.
`sim.rulings`' existing kind (`rulingHolds`: both sides reject under one code) cannot hold: Sema
never sees the refusal.

The edit, `tests/differential/sim.zig`, in the test's fixture loop, after `try seen.put(ra, rel,
{});` and replacing `const ruling = rulings.get(rel) != null;`:
```zig
const clause = rulings.get(rel);
if (clause) |c| if (std.mem.startsWith(u8, c, driver_ruling)) {
    // Held by the fixture's own verdict: the refusal is the driver's.
    const text = try std.Io.Dir.cwd().readFileAlloc(io, try std.fs.path.join(a, &.{ root, rel }), a, .limited(1 << 22));
    if (negative(text) and std.mem.find(u8, text, "//! reject E0244") != null) {
        ruled += 1;
    } else {
        bad += 1;
        std.debug.print("diff-sim: RULING {s} does not hold: a `driver:` ruling needs the fixture's own `//! reject E0244`\n", .{rel});
    }
    continue;
};
const ruling = clause != null;
```
and at file scope:
```zig
/// A sim.rulings clause for a fixture the driver refuses before Sema and
/// std_sim (E0244: a library map or `-L`): diff-sim has no driver, so it
/// runs neither side; diff-comp holds vera-next to vera on the whole line.
const driver_ruling = "driver:";
```
`sim.rulings` gains 7 lines, `<path> driver: IEEE 1364-2005 §13.2 (a library map and the -L list are inputs of the compilation): the driver refuses them with E0244 (src/next/Compilation/libmap.zig) before Sema and std_sim; diff-comp grades the fixture on its whole command line`,
and its header comment the second kind; `sim.xfail` loses the 7 paths. The file's `//!` header
gets one sentence.

Red first: the plant is a `driver:` line for `verilog/12_hierarchy/no_top_level_module_rejected.v`
(its verdict is E1100): the run prints `RULING … does not hold` and exits 1. Remove it.

#### DG-B commands

1. `tools/build-slot.sh <wt> check` after the two harness edits.
2. `tools/build-slot.sh <wt> diff-digital-exe -Dcomp-filter='17_system_tasks/readmem_|closed_channel_not_written|dist_nonpositive_warning|sformat|stop_suspends|dumpvars_later_time|forward_reference_reg|recursion_without_end|forever_without_timing|zero_delay_|definition_inside_module|macro_text_1800' > log 2>&1; echo $?`
   (each accepted fixture builds an executable: the small lock, several minutes). Expect `RULED`
   for the 43 (45 after A3), the other fixtures the filter matches unchanged, and no `FAIL`.
3. `tools/build-slot.sh <wt> diff-comp -Dcomp-filter='forward_reference_reg|recursion_without_end|forever_without_timing|zero_delay_|stop_suspends|definition_inside_module'`: 7 `RULED`.
4. `tools/build-slot.sh <wt> diff-digital-device -Dcomp-filter='12_hierarchy|13_configuration|ams_keywords_instance|28_protected|b_A_1_1|b_B_keywords|forward_reference_reg|definition_inside_module'`:
   27 `RULED`. Each new tiebreak builds a host (about 10 s each, memoized after).
5. diff-rtlil needs Yosys, which `tools/build-slot.sh` does not provide: `cd <wt> && flock
   $HOME/.cache/vera-heavy.0.lock nix develop .#external -c zig build diff-rtlil -j2
   -Dcomp-filter='no_top_level|self_instantiation|defparam_absolute_out|defparam_across|definition_inside_module' > zig-out/ry.log 2>&1; echo $?`: 5 `RULED`.
6. `tools/build-slot.sh <wt> diff-sim`: `7 ruled` more, `0 failed`.
7. `tools/gate.sh <wt>` once (the gate does not run diff-rtlil: keep command 5's log).

Lists expected after DG-A and DG-B: `digital_exe.xfail` 0, `digital_device.xfail` 0,
`sim.xfail` 0, `rtlil.xfail` 0, `comp.xfail` -12 `.v` lines (the 5 `not built: backend vpi` `.v`
lines remain, plan-vpi's).

Traps. `comp.xfail` and `comp.rulings` are shared with every other category: append and delete
single lines, never regenerate the file. A ruling whose tiebreak stops holding fails the run
(`<list>.rulings` as owner): that is the design, do not turn it into an xfail. diff-digital-exe
also grades list `native` in the same pass: `native.xfail` must stay empty.

---

### L15b: what was found (read before DG-C and DG-D)

The TODO entry says both devices have the same shape. They do not.

- OLD, `lib/sim/rt/device.zig`: `State = struct { bufs: [2][cap]u8, lens, cur, work, inst:
  Instance, say: [4096]u8, say_len }`, `cap = snapshot.bound(spec.design)` = the design's fixed
  part + 4 KiB + 256 bytes per process, driver and net (`lib/sim/rt/snapshot.zig` `bound`). For
  the reproducer (2,000 instances of a module with one `initial` and one `always`) `cap` is about
  2 MB and `State` about 4 MB. `initState` holds `var st: State` and returns it by value.
- Why it overflows, VERIFIED in the pinned Zig (`~/.cache/zig-src-d924f83bf/src/codegen/llvm/
  FuncGen.zig` `airCall`: `.sret => … fg.buildZigAlloca(return_type, .none)`): every call of a
  function that returns an aggregate reserves one more copy of the return type in the CALLER's
  frame. So `initState` costs `2 * @sizeOf(State)` of stack (its local and the caller's
  temporary), about 8 MB, the main thread's limit. Half of that is in the host and no edit inside
  `initState` removes it. A `State` that is returned by value must be small.
- "A plain copyable value" is load-bearing, VERIFIED in ESPice (`ESPice-dev/src/device/batch.zig`):
  `duplicate(…, accepted = true)` does `@memcpy(self.states, template.states)` (the `snapshot`
  hook), `copyState` does `@memcpy(dst.states, src.states)` and `@memcpy(dst.instances,
  src.instances)`, with the comment "Model/Instance are POD, so a byte copy is a deep copy". A
  host owns exactly two per-instance values, `Instance` and `State`; only `State` crosses the
  contract by value (`initState`'s result). `Instance` is made in place (`p.* = .{}`,
  `vtable.zig` `initBlob`) and passed by pointer to every entry point.
- So the design is forced: the boundary bytes stay inline in a host-owned plain value, and that
  value is `Instance`, not `State`. `State` keeps what is small: the working flag, the accepted
  copy of the bridge fields, the step's held transcript.
- NEW, `lib/std/sim/Device.zig`: `State = struct { accepted: ?*Run, work: ?*Run, inst, say:
  []const u8, say_len, runs }` ("Move a `State`, never copy it"). It does not overflow, and it is
  not a plain value: after a host's byte copy two `State`s share `accepted`; the first to commit
  a step frees it (`stateCtl`, `.commit`: `st.accepted.?.free()`), and the other forks freed
  memory on its next `updateState`. No test copies a `State`, so nothing is red. ESPice's
  `snapshot` and `copyState` do exactly this. DG-D.

Rejected alternatives, each for one reason. A heap scratch inside `initState` only: the caller's
temporary remains, so the ceiling moves from 2,000 to about 4,000 processes. Hosts running
`initState` on a big-stack thread: every Zig host must special-case a device type, and the first
one that forgets crashes. Immutable shared boundaries behind a pointer: no host tells the device
when a copy dies (the contract has no teardown), so every accepted boundary would leak. A
`cloneState`/`dropState` hook: changes the contract, which the user ruled out.

### DG-C. L15b, old side: the two boundaries move from `State` to `Instance`

Lines cleared: none (a crash). Size M. Depends on: the DB1 patch, already in this tree, same
file. Also goes to `main` as its own pull request stacked on DB1's (TODO §3.0a "Standalone `main`
PRs still to open"), with a hand-written CHANGELOG line citing its issue: file the issue first.

Root cause: above, VERIFIED by reading; the crash itself is ESPice's report
(`ESPice-dev/dev/digital-bridge/README.md` "V4", `v4_dff_procs.{sp,v}`), not re-run here.

The edit, `lib/sim/rt/device.zig`, inside `pub fn Device`.
- `Instance` gains three fields, after `stopped`:
  ```zig
  /// The engine's two tick boundaries (`snapshot.save`): the accepted
  /// one `bufs[cur]` and, while `State.work` is set, the one this step's
  /// `updateState` made. Here and not in `State`: `initState` returns a
  /// `State` by value, which costs its size in the caller's stack, and a
  /// boundary is 256 bytes per process. Plain bytes: a byte copy of an
  /// `Instance` and its `State` is a deep copy.
  bufs: [2][cap]u8 = undefined,
  lens: [2]u32 = .{ 0, 0 },
  cur: u1 = 0,
  ```
- A new struct beside it, the accepted copy of every other `Instance` field, and its pairing:
  ```zig
  /// What `stateCtl(.commit)` keeps of `Instance` and `.revert` restores:
  /// every field but the boundaries.
  pub const Accepted = struct {
      lvl_from: [n_out]f64 = @splat(0), lvl_to: [n_out]f64 = @splat(0),
      lvl_t0: [n_out]f64 = @splat(0), lvl_t1: [n_out]f64 = @splat(0),
      g_from: [n_out]f64 = @splat(0), g_to: [n_out]f64 = @splat(0),
      g_t0: [n_out]f64 = @splat(0), g_t1: [n_out]f64 = @splat(0),
      dc_lvl: [n_out]f64 = @splat(0), dc_g: [n_out]f64 = @splat(0),
      a2d_v: [n_in]f64 = @splat(nan), a2d_t: f64 = 0,
      wakes: [n_in]u2 = @splat(3),
      next_ev: f64 = inf, land: f64 = inf, seen: u64 = never,
      late_cross: bool = false, stopped: bool = false,
  };
  comptime {
      const acc = @typeInfo(Accepted).@"struct";
      // Pair of `accept`/`restore`: `Instance` is `Accepted` plus `bufs`, `lens`, `cur`.
      assert(@typeInfo(Instance).@"struct".field_names.len == acc.field_names.len + 3);
      for (acc.field_names, acc.field_types) |name, T| assert(@FieldType(Instance, name) == T);
      // `State` is returned by value: its size is stack in every caller.
      assert(@sizeOf(State) <= @sizeOf(Accepted) + say_cap + 64);
  }
  fn accept(st: *State, inst: *const Instance) void {
      inline for (@typeInfo(Accepted).@"struct".field_names) |name| @field(st.acc, name) = @field(inst.*, name);
  }
  fn restore(inst: *Instance, st: *const State) void {
      inline for (@typeInfo(Accepted).@"struct".field_names) |name| @field(inst.*, name) = @field(st.acc, name);
  }
  ```
  (Write `Accepted` one field per line with the doc comments' gist; the list above is `Instance`'s
  18 fields as they stand today, defaults included.)
- `State` becomes
  ```zig
  pub const State = struct {
      work: bool = false,
      acc: Accepted = .{},
      say: [say_cap]u8 = undefined,
      say_len: u32 = 0,
  };
  ```
  with its doc comment saying where the boundaries live. `say` and `say_len` keep their names:
  hosts read them (`tests/host/vdev_host.zig`).
- Every `st.bufs`, `st.lens`, `st.cur` becomes `inst.bufs`, `inst.lens`, `inst.cur` (20 sites in
  `initState`, `birth`, `updateState`, `static`, `transient`, `keep`, `stateCtl`; each of those
  functions already has `inst`). Every `st.inst = inst.*` becomes `accept(st, inst)` (2 sites:
  `initState`, `.commit`); `inst.* = st.inst` in `.revert` becomes `restore(inst, st)` (the two
  lines that save and put back `dc_lvl` and `dc_g` around it stay).
- `initState`: before `birth`, `inst.lens = .{ 0, 0 }; inst.cur = 0;` (the contract calls
  `initState` again at the start of each later analysis, and `birth` asserts a fresh boundary).
- The file's `//!` header: "`State` holds two boundaries" becomes "`Instance` holds".

Nothing else moves: `eval`, `pendingBreakpoint`, `look`, `outputs` and the bridge fields' names
(hosts read `inst.stopped`, `inst.next_ev`).

Old-side oracle: this is the old side; its oracles are `tests/host/vdev_host.zig` (hand-derived
host steps) and diff-digital-device (unchanged: `--check` of a `.v` only builds).

Red first.
- `tests/host/vdev/v_dff_procs.v`: the reproducer, 2,000 instances.
  ```verilog
  `timescale 1ns/1ps
  module v_dff(input clk, input d, output reg q);
    initial q = 1'b0;
    always @(posedge clk) q <= d;
  endmodule
  module v_dff_procs(input clk, input d, output q);
    wire [2000:0] s;
    assign s[0] = d;
    genvar i;
    generate
      for (i = 0; i < 2000; i = i + 1) begin : st
        v_dff f(.clk(clk), .d(s[i]), .q(s[i + 1]));
      end
    endgenerate
    assign q = s[2000];
  endmodule
  ```
  Add `"v_dff_procs"` to both name lists in `build/devices.zig` (the `for ([_][]const u8{ "v_inv",
  …` list and the `own` test on the next line).
- `tests/host/vdev_host.zig`, two tests. The harness type `Circuit(D)` holds `inst` by value, so
  these two drive the device directly, as `tests/host/vdev_run.zig` does:
  ```zig
  test "v_dff_procs: 2,000 processes are born and stepped on a default stack" {
      const D = @import("v_dff_procs");
      comptime std.debug.assert(@sizeOf(D.State) <= 64 << 10);
      const gpa = std.testing.allocator;
      const m: D.Model = .{};
      const inst = try gpa.create(D.Instance);
      defer gpa.destroy(inst);
      inst.* = .{};
      var st = D.initState(&m, inst);
      try expect(!inst.stopped);
      // clk rises through vth between 0 and 1 ns: one engine run over 2,000 woken processes.
      var x: [D.num_ports]f64 = @splat(0);
      _ = D.updateState(void, &m, inst, x, &st, .{ .kind = .tran, .t = 0 });
      _ = D.stateCtl(&m, inst, &st, .commit);
      x[@intFromEnum(D.U.clk)] = 5;
      _ = D.updateState(void, &m, inst, x, &st, .{ .kind = .tran, .t = 1e-9 });
      _ = D.stateCtl(&m, inst, &st, .commit);
      try expect(!inst.stopped); // `poison` sets it: a boundary that did not fit, or a failed run
  }
  ```
  Red today: the test binary dies of a stack overflow in `initState` (HYPOTHESIS for this host:
  ESPice measured it in its own; if the test thread's stack lets it through, assert the comptime
  size alone, which is red today at about 4 MB).
  ```zig
  test "v_count: a byte copy of an Instance and its State is a deep copy" {
      // Metamorphic: copy after one edge; the original's later steps must not reach the copy.
      // A = born, one rising edge. B = byte copy of A (both values). A takes two more edges.
      // Then B takes one edge: B's ramps (`lvl_to`) must equal those of a third device C that
      // took two edges from birth, and A's those of one that took four … (count mod 4).
  }
  ```
  written with the file's existing `Circuit(@import("v_count"))` and its `clockEdges`-style
  stepping; the copy is `var b = a;` of the whole circuit value (it holds `inst` and `st`). Green
  on the old device before and after this card (its `State` is plain today): it is DG-D's red
  test, landed here because the two builds share the file. On the trunk this card and DG-D are
  one branch: the copy test is red under `test-vdev-next` until DG-D's last commit.
- Planted fault after the fix: in `.revert` drop the `restore` call; `v_count`'s existing
  "a rejected edge does not count twice" test goes red. In `accept` skip one field by hand; the
  copy test or the revert test goes red.

Commands. `tools/build-slot.sh <wt> check-sim`, then `test-vdev > log 2>&1; echo $?` (the old
devices), `test-vdev-next` (unchanged by this card except the copy test, see above),
`diff-digital-device -Dcomp-filter='ch07_mixed_signal|v_'`, then the gate. Report the wall time
`v_dff_procs` adds to `test-vdev` (a 4,000-process native device is new to the suite; if it
passes a minute, give it a step of its own that the gate still runs).

Traps. `Instance` is now O(design): a host must make it in place, never as a local. In this
repository `tests/host/vdev_run.zig` (`var inst: device.Instance = .{};`) and `Circuit(D)` hold it
by value: fine for the suite's small designs, and `vdev_run.zig` is fixed in DG-D where it
matters. `contract.validate` accepts the new fields (fixed-size arrays of integers, each with a
default). ESPice's bypass never arms for this device (`batch_bypass.zig` `bypassable` requires
`@sizeOf(D.Instance) <= 4096` and a listed model), so the larger `Instance` is not hashed per
iterate. `src/codegen/digital/device.zig` (the old emitter) is not touched: it passes `Spec`
only. The frozen-oracle memo (`comp.zig` `old_inputs` hashes `lib/sim`) misses once after this
card: the next `diff-*` rebuilds every old-side result, about one full gate's time.

---

### DG-D. L15b, new side: `std_sim.Device`'s `State` becomes plain bytes

Lines cleared: none. Size L. Depends on: DG-C (same shape, same test file). Before the switch
(G0), not before the lists: Open question Q2.

Root cause: `lib/std/sim/Device.zig` keeps each instance's engine as heap `Run`s behind
pointers in `State` (above). VERIFIED by reading `State`, `open`, `drop`, `stateCtl`; the failure
under a byte copy is a use-after-free, not yet observed (no test copies).

Design. The same contract as DG-C: `Instance` holds two serialized tick boundaries, `State` the
working flag, the accepted bridge fields and the held transcript. A `Run` lives only inside one
call: `open` loads it from `inst.bufs[inst.cur]`, `keep` saves it into `inst.bufs[inst.cur ^ 1]`,
and it is freed before the call returns, so nothing on the heap outlives a call except the
`Program`, loaded once per process. What is missing is a byte form of `std_sim.State`.

Six questions for the boundary. In: one `std_sim.State` at a tick boundary (§11.4: nothing
mid-step). Out: the same state in a later call, or in another instance after a host's copy.
Count: 2 per instance, `cap` bytes each; written once per step that runs the engine, read once
per such step (cold beside the run itself). Width: bytes, little-endian, field by field as
`serial.zig` writes a `Program` (no padding, no pointers). Written by `keep` only. Lifetime: the
host's `Instance`.

The edit.
1. `lib/std/sim/snapshot.zig`, new (add it to `lib/std/sim.zig`'s exports as `snapshot`):
   ```zig
   /// `load`'s failures: the bytes end early or hold a count or tag out of range.
   pub const LoadError = Allocator.Error || error{Corrupt};
   /// Every field of `s` that is state, by its type, little-endian. `s` is at a tick boundary.
   pub fn save(s: *const State, w: *std.Io.Writer) std.Io.Writer.Error!void
   /// The state `save` wrote, every slice in `arena`, bound to `p` and `out` again.
   pub fn load(arena: Allocator, p: *const Program, out: *std.Io.Writer, bytes: []const u8) LoadError!State
   /// The most bytes `save` writes for `p`: the time-0 state's bytes exactly (`State.init`,
   /// then `save` into a counting writer), plus 4 KiB and 256 bytes per start, driver and net
   /// for what is pending at a boundary (the old device's allowance, lib/sim/rt/snapshot.zig).
   pub fn bound(gpa: Allocator, p: *const Program) Allocator.Error!usize
   ```
   `save` and `load` walk `State`'s fields with the traversal `Device/Run.zig` `dupe` already
   has (optional, array, slice, struct, tagged union, `ArrayList`, `MultiArrayList`, the queue,
   the hash maps) and `serial.zig`'s `put`/`get` forms for the leaves: make `serial.put` and
   `serial.get` `pub` and add the three container cases there (`ArrayList`: its items; the
   queue: its items and `cap`; a hash map: its count, then each key and value), so there is one
   byte form in the library. Fields that are not state are skipped by TYPE and rebound by
   `load`: `*const Program` (`p`), `Allocator` (`arena`), `*std.Io.Writer` (`out`),
   `std.heap.ArenaAllocator` (`scratch`, a fresh one), `?std.Io` (`io`, left null: the caller
   sets it), `?Native` (`native`, null in a device). Any other pointer that is not a slice is a
   `@compileError` naming the field, as `dupe`'s many-pointer rule: a new field cannot silently
   fall out of the boundary. Three fields are skipped by NAME, each with its reason in a comment:
   `diags`, `diags_dropped`, `failure` (a device reports no run diagnostic; a failed run poisons
   the instance). If `analog` (`analog_link.Link`) or `native_pcs` holds a pointer, skip it by
   name too and assert in `save` that it is in its default state (a device has no analog link).
2. `lib/std/sim/Device/Run.zig`: `pub fn load(p: *const Program, bytes: []const u8) !*Run` beside
   `init` (same body with `snapshot.load` in place of `SimState.init`, same `io`); `fork` stays
   for `look`.
3. `lib/std/sim/Device.zig`:
   - `Spec` gains `/// The most bytes one tick boundary saves (`snapshot.bound`). cap: usize,`.
   - `Instance` gains `bufs: [2][spec.cap]u8 = undefined, lens: [2]u32 = .{ 0, 0 }, cur: u1 = 0`
     (DG-C's doc comment), `Accepted`, `accept`, `restore` and the comptime pairing exactly as
     DG-C, over this file's `Instance` fields (it has one more, `looks`).
   - `State` becomes DG-C's: `work: bool`, `acc: Accepted`, `say: [say_cap]u8 = undefined`,
     `say_len: u32`, with `say_cap = 4096` and the old device's cut marker
     (`"...[device transcript cut at 4096 bytes]\n"`): the twin tests compare the two devices.
   - The program, once per process: a file-scope `var loaded: std.atomic.Value(?*const Program)`
     inside `Device`'s struct; `fn program() !*const Program` loads `spec.program` into a new
     arena, publishes it with `cmpxchgStrong`, and on losing the race frees its own. `initState`
     calls it (and no longer leaks one `Program` per call).
   - `initState`: `inst.lens = .{ 0, 0 }; inst.cur = 0;` then `initProgram`. `birth`: `const r =
     try Run.init(p); defer r.free();` … `try keep(m, inst, st, r); inst.cur ^= 1; st.work =
     false; r.flush();` (time 0 prints directly and uncut, as today).
   - `open(inst)` returns `try Run.load(try program(), inst.bufs[inst.cur][0..inst.lens[inst.cur]])`;
     `static` and `transient` `defer r.free()` it. `drop`, `held`, `State.runs` go.
   - `keep(m, inst, st, r)`: the transcript into `st.say` (the old `keep`'s copy with the cut),
     then, unless stopped, `var w: std.Io.Writer = .fixed(&inst.bufs[inst.cur ^ 1]); try
     snapshot.save(&r.s, &w); inst.lens[inst.cur ^ 1] = @intCast(w.end); st.work = true;`, then
     `look` as today. A boundary past `cap` fails the write: `updateState` already turns any
     error into `poison(inst)`.
   - `stateCtl`: `.commit` prints `st.say[0..st.say_len]` to stderr, `if (st.work) inst.cur ^= 1;
     st.work = false; inst.late_cross = false; accept(st, inst);`; `.revert` as DG-C.
4. `src/codegen/digital_next.zig` `writeDevice`: `const cap = try std_sim.snapshot.bound(arena,
   program);` and `.cap = {d}` in the `std_sim.Device(.{ … })` literal.
5. `tests/host/vdev_run.zig`: `inst` on the heap (`std.heap.page_allocator.create`, `inst.* =
   .{}`): the tiebreaker runs any pinless fixture, however large.

Old-side oracle: `lib/sim/rt/device.zig` after DG-C (`keep`, `open`, `stateCtl`) and
`lib/sim/rt/snapshot.zig` (`save`, `bound`); the twin tests of `tests/host/vdev_host.zig`.

Red first.
- `test-vdev-next` with DG-C's copy test: red before this card (a crash or wrong ramps), green
  after. `v_dff_procs` under `test-vdev-next`: green before and after (HYPOTHESIS before: the new
  `State` is 40 bytes of pointers today).
- `lib/std/sim/test.zig`, a round trip that is its own oracle: for a design with a clock, a
  nonblocking assignment, a suspended `@(posedge)` process, a `$monitor` and a queue (`$q_add`),
  run to a boundary, `save`, `load`, run both on to the end: equal transcripts and equal final
  `save` bytes; and `save(load(save(s)))` equals `save(s)` byte for byte.
- `bound`: for every design of that test and at every boundary it stops at, `save`'s length is
  at most `bound(p)`. Planted fault: drop one field from `save` (the round trip's transcript
  differs); return the time-0 length from `bound` with no allowance (the length assert fails on
  the suspended design).

Commands. `check-std_sim`, `check-codegen`; `test-std_sim`, `test-codegen`, `test-vdev-next`,
`test-vdev`; `diff-digital-device > log 2>&1; echo $?` whole (every ruled fixture's tiebreak runs
the new device: 664 rulings, 691 after DG-B; the device memo misses once because `lib/std` is its
input); `tools/gate.sh <wt>`.

Traps. `lib/std/sim/State.zig` and `Program.zig` are edited by DG-A (A3) and by plan-vpi: this
card adds no field to either. One ruled fixture prints more than 4096 bytes
(`verilog/17_system_tasks/field_width_past_4096.v`, 23 KB gold): it prints at time 0, which
`birth` flushes uncut; if its tiebreak fails after this card, the cut is reaching a time-0
transcript and that is the bug. `look` forks the live run and frees it before returning: keep it
on the heap, never in `Instance`. No speed claim is made: report `test-vdev-next`'s and
diff-digital-device's wall time before and after; the device has no bench row (DB1's was planned
in TODO §3.5 and is not in `lib/std/sim/bench`).

---

### Correction to DG-A (A1): the same call lowered twice is one call

Found after the card was written. `src/Sema/digital/sub.zig` inlines a task that can suspend at
every enable (`compileBodies`: "a task that can is inlined where it is enabled"; the inline is
`stmt.body(l, …Function….body, depth + 1)` under `l.frame = st.frame`). So one `$dumpports(u,
"f.evcd")` inside a timed task enabled from two places reaches `vcd.ports` twice, and A1 as
written rejects a legal design at the second visit. The old side compiles a task body once per
instance scope (`lib/sim/digital/evcd.zig` `check` runs once) and fails only when the second
call runs. Key the table on the call, not on the name alone:

```zig
// src/Sema/digital.zig, in `Lower` (replaces A1's `dumpports_files` field)
/// §18.3.1 the literal file names `$dumpports` calls gave so far, each with
/// the call that gave it: the `Program.scopes` row it runs in and its Vir
/// instruction. ponytail: a linear scan, a design holds a handful of calls.
dumpports_files: std.ArrayList(DumpportsFile) = .empty,
// and with `Lower`'s other declarations, after its last field (beside `Implicit`):
pub const DumpportsFile = struct { name: []const u8, scope: u32, call: Inst.Index };
```
```zig
// src/Sema/digital/vcd.zig `ports`, replacing A1's `for … return l.rejectArg` and `append`
const sc = l.frames.items[l.frame].scope;
const again = for (l.dumpports_files.items) |seen| {
    if (!std.mem.eql(u8, seen.name, name)) continue;
    // The same call lowered again (a task that can suspend is inlined at
    // each enable, sub.zig): one call; the run refuses a second execution.
    if (seen.scope == sc and seen.call == i) break true;
    return l.rejectArg(l.frame, i, k, "§18.3.1: the same file_pathname shall not be given to two $dumpports calls");
} else false;
if (!again) try l.dumpports_files.append(l.a, .{ .name = name, .scope = sc, .call = i });
```
The scope is the frame's `Program.scopes` row: two iterations of a generate loop have two rows
(two calls, as the old side's two instance scopes), every inline of one task has the task's row.
One more test in `src/Sema/digital_test.zig`, red on A1 as first written: `lowerSource1364`
accepts
```verilog
module dev(a, y); input a; output y; assign y = ~a; endmodule
module top;
  reg a; wire y;
  dev u(a, y);
  task dump; begin #1 $dumpports(u, "t.evcd"); end endtask
  initial begin a = 0; if (a) dump; else dump; end
endmodule
```

### Addendum to DG-C: the copy test, written out

The sketch in DG-C ("v_count: a byte copy …") is replaced by this, in
`tests/host/vdev_host.zig`, over the file's own `Circuit`, `clockEdges` and `count` (`v_edge` is
the 2-bit counter on `pulse`, whose rising crossings are at 5.5, 15.5 and 25.5 ns):

```zig
test "v_edge: a byte copy of the circuit is a deep copy of the device" {
    // Metamorphic: a copy taken after the first edge and stepped alone sees the
    // second edge exactly as the original did, and neither moves the other.
    const C = Circuit(@import("v_edge"));
    var a: C = .{};
    const r = try clockEdges(C, &a); // to 13 ns: one rising edge
    try expectEqual(@as(u2, 1), r.q[2]);
    var b = a; // the host's byte copy: `Instance` and `State` together
    while (a.t < 18e-9) try a.step(1e-9, 5e-14); // the original takes the edge at 15.5 ns
    try expectEqual(@as(u2, 2), count(a.inst));
    try expectEqual(@as(u2, 1), count(b.inst)); // the copy has not moved
    while (b.t < 18e-9) try b.step(1e-9, 5e-14); // the copy takes it from its own boundary
    try expectEqual(@as(u2, 2), count(b.inst)); // 3 if it started from the original's
    while (a.t < 28e-9) try a.step(1e-9, 5e-14);
    try expectEqual(@as(u2, 3), count(a.inst)); // the original did not see the copy's step
}
```
Under `test-vdev` (old device) it is green before and after DG-C. Under `test-vdev-next` it is
red before DG-D: the copy's `st.accepted` is the run the original freed at its next commit
(`stateCtl`, `.commit`), so the copy forks freed memory (a crash, or the original's later state).
`working(st)` in that file already accepts a `bool` `work`, which both devices have after DG-D.

### Addendum to DG-D: the boundary, deepened

Read with the card; where the two differ, this wins (the lead was told). Three things were
settled after the card: the byte form, the bound, and a compile break that plan-vpi's V3 causes.

**1. The byte form is `Device/Run.zig`'s `dupe` cut in two, not `serial.zig`'s.** A boundary never
leaves the process, so it needs no portable form, and `serial.get` validates every `bool` and
enum tag (`error.Corrupt`), which a state field left `undefined` fails in a Debug build
(`Row.handle`, `ZfSlot.f`, `ZfSlot.back` are `undefined` by declaration; `dupe` copies them
untouched, and so must the boundary). So `serial.zig` is NOT edited. `lib/std/sim/snapshot.zig`:

```zig
pub const LoadError = Allocator.Error || error{Corrupt}; // the bytes end early
pub const pending_base: usize = 4096;   // the old device's allowance, lib/sim/rt/snapshot.zig `bound`
pub const pending_each: usize = 256;    // per start, driver and net
pub const io_extra: usize = 64 << 10;   // a design that runs a file or dump task (`!quiet`)
pub fn save(s: *const State, w: *std.Io.Writer) std.Io.Writer.Error!void
pub fn load(arena: Allocator, p: *const Program, out: *std.Io.Writer, bytes: []const u8) LoadError!State
pub fn bound(gpa: Allocator, p: *const Program) Allocator.Error!usize
pub fn quiet(p: *const Program) bool    // moved from `Device.zig` (its private `quiet`), body unchanged
```

`std_sim.State` has 75 fields. They fall in three classes, decided by one comptime list:

| Class | Fields | `save` | `load` |
|---|---|---|---|
| not state | `p`, `arena`, `out`, `scratch`, `io`, `native`, `native_pcs`, `analog`, `failure`, `diags`, `diags_dropped` (11) | skipped; asserts `native == null`, `failure == null`, `analog.watch.len == 0`, `analog.sites.items.len == 0`, `analog.probe == null` | `p`, `arena`, `out` from the arguments; `scratch = .init(arena)`; the rest their declared defaults |
| its own form | `scheduler` | `s.scheduler.save(w)` (exists, tested in `scheduler.zig`: every slot, so a `Handle` names the same event after) | `scheduler = .empty; try scheduler.restore(arena, &r)` |
| generic | the other 63 | `put` | `get` |

`const not_state = [_][]const u8{ … }` is the only name list; a field not in it and with no
byte form is a compile error naming it, so a new `State` field is either saved or refused, never
dropped. `diags` is left out on purpose (a device reports no run diagnostic; today each fork
copies them all, up to 65,536): say so in its comment.

`put(w, v)` / `get(T, arena, r)`, by the type, in this order (each case mirrors a case of `dupe`;
move `isList` and `isHashMap` from `Device/Run.zig` to `snapshot.zig` as `pub` and import them
back):
1. `plain(T)`: the value's raw bytes (`std.mem.asBytes`). `plain` is true for int, float, bool,
   enum, void, `std.Io.File` (an OS handle: valid for the process, which is a boundary's
   lifetime), and an array, optional, struct or union of plain types. A pointer of any kind is
   not plain.
2. a slice: `u64` length, then the elements (one `writeAll` of `std.mem.sliceAsBytes` when the
   child is plain); `get` allocates in `arena`. `u8` slices that are views of constants
   (`Dump.name`, `TimeFormat.suffix`) are copied like any other.
3. `isList(T)` (`std.ArrayList`): its `items` as a slice; `get` returns a list of exactly that
   length and capacity.
4. `isHashMap(T)`: `u32` count, then each key (keys are plain: `u32`, `i64`, `struct { join,
   ctx }`) and value in iteration order; `get` does `ensureTotalCapacity(arena, n)` then
   `putAssumeCapacityNoClobber`. No engine code iterates a map (checked: the only `iterator()`
   under `lib/std/sim` is `dupe`'s own), so the insertion order cannot change a run.
5. an optional, array, struct or tagged union that is not plain: a presence byte / each element
   / each field / the tag's raw bytes then the active payload, recursing.
6. anything else (a single pointer, a many-pointer, a function): `@compileError("snapshot: no
   byte form for " ++ @typeName(T))`.

Checked against the nested types today: `Row` (`Pending` and `Handle` are plain, `buf` a slice),
`Susp`, `Term`, `Act` (`storage` a slice), `Hold`, `Monitor` (`values: [][]u64`), `PathEdge`,
`resolve.Inertial` (`target` a slice), `net.Signal`/`Delay`/`TranState`/`Strength`, `tchk.Run`,
`holds.Layers` (`parts` a list), `queues.Queue` (`jobs` a list), `vcd.Dump` (two maps, `codes` a
list of `{ v, last: []u64, fired }`, `file: ?std.Io.File`), `evcd.File` (`last: [][]u8`,
`file`), `kernels.file_table.ZfTable` (`slots` a list of `ZfSlot` holding a `std.Io.File`;
`retired`, `written` lists), `Program.Path`, `fmt.TimeFormat`. None needs a special case beyond
the six above. No `MultiArrayList` or priority queue sits outside `scheduler`.

**2. The bound, and what happens past it.** No static bound exists (queued events, `$q_add`
jobs, parked activations are the run's), which is why the old device has an allowance and fails
the save. Same here, with the one term the new device's wider domain needs:
```zig
pub fn bound(gpa: Allocator, p: *const Program) Allocator.Error!usize {
    // The time-0 state's bytes exactly: every per-slot, per-driver and per-net table at its length.
    var arena: std.heap.ArenaAllocator = .init(gpa);
    defer arena.deinit();
    var none: std.Io.Writer.Discarding = .init(&.{});
    var count: std.Io.Writer.Discarding = .init(&.{});
    const s = State.init(arena.allocator(), p, &none.writer) catch |e| switch (e) {
        error.OutOfMemory => return error.OutOfMemory,
        error.SimFailed, error.WriteFailed => unreachable, // `init` lays out tables
    };
    save(&s, &count.writer) catch unreachable; // a discarding writer takes every byte
    const pending = pending_base + pending_each * (p.starts.len + p.drivers.len + p.nets.len);
    return @as(usize, @intCast(count.fullCount())) + pending + if (quiet(p)) 0 else io_extra;
}
```
`io_extra` exists because the new device, unlike the old, runs designs with §17.2 file tasks and
§18 dumps (the 664 ruled pinless fixtures of `digital_device.rulings`, 691 after DG-B): the
descriptor table is 30 rows from the first `$fopen` (about 1.7 KB), a dump one code per dumped
variable. Only a design that holds such a task pays it (`quiet(p)` is false: the device's slow
path already, `inst.looks = false`); a pinned control-logic device pays the old allowance and
nothing more. A boundary past the bound fails `keep`'s fixed writer; `keep` then prints one line
and returns the error, which `updateState` turns into `poison(inst)` as today:
`std.debug.print("error: a .v contract device's tick boundary passed its {d}-byte bound (std_sim.snapshot.bound); the device stops here\n", .{spec.cap});`
Without the line a pinless design just ends early with a short transcript. The oracle for the
allowance is command "`diff-digital-device` whole" of the card: every ruled fixture's tiebreak
runs the device to its end and compares the transcript with `--run`'s, so one boundary past the
bound is a named failure there. Fix a failure by raising `io_extra`, never `pending_base` (every
instance of every device pays that one twice).

**3. Details the card left open.**
- `updateState` begins `st.work = false; st.say_len = 0;` (today's `drop`: a second
  `updateState` with no revert between starts from the accepted boundary, not the stale one).
- The program: `var program_ptr: std.atomic.Value(?*const Program)` at the device struct's
  scope. `initState` loads `spec.program` once and publishes it; `initProgram(m, inst, p)` (the
  test seam, kept) publishes `p` and asserts no other was published. `open` reads it. Two tests
  in `Device.zig` build `Device(.{ … })` by hand: give them `.cap = 1 << 16` and drop their
  `st.accepted.?.free()` lines; the first test's name loses "its next step forks".
- `Run.load(p, bytes)` sets `r.s.io` as `Run.init` does. `look` is unchanged: it forks the
  loaded run on the heap and frees the fork.
- `say_cap = 4096` with the old cut marker is safe for every ruled fixture: of the 681 ruled
  today only `verilog/17_system_tasks/field_width_past_4096.v` prints more than 4096 bytes
  (23 KB), all of it at time 0, which `birth` flushes whole; the 13 with no gold print nothing
  (each run with `vera-next --run`).
- The reference-implementation test goes in `src/Sema/digital_test.zig` (`test-sema`), where
  `lowerSource1364` makes real programs; `lib/std/sim` has only `Builder`. Oracle: the same
  program run straight through, never saved. For each source below: run A with `Interp.run`;
  run B one event tick at a time (`const k = s.scheduler.peekTime() orelse break; _ = try
  Interp.runUntil(&s, k);`), and after every tick `save` into a list, assert its length is at
  most `try snapshot.bound(gpa, &program)`, `load` it into a fresh arena with the same `out`
  writer, and go on from the loaded state. A's and B's transcripts must be equal. Sources, one
  per state family: a clock with a nonblocking assignment and an `@(posedge)` process
  (`scheduler`, `susps`, `terms`, `rows`); `$monitor` with `$timeformat` and `%t`; `$random`
  twice across a `#1` (`random_seed`); `repeat (3) @(posedge clk)` (`counters`); `q <= #2 d` and
  `a = #1 b` (`holds`); `fork … join` with delays (`joins`); an automatic task with a `#1` that
  enables itself (`acts`, `resident`); `force`/`release` across a tick (`holds_by_slot`);
  `$q_initialize`/`$q_add` then `$q_remove` a tick later (`queues`); a trireg that decays
  (`capacitive`, `decay_event`); a net with a `#(2,3)` continuous assignment (`drv_trans`).
  Planted fault: add `"counters"` to `not_state`; the `repeat` source goes red.
- Commits, each green: (1) `snapshot.zig`, `Run.load`, the test above, `quiet` moved; (2)
  `Device.zig`, `digital_next.zig`'s `cap`, `vdev_run.zig`, the two `Device.zig` tests: DG-C's
  copy test turns green here.

**4. plan-vpi's V3 breaks `Device` at compile time as carded** (research/plan/vpi.md C6). V3
adds `vpi_slots` and `vpi_pcs` to `std_sim.State` as `std.DynamicBitSetUnmanaged`, whose
`masks` is a `[*]MaskInt`. `Device/Run.zig` `dupe` reaches it through `hasSlice`, whose `.many`
arm is `@compileError("Device.dupe: a many-pointer in …")`: every instantiation of `Device`
stops compiling (`test-std_sim`'s device test, `test-vdev-next`, every `.v --check`). Declare
both as `[]u64 = &.{}` words, the form `native_pcs` has in the same struct; `dupe` then copies
them as slices. For this card: `vpi`, `vpi_slots` and `vpi_pcs` join `not_state` (a device has
no VPI application; `save` asserts `s.vpi == null`), added by whichever of V3 and DG-D lands
second; the `@compileError` of case 6 names `vpi` if it is forgotten.

## 3. File-conflict order

Within this plan:

| Cards | Shared | Rule |
|---|---|---|
| DG-A, DG-B | `tests/differential/{digital_exe,digital_device,sim}.xfail`, `comp.xfail` (different lines) | parallel; B1's two `sformat` lines wait for A3 |
| DG-C, DG-D | `tests/host/vdev_host.zig`, `build/devices.zig`, the copy test | serial, C then D, one branch |
| DG-A (A3), DG-D | `lib/std/sim.zig` (exports), `src/codegen/digital_next.zig` (A3: one assert in `writeExe`; D: `cap` in `writeDevice`) | either order |
| {DG-A or DG-B} with DG-C | nothing | parallel: C builds `test-vdev` only, A and B filtered diffs (two corpus steps is the machine's ceiling) |

Against the other plans (the function each side edits, so a rebase is mechanical):

| File | This plan | Other plan | Order and what must hold |
|---|---|---|---|
| `lib/std/sim/State.zig` | A3: `warnAt` after `warn`; D: reads every field's type | vpi V3: three fields, `Vpi`, `watchInit`, a guard in `store` | either order; V3's two bit sets must be `[]u64` (Addendum 4); the second of V3 and DG-D adds three names to `not_state` |
| `lib/std/sim/Program.zig` | A3: `Dynamic.sites` | vpi V4: `Systf`, `Task.Kind.user`, `Expr.Tag.systf` | either; different declarations |
| `lib/std/sim/Device.zig`, `Device/Run.zig` | D rewrites `State`, `open`, `keep`, `stateCtl`; moves `quiet` out | vpi V4 says it needs no line there (its `.systf` falls in `quiet`'s `else`) | D alone |
| `lib/std/sim/{Interp,holds,tchk,readmem,resolve,eval}.zig` | none | vpi V3, V4, V7 | no conflict |
| `src/Sema/digital.zig` | A1: one `Lower` field and one type after `dumps`; A3: `lower`'s `pc_sites` | vpi V1 (`Options.vpi`, `Lowered.vpi`), V4; diag-gaps row b gives `Lower.reject`/`rejectArg` a code parameter (after the switch) | A first; diag-gaps then converts A1's and A2's two new calls with the other 130 |
| `src/Sema/digital/decl.zig` | A2: one loop in `items` before the process loop, `attrValues` | vpi V1 (site lines), V7 (`vpi.attrs` calls for the same `attrs` lists) | A2 first: V7's root cause line "the digital lowering never reads a Vir `attrs` list" is then stale, and V7 calls `vpi.attrs` inside A2's loop, with `Process.attrs` added to its list of payloads |
| `src/Sema/digital/task.zig` | A3: a comment in the `.swrite, .sformat` arm | vpi V4 (`user_systfs` lookup first) | either |
| `lib/std/vams/Vir/Inst.zig`, `AstGen/stmt.zig` | A2: `Process.attrs`; `stmt.process` | lower-codes C3 (a statement's attribute instances: `stmt.lower`), lower-numbers LN6 (`Net.flags`) | any order; all three change Vir, so each reruns `diff-astgen` |
| `src/Zcu.zig`, `src/Sema/walk.zig` | A4: `Part.scaled_point`; one expression at the E0247 `failRule` | diag-gaps (`Rule.code` exhaustive), lower-codes, lower-numbers, vpi V8 | additive on both sides |
| `tests/differential/comp.zig` | B1: a constant, one arm in `compared`, `runFormTiebreak` | vpi V0b (the `.vpi` prong of `one`), switch P5a (`vera_build`) | either; different functions |
| `tests/differential/comp/judge.zig` | B2 optional: `owner`'s remark fallback | switch C1 (`stages.zig`) | B2 first or drop the optional edit |
| `comp.xfail`, `comp.rulings` | A: -5 lines; B2: -7 lines, +7 rulings | every plan | the lead's files: single-line edits only, never a regenerated file |
| `build/devices.zig` | C: one name in the vdev list | drivers D2, D3, O1, B1; switch (`add(g, va_gen, next, flip)`) | additive; C first is simplest |
| `lib/sim/rt/device.zig` | C | drivers' DB1 row is the `main` PR of the patch this tree already has | C's `main` PR stacks on DB1's |
| `src/next/Compilation/backend.zig` | none | drivers O1 (`.v --emit-osdi` in `digitalDevice`), the 2^64-tick refusal in `testbench` | drivers' O1 `.v` half after DG-D (the device's `Instance`, `State`, `Spec` change) |

## 4. Open questions, each with the decision recommended

1. **`run form:` rulings (B1) are a new ruling kind.** 35 fixtures (37 after A3) differ only in
   how the old native runtime prints a run diagnostic (one line; no title, site or summary).
   The other ways to clear them are to port that one-line form into the new executable (the old
   shape, and worse diagnostics) or to leave 37 lines forever. Recommended: accept; the
   tiebreak (old `vera --run` equals the new executable on status, stdout, stderr and files) is
   stricter than `build remark:`'s, which the user already accepted (vbackends.md Q1).
2. **When DG-D lands.** It clears no list line, and it is the larger half of L15b: on the new
   side `State` is not a plain value today (a host's byte copy shares heap runs; the first
   commit frees them under the copy). ESPice makes exactly those copies (`batch.zig`
   `duplicate`, `copyState`). Recommended: after DG-A, DG-B and DG-C, before G0 and F13 (the
   ESPice port is the first host that copies a new-side `State`); not on the lists' path.
3. **DG-C changes the frozen old side, and goes to `main`.** The crash is the old device's
   (ESPice pins it), so the fix is the old side's too; the twin tests keep one shape on both
   devices. It costs one cold run of the old-side memo (`lib/sim` is one of its inputs).
   Recommended: land it on the trunk with its tests and open the `main` pull request stacked on
   DB1's; the user files the issue its CHANGELOG line cites.
4. **The new device's bound** (Addendum to DG-D, 2). Recommended: the old allowance plus 64 KiB
   only for a design with a file or dump task; past the bound the device prints one line and
   stops. The alternative, a flat larger allowance, is paid twice by every instance of every
   device (a host with 10,000 small `.v` cells would hold 1.3 GB at 64 KiB).
5. **`Instance` is O(design) after DG-C and DG-D** (megabytes at thousands of processes).
   Checked in ESPice-dev: it makes `Instance` in place, passes pointers, copies with `@memcpy`,
   and its bypass never arms for the device (`@sizeOf(D.Instance) <= 4096` fails). Not checked:
   what `batch_params.zig` `appendParams` lists for the three new fields (`cur` is a scalar, as
   `stopped` is). Recommended: accept; the F13 port checks the parameter listing of a `.v` device
   is unchanged, and hides the three names if it is not.
6. **§3.8 beyond module items (A2).** The old side judges every attr_spec of a module; A2
   judges those on `initial`, `always`, ports, nets, variables, parameters and instances. Left
   out: a statement's (`Inst.Block.attrs`), a call's (`Vir.callAttrs`), a continuous
   assignment's (Vir keeps none). No fixture has one. Recommended: leave them; vpi V7 visits
   `Block` and call attributes for vpiAttribute, and adds the §3.8 call there in one line each.
7. **`--negative-timing`** (found by plan-drivers; no list line shows it). The new side parses
   the flag and never reads it: `src/Sema/digital/tchk.zig` clamps a negative
   `$setuphold`/`$recrem` limit to 0 and makes delayed signals zero-delay copies; the old side
   solves the delays (`lib/sim/digital/tchk_build.zig` `solveNegative`, W1162). Its fixture is
   `verilog/15_timing_checks/negative_timing_enabled.v.in`, which no diff step runs.
   plan-drivers has since carded the whole port as its N1 (research/plan/drivers.md), so this
   plan has no card for it. Recommended: N1 as carded; if it is put off past the switch, the
   flag exits 2 as `--state=2` does (a silent clamp is a wrong answer with no crash). N1 edits
   `src/Sema/digital.zig` `Options` and `src/Sema/digital/tchk.zig`: no card here touches
   `tchk.zig`, and its `Options` field is additive beside A1's `Lower` field.
8. **The four `.va` lines tagged `digital_exe (build remarks)` in `comp.xfail`** (`fdebug`,
   `fmonitor`, `fstrobe`, `fwrite`: the old run writes a file, the new none) are L16/TD1's, not
   a `.v` backend's. Recommended: take B2's optional `judge.owner` edit so the tag says
   `rw-codegen (run)`; plan-drivers' display cards clear them.
9. **Old E0206 on a tree that did not parse** (`definition_inside_module_rejected.v`, ruled in
   B2; `keyword_function_name_rejected.va` and `reject_4_7_2_1_analog_function_with_range.va`
   are plan-diag-text's, which did not answer). Recommended: rule all three; running AstGen on a
   failed parse to reproduce a cascade is the old shape.
10. **Explicit D2A terms have no runner half** (found answering plan-drivers' question 6).
    `lib/std/sim/bench/mixed.zig` installs only `watchAnalog`; its `snapshot` and `latch` are
    empty ("no §8.5.3.6 explicit D2A terms yet") and nothing calls `analog.watchEvent`.
    lower-codes C11 owns the Sema rows (`__d2a<k>`) and does not name the runner. Recommended:
    C11 takes the runner half too, and with it the old E0437 refusal of a 65th term
    (`watchEvent`'s `site` is a `u6`, `Link.fired` a `u64`), before its `@intCast`. The other
    half of that question, the 2^64-tick refusal, is kept by the new engine but late
    (`mixed.zig` `checkTimeline`, `BadTimeline`, exit 1 after the build): plan-drivers ports the
    driver's exit-2 check.
