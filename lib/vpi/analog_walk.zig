//! An analysis over a bound library: an `Analysis` -> the solutions it
//! walks, every §12.31.3 callback delivered, forced times solved at and
//! rejected solutions backed up from (old `old-final:src/vpi/analog_walk.zig`; a
//! mixed-signal design is refused by the host, research/plan/vpi.md Q5).
//! Cites: VAMS-2023 §5.10.3.3, §12.18, §12.31.3, §12.36.
//!
//! Contents:
//! - `pub fn run(b: *Binding, a: Analysis) Error!void`
//! - `pub fn sweep(b: *Binding, l: *const Lib, a: Analysis) Error!void`
//! - `pub fn attempt(b: *Binding, l: *const Lib, t: f64, dt: f64, first: bool, last: bool) Error!void`
//! - `pub fn accept(b: *Binding, l: *const Lib, first: bool, last: bool) void`
//! - `pub fn refreshRows(b: *Binding, l: *const Lib) void`

const std = @import("std");
const assert = std.debug.assert;
const user = @import("vpi_user");
const analog = @import("analog.zig");
const callback_fire = @import("callback_fire.zig");
const session = @import("session.zig");
const Binding = @import("Binding.zig");
const Analysis = analog.Analysis;
const Error = analog.Error;
const Lib = analog.Lib;

/// The most solves of one time point: rejections backed up from (§12.31.3)
/// and §12.36 vpiTransientFailConverge re-solves, before `error.BackupExhausted`.
const backup_max = 60;

/// Runs one analysis to its end, delivering every §12.31.3 callback.
///
/// `tran` walks a grid of `max_step` (default (stop - start)/50) plus every
/// forced time; each tentative solution passes acbConvergenceTest before it
/// is accepted, and a rejection (or §12.36 vpiRejectTransientStep) halves
/// the step from the last accepted point. `op` is one DC solution, first and
/// last at once. `ac` is that solution (acbInitialStep, at frequency 0),
/// then one small-signal solution per frequency, each an acbAcceptedPoint
/// and the last also acbFinalStep. A rejected solution leaves no history.
/// Asserts each accepted point is strictly after the one before.
pub fn run(b: *Binding, a: Analysis) Error!void {
    assert(b.now_vals.len == 2 * b.prev_react.len);
    const l = b.lib orelse return error.NoLibrary;
    const prev = analog.enter(b);
    defer analog.leave(b, prev);
    l.open(analog.kindOrdinal(a.kind));
    @memset(b.prev_react, 0);
    var run_a = a;
    // §12.18 vpiTransientMaxStep is the step this walk takes.
    if (run_a.kind == .tran and run_a.max_step <= 0) run_a.max_step = (a.stop - a.start) / 50.0;
    analog.setPoint(run_a, a.start, 0, 0);
    defer {
        const p = session.s.point;
        analog.setPoint(null, p.t, p.dt, 0);
    }
    b.t_accepted = a.start;
    const last0 = a.kind == .op or (a.kind == .tran and a.stop <= a.start);
    // The first solution has no earlier time to back up to; §12.31.3's
    // rejection is honoured from the next one on, §12.36's
    // vpiTransientFailConverge here too.
    var first_tries: u32 = 0;
    while (true) : (first_tries += 1) {
        if (first_tries == backup_max) return error.BackupExhausted;
        try attempt(b, l, a.start, 0, true, last0);
        _ = callback_fire.convergenceRejected();
        if (!b.fail_converge) break;
    }
    accept(b, l, true, last0);
    if (last0) return;
    if (a.kind == .ac) return sweep(b, l, a);

    const h = run_a.max_step;
    while (!analog.sameTime(b.t_accepted, a.stop) and b.t_accepted < a.stop) {
        const before = b.t_accepted;
        // The next grid point strictly after t, by index rather than by
        // accumulation, so a thousand steps do not drift off `stop`.
        const k = @floor((b.t_accepted - a.start) / h + 1e-9) + 1;
        var target = @min(a.start + k * h, a.stop);
        if (callback_fire.nextForced(b.t_accepted, target)) |f| target = f;
        // §5.10.3.3 "places a time point within time_tol of an event".
        const bp = l.breakpoint(b.t_accepted);
        if (bp > b.t_accepted and bp < target and !analog.sameTime(bp, b.t_accepted)) target = bp;
        if (a.stop - target < h * 1e-6) target = a.stop;
        var tries: u32 = 0;
        while (true) : (tries += 1) {
            if (tries == backup_max) return error.BackupExhausted;
            try attempt(b, l, target, target - b.t_accepted, false, analog.sameTime(target, a.stop));
            const rejected = callback_fire.convergenceRejected() or b.reject_step;
            if (!(rejected or b.fail_converge)) break;
            // "backup to an earlier time": half the step, from the same
            // accepted solution. A vpiTransientFailConverge alone keeps the
            // time and iterates again.
            if (rejected) target = b.t_accepted + (target - b.t_accepted) / 2;
        }
        accept(b, l, false, analog.sameTime(target, a.stop));
        assert(b.t_accepted > before);
    }
}

