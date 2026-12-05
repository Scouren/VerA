//! The VPI object model of an analysed `.va` design: `Zcu.instances`, the
//! analog Sema's bindings (`Analysis.vpi`) and the device tables -> one
//! frozen `vpi_table` (`design`). Ports, nets (with their bits), variables
//! and parameters per instance; §11.6.2 natures and disciplines; §11.6.5 a
//! node per net of a continuous discipline; §11.6.6 every declared and
//! unnamed branch with its two §11.6.7 quantities and the contribution rows
//! behind them; §11.6.16 a row per user system call. Lists are emitted in
//! the order old `src/vpi/model_analog.zig` and `model_branches.zig` built
//! them, the oracle's iteration order.
//! Cites: VAMS-2023 §3.6, §5.4.1, §5.4.2, §11.6.1-§11.6.12, §11.6.16,
//! §12.32; IEEE 1364-2005 §26.3.3, §26.6.5.
//!
//! Contents:
//! - `pub fn design(arena: Allocator, in: vpi.Input) vpi.EmitError!Table`
//! - `pub fn emit(b: *Table.Builder, cx: *vpi.Ctx) vpi.EmitError!void`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const sema = @import("sema");
const std_sim = @import("std_sim");
const Air = @import("air");
const InternPool = @import("intern_pool");
const Table = @import("vpi_table");
const user = @import("vpi_user");
const vpi = @import("../vpi.zig");
const code = @import("code.zig");
const Zcu = sema.Zcu;
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Obj = Table.Obj;
const Device = Air.Device;
const Bind = sema.Sema.Bind;

/// The digital emitter's analog half: a `.v` design has none.
pub fn emit(b: *Table.Builder, cx: *vpi.Ctx) vpi.EmitError!void {
    _ = b;
    _ = cx;
}

/// The table of analysed design `in.analysis` (its `vpi` set).
pub fn design(arena: Allocator, in: vpi.Input) vpi.EmitError!Table {
    const an = in.analysis.?;
    const v = &(an.vpi orelse return error.Unsupported);
    var b: Table.Builder = .init(arena);
    var e: Emit = .{ .b = &b, .arena = arena, .in = in, .v = v, .dev = &an.device, .ip = &in.zcu.intern_pool };
    const n: u32 = @intCast(v.units.len);
    if (n == 0) return error.Unsupported;
    e.line_starts = try arena.alloc(?[]const u32, in.pp.files.len);
    @memset(e.line_starts, null);
    e.lists = try arena.alloc(Lists, n);
    @memset(e.lists, .{});
    e.port_objs = try arena.alloc([]Obj, n);

    // The vpiModule rows first, one per unit in `zcu.instances` order.
    const insts = in.zcu.instances.slice();
    for (v.units, 0..) |u, k| {
        const i = @backingInt(u.instance);
        try e.unit_of.put(arena, i, @intCast(k));
        const name = lastName(e.ip.stringToSlice(insts.items(.name)[i]));
        _ = try e.row(user.vpiModule, .none, .none, name, 0, i);
    }
    for (v.units, 0..) |u, k| {
        const m: Obj = @fromBackingInt(@as(u32, @intCast(k)));
        const parent = insts.items(.parent)[@backingInt(u.instance)];
        if (parent != .none) {
            const pk = e.unit_of.get(@backingInt(parent)).?;
            b.setScope(m, @fromBackingInt(pk));
            try e.lists[pk].children.append(arena, m);
        }
    }
    try e.natures();
    for (0..n) |k| try e.instance(@intCast(k));
    try e.nodes();
    try e.branches();
    for (0..n) |k| try e.highConns(@intCast(k));
    for (0..n) |k| try e.moduleLists(@intCast(k));
    try e.calls();
    for (0..n) |k| try e.processes(@intCast(k));
    for (0..n) |k| try e.declAttrs(@intCast(k));
    try e.attributeRows();
    try e.nameIndex();
    return b.finish(.{
        .n_modules = n,
        .top = &.{@fromBackingInt(0)},
        .disciplines = e.disc_objs.items,
        .natures = e.nature_objs.items,
        .search_up = true,
        .analog = true,
    });
}

// ---- private ----

/// One module's per-tag lists (old `model.Building`).
const Lists = struct {
    children: std.ArrayList(Obj) = .empty,
    ports: std.ArrayList(Obj) = .empty,
    nets: std.ArrayList(Obj) = .empty,
    regs: std.ArrayList(Obj) = .empty,
    params: std.ArrayList(Obj) = .empty,
    integers: std.ArrayList(Obj) = .empty,
    reals: std.ArrayList(Obj) = .empty,
    variables: std.ArrayList(Obj) = .empty,
    nodes: std.ArrayList(Obj) = .empty,
    branches: std.ArrayList(Obj) = .empty,
};

/// A net or port that may carry a node: its object, its unit and binding.
const Wire = struct { obj: Obj, k: u32, bind: Bind, is_net: bool };

/// A declaration of one unit, `(unit, first instruction)`.
const DeclKey = struct { k: u32, first: u32 };

/// A §5.4.2 unnamed branch's identity (old `UnnamedKey`).
const UnnamedKey = struct { k: u32, hi: u32, lo: u32 };

