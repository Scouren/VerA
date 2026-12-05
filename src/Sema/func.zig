//! §4.7 analog user functions (Zig's inline `analyzeCall`; the old
//! `analog/func.zig`): a call of a user function in, its body inlined at
//! the call out. Each formal is a fresh slot (an input or inout one holds
//! the actual's value, an output one starts at 0), the function's name a
//! slot for its value; the body runs inside a `block` a `return` leaves;
//! after it, each output and inout formal's value is assigned back to its
//! actual. A function that reaches itself is E0510; a call with the wrong
//! number of arguments E0511; a call of a function not declared `analog`
//! E0436; a contribution inside one E0405.
//! Cites: VAMS-2023 §4.7, §4.7.1, §4.7.2, §4.7.2.3.
//!
//! Contents:
//! - `pub fn call(s: *Sema, b: *Block, f: Inst.Index, pre: []const Value, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!Value`
//! - `pub fn checkRecursion(s: *Sema, unit: *const Sema.Unit) Allocator.Error!void`
//! - `pub fn calleeOf(vir: *const Vir, i: Inst.Index) ?Inst.Index`
//! - `pub fn declaredDigital(s: *Sema, name: []const u8) Allocator.Error![]const u8`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const expr = @import("expr.zig");
const control = @import("control.zig");
const aggregate = @import("aggregate.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Block = Sema.Block;
const Value = Sema.Value;

/// Inlines function `f` (a `function` instruction): its leading formals
/// bound to `pre` (values the caller has, §9.17.3's `vnew` and `vold`), the
/// rest to `args`.
pub fn call(s: *Sema, b: *Block, f: Inst.Index, pre: []const Value, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!Value {
    const unit = b.unit;
    const vir = unit.vir;
    const file = unit.file;
    const fd = decl.payloadOf(vir, Inst.Function, f);
    const name = vir.string(fd.name);
    for (s.inlining.items) |g| if (g == f) {
        try s.fail(.E0510, file, src, "`{s}`", .{name});
        return expr.poison;
    };
    if (!fd.flags.analog) try s.failRule(.{ .label_src = f.toRef(), .label = try declaredDigital(s, name) }, .E0436, file, src, "`{s}`", .{name});
    const formals = vir.body(fd.formals);
    if (formals.len != pre.len + args.len) {
        try s.fail(.E0511, file, src, "`{s}()` takes {d}, got {d}", .{ name, formals.len, pre.len + args.len });
        return expr.poison;
    }
    // The actuals, in the caller's scope, before any formal is bound.
    const slots = try s.arena.alloc(Sema.Slot, formals.len);
    const dirs = try s.arena.alloc(Inst.Direction, formals.len);
    const arrays = try s.arena.alloc(?aggregate.Cells, formals.len);
    for (formals, slots, dirs, arrays, 0..) |formal, *slot, *dir, *arr, k| {
        const io = decl.payloadOf(vir, Inst.Io, formal);
        dir.* = io.flags.dir;
        const ty = formalTy(vir, fd, formal, io);
        arr.* = null;
        // §4.7.2.3 an array formal: one cell per element, from an array
        // or an assignment pattern of its size.
        const dims = formalDims(vir, fd, formal);
        if (dims.len != 0 and k >= pre.len) {
            const actual = args[k - pre.len];
            const key = decl.canonical(vir, formal);
            try decl.declareArray(s, unit, key, dims, ty);
            const bind = unit.binds.get(key) orelse return expr.poison;
            if (bind != .array) return expr.poison;
            const cells = aggregate.ofArray(bind.array, vir.string(decl.nameOf(vir, key)));
            const from = try aggregate.cellsOf(s, b, actual, src);
            const have: ?u32 = if (from) |c| c.count else try aggregate.patternCount(s, b, actual, 0);
            if (have == null or have.? != cells.count) {
                try s.fail(.E0511, file, actual, "`{s}()` argument `{s}` needs {d} elements", .{ name, cells.name, cells.count });
                return expr.poison;
            }
            if (dir.* == .output) {
                for (0..cells.count) |c| try aggregate.storeCell(s, b, cells, @intCast(c), try zeroOf(s, ty));
            } else {
                const vals = (try aggregate.valuesOf(s, b, actual, cells, src)) orelse return expr.poison;
                for (vals, 0..) |v, c| try aggregate.storeCell(s, b, cells, @intCast(c), v);
            }
            arr.* = cells;
            slot.* = .{ .alloc = cells.slots[0], .ty = ty };
            continue;
        }
        slot.* = .{ .alloc = try decl.addAlloc(s, ty), .ty = ty };
        const v: Air.Inst.Ref = if (dir.* == .output)
            try zeroOf(s, ty)
        else
            try expr.coerce(s, b, if (k < pre.len) pre[k] else try expr.lower(s, b, args[k - pre.len]), ty);
        _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(slot.alloc), .rhs = v } } });
        if (ty == .string) try control.noteString(s, b, slot.alloc, v);
    }
    // §4.7.1 "if unspecified, the default is real".
    const ret_ty: Sema.Ty = if (fd.flags.storage == .none) .real else decl.tyOf(fd.flags.storage);
    const ret: Sema.Slot = .{ .alloc = try decl.addAlloc(s, ret_ty), .ty = ret_ty };
    const ret0 = try zeroOf(s, ret_ty);
    _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(ret.alloc), .rhs = ret0 } } });
    if (ret_ty == .string) try control.noteString(s, b, ret.alloc, ret0);
    for (formals, slots, arrays) |formal, slot, arr| if (arr == null) try unit.binds.put(s.arena, decl.canonical(vir, formal), .{ .slot = slot });
    try unit.binds.put(s.arena, decl.canonical(vir, f), .{ .slot = ret });

    try s.inlining.append(s.arena, f);
    defer _ = s.inlining.pop();
    const exit = try s.air.addInst(s.gpa, .{ .tag = .block, .data = undefined });
    var fb = b.child();
    fb.loop = null;
    fb.function = exit;
    try control.body(s, &fb, fd.body);
    try control.br(s, &fb, exit, .none);
    try s.air.setBody(s.gpa, exit, .none, fb.insts.items);
    try b.insts.append(s.arena, exit);

    const result = try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = .fromIndex(ret.alloc) } });
    for (args, slots[pre.len..], dirs[pre.len..], arrays[pre.len..]) |a, slot, dir, arr| {
        if (dir != .output and dir != .inout) continue;
        if (arr) |cells| {
            try writeBack(s, b, a, cells, src);
            continue;
        }
        // §9.4.3 an output string the body left a known constant copies it.
        const known = if (slot.ty == .string) control.knownString(s, b, slot.alloc) else null;
        const v = known orelse try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = .fromIndex(slot.alloc) } });
        try control.assignTo(s, b, a, .{ .ref = v, .ty = slot.ty }, src);
    }
    return .{ .ref = result, .ty = ret_ty };
}

