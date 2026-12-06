//! §3.2.2/§5.7 aggregates (the old `analog/slice.zig`, `shape.zig`
//! `flattenPattern`, `assign.zig` `lowerAssign`): a run of array cells (a
//! whole array, a sub-array of fewer subscripts, a constant part-select)
//! in; its values loaded, or an aggregate right-hand side (another run, an
//! assignment pattern `'{a, b}`, `'{n{a, b}}`, nested per dimension)
//! flattened row-major and stored, out. Every value is computed before any
//! cell is written, so `A = '{A[1], A[0]}` swaps.
//! Cites: VAMS-2023 §3.2.2, §4.2.12, §5.7, A.8.1.
//!
//! Contents:
//! - `pub const Cells = struct`
//! - `pub fn cellsOf(s: *Sema, b: *Block, r: Inst.Ref, src: Inst.Ref) Allocator.Error!?Cells`
//! - `pub fn assign(s: *Sema, b: *Block, lhs: Inst.Ref, rhs: Inst.Ref, src: Inst.Ref) Allocator.Error!bool`
//! - `pub fn loadCell(s: *Sema, b: *Block, c: Cells, k: u32) Allocator.Error!Air.Inst.Ref`, `pub fn storeCell`
//! - `pub fn valuesOf`, `pub fn ofArray`, `pub fn patternCount`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const expr = @import("expr.zig");
const array = @import("array.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Block = Sema.Block;
const Ref = Air.Inst.Ref;

/// The deepest pattern nesting followed.
const depth_max: u32 = 64;

/// A run of `count` cells of one array: from flat offset `at` (constant,
/// or a run-time integer for a sub-array at a run-time leading
/// subscript), row-major; `dims` the run's own shape.
pub const Cells = struct {
    slots: []const Air.Inst.Index,
    /// The whole array's length (`array.Element.len`); `count` is the cells'.
    len: u32,
    ty: Sema.Type,
    at: union(enum) { constant: u32, runtime: Ref },
    count: u32,
    dims: []const [2]i64,
    /// The array's name, and whether it is a parameter (E0312).
    name: []const u8,
    param: bool,
};

/// The cells `r` names when it names more than one: an array's name, an
/// `elem` chain with fewer subscripts than dimensions, or a constant
/// `[a:b]`/`[a+:w]`/`[a-:w]` part-select of a one-dimensional array. Null
/// for anything else (no diagnostic) or after E0310.
pub fn cellsOf(s: *Sema, b: *Block, r: Inst.Ref, src: Inst.Ref) Allocator.Error!?Cells {
    const vir = b.unit.vir;
    const i = r.toIndex() orelse return null;
    const tag = vir.instructions.items(.tag)[@backingInt(i)];
    switch (tag) {
        .slice, .slice_up, .slice_down => {
            const x = decl.payloadOf(vir, Inst.Triple, i);
            var whole = (try wholeOf(s, b, x.a)) orelse return null;
            if (whole.dims.len != 1) return null;
            const d = whole.dims[0];
            const f1 = ((try decl.foldRef(s, b.unit, x.b)) orelse return null).asIntExact() orelse return null;
            const f2 = ((try decl.foldRef(s, b.unit, x.c)) orelse return null).asIntExact() orelse return null;
            const part: [2]i64 = if (tag == .slice) .{ f1, f2 } else @import("net.zig").indexedRange(d, f1, f2, tag == .slice_down);
            for (part, [_]Inst.Ref{ x.b, x.c }, 0..) |k, at, n| if (k < @min(d[0], d[1]) or k > @max(d[0], d[1])) {
                // At the bound that left the range, a literal one by its
                // token (a `+:`/`-:` width: the slice).
                const located = @import("locate.zig").hasToken(vir, at);
                const why: Sema.Why = .{ .part = if (tag == .slice and !located) .{ .bound = @intCast(n) } else .whole };
                const where = if (tag != .slice) src else if (located) at else i.toRef();
                if (why.part == .whole) try s.fail(.E0310, b.unit.file, where, "index {d} is outside `{s}[{d}:{d}]`", .{ k, whole.name, d[0], d[1] }) else try s.failRule(why, .E0310, b.unit.file, where, "index {d} is outside `{s}[{d}:{d}]`", .{ k, whole.name, d[0], d[1] });
                return null;
            };
            const off: u32 = @intCast(if (d[0] >= d[1]) d[0] - part[0] else part[0] - d[0]);
            whole.at = .{ .constant = off };
            whole.count = @intCast(@abs(part[0] - part[1]) + 1);
            whole.dims = try s.arena.dupe([2]i64, &.{part});
            return whole;
        },
        .decl_ref => return wholeOf(s, b, r),
        .elem => {
            // An elem chain: its subscripts, outermost first.
            var subs: [8]Inst.Ref = undefined;
            var n: usize = 0;
            var at = r;
            for (0..subs.len) |_| {
                const k = at.toIndex() orelse return null;
                if (vir.instructions.items(.tag)[@backingInt(k)] != .elem) break;
                const x = decl.payloadOf(vir, Inst.Bin, k);
                subs[n] = x.rhs;
                n += 1;
                at = x.lhs;
            } else return null;
            std.mem.reverse(Inst.Ref, subs[0..n]);
            var whole = (try wholeOf(s, b, at)) orelse return null;
            if (n >= whole.dims.len) return null;
            var stride: u32 = 1;
            for (whole.dims[n..]) |d| stride *= @intCast(@abs(d[0] - d[1]) + 1);
            var flat: u32 = 0;
            var runtime: ?Ref = null;
            for (subs[0..n], whole.dims[0..n]) |sub, d| {
                const len: u32 = @intCast(@abs(d[0] - d[1]) + 1);
                const v = try expr.lower(s, b, sub);
                if (expr.constOf(s, v.ref)) |c| {
                    const k = c.asIntExact() orelse return null;
                    if (k < @min(d[0], d[1]) or k > @max(d[0], d[1])) {
                        try s.fail(.E0310, b.unit.file, src, "index {d} is outside `{s}[{d}:{d}]`", .{ k, whole.name, d[0], d[1] });
                        return null;
                    }
                    const off: u32 = @intCast(if (d[0] >= d[1]) d[0] - k else k - d[0]);
                    flat = flat * len + off;
                    if (runtime) |rt| runtime = try expr.binOp(s, b, .iadd, try expr.binOp(s, b, .imul, rt, try int(s, len)), try int(s, off));
                    continue;
                }
                const k = try expr.coerce(s, b, v, .integer_type);
                const off = if (d[0] >= d[1]) try expr.binOp(s, b, .isub, try int(s, d[0]), k) else try expr.binOp(s, b, .isub, k, try int(s, d[0]));
                const base: Ref = runtime orelse try int(s, flat);
                runtime = try expr.binOp(s, b, .iadd, try expr.binOp(s, b, .imul, base, try int(s, len)), off);
            }
            whole.count = stride;
            whole.dims = whole.dims[n..];
            whole.at = if (runtime) |rt| .{ .runtime = try expr.binOp(s, b, .imul, rt, try int(s, stride)) } else .{ .constant = flat * stride };
            return whole;
        },
        else => return null, // else: no run of cells
    }
}

/// `lhs = rhs` when `lhs` names a run of cells (an array, a sub-array, a
/// part-select): every value first, then every cell. False when `lhs` is a
/// single cell or no array, for the scalar path.
pub fn assign(s: *Sema, b: *Block, lhs: Inst.Ref, rhs: Inst.Ref, src: Inst.Ref) Allocator.Error!bool {
    const vir = b.unit.vir;
    const i = lhs.toIndex() orelse return false;
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .decl_ref, .elem, .slice, .slice_up, .slice_down => {},
        else => return false, // else: no array target
    }
    const target = (try cellsOf(s, b, lhs, src)) orelse return false;
    assert(target.count != 0 or target.dims.len != 0);
    // Reported at the target, as the old side.
    if (target.param) {
        try s.failRule(.{ .help = "declare an array variable if the values change during the solve" }, .E0312, b.unit.file, lhs, "array parameter `{s}`", .{target.name});
        return true;
    }
    const values = (try valuesOf(s, b, rhs, target, lhs)) orelse return true;
    assert(values.len == target.count);
    for (values, 0..) |v, k| try storeCell(s, b, target, @intCast(k), v);
    return true;
}

