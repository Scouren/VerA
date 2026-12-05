//! Statements and control flow (Zig's `zirBlock`, `zirCondbr`, `zirLoop`):
//! one Vir body of the instance a `Block` reads in, its statements appended
//! to the block as structured `Air` out. An `if` is a `block` holding a
//! `cond_br` whose arms `br` out of it; a loop is a `block` holding a
//! `loop` whose body tests the condition, runs the statements inside an
//! inner `block` a `continue` leaves, then the step, and `repeat`s; a
//! `case` is a chain of `if`s. A variable is a slot: an assignment is an
//! `assign` of the value coerced to the slot's type (§5.7).
//! Cites: VAMS-2023 §5.2, §5.3, §5.7, §5.8.1, §5.8.2, §5.8.3, §5.9.1-§5.9.4,
//! A.6.
//!
//! Contents:
//! - `pub fn body(s: *Sema, b: *Block, vb: Vir.Body) Allocator.Error!void`
//! - `pub fn br(s: *Sema, b: *Block, target: Air.Inst.Index, operand: Air.Inst.Ref) Allocator.Error!void`
//! - `pub fn ifElse(s: *Sema, b: *Block, cond: Air.Inst.Ref, then_b: *Block, else_b: *Block) Allocator.Error!void`
//! - `pub fn assignTo(s: *Sema, b: *Block, lhs_ref: Inst.Ref, v: Sema.Value, src: Inst.Ref) Allocator.Error!void`
//! - `pub fn noteString(s: *Sema, b: *const Block, alloc: Air.Inst.Index, r: Air.Inst.Ref) Allocator.Error!void`, `pub fn stringValue(s: *const Sema, b: *const Block, r: Air.Inst.Ref) ?Air.Inst.Ref`, `pub fn knownString(s: *const Sema, b: *const Block, alloc: Air.Inst.Index) ?Air.Inst.Ref`
//! - `pub fn operands(a: Allocator, vir: *const Vir, i: Inst.Index, out: *std.AutoHashMapUnmanaged(Inst.Index, void)) Allocator.Error!void`
//! - `pub fn eventArgs(s: *Sema, unit: *Sema.Unit, tag: vams.SysFn.Tag, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!bool`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const expr = @import("expr.zig");
const contrib = @import("contrib.zig");
const syscall = @import("syscall.zig");
const op = @import("op.zig");
const condbr = @import("condbr.zig");
const timer = @import("timer.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Block = Sema.Block;

/// Lowers the statements of `vb` into `b`, in order. An expression is
/// lowered where a statement reads it, so only statements are walked: a
/// statement tag, or a call nothing in the body reads (a task enable).
pub fn body(s: *Sema, b: *Block, vb: Vir.Body) Allocator.Error!void {
    const vir = b.unit.vir;
    const insts = vir.body(vb);
    var used: std.AutoHashMapUnmanaged(Inst.Index, void) = .empty;
    for (insts) |i| try operands(s.arena, vir, i, &used);
    var skip = false;
    for (insts, 0..) |i, k| {
        if (b.dead) return;
        if (skip) {
            skip = false;
            continue;
        }
        const tag = vir.instructions.items(.tag)[@backingInt(i)];
        // §6.6.1 an analog `for` over a genvar: its initialization, then
        // the `loop`, unrolled.
        if (@import("genfor.zig").genvarStore(vir, i) != null) {
            const next: ?Inst.Index = if (k + 1 < insts.len and vir.instructions.items(.tag)[@backingInt(insts[k + 1])] == .loop) insts[k + 1] else null;
            try @import("genfor.zig").unroll(s, b, i, next);
            skip = next != null;
            continue;
        }
        if ((tag == .call or tag == .call_sys) and !used.contains(i)) {
            try task(s, b, i);
            continue;
        }
        try stmt(s, b, i, tag);
    }
}

/// Records string slot `alloc`'s value `r`, just assigned in `b`: a known
/// constant when it is an interned string and `b` runs unconditionally
/// (§9.4.3 `knownString`), else none.
pub fn noteString(s: *Sema, b: *const Block, alloc: Air.Inst.Index, r: Air.Inst.Ref) Allocator.Error!void {
    const known = (if (b.conditional == 0) stringValue(s, b, r) else null) orelse {
        _ = s.str_consts.remove(alloc);
        return;
    };
    try s.str_consts.put(s.arena, alloc, .{ .ref = known, .at = @intCast(s.air.instructions.len), .initial = b.analog_initial });
}

/// String value `r`'s constant when it is one: an interned string, or a
/// `load` of a string slot whose value is known (`knownString`). Only a
/// print reads it so (§9.4.3, syscall.zig): an operator keeps §3.3's
/// variable, which a string literal's §2.7 integer is not.
pub fn stringValue(s: *const Sema, b: *const Block, r: Air.Inst.Ref) ?Air.Inst.Ref {
    if (expr.constOf(s, r)) |c| return if (c == .str) r else null;
    const i = r.toIndex() orelse return null;
    if (s.air.instructions.items(.tag)[@backingInt(i)] != .load) return null;
    const slot = s.air.instructions.items(.data)[@backingInt(i)].un_op.toIndex() orelse return null;
    return knownString(s, b, slot);
}

/// String slot `alloc`'s value at a read in `b`, when it is a known
/// constant: `b` runs unconditionally (not in an `if`, loop or event,
/// where an earlier pass or path may have written another), in the same
/// kind of block as the write, and nothing assigned the slot since.
pub fn knownString(s: *const Sema, b: *const Block, alloc: Air.Inst.Index) ?Air.Inst.Ref {
    if (b.conditional != 0) return null;
    const c = s.str_consts.get(alloc) orelse return null;
    if (c.initial != b.analog_initial) return null;
    const tags = s.air.instructions.items(.tag);
    const datas = s.air.instructions.items(.data);
    assert(c.at <= tags.len);
    // ponytail: a scan per read of a known string; a write index per slot if a design reads thousands.
    for (tags[c.at..], datas[c.at..]) |t, d| switch (t) {
        .assign => if (d.bin_op.lhs == Air.Inst.Ref.fromIndex(alloc)) return null,
        // `Air.ElemAssign`: base, count; it may write any element.
        .eassign => {
            const x = s.air.extra.items[d.pl_op.payload..][0..2];
            if (@backingInt(alloc) >= x[0] and @backingInt(alloc) < x[0] + Air.arraySlots(x[1])) return null;
        },
        .call => {
            // `Call` is the callee then the argument count, then the arguments.
            const n = s.air.extra.items[d.ty_pl.payload + 1];
            const args: []const Air.Inst.Ref = @ptrCast(s.air.extra.items[d.ty_pl.payload + 2 ..][0..n]);
            if (std.mem.findScalar(Air.Inst.Ref, args, .fromIndex(alloc)) != null) return null;
        },
        else => {}, // else: no other instruction writes a slot
    };
    return c.ref;
}

/// Appends `br` out of `target` with `operand` (`.none` for none).
pub fn br(s: *Sema, b: *Block, target: Air.Inst.Index, operand: Air.Inst.Ref) Allocator.Error!void {
    if (b.dead) return;
    const i = try s.air.addInst(s.gpa, .{ .tag = .br, .data = .{ .br = .{ .block_inst = target, .operand = operand } } });
    try b.insts.append(s.arena, i);
    assert(b.insts.items.len != 0);
}

/// Appends `if (cond) then_b else else_b` to `b`: both children are open
/// (no `br` yet) and are closed here.
pub fn ifElse(s: *Sema, b: *Block, cond: Air.Inst.Ref, then_b: *Block, else_b: *Block) Allocator.Error!void {
    assert(then_b.parent == b);
    assert(else_b.parent == b);
    const blk = try s.air.addInst(s.gpa, .{ .tag = .block, .data = undefined });
    try br(s, then_b, blk, .none);
    try br(s, else_b, blk, .none);
    const cb = try s.air.addCondBr(s.gpa, cond, then_b.insts.items, else_b.insts.items);
    try s.air.setBody(s.gpa, blk, .none, &.{cb});
    try b.insts.append(s.arena, blk);
}

/// Adds every instruction `i` reads as an operand to `out` (its payload's
/// `Ref` and `List(Ref)` fields, including a `concat`/`pattern` whose whole
/// payload is a bare `List(Ref)` (§4.2.12, §4.2.14); a body is not an
/// operand). `discrete.analogReads`, `discrete.constant`, `held`, `digital`
/// and `reactive` all walk operands through this, so a payload shape missed
/// here is missed everywhere: an unlisted `.call` reads as an unused task
/// enable (`body`), and an unlisted flow read evaluates before retention
/// (§5.6.1.2).
pub fn operands(a: Allocator, vir: *const Vir, i: Inst.Index, out: *std.AutoHashMapUnmanaged(Inst.Index, void)) Allocator.Error!void {
    const data = vir.instructions.items(.data)[@backingInt(i)];
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        inline else => |t| switch (comptime Inst.dataKind(t)) {
            .un_node => if (data.un_node.operand.toIndex()) |o| try out.put(a, o, {}),
            .pl_node => {
                const P = Inst.Payload(t);
                if (P == void) return;
                const p = vir.extraData(P, data.pl_node.payload_index);
                // §4.2.12/§4.2.14 a concat or pattern's whole payload is the
                // `Refs` list (`Inst.Payload`'s `.concat, .pattern => Refs`):
                // there is no wrapping struct field to find it through.
                if (P == Vir.List(Inst.Ref)) {
                    for (vir.list(Inst.Ref, p)) |r| if (r.toIndex()) |o| try out.put(a, o, {});
                    return;
                }
                inline for (@typeInfo(P).@"struct".field_names) |name| {
                    const F = @FieldType(P, name);
                    if (F == Inst.Ref) {
                        if (@field(p, name).toIndex()) |o| try out.put(a, o, {});
                    } else if (F == Vir.List(Inst.Ref)) {
                        for (vir.list(Inst.Ref, @field(p, name))) |r| if (r.toIndex()) |o| try out.put(a, o, {});
                    }
                }
            },
            .str_tok, .decl_tok, .int, .float, .str => {},
        },
    }
}

