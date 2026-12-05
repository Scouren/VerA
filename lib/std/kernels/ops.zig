//! The §4.5 analog operators' kernels: the current S-valued input and the
//! operator's accepted state in, its value (with its analytic derivative)
//! out, plus the accepted-step bookkeeping. `idt`, `idtmod`, `slew`,
//! `last_crossing`, `cross` and `transition` (the state is the caller's
//! `Instance` fields), §5.10.3.3 timer deadlines (also the mixed
//! coordinator's, so both count from `start` rather than accumulating
//! periods), and the §4.5.7 `absdelay` history: a fixed ring of accepted
//! (t, v) samples whose storage is the caller's, read, pushed, thinned and
//! reverted here.
//! Cites: VAMS §4.5.4, §4.5.5, §4.5.7, §4.5.8, §4.5.9, §4.5.10, §4.5.15,
//! §5.10.3.1, §5.10.3.3.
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
//! - `pub fn zAbsdelay(comptime S: type, vin: S, ts: []const f64, vs: []const f64, head: u64, now: f64, dt: f64, td: f64) S`
//! - `pub fn zHistAt(ts: []const f64, vs: []const f64, head: u64, t: f64) f64`
//! - `pub fn zHistThin(comptime site: []const u8, ts: []f64, vs: []f64, head: *u64, now: f64, w: f64) void`
//! - `pub fn zhKept(n: usize) usize`
//! - `pub fn zHistRevert(ts: []f64, vs: []f64, head: u64, post: u64, t0: f64, v0: f64, t1: f64, v1: f64) void`
//! - `pub fn zHistPush(ts: []f64, vs: []f64, head: *u64, t: f64, v: f64) void`
//! - `pub fn zIdt(comptime S: type, v: S, acc: f64, dt: f64, ic: f64) S`
//! - `pub fn zIdtHold(comptime S: type, v: S, off: f64, ic: f64, assert_: f64) S`
//! - `pub fn zIdtAcc(v: f64, acc: f64, dt: f64, ic: f64) f64`
//! - `pub fn zIdtmod(comptime S: type, v: S, acc: f64, dt: f64, ic: f64, m: f64, o: f64) S`
//! - `pub fn zWrap(x: f64, modulus: f64, offset: f64) f64`
//! - `pub fn zSlew(comptime S: type, v: S, prev: f64, dt: f64, rise: f64, fall: f64) S`
//! - `pub fn zLastCross(comptime S: type, v: S, prev: f64, t: f64, dt: f64, t_last: f64, crossed: bool) S`
//! - `pub fn zCrossDir(dir: f64, prev: f64, in: f64) bool`
//! - `pub fn zCrossRetry(v0: f64, v1: f64, t: f64, dt: f64, ttol: f64, etol: f64) ?f64`
//! - `pub fn zTransFrac(target: f64, from: f64, t0: f64, t: f64, rise: f64, fall: f64) f64`
//! - `pub fn zTransition(comptime S: type, v: S, from: f64, to: f64, t0: f64, t: f64, dt: f64, rise: f64, fall: f64) S`
//! - `pub fn zTransStep(in: f64, from: *f64, to: *f64, t0: *f64, t: f64, dt: f64, td: f64, rise: f64, fall: f64) void`

const std = @import("std");
const timeTol = @import("contract").timeTol; // Tests only.

/// +inf, named once so an emitted timer site does no comptime work for it.
pub const z_inf: f64 = std.math.inf(f64);

/// A GPU target (`zSpec`'s test): `zHistThin` drops its host-only warning.
const zh_device = switch (@import("builtin").target.cpu.arch) {
    .nvptx64, .amdgcn => true,
    else => false,
};

/// Returns the first representable event time strictly after `t` on the grid
/// `start + k*period`, k >= 0. A non-positive or non-finite period has only
/// its `start` event. Null when no such time exists: a non-finite `start` or
/// `t`, a spent one-shot, or a grid whose next event overflows to infinity.
pub fn zNextTimer(start: f64, period: f64, t: f64) ?f64 {
    if (!std.math.isFinite(start) or !std.math.isFinite(t)) return null;
    const next: ?f64 = if (start > t) start else ztmGrid(start, period, t);
    if (next) |n| std.debug.assert(n > t);
    if (next) |n| std.debug.assert(!std.math.isNan(n));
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
    return zNextTimer(start, period, t + zTimerTol(16 * std.math.floatEps(f64) * @abs(t), period, 0));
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
    std.debug.assert(next > t or t == z_inf);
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
        zNextTimer(start, period, std.math.nextAfter(f64, t, -z_inf)) orelse z_inf;
    // A rescheduled deadline is never in the past (NaN compares false).
    std.debug.assert(!(r < t));
    return r;
}

