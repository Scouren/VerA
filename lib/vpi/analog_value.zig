//! §12.10 vpi_get_analog_value and §12.7-§12.9 the analog time, delta and
//! frequency at the current point (`analog.zig`): a quantity's value is the
//! bound library's solution (`Binding`); with none bound its read is
//! NOANALYSIS, and the refusals are old `analog_value.zig`'s.
//! Cites: VAMS-2023 §12.7-§12.10.
//!
//! Contents:
//! - `pub fn vpi_get_analog_value`
//! - `pub fn vpi_get_analog_time`
//! - `pub fn vpi_get_analog_delta`
//! - `pub fn vpi_get_analog_freq`

const std = @import("std");
const user = @import("vpi_user");
const abi = @import("abi.zig");
const status = @import("status.zig");
const session = @import("session.zig");
const property = @import("property.zig");
const analog = @import("analog.zig");
const Table = @import("vpi_table");
const contract = @import("contract");

/// §12.10's own string buffers, real and imaginary: the longest part Table
/// 12-2 spells (Zig's shortest round-trip decimal of a double), sentinel included.
const analog_len = 1 + 2 + 323 + 17 + 1;
var analog_buf: [2][analog_len]u8 = undefined;

const Value = struct { re: f64, im: f64 = 0 };
const ValueError = error{ NoAnalysis, NoSolution, Unknowable, SmallSignal };

/// "the simulation value of VPI analog vpiFlow or vpiPotential (node or
/// branch) quantity objects ... placed in an s_vpi_analog_value structure,
/// which has been allocated by the user": a non-quantity or a NULL structure
/// is refused. The value is the bound library's current solution
/// (`quantityValue`); with none, NOANALYSIS.
pub export fn vpi_get_analog_value(obj: abi.vpiHandle, value_p: ?*abi.AnalogValue) void {
    const t = status.enter("vpi_get_analog_value") orelse return;
    const o = status.object("vpi_get_analog_value", obj) orelse return;
    if (t.rows.items(.vtype)[@backingInt(o)] != user.vpiQuantity) {
        status.fail("NOTQUANTITY", "vpi_get_analog_value: a {s} is not a vpiFlow or vpiPotential quantity", .{property.kindName(t, o)});
        return;
    }
    const v = value_p orelse {
        status.fail("BADVALUE", "vpi_get_analog_value: value_p is NULL", .{});
        return;
    };
    const val = quantityValue(t, o) catch |e| {
        switch (e) {
            error.NoAnalysis => status.fail("NOANALYSIS", "vpi_get_analog_value: no analysis has solved this quantity in this process", .{}),
            error.NoSolution => status.fail("NOSOLUTION", "vpi_get_analog_value: no solution is attached: the host's analog library publishes no value of this quantity", .{}),
            error.Unknowable => status.fail("SHARED", "vpi_get_analog_value: this branch's flow cannot be told apart from a parallel branch's", .{}),
            error.SmallSignal => status.fail("NOTSUPPORTED", "vpi_get_analog_value: the small-signal flow of a flow contribution is not computed at an AC point; its potentials are", .{}),
        }
        return;
    };
    switch (v.format) {
        user.vpiRealVal => {
            v.real = .{ .real = val.re };
            v.imaginary = .{ .real = val.im };
        },
        user.vpiExpStrVal, user.vpiDecStrVal, user.vpiStringVal => {
            // Table 12-2: in THIS routine's buffers, overwritten each call.
            // vpiStringVal resets the format to the form the real part took.
            var chose: c_int = v.format;
            var im_chose: c_int = v.format;
            const re = analogString(&analog_buf[0], val.re, v.format, &chose) orelse return;
            const im = analogString(&analog_buf[1], val.im, v.format, &im_chose) orelse return;
            v.format = chose;
            v.real = .{ .str = re };
            v.imaginary = .{ .str = im };
        },
        else => status.fail("BADFORMAT", "vpi_get_analog_value: format {d} is not one of Table 12-2's", .{v.format}),
    }
}

/// §12.9 "the time of the solution attempted or of the latest converged and
/// accepted solution otherwise ... zero (0) during DC or the time zero
/// transient solution."
pub export fn vpi_get_analog_time() f64 {
    if (status.refused("vpi_get_analog_time")) return 0;
    const p = session.s.point;
    if (p.current) |a| if (a.kind != .tran) return 0;
    return p.t;
}

/// §12.7 "the elapsed time between the latest converged and accepted
/// solution and the solution being calculated ... zero (0) during DC".
pub export fn vpi_get_analog_delta() f64 {
    if (status.refused("vpi_get_analog_delta")) return 0;
    const p = session.s.point;
    if (p.current) |a| if (a.kind != .tran) return 0;
    return p.dt;
}

/// §12.8 "the current frequency used in the small-signal analysis ...
/// zero (0) during DC or transient analysis."
pub export fn vpi_get_analog_freq() f64 {
    if (status.refused("vpi_get_analog_freq")) return 0;
    return session.s.point.freq;
}

// ---- private ----