/// §5.7 `lhs = v` to a variable's slot.
pub fn assignTo(s: *Sema, b: *Block, lhs_ref: Inst.Ref, v: Sema.Value, src: Inst.Ref) Allocator.Error!void {
    return assignAt(s, b, lhs_ref, v, src, src);
}

/// `assignTo` whose value was written at `value_src` (where E0354 points).
fn assignAt(s: *Sema, b: *Block, lhs_ref: Inst.Ref, v: Sema.Value, src: Inst.Ref, value_src: Inst.Ref) Allocator.Error!void {
    const vir = b.unit.vir;
    const lhs = lhs_ref.toIndex() orelse return;
    // §5.7 a `reg` (or a bit or part of one) is the discrete domain's: no
    // analog procedural assignment target.
    if (@import("discrete.zig").base(vir, lhs_ref)) |d| if (vir.instructions.items(.tag)[@backingInt(d)] == .variable and decl.payloadOf(vir, Inst.Variable, d).flags.storage == .reg)
        return s.failRule(.{ .part = .first }, .E0316, b.unit.file, lhs_ref, "`{s}` is a reg: an analog procedural assignment targets an integer, real or string (§5.7)", .{vir.string(decl.nameOf(vir, d))});
    switch (vir.instructions.items(.tag)[@backingInt(lhs)]) {
        .decl_ref, .elem => {},
        // §5.7 "Hierarchical assignment of a variable from another
        // scope/module is not allowed."
        .field => return s.failRule(.{ .part = .first, .note = "§5.7: \"Hierarchical assignment of a variable from another scope/module is not allowed\"" }, .E0316, b.unit.file, lhs_ref, "a hierarchical name is not an assignment target", .{}),
        // A.6.3 a concatenation target is not in the analog subset.
        .concat, .replicate => return s.failRule(.{ .part = .first }, .E0317, b.unit.file, lhs_ref, "", .{}),
        else => return s.failRule(.{ .part = .first }, .E0316, b.unit.file, lhs_ref, "only `x` and `x[<constant>]` can be assigned to", .{}), // else: not an lvalue
    }
    if (vir.instructions.items(.tag)[@backingInt(lhs)] == .elem) {
        const array = @import("array.zig");
        const e = (try array.element(s, b, lhs_ref, lhs_ref)) orelse return;
        var r = try expr.coerce(s, b, v, e.ty);
        if (b.nodiff and e.ty == .real) r = try expr.unOp(s, b, .dstop, r);
        return array.store(s, b, e, r);
    }
    const first = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(lhs)].decl_tok.decl);
    const bind = b.unit.binds.get(first) orelse return s.fail(.E0512, b.unit.file, src, "an assignment to a name with no slot", .{});
    // §3.4 a parameter is a constant: no statement assigns it.
    if (bind == .param and vir.instructions.items(.tag)[@backingInt(first)] == .param) return s.failRule(.{ .help = "declare a `real` variable if the value changes during the solve" }, .E0312, b.unit.file, lhs_ref, "`{s}`", .{vir.string(decl.nameOf(vir, first))});
    if (bind != .slot) return s.fail(.E0313, b.unit.file, src, "an assignment to a name that is not a variable", .{});
    if (try notIntegral(s, b, v, bind.slot.ty, value_src)) return;
    var r = try expr.coerce(s, b, v, bind.slot.ty);
    if (b.nodiff and bind.slot.ty == .real) r = try expr.unOp(s, b, .dstop, r);
    if (op.isStatic(s, r, 0)) try s.static_slots.put(s.arena, bind.slot.alloc, {}) else _ = s.static_slots.remove(bind.slot.alloc);
    if (b.conditional == 0) try s.slot_consts.put(s.arena, bind.slot.alloc, r) else _ = s.slot_consts.remove(bind.slot.alloc);
    _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(bind.slot.alloc), .rhs = r } } });
    if (bind.slot.ty == .string) try noteString(s, b, bind.slot.alloc, r);
    // §7.3.6.1 "an event occurs whenever a value is assigned": one more
    // on the variable's counter (the old `countAssign`).
    if (b.unit.counted.get(first)) |c| {
        const n = try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = .fromIndex(c) } });
        const n1 = try expr.binOp(s, b, .iadd, n, .fromIntern(.one));
        _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(c), .rhs = n1 } } });
    }
}