/// The AC half of `run`: `a.points` small-signal solutions around the
/// accepted operating point, each an acbAcceptedPoint, the last also
/// acbFinalStep; §12.8's vpi_get_analog_freq() says which kind it is.
pub fn sweep(b: *Binding, l: *const Lib, a: Analysis) Error!void {
    assert(a.kind == .ac);
    assert(b.ac_x.len % 2 == 0);
    defer {
        const p = session.s.point;
        analog.setPoint(p.current, p.t, p.dt, 0);
    }
    const n = @max(a.points, 1);
    for (0..n) |k| {
        const f = if (n == 1) a.fstart else a.fstart + (a.fstop - a.fstart) * @as(f64, @floatFromInt(k)) / @as(f64, @floatFromInt(n - 1));
        const u = b.ac_x.len / 2;
        if (!l.ac(2 * std.math.pi * f, b.ac_x.ptr, b.ac_x[u..].ptr)) return error.Singular;
        const p = session.s.point;
        analog.setPoint(p.current, p.t, p.dt, f);
        callback_fire.fireAnalog(user.acbAcceptedPoint);
        if (k == n - 1) callback_fire.fireAnalog(user.acbFinalStep);
    }
}

/// Solves the tentative point `t`, `dt` after the last accepted one, with
/// every per-step request of the application cleared.
pub fn attempt(b: *Binding, l: *const Lib, t: f64, dt: f64, first: bool, last: bool) Error!void {
    assert(dt >= 0);
    analog.setPoint(session.s.point.current, t, dt, 0);
    b.have_solution = true;
    b.open_step = !first;
    b.awaiting = true;
    b.reject_step = false;
    b.fail_converge = false;
    b.vals_fresh = false;
    _ = l.solve(t, dt, first, last);
}

/// Accepts the solution `attempt` made, then delivers its §12.31.3
/// callbacks. §12.31.3 does not say whether the first solution
/// (acbInitialStep) is also an acbAcceptedPoint; VerA says no, so accepted
/// points strictly advance; the final one is an accepted point, then
/// acbFinalStep.
pub fn accept(b: *Binding, l: *const Lib, first: bool, last: bool) void {
    assert(b.awaiting);
    b.open_step = false;
    b.awaiting = false;
    // Row values are the accepted solution's, read before history moves.
    refreshRows(b, l);
    l.accept();
    b.t_accepted = session.s.point.t;
    if (first) callback_fire.fireAnalog(user.acbInitialStep);
    callback_fire.fireTimed(b.t_accepted);
    if (!first) callback_fire.fireAnalog(user.acbAcceptedPoint);
    if (last) callback_fire.fireAnalog(user.acbFinalStep);
    // Only now does this solution's charge become the next step's history.
    for (b.prev_react, 0..) |*q, k| q.* = b.now_vals[2 * k + 1];
}

/// Reads the current solution's contribution rows (and shares) into
/// `now_vals`, once per solution.
pub fn refreshRows(b: *Binding, l: *const Lib) void {
    assert(b.now_vals.len == 2 * b.prev_react.len);
    if (b.vals_fresh or b.flow_u.len == 0) return;
    l.rows(b.now_vals.ptr);
    if (b.now_vals.len > 2 * b.flow_u.len) l.shares(b.now_vals[2 * b.flow_u.len ..].ptr);
    b.vals_fresh = true;
}