const Emit = struct {
    b: *Table.Builder,
    arena: Allocator,
    in: vpi.Input,
    v: *const sema.Sema.Vpi,
    dev: *const Device,
    ip: *const InternPool,
    line_starts: []?[]const u32 = &.{},
    lists: []Lists = &.{},
    /// Per unit, its header ports' objects by position (`.none` for a null port).
    port_objs: [][]Obj = &.{},
    unit_of: std.AutoHashMapUnmanaged(u32, u32) = .empty,
    /// Each declared object, by its declaration.
    decl_obj: std.AutoHashMapUnmanaged(DeclKey, Obj) = .empty,
    /// The nets and ports in old `addAnalog`'s node order (ports, then nets).
    wires: std.ArrayList(Wire) = .empty,
    nature_objs: std.ArrayList(Obj) = .empty,
    disc_objs: std.ArrayList(Obj) = .empty,
    nature_by: std.StringHashMapUnmanaged(Obj) = .empty,
    disc_by: std.StringHashMapUnmanaged(Obj) = .empty,
    /// Per discipline object, its flow and potential natures (`.none` for unbound).
    disc_flow: std.AutoHashMapUnmanaged(Obj, Obj) = .empty,
    disc_pot: std.AutoHashMapUnmanaged(Obj, Obj) = .empty,
    /// The disciplines declared `domain discrete`.
    discrete: std.AutoHashMapUnmanaged(Obj, void) = .empty,
    /// Per node object, its discipline; per scalar solver row, its first node object.
    node_disc: std.AutoHashMapUnmanaged(Obj, Obj) = .empty,
    node_of_row: std.AutoHashMapUnmanaged(u32, Obj) = .empty,
    /// Per named branch (`Device.Branch.Index`), its object; per branch object, its `branches` row.
    named_branch: std.AutoHashMapUnmanaged(u32, Obj) = .empty,
    branch_row: std.AutoHashMapUnmanaged(Obj, u32) = .empty,
    branch_disc: std.AutoHashMapUnmanaged(Obj, Obj) = .empty,
    names: std.ArrayList(Obj) = .empty,
    /// §4.4 each nature's access function name (`access = Vp`).
    nature_access: std.AutoHashMapUnmanaged(Obj, []const u8) = .empty,
    /// Each user call's row (`calls`), by (unit, its `call_sys`).
    call_obj: std.AutoHashMapUnmanaged(DeclKey, Obj) = .empty,
    /// §26.6.42 each decorated object's specs, made rows by `attributeRows`.
    attrs_of: std.AutoArrayHashMapUnmanaged(Obj, std.ArrayList(Pending)) = .empty,

    fn row(e: *Emit, vtype: c_int, class: Table.Class, scope: Obj, name: []const u8, size: u32, pl: u32) vpi.EmitError!Obj {
        return e.b.row(.{ .vtype = @intCast(vtype), .class = class, .scope = scope, .name = try e.b.str(name), .size = size, .payload = pl });
    }

    fn prop(e: *Emit, o: Obj, key: c_int, value: anytype) vpi.EmitError!void {
        const x: i32 = switch (@TypeOf(value)) {
            bool => @intFromBool(value),
            else => @intCast(value),
        };
        try e.b.prop(o, @intCast(key), x);
    }

    fn edge(e: *Emit, from: Obj, t: c_int, to: Obj) vpi.EmitError!void {
        if (to == .none) return; // "no such object": the reader answers NULL
        try e.b.edge(from, @intCast(t), to);
    }

    fn sized(e: *Emit, o: Obj, size: u32) vpi.EmitError!void {
        try e.prop(o, user.vpiScalar, size == 1);
        try e.prop(o, user.vpiVector, size > 1);
    }

    fn unitVir(e: *const Emit, k: u32) *const Vir {
        const d = e.in.zcu.instances.items(.module)[@backingInt(e.v.units[k].instance)];
        return e.in.zcu.fileVir(d.file);
    }

    fn unitFile(e: *const Emit, k: u32) Zcu.File.Index {
        return e.in.zcu.instances.items(.module)[@backingInt(e.v.units[k].instance)].file;
    }

    /// IEEE 1364-2005 §26.3.3: `o`'s line, where instruction `i` of `file` starts.
    fn line(e: *Emit, o: Obj, file: Zcu.File.Index, i: Inst.Index) vpi.EmitError!void {
        const x = e.in.zcu.fileVir(file);
        const tree = e.in.trees[@backingInt(file)];
        const data = x.instructions.items(.data)[@backingInt(i)];
        const tok: vams.Ast.TokenIndex = switch (Inst.dataKind(x.instructions.items(.tag)[@backingInt(i)])) {
            .pl_node => tree.nodeMainToken(data.pl_node.src_node),
            .un_node => tree.nodeMainToken(data.un_node.src_node),
            .decl_tok => data.decl_tok.src_tok,
            .str_tok => data.str_tok.src_tok,
            .int, .float, .str => return,
        };
        var cx: vpi.Ctx = .{ .in = e.in, .arena = e.arena, .module_of_instance = &.{}, .scope_obj = &.{}, .slot_obj = &.{}, .line_starts = e.line_starts };
        try vpi.locate(e.b, &cx, o, file, tree.tokenStart(tok));
    }

    fn nameable(e: *Emit, o: Obj) vpi.EmitError!void {
        if (e.b.rows.items(.name)[@backingInt(o)] == .empty) return;
        try e.names.append(e.arena, o);
    }

    /// §11.6.21 unit `k`'s analog blocks: a vpiAnalog process each, its
    /// statement and (§11.6.16-§11.6.20) the statements and expressions
    /// under it (old `code_module.analogBlocks`, `code_stmt.contrib`).
    fn processes(e: *Emit, k: u32) vpi.EmitError!void {
        const x = e.unitVir(k);
        const zcu = e.in.zcu;
        const d = zcu.instances.items(.module)[@backingInt(e.v.units[k].instance)];
        const mod = payload(x, Inst.Module, zcu.declRow(d).inst);
        const m: Obj = @fromBackingInt(k);
        var procs: std.ArrayList(Obj) = .empty;
        for (x.body(mod.body)) |i| {
            if (tag(x, i) != .analog) continue;
            const p = payload(x, Inst.Process, i);
            const body = try e.one(k, x, p.body, 0);
            const o = try e.row(user.vpiAnalog, .none, m, "", 0, 0);
            try e.edge(o, user.vpiStmt, body);
            try e.attach(o, k, i, x, p.attrs, false);
            try procs.append(e.arena, o);
        }
        try e.b.list(m, @intCast(user.vpiProcess), procs.items);
    }

    /// The statements of body `b`: a call another instruction reads is an
    /// operand, not a statement.
    fn statements(e: *Emit, x: *const Vir, b: Vir.Body) vpi.EmitError![]const Inst.Index {
        const insts = x.body(b);
        var used: std.AutoHashMapUnmanaged(Inst.Index, void) = .empty;
        for (insts) |i| {
            var buf: [3]Inst.Ref = undefined;
            for (sema.digital.vpi.operandsOf(x, i, &buf)) |r| if (r.toIndex()) |o| try used.put(e.arena, o, {});
            switch (tag(x, i)) {
                .store, .contrib => {
                    const bn = payload(x, Inst.Bin, i);
                    for ([_]Inst.Ref{ bn.lhs, bn.rhs }) |r| if (r.toIndex()) |o| try used.put(e.arena, o, {});
                },
                .condbr => if (payload(x, Inst.CondBr, i).cond.toIndex()) |o| try used.put(e.arena, o, {}),
                else => {}, // else: no other instruction has what `statements` looks for
            }
        }
        var out: std.ArrayList(Inst.Index) = .empty;
        for (insts) |i| switch (tag(x, i)) {
            .call_sys, .call => if (!used.contains(i)) try out.append(e.arena, i),
            .block, .condbr, .store, .contrib => try out.append(e.arena, i),
            else => {}, // else: an expression or a declaration
        };
        return out.items;
    }

    fn one(e: *Emit, k: u32, x: *const Vir, b: Vir.Body, depth: u32) vpi.EmitError!Obj {
        const items = try e.statements(x, b);
        return if (items.len == 0) .none else e.stmt(k, x, items[0], depth);
    }

    /// Statement `i`'s row and its children's; none for a form this model
    /// holds no object for.
    fn stmt(e: *Emit, k: u32, x: *const Vir, i: Inst.Index, depth: u32) vpi.EmitError!Obj {
        if (depth >= 1 << 12) return error.Unsupported;
        const m: Obj = @fromBackingInt(k);
        switch (tag(x, i)) {
            .block => {
                const blk = payload(x, Inst.Block, i);
                // AstGen's block carrying one statement's specs is that statement.
                const o = if (blk.flags.wrapper) try e.one(k, x, blk.body, depth + 1) else blk: {
                    const named = blk.name != .empty;
                    const o = try e.row(if (named) user.vpiNamedBegin else user.vpiBegin, .none, m, if (named) x.string(blk.name) else "", 0, 0);
                    var items: std.ArrayList(Obj) = .empty;
                    for (try e.statements(x, blk.body)) |s| {
                        const so = try e.stmt(k, x, s, depth + 1);
                        if (so != .none) try items.append(e.arena, so);
                    }
                    try e.b.list(o, @intCast(user.vpiStmt), items.items);
                    break :blk o;
                };
                try e.attach(o, k, i, x, blk.attrs, false);
                return o;
            },
            .store => {
                const bn = payload(x, Inst.Bin, i);
                const lhs = try e.expr(k, x, bn.lhs, depth + 1);
                const rhs = try e.expr(k, x, bn.rhs, depth + 1);
                const o = try e.row(user.vpiAssignment, .none, m, "", 0, 0);
                try e.edge(o, user.vpiLhs, lhs);
                try e.edge(o, user.vpiRhs, rhs);
                try e.prop(o, user.vpiBlocking, true);
                return o;
            },
            // §11.6.20 a contribution: its branch when the access names a
            // declared one, and whether that is its discipline's flow access.
            .contrib => {
                const bn = payload(x, Inst.Bin, i);
                const rhs = try e.expr(k, x, bn.rhs, depth + 1);
                var branch: Obj = .none;
                var flow = false;
                if (bn.lhs.toIndex()) |li| if (tag(x, li) == .call) {
                    const c = payload(x, Inst.Call, li);
                    const args = x.list(Inst.Ref, c.args);
                    if (args.len == 1) if (args[0].toIndex()) |ai| if (tag(x, ai) == .decl_ref) {
                        const br = e.decl_obj.get(.{ .k = k, .first = @backingInt(canonical(x, x.instructions.items(.data)[@backingInt(ai)].decl_tok.decl)) }) orelse .none;
                        if (br != .none and e.b.rows.items(.vtype)[@backingInt(br)] == user.vpiBranch) {
                            branch = br;
                            const callee = c.callee.toIndex().?;
                            const name = if (tag(x, callee) == .str_ref) x.string(x.instructions.items(.data)[@backingInt(callee)].str_tok.start) else "";
                            const disc = e.branch_disc.get(br) orelse .none;
                            if (disc != .none) if (e.nature_access.get(e.disc_flow.get(disc) orelse .none)) |acc| {
                                flow = std.mem.eql(u8, acc, name);
                            };
                        }
                    };
                };
                const o = try e.row(user.vpiContrib, .none, m, "", 0, 0);
                if (branch != .none) try e.edge(o, user.vpiBranch, branch);
                try e.edge(o, user.vpiRhs, rhs);
                try e.prop(o, user.vpiFlow, flow);
                try e.prop(o, user.vpiDirect, true);
                return o;
            },
            .condbr => {
                const c = payload(x, Inst.CondBr, i);
                const cond = try e.expr(k, x, c.cond, depth + 1);
                const then = try e.one(k, x, c.then, depth + 1);
                const has_else = c.@"else".len != 0;
                const els = if (has_else) try e.one(k, x, c.@"else", depth + 1) else Obj.none;
                const o = try e.row(if (has_else) user.vpiIfElse else user.vpiIf, .none, m, "", 0, 0);
                try e.edge(o, user.vpiCondition, cond);
                try e.edge(o, user.vpiStmt, then);
                if (has_else) try e.edge(o, user.vpiElseStmt, els);
                return o;
            },
            .call_sys => return e.sysCall(k, x, i, user.vpiSysTaskCall, depth),
            else => return .none, // else: no statement this model holds
        }
    }

    /// A system call: the user call's row (`calls`), else a built-in's.
    fn sysCall(e: *Emit, k: u32, x: *const Vir, i: Inst.Index, vtype: c_int, depth: u32) vpi.EmitError!Obj {
        if (e.call_obj.get(.{ .k = k, .first = @backingInt(i) })) |o| return o;
        const m: Obj = @fromBackingInt(k);
        const sc = payload(x, Inst.SysCall, i);
        var args: std.ArrayList(Obj) = .empty;
        for (x.list(Inst.Ref, sc.args)) |a| {
            const ao = try e.expr(k, x, a, depth + 1);
            if (ao != .none) try args.append(e.arena, ao);
        }
        const o = try e.row(vtype, .none, m, x.string(sc.name), 0, 0);
        try e.b.list(o, @intCast(user.vpiArgument), args.items);
        try e.line(o, e.unitFile(k), i);
        try e.attach(o, k, i, x, x.callAttrs(i), false);
        return o;
    }

    /// Expression `r`'s object: `argument`'s forms, an operation over its
    /// operands, a string constant, a system function call.
    fn expr(e: *Emit, k: u32, x: *const Vir, r: Inst.Ref, depth: u32) vpi.EmitError!Obj {
        if (depth >= 1 << 12) return error.Unsupported;
        const i = r.toIndex() orelse return .none;
        const m: Obj = @fromBackingInt(k);
        const tg = tag(x, i);
        const data = x.instructions.items(.data)[@backingInt(i)];
        const ops: []const Inst.Ref, const op: c_int = switch (tg) {
            .decl_ref, .int, .real, .call => return e.argument(k, x, m, r),
            .str => {
                const o = try e.row(user.vpiConstant, .none, .none, "", 0, 0);
                try e.prop(o, user.vpiConstType, user.vpiStringConst);
                return o;
            },
            .call_sys => return e.sysCall(k, x, i, user.vpiSysFuncCall, depth),
            .pos, .neg, .not, .bit_not, .red_and, .red_nand, .red_or, .red_nor, .red_xor, .red_xnor => .{ &.{data.un_node.operand}, code.opType(tg) },
            .add, .sub, .mul, .div, .mod, .pow, .shl, .shr, .ashl, .ashr, .lt, .gt, .lte, .gte, .eq, .neq, .case_eq, .case_neq, .bit_and, .bit_or, .bit_xor, .bit_xnor, .bool_and, .bool_or => blk: {
                const bn = payload(x, Inst.Bin, i);
                break :blk .{ try e.arena.dupe(Inst.Ref, &.{ bn.lhs, bn.rhs }), code.opType(tg) };
            },
            .ternary => blk: {
                const t = payload(x, Inst.Triple, i);
                break :blk .{ try e.arena.dupe(Inst.Ref, &.{ t.a, t.b, t.c }), user.vpiConditionOp };
            },
            else => return .none, // else: a form this model holds no object for
        };
        var items: std.ArrayList(Obj) = .empty;
        for (ops) |o_ref| {
            const o = try e.expr(k, x, o_ref, depth + 1);
            if (o != .none) try items.append(e.arena, o);
        }
        const o = try e.row(user.vpiOperation, .none, .none, "", 0, 0);
        try e.b.list(o, @intCast(user.vpiOperand), items.items);
        try e.prop(o, user.vpiOpType, op);
        try e.attach(o, k, i, x, x.callAttrs(i), false);
        return o;
    }

    /// §26.6.42 `list`'s specs as attributes of `o`, their values unit
    /// `k`'s folded ones for item `key`, in order; a name repeated keeps
    /// the later value (§3.8).
    fn attach(e: *Emit, o: Obj, k: u32, key: Inst.Index, x: *const Vir, list: Vir.List(Inst.Attr), def: bool) vpi.EmitError!void {
        const specs = x.list(Inst.Attr, list);
        if (specs.len == 0 or o == .none) return;
        var values: std.ArrayList(@FieldType(sema.Sema.VpiAttr, "value")) = .empty;
        for (e.v.units[k].attrs) |a| if (a.key == key) try values.append(e.arena, a.value);
        const gop = try e.attrs_of.getOrPut(e.arena, o);
        if (!gop.found_existing) gop.value_ptr.* = .empty;
        next: for (specs, 0..) |a, j| {
            const value = if (j < values.items.len) values.items[j] else null;
            const name = try e.b.str(x.string(a.name));
            for (gop.value_ptr.items) |*p| if (p.name == name and p.def == def) {
                p.value = value;
                continue :next;
            };
            try gop.value_ptr.append(e.arena, .{ .name = name, .def = def, .value = value });
        }
    }

    /// Unit `k`'s module's and its declarations' specs, and (in its parent)
    /// the instance's.
    fn declAttrs(e: *Emit, k: u32) vpi.EmitError!void {
        const zcu = e.in.zcu;
        const i = @backingInt(e.v.units[k].instance);
        const d = zcu.instances.items(.module)[i];
        const x = zcu.fileVir(d.file);
        const decl = zcu.declRow(d);
        const mod = payload(x, Inst.Module, decl.inst);
        const m: Obj = @fromBackingInt(k);
        try e.attach(m, k, decl.inst, x, mod.attrs, true);
        const parent = zcu.instances.items(.parent)[i];
        if (parent != .none) if (e.unit_of.get(@backingInt(parent))) |pk| if (zcu.instances.items(.src)[i].toIndex()) |src| {
            const px = e.unitVir(pk);
            if (tag(px, src) == .instance) try e.attach(m, pk, src, px, payload(px, Inst.Instance, src).attrs, false);
        };
        for ([_]Vir.Body{ mod.ports, mod.params, mod.body }) |b| for (x.body(b)) |it| {
            const list: Vir.List(Inst.Attr) = switch (tag(x, it)) {
                .io => payload(x, Inst.Io, it).attrs,
                .net => payload(x, Inst.Net, it).attrs,
                .variable => payload(x, Inst.Variable, it).attrs,
                .param => payload(x, Inst.Param, it).attrs,
                else => continue, // else: specs Vir keeps elsewhere, or none
            };
            const o = e.decl_obj.get(.{ .k = k, .first = @backingInt(canonical(x, it)) }) orelse continue;
            try e.attach(o, k, it, x, list, false);
        };
    }

    /// §26.6.42's vpiAttribute rows, each with vpiParent and
    /// vpiDefAttribute, and every decorated class's list (empty when none).
    fn attributeRows(e: *Emit) vpi.EmitError!void {
        const n = e.b.rows.len;
        for (0..n) |r| {
            const o: Obj = @fromBackingInt(@as(u32, @intCast(r)));
            if (!code.decoratedType(e.b.rows.items(.vtype)[r])) continue;
            const pending: []const Pending = if (e.attrs_of.get(o)) |l| l.items else &.{};
            const rows = try e.arena.alloc(Obj, pending.len);
            for (pending, rows) |p, *at| {
                var class: Table.Class = .none;
                var pl: u32 = 0;
                if (p.value) |v| switch (v) {
                    .int => |iv| {
                        class = .constant;
                        pl = try e.b.constant(@bitCast(std_sim.Program.Ty.int(32, true)), &.{@as(u32, @truncate(@as(u64, @bitCast(iv))))}, &.{0});
                    },
                    .real => |rv| {
                        class = .constant;
                        pl = try e.b.constant(@bitCast(std_sim.Program.Ty.real_ty), &.{@bitCast(rv)}, &.{0});
                    },
                    .str => {}, // ponytail: a string attribute value reads as none here
                };
                at.* = try e.b.row(.{ .vtype = @intCast(user.vpiAttribute), .class = class, .scope = .none, .name = p.name, .size = 0, .payload = pl });
                try e.b.edge(at.*, @intCast(user.vpiParent), o);
                try e.prop(at.*, user.vpiDefAttribute, p.def);
            }
            try e.b.list(o, @intCast(user.vpiAttribute), rows);
        }
    }

    /// One object per (scope, name), the later declaration winning.
    fn nameIndex(e: *Emit) vpi.EmitError!void {
        var index: std.AutoArrayHashMapUnmanaged(struct { Obj, Table.Str }, Obj) = .empty;
        const scopes = e.b.rows.items(.scope);
        const names = e.b.rows.items(.name);
        for (e.names.items) |o| try index.put(e.arena, .{ scopes[@backingInt(o)], names[@backingInt(o)] }, o);
        for (index.values()) |o| try e.b.nameable(o);
    }

    /// §11.6.2 every nature, then every discipline, in declaration order
    /// (the Annex D prelude's first), with the parent, child and user edges.
    fn natures(e: *Emit) vpi.EmitError!void {
        const zcu = e.in.zcu;
        const ip = e.ip;
        for (zcu.natures.keys(), zcu.natures.values()) |name_s, d| {
            const name = ip.stringToSlice(name_s);
            const o = try e.row(user.vpiNature, .none, .none, name, 0, 0);
            try e.nature_objs.append(e.arena, o);
            try e.nature_by.put(e.arena, name, o);
            const x = zcu.fileVir(d.file);
            for (x.list(Inst.Attr, payload(x, Inst.Nature, zcu.declRow(d).inst).attrs)) |a| {
                if (!std.mem.eql(u8, x.string(a.name), "access")) continue;
                const b = x.body(a.value);
                if (b.len == 0 or tag(x, b[b.len - 1]) != .str_ref) continue;
                try e.nature_access.put(e.arena, o, x.string(x.instructions.items(.data)[@backingInt(b[b.len - 1])].str_tok.start));
            }
        }
        for (zcu.disciplines.keys(), zcu.disciplines.values()) |name_s, d| {
            const name = ip.stringToSlice(name_s);
            const o = try e.row(user.vpiDiscipline, .none, .none, name, 0, 0);
            try e.disc_objs.append(e.arena, o);
            try e.disc_by.put(e.arena, name, o);
            const x = zcu.fileVir(d.file);
            const dd = payload(x, Inst.Discipline, zcu.declRow(d).inst);
            var flow: Obj = .none;
            var pot: Obj = .none;
            for (x.list(Inst.DisciplineItem, dd.items)) |item| switch (item.kind) {
                .potential => pot = e.nature_by.get(x.string(item.name)) orelse .none,
                .flow => flow = e.nature_by.get(x.string(item.name)) orelse .none,
                .domain => if (std.mem.eql(u8, x.string(item.name), "discrete")) try e.discrete.put(e.arena, o, {}),
                .potential_attr, .flow_attr, .attr => {},
            };
            try e.disc_flow.put(e.arena, o, flow);
            try e.disc_pot.put(e.arena, o, pot);
            try e.edge(o, user.vpiFlowNature, flow);
            try e.edge(o, user.vpiPotentialNature, pot);
        }
        // §3.6.1.1 a derived nature's parent: a nature by name, or A.1.6's
        // `discipline . potential|flow`, the nature that side binds.
        var parent_of: std.AutoHashMapUnmanaged(Obj, Obj) = .empty;
        for (zcu.natures.values(), e.nature_objs.items) |d, o| {
            const x = zcu.fileVir(d.file);
            const nd = payload(x, Inst.Nature, zcu.declRow(d).inst);
            const pname = x.string(nd.parent);
            if (pname.len == 0) continue;
            const parent: Obj = switch (nd.flags.parent_kind) {
                .none => e.nature_by.get(pname) orelse .none,
                .potential => if (e.disc_by.get(pname)) |di| e.disc_pot.get(di).? else .none,
                .flow => if (e.disc_by.get(pname)) |di| e.disc_flow.get(di).? else .none,
            };
            if (parent == .none) continue;
            try parent_of.put(e.arena, o, parent);
            try e.edge(o, user.vpiParent, parent);
        }
        for (e.nature_objs.items) |at| {
            var kids: std.ArrayList(Obj) = .empty;
            for (e.nature_objs.items) |other| if (parent_of.get(other) == at) try kids.append(e.arena, other);
            var users: std.ArrayList(Obj) = .empty;
            for (e.disc_objs.items) |di| if (e.disc_flow.get(di).? == at or e.disc_pot.get(di).? == at) try users.append(e.arena, di);
            try e.b.list(at, @intCast(user.vpiChild), kids.items);
            try e.b.list(at, @intCast(user.vpiDiscipline), users.items);
        }
    }

    /// One instance: its module row's props, its ports, then its body's
    /// nets, variables, parameters and declared branches in source order.
    fn instance(e: *Emit, k: u32) vpi.EmitError!void {
        const zcu = e.in.zcu;
        const u = &e.v.units[k];
        const i = @backingInt(u.instance);
        const d = zcu.instances.items(.module)[i];
        const x = zcu.fileVir(d.file);
        const decl = zcu.declRow(d);
        const m: Obj = @fromBackingInt(k);
        const parent = zcu.instances.items(.parent)[i];
        try e.prop(m, user.vpiTopModule, parent == .none);
        try e.prop(m, user.vpiArray, false);
        const def = try e.b.str(x.string(decl.name));
        try e.b.strProp(m, vpi.strKey(user.vpiDefName), def);
        try e.b.strProp(m, vpi.strKey(user.vpiCell), def);
        try e.b.strProp(m, vpi.strKey(user.vpiLibrary), try e.b.str(zcu.libraryOf(d)));
        try e.nameable(m);
        // §11.6.1: an instance is where the module is used (its `u1(...)`).
        if (zcu.instances.items(.src)[i].toIndex()) |src| try e.line(m, zcu.instances.items(.module)[@backingInt(parent)].file, src);
        const mod = payload(x, Inst.Module, decl.inst);
        try e.ports(k, x, d.file, mod);
        var at: usize = 0; // the parameter's position in `Instance.params`
        for ([_]Vir.Body{ mod.params, mod.body }) |body| for (x.body(body)) |it| switch (x.instructions.items(.tag)[@backingInt(it)]) {
            .param => {
                defer at += 1;
                try e.param(k, x, d.file, it, at);
            },
            .net => try e.net(k, x, d.file, it),
            .variable => try e.variable(k, x, d.file, it),
            .branch => try e.declBranch(k, x, d.file, it),
            else => {}, // else: no other item is an object here
        };
    }

    /// IEEE 1364-2005 §26.6.5 the module's ports, in its list of ports' order.
    fn ports(e: *Emit, k: u32, x: *const Vir, file: Zcu.File.Index, mod: Inst.Module) vpi.EmitError!void {
        const u = &e.v.units[k];
        const m: Obj = @fromBackingInt(k);
        const header = x.body(mod.ports);
        e.port_objs[k] = try e.arena.alloc(Obj, header.len);
        for (header, e.port_objs[k], 0..) |pt, *slot, index| {
            slot.* = .none;
            const name = switch (tag(x, pt)) {
                .io => x.string(payload(x, Inst.Io, pt).name),
                .port => x.string(payload(x, Inst.Port, pt).name),
                else => continue, // else: a header holds only ports and port declarations
            };
            if (name.len == 0) continue;
            const first = portDecl(x, pt);
            const bind: ?Bind = if (first) |f| u.bindOf(f) else null;
            const size: u32 = if (bind) |bd| bindSize(bd) else 1;
            const o = try e.row(user.vpiPort, .none, m, name, size, 0);
            slot.* = o;
            try e.prop(o, user.vpiDirection, direction(x, mod, first));
            try e.prop(o, user.vpiPortIndex, index);
            try e.sized(o, size);
            try e.line(o, file, pt);
            try e.nameable(o);
            try e.lists[k].ports.append(e.arena, o);
            if (first) |f| try e.decl_obj.put(e.arena, .{ .k = k, .first = @backingInt(f) }, o);
            // A top-level port is its own net (old `addAnalog`): a node of
            // its own; a child's is the parent's net, which has one.
            if (k == 0) if (bind) |bd| try e.wires.append(e.arena, .{ .obj = o, .k = k, .bind = bd, .is_net = false });
        }
    }

    /// §11.6.8 a net that is not a port, with its §3.6.3 bits.
    fn net(e: *Emit, k: u32, x: *const Vir, file: Zcu.File.Index, i: Inst.Index) vpi.EmitError!void {
        const first = canonical(x, i);
        if (first != i) return; // a later declaration of the same net
        if (e.decl_obj.contains(.{ .k = k, .first = @backingInt(first) })) return;
        const nt = payload(x, Inst.Net, i);
        const bind = e.v.units[k].bindOf(first) orelse return;
        const size = bindSize(bind);
        const m: Obj = @fromBackingInt(k);
        const name = x.string(nt.name);
        const o = try e.row(user.vpiNet, .none, m, name, size, 0);
        if (netType(nt.flags.net)) |t| try e.prop(o, user.vpiNetType, t);
        try e.prop(o, user.vpiImplicitDecl, false);
        try e.prop(o, user.vpiArray, false);
        try e.sized(o, size);
        try e.line(o, file, i);
        try e.nameable(o);
        try e.decl_obj.put(e.arena, .{ .k = k, .first = @backingInt(first) }, o);
        try e.lists[k].nets.append(e.arena, o);
        try e.wires.append(e.arena, .{ .obj = o, .k = k, .bind = bind, .is_net = true });
        // IEEE 1364-2005 §26.6.6 Details a: the bits from the msb.
        if (bind != .vector or size < 2) return e.b.list(o, @intCast(user.vpiBit), &.{});
        const vec = bind.vector;
        const out = try e.arena.alloc(Obj, size);
        const step: i64 = if (vec.msb >= vec.lsb) -1 else 1;
        for (out, 0..) |*bit, j| {
            const index = vec.msb + step * @as(i64, @intCast(j));
            const c = try e.constInt(m, index);
            bit.* = try e.row(user.vpiNetBit, .none, m, try std.fmt.allocPrint(e.arena, "{s}[{d}]", .{ name, index }), 1, 0);
            try e.b.edge(bit.*, @intCast(user.vpiParent), o);
            try e.b.edge(bit.*, @intCast(user.vpiIndex), c);
            try e.line(bit.*, file, i);
            try e.nameable(bit.*);
        }
        try e.b.list(o, @intCast(user.vpiBit), out);
    }

    /// §11.6.9/§11.6.10 a reg, integer or real variable (arrays: not modelled).
    fn variable(e: *Emit, k: u32, x: *const Vir, file: Zcu.File.Index, i: Inst.Index) vpi.EmitError!void {
        const first = canonical(x, i);
        if (first != i or e.decl_obj.contains(.{ .k = k, .first = @backingInt(first) })) return;
        const va = payload(x, Inst.Variable, i);
        // ponytail: arrays are not modelled here; add the §11.6.11 rows when a fixture reads one.
        if (va.dims.len != 0) return;
        const m: Obj = @fromBackingInt(k);
        const name = x.string(va.name);
        const l = &e.lists[k];
        const o = switch (va.flags.storage) {
            .reg, .none => blk: {
                const size = rangeWidth(x, va.range);
                const o = try e.row(user.vpiReg, .none, m, name, size, 0);
                try e.prop(o, user.vpiSigned, va.flags.signed);
                try e.prop(o, user.vpiIsMemory, false);
                if (size != 0) try e.sized(o, size);
                try l.regs.append(e.arena, o);
                break :blk o;
            },
            .integer => blk: {
                const o = try e.row(user.vpiIntegerVar, .none, m, name, 32, 0);
                try e.prop(o, user.vpiSigned, false);
                try e.sized(o, 32);
                try l.integers.append(e.arena, o);
                try l.variables.append(e.arena, o);
                break :blk o;
            },
            .real => blk: {
                const o = try e.row(user.vpiRealVar, .none, m, name, 64, 0);
                try e.sized(o, 64);
                try l.reals.append(e.arena, o);
                try l.variables.append(e.arena, o);
                break :blk o;
            },
            .realtime, .time, .string => return, // not an object of old's analog model
        };
        try e.prop(o, user.vpiAutomatic, false);
        try e.prop(o, user.vpiArray, false);
        try e.line(o, file, i);
        try e.nameable(o);
        try e.decl_obj.put(e.arena, .{ .k = k, .first = @backingInt(first) }, o);
    }

    /// §11.6.12 a parameter or localparam, its value the instance's folded one.
    fn param(e: *Emit, k: u32, x: *const Vir, file: Zcu.File.Index, i: Inst.Index, at: usize) vpi.EmitError!void {
        const pm = payload(x, Inst.Param, i);
        if (pm.flags.kind == .specparam) return;
        const m: Obj = @fromBackingInt(k);
        const elems = e.ip.indexToKey(e.in.zcu.instances.items(.params)[@backingInt(e.v.units[k].instance)]).aggregate.elems;
        const value: InternPool.Index = if (at < elems.len) elems[at] else .none;
        const o = if (try e.constOf(value)) |c|
            try e.row(user.vpiParameter, .constant, m, x.string(pm.name), 0, c)
        else
            try e.row(user.vpiParameter, .none, m, x.string(pm.name), 0, 0);
        try e.prop(o, user.vpiLocalParam, pm.flags.local or pm.flags.kind == .localparam);
        switch (pm.flags.storage) {
            .real, .realtime => try e.prop(o, user.vpiConstType, user.vpiRealConst),
            .integer, .time => try e.prop(o, user.vpiConstType, user.vpiIntConst),
            .string => try e.prop(o, user.vpiConstType, user.vpiStringConst),
            .none, .reg => {}, // NOTYPE: its constant type follows its value
        }
        try e.line(o, file, i);
        try e.nameable(o);
        try e.decl_obj.put(e.arena, .{ .k = k, .first = @backingInt(canonical(x, i)) }, o);
        try e.lists[k].params.append(e.arena, o);
    }

    /// A folded value as a `consts` row (int: 32-bit signed; real), or
    /// null for one with no number (a string, an undefined value).
    fn constOf(e: *Emit, value: InternPool.Index) vpi.EmitError!?u32 {
        if (value == .none) return null;
        return switch (e.ip.indexToKey(value)) {
            .float => |f| try e.b.constant(@bitCast(std_sim.Program.Ty.real_ty), &.{@bitCast(f)}, &.{0}),
            .int => |n| switch (n.storage) {
                .small => |s| try e.b.constant(@bitCast(std_sim.Program.Ty.int(32, true)), &.{@as(u32, @truncate(@as(u64, @bitCast(s))))}, &.{0}),
                else => null,
            },
            else => null,
        };
    }

    /// A decimal 32-bit vpiConstant of `value`.
    fn constInt(e: *Emit, scope: Obj, value: i64) vpi.EmitError!Obj {
        const c = try e.b.constant(@bitCast(std_sim.Program.Ty.int(32, true)), &.{@as(u32, @truncate(@as(u64, @bitCast(value))))}, &.{0});
        const o = try e.row(user.vpiConstant, .constant, scope, "", 32, c);
        try e.prop(o, user.vpiConstType, user.vpiDecConst);
        try e.sized(o, 32);
        return o;
    }

    /// §11.6.6 a declared branch (a §3.12.1 port branch: not modelled).
    fn declBranch(e: *Emit, k: u32, x: *const Vir, file: Zcu.File.Index, i: Inst.Index) vpi.EmitError!void {
        const first = canonical(x, i);
        if (first != i) return;
        const bind = e.v.units[k].bindOf(first) orelse return;
        if (bind != .branch or bind.branch == .unnamed) return;
        const o = try e.row(user.vpiBranch, .branch, @fromBackingInt(k), x.string(payload(x, Inst.Branch, i).name), 1, 0);
        try e.named_branch.put(e.arena, @backingInt(bind.branch), o);
        try e.line(o, file, i);
        try e.nameable(o);
        try e.decl_obj.put(e.arena, .{ .k = k, .first = @backingInt(first) }, o);
    }

    /// §11.6.5 one node per net (or top-level port) of a continuous
    /// discipline, ports first; net -> node, node ->> net.
    fn nodes(e: *Emit) vpi.EmitError!void {
        for (e.wires.items) |w| {
            const r: u32 = switch (w.bind) {
                .node => |nd| @backingInt(nd),
                .vector => |vec| if (vec.len != 0) @backingInt(e.v.units[w.k].vec_rows[vec.first]) else continue,
                else => continue, // else: a parameter or slot names no net
            };
            if (r >= e.dev.nodes.len) continue; // ground: no row, no discipline here
            const dname = e.ip.stringToSlice(e.dev.nodes.items(.discipline)[r]);
            const di = e.disc_by.get(dname) orelse continue;
            if (e.discrete.contains(di)) continue;
            const src = e.b.rows.get(@backingInt(w.obj));
            const o = try e.b.row(.{ .vtype = @intCast(user.vpiNode), .class = .node, .scope = src.scope, .name = src.name, .size = src.size, .payload = r });
            try e.sized(o, src.size);
            try e.edge(o, user.vpiDiscipline, di);
            try e.b.list(o, @intCast(user.vpiNet), if (w.is_net) &.{w.obj} else &.{});
            try e.edge(w.obj, user.vpiNode, o);
            if (w.is_net) try e.edge(w.obj, user.vpiDiscipline, di);
            try e.node_disc.put(e.arena, o, di);
            if (w.bind == .node) {
                const g = try e.node_of_row.getOrPut(e.arena, r);
                if (!g.found_existing) g.value_ptr.* = o;
            }
            try e.lists[w.k].nodes.append(e.arena, o);
        }
    }

    /// §11.6.6 the declared branches in declaration order, then (§5.4.2)
    /// each instance's unnamed branch per node pair a contribution names;
    /// each bound to its contribution rows.
    fn branches(e: *Emit) vpi.EmitError!void {
        const db = e.dev.branches.slice();
        var it = e.named_branch.iterator();
        var named: std.ArrayList(struct { u32, Obj }) = .empty;
        while (it.next()) |kv| try named.append(e.arena, .{ kv.key_ptr.*, kv.value_ptr.* });
        std.mem.sortUnstable(@TypeOf(named.items[0]), named.items, {}, struct {
            fn lt(_: void, a: @TypeOf(named.items[0]), b: @TypeOf(named.items[0])) bool {
                return @backingInt(a[1]) < @backingInt(b[1]);
            }
        }.lt);
        var br: std.ArrayList(Table.Branch) = .empty;
        for (named.items) |nb| {
            const r = nb[0] - 1;
            const k = e.unit_of.get(@backingInt(db.items(.instance)[r])) orelse 0;
            try e.addBranch(nb[1], k, db.items(.hi)[r], db.items(.lo)[r], &br);
        }
        var unnamed: std.AutoHashMapUnmanaged(UnnamedKey, Obj) = .empty;
        const c = e.dev.contributions.slice();
        const sh = e.dev.shares.slice();
        for (0..c.len) |idx| {
            const hi = c.items(.hi)[idx];
            const lo = c.items(.lo)[idx];
            const bi = c.items(.branch)[idx];
            const access = c.items(.access)[idx];
            if (bi != .unnamed) {
                // A named branch's row is that branch's alone (§5.6.8.2).
                const o = e.named_branch.get(@backingInt(bi)) orelse continue;
                const at = &br.items[e.branch_row.get(o).?];
                bindRow(at, access, idx, Table.none);
                at.flags.flow_neg = at.hi != rowOf(hi);
                continue;
            }
            // §5.4.2 the opener's unnamed branch, then (§5.4.1, V9c) each
            // other instance's that writes the row too, each with its share.
            var it_k: usize = 0;
            while (it_k <= sh.len) : (it_k += 1) {
                const inst, const share: u32 = if (it_k == 0) .{ c.items(.instance)[idx], shareOf(sh, @intCast(idx), c.items(.instance)[idx]) } else blk: {
                    const j = it_k - 1;
                    if (@backingInt(sh.items(.row)[j]) != idx or sh.items(.instance)[j] == c.items(.instance)[idx]) continue;
                    break :blk .{ sh.items(.instance)[j], @intCast(j) };
                };
                const k = e.unit_of.get(@backingInt(inst)) orelse 0;
                const g = try unnamed.getOrPut(e.arena, .{ .k = k, .hi = @backingInt(hi), .lo = @backingInt(lo) });
                if (!g.found_existing) {
                    g.value_ptr.* = try e.row(user.vpiBranch, .branch, @fromBackingInt(k), "", 1, 0);
                    try e.addBranch(g.value_ptr.*, k, hi, lo, &br);
                }
                bindRow(&br.items[e.branch_row.get(g.value_ptr.*).?], access, idx, share);
            }
        }
        for (br.items) |x| _ = try e.b.branch(x);
    }

    /// Branch object `o` of unit `k` over node rows `hi`, `lo`: its
    /// `branches` row, its terminals and discipline, then its flow and
    /// potential quantities (§11.6.7).
    fn addBranch(e: *Emit, o: Obj, k: u32, hi: Device.Node.Index, lo: Device.Node.Index, br: *std.ArrayList(Table.Branch)) vpi.EmitError!void {
        const r: u32 = @intCast(br.items.len);
        e.b.rows.items(.payload)[@backingInt(o)] = r;
        try e.branch_row.put(e.arena, o, r);
        try br.append(e.arena, .{ .hi = rowOf(hi), .lo = rowOf(lo), .contrib_pot = Table.none, .contrib_flow = Table.none, .share = Table.none, .flags = .{} });
        const pos = e.node_of_row.get(rowOf(hi)) orelse .none;
        const neg = e.node_of_row.get(rowOf(lo)) orelse .none;
        const named = e.b.rows.items(.name)[@backingInt(o)] != .empty;
        // A declared branch is of its positive terminal's discipline; an
        // unnamed one of either terminal's.
        const disc: Obj = if (pos != .none) e.node_disc.get(pos).? else if (!named and neg != .none) e.node_disc.get(neg).? else .none;
        try e.branch_disc.put(e.arena, o, disc);
        try e.sized(o, 1);
        try e.edge(o, user.vpiPosNode, pos);
        try e.edge(o, user.vpiNegNode, neg);
        try e.edge(o, user.vpiDiscipline, disc);
        const m: Obj = @fromBackingInt(k);
        const qf = try e.row(user.vpiQuantity, .quantity, m, "", 1, r);
        const qp = try e.row(user.vpiQuantity, .quantity, m, "", 1, r);
        for ([_]Obj{ qf, qp }, [_]bool{ true, false }) |q, flow| {
            try e.prop(q, Table.k.quantity_flow, flow);
            try e.sized(q, 1);
            try e.edge(q, user.vpiBranch, o);
            if (disc != .none) try e.edge(q, user.vpiNature, (if (flow) e.disc_flow else e.disc_pot).get(disc).?);
        }
        try e.edge(o, user.vpiFlow, qf);
        try e.edge(o, user.vpiPotential, qp);
        try e.lists[k].branches.append(e.arena, o);
    }

    /// IEEE 1364-2005 §26.6.5 port -> vpiHighConn: the object the
    /// instance's connection names in the parent, when it names one.
    fn highConns(e: *Emit, k: u32) vpi.EmitError!void {
        const zcu = e.in.zcu;
        const i = @backingInt(e.v.units[k].instance);
        const parent = zcu.instances.items(.parent)[i];
        if (parent == .none) return;
        const pk = e.unit_of.get(@backingInt(parent)) orelse return;
        const px = e.unitVir(pk);
        const run = zcu.instances.items(.ports)[i];
        const actuals = zcu.ports.items(.actual)[run.start..][0..run.len];
        for (actuals, 0..) |a, j| {
            if (j >= e.port_objs[k].len or e.port_objs[k][j] == .none) continue;
            const ai = a.toIndex() orelse continue;
            if (tag(px, ai) != .decl_ref) continue;
            const first = canonical(px, px.instructions.items(.data)[@backingInt(ai)].decl_tok.decl);
            const high = e.decl_obj.get(.{ .k = pk, .first = @backingInt(first) }) orelse continue;
            try e.b.edge(e.port_objs[k][j], @intCast(user.vpiHighConn), high);
        }
    }

    fn moduleLists(e: *Emit, k: u32) vpi.EmitError!void {
        const m: Obj = @fromBackingInt(k);
        const s = &e.lists[k];
        const b = e.b;
        const rows = [_]struct { c_int, []const Obj }{
            .{ user.vpiModule, s.children.items },
            .{ user.vpiInternalScope, s.children.items },
            .{ user.vpiPort, s.ports.items },
            .{ user.vpiNet, s.nets.items },
            .{ user.vpiReg, s.regs.items },
            .{ user.vpiParameter, s.params.items },
            .{ user.vpiIntegerVar, s.integers.items },
            .{ user.vpiRealVar, s.reals.items },
            .{ user.vpiMemory, &.{} },
            .{ user.vpiRegArray, &.{} },
            .{ user.vpiNetArray, &.{} },
            .{ user.vpiVariables, s.variables.items },
            .{ user.vpiModuleArray, &.{} },
            .{ user.vpiNode, s.nodes.items },
            .{ user.vpiBranch, s.branches.items },
            .{ user.vpiGenScopeArray, &.{} },
        };
        for (rows) |r| try b.list(m, @intCast(r[0]), r[1]);
        for (vpi.code_tags) |t| try b.list(m, @intCast(t), &.{});
        // IEEE 1364-2005 §26.6.5 port -> vpiLowConn: the declaration of the
        // port's name in the module (old `model.lowConn`: a node too).
        const names = b.rows.items(.name);
        for (s.ports.items) |pt| {
            const low = find: for ([_][]const Obj{ s.nets.items, s.regs.items, s.integers.items, s.reals.items, s.variables.items, s.nodes.items }) |list| {
                for (list) |o| if (names[@backingInt(o)] == names[@backingInt(pt)]) break :find o;
            } else continue;
            try b.edge(pt, @intCast(user.vpiLowConn), low);
        }
    }

    /// §11.6.16 a call row per `device.systf` row (payload: that row),
    /// ordered by instance then source, with its arguments.
    fn calls(e: *Emit) vpi.EmitError!void {
        const n = e.v.calls.len;
        const order = try e.arena.alloc(u32, n);
        for (order, 0..) |*o, i| o.* = @intCast(i);
        const Ctx = struct {
            e: *const Emit,
            fn lt(cx: @This(), a: u32, b: u32) bool {
                const ca = cx.e.v.calls[a];
                const cb = cx.e.v.calls[b];
                const ka = cx.e.unit_of.get(@backingInt(ca.instance)) orelse 0;
                const kb = cx.e.unit_of.get(@backingInt(cb.instance)) orelse 0;
                if (ka != kb) return ka < kb;
                if (ca.src != cb.src) return @backingInt(ca.src) < @backingInt(cb.src);
                return a < b;
            }
        };
        std.mem.sort(u32, order, Ctx{ .e = e }, Ctx.lt);
        for (order) |row_k| {
            const c = e.v.calls[row_k];
            const k = e.unit_of.get(@backingInt(c.instance)) orelse continue;
            const m: Obj = @fromBackingInt(k);
            const x = e.unitVir(k);
            const sc = payload(x, Inst.SysCall, c.src);
            const o = try e.row(if (c.task) user.vpiSysTaskCall else user.vpiSysFuncCall, .systf, m, x.string(sc.name), 0, row_k);
            try e.call_obj.put(e.arena, .{ .k = k, .first = @backingInt(c.src) }, o);
            try e.line(o, e.unitFile(k), c.src);
            var args: std.ArrayList(Obj) = .empty;
            for (x.list(Inst.Ref, sc.args)) |a| {
                const ao = try e.argument(k, x, m, a);
                if (ao != .none) try args.append(e.arena, ao);
            }
            try e.b.list(o, @intCast(user.vpiArgument), args.items);
        }
    }

    /// A call argument's object: the declared object a name denotes, a
    /// literal's constant, an access function call; `.none` for any other
    /// form (old `code_expr.exprObj` builds those with V6's walk).
    fn argument(e: *Emit, k: u32, x: *const Vir, m: Obj, a: Inst.Ref) vpi.EmitError!Obj {
        const i = a.toIndex() orelse return .none;
        const data = x.instructions.items(.data)[@backingInt(i)];
        switch (tag(x, i)) {
            .decl_ref => return e.decl_obj.get(.{ .k = k, .first = @backingInt(canonical(x, data.decl_tok.decl)) }) orelse .none,
            .int => return e.constInt(m, @bitCast(data.int)),
            .real => {
                const c = try e.b.constant(@bitCast(std_sim.Program.Ty.real_ty), &.{@bitCast(data.float)}, &.{0});
                const o = try e.row(user.vpiConstant, .constant, m, "", 64, c);
                try e.prop(o, user.vpiConstType, user.vpiRealConst);
                try e.sized(o, 64);
                return o;
            },
            // §4.4 an access function: a call whose callee no declaration
            // resolves (`V(p, n)`, `Vp(b1)`).
            .call => {
                const c = payload(x, Inst.Call, i);
                const callee = c.callee.toIndex() orelse return .none;
                if (tag(x, callee) != .str_ref) return .none;
                const name = x.string(x.instructions.items(.data)[@backingInt(callee)].str_tok.start);
                const o = try e.row(user.vpiAccessFunc, .none, m, name, 0, 0);
                const args = x.list(Inst.Ref, c.args);
                if (args.len == 1) if (args[0].toIndex()) |ai| if (tag(x, ai) == .decl_ref) {
                    const br = e.decl_obj.get(.{ .k = k, .first = @backingInt(canonical(x, x.instructions.items(.data)[@backingInt(ai)].decl_tok.decl)) }) orelse .none;
                    if (br != .none and e.b.rows.items(.vtype)[@backingInt(br)] == user.vpiBranch) {
                        try e.b.edge(o, @intCast(user.vpiBranch), br);
                        try e.edge(o, user.vpiDiscipline, e.branch_disc.get(br) orelse .none);
                    }
                };
                return o;
            },
            else => return .none, // else: V6's expression rows
        }
    }
};

