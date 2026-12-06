//! `Air.Device.Param.derive` (the old device's `derive`): each card row's
//! value as an expression over the rows before it, so a host that moves a
//! row its value reads recomputes it. A root row's is its default; a
//! child's, the expression that gives its value where it is written: the
//! parent's instance override (in the parent's scope), a paramset
//! statement (in the paramset's), a defparam's own right-hand side in the
//! writing instance's scope (§6.3.1, W12's `reDerive`), else the module's
//! own default. A row whose expression reads no row keeps its folded value.
//! Cites: VAMS-2023 §3.4, §6.3, §6.3.1, §6.3.2, §6.4.1.
//!
//! Contents:
//! - `pub fn expression(s: *Sema, unit: *Unit, row: Device.Param.Index, value: Vir.Body) Allocator.Error!void`
//! - `pub fn array(s: *Sema, unit: *Unit, rows: []const Device.Param.Index, value: Vir.Body) Allocator.Error!void`
//! - `pub fn child(s: *Sema, unit: *Unit) Allocator.Error!void`
//! - `pub fn isPure(s: *Sema, insts: []const Air.Inst.Index, depth: u32) bool`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const InternPool = @import("intern_pool");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const Zcu = @import("../Zcu.zig");
const decl = @import("decl.zig");
const walk = @import("walk.zig");
const expr = @import("expr.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const SysFn = vams.SysFn;
const Device = Air.Device;
const Unit = Sema.Unit;

/// Row `row`'s value as the expression `value` in `unit`'s scope (its rows
/// before it), `Param.derive`: its instructions at the end of the prologue; none for
/// a default over literals alone, or one the lowering cannot express (its
/// diagnostics are dropped: the folded default stands).
pub fn expression(s: *Sema, unit: *Unit, row: Device.Param.Index, value: Vir.Body) Allocator.Error!void {
    const vir = unit.vir;
    const insts = vir.body(value);
    if (insts.len == 0) return;
    const reads = for (insts) |i| switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .decl_ref, .str_ref, .call_sys, .call, .field => break true,
        else => {}, // else: a literal or an operator
    } else false;
    if (!reads) return;
    const failed = s.zcu.failed.len;
    var pb: Sema.Block = .{ .parent = null, .unit = unit };
    const v = try expr.lower(s, &pb, insts[insts.len - 1].toRef());
    const want = s.param_args.items[@backingInt(row)].ty;
    const coerced = try expr.coerce(s, &pb, v, want);
    // §3.2 a declared `integer` keeps 32 bits, as its folded default does
    // (the old `parameterValue`'s wrap32): `iadd` wraps to 32 bits.
    const r = if (s.int32_rows.contains(row)) try expr.binOp(s, &pb, .iadd, coerced, .fromIntern(.zero)) else coerced;
    // Codegen renders the expression alone: arguments, constants, pure
    // operations, a `block`/`cond_br`/`br` (§4.2.12's ternary, `&&`/`||`)
    // whose own bodies are pure, and a `$simparam` of a `host_params` name.
    const pure = isPure(s, pb.insts.items, 0);
    if (s.zcu.failed.len != failed or !pure or (v.ty.eql(.string_type)) != (want.eql(.string_type))) {
        s.zcu.failed.shrinkRetainingCapacity(failed);
        // §3.4.1 a default that neither folds nor derives (it reads a
        // run-time quantity, `$simparam("dt")`): the field is 0 for the host
        // to write, and said so (the old backend's W1050).
        const def = &s.device.params.items(.default)[@backingInt(row)];
        if (!want.eql(.string_type) and (def.* == InternPool.Index.undef or def.* == InternPool.Index.none)) {
            def.* = if (want.eql(.integer_type)) InternPool.Index.zero else InternPool.Index.zero_real;
            try s.fail(.W1050, unit.file, insts[insts.len - 1].toRef(), "`{s}`", .{s.zcu.intern_pool.stringToSlice(s.device.params.items(.name)[@backingInt(row)])});
        }
        return;
    }
    try s.prologue.appendSlice(s.arena, pb.insts.items);
    s.device.params.items(.derive)[@backingInt(row)] = r;
}

