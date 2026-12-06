//! §4.2.9 integer comparisons with an unsigned operand (the old
//! `analog/constfold.zig`'s `integerSourceSigned` and
//! `constfold_size.unsignedCompare`): a comparison's two integer operands
//! in; each extended so the signed compare on the 64-bit carrier orders
//! them as §4.2.9's unsigned comparison out. An operand's signedness
//! follows IEEE 1364-2005 §5.5.1; its bit length is a literal's size, a
//! name's declared width, or §3.2's 32 bits past any operator.
//!
//! The same width walk, run with no 32-bit floor on an operator's own
//! result, is IEEE 1364-2005 §5.4.1's self-determined width: `$clog2`'s one
//! argument (`clog2Width`), the old `constfold_size.clog2Width`/
//! `expressionWidth(..., self_determined = true)`.
//! Cites: VAMS-2023 §2.6.1, §3.2, §4.2.9, §4.2.10, §4.2.11; IEEE 1364-2005
//! §5.1.11, §5.4.1, §5.5.1, §17.11.1.
//!
//! Contents:
//! - `pub fn compareOperands(s: *Sema, b: *Block, vir: *const Vir, l: Inst.Ref, r: Inst.Ref, x: Air.Inst.Ref, y: Air.Inst.Ref) Allocator.Error![2]Air.Inst.Ref`
//! - `pub fn compareConsts(vir: *const Vir, l: Inst.Ref, r: Inst.Ref, x: i64, y: i64) [2]i64`
//! - `pub fn signed(vir: *const Vir, r: Inst.Ref) ?bool`
//! - `pub fn clog2Width(vir: *const Vir, r: Inst.Ref) ?u32`, `pub fn clog2WidthGiven(vir: *const Vir, r: Inst.Ref, given: anytype) ?u32`
//! - `pub fn clog2Check(s: *Sema, unit: *Sema.Unit, arg: Inst.Ref, src: Inst.Ref) Allocator.Error!bool`
//! - `pub fn clog2Arg(s: *Sema, b: *Block, arg: Inst.Ref) Allocator.Error!struct { Air.Inst.Ref, ?u32 }`
//! - `pub fn clog2Host(s: *Sema, b: *Block, arg: Inst.Ref, v: Air.Inst.Ref, w: Air.Inst.Ref) Allocator.Error![2]Air.Inst.Ref`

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

/// The deepest chain of operators and parameter defaults followed; past it
/// there is no evidence (null), as the old walk's `name_depth_max`.
const depth_max: u32 = 32;

/// The mask-and-flip plan `compareOperands` and `compareConsts` share: a
/// width to mask each operand to (null: no mask, the carrier stands), and
/// whether to flip bit 63 so the signed compare orders them as unsigned.
/// Null when both operands are signed (or unknown): no change needed.
const Plan = struct { widths: [2]?u32, flip: bool };

/// `x` and `y`, the integer values of operands `l` and `r` of a
/// comparison, as the signed compare must see them: unchanged when both
/// operands are signed (or unknown), else each zero-extended from its own
/// width, and both with bit 63 flipped when either is 64 bits or wider.
pub fn compareOperands(s: *Sema, b: *Block, vir: *const Vir, l: Inst.Ref, r: Inst.Ref, x: Ref, y: Ref) Allocator.Error![2]Ref {
    assert(l != .none);
    assert(r != .none);
    const p = plan(vir, l, r) orelse return .{ x, y };
    var out = [2]Ref{ x, y };
    for (&out, p.widths) |*v, w| {
        if (w) |n| if (n < 64) {
            v.* = try expr.binOp(s, b, .bitand, v.*, .fromIntern(try decl.intern(s, .{ .int = (@as(i64, 1) << @intCast(n)) - 1 })));
        };
        if (p.flip) v.* = try expr.binOp(s, b, .bitxor, v.*, .fromIntern(try decl.intern(s, .{ .int = std.math.minInt(i64) })));
    }
    return out;
}

/// `compareOperands`, folded over plain values instead of building Air: the
/// comptime evaluator's §4.2.9 fix (I1), the same mask-and-flip plan.
pub fn compareConsts(vir: *const Vir, l: Inst.Ref, r: Inst.Ref, x: i64, y: i64) [2]i64 {
    const p = plan(vir, l, r) orelse return .{ x, y };
    var out = [2]i64{ x, y };
    for (&out, p.widths) |*v, w| {
        if (w) |n| {
            if (n < 64) v.* = @bitCast(@as(u64, @bitCast(v.*)) & ((@as(u64, 1) << @intCast(n)) - 1));
        }
        if (p.flip) v.* ^= std.math.minInt(i64);
    }
    return out;
}

