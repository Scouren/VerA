//! Callback dispatch: an occurrence (an action or feature reason, a time, a
//! value change, a statement, an override) -> each live registered callback
//! for it, called with a fresh `CbData`, in registration order; and the
//! engine seam (`vtable`, `State.Vpi`) through which the run reports value
//! changes, statements, finished overrides, timing-check violations and
//! surviving run-time errors. A callback registered during a dispatch waits
//! for the next occurrence; one removed during it does not fire. A port of
//! old `old-final:src/vpi/callback_fire.zig`; the analog reasons are V9b's.
//! Cites: VAMS-2023 §12.31.1-§12.31.4; IEEE 1364-2005 §26.6.40, §27.33.
//!
//! Contents:
//! - `pub const vtable: std_sim.State.Vpi`
//! - `pub fn fireAll(reason: c_int) void`
//! - `pub fn endOfCompile() void`, `startOfSimulation`, `endOfSimulation`, `startOfReset`, `endOfReset`
//! - `pub fn interactiveScopeChange(scope: Table.Obj) void`
//! - `pub fn runError(e: anyerror) void`
//! - `pub fn pliError() void`
//! - `pub fn nextDue(after: u64, inclusive: bool) ?u64`
//! - `pub fn pendingTimes(out: *std.ArrayList(u64), a: Allocator, now: u64) Allocator.Error!void`
//! - `pub fn isDue(reason: c_int, now: u64) bool`
//! - `pub fn fireDue(reason: c_int, now: u64) void`
//! - `pub fn fireNext(now: u64) void`
//! - `pub fn fireSlot(slot: u32) void`
//! - `pub fn fireOverride(reason: c_int, o: Table.Obj) void`
//! - `pub fn fireAnalog(reason: c_int) void`, `pub fn convergenceRejected() bool`, `pub fn fireTimed(t: f64) void`, `pub fn nextForced(after: f64, until: f64) ?f64`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const std_sim = @import("std_sim");
const Table = @import("vpi_table");
const user = @import("vpi_user");
const abi = @import("abi.zig");
const session = @import("session.zig");
const status = @import("status.zig");
const Handles = @import("Handles.zig");
const callback = @import("callback.zig");
const systf = @import("systf.zig");
const run = @import("run.zig");
const analog = @import("analog.zig");
const value = @import("value.zig");
const property = @import("property.zig");
const State = std_sim.State;
const CbData = abi.CbData;
const Obj = Table.Obj;

/// The engine seam `run.attach` installs.
pub const vtable: State.Vpi = .{
    .ctx = @ptrCast(&session.s),
    .changed = onChanged,
    .stmt = onStmt,
    .done = onDone,
    .tchk = onTchk,
    .err = onRunError,
    .systf = onSystf,
};

/// Calls every live callback of `reason` registered before this dispatch
/// began, then sweeps the removed ones.
pub fn fireAll(reason: c_int) void {
    fireWhere(reason, .none, struct {
        fn any(_: callback.Cb) bool {
            return true;
        }
    }.any);
}

/// §12.31.4 cbEndOfCompile, after the registered systfs' compiletf at each
/// call site (§12.32.1).
pub fn endOfCompile() void {
    assert(session.s.cbs.depth == 0);
    systf.buildCalls();
    fireAll(user.cbEndOfCompile);
}

/// §12.31.4 cbStartOfSimulation.
pub fn startOfSimulation() void {
    fireAll(user.cbStartOfSimulation);
}

/// §12.31.4 cbEndOfSimulation.
pub fn endOfSimulation() void {
    fireAll(user.cbEndOfSimulation);
}

/// IEEE 1364-2005 §27.33.3 cbStartOfReset, before a §12.36 vpiReset.
pub fn startOfReset() void {
    fireAll(user.cbStartOfReset);
}

/// IEEE 1364-2005 §27.33.3 cbEndOfReset, at time 0 of the run reset.
pub fn endOfReset() void {
    fireAll(user.cbEndOfReset);
}

