//! §3.2 the instance's module-level variables and §5.10.4 named events
//! (the old `analog/var.zig`'s declarations): each a slot (an array a run
//! of them), a held one a `device.held` row with its initializer's folded
//! value, any other assigned its initializer at entry (each evaluation
//! starts from it); an event is an integer flag, 0 at entry. A variable
//! whose name a variable, parameter or net declared first is E0362.
//! Cites: VAMS-2023 §3.2, §3.2.2, §5.10, §5.10.4, §6.8.
//!
//! Contents:
//! - `pub fn declare(s: *Sema, unit: *Unit) Allocator.Error!void`
//! - `pub fn checkRedeclared(s: *Sema, unit: *const Unit, i: Inst.Index) Allocator.Error!void`
//! - `pub fn localParam(s: *Sema, unit: *Unit, i: Inst.Index) Allocator.Error!void`
//! - `pub fn addHeld(s: *Sema, name: []const u8, bind: Sema.Bind, init: InternPool.Index, why: ?held.Why) Allocator.Error!void`
//! - `pub fn keepHeld(s: *Sema) void`
//! - `pub fn initLocal(s: *Sema, b: *Block, v: Inst.Variable, slot: Sema.Slot) Allocator.Error!void`
//! - `pub fn heldInit(s: *Sema, unit: *Unit, v: Inst.Variable, ty: Sema.Type) Allocator.Error!InternPool.Index`
//! - `pub fn initLocalArray(s: *Sema, b: *Block, v: Inst.Variable, a: ArrayBind) Allocator.Error!void`
//! - `pub fn arrayPatternInit(s: *Sema, unit: *Unit, init: vams.Vir.Body, want: usize) Allocator.Error!InternPool.Index`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const InternPool = @import("intern_pool");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const held = @import("held.zig");
const attr = @import("attr.zig");
const Inst = vams.Vir.Inst;
const Unit = Sema.Unit;
const Block = Sema.Block;
/// A `Sema.Bind.array`'s payload.
const ArrayBind = @FieldType(Sema.Bind, "array");