/// §4.7.3 "recursive functions are not permitted" of an analog function
/// (E0510), judged on the declarations: an uncalled recursive function is
/// still illegal (the old `checkFuncRecursion`). One reachability walk per
/// function over the module's call graph.
pub fn checkRecursion(s: *Sema, unit: *const Sema.Unit) Allocator.Error!void {
    const vir = unit.vir;
    var fns: std.ArrayList(Inst.Index) = .empty;
    for (vir.body(unit.module.body)) |i| if (vir.instructions.items(.tag)[@backingInt(i)] == .function and decl.canonical(vir, i) == i) try fns.append(s.arena, i);
    if (fns.items.len == 0) return;
    const edges = try s.arena.alloc(std.ArrayList(Inst.Index), fns.items.len);
    for (fns.items, edges) |f, *out| {
        out.* = .empty;
        try callees(s, vir, decl.payloadOf(vir, Inst.Function, f).body, out, 0);
    }
    var seen: std.AutoHashMapUnmanaged(Inst.Index, void) = .empty;
    var stack: std.ArrayList(Inst.Index) = .empty;
    for (fns.items) |f| {
        const fd = decl.payloadOf(vir, Inst.Function, f);
        if (!fd.flags.analog) continue;
        seen.clearRetainingCapacity();
        stack.clearRetainingCapacity();
        try stack.append(s.arena, f);
        walk: while (stack.pop()) |g| {
            const k = std.mem.findScalar(Inst.Index, fns.items, g) orelse continue;
            for (edges[k].items) |h| {
                if (h == f) {
                    try s.fail(.E0510, unit.file, f.toRef(), "`{s}`", .{vir.string(fd.name)});
                    break :walk;
                }
                if ((try seen.getOrPut(s.arena, h)).found_existing) continue;
                try stack.append(s.arena, h);
            }
        }
    }
}

/// The function `.call` instruction `i` names, or null when the callee is
/// not a `decl_ref` to one of the module's `function`s (the old
/// `discrete_check.zig`'s private `function`, shared now that the held
/// walk (T2) needs it too).
pub fn calleeOf(vir: *const Vir, i: Inst.Index) ?Inst.Index {
    const ci = decl.payloadOf(vir, Inst.Call, i).callee.toIndex() orelse return null;
    if (vir.instructions.items(.tag)[@backingInt(ci)] != .decl_ref) return null;
    const f = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(ci)].decl_tok.decl);
    return if (vir.instructions.items(.tag)[@backingInt(f)] == .function) f else null;
}

