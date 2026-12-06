//! §12.30 vpi_put_value: a value written now (vpiNoDelay) onto a row's
//! slot or select, a named event toggled; delayed puts, force and release
//! and the scheduled events they return are V3's. The planes come from
//! `toPlanes` (every Table 12-4 format); the refusal texts are old
//! `old-final:src/vpi/value_put.zig`'s.
//! Cites: VAMS-2023 §12.30; IEEE 1364-2005 §27.32, §27.34.
//!
//! Contents:
//! - `pub const Events` (`empty`)
//! - `pub fn live(index: u32, gen: u32) bool`
//! - `pub fn scheduledHandle(h: abi.vpiHandle) bool`
//! - `pub const Event`
//! - `pub fn freeEvent(index: u32) void`, `pub fn dropScheduled() void`
//! - `pub fn reset() void`
//! - `pub fn toPlanes(v: *const abi.Value, width: u32, planes: []u64) error{BadValue}!void`
//! - `pub fn vpi_put_value`

const std = @import("std");
const assert = std.debug.assert;
const std_sim = @import("std_sim");
const Table = @import("vpi_table");
const user = @import("vpi_user");
const abi = @import("abi.zig");
const status = @import("status.zig");
const session = @import("session.zig");
const Handles = @import("Handles.zig");
const analog_call = @import("analog_call.zig");
const property = @import("property.zig");
const value_text = @import("value_text.zig");
const systf = @import("systf.zig");
const Program = std_sim.Program;
const Value = abi.Value;
const Bit = std_sim.logic.Bit;

/// One delayed put the engine holds: its scheduler handle, its slot and
/// the time it lands.
pub const Event = struct { handle: std_sim.scheduler.Handle, slot: u32, time: u64 };

/// The session's delayed puts (`session.s.events`): every one still
/// scheduled (for §12.30's inertial and transport removals), and the
/// vpiSchedEvent handles returned for some (vpiReturnEvent).
pub const Events = struct {
    scheduled: std.ArrayList(Event) = .empty,
    handles: Handles.Pool(Event) = .empty,

    pub const empty: Events = .{};
};

/// Whether row `index` at generation `gen` is a live event handle.
pub fn live(index: u32, gen: u32) bool {
    return session.s.events.handles.get(index, gen) != null;
}

/// §12.30 vpiScheduled of live event handle `h`: still to land.
pub fn scheduledHandle(h: abi.vpiHandle) bool {
    const d = Handles.decode(h) orelse return false;
    const e = session.s.events.handles.get(d.index, d.gen) orelse return false;
    return scheduled(e.*);
}

/// `vpi_free_object` of a live event handle: frees the handle, not the event.
pub fn freeEvent(index: u32) void {
    session.s.events.handles.remove(index);
}

/// §12.36 vpiReset: the engine dropped every scheduled event.
pub fn dropScheduled() void {
    session.s.events.scheduled.clearRetainingCapacity();
}

/// `session.close`: frees this file's state and every handle it issued.
pub fn reset() void {
    const gpa = session.s.gpa;
    put_buf.clearAndFree(gpa);
    @import("value.zig").reset();
    session.s.events.scheduled.deinit(gpa);
    session.s.events.handles.deinit(gpa);
    session.s.events = .empty;
}

