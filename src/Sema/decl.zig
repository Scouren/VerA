//! The lowering spine and the declarations (Zig's `Sema/type_resolution`
//! role): the elaborated instance tree in `Zcu` in; out, the device's
//! unknowns, model card, branches and slots, then every instance's analog
//! blocks lowered into one `Air` body, the old flattener's order (the root's
//! ports, every instance's nets, parameters and branches, then each
//! instance's analog blocks, depth first). A child's port is the parent's
//! net it connects to; a child's own net, parameter and branch take the
//! child's path as a prefix (`u1.r`), as the old flat names do.
//! Cites: VAMS-2023 §1.3.1, §3.2, §3.4, §3.4.2, §3.6.3, §3.6.4, §3.12,
//! §6.2.2, §6.5.
//!
//! Contents:
//! - `pub fn run(s: *Sema) Allocator.Error![]const Air.Inst.Index`
//! - `pub fn canonical(vir: *const Vir, i: Inst.Index) Inst.Index`
//! - `pub fn payloadOf(vir: *const Vir, comptime T: type, i: Inst.Index) T`
//! - `pub fn addAlloc(s: *Sema, ty: Sema.Ty) Allocator.Error!Air.Inst.Index`
//! - `pub fn tyOf(storage: Inst.Storage) Sema.Ty`
//! - `pub fn typeIndex(ty: Sema.Ty) InternPool.Index`
//! - `pub fn foldBody(s: *Sema, unit: *Sema.Unit, b: Vir.Body) Allocator.Error!?eval.Const`
//! - `pub fn foldRef(s: *Sema, unit: *Sema.Unit, r: Inst.Ref) Allocator.Error!?eval.Const`
//! - `pub fn foldShape(s: *Sema, unit: *Sema.Unit, r: Inst.Ref) Allocator.Error!?eval.Const`
//! - `pub fn intern(s: *Sema, c: eval.Const) Allocator.Error!InternPool.Index`
//! - `pub fn declareArray(s: *Sema, unit: *Sema.Unit, first: Inst.Index, dims_body: Vir.Body, ty: Sema.Ty) Allocator.Error!void`
//! - `pub fn portDecl(vir: *const Vir, p: Inst.Index) ?Inst.Index`
//! - `pub fn refDecl(vir: *const Vir, r: Inst.Ref) ?Inst.Index`
//! - `pub fn unitOf(s: *Sema, i: Zcu.Instance.Index) ?*Unit`
//! - `pub fn rowInstance(i: Zcu.Instance.Index) Device.Instance`
//! - `pub fn nameOf(vir: *const Vir, i: Inst.Index) Vir.String`
//! - `pub fn envOf(s: *Sema, unit: *Unit) Allocator.Error!eval.Env`
//! - `pub const Report = enum(u1)`
//! - `pub fn eachItem(s: *Sema, unit: *Unit, env: *eval.Env, body: Vir.Body, visitor: anytype, report: Report, depth: u32) Allocator.Error!void`