/// §5.5.1 whether integer expression `r` is signed; null with no evidence
/// (a real, a host-overridable untyped parameter, a call). Shared by
/// `compareOperands`/`compareConsts` (unsigned when either operand is not)
/// and IEEE 1364-2005 §5.1.12's `>>>` (I5: the carrier's sign bit fills only
/// when the left operand is signed).
pub fn signed(vir: *const Vir, r: Inst.Ref) ?bool {
    return signedOf(vir, r, 0);
}

/// IEEE 1364-2005 §5.4.1 / §17.11.1: `$clog2`'s one argument is
/// self-determined, so an arithmetic or bitwise operator's own width is the
/// widest operand's (never floored to §3.2's 32 bits, unlike
/// `compareOperands`'s operands) (D1-G).
pub fn clog2Width(vir: *const Vir, r: Inst.Ref) ?u32 {
    return widthOf(vir, r, 0, true, {});
}

/// `clog2Width` in an instance: IEEE 1364-2005 §12.2, each overridden
/// parameter at the width `given.width(decl)` returns (null: its default's).
pub fn clog2WidthGiven(vir: *const Vir, r: Inst.Ref, given: anytype) ?u32 {
    return widthOf(vir, r, 0, true, given);
}

/// §9.14 / IEEE 1364 §17.11.1 `$clog2`'s argument `arg` (the old
/// `analog/clog2.zig` `lowerClog2`): integral (E0892), every intermediate
/// within the carrier its operator lowers on (E0893, the old
/// `constfold_size.measuredPlan`), and wider than 64 bits only as a
/// literal or a parameter that holds one exactly (E0893). True after a
/// diagnostic.
pub fn clog2Check(s: *Sema, unit: *Sema.Unit, arg: Inst.Ref, src: Inst.Ref) Allocator.Error!bool {
    assert(@backingInt(unit.file) < s.zcu.files.len);
    const before = s.zcu.failed.len;
    defer assert(s.zcu.failed.len >= before);
    if (arg == .none) return false; // the arity is judged by the caller
    const vir = unit.vir;
    if (staticType(vir, arg)) |t| if (!t.eql(.integer_type)) {
        try s.fail(.E0892, unit.file, src, "got {s}", .{t.name()});
        return true;
    };
    if (try intermediate(s, unit, arg, 0, 0)) |bad| {
        try s.fail(.E0893, unit.file, bad.at, "this intermediate needs {d} bits", .{bad.width});
        return true;
    }
    const w = (try ownWidth(s, unit, arg, 0)) orelse return false;
    if (w <= 64 or try wideCarrier(s, unit, arg, 0)) return false;
    try s.fail(.E0893, unit.file, src, "the {d}-bit operand has no exact wide carrier", .{w});
    return true;
}

/// IEEE 1364-2005 §5.4.1/§5.5 `$clog2`'s run-time argument `arg` lowered
/// at its own type: every context-determined operator wraps to the
/// argument's width (sign-extending when it is signed), a shift or power
/// count, a logical operand, a comparison's operands and a ternary's
/// condition at their own (Table 5-22), so `(a + 4'sh1) / 4'sh2` with
/// `a = 7` is -8 / 2 = -4 = 1100b. A width of 32 bits or more is §3.2's
/// carrier, lowered as any integer expression (`expr.lower`). Returns the
/// value and, when it was sized, the width it is exact at (null: the
/// caller's width stands).
pub fn clog2Arg(s: *Sema, b: *Block, arg: Inst.Ref) Allocator.Error!struct { Ref, ?u32 } {
    var env = try decl.envOf(s, b.unit);
    defer env.deinit();
    var e: E1364.Eval = .{ .env = &env, .a = s.arena };
    const t = (try e.typeOf(arg)) orelse return .{ try plain(s, b, arg), null };
    const v = try sized(s, b, &e, arg, t, 0);
    return .{ v, if (t.real or t.width >= 32) null else t.width };
}

