//! Expressions (Zig's `Sema/arith.zig` and the `zir*` expression handlers):
//! one Vir expression of the instance a `Block` reads in, its `Air`
//! operand and §3.2 type out. Operators choose their real or integer form
//! by the operands' types (§4.2.1, the old `analog/expr_op.zig`); an
//! operation whose operands are all constants is folded at emit time by
//! `kernels.fold`, the kernel the old MIR's run-time ops share, so a folded
//! value is the value the old interpreter computes (fold.zig). `?:`, `&&` and `||`
//! evaluate their arms only when taken (a `block` and a `cond_br`).
//! Cites: VAMS-2023 §2.6, §2.7, §3.2, §4.2, §4.2.1.1, §4.2.1.2, §4.2.4,
//! §4.2.5, §4.2.7-§4.2.12, §4.3 (Tables 4-14, 4-15); IEEE 1364-2005 Table 5-6.
//!
//! Contents:
//! - `pub const depth_max: u32`
//! - `pub fn lower(s: *Sema, b: *Block, r: Inst.Ref) Allocator.Error!Value`
//! - `pub fn coerce(s: *Sema, b: *Block, v: Value, ty: Sema.Type) Allocator.Error!Air.Inst.Ref`
//! - `pub fn toBool(s: *Sema, b: *Block, v: Value) Allocator.Error!Air.Inst.Ref`
//! - `pub fn unOp(s: *Sema, b: *Block, tag: Air.Inst.Tag, a: Air.Inst.Ref) Allocator.Error!Air.Inst.Ref`
//! - `pub fn binOp(s: *Sema, b: *Block, tag: Air.Inst.Tag, x: Air.Inst.Ref, y: Air.Inst.Ref) Allocator.Error!Air.Inst.Ref`
//! - `pub fn constOf(s: *const Sema, r: Air.Inst.Ref) ?fold.Const`
//! - `pub fn call(s: *Sema, b: *Block, callee: u32, ty: Sema.Type, args: []const Air.Inst.Ref) Allocator.Error!Air.Inst.Ref`
//! - `pub fn callOf(s: *Sema, b: *Block, i: Inst.Index) Allocator.Error!Value`
//! - `pub const poison: Value`, `pub const user_callee: u32`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const InternPool = @import("intern_pool");
const Air = @import("air");
const fold = @import("std_kernels").fold;
const sema_fold = @import("fold.zig");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const access = @import("access.zig");
const syscall = @import("syscall.zig");
const control = @import("control.zig");
const array = @import("array.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Block = Sema.Block;
const Value = Sema.Value;
const Ref = Air.Inst.Ref;

/// The deepest expression nesting lowered; past it, E0241 (docs/ARCHITECTURE.md
/// decision 2: a fixed cap with its own code).
pub const depth_max: u32 = 1 << 12;

/// `Air.Call.callee` of a §2.8.3 user system function.
pub const user_callee: u32 = std.math.maxInt(u32);

/// The value a refused operand stands for after its diagnostic.
pub const poison: Value = .{ .ref = .fromIntern(.zero_real), .ty = .real_type };

/// Lowers `r` and returns its value. A construct lowering refuses is
/// reported to `zcu.failed` and stands for `poison`.
pub fn lower(s: *Sema, b: *Block, r: Inst.Ref) Allocator.Error!Value {
    const i = r.toIndex() orelse return poison;
    if (s.expr_depth >= depth_max) {
        try s.fail(.E0241, b.unit.file, r, "{d} levels deep", .{s.expr_depth});
        return poison;
    }
    s.expr_depth += 1;
    defer s.expr_depth -= 1;
    const outer = s.expr_src;
    s.expr_src = r;
    defer s.expr_src = outer;
    const v = try inst(s, b, i);
    assert(v.ref != .none);
    return v;
}

/// `v` as a value of type `ty` (§4.2.1.1, §4.2.1.2; §2.7 a string literal
/// is its characters' integer).
pub fn coerce(s: *Sema, b: *Block, v: Value, ty: Sema.Type) Allocator.Error!Ref {
    if (ty.eql(.string_type)) return v.ref;
    const w = try strNum(s, v);
    return switch (ty.ip) {
        .real_type => if (w.ty.eql(.integer_type)) try unOp(s, b, .if_cast, w.ref) else w.ref,
        .integer_type => if (w.ty.eql(.real_type)) try unOp(s, b, .fi_cast, w.ref) else w.ref,
        .string_type => w.ref,
        else => unreachable,
    };
}

/// `v != 0` as a §4.2.8 integer 0 or 1; a string is 0.
pub fn toBool(s: *Sema, b: *Block, v: Value) Allocator.Error!Ref {
    return switch (v.ty.ip) {
        .integer_type => binOp(s, b, .ine, v.ref, .fromIntern(.zero)),
        .real_type => binOp(s, b, .fne, v.ref, .fromIntern(.zero_real)),
        .string_type => .fromIntern(.zero),
        else => unreachable,
    };
}

/// Appends value tag `tag` over `a`, or its folded constant.
pub fn unOp(s: *Sema, b: *Block, tag: Air.Inst.Tag, a: Ref) Allocator.Error!Ref {
    assert(Air.tag_info.getPtrConst(tag).class == .un_op);
    if (constOf(s, a)) |c| if (sema_fold.tag(tag, &.{c})) |r| return .fromIntern(try decl.intern(s, r));
    return s.addInst(b, .{ .tag = tag, .data = .{ .un_op = a } });
}

/// Appends value tag `tag` over `x`, `y`, or its folded constant.
pub fn binOp(s: *Sema, b: *Block, tag: Air.Inst.Tag, x: Ref, y: Ref) Allocator.Error!Ref {
    assert(Air.tag_info.getPtrConst(tag).class == .bin_op);
    if (constOf(s, x)) |cx| if (constOf(s, y)) |cy| if (sema_fold.tag(tag, &.{ cx, cy })) |r| return .fromIntern(try decl.intern(s, r));
    return s.addInst(b, .{ .tag = tag, .data = .{ .bin_op = .{ .lhs = x, .rhs = y } } });
}

/// The constant `r` reads, or null for an instruction.
pub fn constOf(s: *const Sema, r: Ref) ?fold.Const {
    const index = r.toInterned() orelse return null;
    return switch (s.zcu.intern_pool.indexToKey(index)) {
        .float => |f| .{ .real = f },
        .int => |int| switch (int.storage) {
            .small => |v| .{ .int = v },
            .big => null,
        },
        .str => |t| .{ .str = s.zcu.intern_pool.stringToSlice(t) },
        else => null, // else: a type or an undefined value folds nothing
    };
}

/// Appends a system or user call (`callee` a `SysFn.Tag`'s integer, or
/// `user_callee`) of type `ty` over `args`.
pub fn call(s: *Sema, b: *Block, callee: u32, ty: ?Sema.Type, args: []const Ref) Allocator.Error!Ref {
    const at = try s.air.addExtra(s.gpa, Air.Call{ .callee = callee, .args_len = @intCast(args.len) });
    try s.air.extra.appendSlice(s.gpa, @ptrCast(args));
    const t: InternPool.Index = if (ty) |x| x.ip else .none;
    const r = try s.addInst(b, .{ .tag = .call, .data = .{ .ty_pl = .{ .ty = t, .payload = at } } });
    assert(r.toIndex() != null);
    return r;
}

/// Lowers `i`, a `call` or `call_sys` read as a value.
pub fn callOf(s: *Sema, b: *Block, i: Inst.Index) Allocator.Error!Value {
    const vir = b.unit.vir;
    if (vir.instructions.items(.tag)[@backingInt(i)] == .call_sys) return syscall.lower(s, b, decl.payloadOf(vir, Inst.SysCall, i), i.toRef());
    return callExpr(s, b, decl.payloadOf(vir, Inst.Call, i), i.toRef());
}

// ---- private ----

fn inst(s: *Sema, b: *Block, i: Inst.Index) Allocator.Error!Value {
    const unit = b.unit;
    const vir = unit.vir;
    const tag = vir.instructions.items(.tag)[@backingInt(i)];
    const data = vir.instructions.items(.data)[@backingInt(i)];
    const src = i.toRef();
    return switch (tag) {
        .int => if (data.int <= std.math.maxInt(i64)) constant(s, .{ .int = @intCast(data.int) }) else refuse(s, b, src, "an integer literal past 64 bits"),
        .real => constant(s, .{ .real = data.float }),
        .str => constant(s, .{ .str = vir.string_bytes[@backingInt(data.str.start)..][0..data.str.len] }),
        .big_int => bigInt(s, b, i),
        .decl_ref => declRef(s, b, data.decl_tok.decl, src),
        .pos => lower(s, b, data.un_node.operand),
        .neg, .not, .bit_not => unary(s, b, tag, data.un_node.operand, src),
        .red_and, .red_nand, .red_or, .red_nor, .red_xor, .red_xnor => {
            // §4.2.1: a real operand has no bits to fold (E0319 names it).
            const v = try lower(s, b, data.un_node.operand);
            if (!v.ty.eql(.integer_type)) {
                try s.fail(.E0319, unit.file, src, "got a {s}", .{v.ty.name()});
                return poison;
            }
            try s.fail(if (tag == .red_xor or tag == .red_xnor) .E0320 else .E0348, unit.file, src, "", .{});
            return poison;
        },
        .add, .sub, .mul, .div, .mod, .pow, .shl, .shr, .ashl, .ashr, .lt, .gt, .lte, .gte, .eq, .neq, .case_eq, .case_neq, .bit_and, .bit_or, .bit_xor, .bit_xnor => binaryChain(s, b, i),
        .bool_and, .bool_or => shortCircuit(s, b, tag == .bool_and, decl.payloadOf(vir, Inst.Bin, i)),
        .ternary => ternary(s, b, decl.payloadOf(vir, Inst.Triple, i)),
        .call_sys, .call => if (s.timer_once != null) @import("timer.zig").call(s, b, i) else callOf(s, b, i),
        .mintypmax => lower(s, b, decl.payloadOf(vir, Inst.Triple, i).b),
        .elem => blk: {
            if (try @import("regsel.zig").read(s, b, src, src)) |v| break :blk v;
            const e = (try array.element(s, b, src, src)) orelse break :blk poison;
            break :blk array.load(s, b, e);
        },
        .field => hierRead(s, b, src),
        .concat, .replicate => @import("string.zig").concat(s, b, i, src),
        // §6.8 a name no declaration in scope gives.
        .str_ref => blk: {
            const name = vir.string(data.str_tok.start);
            try failUnknown(s, b.unit, name, src);
            break :blk poison;
        },
        // A.8.1 an assignment pattern stands only where an array is expected.
        .pattern, .pattern_repl => blk: {
            try s.fail(.E0509, b.unit.file, src, "", .{});
            break :blk poison;
        },
        .slice, .slice_up, .slice_down => if (try @import("regsel.zig").read(s, b, src, src)) |v| v else refuse(s, b, src, @tagName(tag)),
        .port_branch, .event_or, .posedge, .negedge, .driver_update, .step_event, .range, .pulse_limits => refuse(s, b, src, @tagName(tag)),
        .paramset_output => @import("simprobe.zig").dotted(s, b, vir.string(data.str_tok.start), src),
        .module, .nature, .discipline, .paramset, .primitive, .connectrules, .config, .port, .io, .net, .variable, .param, .aliasparam, .genvar, .event, .branch, .instance, .assign, .defparam, .analog, .analog_initial, .initial, .always, .function, .gen_for, .gen_if, .gen_case, .gen_block, .specify, .path, .timing_check, .pulse_style, .timing_event, .ps_override, .connect_resolve, .connect_insert, .block, .condbr, .case, .loop, .repeat, .wait, .delay, .event_wait, .store, .store_nb, .contrib, .proc_assign, .force, .store_timed, .store_nb_timed, .contrib_indirect, .deassign, .release, .trigger, .disable, .ret, .brk, .cont, .delay_ctl, .event_ctl, .repeat_ctl => unreachable, // AstGen: an operand is an expression
    };
}

/// A construct this lowering does not execute yet: E0512 naming it, never a
/// silent zero.
fn refuse(s: *Sema, b: *Block, src: Inst.Ref, what: []const u8) Allocator.Error!Value {
    try s.fail(.E0512, b.unit.file, src, "`{s}` is not lowered by Sema yet", .{what});
    return poison;
}

fn constant(s: *Sema, c: fold.Const) Allocator.Error!Value {
    return .{ .ref = .fromIntern(try decl.intern(s, c)), .ty = switch (c) {
        .int => .integer_type,
        .real => .real_type,
        .str => .string_type,
    } };
}

fn bigInt(s: *Sema, b: *Block, i: Inst.Index) Allocator.Error!Value {
    var env: @import("eval.zig").Env = try .init(s.gpa, s.arena, &s.zcu.intern_pool, b.unit.vir, &.{});
    defer env.deinit();
    const c = (try env.ref(i.toRef())) orelse {
        // The old `old-final:src/analog` words: the literal as written, its width.
        const vir = b.unit.vir;
        const x = decl.payloadOf(vir, Inst.BigInt, i);
        const digits = vir.string(x.digits);
        const four = std.mem.findAny(u8, digits, "xz?") != null;
        const base: u8 = switch (x.flags.radix) {
            2 => 'b',
            8 => 'o',
            16 => 'h',
            else => 'd', // else: decimal
        };
        const width = if (x.size != 0) x.size else 32;
        try s.fail(.E0130, b.unit.file, i.toRef(), "`{d}'{s}{c}{s}`: the analog backend cannot execute this {d}-bit {s} literal", .{ width, if (x.flags.signed and x.size != 0) "s" else "", base, digits, width, if (four) "four-state" else "wide" });
        return poison;
    };
    return constant(s, c);
}

/// A name: a parameter's `arg`, a variable's slot, or a refusal.
fn declRef(s: *Sema, b: *Block, d: Inst.Index, src: Inst.Ref) Allocator.Error!Value {
    const vir = b.unit.vir;
    const first = decl.canonical(vir, d);
    // §7.3.4 under a D2A guard a digital value reads its snapshot.
    if (b.in_d2a) if (b.unit.snaps.get(first)) |row| return s.param_args.items[@backingInt(row)];
    // §7.3.1 Table 7-1: a bit grouping past 31 bits is no analog integer.
    if (try @import("regsel.zig").wholeRead(s, b, first, src)) return poison;
    const tag = vir.instructions.items(.tag)[@backingInt(first)];
    // §4.7.1 an analog function reads its own formals and locals and the
    // module's parameters, never a module variable or genvar.
    if (b.function != null and (tag == .variable or tag == .genvar) and std.mem.findScalar(Inst.Index, vir.body(b.unit.module.body), first) != null) {
        try failUnknown(s, b.unit, vir.string(decl.nameOf(vir, first)), src);
        return poison;
    }
    const bind = b.unit.binds.get(first) orelse {
        // §6.6.1 a genvar has a value only inside its loop.
        if (tag == .genvar) {
            try failUnknown(s, b.unit, vir.string(decl.nameOf(vir, first)), src);
            return poison;
        }
        return refuse(s, b, src, "a name with no analog binding");
    };
    return bindValue(s, b, bind, src);
}

/// §6.7 a hierarchical name read as a value: a parameter, a named block's
/// local, a §5.5.3 nature attribute (a real, or a string). §6.7.1: "It
/// shall be an error to access analog variables hierarchically" (E0910).
fn hierRead(s: *Sema, b: *Block, src: Inst.Ref) Allocator.Error!Value {
    const hit = (try @import("hier.zig").resolve(s, b, src, src)) orelse return poison;
    switch (hit) {
        .attr => |c| return switch (c) {
            .real, .int => constant(s, .{ .real = c.asReal() }),
            .str => constant(s, c),
        },
        .local => |slot| return .{ .ref = try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = .fromIndex(slot.alloc) } }), .ty = slot.ty },
        .alias => unreachable, // `resolve` reports an aliasparam (E0373)
        .bind => |x| {
            if (x.bind == .slot or x.bind == .array) {
                const note = "§6.7.1 permits a hierarchical parameter, branch probe or analog function; a variable is the one entry on that list it forbids";
                try s.failRule(.{ .part = .first, .note = note }, .E0910, b.unit.file, src, "`{s}`", .{try srcName(s.arena, b.unit.vir, src)});
                return poison;
            }
            return bindValue(s, b, x.bind, src);
        },
    }
}