const std = @import("std");
const builtin = @import("builtin");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const InternPool = @import("intern_pool");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const Zcu = @import("../Zcu.zig");
const eval = @import("eval.zig");
const control = @import("control.zig");
const syscall = @import("syscall.zig");
const held = @import("held.zig");
const param = @import("param.zig");
const discrete = @import("discrete.zig");
const variable = @import("variable.zig");
const net = @import("net.zig");
const portbind = @import("portbind.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Device = Air.Device;
const Node = Device.Node;
const Unit = Sema.Unit;
const Block = Sema.Block;

/// The most passes one loop generate scheme unrolls (the walk's bound).
const gen_loop_max: u32 = 1 << 16;
/// The deepest generate nesting followed.
const gen_depth_max: u32 = 1 << 10;

/// §3.2.2 the most elements a buffer array (`Air.arraySlots`) holds: 128
/// MiB of reals on the instance.
const buffer_cells_max: u64 = 1 << 24;

/// §6.6.2 a selected generate block's localparam: a constant in its scope,
/// recorded for a hierarchical name of it.
const GenParams = struct {
    pub fn item(_: GenParams, s: *Sema, unit: *Unit, i: Inst.Index) Allocator.Error!void {
        if (unit.vir.instructions.items(.tag)[@backingInt(i)] != .param or s.gen_path.len == 0) return;
        try @import("variable.zig").localParam(s, unit, i);
        try control.registerParam(s, unit, try std.fmt.allocPrint(s.arena, "{s}.", .{s.gen_path}), i);
    }
};

/// The analog blocks of a body, in source order, generate schemes unrolled
/// with their genvars bound (§6.6): each block lowered into `main`.
const Lowering = struct {
    main: *Block,

    fn item(l: Lowering, s: *Sema, unit: *Unit, i: Inst.Index) Allocator.Error!void {
        const vir = unit.vir;
        const main = l.main;
        switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            .analog => {
                var b = main.child();
                try control.body(s, &b, payloadOf(vir, Inst.Process, i).body);
                try main.insts.appendSlice(s.arena, b.insts.items);
            },
            // §6.6.2 a selected generate block's localparam: a constant in
            // its scope (the module's own are `param.declare`'s rows).
            .param => if (s.gen_path.len != 0) try @import("variable.zig").localParam(s, unit, i),
            // §5.2.1 an `analog initial` body runs on the analysis's first
            // evaluation only: guarded by `analog$initial`, which the host answers.
            .analog_initial => {
                var b = main.child();
                const flag = try @import("expr.zig").call(s, &b, @backingInt(@import("vams").SysFn.Tag.@"analog$initial"), .integer, &.{});
                var then_b = b.child();
                then_b.analog_initial = true;
                then_b.conditional += 1;
                try control.body(s, &then_b, payloadOf(vir, Inst.Process, i).body);
                try errorGuard(s, &then_b);
                var else_b = b.child();
                try control.ifElse(s, &b, flag, &then_b, &else_b);
                try main.insts.appendSlice(s.arena, b.insts.items);
            },
            else => {}, // else: not an analog block
        }
    }
};

/// Lowers the design under `zcu.instances[0]` and returns the main body,
/// its `ret` included. Asserts that nothing was lowered before.
pub fn run(s: *Sema) Allocator.Error![]const Air.Inst.Index {
    const zcu = s.zcu;
    assert(s.units.items.len == 0);
    assert(s.device.nodes.len == 0);
    try @import("nature.zig").check(s);
    try units(s);
    if (s.units.items.len == 0) return finish(s, &.{});
    try @import("access.zig").markPortReads(s);
    try @import("access.zig").loadDisciplines(s);
    for (s.units.items) |*u| try discrete.mark(s, u);
    for (s.units.items) |*u| try @import("discrete_check.zig").check(s, u);
    try net.ports(s, &s.units.items[0]);
    s.device.num_ports = @intCast(s.device.nodes.len);
    for (s.units.items) |*u| try net.nets(s, u);
    for (s.units.items) |*u| try net.implicitNets(s, u);
    for (s.units.items[1..]) |*u| try portbind.bindChildren(s, u);
    try net.signalFlowPorts(s);
    // Every node and its discipline exist: which reads are flow reads.
    s.flow_read = try @import("contrib.zig").flowRead(s);
    try portbind.bindBridges(s);
    for (s.units.items) |*u| try param.declare(s, u);
    // The lowering order: every instance under the top in `units`'s
    // preorder, then the top (D2-I below); §7.3.4 numbers its sites in it.
    const order = try s.arena.alloc(*Unit, s.units.items.len);
    for (s.units.items[1..], order[0 .. order.len - 1]) |*u, *o| o.* = u;
    order[order.len - 1] = &s.units.items[0];
    try discrete.sites(s, order);
    for (std.enums.values(discrete.Kind)) |k| for (s.units.items) |*u| try discrete.declare(s, u, k);
    try param.mfactorAlias(s, &s.units.items[0]);
    for (s.units.items[1..]) |*u| try @import("derive.zig").child(s, u);
    try @import("mfactor.zig").cardChecks(s);
    for (s.units.items) |*u| try @import("branch.zig").declare(s, u);
    for (s.units.items) |*u| try held.mark(s, u);
    for (s.units.items) |*u| try @import("attr.zig").check(s, u);
    for (s.units.items) |*u| try variable.declare(s, u);
    // §5.4.2 each ammeter's flow unknown, before any block's.
    for (s.ammeters.items) |am| _ = try @import("access.zig").ammeterUnknown(s, am.internal);
    for (s.units.items) |*u| try @import("func.zig").checkRecursion(s, u);
    try net.pullDrives(s);
    var main: Block = .{ .parent = null, .unit = &s.units.items[0] };
    // (D2-I) §5.4.2.2 a parent reads a child's flow after its contribution,
    // and an inserted connect module's upper connection can be the top's own
    // net (§7.8.2's merged node): every instance under the top lowers in
    // `units`'s depth-first preorder (an inserted connect instance after its
    // siblings' subtrees, `connect.preorder`), then the top lowers last. The
    // old flattener's order: a node's contributions sum in it, bit for bit.
    // §6.7 every generate block's localparam before any unit lowers: a
    // child lowers first and may name its parent's (`gb.k`).
    for (order) |u| {
        var env = try envOf(s, u);
        defer env.deinit();
        try eachItem(s, u, &env, u.module.body, GenParams{}, .silent, 0);
    }
    for (order) |u| try lowerUnit(s, &main, u, 0);
    try @import("timer.zig").finish(s, &main);
    try syscall.finishDisplays(s, &main);
    try @import("probe.zig").checkProbes(s);
    // §5.4.2 a potential or indirect row's branch current, wherever
    // lowering minted it; a flow row's is its own value.
    const c = s.device.contributions.slice();
    for (c.items(.hi), c.items(.lo), c.items(.access), c.items(.kind), c.items(.flow)) |hi, lo, access, kind, *flow| {
        flow.* = if (access == .potential or kind == .indirect) s.flow_rows.get(.{ hi, lo }) orelse .none else .none;
    }
    // The tables a host reads by name: every node row exists now.
    try net.tolerances(s);
    try net.nodesets(s);
    try @import("attr.zig").declMeta(s);
    // §3.4 the card rows an elaboration-time value read (`Zcu.layout_params`,
    // every reader filed by now); a localparam that reads no row cannot move.
    const rows = s.device.params.slice();
    for (rows.items(.name), rows.items(.local), rows.items(.derive), 0..) |n, local, der, k| {
        if (local and der == .none) continue;
        if (zcu.layout_params.contains(n)) try s.device.shapes.append(s.gpa, @fromBackingInt(@intCast(k)));
    }
    assert(zcu.instances.len >= s.units.items.len);
    return finish(s, main.insts.items);
}