/// IEEE 1364-2005 §27.33.3 cbInteractiveScopeChange: §12.36's
/// vpiSetInteractiveScope, `scope` the callback's obj.
pub fn interactiveScopeChange(scope: Obj) void {
    fireWhere(user.cbInteractiveScopeChange, scope, struct {
        fn any(_: callback.Cb) bool {
            return true;
        }
    }.any);
}

/// §12.31.4 cbError: the run failed with `e`; the status says so.
pub fn runError(e: anyerror) void {
    status.noteError("RUNTIME", "simulation run-time error: {t}", .{e});
    fireAll(user.cbError);
}

/// IEEE 1364-2005 §27.33.3 cbPLIError, after a routine recorded its
/// error; not from inside a cbPLIError routine's own failing call.
pub fn pliError() void {
    if (session.s.cbs.active == user.cbPLIError) return;
    if (session.s.cbs.order.items.len == 0) return;
    fireAll(user.cbPLIError);
}

/// The first due time of a live time callback at or after `after`
/// (strictly after it unless `inclusive`); cbNextSimTime has none.
pub fn nextDue(after: u64, inclusive: bool) ?u64 {
    const r = &session.s.cbs;
    var best: ?u64 = null;
    for (r.order.items) |i| {
        const cb = r.pool.items.items[i];
        if (cb.dead or !callback.isTimeReason(cb.reason) or cb.reason == user.cbNextSimTime) continue;
        if (cb.due < after or (!inclusive and cb.due == after)) continue;
        best = @min(best orelse cb.due, cb.due);
    }
    return best;
}

/// The due times of the live time callbacks a time queue stands for: a
/// read-only synch at `now` has passed its queue.
pub fn pendingTimes(out: *std.ArrayList(u64), a: Allocator, now: u64) Allocator.Error!void {
    const r = &session.s.cbs;
    for (r.order.items) |i| {
        const cb = r.pool.items.items[i];
        if (cb.dead or !callback.isTimeReason(cb.reason) or cb.reason == user.cbNextSimTime) continue;
        if (cb.reason == user.cbReadOnlySynch and cb.due == now) continue;
        try out.append(a, cb.due);
    }
}

/// Whether a live `reason` callback is due at `now`.
pub fn isDue(reason: c_int, now: u64) bool {
    const r = &session.s.cbs;
    for (r.order.items) |i| {
        const cb = r.pool.items.items[i];
        if (!cb.dead and cb.reason == reason and cb.due == now) return true;
    }
    return false;
}

/// Fires, once each and then retired, the `reason` callbacks due at `now`.
pub fn fireDue(reason: c_int, now: u64) void {
    const r = &session.s.cbs;
    const n = r.order.items.len;
    for (0..n) |i| {
        const cb = r.pool.items.items[r.order.items[i]];
        if (cb.dead or cb.reason != reason or cb.due != now) continue;
        r.pool.items.items[r.order.items[i]].dead = true;
        _ = call(cb, cb.index, .none);
    }
    callback.sweep();
}

/// §12.31.2 cbNextSimTime: once, at the first time after the one it was
/// registered at.
pub fn fireNext(now: u64) void {
    const r = &session.s.cbs;
    const n = r.order.items.len;
    for (0..n) |i| {
        const cb = r.pool.items.items[r.order.items[i]];
        if (cb.dead or cb.reason != user.cbNextSimTime or now <= cb.since) continue;
        r.pool.items.items[r.order.items[i]].dead = true;
        _ = call(cb, cb.index, .none);
    }
    callback.sweep();
}

/// §12.31.1 cbValueChange on `slot`: a callback on the object holding it,
/// and one on an array whose element it is (with that element's value and
/// "the index of the memory word or variable select which changed value").
pub fn fireSlot(slot: u32) void {
    const t = session.s.table.?;
    const r = &session.s.cbs;
    const n = r.order.items.len;
    for (0..n) |i| {
        const cb = r.pool.items.items[r.order.items[i]];
        if (cb.dead or cb.reason != user.cbValueChange) continue;
        const target = Handles.asObject(cb.reference) orelse continue;
        if (callback.slotOf(t, target) == slot) {
            _ = call(cb, cb.index, .none);
            continue;
        }
        for (callback.watchSlots(t, target)) |m| {
            if (callback.slotOf(t, m) != slot) continue;
            const ix = t.edgeTo(m, @intCast(user.vpiIndex));
            const index: c_int = if (ix == .none) 0 else @bitCast(@as(u32, @truncate(t.const_words[t.consts[t.rows.items(.payload)[@backingInt(ix)]].words.start])));
            _ = call(cb, index, m);
        }
    }
    callback.sweep();
}