/// VD-089 (the old `analog/clog2.zig` `hostSized`): `$clog2`'s value `v`
/// and width `w` once a card may set an untyped integer parameter `arg`
/// reads. A card value is an unsized integer, 32 bits, or 64 when a value
/// needs them, and the operand is read as plain integer arithmetic, so
/// where the card sets one (`$param_given`) those replace `v` and `w`.
/// `[v, w]` unchanged when `arg` reads no such parameter.
pub fn clog2Host(s: *Sema, b: *Block, arg: Inst.Ref, v: Ref, w: Ref) Allocator.Error![2]Ref {
    var given: ?Ref = null;
    var fits: Ref = .fromIntern(.one);
    try hostSized(s, b, arg, &given, &fits, 0);
    const g = given orelse return .{ v, w };
    // ponytail: one `given` and one `fits` for all of them, as the old side.
    const whole = try plain(s, b, arg);
    const m = try expr.unOp(s, b, .ineg, g);
    const value = try expr.binOp(s, b, .bitor, try expr.binOp(s, b, .bitand, whole, m), try expr.binOp(s, b, .bitand, v, try expr.unOp(s, b, .bitnot, m)));
    // 64 - 32 * fits, then w + given * (that - w): small integers.
    const host_w = try expr.binOp(s, b, .isub, try int(s, 64), try expr.binOp(s, b, .imul, try int(s, 32), fits));
    const width = try expr.binOp(s, b, .iadd, w, try expr.binOp(s, b, .imul, g, try expr.binOp(s, b, .isub, host_w, w)));
    return .{ value, width };
}

// ---- private ----

const E1364 = @import("eval_1364.zig");

fn plain(s: *Sema, b: *Block, r: Inst.Ref) Allocator.Error!Ref {
    return expr.coerce(s, b, try expr.lower(s, b, r), .integer_type);
}

fn int(s: *Sema, v: i64) Allocator.Error!Ref {
    return .fromIntern(try decl.intern(s, .{ .int = v }));
}

/// `x`, a value on §3.2's carrier, as the `w`-bit value of a `signed` or
/// unsigned type (sign- or zero-extended from bit `w - 1`). `w < 32`.
fn wrap(s: *Sema, b: *Block, x: Ref, w: u32, is_signed: bool) Allocator.Error!Ref {
    assert(w >= 1 and w < 32);
    const low = try expr.binOp(s, b, .bitand, x, try int(s, (@as(i64, 1) << @intCast(w)) - 1));
    if (!is_signed) return low;
    const m = try int(s, @as(i64, 1) << @intCast(w - 1));
    return expr.binOp(s, b, .isub, try expr.binOp(s, b, .bitxor, low, m), m);
}

/// `r` lowered at type `t` (`clog2Arg`).
fn sized(s: *Sema, b: *Block, e: *E1364.Eval, r: Inst.Ref, t: E1364.Type, depth: u32) Allocator.Error!Ref {
    // ponytail: a 32-bit or wider context is today's carrier arithmetic;
    // the narrow contexts are the ones a carrier operator gets wrong.
    if (t.real or t.width >= 32 or depth >= depth_max) return plain(s, b, r);
    const vir = b.unit.vir;
    const i = r.toIndex() orelse return plain(s, b, r);
    const data = vir.instructions.items(.data)[@backingInt(i)];
    const tag = vir.instructions.items(.tag)[@backingInt(i)];
    const d = depth + 1;
    const v: Ref = switch (tag) {
        .add, .sub, .mul, .div, .mod, .bit_and, .bit_or, .bit_xor, .bit_xnor => blk: {
            const bin = decl.payloadOf(vir, Inst.Bin, i);
            const x = try sized(s, b, e, bin.lhs, t, d);
            const y = try sized(s, b, e, bin.rhs, t, d);
            break :blk try expr.binOp(s, b, switch (tag) {
                .add => .iadd,
                .sub => .isub,
                .mul => .imul,
                .div => .idiv,
                .mod => .imod,
                .bit_and => .bitand,
                .bit_or => .bitor,
                .bit_xor => .bitxor,
                else => .bitxnor, // else: `~^`, the prong's last
            }, x, y);
        },
        .pos => return sized(s, b, e, data.un_node.operand, t, d),
        .neg => try expr.unOp(s, b, .ineg, try sized(s, b, e, data.un_node.operand, t, d)),
        .bit_not => try expr.unOp(s, b, .bitnot, try sized(s, b, e, data.un_node.operand, t, d)),
        .shl, .shr, .pow => blk: {
            const bin = decl.payloadOf(vir, Inst.Bin, i);
            // A count is self-determined (Table 5-22).
            const n = try own(s, b, e, bin.rhs, d);
            var x = try sized(s, b, e, bin.lhs, t, d);
            // `>>` shifts the `w`-bit pattern, not the carrier's sign bits.
            if (tag == .shr) x = try wrap(s, b, x, t.width, false);
            break :blk try expr.binOp(s, b, switch (tag) {
                .shl => .shl,
                .shr => .shr,
                else => .ipow, // else: `**`, the prong's last
            }, x, n);
        },
        .not => return expr.unOp(s, b, .lognot, try truth(s, b, e, data.un_node.operand, d)),
        .bool_and, .bool_or => {
            const bin = decl.payloadOf(vir, Inst.Bin, i);
            return expr.binOp(s, b, if (tag == .bool_and) .bitand else .bitor, try truth(s, b, e, bin.lhs, d), try truth(s, b, e, bin.rhs, d));
        },
        .lt, .gt, .lte, .gte, .eq, .neq => {
            const bin = decl.payloadOf(vir, Inst.Bin, i);
            const lt = (try e.typeOf(bin.lhs)) orelse return plain(s, b, r);
            const rt = (try e.typeOf(bin.rhs)) orelse return plain(s, b, r);
            // The operands share their own context, apart from the parent's.
            const ct = E1364.common(lt, rt);
            if (ct.real or ct.width >= 32) return plain(s, b, r);
            const x = try sized(s, b, e, bin.lhs, ct, d);
            const y = try sized(s, b, e, bin.rhs, ct, d);
            return expr.binOp(s, b, switch (tag) {
                .lt => .ilt,
                .gt => .igt,
                .lte => .ile,
                .gte => .ige,
                .eq => .ieq,
                else => .ine, // else: `!=`, the prong's last
            }, x, y);
        },
        .ternary => blk: {
            const tr = decl.payloadOf(vir, Inst.Triple, i);
            const c = try truth(s, b, e, tr.a, d);
            const x = try sized(s, b, e, tr.b, t, d);
            const y = try sized(s, b, e, tr.c, t, d);
            // `y + c * (x - y)`: both arms are side-effect free integers here.
            break :blk try expr.binOp(s, b, .iadd, y, try expr.binOp(s, b, .imul, c, try expr.binOp(s, b, .isub, x, y)));
        },
        else => blk: { // else: every other instruction takes the general case
            // A name, a literal or a call: its own value, extended to `t`
            // by `t`'s signedness (§5.5.1).
            const ot = (try e.typeOf(r)) orelse return plain(s, b, r);
            const x = try plain(s, b, r);
            break :blk if (!ot.real and ot.width < t.width) try wrap(s, b, x, ot.width, t.signed) else x;
        },
    };
    return wrap(s, b, v, t.width, t.signed);
}