/// What a name's binding reads as a value.
fn bindValue(s: *Sema, b: *Block, bind: Sema.Bind, src: Inst.Ref) Allocator.Error!Value {
    return switch (bind) {
        .param => |p| s.param_args.items[@backingInt(p)],
        .slot => |slot| blk: {
            const r = try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = .fromIndex(slot.alloc) } });
            if (s.static_slots.contains(slot.alloc)) try s.static_loads.put(s.arena, r.toIndex().?, {});
            break :blk .{ .ref = r, .ty = slot.ty };
        },
        .constant => |c| .{
            .ref = .fromIntern(c),
            .ty = switch (s.zcu.intern_pool.indexToKey(c)) {
                .float => .real_type,
                .str => .string_type,
                else => .integer_type, // else: a genvar's integer
            },
        },
        .array => refuse(s, b, src, "a whole array read as a value"),
        .node, .vector, .branch, .branches, .port => {
            const name = try srcName(s.arena, b.unit.vir, src);
            try s.failRule(.{ .help = try std.fmt.allocPrint(s.arena, "probe it: `V({s})` or `I({s})`", .{ name, name }) }, .E0315, b.unit.file, src, "`{s}`", .{name});
            return poison;
        },
    };
}

/// §2.7: a string constant as its characters' integer; anything else as is.
fn strNum(s: *Sema, v: Value) Allocator.Error!Value {
    if (!v.ty.eql(.string_type)) return v;
    const c = constOf(s, v.ref) orelse return v;
    return constant(s, .{ .int = fold.strToInt(c.str, 64) });
}

