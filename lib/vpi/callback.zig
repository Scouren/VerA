//! The simulation-callback registry: a `CbData` -> a live callback handle
//! (§12.31 vpi_register_cb), removed by §12.34 vpi_remove_cb and read back
//! by §12.14 vpi_get_cb_info. Dispatch is callback_fire.zig's. A removed
//! callback is marked dead at once (its handle goes stale) and leaves the
//! registration order at a sweep at dispatch depth zero, so a callback may
//! remove itself or a later one during a dispatch.
//! Cites: VAMS-2023 §12.14, §12.15, §12.29, §12.31, §12.34; IEEE 1364-2005
//! §26.2.4, §27.8, §27.29, §27.33.
//!
//! Contents:
//! - `pub const Cb`, `pub const Registry` (`empty`)
//! - `pub fn live(index: u32, gen: u32) bool`
//! - `pub fn get(h: abi.vpiHandle) ?*Cb`
//! - `pub fn reset() void`
//! - `pub fn sweep() void`
//! - `pub fn isTimeReason(r: c_int) bool`, `pub fn all(a, ref) ![]abi.vpiHandle`, `pub fn rewatch(state) void`
//! - `pub fn isTimeFormat(t, o) bool`, `pub fn slotOf(t, o) ?u32`, `pub fn watchSlots(t, o) []const Table.Obj`
//! - `pub fn vpi_register_cb`, `vpi_remove_cb`, `vpi_get_cb_info`, `vpi_get_data`, `vpi_put_data`

const std = @import("std");
const assert = std.debug.assert;
const user = @import("vpi_user");
const abi = @import("abi.zig");
const status = @import("status.zig");
const session = @import("session.zig");
const Handles = @import("Handles.zig");
const std_sim = @import("std_sim");
const Table = @import("vpi_table");
const property = @import("property.zig");
const run = @import("run.zig");
const CbData = abi.CbData;
const Time = abi.Time;

/// One registration, as `vpi_get_cb_info` gives it back, and its dispatch
/// state.
pub const Cb = struct {
    reason: c_int,
    routine: abi.Routine,
    obj: abi.vpiHandle,
    user_data: [*c]u8,
    index: c_int,
    time_type: c_int,
    time: Time,
    value_format: c_int,
    /// What the callback is about (§26.6.39 vpi_iterate(vpiCallback, ref)).
    reference: abi.vpiHandle = null,
    /// A time callback's due time, and the time it was registered at.
    due: u64 = 0,
    since: u64 = 0,
    /// acbAbsTime / acbElapsedTime: the analog time, in seconds, it is due at.
    due_real: f64 = 0,
    /// Removed: its handle is stale; it leaves `order` at the next sweep.
    dead: bool = false,
};

/// The session's callbacks (`session.s.cbs`): the rows, and the live ones'
/// indices in registration order, which every dispatch walks (old `cbs`).
pub const Registry = struct {
    pool: Handles.Pool(Cb) = .empty,
    order: std.ArrayList(u32) = .empty,
    /// Dispatches in progress: a sweep waits for depth 0.
    depth: u32 = 0,
    /// The reason being dispatched (0: none), so a cbPLIError routine's own
    /// failing call fires no second one.
    active: c_int = 0,

    pub const empty: Registry = .{};
};

const no_save = "VerA has no save or restart (IEEE 1364-2005 C.8)";
const no_interactive = "a VerA run has no interactive mode (§12.36: vpiStop ends the run)";

/// Whether row `index` at generation `gen` is a live callback.
pub fn live(index: u32, gen: u32) bool {
    const cb = session.s.cbs.pool.get(index, gen) orelse return false;
    return !cb.dead;
}

/// The live callback `h` names, or null.
pub fn get(h: abi.vpiHandle) ?*Cb {
    const d = Handles.decode(h) orelse return null;
    if (d.kind != .cb) return null;
    const cb = session.s.cbs.pool.get(d.index, d.gen) orelse return null;
    return if (cb.dead) null else cb;
}

