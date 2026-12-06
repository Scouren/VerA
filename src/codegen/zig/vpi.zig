//! Clause 12 (`Options.vpi_contribs`): the device publishes its §5.6
//! contribution rows and each instance's §5.4.1 share of a shared one, for
//! the VPI host's quantity reads (old
//! `old-final:src/codegen/device/codegen/dispatch.zig` `emitVpiContribs`): the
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
