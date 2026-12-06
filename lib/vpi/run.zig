//! The digital run under VPI: the engine seam (`attach`: `State.vpi` and
//! its watch tables), the time walk with every §12.31.2 time callback
//! delivered (`simulate`), §12.15 vpi_get_time, §12.36 vpi_sim_control
//! (`vera_vpi_control`) and §11.6.25's time queues. A port of old
//! `old-final:src/vpi/run.zig` over `std_sim.State`.
//! Cites: VAMS-2023 §8.5.1, §11.6.25, §12.15, §12.31.2, §12.36; IEEE
//! 1364-2005 §19.8, §26.6.40, §27.33.2, C.7.
//!
//! Contents:
//! - `pub const max_resets: u32`, `pub const Clock`, `pub const Queue`
//! - `pub fn live(index: u32, gen: u32) bool`
//! - `pub fn attach(state: *std_sim.State) std.mem.Allocator.Error!void`
//! - `pub fn detach() void`
//! - `pub fn simulate() std_sim.State.Error!void`
//! - `pub fn now() u64`
//! - `pub fn ticksOf(t: abi.Time, obj: abi.vpiHandle) ?u64`
//! - `pub fn unitsOf(ticks: u64, obj: abi.vpiHandle) f64`
//! - `pub fn timeNow(obj: abi.vpiHandle, t: *abi.Time) void`
//! - `pub fn queueTime(h: abi.vpiHandle) ?u64`
//! - `pub fn nextTime(after: u64, a: Allocator) Allocator.Error!?u64`
//! - `pub fn timeQueues(a: Allocator) Allocator.Error![]abi.vpiHandle`
//! - `pub fn vpi_get_time`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const std_sim = @import("std_sim");
const Table = @import("vpi_table");
const user = @import("vpi_user");
const abi = @import("abi.zig");
const status = @import("status.zig");
const session = @import("session.zig");
const Handles = @import("Handles.zig");
const va = @import("va.zig");
const callback = @import("callback.zig");
const callback_fire = @import("callback_fire.zig");
const value_put = @import("value_put.zig");
const print = @import("print.zig");
const property = @import("property.zig");
const State = std_sim.State;
const Time = abi.Time;

/// §12.36 vpiReset requests one run honours before refusing (neither §12.36
/// nor C.7 bounds them; an application that resets every run never ends).
pub const max_resets: u32 = 1000;

/// The run's control state (`session.s.clock`).
pub const Clock = struct {
    /// The current time in the design's finest ticks.
    now: u64 = 0,
    /// Time `now`'s cbAtStartOfSimTime callbacks have run.
    started: bool = false,
    /// Inside a cbReadOnlySynch callback: no write, no event (§12.31.2).
    read_only: bool = false,
    /// §12.36 vpiReset asked: go on after it (true) or end there.
    reset_request: ?bool = null,
    resets: u32 = 0,
    /// IEEE 1364-2005 §26.6.41 the $timeformat call that ran last, or none.
    active_format: Table.Obj = .none,
};

/// §11.6.25 a time queue: the pending time it stands for.
pub const Queue = struct { time: u64 };

/// Whether row `index` at generation `gen` is a live time queue.
pub fn live(index: u32, gen: u32) bool {
    return queues.get(index, gen) != null;
}

/// Installs the engine seam on `state` (`State.vpi`) and sizes its watch
/// tables; the clock reads the state's time.
pub fn attach(state: *State) Allocator.Error!void {
    assert(session.s.state == state);
    state.vpi = &callback_fire.vtable;
    state.watchInit() catch |e| switch (e) {
        error.OutOfMemory => return error.OutOfMemory,
        error.SimFailed, error.WriteFailed => unreachable, // watchInit only allocates
    };
    callback.rewatch(state);
    session.s.clock.now = state.scheduler.now;
}

/// Removes the seam `attach` installed and every time queue.
pub fn detach() void {
    if (session.s.state) |st| st.vpi = null;
    session.s.clock = .{};
    queues.deinit(session.s.gpa);
    queues = .empty;
    queue_at.clearAndFree(session.s.gpa);
}

/// The current time, in the design's finest ticks.
pub fn now() u64 {
    return session.s.clock.now;
}

