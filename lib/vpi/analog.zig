//! The analog point the routines answer for: the analysis running, its
//! time, step and frequency (`session.s.point`), which `Binding` is bound,
//! the analyses a host runs and the library interface it binds
//! (`contract.VpiLib`). The walk that moves the point is `analog_walk.zig`'s.
//! Cites: VAMS-2023 §12.7-§12.9, §12.18, §12.36.
//!
//! Contents:
//! - `pub const Lib`, `pub const HostCall`, `pub const HostOut`
//! - `pub const Kind`, `pub const Analysis`, `pub const Point`, `pub const Error`, `pub const tran_steps_max`
//! - `pub var active: ?*Binding`, `pub var installed: ?*Binding`
//! - `pub fn reset() void`
//! - `pub fn kindOrdinal(k: Kind) u8`
//! - `pub fn bound() ?*Binding`, `pub fn enter(b: *Binding) ?*Binding`, `pub fn leave(b: *Binding, prev: ?*Binding) void`
//! - `pub fn rejectStep() bool`, `pub fn failConverge() bool`
//! - `pub fn setPoint(a: ?Analysis, t: f64, dt: f64, f: f64) void`
//! - `pub fn analysis() ?Analysis`, `pub fn time() f64`, `pub fn acceptedTime() f64`
//! - `pub fn sameTime(a: f64, b: f64) bool`

const std = @import("std");
const assert = std.debug.assert;
const contract = @import("contract");
const session = @import("session.zig");
const Binding = @import("Binding.zig");

/// The library a host binds (`contract.VpiLib`, one exported table).
pub const Lib = contract.VpiLib;
pub const HostCall = contract.vpi_lib.HostCall;
pub const HostOut = contract.vpi_lib.HostOut;

/// `Binding.run`'s failures: `NoLibrary`, not attached; `BackupExhausted`,
/// 60 rejections or re-solves of one step; `Singular`, an AC point whose
/// small-signal system has no solution. A solve that does not converge is
/// no error: `attempt` discards `Lib.solve`'s result.
pub const Error = error{ NoLibrary, BackupExhausted, Singular };

/// The most steps a transient's grid takes (a banner past it is refused).
pub const tran_steps_max = 1 << 24;

/// The binding whose call or walk is running (`enter`), else null.
pub var active: ?*Binding = null;

/// The binding attached to the open table, which the routines answer for
/// outside any call or walk; null when none is.
pub var installed: ?*Binding = null;

/// The analyses a host can run: a DC operating point, a transient, or a
/// small-signal AC sweep around an operating point.
pub const Kind = enum { op, tran, ac };

/// One `analysis` line: §12.18's vpiStartTime/vpiEndTime/vpiTransientMaxStep
/// and vpiStartFrequency/vpiEndFrequency are its fields. An AC sweep takes
/// `points` frequencies, evenly spaced from `fstart` to `fstop`.
pub const Analysis = struct {
    kind: Kind,
    start: f64 = 0,
    stop: f64 = 0,
    max_step: f64 = 0,
    fstart: f64 = 0,
    fstop: f64 = 0,
    points: u32 = 1,
};

/// The point a read answers at (`session.s.point`): the analysis running
/// (null between analyses), the time of the solution attempted or latest
/// accepted, the step reaching it, and the small-signal frequency.
pub const Point = struct {
    current: ?Analysis = null,
    t: f64 = 0,
    dt: f64 = 0,
    freq: f64 = 0,
};

/// `session.close`: the point returns to none.
pub fn reset() void {
    session.s.point = .{};
    @import("analog_call.zig").reset();
    active = null;
    installed = null;
}

/// The device's `AnalysisKind` ordinal of `k`: an operating point is a DC
/// analysis (the library evaluates a transient's first solution as `.ic`
/// itself), an AC sweep's operating point "static" (Table 4-21).
pub fn kindOrdinal(k: Kind) u8 {
    const ord: u8 = switch (k) {
        .op => @backingInt(contract.AnalysisKind.dc),
        .tran => @backingInt(contract.AnalysisKind.tran),
        .ac => @backingInt(contract.AnalysisKind.static),
    };
    assert(ord != @backingInt(contract.AnalysisKind.ic));
    return ord;
}