/// §12.30: writes `value_p` onto `obj` as `flags` says.
pub export fn vpi_put_value(obj: abi.vpiHandle, value_p: ?*Value, time_p: ?*const abi.Time, flags: c_int) abi.vpiHandle {
    if (status.refused("vpi_put_value")) return null;
    const mode = flags & ~user.vpiReturnEvent;
    if (mode == user.vpiCancelEvent) {
        // "It shall not be an error to cancel an event which has already
        // occurred." A handle that is no scheduled event at all is one.
        const d = Handles.decode(obj);
        const e = if (d != null and d.?.kind == .event) session.s.events.handles.get(d.?.index, d.?.gen) else null;
        const ev = e orelse {
            status.fail("BADHANDLE", "vpi_put_value(vpiCancelEvent): that handle is not a vpiSchedEvent", .{});
            return null;
        };
        if (session.s.state) |st| st.cancel(ev.handle) catch return engineFail();
        return null;
    }
    if (session.s.clock.read_only) {
        status.fail("READONLY", "vpi_put_value: cbReadOnlySynch forbids writing values or scheduling events", .{});
        return null;
    }
    // §12.32.2 a derivative object of the running analog call.
    if (analog_call.asDeriv(obj)) |dv| {
        const pv = value_p orelse {
            status.fail("BADVALUE", "vpi_put_value: value_p is NULL", .{});
            return null;
        };
        if (pv.format != user.vpiRealVal) {
            status.fail("BADFORMAT", "vpi_put_value: a derivative is a real, put with vpiRealVal", .{});
            return null;
        }
        _ = analog_call.putDerivative(dv, pv.value.real);
        return null;
    }
    const o = Handles.asObject(obj) orelse {
        status.fail("BADHANDLE", "vpi_put_value: that handle is not an object", .{});
        return null;
    };
    const t = session.s.table.?;
    const r = @backingInt(o);
    // §12.30 the analog call calltf runs for: its returned value
    // (§12.32.3), or (§12.22.2) an output argument, as a real or an integer.
    if (value_p) |pv| if (pv.format == user.vpiRealVal or pv.format == user.vpiIntVal) {
        const f: f64 = if (pv.format == user.vpiRealVal) pv.value.real else @floatFromInt(pv.value.integer);
        if (analog_call.putResult(o, f) or analog_call.putArg(o, f)) return null;
    };
    const vtype: c_int = t.rows.items(.vtype)[r];
    var name_buf: [property.name_buf_len]u8 = undefined;
    const automatic = (t.propOf(o, @intCast(user.vpiAutomatic)) orelse 0) == 1;
    // IEEE 1364-2005 §26.6.20 Details b.
    if (automatic and (mode == user.vpiInertialDelay or mode == user.vpiTransportDelay or mode == user.vpiPureTransportDelay)) {
        status.fail("AUTOMATIC", "vpi_put_value: `{s}` is an automatic variable, and a put with a delay onto one is illegal", .{property.fullName(&name_buf, t, o)});
        return null;
    }
    if (vtype == user.vpiGate or vtype == user.vpiSwitch) {
        status.fail("NOPUT", "vpi_put_value: a gate or switch is a primitive, and only a sequential UDP takes a put", .{});
        return null;
    }
    if (vtype == user.vpiParameter) {
        status.fail("NOPUT", "vpi_put_value: `{s}` is a parameter, which vpi_put_value does not apply to", .{property.fullName(&name_buf, t, o)});
        return null;
    }
    if (vtype == user.vpiAttribute) {
        status.fail("NOPUT", "vpi_put_value: an attribute is a constant, which vpi_put_value does not apply to", .{});
        return null;
    }
    // IEEE 1364-2005 §20.3: the value of the digital call whose calltf runs.
    if (vtype == user.vpiSysFuncCall and systf.putResult(o, value_p)) return null;
    // IEEE 1364-2005 §27.32: a named event toggles; value_p may be NULL.
    if (vtype == user.vpiNamedEvent) {
        if (automatic) {
            status.fail("AUTOMATIC", "vpi_put_value: an automatic event reference requires an activation frame, which is not implemented", .{});
            return null;
        }
        if (mode != user.vpiNoDelay) {
            status.fail("NOPUT", "vpi_put_value: `{s}` is a named event, toggled now (vpiNoDelay) and not scheduled", .{property.fullName(&name_buf, t, o)});
            return null;
        }
        const st = session.s.state orelse return engineFail();
        switch (t.rows.items(.class)[r]) {
            .slot => st.trigger(t.rows.items(.payload)[r]) catch return engineFail(),
            // A source reference `a[e]`: the element `e` selects now.
            .expr => {
                var scratch: std.heap.ArenaAllocator = .init(session.s.gpa);
                defer scratch.deinit();
                const ix = std_sim.eval.eval(st, scratch.allocator(), t.rows.items(.payload)[r]) catch return engineFail();
                if (ix.hasUnknown()) return null; // an unknown index selects no event
                const want: i64 = @as(i32, @bitCast(@as(u32, @truncate(ix.values()[0]))));
                const array = t.edgeTo(o, @intCast(user.vpiParent));
                for (t.listOf(array, @intCast(user.vpiNamedEvent))) |m| {
                    const c = t.edgeTo(m, @intCast(user.vpiIndex));
                    if (c == .none or t.rows.items(.class)[@backingInt(c)] != .constant) continue;
                    const k = t.consts[t.rows.items(.payload)[@backingInt(c)]];
                    if (@as(i32, @bitCast(@as(u32, @truncate(t.const_words[k.words.start])))) != want) continue;
                    if (t.rows.items(.class)[@backingInt(m)] == .slot) st.trigger(t.rows.items(.payload)[@backingInt(m)]) catch return engineFail();
                    break;
                }
            },
            else => {}, // else: no storage of its own
        }
        return null;
    }
    if (vtype == user.vpiUdp) return putUdp(t, o, value_p, mode);
    const class = t.rows.items(.class)[r];
    if (class != .slot and class != .select) {
        status.fail("NOVALUE", "vpi_put_value: `{s}` has no value this process holds", .{property.fullName(&name_buf, t, o)});
        return null;
    }
    const st = session.s.state orelse return engineFail();
    const slot, const lo: ?u32, const width = if (class == .slot)
        .{ t.rows.items(.payload)[r], @as(?u32, null), st.p.slots.items(.ty)[t.rows.items(.payload)[r]].width }
    else blk: {
        const s = t.sels[t.rows.items(.payload)[r]];
        break :blk .{ s.slot, @as(?u32, s.lo), s.width };
    };
    const ty = st.p.slots.items(.ty)[slot];
    // vpiReleaseFlag: "The value_p shall contain the current value of the
    // object", written back after the release (§9.3.2 puts a net back
    // under its drivers at once).
    if (mode == user.vpiReleaseFlag) {
        var scratch: std.heap.ArenaAllocator = .init(session.s.gpa);
        defer scratch.deinit();
        std_sim.holds.release(st, scratch.allocator(), slot, true) catch return engineFail();
        if (value_p) |v| @import("value.zig").read(o, v, &@import("value.zig").get_store);
        @import("callback_fire.zig").fireOverride(user.cbRelease, o);
        return null;
    }
    const delayed = mode == user.vpiInertialDelay or mode == user.vpiTransportDelay or mode == user.vpiPureTransportDelay;
    // IEEE 1364-2005 §27.32: a put "overrides the resolved value of the
    // net ... until one of the drivers of the net changes value", which a
    // vpiNoDelay store is; a delayed put would need a driver of its own.
    if (delayed and st.netOf(slot) != null) {
        status.fail("NETPUT", "vpi_put_value: `{s}` is a net, which takes a put with vpiNoDelay or vpiForceFlag only", .{property.fullName(&name_buf, t, o)});
        return null;
    }
    if (mode != user.vpiNoDelay and mode != user.vpiForceFlag and !delayed) {
        status.fail("BADFLAGS", "vpi_put_value: {d} is not a §12.30 delay mode", .{mode});
        return null;
    }
    const v = value_p orelse {
        status.fail("BADVALUE", "vpi_put_value: value_p is NULL", .{});
        return null;
    };
    // IEEE 1364-2005 §27.32: "It shall be illegal to specify the format of
    // the value as vpiStringVal when putting a value to a real variable".
    if (v.format == user.vpiStringVal and ty.real) {
        status.fail("BADFORMAT", "vpi_put_value: vpiStringVal onto the real `{s}` is illegal", .{property.fullName(&name_buf, t, o)});
        return null;
    }
    const n = Program.words(width);
    put_buf.resize(session.s.gpa, 2 * n) catch return oom();
    toPlanes(v, width, put_buf.items) catch return null;
    // A real holds IEEE 754 bits: a vpiRealVal as given, any other format as
    // the signed integer it wrote (IEEE 1364 §4.8.2 integer-to-real).
    if (ty.real) {
        const f: f64 = if (v.format == user.vpiRealVal) v.value.real else @floatFromInt(@as(i64, @bitCast(put_buf.items[0])));
        @memset(put_buf.items, 0);
        put_buf.items[0] = @bitCast(f);
    }
    const lit: std_sim.logic.Literal = .{ .width = width, .sized = true, .signed = ty.signed and lo == null, .planes = put_buf.items };
    if (mode == user.vpiForceFlag and lo == null) {
        // "time_p shall be ignored": a force is immediate.
        std_sim.holds.forceValue(st, slot, lit) catch return engineFail();
        @import("callback_fire.zig").fireOverride(user.cbForce, o);
        return null;
    }
    if (delayed and lo == null) {
        const tm = time_p orelse {
            status.fail("BADTIME", "vpi_put_value: a delayed put needs time_p", .{});
            return null;
        };
        const delay = @import("run.zig").ticksOf(tm.*, obj) orelse return null;
        const now = session.s.clock.now;
        const when = now +| delay;
        const ev = &session.s.events;
        prune();
        for (ev.scheduled.items) |e| {
            if (e.slot != slot or !scheduled(e)) continue;
            // vpiInertialDelay: "All scheduled events on the object shall be
            // removed". vpiTransportDelay: "All events on the object
            // scheduled for times later than this event shall be removed".
            if (mode == user.vpiInertialDelay or (mode == user.vpiTransportDelay and e.time > when)) st.cancel(e.handle) catch return engineFail();
        }
        const h = st.schedulePut(slot, lit, delay) catch return engineFail();
        const e: Event = .{ .handle = h, .slot = slot, .time = when };
        ev.scheduled.append(session.s.gpa, e) catch return oom();
        if (flags & user.vpiReturnEvent == 0) return null;
        const at = ev.handles.add(session.s.gpa, e) catch return oom();
        return Handles.encode(.event, at.index, at.gen);
    }
    if (lo) |first| {
        var scratch: std.heap.ArenaAllocator = .init(session.s.gpa);
        defer scratch.deinit();
        std_sim.eval.write(st, scratch.allocator(), slot, .{ .first = first, .count = width }, lit) catch return engineFail();
    } else st.store(slot, lit) catch return engineFail();
    return null;
}