/// §3.2 the instance's module-level variables: one slot each. §5.10.4 a
/// named event is an integer flag (one per element of an event array), 0 at
/// entry to every evaluation.
pub fn declare(s: *Sema, unit: *Unit) Allocator.Error!void {
    const vir = unit.vir;
    const a2d = try @import("held_writes.zig").a2dReads(s, unit);
    for (vir.body(unit.module.body)) |i| {
        if (vir.instructions.items(.tag)[@backingInt(i)] == .event) {
            const first = decl.canonical(vir, i);
            if (unit.binds.contains(first)) continue;
            const dims = decl.payloadOf(vir, Inst.Name, i).dims;
            if (dims.len != 0) try decl.declareArray(s, unit, first, dims, .integer_type) else try unit.binds.put(s.arena, first, .{ .slot = .{ .alloc = try decl.addAlloc(s, .integer_type), .ty = .integer_type } });
            const bind = unit.binds.get(first) orelse continue;
            const slots: []const Air.Inst.Index = if (bind == .array) bind.array.slots else &.{bind.slot.alloc};
            for (slots) |slot| try s.entry.append(s.arena, try s.air.addInst(s.gpa, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(slot), .rhs = .fromIntern(.zero) } } }));
            continue;
        }
        if (vir.instructions.items(.tag)[@backingInt(i)] != .variable) continue;
        const v = decl.payloadOf(vir, Inst.Variable, i);
        const first = decl.canonical(vir, i);
        try checkRedeclared(s, unit, i);
        if (unit.binds.contains(first)) continue;
        const ty = decl.tyOf(v.flags.storage);
        if (v.dims.len != 0) try decl.declareArray(s, unit, first, v.dims, ty) else try unit.binds.put(s.arena, first, .{ .slot = .{ .alloc = try decl.addAlloc(s, ty), .ty = ty } });
        const bind = unit.binds.get(first) orelse continue;
        if (bind == .array and v.init.len != 0 and !try bufferInit(s, unit, i, bind.array)) continue;
        // §3.3 Table 3-3 a literal (or a concatenation of literals) given
        // to an integral variable is its bytes, `""` one zero byte.
        // ponytail: declaration initializers only; an assignment statement's
        // literal goes through `expr.coerce` and drops a `""`.
        const literal: ?[]const u8 = if (ty.eql(.integer_type) and v.init.len != 0) try literalBytes(s, vir, vir.body(v.init)[vir.body(v.init).len - 1].toRef(), 0) else null;
        // A.6.2 a constant `initial` assignment lands where a declaration
        // assignment does, after it (discrete.zig's `initial`).
        const start: ?@import("eval.zig").Const = if (unit.initial.get(first)) |k| k else if (literal) |l| .{ .str = l } else if (v.init.len != 0) try decl.foldBody(s, unit, v.init) else null;
        const has_init = v.init.len != 0 or unit.initial.contains(first);
        // VerA's `vera_scratch` (§2.9): no held slot, every evaluation starts
        // over; not for a value an `analog initial` or event body leaves
        // for a later read (E0536), nor a digital process's (E0537).
        var mode = try attr.scratch(s, unit, v.attrs, i.toRef());
        if (mode != .off and unit.carried.contains(first)) {
            try s.fail(.E0536, unit.file, i.toRef(), "`{s}`", .{vir.string(v.name)});
            mode = .off;
        }
        if (mode == .uninit and v.init.len != 0) {
            try s.fail(.E0539, unit.file, i.toRef(), "`{s}`", .{vir.string(v.name)});
            mode = .zero;
        }
        // A constant `initial` assignment is a digital process's write too.
        if (mode != .off and (std.mem.findScalar(Inst.Index, unit.discrete.items, first) != null or unit.initial.contains(first))) try s.failRule(.{ .part = .{ .attr = scratchSpec(vir, v.attrs) } }, .E0537, unit.file, i.toRef(), "`{s}`", .{vir.string(v.name)});
        if (mode != .off) {
            _ = unit.held.remove(first);
            if (mode == .uninit) switch (bind) {
                .array => |a| try s.device.uninit.append(s.gpa, a.slots[0]),
                .slot => |sl| try s.device.uninit.append(s.gpa, sl.alloc),
                else => {}, // else: no storage to fill
            };
            if (mode == .zero and !has_init and bind == .slot) try s.entry.append(s.arena, try s.air.addInst(s.gpa, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(bind.slot.alloc), .rhs = .fromIntern(if (ty.eql(.real_type)) .zero_real else .zero) } } }));
        }
        if (unit.held.contains(first)) {
            // §3.2.2 a held array's initializer is the flat per-slot
            // aggregate `state.zig`'s `writeInit` already reads by
            // `agg.elems[k]`; a scalar's is its own folded value.
            const init: InternPool.Index = switch (bind) {
                .array => |a| try arrayPatternInit(s, unit, v.init, a.len),
                else => if (start) |k| try decl.intern(s, k) else .undef,
            };
            try addHeld(s, try std.fmt.allocPrint(s.arena, "{s}{s}", .{ unit.prefix, vir.string(v.name) }), bind, init, unit.held.get(first));
            if (unit.d2a_writes.contains(first)) keepHeld(s);
            // §7.3.6.1 a digital process sees an event at every analog
            // assignment of an event-held variable it reads, changed or
            // not: a hidden counter, held right after it (the old
            // `hiddenHeldInt`, `$assigned.<flat name>`).
            if (bind == .slot and unit.held.get(first).? == .event and std.mem.findScalar(Inst.Index, a2d, first) != null) {
                const c = try decl.addAlloc(s, .integer_type);
                try addHeld(s, try std.fmt.allocPrint(s.arena, "$assigned.{s}{s}", .{ unit.prefix, vir.string(v.name) }), .{ .slot = .{ .alloc = c, .ty = .integer_type } }, .zero, null);
                try unit.counted.put(s.arena, first, c);
            }
        } else if (has_init and bind == .slot) {
            // §3.2 a variable no evaluation leaves for the next starts each
            // one from its initializer (its folded value when it folds).
            var eb: Block = .{ .parent = null, .unit = unit };
            const init = vir.body(v.init);
            const expr = @import("expr.zig");
            const val: Sema.Value = if (start) |k| switch (k) {
                .int => .{ .ref = .fromIntern(try decl.intern(s, k)), .ty = .integer_type },
                .real => .{ .ref = .fromIntern(try decl.intern(s, k)), .ty = .real_type },
                .str => if (ty.eql(.string_type))
                    .{ .ref = .fromIntern(try decl.intern(s, k)), .ty = .string_type }
                else
                    .{ .ref = .fromIntern(try decl.intern(s, .{ .int = @import("std_kernels").fold.strToInt(k.str, if (v.flags.storage == .integer) 32 else 64) })), .ty = .integer_type },
            } else try expr.lower(s, &eb, init[init.len - 1].toRef());
            const r = try expr.coerce(s, &eb, val, bind.slot.ty);
            _ = try s.addInst(&eb, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(bind.slot.alloc), .rhs = r } } });
            try s.entry.appendSlice(s.arena, eb.insts.items);
        } else if (v.init.len != 0 and bind == .array) {
            var eb: Block = .{ .parent = null, .unit = unit };
            try initLocalArray(s, &eb, v, bind.array);
            try s.entry.appendSlice(s.arena, eb.insts.items);
        }
    }
}

