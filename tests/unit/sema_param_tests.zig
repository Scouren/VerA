//! The comptime evaluator's §4.2/§4.3/§9.14 constant-fold spec examples
//! (T10: unsigned compares, 64-bit and wider literals, reductions, `>>>`,
//! `$clog2`): a module's text in, its `Air.Device.params` folded defaults
//! by name out. Each expected value is derived by hand from the clause it
//! cites; the oracle over the corpus is `old-final:tests/differential/lower.zig`.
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

/// Parameter `name`'s folded default in `body`, through the whole pipeline
/// (`Ast.parse`, `AstGen.generate`, `Zcu.elaborate`, `Sema.analyze`): an
/// integer or a real, read back as `f64`. Fails the test if `body` raises a
/// code or declares no parameter of that name.
fn paramDefault(comptime body: []const u8, name: []const u8) !f64 {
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
    for (d.params.items(.name), d.params.items(.default)) |n, v| {
        if (!std.mem.eql(u8, ip.stringToSlice(n), name)) continue;
        return switch (ip.indexToKey(v)) {
            .int => |x| switch (x.storage) {
                .small => |s| @floatFromInt(s),
                .big => error.TestUnexpectedResult, // else: no fixture here needs a wide row
            },
            .float => |f| f,
            else => error.TestUnexpectedResult, // else: `.undef`/`.aggregate`: declined to fold
        };
    }
    return error.TestUnexpectedResult; // else: no parameter row of that name
}

/// The card rows of `body` in order, each as `name` or `name local`.
fn expectRows(comptime body: []const u8, want: []const []const u8) !void {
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
    const d = &(analysis orelse return error.TestUnexpectedResult).device;
    try std.testing.expectEqual(want.len, d.params.len);
    var buf: [64]u8 = undefined;
    for (want, d.params.items(.name), d.params.items(.local)) |w, n, local| {
        const got = try std.fmt.bufPrint(&buf, "{s}{s}", .{ zcu.intern_pool.stringToSlice(n), if (local) " local" else "" });
        try std.testing.expectEqualStrings(w, got);
    }
}

/// Every `(name, want)` row of one module checks against `paramDefault`.
fn expectDefaults(comptime body: []const u8, want: []const struct { []const u8, f64 }) !void {
    for (want) |w| try std.testing.expectEqual(w[1], try paramDefault(body, w[0]));
}

test "§4.2.9 (I1) a based literal without `s` makes the comparison unsigned, over the signed carrier" {
    // -1 >> 0 is the carrier -1; 32'h1 is unsigned, so §4.2.9 compares
    // 1 against the unsigned 4294967295: true.
    try expectDefaults(
        \\module m(p); inout p; electrical p;
        \\  localparam integer mixed = 32'h1 < (-1 >> 0);
        \\  analog I(p) <+ mixed * V(p);
        \\endmodule
    , &.{.{ "mixed", 1 }});
}

test "(I2) a 64-bit literal at or past 2^63 keeps its bit pattern instead of declining" {
    // Untyped (not `integer`): §3.2's 32-bit wrap must not fold these two
    // in, or it would hide the bug under test.
    try expectDefaults(
        \\module m(p); inout p; electrical p;
        \\  localparam allones = 64'hFFFFFFFFFFFFFFFF;
        \\  localparam high = 64'h8000000000000000;
        \\  analog I(p) <+ (allones + high) * V(p);
        \\endmodule
    , &.{ .{ "allones", -1 }, .{ "high", std.math.minInt(i64) } });
}

test "§4.2.1.1/§3.4.1 (I3/I4) a real parameter default saturates at the 32-bit ceiling instead of declining" {
    // `integer_conversion_saturates.va`'s own case: 1e300 saturates to
    // 2147483647, never UB and never left unfolded.
    try expectDefaults(
        \\module m(p); inout p; electrical p;
        \\  parameter integer big = 1e300;
        \\  parameter integer low = -1e300;
        \\  analog I(p) <+ (big + low) * V(p);
        \\endmodule
    , &.{ .{ "big", 2147483647 }, .{ "low", std.math.minInt(i32) } });
}

