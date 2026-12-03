//! Timer controls and an observation time -> the next absolute event
//! deadline, VAMS §5.10.3.3. Device text (`text.timer`), and imported by the
//! mixed coordinator, so both paths count from `start` rather than
//! accumulating periods.
//! Cites: VAMS §5.10.3.3.
//!
//! Contents:
//! - `pub const z_inf: f64`
//! - `pub fn zNextTimer(start: f64, period: f64, t: f64) ?f64`
//! - `pub fn zTimerTol(host: f64, period: f64, time_tol: f64) f64`
//! - `pub fn zTimerAfter(start: f64, period: f64, t: f64) ?f64`
//! - `pub fn zTimerNext(start: f64, period: f64, t: f64, host: f64, time_tol: f64, judged_start: f64, judged_period: f64, judged: f64) f64`
//! - `pub fn zTimerSlack(next: f64, period: f64, t: f64, time_tol: f64) f64`
//! - `pub fn zTimerPending(start: f64, period: f64, t: f64, old_start: f64, old_period: f64, pending: f64) f64`
//! - `pub fn zTimerDue(start: f64, period: f64, t: f64, host: f64, time_tol: f64, old_start: f64, old_period: f64, pending: f64) bool`

const ztm = @import("std");

// ---- device text ----

/// +inf, named once so an emitted timer site does no comptime work for it.
pub const z_inf: f64 = ztm.math.inf(f64);

/// Returns the first representable event time strictly after `t` on the grid
/// `start + k*period`, k >= 0. A non-positive or non-finite period has only
/// its `start` event. Null when no such time exists: a non-finite `start` or
/// `t`, a spent one-shot, or a grid whose next event overflows to infinity.
pub fn zNextTimer(start: f64, period: f64, t: f64) ?f64 {
    if (!ztm.math.isFinite(start) or !ztm.math.isFinite(t)) return null;
    const next: ?f64 = if (start > t) start else ztmGrid(start, period, t);
    if (next) |n| ztm.debug.assert(n > t);
    if (next) |n| ztm.debug.assert(!ztm.math.isNan(n));
    return next;
}

/// Returns how far short of a deadline a point may land and still be at it
/// (§5.10.3.3, #136): the call's `time_tol` where it is wider than `host`
/// (`contract.timeTol`, the resolution no time_tol can narrow), else `host`.
/// At most a quarter of a positive `period`, so two deadlines are never one.
pub fn zTimerTol(host: f64, period: f64, time_tol: f64) f64 {
    const tol = if (time_tol > host and time_tol < z_inf) time_tol else host;
    return if (period > 0) @min(tol, 0.25 * period) else tol;
}

/// Returns the first event past `t` that is not `t` itself rounded: the
/// smallest tolerance `zTimerDue` fires within is skipped, so a point a few
/// ulps short of a deadline, where it fired, is not told to step to it.
pub fn zTimerAfter(start: f64, period: f64, t: f64) ?f64 {
    return zNextTimer(start, period, t + zTimerTol(16 * ztm.math.floatEps(f64) * @abs(t), period, 0));
}

/// Returns the deadline to keep once the point at `t` is accepted, +inf for
/// none. `judged` is the deadline `zTimerDue` tested at `t`, with the controls
/// it was scheduled from. Not due, it stays while they do: scheduling again
/// from a `t` still short of an event that fired early would repeat it. Due,
/// it is never returned again. New controls then schedule a one-shot exactly
/// (an event body may re-arm it any distance ahead), and a grid past its own
/// rounding, since a new period re-rounds the time that just fired.
pub fn zTimerNext(start: f64, period: f64, t: f64, host: f64, time_tol: f64, judged_start: f64, judged_period: f64, judged: f64) f64 {
    const fired = t + zTimerTol(host, judged_period, time_tol) >= judged;
    if (!fired and start == judged_start and period == judged_period) return judged;
    const after = if (fired) @max(t, judged) else t;
    const next = (if (period > 0) zTimerAfter(start, period, after) else zNextTimer(start, period, after)) orelse z_inf;
    ztm.debug.assert(next > t or t == z_inf);
    return next;
}

/// Returns how far short of `next` the accepted schedule counts as reached
/// for `pendingBreakpoint`: the call's own `time_tol` as `zTimerDue` applies
/// it, or 0 when `next` was armed within it of `t` and must be stepped to.
pub fn zTimerSlack(next: f64, period: f64, t: f64, time_tol: f64) f64 {
    const tol = zTimerTol(0, period, time_tol);
    return if (next > t + tol) tol else 0;
}

/// Returns the deadline after a control change, evaluated before the event
/// condition (§5.10.3.3). Unchanged controls keep `pending`, so a host that
/// steps just past the scheduled event still observes it. Changed controls
/// schedule afresh: now itself when now is on the new grid, never a past
/// one-shot (+inf).
pub fn zTimerPending(start: f64, period: f64, t: f64, old_start: f64, old_period: f64, pending: f64) f64 {
    if (start == old_start and period == old_period) return pending;
    const r: f64 = if (start >= t)
        start
    else if (!(period > 0))
        z_inf
    else
        zNextTimer(start, period, ztm.math.nextAfter(f64, t, -z_inf)) orelse z_inf;
    // A rescheduled deadline is never in the past (NaN compares false).
    ztm.debug.assert(!(r < t));
    return r;
}

/// Returns whether the timer fires at `t`: at its deadline, past it, or short
/// of it within `zTimerTol`. Enable gates delivery, never the absolute
/// schedule's progress, so this reads the deadline only.
pub fn zTimerDue(start: f64, period: f64, t: f64, host: f64, time_tol: f64, old_start: f64, old_period: f64, pending: f64) bool {
    return t + zTimerTol(host, period, time_tol) >= zTimerPending(start, period, t, old_start, old_period, pending);
}

// ---- private ----

/// The grid event after `t` once `start <= t`, both finite.
fn ztmGrid(start: f64, period: f64, t: f64) ?f64 {
    ztm.debug.assert(start <= t);
    ztm.debug.assert(ztm.math.isFinite(t));
    if (!(period > 0.0) or !ztm.math.isFinite(period)) return null;
    var n = @floor((t - start) / period) + 1.0;
    // Repair a division rounded to either side of a firing count.
    if (n > 1.0 and start + (n - 1.0) * period > t) n -= 1.0;
    if (start + n * period <= t) n += 1.0;
    const next = start + n * period;
    if (ztm.math.isFinite(next) and next > t) return next;
    // A tiny period can vanish in the addition or overflow the count; then
    // consecutive f64 times span an event, and the first time past `t` is
    // it. A finite count with an infinite event is finite-time exhaustion.
    if (next <= t or !ztm.math.isFinite(n)) {
        const future = ztm.math.nextAfter(f64, t, z_inf);
        if (ztm.math.isFinite(future)) return future;
    }
    return null;
}