/// A declaration's first instruction: the root of its `prev` chain, the
/// key every `decl_ref` to the name reaches.
pub fn canonical(vir: *const Vir, i: Inst.Index) Inst.Index {
    assert(@backingInt(i) < vir.instructions.len);
    const tag = vir.instructions.items(.tag)[@backingInt(i)];
    switch (tag) {
        .io, .net, .variable, .param, .aliasparam, .genvar, .event, .branch, .instance, .function, .gen_block => {},
        else => return i, // else: no other tag declares a name
    }
    const at = vir.instructions.items(.data)[@backingInt(i)].pl_node.payload_index;
    const prev: Inst.Ref = @fromBackingInt(vir.extra[at + 1]);
    const first = prev.toIndex() orelse return i;
    assert(@backingInt(first) < @backingInt(i));
    return first;
}

/// The `T` payload of `pl_node` instruction `i`.
pub fn payloadOf(vir: *const Vir, comptime T: type, i: Inst.Index) T {
    assert(@backingInt(i) < vir.instructions.len);
    return vir.extraData(T, vir.instructions.items(.data)[@backingInt(i)].pl_node.payload_index);
}

/// A slot of type `ty` in the main body's prologue, readable from every body.
pub fn addAlloc(s: *Sema, ty: Sema.Ty) Allocator.Error!Air.Inst.Index {
    const i = try s.air.addInst(s.gpa, .{ .tag = .alloc, .data = .{ .ty = typeIndex(ty) } });
    try s.prologue.append(s.arena, i);
    assert(s.prologue.items[s.prologue.items.len - 1] == i);
    return i;
}

/// §3.2 the value type a declared storage keyword gives.
pub fn tyOf(storage: Inst.Storage) Sema.Ty {
    return switch (storage) {
        .real, .realtime => .real,
        .integer, .time, .reg, .none => .integer,
        .string => .string,
    };
}

/// The constant value of body `b` in `unit`'s instance, or null.
pub fn foldBody(s: *Sema, unit: *Unit, b: Vir.Body) Allocator.Error!?eval.Const {
    var env = try envOf(s, unit);
    defer env.deinit();
    return env.body(b);
}

