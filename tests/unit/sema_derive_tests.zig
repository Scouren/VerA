//! `derive.zig`'s public API through the whole pipeline (`Ast.parse`,
//! `AstGen.generate`, `Zcu.elaborate`, `Sema.analyze`): a design's text in,
//! a named card row's `derive` Air ref out — `.none` for a row that keeps
//! its plain folded value, set once `expression`/`array` could render it
//! (W11/W12/T38). The oracle over the corpus is
//! `tests/devices.zig`; `research/codegen.md`'s T5-W12 and
//! T38 name these two planted faults. The third test is the old differential gate's own
//! find, past T38's narrow oracle: a §3.6.3.2 hole (E0894 for a parameter,
//! annex_a_syntax/pattern_empty_element_rejected.va) panicked `array`'s
//! `elementBody`, which assumed every pattern element is a real instruction.
//!
//! Contents: tests only.

const std = @import("std");
const vams = @import("vams");
const Zcu = @import("sema").Zcu;
const Sema = @import("sema").Sema;
const Diag = vams.Diag;

/// The natures and discipline every example declares (annex D's electrical).
const prelude =
    \\nature Voltage; access = V; units = "V"; abstol = 1e-6; endnature
    \\nature Current; access = I; units = "A"; abstol = 1e-12; endnature
    \\discipline electrical; potential Voltage; flow Current; enddiscipline
    \\
;

// ---- private ----

/// Whether card row `name` of the elaborated+lowered `body` holds a
/// `derive` expression. Fails the test if `body` raises a code or declares
/// no row of that name.
fn hasDerive(comptime body: []const u8, name: []const u8) !bool {
    const gpa = std.testing.allocator;
    const src: [:0]const u8 = prelude ++ body;
    var ast = try vams.Ast.parse(gpa, src, .{});
    defer ast.deinit(gpa);
    try std.testing.expectEqual(@as(usize, 0), ast.errors.len);
    var vir = try vams.AstGen.generate(gpa, &ast, .{});
    defer vir.deinit(gpa);
    var zcu: Zcu = try .init(gpa);
    defer zcu.deinit();
    _ = try zcu.addFile("test.va", vir, 0);
    try Sema.elaborate(&zcu, .{ .roots = .first });
    var analysis = try Sema.analyze(&zcu);
    defer if (analysis) |*a| a.deinit(gpa);
    try std.testing.expectEqualSlices(Diag.Code, &.{}, zcu.failed.items(.code));
    const a = &(analysis orelse return error.TestUnexpectedResult);
    const ip = &zcu.intern_pool;
    const d = &a.device;
    for (d.params.items(.name), d.params.items(.derive)) |n, der| {
        if (!std.mem.eql(u8, ip.stringToSlice(n), name)) continue;
        return der != .none;
    }
    return error.TestUnexpectedResult; // else: no card row of that name
}

test "T5-W12: a defparam's target re-derives through the writer's own scope" {
    // §6.3.1/§6.3: the instance overrides u's gain to 2.0 inline, but the
    // defparam from the parent (which also declares `scale`) overrides it
    // to scale*2.0, which takes precedence; `defparam_unsupported.va`'s own
    // shape. `Zcu.defparams` eagerly folds the defparam's value, so before
    // W12 the row keeps no `derive` and a later host override of `scale`
    // could never reach `gain` again.
    try std.testing.expect(try hasDerive(
        \\module p;
        \\  electrical a, b;
        \\  parameter real scale = 2.5;
        \\  c #(.gain(2.0)) u(a, b);
        \\  defparam u.gain = scale * 2.0;
        \\endmodule
        \\module c(a, b);
        \\  inout a, b; electrical a, b;
        \\  parameter real gain = 1.0;
        \\  analog I(a, b) <+ gain * V(a, b);
        \\endmodule
    , "u.gain"));
}