/// §6.8 "one identifier declares one item in a scope": a variable whose
/// name a variable, parameter or net declared first is E0362 (a port's
/// direction then its type is one item).
pub fn checkRedeclared(s: *Sema, unit: *const Unit, i: Inst.Index) Allocator.Error!void {
    const vir = unit.vir;
    const first = decl.canonical(vir, i);
    if (first == i) return;
    switch (vir.instructions.items(.tag)[@backingInt(first)]) {
        .variable, .param, .net => try s.failRule(.{ .note = "§6.8: one identifier declares one item in a scope — the earlier declaration is unreachable" }, .E0362, unit.file, i.toRef(), "`{s}`", .{vir.string(decl.nameOf(vir, i))}),
        else => {}, // else: a port's direction, or a formal
    }
}

/// §3.4.1/§4.7.2 a parameter declared in a named block or an analog
/// function: its default folded in the instance, in its declared type, bound
/// as a constant (no model card reaches it). One that does not fold is no
/// binding (the read refuses it).
pub fn localParam(s: *Sema, unit: *Unit, i: Inst.Index) Allocator.Error!void {
    const vir = unit.vir;
    // A paramset's own parameter is already its card row (param.zig).
    const first = decl.canonical(vir, i);
    if (unit.binds.contains(first)) return;
    const p = decl.payloadOf(vir, Inst.Param, i);
    // A block's own `parameter` is a card row after the module's (the old
    // side's); a `localparam`, or one of an analog function, is a constant.
    if (p.flags.kind == .parameter and !p.flags.local and s.inlining.items.len == 0 and s.gen_path.len == 0) {
        const param = @import("param.zig");
        // §3.4 the default converts to the declared type (`real p2 = p1`).
        const value: InternPool.Index = if (try decl.foldBody(s, unit, p.value)) |c| try decl.intern(s, switch (p.flags.storage) {
            .real, .realtime => .{ .real = c.asReal() },
            .integer, .time => if (c.asIntExact()) |n| .{ .int = n } else c,
            .none, .reg, .string => c,
        }) else .undef;
        const row = try param.addRow(s, unit, vir.string(p.name), p, param.declaredType(p), value, i.toRef());
        try unit.binds.put(s.arena, first, .{ .param = row });
        try param.checkRange(s, unit, i, p, value);
        // §3.4 a default that reads a parameter re-derives from it when the
        // card names no value, as a module-level root row does (param.zig);
        // in a child too, since no override reaches a block's parameter
        // (§5.3.2), so its own default is its value in every instance.
        try @import("derive.zig").expression(s, unit, row, p.value);
        return;
    }
    // The fold sees an enclosing generate loop's genvar (`foldRef`).
    const body = vir.body(p.value);
    if (body.len == 0) return;
    const c = (try decl.foldRef(s, unit, body[body.len - 1].toRef())) orelse return;
    const typed: @import("eval.zig").Const = switch (p.flags.storage) {
        .real, .realtime => .{ .real = c.asReal() },
        .integer, .time => .{ .int = c.asIntExact() orelse return },
        .none, .reg, .string => c,
    };
    try unit.binds.put(s.arena, decl.canonical(vir, i), .{ .constant = try decl.intern(s, typed) });
}