/// `session.close`: frees every callback; every callback handle goes stale.
pub fn reset() void {
    const r = &session.s.cbs;
    r.pool.deinit(session.s.gpa);
    r.order.deinit(session.s.gpa);
    session.s.cbs = .empty;
}

/// Drops the dead callbacks from the order and frees their rows, at
/// dispatch depth 0 only.
pub fn sweep() void {
    const r = &session.s.cbs;
    if (r.depth != 0) return;
    var kept: usize = 0;
    for (r.order.items) |i| {
        if (r.pool.items.items[i].dead) {
            r.pool.remove(i);
            continue;
        }
        r.order.items[kept] = i;
        kept += 1;
    }
    r.order.shrinkRetainingCapacity(kept);
}

/// §12.31: registers `cb_data_p`'s callback; NULL with the error recorded
/// for one VerA cannot keep.
pub export fn vpi_register_cb(cb_data_p: ?*const CbData) abi.vpiHandle {
    status.clearError();
    const d = cb_data_p orelse {
        status.fail("BADCB", "vpi_register_cb: cb_data_p is NULL", .{});
        return null;
    };
    const rtn = d.cb_rtn orelse {
        status.fail("BADCB", "vpi_register_cb: cb_rtn is NULL", .{});
        return null;
    };
    if (unansweredReason(d.reason)) |u| {
        status.failUnanswered("vpi_register_cb", u);
        return null;
    }
    if (session.s.phase == .startup and !startupReason(d.reason)) {
        status.fail("STARTUP", "vpi_register_cb: IEEE 1364-2005 §26.2.4 allows reason {d} only after vlog_startup_routines; register it from a cbEndOfCompile callback", .{d.reason});
        return null;
    }
    const cb: Cb = .{
        .reason = d.reason,
        .routine = rtn,
        .obj = d.obj,
        .user_data = d.user_data,
        .index = d.index,
        .time_type = if (d.time) |t| t.type else user.vpiSuppressTime,
        .time = if (d.time) |t| t.* else std.mem.zeroes(Time),
        .value_format = if (d.value) |v| v.format else user.vpiSuppressVal,
    };
    var c = cb;
    switch (d.reason) {
        // §12.31.4's actions: only reason, cb_rtn and user_data matter;
        // IEEE 1364-2005 §27.33.3 adds the feature reasons below.
        user.cbEndOfCompile, user.cbStartOfSimulation, user.cbEndOfSimulation, user.cbError, user.cbPLIError, user.cbInteractiveScopeChange, user.cbTchkViolation, user.cbStartOfReset, user.cbEndOfReset => {},
        // §12.31.1: "For force and release callbacks, if this is set to
        // NULL, every force and release shall generate a callback."
        user.cbForce, user.cbRelease, user.cbAssign, user.cbDeassign => {
            if (d.obj != null and Handles.asObject(d.obj) == null) {
                status.fail("BADHANDLE", "vpi_register_cb: obj is not a handle to an object", .{});
                return null;
            }
            c.reference = d.obj;
        },
        user.cbValueChange => {
            const o = Handles.asObject(d.obj) orelse {
                status.fail("BADHANDLE", "vpi_register_cb: cbValueChange needs an object handle in obj", .{});
                return null;
            };
            const t = session.s.table.?;
            var buf: [property.name_buf_len]u8 = undefined;
            // IEEE 1364-2005 §26.6.20 Details a.
            if ((t.propOf(o, @intCast(user.vpiAutomatic)) orelse 0) == 1) {
                status.fail("AUTOMATIC", "vpi_register_cb: `{s}` is an automatic variable, and a value change callback on one is illegal", .{property.fullName(&buf, t, o)});
                return null;
            }
            if (watchSlots(t, o).len == 0 and slotOf(t, o) == null) {
                status.fail("NOVALUE", "vpi_register_cb: `{s}` has no simulation value that can change", .{property.fullName(&buf, t, o)});
                return null;
            }
            c.reference = d.obj;
        },
        // IEEE 1364-2005 §27.33.1.1 a statement, §27.33.1.3 a module (every
        // statement in it).
        user.cbStmt => {
            const t = session.s.table.?;
            const o = Handles.asObject(d.obj) orelse {
                status.fail("BADHANDLE", "vpi_register_cb: cbStmt needs a statement or module handle in obj", .{});
                return null;
            };
            const r = @backingInt(o);
            const stmt = t.rows.items(.class)[r] == .stmt and t.rows.items(.vtype)[r] != user.vpiNullStmt;
            if (!stmt and t.rows.items(.vtype)[r] != user.vpiModule) {
                var buf: [property.name_buf_len]u8 = undefined;
                status.fail("NOTSTMT", "vpi_register_cb: `{s}` is neither a statement Table 27-6 lists nor a module", .{property.fullName(&buf, t, o)});
                return null;
            }
            c.reference = d.obj;
        },
        user.cbAtStartOfSimTime, user.cbReadWriteSynch, user.cbReadOnlySynch, user.cbAfterDelay, user.cbNextSimTime => {
            // IEEE 1364-2005 §27.33.2: a time callback needs a time it can
            // deliver in; "For reason cbNextSimTime, the time structure is
            // ignored" (§12.31.2), but it still says which format.
            if (d.reason != user.cbNextSimTime and (d.time == null or c.time_type == user.vpiSuppressTime)) {
                status.fail("BADTIME", "vpi_register_cb: reason {d} needs a vpiSimTime or vpiScaledRealTime time", .{d.reason});
                return null;
            }
            if (c.time_type != user.vpiSimTime and c.time_type != user.vpiScaledRealTime and c.time_type != user.vpiSuppressTime) {
                status.fail("BADTIME", "vpi_register_cb: time type {d} is not a §12.15 time type", .{c.time_type});
                return null;
            }
            const clock = &session.s.clock;
            const now = clock.now;
            c.since = now;
            if (d.reason != user.cbNextSimTime) {
                const ticks = run.ticksOf(c.time, d.obj) orelse return null;
                // §12.31.2: cbAtStartOfSimTime names a TIME, the others a DELAY.
                c.due = if (d.reason == user.cbAtStartOfSimTime) ticks else now +| ticks;
                if (c.due < now) {
                    status.fail("BADTIME", "vpi_register_cb: time {d} is already in the past (now {d})", .{ c.due, now });
                    return null;
                }
                if (c.due == now and d.reason == user.cbAtStartOfSimTime and clock.started and session.s.cbs.active != user.cbAtStartOfSimTime) {
                    status.fail("BADTIME", "vpi_register_cb: time {d} has progressed past its start, outside a cbAtStartOfSimTime callback", .{now});
                    return null;
                }
                if (c.due == now and d.reason == user.cbReadWriteSynch and clock.read_only) {
                    status.fail("BADTIME", "vpi_register_cb: a cbReadWriteSynch of delay zero at read-only synch time", .{});
                    return null;
                }
            }
        },
        // §12.31.3. The four step reasons carry no time; acbAbsTime names an
        // absolute analog time and acbElapsedTime an interval "advanced from
        // the current solution". Both are seconds: only vpiScaledRealTime.
        user.acbInitialStep, user.acbFinalStep, user.acbConvergenceTest, user.acbAcceptedPoint => {},
        user.acbAbsTime, user.acbElapsedTime => {
            const t = d.time orelse {
                status.fail("BADTIME", "vpi_register_cb: reason {d} needs a vpiScaledRealTime time", .{d.reason});
                return null;
            };
            if (t.type != user.vpiScaledRealTime) {
                status.fail("BADTIME", "vpi_register_cb: an analog time is in seconds; time type {d} is not vpiScaledRealTime", .{t.type});
                return null;
            }
            if (!std.math.isFinite(t.real) or t.real < 0) {
                status.fail("BADTIME", "vpi_register_cb: {e} is not a time an analysis reaches", .{t.real});
                return null;
            }
            c.due_real = if (d.reason == user.acbAbsTime) t.real else @import("analog.zig").acceptedTime() + t.real;
        },
        // §12.31.1 cbDisable "After a named block or task containing a system
        // task/function has been disabled". ponytail: obj is a named begin or
        // fork (old's rule); the block need not contain a system call.
        user.cbDisable => {
            const o = Handles.asObject(d.obj);
            const vt: c_int = if (o) |x| session.s.table.?.rows.items(.vtype)[@backingInt(x)] else 0;
            if (vt != user.vpiNamedBegin and vt != user.vpiNamedFork) {
                status.fail("NOTSUPPORTED", "vpi_register_cb: cbDisable is delivered for a named begin or fork in obj", .{});
                return null;
            }
            c.reference = d.obj;
        },
        else => {
            status.fail("NOREASON", "vpi_register_cb: reason {d} is not a reason VerA can deliver", .{d.reason});
            return null;
        },
    }
    const h = add(c);
    if (h != null) if (session.s.state) |st| watch(st, c);
    return h;
}