/// Table 12-4's formats -> `width` bits as planes (`planes[0..n]` value,
/// `planes[n..]` unknown); a malformed value is refused with its error
/// recorded (`error.BadValue`).
pub fn toPlanes(v: *const Value, width: u32, planes: []u64) error{BadValue}!void {
    assert(planes.len % 2 == 0);
    assert(planes.len != 0);
    assert(@as(u64, planes.len / 2) * 64 >= width);
    @memset(planes, 0);
    const n = planes.len / 2;
    const val = planes[0..n];
    const unk = planes[n..];
    switch (v.format) {
        user.vpiIntVal, user.vpiRealVal, user.vpiTimeVal => {
            const x: u64 = switch (v.format) {
                user.vpiIntVal => @bitCast(@as(i64, v.value.integer)),
                user.vpiRealVal => @bitCast(value_text.roundAway(v.value.real)),
                else => blk: {
                    const tm = v.value.time orelse return badPut("vpiTimeVal with a NULL time");
                    break :blk (@as(u64, tm.high) << 32) | tm.low;
                },
            };
            // Sign-extend across the whole object.
            const fill: u64 = if (v.format != user.vpiTimeVal and @as(i64, @bitCast(x)) < 0) ~@as(u64, 0) else 0;
            for (val, 0..) |*w, k| w.* = if (k == 0) x else fill;
        },
        user.vpiScalarVal => {
            const bit: Bit = switch (v.value.scalar) {
                user.vpi0, user.vpiL => .zero,
                user.vpi1, user.vpiH => .one,
                user.vpiZ => .z,
                user.vpiX => .x,
                else => return badPut("vpiScalarVal outside vpi0/vpi1/vpiX/vpiZ/vpiH/vpiL"),
            };
            value_text.orField(val, 0, @backingInt(bit) & 1, 1, width);
            value_text.orField(unk, 0, @backingInt(bit) >> 1, 1, width);
        },
        user.vpiVectorVal => {
            const vec = v.value.vector orelse return badPut("vpiVectorVal with a NULL vector");
            const words = (width + 31) / 32;
            assert(words <= 2 * n); // two vecvals per plane word
            for (0..words) |k| {
                const a: u64 = @as(u32, @bitCast(vec[k].aval));
                const b: u64 = @as(u32, @bitCast(vec[k].bval));
                const shift: u6 = if (k % 2 == 0) 0 else 32;
                val[k / 2] |= a << shift;
                unk[k / 2] |= b << shift;
            }
        },
        user.vpiBinStrVal, user.vpiOctStrVal, user.vpiHexStrVal => {
            const s = std.mem.span(v.value.str orelse return badPut("a string format with a NULL str"));
            const g: u32 = switch (v.format) {
                user.vpiBinStrVal => 1,
                user.vpiOctStrVal => 3,
                else => 4,
            };
            const m = value_text.lowMask(g);
            for (0..s.len) |k| {
                const c = s[s.len - 1 - k];
                const d: u64, const u: u64 = switch (c) {
                    'x', 'X' => .{ m, m },
                    'z', 'Z', '?' => .{ 0, m },
                    else => .{ std.fmt.charToDigit(c, @as(u8, 1) << @intCast(g)) catch return badPut("a digit outside the format's radix"), 0 },
                };
                value_text.orField(val, k * g, d, g, width);
                value_text.orField(unk, k * g, u, g, width);
            }
        },
        user.vpiDecStrVal => {
            const s = std.mem.span(v.value.str orelse return badPut("vpiDecStrVal with a NULL str"));
            const neg = s.len > 0 and s[0] == '-';
            for (s[@intFromBool(neg)..]) |c| {
                const d = std.fmt.charToDigit(c, 10) catch return badPut("a non-decimal digit in vpiDecStrVal");
                var carry: u128 = d;
                for (val) |*w| {
                    const p = @as(u128, w.*) * 10 + carry;
                    w.* = @truncate(p);
                    carry = p >> 64;
                }
            }
            if (neg) value_text.negate(val);
        },
        user.vpiStringVal => {
            const s = std.mem.span(v.value.str orelse return badPut("vpiStringVal with a NULL str"));
            // The LAST character is the least significant byte.
            for (0..s.len) |k| value_text.orField(val, k * 8, s[s.len - 1 - k], 8, width);
        },
        else => return badPut("a value format vpi_put_value does not read"),
    }
    // Nothing past the object's width.
    if (width % 64 != 0) {
        const m = value_text.lowMask(width % 64);
        val[n - 1] &= m;
        unk[n - 1] &= m;
    }
}