/// §5.10.3.1-§5.10.3.3 the shape of a monitored event's arguments (the old
/// `event_args.zig`): the required slots, the enable last and integral, the
/// tolerances and a timer's time_tol non-negative, cross's direction
/// integral (E0517). False when a required slot is missing.
pub fn eventArgs(s: *Sema, unit: *Sema.Unit, tag: vams.SysFn.Tag, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!bool {
    const file = unit.file;
    const required: usize = switch (tag) {
        .cross, .above, .timer => 1,
        else => 0, // else: initial_step/final_step take names, not slots
    };
    const enable: ?usize = switch (tag) {
        .cross => 4,
        .above, .timer => 3,
        else => null, // else: no enable slot
    };
    var complete = true;
    for (0..required) |k| if (k >= args.len or args[k] == .none) {
        try s.failRule(.{ .part = .event }, .E0517, file, src, "`{t}()` requires its {s} argument", .{ tag, if (tag == .timer) "start_time" else "expr" });
        complete = false;
    };
    if (enable) |k| {
        if (k < args.len and args[k] == .none) {
            try s.failRule(.{ .part = .event }, .E0517, file, src, "`{t}()` has a comma before its enable and no enable", .{tag});
            complete = false;
        }
        if (args.len > k + 1) {
            try s.failRule(.{ .part = .event }, .E0517, file, src, "`{t}()` takes at most {d} arguments, got {d} (A.6.5)", .{ tag, k + 1, args.len });
            complete = false;
        }
    }
    if (!complete) return false;
    if (enable) |k| if (k < args.len) if (try decl.foldRef(s, unit, args[k])) |c| {
        if (c != .str and c.asReal() != @round(c.asReal())) try s.failArg(.E0517, file, src, args, k, "`{t}()` enable shall evaluate to an integer, got {d}", .{ tag, c.asReal() });
    };
    switch (tag) {
        .timer => if (args.len >= 3 and args[2] != .none) if (try decl.foldRef(s, unit, args[2])) |c| {
            if (c != .str and c.asReal() < 0) try s.failArg(.E0517, file, src, args, 2, "`timer()` time_tol shall be non-negative, got {d}", .{c.asReal()});
        },
        .cross, .above => {
            if (tag == .cross and args.len > 1 and args[1] != .none) if (try decl.foldRef(s, unit, args[1])) |c| {
                if (c != .str and c.asReal() != @round(c.asReal())) try s.failArg(.E0517, file, src, args, 1, "`cross()` direction shall evaluate to an integer, got {d}", .{c.asReal()});
            };
            const first: usize = if (tag == .cross) 2 else 1;
            var tol_given = false;
            for (first..@max(first, @min(first + 2, args.len))) |k| {
                if (args[k] == .none) continue;
                tol_given = true;
                const c = (try decl.foldRef(s, unit, args[k])) orelse continue;
                // §5.10.3.1/.2 the argument's own name: time_tol, then expr_tol.
                const which = if (k == first) "time_tol" else "expr_tol";
                if (c != .str and c.asReal() < 0) try s.failArg(.E0517, file, src, args, k, "`{t}()` {s} shall be non-negative, got {d}", .{ tag, which, c.asReal() });
            }
            // "If either or both tolerances are defined, then the direction
            // shall also be defined"; "If expr_tol is specified, time_tol shall
            // also be specified" (§5.10.3.1).
            if (tag == .cross and tol_given and (args.len < 2 or args[1] == .none)) try s.failRule(.{ .part = .event, .help = "write the direction explicitly; `0` is \"either edge\"" }, .E0517, file, src, "a tolerance is given but the direction slot is empty", .{});
            if (tag == .cross and args.len > 3 and args[3] != .none and args[2] == .none) try s.failRule(.{ .part = .event, .help = "specify time_tol before expr_tol, or omit both tolerances" }, .E0517, file, src, "`cross()` expr_tol is given but the time_tol slot is empty", .{});
        },
        else => {}, // else: no bound to check
    }
    return true;
}

// ---- private ----

/// §3.3 "A string cannot be assigned to an integral type", only a string
/// literal can (E0354), reported at the value `src`. True when raised.
fn notIntegral(s: *Sema, b: *Block, v: Sema.Value, ty: Sema.Ty, src: Inst.Ref) Allocator.Error!bool {
    if (v.ty != .string or ty == .string or expr.constOf(s, v.ref) != null) return false;
    try s.fail(.E0354, b.unit.file, src, "assigning a string to {t}", .{ty});
    return true;
}

fn stmt(s: *Sema, b: *Block, i: Inst.Index, tag: Inst.Tag) Allocator.Error!void {
    const unit = b.unit;
    const vir = unit.vir;
    const src = i.toRef();
    // A cached statement holds no contribution or event (§2.9).
    const banned: ?[]const u8 = switch (tag) {
        .contrib, .contrib_indirect => "a contribution (§5.6)",
        .event_wait => "an event control (§5.10)",
        .trigger, .disable => "an event statement (§5.10)",
        else => null, // else: allowed in a cached statement
    };
    if (banned) |what| if (try @import("timepoint.zig").refuse(s, b, src, what)) return;
    switch (tag) {
        .block => try block(s, b, decl.payloadOf(vir, Inst.Block, i), i.toRef()),
        .condbr => try condbr.lower(s, b, decl.payloadOf(vir, Inst.CondBr, i)),
        .case => try @import("case.zig").lower(s, b, decl.payloadOf(vir, Inst.Case, i), i.toRef()),
        .loop => try condbr.loop(s, b, decl.payloadOf(vir, Inst.Loop, i)),
        .repeat => try condbr.repeat(s, b, decl.payloadOf(vir, Inst.Repeat, i)),
        .store => {
            const x = decl.payloadOf(vir, Inst.Bin, i);
            // §5.7 an array, a sub-array or a part-select assigned whole.
            if (try @import("aggregate.zig").assign(s, b, x.lhs, x.rhs, src)) return;
            try assignAt(s, b, x.lhs, try expr.lower(s, b, x.rhs), src, x.rhs);
        },
        .ret => {
            // §5.11 `return` belongs to an analog function.
            const target = b.function orelse return s.fail(.E0403, unit.file, src, "", .{});
            const r = vir.instructions.items(.data)[@backingInt(i)].un_node.operand;
            // §4.7.1 `return e;` assigns the function's return value first.
            if (r != .none) {
                const f = s.inlining.items[s.inlining.items.len - 1];
                const ret = unit.binds.get(decl.canonical(vir, f)).?.slot;
                const v = try expr.lower(s, b, r);
                if (try notIntegral(s, b, v, ret.ty, r)) return;
                _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(ret.alloc), .rhs = try expr.coerce(s, b, v, ret.ty) } } });
            }
            try br(s, b, target, .none);
            b.dead = true;
        },
        .contrib => try contrib.contribute(s, b, decl.payloadOf(vir, Inst.Bin, i), src),
        .brk, .cont => {
            // §5.11 a jump never leaves an unrolled analog `for`.
            if (b.loop == null and b.analog_for) return s.fail(.E0440, unit.file, src, "`{s}`", .{if (tag == .brk) "break" else "continue"});
            const l = b.loop orelse return s.fail(.E0404, unit.file, src, "`{s}`", .{if (tag == .brk) "break" else "continue"});
            try br(s, b, if (tag == .brk) l.exit else l.cont, .none);
            // What follows a jump in the same body never runs.
            b.dead = true;
        },
        .variable => try local(s, b, i),
        // A paramset's `.name = value` was applied in elaboration.
        // §3.4.1/§4.7.2 a block's or function's own parameter: a constant.
        .param => {
            try @import("variable.zig").localParam(s, b.unit, i);
            if (b.path.len != 0) try registerParam(s, b.unit, b.path, i);
        },
        .event, .ps_override, .aliasparam => {},
        .event_wait => try eventWait(s, b, decl.payloadOf(vir, Inst.EventWait, i), src),
        .contrib_indirect => try @import("indirect.zig").lower(s, b, decl.payloadOf(vir, Inst.Triple, i), src),
        .trigger => try trigger(s, b, vir.instructions.items(.data)[@backingInt(i)].un_node.operand, src),
        .disable => try disable(s, b, vir.instructions.items(.data)[@backingInt(i)].un_node.operand, src),
        .store_nb, .proc_assign, .force, .store_timed, .store_nb_timed, .deassign, .release, .wait, .delay => try s.fail(.E0512, unit.file, src, "`{t}` is not lowered by Sema yet", .{tag}),
        // An expression: lowered where its statement reads it.
        .decl_ref, .str_ref, .int, .big_int, .real, .str, .pos, .neg, .not, .bit_not, .red_and, .red_nand, .red_or, .red_nor, .red_xor, .red_xnor, .add, .sub, .mul, .div, .mod, .pow, .shl, .shr, .ashl, .ashr, .lt, .gt, .lte, .gte, .eq, .neq, .case_eq, .case_neq, .bit_and, .bit_or, .bit_xor, .bit_xnor, .bool_and, .bool_or, .ternary, .mintypmax, .field, .elem, .slice, .slice_up, .slice_down, .call, .call_sys, .port_branch, .concat, .pattern, .replicate, .pattern_repl, .event_or, .posedge, .negedge, .driver_update, .step_event, .paramset_output, .range, .pulse_limits, .delay_ctl, .event_ctl, .repeat_ctl => {},
        .module, .nature, .discipline, .paramset, .primitive, .connectrules, .config, .port, .io, .net, .genvar, .branch, .instance, .assign, .defparam, .analog, .analog_initial, .initial, .always, .function, .gen_for, .gen_if, .gen_case, .gen_block, .specify, .path, .timing_check, .pulse_style, .timing_event, .connect_resolve, .connect_insert => try s.fail(.E0512, unit.file, src, "`{t}` in an analog body", .{tag}),
    }
}