test "§4.2.10 (I5) a reduction over a literal folds at its own width" {
    try expectDefaults(
        \\module m(p); inout p; electrical p;
        \\  localparam integer r = &8'hFF;
        \\  localparam integer x = ^4'hF;
        \\  analog I(p) <+ (r + x) * V(p);
        \\endmodule
    , &.{ .{ "r", 1 }, .{ "x", 0 } });
}

test "IEEE 1364-2005 §5.1.12 (I5) `>>>` fills from the sign bit only when the left operand is signed" {
    try expectDefaults(
        \\module m(p); inout p; electrical p;
        \\  localparam integer s = (-8'sd1) >>> 2;
        \\  localparam integer u = (8'd255) >>> 2;
        \\  analog I(p) <+ (s + u) * V(p);
        \\endmodule
    , &.{ .{ "s", -1 }, .{ "u", 63 } });
}

test "§2.6.1 (D1-F) a literal wider than 64 bits folds its low 64 bits instead of declining" {
    try expectDefaults(
        \\module m(p); inout p; electrical p;
        \\  localparam integer w = 128'shffffffffffffffffffffffffffffffff;
        \\  analog I(p) <+ w * V(p);
        \\endmodule
    , &.{.{ "w", -1 }});
}

test "IEEE 1364-2005 §5.4.1/§17.11.1 (D1-G) `$clog2`'s argument keeps its own self-determined width" {
    try expectDefaults(
        \\module m(p); inout p; electrical p;
        \\  localparam integer discard = $clog2(4'hf + 4'h1);
        \\  localparam integer sized = $clog2(4'shf);
        \\  localparam integer wide = $clog2(128'shffffffffffffffffffffffffffffffff);
        \\  analog I(p) <+ (discard + sized + wide) * V(p);
        \\endmodule
    , &.{ .{ "discard", 0 }, .{ "sized", 4 }, .{ "wide", 128 } });
}

test "§4.2.1.1/§3.4.1 a real an i64 holds rounds, then wraps to §3.2's 32 bits (the old `parameterValue`)" {
    // integer_parameter_precision_derive.va: `realwide = 4294967297.0` is 1.
    try expectDefaults(
        \\module m(p); inout p; electrical p;
        \\  parameter integer a = 4294967297.0;
        \\  parameter integer n = 4294967295.0;
        \\  analog I(p) <+ (a + n) * V(p);
        \\endmodule
    , &.{ .{ "a", 1 }, .{ "n", -1 } });
}

test "§3.4.4/§3.2 an `integer` array parameter's elements wrap to 32 bits" {
    // 0x45464748 is 1162233672; 2^32 + 1 rounds and wraps to 1.
    try expectDefaults(
        \\module m(p); inout p; electrical p;
        \\  parameter integer w[0:1] = '{64'h4142434445464748, 4294967297.0};
        \\  analog I(p) <+ (w[0] + w[1]) * V(p);
        \\endmodule
    , &.{ .{ "w[0]", 1162233672 }, .{ "w[1]", 1 } });
}

test "IEEE 1364-2005 §5.4.1/§5.5 `$clog2`'s argument is evaluated at its own width, not only masked to it" {
    // clog2_nested_contexts.va, by hand: at signed 4 bits 7 + 1 wraps to
    // -8, / 2 is -4 = 1100b = 12, ceiling log 4 (masking 8 / 2 = 4 gives 2);
    // a shift count is self-determined, so f + 1 wraps to 0 and 80 >> 0 =
    // 128, ceiling log 7; the ternary's arms share the wider 8 bits, so
    // f + 1 = 16, ceiling log 4.
    try expectDefaults(
        \\module m(p); inout p; electrical p;
        \\  localparam integer wrap = $clog2((4'sh7 + 4'sh1) / 4'sh2);
        \\  localparam integer count = $clog2(8'h80 >> (4'hf + 4'h1));
        \\  localparam integer arms = $clog2(1'b1 ? (4'hf + 4'h1) : 8'h0);
        \\  analog I(p) <+ (wrap + count + arms) * V(p);
        \\endmodule
    , &.{ .{ "wrap", 4 }, .{ "count", 7 }, .{ "arms", 4 } });
}

test "IEEE 1364-2005 §12.2 `$clog2` of an untyped parameter reads its override's width" {
    // clog2_inferred_parameter_width.va: 2^63 + 1 at 64 bits has ceiling log 64.
    try expectDefaults(
        \\module c; parameter code = 4'h1; localparam integer d = $clog2(code);
        \\  analog begin end
        \\endmodule
        \\module m(p); inout p; electrical p;
        \\  c #(.code(64'h8000000000000001)) u();
        \\  analog I(p) <+ V(p);
        \\endmodule
    , &.{.{ "u.d", 64 }});
}

test "§6.4.2 an empty `.a()` overrides nothing: the tie-break picks the paramset with fewer un-overridden parameters" {
    // hierarchy_empty_paramset_tie.va: counting `a` would pick the first (k = 10).
    try expectDefaults(
        \\module top(p); inout p; electrical p;
        \\  bin #(.a(), .b(4.0)) u(p);
        \\endmodule
        \\paramset bin leaf;
        \\  parameter real a = 1.0, b = 2.0;
        \\  .k = 10.0;
        \\endparamset
        \\paramset bin leaf;
        \\  parameter real b = 2.0, c = 3.0;
        \\  aliasparam a = b;
        \\  localparam integer selector = 1 from [0:2];
        \\  .k = 20.0;
        \\endparamset
        \\module leaf(p); inout p; electrical p;
        \\  parameter real k = 1.0;
        \\  analog I(p) <+ k * V(p);
        \\endmodule
    , &.{.{ "u.k", 20 }});
}

test "IEEE 1364-2005 §12.2.1 a root parameter a defparam sets is no card value" {
    // defparam_upward_collect_first.va's `gt` (the old `applyTopDefparams`).
    try expectRows(
        \\module top(p); inout p; electrical p;
        \\  parameter real gt = 1.0;
        \\  c u();
        \\  analog I(p) <+ gt * V(p);
        \\endmodule
        \\module c; defparam top.gt = 2.0; analog begin end endmodule
    , &.{"gt local"});
}

test "§3.4.7/§9.18 the root's system aliases: `$mfactor`'s row last, the others first" {
    // operating_point_report_attributes.va (the old `lowerParams` order).
    try expectRows(
        \\module top(p); inout p; electrical p;
        \\  aliasparam m = $mfactor;
        \\  parameter real r = 1k;
        \\  aliasparam x = $xposition;
        \\  analog I(p) <+ V(p) / r;
        \\endmodule
    , &.{ "x", "r", "m" });
}

test "§6.4 every level of a paramset chain has its rows, near to far, then the module's" {
    // rc_h01_paramset_chain_far_link_parameter.va (the old `paramsetOverrides`,
    // one `cloneParams` per link).
    try expectRows(
        \\module top(p, n); inout p, n; electrical p, n;
        \\  fast u(p, n);
        \\endmodule
        \\paramset fast slow;
        \\  real link_tag;
        \\  link_tag = 1.0;
        \\endparamset
        \\paramset slow base;
        \\  parameter real jval = 2.0;
        \\  .j = jval;
        \\endparamset
        \\module base(a, b); inout a, b; electrical a, b;
        \\  parameter real j = 0.0;
        \\  analog I(a, b) <+ j * V(a, b);
        \\endmodule
    , &.{ "u.slow.jval local", "u.j local" });
}

test "§3.4.7/§9.18 a paramset's system alias is a local row of the level's value" {
    // paramset_aliasparam_names_a_system_parameter.va.
    try expectRows(
        \\module top(a, b); inout a, b; electrical a, b;
        \\  ps u(a, b);
        \\endmodule
        \\paramset ps core;
        \\  aliasparam m = $mfactor;
        \\  .tag = 1;
        \\endparamset
        \\module core(p, n); inout p, n; electrical p, n;
        \\  parameter integer tag = 0;
        \\  analog I(p, n) <+ V(p, n);
        \\endmodule
    , &.{ "u.ps.m local", "u.tag local" });
}

test "§9.18 Table 9-29 a child's system alias is a local row of its composed value" {
    // geometry_defparam_alias.va: $xposition -3 above, 2 here, sums to -1.
    try expectDefaults(
        \\module top; mid #(.$xposition(-3)) o(); endmodule
        \\module mid; leaf #(.$xposition(2)) l(); endmodule
        \\module leaf; aliasparam placement_x = $xposition; analog begin end endmodule
    , &.{.{ "o.l.placement_x", -1 }});
}