/// ORs into `given` each card-set flag and ANDs into `fits` each 32-bit
/// fit of a card-settable untyped integer parameter `r` reads (`clog2Host`).
fn hostSized(s: *Sema, b: *Block, r: Inst.Ref, given: *?Ref, fits: *Ref, depth: u32) Allocator.Error!void {
    if (depth >= depth_max) return;
    const vir = b.unit.vir;
    const i = r.toIndex() orelse return;
    const data = vir.instructions.items(.data)[@backingInt(i)];
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .decl_ref => {
            const d = decl.canonical(vir, data.decl_tok.decl);
            if (vir.instructions.items(.tag)[@backingInt(d)] != .param) return;
            const p = decl.payloadOf(vir, Inst.Param, d);
            if (p.flags.kind != .parameter or p.flags.local or p.flags.storage != .none or p.range.len != 0) return;
            const bind = b.unit.binds.get(d) orelse return;
            if (bind != .param) return;
            const val = s.param_args.items[@backingInt(bind.param)];
            if (!val.ty.eql(.integer_type)) return;
            const set = try expr.binOp(s, b, .ine, try expr.call(s, b, @backingInt(vams.SysFn.Tag.@"$param_given"), .integer_type, &.{val.ref}), .fromIntern(.zero));
            const lo = try expr.binOp(s, b, .ige, val.ref, try int(s, std.math.minInt(i32)));
            const hi = try expr.binOp(s, b, .ile, val.ref, try int(s, std.math.maxInt(i32)));
            given.* = if (given.*) |g| try expr.binOp(s, b, .bitor, g, set) else set;
            fits.* = try expr.binOp(s, b, .bitand, fits.*, try expr.binOp(s, b, .bitand, lo, hi));
        },
        .pos, .neg, .not, .bit_not => try hostSized(s, b, data.un_node.operand, given, fits, depth + 1),
        .add, .sub, .mul, .div, .mod, .pow, .shl, .shr, .ashl, .ashr, .lt, .gt, .lte, .gte, .eq, .neq, .bit_and, .bit_or, .bit_xor, .bit_xnor, .bool_and, .bool_or => {
            const bin = decl.payloadOf(vir, Inst.Bin, i);
            try hostSized(s, b, bin.lhs, given, fits, depth + 1);
            try hostSized(s, b, bin.rhs, given, fits, depth + 1);
        },
        .ternary => {
            const t = decl.payloadOf(vir, Inst.Triple, i);
            for ([_]Inst.Ref{ t.a, t.b, t.c }) |x| try hostSized(s, b, x, given, fits, depth + 1);
        },
        else => {}, // else: a literal or a call: no parameter read here
    }
}