/// Returns whether the timer fires at `t`: at its deadline, past it, or short
/// of it within `zTimerTol`. Enable gates delivery, never the absolute
/// schedule's progress, so this reads the deadline only.
pub fn zTimerDue(start: f64, period: f64, t: f64, host: f64, time_tol: f64, old_start: f64, old_period: f64, pending: f64) bool {
    return t + zTimerTol(host, period, time_tol) >= zTimerPending(start, period, t, old_start, old_period, pending);
}

/// Returns the delayed value as the residual sees it, Output(t) = Input(t - td)
/// (§4.5.7). A static analysis (`dt <= 0`) and an empty ring pass `vin`
/// through, derivative and all ("no state history prior to time t == 0",
/// §4.5.15). A lookback past the newest sample interpolates between it and
/// `vin`, which keeps the output continuous and carries the f·∂vin
/// derivative the td -> 0 limit needs; inside the history the value is a
/// constant (derivative 0), the companion model of a transport delay.
/// Asserts that `ts` and `vs` are one non-empty ring.
pub fn zAbsdelay(comptime S: type, vin: S, ts: []const f64, vs: []const f64, head: u64, now: f64, dt: f64, td: f64) S {
    std.debug.assert(ts.len == vs.len);
    std.debug.assert(ts.len > 0);
    if (dt <= 0.0) return vin;
    if (head == 0) return vin;
    const t = now - td;
    const newest: usize = @intCast((head + ts.len - 1) % ts.len);
    if (t > ts[newest]) {
        const span = now - ts[newest];
        if (span <= 0.0) return vin;
        // The f <= 1 clamp covers a run-time negative td, which lowering
        // rejects where it can fold.
        const f = @min((t - ts[newest]) / span, 1.0);
        return vin.scale(f).addC(vs[newest] * (1.0 - f));
    }
    return S.con(zHistAt(ts, vs, head, t));
}

/// Returns the ring's linear interpolation at `t`. `head` is the total count
/// of accepted samples, not a wrapped index: slot `head % n`. A `t` at or
/// before the oldest held sample reads that sample, which is Input(0) before
/// history began (§4.5.15's max(t - td, 0)) and the window's edge once a full
/// ring has forgotten older samples. Between samples the bracket is the
/// newest interval holding `t`. O(log n).
/// Asserts that `ts` and `vs` are one non-empty ring.
pub fn zHistAt(ts: []const f64, vs: []const f64, head: u64, t: f64) f64 {
    std.debug.assert(ts.len == vs.len);
    std.debug.assert(ts.len > 0);
    const n = ts.len;
    const oldest: usize = if (head > n) @intCast(head % n) else 0;
    if (t <= ts[oldest]) return vs[oldest];
    // Callers handle t > newest (`zAbsdelay`), so t <= ts[newest] here.
    const count: usize = @intCast(@min(head, n));
    if (count < 2) return vs[oldest]; // only a NaN t gets here
    // Binary search in age order (c = 0 the oldest live sample): `lo` ends
    // at the newest sample at or before t.
    var lo: usize = 0;
    var hi: usize = count;
    var probes: u32 = 0;
    while (hi - lo > 1) : (probes += 1) {
        std.debug.assert(probes < 64);
        const mid = lo + (hi - lo) / 2;
        if (ts[zhSlot(oldest + mid, n)] <= t) lo = mid else hi = mid;
    }
    const c = @min(lo + 1, count - 1);
    std.debug.assert(c >= 1);
    const older = zhSlot(oldest + c - 1, n);
    const newer = zhSlot(oldest + c, n);
    const span = ts[newer] - ts[older];
    if (span <= 0.0) return vs[newer];
    const f = (t - ts[older]) / span;
    return vs[older] + (vs[newer] - vs[older]) * f;
}

