//! A contribution's right-hand side split for §5.6.1.2 (the old
//! `analog/reactive.zig`): each term of a sum is resistive, or a linear
//! `ddt` term whose argument is a charge (one charge site each, its factor a
//! constant or, when the solve moves it, the path form `acc(c·ΔB) + c·ΔB`).
//! Cites: VAMS-2023 §4.5.3, §5.6.1.2.
//!
//! Contents:
//! - `pub const Split = struct`, `pub const Site = struct`
//! - `pub fn split(s: *Sema, b: *Block, r: Inst.Ref, negate: bool, out: *Split) Allocator.Error!void`
//! - `pub fn coeffIsConst(s: *const Sema, c: Ref) bool`

const std = @import("std");
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const expr = @import("expr.zig");
const Inst = vams.Vir.Inst;
const Block = Sema.Block;
const Ref = Air.Inst.Ref;

/// A `<+` right-hand side split into its resistive and reactive sums and
/// the charge sites of its `ddt` terms.
pub const Split = struct {
    resist: ?Ref = null,
    react: ?Ref = null,
    sites: std.ArrayList(Site) = .empty,
};
/// One charge site of a split: its charge, its sign in the sum, and
/// whether it joins the truncation-error check (`op.siteLte`).
pub const Site = struct { charge: Ref, negate: bool, lte: bool };

/// One linear `ddt` term: its argument `b` and the factor on it.
/// `lte_given`: a `ddt` of the term carries its own `vera_lte` suffix, which
/// then decides the term's site (the first such, as the old `siteLte`).
const Reactive = struct { b: Ref, coeff: ?Ref = null, coeff_nonconst: bool = false, lte: bool = true, lte_given: bool = false };

/// The old `reactive.splitTerm`: a sum's terms, each a linear `ddt` term
/// (into `react`, with a charge site) or a resistive one.
pub fn split(s: *Sema, b: *Block, r: Inst.Ref, negate: bool, out: *Split) Allocator.Error!void {
    return splitDepth(s, b, r, negate, out, 0);
}

fn splitDepth(s: *Sema, b: *Block, r: Inst.Ref, negate: bool, out: *Split, depth: u32) Allocator.Error!void {
    const i = r.toIndex() orelse return;
    if (depth > expr.depth_max) return;
    const vir = b.unit.vir;
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .add, .sub => |tag| {
            const bin = decl.payloadOf(vir, Inst.Bin, i);
            try splitDepth(s, b, bin.lhs, negate, out, depth + 1);
            return splitDepth(s, b, bin.rhs, if (tag == .sub) !negate else negate, out, depth + 1);
        },
        .pos => return splitDepth(s, b, vir.instructions.items(.data)[@backingInt(i)].un_node.operand, negate, out, depth + 1),
        .neg => return splitDepth(s, b, vir.instructions.items(.data)[@backingInt(i)].un_node.operand, !negate, out, depth + 1),
        // `c * (ddt(a) + ddt(b))`: the factor over the sum's own split, its
        // charges one site (the old `reactive.zig`'s scaled sum).
        .mul, .div => |tag| {
            const bin = decl.payloadOf(vir, Inst.Bin, i);
            const sum_left = isSum(vir, bin.lhs) and containsDdt(b.unit, bin.lhs, 0) and !containsDdt(b.unit, bin.rhs, 0);
            const sum_right = tag == .mul and isSum(vir, bin.rhs) and containsDdt(b.unit, bin.rhs, 0) and !containsDdt(b.unit, bin.lhs, 0);
            if (sum_left or sum_right) {
                const c = try expr.coerce(s, b, try expr.lower(s, b, if (sum_left) bin.rhs else bin.lhs), .real);
                var inner: Split = .{};
                try splitDepth(s, b, if (sum_left) bin.lhs else bin.rhs, false, &inner, depth + 1);
                const op: Air.Inst.Tag = if (tag == .div) .fdiv else .fmul;
                if (inner.resist) |v| try accumulate(s, b, &out.resist, if (tag == .div) try expr.binOp(s, b, .fdiv, v, c) else try expr.binOp(s, b, .fmul, c, v), negate);
                if (inner.react) |q| {
                    var t: Reactive = .{ .b = q };
                    for (inner.sites.items) |site| t.lte = t.lte and site.lte;
                    try mulCoeff(s, b, &t, c, op);
                    const charge = try finishReactive(s, b, t);
                    try accumulate(s, b, &out.react, charge, negate);
                    try out.sites.append(s.arena, .{ .charge = charge, .negate = negate, .lte = t.lte });
                }
                return;
            }
        },
        else => {}, // else: one term
    }
    if (linearDdt(b.unit, r, 0)) {
        const t = (try term(s, b, r)) orelse return;
        // §7.2.1 "the derivative with respect to time of a digital value is
        // always zero", and a parameter's is too: a `ddt` operand built of
        // constants, parameters and digital reads (all `arg`s) changes only
        // between solves, so it has no charge (the old side drops the term).
        if (solveConst(s, t.b, 0)) return;
        const q = try finishReactive(s, b, t);
        try accumulate(s, b, &out.react, q, negate);
        try out.sites.append(s.arena, .{ .charge = q, .negate = negate, .lte = t.lte });
        return;
    }
    const v = try expr.coerce(s, b, try expr.lower(s, b, r), .real);
    try accumulate(s, b, &out.resist, v, negate);
}