// ---- private ----

/// Whether event `e` is still to land.
fn scheduled(e: Event) bool {
    const st = session.s.state orelse return false;
    return st.scheduler.payloadOf(e.handle) != null;
}

/// Drops the records of events that landed or were cancelled.
fn prune() void {
    const list = &session.s.events.scheduled;
    var kept: usize = 0;
    for (list.items) |e| {
        if (!scheduled(e)) continue;
        list.items[kept] = e;
        kept += 1;
    }
    list.shrinkRetainingCapacity(kept);
}

/// One put's planes, reused (§12.30 copies the value; no put keeps it).
var put_buf: std.ArrayList(u64) = .empty;

/// IEEE 1364-2005 §27.32 a sequential UDP instance takes a put with no
/// delay (old `putUdp`); a combinational one, an instance array (several
/// drivers) or a delayed put is refused.
fn putUdp(t: *const Table, o: Table.Obj, value_p: ?*const Value, mode: c_int) abi.vpiHandle {
    var buf: [property.name_buf_len]u8 = undefined;
    const st = session.s.state orelse return engineFail();
    const r = @backingInt(o);
    if (t.rows.items(.class)[r] != .driver) return engineFail();
    if ((t.propOf(o, Table.k.drivers) orelse 1) != 1) {
        status.fail("NOPUT", "vpi_put_value: `{s}` is an instance array; put onto one element", .{property.fullName(&buf, t, o)});
        return null;
    }
    const at = t.rows.items(.payload)[r];
    if (!st.p.drivers[at].source.udp.sequential) {
        status.fail("NOPUT", "vpi_put_value: `{s}` is a combinational UDP, and only a sequential UDP takes a put", .{property.fullName(&buf, t, o)});
        return null;
    }
    if (mode != user.vpiNoDelay) {
        status.fail("NOPUT", "vpi_put_value: a sequential UDP is set with vpiNoDelay; a delayed put onto one is not implemented", .{});
        return null;
    }
    const v = value_p orelse {
        status.fail("BADVALUE", "vpi_put_value: value_p is NULL", .{});
        return null;
    };
    var planes: [2]u64 = undefined;
    toPlanes(v, 1, &planes) catch return null;
    // §8.1.4: a UDP's output is 0, 1 or x.
    const bit: Bit = switch ((planes[0] & 1) | (planes[1] & 1) << 1) {
        0 => .zero,
        1 => .one,
        else => .x,
    };
    var scratch: std.heap.ArenaAllocator = .init(session.s.gpa);
    defer scratch.deinit();
    std_sim.resolve.putUdp(st, scratch.allocator(), at, bit) catch return engineFail();
    return null;
}