/// Runs the attached design between §12.31.4's cbStartOfSimulation and
/// cbEndOfSimulation, honouring §12.36 vpiReset requests.
pub fn simulate() State.Error!void {
    const c = &session.s.clock;
    assert(!c.read_only);
    var st = session.s.state.?;
    callback_fire.startOfSimulation();
    c.started = false;
    while (true) {
        assert(c.resets <= max_resets);
        try timeSteps(st);
        // §12.36 vpiReset, "upon return of user VPI function".
        const go = c.reset_request orelse break;
        c.reset_request = null;
        if (c.resets == max_resets) {
            st.pc = std.math.maxInt(u32); // the design's, not an instruction's
            const e = st.fail(.E1100, "more than {d} vpiReset requests in one run: an application that resets every run never lets it end", .{max_resets});
            callback_fire.runError(e);
            return e;
        }
        c.resets += 1;
        callback_fire.startOfReset();
        st = reset(st) catch |e| {
            callback_fire.runError(e);
            return e;
        };
        value_put.dropScheduled();
        c.now = 0;
        c.started = false;
        callback_fire.endOfReset();
        // C.7: "A value of 0 ... causes interactive mode to be entered after
        // resetting the tool", which a batch run has not: it ends as $stop.
        if (!go) {
            st.scheduler.finish();
            c.reset_request = null;
            break;
        }
    }
    assert(c.reset_request == null);
    callback_fire.endOfSimulation();
}

/// `t` in ticks of the design's finest precision: a vpiSimTime as given, a
/// vpiScaledRealTime in `obj`'s module's time unit (the finest with no
/// object); null with BADTIME recorded for one no tick holds.
pub fn ticksOf(t: Time, obj: abi.vpiHandle) ?u64 {
    if (t.type == user.vpiSimTime) return (@as(u64, t.high) << 32) | t.low;
    if (!std.math.isFinite(t.real) or t.real < 0) {
        status.fail("BADTIME", "{d} is not a time", .{t.real});
        return null;
    }
    if (obj != null) if (scale(obj)) |s| return s.realDelay(t.real) catch {
        status.fail("BADTIME", "{d} cannot be represented in engine ticks", .{t.real});
        return null;
    };
    const ticks = @round(t.real);
    if (ticks >= 18446744073709551616.0) {
        status.fail("BADTIME", "{d} is past the last engine tick", .{t.real});
        return null;
    }
    return @intFromFloat(ticks);
}

/// `ticks` in `obj`'s module's time unit (ticks with no object).
pub fn unitsOf(ticks: u64, obj: abi.vpiHandle) f64 {
    return if (scale(obj)) |s| s.realAt(ticks) else @floatFromInt(ticks);
}

/// The current time into `t` (its `type` kept): ticks in high/low, and in
/// `real` the same time in `obj`'s module's unit (ticks with no object).
pub fn timeNow(obj: abi.vpiHandle, t: *Time) void {
    fillTime(session.s.clock.now, obj, t);
}

/// The time of live time-queue handle `h`, or null.
pub fn queueTime(h: abi.vpiHandle) ?u64 {
    const d = Handles.decode(h) orelse return null;
    if (d.kind != .queue) return null;
    const q = queues.get(d.index, d.gen) orelse return null;
    return q.time;
}

/// The first pending time after `after`: a scheduled event's or a time
/// callback's, or null.
pub fn nextTime(after: u64, a: Allocator) Allocator.Error!?u64 {
    var best = callback_fire.nextDue(after, false);
    if (session.s.state) |st| {
        var pending: std.ArrayList(std_sim.scheduler.Live) = .empty;
        defer pending.deinit(a);
        try st.scheduler.pendingPayloads(a, &pending);
        for (pending.items) |e| {
            if (e.time > after and (best == null or e.time < best.?)) best = e.time;
        }
    }
    assert(best == null or best.? > after);
    return best;
}

/// §11.6.25: one time-queue handle per pending time from now, in time
/// order; the same time is the same handle until `detach`.
pub fn timeQueues(a: Allocator) Allocator.Error![]abi.vpiHandle {
    const gpa = session.s.gpa;
    const clock = session.s.clock.now;
    var times: std.ArrayList(u64) = .empty;
    defer times.deinit(a);
    if (session.s.state) |st| {
        var pending: std.ArrayList(std_sim.scheduler.Live) = .empty;
        defer pending.deinit(a);
        try st.scheduler.pendingPayloads(a, &pending);
        for (pending.items) |e| try times.append(a, e.time);
    }
    try callback_fire.pendingTimes(&times, a, clock);
    std.mem.sort(u64, times.items, {}, std.sort.asc(u64));
    var out: std.ArrayList(abi.vpiHandle) = try .initCapacity(a, times.items.len);
    errdefer out.deinit(a);
    var last: ?u64 = null;
    for (times.items) |t| {
        if (t < clock or (last != null and last.? == t)) continue;
        last = t;
        const gop = try queue_at.getOrPut(gpa, t);
        if (!gop.found_existing) {
            const at = queues.add(gpa, .{ .time = t }) catch {
                _ = queue_at.remove(t);
                return error.OutOfMemory;
            };
            gop.value_ptr.* = Handles.encode(.queue, at.index, at.gen);
        }
        out.appendAssumeCapacity(gop.value_ptr.*);
    }
    return out.toOwnedSlice(a);
}

