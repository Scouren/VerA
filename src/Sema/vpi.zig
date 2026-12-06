//! What a VPI object model reads beside the analysed device: each lowered
//! instance's bindings (`Sema.units`, freed with the analysis arena
//! otherwise) and each user system call's source, copied out into
//! `Analysis.vpi` when `zcu.vpi` (research/plan/vpi.md §C5).
//! Cites: VAMS-2023 §11.6, §12.32.
//!
//! Contents:
//! - `pub fn exportUnits(s: *Sema, gpa: Allocator) Allocator.Error!Sema.Vpi`
//! - `pub fn call(s: *Sema, b: *const Sema.Block, src: Vir.Inst.Ref, task: bool) Allocator.Error!void`
//! - `pub const Slots`, `pub fn share(s: *Sema, b: *Sema.Block, row: Device.Contribution.Index) Allocator.Error!?Slots`
//! - `pub fn accumulate(s: *Sema, b: *Sema.Block, slot: Air.Inst.Index, v: Air.Inst.Ref) Allocator.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const expr = @import("expr.zig");
const eval = @import("eval.zig");
const Device = Air.Device;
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
                .len = b.array.len,
                .dims = try arena.dupe([2]i64, b.array.dims),
                .ty = b.array.ty,
            };
        }
        out.* = .{ .instance = u.instance, .decls = decls, .binds = binds, .vec_rows = try arena.dupe(@TypeOf(u.vec_rows.items[0]), u.vec_rows.items), .attrs = try unitAttrs(s, u, arena) };
    }
    const calls = try arena.dupe(Sema.VpiCall, s.vpi_calls.items);
    assert(calls.len == s.device.systf.len);
    return .{ .arena = arena_state.state, .units = units, .calls = calls };
}

/// §2.9 every attribute spec of unit `u` folded in its scope (no value is
/// 1): the module's own, each instance's (folded here, in the parent),
/// each declaration's, each analog block's and each statement's.
fn unitAttrs(s: *Sema, u: *Sema.Unit, arena: Allocator) Allocator.Error![]const Sema.VpiAttr {
    var out: std.ArrayList(Sema.VpiAttr) = .empty;
    var env = try decl.envOf(s, u);
    defer env.deinit();
    const x = u.vir;
    const zcu = s.zcu;
    const d = zcu.instances.items(.module)[@backingInt(u.instance)];
    try specs(&env, x, zcu.declRow(d).inst, pl(x, Inst.Module, zcu.declRow(d).inst).attrs, &out, arena);
    for ([_]Vir.Body{ u.module.ports, u.module.params, u.module.body }) |b| for (x.body(b)) |i| {
        const list: Vir.List(Inst.Attr) = switch (x.instructions.items(.tag)[@backingInt(i)]) {
            .io => pl(x, Inst.Io, i).attrs,
            .net => pl(x, Inst.Net, i).attrs,
            .variable => pl(x, Inst.Variable, i).attrs,
            .param => pl(x, Inst.Param, i).attrs,
            .instance => pl(x, Inst.Instance, i).attrs,
            .analog => {
                const p = pl(x, Inst.Process, i);
                try specs(&env, x, i, p.attrs, &out, arena);
                try blockSpecs(&env, x, p.body, &out, arena, 0);
                continue;
            },
            else => continue, // else: an item Vir keeps no specs on
        };
        try specs(&env, x, i, list, &out, arena);
    };
    return out.items;
}

/// A block's specs in `b` and below (an AstGen wrapper's: its statement's).
fn blockSpecs(env: *eval.Env, x: *const Vir, b: Vir.Body, out: *std.ArrayList(Sema.VpiAttr), arena: Allocator, depth: u32) Allocator.Error!void {
    if (depth >= eval.eval_depth_max) return;
    for (x.body(b)) |i| switch (x.instructions.items(.tag)[@backingInt(i)]) {
        .block => {
            const blk = pl(x, Inst.Block, i);
            try specs(env, x, i, blk.attrs, out, arena);
            try blockSpecs(env, x, blk.body, out, arena, depth + 1);
        },
        .condbr => {
            const c = pl(x, Inst.CondBr, i);
            try blockSpecs(env, x, c.then, out, arena, depth + 1);
            try blockSpecs(env, x, c.@"else", out, arena, depth + 1);
        },
        else => {}, // else: no block below it here
    };
}

