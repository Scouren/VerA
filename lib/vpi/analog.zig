//! The analog point the routines answer for: the analysis running, its
//! time, step and frequency (`session.s.point`), and the analyses a host
//! runs. The walk that moves the point is `analog_walk.zig`'s (V9b).
//! Cites: VAMS-2023 §12.7-§12.9, §12.18.
//!
//! Contents:
//! - `pub const Kind`, `pub const Analysis`, `pub const Point`
//! - `pub fn reset() void`
//! - `pub fn setPoint(a: ?Analysis, t: f64, dt: f64, f: f64) void`
//! - `pub fn analysis() ?Analysis`
//! - `pub fn time() f64`

const std = @import("std");
const assert = std.debug.assert;
const session = @import("session.zig");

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

test "§12.7-§12.9 setPoint: the point a host set" {
    defer reset();
    setPoint(.{ .kind = .tran, .stop = 5e-3 }, 2e-3, 1e-6, 0);
    try std.testing.expectEqual(@as(f64, 2e-3), time());
    try std.testing.expectEqual(@as(f64, 5e-3), analysis().?.stop);
    setPoint(null, 0, 0, 0);
    try std.testing.expect(analysis() == null);
}