/// A task enable: a system task, or a user task.
fn task(s: *Sema, b: *Block, i: Inst.Index) Allocator.Error!void {
    const vir = b.unit.vir;
    if (vir.instructions.items(.tag)[@backingInt(i)] == .call_sys) {
        const c = decl.payloadOf(vir, Inst.SysCall, i);
        // §9.7.3 `$fatal`/`$error` set a sticky status a cache hit keeps.
        const name = vir.string(c.name);
        if (!std.mem.eql(u8, name, "$fatal") and !std.mem.eql(u8, name, "$error") and try @import("timepoint.zig").refuse(s, b, i.toRef(), "a system task")) return;
        if (std.mem.eql(u8, name, "$fatal") and try badFinishNumber(s, b, vir.list(Inst.Ref, c.args)))
            return s.failRule(.{ .part = .{ .arg = 0 } }, .E0824, b.unit.file, i.toRef(), "`$fatal`'s finish_number shall be 0, 1 or 2", .{});
        return syscall.task(s, b, c, i.toRef());
    }
    try s.fail(.E0512, b.unit.file, i.toRef(), "a user task enable is not lowered by Sema yet", .{});
}

/// §9.7.3 Syntax 9-7 `finish_number ::= 0 | 1 | 2`: true when `$fatal`'s
/// first argument is a number other than those three, or does not fold;
/// false when it is one of them, a string (the message, the number
/// omitted), or absent.
fn badFinishNumber(s: *Sema, b: *Block, args: []const Inst.Ref) Allocator.Error!bool {
    if (args.len == 0 or args[0] == .none) return false;
    const v = (try decl.foldRef(s, b.unit, args[0])) orelse return true;
    return switch (v) {
        .str => false,
        .int => |n| n < 0 or n > 2,
        .real => |x| x != 0 and x != 1 and x != 2,
    };
}

/// A.6.3 `begin ... end`: its locals, then its statements. A named block
/// (§5.3.2) that a `disable` leaves is an Air `block`; any other is its
/// statements, in place (a value lowered there stays readable after it).
fn block(s: *Sema, b: *Block, x: Inst.Block, src: Inst.Ref) Allocator.Error!void {
    const start = b.insts.items.len;
    if (!try blockBody(s, b, x, src)) return;
    return timepointRegion(s, b, x, src, start);
}

/// `block`'s VerA `vera_timepoint` region over `b.insts[start..]`. Not
/// inlined: its locals stay out of the frame every nested block recurses
/// through (FRAMES, research/plan/f5.md).
noinline fn timepointRegion(s: *Sema, b: *Block, x: Inst.Block, src: Inst.Ref, start: usize) Allocator.Error!void {
    // VerA's `vera_timepoint` (§2.9) statement: its instructions in a `block`
    // of their own, the region E0531 judges (`air_passes.run`).
    const region = try s.air.addInst(s.gpa, .{ .tag = .block, .data = undefined });
    var inner = b.child();
    try inner.insts.appendSlice(s.arena, b.insts.items[start..]);
    b.insts.shrinkRetainingCapacity(start);
    try br(s, &inner, region, .none);
    try s.air.setBody(s.gpa, region, .none, inner.insts.items);
    // E0531's primary is the statement's target, as the old driver put it.
    try s.setSrc(region, b.unit.file, targetOf(b.unit.vir, x.body) orelse src);
    try b.insts.append(s.arena, region);
    // A statement that assigns nothing has nothing a later iteration could
    // read (the old `lowerTimepoint`): it is lowered, never judged (E0531).
    if (assignsIn(s, inner.insts.items, 0)) try s.device.timepoints.append(s.gpa, region);
}

