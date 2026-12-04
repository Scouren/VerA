//! §12.30 vpi_put_value: a value written now (vpiNoDelay) onto a row's
//! slot or select, a named event toggled; delayed puts, force and release
//! and the scheduled events they return are V3's. The planes come from
//! `toPlanes` (every Table 12-4 format); the refusal texts are old
//! `src/vpi/value_put.zig`'s.
//! Cites: VAMS-2023 §12.30; IEEE 1364-2005 §27.32, §27.34.
//!
//! Contents:
//! - `pub const Events` (`empty`)
//! - `pub fn live(index: u32, gen: u32) bool`
//! - `pub fn scheduledHandle(h: abi.vpiHandle) bool`
//! - `pub fn freeEvent(index: u32) void`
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
const property = @import("property.zig");
const value_text = @import("value_text.zig");
const systf = @import("systf.zig");
const Program = std_sim.Program;
const Value = abi.Value;
const Bit = std_sim.logic.Bit;

/// The session's scheduled events (`session.s.events`); V3 fills it.
pub const Events = struct {
    pub const empty: Events = .{};
};

/// Whether row `index` at generation `gen` is a live event handle.
pub fn live(index: u32, gen: u32) bool {
    _ = index;
    _ = gen;
    return false;
}

/// §12.30 vpiScheduled of live event handle `h` (V3).
pub fn scheduledHandle(h: abi.vpiHandle) bool {
    _ = h;
    return false;
}

/// `vpi_free_object` of a live event handle: frees the handle, not the event.
pub fn freeEvent(index: u32) void {
    _ = index;
}

/// `session.close`: frees this file's state and every handle it issued.
pub fn reset() void {
    put_buf.clearAndFree(session.s.gpa);
    @import("value.zig").reset();
    session.s.events = .empty;
}

/// §12.30: writes `value_p` onto `obj` as `flags` says.
pub export fn vpi_put_value(obj: abi.vpiHandle, value_p: ?*Value, time_p: ?*const abi.Time, flags: c_int) abi.vpiHandle {
    _ = time_p;
    if (status.refused("vpi_put_value")) return null;
    const mode = flags & ~user.vpiReturnEvent;
    if (mode == user.vpiCancelEvent) {
        status.notBuilt("vpi_put_value");
        return null;
    }
    if (session.s.clock.read_only) {
        status.fail("READONLY", "vpi_put_value: cbReadOnlySynch forbids writing values or scheduling events", .{});
        return null;
    }
    const o = Handles.asObject(obj) orelse {
        status.fail("BADHANDLE", "vpi_put_value: that handle is not an object", .{});
        return null;
    };
    const t = session.s.table.?;
    const r = @backingInt(o);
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
        if (t.rows.items(.class)[r] == .slot) st.trigger(t.rows.items(.payload)[r]) catch return engineFail();
        return null;
    }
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
    switch (mode) {
        user.vpiNoDelay => {},
        user.vpiReleaseFlag, user.vpiForceFlag, user.vpiInertialDelay, user.vpiTransportDelay, user.vpiPureTransportDelay => {
            status.notBuilt("vpi_put_value");
            return null;
        },
        else => {
            status.fail("BADFLAGS", "vpi_put_value: {d} is not a §12.30 delay mode", .{mode});
            return null;
        },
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

/// One put's planes, reused (§12.30 copies the value; no put keeps it).
var put_buf: std.ArrayList(u64) = .empty;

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