/// One §3.8 spec: its name, provenance and folded value.
const Pending = struct { name: Table.Str, def: bool, value: @FieldType(sema.Sema.VpiAttr, "value") };

/// Records contribution row `idx` as `at`'s potential or flow; a flow's
/// `share`, its `Device.shares` row (`Table.none`: the row is the branch's own).
fn bindRow(at: *Table.Branch, access: Device.Access, idx: usize, share: u32) void {
    switch (access) {
        .potential => at.contrib_pot = @intCast(idx),
        .flow => {
            at.contrib_flow = @intCast(idx);
            at.share = share;
        },
    }
}

/// The `Device.shares` row of (`row`, `inst`), or `Table.none`.
fn shareOf(sh: std.MultiArrayList(Device.Share).Slice, row: u32, inst: Device.Instance) u32 {
    for (sh.items(.row), sh.items(.instance), 0..) |r, i, j| if (@backingInt(r) == row and i == inst) return @intCast(j);
    return Table.none;
}

/// A node row as `Table.Branch` holds it: `Table.none` for ground.
fn rowOf(n: Device.Node.Index) u32 {
    return if (n == .ground or n == .none) Table.none else @backingInt(n);
}

fn tag(x: *const Vir, i: Inst.Index) Inst.Tag {
    return x.instructions.items(.tag)[@backingInt(i)];
}