/// Keeps a full ring's window `w` (maxdelay, or td) before `updateState`
/// pushes the sample at `now`. A plain ring overwrites its oldest sample;
/// that is safe once the sample after it is at or before `now - w`, and then
/// this does nothing. Otherwise the ring is thinned: the older half keeps
/// every other sample (the oldest first), the newer half stays whole, the
/// ring is relaid oldest-first and `head` becomes its count, so the next
/// n/4 pushes overwrite nothing a lookback reads. The dropped samples stay
/// past the live ones until a push overwrites them, which is what lets
/// `zHistRevert` undo a thinning push. W1051 prints once per `site` on a
/// host; a GPU kernel has no stderr, so it thins silently.
/// Asserts that `ts` and `vs` are one ring.
pub fn zHistThin(comptime site: []const u8, ts: []f64, vs: []f64, head: *u64, now: f64, w: f64) void {
    std.debug.assert(ts.len == vs.len);
    const n = ts.len;
    // Below 8 samples a thinned ring would keep n - 1 and a revert could not
    // tell its push from a plain one; every device ring holds at least 1024.
    if (head.* < n or n < 8) return;
    const o: usize = @intCast(head.* % n);
    if (!(ts[(o + 1) % n] > now - w)) return;
    zhThin(ts, vs, o);
    head.* = zhKept(n);
    std.debug.assert(head.* < n);
    if (comptime zh_device) return;
    const Once = struct {
        const name = site;
        var warned = false;
    };
    if (Once.warned) return;
    Once.warned = true;
    var gap: f64 = 0.0;
    for (1..@as(usize, @intCast(head.*))) |i| gap = @max(gap, ts[i] - ts[i - 1]);
    zhWarn(site, n, w, gap);
}

/// Writes W1051 to stderr with one `write`: `std.debug.print` would link
/// `std.Io`'s stderr lock and writer into every absdelay device (the
/// library 351 KB, the build 2.1 s; research/plan/codegen-perf.md F9).
noinline fn zhWarn(comptime site: []const u8, n: usize, w: f64, gap: f64) void {
    @branchHint(.cold);
    var buf: [zh_warn_len + site.len]u8 = undefined;
    const text = zhWarnText(&buf, site, n, w, gap);
    // ponytail: Windows links no libc, so it keeps std's printer there.
    if (!@import("builtin").link_libc) return std.debug.print("{s}", .{text});
    _ = std.c.write(2, text.ptr, text.len); // os: only where libc is linked (the line above returns otherwise); a warning has no one to report a short write to
}

/// The bytes of W1051 but `site`: the fixed text, a `usize`'s 20 digits
/// and two f64s, each in the buffer `std.fmt.float.render` asserts.
const zh_warn_len = 160 + 20 + 2 * std.fmt.float.min_buffer_size;

/// W1051 as `std.debug.print`'s `{s} {d} {e} {e}` spells it, into `buf`.
/// Asserts `buf` holds `zh_warn_len + site.len` bytes.
fn zhWarnText(buf: []u8, comptime site: []const u8, n: usize, w: f64, gap: f64) []const u8 {
    std.debug.assert(buf.len >= zh_warn_len + site.len);
    const parts = [_][]const u8{
        "warning[W1051]: absdelay `" ++ site ++ "`: its ",
        "-sample history filled inside its ",
        " s window; older samples are now ",
        " s apart; see `vera --explain W1051`\n",
    };
    comptime var fixed: usize = 0;
    inline for (parts) |p| fixed += p.len;
    comptime std.debug.assert(fixed - site.len <= 160);
    var at: usize = 0;
    for (parts, 0..) |p, k| {
        @memcpy(buf[at..][0..p.len], p);
        at += p.len;
        at += switch (k) {
            0 => std.fmt.printInt(buf[at..], n, 10, .lower, .{}),
            1 => zhSci(buf[at..], w),
            2 => zhSci(buf[at..], gap),
            else => 0,
        };
    }
    std.debug.assert(at <= buf.len);
    return buf[0..at];
}

/// `v` as `{e}` prints it into `buf`; its length.
fn zhSci(buf: []u8, v: f64) usize {
    const t = std.fmt.float.render(buf[0..std.fmt.float.min_buffer_size], v, .{ .mode = .scientific }) catch unreachable; // Scientific fits `min_buffer_size`.
    return t.len;
}