/// §12.31.1 cbForce / cbRelease of a vpi_put_value onto `o`: each callback
/// on `o`, and each with a NULL obj.
pub fn fireOverride(reason: c_int, o: Obj) void {
    const r = &session.s.cbs;
    const n = r.order.items.len;
    for (0..n) |i| {
        const cb = r.pool.items.items[r.order.items[i]];
        if (cb.dead or cb.reason != reason) continue;
        if (cb.reference != null and Handles.asObject(cb.reference) != o) continue;
        _ = call(cb, cb.index, o);
    }
    callback.sweep();
}

// ---- private ----

/// `fireAll` with `from` the callbacks' obj and `keep` a filter.
/// acbInitialStep, acbFinalStep or acbAcceptedPoint: every live callback of
/// `reason` registered before this dispatch began. These persist: §12.31.3
/// ties them to a kind of solution, not to one.
pub fn fireAnalog(reason: c_int) void {
    assert(reason == user.acbInitialStep or reason == user.acbFinalStep or reason == user.acbAcceptedPoint);
    fireAll(reason);
}

/// acbConvergenceTest, "prior acceptance of the analog solution for the
/// given time (this callback allows rejection ... and backup to an earlier
/// time)": every callback runs; the solution is rejected if ANY returned
/// non-zero (implementation-defined: 0 accepts, as every other callback's
/// uneventful return).
pub fn convergenceRejected() bool {
    const r = &session.s.cbs;
    var rejected = false;
    const n = r.order.items.len;
    for (0..n) |i| {
        const cb = r.pool.items.items[r.order.items[i]];
        if (cb.dead or cb.reason != user.acbConvergenceTest) continue;
        if (call(cb, cb.index, .none) != 0) rejected = true;
    }
    callback.sweep();
    return rejected;
}

/// acbAbsTime / acbElapsedTime due upon the solution accepted at `t`: each
/// is delivered once and then retired, after its routine returns.
pub fn fireTimed(t: f64) void {
    assert(std.math.isFinite(t));
    const r = &session.s.cbs;
    const n = r.order.items.len;
    for (0..n) |i| {
        const at = r.order.items[i];
        const cb = r.pool.items.items[at];
        if (cb.dead or (cb.reason != user.acbAbsTime and cb.reason != user.acbElapsedTime)) continue;
        if (!analog.sameTime(cb.due_real, t)) continue;
        _ = call(cb, cb.index, .none);
        r.pool.items.items[at].dead = true;
    }
    callback.sweep();
}

/// The earliest acbAbsTime/acbElapsedTime instant strictly after `after`
/// and at most `until`: the next solution §12.31.3 says "shall" be forced.
pub fn nextForced(after: f64, until: f64) ?f64 {
    assert(after <= until);
    const r = &session.s.cbs;
    var best: ?f64 = null;
    for (r.order.items) |i| {
        const cb = r.pool.items.items[i];
        if (cb.dead or (cb.reason != user.acbAbsTime and cb.reason != user.acbElapsedTime)) continue;
        if (cb.due_real <= after or analog.sameTime(cb.due_real, after) or cb.due_real > until) continue;
        best = @min(best orelse cb.due_real, cb.due_real);
    }
    return best;
}

fn isAnalogReason(reason: c_int) bool {
    return reason >= user.acbInitialStep and reason <= user.acbAcceptedPoint;
}

fn fireWhere(reason: c_int, from: Obj, comptime keep: fn (callback.Cb) bool) void {
    const r = &session.s.cbs;
    const n = r.order.items.len;
    const depth = r.depth;
    for (0..n) |i| {
        const cb = r.pool.items.items[r.order.items[i]];
        if (!cb.dead and cb.reason == reason and keep(cb)) _ = call(cb, cb.index, from);
    }
    assert(r.depth == depth);
    callback.sweep();
}