/// T38: `rows`' elements (declaration order, msb first: `Param.declareArray`'s
/// own), each as the matching element of the `.pattern` `value` ends in —
/// the same re-derive a scalar row gets (`expression`), so a host override
/// a row's own element reads still reaches it. §3.4.4's elements are
/// lowered whole, one after another in source order, so each one's own
/// instructions sit contiguously between the one before it and itself
/// (`elementBody`). Every row stays at its folded default when `value` is
/// not a pattern (every element unfolded), its element count disagrees
/// with `rows`' (a shape the parser already refused), or the element is a
/// §3.6.3.2 hole (`'{1.0, , 3.0}`, lowered as `.none`: nothing to re-derive).
pub fn array(s: *Sema, unit: *Unit, rows: []const Device.Param.Index, value: Vir.Body) Allocator.Error!void {
    const vir = unit.vir;
    const insts = vir.body(value);
    if (insts.len == 0) return;
    const last = insts[insts.len - 1];
    if (vir.instructions.items(.tag)[@backingInt(last)] != .pattern) return;
    const refs = vir.list(Inst.Ref, decl.payloadOf(vir, Inst.Refs, last));
    if (refs.len != rows.len) return;
    var start: u32 = 0;
    for (rows, refs) |row, r| {
        if (r == .none) continue; // a hole: no element written here to re-derive from.
        try expression(s, unit, row, elementBody(vir, value, &start, r));
    }
}

/// The derive of every row of child `unit` (and of its paramset's), after
/// every unit's rows exist.
pub fn child(s: *Sema, unit: *Unit) Allocator.Error!void {
    const zcu = s.zcu;
    const k = @backingInt(unit.instance);
    const parent = zcu.instances.items(.parent)[k];
    assert(parent != .none);
    const pu = for (s.units.items) |*u| {
        if (u.instance == parent) break u;
    } else return;
    const src = zcu.instances.items(.src)[k].toIndex() orelse return;
    if (pu.vir.instructions.items(.tag)[@backingInt(src)] != .instance) return;
    const args = pu.vir.list(Inst.Arg, decl.payloadOf(pu.vir, Inst.Instance, src).params);
    if (unit.paramset) |ps| {
        // The instance gives the paramset its values; its statements give
        // the module's.
        try scope(s, ps, psParams(s, ps), pu, args, unit);
        const body = psBody(ps);
        for (moduleParams(s, unit)) |p| {
            const row = rowOf(unit, p) orelse continue;
            const name = unit.vir.string(decl.payloadOf(unit.vir, Inst.Param, p).name);
            const over = for (ps.vir.body(body)) |o| {
                if (ps.vir.instructions.items(.tag)[@backingInt(o)] != .ps_override) continue;
                const x = decl.payloadOf(ps.vir, Inst.Override, o);
                if (std.mem.eql(u8, ps.vir.string(x.name), name)) break x.value;
            } else null;
            if (over) |v| try expression(s, ps, row, v) else try expression(s, unit, row, decl.payloadOf(unit.vir, Inst.Param, p).value);
        }
        return;
    }
    try scope(s, unit, moduleParams(s, unit), pu, args, unit);
}