test "W1051's text is the bytes std.debug.print's format gave it" {
    // Oracle: the format string the kernel printed through before (std's
    // `Writer.print`), at the values a thinning reports and the edges.
    const site = "top.top__analog_op__absdelay";
    const cases = [_]struct { usize, f64, f64 }{
        .{ 1024, 1e-3, 2.5e-9 },
        .{ 8, 0, 0 },
        .{ std.math.maxInt(usize), -std.math.floatMax(f64), std.math.floatTrueMin(f64) },
        .{ 4096, std.math.inf(f64), std.math.nan(f64) },
        .{ 1023, 1.0 / 3.0, 123456.789e-300 },
    };
    for (cases) |c| {
        var want: [zh_warn_len + site.len]u8 = undefined;
        const w = try std.fmt.bufPrint(&want, "warning[W1051]: absdelay `{s}`: its {d}-sample history filled inside its {e} s window; " ++
            "older samples are now {e} s apart; see `vera --explain W1051`\n", .{ site, c[0], c[1], c[2] });
        var got: [zh_warn_len + site.len]u8 = undefined;
        try std.testing.expectEqualStrings(w, zhWarnText(&got, site, c[0], c[1], c[2]));
    }
}

/// Returns how many samples a thinned ring of `n` keeps: every other one of
/// the older half `n / 2` (the first included), and all of the newer half.
pub fn zhKept(n: usize) usize {
    const k = (n / 2 + 1) / 2 + (n - n / 2);
    std.debug.assert(k <= n);
    std.debug.assert(k >= n / 2);
    return k;
}

/// Undoes the push since the last commit (`stateCtl(.revert)`). `head` is the
/// committed count, `post` the count the push left. A plain push overwrote
/// slot `head % n`, whose sample the commit kept in (`t0`, `v0`). A thinning
/// push (`post < head`) overwrote the ring's first dropped sample, kept in
/// (`t1`, `v1`); it goes back and the thinning is undone.
/// Asserts that `ts` and `vs` are one non-empty ring.
pub fn zHistRevert(ts: []f64, vs: []f64, head: u64, post: u64, t0: f64, v0: f64, t1: f64, v1: f64) void {
    std.debug.assert(ts.len == vs.len);
    std.debug.assert(ts.len > 0);
    const n = ts.len;
    const at: usize = @intCast(head % n);
    if (post >= head) {
        ts[at] = t0;
        vs[at] = v0;
        return;
    }
    // Only a thinning push lowers the count, and only a full ring thins.
    std.debug.assert(head >= n);
    const k = zhKept(n);
    ts[k] = t1;
    vs[k] = v1;
    zhUnthin(ts, vs, at);
}

/// Records the accepted sample (`t`, `v`) in slot `head % n`, overwriting
/// the oldest once the ring is full, and counts it in `head`, which as a
/// u64 of accepted steps never wraps.
/// Asserts that `ts` and `vs` are one non-empty ring.
pub fn zHistPush(ts: []f64, vs: []f64, head: *u64, t: f64, v: f64) void {
    std.debug.assert(ts.len == vs.len);
    std.debug.assert(ts.len > 0);
    const at: usize = @intCast(head.* % ts.len);
    ts[at] = t;
    vs[at] = v;
    head.* += 1;
}

/// §4.5.4 `idt`: the accepted integral plus this step's rectangle. A static
/// analysis returns the initial condition, the DC value §4.5.4 gives it.
pub fn zIdt(comptime S: type, v: S, acc: f64, dt: f64, ic: f64) S {
    if (dt <= 0.0) return S.con(ic);
    return v.scale(dt).addC(acc);
}

/// §4.5.4 `idt` with an assert argument: "idt() returns the initial
/// conditions ... whenever assert is nonzero".
pub fn zIdtHold(comptime S: type, v: S, off: f64, ic: f64, assert_: f64) S {
    if (assert_ != 0.0) return S.con(ic);
    return v.addC(-off);
}

/// `zIdt` on the accepted solution, where no derivative is wanted.
pub fn zIdtAcc(v: f64, acc: f64, dt: f64, ic: f64) f64 {
    if (dt <= 0.0) return ic;
    return acc + v * dt;
}

/// §4.5.5 `idtmod`: `zIdt` wrapped into [o, o + m). The wrap subtracts a
/// piecewise-constant multiple of the modulus, so the wrapped integral's
/// derivative is the raw one's.
pub fn zIdtmod(comptime S: type, v: S, acc: f64, dt: f64, ic: f64, m: f64, o: f64) S {
    const raw = zIdt(S, v, acc, dt, ic);
    if (!(m > 0.0)) return raw;
    return raw.addC(-m * @floor((raw.val() - o) / m));
}