fn payload(x: *const Vir, comptime T: type, i: Inst.Index) T {
    return x.extraData(T, x.instructions.items(.data)[@backingInt(i)].pl_node.payload_index);
}

/// A declaration's first instruction (Sema's `decl.canonical`).
fn canonical(x: *const Vir, i: Inst.Index) Inst.Index {
    switch (tag(x, i)) {
        .io, .net, .variable, .param, .aliasparam, .genvar, .event, .branch, .instance, .function, .gen_block => {},
        else => return i, // else: no other tag declares a name
    }
    const at = x.instructions.items(.data)[@backingInt(i)].pl_node.payload_index;
    const prev: Inst.Ref = @fromBackingInt(x.extra[at + 1]);
    return prev.toIndex() orelse i;
}

/// The declaration a header port names (Sema's `decl.portDecl`).
fn portDecl(x: *const Vir, p: Inst.Index) ?Inst.Index {
    switch (tag(x, p)) {
        .io => return canonical(x, p),
        .port => {
            const b = x.body(payload(x, Inst.Port, p).value);
            if (b.len == 0) return null;
            const last = b[b.len - 1];
            if (tag(x, last) != .decl_ref) return null;
            return canonical(x, x.instructions.items(.data)[@backingInt(last)].decl_tok.decl);
        },
        else => return null, // else: a header holds only ports and directions
    }
}

