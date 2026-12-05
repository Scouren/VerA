//! §5.10.3.3 a timer's latest controls: "the next event will be scheduled
//! based on the latest value of the start_time and period". The event is
//! judged by its arguments where it stands; its own body, or a later
//! statement, may then assign what they read. So a `timer()` call in, and
//! at the end of the analog blocks its start and period lowered once more
//! into two slots (`Air.Device.timers`) `updateState` schedules from, when
//! something they read was assigned since (the old `analog/timer.zig`). An
//! operand with an effect, or with a value that belongs to its place in the
//! body (a probe, an operator), runs once: the second lowering reads what
//! the first one kept.
//! Cites: VAMS-2023 §4.7.2.3, §5.10.3.3.
//!
//! Contents:
//! - `pub const Site = struct`, `pub const Once`
//! - `pub fn call(s: *Sema, b: *Block, i: Inst.Index) Allocator.Error!Value`
//! - `pub fn finish(s: *Sema, b: *Block) Allocator.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const expr = @import("expr.zig");
const func = @import("func.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const SysFn = vams.SysFn;
const Block = Sema.Block;
const Value = Sema.Value;

/// The calls of one timer's start and period that run once, each with the
/// slot its value was kept in.
pub const Once = std.AutoHashMapUnmanaged(Inst.Index, Sema.Slot);

/// A `timer()` call left for `finish`, and the scope its arguments read in.
pub const Site = struct {
    call: Air.Inst.Index,
    unit: *Sema.Unit,
    /// The unit's names at the call: a genvar is bound only while its
    /// generate scheme is walked (§6.6).
    binds: std.AutoHashMapUnmanaged(Inst.Index, Sema.Bind),
    gen_path: []const u8,
    block_path: []const u8,
    /// start_time and period; `.none` for an absent period.
    args: [2]Inst.Ref,
    once: Once,
};

/// Call `i`, an operand of the timer being lowered (`s.timer_once`): lowered
/// as any call when it is `pure`, else run once and its value kept.
pub fn call(s: *Sema, b: *Block, i: Inst.Index) Allocator.Error!Value {
    const once = s.timer_once.?;
    if (once.get(i)) |slot| return .{ .ref = try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = .fromIndex(slot.alloc) } }), .ty = slot.ty };
    if (try pure(s, b.unit.vir, i)) return expr.callOf(s, b, i);
    s.timer_once = null;
    defer s.timer_once = once;
    const v = try expr.callOf(s, b, i);
    const slot: Sema.Slot = .{ .alloc = try decl.addAlloc(s, v.ty), .ty = v.ty };
    _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(slot.alloc), .rhs = v.ref } } });
    try once.put(s.arena, i, slot);
    return v;
}

/// Lowers every deferred timer's latest controls at the end of `b` (the
/// main body), and records those that can differ from what it was judged by.
pub fn finish(s: *Sema, b: *Block) Allocator.Error!void {
    assert(b.parent == null);
    assert(s.timer_once == null);
    if (s.timers.items.len == 0) return;
    const saved_unit = b.unit;
    const saved_gen = s.gen_path;
    const saved_path = b.path;
    defer {
        b.unit = saved_unit;
        s.gen_path = saved_gen;
        b.path = saved_path;
    }
    const last = try lastWrites(s);
    for (s.timers.items) |*site| {
        b.unit = site.unit;
        s.gen_path = site.gen_path;
        b.path = site.block_path;
        std.mem.swap(@TypeOf(site.binds), &site.unit.binds, &site.binds);
        defer std.mem.swap(@TypeOf(site.binds), &site.unit.binds, &site.binds);
        const first = s.air.instructions.len;
        const failed = s.zcu.failed.len;
        var latest = b.child();
        var v: [2]Air.Inst.Ref = undefined;
        {
            s.timer_once = &site.once;
            defer s.timer_once = null;
            for (site.args, &v) |a, *r| r.* = if (a == .none) .fromIntern(.zero_real) else try expr.coerce(s, &latest, try expr.lower(s, &latest, a), .real);
        }
        // The statement reported its own findings.
        s.zcu.failed.shrinkRetainingCapacity(failed);
        if (!moved(s, last, site.call, first)) continue;
        var slots: [2]Air.Inst.Index = undefined;
        for (v, &slots) |r, *slot| {
            slot.* = try decl.addAlloc(s, .real);
            _ = try s.addInst(&latest, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(slot.*), .rhs = r } } });
        }
        try b.insts.appendSlice(s.arena, latest.insts.items);
        try s.device.timers.append(s.gpa, .{ .call = site.call, .start = slots[0], .period = slots[1] });
    }
    assert(s.device.timers.items.len <= s.timers.items.len);
}

// ---- private ----