/// §4.5.5 the `idtmod` wrap of an accepted value.
pub fn zWrap(x: f64, modulus: f64, offset: f64) f64 {
    if (!(modulus > 0.0)) return x;
    return x - modulus * @floor((x - offset) / modulus);
}

/// §4.5.9 `slew`: the input, clamped to the rates `rise` and `fall` allow
/// from the previous accepted output. A static analysis passes it through.
pub fn zSlew(comptime S: type, v: S, prev: f64, dt: f64, rise: f64, fall: f64) S {
    if (dt <= 0.0) return v;
    return v.minC(prev + rise * dt).maxC(prev - fall * dt);
}

/// §4.5.10 `last_crossing` at the point being evaluated: where the input
/// `crossed` since the last accepted point, `Gen.lastCrossTime`'s
/// interpolation in the same operation order (so the latch reads the same
/// bits), whose zero moves with `v` and so carries `v`'s derivative;
/// otherwise the latched `t_last`, a constant.
pub fn zLastCross(comptime S: type, v: S, prev: f64, t: f64, dt: f64, t_last: f64, crossed: bool) S {
    if (!crossed) return S.con(t_last);
    return S.con(prev).div(S.con(prev).sub(v)).scale(dt).addC(t - dt);
}

/// §5.10.3.1/§4.5.10 the crossing test for a direction that is a parameter
/// (so codegen cannot pick the comparison at emit time): +1 rising only, -1
/// falling only, 0 either, any other value disables `cross()`. The exact
/// decode `Gen.crossTest` applies to a folded direction, so overriding the
/// parameter to its default's value changes nothing.
pub fn zCrossDir(dir: f64, prev: f64, in: f64) bool {
    if (dir == 1.0) return prev <= 0.0 and in > 0.0;
    if (dir == -1.0) return prev >= 0.0 and in < 0.0;
    if (dir != 0.0) return false;
    return (prev <= 0.0 and in > 0.0) or (prev >= 0.0 and in < 0.0);
}

/// §5.10.3.1 "the event shall occur after the threshold crossing, and while
/// the signal remains in the box defined by actual crossing and expr_tol and
/// time_tol": for a crossing found in the step ending at `t`, null when `t`
/// is inside that box, else a time inside it just past the crossing (the
/// zero of the line through (`t - dt`, `v0`) and (`t`, `v1`), as
/// `Gen.lastCrossTime` has it). A zero tolerance is the tool's (VD-066: the
/// grid), so it does not bound the box.
pub fn zCrossRetry(v0: f64, v1: f64, t: f64, dt: f64, ttol: f64, etol: f64) ?f64 {
    const tc = (t - dt) + v0 / (v0 - v1) * dt;
    const late = (ttol > 0.0 and t - tc > ttol) or (etol > 0.0 and @abs(v1) > etol);
    if (!late) return null;
    var d = if (ttol > 0.0) ttol else t - tc;
    if (etol > 0.0) d = @min(d, etol * dt / @abs(v1 - v0));
    return tc + d / 2.0;
}

/// §4.5.8 the fraction of the current excursion the ramp has traversed:
/// "transition() forces all positive transitions of expr to occur over
/// rise_time and all negative transitions to occur in fall_time", piecewise
/// linear, so (t - t0)/tt clamped into [0, 1] with tt picked by the
/// excursion's direction. A zero transition time is §4.5.8's degenerate
/// case, left to the simulator: an instantaneous edge, fraction 1.
pub fn zTransFrac(target: f64, from: f64, t0: f64, t: f64, rise: f64, fall: f64) f64 {
    const tt = if (target >= from) rise else fall;
    if (!(tt > 0.0)) return 1.0;
    const f = @min(@max((t - t0) / tt, 0.0), 1.0);
    std.debug.assert(f >= 0.0);
    std.debug.assert(f <= 1.0);
    return f;
}