/// §6.5.2.2 the direction of the port declared by `first`: the `io` of its
/// name in the header or body.
fn direction(x: *const Vir, mod: Inst.Module, first: ?Inst.Index) c_int {
    const f = first orelse return user.vpiNoDirection;
    for ([_]Vir.Body{ mod.ports, mod.body }) |body| for (x.body(body)) |i| {
        if (tag(x, i) != .io or canonical(x, i) != f) continue;
        return switch (payload(x, Inst.Io, i).flags.dir) {
            .input => user.vpiInput,
            .output => user.vpiOutput,
            .inout => user.vpiInout,
            .none => continue,
        };
    };
    return user.vpiNoDirection;
}

/// The nets a binding stands for: a vector's length, else one.
fn bindSize(b: Bind) u32 {
    return switch (b) {
        .vector => |v| @max(v.len, 1),
        else => 1,
    };
}

/// §11.6.9 a `reg [msb:lsb]`'s width when both bounds are literals; 1 with
/// no range, 0 (vpiUndefined) otherwise (old `packedWidth`).
fn rangeWidth(x: *const Vir, range: Vir.Body) u32 {
    const insts = x.body(range);
    if (insts.len == 0) return 1;
    const r = insts[insts.len - 1];
    if (tag(x, r) != .range) return 0;
    const bin = payload(x, Inst.Bin, r);
    const hi = literal(x, bin.lhs) orelse return 0;
    const lo = literal(x, bin.rhs) orelse return 0;
    return @intCast(@max(hi, lo) - @min(hi, lo) + 1);
}

