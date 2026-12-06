//! §3.2.2 arrays (the old `analog/shape.zig`, `expr_select.zig`,
//! `assign.zig`): an array variable is one slot per element, row-major in
//! declaration order (each dimension's msb first). An element at constant
//! subscripts is its slot (E0309, E0310); at a run-time subscript a read is
//! one `eload` and a write one `eassign` over the slots, so an index outside
//! the array reads zero and writes nothing, as the old memory array does,
//! and an access costs one instruction whatever the length (a `select`
//! chain over every slot made ESPice's ltra 2.85 M instructions).
//! Cites: VAMS-2023 §3.2.2, §4.2.12.
//!
//! Contents:
//! - `pub const Element = struct`
//! - `pub fn element(s: *Sema, b: *Block, r: Inst.Ref, src: Inst.Ref) Allocator.Error!?Element`
//! - `pub fn load(s: *Sema, b: *Block, e: Element) Allocator.Error!Value`
//! - `pub fn store(s: *Sema, b: *Block, e: Element, v: Air.Inst.Ref) Allocator.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const expr = @import("expr.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Block = Sema.Block;
const Value = Sema.Value;
const Ref = Air.Inst.Ref;

/// An element of an array: its slots, its length (`Air.arraySlots` of it
/// is `slots.len`) and the flat index (constant, or a run-time integer).
pub const Element = struct {
    slots: []const Air.Inst.Index,
    len: u32,
    ty: Sema.Type,
    at: union(enum) { constant: u32, runtime: Ref },
};
/// §3.2.2 the element `r` (an `elem` chain over an array) names; null
/// after a diagnostic. A constant index outside the array is E0310.
pub fn element(s: *Sema, b: *Block, r: Inst.Ref, src: Inst.Ref) Allocator.Error!?Element {
    const vir = b.unit.vir;
    // The chain's length first: 8 subscripts on the stack, more in the arena.
    var depth: usize = 0;
    var walk = r;
    while (depth < expr.depth_max) : (depth += 1) {
        const i = walk.toIndex() orelse break;
        if (vir.instructions.items(.tag)[@backingInt(i)] != .elem) break;
        walk = decl.payloadOf(vir, Inst.Bin, i).lhs;
    }
    var stack: [8]Inst.Ref = undefined;
    const subs: []Inst.Ref = if (depth <= stack.len) &stack else try s.arena.alloc(Inst.Ref, depth);
    var n: usize = 0;
    var at = r;
    const base = while (true) {
        const i = at.toIndex() orelse return null;
        switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            .elem => {
                if (n == subs.len) {
                    try s.fail(.E0512, b.unit.file, src, "an array of more than {d} dimensions", .{subs.len});
                    return null;
                }
                const x = decl.payloadOf(vir, Inst.Bin, i);
                subs[n] = x.rhs;
                n += 1;
                at = x.lhs;
            },
            .decl_ref => break decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl),
            else => { // else: every other instruction takes the general case
                try s.fail(.E0330, b.unit.file, src, "only `name[<index>]` is supported", .{});
                return null;
            },
        }
    };
    std.mem.reverse(Inst.Ref, subs[0..n]);
    const name = vir.string(decl.nameOf(vir, base));
    const bind = b.unit.binds.get(base) orelse {
        // §3.2.2 an array whose declaration failed (E0308) is no array.
        if (declaredDims(vir, base) != 0) {
            try s.fail(.E0309, b.unit.file, src, "`{s}`", .{name});
            return null;
        }
        try s.fail(.E0512, b.unit.file, src, "a select of a name with no slot", .{});
        return null;
    };
    if (bind != .array) {
        // §3.2.2 a real, a string or a real parameter "is not an array".
        const scalar = switch (bind) {
            .slot => |x| !x.ty.eql(.integer_type),
            .param, .constant => vir.instructions.items(.tag)[@backingInt(base)] == .param and decl.payloadOf(vir, Inst.Param, base).flags.storage != .integer and decl.payloadOf(vir, Inst.Param, base).flags.storage != .reg,
            else => false,
        };
        if (scalar) {
            try s.fail(.E0309, b.unit.file, src, "`{s}`", .{name});
            return null;
        }
        try s.fail(.E0512, b.unit.file, src, "a bit or part select of a scalar is not lowered by Sema yet", .{});
        return null;
    }
    const arr = bind.array;
    if (n > arr.dims.len) {
        try s.fail(.E0356, b.unit.file, src, "`{s}` is declared with {d} dimension(s) and is indexed with {d}", .{ name, arr.dims.len, n });
        return null;
    }
    if (n != arr.dims.len) {
        try s.fail(.E0309, b.unit.file, src, "{d} subscripts for {d} dimensions", .{ n, arr.dims.len });
        return null;
    }
    var flat: u32 = 0;
    var runtime: ?Ref = null;
    // §3.2.2 in a multidimensional array each runtime subscript must lie
    // within its own dimension's bounds so an out-of-range index cannot carry
    // into an adjacent row.
    var in_bounds: ?Ref = null;
    for (subs[0..n], arr.dims) |sub, d| {
        const len: u32 = @intCast(@abs(d[0] - d[1]) + 1);
        const lo = @min(d[0], d[1]);
        const sv = try expr.lower(s, b, sub);
        if (expr.constOf(s, sv.ref)) |c| {
            const k = c.asIntExact() orelse {
                try s.fail(.E0310, b.unit.file, sub, "subscript {e} of `{s}` has no integer value, so it lies outside every dimension", .{ c.asReal(), name });
                return null;
            };
            if (k < lo or k > @max(d[0], d[1])) {
                try s.fail(.E0310, b.unit.file, src, "index {d} is outside [{d}:{d}]", .{ k, d[0], d[1] });
                return null;
            }
            // Declaration order: the msb is element 0.
            const off: u32 = @intCast(if (d[0] >= d[1]) d[0] - k else k - d[0]);
            flat = flat * len + off;
            if (runtime) |rt| runtime = try expr.binOp(s, b, .iadd, try expr.binOp(s, b, .imul, rt, .fromIntern(try decl.intern(s, .{ .int = len }))), .fromIntern(try decl.intern(s, .{ .int = off })));
            continue;
        }
        const k = try expr.coerce(s, b, sv, .integer_type);
        const off = if (d[0] >= d[1]) try expr.binOp(s, b, .isub, .fromIntern(try decl.intern(s, .{ .int = d[0] })), k) else try expr.binOp(s, b, .isub, k, .fromIntern(try decl.intern(s, .{ .int = d[0] })));
        if (n > 1) {
            const ge0 = try expr.binOp(s, b, .ige, off, .fromIntern(.zero));
            const lt_len = try expr.binOp(s, b, .ilt, off, .fromIntern(try decl.intern(s, .{ .int = len })));
            const ok = try expr.binOp(s, b, .logand, ge0, lt_len);
            in_bounds = if (in_bounds) |prev| try expr.binOp(s, b, .logand, prev, ok) else ok;
        }
        const base_ref: Ref = if (runtime) |rt| rt else .fromIntern(try decl.intern(s, .{ .int = flat }));
        runtime = try expr.binOp(s, b, .iadd, try expr.binOp(s, b, .imul, base_ref, .fromIntern(try decl.intern(s, .{ .int = len }))), off);
    }
    if (in_bounds) |ok| {
        const at_bin = try s.air.addExtra(s.gpa, Air.Bin{
            .lhs = runtime.?,
            .rhs = .fromIntern(try decl.intern(s, .{ .int = -1 })),
        });
        runtime = try s.addInst(b, .{ .tag = .select, .data = .{ .pl_op = .{ .operand = ok, .payload = at_bin } } });
    }
    assert(in_bounds == null or runtime != null);
    return .{ .slots = arr.slots, .len = arr.len, .ty = arr.ty, .at = if (runtime) |rt| .{ .runtime = rt } else .{ .constant = flat } };
}
/// The element's value; a run-time index outside the array reads zero
/// (§3.2.2, as the old `fload` does), a string array's the empty string.
pub fn load(s: *Sema, b: *Block, e: Element) Allocator.Error!Value {
    assert(e.slots.len == Air.arraySlots(e.len));
    // A buffer's element at a constant index is its `eload` too.
    const index: @FieldType(Element, "at") = if (e.slots.len != e.len and e.at == .constant) .{ .runtime = .fromIntern(try decl.intern(s, .{ .int = e.at.constant })) } else e.at;
    switch (index) {
        .constant => |k| {
            // A parameter's element is its row (`Sema.param_slots`).
            if (s.param_slots.get(e.slots[k])) |arg| return .{ .ref = arg, .ty = e.ty };
            return .{ .ref = try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = .fromIndex(e.slots[k]) } }), .ty = e.ty };
        },
        .runtime => |k| {
            const zero: Ref = .fromIntern(switch (e.ty.ip) {
                .real_type => .zero_real,
                .integer_type => .zero,
                .string_type => try decl.intern(s, .{ .str = "" }),
                else => unreachable,
            });
            if (e.len > 1) {
                assert(consecutive(e.slots));
                const at = try s.air.addExtra(s.gpa, Air.Elem{ .base = e.slots[0], .count = e.len, .zero = zero });
                return .{ .ref = try s.addInst(b, .{ .tag = .eload, .data = .{ .pl_op = .{ .operand = k, .payload = at } } }), .ty = e.ty };
            }
            // One element: its slot, or zero (no array row for one slot).
            var acc = zero;
            var i = e.slots.len;
            while (i > 0) {
                i -= 1;
                const v = try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = .fromIndex(e.slots[i]) } });
                const hit = try expr.binOp(s, b, .ieq, k, .fromIntern(try decl.intern(s, .{ .int = @intCast(i) })));
                const at = try s.air.addExtra(s.gpa, Air.Bin{ .lhs = v, .rhs = acc });
                acc = try s.addInst(b, .{ .tag = .select, .data = .{ .pl_op = .{ .operand = hit, .payload = at } } });
            }
            return .{ .ref = acc, .ty = e.ty };
        },
    }
}
/// Assigns `v` (of the element's type) to the element; a run-time index
/// outside the array writes nothing.
pub fn store(s: *Sema, b: *Block, e: Element, v: Ref) Allocator.Error!void {
    assert(e.slots.len == Air.arraySlots(e.len));
    const index: @FieldType(Element, "at") = if (e.slots.len != e.len and e.at == .constant) .{ .runtime = .fromIntern(try decl.intern(s, .{ .int = e.at.constant })) } else e.at;
    switch (index) {
        .constant => |k| _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(e.slots[k]), .rhs = v } } }),
        .runtime => |k| if (e.len > 1) {
            assert(consecutive(e.slots));
            const at = try s.air.addExtra(s.gpa, Air.ElemAssign{ .base = e.slots[0], .count = e.len, .value = v });
            _ = try s.addInst(b, .{ .tag = .eassign, .data = .{ .pl_op = .{ .operand = k, .payload = at } } });
        } else for (e.slots, 0..) |slot, i| {
            const hit = try expr.binOp(s, b, .ieq, k, .fromIntern(try decl.intern(s, .{ .int = @intCast(i) })));
            const old = try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = .fromIndex(slot) } });
            const at = try s.air.addExtra(s.gpa, Air.Bin{ .lhs = v, .rhs = old });
            const nv = try s.addInst(b, .{ .tag = .select, .data = .{ .pl_op = .{ .operand = hit, .payload = at } } });
            _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(slot), .rhs = nv } } });
        },
    }
}

/// Whether `slots` are back-to-back `alloc`s (`decl.zig` mints an array's
/// so): the `Air.Elem` an `eload`/`eassign` names.
fn consecutive(slots: []const Air.Inst.Index) bool {
    return @backingInt(slots[slots.len - 1]) - @backingInt(slots[0]) == slots.len - 1;
}

/// How many unpacked dimensions declaration `d` (a variable or parameter)
/// declares.
fn declaredDims(vir: *const Vir, d: Inst.Index) usize {
    return switch (vir.instructions.items(.tag)[@backingInt(d)]) {
        .variable => decl.payloadOf(vir, Inst.Variable, d).dims.len,
        .param => decl.payloadOf(vir, Inst.Param, d).dims.len,
        else => 0, // else: no other instruction has what `declaredDims` looks for
    };
}