/// Cell `k` of `c`'s value.
pub fn loadCell(s: *Sema, b: *Block, c: Cells, k: u32) Allocator.Error!Ref {
    assert(k < c.count);
    const e: array.Element = switch (c.at) {
        .constant => |off| .{ .slots = c.slots, .len = c.len, .ty = c.ty, .at = .{ .constant = off + k } },
        .runtime => |off| .{ .slots = c.slots, .len = c.len, .ty = c.ty, .at = .{ .runtime = try expr.binOp(s, b, .iadd, off, try int(s, k)) } },
    };
    return (try array.load(s, b, e)).ref;
}

/// The cells of a whole array bind `a`, named `name`.
pub fn ofArray(a: @FieldType(Sema.Bind, "array"), name: []const u8) Cells {
    return .{ .slots = a.slots, .len = a.len, .ty = a.ty, .at = .{ .constant = 0 }, .count = a.len, .dims = a.dims, .name = name, .param = false };
}

/// How many values pattern `r` (nested, replicated) holds; null when it
/// is no pattern or a count does not fold.
pub fn patternCount(s: *Sema, b: *Block, r: Inst.Ref, depth: u32) Allocator.Error!?u32 {
    if (depth > depth_max) return null;
    const vir = b.unit.vir;
    const i = r.toIndex() orelse return if (depth == 0) null else 1;
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .pattern, .concat => {
            if (depth == 0 and vir.instructions.items(.tag)[@backingInt(i)] == .concat) return null;
            var n: u32 = 0;
            for (vir.list(Inst.Ref, decl.payloadOf(vir, Inst.Refs, i))) |el| n += (try patternCount(s, b, el, depth + 1)) orelse return null;
            return n;
        },
        .pattern_repl, .replicate => {
            if (depth == 0 and vir.instructions.items(.tag)[@backingInt(i)] == .replicate) return null;
            const x = decl.payloadOf(vir, Inst.Bin, i);
            const c = ((try decl.foldRef(s, b.unit, x.lhs)) orelse return null).asIntExact() orelse return null;
            if (c < 0) return null;
            return @as(u32, @intCast(c)) * ((try patternCount(s, b, x.rhs, depth + 1)) orelse return null);
        },
        else => return if (depth == 0) null else 1, // else: every other instruction takes the general case
    }
}

