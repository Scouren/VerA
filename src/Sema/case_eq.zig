//! §7.3.2 four-state comparison (the old `analog/expr_case.zig`): a
//! `===`/`!==` or `case`/`casex`/`casez` whose operand is four-state in;
//! the comparison over two integer planes out (IEEE 1364-2005 §5.1.8: z is
//! value 0 and unknown 1, x is value 1 and unknown 1). A four-state operand
//! is an x/z literal no wider than 63 bits, or a digital input read only
//! this way (its `<name>__xz` row, `discrete.declare`); any other operand
//! is two-state, its unknown plane zero.
//! Cites: VAMS-2023 §7.3.2; IEEE 1364-2005 §3.5.1, §5.1.8, §9.5.1.
//!
//! Contents:
//! - `pub const Planes = struct`, `pub const Kind`
//! - `pub fn fourState(s: *Sema, b: *Block, r: Inst.Ref) Allocator.Error!?Planes`
//! - `pub fn equality(s: *Sema, b: *Block, l: Inst.Ref, r: Inst.Ref, src: Inst.Ref) Allocator.Error!?Air.Inst.Ref`
//! - `pub fn match(s: *Sema, b: *Block, kind: Kind, subject: Planes, four: bool, label: Inst.Ref) Allocator.Error!?Air.Inst.Ref`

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
const Ref = Air.Inst.Ref;

/// A four-state value: its value bits and its unknown (x or z) bits.
pub const Planes = struct { value: Ref, unknown: Ref };

/// `case`, `casex` or `casez`.
pub const Kind = @FieldType(@FieldType(Inst.Case, "flags"), "kind");

/// The planes of operand `r` when it is four-state, else null.
pub fn fourState(s: *Sema, b: *Block, r: Inst.Ref) Allocator.Error!?Planes {
    const vir = b.unit.vir;
    const i = r.toIndex() orelse return null;
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .big_int => {
            const p = literalPlanes(vir, decl.payloadOf(vir, Inst.BigInt, i)) orelse return null;
            return .{ .value = try int(s, p[0]), .unknown = try int(s, p[1]) };
        },
        .decl_ref => {
            if (b.in_d2a) return null; // a snapshot reads two-state
            const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl);
            const row = b.unit.xz.get(d) orelse return null;
            assert(row != @import("discrete.zig").xz_pending);
            const bind = b.unit.binds.get(d) orelse return null;
            if (bind != .param) return null;
            return .{ .value = s.param_args.items[@backingInt(bind.param)].ref, .unknown = s.param_args.items[@backingInt(row)].ref };
        },
        else => return null, // else: a two-state operand
    }
}

/// `l === r` as an integer 0 or 1 when either side is four-state; null
/// when neither is (the caller's `==`).
pub fn equality(s: *Sema, b: *Block, l: Inst.Ref, r: Inst.Ref, src: Inst.Ref) Allocator.Error!?Ref {
    const fl = try fourState(s, b, l);
    const fr = try fourState(s, b, r);
    if (fl == null and fr == null) return null;
    const a = fl orelse try twoState(s, b, l, src);
    const c = fr orelse try twoState(s, b, r, src);
    return try same(s, b, a, c);
}

