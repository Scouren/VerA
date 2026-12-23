//! §9.19, §5.6.1.2 A charge under a factor `$port_connected` chooses: on a
//! device whose port is connected and on one whose port is not, the charge
//! is the factor times its operand at every point, and no path latch is kept.
//! device tests/host/port_charge.va

const std = @import("std");
const contract = @import("contract");
const D = @import("device");

const n_u = contract.nU(D);
const S0 = contract.RefFamily(f64, &@as([n_u]u8, @splat(contract.no_lane)), .{});

// ---- private ----

fn charge(m: *const D.Model, inst: *D.Instance, volts: f64) f64 {
    var x: [n_u]f64 = @splat(0.0);
    x[@backingInt(D.U.p)] = volts;
    return D.q(S0, &x, m, inst, .{})[0].v;
}

/// Oracle: `c·V²` by hand, at three points one after the other, so a charge
/// that remembered the one before would show.
fn expectFactor(mask: u64, c: f64) !void {
    var m: D.Model = .{};
    m.port_connected__ = mask;
    if (@hasDecl(D, "setup")) D.setup(S0, &m);
    var inst: D.Instance = .{};
    if (@hasDecl(D, "setupInstance")) D.setupInstance(&m, &inst);
    for ([_]f64{ 1.0, -0.5, 2.0 }) |volts| {
        try std.testing.expectApproxEqRel(c * volts * volts, charge(&m, &inst, volts), 1e-14);
    }
}

test "the port connected" {
    try expectFactor(std.math.maxInt(u64), 3e-12);
}

test "the port not connected" {
    try expectFactor(0b011, 1e-12); // p and n; extra cleared
}

test "nothing is remembered between points" {
    try std.testing.expect(!@hasField(D.Instance, "pb__0"));
    try std.testing.expect(!@hasField(D.Instance, "pq__0"));
}