// ---- private ----

pub fn storeCell(s: *Sema, b: *Block, c: Cells, k: u32, v: Ref) Allocator.Error!void {
    assert(k < c.count);
    const e: array.Element = switch (c.at) {
        .constant => |off| .{ .slots = c.slots, .len = c.len, .ty = c.ty, .at = .{ .constant = off + k } },
        .runtime => |off| .{ .slots = c.slots, .len = c.len, .ty = c.ty, .at = .{ .runtime = try expr.binOp(s, b, .iadd, off, try int(s, k)) } },
    };
    try array.store(s, b, e, v);
}

/// The whole array `r` (a `decl_ref`) names, or null.
fn wholeOf(s: *Sema, b: *Block, r: Inst.Ref) Allocator.Error!?Cells {
    _ = s;
    const vir = b.unit.vir;
    const i = r.toIndex() orelse return null;
    if (vir.instructions.items(.tag)[@backingInt(i)] != .decl_ref) return null;
    const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl);
    const bind = b.unit.binds.get(d) orelse return null;
    if (bind != .array) return null;
    const a = bind.array;
    return .{
        .slots = a.slots,
        .len = a.len,
        .ty = a.ty,
        .at = .{ .constant = 0 },
        .count = a.len,
        .dims = a.dims,
        .name = vir.string(decl.nameOf(vir, d)),
        .param = vir.instructions.items(.tag)[@backingInt(d)] == .param,
    };
}