fn pl(x: *const Vir, comptime T: type, i: Inst.Index) T {
    return x.extraData(T, x.instructions.items(.data)[@backingInt(i)].pl_node.payload_index);
}

fn specs(env: *eval.Env, x: *const Vir, key: Inst.Index, list: Vir.List(Inst.Attr), out: *std.ArrayList(Sema.VpiAttr), arena: Allocator) Allocator.Error!void {
    for (x.list(Inst.Attr, list)) |a| {
        const b = x.body(a.value);
        var value: ?eval.Const = if (b.len == 0) .{ .int = 1 } else try env.ref(b[b.len - 1].toRef());
        if (value) |v| if (v == .str) {
            value = .{ .str = try arena.dupe(u8, v.str) };
        };
        try out.append(arena, .{ .key = key, .value = value });
    }
}

/// Records the user call `device.systf` just gained (its row is the last),
/// made by `b`'s instance at `call_sys` `src`; a no-op unless `zcu.vpi`.
pub fn call(s: *Sema, b: *const Sema.Block, src: Inst.Ref, task: bool) Allocator.Error!void {
    if (!s.zcu.vpi) return;
    try s.vpi_calls.append(s.arena, .{ .instance = b.unit.instance, .src = src.toIndex().?, .task = task });
    assert(s.vpi_calls.items.len == s.device.systf.len);
}

/// One share's two slots.
pub const Slots = struct { resist: Air.Inst.Index, react: Air.Inst.Index };

/// §5.4.1 the share of `row` that `b`'s instance's `<+` also adds to, or
/// null: none unless `zcu.vpi` and the row is written by two instances
/// (old `accum.unitAccum`). When a second instance first writes the row,
/// the opener's share is made too, seeded with what the row holds so far
/// (all the opener's).
/// ponytail: §5.6.1.2 charge sites and §5.6.1.3 discards are not split per
/// instance; add them when a fixture reads a shared row's reactive flow.
pub fn share(s: *Sema, b: *Sema.Block, row: Device.Contribution.Index) Allocator.Error!?Slots {
    if (!s.zcu.vpi) return null;
    const d = &s.device;
    const me = decl.rowInstance(b.unit.instance);
    const opener = d.contributions.items(.instance)[@backingInt(row)];
    var shared = false;
    for (d.shares.items(.row), d.shares.items(.instance), d.shares.items(.resist), d.shares.items(.react)) |r, inst, resist, react| {
        if (r != row) continue;
        if (inst == me) return .{ .resist = resist, .react = react };
        shared = true;
    }
    if (!shared and opener == me) return null;
    if (!shared) {
        const own = try addShare(s, row, opener);
        const c = d.contributions.get(@backingInt(row));
        try accumulate(s, b, own.resist, try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = .fromIndex(c.resist) } }));
        try accumulate(s, b, own.react, try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = .fromIndex(c.react) } }));
    }
    const mine = try addShare(s, row, me);
    assert(d.shares.len >= 2);
    return mine;
}

/// `slot += v` in `b`.
pub fn accumulate(s: *Sema, b: *Sema.Block, slot: Air.Inst.Index, v: Air.Inst.Ref) Allocator.Error!void {
    const old = try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = .fromIndex(slot) } });
    const sum = try expr.binOp(s, b, .fadd, old, v);
    _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(slot), .rhs = sum } } });
}

fn addShare(s: *Sema, row: Device.Contribution.Index, inst: Device.Instance) Allocator.Error!Slots {
    const slots: Slots = .{ .resist = try decl.addAlloc(s, .real_type), .react = try decl.addAlloc(s, .real_type) };
    try s.device.shares.append(s.gpa, .{ .row = row, .instance = inst, .resist = slots.resist, .react = slots.react });
    return slots;
}