/// A §5.10 held row named `name` for a variable's (or array's) slots.
/// `why`: `unit.held`'s reason, null for a hidden counter: prunable when
/// no digital process reads it (not `a2d`, `Device.Held`), event when an
/// `@(...)` body writes it.
pub fn addHeld(s: *Sema, name: []const u8, bind: Sema.Bind, init: InternPool.Index, why: ?held.Why) Allocator.Error!void {
    const slots: []const Air.Inst.Index, const len: u32 = switch (bind) {
        .slot => |x| .{ &.{x.alloc}, 1 },
        .array => |a| .{ a.slots, a.len },
        else => return,
    };
    if (slots.len == 0) return;
    // `declareArray` mints the slots back to back, one buffer past
    // `Air.array_slots_max` (the row's `count` is the elements).
    assert(@backingInt(slots[slots.len - 1]) - @backingInt(slots[0]) == slots.len - 1);
    assert(slots.len == Air.arraySlots(len));
    try s.device.held.append(s.gpa, .{ .name = try s.zcu.intern_pool.getString(s.gpa, name), .slot = slots[0], .count = len, .init = init, .prunable = why != null and why.? != .a2d, .event = why == .event });
}

/// Whether array `a`, declared at `i` with an initializer, takes one: a
/// buffer array (`Air.arraySlots`) does not (E1015), as `false`.
pub fn bufferInit(s: *Sema, unit: *Unit, i: Inst.Index, a: ArrayBind) Allocator.Error!bool {
    if (a.slots.len == a.len) return true;
    try s.fail(.E1015, unit.file, i.toRef(), "an initializer of an array of {d} elements, past {d}", .{ a.len, Air.array_slots_max });
    return false;
}

/// §7.3.4 a held variable an explicit D2A event writes is no prunable row:
/// the card fixes `__d2a<k>`, so the analog block alone does not decide it
/// (C11). Applies to the row `addHeld` just appended.
pub fn keepHeld(s: *Sema) void {
    const p = s.device.held.items(.prunable);
    assert(p.len != 0);
    p[p.len - 1] = false;
}

/// §3.2 the folded `InternPool.Index` initializer of a held block-local
/// scalar variable (`.undef` when absent or non-constant).
pub fn heldInit(s: *Sema, unit: *Unit, v: Inst.Variable, ty: Sema.Type) Allocator.Error!InternPool.Index {
    if (v.init.len == 0) return .undef;
    const vir = unit.vir;
    const init = vir.body(v.init);
    assert(init.len != 0);
    const literal: ?[]const u8 = if (ty.eql(.integer_type)) try literalBytes(s, vir, init[init.len - 1].toRef(), 0) else null;
    const start: ?@import("eval.zig").Const = if (literal) |l| .{ .str = l } else try decl.foldBody(s, unit, v.init);
    return if (start) |k| try decl.intern(s, k) else .undef;
}