/// The values of an aggregate right-hand side for `want`, row-major,
/// coerced to `want.ty`: an assignment pattern (nested, replicated) or
/// another run of cells. Null after a diagnostic.
pub fn valuesOf(s: *Sema, b: *Block, rhs: Inst.Ref, want: Cells, src: Inst.Ref) Allocator.Error!?[]const Ref {
    const vir = b.unit.vir;
    if (try cellsOf(s, b, rhs, src)) |from| {
        if (!from.ty.eql(want.ty)) {
            try s.fail(.E0429, b.unit.file, src, "array `{s}` holds `{s}` and `{s}` holds `{s}`", .{ want.name, want.ty.name(), from.name, from.ty.name() });
            return null;
        }
        if (from.count != want.count) {
            try s.failRule(.{ .note = "§5.7 counts elements, not indices: `A[10:1] = B[0:9]` is legal" }, .E0429, b.unit.file, src, "dimension 0 of array `{s}` holds {d} elements and `{s}` holds {d}", .{ want.name, want.count, from.name, from.count });
            return null;
        }
        const out = try s.arena.alloc(Ref, from.count);
        for (out, 0..) |*o, k| o.* = try loadCell(s, b, from, @intCast(k));
        return out;
    }
    const i = rhs.toIndex() orelse return refuseScalar(s, b, want, src);
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .pattern, .pattern_repl => {},
        else => return refuseScalar(s, b, want, src), // else: a scalar or a packed value
    }
    var out: std.ArrayList(Ref) = .empty;
    if (!try flatten(s, b, rhs, want.ty, &out, src, 0)) return null;
    if (out.items.len != want.count) {
        try s.fail(.E0429, b.unit.file, src, "array `{s}` holds {d} elements and the assignment pattern {d}", .{ want.name, want.count, out.items.len });
        return null;
    }
    return out.items;
}

fn refuseScalar(s: *Sema, b: *Block, want: Cells, src: Inst.Ref) Allocator.Error!?[]const Ref {
    try s.failRule(.{ .help = "assign an unpacked array, a slice of one or an assignment pattern `'{ ... }`" }, .E0429, b.unit.file, src, "`{s}` is an unpacked array and the right-hand side is not", .{want.name});
    return null;
}

/// Appends a pattern's element values row-major: a nested pattern its own,
/// a replication its inner pattern `count` times (A.8.1). False after
/// E0894 (an empty element) or E0223 (a count that does not fold).
fn flatten(s: *Sema, b: *Block, r: Inst.Ref, ty: Sema.Type, out: *std.ArrayList(Ref), src: Inst.Ref, depth: u32) Allocator.Error!bool {
    if (depth > depth_max) return false;
    const vir = b.unit.vir;
    if (r == .none) {
        try s.fail(.E0894, b.unit.file, src, "an element of this assignment pattern is empty (A.8.1)", .{});
        return false;
    }
    const i = r.toIndex() orelse {
        try out.append(s.arena, try expr.coerce(s, b, try expr.lower(s, b, r), ty));
        return true;
    };
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        // Inside a pattern `{a, b}` groups and `{n{...}}` replicates (A.8.1).
        .pattern, .concat => {
            for (vir.list(Inst.Ref, decl.payloadOf(vir, Inst.Refs, i))) |el| if (!try flatten(s, b, el, ty, out, src, depth + 1)) return false;
            return true;
        },
        .pattern_repl, .replicate => {
            const x = decl.payloadOf(vir, Inst.Bin, i);
            const n = if (try decl.foldRef(s, b.unit, x.lhs)) |c| c.asIntExact() else null;
            if (n == null or n.? < 0) {
                try s.fail(.E0223, b.unit.file, x.lhs, "", .{});
                return false;
            }
            const start = out.items.len;
            if (!try flatten(s, b, x.rhs, ty, out, src, depth + 1)) return false;
            const one = try s.arena.dupe(Ref, out.items[start..]);
            out.shrinkRetainingCapacity(start);
            for (0..@intCast(n.?)) |_| try out.appendSlice(s.arena, one);
            return true;
        },
        else => { // else: every other instruction takes the general case
            try out.append(s.arena, try expr.coerce(s, b, try expr.lower(s, b, r), ty));
            return true;
        },
    }
}

fn int(s: *Sema, v: anytype) Allocator.Error!Ref {
    return .fromIntern(try decl.intern(s, .{ .int = @intCast(v) }));
}