/// Whether `insts`, or a `block`, `loop` or `cond_br` body inside them,
/// holds an `assign`.
fn assignsIn(s: *const Sema, insts: []const Air.Inst.Index, depth: u32) bool {
    assert(depth <= Air.nesting_max);
    const extra = s.air.extra.items;
    for (insts) |i| {
        const data = s.air.instructions.items(.data)[@backingInt(i)];
        switch (s.air.instructions.items(.tag)[@backingInt(i)]) {
            .assign, .eassign => return true,
            .block, .loop => {
                const len = extra[data.ty_pl.payload];
                if (assignsIn(s, @ptrCast(extra[data.ty_pl.payload + 1 ..][0..len]), depth + 1)) return true;
            },
            .cond_br => {
                const lens = extra[data.pl_op.payload..][0..2];
                if (assignsIn(s, @ptrCast(extra[data.pl_op.payload + 2 ..][0 .. lens[0] + lens[1]]), depth + 1)) return true;
            },
            else => {}, // else: no body of its own
        }
    }
    return false;
}

/// The assigned name of the first assignment in `body`, or null.
fn targetOf(vir: *const Vir, stmts: Vir.Body) ?Inst.Ref {
    for (vir.body(stmts)) |i| switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .store, .store_nb => return decl.payloadOf(vir, Inst.Bin, i).lhs,
        else => {}, // else: not an assignment
    };
    return null;
}

/// `block`'s statement lowering; true when this block's own
/// `vera_timepoint` turned the region on.
fn blockBody(s: *Sema, b: *Block, x: Inst.Block, src: Inst.Ref) Allocator.Error!bool {
    if (x.flags.fork) {
        try s.fail(.E0512, b.unit.file, .none, "a `fork` block in an analog body", .{});
        return false;
    }
    // The common block, `begin ... end` with no name and no attribute: its
    // statements, through a frame of a few words (FRAMES: the attributes'
    // and the label's locals cost 2.3 KB a nesting level).
    if (x.name == .empty and x.attrs.len == 0) {
        try body(s, b, x.body);
        return false;
    }
    return blockBodyFull(s, b, x, src);
}

/// `blockBody` for a block with a name or attributes.
noinline fn blockBodyFull(s: *Sema, b: *Block, x: Inst.Block, src: Inst.Ref) Allocator.Error!bool {
    // VerA's `vera_nodiff` (§2.9): every assignment inside, unless a nearer
    // spec says otherwise; a value that does not fold is E0525.
    const outer_nodiff = b.nodiff;
    defer b.nodiff = outer_nodiff;
    const outer_timepoint = b.timepoint;
    defer b.timepoint = outer_timepoint;
    const outer_interp = b.interp;
    defer b.interp = outer_interp;
    if (try @import("op.zig").interp(s, b, x.attrs, src)) |q| b.interp = q;
    const outer_lte = b.lte;
    defer b.lte = outer_lte;
    if (try @import("op.zig").lteOf(s, b, x.attrs, .none)) |q| b.lte = q;
    try @import("timepoint.zig").enter(s, b, x.attrs, src);
    const region = b.timepoint and !outer_timepoint;
    for (b.unit.vir.list(Inst.Attr, x.attrs), 0..) |a, k| if (std.mem.eql(u8, b.unit.vir.string(a.name), "vera_nodiff")) {
        if (a.value.len == 0) {
            b.nodiff = true;
        } else if (if (@import("attr.zig").readsParam(b.unit.vir, a.value)) null else try decl.foldBody(s, b.unit, a.value)) |c| {
            b.nodiff = c.isTrue();
        } else if (src == .none) try s.fail(.E0525, b.unit.file, .none, "", .{}) else try s.failRule(.{ .part = .{ .attr = @intCast(k) } }, .E0525, b.unit.file, src, "", .{});
    };
    for (b.unit.vir.list(Inst.Attr, x.attrs), 0..) |a, k| {
        const name = b.unit.vir.string(a.name);
        if (a.value.len == 0) continue;
        const at: Sema.Why = .{ .part = .{ .attr = @intCast(k) } };
        // VerA's `vera_lte` (§2.9) picks a compile-time mask: it folds
        // without the card (E0523).
        if (std.mem.eql(u8, name, "vera_lte") and (@import("attr.zig").readsParam(b.unit.vir, a.value) or try decl.foldBody(s, b.unit, a.value) == null))
            try s.failRule(at, .E0523, b.unit.file, src, "", .{});
        // §2.9 Syntax 2-4 an attribute value is a constant expression.
        if (std.mem.eql(u8, name, "vera_seed") and try decl.foldBody(s, b.unit, a.value) == null)
            try s.failRule(.{ .part = at.part, .note = "§2.9 Syntax 2-4: `attr_spec ::= attr_name [ = constant_expression ]`" }, .E0357, b.unit.file, src, "`{s}`", .{name});
    }
    if (x.name == .empty) {
        try body(s, b, x.body);
        return region;
    }
    const name = b.unit.vir.string(x.name);
    const exit = try s.air.addInst(s.gpa, .{ .tag = .block, .data = undefined });
    var disabled = false;
    const label: Block.Label = .{ .name = name, .exit = exit, .up = b.label, .disabled = &disabled };
    var inner = b.child();
    inner.label = &label;
    inner.path = try std.fmt.allocPrint(s.arena, "{s}{s}.", .{ b.path, name });
    try body(s, &inner, x.body);
    if (!disabled) {
        try s.air.setBody(s.gpa, exit, .none, &.{});
        try b.insts.appendSlice(s.arena, inner.insts.items);
        b.dead = inner.dead;
        return region;
    }
    try br(s, &inner, exit, .none);
    try s.air.setBody(s.gpa, exit, .none, inner.insts.items);
    try b.insts.append(s.arena, exit);
    return region;
}

/// §5.10.4 `-> ev`: the event's flag set for this evaluation. A.6.4 lists
/// it under `analog_event_statement` only (E0434); a name no declaration
/// gives is E0705, as in an event control; a hierarchical event is E0235.
fn trigger(s: *Sema, b: *Block, target: Inst.Ref, src: Inst.Ref) Allocator.Error!void {
    const vir = b.unit.vir;
    const i = target.toIndex() orelse return;
    const tag = vir.instructions.items(.tag)[@backingInt(i)];
    if (tag == .str_ref) return s.fail(.E0705, b.unit.file, target, "`{s}`", .{vir.string(vir.instructions.items(.data)[@backingInt(i)].str_tok.start)});
    if (tag != .decl_ref and tag != .elem) return s.fail(.E0235, b.unit.file, src, "§5.10.4: a hierarchical named event trigger in an analog block", .{});
    if (!b.in_event) return s.failRule(.{ .help = "only `@(<event>) -> ev;` is legal" }, .E0434, b.unit.file, src, "", .{});
    try assignTo(s, b, target, .{ .ref = .fromIntern(.one), .ty = .integer }, src);
}

