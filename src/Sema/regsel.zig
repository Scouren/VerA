//! §7.3.1 a digital `reg` (or digital array) the analog block reads (the old
//! `analog/expr_select.zig` `lowerRegSelect`, `discreteElem`): a constant
//! bit or part select is the grouping shifted to bit 0 and masked to its
//! width; past 32 bits the host carries one more card row per 32-bit word
//! (`<name>__w<k>`). Table 7-1 converts a bit grouping to an integer, and
//! "access of discrete bit groupings with greater than 31 bits is illegal"
//! (E0222). An element of a one-dimensional digital array is a card row of
//! its own, `<name>[k]`.
//! Cites: VAMS-2023 §7.3.1 (Table 7-1), IEEE 1364-2005 §4.2.1.
//!
//! Contents:
//! - `pub const Reg = struct`, `pub const Array = struct`
//! - `pub fn declare(s: *Sema, unit: *Unit, d: Inst.Index, name: []const u8) Allocator.Error!void`
//! - `pub fn declareArray(s: *Sema, unit: *Unit, d: Inst.Index, name: []const u8) Allocator.Error!void`
//! - `pub fn wholeRead(s: *Sema, b: *Block, d: Inst.Index, src: Inst.Ref) Allocator.Error!bool`
//! - `pub fn read(s: *Sema, b: *Block, r: Inst.Ref, src: Inst.Ref) Allocator.Error!?Value`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const expr = @import("expr.zig");
const discrete = @import("discrete.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Unit = Sema.Unit;
const Block = Sema.Block;
const Value = Sema.Value;
const Ref = Air.Inst.Ref;
const Param = Air.Device.Param;

/// A digital `reg`'s packed range: its right-hand bound (the LSB in either
/// direction), whether it ascends, its width, and its word rows past the
/// first (`__w1` on), when wider than 32 bits.
pub const Reg = struct { right: i64, asc: bool, width: u32, words: ?Param.Index = null };

/// A one-dimensional digital array's element rows, `lo` first.
pub const Array = struct { first: Param.Index, lo: i64, len: u32 };

/// The most elements a digital array the analog block reads carries (the
/// old `max_discrete_elems`).
const elems_max: u32 = 4096;

/// After the card row of digital `reg` `d` (`name`): its packed range, and
/// past 32 bits a `<name>__w<k>` row per further word.
pub fn declare(s: *Sema, unit: *Unit, d: Inst.Index, name: []const u8) Allocator.Error!void {
    const vir = unit.vir;
    if (vir.instructions.items(.tag)[@backingInt(d)] != .variable) return;
    const v = decl.payloadOf(vir, Inst.Variable, d);
    if (v.flags.storage != .reg) return;
    const range = (try rangeOf(s, unit, v.range)) orelse return;
    var reg: Reg = .{ .right = range[1], .asc = range[0] < range[1], .width = @intCast(@abs(range[0] - range[1]) + 1) };
    if (reg.width > 32) {
        const n = (reg.width + 31) / 32;
        for (1..n) |k| {
            const row = try discrete.addRow(s, unit, d, try std.fmt.allocPrint(s.arena, "{s}__w{d}", .{ name, k }), .integer);
            if (k == 1) reg.words = row;
        }
    }
    try unit.regs.put(s.arena, d, reg);
}

/// §7.3.1 the element rows `<name>[k]` of digital array `d`, one
/// dimension of constant bounds; any other shape is E0437.
pub fn declareArray(s: *Sema, unit: *Unit, d: Inst.Index, name: []const u8) Allocator.Error!void {
    const vir = unit.vir;
    const v = decl.payloadOf(vir, Inst.Variable, d);
    var dims: std.ArrayList([2]i64) = .empty;
    for (vir.body(v.dims)) |r| if (vir.instructions.items(.tag)[@backingInt(r)] == .range) {
        const x = decl.payloadOf(vir, Inst.Bin, r);
        const a = ((try decl.foldRef(s, unit, x.lhs)) orelse break).asIntExact() orelse break;
        const c = ((try decl.foldRef(s, unit, x.rhs)) orelse break).asIntExact() orelse break;
        try dims.append(s.arena, .{ a, c });
    };
    const len: u64 = if (dims.items.len == 1) @abs(dims.items[0][0] - dims.items[0][1]) + 1 else 0;
    if (dims.items.len != 1 or len > elems_max or unit.guarded.contains(d)) {
        try s.fail(.E0437, unit.file, d.toRef(), "`{s}` is a digital array the analog block reads with more than one dimension, or past {d} elements, or in an explicit D2A event's body", .{ name, elems_max });
        return;
    }
    const lo = @min(dims.items[0][0], dims.items[0][1]);
    var first: ?Param.Index = null;
    for (0..@intCast(len)) |k| {
        const row = try discrete.addRow(s, unit, d, try std.fmt.allocPrint(s.arena, "{s}[{d}]", .{ name, lo + @as(i64, @intCast(k)) }), .integer);
        if (k == 0) first = row;
    }
    try unit.discrete_arrays.put(s.arena, d, .{ .first = first.?, .lo = lo, .len = @intCast(len) });
}

/// E0222 when `d` is a digital `reg` wider than 31 bits read whole; true
/// when it reported.
pub fn wholeRead(s: *Sema, b: *Block, d: Inst.Index, src: Inst.Ref) Allocator.Error!bool {
    const reg = b.unit.regs.get(d) orelse (try regOf(s, b.unit, d)) orelse return false;
    if (reg.width <= 31) return false;
    try s.fail(.E0222, b.unit.file, src, "this analog access reads {d} bits", .{reg.width});
    return true;
}

/// `r`, a bit or part select of a digital `reg` or an element of a digital
/// array; null when `r` is neither (the caller lowers it), `poison` after a
/// diagnostic.
pub fn read(s: *Sema, b: *Block, r: Inst.Ref, src: Inst.Ref) Allocator.Error!?Value {
    const unit = b.unit;
    const vir = unit.vir;
    const i = r.toIndex() orelse return null;
    const tag = vir.instructions.items(.tag)[@backingInt(i)];
    const base_ref, const hi_ref, const lo_ref = switch (tag) {
        .elem => blk: {
            const x = decl.payloadOf(vir, Inst.Bin, i);
            break :blk .{ x.lhs, x.rhs, x.rhs };
        },
        .slice, .slice_up, .slice_down => blk: {
            const x = decl.payloadOf(vir, Inst.Triple, i);
            break :blk .{ x.a, x.b, x.c };
        },
        else => return null, // else: no other instruction has what `read` looks for
    };
    const bi = base_ref.toIndex() orelse return null;
    if (vir.instructions.items(.tag)[@backingInt(bi)] != .decl_ref) return null;
    const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(bi)].decl_tok.decl);
    const name = vir.string(decl.nameOf(vir, d));
    if (tag == .elem) if (unit.discrete_arrays.get(d)) |arr| return try element(s, b, arr, hi_ref);
    const reg = unit.regs.get(d) orelse (try regOf(s, unit, d)) orelse return null;
    const bind = unit.binds.get(d) orelse return null;
    switch (bind) {
        .param, .constant, .slot => {},
        else => return null, // else: no reg value
    }
    if (tag != .elem and tag != .slice) {
        try s.fail(.E0329, unit.file, src, "an indexed part-select of `{s}` read from the analog context", .{name});
        return expr.poison;
    }
    const a = boundOf(s, unit, hi_ref);
    const c = boundOf(s, unit, lo_ref);
    if (a == null or c == null) {
        try s.fail(.E0329, unit.file, src, "a select of `{s}` read from the analog context needs constant bounds", .{name});
        return expr.poison;
    }
    const pa = pos(reg, a.?) orelse return try outside(s, unit, src, name, a.?, reg.width);
    const pb = pos(reg, c.?) orelse return try outside(s, unit, src, name, c.?, reg.width);
    const lo = @min(pa, pb);
    const width = @max(pa, pb) - lo + 1;
    if (width > 31) {
        try s.fail(.E0222, unit.file, src, "this analog access reads {d} bits", .{width});
        return expr.poison;
    }
    // Zero-extended to the grouping's width.
    const mask: i64 = (@as(i64, 1) << @intCast(width)) - 1;
    switch (bind) {
        // A start value the analysis keeps (A.6.2): its bits, folded.
        .constant => |start| {
            const k = s.zcu.intern_pool.indexToKey(start);
            if (k != .int or k.int.storage != .small or lo >= 63) return null;
            return .{ .ref = try int(s, (k.int.storage.small >> @intCast(lo)) & mask), .ty = .integer_type };
        },
        // An analog-side reg: its §3.2 integer holds bits 0 to 31.
        .slot => |slot| {
            if (!slot.ty.eql(.integer_type)) return null;
            // Above bit 31: the literal an `initial` gives it for the whole
            // analysis (A.6.2), folded.
            if (lo + width > 32) {
                const start = unit.initial.get(d) orelse return null;
                const n = start.asIntExact() orelse return null;
                if (lo >= 63) return null;
                return .{ .ref = try int(s, (n >> @intCast(lo)) & mask), .ty = .integer_type };
            }
            const raw = try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = .fromIndex(slot.alloc) } });
            const v = if (lo == 0) raw else try expr.binOp(s, b, .shr, raw, try int(s, lo));
            return .{ .ref = try expr.binOp(s, b, .bitand, v, try int(s, mask)), .ty = .integer_type };
        },
        else => {}, // else: no other expression row has what `read` looks for
    }
    const k0 = lo / 32;
    const k1 = (lo + width - 1) / 32;
    const sh = lo % 32;
    const w0 = word(s, reg, bind.param, k0);
    var v = if (sh == 0) w0 else try expr.binOp(s, b, .shr, w0, try int(s, sh));
    if (k1 != k0) v = try expr.binOp(s, b, .bitor, v, try expr.binOp(s, b, .shl, word(s, reg, bind.param, k1), try int(s, 32 - sh)));
    return .{ .ref = try expr.binOp(s, b, .bitand, v, try int(s, mask)), .ty = .integer_type };
}