fn unary(s: *Sema, b: *Block, tag: Inst.Tag, operand: Inst.Ref, src: Inst.Ref) Allocator.Error!Value {
    const a = try strNum(s, try lower(s, b, operand));
    switch (tag) {
        .neg => {
            if (constOf(s, a.ref)) |c| switch (c) {
                .int => |x| return constant(s, fold.unary(.minus, .{ .int = x }).?),
                .real => |x| return constant(s, .{ .real = -x }),
                .str => {},
            };
            return .{ .ref = try unOp(s, b, if (a.ty.eql(.real_type)) .fneg else .ineg, a.ref), .ty = a.ty };
        },
        .not => return .{ .ref = try unOp(s, b, .lognot, try toBool(s, b, a)), .ty = .integer_type },
        .bit_not => {
            if (!a.ty.eql(.integer_type)) {
                try s.fail(.E0318, b.unit.file, src, "`~` on a {s}", .{a.ty.name()});
                return poison;
            }
            return .{ .ref = try unOp(s, b, .bitnot, a.ref), .ty = .integer_type };
        },
        else => unreachable, // else: `inst` routes these three
    }
}

fn unify(a: Sema.Type, b: Sema.Type) Sema.Type {
    if (a.eql(.string_type) or b.eql(.string_type)) return .string_type;
    return if (a.eql(.real_type) or b.eql(.real_type)) .real_type else .integer_type;
}

