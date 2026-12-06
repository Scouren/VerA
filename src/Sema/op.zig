//! §4.5 analog operators in expression position (the old
//! `analog/analog_op.zig`): a `call_sys` of a Table 4-19 operator in, its
//! value out. `ddt` and `idt` each mint an operator unknown (`ddt$k`,
//! `idt$k`, §4.5.2 "new equations and new unknowns") whose row is a flow
//! contribution on it (the old `stampOpRow`: `ddt(x)` is the unknown `v`
//! with `q = -x`, `idt(x)` the unknown with `f = -x`, or `v - ic` at the
//! static point when an initial condition is given); the others are a
//! `call` of their real operands, a coefficient vector as its length and
//! its elements (a §4.5.11/§4.5.12 filter planned as a cascade,
//! `filter.zig`). An operator that keeps state (all but `ddx`, `limexp`)
//! under a condition that changes during the analysis is E0514.
//! Cites: VAMS-2023 §4.5, §4.5.1, §4.5.2, §4.5.3, §4.5.4, §4.5.13,
//! §4.5.14, Table 4-19, Table 4-20.
//!
//! Contents:
//! - `pub fn lower(s: *Sema, b: *Block, tag: SysFn.Tag, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!Value`
//! - `pub fn noise(s: *Sema, b: *Block, tag: SysFn.Tag, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!Value`
//! - `pub fn vectorArg(s: *Sema, b: *Block, r: Inst.Ref, out: *std.ArrayList(Ref)) Allocator.Error!bool`
//! - `pub fn checkPlace(s: *Sema, b: *Block, tag: SysFn.Tag, src: Inst.Ref) Allocator.Error!bool`
//! - `pub fn isStatic(s: *const Sema, r: Air.Inst.Ref, depth: u32) bool`, `pub fn isParamStatic`
//! - `pub fn ddtOfCharge(s: *Sema, b: *Block, q: Ref, abstol: f64) Allocator.Error!Ref`
//! - `pub fn siteLte(s: *Sema, b: *Block, src: Inst.Ref) Allocator.Error!bool`
//! - `pub fn lteOf(s: *Sema, b: *Block, attrs: Vir.List(Inst.Attr), src: Inst.Ref) Allocator.Error!?bool`
//! - `pub fn interp(s: *Sema, b: *Block, attrs: Vir.List(Inst.Attr), src: Inst.Ref) Allocator.Error!?bool`
//! - `pub fn abstolArg(s: *Sema, b: *Block, tag: SysFn.Tag, a: Inst.Ref) Allocator.Error!?Air.Inst.Ref`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const InternPool = @import("intern_pool");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const expr = @import("expr.zig");
const contrib = @import("contrib.zig");
const access = @import("access.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const SysFn = vams.SysFn;
const Device = Air.Device;
const Node = Device.Node;
const Block = Sema.Block;
const Value = Sema.Value;
const Ref = Air.Inst.Ref;

/// An analog operator call read as a value.
pub fn lower(s: *Sema, b: *Block, tag: SysFn.Tag, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!Value {
    const file = b.unit.file;
    if (!try checkPlace(s, b, tag, src)) return expr.poison;
    // VerA's `vera_timepoint` (§2.9): an operator with history advances
    // per accepted step and reads its input every iterate.
    if (tag != .ddx and tag != .limexp and try @import("timepoint.zig").refuse(s, b, src, try std.fmt.allocPrint(s.arena, "the analog operator `{t}` (§4.5)", .{tag}))) return expr.poison;
    if (tag == .ddx) return ddx(s, b, args, src);
    const min: usize = switch (tag) {
        .absdelay => 2,
        .laplace_zd, .laplace_zp, .laplace_nd, .laplace_np => 3,
        .zi_zd, .zi_zp, .zi_nd, .zi_np => 4,
        else => 1, // else: ddt, idt, idtmod, transition, slew, last_crossing, limexp
    };
    if (args.len < min) {
        try s.fail(.E0505, file, src, "`{t}()` needs {d} argument(s), got {d}", .{ tag, min, args.len });
        return expr.poison;
    }
    try checkBounds(s, b, tag, args, src);
    const coef = switch (tag) {
        .laplace_zd, .laplace_zp, .laplace_nd, .laplace_np, .zi_zd, .zi_zp, .zi_nd, .zi_np => true,
        else => false, // else: no coefficient vector
    };
    var vals: std.ArrayList(Ref) = .empty;
    for (args, 0..) |a, k| {
        if (a == .none) {
            // §4.5.11 "The zeros argument may be represented as a null argument".
            if (k == 1 and (tag == .laplace_zp or tag == .laplace_zd or tag == .zi_zp or tag == .zi_zd)) {
                try vals.append(s.arena, .fromIntern(.zero));
                continue;
            }
            try s.fail(.E0505, file, src, "`{t}()`", .{tag});
            return expr.poison;
        }
        if (coef and (k == 1 or k == 2)) {
            // A.8.2 a coefficient is an array, a part of one or an
            // assignment pattern (E0572).
            const vtag = b.unit.vir.instructions.items(.tag)[@backingInt(a.toIndex() orelse return refuseScalar(s, b, tag, k, src))];
            if (vtag == .concat or vtag == .replicate) {
                try s.fail(.E0572, file, a, "`{t}()` argument {d} is a concatenation `{{...}}`: write the assignment pattern `'{{...}}`", .{ tag, k + 1 });
                return expr.poison;
            }
            if (try vectorArg(s, b, a, &vals)) continue;
            switch (vtag) {
                .elem, .slice, .slice_up, .slice_down => {},
                else => return refuseScalar(s, b, tag, k, a), // else: any other instruction is refused here
            }
        }
        if (abstolSlot(tag) == k) {
            try vals.append(s.arena, (try abstolArg(s, b, tag, a)) orelse return expr.poison);
            continue;
        }
        const v = try expr.lower(s, b, a);
        try vals.append(s.arena, if (v.ty.eql(.string_type)) v.ref else try expr.coerce(s, b, v, .real_type));
    }
    // §4.5.11/§4.5.12 the cascade's sections (`filter.zig`).
    if (coef) return .{ .ref = try expr.call(s, b, @backingInt(tag), .real_type, try @import("filter.zig").plan(s, tag, vals.items)), .ty = .real_type };
    switch (tag) {
        .ddt => return .{ .ref = try ddt(s, b, vals.items, src), .ty = .real_type },
        .idt => return .{ .ref = try idt(s, b, vals.items, src), .ty = .real_type },
        .transition => {
            try defaultTransition(s, b, src, &vals);
            return .{ .ref = try expr.call(s, b, @backingInt(tag), .real_type, vals.items), .ty = .real_type };
        },
        // VerA's `vera_interp` (§2.9), innermost wins: the call's own
        // spec, then the nearest statement's; quadratic is a last operand
        // of integer 1 (td and maxdelay are real), linear the call as written.
        .absdelay => {
            const own = try interp(s, b, b.unit.vir.callAttrs(src.toIndex().?), src);
            if (own orelse b.interp orelse false) {
                const n = vals.items.len;
                try vals.append(s.arena, .fromIntern(.one));
                assert(n >= 2 and vals.items.len == n + 1);
            }
            return .{ .ref = try expr.call(s, b, @backingInt(tag), .real_type, vals.items), .ty = .real_type };
        },
        else => return .{ .ref = try expr.call(s, b, @backingInt(tag), .real_type, vals.items), .ty = .real_type }, // else: every other system function takes the general case
    }
}

fn refuseScalar(s: *Sema, b: *Block, tag: SysFn.Tag, k: usize, src: Inst.Ref) Allocator.Error!Value {
    try s.fail(.E0572, b.unit.file, src, "`{t}()` argument {d} is a scalar", .{ tag, k + 1 });
    return expr.poison;
}

/// VerA's `vera_interp` (§2.9) among `attrs`: true for 2 (quadratic), false
/// for 1 or no value (§4.5.7's linear), null when absent. The value picks
/// the device's kernel, so it folds without the card; a value that reads a
/// parameter, does not fold, or is not 1 or 2 is E0524 (and linear).
pub fn interp(s: *Sema, b: *Block, attrs: Vir.List(Inst.Attr), src: Inst.Ref) Allocator.Error!?bool {
    const vir = b.unit.vir;
    var out: ?bool = null;
    // The old caret: the attribute's name (`Part.attr`, by its position).
    for (vir.list(Inst.Attr, attrs), 0..) |a, k| if (std.mem.eql(u8, vir.string(a.name), "vera_interp")) {
        const at: @import("../Zcu.zig").Part = .{ .attr = @intCast(k) };
        out = false;
        if (a.value.len == 0) continue;
        if (@import("attr.zig").readsParam(vir, a.value)) {
            try s.failRule(.{ .part = at }, .E0524, b.unit.file, src, "the value depends on the model card", .{});
            continue;
        }
        const c = (try decl.foldBody(s, b.unit, a.value)) orelse {
            try s.failRule(.{ .part = at }, .E0524, b.unit.file, src, "", .{});
            continue;
        };
        const v = c.asReal();
        if (v != 1 and v != 2) {
            try s.failRule(.{ .part = at }, .E0524, b.unit.file, src, "", .{});
            continue;
        }
        out = v == 2;
    };
    assert(out == null or attrs.len != 0);
    return out;
}

/// A `ddt`/`idt`/`idtmod` abstol argument: §4.5 "a nature ... the abstol
/// of the nature is used" when it names one (no local of the name), else a
/// constant expression (E0515 for one that moves, Table 4-20).
pub fn abstolArg(s: *Sema, b: *Block, tag: SysFn.Tag, a: Inst.Ref) Allocator.Error!?Ref {
    const vir = b.unit.vir;
    if (a.toIndex()) |i| if (vir.instructions.items(.tag)[@backingInt(i)] == .str_ref) {
        const name = vir.string(vir.instructions.items(.data)[@backingInt(i)].str_tok.start);
        if (s.zcu.natures.contains(try s.zcu.intern_pool.getString(s.gpa, name))) {
            const tol = try @import("hier.zig").natureAttrOf(s, name, "abstol", 0);
            return .fromIntern(try decl.intern(s, .{ .real = if (tol) |t| t.asReal() else 0 }));
        }
    };
    const v = try expr.lower(s, b, a);
    if (v.ty.eql(.string_type)) return v.ref;
    if (!isStatic(s, v.ref, 0)) {
        try s.fail(.E0515, b.unit.file, a, "`{t}()` abstol is a constant expression argument (Table 4-20), and this one moves during the analysis", .{tag});
        return null;
    }
    return try expr.coerce(s, b, v, .real_type);
}

/// §4.6.3 `ac_stim` and the §4.6.4 noise sources: a `call` of their
/// operands (a table flattened `count, f0, p0, ...`, a label as its string),
/// recorded in `device.noise`. Its value is 0 outside a small-signal
/// analysis; the host reads the call.
pub fn noise(s: *Sema, b: *Block, tag: SysFn.Tag, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!Value {
    const file = b.unit.file;
    // VerA's `vera_timepoint` (§2.9): a source is a stamp, not a value.
    if (try @import("timepoint.zig").refuse(s, b, src, "a noise function (§4.6.4)")) return expr.poison;
    const vir = b.unit.vir;
    // A.8.2 brackets only trailing optional arguments: no empty slot.
    for (args) |a| if (a == .none) {
        try s.fail(.E0505, file, src, "`{t}()` (A.8.2 gives the small-signal functions no empty slot)", .{tag});
        return expr.poison;
    };
    const most: usize = if (tag == .ac_stim or tag == .flicker_noise) 3 else 2;
    if (args.len > most) {
        try s.fail(.E0506, file, src, "`{t}()` takes at most {d}, and this call passes {d}", .{ tag, most, args.len });
        return expr.poison;
    }
    // A.8.2 quotes `ac_stim`'s analysis name: a string literal.
    if (tag == .ac_stim and args.len != 0 and vir.instructions.items(.tag)[@backingInt(args[0].toIndex().?)] != .str) {
        try s.failArg(.E0521, file, src, args, 0, "", .{});
        return expr.poison;
    }
    // §4.6.4.2 `1/f^exp` has no default exponent.
    if (tag == .flicker_noise and args.len < 2) {
        try s.fail(.E0522, file, src, "got {d} argument(s)", .{args.len});
        return expr.poison;
    }
    // Syntax 4-4: the optional last argument is the source's label.
    const label_at: ?usize = switch (tag) {
        .white_noise, .noise_table, .noise_table_log => 1,
        .flicker_noise => 2,
        else => null, // else: ac_stim's arguments are values
    };
    var label: InternPool.String = .empty;
    if (label_at) |k| if (k < args.len) {
        const c = try decl.foldRef(s, b.unit, args[k]);
        if (c == null or c.? != .str) {
            try s.failArg(.E0573, file, src, args, k, "`{t}()` argument {d} is its label", .{ tag, k + 1 });
            return expr.poison;
        }
        label = try s.zcu.intern_pool.getString(s.gpa, c.?.str);
    };
    const table = tag == .noise_table or tag == .noise_table_log;
    var vals: std.ArrayList(Ref) = .empty;
    for (args, 0..) |a, k| {
        if (table and k == 0) {
            // §4.6.4.3 a file of frequency/power pairs, read at compile time.
            if (try decl.foldRef(s, b.unit, a)) |c| if (c == .str) {
                const pairs = (try @import("table.zig").noiseFile(s, b, c.str, src)) orelse return expr.poison;
                try vals.append(s.arena, .fromIntern(try decl.intern(s, .{ .int = @intCast(pairs.len) })));
                for (pairs) |x| try vals.append(s.arena, .fromIntern(try decl.intern(s, .{ .real = x })));
                continue;
            };
            if (try vectorArg(s, b, a, &vals)) continue;
        }
        const v = try expr.lower(s, b, a);
        try vals.append(s.arena, if (v.ty.eql(.string_type)) v.ref else try expr.coerce(s, b, v, .real_type));
    }
    const r = try expr.call(s, b, @backingInt(tag), .real_type, vals.items);
    try s.device.noise.append(s.gpa, .{
        .kind = switch (tag) {
            .white_noise => .thermal,
            .flicker_noise => .flicker,
            .noise_table => .table,
            .noise_table_log => .table_log,
            .ac_stim => .ac_stim,
            else => unreachable, // else: the caller routes the small-signal sources here
        },
        .call = r.toIndex().?,
        .name = label,
    });
    // §6.3.6 a noise contribution's power is multiplied by $mfactor on a
    // flow (whose `<+` multiplies the amplitude by it) and divided by it on
    // a potential: the amplitude over sqrt($mfactor). `ac_stim` is no noise.
    const m = try @import("mfactor.zig").mfactorRef(s, b, b.unit);
    const m_one = if (expr.constOf(s, m)) |c| c.asReal() == 1 else false;
    if (tag == .ac_stim or m_one) return .{ .ref = r, .ty = .real_type };
    const root = try expr.binOp(s, b, .pow, m, .fromIntern(try decl.intern(s, .{ .real = 0.5 })));
    return .{ .ref = try expr.binOp(s, b, .fdiv, r, root), .ty = .real_type };
}

/// §5.8.1: an operator with state may not stand under a condition that
/// changes during the analysis (E0514); none in a function (E0422).
pub fn checkPlace(s: *Sema, b: *Block, tag: SysFn.Tag, src: Inst.Ref) Allocator.Error!bool {
    const historyless = tag == .ddx or tag == .limexp;
    if (b.restricted()) |ctx| {
        try s.fail(.E0422, b.unit.file, src, "not allowed in {s}", .{ctx});
        return false;
    }
    if (b.runtime != 0 and !historyless) try s.failRule(.{ .help = try std.fmt.allocPrint(s.arena, "hoist `{t}(...)` onto the spine and make only its USE conditional", .{tag}) }, .E0514, b.unit.file, src, "`{t}`", .{tag});
    return true;
}

/// Whether `r` keeps one value through the analysis: a constant, a
/// parameter, or an operation on such (the old `static.isStaticValue`).
pub fn isStatic(s: *const Sema, r: Ref, depth: u32) bool {
    return staticOf(s, r, depth, true);
}

/// `isStatic` without §4.6.1's `analysis()` and §9.19's queries: a value of
/// constants and parameters only, which elaboration folds.
pub fn isParamStatic(s: *const Sema, r: Ref, depth: u32) bool {
    return staticOf(s, r, depth, false);
}

/// The calls whose value is fixed for the analysis (the old
/// `analog/static.zig` `static_calls`).
const static_calls: std.EnumSet(SysFn.Tag) = .initMany(&.{ .analysis, .@"$param_given", .@"$port_connected", .@"$temperature", .@"$vt", .@"$mfactor", .@"$xposition", .@"$yposition", .@"$angle", .@"$hflip", .@"$vflip" });

fn staticOf(s: *const Sema, r: Ref, depth: u32, comptime queries: bool) bool {
    if (r.toInterned() != null) return true;
    const i = r.toIndex() orelse return true;
    if (depth > expr.depth_max) return false;
    const data = s.air.instructions.items(.data)[@backingInt(i)];
    const tag = s.air.instructions.items(.tag)[@backingInt(i)];
    return switch (tag) {
        .arg => true,
        .load => s.static_loads.contains(i),
        .block => if (s.static_blocks.get(i)) |param_static| queries or param_static else false,
        // An element read at a run-time index is not static (its `select`
        // chain's loads never were in `static_loads`).
        .probe, .alloc, .path_prev, .path_acc, .anew, .fload, .iload, .store, .eload, .eassign => false,
        .call => blk: {
            if (!queries) break :blk false;
            const x = s.air.extra.items[data.ty_pl.payload];
            if (x > std.math.maxInt(@typeInfo(SysFn.Tag).@"enum".tag_type)) break :blk false;
            break :blk static_calls.contains(@fromBackingInt(@as(@typeInfo(SysFn.Tag).@"enum".tag_type, @intCast(x))));
        },
        .select => blk: {
            const bin = s.air.extra.items[data.pl_op.payload..][0..2];
            break :blk staticOf(s, data.pl_op.operand, depth + 1, queries) and staticOf(s, @fromBackingInt(bin[0]), depth + 1, queries) and staticOf(s, @fromBackingInt(bin[1]), depth + 1, queries);
        },
        else => switch (Air.tag_info.getPtrConst(tag).class) { // else: every other Air instruction takes the general case
            .un_op => staticOf(s, data.un_op, depth + 1, queries),
            .bin_op => staticOf(s, data.bin_op.lhs, depth + 1, queries) and staticOf(s, data.bin_op.rhs, depth + 1, queries),
            .pl_op, .ty_pl, .ty, .ty_index, .br, .repeat => false,
        },
    };
}

/// A coefficient vector (`'{a, b}`, `{a, b}`, or a §3.2.2 array's name):
/// its length, then each element as a real. False for any other argument.
pub fn vectorArg(s: *Sema, b: *Block, r: Inst.Ref, out: *std.ArrayList(Ref)) Allocator.Error!bool {
    const i = r.toIndex() orelse return false;
    const vir = b.unit.vir;
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .pattern, .concat => {
            const elems = vir.list(Inst.Ref, decl.payloadOf(vir, Inst.Refs, i));
            try out.append(s.arena, .fromIntern(try decl.intern(s, .{ .int = @intCast(elems.len) })));
            for (elems) |e| try out.append(s.arena, try expr.coerce(s, b, try expr.lower(s, b, e), .real_type));
            return true;
        },
        .decl_ref => {
            const bind = b.unit.binds.get(decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl)) orelse return false;
            if (bind != .array) return false;
            const arr = bind.array;
            // ponytail: a buffer array (`Air.arraySlots`) is no argument list.
            if (arr.slots.len != arr.len) return false;
            try out.append(s.arena, .fromIntern(try decl.intern(s, .{ .int = @intCast(arr.slots.len) })));
            for (arr.slots) |slot| {
                const v = try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = .fromIndex(slot) } });
                if (s.static_slots.contains(slot)) try s.static_loads.put(s.arena, v.toIndex().?, {});
                try out.append(s.arena, try expr.coerce(s, b, .{ .ref = v, .ty = arr.ty }, .real_type));
            }
            return true;
        },
        // §3.2.2 a constant part-select of an array (E0310 out of range).
        .slice, .slice_up, .slice_down, .elem => {
            const agg = @import("aggregate.zig");
            const before = s.zcu.failed.len;
            const c = (try agg.cellsOf(s, b, r, r)) orelse {
                // After E0310 the slot is taken, with no elements.
                if (s.zcu.failed.len == before) return false;
                try out.append(s.arena, .fromIntern(.zero));
                return true;
            };
            try out.append(s.arena, .fromIntern(try decl.intern(s, .{ .int = @intCast(c.count) })));
            for (0..c.count) |k| try out.append(s.arena, try expr.coerce(s, b, .{ .ref = try agg.loadCell(s, b, c, @intCast(k)), .ty = c.ty }, .real_type));
            return true;
        },
        else => return false, // else: no vector
    }
}

