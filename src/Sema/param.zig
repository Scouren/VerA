//! §3.4 parameters (the old `analog/param.zig`): one instance's `param`
//! declarations in, its rows of the model card out (`device.params`, each
//! read by an `arg` in the prologue): the root's on the card, a child's as
//! local rows named by its path (`u1.r`), every one with its folded value
//! and its §3.4.2 ranges (a bound folded over literals alone, as the prover
//! reads it). A value outside its declared ranges is E0361. A §3.4.4 array
//! parameter is a row per element (`c[0]`, `c[1]`, the old scalarization),
//! read through an array of slots each set from its `arg` at entry.
//! Cites: VAMS-2023 §3.4, §3.4.1, §3.4.2, §3.4.4, §3.4.5.
//!
//! Contents:
//! - `pub fn declare(s: *Sema, unit: *Sema.Unit) Allocator.Error!void`
//! - `pub fn addRow`, `pub fn checkRange`, `pub fn declaredType(p: Inst.Param) Device.Param.Type`
//! - `pub fn mfactorAlias(s: *Sema, unit: *Sema.Unit) Allocator.Error!void`
//! - `pub fn addAliasRow(s: *Sema, unit: *Sema.Unit, name: []const u8, value: InternPool.Index, local: bool, src: Inst.Ref) Allocator.Error!Device.Param.Index`
//! - `pub fn levelAliases(s: *Sema, scope: *Sema.Unit, body: Vir.Body, prefix: []const u8, hier: Zcu.Hier) Allocator.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const InternPool = @import("intern_pool");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const eval = @import("eval.zig");
const fold = @import("std_kernels").fold;
const Zcu = @import("../Zcu.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Device = Air.Device;
const Unit = Sema.Unit;

/// §3.4 the instance's parameters, in declaration order: the root's on
/// the card, a child's as local rows of the folded value. Each is read by
/// an `arg` in the prologue.
pub fn declare(s: *Sema, unit: *Unit) Allocator.Error!void {
    const zcu = s.zcu;
    const ip = &zcu.intern_pool;
    const vir = unit.vir;
    const elems = ip.indexToKey(zcu.instances.items(.params)[@backingInt(unit.instance)]).aggregate.elems;
    try @import("param_paramset.zig").rows(s, unit);
    var at: usize = 0;
    // The root's rows whose default reads a parameter.
    var derived: std.ArrayList(struct { Device.Param.Index, Vir.Body }) = .empty;
    // The root's §3.4.7 aliases of its own parameters, resolved once every
    // parameter has its row.
    var aliases: std.ArrayList(Inst.Index) = .empty;
    // The old `lowerParams`: the root's system aliases other than
    // `$mfactor`'s come first (`$mfactor`'s last, `mfactorAlias`).
    try systemAliases(s, unit, .geometry);
    for ([_]Vir.Body{ unit.module.params, unit.module.body }) |b| for (vir.body(b)) |i| {
        // A.7.1 a specify block's specparams: local rows of their folded
        // values, in declaration order (the old flattener's).
        if (vir.instructions.items(.tag)[@backingInt(i)] == .specify) {
            for (vir.body(decl.payloadOf(vir, Inst.Process, i).body)) |sp| {
                if (vir.instructions.items(.tag)[@backingInt(sp)] != .param) continue;
                const p = decl.payloadOf(vir, Inst.Param, sp);
                const value: InternPool.Index = if (try decl.foldBody(s, unit, p.value)) |c| try decl.intern(s, c) else .undef;
                const row = try addRow(s, unit, vir.string(p.name), p, .unspecified, value, sp.toRef());
                try unit.binds.put(s.arena, decl.canonical(vir, sp), .{ .param = row });
            }
            continue;
        }
        if (vir.instructions.items(.tag)[@backingInt(i)] == .aliasparam) {
            try aliasRules(s, unit, i);
            if (unit.prefix.len == 0 and Zcu.SystemParam.fromName(vir.string(decl.payloadOf(vir, Inst.Aliasparam, i).target)) == null)
                try aliases.append(s.arena, i);
            continue;
        }
        if (vir.instructions.items(.tag)[@backingInt(i)] != .param) continue;
        defer at += 1;
        const p = decl.payloadOf(vir, Inst.Param, i);
        // §6.8 one identifier, one item.
        try @import("variable.zig").checkRedeclared(s, unit, i);
        // §9.14 a `$clog2` in a default is judged as in an analog block.
        for (vir.body(p.value)) |e| {
            if (vir.instructions.items(.tag)[@backingInt(e)] != .call_sys) continue;
            const c = decl.payloadOf(vir, Inst.SysCall, e);
            const cargs = vir.list(Inst.Ref, c.args);
            if (cargs.len == 1 and std.mem.eql(u8, vir.string(c.name), "$clog2")) _ = try @import("sign.zig").clog2Check(s, unit, cargs[0], e.toRef());
        }
        const ty = declaredType(p);
        if (p.dims.len != 0) {
            try declareArray(s, unit, i, p, ty, elems[at]);
            continue;
        }
        const row = try addRow(s, unit, vir.string(p.name), p, ty, elems[at], i.toRef());
        try unit.binds.put(s.arena, decl.canonical(vir, i), .{ .param = row });
        const reported = s.zcu.failed.len;
        try checkRange(s, unit, i, p, elems[at]);
        try checkType(s, unit, i, p);
        try @import("bits.zig").checkWidths(s, unit, p.value);
        const check = @import("param_check.zig");
        if (try check.stateRead(s, vir, p.value)) |what| {
            try s.fail(.E0363, unit.file, i.toRef(), "`{s}` reads `{s}`", .{ vir.string(p.name), what.name });
            // §3.4 a default sees only parameters: a variable is no name there.
            if (what.variable) try s.fail(.E0314, unit.file, what.at, "`{s}`", .{what.name});
        }
        // §6.7/§3.4 a default is a constant expression: no hierarchical name.
        // The last `field` of the body is the outermost of its path.
        var last_field: ?Inst.Index = null;
        for (vir.body(p.value)) |e| if (vir.instructions.items(.tag)[@backingInt(e)] == .field) {
            last_field = e;
        };
        if (last_field) |e| {
            var pb: Sema.Block = .{ .parent = null, .unit = unit };
            try s.failRule(.{ .part = .first }, .E0924, unit.file, e.toRef(), "`{s}` in the default of `{s}`", .{ try @import("hier.zig").pathText(s, unit, e.toRef()), vir.string(p.name) });
            _ = try @import("hier.zig").resolve(s, &pb, e.toRef(), e.toRef());
        }
        if (check.forwardRead(vir, p.value, decl.canonical(vir, i))) |later| try s.fail(.E0314, unit.file, later.at, "`{s}`", .{later.name});
        // A default refused above (E0363, E0924, ...) is derived nowhere,
        // so `derive.expression` never adds a W1050 to its error.
        const refused = for (s.zcu.failed.items(.code)[reported..]) |c| {
            if (vams.Diag.severityOf(c) == .err) break true;
        } else false;
        if (unit.prefix.len == 0 and !refused) try derived.append(s.arena, .{ row, p.value });
    };
    // The old `cloneParams`: below the root, after the module's parameters,
    // a local row per `aliasparam` of a §9.18 system parameter holding the
    // instance's value (`$mfactor`'s included).
    if (unit.prefix.len != 0) {
        const hier = zcu.instances.items(.hier)[@backingInt(unit.instance)];
        try levelAliases(s, unit, unit.module.params, unit.prefix, hier);
        try levelAliases(s, unit, unit.module.body, unit.prefix, hier);
    }
    assert(s.param_args.items.len == s.device.params.len);
    for (aliases.items) |i| {
        const a = decl.payloadOf(vir, Inst.Aliasparam, i);
        const orig = a.original.toIndex() orelse continue; // E0373's case: names no parameter
        const row = switch (unit.binds.get(decl.canonical(vir, orig)) orelse continue) {
            .param => |r| r,
            else => continue, // else: not a card row (E0373's)
        };
        try s.device.aliases.append(s.gpa, .{ .name = try ip.getString(s.gpa, vir.string(a.name)), .param = row });
    }
    for (derived.items) |x| try @import("derive.zig").expression(s, unit, x[0], x[1]);
}

/// The `aliasparam`s of a system parameter in `body` (of `scope`'s file):
/// local real rows `<prefix><alias>` of `hier`'s values, bound in `scope`.
pub fn levelAliases(s: *Sema, scope: *Unit, body: Vir.Body, prefix: []const u8, hier: Zcu.Hier) Allocator.Error!void {
    const vir = scope.vir;
    for (vir.body(body)) |i| {
        if (vir.instructions.items(.tag)[@backingInt(i)] != .aliasparam) continue;
        const a = decl.payloadOf(vir, Inst.Aliasparam, i);
        const k = Zcu.SystemParam.fromName(vir.string(a.target)) orelse continue;
        const row = try addAliasRow(s, scope, try std.fmt.allocPrint(s.arena, "{s}{s}", .{ prefix, vir.string(a.name) }), hier.get(k), true, i.toRef());
        try scope.binds.put(s.arena, decl.canonical(vir, i), .{ .param = row });
    }
}

/// A real row `name` of value `value` with no ranges (a §9.18 system
/// parameter's alias), and its `arg` in the prologue; `src` is in `unit`'s
/// file.
pub fn addAliasRow(s: *Sema, unit: *Unit, name: []const u8, value: InternPool.Index, local: bool, src: Inst.Ref) Allocator.Error!Device.Param.Index {
    const row: Device.Param.Index = @fromBackingInt(@intCast(s.device.params.len));
    try s.device.params.append(s.gpa, .{
        .name = try s.zcu.intern_pool.getString(s.gpa, name),
        .ty = .real,
        .local = local,
        .default = value,
        .ranges_start = @intCast(s.device.ranges.items.len),
        .ranges_len = 0,
        .instance = decl.rowInstance(unit.instance),
        .derive = .none,
    });
    const arg = try s.air.addInst(s.gpa, .{ .tag = .arg, .data = .{ .ty_index = .{ .ty = decl.typeIndex(.real_type), .index = @backingInt(row) } } });
    try s.setSrc(arg, unit.file, src);
    try s.prologue.append(s.arena, arg);
    try s.param_args.append(s.arena, .{ .ref = .fromIndex(arg), .ty = .real_type });
    assert(s.param_args.items.len == s.device.params.len);
    return row;
}

/// §3.4.7/§9.18 the root's `aliasparam` of `$mfactor`: its card row after
/// every digital row (the old `declareAliasParams`, after
/// `declareDiscreteInputs`). Run after `discrete.declare`.
pub fn mfactorAlias(s: *Sema, unit: *Unit) Allocator.Error!void {
    try systemAliases(s, unit, .mfactor);
    assert(s.param_args.items.len == s.device.params.len);
}

// ---- private ----

/// The root's system aliases of one kind: `$mfactor`'s or the others.
const AliasKind = enum { geometry, mfactor };

fn systemAliases(s: *Sema, unit: *Unit, which: AliasKind) Allocator.Error!void {
    const vir = unit.vir;
    if (unit.prefix.len != 0) return;
    for ([_]Vir.Body{ unit.module.params, unit.module.body }) |b| for (vir.body(b)) |i| {
        if (vir.instructions.items(.tag)[@backingInt(i)] == .aliasparam) try systemAlias(s, unit, i, which);
    };
}

/// §3.4.7 `aliasparam a = t;`: "the alias_identifier shall not ...
/// conflict with a different parameter_identifier" (E0331), and `t` names
/// a parameter or a §9.18 system parameter (E0303). Located at the module,
/// as the old side.
fn aliasRules(s: *Sema, unit: *Unit, i: Inst.Index) Allocator.Error!void {
    const vir = unit.vir;
    const a = decl.payloadOf(vir, Inst.Aliasparam, i);
    const at = s.zcu.declRow(s.zcu.instances.items(.module)[@backingInt(unit.instance)]).inst.toRef();
    if (decl.canonical(vir, i) != i and vir.instructions.items(.tag)[@backingInt(decl.canonical(vir, i))] == .param) {
        try s.failRule(.{ .help = try std.fmt.allocPrint(s.arena, "an `aliasparam` gives `{s}` a second NAME, it does not declare a second parameter", .{vir.string(a.target)}) }, .E0331, unit.file, at, "`{s}`", .{vir.string(a.name)});
        return;
    }
    if (Zcu.SystemParam.fromName(vir.string(a.target)) != null) return;
    const target = a.original.toIndex();
    if (target) |t| if (vir.instructions.items(.tag)[@backingInt(decl.canonical(vir, t))] == .param) return;
    // The old `param.zig`'s did-you-mean, over the module's parameters.
    var params: std.ArrayList([]const u8) = .empty;
    var it = unit.binds.iterator();
    while (it.next()) |e| if (e.value_ptr.* == .param) try params.append(s.arena, vir.string(decl.nameOf(vir, e.key_ptr.*)));
    if (vams.Diag.didYouMean(vir.string(a.target), params.items)) |near|
        try s.failRule(.{ .help = try std.fmt.allocPrint(s.arena, "did you mean `{s}`?", .{near}) }, .E0303, unit.file, at, "`{s}`", .{vir.string(a.target)})
    else
        try s.fail(.E0303, unit.file, at, "`{s}`", .{vir.string(a.target)});
}

/// §3.4.1 a parameter's declared type: its storage, an untyped ranged one
/// integer, an untyped one its value's (`.unspecified`).
pub fn declaredType(p: Inst.Param) Device.Param.Type {
    return switch (p.flags.storage) {
        .real, .realtime => .real,
        .integer, .time => .integer,
        .string => .string,
        .none, .reg => if (p.range.len != 0) .integer else .unspecified,
    };
}

/// §3.4.1 "the type of a string parameter ... is mandatory" (E0346), and
/// "it shall be an error to assign a numeric value to a parameter declared
/// as string or to assign a string value to a real parameter" (E0345).
fn checkType(s: *Sema, unit: *Unit, i: Inst.Index, p: Inst.Param) Allocator.Error!void {
    const vir = unit.vir;
    // The default as written: the instance's value is already converted.
    const c = (try decl.foldBody(s, unit, p.value)) orelse return;
    const is_str = c == .str;
    // §4.2.1.1 a real with no integer value cannot become an integer.
    if (p.flags.storage == .integer and c == .real and !std.math.isFinite(c.real))
        try s.fail(.E0368, unit.file, i.toRef(), "`{s}` = {d}", .{ vir.string(p.name), c.real });
    if (p.flags.storage == .none and p.range.len == 0) {
        if (is_str) try s.fail(.E0346, unit.file, i.toRef(), "`{s}` is initialized with a string; write `parameter string`", .{vir.string(p.name)});
        return;
    }
    if ((p.flags.storage == .string) == is_str) return;
    try s.fail(.E0345, unit.file, i.toRef(), "`{s}` is declared {t} and initialized with a {s} value", .{ vir.string(p.name), p.flags.storage, if (is_str) "string" else "numeric" });
}

/// §3.4.7/§9.18 `aliasparam m = $mfactor;` on the root: the first alias of
/// a hierarchical system parameter is a card row of Table 9-29's top-level
/// value, and the root's reads of the parameter read it (the old
/// `aliasSystemParam`); a later alias names the same row.
fn systemAlias(s: *Sema, unit: *Unit, i: Inst.Index, which: AliasKind) Allocator.Error!void {
    if (unit.prefix.len != 0) return;
    const vir = unit.vir;
    const a = decl.payloadOf(vir, Inst.Aliasparam, i);
    const k = Zcu.SystemParam.fromName(vir.string(a.target)) orelse return;
    if ((k == .mfactor) != (which == .mfactor)) return;
    if (s.sys_alias.get(k) != null) return;
    s.sys_alias.set(k, try addAliasRow(s, unit, vir.string(a.name), try decl.intern(s, .{ .real = k.initial() }), false, i.toRef()));
}

/// Appends one card row named `name` (under the unit's prefix) of value
/// `value`, its ranges, and its `arg` in the prologue; `src` is its
/// declaration, where a W0650/E06xx culprit message about it points.
pub fn addRow(s: *Sema, unit: *Unit, name: []const u8, p: Inst.Param, declared: Device.Param.Type, value: InternPool.Index, src: Inst.Ref) Allocator.Error!Device.Param.Index {
    const ip = &s.zcu.intern_pool;
    // §3.4.1 an untyped parameter takes its value's type; one that does
    // not fold is real (the old `lowerParam`).
    const ty: Device.Param.Type = if (declared != .unspecified) declared else switch (ip.indexToKey(value)) {
        .int => .integer,
        .str => .string,
        else => .real, // else: a real, or a value that did not fold
    };
    const row: Device.Param.Index = @fromBackingInt(@intCast(s.device.params.len));
    if (p.flags.storage == .integer) try s.int32_rows.put(s.arena, row, {});
    const ranges_start: u32 = @intCast(s.device.ranges.items.len);
    for (unit.vir.list(Inst.ValueRange, p.ranges)) |r| try s.device.ranges.append(s.gpa, try rangeOf(s, unit, r));
    try s.device.params.append(s.gpa, .{
        .name = try ip.getString(s.gpa, try std.fmt.allocPrint(s.arena, "{s}{s}", .{ unit.prefix, name })),
        .ty = ty,
        // §3.4.5 a localparam and a specparam are no card value; nor is a
        // root parameter a defparam set (the old `applyTopDefparams`).
        .local = p.flags.local or p.flags.kind != .parameter or unit.prefix.len != 0 or
            s.zcu.defparams.contains(.{ .instance = unit.instance, .name = try ip.getString(s.gpa, unit.vir.string(p.name)) }),
        .default = value,
        .ranges_start = ranges_start,
        .ranges_len = @intCast(s.device.ranges.items.len - ranges_start),
        .instance = decl.rowInstance(unit.instance),
        .derive = .none,
        .int32 = p.flags.storage == .integer,
    });
    const vty: Sema.Type = switch (ty) {
        .real => .real_type,
        .integer => .integer_type,
        .string => .string_type,
        .unspecified => switch (ip.indexToKey(value)) {
            .float => .real_type,
            .str => .string_type,
            else => .integer_type, // else: an integer, or an unfoldable default read as one
        },
    };
    const arg = try s.air.addInst(s.gpa, .{ .tag = .arg, .data = .{ .ty_index = .{ .ty = decl.typeIndex(vty), .index = @backingInt(row) } } });
    try s.setSrc(arg, unit.file, src);
    try s.prologue.append(s.arena, arg);
    try s.param_args.append(s.arena, .{ .ref = .fromIndex(arg), .ty = vty });
    return row;
}

/// §3.4.4 `parameter real c[0:2] = '{1, 2, 3};`: rows `c[0]`, `c[1]`,
/// `c[2]`, each element's value as the declared type (an omitted one its
/// zero); the name an array of slots set from the rows at entry. "A type of
/// a parameter array shall be given" (E0346, read as real after); the value
/// is an assignment pattern (E0349). T38: the root's own rows re-derive
/// through their own pattern element (`derive.array`), the same a scalar's
/// does, so a host override a dependent element reads still reaches it.
fn declareArray(s: *Sema, unit: *Unit, i: Inst.Index, p: Inst.Param, ty0: Device.Param.Type, value: InternPool.Index) Allocator.Error!void {
    const vir = unit.vir;
    const ip = &s.zcu.intern_pool;
    const name = vir.string(p.name);
    if (ty0 == .unspecified) try s.fail(.E0346, unit.file, i.toRef(), "array parameter `{s}` has no declared type", .{name});
    const ty: Device.Param.Type = if (ty0 == .unspecified) .real else ty0;
    const vb = vir.body(p.value);
    if (vb.len != 0 and vir.instructions.items(.tag)[@backingInt(vb[vb.len - 1])] != .pattern and vir.instructions.items(.tag)[@backingInt(vb[vb.len - 1])] != .pattern_repl)
        // At the initializer, the old side's place (`{` of a concatenation).
        try s.failRule(.{ .help = "write the list as an assignment pattern: `'{ ... }`" }, .E0349, unit.file, vb[vb.len - 1].toRef(), "initialising array parameter `{s}`", .{name});
    // A.8.1 every element of an assignment pattern is written.
    if (vb.len != 0 and hasEmpty(vir, vb[vb.len - 1].toRef(), 0)) try s.fail(.E0894, unit.file, vb[vb.len - 1].toRef(), "an element of this assignment pattern is empty (A.8.1)", .{});
    const before = unit.binds.count();
    try decl.declareArray(s, unit, decl.canonical(vir, i), p.dims, if (ty == .integer) .integer_type else .real_type);
    if (unit.binds.count() == before) return;
    const arr = unit.binds.get(decl.canonical(vir, i)).?.array;
    const values: []const InternPool.Index = switch (ip.indexToKey(value)) {
        // A copy: the pool's storage moves as `asType` interns.
        .aggregate => |a| try s.arena.dupe(InternPool.Index, a.elems),
        else => &.{}, // else: no pattern folded; every element is undef
    };
    // T38: the root's rows, msb first, for `derive.array` below (the
    // array counterpart of `declare`'s own `derived` list for a scalar).
    var rows: std.ArrayList(Device.Param.Index) = .empty;
    const subs = try s.arena.alloc(i64, arr.dims.len);
    for (arr.slots, 0..) |slot, k| {
        var label: std.ArrayList(u8) = .empty;
        try label.appendSlice(s.arena, name);
        var rest = k;
        var d = arr.dims.len;
        while (d > 0) {
            d -= 1;
            const len: usize = @intCast(@abs(arr.dims[d][0] - arr.dims[d][1]) + 1);
            const off: i64 = @intCast(rest % len);
            rest /= len;
            subs[d] = if (arr.dims[d][0] >= arr.dims[d][1]) arr.dims[d][0] - off else arr.dims[d][0] + off;
        }
        for (subs) |x| try label.print(s.arena, "[{d}]", .{x});
        const elem = try asType(s, ty, if (k < values.len) values[k] else .undef, k >= values.len and vb.len != 0);
        const row = try addRow(s, unit, label.items, p, ty, elem, i.toRef());
        try s.entry.append(s.arena, try s.air.addInst(s.gpa, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(slot), .rhs = s.param_args.items[@backingInt(row)].ref } } }));
        // A parameter keeps its value through the analysis: so does its slot
        // (§4.5.14 samples none of a filter's parameter coefficients).
        try s.static_slots.put(s.arena, slot, {});
        try s.param_slots.put(s.arena, slot, s.param_args.items[@backingInt(row)].ref);
        try rows.append(s.arena, row);
    }
    if (unit.prefix.len == 0) try @import("derive.zig").array(s, unit, rows.items, p.value);
}