/// Whether `r` is a sum, a difference or a sign over one.
fn isSum(vir: *const @import("vams").Vir, r: Inst.Ref) bool {
    const i = r.toIndex() orelse return false;
    return switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .add, .sub, .neg, .pos => true,
        else => false,
    };
}

/// A factor a solve cannot change: a constant or a parameter.
pub fn coeffIsConst(s: *const Sema, c: Ref) bool {
    if (c.toInterned() != null) return true;
    const i = c.toIndex().?;
    return s.air.instructions.items(.tag)[@backingInt(i)] == .arg;
}

// ---- private ----

/// Deepest operand chain `solveConst` follows before it answers no.
const solve_const_depth_max: u32 = 32;

/// Whether `r` is constant within a solve: a constant, an `arg` (a
/// parameter, or a §7.3.6.5 digital value the host writes between
/// solves), or pure arithmetic on such. A probe, a variable, a call
/// (`$abstime` among them) or a chain past `solve_const_depth_max` is not.
fn solveConst(s: *const Sema, r: Ref, depth: u32) bool {
    if (r.toInterned() != null) return true;
    if (depth >= solve_const_depth_max) return false;
    const i = r.toIndex().?;
    const data = s.air.instructions.items(.data)[@backingInt(i)];
    return switch (s.air.instructions.items(.tag)[@backingInt(i)]) {
        .arg => true,
        .fadd, .fsub, .fmul, .fdiv, .iadd, .isub, .imul => solveConst(s, data.bin_op.lhs, depth + 1) and solveConst(s, data.bin_op.rhs, depth + 1),
        .fneg, .ineg, .if_cast, .fi_cast => solveConst(s, data.un_op, depth + 1),
        else => false, // else: a probe, a load, a call or an operator moves within a solve
    };
}

fn accumulate(s: *Sema, b: *Block, slot: *?Ref, v: Ref, negate: bool) Allocator.Error!void {
    slot.* = if (slot.*) |old|
        try expr.binOp(s, b, if (negate) .fsub else .fadd, old, v)
    else if (negate) try expr.unOp(s, b, .fneg, v) else v;
}

fn isDdt(unit: *const Sema.Unit, i: Inst.Index) bool {
    const vir = unit.vir;
    if (vir.instructions.items(.tag)[@backingInt(i)] != .call_sys) return false;
    return std.mem.eql(u8, vir.string(decl.payloadOf(vir, Inst.SysCall, i).name), "ddt");
}