/// §12.15: the current time, a time queue's time, or §12.9's analog time,
/// in the format `time_p.type` asks.
pub export fn vpi_get_time(obj: abi.vpiHandle, time_p: ?*Time) void {
    if (status.refused("vpi_get_time")) return;
    const t = time_p orelse {
        status.fail("BADTIME", "vpi_get_time: time_p is NULL", .{});
        return;
    };
    if (t.type == user.vpiAnalogTime) {
        t.real = @import("analog_value.zig").vpi_get_analog_time();
        return;
    }
    if (t.type != user.vpiSimTime and t.type != user.vpiScaledRealTime) {
        status.fail("BADTIME", "vpi_get_time: time type {d} is not vpiSimTime, vpiScaledRealTime or vpiAnalogTime", .{t.type});
        return;
    }
    if (obj == null) return fillTime(session.s.clock.now, null, t);
    if (queueTime(obj)) |qt| return fillTime(qt, null, t);
    _ = Handles.asObject(obj) orelse {
        status.fail("BADHANDLE", "vpi_get_time: that handle is not an object", .{});
        return;
    };
    fillTime(session.s.clock.now, obj, t);
}

// ---- private ----

/// The session's time queues, and each pending time's handle.
var queues: Handles.Pool(Queue) = .empty;
var queue_at: std.AutoHashMapUnmanaged(u64, abi.vpiHandle) = .empty;

extern fn vpi_sim_control(operation: c_int, ...) c_int;

/// The time walk: each pending time in order, its start-of-time and delay
/// callbacks, its events to the inactive point a due cbReadWriteSynch asks
/// for, then the read-write and read-only synchs (VAMS §8.5.1).
fn timeSteps(st: *State) State.Error!void {
    const c = &session.s.clock;
    // Passes of the loop at one time: a time callback that registers
    // another at its own time brings the walk back with no event the
    // engine's budget counts, so the passes count against it themselves.
    var passes: u64 = 0;
    var pass_time: ?u64 = null;
    while (st.scheduler.phase != .stopped) {
        assert(passes <= st.budget);
        const ev = st.scheduler.peekTime();
        const due = callback_fire.nextDue(c.now, true);
        const t = earliest(ev, due) orelse break;
        assert(t >= c.now);
        if (pass_time != t) {
            pass_time = t;
            passes = 0;
        }
        passes += 1;
        if (passes > st.budget) {
            st.pc = std.math.maxInt(u32); // the design's, not an instruction's
            const e = st.fail(.E1100, "more than {d} callback passes at time {d}: a time callback that registers another at its own time keeps simulation time from advancing", .{ st.budget, t });
            callback_fire.runError(e);
            return e;
        }
        if (t > c.now) {
            c.now = t;
            st.scheduler.now = t;
            c.started = false;
            callback_fire.fireNext(t);
        }
        callback_fire.fireDue(user.cbAtStartOfSimTime, t);
        c.started = true;
        callback_fire.fireDue(user.cbAfterDelay, t);
        if (st.scheduler.phase == .stopped) break;
        if (callback_fire.isDue(user.cbReadWriteSynch, t)) st.scheduler.sync_at = t;
        _ = std_sim.Interp.runUntil(st, t) catch |e| {
            callback_fire.runError(e);
            return e;
        };
        st.scheduler.sync_at = null;
        const synced = st.scheduler.synced;
        st.scheduler.synced = false;
        if (st.scheduler.phase == .stopped) break;
        if (synced or callback_fire.isDue(user.cbReadWriteSynch, t)) {
            callback_fire.fireDue(user.cbReadWriteSynch, t);
            continue;
        }
        c.read_only = true;
        callback_fire.fireDue(user.cbReadOnlySynch, t);
        c.read_only = false;
    }
}