/// The constant value of `r` in `unit`'s instance (genvars bound as the
/// lowering has them), or null.
pub fn foldRef(s: *Sema, unit: *Unit, r: Inst.Ref) Allocator.Error!?eval.Const {
    return foldIn(s, unit, r, false);
}

/// `foldRef` read as a §3.4 shape: the root parameters it reads are filed
/// in `Zcu.shape_params`, so a card that sets one is a compile-time value.
pub fn foldShape(s: *Sema, unit: *Unit, r: Inst.Ref) Allocator.Error!?eval.Const {
    return foldIn(s, unit, r, true);
}

/// Interns a folded constant.
pub fn intern(s: *Sema, c: eval.Const) Allocator.Error!InternPool.Index {
    const index = try s.zcu.intern_pool.get(s.gpa, switch (c) {
        .int => |v| .{ .int = .{ .ty = .integer_type, .storage = .{ .small = v } } },
        .real => |v| .{ .float = v },
        .str => |t| .{ .str = try s.zcu.intern_pool.getString(s.gpa, t) },
    });
    assert(index != .none);
    return index;
}

/// The unit of instance `i`, or null (a primitive, or one not made yet).
pub fn unitOf(s: *Sema, i: Zcu.Instance.Index) ?*Unit {
    for (s.units.items) |*u| if (u.instance == i) return u;
    return null;
}

/// The declaration a header port names: an ANSI `io` itself, or the net a
/// non-ANSI port expression names. Null for a null or concatenated port.
pub fn portDecl(vir: *const Vir, p: Inst.Index) ?Inst.Index {
    const tags = vir.instructions.items(.tag);
    switch (tags[@backingInt(p)]) {
        .io => return canonical(vir, p),
        .port => {
            const port = payloadOf(vir, Inst.Port, p);
            const b = vir.body(port.value);
            if (b.len == 0) return null;
            const last = b[b.len - 1];
            if (tags[@backingInt(last)] != .decl_ref) return null;
            return canonical(vir, vir.instructions.items(.data)[@backingInt(last)].decl_tok.decl);
        },
        else => return null, // else: a header holds only ports and directions
    }
}

/// §3.2.2 an array variable (or §3.4.4 parameter) of type `ty` whose
/// dimensions are `dims_body`: a slot per element.
pub fn declareArray(s: *Sema, unit: *Unit, first: Inst.Index, dims_body: Vir.Body, ty: Sema.Ty) Allocator.Error!void {
    const vir = unit.vir;
    var env = try envOf(s, unit);
    defer env.deinit();
    env.shaping += 1;
    var dims: std.ArrayList([2]i64) = .empty;
    var cells: u64 = 1;
    for (vir.body(dims_body)) |d| {
        if (vir.instructions.items(.tag)[@backingInt(d)] != .range) continue;
        const bin = payloadOf(vir, Inst.Bin, d);
        // §3.2.2 "range bounds shall be constant expressions": the array
        // binds nothing, and a later select of it is E0309 (array.zig).
        const msb = ((try env.ref(bin.lhs)) orelse return s.fail(.E0308, unit.file, first.toRef(), "in the bounds of `{s}`", .{vir.string(nameOf(vir, first))})).asIntExact() orelse return;
        const lsb = ((try env.ref(bin.rhs)) orelse return s.fail(.E0308, unit.file, first.toRef(), "in the bounds of `{s}`", .{vir.string(nameOf(vir, first))})).asIntExact() orelse return;
        try dims.append(s.arena, .{ msb, lsb });
        cells = std.math.mul(u64, cells, @abs(msb - lsb) + 1) catch return s.fail(.E1015, unit.file, first.toRef(), "the array is too large", .{});
    }
    // Past `Air.array_slots_max` an array is one buffer slot: a real or
    // integer analog variable's only (a parameter, an event, a string, a
    // formal or a VPI-visible array keeps a slot per element).
    const buffer_ok = vir.instructions.items(.tag)[@backingInt(first)] == .variable and ty != .string and !s.zcu.vpi;
    const max: u64 = if (buffer_ok) buffer_cells_max else Air.array_slots_max;
    if (cells > max) return s.fail(.E1015, unit.file, first.toRef(), "the array has {d} elements, past {d}", .{ cells, max });
    if (s.zcu.instances.items(.parent)[@backingInt(unit.instance)] == .none) try @import("walk.zig").rootShapes(s, &env);
    const slots = try s.arena.alloc(Air.Inst.Index, Air.arraySlots(@intCast(cells)));
    for (slots) |*slot| slot.* = try addAlloc(s, ty);
    if (cells > 1) {
        // `addAlloc` mints them back to back: codegen indexes them as one slot.
        assert(@backingInt(slots[slots.len - 1]) - @backingInt(slots[0]) == slots.len - 1);
        try s.device.arrays.append(s.gpa, .{ .slot = slots[0], .count = @intCast(cells) });
    }
    try unit.binds.put(s.arena, first, .{ .array = .{ .slots = slots, .len = @intCast(cells), .dims = dims.items, .ty = ty } });
}

