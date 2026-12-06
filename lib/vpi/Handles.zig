//! The handle trust boundary: a `vpiHandle` from C -> the row VerA issued
//! it for, or null. A handle is 64 bits (a kind, a row, a generation),
//! never a pointer, so nothing is read through one before `decode` and the
//! owner's generation check prove it ours. Also §12.3 vpi_compare_objects
//! and §12.4 vpi_free_object over every handle kind.
//! Cites: VAMS-2023 §11.3.1, §12.3, §12.4, §12.30; IEEE 1364-2005 §27.35.
//!
//! Contents:
//! - `pub const Kind`, `pub const Handle`
//! - `pub fn encode(kind: Kind, index: u32, gen: u32) abi.vpiHandle`
//! - `pub fn decode(h: abi.vpiHandle) ?Handle`
//! - `pub fn object(o: Table.Obj) abi.vpiHandle`
//! - `pub fn asObject(h: abi.vpiHandle) ?Table.Obj`
//! - `pub fn describe(h: abi.vpiHandle) []const u8`
//! - `pub fn Pool(comptime T: type) type` (`empty`, `capacity`, `Error`, `add`, `get`, `remove`, `deinit`)
//! - `pub fn vpi_compare_objects(obj1: abi.vpiHandle, obj2: abi.vpiHandle) c_int`
//! - `pub fn vpi_free_object(obj: abi.vpiHandle) c_int`
//! - `pub fn vpi_release_handle(obj: abi.vpiHandle) c_int`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const Table = @import("vpi_table");
const abi = @import("abi.zig");
const session = @import("session.zig");
const status = @import("status.zig");
const traverse = @import("traverse.zig");
const callback = @import("callback.zig");
const value_put = @import("value_put.zig");
const systf = @import("systf.zig");
const run = @import("run.zig");
const delays = @import("delays.zig");
const analog_call = @import("analog_call.zig");

pub const Kind = enum(u4) { invalid = 0, object, iter, cb, event, systf, queue, impath, deriv };

/// A vpiHandle's 64 bits. Kind 0 is never issued, so no handle is NULL.
pub const Handle = packed struct(u64) { kind: Kind, index: u28, gen: u32 };
comptime {
    assert(@bitSizeOf(usize) == 64); // the library is not built for 32-bit or wasm targets
}

/// The handle of row `index` of `kind`'s owner at generation `gen`.
pub fn encode(kind: Kind, index: u32, gen: u32) abi.vpiHandle {
    assert(kind != .invalid);
    assert(index < Table.objects_max);
    const h: Handle = .{ .kind = kind, .index = @intCast(index), .gen = gen };
    return @ptrFromInt(@as(u64, @bitCast(h)));
}

/// `h`'s fields; null for NULL or a kind outside the enum. Says nothing of
/// whether the row is live: that is the owner's check.
pub fn decode(h: abi.vpiHandle) ?Handle {
    const bits: u64 = @intFromPtr(h orelse return null);
    const kind = std.enums.fromInt(Kind, @as(u4, @truncate(bits))) orelse return null;
    if (kind == .invalid) return null;
    return @bitCast(bits);
}

/// The generation every object handle carries: one object, one handle value,
/// and a small integer cast to a handle (`(vpiHandle)1`) is never one.
pub const object_gen: u32 = 0x5650_4930;

/// One object, one handle value (generation `object_gen`).
pub fn object(o: Table.Obj) abi.vpiHandle {
    assert(o != .none);
    return encode(.object, @backingInt(o), object_gen);
}

/// `h` as a row of the open table, or null.
pub fn asObject(h: abi.vpiHandle) ?Table.Obj {
    const d = decode(h) orelse return null;
    if (d.kind != .object or d.gen != object_gen) return null;
    const t = session.s.table orelse return null;
    if (d.index >= t.rows.len) return null;
    return @fromBackingInt(@as(u32, d.index));
}

/// How an invalid handle is named in a message. Never reads through it.
pub fn describe(h: abi.vpiHandle) []const u8 {
    const name = if (h == null) "NULL" else "that handle";
    assert(name.len != 0);
    return name;
}

/// A generation-checked table of `T` (iterators, callbacks, events, ...): a live row
/// has an odd generation; `remove` makes it even and puts the row on the free list.
pub fn Pool(comptime T: type) type {
    return struct {
        items: std.ArrayList(T) = .empty,
        gens: std.ArrayList(u32) = .empty,
        free: std.ArrayList(u32) = .empty,

        const Self = @This();
        pub const empty: Self = .{};
        pub const capacity: u32 = 1 << 20;
        pub const Error = Allocator.Error || error{TooManyHandles};

        /// A live row holding `v`, and the generation its handle carries.
        pub fn add(p: *Self, gpa: Allocator, v: T) Error!struct { index: u32, gen: u32 } {
            assert(p.items.items.len == p.gens.items.len);
            try p.free.ensureTotalCapacity(gpa, p.items.items.len + 1);
            const index: u32 = p.free.pop() orelse grow: {
                if (p.items.items.len >= capacity) return error.TooManyHandles;
                try p.items.append(gpa, v);
                try p.gens.append(gpa, 0);
                break :grow @intCast(p.items.items.len - 1);
            };
            p.items.items[index] = v;
            p.gens.items[index] +%= 1;
            assert(p.gens.items[index] % 2 == 1);
            return .{ .index = index, .gen = p.gens.items[index] };
        }

        /// The live row `index` at generation `gen`, or null.
        pub fn get(p: *Self, index: u32, gen: u32) ?*T {
            if (index >= p.items.items.len) return null;
            if (p.gens.items[index] != gen or gen % 2 == 0) return null;
            return &p.items.items[index];
        }

        /// Ends live row `index`: every handle to it goes stale.
        pub fn remove(p: *Self, index: u32) void {
            assert(p.gens.items[index] % 2 == 1);
            p.gens.items[index] +%= 1;
            p.free.appendAssumeCapacity(index);
            assert(p.free.items.len <= p.items.items.len);
        }

        pub fn deinit(p: *Self, gpa: Allocator) void {
            p.items.deinit(gpa);
            p.gens.deinit(gpa);
            p.free.deinit(gpa);
            p.* = .empty;
        }
    };
}