/// The binding the routines answer for now.
pub fn bound() ?*Binding {
    assert(active == null or active.?.lib != null);
    return active orelse installed;
}

/// Makes `b` the binding the routines answer for and, when it owns a
/// table, that table the open one, until `leave(b, <the result>)`. Entries
/// nest LIFO; entering the binding already entered changes nothing.
pub fn enter(b: *Binding) ?*Binding {
    assert(b.lib != null);
    const prev = active;
    if (prev == b) return prev;
    if (b.own) |t| {
        b.outer = session.s.table;
        session.s.table = t;
    }
    active = b;
    return prev;
}

/// Undoes the `enter(b)` that returned `prev`.
pub fn leave(b: *Binding, prev: ?*Binding) void {
    assert(b.lib != null);
    if (prev == b) return;
    assert(active == b);
    if (b.own != null) session.s.table = b.outer;
    active = prev;
}

/// §12.36 vpiRejectTransientStep: "cause the current analog simulation time
/// point to be rejected". False when no rejectable solution is open.
pub fn rejectStep() bool {
    const b = bound() orelse return false;
    assert(!b.open_step or b.awaiting);
    if (session.s.point.current == null or !b.open_step) return false;
    b.reject_step = true;
    return true;
}

/// §12.36 vpiTransientFailConverge: "cause the current analog simulation to
/// continue iterating for a (valid) solution". False when no solution awaits.
pub fn failConverge() bool {
    const b = bound() orelse return false;
    if (session.s.point.current == null or !b.awaiting) return false;
    b.fail_converge = true;
    return true;
}

/// Sets the point §12.7-§12.9 and §12.18 answer for: analysis `a` (null
/// between analyses), the time `t` of the solution attempted, the step `dt`
/// reaching it and frequency `f` (0 outside an AC sweep's small-signal
/// points). A host that walks its own analysis calls it before each call.
/// Asserts the step is not negative and only an AC analysis has a frequency.
pub fn setPoint(a: ?Analysis, t: f64, dt: f64, f: f64) void {
    assert(dt >= 0);
    assert(f == 0 or a.?.kind == .ac);
    session.s.point = .{ .current = a, .t = t, .dt = dt, .freq = f };
}

/// The analysis running, or null.
pub fn analysis() ?Analysis {
    assert(session.s.point.dt >= 0);
    return session.s.point.current;
}

/// §12.9's value: the attempted solution's time, or the latest accepted.
pub fn time() f64 {
    assert(session.s.point.dt >= 0);
    return session.s.point.t;
}

/// Where acbElapsedTime counts from: "the current solution".
pub fn acceptedTime() f64 {
    const b = bound() orelse return 0;
    if (session.s.point.current == null) return 0;
    return b.t_accepted;
}

/// Two analog instants are one when they differ by rounding only: a grid
/// point is `start + k·step` and need not be bit-equal to a time an
/// application computed another way.
pub fn sameTime(a: f64, b: f64) bool {
    assert(!std.math.isNan(a));
    assert(!std.math.isNan(b));
    return @abs(a - b) <= 1e-12 * @max(1.0, @max(@abs(a), @abs(b))) or @abs(a - b) <= 1e-21;
}

test "sameTime: one instant up to rounding, symmetric, and no wider" {
    try std.testing.expect(sameTime(1, 1 + 1e-13));
    try std.testing.expect(sameTime(1 + 1e-13, 1));
    try std.testing.expect(!sameTime(1, 1 + 1e-11));
    try std.testing.expect(sameTime(0, 1e-13));
    try std.testing.expect(!sameTime(0, 1e-11));
}

test "§12.7-§12.9 setPoint: the point a host set" {
    defer reset();
    setPoint(.{ .kind = .tran, .stop = 5e-3 }, 2e-3, 1e-6, 0);
    try std.testing.expectEqual(@as(f64, 2e-3), time());
    try std.testing.expectEqual(@as(f64, 5e-3), analysis().?.stop);
    setPoint(null, 0, 0, 0);
    try std.testing.expect(analysis() == null);
}