/// §12.36 vpiReset: a fresh state over the same program in the same
/// storage, the descriptor table and the seam moved to it.
fn reset(st: *State) State.Error!*State {
    const budget = st.budget;
    const io = st.io;
    print.detach(&st.files, st.arena);
    st.* = try State.init(st.arena, st.p, st.out);
    st.budget = budget;
    st.io = io;
    try print.attach(&st.files, st.arena);
    try attach(st);
    return st;
}

fn earliest(a: ?u64, b: ?u64) ?u64 {
    return if (a == null) b else if (b == null) a else @min(a.?, b.?);
}

/// The time scale of `obj`'s module, or null for no object.
fn scale(obj: abi.vpiHandle) ?std_sim.time.Scale {
    const st = session.s.state orelse return null;
    const t = session.s.table.?;
    const o = Handles.asObject(obj) orelse return null;
    const m = if (t.rows.items(.vtype)[@backingInt(o)] == user.vpiModule) o else t.moduleOf(o);
    if (m == .none) return null;
    const s = t.rows.items(.payload)[@backingInt(m)];
    return st.p.times[st.p.scopes[s].time].scale;
}

fn fillTime(ticks: u64, obj: abi.vpiHandle, t: *Time) void {
    t.high = @truncate(ticks >> 32);
    t.low = @truncate(ticks);
    t.real = if (obj != null) if (scale(obj)) |s| s.realAt(ticks) else @floatFromInt(ticks) else @floatFromInt(ticks);
}

/// IEEE 1364-2005 §27.3 vpi_control, from `varargs.c` (`va.zig` reads the
/// operation's arguments).
export fn vera_vpi_control(operation: c_int, ap: *va.List) c_int {
    status.clearError();
    switch (operation) {
        user.vpiFinish, user.vpiStop => {
            _ = va.arg(ap, c_int); // the diagnostic level, as $finish(n) / $stop(n)
            const st = session.s.state orelse {
                status.fail("NORUN", "vpi_sim_control({s}): no simulation is running", .{if (operation == user.vpiStop) "vpiStop" else "vpiFinish"});
                return 0;
            };
            st.scheduler.finish();
            return 1;
        },
        user.vpiSetInteractiveScope => {
            const h = va.arg(ap, ?*anyopaque);
            const o = Handles.asObject(h) orelse {
                status.fail("BADHANDLE", "vpi_sim_control(vpiSetInteractiveScope): the argument is not a handle to an object", .{});
                return 0;
            };
            const t = session.s.table.?;
            const vtype: c_int = t.rows.items(.vtype)[@backingInt(o)];
            const scope = vtype == user.vpiModule or vtype == user.vpiTask or vtype == user.vpiFunction or
                vtype == user.vpiNamedBegin or vtype == user.vpiNamedFork or vtype == user.vpiGenScope;
            if (!scope) {
                var buf: [property.name_buf_len]u8 = undefined;
                status.fail("NOTSCOPE", "vpi_sim_control(vpiSetInteractiveScope): `{s}` is not a scope", .{property.fullName(&buf, t, o)});
                return 0;
            }
            callback_fire.interactiveScopeChange(o);
            return 1;
        },
        user.vpiRejectTransientStep => {
            _ = va.arg(ap, f64); // the current timestep, as vpi_get_analog_delta
            if (@import("analog.zig").rejectStep()) return 1;
            status.fail("NOSTEP", "vpi_sim_control(vpiRejectTransientStep): no analog solution after the first is awaiting acceptance", .{});
            return 0;
        },
        user.vpiTransientFailConverge => {
            if (@import("analog.zig").failConverge()) return 1;
            status.fail("NOSTEP", "vpi_sim_control(vpiTransientFailConverge): no analog solution is awaiting acceptance", .{});
            return 0;
        },
        user.vpiReset => {
            const stop_value = va.arg(ap, c_int);
            _ = va.arg(ap, c_int); // reset_value: $reset_value, which VerA does not have
            _ = va.arg(ap, c_int); // diagnostic_level: VerA prints no reset diagnostics
            const st = session.s.state orelse {
                status.fail("NORUN", "vpi_sim_control(vpiReset): no digital simulation is running", .{});
                return 0;
            };
            session.s.clock.reset_request = stop_value != 0;
            st.scheduler.finish();
            return 1;
        },
        else => {
            status.fail("NOCONTROL", "vpi_sim_control: {d} is not a §12.36 operation", .{operation});
            return 0;
        },
    }
}