/// Whether pattern `r` (nested) has an empty element.
fn hasEmpty(vir: *const Vir, r: Inst.Ref, depth: u32) bool {
    const i = r.toIndex() orelse return r == .none;
    if (depth > 64) return false;
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .pattern, .concat => for (vir.list(Inst.Ref, decl.payloadOf(vir, Inst.Refs, i))) |el| if (hasEmpty(vir, el, depth + 1)) return true,
        .pattern_repl, .replicate => return hasEmpty(vir, decl.payloadOf(vir, Inst.Bin, i).rhs, depth + 1),
        else => {}, // else: a value, written
    }
    return false;
}

/// An element's value as the declared type: §3.4.1 converts it; an
/// omitted element (`zero`) is the type's zero.
fn asType(s: *Sema, ty: Device.Param.Type, v: InternPool.Index, zero: bool) Allocator.Error!InternPool.Index {
    if (zero) return if (ty == .integer) .zero else .zero_real;
    const c = constOfIndex(s, v) orelse return v;
    return switch (ty) {
        // §4.2.1.1 (I3/I4): an element converts as a scalar `integer`
        // parameter's default does (`eval.toInteger`, then §3.2's 32-bit
        // wrap: the old `parameterConst`); a NaN or an infinity (no
        // literal folds to one) is zero.
        .integer => decl.intern(s, .{ .int = fold.wrap32(eval.toInteger(c) orelse 0) }),
        .real => decl.intern(s, .{ .real = c.asReal() }),
        .string, .unspecified => v,
    };
}

