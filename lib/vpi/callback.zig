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
//! - `pub fn vpi_register_cb`, `vpi_remove_cb`, `vpi_get_cb_info`, `vpi_get_data`, `vpi_put_data`

const std = @import("std");
const assert = std.debug.assert;
const user = @import("vpi_user");
const abi = @import("abi.zig");
const status = @import("status.zig");
const session = @import("session.zig");
const Handles = @import("Handles.zig");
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
    switch (d.reason) {
        // §12.31.4's actions: only reason, cb_rtn and user_data matter.
        user.cbEndOfCompile, user.cbStartOfSimulation, user.cbEndOfSimulation, user.cbError, user.cbPLIError => {},
        else => {
            status.notBuilt("vpi_register_cb");
            return null;
        },
    }
    return add(cb);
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

// ---- private ----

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