/// A `Zcu` instance as a device row's `instance` column.
pub fn rowInstance(i: Zcu.Instance.Index) Device.Instance {
    return @fromBackingInt(@backingInt(i));
}

/// The `InternPool` type of a value type.
pub fn typeIndex(ty: Sema.Ty) InternPool.Index {
    return switch (ty) {
        .real => .real_type,
        .integer => .integer_type,
        .string => .string_type,
    };
}

/// The name a declaring instruction declares (its payload's first word).
pub fn nameOf(vir: *const Vir, i: Inst.Index) Vir.String {
    const at = vir.instructions.items(.data)[@backingInt(i)].pl_node.payload_index;
    return @fromBackingInt(vir.extra[at]);
}

/// An evaluator over `unit`'s module with the instance's folded parameters.
pub fn envOf(s: *Sema, unit: *Unit) Allocator.Error!eval.Env {
    const zcu = s.zcu;
    const elems = zcu.intern_pool.indexToKey(zcu.instances.items(.params)[@backingInt(unit.instance)]).aggregate.elems;
    if (unit.layout == null) {
        unit.layout = try .init(s.arena, unit.vir, &.{ unit.module.params, unit.module.body });
        // A copy: the pool's storage moves as a fold interns.
        unit.values = try s.arena.dupe(InternPool.Index, elems);
    }
    var env: eval.Env = .initShared(s.gpa, s.arena, &zcu.intern_pool, unit.vir, &unit.layout.?, unit.values);
    errdefer env.deinit();
    if (builtin.mode == .debug) try checkLayout(s, unit, &env, elems);
    env.hier = zcu.instances.items(.hier)[@backingInt(unit.instance)];
    env.given_flags = zcu.instances.items(.given)[@backingInt(unit.instance)];
    return env;
}

/// Whether `eachItem` reports a generate scheme it cannot follow (§6.6):
/// the lowering walk reports, once per unit; every other walk of the same
/// body is silent.
pub const Report = enum(u1) { silent, report };

/// Calls `visitor.item(s, unit, i)` on each item of `body` in source order, with
/// generate schemes (§6.6) evaluated under `env` and unrolled, their
/// genvars bound in `env` and `unit.binds` while their bodies are visited.
/// A scheme that is not a constant expression is skipped (reported under
/// `.report`: E0428, and the loop rules E0417-E0420, E0486).
pub fn eachItem(s: *Sema, unit: *Unit, env: *eval.Env, body: Vir.Body, visitor: anytype, report: Report, depth: u32) Allocator.Error!void {
    const vir = unit.vir;
    if (depth > gen_depth_max) return;
    for (vir.body(body)) |i| switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .gen_block => {
            const gb = payloadOf(vir, Inst.GenBlock, i);
            const outer_path = s.gen_path;
            const iter = s.gen_iter;
            s.gen_iter = null;
            defer {
                s.gen_path = outer_path;
                s.gen_iter = iter;
            }
            const seg = if (iter) |k|
                try std.fmt.allocPrint(s.arena, "{s}[{d}]", .{ vir.string(gb.name), k })
            else
                vir.string(gb.name);
            s.gen_path = if (outer_path.len == 0) seg else try std.fmt.allocPrint(s.arena, "{s}.{s}", .{ outer_path, seg });
            try eachItem(s, unit, env, gb.body, visitor, report, depth + 1);
        },
        .gen_if => {
            const g = payloadOf(vir, Inst.GenIf, i);
            const c = (try env.body(g.cond)) orelse {
                try nonConstantScheme(s, unit, i, report);
                continue;
            };
            try eachItem(s, unit, env, if (c.isTrue()) g.then else g.@"else", visitor, report, depth + 1);
        },
        .gen_case => {
            const g = payloadOf(vir, Inst.GenCase, i);
            const operand = (try env.body(g.operand)) orelse {
                try nonConstantScheme(s, unit, i, report);
                continue;
            };
            var arm_body: ?Vir.Body = null;
            for (vir.list(Inst.Arm, g.arms)) |arm| {
                if (arm.flags.default and arm_body == null) arm_body = arm.body;
                for (vir.list(Inst.Ref, arm.values)) |l| {
                    const label = (try env.ref(l)) orelse continue;
                    const eq = @import("std_kernels").fold.binary(.eq, operand, label, null) orelse continue;
                    if (eq.isTrue()) {
                        arm_body = arm.body;
                        break;
                    }
                } else continue;
                break;
            }
            if (arm_body) |ab| try eachItem(s, unit, env, ab, visitor, report, depth + 1);
        },
        .gen_for => try genFor(s, unit, env, i, visitor, report, depth),
        else => try visitor.item(s, unit, i), // else: every other instruction takes the general case
    };
}