// ---- private ----

/// The argument position of `tag`'s abstol (Table 4-20), or null.
fn abstolSlot(tag: SysFn.Tag) ?usize {
    return switch (tag) {
        .ddt => 1,
        .idt => 3,
        .idtmod => 4,
        else => null, // else: no abstol argument
    };
}

/// §4.5.14 `ddx(f, V(n))` / `ddx(f, I(br))`: a `ddx` call of `f` and the
/// unknown's row, negated when the access spells the pair reversed; 0 when
/// the flow it names was never read (f cannot depend on it).
fn ddx(s: *Sema, b: *Block, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!Value {
    const f = try expr.coerce(s, b, try expr.lower(s, b, args[0]), .real_type);
    const acall = (try access.accessCall(s, b.unit, args[1])) orelse {
        // At the call, as the old `analog_op.zig` points: the argument is
        // what is missing, not a place.
        try s.fail(.E0504, b.unit.file, src, "", .{});
        return expr.poison;
    };
    const t = (try access.target(s, b, acall.name, acall.args, src)) orelse return expr.poison;
    // §4.5.14: the potential of a scalar net or the flow through a branch;
    // `V(p, n)` is two unknowns.
    if (t.access == .potential and t.lo != .ground) {
        try s.fail(.E0504, b.unit.file, args[1], "a potential across two nets is not one unknown", .{});
        return expr.poison;
    }
    const u: Node.Index = switch (t.access) {
        .potential => t.hi,
        .flow => s.flow_rows.get(.{ t.hi, t.lo }) orelse return .{ .ref = .fromIntern(.zero_real), .ty = .real_type },
    };
    const d = try expr.call(s, b, @backingInt(SysFn.Tag.ddx), .real_type, &.{ f, .fromIntern(try decl.intern(s, .{ .int = @backingInt(u) })) });
    return .{ .ref = if (t.neg) try expr.unOp(s, b, .fneg, d) else d, .ty = .real_type };
}

/// §4.5.3 `ddt(x[, abstol])` outside a contribution's linear spine.
fn ddt(s: *Sema, b: *Block, vals: []const Ref, src: Inst.Ref) Allocator.Error!Ref {
    const x = vals[0];
    const n = try opNode(s, b, "ddt", if (vals.len > 1) vals[1] else null);
    const v = try access.probe(s, n);
    try stampOpRow(s, b, n, v, x, true, try siteLte(s, b, src));
    return v;
}

/// §5.6.1.2 a retained reactive half read back as a flow: charge `q`
/// differentiated by a `ddt` of its own on an operator unknown whose
/// tolerance is `abstol`, its site out of the truncation check (the
/// charge's own sites carry it; the old `opDdt(..., false)`).
pub fn ddtOfCharge(s: *Sema, b: *Block, q: Ref, abstol: f64) Allocator.Error!Ref {
    const n = try opNode(s, b, "ddt", .fromIntern(try decl.intern(s, .{ .real = abstol })));
    const v = try access.probe(s, n);
    try stampOpRow(s, b, n, v, q, true, false);
    return v;
}

/// §4.5.4 `idt(x[, ic[, assert[, abstol]]])`.
fn idt(s: *Sema, b: *Block, vals: []const Ref, src: Inst.Ref) Allocator.Error!Ref {
    const x = vals[0];
    const n = try opNode(s, b, "idt", if (vals.len > 3) vals[3] else null);
    const v = try access.probe(s, n);
    const ic: ?Ref = if (vals.len > 1) vals[1] else if (!readsUnknown(s, x, 0)) .fromIntern(.zero_real) else null;
    const hold: ?Ref = if (vals.len > 2) try expr.binOp(s, b, .fne, vals[2], .fromIntern(.zero_real)) else null;
    var f = try expr.unOp(s, b, .fneg, x);
    if (hold) |h| f = try select(s, b, h, .fromIntern(.zero_real), f);
    if (ic) |c| f = try select(s, b, try expr.call(s, b, @backingInt(SysFn.Tag.@"op$static"), .integer_type, &.{}), try expr.binOp(s, b, .fsub, v, c), f);
    try stampOpRow(s, b, n, f, v, false, try siteLte(s, b, src));
    if (hold != null) return expr.call(s, b, @backingInt(SysFn.Tag.@"idt$hold"), .real_type, &.{ v, ic.?, vals[2] });
    return v;
}

fn select(s: *Sema, b: *Block, c: Ref, x: Ref, y: Ref) Allocator.Error!Ref {
    const at = try s.air.addExtra(s.gpa, Air.Bin{ .lhs = x, .rhs = y });
    return s.addInst(b, .{ .tag = .select, .data = .{ .pl_op = .{ .operand = c, .payload = at } } });
}

/// §10.3 `default_transition` "shall be used for the rise_time and
/// fall_time ... of transition filters which do not have them specified":
/// under the directive in force at the call ("the directive which
/// immediately precedes the transition filter", `Vir.transitionDefault`),
/// an absent
/// or zero rise time is the directive's value, and an absent or zero fall
/// time the rise time (§4.5.8 "If only a positive rise_time value is
/// specified, the simulator uses it for both"); a time known only at run
/// time is tested where it runs (the old device's `transitionTimes`).
/// Without the directive the call keeps what the source wrote.
fn defaultTransition(s: *Sema, b: *Block, src: Inst.Ref, vals: *std.ArrayList(Ref)) Allocator.Error!void {
    const at = b.unit.vir.transitionDefault(src.toIndex() orelse return) orelse return;
    const dflt: Ref = .fromIntern(try decl.intern(s, .{ .real = at }));
    while (vals.items.len < 4) try vals.append(s.arena, .fromIntern(.zero_real));
    vals.items[2] = try orWhenZero(s, b, vals.items[2], dflt);
    vals.items[3] = try orWhenZero(s, b, vals.items[3], vals.items[2]);
}

/// `x`, or `y` where `x` is zero.
fn orWhenZero(s: *Sema, b: *Block, x: Ref, y: Ref) Allocator.Error!Ref {
    if (expr.constOf(s, x)) |c| return if (c.asReal() == 0) y else x;
    return select(s, b, try expr.binOp(s, b, .fne, x, .fromIntern(.zero_real)), x, y);
}

/// A §4.5.2 operator unknown, `<op>$<k>`, its tolerance the call's abstol
/// argument (`abstolArg`'s constant), else the 1e-6 of an undisciplined net.
fn opNode(s: *Sema, b: *const Block, op: []const u8, abstol: ?Ref) Allocator.Error!Node.Index {
    const ip = &s.zcu.intern_pool;
    const row: Node.Index = @fromBackingInt(@intCast(s.device.nodes.len));
    const name = try std.fmt.allocPrint(s.arena, "{s}${d}", .{ op, s.op_states });
    s.op_states += 1;
    const tol: f64 = if (abstol) |a| if (expr.constOf(s, a)) |c| switch (c) {
        .str => 1e-6, // a string argument names no tolerance
        else => c.asReal(), // else: every other instruction takes the general case
    } else 1e-6 else 1e-6;
    try s.device.nodes.append(s.gpa, .{ .name = try ip.getString(s.gpa, name), .kind = .op_state, .of = .none, .discipline = .empty, .instance = decl.rowInstance(b.unit.instance), .abstol = tol });
    return row;
}

/// Whether the charge site of operator call `src` joins the host's
/// local-truncation-error check: VerA's `vera_lte` on the call, else on the
/// nearest enclosing statement (`Block.lte`), else true.
pub fn siteLte(s: *Sema, b: *Block, src: Inst.Ref) Allocator.Error!bool {
    const call = src.toIndex() orelse return b.lte orelse true;
    return (try lteOf(s, b, b.unit.vir.callAttrs(call), src)) orelse b.lte orelse true;
}

/// VerA's `vera_lte` among `attrs`: no value is true, else the folded
/// value's truth; null when absent. A value that does not fold is E0523.
pub fn lteOf(s: *Sema, b: *Block, attrs: Vir.List(Inst.Attr), src: Inst.Ref) Allocator.Error!?bool {
    const vir = b.unit.vir;
    var out: ?bool = null;
    for (vir.list(Inst.Attr, attrs)) |a| if (std.mem.eql(u8, vir.string(a.name), "vera_lte")) {
        out = true;
        if (a.value.len == 0) continue;
        const c = (try decl.foldBody(s, b.unit, a.value)) orelse {
            try s.fail(.E0523, b.unit.file, src, "", .{});
            continue;
        };
        out = c.isTrue();
    };
    return out;
}

/// The old `reactive.stampOpRow`: the operator unknown's own row, a flow
/// contribution on (`n`, ground) whose resistive part is `f` (the unknown
/// itself before the operator runs) and whose charge is `q`.
fn stampOpRow(s: *Sema, b: *Block, n: Node.Index, f: Ref, q: Ref, q_neg: bool, lte: bool) Allocator.Error!void {
    // W0650's headline points at the operator call being lowered
    // (`expr.lower` sets `expr_src` for it): the old `idt`/`ddt` token.
    const row = try contrib.rowOf(s, b, .{ .access = .flow, .branch = .unnamed, .hi = n, .lo = .ground, .neg = false }, s.expr_src);
    const slots = s.device.contributions.get(@backingInt(row));
    // At entry: the unknown and the flag, so a row whose operator does not
    // run still pins it.
    try s.entry.append(s.arena, try s.air.addInst(s.gpa, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(slots.resist), .rhs = try access.probe(s, n) } } }));
    try s.entry.append(s.arena, try s.air.addInst(s.gpa, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(slots.wrote), .rhs = .fromIntern(.one_real) } } }));
    _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(slots.resist), .rhs = f } } });
    const react = if (q_neg) try expr.unOp(s, b, .fneg, q) else q;
    _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(slots.react), .rhs = react } } });
    try s.react_written.put(s.arena, row, {});
    const site = try decl.addAlloc(s, .real_type);
    _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(site), .rhs = q } } });
    try s.device.charge_sites.append(s.gpa, .{ .contrib = row, .sign = if (q_neg) -1.0 else 1.0, .slot = site, .lte = lte });
}

