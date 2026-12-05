//! Clause 12 (`Options.vpi_contribs`): the device publishes its §5.6
//! contribution rows and each instance's §5.4.1 share of a shared one, for
//! the VPI host's quantity reads (old
//! `src/codegen/device/codegen/dispatch.zig` `emitVpiContribs`): the
//! `vpi_contrib_*` tables (one entry per `Device.contributions` row, -1 for
//! ground or none), `vpiContribs` (each row's `[resist, react]` at `x`),
//! and, when rows are shared, `vpi_share_row` and `vpiShares` (each
//! `Device.shares` row's). Each function runs the body once at `x`.
//! Cites: VAMS-2023 §5.4.1, §5.6, §5.6.1.2, §11.6.7, §12.10.
//!
//! Contents:
//! - `pub fn coreReals(dg: *const DeclGen) usize`
//! - `pub fn genCoreFields(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genReturn(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn gen(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Air = @import("air");
const DeclGen = @import("DeclGen.zig");
const Error = DeclGen.Error;

/// The `Core` fields this file adds: each row's reactive sum (`x<k>`) and
/// each share's two sums (`pr<j>`, `px<j>`), when the body writes them.
pub fn coreReals(dg: *const DeclGen) usize {
    var n: usize = 0;
    for (dg.device.contributions.items(.react)) |slot| n += @intFromBool(dg.live.assigned[@backingInt(slot)]);
    for (dg.device.shares.items(.resist), dg.device.shares.items(.react)) |r, x|
        n += @as(usize, @intFromBool(dg.live.assigned[@backingInt(r)])) + @intFromBool(dg.live.assigned[@backingInt(x)]);
    return n;
}

/// `Core`'s extra fields (`coreReals`' count).
pub fn genCoreFields(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.device.contributions.items(.react), 0..) |slot, k| if (dg.live.assigned[@backingInt(slot)]) try dg.print(w, " x{d}: F.zOf(S, 0x{f}),", .{ k, dg.live.mask(@backingInt(slot)) });
    for (dg.device.shares.items(.resist), dg.device.shares.items(.react), 0..) |r, x, j| {
        if (dg.live.assigned[@backingInt(r)]) try dg.print(w, " pr{d}: F.zOf(S, 0x{f}),", .{ j, dg.live.mask(@backingInt(r)) });
        if (dg.live.assigned[@backingInt(x)]) try dg.print(w, " px{d}: F.zOf(S, 0x{f}),", .{ j, dg.live.mask(@backingInt(x)) });
    }
}

/// `core`'s `return` entries for those fields.
pub fn genReturn(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.device.contributions.items(.react), 0..) |slot, k| if (dg.live.assigned[@backingInt(slot)]) try dg.retSlot(w, " .x{d} = s{d},", .{ k, @backingInt(slot) }, slot);
    for (dg.device.shares.items(.resist), dg.device.shares.items(.react), 0..) |r, x, j| {
        if (dg.live.assigned[@backingInt(r)]) try dg.retSlot(w, " .pr{d} = s{d},", .{ j, @backingInt(r) }, r);
        if (dg.live.assigned[@backingInt(x)]) try dg.retSlot(w, " .px{d} = s{d},", .{ j, @backingInt(x) }, x);
    }
}

/// The tables and the two functions.
pub fn gen(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    const d = dg.device;
    const c = d.contributions.slice();
    assert(dg.branch_u.len == c.len);
    try dg.print(w, "\n/// Clause 12 (`Options.vpi_contribs`): the §5.6 contribution rows.\npub const vpi_contrib_access = [_]u8{{", .{});
    for (c.items(.access)) |a| try dg.print(w, " {d},", .{@backingInt(a)});
    try dg.print(w, " }};\npub const vpi_contrib_hi = [_]i32{{", .{});
    for (c.items(.hi)) |n| try dg.print(w, " {d},", .{col(n)});
    try dg.print(w, " }};\npub const vpi_contrib_lo = [_]i32{{", .{});
    for (c.items(.lo)) |n| try dg.print(w, " {d},", .{col(n)});
    try dg.print(w, " }};\npub const vpi_contrib_flow_u = [_]i32{{", .{});
    for (dg.branch_u) |u| try dg.print(w, " {d},", .{if (u == std.math.maxInt(u32)) @as(i64, -1) else u});
    try dg.print(w, " }};\n", .{});
    try values(dg, w, "vpiContribs", c.len, "r", "x", true);
    if (d.shares.len == 0) return;
    try dg.print(w, "/// Clause 12: each instance's own share of a shared row, by\n/// `Device.shares` row; `vpi_share_row` is the row's.\npub const vpi_share_row = [_]u32{{", .{});
    for (d.shares.items(.row)) |r| try dg.print(w, " {d},", .{@backingInt(r)});
    try dg.print(w, " }};\n", .{});
    try values(dg, w, "vpiShares", d.shares.len, "pr", "px", false);
}

// ---- private ----