fn oom() abi.vpiHandle {
    status.fail("NOMEM", "vpi_put_value: out of memory", .{});
    return null;
}

fn engineFail() abi.vpiHandle {
    status.fail("ENGINE", "vpi_put_value: the digital engine refused the write", .{});
    return null;
}

fn badPut(why: []const u8) error{BadValue} {
    assert(why.len != 0);
    status.fail("BADVALUE", "vpi_put_value: {s}", .{why});
    return error.BadValue;
}

test "§12.30 toPlanes: an int sign-extends across the object, a time does not" {
    var v: Value = std.mem.zeroes(Value);
    var planes: [4]u64 = undefined;
    v.format = user.vpiIntVal;
    v.value.integer = -2;
    try toPlanes(&v, 72, &planes);
    try std.testing.expectEqualSlices(u64, &.{ std.math.maxInt(u64) - 1, 0xff, 0, 0 }, &planes);
    var tm: abi.Time = .{ .type = user.vpiSimTime, .high = 0xffff_ffff, .low = 0, .real = 0 };
    v.format = user.vpiTimeVal;
    v.value.time = &tm;
    try toPlanes(&v, 72, &planes);
    try std.testing.expectEqualSlices(u64, &.{ 0xffff_ffff_0000_0000, 0, 0, 0 }, &planes);
    v.format = user.vpiRealVal;
    v.value.real = -2.5;
    try toPlanes(&v, 8, planes[0..2]);
    try std.testing.expectEqualSlices(u64, &.{ 0xfd, 0 }, planes[0..2]);
}