/// IEEE 1364-2005 §27.8: VerA has no restart.
pub export fn vpi_get_data(id: c_int, data_loc: ?[*]u8, num_bytes: c_int) c_int {
    if (status.refused("vpi_get_data")) return 0;
    _ = .{ id, data_loc, num_bytes };
    status.fail("NOSAVE", "vpi_get_data: only a cbStartOfRestart or cbEndOfRestart callback reads saved data, and VerA has no restart", .{});
    return 0;
}

/// IEEE 1364-2005 §27.29: VerA has no save.
pub export fn vpi_put_data(id: c_int, data_loc: ?[*]u8, num_bytes: c_int) c_int {
    if (status.refused("vpi_put_data")) return 0;
    _ = .{ id, data_loc, num_bytes };
    status.fail("NOSAVE", "vpi_put_data: only a cbStartOfSave or cbEndOfSave callback saves data, and VerA has no save", .{});
    return 0;
}

/// §12.34: the handle "is no longer valid" at once; the row is freed at the
/// next sweep.
pub export fn vpi_remove_cb(cb_obj: abi.vpiHandle) c_int {
    if (status.refused("vpi_remove_cb")) return 0;
    const cb = get(cb_obj) orelse {
        status.fail("BADHANDLE", "vpi_remove_cb: {s} is not a live callback handle", .{Handles.describe(cb_obj)});
        return 0;
    };
    cb.dead = true;
    sweep();
    assert(get(cb_obj) == null);
    return 1;
}