/// `pub fn <name>`: each of `n` items' `[resist, react]` read from `run`'s
/// result (`<rf><k>`, `<xf><k>`; 0.0 for a sum the body never writes). The
/// reactive half is the row's §5.6.1.2 charge (Sema's `react` sum; each
/// charge site repeats a part of it for `q`).
fn values(dg: *DeclGen, w: *std.Io.Writer, name: []const u8, n: usize, rf: []const u8, xf: []const u8, rows: bool) Error!void {
    const d = dg.device;
    try dg.print(w, "pub fn {s}(comptime S: type, x: *const [n_u]S.V, model: *const Model, inst: InstancePtr, sim: contract.SimState) [{d}][2]f64 {{\n", .{ name, n });
    try dg.print(w, "    const m = run(S, x, D.zProbe(S, x), model, inst, sim);\n    _ = &m;\n    return .{{\n", .{});
    for (0..n) |k| {
        const r_slot, const x_slot = if (rows) .{ d.contributions.items(.resist)[k], d.contributions.items(.react)[k] } else .{ d.shares.items(.resist)[k], d.shares.items(.react)[k] };
        try dg.print(w, "        .{{ ", .{});
        if (dg.live.assigned[@backingInt(r_slot)]) try dg.print(w, "m.{s}{d}.val()", .{ rf, k }) else try dg.print(w, "0.0", .{});
        try dg.print(w, ", ", .{});
        if (dg.live.assigned[@backingInt(x_slot)]) try dg.print(w, "m.{s}{d}.val()", .{ xf, k }) else try dg.print(w, "0.0", .{});
        try dg.print(w, " }},\n", .{});
    }
    try dg.print(w, "    }};\n}}\n\n", .{});
}

/// A terminal as the tables hold it: its `U` index, -1 for ground.
fn col(n: Air.Device.Node.Index) i64 {
    assert(n != .none);
    return if (n == .ground) -1 else @backingInt(n);
}

// A resistor and a capacitor instance across one node pair: one flow row
// (§5.4.1, the pair's unnamed branch), written by two instances, so two
// shares. Oracle: the source (r1 writes a resistive term, c1 a linear `ddt`
// term), read by hand: share 0 is r1's (the opener's, seeded when c1 first
// writes), share 1 c1's reactive sum only, and `vpiContribs` reads the
// row's both halves.
test "vpi_contribs: a row two instances write has two shares, each its own half" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const vams = @import("vams");
    const sema = @import("sema");
    const src =
        \\nature Voltage; access = V; units = "V"; abstol = 1e-6; endnature
        \\nature Current; access = I; units = "A"; abstol = 1e-12; endnature
        \\discipline electrical; potential Voltage; flow Current; enddiscipline
        \\module res(a, b); inout a, b; electrical a, b; analog I(a, b) <+ V(a, b) / 1k; endmodule
        \\module cap(a, b); inout a, b; electrical a, b; analog I(a, b) <+ ddt(1n * V(a, b)); endmodule
        \\module top(p, q); inout p, q; electrical p, q; res r1(p, q); cap c1(p, q); endmodule
        \\
    ;
    var tree = try vams.Ast.parse(a, src, .{});
    try std.testing.expectEqual(@as(usize, 0), tree.errors.len);
    const vir = try vams.AstGen.generate(a, &tree, .{});
    var zcu: sema.Zcu = try .init(a);
    _ = try zcu.addFile("t.va", vir, 0);
    try sema.Sema.elaborate(&zcu, .{ .roots = .first });
    zcu.vpi = true;
    var an = (try sema.Sema.analyze(&zcu)) orelse return error.TestUnexpectedResult;
    defer an.deinit(a);
    try std.testing.expectEqual(@as(usize, 1), an.device.contributions.len);
    try std.testing.expectEqual(@as(usize, 2), an.device.shares.len);
    var r = try @import("../zig.zig").generate(a, .{ .air = &an.air, .ip = &zcu.intern_pool, .device = &an.device }, .{ .vpi_contribs = true });
    defer r.deinit(a);
    const text = r.ok.text;
    try std.testing.expect(std.mem.find(u8, text, "pub const vpi_share_row = [_]u32{ 0, 0, };") != null);
    try std.testing.expect(std.mem.find(u8, text, "pub fn vpiContribs(") != null);
    // r1's share: resistive (its reactive one seeded with the row's, 0 so
    // far); c1's: reactive, nothing resistive.
    try std.testing.expect(std.mem.find(u8, text, "        .{ m.pr0.val(), m.px0.val() },\n") != null);
    try std.testing.expect(std.mem.find(u8, text, "        .{ 0.0, m.px1.val() },\n") != null);
    try std.testing.expect(std.mem.find(u8, text, "        .{ m.r0.val(), m.x0.val() },\n") != null);
    // Without the option the device names none of it.
    var plain = try @import("../zig.zig").generate(a, .{ .air = &an.air, .ip = &zcu.intern_pool, .device = &an.device }, .{});
    defer plain.deinit(a);
    try std.testing.expect(std.mem.find(u8, plain.ok.text, "vpi") == null);
}