fn isBinary(tag: Inst.Tag) bool {
    return switch (tag) {
        .add, .sub, .mul, .div, .mod, .pow, .shl, .shr, .ashl, .ashr, .lt, .gt, .lte, .gte, .eq, .neq, .case_eq, .case_neq, .bit_and, .bit_or, .bit_xor, .bit_xnor => true,
        else => false, // else: no two-operand operator `binaryOf` lowers
    };
}

/// A binary operator `top` and the left-leaning chain under it
/// (`a + b + c + ...`), lowered by a loop: the chain's length is the
/// source's, not a nesting, and does not count toward `depth_max`.
fn binaryChain(s: *Sema, b: *Block, top: Inst.Index) Allocator.Error!Value {
    const vir = b.unit.vir;
    assert(isBinary(vir.instructions.items(.tag)[@backingInt(top)]));
    // §7.3.2 `===`/`!==` over a four-state operand: two planes, before an
    // x/z literal is lowered (it is E0130 as a value).
    const top_tag = vir.instructions.items(.tag)[@backingInt(top)];
    if (top_tag == .case_eq or top_tag == .case_neq) {
        const bin = decl.payloadOf(vir, Inst.Bin, top);
        if (try @import("case_eq.zig").equality(s, b, bin.lhs, bin.rhs, top.toRef())) |eq|
            return .{ .ref = if (top_tag == .case_eq) eq else try unOp(s, b, .lognot, eq), .ty = .integer_type };
    }
    var spine: std.ArrayList(Inst.Index) = .empty;
    var at = top;
    for (0..vir.instructions.len) |_| {
        try spine.append(s.arena, at);
        const l = decl.payloadOf(vir, Inst.Bin, at).lhs.toIndex() orelse break;
        const ltag = vir.instructions.items(.tag)[@backingInt(l)];
        // A `===` is its own chain's top (its four-state test first).
        if (!isBinary(ltag) or ltag == .case_eq or ltag == .case_neq) break;
        at = l;
    }
    assert(spine.items.len != 0);
    var v = try lower(s, b, decl.payloadOf(vir, Inst.Bin, at).lhs);
    const outer = s.expr_src;
    defer s.expr_src = outer;
    var k = spine.items.len;
    while (k > 0) {
        k -= 1;
        const n = spine.items[k];
        const bin = decl.payloadOf(vir, Inst.Bin, n);
        const y = try lower(s, b, bin.rhs);
        s.expr_src = n.toRef();
        v = try binaryOf(s, b, vir.instructions.items(.tag)[@backingInt(n)], v, y, bin, n.toRef());
    }
    return v;
}