/// Whether call `i` gives the same value for the same operands wherever it
/// runs and does nothing else: a §4.3 function, a conversion, a query, or a
/// user function of inputs alone whose body holds only such calls.
fn pure(s: *Sema, vir: *const Vir, i: Inst.Index) Allocator.Error!bool {
    if (vir.instructions.items(.tag)[@backingInt(i)] == .call_sys) return pureSys(vir, i);
    var seen: std.AutoArrayHashMapUnmanaged(Inst.Index, void) = .empty;
    try seen.put(s.arena, func.calleeOf(vir, i) orelse return false, {});
    // Bounded: each function of the module enters once.
    var k: usize = 0;
    while (k < seen.count()) : (k += 1) {
        const fd = decl.payloadOf(vir, Inst.Function, seen.keys()[k]);
        if (!fd.flags.analog) return false;
        for (vir.body(fd.formals)) |formal| if (vir.instructions.items(.tag)[@backingInt(formal)] == .io)
            if (decl.payloadOf(vir, Inst.Io, formal).flags.dir != .input) return false;
        if (!try pureBody(s, vir, fd.body, &seen, 0)) return false;
    }
    return true;
}

/// Per instruction so far, for an `alloc`: the last one that writes it, or 0.
/// A call that takes a slot writes it (a §9.13 seed).
fn lastWrites(s: *Sema) Allocator.Error![]const u32 {
    const last = try s.arena.alloc(u32, s.air.instructions.len);
    @memset(last, 0);
    const tags = s.air.instructions.items(.tag);
    for (tags, s.air.instructions.items(.data), 0..) |tag, data, i| switch (tag) {
        .assign => last[@backingInt(data.bin_op.lhs.toIndex().?)] = @intCast(i),
        // `Air.ElemAssign`: base, count, value. Any element may be written.
        .eassign => {
            const x = s.air.extra.items[data.pl_op.payload..][0..2];
            for (x[0]..x[0] + Air.arraySlots(x[1])) |e| last[e] = @intCast(i);
        },
        .call => {
            const at = data.ty_pl.payload;
            const args_len = s.air.extra.items[at + std.meta.fieldIndex(Air.Call, "args_len").?];
            const args: []const Air.Inst.Ref = @ptrCast(s.air.extra.items[at + @typeInfo(Air.Call).@"struct".field_names.len ..][0..args_len]);
            for (args) |a| if (a.toIndex()) |o| if (tags[@backingInt(o)] == .alloc) {
                last[@backingInt(o)] = @intCast(i);
            };
        },
        else => {}, // else: no other tag writes a slot
    };
    return last;
}

/// Whether an instruction from `first` on reads a slot written after `at`.
fn moved(s: *const Sema, last: []const u32, at: Air.Inst.Index, first: usize) bool {
    assert(first <= s.air.instructions.len);
    for (s.air.instructions.items(.tag)[first..], s.air.instructions.items(.data)[first..]) |tag, data| {
        // `Air.Elem`, `Air.ElemAssign`: base, count. An element read reads
        // every element; an element write keeps every one it does not name.
        const slots: [2]u32 = switch (tag) {
            .load => .{ @backingInt(data.un_op.toIndex().?), 1 },
            .eload, .eassign => .{ s.air.extra.items[data.pl_op.payload], Air.arraySlots(s.air.extra.items[data.pl_op.payload + 1]) },
            else => continue, // else: no other tag reads a slot
        };
        // A slot past `last` is the second lowering's own.
        for (slots[0]..slots[0] + slots[1]) |slot| if (slot < last.len and last[slot] > @backingInt(at)) return true;
    }
    return false;
}

fn pureSys(vir: *const Vir, i: Inst.Index) bool {
    const tag = SysFn.Tag.fromName(vir.string(decl.payloadOf(vir, Inst.SysCall, i).name)) orelse return false;
    return switch (SysFn.get(tag).family) {
        .math, .convert => true,
        .query => tag != .@"$value$plusargs" and tag != .potential and tag != .flow,
        .analog_op, .event, .display, .simctl, .file_out, .file_func, .string, .random, .kernel => false,
    };
}

/// Whether body `vb` and those nested in it hold no effect; the functions
/// they call join `seen`.
fn pureBody(s: *Sema, vir: *const Vir, vb: Vir.Body, seen: *std.AutoArrayHashMapUnmanaged(Inst.Index, void), depth: u32) Allocator.Error!bool {
    if (depth > expr.depth_max) return false;
    for (vir.body(vb)) |i| switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .contrib, .contrib_indirect, .event_wait, .trigger, .disable => return false,
        .call_sys => if (!pureSys(vir, i)) return false,
        .call => try seen.put(s.arena, func.calleeOf(vir, i) orelse return false, {}),
        .case => {
            for (vir.list(Inst.Arm, decl.payloadOf(vir, Inst.Case, i).arms)) |arm| if (!try pureBody(s, vir, arm.body, seen, depth + 1)) return false;
        },
        inline else => |t| if (comptime Inst.dataKind(t) == .pl_node) { // else: every other instruction by its own tag (comptime)
            const P = Inst.Payload(t);
            if (P != void) {
                const p = decl.payloadOf(vir, P, i);
                inline for (@typeInfo(P).@"struct".field_names) |name| if (@FieldType(P, name) == Vir.Body) {
                    if (!try pureBody(s, vir, @field(p, name), seen, depth + 1)) return false;
                };
            }
        },
    };
    return true;
}