/// §3.4.2 a parameter's value inside its `from` ranges and outside its
/// `exclude` ones (E0361); a bound folds over every parameter. A range
/// whose first bound is not below its second is E0347 ("The first
/// expression in the range shall be numerically smaller than the second"),
/// and the value is then not judged.
pub fn checkRange(s: *Sema, unit: *Unit, i: Inst.Index, p: Inst.Param, value: InternPool.Index) Allocator.Error!void {
    const vir = unit.vir;
    const ip = &s.zcu.intern_pool;
    const name = vir.string(p.name);
    // E0361 names a child's parameter by its path below the root (`u.r`),
    // as the old flattener's prefixed row did.
    const path = try std.fmt.allocPrint(s.arena, "{s}{s}", .{ unit.prefix, name });
    const before = s.zcu.failed.len;
    for (vir.list(Inst.ValueRange, p.ranges)) |r| {
        if (r.flags.set or !r.flags.interval) continue;
        const lo = (try decl.foldBody(s, unit, r.lo)) orelse continue;
        const hi = (try decl.foldBody(s, unit, r.hi)) orelse continue;
        if (lo == .str or hi == .str or lo.asReal() < hi.asReal()) continue;
        try s.fail(.E0347, unit.file, i.toRef(), "`{s}` {s} bounds {d} and {d} are not in increasing order", .{ name, if (r.flags.exclude) "exclude" else "from", lo.asReal(), hi.asReal() });
    }
    if (s.zcu.failed.len != before) return;
    var has_from = false;
    var in_from = false;
    switch (ip.indexToKey(value)) {
        .str => |t| {
            const text = ip.stringToSlice(t);
            for (vir.list(Inst.ValueRange, p.ranges)) |r| {
                if (!r.flags.set) continue;
                var contains = false;
                for (vir.body(r.lo)) |e| if (vir.instructions.items(.tag)[@backingInt(e)] == .str) {
                    const d = vir.instructions.items(.data)[@backingInt(e)].str;
                    if (std.mem.eql(u8, vir.string_bytes[@backingInt(d.start)..][0..d.len], text)) contains = true;
                };
                if (r.flags.exclude) {
                    if (contains) return s.fail(.E0361, unit.file, i.toRef(), "`{s}` is \"{s}\", which the declared range excludes", .{ path, text });
                } else {
                    has_from = true;
                    in_from = in_from or contains;
                }
            }
            if (has_from and !in_from) try s.fail(.E0361, unit.file, i.toRef(), "`{s}` is \"{s}\", outside the declared range", .{ path, text });
            return;
        },
        .float, .int => {},
        else => return, // else: an unfoldable value is checked by the host
    }
    const v = (constOfIndex(s, value) orelse return).asReal();
    for (vir.list(Inst.ValueRange, p.ranges)) |r| {
        if (r.flags.set) continue;
        const lo = ((try decl.foldBody(s, unit, r.lo)) orelse continue);
        if (lo == .str) continue;
        const hi = if (!r.flags.interval) lo else ((try decl.foldBody(s, unit, r.hi)) orelse continue);
        if (hi == .str) continue;
        const lo_closed = !r.flags.interval or r.flags.lo_closed;
        const hi_closed = !r.flags.interval or r.flags.hi_closed;
        const above = if (lo_closed) v >= lo.asReal() else v > lo.asReal();
        const below = if (hi_closed) v <= hi.asReal() else v < hi.asReal();
        if (r.flags.exclude) {
            if (above and below) return s.fail(.E0361, unit.file, i.toRef(), "`{s}` is {d}, which the declared range excludes", .{ path, v });
        } else {
            has_from = true;
            if (above and below) in_from = true;
        }
    }
    if (has_from and !in_from) try s.fail(.E0361, unit.file, i.toRef(), "`{s}` is {d}, outside the declared range", .{ path, v });
}
fn constOfIndex(s: *const Sema, index: InternPool.Index) ?eval.Const {
    return switch (s.zcu.intern_pool.indexToKey(index)) {
        .float => |f| .{ .real = f },
        .int => |int| switch (int.storage) {
            .small => |x| .{ .int = x },
            .big => null,
        },
        else => null, // else: no number
    };
}
/// §3.4.2 one range, each bound folded over literals alone.
fn rangeOf(s: *Sema, unit: *Unit, r: Inst.ValueRange) Allocator.Error!Device.Range {
    const lo = try literalBound(s, unit, r.lo);
    const hi = if (r.flags.interval) try literalBound(s, unit, r.hi) else lo;
    const lo_ref: Air.Inst.Ref = if (r.flags.set or lo != null) .none else try cardBound(s, unit, r.lo);
    return .{
        .exclude = r.flags.exclude,
        .lo = if (r.flags.set) null else lo,
        .hi = if (r.flags.set) null else hi,
        .lo_closed = if (r.flags.interval) r.flags.lo_closed else true,
        .hi_closed = if (r.flags.interval) r.flags.hi_closed else true,
        .strings = r.flags.set,
        .lo_ref = lo_ref,
        .hi_ref = if (!r.flags.interval) lo_ref else if (r.flags.set or hi != null) .none else try cardBound(s, unit, r.hi),
    };
}