// ---- private ----

fn foldIn(s: *Sema, unit: *Unit, r: Inst.Ref, shape: bool) Allocator.Error!?eval.Const {
    var env = try envOf(s, unit);
    defer env.deinit();
    env.shaping = @intFromBool(shape);
    var it = unit.binds.iterator();
    while (it.next()) |e| if (e.value_ptr.* == .constant and unit.vir.instructions.items(.tag)[@backingInt(e.key_ptr.*)] == .genvar) {
        const c = s.zcu.intern_pool.indexToKey(e.value_ptr.constant);
        if (c == .int and c.int.storage == .small) try env.genvars.put(s.gpa, e.key_ptr.*, c.int.storage.small);
    };
    const v = try env.ref(r);
    if (shape and s.zcu.instances.items(.parent)[@backingInt(unit.instance)] == .none) try @import("walk.zig").rootShapes(s, &env);
    return v;
}

/// §6.6 "All expressions in generate schemes shall be constant
/// expressions": an if or case scheme that does not fold (E0428).
fn nonConstantScheme(s: *Sema, unit: *Unit, i: Inst.Index, report: Report) Allocator.Error!void {
    assert(@backingInt(i) < unit.vir.instructions.len);
    assert(unit.vir.instructions.items(.tag)[@backingInt(i)] != .gen_for);
    if (report == .report) try s.failRule(.{ .help = "a generate scheme may read parameters and genvars, not variables" }, .E0428, unit.file, i.toRef(), "", .{});
}

/// The declaration a `decl_ref` operand names (`canonical`), or null.
pub fn refDecl(vir: *const Vir, r: Inst.Ref) ?Inst.Index {
    const i = r.toIndex() orelse return null;
    if (vir.instructions.items(.tag)[@backingInt(i)] != .decl_ref) return null;
    return canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl);
}