/// W11: whether every instruction in `insts` is one `genTree` (the
/// standalone-expression renderer) can render: an `arg`, a `select`, a
/// pure operator, a `block`/`cond_br`/`br` whose nested bodies are
/// (recursively) pure, or a pure `$simparam` call. Reads `s.air`'s
/// extra array directly (the builder stage: `op.zig`'s `isStatic`,
/// `readsUnknown` read it the same way). Bounded like every expr.zig walk.
pub fn isPure(s: *Sema, insts: []const Air.Inst.Index, depth: u32) bool {
    if (depth > expr.depth_max) return false;
    for (insts) |i| {
        const idx = @backingInt(i);
        const tag = s.air.instructions.items(.tag)[idx];
        const data = s.air.instructions.items(.data)[idx];
        switch (tag) {
            .arg, .select, .br => {},
            .call => if (!isPureCall(s, data)) return false,
            .block => {
                const body_len = s.air.extra.items[data.ty_pl.payload];
                if (!isPure(s, bodyOf(s, data.ty_pl.payload + 1, body_len), depth + 1)) return false;
            },
            .cond_br => {
                const lens = s.air.extra.items[data.pl_op.payload..][0..2];
                const then_at = data.pl_op.payload + 2;
                if (!isPure(s, bodyOf(s, then_at, lens[0]), depth + 1)) return false;
                if (!isPure(s, bodyOf(s, then_at + lens[0], lens[1]), depth + 1)) return false;
            },
            .load, .assign, .eload, .eassign, .path_prev, .path_acc, .opt_barrier, .dstop, .store, .fload, .iload, .anew => return false,
            else => switch (Air.tag_info.getPtrConst(tag).class) { // else: every other Air instruction takes the general case
                .un_op, .bin_op => {},
                else => return false,
            },
        }
    }
    return true;
}

// ---- private ----

/// `value`'s slice from `start.*` up to and including `elem`'s own
/// instruction; advances `start.*` past it for the next element. Asserts
/// `elem` is a real instruction found at or after `start.*` (every array
/// element is one, §3.4.4; `Vir.Inst.Ref.toIndex` is null only for `.none`).
fn elementBody(vir: *const Vir, value: Vir.Body, start: *u32, elem: Inst.Ref) Vir.Body {
    const idx = elem.toIndex().?;
    const insts = vir.body(value);
    const at = std.mem.findScalarPos(Inst.Index, insts, start.*, idx).?;
    const out: Vir.Body = .{ .start = value.start + start.*, .len = @intCast(at - start.* + 1) };
    start.* = @intCast(at + 1);
    return out;
}

/// The rows of the declarations `params` of `target` (a module or a
/// paramset scope): a given override in the parent `pu`'s scope, else the
/// default in `target`'s; a defparam's target re-derives through its own
/// right-hand side instead (W12, `reDerive`).
fn scope(s: *Sema, target: *Unit, params: []const Inst.Index, pu: *Unit, args: []const Inst.Arg, owner: *Unit) Allocator.Error!void {
    const vir = target.vir;
    var ordered: usize = 0;
    const given = try s.arena.alloc(?Vir.Body, params.len);
    @memset(given, null);
    for (args) |a| {
        const at: ?usize = if (a.name == .empty) blk: {
            var n: usize = 0;
            for (params, 0..) |p, j| if (walk.isOverridable(vir, p)) {
                if (n == ordered) break :blk j;
                n += 1;
            };
            break :blk null;
        } else for (params, 0..) |p, j| {
            if (std.mem.eql(u8, vir.string(decl.payloadOf(vir, Inst.Param, p).name), pu.vir.string(a.name))) break j;
        } else null;
        if (a.name == .empty) ordered += 1;
        if (at) |j| if (a.value.len != 0) {
            given[j] = a.value;
        };
    }
    for (params, given) |p, g| {
        const row = rowOf(target, p) orelse continue;
        const name = try s.zcu.intern_pool.getString(s.gpa, vir.string(decl.payloadOf(vir, Inst.Param, p).name));
        if (s.zcu.defparams.contains(.{ .instance = owner.instance, .name = name })) {
            try reDerive(s, owner.instance, name, row);
            continue;
        }
        if (g) |v| try expression(s, pu, row, v) else try expression(s, target, row, decl.payloadOf(vir, Inst.Param, p).value);
    }
}