/// `r` at its own self-determined type.
fn own(s: *Sema, b: *Block, e: *E1364.Eval, r: Inst.Ref, depth: u32) Allocator.Error!Ref {
    const t = (try e.typeOf(r)) orelse return plain(s, b, r);
    return sized(s, b, e, r, t, depth);
}

/// `r != 0` at `r`'s own type, as 0 or 1.
fn truth(s: *Sema, b: *Block, e: *E1364.Eval, r: Inst.Ref, depth: u32) Allocator.Error!Ref {
    return expr.binOp(s, b, .ine, try own(s, b, e, r, depth), .fromIntern(.zero));
}

/// An intermediate of `$clog2`'s argument too wide for its operator.
const Wide = struct { at: Inst.Ref, width: u64 };

/// The type `r` has from its text alone: a literal's, or a declared
/// variable's or parameter's; null when only lowering knows.
fn staticType(vir: *const Vir, r: Inst.Ref) ?Sema.Type {
    const i = r.toIndex() orelse return null;
    const storage = switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .real => return .real_type,
        .str => return .string_type,
        .int, .big_int => return .integer_type,
        .decl_ref => blk: {
            const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl);
            break :blk switch (vir.instructions.items(.tag)[@backingInt(d)]) {
                .variable => decl.payloadOf(vir, Inst.Variable, d).flags.storage,
                .param => decl.payloadOf(vir, Inst.Param, d).flags.storage,
                else => return null, // else: no declared type here
            };
        },
        else => return null, // else: an operator's type is lowering's
    };
    return switch (storage) {
        .real, .realtime => .real_type,
        .string => .string_type,
        .integer, .time => .integer_type,
        .none, .reg => null,
    };
}

/// The first node under `r`, sized in context `parent`, whose operator
/// lowers on a narrower carrier than its width (IEEE 1364-2005 Table 5-22
/// for the contexts; 32 bits for arithmetic, shifts, `**` and negation, 64
/// for the bitwise operators, `+`, `~` and `?:`), or null.
fn intermediate(s: *Sema, unit: *Sema.Unit, r: Inst.Ref, parent: u64, depth: u32) Allocator.Error!?Wide {
    if (depth > depth_max) return null;
    const i = r.toIndex() orelse return null;
    const vir = unit.vir;
    const w = @max(parent, (try ownWidth(s, unit, r, 0)) orelse return null);
    const data = vir.instructions.items(.data)[@backingInt(i)];
    const tag = vir.instructions.items(.tag)[@backingInt(i)];
    const bad: Wide = .{ .at = r, .width = w };
    switch (tag) {
        .neg, .pos, .bit_not => {
            if (w > @as(u64, if (tag == .neg) 32 else 64)) return bad;
            return intermediate(s, unit, data.un_node.operand, w, depth + 1);
        },
        .not, .red_and, .red_nand, .red_or, .red_nor, .red_xor, .red_xnor => return intermediate(s, unit, data.un_node.operand, 0, depth + 1),
        .add, .sub, .mul, .div, .mod, .bit_and, .bit_or, .bit_xor, .bit_xnor => {
            const bitwise = switch (tag) {
                .bit_and, .bit_or, .bit_xor, .bit_xnor => true,
                else => false, // else: the arithmetic operators wrap at 32
            };
            if (w > @as(u64, if (bitwise) 64 else 32)) return bad;
            const x = decl.payloadOf(vir, Inst.Bin, i);
            return (try intermediate(s, unit, x.lhs, w, depth + 1)) orelse intermediate(s, unit, x.rhs, w, depth + 1);
        },
        .pow, .shl, .shr, .ashl, .ashr => {
            if (w > 32) return bad;
            const x = decl.payloadOf(vir, Inst.Bin, i);
            return (try intermediate(s, unit, x.lhs, w, depth + 1)) orelse intermediate(s, unit, x.rhs, 0, depth + 1);
        },
        .lt, .gt, .lte, .gte, .eq, .neq, .case_eq, .case_neq => {
            const x = decl.payloadOf(vir, Inst.Bin, i);
            const c = @max((try ownWidth(s, unit, x.lhs, 0)) orelse return null, (try ownWidth(s, unit, x.rhs, 0)) orelse return null);
            if (c > 64) return .{ .at = r, .width = c };
            return (try intermediate(s, unit, x.lhs, c, depth + 1)) orelse intermediate(s, unit, x.rhs, c, depth + 1);
        },
        .bool_and, .bool_or => {
            const x = decl.payloadOf(vir, Inst.Bin, i);
            return (try intermediate(s, unit, x.lhs, 0, depth + 1)) orelse intermediate(s, unit, x.rhs, 0, depth + 1);
        },
        .ternary => {
            if (w > 64) return bad;
            const t = decl.payloadOf(vir, Inst.Triple, i);
            if (try intermediate(s, unit, t.a, 0, depth + 1)) |x| return x;
            return (try intermediate(s, unit, t.b, w, depth + 1)) orelse intermediate(s, unit, t.c, w, depth + 1);
        },
        else => return null, // else: a primary keeps its own width
    }
}