/// §12.14: the registration's fields back; time and value only where the
/// caller gives somewhere to put them.
pub export fn vpi_get_cb_info(obj: abi.vpiHandle, cb_data_p: ?*CbData) void {
    if (status.refused("vpi_get_cb_info")) return;
    const cb = get(obj) orelse {
        status.fail("BADHANDLE", "vpi_get_cb_info: {s} is not a live callback handle", .{Handles.describe(obj)});
        return;
    };
    const out = cb_data_p orelse {
        status.fail("BADCB", "vpi_get_cb_info: cb_data_p is NULL", .{});
        return;
    };
    out.reason = cb.reason;
    out.cb_rtn = cb.routine;
    out.obj = cb.obj;
    out.index = cb.index;
    out.user_data = cb.user_data;
    if (out.time) |t| {
        t.* = cb.time;
        t.type = cb.time_type;
    }
    if (out.value) |v| v.format = cb.value_format;
}

/// Whether `r` is one of §12.31.2's simulation-time reasons.
pub fn isTimeReason(r: c_int) bool {
    return switch (r) {
        user.cbAtStartOfSimTime, user.cbReadWriteSynch, user.cbReadOnlySynch, user.cbNextSimTime, user.cbAfterDelay => true,
        else => false,
    };
}

/// IEEE 1364-2005 §26.6.39: the live callbacks about `ref` (an object, a
/// time queue, or NULL for the global ones), in registration order.
pub fn all(a: std.mem.Allocator, ref: abi.vpiHandle) std.mem.Allocator.Error![]abi.vpiHandle {
    const r = &session.s.cbs;
    const queue = run.queueTime(ref);
    const next = if (queue != null) try run.nextTime(session.s.clock.now, a) else null;
    var out: std.ArrayList(abi.vpiHandle) = try .initCapacity(a, r.order.items.len);
    errdefer out.deinit(a);
    for (r.order.items) |i| {
        const cb = r.pool.items.items[i];
        if (cb.dead) continue;
        const matches = if (isTimeReason(cb.reason)) blk: {
            const q = queue orelse break :blk false;
            if (cb.reason == user.cbNextSimTime) break :blk next != null and q == next.? and q > cb.since;
            break :blk q == cb.due;
        } else if (cb.reason == user.cbStmt) blk: {
            // §27.33.1.3 a module's registration is one callback placed on
            // each of its statements, reached from each (§26.6.39).
            if (ref == null or queue != null) break :blk false;
            if (cb.reference == ref) break :blk true;
            const t = session.s.table.?;
            const o = Handles.asObject(ref) orelse break :blk false;
            const m = Handles.asObject(cb.reference) orelse break :blk false;
            break :blk t.rows.items(.vtype)[@backingInt(m)] == user.vpiModule and t.rows.items(.class)[@backingInt(o)] == .stmt and
                t.rows.items(.vtype)[@backingInt(o)] != user.vpiNullStmt and t.moduleOf(o) == m;
        } else queue == null and cb.reference == ref;
        if (matches) out.appendAssumeCapacity(Handles.encode(.cb, i, r.pool.gens.items[i]));
    }
    return out.toOwnedSlice(a);
}