/// Calls `cb`'s routine with a fresh `CbData`: obj the occurrence's object
/// `from` for an override, statement, scope change or timing check (else
/// the registration's), its time and value in its own formats.
fn call(cb: callback.Cb, index: c_int, from: Obj) c_int {
    const r = &session.s.cbs;
    const override = cb.reason == user.cbForce or cb.reason == user.cbRelease or cb.reason == user.cbAssign or cb.reason == user.cbDeassign;
    const own_obj = override or cb.reason == user.cbStmt or cb.reason == user.cbInteractiveScopeChange or cb.reason == user.cbTchkViolation;
    var t: abi.Time = std.mem.zeroes(abi.Time);
    var data: CbData = .{
        .reason = cb.reason,
        .cb_rtn = cb.routine,
        .obj = if (own_obj and from != .none) Handles.object(from) else cb.obj,
        .time = null,
        .value = null,
        .index = index,
        .user_data = cb.user_data,
    };
    if (cb.time_type != user.vpiSuppressTime) {
        if (isAnalogReason(cb.reason)) {
            // §12.31.3's time is the analog clock's, in seconds.
            t = cb.time;
            t.type = user.vpiScaledRealTime;
            t.real = analog.time();
        } else {
            t.type = cb.time_type;
            run.timeNow(cb.obj, &t);
        }
        data.time = &t;
    }
    var v: abi.Value = std.mem.zeroes(abi.Value);
    if ((cb.reason == user.cbValueChange or override) and cb.value_format != user.vpiSuppressVal) {
        const target = if (from != .none) from else Handles.asObject(cb.obj) orelse .none;
        if (target != .none) {
            v.format = cb.value_format;
            value.read(target, &v, &value.cb_store);
            data.value = &v;
        }
    }
    const depth = r.depth;
    r.depth += 1;
    defer r.depth -= 1;
    const outer = r.active;
    r.active = cb.reason;
    defer r.active = outer;
    const verdict = cb.routine(&data);
    assert(r.depth == depth + 1);
    return verdict;
}

fn onChanged(_: *anyopaque, _: *State, slot: u32) State.Error!void {
    fireSlot(slot);
}

/// IEEE 1364-2005 §27.33.1.1 cbStmt: before the instruction at `pc`, each
/// callback on the statement row starting there.
fn onStmt(_: *anyopaque, _: *State, pc: u32) State.Error!void {
    const t = session.s.table.?;
    // §26.6.41 the $timeformat call about to run becomes the active one.
    // ponytail: a scan of the rows per firing, as the module-wide cbStmt.
    for (t.rows.items(.class), t.rows.items(.payload), 0..) |c, at, k| {
        const x: Obj = @fromBackingInt(@as(u32, @intCast(k)));
        if (c == .stmt and at == pc and callback.isTimeFormat(t, x)) session.s.clock.active_format = x;
    }
    const r = &session.s.cbs;
    const n = r.order.items.len;
    for (0..n) |i| {
        const cb = r.pool.items.items[r.order.items[i]];
        if (cb.dead or cb.reason != user.cbStmt) continue;
        const o = Handles.asObject(cb.reference) orelse continue;
        if (t.rows.items(.class)[@backingInt(o)] == .stmt) {
            if (t.rows.items(.payload)[@backingInt(o)] == pc) _ = call(cb, 0, o);
            continue;
        }
        // §27.33.1.3 a module: each of its statement rows starting at `pc`.
        // ponytail: a scan of the rows per firing; an index by pc if a
        // module-wide cbStmt is ever hot.
        for (t.rows.items(.class), t.rows.items(.payload), 0..) |c, at, k| {
            if (c != .stmt or at != pc) continue;
            const x: Obj = @fromBackingInt(@as(u32, @intCast(k)));
            if (t.moduleOf(x) == o) _ = call(cb, 0, x);
        }
    }
    callback.sweep();
}

