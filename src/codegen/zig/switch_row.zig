//! A §5.6.1.3 runtime-selected branch row as Zig text: §5.6.5's switch
//! branch keeps its flow unknown I_b (±I_b in KCL, `stamps.plan`) and picks,
//! per evaluation on the potential's retention flag (`m.w<k>`), the row's
//! form:
//!
//!     V retained:      V(hi) - V(lo) - c_V   (a potential source)
//!     else I retained: I_b - c_I             (a flow source)
//!     else:            I_b                   (open: pins I_b = 0)
//!
//! `S.sel` carries the winner's lanes, so the Jacobian switches with the
//! row and is never singular. The old device's `emitSwitchRow`
//! (`old-final:src/codegen/device/codegen/switch_row.zig`) spelled alike, so both
//! compute the same bits.
//! Cites: VAMS-2023 §5.6.1.3, §5.6.5.
//!
//! Contents:
//! - `pub fn gen(dg: *DeclGen, w: *std.Io.Writer, u: u32, pot: Contribution.Index, flow: ?Contribution.Index) DeclGen.Error!void`
//! - `pub fn genCollapsed(dg: *DeclGen, w: *std.Io.Writer, cs: stamps.CollapsedSwitch) DeclGen.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Air = @import("air");
const DeclGen = @import("DeclGen.zig");
const Ident = @import("Ident.zig");
const stamps = @import("stamps.zig");
const Contribution = Air.Device.Contribution;
const Device = Air.Device;

/// Writes row `u`'s value: `S.sel(m.w<pot>, V(hi).sub(V(lo)).sub(c),
/// <else>)`, the else arm `flow`'s form when it is retained, the open
/// circuit `xs[u]` otherwise. `u` is `pot`'s branch unknown.
pub fn gen(dg: *DeclGen, w: *std.Io.Writer, u: u32, pot: Contribution.Index, flow: ?Contribution.Index) DeclGen.Error!void {
    const d = dg.device;
    const p = @backingInt(pot);
    assert(p < d.contributions.len and dg.switch_flag[p]);
    assert(dg.branch_u[p] == u and d.contributions.items(.access)[p] == .potential);
    try dg.print(w, "S.sel(m.w{d}, ", .{p});
    try dg.voltage(w, @backingInt(d.contributions.items(.hi)[p]));
    try dg.print(w, ".sub(", .{});
    try dg.voltage(w, @backingInt(d.contributions.items(.lo)[p]));
    try dg.print(w, ").sub(", .{});
    try resist(dg, w, p);
    try dg.print(w, "), ", .{});
    try orElse(dg, w, u, flow);
    try dg.print(w, ")", .{});
}

/// §5.6.5 collapsible zero-short switch branch: splits on `m.w<pot>.val() != 0.0`.
/// Short arm stamps ±I_b and the branch row (omitted when `S.collapse_applied`);
/// open arm stamps the partner's flow directly into KCL at hi/lo (no I_b).
pub fn genCollapsed(dg: *DeclGen, w: *std.Io.Writer, cs: stamps.CollapsedSwitch) DeclGen.Error!void {
    const p = @backingInt(cs.pot);
    const gnd = @backingInt(Device.Node.Index.ground);
    assert(p < dg.device.contributions.len);
    assert(dg.switch_flag[p]);
    assert(dg.branch_u[p] == cs.u);
    try dg.print(w, "    if (m.w{d}.val() != 0.0) {{\n", .{p});
    try dg.print(w, "        if (comptime !(@hasDecl(S, \"collapse_applied\") and S.collapse_applied)) {{\n", .{});
    if (cs.hi != gnd) try dg.print(w, "            res[{d}] = D.zRow(S, .{f}, res[{d}].add(xs[{d}]));\n", .{ cs.hi, Ident{ .name = dg.u_names[cs.hi] }, cs.hi, cs.u });
    if (cs.lo != gnd) try dg.print(w, "            res[{d}] = D.zRow(S, .{f}, res[{d}].sub(xs[{d}]));\n", .{ cs.lo, Ident{ .name = dg.u_names[cs.lo] }, cs.lo, cs.u });
    try dg.print(w, "            res[{d}] = D.zRow(S, .{f}, ", .{ cs.u, Ident{ .name = dg.u_names[cs.u] } });
    try gen(dg, w, cs.u, cs.pot, cs.flow);
    try dg.print(w, ");\n        }}\n    }} else {{\n        const flow_{d} = ", .{p});
    try switchOpen(dg, w, cs.flow);
    try dg.print(w, ";\n", .{});
    if (cs.hi != gnd) try dg.print(w, "        res[{d}] = D.zRow(S, .{f}, res[{d}].add(flow_{d}));\n", .{ cs.hi, Ident{ .name = dg.u_names[cs.hi] }, cs.hi, p });
    if (cs.lo != gnd) try dg.print(w, "        res[{d}] = D.zRow(S, .{f}, res[{d}].sub(flow_{d}));\n", .{ cs.lo, Ident{ .name = dg.u_names[cs.lo] }, cs.lo, p });
    try dg.print(w, "    }}\n", .{});
}

// ---- private ----

/// The open-arm current of a collapsible switch branch (when I_b is dropped):
/// the partner's retained flow, or 0.0 when open.
fn switchOpen(dg: *DeclGen, w: *std.Io.Writer, flow: ?Contribution.Index) DeclGen.Error!void {
    const f = @backingInt(flow orelse return dg.print(w, "S.con(0.0)", .{}));
    const d = dg.device;
    assert(f < d.contributions.len);
    assert(d.contributions.items(.access)[f] == .flow);
    switch (try stamps.retention(dg, d.contributions.items(.wrote)[f])) {
        .off => try dg.print(w, "S.con(0.0)", .{}),
        .on => try resist(dg, w, f),
        .runtime => {
            assert(dg.switch_flag[f]);
            try dg.print(w, "S.sel(m.w{d}, ", .{f});
            try resist(dg, w, f);
            try dg.print(w, ", S.con(0.0))", .{});
        },
    }
}

/// The row when no potential is retained: `flow`'s `I_b - c_I` where it
/// may be, else §5.6.1.3's open circuit, `I_b` (pins it to 0).
fn orElse(dg: *DeclGen, w: *std.Io.Writer, u: u32, flow: ?Contribution.Index) DeclGen.Error!void {
    const f = @backingInt(flow orelse return dg.print(w, "xs[{d}]", .{u}));
    const d = dg.device;
    assert(f < d.contributions.len);
    assert(d.contributions.items(.access)[f] == .flow);
    switch (try stamps.retention(dg, d.contributions.items(.wrote)[f])) {
        // Discarded on every path: the open circuit.
        .off => try dg.print(w, "xs[{d}]", .{u}),
        .on => {
            try dg.print(w, "xs[{d}].sub(", .{u});
            try resist(dg, w, f);
            try dg.print(w, ")", .{});
        },
        .runtime => {
            assert(dg.switch_flag[f]);
            try dg.print(w, "S.sel(m.w{d}, xs[{d}].sub(", .{ f, u });
            try resist(dg, w, f);
            try dg.print(w, "), xs[{d}])", .{u});
        },
    }
}

/// Contribution `k`'s resistive sum, or the zero an unassigned one is.
fn resist(dg: *DeclGen, w: *std.Io.Writer, k: u32) DeclGen.Error!void {
    assert(k < dg.device.contributions.len);
    if (dg.live.assigned[@backingInt(dg.device.contributions.items(.resist)[k])]) return dg.print(w, "m.r{d}", .{k});
    try dg.print(w, "S.con(0.0)", .{});
}