test "§12.30 toPlanes: scalars, strings, and the values it refuses" {
    var v: Value = std.mem.zeroes(Value);
    var one_bit: [2]u64 = undefined;
    v.format = user.vpiScalarVal;
    for ([_]struct { c_int, [2]u64 }{
        .{ user.vpi0, .{ 0, 0 } },
        .{ user.vpi1, .{ 1, 0 } },
        .{ user.vpiZ, .{ 0, 1 } },
        .{ user.vpiX, .{ 1, 1 } },
        .{ user.vpiH, .{ 1, 0 } },
        .{ user.vpiL, .{ 0, 0 } },
    }) |case| {
        v.value.scalar = case[0];
        try toPlanes(&v, 1, &one_bit);
        try std.testing.expectEqual(case[1], one_bit);
    }
    v.value.scalar = 9;
    try std.testing.expectError(error.BadValue, toPlanes(&v, 1, &one_bit));
    var planes: [2]u64 = undefined;
    v.format = user.vpiStringVal;
    v.value.str = @constCast("AB");
    try toPlanes(&v, 16, &planes);
    try std.testing.expectEqual([2]u64{ 0x4142, 0 }, planes);
    for ([_]struct { c_int, [:0]const u8 }{
        .{ user.vpiBinStrVal, "102" },
        .{ user.vpiOctStrVal, "8" },
        .{ user.vpiHexStrVal, "g" },
        .{ user.vpiDecStrVal, "12a" },
    }) |case| {
        v.format = case[0];
        v.value.str = @constCast(case[1].ptr);
        try std.testing.expectError(error.BadValue, toPlanes(&v, 8, &planes));
    }
}
