//! VAMS-2023 §6.2.2: two instances of one .SUBCKT each own its internal
//! node. The subcircuit is R1 = 1k from A to its internal M, R2 = 1k from
//! M to B, so with B at 0 V each instance's M sits at V(A)/2.
//! Oracle (by hand, KCL at M): with V(p) = 1 and V(q) = 0, per-instance
//! nodes are x1.m = 0.5 and x2.m = 0, and the residual at each is 0.
//! A shared `m` (the old driver's naming, which drops the instance prefix)
//! has one node with four 1k resistors to 1, 0, 0, 0 V: KCL puts it at
//! 0.25, so no unknown can hold both 0.5 and 0.
//! old-final:tests/differential/comp.rulings cited this test for spice/spice_subcircuit.va.
//! Device: tests/host/subckt_instances.va, the new backend's only
//! (build/oracles.zig `codegenHosts`). Not a `//! device` line: the old
//! driver reads no `//! spice` netlist (E0904 on `half`), and is frozen.

const std = @import("std");
const contract = @import("contract");
const D = @import("device");
const n_u = @typeInfo(D.U).@"enum".field_names.len;
const S = contract.RefFamily(f64, &@as([n_u]u8, @splat(contract.no_lane)), .{});

test "§6.2.2 two subcircuit instances own their internal nodes: x1.m = 0.5 V, x2.m = 0 V" {
    // Red when the nodes merge: no `x1.m` and `x2.m` unknowns (spelled
    // with `.` as `Z2e`).
    const m1: u32 = @backingInt(@field(D.U, "x1Z2em"));
    const m2: u32 = @backingInt(@field(D.U, "x2Z2em"));
    try std.testing.expect(m1 != m2);
    var model: D.Model = .{};
    if (@hasDecl(D, "derive")) D.derive(S, &model);
    if (@hasDecl(D, "setup")) D.setup(S, &model);
    var inst: D.Instance = .{};
    var x: [n_u]f64 = @splat(0.0);
    x[@backingInt(D.U.p)] = 1.0;
    x[m1] = 0.5;
    const r = D.eval(S, &x, &model, &inst, .{});
    // KCL at each tap: (V(a) - V(m))/1k = (V(m) - 0)/1k.
    try std.testing.expectApproxEqAbs(@as(f64, 0.0), r[m1].v, 1e-15);
    try std.testing.expectApproxEqAbs(@as(f64, 0.0), r[m2].v, 1e-15);
    // The shared node's answer, 0.25, leaves x1's tap unbalanced by
    // (1 - 0.25)/1k - 0.25/1k = 0.5 mA: the two are told apart.
    x[m1] = 0.25;
    const shared = D.eval(S, &x, &model, &inst, .{});
    try std.testing.expectApproxEqAbs(@as(f64, -0.5e-3), shared[m1].v, 1e-15);
}