// ---- private ----

/// A `reg` variable's packed range, words none (an analog-side value).
fn regOf(s: *Sema, unit: *Unit, d: Inst.Index) Allocator.Error!?Reg {
    const vir = unit.vir;
    if (vir.instructions.items(.tag)[@backingInt(d)] != .variable) return null;
    const v = decl.payloadOf(vir, Inst.Variable, d);
    if (v.flags.storage != .reg or v.dims.len != 0) return null;
    const range = (try rangeOf(s, unit, v.range)) orelse return null;
    return .{ .right = range[1], .asc = range[0] < range[1], .width = @intCast(@abs(range[0] - range[1]) + 1) };
}

/// The folded `[msb, lsb]` of a packed range body, or null.
/// The parameters it reads are §3.4 shape parameters (`checkShape`).
fn rangeOf(s: *Sema, unit: *Unit, body: Vir.Body) Allocator.Error!?[2]i64 {
    const vir = unit.vir;
    for (vir.body(body)) |r| if (vir.instructions.items(.tag)[@backingInt(r)] == .range) {
        var env = try decl.envOf(s, unit);
        defer env.deinit();
        env.shaping += 1;
        const x = decl.payloadOf(vir, Inst.Bin, r);
        const m = ((try env.ref(x.lhs)) orelse return null).asIntExact() orelse return null;
        const l = ((try env.ref(x.rhs)) orelse return null).asIntExact() orelse return null;
        if (s.zcu.instances.items(.parent)[@backingInt(unit.instance)] == .none) try @import("walk.zig").rootShapes(s, &env);
        return .{ m, l };
    };
    return null;
}