/// §4.5.5-§4.5.10 the control arguments' bounds, judged when they fold
/// (E0516): A.8.2 types them `analog_expression`, so one over parameters
/// may fold and one over the solve may not.
fn checkBounds(s: *Sema, b: *Block, tag: SysFn.Tag, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!void {
    const Bound = enum { positive, non_negative, negative };
    const Rule = struct { i: usize, arg: []const u8, want: Bound };
    const rules: []const Rule = switch (tag) {
        .idtmod => &.{.{ .i = 2, .arg = "modulus", .want = .positive }},
        .absdelay => &.{.{ .i = 1, .arg = "td", .want = .positive }},
        .transition => &.{
            .{ .i = 1, .arg = "td", .want = .non_negative },
            .{ .i = 2, .arg = "rise_time", .want = .non_negative },
            .{ .i = 3, .arg = "fall_time", .want = .non_negative },
            .{ .i = 4, .arg = "time_tol", .want = .non_negative },
        },
        // On the written arguments, before §4.5.9's default negates the first.
        .slew => &.{
            .{ .i = 1, .arg = "max_pos_slew_rate", .want = .positive },
            .{ .i = 2, .arg = "max_neg_slew_rate", .want = .negative },
        },
        else => &.{}, // else: no bounded control argument
    };
    for (rules) |r| {
        if (r.i >= args.len or args[r.i] == .none) continue;
        const c = (try decl.foldRef(s, b.unit, args[r.i])) orelse continue;
        if (c == .str) continue;
        const v = c.asReal();
        const holds = switch (r.want) {
            .positive => v > 0,
            .non_negative => v >= 0,
            .negative => v < 0,
        };
        const words = switch (r.want) {
            .positive => "positive",
            .non_negative => "non-negative",
            .negative => "negative",
        };
        if (!holds) try s.failArg(.E0516, b.unit.file, src, args, r.i, "`{t}()` argument `{s}` shall be {s}, got {d}", .{ tag, r.arg, words, v });
    }
    // §4.5.10 the direction indicator is +1, -1 or 0.
    if (tag == .last_crossing and args.len > 1 and args[1] != .none) if (try decl.foldRef(s, b.unit, args[1])) |c| {
        const v = c.asReal();
        if (c != .str and (v != @round(v) or @abs(v) > 1)) try s.failArg(.E0516, b.unit.file, src, args, 1, "`last_crossing()` direction indicator shall be +1, -1 or 0, got {d}", .{v});
    };
}

/// Whether `r` depends on a solver unknown or a path latch.
fn readsUnknown(s: *const Sema, r: Ref, depth: u32) bool {
    const i = r.toIndex() orelse return false;
    if (depth > expr.depth_max) return true;
    const data = s.air.instructions.items(.data)[@backingInt(i)];
    const tag = s.air.instructions.items(.tag)[@backingInt(i)];
    return switch (tag) {
        .probe, .path_prev, .path_acc, .load, .eload, .block, .anew, .fload, .iload, .store => true,
        .arg, .alloc => false,
        .call => blk: {
            const x = s.air.extra.items[data.ty_pl.payload..][0..2];
            for (s.air.extra.items[data.ty_pl.payload + 2 ..][0..x[1]]) |w| if (readsUnknown(s, @fromBackingInt(w), depth + 1)) break :blk true;
            break :blk false;
        },
        .select => blk: {
            const bin = s.air.extra.items[data.pl_op.payload..][0..2];
            break :blk readsUnknown(s, data.pl_op.operand, depth + 1) or readsUnknown(s, @fromBackingInt(bin[0]), depth + 1) or readsUnknown(s, @fromBackingInt(bin[1]), depth + 1);
        },
        else => switch (Air.tag_info.getPtrConst(tag).class) { // else: every other Air instruction takes the general case
            .un_op => readsUnknown(s, data.un_op, depth + 1),
            .bin_op => readsUnknown(s, data.bin_op.lhs, depth + 1) or readsUnknown(s, data.bin_op.rhs, depth + 1),
            .pl_op, .ty_pl, .ty, .ty_index, .br, .repeat => true,
        },
    };
}

/// `fail` at `why`'s part of `src`, or with no place when `src` is none.
fn failAt(s: *Sema, why: Sema.Why, code: vams.Diag.Code, file: @import("../Zcu.zig").File.Index, src: Inst.Ref, msg: []const u8) Allocator.Error!void {
    if (src == .none) return s.fail(code, file, src, "{s}", .{msg});
    try s.failRule(why, code, file, src, "{s}", .{msg});
}
