//! §3.2.2 a declared array as one slot (DV1, research/codegen.md T40):
//! Sema lowers an array to one scalar `alloc` per element
//! (`Sema/array.zig`) and an access at a run-time subscript to one `eload`
//! or `eassign` over them. `plan` finds each `Device.arrays` row's slots
//! and maps each such access to its row; `Function` then types the slots
//! as one `[n]T` and writes an access as one indexed read or write.
//! (Sema used to emit a `select` chain over every element, which this
//! file matched back; ESPice's ltra took 523 s through it.)
//! Cites: VAMS-2023 §3.2.2 (an index outside the array reads zero and
//! writes nothing), §5.10.
//!
//! The data, by `data-oriented-design`'s six questions:
//! 1. In: one `Air` and its `Device.arrays`. Out: two columns over its
//!    instructions (`group`, `fuse`) and the `fused` rows.
//! 2. One per device; up to `Air.array_slots_max` slots an
//!    array, past it one buffer slot (`Air.arraySlots`).
//! 3. A group is a `Device.arrays` row (`u32`), a fuse a `fused` row
//!    (`u32`), each with sentinels at the top.
//! 4. Read by instruction while `Function` writes it.
//! 5. Lives for one `generate`.
//! 6. Written once by `plan`, read only after.
//!
//! Contents:
//! - `pub const Group = enum(u32)`, `pub const Fuse = enum(u32)`, `pub const Fused = struct`
//! - `pub fn plan(dg: *DeclGen) DeclGen.Error!void`
//! - `pub fn base(dg: *const DeclGen, slot: u32) ?u32`: the slot's array's first slot

const std = @import("std");
const assert = std.debug.assert;
const Air = @import("air");
const DeclGen = @import("DeclGen.zig");
const Inst = Air.Inst;
const Ref = Inst.Ref;

/// Per instruction: the `Device.arrays` row an `alloc` is an element of.
pub const Group = enum(u32) { none = std.math.maxInt(u32), _ };

/// Per instruction: written as itself (`none`), or as its `fused` row (an
/// `eload` or `eassign`).
pub const Fuse = enum(u32) { none = std.math.maxInt(u32), _ };

/// One element access written as one statement: `k` is the flat index, `v`
/// the value written or the constant an index outside the array reads.
pub const Fused = struct {
    group: u32,
    k: Ref,
    v: Ref,
    kind: enum(u8) { read, write },
};

comptime {
    assert(@sizeOf(Fused) <= 16);
}

/// Fills `dg.group`, `dg.fuse` and `dg.fused`: each `Device.arrays` row's
/// slots, and each `eload` and `eassign` as the row it is written as.
pub fn plan(dg: *DeclGen) DeclGen.Error!void {
    const n = dg.air.instructions.len;
    const arrays = dg.device.arrays.items;
    dg.group = try dg.arena.alloc(Group, n);
    @memset(dg.group, .none);
    dg.fuse = try dg.arena.alloc(Fuse, n);
    @memset(dg.fuse, .none);
    for (arrays, 0..) |a, g| {
        const s = @backingInt(a.slot);
        const slots = Air.arraySlots(a.count);
        if (a.count < 2 or s + slots > n) return dg.fail("array row {d} is not two or more elements in slots of the body", .{g});
        for (dg.group[s..][0..slots], s..) |*x, i| {
            if (dg.air.instructions.items(.tag)[i] != .alloc) return dg.fail("array row {d}'s slots are not consecutive allocs", .{g});
            x.* = @fromBackingInt(@intCast(g));
        }
    }
    var fused: std.ArrayList(Fused) = .empty;
    for (dg.air.instructions.items(.tag), dg.air.instructions.items(.data), 0..) |tag, data, i| {
        const row: Fused = switch (tag) {
            .eload => blk: {
                const x = dg.air.extraData(Air.Elem, data.pl_op.payload).data;
                break :blk .{ .group = try rowOf(dg, x.base, x.count), .k = data.pl_op.operand, .v = x.zero, .kind = .read };
            },
            .eassign => blk: {
                const x = dg.air.extraData(Air.ElemAssign, data.pl_op.payload).data;
                break :blk .{ .group = try rowOf(dg, x.base, x.count), .k = data.pl_op.operand, .v = x.value, .kind = .write };
            },
            else => continue, // else: no other tag indexes an array
        };
        dg.fuse[i] = @fromBackingInt(@intCast(fused.items.len));
        try fused.append(dg.arena, row);
    }
    dg.fused = fused.items;
    assert(dg.fused.len < @backingInt(Fuse.none));
}

/// The `Device.arrays` row whose slots an `eload`/`eassign` names.
fn rowOf(dg: *DeclGen, first: Inst.Index, count: u32) DeclGen.Error!u32 {
    const g = dg.group[@backingInt(first)];
    if (g == .none) return dg.fail("an element access names no declared array", .{});
    const a = dg.device.arrays.items[@backingInt(g)];
    if (a.slot != first or a.count != count) return dg.fail("an element access names part of a declared array", .{});
    return @backingInt(g);
}

/// The first slot of the array slot `slot` is an element of, or null.
pub fn base(dg: *const DeclGen, slot: u32) ?u32 {
    const g = dg.group[slot];
    if (g == .none) return null;
    const b = @backingInt(dg.device.arrays.items[@backingInt(g)].slot);
    assert(b <= slot);
    return b;
}