/// "Handle equivalence can not be determined with a C `==` comparison."
/// Two invalid handles are not "the same object": that is FALSE plus an
/// error, not TRUE.
pub export fn vpi_compare_objects(obj1: abi.vpiHandle, obj2: abi.vpiHandle) c_int {
    if (status.refused("vpi_compare_objects")) return 0;
    if (!issued(obj1)) {
        status.fail("BADHANDLE", "vpi_compare_objects: {s} is not a handle VerA issued", .{describe(obj1)});
        return 0;
    }
    if (!issued(obj2)) {
        status.fail("BADHANDLE", "vpi_compare_objects: {s} is not a handle VerA issued", .{describe(obj2)});
        return 0;
    }
    // One handle value is one identity: the bits are the row.
    return @intFromBool(obj1 == obj2);
}

/// "It shall generally be used to free memory created for iterator objects."
/// Freeing an iterator frees it and invalidates the handle; freeing an event
/// frees the handle, not the event (§12.30); every other live handle is a
/// no-op returning TRUE.
pub export fn vpi_free_object(obj: abi.vpiHandle) c_int {
    if (status.refused("vpi_free_object")) return 0;
    if (!issued(obj)) {
        status.fail("BADHANDLE", "vpi_free_object: {s} is not a handle VerA issued", .{describe(obj)});
        return 0;
    }
    const d = decode(obj).?;
    switch (d.kind) {
        .iter => traverse.freeIter(d.index),
        .event => value_put.freeEvent(d.index),
        .object, .cb, .systf, .queue, .impath, .deriv => {},
        .invalid => unreachable, // `decode` never yields it
    }
    return 1;
}

/// IEEE 1364-2005's later spelling of `vpi_free_object`; same contract.
pub export fn vpi_release_handle(obj: abi.vpiHandle) c_int {
    const ok = vpi_free_object(obj);
    assert(ok == 0 or ok == 1);
    assert(ok == 1 or status.vpi_chk_error(null) != 0);
    return ok;
}

// ---- private ----

/// Whether `h` is a live handle of any kind: each kind's owner checks its
/// own row and generation.
fn issued(h: abi.vpiHandle) bool {
    const d = decode(h) orelse return false;
    return switch (d.kind) {
        .object => asObject(h) != null,
        .iter => traverse.live(d.index, d.gen),
        .cb => callback.live(d.index, d.gen),
        .event => value_put.live(d.index, d.gen),
        .systf => systf.live(d.index, d.gen),
        .queue => run.live(d.index, d.gen),
        .impath => delays.live(d.index, d.gen),
        .deriv => analog_call.live(d.index, d.gen),
        .invalid => unreachable, // `decode` never yields it
    };
}

test "encode and decode round-trip every kind; NULL and kind 0 decode to null" {
    for (std.enums.values(Kind)[1..]) |kind| {
        const d = decode(encode(kind, 12345, 0xdead_beef)).?;
        try std.testing.expectEqual(kind, d.kind);
        try std.testing.expectEqual(@as(u28, 12345), d.index);
        try std.testing.expectEqual(@as(u32, 0xdead_beef), d.gen);
    }
    try std.testing.expectEqual(@as(?Handle, null), decode(null));
    try std.testing.expectEqual(@as(?Handle, null), decode(@ptrFromInt(0x100)));
    try std.testing.expectEqual(@as(?Handle, null), decode(@ptrFromInt(0x10f)));
}

test "Pool: a removed row's handle goes stale, and the reused row has a new generation" {
    const gpa = std.testing.allocator;
    var p: Pool(u8) = .empty;
    defer p.deinit(gpa);
    const a = try p.add(gpa, 1);
    const b = try p.add(gpa, 2);
    try std.testing.expectEqual(@as(u8, 2), p.get(b.index, b.gen).?.*);
    p.remove(a.index);
    try std.testing.expectEqual(@as(?*u8, null), p.get(a.index, a.gen));
    const c = try p.add(gpa, 3);
    try std.testing.expectEqual(a.index, c.index);
    try std.testing.expect(c.gen != a.gen);
    try std.testing.expectEqual(@as(?*u8, null), p.get(a.index, a.gen));
    try std.testing.expectEqual(@as(u8, 3), p.get(c.index, c.gen).?.*);
}