/// §4.2.4 "It shall be an error to pass zero (0) as the second argument to
/// the modulus operator" (and an integer `/`): E0601 when the divisor is a
/// §3.4.5 localparam that folds to 0. No card moves a localparam, so its
/// zero is the only value; `Air.Float` judges every other divisor.
fn zeroLocalDivisor(s: *Sema, b: *Block, tag: Inst.Tag, rhs: Inst.Ref, src: Inst.Ref) Allocator.Error!void {
    const vir = b.unit.vir;
    const i = rhs.toIndex() orelse return;
    if (vir.instructions.items(.tag)[@backingInt(i)] != .decl_ref) return;
    const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl);
    if (vir.instructions.items(.tag)[@backingInt(d)] != .param) return;
    if (!decl.payloadOf(vir, Inst.Param, d).flags.local) return;
    const c = (try decl.foldRef(s, b.unit, rhs)) orelse return;
    if (c == .str or c.asReal() != 0) return;
    try s.fail(.E0601, b.unit.file, src, "`{s}` divisor is the localparam `{s}`, the constant 0", .{ if (tag == .mod) "%" else "/", vir.string(decl.nameOf(vir, d)) });
}

/// Binary operator `tag` over its lowered operands `lx` and `ly` (`bin`
/// its Vir operands, which the comparisons read for their widths).
fn binaryOf(s: *Sema, b: *Block, tag: Inst.Tag, lx: Value, ly: Value, bin: Inst.Bin, src: Inst.Ref) Allocator.Error!Value {
    const file = b.unit.file;
    // §3.3 Table 3-3: two strings compare as strings.
    if (lx.ty.eql(.string_type) and ly.ty.eql(.string_type)) switch (tag) {
        .lt, .gt, .lte, .gte, .eq, .neq, .case_eq, .case_neq => return @import("string.zig").compare(s, b, tag, lx, ly),
        else => {}, // else: no other operator takes two strings (E0321 below)
    };
    const x = try strNum(s, lx);
    const y = try strNum(s, ly);
    if (x.ty.eql(.string_type) or y.ty.eql(.string_type)) {
        switch (tag) {
            .bit_and, .bit_or, .bit_xor, .bit_xnor, .shl, .shr, .ashl, .ashr => try s.fail(.E0322, file, src, "got a string and {s}", .{(if (x.ty.eql(.string_type)) y.ty else x.ty).name()}),
            // §3.3 Table 3-3: a string compares only with a string.
            .lt, .gt, .lte, .gte, .eq, .neq, .case_eq, .case_neq => try s.fail(.E0321, file, src, "§3.3 Table 3-3 compares a string only with a string or a string literal; the other operand is {s}", .{(if (x.ty.eql(.string_type)) y.ty else x.ty).name()}),
            else => { // else: every other operator is arithmetic, which Table 3-3 refuses a string
                // The old words: a variable's or parameter's, else a value's.
                const named = b.unit.vir.instructions.items(.tag);
                const operand = if (x.ty.eql(.string_type)) bin.lhs else bin.rhs;
                const is_name = if (operand.toIndex()) |i| named[@backingInt(i)] == .decl_ref else false;
                try s.fail(.E0321, file, src, "{s} is not a number; §3.3 Table 3-3 gives it no arithmetic", .{if (is_name) "a string variable or parameter" else "a string"}); // every other operator is arithmetic, which Table 3-3 refuses a string
            },
        }
        return poison;
    }
    const real = unify(x.ty, y.ty).eql(.real_type);
    if (tag == .mod or (tag == .div and !real)) try zeroLocalDivisor(s, b, tag, bin.rhs, src);
    switch (tag) {
        .add, .sub, .mul, .div, .mod => {
            const t: Air.Inst.Tag = switch (tag) {
                .add => if (real) .fadd else .iadd,
                .sub => if (real) .fsub else .isub,
                .mul => if (real) .fmul else .imul,
                .div => if (real) .fdiv else .idiv,
                else => if (real) .fmod else .imod, // else: `.mod`, the fifth of the prong
            };
            const ty: Sema.Type = if (real) .real_type else .integer_type;
            return .{ .ref = try binOp(s, b, t, try coerce(s, b, x, ty), try coerce(s, b, y, ty)), .ty = ty };
        },
        .pow => {
            if (x.ty.eql(.integer_type) and y.ty.eql(.integer_type)) return .{ .ref = try binOp(s, b, .ipow, x.ref, y.ref), .ty = .integer_type };
            return .{ .ref = try binOp(s, b, .pow, try coerce(s, b, x, .real_type), try coerce(s, b, y, .real_type)), .ty = .real_type };
        },
        .lt, .gt, .lte, .gte, .eq, .neq, .case_eq, .case_neq => {
            if ((tag == .case_eq or tag == .case_neq) and real) {
                try s.failRule(.{ .help = "use `==`; for reals prefer `abs(a - b) < tol`" }, .E0369, file, src, "", .{});
                return poison;
            }
            const t: Air.Inst.Tag = switch (tag) {
                .lt => if (real) .flt else .ilt,
                .gt => if (real) .fgt else .igt,
                .lte => if (real) .fle else .ile,
                .gte => if (real) .fge else .ige,
                .eq, .case_eq => if (real) .feq else .ieq,
                else => if (real) .fne else .ine, // else: `!=` and `!==`
            };
            if (real) return .{ .ref = try binOp(s, b, t, try coerce(s, b, x, .real_type), try coerce(s, b, y, .real_type)), .ty = .integer_type };
            // §4.2.9 an unsigned operand makes the comparison unsigned.
            const xy = try @import("sign.zig").compareOperands(s, b, b.unit.vir, bin.lhs, bin.rhs, x.ref, y.ref);
            return .{ .ref = try binOp(s, b, t, xy[0], xy[1]), .ty = .integer_type };
        },
        .bit_and, .bit_or, .bit_xor, .bit_xnor, .shl, .shr => {
            if (!x.ty.eql(.integer_type) or !y.ty.eql(.integer_type)) {
                try s.fail(.E0322, file, src, "got {s} and {s}", .{ x.ty.name(), y.ty.name() });
                return poison;
            }
            const t: Air.Inst.Tag = switch (tag) {
                .bit_and => .bitand,
                .bit_or => .bitor,
                .bit_xor => .bitxor,
                .bit_xnor => .bitxnor,
                .shl => .shl,
                else => .shr, // else: `>>`, the sixth of the prong
            };
            return .{ .ref = try binOp(s, b, t, x.ref, y.ref), .ty = .integer_type };
        },
        .ashl, .ashr => {
            try s.failRule(.{ .help = "use `<<` and `>>`" }, .E0324, file, src, "", .{});
            return poison;
        },
        else => unreachable, // else: `inst` routes the binary operators here
    }
}