/// §3.2 assigns a non-held block-local scalar variable's declaration
/// initializer into `b` at the declaration point, lowering run-time
/// initializers (such as §4.6.4.6 `white_noise(...)`) in `b`.
pub fn initLocal(s: *Sema, b: *Block, v: Inst.Variable, slot: Sema.Slot) Allocator.Error!void {
    assert(v.init.len != 0);
    const vir = b.unit.vir;
    const init = vir.body(v.init);
    if (init.len == 0) return;
    const expr = @import("expr.zig");
    const literal: ?[]const u8 = if (slot.ty.eql(.integer_type)) try literalBytes(s, vir, init[init.len - 1].toRef(), 0) else null;
    const start: ?@import("eval.zig").Const = if (literal) |l| .{ .str = l } else if (readsBlockParam(b.unit, v.init)) null else try decl.foldBody(s, b.unit, v.init);
    const val: Sema.Value = if (start) |k| switch (k) {
        .int => .{ .ref = .fromIntern(try decl.intern(s, k)), .ty = .integer_type },
        .real => .{ .ref = .fromIntern(try decl.intern(s, k)), .ty = .real_type },
        .str => if (slot.ty.eql(.string_type))
            .{ .ref = .fromIntern(try decl.intern(s, k)), .ty = .string_type }
        else
            .{ .ref = .fromIntern(try decl.intern(s, .{ .int = @import("std_kernels").fold.strToInt(k.str, if (v.flags.storage == .integer) 32 else 64) })), .ty = .integer_type },
    } else try expr.lower(s, b, init[init.len - 1].toRef());
    var r = try expr.coerce(s, b, val, slot.ty);
    if (b.nodiff and slot.ty.eql(.real_type)) r = try expr.unOp(s, b, .dstop, r);
    _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(slot.alloc), .rhs = r } } });
}

/// Whether `init` reads a named block's `parameter`: a card row (its
/// value is the card's, not the default a fold would take).
fn readsBlockParam(unit: *const Unit, init: vams.Vir.Body) bool {
    const vir = unit.vir;
    for (vir.body(init)) |i| {
        if (vir.instructions.items(.tag)[@backingInt(i)] != .decl_ref) continue;
        const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl);
        if (vir.instructions.items(.tag)[@backingInt(d)] != .param) continue;
        const bind = unit.binds.get(d) orelse continue;
        if (bind != .param) continue;
        const top = for ([_]vams.Vir.Body{ unit.module.params, unit.module.body }) |body| {
            if (std.mem.findScalar(Inst.Index, vir.body(body), d) != null) break true;
        } else false;
        if (!top) return true;
    }
    return false;
}

/// §3.2.2/§3.4.4 a non-held array's `'{...}` initializer (nested, for a
/// multi-dimensional array) into `b`: one store per element, redone every
/// time `b` runs, exactly as a scalar's initializer.
pub fn initLocalArray(s: *Sema, b: *Block, v: Inst.Variable, a: ArrayBind) Allocator.Error!void {
    assert(v.init.len != 0);
    const vir = b.unit.vir;
    const expr = @import("expr.zig");
    var elems: std.ArrayList(Inst.Ref) = .empty;
    const init = vir.body(v.init);
    if (init.len != 0) try flattenPattern(s, b.unit, init[init.len - 1].toRef(), &elems, 0);
    // ponytail: a shape mismatch (the parser/elaborator's to refuse, not
    // Sema's) drops the initializer rather than mis-assigning.
    if (elems.items.len != a.slots.len) return;
    for (elems.items, a.slots) |el, slot| {
        const val = try expr.lower(s, b, el);
        const r = try expr.coerce(s, b, val, a.ty);
        _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(slot), .rhs = r } } });
    }
}

// ---- private ----