/// A design statement completed at `pc` (old `callback_fire.onDone`): a
/// §9.3 `assign`/`force` (its first write) or `deassign`/`release` fires
/// cbAssign, cbForce, cbDeassign or cbRelease with obj the statement, on
/// each callback with a NULL obj or on a variable or net it overrides; a
/// `disable` fires cbDisable on each callback whose named block it ends.
fn onDone(_: *anyopaque, s: *State, pc: u32) State.Error!void {
    const t = session.s.table.?;
    const p = s.p;
    assert(pc < p.insts.len);
    const d = p.insts.items(.data)[pc];
    const r = &session.s.cbs;
    const n = r.order.items.len;
    const tag = p.insts.items(.tag)[pc];
    if (tag == .disable_block) {
        for (0..n) |i| {
            const cb = r.pool.items.items[r.order.items[i]];
            if (cb.dead or cb.reason != user.cbDisable) continue;
            const blk = Handles.asObject(cb.reference) orelse continue;
            if (t.rows.items(.class)[@backingInt(blk)] != .stmt) continue;
            const at = t.rows.items(.payload)[@backingInt(blk)];
            if (at >= d.a and at < d.b) _ = call(cb, cb.index, .none);
        }
        callback.sweep();
        return;
    }
    const o = p.extraData(std_sim.Program.Override, d.a);
    const on = tag == .override_on;
    assert(on or tag == .override_off);
    const reason: c_int = if (on) (if (o.force) user.cbForce else user.cbAssign) else if (o.force) user.cbRelease else user.cbDeassign;
    const want: c_int = switch (reason) {
        user.cbForce => user.vpiForce,
        user.cbRelease => user.vpiRelease,
        user.cbAssign => user.vpiAssignStmt,
        else => user.vpiDeassign,
    };
    const classes = t.rows.items(.class);
    const payloads = t.rows.items(.payload);
    const vtypes = t.rows.items(.vtype);
    const stmt: Obj = for (classes, payloads, vtypes, 0..) |c, at, vt, i| {
        if (c != .stmt or vt != want or at > pc) continue;
        const x: Obj = @fromBackingInt(@as(u32, @intCast(i)));
        const done = t.propOf(x, Table.k.done_pc) orelse continue;
        if (pc <= done) break x;
    } else return;
    const first = payloads[@backingInt(stmt)];
    for (0..n) |i| {
        const cb = r.pool.items.items[r.order.items[i]];
        if (cb.dead or cb.reason != reason) continue;
        if (cb.reference != null) {
            const target = callback.slotOf(t, Handles.asObject(cb.reference) orelse continue) orelse continue;
            // The slots the statement's override instructions name so far
            // (a concatenation overrides several).
            const hit = for (first..pc + 1) |at| switch (p.insts.items(.tag)[at]) {
                .override_on, .override_off => if (p.extraData(std_sim.Program.Override, p.insts.items(.data)[at].a).slot == target) break true,
                else => {}, // else: only an override names a slot it overrides
            } else false;
            if (!hit) continue;
        }
        _ = call(cb, cb.index, stmt);
    }
    callback.sweep();
}

/// VAMS §12.31.4 cbTchkViolation: the vpiTchk row of check `check` (V7
/// makes them).
fn onTchk(_: *anyopaque, _: *State, check: u32) State.Error!void {
    const t = session.s.table.?;
    const classes = t.rows.items(.class);
    const payloads = t.rows.items(.payload);
    const tchk: Obj = for (classes, payloads, 0..) |c, p, i| {
        if (c == .check and p == check) break @fromBackingInt(@as(u32, @intCast(i)));
    } else return;
    fireWhere(user.cbTchkViolation, tchk, struct {
        fn any(_: callback.Cb) bool {
            return true;
        }
    }.any);
}

/// §12.31.4 cbError on a run-time error the run survives (W1157).
fn onRunError(_: *anyopaque, _: *State) void {
    status.noteError("RUNTIME", "IEEE 1364-2005 §17.2.9: a $readmem load was terminated", .{});
    fireAll(user.cbError);
}

fn onSystf(_: *anyopaque, s: *State, at: u32) State.Error!void {
    return systf.callDigital(s, at);
}