/// E0402's help: what `disable` names.
const disable_help = "`disable` takes the label of an enclosing named block";

/// A.6.5 `disable blk`: leaves the enclosing named block `blk`; legal only
/// as an event statement (E0401), naming an enclosing block (E0402).
fn disable(s: *Sema, b: *Block, target: Inst.Ref, src: Inst.Ref) Allocator.Error!void {
    const vir = b.unit.vir;
    if (!b.in_event) return s.failRule(.{ .help = "only `@(<event>) disable <block>;` is legal" }, .E0401, b.unit.file, src, "", .{});
    const i = target.toIndex() orelse return;
    const data = vir.instructions.items(.data)[@backingInt(i)];
    const name = switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .str_ref => vir.string(data.str_tok.start),
        .decl_ref => vir.string(decl.nameOf(vir, decl.canonical(vir, data.decl_tok.decl))),
        else => return s.failRule(.{ .help = disable_help }, .E0402, b.unit.file, src, "a hierarchical block name", .{}), // else: any other instruction is refused here
    };
    var l = b.label;
    while (l) |label| : (l = label.up) if (std.mem.eql(u8, label.name, name)) {
        label.disabled.* = true;
        try br(s, b, label.exit, .none);
        b.dead = true;
        return;
    };
    return s.failRule(.{ .help = disable_help }, .E0402, b.unit.file, src, "`{s}` names no named block in scope", .{name});
}

/// §5.10 `@(event) s`: the event's flag guards `s`.
fn eventWait(s: *Sema, b: *Block, x: Inst.EventWait, src: Inst.Ref) Allocator.Error!void {
    const file = b.unit.file;
    // §4.7.1/§5.2.1 no event control in an analog function or `analog initial`.
    if (b.restricted()) |ctx| return s.fail(.E0702, file, x.event, "not allowed in {s}", .{ctx});
    if (b.in_event) return s.failRule(.{ .part = .event }, .E0703, file, src, "", .{});
    if (b.conditional != 0) try s.failRule(.{ .part = .event, .help = "put `@(...)` on the spine and make the statement it guards conditional" }, .E0707, file, src, "", .{});
    // A later stage's diagnostic about the event (the testbench's W0750)
    // points at the statement, as the old driver's did.
    const outer = s.expr_src;
    s.expr_src = src;
    const event = eventExpr(s, b, x.event, src);
    s.expr_src = outer;
    const c = (try event) orelse return;
    if (try timerRepeatsEffect(s, b, x)) |at|
        try s.failRule(.{ .note = "the call's input changes after it was evaluated; replay would repeat its effects" }, .E0528, file, at, "", .{});
    var then_b = b.child();
    then_b.conditional += 1;
    then_b.runtime += 1;
    then_b.in_event = true;
    then_b.in_d2a = @import("discrete.zig").hasSite(s, b.unit, x.event);
    try body(s, &then_b, x.body);
    var else_b = b.child();
    try ifElse(s, b, c, &then_b, &else_b);
}

/// The functions whose purity a timer judgement follows at most, nested.
const pure_depth_max: u32 = 64;

/// System calls a timer control may recompute: no argument written, no
/// file, random or simulator state moved (the old `timerSystemPure`).
const pure_calls = std.StaticStringMap(void).initComptime(.{
    .{"$rtoi"},        .{"$itor"},         .{"$realtobits"},  .{"$bitstoreal"},     .{"$clog2"},
    .{"$temperature"}, .{"$vt"},           .{"$mfactor"},     .{"$abstime"},        .{"$realtime"},
    .{"$simparam"},    .{"$simparam$str"}, .{"$param_given"}, .{"$port_connected"},
});

/// §5.10.3.3 a `timer` whose control is recomputed after its body changed
/// an input of a side-effecting function call in that control: the
/// recomputation would repeat the call's effects (the old `timer.zig`
/// replay, E0528). The call, or null.
/// ponytail: "changed" is "written in the event body", not the old SSA
/// comparison, and a function returning a literal is not exempted.
fn timerRepeatsEffect(s: *Sema, b: *Block, x: Inst.EventWait) Allocator.Error!?Inst.Ref {
    const vir = b.unit.vir;
    const i = x.event.toIndex() orelse return null;
    if (vir.instructions.items(.tag)[@backingInt(i)] != .call_sys) return null;
    const c = decl.payloadOf(vir, Inst.SysCall, i);
    if (!std.mem.eql(u8, vir.string(c.name), "timer")) return null;
    var written: std.ArrayList(Inst.Index) = .empty;
    try @import("discrete.zig").writes(vir, x.body, &written, s.arena, 0);
    if (written.items.len == 0) return null;
    const args = vir.list(Inst.Ref, c.args);
    for (args[0..@min(args.len, 2)]) |a| if (try effectChanged(s, vir, a, written.items, 0)) |at| return at;
    return null;
}

/// The first call under `r` to an impure function one of whose read
/// actuals names a variable in `written`.
fn effectChanged(s: *Sema, vir: *const Vir, r: Inst.Ref, written: []const Inst.Index, depth: u32) Allocator.Error!?Inst.Ref {
    if (depth > expr.depth_max) return null;
    const i = r.toIndex() orelse return null;
    if (vir.instructions.items(.tag)[@backingInt(i)] == .call) if (@import("func.zig").calleeOf(vir, i)) |f| if (!pure(vir, f, 0) and !constantReturn(vir, f)) {
        const formals = vir.body(decl.payloadOf(vir, Inst.Function, f).formals);
        for (vir.list(Inst.Ref, decl.payloadOf(vir, Inst.Call, i).args), 0..) |a, k| {
            if (k < formals.len and decl.payloadOf(vir, Inst.Io, formals[k]).flags.dir == .output) continue;
            if (readsAny(vir, a, written, 0)) return r;
        }
        return null; // its effects are kept, not recomputed
    };
    var ops: std.AutoHashMapUnmanaged(Inst.Index, void) = .empty;
    try operands(s.arena, vir, i, &ops);
    var it = ops.keyIterator();
    while (it.next()) |o| if (try effectChanged(s, vir, o.*.toRef(), written, depth + 1)) |at| return at;
    return null;
}