test "T38: an array parameter's dependent element re-derives, same as a scalar's" {
    // §3.4.4/§6.3.4: `values[1]` (the element written first, msb) reads
    // `both`; `values[0]` (a literal) does not and stays folded.
    // `dependent_control_host.va`'s own shape: before T38 `declareArray`
    // never registers either element for `derive` at all.
    try std.testing.expect(try hasDerive(
        \\module m(p);
        \\  inout p; electrical p;
        \\  parameter integer both = 0;
        \\  parameter integer values[1:0] = '{both ? 29 : 31, 0};
        \\  analog I(p) <+ values[1] * V(p);
        \\endmodule
    , "values[1]"));
    try std.testing.expect(!try hasDerive(
        \\module m(p);
        \\  inout p; electrical p;
        \\  parameter integer both = 0;
        \\  parameter integer values[1:0] = '{both ? 29 : 31, 0};
        \\  analog I(p) <+ values[1] * V(p);
        \\endmodule
    , "values[0]"));
}

test "T38 regression: a §3.6.3.2 pattern hole in a parameter array does not crash array()" {
    // `pattern_empty_element_rejected.va`'s own shape: a hole has no value
    // for a parameter (A.8.1 derives none; only a bus nodeset reads one).
    // The old `old-final:src/analog` pipeline's shape.zig raises E0894 for this, and
    // since C16 so does Sema (param.zig `declareArray`); what this guards
    // stays: AstGen lowers the hole `.none`, and the analysis reports the
    // code rather than index through a missing instruction.
    const gpa = std.testing.allocator;
    const src: [:0]const u8 = prelude ++
        \\module m(p, n);
        \\  inout p, n; electrical p, n;
        \\  parameter real a[0:2] = '{1.0, , 3.0};
        \\  analog I(p, n) <+ a[1] * V(p, n);
        \\endmodule
    ;
    var ast = try vams.Ast.parse(gpa, src, .{});
    defer ast.deinit(gpa);
    var vir = try vams.AstGen.generate(gpa, &ast, .{});
    defer vir.deinit(gpa);
    var zcu: Zcu = try .init(gpa);
    defer zcu.deinit();
    _ = try zcu.addFile("test.va", vir, 0);
    try Sema.elaborate(&zcu, .{ .roots = .first });
    var analysis = try Sema.analyze(&zcu);
    defer if (analysis) |*an| an.deinit(gpa);
    try std.testing.expectEqualSlices(Diag.Code, &.{.E0894}, zcu.failed.items(.code));
}

test "a named block's parameter re-derives from the module parameter its default reads" {
    // §5.3.2's own example (named_block_local_by_hierarchical_name.va):
    // `parameter real p2 = p1;` inside `begin : myscope` is a card row
    // whose default reads p1 (§3.4), so a card that moves p1 and names no
    // p2 gives p2 = p1, as the old device's `if (!given p2) p2 = p1` does.
    // Before this, a block's row kept its folded 1 (no `derive`).
    try std.testing.expect(try hasDerive(
        \\module a(p);
        \\  inout p; electrical p;
        \\  parameter integer p1 = 1;
        \\  real r;
        \\  analog begin
        \\    begin : myscope
        \\      parameter real p2 = p1;
        \\      r = p2;
        \\    end
        \\    I(p) <+ r;
        \\  end
        \\endmodule
    , "p2"));
}

test "a child instance's block parameter re-derives from the child's parameter, which the top card moves" {
    // §5.3.2/§3.4 as above, one level down: `u.p2`'s default reads u's
    // p1, which the instance override sets from the top's `pt` (§6.3), so a
    // card that moves pt moves u.p2. A block parameter takes no override
    // (§5.3.2 "cannot be assigned outside the scope"), so its own default
    // is its value in every instance.
    try std.testing.expect(try hasDerive(
        \\module top(p);
        \\  inout p; electrical p;
        \\  parameter real pt = 2.0;
        \\  c #(.p1(pt)) u(p);
        \\endmodule
        \\module c(p);
        \\  inout p; electrical p;
        \\  parameter real p1 = 1.0;
        \\  real r;
        \\  analog begin
        \\    begin : s
        \\      parameter real p2 = p1;
        \\      r = p2;
        \\    end
        \\    I(p) <+ r;
        \\  end
        \\endmodule
    , "u.p2"));
}