/// §4.2.3 `a && b`, `a || b`: `b` runs only when `a` does not decide, and a
/// short-circuited `b`'s side effects and runtime errors "shall not occur"
/// (verbatim) — ordinary evaluation order, kept exactly as it was. Two
/// exceptions, both narrower than "every side effect is skipped":
/// §4.5.15, a §4.5 Table 4-19 analog operator's state "ARE EVALUATED EVERY
/// ITERATION" (verbatim) whatever the short circuit, unlike any other side
/// effect, because `&&`/`||` are not on §4.5.15's exemption list (only
/// `if`/`case`/`?:` are): `b` holds one, both operands lower unconditionally
/// into `b`'s own block and the result is a plain (never short-circuited)
/// `&&`/`||` of their booleans. §9.13.2: a §9.13 distribution call's static
/// signature (arity, seed type, `type_string` scope, in `dist.lower`'s
/// unconditional half) is not relaxed by being skipped, only its value and
/// any domain error are (`dist.lowerCall`'s `eager`-gated half) — so when
/// `a` decides literally and `b` holds one, `b` still lowers (raising those
/// checks) but into a block this function discards, so the call itself
/// never runs.
fn shortCircuit(s: *Sema, b: *Block, is_and: bool, bin: Inst.Bin) Allocator.Error!Value {
    const a = try toBool(s, b, try lower(s, b, bin.lhs));
    if (try hasFamily(s, b.unit.vir, bin.rhs, .analog_op, 0)) {
        const r = try toBool(s, b, try lower(s, b, bin.rhs));
        return .{ .ref = try binOp(s, b, if (is_and) .logand else .logor, a, r), .ty = .integer_type };
    }
    if (constOf(s, a)) |c| {
        if (c.isTrue() != is_and) {
            // §9.13.2 "Skipping evaluation does not relax a call's static
            // signature or scope" (rng_skipped_*_rejected.va): a discarded
            // `$dist_*`/`$rdist_*` call's arity/seed/`type_string` checks
            // still run, inside `dist.lowerCall`'s unconditional half; its
            // `conditional += 1` only suppresses the value-domain checks
            // (`eager`) and the call is never appended to any block, so it
            // never runs (the seed it would draw from stays untouched).
            if (try hasFamily(s, b.unit.vir, bin.rhs, .random, 0)) {
                var discard = b.child();
                discard.conditional += 1;
                _ = try lower(s, &discard, bin.rhs);
            }
            return .{ .ref = a, .ty = .integer_type };
        }
        return .{ .ref = try toBool(s, b, try lower(s, b, bin.rhs)), .ty = .integer_type };
    }
    const blk = try s.air.addInst(s.gpa, .{ .tag = .block, .data = undefined });
    var rhs_b = b.child();
    rhs_b.conditional += 1;
    rhs_b.runtime += @intFromBool(!@import("op.zig").isStatic(s, a, 0));
    const r = try toBool(s, &rhs_b, try lower(s, &rhs_b, bin.rhs));
    try control.br(s, &rhs_b, blk, r);
    var short_b = b.child();
    try control.br(s, &short_b, blk, .fromIntern(if (is_and) .zero else .one));
    const cb = if (is_and)
        try s.air.addCondBr(s.gpa, a, rhs_b.insts.items, short_b.insts.items)
    else
        try s.air.addCondBr(s.gpa, a, short_b.insts.items, rhs_b.insts.items);
    try s.air.setBody(s.gpa, blk, .integer_type, &.{cb});
    try b.insts.append(s.arena, blk);
    // §5.8.1 a condition of two fixed operands is fixed: `op.staticOf`
    // cannot see through the block, so it is recorded here.
    const op = @import("op.zig");
    if (op.isStatic(s, a, 0) and op.isStatic(s, r, 0)) try s.static_blocks.put(s.arena, blk, op.isParamStatic(s, a, 0) and op.isParamStatic(s, r, 0));
    return .{ .ref = .fromIndex(blk), .ty = .integer_type };
}

