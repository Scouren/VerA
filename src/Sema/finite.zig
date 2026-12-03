//! §7.3.2.1 non-finite contributions (the old `analog/finite.zig`): a
//! contributed value in, E0424 out when a constant part of it is a NaN or
//! an infinity. Constant parts are interned operands, `fadd`/`fsub`/
//! `fmul`/`fdiv`/`fneg` over them, and loads of a slot whose last
//! unconditional assignment was one (`Sema.slot_consts`).
//! Cites: VAMS-2023 §7.3.2.1.
//!
//! Contents:
//! - `pub fn check(s: *Sema, b: *Block, v: Air.Inst.Ref, src: Inst.Ref) Allocator.Error!bool`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const expr = @import("expr.zig");
const Inst = vams.Vir.Inst;
const Block = Sema.Block;
const Ref = Air.Inst.Ref;

/// The most nodes of a contributed value walked, and the deepest constant
/// chain followed.
const nodes_max: u32 = 4096;
const depth_max: u32 = 64;

/// E0424 at `src` when a constant part of `v` is a NaN or an infinity;
/// true after the diagnostic.
pub fn check(s: *Sema, b: *Block, v: Ref, src: Inst.Ref) Allocator.Error!bool {
    var stack: std.ArrayList(Ref) = .empty;
    try stack.append(s.arena, v);
    for (0..nodes_max) |_| {
        const r = stack.pop() orelse return false;
        if (value(s, r, 0)) |x| {
            if (std.math.isFinite(x)) continue;
            try s.fail(.E0424, b.unit.file, src, "{s}", .{if (std.math.isNan(x)) "contribution of a NaN" else "contribution of an infinite value"});
            return true;
        }
        const i = r.toIndex() orelse continue;
        const data = s.air.instructions.items(.data)[@backingInt(i)];
        switch (s.air.instructions.items(.tag)[@backingInt(i)]) {
            .fadd, .fsub, .fmul, .fdiv => try stack.appendSlice(s.arena, &.{ data.bin_op.lhs, data.bin_op.rhs }),
            .fneg => try stack.append(s.arena, data.un_op),
            else => {}, // else: a part that is not arithmetic folds nothing here
        }
    }
    return false;
}

/// The constant `r` is, as a real, or null.
fn value(s: *const Sema, r: Ref, depth: u32) ?f64 {
    if (depth > depth_max) return null;
    if (expr.constOf(s, r)) |c| return switch (c) {
        .real => |x| x,
        .int => |n| @floatFromInt(n),
        .str => null,
    };
    const i = r.toIndex() orelse return null;
    const data = s.air.instructions.items(.data)[@backingInt(i)];
    return switch (s.air.instructions.items(.tag)[@backingInt(i)]) {
        .fadd => (value(s, data.bin_op.lhs, depth + 1) orelse return null) + (value(s, data.bin_op.rhs, depth + 1) orelse return null),
        .fsub => (value(s, data.bin_op.lhs, depth + 1) orelse return null) - (value(s, data.bin_op.rhs, depth + 1) orelse return null),
        .fmul => (value(s, data.bin_op.lhs, depth + 1) orelse return null) * (value(s, data.bin_op.rhs, depth + 1) orelse return null),
        .fdiv => (value(s, data.bin_op.lhs, depth + 1) orelse return null) / (value(s, data.bin_op.rhs, depth + 1) orelse return null),
        .fneg => -(value(s, data.un_op, depth + 1) orelse return null),
        .load => blk: {
            const slot = data.un_op.toIndex() orelse break :blk null;
            break :blk value(s, s.slot_consts.get(slot) orelse break :blk null, depth + 1);
        },
        else => null, // else: no constant
    };
}