/// Sets `state`'s watch bits for every live callback (after a reset made
/// the state afresh).
pub fn rewatch(state: *std_sim.State) void {
    // IEEE 1364-2005 §26.6.41: each $timeformat statement, so the run
    // notes the active one (`callback_fire.onStmt`).
    if (session.s.table) |t| for (t.rows.items(.class), t.rows.items(.payload), 0..) |c, pc, i| {
        if (c == .stmt and isTimeFormat(t, @fromBackingInt(@as(u32, @intCast(i))))) setBit(state.vpi_pcs, pc);
    };
    const r = &session.s.cbs;
    for (r.order.items) |i| {
        const cb = r.pool.items.items[i];
        if (!cb.dead) watch(state, cb);
    }
}

/// Whether row `o` is a `$timeformat` system task call.
pub fn isTimeFormat(t: *const Table, o: Table.Obj) bool {
    const r = @backingInt(o);
    return t.rows.items(.vtype)[r] == user.vpiSysTaskCall and std.mem.eql(u8, t.string(t.rows.items(.name)[r]), "$timeformat");
}

/// The slot row `o` holds, or null.
pub fn slotOf(t: *const Table, o: Table.Obj) ?u32 {
    const r = @backingInt(o);
    return switch (t.rows.items(.class)[r]) {
        .slot => t.rows.items(.payload)[r],
        .select => t.sels[t.rows.items(.payload)[r]].slot,
        else => null, // else: no other expression row has what `slotOf` looks for
    };
}

/// An array's elements, whose changes a callback on it hears (§12.31.1).
pub fn watchSlots(t: *const Table, o: Table.Obj) []const Table.Obj {
    const vtype: c_int = t.rows.items(.vtype)[@backingInt(o)];
    if (vtype != user.vpiRegArray and vtype != user.vpiNetArray and vtype != user.vpiIntegerVar and vtype != user.vpiRealVar) return &.{};
    for ([_]c_int{ user.vpiReg, user.vpiNet, user.vpiVarSelect }) |tag| {
        if (t.hasList(o, @intCast(tag))) return t.listOf(o, @intCast(tag));
    }
    return &.{};
}

// ---- private ----