/// Whether function `f`'s last statement gives its result a literal (the
/// old `timerFunctionConstant`): recomputing the control cannot move it.
/// ponytail: an earlier `return` that bypasses that statement is not looked for.
fn constantReturn(vir: *const Vir, f: Inst.Index) bool {
    var body_ = decl.payloadOf(vir, Inst.Function, f).body;
    for (0..pure_depth_max) |_| {
        const insts = vir.body(body_);
        if (insts.len == 0) return false;
        const last = insts[insts.len - 1];
        const value: Inst.Ref = switch (vir.instructions.items(.tag)[@backingInt(last)]) {
            .block => {
                body_ = decl.payloadOf(vir, Inst.Block, last).body;
                continue;
            },
            .store => blk: {
                const x = decl.payloadOf(vir, Inst.Bin, last);
                const t = x.lhs.toIndex() orelse return false;
                if (vir.instructions.items(.tag)[@backingInt(t)] != .decl_ref) return false;
                if (decl.canonical(vir, vir.instructions.items(.data)[@backingInt(t)].decl_tok.decl) != decl.canonical(vir, f)) return false;
                break :blk x.rhs;
            },
            .ret => vir.instructions.items(.data)[@backingInt(last)].un_node.operand,
            else => return false, // else: no final result established
        };
        const v = value.toIndex() orelse return value != .none;
        return switch (vir.instructions.items(.tag)[@backingInt(v)]) {
            .int, .real, .big_int => true,
            else => false, // else: a result that can change
        };
    }
    return false;
}

/// Whether `r` reads a variable in `written`.
fn readsAny(vir: *const Vir, r: Inst.Ref, written: []const Inst.Index, depth: u32) bool {
    if (depth > expr.depth_max) return false;
    const i = r.toIndex() orelse return false;
    const data = vir.instructions.items(.data)[@backingInt(i)];
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .decl_ref => return std.mem.findScalar(Inst.Index, written, decl.canonical(vir, data.decl_tok.decl)) != null,
        .pos, .neg, .not, .bit_not => return readsAny(vir, data.un_node.operand, written, depth + 1),
        .add, .sub, .mul, .div, .mod, .pow, .lt, .gt, .lte, .gte, .eq, .neq, .bit_and, .bit_or, .bit_xor, .bool_and, .bool_or, .elem => {
            const x = decl.payloadOf(vir, Inst.Bin, i);
            return readsAny(vir, x.lhs, written, depth + 1) or readsAny(vir, x.rhs, written, depth + 1);
        },
        .ternary => {
            const t = decl.payloadOf(vir, Inst.Triple, i);
            return readsAny(vir, t.a, written, depth + 1) or readsAny(vir, t.b, written, depth + 1) or readsAny(vir, t.c, written, depth + 1);
        },
        else => return false, // else: a literal, or a call (judged on its own)
    }
}

/// Whether analog function `f` has no observable effect: every formal an
/// input, and its body free of event controls, contributions, system calls
/// outside `pure_calls` (§4.3 math included) and calls of impure functions.
fn pure(vir: *const Vir, f: Inst.Index, depth: u32) bool {
    if (depth > pure_depth_max) return false;
    const fd = decl.payloadOf(vir, Inst.Function, f);
    if (!fd.flags.analog) return false;
    for (vir.body(fd.formals)) |formal| if (decl.payloadOf(vir, Inst.Io, formal).flags.dir != .input) return false;
    return pureBody(vir, fd.body, depth, 0);
}

fn pureBody(vir: *const Vir, body_: Vir.Body, fdepth: u32, depth: u32) bool {
    // One comptime field walk per payload type, every tag's.
    @setEvalBranchQuota(4000);
    if (depth > expr.depth_max) return false;
    for (vir.body(body_)) |i| {
        const data = vir.instructions.items(.data)[@backingInt(i)];
        switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            .event_wait, .contrib, .contrib_indirect, .trigger => return false,
            .call_sys => {
                const name = vir.string(decl.payloadOf(vir, Inst.SysCall, i).name);
                const math = if (vams.SysFn.Tag.fromName(name)) |t| vams.SysFn.get(t).family == .math else false;
                if (!math and !pure_calls.has(name)) return false;
            },
            .call => if (@import("func.zig").calleeOf(vir, i)) |g| if (!pure(vir, g, fdepth + 1)) return false,
            inline else => |t| if (comptime Inst.dataKind(t) == .pl_node) { // else: every other instruction by its own tag (comptime)
                const P = Inst.Payload(t);
                if (P != void) {
                    const p = vir.extraData(P, data.pl_node.payload_index);
                    inline for (@typeInfo(P).@"struct".field_names) |name| {
                        const F = @FieldType(P, name);
                        if (F == Vir.Body and !pureBody(vir, @field(p, name), fdepth, depth + 1)) return false;
                        if (F == Vir.List(Inst.Arm)) for (vir.list(Inst.Arm, @field(p, name))) |arm| if (!pureBody(vir, arm.body, fdepth, depth + 1)) return false;
                    }
                }
            },
        }
    }
    return true;
}