/// W12: row `row`, set by the defparam on `instance` named `name`
/// (`Zcu.defparam_sources`), re-derived through that defparam's own
/// right-hand side in the scope of the instance that wrote it (§6.3.1's
/// own-module constant): a host override of a parameter the expression
/// reads then still reaches `row`, where the eagerly folded value
/// `Zcu.defparams` records is frozen at whatever the writer's parameters
/// were at elaboration (Zig mirror: Sema keeps the ZIR instruction and
/// re-analyses it, never a pre-folded value). Leaves `row` at its folded
/// default — today's behaviour — when the writer's own unit is not part
/// of this lowering, the same fallback `child` takes for an untracked
/// parent: this pass's `s.units` covers one elaborated tree.
fn reDerive(s: *Sema, instance: Zcu.Instance.Index, name: InternPool.String, row: Device.Param.Index) Allocator.Error!void {
    const source = s.zcu.defparam_sources.get(.{ .instance = instance, .name = name }) orelse return;
    const writer = for (s.units.items) |*u| {
        if (u.instance == source.writer_instance) break u;
    } else return;
    const di = source.src.toIndex() orelse return;
    assert(writer.file == source.file);
    assert(writer.vir.instructions.items(.tag)[@backingInt(di)] == .defparam);
    try expression(s, writer, row, decl.payloadOf(writer.vir, Inst.Assign, di).rhs);
}

/// `s.air.extra.items[at..][0..len]`'s `u32`s read back as `Inst.Index`.
fn bodyOf(s: *Sema, at: u32, len: u32) []const Air.Inst.Index {
    return @ptrCast(s.air.extra.items[at..][0..len]);
}

/// Whether `data` (a `call`) is a pure call `genTree` can render from
/// `model` and constants alone: `$clog2`, `str$cmp`, or `$simparam` of any
/// name but `"iteration"` or `"dt"` (Table 9-27's two run-time ones).
fn isPureCall(s: *Sema, data: Air.Inst.Data) bool {
    const head = s.air.extra.items[data.ty_pl.payload..][0..2];
    if (head[0] > std.math.maxInt(@typeInfo(SysFn.Tag).@"enum".tag_type)) return false;
    const tag: SysFn.Tag = @fromBackingInt(@intCast(head[0]));
    // `$param_given`: `$clog2`'s card-sized width (`sign.clog2Host`).
    if (tag == .@"$clog2" or tag == .@"str$cmp" or tag == .@"$param_given") return true;
    if (tag != .@"$simparam") return false;
    if (head[1] == 0) return false;
    const arg0: Air.Inst.Ref = @fromBackingInt(@intCast(s.air.extra.items[data.ty_pl.payload + 2]));
    const idx = arg0.toInterned() orelse return false;
    const name = switch (s.zcu.intern_pool.indexToKey(idx)) {
        .str => |t| s.zcu.intern_pool.stringToSlice(t),
        else => return false, // else: no other instruction has what `isPureCall` looks for
    };
    return !std.mem.eql(u8, name, "iteration") and !std.mem.eql(u8, name, "dt");
}

fn rowOf(unit: *const Unit, p: Inst.Index) ?Device.Param.Index {
    const bind = unit.binds.get(decl.canonical(unit.vir, p)) orelse return null;
    return if (bind == .param) bind.param else null;
}

/// A module's `param` declarations, header then body.
fn moduleParams(s: *Sema, unit: *const Unit) []const Inst.Index {
    var out: std.ArrayList(Inst.Index) = .empty;
    for ([_]Vir.Body{ unit.module.params, unit.module.body }) |b| for (unit.vir.body(b)) |i| {
        if (unit.vir.instructions.items(.tag)[@backingInt(i)] == .param) out.append(s.arena, i) catch return out.items;
    };
    return out.items;
}

/// The paramset body `ps` (a scope unit) reads.
fn psBody(ps: *const Unit) Vir.Body {
    var it = ps.binds.keyIterator();
    const any = it.next() orelse return .empty;
    // The paramset holding a bound declaration.
    for (ps.vir.decls()) |d| if (d.kind == .paramset) {
        const b = decl.payloadOf(ps.vir, Inst.Paramset, d.inst).body;
        for (ps.vir.body(b)) |i| if (i == any.*) return b;
    };
    return .empty;
}

/// The paramset's own `param` declarations, in order.
fn psParams(s: *Sema, ps: *const Unit) []const Inst.Index {
    var out: std.ArrayList(Inst.Index) = .empty;
    for (ps.vir.body(psBody(ps))) |i| {
        if (ps.vir.instructions.items(.tag)[@backingInt(i)] == .param) out.append(s.arena, i) catch return out.items;
    }
    return out.items;
}