/// Sets the watch bits `cb` needs: its object's slot (an array's element
/// slots) for a value change, its statement's pc for a cbStmt.
fn watch(state: *std_sim.State, cb: Cb) void {
    const t = session.s.table orelse return;
    const o = Handles.asObject(cb.reference) orelse return;
    switch (cb.reason) {
        user.cbValueChange => {
            if (slotOf(t, o)) |slot| setBit(state.vpi_slots, slot);
            for (watchSlots(t, o)) |m| if (slotOf(t, m)) |slot| setBit(state.vpi_slots, slot);
        },
        user.cbStmt => {
            if (t.rows.items(.class)[@backingInt(o)] == .stmt) return setBit(state.vpi_pcs, t.rows.items(.payload)[@backingInt(o)]);
            // §27.33.1.3 a module: every statement row in it.
            for (t.rows.items(.class), t.rows.items(.payload), 0..) |c, pc, i| {
                if (c == .stmt and t.moduleOf(@fromBackingInt(@as(u32, @intCast(i)))) == o) setBit(state.vpi_pcs, pc);
            }
        },
        else => {},
    }
}

fn setBit(bits: []u64, i: u32) void {
    if (i / 64 >= bits.len) return;
    bits[i / 64] |= @as(u64, 1) << @intCast(i % 64);
}

/// Appends `cb` to the registry, in registration order.
fn add(cb: Cb) abi.vpiHandle {
    const r = &session.s.cbs;
    const gpa = session.s.gpa;
    r.order.ensureUnusedCapacity(gpa, 1) catch return oom();
    const at = r.pool.add(gpa, cb) catch return oom();
    r.order.appendAssumeCapacity(at.index);
    return Handles.encode(.cb, at.index, at.gen);
}

fn oom() abi.vpiHandle {
    status.fail("NOMEM", "vpi_register_cb: out of memory", .{});
    return null;
}

fn unansweredReason(r: c_int) ?status.Unanswered {
    const u: ?status.Unanswered = switch (r) {
        15 => .{ .name = "cbStartOfSave", .why = no_save },
        16 => .{ .name = "cbEndOfSave", .why = no_save },
        17 => .{ .name = "cbStartOfRestart", .why = no_save },
        18 => .{ .name = "cbEndOfRestart", .why = no_save },
        21 => .{ .name = "cbEnterInteractive", .why = no_interactive },
        22 => .{ .name = "cbExitInteractive", .why = no_interactive },
        24 => .{ .name = "cbUnresolvedSystf", .why = "VerA delivers no callback for an unresolved system task or function name" },
        29 => .{ .name = "cbSignal", .why = "a VerA run traps no signal" },
        else => null, // else: every other number is delivered, or is no Annex G reason and gets NOREASON
    };
    return u;
}

/// IEEE 1364-2005 §26.2.4: the reasons a startup routine may register.
fn startupReason(r: c_int) bool {
    return switch (r) {
        user.cbEndOfCompile, user.cbStartOfSimulation, user.cbEndOfSimulation, user.cbError, user.cbPLIError => true,
        else => false,
    };
}

var order_seen: [16]u8 = undefined;
var order_n: usize = 0;
var self_handle: abi.vpiHandle = null;
var victim: abi.vpiHandle = null;

fn note(d: *CbData) callconv(.c) c_int {
    order_seen[order_n] = d.user_data[0];
    order_n += 1;
    return 0;
}

fn removeSelf(_: *CbData) callconv(.c) c_int {
    order_seen[order_n] = 'R';
    order_n += 1;
    assert(vpi_remove_cb(self_handle) == 1);
    return 0;
}

fn killer(_: *CbData) callconv(.c) c_int {
    assert(vpi_remove_cb(victim) == 1);
    return 0;
}