/// IEEE 1364-2005 §5.4.1's self-determined width of `r`, a ranged
/// parameter or reg by its folded range; null when unknown.
fn ownWidth(s: *Sema, unit: *Sema.Unit, r: Inst.Ref, depth: u32) Allocator.Error!?u64 {
    if (depth > depth_max) return null;
    const i = r.toIndex() orelse return null;
    const vir = unit.vir;
    const data = vir.instructions.items(.data)[@backingInt(i)];
    const format = @import("format.zig");
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .decl_ref => {
            const d = decl.canonical(vir, data.decl_tok.decl);
            switch (vir.instructions.items(.tag)[@backingInt(d)]) {
                .param => {
                    const p = decl.payloadOf(vir, Inst.Param, d);
                    if (p.range.len != 0) return format.rangeWidth(s, unit, p.range);
                    if (p.flags.storage != .none) return 32;
                    const body = vir.body(p.value);
                    if (body.len == 0) return null;
                    return ownWidth(s, unit, body[body.len - 1].toRef(), depth + 1);
                },
                .variable => {
                    const v = decl.payloadOf(vir, Inst.Variable, d);
                    if (v.range.len != 0) return format.rangeWidth(s, unit, v.range);
                    return if (v.flags.storage == .reg) 1 else 32;
                },
                else => return 32, // else: a genvar or an integer form is §3.2's 32 bits
            }
        },
        .pos, .neg, .bit_not => return ownWidth(s, unit, data.un_node.operand, depth + 1),
        .add, .sub, .mul, .div, .mod, .bit_and, .bit_or, .bit_xor, .bit_xnor => {
            const x = decl.payloadOf(vir, Inst.Bin, i);
            return @max((try ownWidth(s, unit, x.lhs, depth + 1)) orelse return null, (try ownWidth(s, unit, x.rhs, depth + 1)) orelse return null);
        },
        .pow, .shl, .shr, .ashl, .ashr => return ownWidth(s, unit, decl.payloadOf(vir, Inst.Bin, i).lhs, depth + 1),
        .ternary => {
            const t = decl.payloadOf(vir, Inst.Triple, i);
            return @max((try ownWidth(s, unit, t.b, depth + 1)) orelse return null, (try ownWidth(s, unit, t.c, depth + 1)) orelse return null);
        },
        else => return if (clog2Width(vir, r)) |w| w else null, // else: a literal, a one-bit result or a call: the plain walk's
    }
}

/// The old `clog2WideCarrier`: whether a wide `r` keeps every bit on the
/// way to `$clog2` — a literal with no x or z, or a parameter whose range
/// is exactly its default's width and whose default is such a carrier.
fn wideCarrier(s: *Sema, unit: *Sema.Unit, r: Inst.Ref, depth: u32) Allocator.Error!bool {
    if (depth > depth_max) return false;
    const i = r.toIndex() orelse return false;
    const vir = unit.vir;
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .int => return true,
        .big_int => return std.mem.findAny(u8, vir.string(decl.payloadOf(vir, Inst.BigInt, i).digits), "xzXZ?") == null,
        .decl_ref => {
            const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl);
            if (vir.instructions.items(.tag)[@backingInt(d)] != .param) return false;
            const p = decl.payloadOf(vir, Inst.Param, d);
            const body = vir.body(p.value);
            if (body.len == 0) return false;
            const default = body[body.len - 1].toRef();
            if (p.range.len != 0) {
                const declared = (try @import("format.zig").rangeWidth(s, unit, p.range)) orelse return false;
                if (declared != ((try ownWidth(s, unit, default, depth + 1)) orelse return false)) return false;
            }
            return wideCarrier(s, unit, default, depth + 1);
        },
        else => return false, // else: no proof the carrier keeps every high bit
    }
}