/// Whether `r`'s Vir subtree calls a `SysFn.Family` of `family` — a §4.5
/// Table 4-19 analog operator (`.analog_op`) or a §9.13 distribution
/// (`.random`): walked through `control.operands`, so every payload shape
/// it reaches (including a `concat`/`pattern`'s bare `Refs` list) is
/// covered, recursing through nested `&&`/`||`/`?:` the same way. Bounded
/// by `depth_max`, the same cap `lower` itself uses.
fn hasFamily(s: *Sema, vir: *const Vir, r: Inst.Ref, family: vams.SysFn.Family, depth: u32) Allocator.Error!bool {
    if (depth > depth_max) return false;
    const i = r.toIndex() orelse return false;
    if (vir.instructions.items(.tag)[@backingInt(i)] == .call_sys) {
        const name = vir.string(decl.payloadOf(vir, Inst.SysCall, i).name);
        if (vams.SysFn.Tag.fromName(name)) |tag| if (vams.SysFn.get(tag).family == family) return true;
    }
    var ops: std.AutoHashMapUnmanaged(Inst.Index, void) = .empty;
    try control.operands(s.arena, vir, i, &ops);
    var it = ops.keyIterator();
    while (it.next()) |o| if (try hasFamily(s, vir, o.*.toRef(), family, depth + 1)) return true;
    return false;
}

/// §4.2.12 `c ? x : y`: only the arm taken runs; the result is of the two
/// arms' unified type.
fn ternary(s: *Sema, b: *Block, t: Inst.Triple) Allocator.Error!Value {
    const c = try toBool(s, b, try lower(s, b, t.a));
    if (constOf(s, c)) |k| return lower(s, b, if (k.isTrue()) t.b else t.c);
    const blk = try s.air.addInst(s.gpa, .{ .tag = .block, .data = undefined });
    const rt: u32 = @intFromBool(!@import("op.zig").isStatic(s, c, 0));
    var then_b = b.child();
    then_b.conditional += 1;
    then_b.runtime += rt;
    var else_b = b.child();
    else_b.conditional += 1;
    else_b.runtime += rt;
    const x = try lower(s, &then_b, t.b);
    const y = try lower(s, &else_b, t.c);
    const ty = unify(x.ty, y.ty);
    try control.br(s, &then_b, blk, try coerce(s, &then_b, x, ty));
    try control.br(s, &else_b, blk, try coerce(s, &else_b, y, ty));
    const cb = try s.air.addCondBr(s.gpa, c, then_b.insts.items, else_b.insts.items);
    try s.air.setBody(s.gpa, blk, ty.ip, &.{cb});
    try b.insts.append(s.arena, blk);
    const op = @import("op.zig");
    if (rt == 0 and op.isStatic(s, x.ref, 0) and op.isStatic(s, y.ref, 0)) try s.static_blocks.put(s.arena, blk, op.isParamStatic(s, c, 0) and op.isParamStatic(s, x.ref, 0) and op.isParamStatic(s, y.ref, 0));
    return .{ .ref = .fromIndex(blk), .ty = ty };
}

/// §6.7 a child's analog function by hierarchical name (`u.half(x)`): the
/// arguments lowered in the caller, the body inlined in the child's scope.
fn hierCall(s: *Sema, b: *Block, callee: Inst.Index, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!Value {
    const vir = b.unit.vir;
    const fl = decl.payloadOf(vir, Inst.Field, callee);
    const path = try @import("hier.zig").pathText(s, b.unit, fl.operand);
    const prefix = try std.fmt.allocPrint(s.arena, "{s}{s}.", .{ b.unit.prefix, path });
    const fname = vir.string(fl.name);
    // ponytail: a child of the reader only, not §6.7's upward walk; widen
    // when a fixture calls a function of an ancestor's child.
    const cu = for (s.units.items) |*u| {
        if (std.mem.eql(u8, u.prefix, prefix)) break u;
    } else {
        try s.fail(.E0901, b.unit.file, src, "`{s}.{s}` names nothing in the elaborated design", .{ path, fname });
        return poison;
    };
    const cvir = cu.vir;
    const f = for (cvir.body(cu.module.body)) |i| {
        if (cvir.instructions.items(.tag)[@backingInt(i)] == .function and std.mem.eql(u8, cvir.string(decl.payloadOf(cvir, Inst.Function, i).name), fname)) break decl.canonical(cvir, i);
    } else {
        try s.fail(.E0901, b.unit.file, src, "`{s}.{s}` names no function in the elaborated design", .{ path, fname });
        return poison;
    };
    for (cvir.body(decl.payloadOf(cvir, Inst.Function, f).formals)) |formal| if (decl.payloadOf(cvir, Inst.Io, formal).flags.dir != .input) {
        try s.fail(.E0316, b.unit.file, src, "a hierarchical call cannot write its arguments: `{s}.{s}`", .{ path, fname });
        return poison;
    };
    const pre = try s.arena.alloc(Value, args.len);
    for (args, pre) |a, *v| v.* = try lower(s, b, a);
    var cb = b.child();
    cb.unit = cu;
    cb.path = "";
    const v = try @import("func.zig").call(s, &cb, f, pre, &.{}, src);
    try b.insts.appendSlice(s.arena, cb.insts.items);
    return v;
}

/// A `call` whose callee is a name: an access function (`V(p)`), or a
/// user function.
fn callExpr(s: *Sema, b: *Block, c: Inst.Call, src: Inst.Ref) Allocator.Error!Value {
    const vir = b.unit.vir;
    const callee = c.callee.toIndex() orelse return poison;
    switch (vir.instructions.items(.tag)[@backingInt(callee)]) {
        .str_ref => {
            const name = vir.string(vir.instructions.items(.data)[@backingInt(callee)].str_tok.start);
            if (try access.accessOf(s, b, name)) |_| return access.access(s, b, name, vir.list(Inst.Ref, c.args), src);
            // A nature's access name that no discipline binds (`Q` of Charge).
            if (s.nature_access.contains(name)) {
                // The old `branch.zig`'s did-you-mean over the access names
                // the disciplines bind.
                var names: std.ArrayList([]const u8) = .empty;
                var it = s.access_kind.keyIterator();
                while (it.next()) |k| try names.append(s.arena, k.*);
                if (vams.Diag.didYouMean(name, names.items)) |near|
                    try s.failRule(.{ .suggest = near }, .E0501, b.unit.file, src, "`{s}`", .{name})
                else
                    try s.fail(.E0501, b.unit.file, src, "`{s}`", .{name});
                return poison;
            }
            // No system function, operator or declared function: the old
            // unknown-call report names it alone.
            try s.fail(.E0512, b.unit.file, src, "`{s}`", .{name});
            return poison;
        },
        .decl_ref => {
            const f = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(callee)].decl_tok.decl);
            if (vir.instructions.items(.tag)[@backingInt(f)] != .function) {
                // §5.5.1 a module name hides the access function of its spelling.
                const fname = vir.string(decl.nameOf(vir, f));
                if (try access.accessOf(s, b, fname)) |g| {
                    try s.failRule(.{ .help = if (g == .potential) "use the generic spelling, `potential(...)`" else "use the generic spelling, `flow(...)`" }, .E0501, b.unit.file, src, "`{s}` is not an access function here: this module declares `{s}`, which hides it (§5.5.1)", .{ fname, fname });
                    return poison;
                }
                return refuse(s, b, src, "a call of a name that is no function");
            }
            return @import("func.zig").call(s, b, f, &.{}, vir.list(Inst.Ref, c.args), src);
        },
        .field => return hierCall(s, b, callee, vir.list(Inst.Ref, c.args), src),
        else => return refuse(s, b, src, "a call"), // else: any other instruction is refused here
    }
}