test "§12.31.4/§12.34: dispatch order, self-removal and removal of a later one, against a list model" {
    const fire = @import("callback_fire.zig");
    session.init(std.testing.allocator);
    defer reset();
    // Model: registration order, minus the removed, each fired once per dispatch.
    var tags = "ABCD".*;
    var hs: [4]abi.vpiHandle = undefined;
    for (&hs, 0..) |*h, i| {
        const d: CbData = .{ .reason = user.cbEndOfCompile, .cb_rtn = note, .obj = null, .time = null, .value = null, .index = 0, .user_data = tags[i..].ptr };
        h.* = vpi_register_cb(&d);
        try std.testing.expect(h.* != null);
    }
    try std.testing.expectEqual(@as(c_int, 1), vpi_remove_cb(hs[1]));
    try std.testing.expectEqual(@as(c_int, 0), vpi_remove_cb(hs[1]));
    order_n = 0;
    fire.fireAll(user.cbEndOfCompile);
    try std.testing.expectEqualStrings("ACD", order_seen[0..order_n]);
    // A callback removing itself fires once.
    const rs: CbData = .{ .reason = user.cbStartOfSimulation, .cb_rtn = removeSelf, .obj = null, .time = null, .value = null, .index = 0, .user_data = null };
    self_handle = vpi_register_cb(&rs);
    order_n = 0;
    fire.fireAll(user.cbStartOfSimulation);
    fire.fireAll(user.cbStartOfSimulation);
    try std.testing.expectEqualStrings("R", order_seen[0..order_n]);
    // One removed by an earlier one in the same dispatch does not fire.
    const k: CbData = .{ .reason = user.cbEndOfSimulation, .cb_rtn = killer, .obj = null, .time = null, .value = null, .index = 0, .user_data = null };
    const v: CbData = .{ .reason = user.cbEndOfSimulation, .cb_rtn = note, .obj = null, .time = null, .value = null, .index = 0, .user_data = tags[3..].ptr };
    _ = vpi_register_cb(&k);
    victim = vpi_register_cb(&v);
    order_n = 0;
    fire.fireAll(user.cbEndOfSimulation);
    try std.testing.expectEqual(@as(usize, 0), order_n);
    try std.testing.expectEqual(@as(usize, 4), session.s.cbs.order.items.len);
}

var fired: std.ArrayList(u8) = .empty;
var tag_bytes: [64]u8 = undefined;

fn noteTag(d: *CbData) callconv(.c) c_int {
    fired.append(std.testing.allocator, d.user_data[0]) catch {};
    return 0;
}

test "random register/remove/fire sequences against a plain list model: the same firing order" {
    const fire = @import("callback_fire.zig");
    session.init(std.testing.allocator);
    defer reset();
    defer fired.deinit(std.testing.allocator);
    for (&tag_bytes, 0..) |*b, i| b.* = @intCast(i);
    var prng: std.Random.DefaultPrng = .init(0x1231);
    const random = prng.random();
    // The model: (tag, handle) in registration order, the removed dropped.
    var model: std.ArrayList(struct { tag: u8, h: abi.vpiHandle }) = .empty;
    defer model.deinit(std.testing.allocator);
    var next: u8 = 0;
    for (0..2000) |_| {
        switch (random.uintLessThan(u8, 3)) {
            0 => if (next < tag_bytes.len) {
                const d: CbData = .{ .reason = user.cbEndOfCompile, .cb_rtn = noteTag, .obj = null, .time = null, .value = null, .index = 0, .user_data = tag_bytes[next..].ptr };
                const h = vpi_register_cb(&d);
                try std.testing.expect(h != null);
                try model.append(std.testing.allocator, .{ .tag = next, .h = h });
                next += 1;
            },
            1 => if (model.items.len != 0) {
                const k = random.uintLessThan(usize, model.items.len);
                try std.testing.expectEqual(@as(c_int, 1), vpi_remove_cb(model.items[k].h));
                _ = model.orderedRemove(k);
            },
            else => {
                fired.clearRetainingCapacity();
                fire.fireAll(user.cbEndOfCompile);
                try std.testing.expectEqual(model.items.len, fired.items.len);
                for (model.items, fired.items) |m, f| try std.testing.expectEqual(m.tag, f);
            },
        }
    }
}
