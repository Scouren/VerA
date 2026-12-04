//! What a VPI object model reads beside the analysed device: each lowered
//! instance's bindings (`Sema.units`, freed with the analysis arena
//! otherwise) and each user system call's source, copied out into
//! `Analysis.vpi` when `zcu.vpi` (research/plan/vpi.md §C5).
//! Cites: VAMS-2023 §11.6, §12.32.
//!
//! Contents:
//! - `pub fn exportUnits(s: *Sema, gpa: Allocator) Allocator.Error!Sema.Vpi`
//! - `pub fn call(s: *Sema, b: *const Sema.Block, src: Vir.Inst.Ref, task: bool) Allocator.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const Sema = @import("../Sema.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;

/// `s.units` and `s.vpi_calls` as `Analysis.vpi`: each unit's bindings
/// sorted by declaration (a `Bind.array`'s slices copied), all in one arena
/// the caller frees with `Analysis.deinit`.
pub fn exportUnits(s: *Sema, gpa: Allocator) Allocator.Error!Sema.Vpi {
    var arena_state: std.heap.ArenaAllocator = .init(gpa);
    errdefer arena_state.deinit();
    const arena = arena_state.allocator();
    const units = try arena.alloc(Sema.VpiUnit, s.units.items.len);
    for (units, s.units.items) |*out, *u| {
        const decls = try arena.alloc(Inst.Index, u.binds.count());
        var it = u.binds.keyIterator();
        var n: usize = 0;
        while (it.next()) |k| : (n += 1) decls[n] = k.*;
        assert(n == decls.len);
        std.mem.sortUnstable(Inst.Index, decls, {}, struct {
            fn lt(_: void, a: Inst.Index, b: Inst.Index) bool {
                return @backingInt(a) < @backingInt(b);
            }
        }.lt);
        const binds = try arena.alloc(Sema.Bind, decls.len);
        for (decls, binds) |d, *b| {
            b.* = u.binds.get(d).?;
            if (b.* == .array) b.array = .{
                .slots = try arena.dupe(@TypeOf(b.array.slots[0]), b.array.slots),
                .dims = try arena.dupe([2]i64, b.array.dims),
                .ty = b.array.ty,
            };
        }
        out.* = .{ .instance = u.instance, .decls = decls, .binds = binds, .vec_rows = try arena.dupe(@TypeOf(u.vec_rows.items[0]), u.vec_rows.items) };
    }
    const calls = try arena.dupe(Sema.VpiCall, s.vpi_calls.items);
    assert(calls.len == s.device.systf.len);
    return .{ .arena = arena_state.state, .units = units, .calls = calls };
}

/// Records the user call `device.systf` just gained (its row is the last),
/// made by `b`'s instance at `call_sys` `src`; a no-op unless `zcu.vpi`.
pub fn call(s: *Sema, b: *const Sema.Block, src: Inst.Ref, task: bool) Allocator.Error!void {
    if (!s.zcu.vpi) return;
    try s.vpi_calls.append(s.arena, .{ .instance = b.unit.instance, .src = src.toIndex().?, .task = task });
    assert(s.vpi_calls.items.len == s.device.systf.len);
}