fn containsDdt(unit: *const Sema.Unit, r: Inst.Ref, depth: u32) bool {
    const i = r.toIndex() orelse return false;
    if (depth > expr.depth_max) return false;
    if (isDdt(unit, i)) return true;
    const vir = unit.vir;
    return switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .pos, .neg, .not, .bit_not => containsDdt(unit, vir.instructions.items(.data)[@backingInt(i)].un_node.operand, depth + 1),
        .add, .sub, .mul, .div, .mod, .pow, .lt, .gt, .lte, .gte, .eq, .neq, .bool_and, .bool_or => blk: {
            const bin = decl.payloadOf(vir, Inst.Bin, i);
            break :blk containsDdt(unit, bin.lhs, depth + 1) or containsDdt(unit, bin.rhs, depth + 1);
        },
        .ternary => blk: {
            const t = decl.payloadOf(vir, Inst.Triple, i);
            break :blk containsDdt(unit, t.a, depth + 1) or containsDdt(unit, t.b, depth + 1) or containsDdt(unit, t.c, depth + 1);
        },
        .call_sys => for (vir.list(Inst.Ref, decl.payloadOf(vir, Inst.SysCall, i).args)) |a| {
            if (containsDdt(unit, a, depth + 1)) break true;
        } else false,
        else => false, // else: a leaf, or a construct whose ddt `reactive` never reaches
    };
}

/// The old `reactive.linearDdt`: a `ddt` on a linear spine (signs, a
/// factor, a divisor, sums of such).
fn linearDdt(unit: *const Sema.Unit, r: Inst.Ref, depth: u32) bool {
    const i = r.toIndex() orelse return false;
    if (depth > expr.depth_max) return false;
    if (isDdt(unit, i)) return true;
    const vir = unit.vir;
    return switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .pos, .neg => linearDdt(unit, vir.instructions.items(.data)[@backingInt(i)].un_node.operand, depth + 1),
        .mul => blk: {
            const bin = decl.payloadOf(vir, Inst.Bin, i);
            break :blk if (containsDdt(unit, bin.lhs, depth + 1)) !containsDdt(unit, bin.rhs, depth + 1) and linearDdt(unit, bin.lhs, depth + 1) else linearDdt(unit, bin.rhs, depth + 1);
        },
        .div => blk: {
            const bin = decl.payloadOf(vir, Inst.Bin, i);
            break :blk !containsDdt(unit, bin.rhs, depth + 1) and linearDdt(unit, bin.lhs, depth + 1);
        },
        .add, .sub => blk: {
            const bin = decl.payloadOf(vir, Inst.Bin, i);
            break :blk linearDdt(unit, bin.lhs, depth + 1) and linearDdt(unit, bin.rhs, depth + 1);
        },
        else => false, // else: no other node keeps a ddt on a linear spine
    };
}