/// §6.6.1 a loop generate scheme `i` (the old `analog/loop.zig`
/// `tryUnrollFor`): both assignments to one genvar (E0419), an
/// initialization that folds (E0417, E0486 for an x or z), a scheme that
/// ends (E0420, judged before any body is visited), a condition (E0418)
/// and an iteration (E0419, E0486) that fold. Each failure ends the scheme;
/// only `.report` names it.
fn genFor(s: *Sema, unit: *Unit, env: *eval.Env, i: Inst.Index, visitor: anytype, report: Report, depth: u32) Allocator.Error!void {
    const vir = unit.vir;
    const file = unit.file;
    const loud = report == .report;
    const g = payloadOf(vir, Inst.GenFor, i);
    const init = lastStore(vir, g.init) orelse return;
    const step = lastStore(vir, g.step) orelse return;
    const gv = refDecl(vir, init.lhs) orelse return;
    const name = vir.string(nameOf(vir, gv));
    // The old side's place for E0417-E0420: the condition's operator.
    const conds = vir.body(g.cond);
    const cond: Inst.Ref = if (conds.len != 0) conds[conds.len - 1].toRef() else i.toRef();
    const stepped = refDecl(vir, step.lhs);
    if (stepped == null or stepped.? != gv) {
        const other = if (stepped) |d| vir.string(nameOf(vir, d)) else "";
        if (loud) try s.fail(.E0419, file, step.lhs, "the iteration assigns `{s}`, and the initialization the genvar `{s}`: both shall assign the same genvar", .{ other, name });
        return;
    }
    // An enclosing scheme's value of the same genvar is no initial value.
    _ = env.genvars.remove(gv);
    _ = unit.binds.remove(gv);
    defer _ = env.genvars.remove(gv);
    defer _ = unit.binds.remove(gv);
    const genfor = @import("genfor.zig");
    const start = if (genfor.hasUnknown(vir, init.rhs, 0)) null else if (try env.ref(init.rhs)) |c| c.asIntExact() else null;
    if (start == null) {
        if (!loud) return;
        if (genfor.hasUnknown(vir, init.rhs, 0)) return s.fail(.E0486, file, init.rhs, "the initialization sets the genvar `{s}`", .{name});
        return s.fail(.E0417, file, cond, "initial value of `{s}`", .{name});
    }
    const step_x = genfor.hasUnknown(vir, step.rhs, 0);
    // §6.6.1 a scheme that never ends is refused before any body is visited.
    var seen: std.AutoHashMapUnmanaged(i64, void) = .empty;
    defer seen.deinit(s.gpa);
    var v = start.?;
    for (0..gen_loop_max) |_| {
        try bindGenvar(s, unit, env, gv, v);
        const c = (try env.body(g.cond)) orelse break;
        if (!c.isTrue()) break;
        if ((try seen.getOrPut(s.gpa, v)).found_existing) {
            if (loud) try s.fail(.E0420, file, cond, "`{s}` repeats the value {d}, so the loop never ends", .{ name, v });
            return;
        }
        v = (if (step_x) null else if (try env.ref(step.rhs)) |n| n.asIntExact() else null) orelse break;
    }
    const outer_iter = s.gen_iter;
    defer s.gen_iter = outer_iter;
    v = start.?;
    for (0..gen_loop_max) |_| {
        try bindGenvar(s, unit, env, gv, v);
        const c = (try env.body(g.cond)) orelse {
            if (loud) try s.fail(.E0418, file, cond, "", .{});
            return;
        };
        if (!c.isTrue()) return;
        s.gen_iter = v;
        try eachItem(s, unit, env, g.body, visitor, report, depth + 1);
        v = (if (step_x) null else if (try env.ref(step.rhs)) |n| n.asIntExact() else null) orelse {
            if (!loud) return;
            if (step_x) return s.fail(.E0486, file, step.rhs, "the iteration sets the genvar `{s}`", .{name});
            return s.fail(.E0419, file, cond, "", .{});
        };
    }
}

fn bindGenvar(s: *Sema, unit: *Unit, env: *eval.Env, gv: Inst.Index, v: i64) Allocator.Error!void {
    try env.genvars.put(s.gpa, gv, v);
    try unit.binds.put(s.arena, gv, .{ .constant = try intern(s, .{ .int = v }) });
}

/// Debug's oracle for `Unit.layout` and `Unit.values`: the environment
/// built afresh from the module's bodies, as every fold built it before
/// M9, names the same parameters at the same positions and the same aliases
/// in order, and the instance's values are still the cached ones.
fn checkLayout(s: *Sema, unit: *Unit, shared: *const eval.Env, elems: []const InternPool.Index) Allocator.Error!void {
    assert(std.mem.eql(InternPool.Index, shared.base, elems));
    var fresh: eval.Env = try .init(s.gpa, s.arena, &s.zcu.intern_pool, unit.vir, &.{ unit.module.params, unit.module.body });
    defer fresh.deinit();
    assert(!fresh.shared and shared.shared);
    assert(std.mem.eql(Inst.Index, fresh.positions.keys(), shared.positions.keys()));
    assert(std.mem.eql(u32, fresh.positions.values(), shared.positions.values()));
    assert(std.mem.eql(Inst.Index, fresh.aliases.items, shared.aliases.items));
    for (shared.positions.keys(), shared.positions.values()) |k, v| assert(shared.positions.get(k).? == v);
}

