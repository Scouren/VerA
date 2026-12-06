//! `stateCtl(.query)` (lib/std/contract/sim_state.zig): true when the point a
//! host is about to accept flipped a `cross`/`above` latch, i.e. an
//! event-held value differs from the accepted one; false once it matches
//! again. Oracle: the contract's definition, on a cross that fires once
//! (V(p, n) from -1 to +1 between two transient points, §5.10.3.1).
//! device tests/host/state_query.va

const std = @import("std");
const contract = @import("contract");
const D = @import("device");
const n_u = @typeInfo(D.U).@"enum".field_names.len;
const S = contract.RefFamily(f64, &@as([n_u]u8, @splat(contract.no_lane)), .{});

// ---- private ----

fn at(v: f64) [n_u]f64 {
    var x: [n_u]f64 = @splat(0.0);
    x[@backingInt(D.U.p)] = v;
    return x;
}

/// One transient point at `t` and `v`: evaluate, then `updateState`.
fn step(m: *const D.Model, inst: *D.Instance, state: *D.State, t: f64, dt: f64, v: f64) void {
    const sim: contract.SimState = .{ .t = t, .dt = dt, .kind = .tran, .initial_step = t == 0, .analog_initial = t == 0 };
    _ = D.eval(S, &at(v), m, inst, sim);
    _ = D.updateState(S, m, inst, at(v), state, sim);
}

test "stateCtl(.query) answers true after the event body moved its held value, false after the revert" {
    var m: D.Model = .{};
    if (@hasDecl(D, "derive")) D.derive(S, &m);
    if (@hasDecl(D, "setup")) D.setup(S, &m);
    var inst: D.Instance = .{};
    var state = D.initState(&m, &inst);
    // The operating point and a step below the threshold: nothing fires.
    step(&m, &inst, &state, 0, 0, -1);
    try std.testing.expect(!D.stateCtl(&m, &inst, &state, .query));
    _ = D.stateCtl(&m, &inst, &state, .commit);
    step(&m, &inst, &state, 1e-9, 1e-9, -1);
    try std.testing.expect(!D.stateCtl(&m, &inst, &state, .query));
    _ = D.stateCtl(&m, &inst, &state, .commit);
    // The crossing: the body counts, and the step is a latch flip.
    step(&m, &inst, &state, 2e-9, 1e-9, 1);
    try std.testing.expect(D.stateCtl(&m, &inst, &state, .query));
    _ = D.stateCtl(&m, &inst, &state, .revert);
    try std.testing.expect(!D.stateCtl(&m, &inst, &state, .query));
}