fn literal(x: *const Vir, r: Inst.Ref) ?u64 {
    const i = r.toIndex() orelse return null;
    if (tag(x, i) != .int) return null;
    const v = x.instructions.items(.data)[@backingInt(i)].int;
    return if (v <= std.math.maxInt(u31)) v else null;
}

/// Annex G's vpiNetType of an analog net (old `property.netType`: a net
/// declared by its discipline alone is a wire; a wreal has none).
fn netType(k: Inst.NetKind) ?c_int {
    return switch (k) {
        .none, .wire, .ground => 1,
        .wand => 2,
        .wor => 3,
        .tri => 4,
        .tri0 => 5,
        .tri1 => 6,
        .trireg => 7,
        .triand => 8,
        .trior => 9,
        .supply1 => 10,
        .supply0 => 11,
        .uwire => 13,
        .wreal => null,
    };
}

/// The last component of an instance path (`g1.blk[2].u` -> `u`).
fn lastName(path: []const u8) []const u8 {
    const at = std.mem.findScalarLast(u8, path, '.') orelse return path;
    return path[at + 1 ..];
}

// A divider of two resistor instances under a two-port top, through the
// front end, elaboration and the analog Sema under `zcu.vpi`, emitted.
// Oracle: the source's own connections, read by hand below (r1 joins the
// top's `p` and `mid`, r2 `mid` and `q`), and `Table.verify` (run by
// `finish`).
test "design: every branch's terminals are solver rows or ground, and node ->> net lists partition the nets" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const src =
        \\nature Voltage; access = V; units = "V"; abstol = 1e-6; endnature
        \\nature Current; access = I; units = "A"; abstol = 1e-12; endnature
        \\discipline electrical; potential Voltage; flow Current; enddiscipline
        \\module res(a, b); inout a, b; electrical a, b; parameter real r = 1k;
        \\  analog I(a, b) <+ V(a, b) / r;
        \\endmodule
        \\module top(p, q); inout p, q; electrical p, q; electrical mid;
        \\  res r1(p, mid);
        \\  res r2(mid, q);
        \\endmodule
        \\
    ;
    var pp: vams.Preprocessor = .init(a, .{ .std_defs = false });
    try pp.addUnit("t.va", src);
    while (try pp.run()) |_| return error.UnexpectedInclude;
    const out = pp.output();
    const tree = try a.create(vams.Ast);
    tree.* = try vams.Ast.parse(a, try a.dupeSentinel(u8, out.text, 0), .{});
    try std.testing.expectEqual(@as(usize, 0), tree.errors.len);
    const vir = try vams.AstGen.generate(a, tree, .{ .directives = out.directives });
    var zcu: Zcu = try .init(a);
    _ = try zcu.addFile("t.va", vir, 0);
    try sema.Sema.elaborate(&zcu, .{ .roots = .first });
    zcu.vpi = true;
    var an = (try sema.Sema.analyze(&zcu)) orelse return error.TestUnexpectedResult;
    defer an.deinit(a);
    const t = try design(a, .{ .zcu = &zcu, .lowered = null, .analysis = &an, .trees = &.{tree}, .pp = out });
    const rows = t.rows;
    // top, r1, r2.
    try std.testing.expectEqual(@as(u32, 3), t.n_modules);
    for (t.branches) |br| for ([_]u32{ br.hi, br.lo }) |n| try std.testing.expect(n == Table.none or n < an.device.nodes.len);
    // Each net with a node is in exactly that node's net list.
    var listed: std.AutoHashMapUnmanaged(Obj, Obj) = .empty;
    for (rows.items(.vtype), 0..) |vt, i| if (vt == user.vpiNode) {
        const node: Obj = @fromBackingInt(@as(u32, @intCast(i)));
        for (t.listOf(node, @intCast(user.vpiNet))) |n| try std.testing.expect(try listed.fetchPut(a, n, node) == null);
    };
    for (rows.items(.vtype), 0..) |vt, i| if (vt == user.vpiNet) {
        const net: Obj = @fromBackingInt(@as(u32, @intCast(i)));
        const node = t.edgeTo(net, @intCast(user.vpiNode));
        try std.testing.expect(node != .none);
        try std.testing.expectEqual(node, listed.get(net).?);
    };
    // r1's unnamed branch (§5.4.2) joins the top's `p` and `mid`, r2's `mid`
    // and `q`, each from its lower solver row (old `branch.canonical`: the
    // ports' rows come first, so `p`, then `q`, then `mid`).
    const top = t.top[0];
    const mid = t.edgeTo(t.byName(top, "mid"), @intCast(user.vpiNode));
    for ([_][]const u8{ "r1", "r2" }, [_][2][]const u8{ .{ "p", "mid" }, .{ "q", "mid" } }) |inst, ends| {
        const brs = t.listOf(t.byName(top, inst), @intCast(user.vpiBranch));
        try std.testing.expectEqual(@as(usize, 1), brs.len);
        for ([_]c_int{ user.vpiPosNode, user.vpiNegNode }, ends) |side, want| {
            const node = t.edgeTo(brs[0], @intCast(side));
            try std.testing.expectEqualStrings(want, t.string(rows.items(.name)[@backingInt(node)]));
            try std.testing.expectEqual(top, t.moduleOf(node));
        }
        const b = t.branches[rows.items(.payload)[@backingInt(brs[0])]];
        try std.testing.expect(b.contrib_flow != Table.none);
    }
    try std.testing.expect(mid != .none);
}