/// §3.4.2 a bound that reads the card (`from (a:inf)`): the real
/// expression over the rows declared before it, in the prologue, which
/// codegen's `checkRange` evaluates over the final card; `.none` for one
/// the lowering cannot express alone (its diagnostics dropped), as
/// `derive.expression` does.
fn cardBound(s: *Sema, unit: *Unit, b: Vir.Body) Allocator.Error!Air.Inst.Ref {
    const insts = unit.vir.body(b);
    if (insts.len == 0) return .none;
    const expr = @import("expr.zig");
    const failed = s.zcu.failed.len;
    var pb: Sema.Block = .{ .parent = null, .unit = unit };
    const v = try expr.lower(s, &pb, insts[insts.len - 1].toRef());
    if (s.zcu.failed.len != failed or v.ty.eql(.string_type)) {
        s.zcu.failed.shrinkRetainingCapacity(failed);
        return .none;
    }
    const r = try expr.coerce(s, &pb, v, .real_type);
    if (s.zcu.failed.len != failed or !@import("derive.zig").isPure(s, pb.insts.items, 0)) {
        s.zcu.failed.shrinkRetainingCapacity(failed);
        return .none;
    }
    try s.prologue.appendSlice(s.arena, pb.insts.items);
    return r;
}
/// A bound's value when it reads no name; a NaN or string is none.
fn literalBound(s: *Sema, unit: *Unit, b: Vir.Body) Allocator.Error!?f64 {
    const vir = unit.vir;
    for (vir.body(b)) |i| switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .decl_ref, .str_ref, .call_sys, .call => return null,
        else => {}, // else: a literal or an operator over literals
    };
    const c = (try decl.foldBody(s, unit, b)) orelse return null;
    if (c == .str) return null;
    const x = c.asReal();
    return if (std.math.isNan(x)) null else x;
}