/// A hand-written library: a linear RC node charging toward 1 V through
/// R = 1 kΩ, solved in closed form (x = 1 - exp(-t/τ)), its one flow row
/// the resistor's current x/R. No `zig` child.
const Rc = struct {
    const r_ohm = 1e3;
    const tau = 1e-3;
    var x: [1]f64 = .{0};
    var rejected_at: ?f64 = null;
    var accepted: [256]f64 = undefined;
    var n_accepted: usize = 0;
    var bad: usize = 0;
    var flow_q: Table.Obj = .none;
    var pot_q: Table.Obj = .none;
    fn open(_: u8) callconv(.c) void {
        x[0] = 0;
    }
    fn solve(t: f64, _: f64, _: bool, _: bool) callconv(.c) bool {
        x[0] = 1 - @exp(-t / tau);
        return true;
    }
    fn none() callconv(.c) void {}
    fn xs() callconv(.c) [*]const f64 {
        return &x;
    }
    fn one() callconv(.c) usize {
        return 1;
    }
    fn zero() callconv(.c) usize {
        return 0;
    }
    fn row(_: usize, out: *[4]i32) callconv(.c) void {
        out.* = .{ 1, 0, -1, -1 };
    }
    fn rows(out: [*]f64) callconv(.c) void {
        out[0] = x[0] / r_ohm;
        out[1] = 0;
    }
    fn noRows(_: [*]f64) callconv(.c) void {}
    fn noSystf(_: ?*anyopaque, _: ?analog.HostCall, _: ?analog.HostOut) callconv(.c) void {}
    fn outs(_: usize) callconv(.c) u64 {
        return 0;
    }
    fn ac(_: f64, _: [*]f64, _: [*]f64) callconv(.c) bool {
        return false;
    }
    fn bp(_: f64) callconv(.c) f64 {
        return std.math.inf(f64);
    }
    fn node(_: [*]const u8, _: usize) callconv(.c) isize {
        return -1;
    }
    const lib: Lib = .{ .open = open, .solve = solve, .accept = none, .x = xs, .n_u = one, .n_rows = one, .row = row, .rows = rows, .n_shares = zero, .shares = noRows, .systf = noSystf, .n_systf = zero, .systf_outs = outs, .ac = ac, .breakpoint = bp, .node = node };

    /// acbAcceptedPoint: the certificate at each accepted point.
    fn onAccepted(_: *@import("abi.zig").CbData) callconv(.c) c_int {
        var v: @import("abi.zig").AnalogValue = .{ .format = user.vpiRealVal, .real = .{ .real = 0 }, .imaginary = .{ .real = 0 } };
        @import("analog_value.zig").vpi_get_analog_value(Handles.object(pot_q), &v);
        if (v.real.real != x[0]) bad += 1;
        @import("analog_value.zig").vpi_get_analog_value(Handles.object(flow_q), &v);
        if (@abs(v.real.real - x[0] / r_ohm) > 1e-12) bad += 1;
        if (n_accepted < accepted.len) accepted[n_accepted] = session.s.point.t;
        n_accepted += 1;
        return 0;
    }
    /// acbConvergenceTest: rejects the first solution after the initial one, once.
    fn onTest(_: *@import("abi.zig").CbData) callconv(.c) c_int {
        const t = session.s.point.t;
        if (rejected_at != null or t == 0) return 0;
        rejected_at = t;
        return 1;
    }
};

const Table = @import("vpi_table");
const Handles = @import("Handles.zig");

// Oracle: the closed-form RC solution the hand-written library publishes
// (a certificate per accepted point: §11.6.7's potential is the node's
// unknown, the resistor branch's flow is x/R to 1e-12), and §12.31.3's
// "rejection of the analog solution at that time and backup to an earlier
// time": the point accepted after a rejection is earlier than it.
test "§12.10, §12.31.3 run: each accepted point's quantities are the solution's; a rejection backs up" {
    const gpa = std.testing.allocator;
    session.init(gpa);
    var arena_state: std.heap.ArenaAllocator = .init(gpa);
    defer arena_state.deinit();
    var b: Table.Builder = .init(arena_state.allocator());
    const m = try b.row(.{ .vtype = @intCast(user.vpiModule), .class = .none, .scope = .none, .name = try b.str("rc"), .size = 0, .payload = 0 });
    const br = try b.row(.{ .vtype = @intCast(user.vpiBranch), .class = .branch, .scope = m, .name = .empty, .size = 1, .payload = 0 });
    Rc.flow_q = try b.row(.{ .vtype = @intCast(user.vpiQuantity), .class = .quantity, .scope = m, .name = .empty, .size = 1, .payload = 0 });
    Rc.pot_q = try b.row(.{ .vtype = @intCast(user.vpiQuantity), .class = .quantity, .scope = m, .name = .empty, .size = 1, .payload = 0 });
    try b.prop(Rc.flow_q, Table.k.quantity_flow, 1);
    try b.prop(Rc.pot_q, Table.k.quantity_flow, 0);
    try b.edge(br, @intCast(user.vpiFlow), Rc.flow_q);
    _ = try b.branch(.{ .hi = 0, .lo = Table.none, .contrib_pot = Table.none, .contrib_flow = 0, .share = Table.none, .flags = .{} });
    const t = try b.finish(.{ .n_modules = 1, .top = &.{m}, .search_up = true, .analog = true });
    try session.open(gpa, &t);
    defer session.close();
    var bind: Binding = .{};
    defer bind.detach();
    try bind.attach(&Rc.lib, null);
    for ([_]c_int{ user.acbAcceptedPoint, user.acbConvergenceTest }, [_]@import("abi.zig").Routine{ Rc.onAccepted, Rc.onTest }) |reason, f| {
        const d: @import("abi.zig").CbData = .{ .reason = reason, .cb_rtn = f, .obj = null, .time = null, .value = null, .index = 0, .user_data = null };
        try std.testing.expect(@import("callback.zig").vpi_register_cb(&d) != null);
    }
    try run(&bind, .{ .kind = .tran, .start = 0, .stop = 5e-3, .max_step = 1e-4 });
    try std.testing.expectEqual(@as(usize, 0), Rc.bad);
    try std.testing.expect(Rc.n_accepted > 1);
    try std.testing.expect(Rc.rejected_at != null);
    // The point accepted after the rejection is earlier than the rejected one.
    try std.testing.expect(Rc.accepted[0] < Rc.rejected_at.?);
    for (Rc.accepted[1..@min(Rc.n_accepted, Rc.accepted.len)], Rc.accepted[0 .. @min(Rc.n_accepted, Rc.accepted.len) - 1]) |at, before| try std.testing.expect(at > before);
}