/// The old `reactive.lowerReactive`.
fn term(s: *Sema, b: *Block, r: Inst.Ref) Allocator.Error!?Reactive {
    const i = r.toIndex() orelse return null;
    const vir = b.unit.vir;
    if (isDdt(b.unit, i)) {
        if (!try @import("op.zig").checkPlace(s, b, .ddt, r)) return null;
        const args = vir.list(Inst.Ref, decl.payloadOf(vir, Inst.SysCall, i).args);
        if (args.len == 0 or args[0] == .none) {
            try s.fail(.E0502, b.unit.file, r, "", .{});
            return null;
        }
        if (args.len > 1) _ = (try @import("op.zig").abstolArg(s, b, .ddt, args[1])) orelse return null;
        // `op.siteLte`, keeping whether the suffix was there.
        const own = try @import("op.zig").lteOf(s, b, vir.callAttrs(i), r);
        return .{ .b = try expr.coerce(s, b, try expr.lower(s, b, args[0]), .real), .lte = own orelse b.lte orelse true, .lte_given = own != null };
    }
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .pos => return term(s, b, vir.instructions.items(.data)[@backingInt(i)].un_node.operand),
        .neg => {
            var t = (try term(s, b, vir.instructions.items(.data)[@backingInt(i)].un_node.operand)) orelse return null;
            t.coeff = if (t.coeff) |old| try expr.unOp(s, b, .fneg, old) else .fromIntern(.neg_one_real);
            return t;
        },
        .mul => {
            const bin = decl.payloadOf(vir, Inst.Bin, i);
            if (containsDdt(b.unit, bin.lhs, 0)) {
                var t = (try term(s, b, bin.lhs)) orelse return null;
                try mulCoeff(s, b, &t, try expr.coerce(s, b, try expr.lower(s, b, bin.rhs), .real), .fmul);
                return t;
            }
            const c = try expr.coerce(s, b, try expr.lower(s, b, bin.lhs), .real);
            var t = (try term(s, b, bin.rhs)) orelse return null;
            try mulCoeff(s, b, &t, c, .fmul);
            return t;
        },
        .div => {
            const bin = decl.payloadOf(vir, Inst.Bin, i);
            var t = (try term(s, b, bin.lhs)) orelse return null;
            try mulCoeff(s, b, &t, try expr.coerce(s, b, try expr.lower(s, b, bin.rhs), .real), .fdiv);
            return t;
        },
        // A sum of reactive terms under a factor, `c*(ddt(a) + ddt(b))` (the
        // old `lowerReactive`): §4.5.3's ddt is linear, so the charge of the
        // sum is the sum of the charges, each side finished to its own charge
        // first so a side with its own moving factor keeps its path form.
        // `linearDdt` sends a sum with a resistive side down the resistive path.
        .add, .sub => |tag| {
            const bin = decl.payloadOf(vir, Inst.Bin, i);
            const l = (try term(s, b, bin.lhs)) orelse return null;
            const lq = try finishReactive(s, b, l);
            const rt = (try term(s, b, bin.rhs)) orelse return null;
            const rq = try finishReactive(s, b, rt);
            const first = if (l.lte_given or !rt.lte_given) l else rt;
            return .{ .b = try expr.binOp(s, b, if (tag == .add) .fadd else .fsub, lq, rq), .lte = first.lte, .lte_given = l.lte_given or rt.lte_given };
        },
        else => { // else: every other instruction takes the general case
            try s.fail(.E0512, b.unit.file, r, "a reactive term of this shape is not lowered by Sema yet", .{});
            return null;
        },
    }
}

fn mulCoeff(s: *Sema, b: *Block, t: *Reactive, c: Ref, tag: Air.Inst.Tag) Allocator.Error!void {
    t.coeff = if (t.coeff) |old|
        try expr.binOp(s, b, tag, old, c)
    else if (tag == .fdiv)
        try expr.binOp(s, b, .fdiv, .fromIntern(.one_real), c)
    else
        c;
    t.coeff_nonconst = t.coeff_nonconst or !coeffIsConst(s, c);
}

/// The charge `q` of a linear `ddt` term: `B` alone, `c·B` for a constant
/// factor, and the §5.6.1.2 path form `acc(c·ΔB) + c·ΔB` otherwise.
fn finishReactive(s: *Sema, b: *Block, t: Reactive) Allocator.Error!Ref {
    const c = t.coeff orelse return t.b;
    if (!t.coeff_nonconst) return expr.binOp(s, b, .fmul, c, t.b);
    const pb = try expr.unOp(s, b, .path_prev, t.b);
    const d = try expr.binOp(s, b, .fmul, c, try expr.binOp(s, b, .fsub, t.b, pb));
    return expr.binOp(s, b, .fadd, try expr.unOp(s, b, .path_acc, d), d);
}