/// §7.3.7's label on a digital function called from the analog context:
/// where it is declared, as the old report words it.
pub fn declaredDigital(s: *Sema, name: []const u8) Allocator.Error![]const u8 {
    return std.fmt.allocPrint(s.arena, "`{s}` is declared here, without `analog`", .{name});
}

// ---- private ----

/// Appends every function body `b` calls (through nested bodies too).
fn callees(s: *Sema, vir: *const Vir, b: Vir.Body, out: *std.ArrayList(Inst.Index), depth: u32) Allocator.Error!void {
    if (depth > 1 << 10) return;
    for (vir.body(b)) |i| {
        const data = vir.instructions.items(.data)[@backingInt(i)];
        switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            .call => if (decl.payloadOf(vir, Inst.Call, i).callee.toIndex()) |c| if (vir.instructions.items(.tag)[@backingInt(c)] == .decl_ref) {
                const g = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(c)].decl_tok.decl);
                if (vir.instructions.items(.tag)[@backingInt(g)] == .function) try out.append(s.arena, g);
            },
            .case => for (vir.list(Inst.Arm, decl.payloadOf(vir, Inst.Case, i).arms)) |arm| try callees(s, vir, arm.body, out, depth + 1),
            inline else => |t| if (comptime Inst.dataKind(t) == .pl_node) { // else: every other instruction by its own tag (comptime)
                const P = Inst.Payload(t);
                if (P != void) {
                    const p = vir.extraData(P, data.pl_node.payload_index);
                    inline for (@typeInfo(P).@"struct".field_names) |name| {
                        if (@FieldType(P, name) == Vir.Body) try callees(s, vir, @field(p, name), out, depth + 1);
                    }
                }
            },
        }
    }
}

/// A formal's type: its own declaration's, or a variable of its name in the
/// body (`input x; real x;`); real when none says.
/// An array formal's write-back (§4.7.2.3): to the actual's cells, or
/// element by element to a pattern of lvalues (`'{x, y}`).
fn writeBack(s: *Sema, b: *Block, actual: Inst.Ref, cells: aggregate.Cells, src: Inst.Ref) Allocator.Error!void {
    const vir = b.unit.vir;
    if (try aggregate.cellsOf(s, b, actual, src)) |to| {
        for (0..cells.count) |c| try aggregate.storeCell(s, b, to, @intCast(c), try aggregate.loadCell(s, b, cells, @intCast(c)));
        return;
    }
    const i = actual.toIndex() orelse return;
    if (vir.instructions.items(.tag)[@backingInt(i)] != .pattern) return;
    for (vir.list(Inst.Ref, decl.payloadOf(vir, Inst.Refs, i)), 0..) |el, c| {
        if (c >= cells.count) break;
        try control.assignTo(s, b, el, .{ .ref = try aggregate.loadCell(s, b, cells, @intCast(c)), .ty = cells.ty }, src);
    }
}

/// An array formal's dimensions: its own declaration's, else those of the
/// function's variable that declares its type (`input a; real a[0:1];`).
fn formalDims(vir: *const Vir, fd: Inst.Function, formal: Inst.Index) Vir.Body {
    const io = decl.payloadOf(vir, Inst.Io, formal);
    if (io.dims.len != 0) return io.dims;
    const first = decl.canonical(vir, formal);
    for ([_]Vir.Body{ fd.body, fd.formals }) |body| for (vir.body(body)) |i| {
        if (vir.instructions.items(.tag)[@backingInt(i)] != .variable or decl.canonical(vir, i) != first) continue;
        const d = decl.payloadOf(vir, Inst.Variable, i).dims;
        if (d.len != 0) return d;
    };
    return .empty;
}

fn formalTy(vir: *const Vir, fd: Inst.Function, formal: Inst.Index, io: Inst.Io) Sema.Ty {
    if (io.flags.storage != .none) return decl.tyOf(io.flags.storage);
    const first = decl.canonical(vir, formal);
    for (vir.body(fd.body)) |i| {
        if (vir.instructions.items(.tag)[@backingInt(i)] != .variable or decl.canonical(vir, i) != first) continue;
        return decl.tyOf(decl.payloadOf(vir, Inst.Variable, i).flags.storage);
    }
    for (vir.body(fd.formals)) |i| {
        if (vir.instructions.items(.tag)[@backingInt(i)] != .variable or decl.canonical(vir, i) != first) continue;
        return decl.tyOf(decl.payloadOf(vir, Inst.Variable, i).flags.storage);
    }
    return .real;
}

/// The value a function's return or `output` formal starts as: §4.7.2.3
/// an unassigned string is the empty string.
fn zeroOf(s: *Sema, ty: Sema.Ty) Allocator.Error!Air.Inst.Ref {
    return .fromIntern(switch (ty) {
        .real => .zero_real,
        .integer => .zero,
        .string => try decl.intern(s, .{ .str = "" }),
    });
}