fn plan(vir: *const Vir, l: Inst.Ref, r: Inst.Ref) ?Plan {
    if ((signedOf(vir, l, 0) orelse true) and (signedOf(vir, r, 0) orelse true)) return null;
    const widths = [2]?u32{ widthOf(vir, l, 0, false, {}), widthOf(vir, r, 0, false, {}) };
    var flip = false;
    for (widths) |w| flip = flip or (w orelse 0) >= 64;
    return .{ .widths = widths, .flip = flip };
}

fn signedOf(vir: *const Vir, r: Inst.Ref, depth: u32) ?bool {
    if (depth > depth_max) return null;
    const i = r.toIndex() orelse return null;
    const data = vir.instructions.items(.data)[@backingInt(i)];
    return switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .int => true,
        .big_int => decl.payloadOf(vir, Inst.BigInt, i).flags.signed,
        .decl_ref => nameSigned(vir, decl.canonical(vir, data.decl_tok.decl), depth),
        .pos, .neg, .bit_not => signedOf(vir, data.un_node.operand, depth + 1),
        // §4.2.11: the right operand "has no effect on the signedness".
        .shl, .shr, .ashl, .ashr, .pow => signedOf(vir, decl.payloadOf(vir, Inst.Bin, i).lhs, depth + 1),
        // §5.5.1 "If any operand is unsigned, the result is unsigned".
        .add, .sub, .mul, .div, .mod, .bit_and, .bit_or, .bit_xor, .bit_xnor => both(vir, decl.payloadOf(vir, Inst.Bin, i), depth),
        // §5.5.1 "Comparison results (1, 0) are unsigned".
        .lt, .gt, .lte, .gte, .eq, .neq, .case_eq, .case_neq => false,
        .ternary => blk: {
            const t = decl.payloadOf(vir, Inst.Triple, i);
            break :blk both(vir, .{ .lhs = t.b, .rhs = t.c }, depth);
        },
        .elem => signedOf(vir, decl.payloadOf(vir, Inst.Bin, i).lhs, depth + 1),
        else => null, // else: no declared integer provenance
    };
}

fn both(vir: *const Vir, x: Inst.Bin, depth: u32) ?bool {
    const a = signedOf(vir, x.lhs, depth + 1) orelse return null;
    const c = signedOf(vir, x.rhs, depth + 1) orelse return null;
    return a and c;
}

/// A name's signedness: an `integer` is signed; an untyped local
/// parameter has its default's; anything else gives no evidence.
fn nameSigned(vir: *const Vir, d: Inst.Index, depth: u32) ?bool {
    switch (vir.instructions.items(.tag)[@backingInt(d)]) {
        .variable => return if (decl.payloadOf(vir, Inst.Variable, d).flags.storage == .integer) true else null,
        .io => return if (decl.payloadOf(vir, Inst.Io, d).flags.storage == .integer) true else null,
        .param => {
            const p = decl.payloadOf(vir, Inst.Param, d);
            if (p.flags.storage == .integer) return true;
            const value = untypedLocalDefault(vir, p) orelse return null;
            return signedOf(vir, value, depth + 1);
        },
        else => return null, // else: no declared integer
    }
}

/// The default of an untyped, unranged local parameter, whose type and
/// width are its value's (IEEE 1364-2005 §12.2); null for any other.
fn untypedLocalDefault(vir: *const Vir, p: Inst.Param) ?Inst.Ref {
    if (!p.flags.local and p.flags.kind != .localparam) return null;
    return untypedDefault(vir, p);
}

/// `untypedLocalDefault` without the local-only restriction, for
/// `clog2Width`'s self-determined walk (IEEE 1364-2005 §12.2: an untyped
/// parameter's type and size are its default's, whether or not it is
/// overridable).
fn untypedDefault(vir: *const Vir, p: Inst.Param) ?Inst.Ref {
    if (p.flags.storage != .none or p.range.len != 0) return null;
    const body = vir.body(p.value);
    if (body.len == 0) return null;
    return body[body.len - 1].toRef();
}