/// The main body: the prologue's slots, the entry assignments, `body`, and the `ret`.
fn finish(s: *Sema, body: []const Air.Inst.Index) Allocator.Error![]const Air.Inst.Index {
    const ret = try s.air.addUnOp(s.gpa, .ret, .fromIntern(.zero_real));
    const head = s.prologue.items.len + s.entry.items.len;
    const main = try s.arena.alloc(Air.Inst.Index, head + body.len + 1);
    @memcpy(main[0..s.prologue.items.len], s.prologue.items);
    @memcpy(main[s.prologue.items.len..head], s.entry.items);
    @memcpy(main[head..][0..body.len], body);
    main[main.len - 1] = ret;
    assert(main.len >= 1);
    return main;
}

/// One unit per module instance under the first root, in preorder; a UDP
/// instance has no analog half.
fn units(s: *Sema) Allocator.Error!void {
    const zcu = s.zcu;
    const ip = &zcu.intern_pool;
    for (0..zcu.instances.len) |k| {
        const index: Zcu.Instance.Index = @fromBackingInt(@intCast(k));
        const d = zcu.instances.items(.module)[k];
        if (k != 0 and zcu.instances.items(.parent)[k] == .none) break;
        const row = zcu.declRow(d);
        if (row.kind == .primitive) continue;
        const vir = zcu.fileVir(d.file);
        const parent = zcu.instances.items(.parent)[k];
        const prefix: []const u8 = if (parent == .none) "" else blk: {
            const pu = for (s.units.items) |*u| {
                if (u.instance == parent) break u;
            } else unreachable; // preorder: the parent's unit came first
            break :blk try std.fmt.allocPrint(s.arena, "{s}{s}.", .{ pu.prefix, ip.stringToSlice(zcu.instances.items(.name)[k]) });
        };
        try s.units.append(s.arena, .{
            .instance = index,
            .file = d.file,
            .vir = vir,
            .module = payloadOf(vir, Inst.Module, row.inst),
            .prefix = prefix,
        });
    }
}

/// §9.7.3 (D2-L): right after an `analog initial` body, inside its own
/// `analog$initial` guard, a second guard on `s.init_error` (set by that
/// same body's own `$error`, `syscall.zig`'s `markInitError`) mints a
/// `$fatal`: the message already printed, so this only stops the run past
/// initialization. A design with no `$error` in any `analog initial` body
/// never sets `s.init_error`, so this is a no-op and pays for nothing.
/// `syscall.task` is not called: there is no Vir instruction here for its
/// diagnostics to point at, so its `device.displays` row is appended
/// directly, the same shape `task` gives any other display task.
fn errorGuard(s: *Sema, b: *Block) Allocator.Error!void {
    if (s.init_error == .none) return;
    const flag = try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = s.init_error } });
    var then_b = b.child();
    then_b.conditional += 1;
    const call = try @import("expr.zig").call(s, &then_b, @backingInt(vams.SysFn.Tag.@"$fatal"), null, &.{
        .fromIntern(try intern(s, .{ .int = 1 })),
        .fromIntern(try intern(s, .{ .str = "an $error in analog initial: the simulation does not proceed past initialization" })),
    });
    try s.device.displays.append(s.gpa, .{ .name = try s.zcu.intern_pool.getString(s.gpa, "$fatal"), .call = call.toIndex().?, .file = .empty, .line = 0 });
    var else_b = b.child();
    try control.ifElse(s, b, flag, &then_b, &else_b);
}

/// Lowers `u`'s own analog blocks into `main` (its children's are lowered
/// in `run`'s order).
fn lowerUnit(s: *Sema, main: *Block, u: *Unit, depth: u32) Allocator.Error!void {
    assert(!u.lowered);
    u.lowered = true;
    const saved = main.unit;
    defer main.unit = saved;
    main.unit = u;
    var env = try envOf(s, u);
    defer env.deinit();
    try eachItem(s, u, &env, u.module.body, Lowering{ .main = main }, .report, depth);
    try @import("simprobe.zig").statements(s, main, u);
}

/// A body's last instruction as a `store`, or null.
fn lastStore(vir: *const Vir, b: Vir.Body) ?Inst.Bin {
    const insts = vir.body(b);
    if (insts.len == 0) return null;
    const last = insts[insts.len - 1];
    if (vir.instructions.items(.tag)[@backingInt(last)] != .store) return null;
    return payloadOf(vir, Inst.Bin, last);
}