/// Flattens a §3.4.4 assignment pattern `'{...}` (nested, for a
/// multi-dimensional array) into its leaf element refs, in the same
/// declaration order `array.zig`'s own flat index uses (the first-declared
/// bound of each dimension is element 0), so `out[k]` is `arr.slots[k]`'s
/// initializer. A non-pattern `r` is one leaf. Bounded like every other
/// Vir walk here (`depth_max`-class recursion on input-controlled nesting).
fn flattenPattern(s: *Sema, unit: *Unit, r: Inst.Ref, out: *std.ArrayList(Inst.Ref), depth: u32) Allocator.Error!void {
    const vir = unit.vir;
    if (depth > 64) return;
    const i = r.toIndex() orelse return out.append(s.arena, r);
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        // A.8.1 inside a pattern `{a, b}` groups and `{n{...}}` replicates.
        .pattern, .concat => for (vir.list(Inst.Ref, decl.payloadOf(vir, Inst.Refs, i))) |el| try flattenPattern(s, unit, el, out, depth + 1),
        .pattern_repl, .replicate => {
            const x = decl.payloadOf(vir, Inst.Bin, i);
            const n = if (try decl.foldRef(s, unit, x.lhs)) |c| c.asIntExact() orelse 0 else 0;
            const start = out.items.len;
            try flattenPattern(s, unit, x.rhs, out, depth + 1);
            const one = try s.arena.dupe(Inst.Ref, out.items[start..]);
            out.shrinkRetainingCapacity(start);
            for (0..@intCast(@max(n, 0))) |_| try out.appendSlice(s.arena, one);
        },
        else => try out.append(s.arena, r), // else: every other instruction takes the general case
    }
}

/// A held array's `'{...}` initializer as the flat `.aggregate`
/// `state.zig`'s `writeInit` indexes by `agg.elems[k]`: `want` elements
/// (the array's own slot count), each folded (`.undef` when it does not).
/// `.undef` for an empty body or a shape `want` does not match, same as no
/// initializer at all.
pub fn arrayPatternInit(s: *Sema, unit: *Unit, init: vams.Vir.Body, want: usize) Allocator.Error!InternPool.Index {
    const vir = unit.vir;
    const body = vir.body(init);
    if (body.len == 0) return .undef;
    var refs: std.ArrayList(Inst.Ref) = .empty;
    try flattenPattern(s, unit, body[body.len - 1].toRef(), &refs, 0);
    if (refs.items.len != want) return .undef;
    const elems = try s.arena.alloc(InternPool.Index, refs.items.len);
    for (refs.items, elems) |r, *e| e.* = if (try decl.foldRef(s, unit, r)) |c| try decl.intern(s, c) else .undef;
    const agg = try s.zcu.intern_pool.get(s.gpa, .{ .aggregate = .{ .ty = .none, .elems = elems } });
    assert(agg != .none);
    return agg;
}

/// The bytes of `r` when it is a string literal or a concatenation of
/// them (the old `strLitBytes`), `""` as one zero byte; else null.
fn literalBytes(s: *Sema, vir: *const vams.Vir, r: Inst.Ref, depth: u32) Allocator.Error!?[]const u8 {
    const i = r.toIndex() orelse return null;
    if (depth > 64) return null;
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .str => {
            const x = vir.instructions.items(.data)[@backingInt(i)].str;
            return if (x.len == 0) "\x00" else vir.string_bytes[@backingInt(x.start)..][0..x.len];
        },
        .concat => {
            var out: std.ArrayList(u8) = .empty;
            for (vir.list(Inst.Ref, decl.payloadOf(vir, Inst.Refs, i))) |el| try out.appendSlice(s.arena, (try literalBytes(s, vir, el, depth + 1)) orelse return null);
            return out.items;
        },
        else => return null, // else: not a literal, so no compile-time bytes
    }
}

/// The position of the last `vera_scratch` spec among `attrs` (the one
/// `attr.scratch` reads), for E0537's place.
fn scratchSpec(vir: *const vams.Vir, attrs: vams.Vir.List(Inst.Attr)) u32 {
    var at: u32 = 0;
    for (vir.list(Inst.Attr, attrs), 0..) |a, k| if (std.mem.eql(u8, vir.string(a.name), "vera_scratch")) {
        at = @intCast(k);
    };
    return at;
}