/// §4.5.8 `transition`. A static analysis passes the input through ("In DC
/// analysis, transition() passes the value of the expr directly to its
/// output"). In a transient the output is a function of the input's past
/// alone: the excursion in flight was armed by the accepted step that saw
/// the input change, so it ramps from `from` to `to`, never to the current
/// input (which would arm every ramp one accepted step early).
pub fn zTransition(comptime S: type, v: S, from: f64, to: f64, t0: f64, t: f64, dt: f64, rise: f64, fall: f64) S {
    if (dt <= 0.0) return v;
    return S.con(from + (to - from) * zTransFrac(to, from, t0, t, rise, fall));
}

/// §4.5.8 accepted-step bookkeeping: "a transition is created when the input
/// expression changes, and at this point it uses the value of td,
/// rise_time, fall_time and time_tol to determine the new pending transition
/// operator". `to` is the armed destination and so the last accepted input,
/// which makes `in != to` that sentence's test. An unchanged input leaves the
/// excursion alone: re-arming the origin every step would shrink the
/// remaining distance by a constant factor, an exponential wearing a ramp's
/// coefficients. On return `to` holds `in`.
pub fn zTransStep(in: f64, from: *f64, to: *f64, t0: *f64, t: f64, dt: f64, td: f64, rise: f64, fall: f64) void {
    defer std.debug.assert(to.* == in or in != in);
    if (dt <= 0.0) { // the DC point: the output is the input
        from.* = in;
        to.* = in;
        t0.* = t;
        return;
    }
    if (in == to.*) return;
    // "td models transport delay": the ramp begins td after the change, from
    // where the old trajectory will be at t + td.
    const te = t + td;
    const f = zTransFrac(to.*, from.*, t0.*, te, rise, fall);
    const vi = from.* + (to.* - from.*) * f;
    // §4.5.8's four interruption paragraphs (Figures 4-7 to 4-12): a change
    // inside the active region is "not ... a new transition, but rather a
    // readjustment" whose slope uses "either the original transition's
    // origin or destination as the new origin". The reference is the
    // destination when the new direction opposes the original and the origin
    // when it agrees:
    //   rising,  v3 < vi -> opposes -> (v3-v2)/tf3    rising,  v3 > vi -> (v3-v1)/tr3
    //   falling, v3 > vi -> opposes -> (v3-v2)/tr3    falling, v3 < vi -> (v3-v1)/tf3
    // "applied from the point of interruption (ti,vi)", spelled as the
    // shifted origin (t4,v4): v4 the reference level, t4 where the slope line
    // through (te,vi) reaches it; zTransFrac then finds the arrival t3.
    // Outside the active region it is a new transition from where the
    // output is.
    if (f < 1.0 and in != vi) {
        const tt3 = if (in > vi) rise else fall;
        const vref = if ((in > vi) != (to.* > from.*)) to.* else from.*;
        const slope = if (tt3 > 0.0) (in - vref) / tt3 else 0.0;
        if (slope != 0.0) {
            from.* = vref;
            to.* = in;
            t0.* = te + (vref - vi) / slope;
            return;
        }
    }
    from.* = vi;
    to.* = in;
    t0.* = te;
}

// ---- private ----

/// The grid event after `t` once `start <= t`, both finite.
fn ztmGrid(start: f64, period: f64, t: f64) ?f64 {
    std.debug.assert(start <= t);
    std.debug.assert(std.math.isFinite(t));
    if (!(period > 0.0) or !std.math.isFinite(period)) return null;
    var n = @floor((t - start) / period) + 1.0;
    // Repair a division rounded to either side of a firing count.
    if (n > 1.0 and start + (n - 1.0) * period > t) n -= 1.0;
    if (start + n * period <= t) n += 1.0;
    const next = start + n * period;
    if (std.math.isFinite(next) and next > t) return next;
    // A tiny period can vanish in the addition or overflow the count; then
    // consecutive f64 times span an event, and the first time past `t` is
    // it. A finite count with an infinite event is finite-time exhaustion.
    if (next <= t or !std.math.isFinite(n)) {
        const future = std.math.nextAfter(f64, t, z_inf);
        if (std.math.isFinite(future)) return future;
    }
    return null;
}

/// Ring slot of age-order position `i` past the oldest, for `i < 2n`: a
/// subtraction, where `%` is a division per probe of `zHistAt`'s search.
fn zhSlot(i: usize, n: usize) usize {
    std.debug.assert(i < 2 * n);
    const s = i - n * @intFromBool(i >= n);
    std.debug.assert(s < n);
    return s;
}