/// An event expression's flag: §5.10.2 `initial_step`/`final_step`, a
/// §5.10.3 monitored event, `or` of two.
fn eventExpr(s: *Sema, b: *Block, r: vams.Vir.Inst.Ref, src: Inst.Ref) Allocator.Error!?Air.Inst.Ref {
    const vir = b.unit.vir;
    const i = r.toIndex() orelse {
        try s.fail(.E0706, b.unit.file, src, "", .{});
        return null;
    };
    // §7.3.4 an explicit D2A site: its `__d2a<k>` row, set for the solve
    // at the tick its digital event occurred.
    if (s.d2a_sites.get(.{ .instance = b.unit.instance, .term = i })) |row| return try expr.toBool(s, b, s.param_args.items[@backingInt(row)]);
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .event_or => {
            const x = decl.payloadOf(vir, Inst.Bin, i);
            const l = (try eventExpr(s, b, x.lhs, src)) orelse return null;
            const r2 = (try eventExpr(s, b, x.rhs, src)) orelse return null;
            return try expr.binOp(s, b, .logor, l, r2);
        },
        .step_event => {
            const x = decl.payloadOf(vir, Inst.StepEvent, i);
            const names = vir.list(Vir.String, x.analyses);
            const args = try s.arena.alloc(Air.Inst.Ref, names.len);
            for (names, args) |n, *a| a.* = .fromIntern(try decl.intern(s, .{ .str = vir.string(n) }));
            const tag: vams.SysFn.Tag = if (x.flags.final) .final_step else .initial_step;
            return try expr.call(s, b, @backingInt(tag), .integer, args);
        },
        .call_sys => {
            const c = decl.payloadOf(vir, Inst.SysCall, i);
            const name = vir.string(c.name);
            // §5.10.3.4 "only allowed in an initial or always block".
            if (std.mem.eql(u8, name, "absdelta")) {
                try s.fail(.E0513, b.unit.file, r, "", .{});
                return null;
            }
            // At the event expression, as the old report.
            const tag = vams.SysFn.Tag.fromName(name) orelse {
                try s.fail(.E0706, b.unit.file, r, "", .{});
                return null;
            };
            if (vams.SysFn.get(tag).family != .event) {
                try s.fail(.E0706, b.unit.file, r, "", .{});
                return null;
            }
            const vargs = vir.list(Inst.Ref, c.args);
            if (!try eventArgs(s, b.unit, tag, vargs, src)) return null;
            const args = try s.arena.alloc(Air.Inst.Ref, vargs.len);
            var once: timer.Once = .empty;
            defer s.timer_once = null;
            for (vargs, args, 1..) |a, *o, k| {
                // §5.10.3.3 the start and period are read again at the end.
                s.timer_once = if (tag == .timer and k <= 2) &once else null;
                if (a == .none) {
                    o.* = .fromIntern(.zero_real);
                    continue;
                }
                const v = try expr.lower(s, b, a);
                if (v.ty == .string and expr.constOf(s, v.ref) == null) {
                    try s.fail(.E0517, b.unit.file, a, "`{t}()` argument {d} is a string", .{ tag, k });
                    return null;
                }
                o.* = try expr.coerce(s, b, v, .real);
            }
            s.timer_once = null;
            const r2 = try expr.call(s, b, @backingInt(tag), .integer, args);
            // A constant start and period are their own latest values.
            if (tag == .timer and (args[0].toIndex() != null or args.len > 1 and args[1].toIndex() != null)) try s.timers.append(s.arena, .{
                .call = r2.toIndex().?,
                .unit = b.unit,
                .binds = try b.unit.binds.clone(s.arena),
                .gen_path = s.gen_path,
                .block_path = b.path,
                .args = .{ vargs[0], if (vargs.len > 1) vargs[1] else .none },
                .once = once,
            });
            return r2;
        },
        .posedge, .negedge => {
            try s.fail(.E0704, b.unit.file, r, "", .{});
            return null;
        },
        // §5.10.4 a named event: its flag this evaluation.
        .decl_ref, .elem => {
            var base = i;
            while (vir.instructions.items(.tag)[@backingInt(base)] == .elem) base = decl.payloadOf(vir, Inst.Bin, base).lhs.toIndex() orelse break;
            const named = vir.instructions.items(.tag)[@backingInt(base)] == .decl_ref and
                vir.instructions.items(.tag)[@backingInt(decl.canonical(vir, vir.instructions.items(.data)[@backingInt(base)].decl_tok.decl))] == .event;
            if (!named) {
                // §5.10.4: a declared name that is no `event` (a variable, a
                // net) is no named event either.
                if (vir.instructions.items(.tag)[@backingInt(base)] == .decl_ref) {
                    const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(base)].decl_tok.decl);
                    try s.fail(.E0705, b.unit.file, r, "`{s}`", .{vir.string(decl.nameOf(vir, d))});
                } else try s.fail(.E0706, b.unit.file, src, "", .{});
                return null;
            }
            return try expr.toBool(s, b, try expr.lower(s, b, r));
        },
        // §5.10.4 a name no declaration gives (AstGen leaves it a `str_ref`).
        .str_ref => {
            try s.fail(.E0705, b.unit.file, r, "`{s}`", .{vir.string(vir.instructions.items(.data)[@backingInt(i)].str_tok.start)});
            return null;
        },
        else => { // else: every other instruction takes the general case
            try s.fail(.E0512, b.unit.file, src, "this event expression is not lowered by Sema yet", .{});
            return null;
        },
    }
}

/// §6.7 records block parameter `i`'s bind under `<prefix><path><name>`
/// (`path` ends in `.`), for a hierarchical name of it.
pub fn registerParam(s: *Sema, unit: *Sema.Unit, path: []const u8, i: Inst.Index) Allocator.Error!void {
    const vir = unit.vir;
    const bind = unit.binds.get(decl.canonical(vir, i)) orelse return;
    const name = vir.string(decl.payloadOf(vir, Inst.Param, i).name);
    try s.block_params.put(s.arena, try std.fmt.allocPrint(s.arena, "{s}{s}{s}", .{ unit.prefix, path, name }), .{ .unit = unit, .bind = bind });
}

/// A §3.2 variable declared in a block: a slot of its own, initialized at
/// declaration (or, when §5.3.2 holds a named block's scalar local, seeded in
/// `device.held`).
fn local(s: *Sema, b: *Block, i: Inst.Index) Allocator.Error!void {
    const vir = b.unit.vir;
    assert(vir.instructions.items(.tag)[@backingInt(i)] == .variable);
    const v = decl.payloadOf(vir, Inst.Variable, i);
    const first = decl.canonical(vir, i);
    const variable = @import("variable.zig");
    try variable.checkRedeclared(s, b.unit, i);
    const fresh = !b.unit.binds.contains(first);
    // VerA's `vera_scratch` (§2.9): no held state, as a module-level
    // variable's (`variable.declare`); judged once, where it is declared.
    if (fresh and try @import("attr.zig").scratch(s, b.unit, v.attrs, i.toRef()) != .off) _ = b.unit.held.remove(first);
    const ty = decl.tyOf(v.flags.storage);
    if (v.dims.len != 0) {
        if (!fresh) return;
        try decl.declareArray(s, b.unit, first, v.dims, ty);
        const bind = b.unit.binds.get(first) orelse return;
        if (bind != .array) return;
        if (v.init.len != 0 and !try variable.bufferInit(s, b.unit, first, bind.array)) return;
        // §5.3.2 a held array of a named block keeps its initializer once
        // on `Instance`, as a held scalar local does.
        if (b.path.len != 0 and b.unit.held.contains(first)) {
            try variable.addHeld(s, try std.fmt.allocPrint(s.arena, "{s}{s}{s}", .{ b.unit.prefix, b.path, vir.string(v.name) }), bind, try variable.arrayPatternInit(s, b.unit, v.init, bind.array.len), b.unit.held.get(first));
            if (b.unit.d2a_writes.contains(first)) variable.keepHeld(s);
            return;
        }
        if (v.init.len != 0) try variable.initLocalArray(s, b, v, bind.array);
        return;
    }
    if (fresh) {
        const slot = try decl.addAlloc(s, ty);
        try b.unit.binds.put(s.arena, first, .{ .slot = .{ .alloc = slot, .ty = ty } });
        if (b.path.len != 0) try s.block_locals.put(s.arena, try std.fmt.allocPrint(s.arena, "{s}{s}{s}", .{ b.unit.prefix, b.path, vir.string(v.name) }), .{ .alloc = slot, .ty = ty });
    }
    const bind = b.unit.binds.get(first) orelse return;
    if (bind != .slot) return;
    // §5.3.2 a held local of a named block is named by the block path and
    // keeps its folded initializer once on `Instance`.
    if (b.path.len != 0 and b.unit.held.contains(first)) {
        if (!fresh) return;
        const init = try variable.heldInit(s, b.unit, v, bind.slot.ty);
        {
            try variable.addHeld(s, try std.fmt.allocPrint(s.arena, "{s}{s}{s}", .{ b.unit.prefix, b.path, vir.string(v.name) }), bind, init, b.unit.held.get(first));
            if (b.unit.d2a_writes.contains(first)) variable.keepHeld(s);
            return;
        }
    }
    if (v.init.len != 0) try variable.initLocal(s, b, v, bind.slot);
}