/// The name `src` spells as written (`p`, `u.x`): a reference or a field
/// chain; "" for anything else.
// tidy: allow-fn(recursion) bounded by the chain's depth, one call per `.`
fn srcName(arena: Allocator, vir: *const Vir, src: Inst.Ref) Allocator.Error![]const u8 {
    const i = src.toIndex() orelse return "";
    const data = vir.instructions.items(.data)[@backingInt(i)];
    return switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .str_ref => vir.string(data.str_tok.start),
        .decl_ref => vir.string(decl.nameOf(vir, decl.canonical(vir, data.decl_tok.decl))),
        .field => blk: {
            const f = decl.payloadOf(vir, Inst.Field, i);
            break :blk std.fmt.allocPrint(arena, "{s}.{s}", .{ try srcName(arena, vir, f.operand), vir.string(f.name) });
        },
        else => "", // else: no plain name
    };
}

/// E0314 for `name`, with the old `expr_name.zig`'s did-you-mean: the
/// nearest variable, else parameter, else net, else named branch the unit
/// binds (`vams.Diag.didYouMean`). §2.8: a name that starts with `$` and is
/// no system function was escaped, so it prints as written, `\$vt`.
fn failUnknown(s: *Sema, unit: *const Sema.Unit, name: []const u8, src: Inst.Ref) Allocator.Error!void {
    assert(name.len != 0);
    const bs = if (name[0] == '$') "\\" else "";
    if (try nearName(s, unit, name)) |near|
        try s.failRule(.{ .suggest = near }, .E0314, unit.file, src, "`{s}{s}`", .{ bs, name })
    else
        try s.fail(.E0314, unit.file, src, "`{s}{s}`", .{ bs, name });
}

/// The name `unit` binds nearest `name`, by tier: variables, parameters,
/// nets, named branches; null when none is close. The old flat design held
/// every instance's variables, so another unit's are candidates too, by
/// their path below the root (`m.v`).
fn nearName(s: *const Sema, unit: *const Sema.Unit, name: []const u8) Allocator.Error!?[]const u8 {
    const arena = s.arena;
    const Tier = enum { variable, param, net, branch };
    var tiers: [4]std.ArrayList([]const u8) = @splat(.empty);
    for (s.units.items) |*u| {
        if (u == unit) continue;
        var vars = u.binds.iterator();
        while (vars.next()) |e| switch (e.value_ptr.*) {
            .slot, .array => try tiers[@backingInt(Tier.variable)].append(arena, try std.fmt.allocPrint(arena, "{s}{s}", .{ u.prefix, u.vir.string(decl.nameOf(u.vir, e.key_ptr.*)) })),
            else => {}, // else: only variables were flat names
        };
    }
    var it = unit.binds.iterator();
    while (it.next()) |e| {
        const tier: Tier = switch (e.value_ptr.*) {
            .slot, .array => .variable,
            .param => .param,
            .node, .vector, .port => .net,
            .branch, .branches => .branch,
            .constant => continue,
        };
        try tiers[@backingInt(tier)].append(arena, unit.vir.string(decl.nameOf(unit.vir, e.key_ptr.*)));
    }
    for (tiers) |t| if (vams.Diag.didYouMean(name, t.items)) |near| return near;
    return null;
}
