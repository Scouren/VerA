//! Timer controls and an observation time -> the next absolute event
//! deadline, VAMS §5.10.3.3. Device text (`text.timer`), and imported by the
//! mixed coordinator, so both paths count from `start` rather than
//! accumulating periods.
//!
//! Default tolerance decision (issue #136, VAMS-2023 §5.10.3.3): when the
//! call gives a positive finite `time_tol`, that value is used directly. When
//! `time_tol` is omitted or non-positive, the default is tied to the current
//! step (`1e-9 * dt`), floored at `16 * floatEps(f64) * |t|` so a rounding
//! residue in `t_prev + dt` (such as `nextAfter(bp, -inf)`) is caught even
//! when `dt << |t|`, and capped at `0.25 * period` for positive finite
//! `period` so closely spaced periodic grids never coalesce or skip events.
//! The same tolerance governs due (`zTimerDue`), the next deadline at accept
//! (`zTimerNext`), and the OSDI step bound (`lib/osdi_dyn/eval.zig`).
//! Cites: VAMS §5.10.3.3.
//!
//! Contents:
//! - `pub const z_inf: f64`
//! - `pub const z_timer_step_rel: f64`
//! - `pub const z_timer_ulp_mult: f64`
//! - `pub fn zTimerTol(t: f64, dt: f64, period: f64, time_tol: f64) f64`
//! - `pub fn zNextTimer(start: f64, period: f64, t: f64) ?f64`
//! - `pub fn zTimerNext(start: f64, period: f64, t: f64, dt: f64, time_tol: f64) ?f64`
//! - `pub fn zTimerPending(start: f64, period: f64, t: f64, old_start: f64, old_period: f64, pending: f64) f64`
//! - `pub fn zTimerDue(start: f64, period: f64, t: f64, dt: f64, time_tol: f64, old_start: f64, old_period: f64, pending: f64) bool`

const ztm = @import("std");

// ---- device text ----

/// +inf, named once so an emitted timer site does no comptime work for it.
pub const z_inf: f64 = ztm.math.inf(f64);

/// Default timer tolerance relative to the current step (`sim.dt`), issue #136.
pub const z_timer_step_rel: f64 = 1e-9;

/// Default timer tolerance floor in ULPs of `|t|`, so a floating-point
/// rounding residue in `t_prev + dt` is caught even when `dt << |t|`.
pub const z_timer_ulp_mult: f64 = 16.0;

/// Returns the §5.10.3.3 timer deadline tolerance at `(t, dt)`: the explicit
/// positive finite `time_tol` when given, else the step-tied default
/// `max(1e-9 * dt, 16 * eps * |t|)`, capped at `0.25 * period` for a positive
/// finite `period` so closely spaced grids never coalesce or skip a deadline.
pub fn zTimerTol(t: f64, dt: f64, period: f64, time_tol: f64) f64 {
    if (time_tol > 0.0 and ztm.math.isFinite(time_tol)) return time_tol;
    const step = if (dt > 0.0 and ztm.math.isFinite(dt)) z_timer_step_rel * dt else 0.0;
    const ulp = if (ztm.math.isFinite(t)) z_timer_ulp_mult * ztm.math.floatEps(f64) * @abs(t) else 0.0;
    var tol = @max(step, ulp);
    if (period > 0.0 and ztm.math.isFinite(period)) tol = @min(tol, 0.25 * period);
    ztm.debug.assert(tol >= 0.0);
    ztm.debug.assert(ztm.math.isFinite(tol));
    return tol;
}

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

/// Returns the next deadline after accepting `(t, dt)`, strictly past
/// `t + zTimerTol(t, dt, period, time_tol)` so a deadline that fired within
/// tolerance of `t` is never scheduled or fired a second time (#136).
pub fn zTimerNext(start: f64, period: f64, t: f64, dt: f64, time_tol: f64) ?f64 {
    return zNextTimer(start, period, t + zTimerTol(t, dt, period, time_tol));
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

/// Returns whether the timer fires at `(t, dt)` within `zTimerTol` (#136).
/// Enable gates delivery, never the absolute schedule's progress, so this
/// reads the deadline only. A non-finite (`+inf`) pending deadline never fires.
pub fn zTimerDue(start: f64, period: f64, t: f64, dt: f64, time_tol: f64, old_start: f64, old_period: f64, pending: f64) bool {
    const p = zTimerPending(start, period, t, old_start, old_period, pending);
    if (!ztm.math.isFinite(p)) return false;
    return t + zTimerTol(t, dt, period, time_tol) >= p;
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