fn boundOf(s: *Sema, unit: *Unit, r: Inst.Ref) ?i64 {
    const c = (decl.foldRef(s, unit, r) catch return null) orelse return null;
    return c.asIntExact();
}

/// Where bit `k` sits above the LSB (IEEE 1364-2005 §4.2.1), or null
/// outside the range.
fn pos(r: Reg, k: i64) ?u32 {
    assert(r.width != 0);
    const d = if (r.asc) r.right - k else k - r.right;
    if (d < 0 or d >= r.width) return null;
    return @intCast(d);
}

/// Word `k` of the reg: its own row (bits 0 to 31), then `__w<k>`.
fn word(s: *Sema, reg: Reg, row: Param.Index, k: u32) Ref {
    if (k == 0) return s.param_args.items[@backingInt(row)].ref;
    return s.param_args.items[@backingInt(reg.words.?) + k - 1].ref;
}

fn int(s: *Sema, v: i64) Allocator.Error!Ref {
    return .fromIntern(try decl.intern(s, .{ .int = v }));
}

fn outside(s: *Sema, unit: *Unit, src: Inst.Ref, name: []const u8, k: i64, w: u32) Allocator.Error!Value {
    try s.fail(.E0310, unit.file, src, "bit {d} lies outside `{s}`'s {d}-bit range", .{ k, name, w });
    return expr.poison;
}

/// §7.3.1 `name[index]` of a digital array: a constant index is that
/// element's row (0 outside the bounds); a run-time one a select over all.
fn element(s: *Sema, b: *Block, arr: Array, sub: Inst.Ref) Allocator.Error!Value {
    const row = struct {
        fn at(sm: *Sema, a: Array, k: u32) Ref {
            return sm.param_args.items[@backingInt(a.first) + k].ref;
        }
    };
    if (boundOf(s, b.unit, sub)) |k| {
        if (k < arr.lo or k >= arr.lo + arr.len) return .{ .ref = try int(s, 0), .ty = .integer_type };
        return .{ .ref = row.at(s, arr, @intCast(k - arr.lo)), .ty = .integer_type };
    }
    const idx = try expr.coerce(s, b, try expr.lower(s, b, sub), .integer_type);
    var out = try int(s, 0);
    for (0..arr.len) |k| {
        const eq = try expr.binOp(s, b, .ieq, idx, try int(s, arr.lo + @as(i64, @intCast(k))));
        const pl = try s.air.addExtra(s.gpa, Air.Bin{ .lhs = row.at(s, arr, @intCast(k)), .rhs = out });
        out = try s.addInst(b, .{ .tag = .select, .data = .{ .pl_op = .{ .operand = eq, .payload = pl } } });
    }
    return .{ .ref = out, .ty = .integer_type };
}
