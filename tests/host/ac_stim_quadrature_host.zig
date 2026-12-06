//! §4.6.3 a quadrature `ac_stim` (mag 1, phase fl(π/2)) under `.ac`: its
//! residual on branch (q,n) at V = 0 is mag·cos(phase), held to a reference
//! computed another way. old-final:tests/differential/comp.rulings cited this test for
//! ac_stim_quadrature.va: the fixture's own rows hold only ddx, and the two
//! sides print different values for `res[q]`. It runs on the new device
//! only (build/oracles.zig `codegenHosts`, in `test`): no `//! device` line,
//! which would also run it on the old device this ruling holds wrong.

const std = @import("std");
const contract = @import("contract");
const D = @import("device");

const n_u = @typeInfo(D.U).@"enum".field_names.len;
const S = contract.RefFamily(f64, &@as([n_u]u8, @splat(contract.no_lane)), .{});

test "§4.6.3 the quadrature stimulus's residual is cos(fl(π/2)), correctly rounded" {
    // Oracle: cos(fl(π/2)) = sin(π/2 − fl(π/2)) = δ − δ³/6 with
    // δ = π/2 − 0x1.921fb54442d18p+0, summed in Python's `decimal` at 80
    // digits from π to 80 digits: 6.1232339957367658e-17, which rounds to
    // 0x1.1a62633145c07p-54 (glibc's `cos` agrees). The old device printed
    // 1.923132e-17, 3.2 times too small.
    var model: D.Model = .{};
    if (@hasDecl(D, "derive")) D.derive(S, &model);
    if (@hasDecl(D, "setup")) D.setup(S, &model);
    var inst: D.Instance = .{};
    if (@hasDecl(D, "initState")) _ = D.initState(&model, &inst);
    const x: [n_u]f64 = @splat(0.0);
    const r = D.eval(S, &x, &model, &inst, .{ .kind = .ac });
    try std.testing.expectEqual(@as(f64, 0x1.1a62633145c07p-54), r[@backingInt(D.U.q)].v);
}