/// The thinning permutation of a full ring whose oldest sample is at slot
/// `o`: oldest-first, then the older half's even samples, the newer half
/// and the older half's odd samples. In place, by rotations: a bottom-up
/// merge moves each block's odd samples past the next block's even ones.
fn zhThin(ts: []f64, vs: []f64, o: usize) void {
    const n = ts.len;
    std.debug.assert(n >= 8);
    std.debug.assert(o < n);
    const h = n / 2;
    zhRot(ts, vs, 0, n, o);
    var b: usize = 2;
    while (b < h) : (b *= 2) {
        var s: usize = 0;
        while (s + b < h) : (s += 2 * b) {
            const r = @min(b, h - s - b);
            zhRot(ts, vs, s + b / 2, b / 2 + (r + 1) / 2, b / 2);
        }
    }
    zhRot(ts, vs, (h + 1) / 2, n - (h + 1) / 2, h / 2);
}

/// `zhThin` undone: the same rotations, reversed, in reverse order.
fn zhUnthin(ts: []f64, vs: []f64, o: usize) void {
    const n = ts.len;
    std.debug.assert(n >= 8);
    std.debug.assert(o < n);
    const h = n / 2;
    const ce = (h + 1) / 2;
    zhRot(ts, vs, ce, n - ce, (n - ce) - h / 2);
    var b: usize = 2;
    while (b * 2 < h) b *= 2;
    while (b >= 2) : (b /= 2) {
        if (b >= h) continue;
        var s: usize = 0;
        while (s + b < h) : (s += 2 * b) {
            const r = @min(b, h - s - b);
            zhRot(ts, vs, s + b / 2, b / 2 + (r + 1) / 2, (r + 1) / 2);
        }
    }
    zhRot(ts, vs, 0, n, (n - o) % n);
}

/// Rotates `ts[a..][0..len]` and `vs` alike left by `by`.
fn zhRot(ts: []f64, vs: []f64, a: usize, len: usize, by: usize) void {
    std.debug.assert(a + len <= ts.len);
    std.debug.assert(by <= len);
    std.mem.rotate(f64, ts[a..][0..len], by);
    std.mem.rotate(f64, vs[a..][0..len], by);
}

/// A `timer()` site as an emitted device keeps it: judged in `eval`, then
/// scheduled in `updateState`.
const TimerSite = struct {
    start: f64 = std.math.nan(f64),
    per: f64 = std.math.nan(f64),
    next: f64 = 0,
    t: f64 = 0,

    /// Accepts the point at `t`; whether the event fired there.
    fn accept(s: *TimerSite, start: f64, per: f64, time_tol: f64, t: f64) bool {
        const host = timeTol(t, t - s.t);
        const fired = zTimerDue(start, per, t, host, time_tol, s.start, s.per, s.next);
        const judged = zTimerPending(start, per, t, s.start, s.per, s.next);
        s.* = .{ .start = start, .per = per, .next = zTimerNext(start, per, t, host, time_tol, start, per, judged), .t = t };
        return fired;
    }
};

/// `x` moved by `k` ulps.
fn ulpsFrom(x: f64, k: i32) f64 {
    var v = x;
    const to: f64 = if (k < 0) -std.math.inf(f64) else std.math.inf(f64);
    for (0..@abs(k)) |_| v = std.math.nextAfter(f64, v, to);
    return v;
}