/// The old `operandWidth`/`clog2Width`'s `expressionWidth`: the widest
/// operand the size passes through, at least §3.2's 32 bits once an
/// operator passed it on (`self_determined = false`, `compareOperands`'s
/// use), or exactly as written (`self_determined = true`, `clog2Width`'s:
/// IEEE 1364-2005 §5.4.1). Null when a name's width is unknown.
fn widthOf(vir: *const Vir, root: Inst.Ref, depth0: u32, comptime self_determined: bool, given: anytype) ?u32 {
    var stack: [64]struct { r: Inst.Ref, depth: u32 } = undefined;
    var n: usize = 1;
    stack[0] = .{ .r = root, .depth = depth0 };
    var widest: u32 = 0;
    while (n != 0) {
        n -= 1;
        const at = stack[n];
        if (at.depth > depth_max) return null;
        const i = at.r.toIndex() orelse return null;
        const data = vir.instructions.items(.data)[@backingInt(i)];
        var push: [2]Inst.Ref = .{ .none, .none };
        const w: u32 = switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            .int => if (std.math.cast(i32, data.int) != null or std.math.cast(u32, data.int) != null) 32 else 64,
            .big_int => size: {
                const x = decl.payloadOf(vir, Inst.BigInt, i);
                break :size if (x.size != 0) x.size else 32;
            },
            .decl_ref => blk: {
                const d = decl.canonical(vir, data.decl_tok.decl);
                if (@TypeOf(given) != void) if (given.width(d)) |gw| break :blk gw;
                break :blk nameWidth(vir, d, at.depth, self_determined, given) orelse return null;
            },
            .pos, .neg, .bit_not => blk: {
                push[0] = data.un_node.operand;
                break :blk 0;
            },
            // §4.2.10 a reduction, and §4.2.8 `!`, are self-determined
            // one-bit results; outside that context every integer form not
            // named below is §3.2's 32-bit integer.
            .not, .red_and, .red_nand, .red_or, .red_nor, .red_xor, .red_xnor => if (self_determined) 1 else 32,
            .bit_and, .bit_or, .bit_xor, .bit_xnor => blk: {
                const x = decl.payloadOf(vir, Inst.Bin, i);
                push = .{ x.lhs, x.rhs };
                break :blk 0;
            },
            // §5.4.1: non-self-determined, these widen to §3.2's 32 bits;
            // self-determined, they are the widest of their operands'.
            .add, .sub, .mul, .div, .mod => if (self_determined) blk: {
                const x = decl.payloadOf(vir, Inst.Bin, i);
                push = .{ x.lhs, x.rhs };
                break :blk 0;
            } else 32,
            // §4.2.11: the right operand has no effect on the width either.
            .pow, .shl, .shr, .ashl, .ashr => if (self_determined) blk: {
                push[0] = decl.payloadOf(vir, Inst.Bin, i).lhs;
                break :blk 0;
            } else 32,
            .lt, .gt, .lte, .gte, .eq, .neq, .case_eq, .case_neq, .bool_and, .bool_or => if (self_determined) 1 else 32,
            .ternary => blk: {
                const t = decl.payloadOf(vir, Inst.Triple, i);
                push = .{ t.b, t.c };
                break :blk 0;
            },
            // §9.11 `$realtobits` returns the double's 64-bit pattern.
            .call_sys => if (std.mem.eql(u8, vir.string(decl.payloadOf(vir, Inst.SysCall, i).name), "$realtobits")) 64 else 32,
            else => 32, // else: every other integer form is §3.2's 32-bit integer
        };
        widest = @max(widest, if (i == root.toIndex().?) w else widthFloor(w, self_determined));
        for (push) |p| if (p != .none) {
            if (n == stack.len) return null;
            stack[n] = .{ .r = p, .depth = at.depth + 1 };
            n += 1;
        };
    }
    return widest;
}

fn widthFloor(w: u32, comptime self_determined: bool) u32 {
    const out = if (self_determined) w else @max(w, 32);
    assert(out >= w);
    return out;
}

/// A name's bit length: 32 for an `integer`, an untyped local parameter's
/// default's (any untyped parameter's, self-determined: IEEE 1364-2005
/// §12.2); null when nothing states it.
fn nameWidth(vir: *const Vir, d: Inst.Index, depth: u32, comptime self_determined: bool, given: anytype) ?u32 {
    switch (vir.instructions.items(.tag)[@backingInt(d)]) {
        .variable => return if (decl.payloadOf(vir, Inst.Variable, d).flags.storage == .integer) 32 else null,
        .io => return if (decl.payloadOf(vir, Inst.Io, d).flags.storage == .integer) 32 else null,
        .param => {
            const p = decl.payloadOf(vir, Inst.Param, d);
            if (p.flags.storage == .integer) return 32;
            if (depth > depth_max) return null;
            const default = if (self_determined) untypedDefault(vir, p) else untypedLocalDefault(vir, p);
            return widthOf(vir, default orelse return null, depth + 1, self_determined, given);
        },
        else => return null, // else: no declared integer
    }
}