/// Quantity `q`'s value (§11.6.7): at an AC point the small-signal phasor,
/// elsewhere the large-signal value with imaginary part 0. A potential is
/// the difference of two unknowns; a flow an unknown for a potential
/// source, else the §5.6 row the device publishes: resistive part plus the
/// backward-Euler derivative of the reactive part over the step being
/// solved, an instance's own share when several share the row (§5.4.1).
fn quantityValue(t: *const Table, q: Table.Obj) ValueError!Value {
    const bi = analog.bound() orelse return error.NoAnalysis;
    const l = bi.lib orelse return error.NoAnalysis;
    const flow_u = bi.flow_u;
    const b = t.branches[t.rows.items(.payload)[@backingInt(q)]];
    // The library is outside data: every slot read below is checked against
    // what it published, before the solution is.
    if (!holds(bi.n_x, b.hi) or !holds(bi.n_x, b.lo)) return error.NoSolution;
    if (b.contrib_pot != Table.none) if (b.contrib_pot >= flow_u.len or (flow_u[b.contrib_pot] >= 0 and @as(usize, @intCast(flow_u[b.contrib_pot])) >= bi.n_x)) return error.NoSolution;
    if (b.contrib_flow != Table.none and flow_u.len == 0) return error.NoSolution;
    if (!bi.have_solution) return error.NoAnalysis;
    const p = session.s.point;
    const ac = p.freq != 0;
    const x = if (ac) bi.ac_x.ptr else l.x();
    const xi = bi.ac_x[bi.ac_x.len / 2 ..].ptr;
    if ((t.propOf(q, Table.k.quantity_flow) orelse 0) == 0) return .{
        .re = at(x, b.hi) - at(x, b.lo),
        .im = if (ac) at(xi, b.hi) - at(xi, b.lo) else 0,
    };
    if (b.flags.flow_unknowable) return error.Unknowable;
    const sign: f64 = if (b.flags.flow_neg) -1 else 1;
    if (b.contrib_pot != Table.none) {
        if (flow_u[b.contrib_pot] < 0) return error.Unknowable;
        const u: usize = @intCast(flow_u[b.contrib_pot]);
        return .{ .re = sign * x[u], .im = if (ac) sign * xi[u] else 0 };
    }
    if (b.contrib_flow != Table.none) {
        if (ac) return error.SmallSignal;
        bi.refreshRows(l);
        const k = if (b.share != Table.none) flow_u.len + b.share else b.contrib_flow;
        if (2 * k + 1 >= bi.now_vals.len) return error.Unknowable;
        var v = bi.now_vals[2 * k];
        if (p.dt > 0) v += (bi.now_vals[2 * k + 1] - bi.prev_react[k]) / p.dt;
        return .{ .re = sign * v };
    }
    // §5.6.1.3: a branch with no source retains nothing, an open circuit.
    return .{ .re = 0 };
}

/// Whether a library of `n_x` unknowns holds `row` (ground needs none).
fn holds(n_x: usize, row: u32) bool {
    return row == Table.none or row < n_x;
}

fn at(x: [*]const f64, row: u32) f64 {
    return if (row == Table.none) 0 else x[row];
}

/// One part as Table 12-2 spells it: vpiExpStrVal "like printf %e",
/// vpiDecStrVal "decimal char(s)", vpiStringVal "like printf %g", reporting
/// which of the other two %g chose in `chose`.
fn analogString(buf: *[analog_len]u8, x: f64, format: c_int, chose: *c_int) ?[*:0]u8 {
    const text: []const u8 = switch (format) {
        user.vpiExpStrVal => contract.str_real.zCReal(buf[0 .. buf.len - 1], x, 'e', 0, 0, -1),
        user.vpiDecStrVal => std.fmt.bufPrint(buf[0 .. buf.len - 1], "{d}", .{x}) catch {
            status.fail("BADFORMAT", "vpi_get_analog_value: {e} does not fit the value buffer", .{x});
            return null;
        },
        user.vpiStringVal => blk: {
            const g = contract.str_real.zCReal(buf[0 .. buf.len - 1], x, 'g', 0, 0, -1);
            chose.* = if (std.math.isFinite(x) and std.mem.findScalar(u8, g, 'e') != null) user.vpiExpStrVal else user.vpiDecStrVal;
            break :blk g;
        },
        else => unreachable, // the caller passes only the three string formats
    };
    buf[text.len] = 0;
    return @ptrCast(buf);
}

test "§12.10 Table 12-2: vpiExpStrVal is C's %e; vpiStringVal's %g reports its form" {
    var buf: [analog_len]u8 = undefined;
    var chose: c_int = user.vpiExpStrVal;
    try std.testing.expectEqualStrings("1.234500e+03", std.mem.span(analogString(&buf, 1234.5, user.vpiExpStrVal, &chose).?));
    try std.testing.expectEqualStrings("-2.500000e-04", std.mem.span(analogString(&buf, -0.00025, user.vpiExpStrVal, &chose).?));
    chose = user.vpiStringVal;
    try std.testing.expectEqualStrings("2.5", std.mem.span(analogString(&buf, 2.5, user.vpiStringVal, &chose).?));
    try std.testing.expectEqual(user.vpiDecStrVal, chose);
    try std.testing.expectEqualStrings("1e-07", std.mem.span(analogString(&buf, 1e-7, user.vpiStringVal, &chose).?));
    try std.testing.expectEqual(user.vpiExpStrVal, chose);
}
