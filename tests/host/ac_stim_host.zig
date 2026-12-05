//! §4.6.3 `ac_stim` is the small-signal analysis' excitation: its magnitude
//! and phase are read at the operating point, so the stimulus adds a value
//! to its branch's residual and nothing to the Jacobian (a lane there would
//! be a controlled source in the AC matrix). Oracle, metamorphic: at one
//! point `eval`'s Jacobian under `.ac` equals its Jacobian under `.dc`, row
//! for row, while row `p` carries the stimulus only under `.ac`.
//! device tests/verilog-a/ch04_expressions/ac_stim_dynamic_magnitude.va

const std = @import("std");
const contract = @import("contract");
const D = @import("device");

const n = contract.nU(D);
const S = contract.RefFamily(f64, &std.simd.iota(u32, n), .{});

fn jacobian(kind: contract.AnalysisKind, x: *const [n]f64) [n][n]f64 {
    const model: D.Model = .{};
    var inst: D.Instance = .{};
    if (@hasDecl(D, "initState")) _ = D.initState(&model, &inst);
    const r = D.eval(S, x, &model, &inst, .{ .kind = kind });
    var j: [n][n]f64 = undefined;
    inline for (0..n) |i| j[i] = contract.denseRow(n, r[i]);
    return j;
}

test "§4.6.3 a dynamic ac_stim magnitude adds no Jacobian lane: .ac's equals .dc's" {
    var x: [n]f64 = @splat(0.0);
    x[@backingInt(D.U.ctrl)] = 2.0;
    const dc = jacobian(.dc, &x);
    const ac = jacobian(.ac, &x);
    for (dc, ac) |want, got| try std.testing.expectEqualSlices(f64, &want, &got);
}