/// One `case`/`casez`/`casex` item's match: `subject` the subject's planes
/// (a two-state one's unknown plane zero), `four` whether it is
/// four-state. Null when neither the subject nor `label` is four-state, and
/// for a `casez`/`casex` label against a two-state subject (`case.zig`'s
/// mask handles those).
pub fn match(s: *Sema, b: *Block, kind: Kind, subject: Planes, four: bool, label: Inst.Ref) Allocator.Error!?Ref {
    const fl = try fourState(s, b, label);
    if (!four and (fl == null or kind != .case)) return null;
    const l = fl orelse try twoState(s, b, label, label);
    if (kind == .case) return try same(s, b, subject, l);
    const dont_care = if (kind == .casex)
        try expr.binOp(s, b, .bitor, subject.unknown, l.unknown)
    else
        try expr.binOp(s, b, .bitor, try expr.binOp(s, b, .bitand, subject.unknown, try expr.unOp(s, b, .bitnot, subject.value)), try expr.binOp(s, b, .bitand, l.unknown, try expr.unOp(s, b, .bitnot, l.value)));
    const differ = try expr.binOp(s, b, .bitor, try expr.binOp(s, b, .bitxor, subject.value, l.value), try expr.binOp(s, b, .bitxor, subject.unknown, l.unknown));
    return try expr.binOp(s, b, .ieq, try expr.binOp(s, b, .bitand, differ, try expr.unOp(s, b, .bitnot, dont_care)), .fromIntern(.zero));
}

// ---- private ----

/// Both planes equal.
fn same(s: *Sema, b: *Block, a: Planes, c: Planes) Allocator.Error!Ref {
    return expr.binOp(s, b, .logand, try expr.binOp(s, b, .ieq, a.value, c.value), try expr.binOp(s, b, .ieq, a.unknown, c.unknown));
}

/// A two-state operand's planes: its integer value, no unknown bits; a
/// real is E0369 (and a zero).
fn twoState(s: *Sema, b: *Block, r: Inst.Ref, src: Inst.Ref) Allocator.Error!Planes {
    const v = try expr.lower(s, b, r);
    if (v.ty.eql(.real_type)) {
        try s.fail(.E0369, b.unit.file, src, "", .{});
        return .{ .value = .fromIntern(.zero), .unknown = .fromIntern(.zero) };
    }
    return .{ .value = try expr.coerce(s, b, v, .integer_type), .unknown = .fromIntern(.zero) };
}

/// An x/z literal's `{ value, unknown }` planes (IEEE 1364-2005 §3.5.1:
/// a size wider than its digits pads with an x or z leading digit, else
/// 0); null for a literal with no x/z digit or wider than 63 bits.
fn literalPlanes(vir: *const Vir, x: Inst.BigInt) ?[2]i64 {
    const digits = vir.string(x.digits);
    if (std.mem.findAny(u8, digits, "xzXZ?") == null) return null;
    const size: u32 = if (x.size == 0) 32 else x.size;
    if (size > 63) return null;
    const mask: u64 = (@as(u64, 1) << @intCast(size)) - 1;
    const per: u6 = switch (x.flags.radix) {
        2 => 1,
        8 => 3,
        16 => 4,
        // A decimal x or z is the whole value.
        else => {
            const z = std.ascii.toLower(digits[0]) != 'x';
            return .{ if (z) 0 else @bitCast(mask), @bitCast(mask) };
        },
    };
    var value: u64 = 0;
    var unknown: u64 = 0;
    const ones: u64 = (@as(u64, 1) << per) - 1;
    for (digits) |ch| {
        if (ch == '_') continue;
        value <<= per;
        unknown <<= per;
        switch (std.ascii.toLower(ch)) {
            'x' => {
                value |= ones;
                unknown |= ones;
            },
            'z', '?' => unknown |= ones,
            else => value |= std.fmt.charToDigit(ch, x.flags.radix) catch return null,
        }
    }
    // Pad above the digits with the leftmost digit's x or z.
    const width: u64 = @as(u64, digits.len - std.mem.count(u8, digits, "_")) * per;
    if (width < size) {
        const lead = std.ascii.toLower(digits[0]);
        const above = mask & ~((@as(u64, 1) << @intCast(width)) - 1);
        if (lead == 'x') {
            value |= above;
            unknown |= above;
        } else if (lead == 'z' or lead == '?') unknown |= above;
    }
    return .{ @bitCast(value & mask), @bitCast(unknown & mask) };
}

fn int(s: *Sema, v: i64) Allocator.Error!Ref {
    return .fromIntern(try decl.intern(s, .{ .int = v }));
}
