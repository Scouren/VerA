//! §4.2.13 concatenation and replication of sized integers (the old
//! parser's `foldBitConcat`): a `concat` or `replicate` whose every operand
//! is a sized literal, or such a concatenation or replication, in; its value
//! as an integer constant out, each operand's bits in order, the leftmost
//! most significant. A replication's count folds (a real is rounded,
//! §4.2.1); a zero count contributes no bits, and a concatenation with no
//! bits at all is E0326. Wider than 64 bits, or an x or z bit, is not this
//! form (the caller refuses it).
//! Cites: VAMS-2023 §2.6.1, §4.2.1, §4.2.13.
//!
//! Contents:
//! - `pub fn fold(s: *Sema, b: *Block, i: Inst.Index, src: Inst.Ref) Allocator.Error!?Sema.Value`
//! - `pub fn width(s: *Sema, unit: *Sema.Unit, i: Inst.Index) Allocator.Error!?u32`
//! - `pub fn checkWidths(s: *Sema, unit: *Sema.Unit, body: Vir.Body, src: Inst.Ref) Allocator.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const expr = @import("expr.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Block = Sema.Block;

/// The deepest nesting of concatenations followed.
const depth_max: u32 = 64;

/// A run of bits: `value`'s low `width` bits.
const Bits = struct { value: u64, width: u32 };

/// The integer `concat`/`replicate` `i` folds to, or null when it is not
/// all sized literals (poison after E0326).
pub fn fold(s: *Sema, b: *Block, i: Inst.Index, src: Inst.Ref) Allocator.Error!?Sema.Value {
    const r = (try bitsOf(s, b.unit, i.toRef(), 0)) orelse return null;
    if (r.width == 0) {
        try s.fail(.E0326, b.unit.file, src, "", .{});
        return expr.poison;
    }
    assert(r.width <= 64);
    // §3.2.1: the result is a 32-bit integer; wider is diagnosed, not wrapped.
    if (r.width > 32) {
        try s.fail(.E0217, b.unit.file, src, "at least {d} bits wide", .{r.width});
        return expr.poison;
    }
    // §4.2.13 a concatenation is unsigned: the bits as written.
    if (r.width == 64 and r.value > std.math.maxInt(i64)) return null;
    return .{ .ref = .fromIntern(try decl.intern(s, .{ .int = @intCast(r.value) })), .ty = .integer };
}

/// The bit width of the sized concatenation `i` (its operands' widths
/// summed, §4.2.13), or null when it is not one.
pub fn width(s: *Sema, unit: *Sema.Unit, i: Inst.Index) Allocator.Error!?u32 {
    const r = (try bitsOf(s, unit, i.toRef(), 0)) orelse return null;
    return r.width;
}

/// §3.2.1 E0217 at `src` for the first concatenation in `body` wider than
/// an integer's 32 bits (a parameter default, which no lowering folds).
/// ponytail: one past 64 bits has no width here and goes unreported.
pub fn checkWidths(s: *Sema, unit: *Sema.Unit, body: Vir.Body, src: Inst.Ref) Allocator.Error!void {
    const vir = unit.vir;
    for (vir.body(body)) |i| switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .concat, .replicate => if (try width(s, unit, i)) |w| if (w > 32)
            return s.fail(.E0217, unit.file, src, "at least {d} bits wide", .{w}),
        else => {}, // else: no other instruction has what `checkWidths` looks for
    };
}

// ---- private ----

fn bitsOf(s: *Sema, unit: *Sema.Unit, r: Inst.Ref, depth: u32) Allocator.Error!?Bits {
    if (depth > depth_max) return null;
    const i = r.toIndex() orelse return null;
    const vir = unit.vir;
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .big_int => {
            const x = decl.payloadOf(vir, Inst.BigInt, i);
            if (x.size == 0 or x.size > 64) return null;
            const c = (try decl.foldRef(s, unit, r)) orelse return null;
            const v: u64 = @bitCast(c.asIntExact() orelse return null);
            return .{ .value = if (x.size == 64) v else v & ((@as(u64, 1) << @intCast(x.size)) - 1), .width = x.size };
        },
        .concat => {
            var acc: Bits = .{ .value = 0, .width = 0 };
            for (vir.list(Inst.Ref, decl.payloadOf(vir, Inst.Refs, i))) |el| {
                const part = (try bitsOf(s, unit, el, depth + 1)) orelse return null;
                acc = join(acc, part) orelse return null;
            }
            return acc;
        },
        .replicate => {
            const x = decl.payloadOf(vir, Inst.Bin, i);
            const n = ((try decl.foldRef(s, unit, x.lhs)) orelse return null).asIntExact() orelse return null;
            if (n < 0) return null;
            const one = (try bitsOf(s, unit, x.rhs, depth + 1)) orelse return null;
            var acc: Bits = .{ .value = 0, .width = 0 };
            for (0..@intCast(@min(n, 65))) |_| acc = join(acc, one) orelse return null;
            return acc;
        },
        else => return null, // else: no width the text fixes
    }
}

/// `hi` then `lo`, or null past 64 bits.
fn join(hi: Bits, lo: Bits) ?Bits {
    const w = hi.width + lo.width;
    if (w > 64) return null;
    if (lo.width == 64) return lo;
    return .{ .value = (hi.value << @intCast(lo.width)) | lo.value, .width = w };
}