test "§5.10.3.3 timer: random steps landing within ulps of each deadline fire it once, on the first point at it (#136)" {
    // Oracle: the ideal grid start + j*period in f128, and the generator's own
    // knowledge of which point is the first at deadline j. Between deadlines
    // it places points that are not at one; around each it places one to four
    // points, a repeated time (dt = 0) among them, and only the first fires.
    const Grid = struct { start: f64, per: f64, tol: f64 = 0, n: usize = 200 };
    const grids = [_]Grid{
        .{ .start = 0, .per = 1e-9 },
        .{ .start = 0, .per = 3e-9 },
        .{ .start = 2e-6, .per = 1e-3 },
        .{ .start = 1.25e-9, .per = 0, .n = 1 },
        .{ .start = 5, .per = -1, .n = 1 },
        .{ .start = 1, .per = 1e-6 },
        // Large absolute times: the step is short against the rounding of t.
        .{ .start = 1e6, .per = 1e-6 },
        .{ .start = 1e9, .per = 1e-3 },
        // A period near the rounding: 1024 ulps of t.
        .{ .start = 1, .per = 0x1p-42 },
        // The call's own tolerance: inside the period, finer than the
        // rounding of t, and wider than the period (a quarter of it counts).
        .{ .start = 0, .per = 1e-9, .tol = 1e-12 },
        .{ .start = 1e6, .per = 1e-3, .tol = 1e-12 },
        .{ .start = 0, .per = 1e-9, .tol = 1e-6 },
        .{ .start = 5, .per = 0, .tol = 1e-3, .n = 1 },
    };
    var prng: std.Random.DefaultPrng = .init(136);
    const rand = prng.random();
    for (grids) |g| for (0..20) |_| {
        var s: TimerSite = .{};
        var fires: usize = 0;
        // The operating point, at t = 0 and dt = 0.
        fires += @intFromBool(s.accept(g.start, g.per, g.tol, 0));
        try std.testing.expectEqual(@intFromBool(g.start == 0), fires);
        const span = if (g.per > 0) g.per else g.start;
        for (@intFromBool(g.start == 0)..g.n) |j| {
            const d: f64 = @floatCast(@as(f128, g.start) + @as(f128, @floatFromInt(j)) * @max(g.per, 0));
            // Up to three points well short of it: past the last one's
            // surroundings (0.1) and outside a quarter period (0.7).
            const lo = d - 0.9 * span;
            for (0..rand.uintLessThan(usize, 4)) |_| {
                const t = lo + rand.float(f64) * 0.6 * span;
                if (t <= s.t) continue;
                try std.testing.expect(!s.accept(g.start, g.per, g.tol, t));
            }
            // The first point at it, up to 12 ulps either side or inside the
            // call's tolerance.
            const own = if (g.per > 0) @min(g.tol, 0.25 * g.per) else g.tol;
            const first = if (own > timeTol(d, 0) and rand.boolean())
                d - 0.99 * rand.float(f64) * own
            else
                ulpsFrom(d, rand.intRangeAtMost(i32, -12, 12));
            try std.testing.expect(first > s.t);
            try std.testing.expect(s.accept(g.start, g.per, g.tol, first));
            fires += 1;
            // More points at it: the same time, then on to 12 ulps past it,
            // some of them between an early first point and the deadline.
            var at = first;
            for (0..rand.uintLessThan(usize, 4)) |_| {
                try std.testing.expect(!s.accept(g.start, g.per, g.tol, at));
                at = @max(at, if (rand.boolean()) at + rand.float(f64) * (d - at) else ulpsFrom(d, rand.intRangeAtMost(i32, -12, 12)));
            }
        }
        try std.testing.expectEqual(g.n, fires);
    };
}

test "§5.10.3.3 timer: what is armed and what is reported at a deadline (#136)" {
    const inf = std.math.inf(f64);
    const short = ulpsFrom(5, -3);
    const host = timeTol(short, 1);
    // A fired one-shot is spent though the point is short of it; one its body
    // re-arms is kept exactly, even nearer than the step's tolerance.
    try std.testing.expectEqual(inf, zTimerNext(5, 0, short, host, 0, 5, 0, 5));
    try std.testing.expectEqual(5 + 2e-10, zTimerNext(5 + 2e-10, 0, short, host, 0, 5, 0, 5));
    // A body's new period re-rounds the time that just fired: not again.
    try std.testing.expect(3 * (0.1 + 0.2) > 0.9);
    const p = 0.1 + 0.2;
    try std.testing.expectEqual(4 * p, zTimerNext(0, p, 0.9, 0, 0, 0, 0.9, 0.9));
    // The static schedule of a point that fired short goes past it too.
    try std.testing.expectEqual(@as(?f64, 10), zTimerAfter(0, 5, short));
    try std.testing.expectEqual(@as(?f64, null), zTimerAfter(5, 0, short));
    // The call's time_tol counts as reached, unless the deadline was armed
    // inside it and a host has yet to step there.
    try std.testing.expectEqual(1e-3, zTimerSlack(5, 0, 1, 1e-3));
    try std.testing.expectEqual(0, zTimerSlack(5, 0, 5 - 1e-4, 1e-3));
    try std.testing.expectEqual(0, zTimerSlack(5, 0, 1, 0));
}
