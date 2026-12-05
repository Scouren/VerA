//! The code half of the VPI object model (`src/codegen/vpi.zig`): each
//! instance's named events, tasks and functions (with their io
//! declarations and variables), continuous assignments and processes, and
//! every statement and expression under them, as old
//! `src/vpi/code_module.zig`, `code_stmt.zig` and `code_expr.zig` built
//! them, from the module's Vir and the lowering's sites: a statement is
//! `Class.stmt` at its first pc, a process `Class.process`, an expression
//! `Class.expr` over the row Sema retained for it (`Class.none` when none
//! was: its value read refuses, as old). Then §26.6.43 vpiUse of every
//! simple object (old `reverse_index.uses`).
//! Cites: VAMS-2023 §11.6.3, §11.6.10, §11.6.16-§11.6.24; IEEE 1364-2005
//! §26.6.3, §26.6.11, §26.6.18-§26.6.41, §26.6.43.
//!
//! Contents:
//! - `pub fn emit(b: *Table.Builder, cx: *vpi.Ctx) vpi.EmitError!void`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const sema = @import("sema");
const std_sim = @import("std_sim");
const Table = @import("vpi_table");
const user = @import("vpi_user");
const vpi = @import("../vpi.zig");
const structure = @import("structure.zig");
const digital = sema.digital;
const Lower = digital.Lower;
const Program = std_sim.Program;
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Obj = Table.Obj;
const EmitError = vpi.EmitError;
const none = digital.none;

/// Every instance's behavioural rows, then vpiUse.
pub fn emit(b: *Table.Builder, cx: *vpi.Ctx) EmitError!void {
    const l = cx.in.lowered orelse return; // an analog design: V8's half
    const v = &l.vpi.?;
    var w: W = .{ .b = b, .cx = cx, .a = cx.arena, .v = v, .p = &l.program };
    w.sub_obj = try w.a.alloc(Obj, w.p.subs.len);
    @memset(w.sub_obj, .none);
    try w.indexRows();
    try structure.udpDefns(&w);
    const n = cx.module_of_instance.len;
    for (0..n) |k| try w.instance(@intCast(k));
    try structure.connections(&w);
    try w.attributeRows();
    try w.uses();
}

// ---- private ----

const NameKey = struct { scope: Obj, name: Table.Str };

/// The walk's state: tables over the rows made before this half, the
/// instance being walked, and the scope a statement is in.
pub const W = struct {
    b: *Table.Builder,
    cx: *vpi.Ctx,
    a: Allocator,
    v: *const digital.Vpi,
    p: *const Program,
    /// The rows of the declarations half, by (scope, name), ports left out
    /// (a port shares its net's name); and the rows this half names.
    by_name: std.AutoHashMapUnmanaged(NameKey, Obj) = .empty,
    /// Rows made here for a lowering name (subroutine variables, events).
    named: std.AutoHashMapUnmanaged(*const digital.Name, Obj) = .empty,
    /// A user call's row (`vpi.callRows`) by its `Program.Systf` index.
    systf: std.AutoHashMapUnmanaged(u32, Obj) = .empty,
    /// An array element's array; an array's elements; a row's vpiIndex value.
    parent_of: std.AutoHashMapUnmanaged(Obj, Obj) = .empty,
    members_of: std.AutoHashMapUnmanaged(Obj, []const Obj) = .empty,
    index_of: std.AutoHashMapUnmanaged(Obj, i64) = .empty,
    /// A named event element's indices, innermost first; the automatic
    /// subroutines' event arrays.
    event_index: std.AutoHashMapUnmanaged(Obj, []const i64) = .empty,
    auto_arrays: std.AutoHashMapUnmanaged(Obj, void) = .empty,
    /// Per `Program.subs` row its vpiTask/vpiFunction row.
    sub_obj: []Obj = &.{},
    /// A function row's vpiFuncType, for its calls.
    func_type: std.AutoHashMapUnmanaged(Obj, i32) = .empty,
    /// §26.6.42 each decorated object's attribute specs (`attach`), made
    /// rows by `attributeRows`.
    attrs_of: std.AutoArrayHashMapUnmanaged(Obj, std.ArrayList(Pending)) = .empty,
    /// The UDP definitions by name (`structure.udpDefns`).
    udp_defs: std.StringHashMapUnmanaged(Obj) = .empty,
    /// Named blocks, tasks and functions by declaring instruction, per instance.
    decl_obj: std.AutoHashMapUnmanaged(Inst.Index, Obj) = .empty,

    k: u32 = 0,
    module: Obj = .none,
    vir: *const Vir = undefined,
    tree: *const vams.Ast = undefined,
    file: sema.Zcu.File.Index = undefined,
    /// The binding frame and the scope object (innermost task, function or
    /// named block, else the module) of the statement being walked, and
    /// the list an entered scope joins (its parent's vpiInternalScope).
    frame: u32 = 0,
    scope: Obj = .none,
    internal: *std.ArrayList(Obj) = undefined,
    automatic: bool = false,
    depth: u32 = 0,

    fn indexRows(w: *W) EmitError!void {
        const rows = w.b.rows.slice();
        for (rows.items(.vtype), rows.items(.scope), rows.items(.name), rows.items(.class), rows.items(.payload), 0..) |vtype, scope, name, class, payload, r| {
            const o: Obj = @fromBackingInt(@as(u32, @intCast(r)));
            if (class == .systf) try w.systf.put(w.a, payload, o);
            if (name == .empty or vtype == user.vpiPort) continue;
            const gop = try w.by_name.getOrPut(w.a, .{ .scope = scope, .name = name });
            if (!gop.found_existing) gop.value_ptr.* = o;
        }
        for (w.b.edges.items) |e| switch (e.tag) {
            user.vpiParent => try w.parent_of.put(w.a, e.from, e.to),
            user.vpiIndex => if (rows.items(.class)[@backingInt(e.to)] == .constant) {
                const c = w.b.consts.items[rows.items(.payload)[@backingInt(e.to)]];
                try w.index_of.put(w.a, e.from, @as(i32, @bitCast(@as(u32, @truncate(w.b.const_words.items[c.words.start])))));
            },
            else => {}, // else: no other edge is read here
        };
        for (w.b.lists.items) |li| switch (li.tag) {
            user.vpiMemoryWord, user.vpiVarSelect, user.vpiNet => if (rows.items(.vtype)[@backingInt(li.from)] != user.vpiModule and rows.items(.vtype)[@backingInt(li.from)] != user.vpiGenScope)
                try w.members_of.put(w.a, li.from, try w.a.dupe(Obj, w.b.members.items[li.members.start..][0..li.members.len])),
            else => {}, // else: not an array's elements
        };
    }

    // ---- rows ----

    pub fn row(w: *W, vtype: c_int, class: Table.Class, scope: Obj, name: []const u8, size: u32, payload: u32) EmitError!Obj {
        return w.b.row(.{ .vtype = @intCast(vtype), .class = class, .scope = scope, .name = try w.b.str(name), .size = size, .payload = payload });
    }

    pub fn prop(w: *W, o: Obj, key: c_int, value: anytype) EmitError!void {
        const x: i32 = switch (@TypeOf(value)) {
            bool => @intFromBool(value),
            else => @intCast(value),
        };
        try w.b.prop(o, @intCast(key), x);
    }

    /// Edge `tag` of `from` to `to`; to none, the relationship drawn and
    /// absent (`Table.k.absent`), as old's edge to none.
    pub fn edge(w: *W, from: Obj, tag: c_int, to: Obj) EmitError!void {
        if (to == .none) {
            if (tag > 0 and tag < Table.k.absent_max) try w.b.prop(from, Table.k.absent + @as(u16, @intCast(tag)), 1);
            return;
        }
        try w.b.edge(from, @intCast(tag), to);
    }

    /// `items` without its `none` entries, as list `tag` of `from`.
    pub fn list(w: *W, from: Obj, tag: c_int, items: []const Obj) EmitError!void {
        var kept: std.ArrayList(Obj) = .empty;
        for (items) |i| if (i != .none) try kept.append(w.a, i);
        try w.b.list(from, @intCast(tag), kept.items);
    }

    /// A named row of this half: in the name index and in `by_name`.
    pub fn nameable(w: *W, o: Obj) EmitError!void {
        const key: NameKey = .{ .scope = w.b.rows.items(.scope)[@backingInt(o)], .name = w.b.rows.items(.name)[@backingInt(o)] };
        assert(key.name != .empty);
        const gop = try w.by_name.getOrPut(w.a, key);
        if (gop.found_existing) return; // one object per (scope, name): the first
        gop.value_ptr.* = o;
        try w.b.nameable(o);
    }

    pub fn offsetOf(w: *const W, i: Inst.Index) ?u32 {
        const data = w.vir.instructions.items(.data)[@backingInt(i)];
        const tok: vams.Ast.TokenIndex = switch (Inst.dataKind(Lower.tag(w.vir, i))) {
            .pl_node => w.tree.nodeMainToken(data.pl_node.src_node),
            .un_node => w.tree.nodeMainToken(data.un_node.src_node),
            .decl_tok => data.decl_tok.src_tok,
            .str_tok => data.str_tok.src_tok,
            .int, .float, .str => return null,
        };
        return w.tree.tokenStart(tok);
    }

    pub fn line(w: *W, o: Obj, i: Inst.Index) EmitError!void {
        const at = w.offsetOf(i) orelse return;
        try vpi.locate(w.b, w.cx, o, w.file, at);
    }

    /// §26.6.26 b) vpiDecompile of instruction `i`: its source text.
    pub fn decompile(w: *W, o: Obj, i: Inst.Index) EmitError!void {
        const data = w.vir.instructions.items(.data)[@backingInt(i)];
        var out: std.Io.Writer.Allocating = .init(w.a);
        const node: ?vams.Ast.Node.Index = switch (Inst.dataKind(Lower.tag(w.vir, i))) {
            .pl_node => data.pl_node.src_node,
            .un_node => data.un_node.src_node,
            .int => blk: {
                out.writer.print("{d}", .{data.int}) catch return error.OutOfMemory;
                break :blk null;
            },
            .float => blk: {
                out.writer.print("{d}", .{data.float}) catch return error.OutOfMemory;
                break :blk null;
            },
            .str => blk: {
                out.writer.print("\"{s}\"", .{w.vir.string(data.str.start)[0..data.str.len]}) catch return error.OutOfMemory;
                break :blk null;
            },
            .decl_tok, .str_tok => return,
        };
        if (node) |nd| vams.render.expr(&out.writer, w.tree, nd) catch return error.OutOfMemory;
        if (out.written().len == 0) return;
        try w.b.strProp(o, vpi.strKey(user.vpiDecompile), try w.b.str(out.written()));
    }

    // ---- an instance ----

    /// Points the walk at instance `k`: its module row, Vir, tree and frame.
    pub fn setInstance(w: *W, k: u32) void {
        const zcu = w.cx.in.zcu;
        const d = zcu.instances.items(.module)[k];
        w.k = k;
        w.module = w.cx.module_of_instance[k];
        w.vir = zcu.fileVir(d.file);
        w.tree = w.cx.in.trees[@backingInt(d.file)];
        w.file = d.file;
        w.frame = w.v.instance_frame[k];
        w.scope = w.module;
        w.automatic = false;
    }

    fn instance(w: *W, k: u32) EmitError!void {
        const zcu = w.cx.in.zcu;
        const d = zcu.instances.items(.module)[k];
        const decl = zcu.declRow(d);
        if (decl.kind == .primitive) return;
        w.setInstance(k);
        w.decl_obj.clearRetainingCapacity();
        // §26.6.42 the module definition's own attributes (vpiDefAttribute).
        try w.attach(w.module, w.frame, decl.inst, Lower.payload(w.vir, Inst.Module, decl.inst).attrs, true, 0);
        const mod = Lower.payload(w.vir, Inst.Module, decl.inst);
        const f = w.v.instance_frame[k];
        var internal: std.ArrayList(Obj) = .empty;
        w.frame = f;
        w.scope = w.module;
        w.internal = &internal;
        w.automatic = false;
        const items = w.vir.body(mod.body);
        // §11.6.10 the module's named events.
        const events = try w.eventDecls(items);
        try w.list(w.module, user.vpiNamedEvent, events.scalars);
        try w.list(w.module, user.vpiNamedEventArray, events.arrays);
        // §11.6.3 its tasks and functions, every row before any body.
        var tasks: std.ArrayList(Obj) = .empty;
        var functions: std.ArrayList(Obj) = .empty;
        for (items) |i| if (Lower.tag(w.vir, i) == .function) {
            const o = try w.subRow(f, i) orelse continue;
            try (if (Lower.payload(w.vir, Inst.Function, i).flags.task) &tasks else &functions).append(w.a, o);
        };
        for (items) |i| if (Lower.tag(w.vir, i) == .function) try w.subBody(f, i);
        try w.list(w.module, user.vpiTask, tasks.items);
        try w.list(w.module, user.vpiFunction, functions.items);
        // §11.6.17 continuous assignments, then (IEEE 1364-2005 §26.6.24)
        // the net declaration assignments.
        var assigns: std.ArrayList(Obj) = .empty;
        for (items) |i| if (Lower.tag(w.vir, i) == .assign) {
            const a = Lower.payload(w.vir, Inst.Assign, i);
            const lhs = try w.expr(last(w.vir, a.lhs));
            const rhs = try w.expr(last(w.vir, a.rhs));
            const o = try w.contAssign(i, lhs, rhs, a.delay, false);
            try w.attach(o, w.frame, i, a.attrs, false, 0);
            try assigns.append(w.a, o);
        };
        for (items) |i| if (Lower.tag(w.vir, i) == .net) {
            const nt = Lower.payload(w.vir, Inst.Net, i);
            if (nt.init.len == 0) continue;
            const lhs = w.by_name.get(.{ .scope = w.module, .name = try w.b.str(w.vir.string(nt.name)) }) orelse .none;
            const rhs = try w.expr(last(w.vir, nt.init));
            try assigns.append(w.a, try w.contAssign(i, lhs, rhs, nt.delay, true));
        };
        try w.list(w.module, user.vpiContAssign, assigns.items);
        // §11.6.13, §11.6.15.
        try structure.primitives(w, items);
        try structure.specify(w, items);
        // §11.6.21 initial and always.
        var processes: std.ArrayList(Obj) = .empty;
        for (items) |i| switch (Lower.tag(w.vir, i)) {
            .initial, .always => {
                const body = try w.one(Lower.payload(w.vir, Inst.Process, i).body);
                const site = digital.vpi.siteOf(w.v, f, i, .process);
                const o = try w.row(if (Lower.tag(w.vir, i) == .always) user.vpiAlways else user.vpiInitial, if (site != null) .process else .none, w.module, "", 0, site orelse 0);
                try w.edge(o, user.vpiStmt, body);
                try w.attach(o, f, i, Lower.payload(w.vir, Inst.Process, i).attrs, false, 0);
                try processes.append(w.a, o);
            },
            else => {}, // else: no process
        };
        try w.list(w.module, user.vpiProcess, processes.items);
        try w.list(w.module, user.vpiInternalScope, internal.items);
    }

    /// A continuous assignment row (`net_decl`: a net declaration's).
    fn contAssign(w: *W, i: Inst.Index, lhs: Obj, rhs: Obj, delay: Inst.Exprs, net_decl: bool) EmitError!Obj {
        const d = try w.delayExpr(delay);
        // §26.6.24 its value is what its one driver drives (none: a
        // concatenation's operands each have a driver of their own).
        const drivers = digital.vpi.sitesOf(w.v, w.frame, i, .driver);
        const o = try w.row(user.vpiContAssign, if (drivers.len == 1) .driver else .none, w.module, "", 0, if (drivers.len == 1) drivers[0].value else 0);
        try w.edge(o, user.vpiLhs, lhs);
        try w.edge(o, user.vpiRhs, rhs);
        try w.edge(o, user.vpiDelay, d);
        if (drivers.len == 1) try w.b.prop(o, Table.k.drivers, 1);
        try structure.writtenDelays(w, o, w.vir.list(Inst.Ref, delay.values));
        try w.prop(o, user.vpiNetDeclAssign, net_decl);
        try w.line(o, i);
        return o;
    }

    /// IEEE 1364-2005 §26.3.4 vpiDelay: the one delay, or a vpiListOp
    /// operation over several; none when none is written.
    pub fn delayExpr(w: *W, d: Inst.Exprs) EmitError!Obj {
        const values = w.vir.list(Inst.Ref, d.values);
        switch (values.len) {
            0 => return .none,
            1 => return w.expr(values[0]),
            else => {
                // A single delay spreads over the transitions as written once.
                if (values.len >= 2 and values[0] == values[1]) return w.expr(values[0]);
                const ops = try w.a.alloc(Obj, values.len);
                for (values, ops) |x, *op| op.* = try w.expr(x);
                const o = try w.row(user.vpiOperation, .none, .none, "", 0, 0);
                try w.list(o, user.vpiOperand, ops);
                try w.prop(o, user.vpiOpType, user.vpiListOp);
                return o;
            },
        }
    }

    /// A vpiDelay of the refs written: none, the one, or a vpiListOp over
    /// them (old `delayListExpr`).
    pub fn delayListExpr(w: *W, refs: []const Inst.Ref) EmitError!Obj {
        return switch (refs.len) {
            0 => .none,
            1 => w.expr(refs[0]),
            else => w.listOp(refs),
        };
    }

    /// `delayExpr` over refs: a single delay written once is itself.
    pub fn delayExprOf(w: *W, refs: []const Inst.Ref) EmitError!Obj {
        if (refs.len >= 2 and refs[0] == refs[1]) return w.expr(refs[0]);
        return w.delayListExpr(refs);
    }

    /// A vpiListOp operation over `refs`.
    pub fn listOp(w: *W, refs: []const Inst.Ref) EmitError!Obj {
        const ops = try w.exprs(refs);
        const o = try w.row(user.vpiOperation, .none, .none, "", 0, 0);
        try w.list(o, user.vpiOperand, ops);
        try w.prop(o, user.vpiOpType, user.vpiListOp);
        return o;
    }

    /// A path or timing-check terminal (old `term`): its expression, its
    /// direction (0: none) and edge.
    pub fn term(w: *W, vtype: c_int, r: Inst.Ref, dir: c_int, edge_: c_int) EmitError!Obj {
        if (r == .none) return .none;
        const x = try w.expr(r);
        const o = try w.row(vtype, .none, w.module, "", 0, 0);
        try w.edge(o, user.vpiExpr, x);
        if (dir != 0) try w.prop(o, user.vpiDirection, dir);
        try w.prop(o, user.vpiEdge, edge_);
        return o;
    }

    /// One §3.8 spec of an object: its name, provenance and folded value
    /// (an `exprs` constant row, `none` when it did not fold).
    pub const Pending = struct { name: Table.Str, def: bool, row: u32 };

    /// IEEE 1364-2005 §26.6.42: `list`'s specs as attributes of `o`, their
    /// values the `.attr` sites of (`f`, `key`) from the `skip`-th on; a
    /// name repeated on one element keeps the later value (§3.8).
    pub fn attach(w: *W, o: Obj, f: u32, key: Inst.Index, specs_list: Vir.List(Inst.Attr), def: bool, skip: usize) EmitError!void {
        const specs = w.vir.list(Inst.Attr, specs_list);
        if (specs.len == 0 or o == .none) return;
        const sites = digital.vpi.sitesOf(w.v, f, key, .attr);
        const gop = try w.attrs_of.getOrPut(w.a, o);
        if (!gop.found_existing) gop.value_ptr.* = .empty;
        next: for (specs, 0..) |a, k| {
            const value = if (skip + k < sites.len) sites[skip + k].value else none;
            const name = try w.b.str(w.vir.string(a.name));
            for (gop.value_ptr.items) |*e| if (e.name == name and e.def == def) {
                e.row = value;
                continue :next;
            };
            try gop.value_ptr.append(w.a, .{ .name = name, .def = def, .row = value });
        }
    }

    /// §26.6.42's vpiAttribute rows (`Class.constant`: the folded value,
    /// its width and x/z kept), each with vpiParent and vpiDefAttribute;
    /// every decorated class's list, empty when undecorated.
    fn attributeRows(w: *W) EmitError!void {
        const n = w.b.rows.len;
        const p = w.p;
        for (0..n) |r| {
            const o: Obj = @fromBackingInt(@as(u32, @intCast(r)));
            if (!decorated(w, o)) continue;
            const pending: []const Pending = if (w.attrs_of.get(o)) |l| l.items else &.{};
            const rows = try w.a.alloc(Obj, pending.len);
            for (pending, rows) |e, *at| {
                var class: Table.Class = .none;
                var payload: u32 = 0;
                if (e.row != none) {
                    const c = p.constOf(@fromBackingInt(e.row));
                    payload = try w.b.constant(@bitCast(p.exprs.items(.ty)[e.row]), c.v, c.x);
                    class = .constant;
                }
                at.* = try w.b.row(.{ .vtype = @intCast(user.vpiAttribute), .class = class, .scope = .none, .name = e.name, .size = 0, .payload = payload });
                try w.edge(at.*, user.vpiParent, o);
                try w.prop(at.*, user.vpiDefAttribute, e.def);
            }
            try w.b.list(o, @intCast(user.vpiAttribute), rows);
        }
    }

    /// The bytes of interned string `s`.
    pub fn strOf(w: *const W, s: Table.Str) []const u8 {
        return std.mem.sliceTo(w.b.strings.items[@backingInt(s)..], 0);
    }

    /// Int prop `key` of row `o` as written so far, or null.
    pub fn propNow(w: *const W, o: Obj, key: c_int) ?i32 {
        for (w.b.props.items) |p| if (p.of == o and p.key == key) return @bitCast(p.val);
        return null;
    }

    /// List `tag` of row `o` as written so far (the first such list).
    pub fn listNow(w: *const W, o: Obj, tag: c_int) []const Obj {
        for (w.b.lists.items) |li| if (li.from == o and li.tag == tag) return w.b.members.items[li.members.start..][0..li.members.len];
        return &.{};
    }

    // ---- events ----

    const Events = struct { scalars: []const Obj, arrays: []const Obj };

    /// IEEE 1364-2005 §26.6.11 the named events `items` declare in
    /// `w.frame`, in the scope being walked: a scalar per event, an array
    /// with its elements (increasing row-major order, each with vpiParent,
    /// vpiIndex its innermost index) and ranges.
    fn eventDecls(w: *W, items: []const Inst.Index) EmitError!Events {
        var scalars: std.ArrayList(Obj) = .empty;
        var arrays: std.ArrayList(Obj) = .empty;
        for (items) |i| {
            if (Lower.tag(w.vir, i) != .event) continue;
            const ev = Lower.payload(w.vir, Inst.Name, i);
            const n = ownName(w.v, w.frame, i) orelse continue;
            const name = w.vir.string(ev.name);
            const class: Table.Class = if (w.automatic) .none else .slot;
            if (n.dims.len == 0) {
                const o = try w.row(user.vpiNamedEvent, class, w.scope, name, 0, n.slot);
                try w.b.list(o, @intCast(user.vpiIndex), &.{});
                try w.prop(o, user.vpiArray, false);
                try w.prop(o, user.vpiAutomatic, w.automatic);
                try w.line(o, i);
                try w.nameable(o);
                try w.named.put(w.a, n, o);
                try w.attach(o, w.frame, i, ev.attrs, false, 0);
                try scalars.append(w.a, o);
                continue;
            }
            const a = try w.row(user.vpiNamedEventArray, .none, w.scope, name, n.count, 0);
            if (w.automatic) try w.auto_arrays.put(w.a, a, {});
            try w.prop(a, user.vpiAutomatic, w.automatic);
            try w.line(a, i);
            try w.nameable(a);
            try w.named.put(w.a, n, a);
            try w.attach(a, w.frame, i, ev.attrs, false, 0);
            const ranges = try w.a.alloc(Obj, n.dims.len);
            // vpiRange keeps the source direction where both bounds are literals.
            const written = w.vir.body(ev.dims);
            var d_at: usize = 0;
            for (n.dims, ranges) |sp, *r| {
                var down = false;
                while (d_at < written.len and Lower.tag(w.vir, written[d_at]) != .range) d_at += 1;
                if (d_at < written.len) {
                    const rb = Lower.payload(w.vir, Inst.Bin, written[d_at]);
                    if (literalValue(w.vir, rb.lhs)) |msb| if (literalValue(w.vir, rb.rhs)) |lsb| {
                        down = msb > lsb;
                    };
                    d_at += 1;
                }
                r.* = if (down) try w.range(sp.high, sp.low) else try w.range(sp.low, sp.high);
            }
            const members = try w.a.alloc(Obj, n.count);
            for (members, 0..) |*m, k| {
                const indices = try w.a.alloc(Obj, n.dims.len);
                const values = try w.a.alloc(i64, n.dims.len);
                var suffix: std.ArrayList(u8) = .empty;
                var q: i64 = @intCast(k);
                for (indices, 0..) |*index, j| {
                    const d = n.dims.len - 1 - j;
                    const sp = n.dims[d];
                    const count = sp.high - sp.low + 1;
                    const at = sp.low + @mod(q, count);
                    q = @divTrunc(q, count);
                    index.* = try w.constant(at);
                    values[j] = at;
                    try suffix.insertSlice(w.a, 0, try std.fmt.allocPrint(w.a, "[{d}]", .{at}));
                }
                m.* = try w.row(user.vpiNamedEvent, class, w.scope, try std.fmt.allocPrint(w.a, "{s}{s}", .{ name, suffix.items }), 0, n.slot + @as(u32, @intCast(k)));
                try w.edge(m.*, user.vpiParent, a);
                try w.edge(m.*, user.vpiIndex, indices[0]);
                try w.b.list(m.*, @intCast(user.vpiIndex), indices);
                try w.prop(m.*, user.vpiArray, true);
                try w.prop(m.*, user.vpiAutomatic, w.automatic);
                try w.nameable(m.*);
                try w.index_of.put(w.a, m.*, w.index_of.get(indices[0]).?);
                try w.event_index.put(w.a, m.*, values);
            }
            try w.members_of.put(w.a, a, members);
            try w.b.list(a, @intCast(user.vpiNamedEvent), members);
            try w.b.list(a, @intCast(user.vpiRange), ranges);
            try arrays.append(w.a, a);
        }
        return .{ .scalars = scalars.items, .arrays = arrays.items };
    }

    /// A decimal 32-bit vpiConstant of `value`.
    pub fn constant(w: *W, value: i64) EmitError!Obj {
        const ty: u32 = @bitCast(Program.Ty.int(32, true));
        const c = try w.b.constant(ty, &.{@as(u32, @truncate(@as(u64, @bitCast(value))))}, &.{0});
        const o = try w.row(user.vpiConstant, .constant, .none, "", 32, c);
        try w.prop(o, user.vpiConstType, user.vpiDecConst);
        try w.prop(o, user.vpiScalar, false);
        try w.prop(o, user.vpiVector, true);
        try w.index_of.put(w.a, o, value);
        return o;
    }

    fn range(w: *W, left: i64, right: i64) EmitError!Obj {
        const l_ = try w.constant(left);
        const r_ = try w.constant(right);
        const o = try w.row(user.vpiRange, .none, .none, "", @intCast(@abs(left - right) + 1), 0);
        try w.edge(o, user.vpiLeftRange, l_);
        try w.edge(o, user.vpiRightRange, r_);
        return o;
    }

    // ---- tasks and functions ----

    /// §11.6.3 subroutine `i` of frame `f`: its row, with a function's
    /// IEEE 1364-2005 §26.6.18 size, sign and type; null for one the
    /// lowering did not declare (an analog function).
    fn subRow(w: *W, f: u32, i: Inst.Index) EmitError!?Obj {
        const sub_row = digital.vpi.siteOf(w.v, f, i, .sub) orelse return null;
        const s = Lower.payload(w.vir, Inst.Function, i);
        const own = digital.vpi.siteOf(w.v, f, i, .frame).?;
        var size: u32 = 0;
        if (!s.flags.task) if (w.v.frames[own].names.get(i)) |at| {
            size = w.v.names[at].ty.width;
        };
        const o = try w.row(if (s.flags.task) user.vpiTask else user.vpiFunction, .sub, w.module, w.vir.string(s.name), size, sub_row);
        w.sub_obj[sub_row] = o;
        try w.attach(o, f, i, s.attrs, false, 0);
        try w.decl_obj.put(w.a, i, o);
        try w.nameable(o);
        if (!s.flags.task) {
            const at = w.v.frames[own].names.get(i);
            const ty = if (at) |x| w.v.names[x].ty else digital.Type{ .width = 1, .signed = false };
            const ft: c_int = if (ty.real) user.vpiRealFunc else switch (s.flags.storage) {
                .integer => user.vpiIntFunc,
                .time => user.vpiTimeFunc,
                .real, .realtime => user.vpiRealFunc,
                .none, .reg, .string => if (s.flags.signed) user.vpiSizedSignedFunc else user.vpiSizedFunc,
            };
            try w.prop(o, user.vpiSigned, s.flags.signed or s.flags.storage == .integer);
            try w.prop(o, user.vpiFuncType, ft);
            try w.func_type.put(w.a, o, ft);
        }
        return o;
    }

    /// Subroutine `i`'s scope: its events, its variables (a function's
    /// result first, then the formals, each with its io declaration, then
    /// the locals), its statement.
    fn subBody(w: *W, f: u32, i: Inst.Index) EmitError!void {
        const sub_row = digital.vpi.siteOf(w.v, f, i, .sub) orelse return;
        const o = w.sub_obj[sub_row];
        const s = Lower.payload(w.vir, Inst.Function, i);
        const own = digital.vpi.siteOf(w.v, f, i, .frame).?;
        try w.internal.append(w.a, o);
        const saved = w.save();
        defer w.restore(saved);
        var inner: std.ArrayList(Obj) = .empty;
        w.frame = own;
        w.scope = o;
        w.internal = &inner;
        w.automatic = s.flags.automatic;
        const items = w.vir.body(s.body);
        const formals = w.vir.body(s.formals);
        const events = try w.eventDecls(items);
        var vars: Vars = .{};
        if (!s.flags.task) if (w.v.frames[own].names.get(i)) |at| {
            const n = &w.v.names[at];
            const st: Inst.Storage = if (n.ty.real) .real else s.flags.storage;
            _ = try w.subVar(&vars, n, w.vir.string(s.name), st, i);
        };
        const ios = try w.a.alloc(Obj, formals.len);
        const all = try std.mem.concat(w.a, Inst.Index, &.{ formals, items });
        for (formals, ios) |io, *out| {
            out.* = .none;
            const first = canon(w.vir, io);
            if (first != io) continue;
            const n = ownName(w.v, own, io) orelse continue;
            const name = w.vir.string(Lower.payload(w.vir, Inst.Io, io).name);
            const formal = try w.subVar(&vars, n, name, storageOf(w.vir, all, first), io);
            if (formal != .none) try w.attach(formal, own, io, Lower.payload(w.vir, Inst.Io, io).attrs, false, 0);
            const d = Lower.payload(w.vir, Inst.Io, io).flags.dir;
            const x = try w.row(user.vpiIODecl, .none, o, name, n.ty.width, 0);
            try w.prop(x, user.vpiDirection, switch (d) {
                .input => user.vpiInput,
                .output => user.vpiOutput,
                .inout => user.vpiInout,
                .none => user.vpiNoDirection,
            });
            try w.prop(x, user.vpiScalar, n.ty.width == 1);
            try w.prop(x, user.vpiVector, n.ty.width > 1);
            try w.prop(x, user.vpiSigned, n.ty.signed);
            try w.edge(x, user.vpiExpr, formal);
            try w.edge(x, user.vpiScope, o);
            try w.line(x, io);
            out.* = x;
        }
        for (items) |d| {
            if (Lower.tag(w.vir, d) != .variable or canon(w.vir, d) != d) continue;
            const n = ownName(w.v, own, d) orelse continue;
            if (w.named.contains(n)) continue; // a formal's `reg` declaration
            const v = try w.subVar(&vars, n, w.vir.string(Lower.payload(w.vir, Inst.Variable, d).name), storageOf(w.vir, all, d), d);
            if (v != .none) try w.attach(v, own, d, Lower.payload(w.vir, Inst.Variable, d).attrs, false, 0);
        }
        const body = try w.one(s.body);
        try w.edge(o, user.vpiStmt, body);
        try w.list(o, user.vpiIODecl, ios);
        try w.list(o, user.vpiReg, vars.regs.items);
        try w.list(o, user.vpiIntegerVar, vars.ints.items);
        try w.list(o, user.vpiRealVar, vars.reals.items);
        try w.list(o, user.vpiNamedEvent, events.scalars);
        try w.list(o, user.vpiNamedEventArray, events.arrays);
        try w.list(o, user.vpiInternalScope, inner.items);
    }

    const Vars = struct {
        regs: std.ArrayList(Obj) = .empty,
        ints: std.ArrayList(Obj) = .empty,
        reals: std.ArrayList(Obj) = .empty,
    };

    /// IEEE 1364-2005 §26.6.3/§26.6.18 one formal, local or result variable
    /// of the subroutine being walked; none for an array or a time
    /// variable (old `subVarKind`).
    fn subVar(w: *W, vars: *Vars, n: *const digital.Name, name: []const u8, storage: Inst.Storage, at: Inst.Index) EmitError!Obj {
        if (n.dims.len != 0 or storage == .time) return .none;
        const vtype: c_int = if (n.ty.real or storage == .real or storage == .realtime) user.vpiRealVar else if (storage == .integer) user.vpiIntegerVar else user.vpiReg;
        const o = try w.row(vtype, if (w.automatic) .none else .slot, w.scope, name, n.ty.width, n.slot);
        try w.prop(o, user.vpiScalar, n.ty.width == 1);
        try w.prop(o, user.vpiVector, n.ty.width > 1);
        try w.prop(o, user.vpiArray, false);
        try w.prop(o, user.vpiAutomatic, w.automatic);
        if (vtype != user.vpiRealVar) try w.prop(o, user.vpiSigned, n.ty.signed or vtype == user.vpiIntegerVar);
        if (vtype == user.vpiReg) try w.prop(o, user.vpiIsMemory, false);
        try w.line(o, at);
        try w.nameable(o);
        try w.named.put(w.a, n, o);
        try (switch (vtype) {
            user.vpiReg => &vars.regs,
            user.vpiIntegerVar => &vars.ints,
            else => &vars.reals,
        }).append(w.a, o);
        return o;
    }

    const Saved = struct { frame: u32, scope: Obj, internal: *std.ArrayList(Obj), automatic: bool };

    fn save(w: *const W) Saved {
        return .{ .frame = w.frame, .scope = w.scope, .internal = w.internal, .automatic = w.automatic };
    }

    fn restore(w: *W, s: Saved) void {
        w.frame = s.frame;
        w.scope = s.scope;
        w.internal = s.internal;
        w.automatic = s.automatic;
    }

    // ---- statements ----

    const Item = struct { inst: Inst.Index, init: ?Inst.Index = null };

    /// The statements of body `b` in order (Sema's `stmt.statements`), a
    /// `for` loop holding the statement before it as its init.
    fn statements(w: *W, b: Vir.Body) EmitError![]const Item {
        const insts = w.vir.body(b);
        var used: std.AutoHashMapUnmanaged(Inst.Index, void) = .empty;
        for (insts) |i| {
            var buf: [3]Inst.Ref = undefined;
            const tg = Lower.tag(w.vir, i);
            const ops: []const Inst.Ref = switch (tg) {
                .call, .call_sys => digital.vpi.operandsOf(w.vir, i, &buf),
                else => continue, // else: only a call's arguments can be calls
            };
            for (ops) |r| if (r.toIndex()) |o| try used.put(w.a, o, {});
        }
        // A call another instruction reads is an operand, not a statement.
        for (insts) |i| switch (Inst.dataKind(Lower.tag(w.vir, i))) {
            .un_node => if (w.vir.instructions.items(.data)[@backingInt(i)].un_node.operand.toIndex()) |o| try used.put(w.a, o, {}),
            .pl_node => {
                var buf: [3]Inst.Ref = undefined;
                for (digital.vpi.operandsOf(w.vir, i, &buf)) |r| if (r.toIndex()) |o| try used.put(w.a, o, {});
                switch (Lower.tag(w.vir, i)) {
                    .store, .store_nb, .proc_assign, .force => {
                        const x = Lower.payload(w.vir, Inst.Bin, i);
                        for ([_]Inst.Ref{ x.lhs, x.rhs }) |r| if (r.toIndex()) |o| try used.put(w.a, o, {});
                    },
                    .store_timed, .store_nb_timed => {
                        const x = Lower.payload(w.vir, Inst.Timed, i);
                        for ([_]Inst.Ref{ x.lhs, x.rhs, x.timing }) |r| if (r.toIndex()) |o| try used.put(w.a, o, {});
                    },
                    .condbr => if (Lower.payload(w.vir, Inst.CondBr, i).cond.toIndex()) |o| try used.put(w.a, o, {}),
                    .case => if (Lower.payload(w.vir, Inst.Case, i).operand.toIndex()) |o| try used.put(w.a, o, {}),
                    .repeat => if (Lower.payload(w.vir, Inst.Repeat, i).count.toIndex()) |o| try used.put(w.a, o, {}),
                    .delay => if (Lower.payload(w.vir, Inst.Delay, i).value.toIndex()) |o| try used.put(w.a, o, {}),
                    .event_wait => if (Lower.payload(w.vir, Inst.EventWait, i).event.toIndex()) |o| try used.put(w.a, o, {}),
                    else => {}, // else: no other statement reads an operand here
                }
            },
            else => {}, // else: a leaf
        };
        var out: std.ArrayList(Item) = .empty;
        for (insts) |i| {
            const tg = Lower.tag(w.vir, i);
            if ((tg == .call_sys or tg == .call) and used.contains(i)) continue;
            if (!isStatement(tg)) continue;
            if (tg == .loop and Lower.payload(w.vir, Inst.Loop, i).step.len != 0 and out.items.len != 0) {
                const prev = out.pop().?;
                try out.append(w.a, .{ .inst = i, .init = prev.inst });
                continue;
            }
            try out.append(w.a, .{ .inst = i });
        }
        return out.items;
    }

    /// The one statement of body `b`, or none.
    fn one(w: *W, b: Vir.Body) EmitError!Obj {
        const items = try w.statements(b);
        if (items.len == 0) return .none;
        return w.stmt(items[0]);
    }

    /// A statement row of `vtype` for statement `i`, at its first pc.
    fn stmtRow(w: *W, vtype: c_int, i: Inst.Index, scope: Obj) EmitError!Obj {
        const pc = digital.vpi.siteOf(w.v, w.frame, i, .stmt);
        // Old locates no statement (no `src_tok`): vpiLineNo refuses.
        return w.row(vtype, if (pc != null) .stmt else .none, scope, "", 0, pc orelse 0);
    }

    /// Statement `it`'s row and its children's (old `code_stmt.stmtObj`);
    /// none for one with no §11.6.21 object.
    fn stmt(w: *W, it: Item) EmitError!Obj {
        if (w.depth >= 1 << 12) return error.Unsupported;
        w.depth += 1;
        defer w.depth -= 1;
        const i = it.inst;
        const x = w.vir;
        const data = x.instructions.items(.data)[@backingInt(i)];
        switch (Lower.tag(x, i)) {
            .block => {
                const blk = Lower.payload(x, Inst.Block, i);
                // AstGen's block carrying one statement's specs is that statement.
                const o = if (blk.flags.wrapper) blk: {
                    const inner = try w.statements(blk.body);
                    break :blk if (inner.len == 0) Obj.none else try w.stmt(inner[0]);
                } else try w.block(i);
                if (o != .none) try w.attach(o, w.frame, i, blk.attrs, false, 0);
                return o;
            },
            .store, .store_nb => {
                const s = Lower.payload(x, Inst.Bin, i);
                const lhs = try w.expr(s.lhs);
                const rhs = try w.expr(s.rhs);
                const o = try w.stmtRow(user.vpiAssignment, i, w.scope);
                try w.edge(o, user.vpiLhs, lhs);
                try w.edge(o, user.vpiRhs, rhs);
                // §11.6.22: drawn, absent with no intra-assignment control.
                try w.edge(o, user.vpiDelayControl, .none);
                try w.edge(o, user.vpiEventControl, .none);
                try w.edge(o, user.vpiRepeatControl, .none);
                try w.prop(o, user.vpiBlocking, Lower.tag(x, i) == .store);
                return o;
            },
            .store_timed, .store_nb_timed => {
                const t = Lower.payload(x, Inst.Timed, i);
                const lhs = try w.expr(t.lhs);
                const rhs = try w.expr(t.rhs);
                var dc: Obj = .none;
                var ec: Obj = .none;
                var rc: Obj = .none;
                if (t.timing.toIndex()) |ti| switch (Lower.tag(x, ti)) {
                    .delay_ctl => {
                        const e = try w.expr(x.instructions.items(.data)[@backingInt(ti)].un_node.operand);
                        dc = try w.row(user.vpiDelayControl, .none, w.module, "", 0, 0);
                        try w.edge(dc, user.vpiDelay, e);
                        // §11.6.22 NOTE: an assignment's control has no statement.
                        try w.edge(dc, user.vpiStmt, .none);
                    },
                    .event_ctl => ec = try w.eventControl(x.instructions.items(.data)[@backingInt(ti)].un_node.operand),
                    .repeat_ctl => {
                        const b = Lower.payload(x, Inst.Bin, ti);
                        const count = try w.expr(b.lhs);
                        const event = if (b.rhs.toIndex()) |e| (if (Lower.tag(x, e) == .event_ctl) x.instructions.items(.data)[@backingInt(e)].un_node.operand else b.rhs) else Inst.Ref.none;
                        const inner = try w.eventControl(event);
                        rc = try w.row(user.vpiRepeatControl, .none, w.module, "", 0, 0);
                        try w.edge(rc, user.vpiExpr, count);
                        try w.edge(rc, user.vpiEventControl, inner);
                    },
                    else => {}, // else: the lowering refused it
                };
                const o = try w.stmtRow(user.vpiAssignment, i, w.scope);
                try w.edge(o, user.vpiLhs, lhs);
                try w.edge(o, user.vpiRhs, rhs);
                try w.edge(o, user.vpiDelayControl, dc);
                try w.edge(o, user.vpiEventControl, ec);
                try w.edge(o, user.vpiRepeatControl, rc);
                try w.prop(o, user.vpiBlocking, Lower.tag(x, i) == .store_timed);
                return o;
            },
            .proc_assign, .force => {
                const s = Lower.payload(x, Inst.Bin, i);
                const lhs = try w.expr(s.lhs);
                const rhs = try w.expr(s.rhs);
                const o = try w.stmtRow(if (Lower.tag(x, i) == .force) user.vpiForce else user.vpiAssignStmt, i, w.scope);
                try w.edge(o, user.vpiLhs, lhs);
                try w.edge(o, user.vpiRhs, rhs);
                try w.donePc(o, i);
                return o;
            },
            .deassign, .release => {
                const lhs = try w.expr(data.un_node.operand);
                const o = try w.stmtRow(if (Lower.tag(x, i) == .release) user.vpiRelease else user.vpiDeassign, i, w.scope);
                try w.edge(o, user.vpiLhs, lhs);
                try w.donePc(o, i);
                return o;
            },
            .condbr => {
                const c = Lower.payload(x, Inst.CondBr, i);
                const cond = try w.expr(c.cond);
                const then = try w.one(c.then);
                const has_else = c.@"else".len != 0;
                const els = if (has_else) try w.one(c.@"else") else Obj.none;
                const o = try w.stmtRow(if (has_else) user.vpiIfElse else user.vpiIf, i, w.scope);
                try w.edge(o, user.vpiCondition, cond);
                try w.edge(o, user.vpiStmt, then);
                if (has_else) try w.edge(o, user.vpiElseStmt, els);
                return o;
            },
            .case => {
                const c = Lower.payload(x, Inst.Case, i);
                const cond = try w.expr(c.operand);
                const arms = x.list(Inst.Arm, c.arms);
                const items = try w.a.alloc(Obj, arms.len);
                for (arms, items) |arm, *item| {
                    const values = x.list(Inst.Ref, arm.values);
                    const labels = try w.a.alloc(Obj, values.len);
                    for (values, labels) |val, *lb| lb.* = try w.expr(val);
                    const body = try w.one(arm.body);
                    item.* = try w.row(user.vpiCaseItem, .none, w.module, "", 0, 0);
                    try w.edge(item.*, user.vpiStmt, body);
                    try w.list(item.*, user.vpiExpr, labels);
                }
                const o = try w.stmtRow(user.vpiCase, i, w.scope);
                try w.edge(o, user.vpiCondition, cond);
                try w.list(o, user.vpiCaseItem, items);
                try w.prop(o, user.vpiCaseType, switch (c.flags.kind) {
                    .case => user.vpiCaseExact,
                    .casex => user.vpiCaseX,
                    .casez => user.vpiCaseZ,
                });
                return o;
            },
            .loop => {
                const lp = Lower.payload(x, Inst.Loop, i);
                if (lp.cond.len == 0) {
                    const body = try w.one(lp.body);
                    const o = try w.stmtRow(user.vpiForever, i, w.scope);
                    try w.edge(o, user.vpiStmt, body);
                    return o;
                }
                if (it.init) |init| {
                    const first = try w.stmt(.{ .inst = init });
                    const cond = try w.expr(last(x, lp.cond));
                    const inc = try w.one(lp.step);
                    const body = try w.one(lp.body);
                    // The for statement starts where its init does.
                    const pc = digital.vpi.siteOf(w.v, w.frame, init, .stmt);
                    const o = try w.row(user.vpiFor, if (pc != null) .stmt else .none, w.scope, "", 0, pc orelse 0);
                    try w.edge(o, user.vpiForInitStmt, first);
                    try w.edge(o, user.vpiCondition, cond);
                    try w.edge(o, user.vpiForIncStmt, inc);
                    try w.edge(o, user.vpiStmt, body);
                    return o;
                }
                const cond = try w.expr(last(x, lp.cond));
                const body = try w.one(lp.body);
                const o = try w.stmtRow(user.vpiWhile, i, w.scope);
                try w.edge(o, user.vpiCondition, cond);
                try w.edge(o, user.vpiStmt, body);
                return o;
            },
            .repeat => {
                const rp = Lower.payload(x, Inst.Repeat, i);
                const count = try w.expr(rp.count);
                const body = try w.one(rp.body);
                const o = try w.stmtRow(user.vpiRepeat, i, w.scope);
                try w.edge(o, user.vpiCondition, count);
                try w.edge(o, user.vpiStmt, body);
                return o;
            },
            .delay => {
                const d = Lower.payload(x, Inst.Delay, i);
                const e = try w.expr(d.value);
                const body = try w.one(d.body);
                const o = try w.stmtRow(user.vpiDelayControl, i, w.scope);
                try w.edge(o, user.vpiDelay, e);
                try w.edge(o, user.vpiStmt, body);
                try structure.writtenDelays(w, o, &.{d.value});
                return o;
            },
            .event_wait => {
                const e = Lower.payload(x, Inst.EventWait, i);
                const cond = try w.expr(e.event);
                const body = try w.one(e.body);
                const o = try w.stmtRow(user.vpiEventControl, i, w.scope);
                try w.edge(o, user.vpiCondition, cond);
                try w.edge(o, user.vpiStmt, body);
                return o;
            },
            .wait => {
                const wt = Lower.payload(x, Inst.Wait, i);
                const cond = try w.expr(last(x, wt.cond));
                const body = try w.one(wt.body);
                const o = try w.stmtRow(user.vpiWait, i, w.scope);
                try w.edge(o, user.vpiCondition, cond);
                try w.edge(o, user.vpiStmt, body);
                return o;
            },
            .trigger => {
                const e = try w.expr(data.un_node.operand);
                const o = try w.stmtRow(user.vpiEventStmt, i, w.scope);
                try w.edge(o, user.vpiNamedEvent, e);
                return o;
            },
            // AMS §11.6.24 disable -> scope, IEEE 1364-2005 §26.6.38 -> expr.
            .disable => {
                const target = w.scopeNamed(data.un_node.operand);
                const o = try w.stmtRow(user.vpiDisable, i, w.scope);
                try w.edge(o, user.vpiScope, target);
                try w.edge(o, user.vpiExpr, target);
                return o;
            },
            .call_sys => {
                if (digital.vpi.siteOf(w.v, w.frame, i, .systf)) |at| if (w.systf.get(at)) |o| {
                    w.b.setScope(o, w.scope);
                    return o;
                };
                const s = Lower.payload(x, Inst.SysCall, i);
                const args = try w.exprs(x.list(Inst.Ref, s.args));
                const o = try w.stmtRow(user.vpiSysTaskCall, i, w.scope);
                w.b.rows.items(.name)[@backingInt(o)] = try w.b.str(x.string(s.name));
                try w.list(o, user.vpiArgument, args);
                try w.line(o, i);
                try w.decompile(o, i);
                try w.attach(o, w.frame, i, x.callAttrs(i), false, 0);
                return o;
            },
            // A.6.9 a task enable (§11.6.16 task call -> task).
            .call => {
                const c = Lower.payload(x, Inst.Call, i);
                const args = try w.exprs(x.list(Inst.Ref, c.args));
                const task = w.calleeOf(c.callee);
                const o = try w.stmtRow(user.vpiTaskCall, i, w.scope);
                w.b.rows.items(.name)[@backingInt(o)] = try w.b.str(w.calleeName(c.callee));
                try w.edge(o, user.vpiTask, task);
                try w.list(o, user.vpiArgument, args);
                try w.line(o, i);
                try w.decompile(o, i);
                try w.attach(o, w.frame, i, x.callAttrs(i), false, 0);
                return o;
            },
            else => return .none, // else: a jump, or no statement of the digital model
        }
    }

    /// `k.done_pc`: the last override instruction statement `i` runs.
    fn donePc(w: *W, o: Obj, i: Inst.Index) EmitError!void {
        const sites = digital.vpi.sitesOf(w.v, w.frame, i, .stmt_done);
        if (sites.len == 0) return;
        try w.b.prop(o, Table.k.done_pc, @bitCast(sites[sites.len - 1].value));
    }

    /// An intra-assignment event control on `event` (its vpiCondition).
    fn eventControl(w: *W, event: Inst.Ref) EmitError!Obj {
        const e = try w.expr(event);
        const o = try w.row(user.vpiEventControl, .none, w.module, "", 0, 0);
        try w.edge(o, user.vpiCondition, e);
        try w.edge(o, user.vpiStmt, .none);
        return o;
    }

    /// A begin-end or fork-join block; a named one is a scope of its own
    /// (§12.5), made and named before its statements so a `disable` inside
    /// finds it.
    fn block(w: *W, i: Inst.Index) EmitError!Obj {
        const blk = Lower.payload(w.vir, Inst.Block, i);
        const name = w.vir.string(blk.name);
        const named = name.len != 0;
        const vtype: c_int = if (blk.flags.fork) (if (named) user.vpiNamedFork else user.vpiFork) else if (named) user.vpiNamedBegin else user.vpiBegin;
        const o = try w.stmtRow(vtype, i, w.scope);
        const saved = w.save();
        defer w.restore(saved);
        var inner: std.ArrayList(Obj) = .empty;
        var events: Events = .{ .scalars = &.{}, .arrays = &.{} };
        if (named) {
            w.b.rows.items(.name)[@backingInt(o)] = try w.b.str(name);
            try w.nameable(o);
            try w.decl_obj.put(w.a, i, o);
            try w.internal.append(w.a, o);
            if (digital.vpi.siteOf(w.v, w.frame, i, .frame)) |bf| w.frame = bf;
            w.scope = o;
            w.internal = &inner;
            events = try w.eventDecls(w.vir.body(blk.body));
        }
        const items = try w.statements(blk.body);
        const stmts = try w.a.alloc(Obj, items.len);
        for (items, stmts) |it, *s| s.* = try w.stmt(it);
        try w.list(o, user.vpiStmt, stmts);
        if (named) {
            try w.list(o, user.vpiInternalScope, inner.items);
            try w.list(o, user.vpiNamedEvent, events.scalars);
            try w.list(o, user.vpiNamedEventArray, events.arrays);
        }
        return o;
    }

    // ---- expressions ----

    pub fn exprs(w: *W, refs: []const Inst.Ref) EmitError![]const Obj {
        const out = try w.a.alloc(Obj, refs.len);
        for (refs, out) |r, *o| o.* = try w.expr(r);
        return out;
    }

    /// The object expression `r` denotes: the declared object a name names,
    /// else a new row (old `code_expr.exprObj`); none for a form this model
    /// does not hold.
    pub fn expr(w: *W, r: Inst.Ref) EmitError!Obj {
        const i = r.toIndex() orelse return .none;
        if (w.depth >= 1 << 12) return error.Unsupported;
        w.depth += 1;
        defer w.depth -= 1;
        const x = w.vir;
        const tg = Lower.tag(x, i);
        const data = x.instructions.items(.data)[@backingInt(i)];
        const site = digital.vpi.siteOf(w.v, w.frame, i, .expr);
        const class: Table.Class = if (site != null) .expr else .none;
        const payload = site orelse 0;
        const o: Obj = switch (tg) {
            .decl_ref => return w.declObj(data.decl_tok.decl),
            .str_ref => return w.lookupName(x.string(data.str_tok.start)),
            // IEEE 1364-2005 §26.6.26 vpiConstType: the base the literal was
            // written in (an unsized one without a base is decimal).
            .int => blk: {
                if (site != null) break :blk try w.literal(class, payload, 32, user.vpiDecConst);
                const c = try w.b.constant(@bitCast(Program.Ty.int(32, true)), &.{data.int & 0xffff_ffff}, &.{0});
                break :blk try w.literal(.constant, c, 32, user.vpiDecConst);
            },
            .real => blk: {
                if (site != null) break :blk try w.literal(class, payload, 64, user.vpiRealConst);
                const c = try w.b.constant(@bitCast(Program.Ty.real_ty), &.{@as(u64, @bitCast(data.float))}, &.{0});
                break :blk try w.literal(.constant, c, 64, user.vpiRealConst);
            },
            .str => try w.literal(class, payload, 0, user.vpiStringConst),
            .big_int => blk: {
                const bi = Lower.payload(x, Inst.BigInt, i);
                const digits = x.string(bi.digits);
                const unknown = std.mem.findAny(u8, digits, "xzXZ?") != null;
                const ct: c_int = if (unknown) 0 else switch (bi.flags.radix) {
                    2 => user.vpiBinaryConst,
                    8 => user.vpiOctConst,
                    16 => user.vpiHexConst,
                    else => user.vpiDecConst,
                };
                break :blk try w.literal(class, payload, if (bi.size == 0) 32 else bi.size, ct);
            },
            .pos, .neg, .not, .bit_not, .red_and, .red_nand, .red_or, .red_nor, .red_xor, .red_xnor, .posedge, .negedge => try w.operation(opType(tg), &.{data.un_node.operand}, class, payload),
            .add, .sub, .mul, .div, .mod, .pow, .shl, .shr, .ashl, .ashr, .lt, .gt, .lte, .gte, .eq, .neq, .case_eq, .case_neq, .bit_and, .bit_or, .bit_xor, .bit_xnor, .bool_and, .bool_or, .event_or => blk: {
                const b = Lower.payload(x, Inst.Bin, i);
                break :blk try w.operation(opType(tg), &.{ b.lhs, b.rhs }, class, payload);
            },
            .ternary => blk: {
                const t = Lower.payload(x, Inst.Triple, i);
                break :blk try w.operation(user.vpiConditionOp, &.{ t.a, t.b, t.c }, class, payload);
            },
            .concat => try w.operation(user.vpiConcatOp, x.list(Inst.Ref, Lower.payload(x, Inst.Refs, i)), class, payload),
            // §11.6.19 NOTE: a multiple concatenation's first operand is the
            // multiplier, the rest the concatenation's expressions.
            .replicate => blk: {
                const b = Lower.payload(x, Inst.Bin, i);
                var ops: std.ArrayList(Inst.Ref) = .empty;
                try ops.append(w.a, b.lhs);
                if (b.rhs.toIndex()) |c| {
                    if (Lower.tag(x, c) == .concat) try ops.appendSlice(w.a, x.list(Inst.Ref, Lower.payload(x, Inst.Refs, c))) else try ops.append(w.a, b.rhs);
                }
                break :blk try w.operation(user.vpiMultiConcatOp, ops.items, class, payload);
            },
            .elem, .slice, .slice_up, .slice_down => return w.select(i, class, payload),
            .call => blk: {
                const c = Lower.payload(x, Inst.Call, i);
                const args = try w.exprs(x.list(Inst.Ref, c.args));
                const func = w.calleeOf(c.callee);
                const o = try w.row(user.vpiFuncCall, class, w.module, w.calleeName(c.callee), 0, payload);
                try w.edge(o, user.vpiFunction, func);
                try w.list(o, user.vpiArgument, args);
                if (w.func_type.get(func)) |ft| try w.prop(o, user.vpiFuncType, ft);
                break :blk o;
            },
            .call_sys => blk: {
                if (digital.vpi.siteOf(w.v, w.frame, i, .systf)) |at| if (w.systf.get(at)) |o| return o;
                const s = Lower.payload(x, Inst.SysCall, i);
                const args = try w.exprs(x.list(Inst.Ref, s.args));
                const o = try w.row(user.vpiSysFuncCall, class, w.module, x.string(s.name), 0, payload);
                try w.list(o, user.vpiArgument, args);
                break :blk o;
            },
            else => return .none, // else: a form this model holds no object for (old: none)
        };
        // Old locates a call only (its `src_tok`).
        if (tg == .call or tg == .call_sys) try w.line(o, i);
        try w.decompile(o, i);
        try w.attach(o, w.frame, i, x.callAttrs(i), false, 0);
        return o;
    }

    pub fn literal(w: *W, class: Table.Class, payload: u32, size: u32, const_type: c_int) EmitError!Obj {
        const o = try w.row(user.vpiConstant, class, .none, "", size, payload);
        if (const_type != 0) try w.prop(o, user.vpiConstType, const_type);
        return o;
    }

    /// §11.6.19 a vpiOperation of `op` over `operands`, each an expression.
    pub fn operation(w: *W, op: c_int, operands: []const Inst.Ref, class: Table.Class, payload: u32) EmitError!Obj {
        const items = try w.exprs(operands);
        const o = try w.row(user.vpiOperation, class, .none, "", 0, payload);
        try w.list(o, user.vpiOperand, items);
        try w.prop(o, user.vpiOpType, op);
        return o;
    }

    /// A select (old `code_expr.select`): an array element the model holds
    /// (a constant index), else a bit of a vector with vpiParent and
    /// vpiIndex, a part-select, or an IEEE 1364-2005 §5.2.1 indexed one.
    fn select(w: *W, i: Inst.Index, class: Table.Class, payload: u32) EmitError!Obj {
        const x = w.vir;
        const tg = Lower.tag(x, i);
        const base_ref, const a_ref, const b_ref = switch (tg) {
            .elem => blk: {
                const b = Lower.payload(x, Inst.Bin, i);
                break :blk .{ b.lhs, b.rhs, Inst.Ref.none };
            },
            else => blk: { // else: every other instruction takes the general case
                const t = Lower.payload(x, Inst.Triple, i);
                break :blk .{ t.a, t.b, t.c };
            },
        };
        if (tg == .elem) if (try w.eventSelect(i)) |o| return o;
        const base = try w.expr(base_ref);
        if (tg == .elem and base != .none) if (w.members_of.get(base)) |members| if (constIndex(x, a_ref)) |want| {
            for (members) |m| if (w.index_of.get(m) == want) return m;
        };
        const o = switch (tg) {
            .slice_up, .slice_down => blk: {
                const be = try w.expr(a_ref);
                const we = try w.expr(b_ref);
                const o = try w.row(user.vpiIndexedPartSelect, class, .none, "", 0, payload);
                try w.edge(o, user.vpiParent, base);
                try w.edge(o, user.vpiBaseExpr, be);
                try w.edge(o, user.vpiWidthExpr, we);
                try w.prop(o, user.vpiIndexedPartSelectType, if (tg == .slice_up) user.vpiPosIndexed else user.vpiNegIndexed);
                break :blk o;
            },
            .slice => blk: {
                const le = try w.expr(a_ref);
                const re = try w.expr(b_ref);
                const o = try w.row(user.vpiPartSelect, class, .none, "", 0, payload);
                try w.edge(o, user.vpiParent, base);
                try w.edge(o, user.vpiLeftRange, le);
                try w.edge(o, user.vpiRightRange, re);
                break :blk o;
            },
            else => blk: { // else: every other instruction takes the general case
                const ie = try w.expr(a_ref);
                const vt: c_int = if (base != .none and w.b.rows.items(.vtype)[@backingInt(base)] == user.vpiNamedEventArray)
                    user.vpiNamedEvent
                else if (base != .none and w.b.rows.items(.vtype)[@backingInt(base)] == user.vpiNet) user.vpiNetBit else user.vpiRegBit;
                const o = try w.row(vt, if (vt == user.vpiNamedEvent) .none else class, .none, "", 0, payload);
                try w.edge(o, user.vpiParent, base);
                try w.edge(o, user.vpiIndex, ie);
                if (vt == user.vpiNamedEvent) {
                    try w.prop(o, user.vpiArray, true);
                    try w.prop(o, user.vpiAutomatic, w.automatic);
                }
                break :blk o;
            },
        };
        try w.decompile(o, i);
        return o;
    }

    /// IEEE 1364-2005 §26.6.11 `a[i]...[k]` of a named event array `a`: the
    /// declared element constant indices select (old `eventIndexValue`),
    /// else a reference whose put triggers the element its one index
    /// selects then (`Class.expr` over the retained index); null when `a`
    /// is no event array.
    fn eventSelect(w: *W, i: Inst.Index) EmitError!?Obj {
        const x = w.vir;
        var rank: usize = 0;
        var at = i;
        var base_ref: Inst.Ref = .none;
        while (Lower.tag(x, at) == .elem) : (rank += 1) {
            if (rank >= 64) return null;
            base_ref = Lower.payload(x, Inst.Bin, at).lhs;
            at = base_ref.toIndex() orelse return null;
        }
        switch (Lower.tag(x, at)) {
            .decl_ref, .str_ref => {},
            else => return null, // else: no named array
        }
        const array = try w.expr(base_ref);
        if (array == .none or w.b.rows.items(.vtype)[@backingInt(array)] != user.vpiNamedEventArray) return null;
        const indices = try w.a.alloc(Obj, rank);
        const values = try w.a.alloc(?i64, rank);
        var cur = i;
        for (indices, values) |*ix, *val| {
            const b = Lower.payload(x, Inst.Bin, cur);
            ix.* = try w.expr(b.rhs);
            val.* = literalValue(x, b.rhs);
            cur = b.lhs.toIndex().?;
        }
        if (w.members_of.get(array)) |members| for (members) |m| {
            const have = w.event_index.get(m) orelse continue;
            if (have.len != rank) continue;
            const same = for (have, values) |h, v| {
                if (v == null or v.? != h) break false;
            } else true;
            if (same) return m;
        };
        const idx_site = if (rank == 1) if (Lower.payload(x, Inst.Bin, i).rhs.toIndex()) |ri| digital.vpi.siteOf(w.v, w.frame, ri, .expr) else null else null;
        const automatic = w.automatic or w.auto_arrays.contains(array);
        const o = try w.row(user.vpiNamedEvent, if (idx_site != null and !automatic) .expr else .none, .none, "", 0, idx_site orelse 0);
        try w.edge(o, user.vpiParent, array);
        try w.edge(o, user.vpiIndex, indices[0]);
        try w.list(o, user.vpiIndex, indices);
        try w.prop(o, user.vpiArray, true);
        try w.prop(o, user.vpiAutomatic, automatic);
        return o;
    }

    /// The object declaration `d` names from `w.frame`: this half's row for
    /// the name it binds, the scope or subroutine it is, else the
    /// declarations half's row of that name in the scope that binds it.
    pub fn declObj(w: *W, d: Inst.Index) Obj {
        if (w.decl_obj.get(d)) |o| switch (Lower.tag(w.vir, d)) {
            .block => return o,
            else => {}, // else: a function's name is its result variable inside it
        };
        const first = canon(w.vir, d);
        var f = w.frame;
        var steps: usize = 0;
        while (f != none) : (f = w.v.frames[f].parent) {
            assert(steps <= w.v.frames.len);
            steps += 1;
            const at = w.v.frames[f].names.get(first) orelse continue;
            const n = &w.v.names[at];
            if (w.named.get(n)) |o| return o;
            switch (n.kind) {
                .sub => return if (n.slot < w.sub_obj.len) w.sub_obj[n.slot] else .none,
                .scope => return if (n.slot < w.cx.scope_obj.len) w.cx.scope_obj[n.slot] else .none,
                .genvar => return .none,
                .variable, .net, .param, .event => {},
            }
            const so = w.cx.scope_obj[w.v.frames[f].scope];
            const name = declName(w.vir, first) orelse return .none;
            const s = w.b.str(name) catch return .none;
            if (w.by_name.get(.{ .scope = so, .name = s })) |o| return o;
            return if (n.slot < w.cx.slot_obj.len) w.cx.slot_obj[n.slot] else .none;
        }
        return .none;
    }

    /// The object `name` names up the scope chain from `w.scope`.
    fn lookupName(w: *W, name: []const u8) Obj {
        const s = w.b.str(name) catch return .none;
        var at = w.scope;
        var steps: usize = 0;
        while (at != .none) : (at = w.b.rows.items(.scope)[@backingInt(at)]) {
            assert(steps <= w.b.rows.len);
            steps += 1;
            if (w.by_name.get(.{ .scope = at, .name = s })) |o| return o;
            if (w.b.rows.items(.vtype)[@backingInt(at)] == user.vpiModule) break;
        }
        return .none;
    }

    /// The named block, task or function a `disable` names.
    fn scopeNamed(w: *W, r: Inst.Ref) Obj {
        const i = r.toIndex() orelse return .none;
        return switch (Lower.tag(w.vir, i)) {
            .decl_ref => w.decl_obj.get(w.vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl) orelse .none,
            .str_ref => w.lookupName(w.vir.string(w.vir.instructions.items(.data)[@backingInt(i)].str_tok.start)),
            else => .none, // else: a hierarchical name, which the model does not resolve
        };
    }

    /// The task or function row a call's callee names.
    fn calleeOf(w: *W, callee: Inst.Ref) Obj {
        const i = callee.toIndex() orelse return .none;
        return switch (Lower.tag(w.vir, i)) {
            .decl_ref => w.decl_obj.get(w.vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl) orelse .none,
            .str_ref => w.lookupName(w.vir.string(w.vir.instructions.items(.data)[@backingInt(i)].str_tok.start)),
            else => .none, // else: a hierarchical callee
        };
    }

    fn calleeName(w: *W, callee: Inst.Ref) []const u8 {
        const i = callee.toIndex() orelse return "";
        return switch (Lower.tag(w.vir, i)) {
            .decl_ref => declName(w.vir, w.vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl) orelse "",
            .str_ref => w.vir.string(w.vir.instructions.items(.data)[@backingInt(i)].str_tok.start),
            else => "", // else: a hierarchical callee
        };
    }

    // ---- vpiUse ----

    /// IEEE 1364-2005 §26.6.25/§26.6.43 vpiUse of every simple object: the
    /// behavioural rows with an edge (not vpiParent, vpiScope, vpiModule)
    /// or a list item that is it, or a select of it, ascending, each once.
    fn uses(w: *W) EmitError!void {
        const rows = w.b.rows.slice();
        const vtypes = rows.items(.vtype);
        var pairs: std.ArrayList([2]u32) = .empty;
        for (w.b.edges.items) |e| {
            if (!isCode(vtypes[@backingInt(e.from)])) continue;
            if (e.tag == user.vpiParent or e.tag == user.vpiScope or e.tag == user.vpiModule) continue;
            try w.reach(&pairs, e.to, e.from);
        }
        for (w.b.lists.items) |li| {
            if (!isCode(vtypes[@backingInt(li.from)])) continue;
            for (w.b.members.items[li.members.start..][0..li.members.len]) |m| try w.reach(&pairs, m, li.from);
        }
        std.mem.sort([2]u32, pairs.items, {}, struct {
            fn lt(_: void, a: [2]u32, b: [2]u32) bool {
                return if (a[0] != b[0]) a[0] < b[0] else a[1] < b[1];
            }
        }.lt);
        var at: usize = 0;
        var users: std.ArrayList(Obj) = .empty;
        for (0..w.b.rows.len) |r| {
            users.clearRetainingCapacity();
            while (at < pairs.items.len and pairs.items[at][0] == r) : (at += 1) {
                const u: Obj = @fromBackingInt(pairs.items[at][1]);
                if (users.items.len == 0 or users.items[users.items.len - 1] != u) try users.append(w.a, u);
            }
            const o: Obj = @fromBackingInt(@as(u32, @intCast(r)));
            if (simple(w.b, o)) try w.b.list(o, @intCast(user.vpiUse), try w.a.dupe(Obj, users.items));
        }
    }

    fn reach(w: *W, pairs: *std.ArrayList([2]u32), to: Obj, from: Obj) EmitError!void {
        try pairs.append(w.a, .{ @backingInt(to), @backingInt(from) });
        switch (w.b.rows.items(.vtype)[@backingInt(to)]) {
            user.vpiPartSelect, user.vpiIndexedPartSelect, user.vpiNetBit, user.vpiRegBit => {},
            else => return, // else: only a select names a part of another object
        }
        if (w.parent_of.get(to)) |p| try pairs.append(w.a, .{ @backingInt(p), @backingInt(from) });
    }
};

/// IEEE 1364-2005 §26.6.42's decorated elements (old `attribute.supports`):
/// vpi_iterate(vpiAttribute) is a relationship of theirs, empty when none.
fn decorated(w: *const W, o: Obj) bool {
    const vtype = w.b.rows.items(.vtype)[@backingInt(o)];
    // A memory word (an element of an array) is not one.
    if (vtype == user.vpiReg) return !w.parent_of.contains(o);
    return decoratedType(vtype);
}

/// `decorated` by type alone (a reg counted as one).
pub fn decoratedType(vtype: u16) bool {
    return switch (vtype) {
        user.vpiModule, user.vpiPort, user.vpiNet, user.vpiReg, user.vpiIntegerVar, user.vpiRealVar, user.vpiTimeVar, user.vpiRegArray, user.vpiNetArray => true,
        user.vpiAnalog, user.vpiContrib, user.vpiAccessFunc, user.vpiAlways, user.vpiInitial, user.vpiAssignStmt, user.vpiAssignment, user.vpiBegin, user.vpiCase, user.vpiContAssign, user.vpiDeassign, user.vpiDelayControl, user.vpiDisable, user.vpiEventControl, user.vpiEventStmt, user.vpiFor, user.vpiForce, user.vpiForever, user.vpiFork, user.vpiIf, user.vpiIfElse, user.vpiNamedBegin, user.vpiNamedFork, user.vpiNullStmt, user.vpiRelease, user.vpiRepeat, user.vpiRepeatControl, user.vpiWait, user.vpiWhile, user.vpiTaskCall, user.vpiSysTaskCall, user.vpiOperation, user.vpiFuncCall, user.vpiSysFuncCall, user.vpiTask, user.vpiFunction, user.vpiNamedEvent, user.vpiNamedEventArray, user.vpiGate, user.vpiSwitch, user.vpiUdp, user.vpiPrimTerm, user.vpiModPath, user.vpiPathTerm, user.vpiTchk, user.vpiTchkTerm, user.vpiParamAssign, user.vpiTableEntry => true,
        else => false, // else: helper objects, selects and constants are no decorated element
    };
}

/// Sema's `stmt.isStatement`.
fn isStatement(tg: Inst.Tag) bool {
    return switch (tg) {
        .block, .condbr, .case, .loop, .repeat, .wait, .delay, .event_wait, .store, .store_nb, .proc_assign, .force, .store_timed, .store_nb_timed, .deassign, .release, .trigger, .disable, .ret, .brk, .cont, .call_sys, .call, .contrib, .contrib_indirect => true,
        else => false, // else: a declaration or an expression
    };
}

/// Old's `.code` class: every type but the declared objects'.
fn isCode(vtype: u16) bool {
    return switch (vtype) {
        user.vpiModule, user.vpiPort, user.vpiNet, user.vpiReg, user.vpiParameter, user.vpiIntegerVar, user.vpiRealVar, user.vpiTimeVar, user.vpiRegArray, user.vpiNetArray, user.vpiVarSelect, user.vpiModuleArray, user.vpiConstant, user.vpiDiscipline, user.vpiNature, user.vpiNode, user.vpiBranch, user.vpiQuantity => false,
        else => true,
    };
}

/// Old `reverse_index.uses`' simple objects.
fn simple(b: *const Table.Builder, o: Obj) bool {
    const r = @backingInt(o);
    return switch (b.rows.items(.vtype)[r]) {
        user.vpiNet, user.vpiReg, user.vpiTimeVar, user.vpiParameter, user.vpiVarSelect, user.vpiNetBit, user.vpiRegBit => true,
        user.vpiIntegerVar, user.vpiRealVar => b.rows.items(.class)[r] != .none or b.rows.items(.size)[r] != 0,
        else => false,
    };
}

/// The name row frame `f` itself binds declaration `i` to.
fn ownName(v: *const digital.Vpi, f: u32, i: Inst.Index) ?*const digital.Name {
    const at = v.frames[f].names.get(i) orelse return null;
    return &v.names[at];
}

/// The last instruction of body `b` (its value), or none.
pub fn last(x: *const Vir, b: Vir.Body) Inst.Ref {
    const insts = x.body(b);
    return if (insts.len == 0) .none else insts[insts.len - 1].toRef();
}

/// A declaration's group's first declaration (`prev`).
fn canon(x: *const Vir, i: Inst.Index) Inst.Index {
    const prev: Inst.Ref = switch (Lower.tag(x, i)) {
        .io => Lower.payload(x, Inst.Io, i).prev,
        .net => Lower.payload(x, Inst.Net, i).prev,
        .variable => Lower.payload(x, Inst.Variable, i).prev,
        .param => Lower.payload(x, Inst.Param, i).prev,
        .event, .genvar => Lower.payload(x, Inst.Name, i).prev,
        else => .none, // else: declares no group
    };
    return prev.toIndex() orelse i;
}

fn declName(x: *const Vir, i: Inst.Index) ?[]const u8 {
    return switch (Lower.tag(x, i)) {
        .io => x.string(Lower.payload(x, Inst.Io, i).name),
        .net => x.string(Lower.payload(x, Inst.Net, i).name),
        .variable => x.string(Lower.payload(x, Inst.Variable, i).name),
        .param => x.string(Lower.payload(x, Inst.Param, i).name),
        .event, .genvar => x.string(Lower.payload(x, Inst.Name, i).name),
        .function => x.string(Lower.payload(x, Inst.Function, i).name),
        .block => x.string(Lower.payload(x, Inst.Block, i).name),
        .instance => x.string(Lower.payload(x, Inst.Instance, i).name),
        else => null, // else: declares no name
    };
}

/// The storage keyword of the group `first` begins among `all`.
fn storageOf(x: *const Vir, all: []const Inst.Index, first: Inst.Index) Inst.Storage {
    var storage: Inst.Storage = .none;
    for (all) |i| {
        if (canon(x, i) != first) continue;
        const st: Inst.Storage = switch (Lower.tag(x, i)) {
            .io => Lower.payload(x, Inst.Io, i).flags.storage,
            .variable => Lower.payload(x, Inst.Variable, i).flags.storage,
            else => continue, // else: carries no storage keyword
        };
        if (st != .none) storage = st;
    }
    return storage;
}

/// A bound written as an integer literal (or its negation), or null.
pub fn literalValue(x: *const Vir, r: Inst.Ref) ?i64 {
    const i = r.toIndex() orelse return null;
    return switch (Lower.tag(x, i)) {
        .int => std.math.cast(i64, x.instructions.items(.data)[@backingInt(i)].int),
        .neg => if (literalValue(x, x.instructions.items(.data)[@backingInt(i)].un_node.operand)) |v| -v else null,
        // A based or sized literal with no x or z digit, as wide as an i64.
        .big_int => blk: {
            const bi = Lower.payload(x, Inst.BigInt, i);
            const digits = x.string(bi.digits);
            const radix: u8 = if (bi.flags.radix == 0) 10 else bi.flags.radix;
            break :blk std.fmt.parseInt(i64, digits, radix) catch null;
        },
        else => null, // else: a bound the emitter does not fold
    };
}

/// A constant index written as a plain integer, or null.
fn constIndex(x: *const Vir, r: Inst.Ref) ?i64 {
    const i = r.toIndex() orelse return null;
    return switch (Lower.tag(x, i)) {
        .int => std.math.cast(i64, x.instructions.items(.data)[@backingInt(i)].int),
        else => null, // else: old matches an integer literal only
    };
}

/// Annex G vpiOpType of an operator instruction.
pub fn opType(tg: Inst.Tag) c_int {
    return switch (tg) {
        .pos => user.vpiPlusOp,
        .neg => user.vpiMinusOp,
        .not => user.vpiNotOp,
        .bit_not => user.vpiBitNegOp,
        .red_and => user.vpiUnaryAndOp,
        .red_nand => user.vpiUnaryNandOp,
        .red_or => user.vpiUnaryOrOp,
        .red_nor => user.vpiUnaryNorOp,
        .red_xor => user.vpiUnaryXorOp,
        .red_xnor => user.vpiUnaryXNorOp,
        .posedge => user.vpiPosedgeOp,
        .negedge => user.vpiNegedgeOp,
        .add => user.vpiAddOp,
        .sub => user.vpiSubOp,
        .mul => user.vpiMultOp,
        .div => user.vpiDivOp,
        .mod => user.vpiModOp,
        .pow => user.vpiPowerOp,
        .shl => user.vpiLShiftOp,
        .shr => user.vpiRShiftOp,
        .ashl => user.vpiArithLShiftOp,
        .ashr => user.vpiArithRShiftOp,
        .lt => user.vpiLtOp,
        .gt => user.vpiGtOp,
        .lte => user.vpiLeOp,
        .gte => user.vpiGeOp,
        .eq => user.vpiEqOp,
        .neq => user.vpiNeqOp,
        .case_eq => user.vpiCaseEqOp,
        .case_neq => user.vpiCaseNeqOp,
        .bit_and => user.vpiBitAndOp,
        .bit_or => user.vpiBitOrOp,
        .bit_xor => user.vpiBitXorOp,
        .bit_xnor => user.vpiBitXNorOp,
        .bool_and => user.vpiLogAndOp,
        .bool_or => user.vpiLogOrOp,
        .event_or => user.vpiEventOrOp,
        else => unreachable, // else: `expr` passes operators only
    };
}

// A module with an `always`, an if, a case, a for, a function call, a
// nonblocking assignment and a delay, through the front end, elaboration
// and the digital lowering under `vpi`, emitted. Oracle: the Program's own
// instructions (IEEE 1364-2005 §27.33.1.1: a cbStmt fires "before the
// statement executes", so a statement row's pc is the instruction that
// starts it), and the source text for vpiDecompile (§26.6.26 b).
test "emit: a statement row is at the pc of the instruction that starts it; an operation decompiles as written" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const src =
        \\module t; reg [3:0] a, b, c; reg clk; integer i;
        \\  function [3:0] inc(input [3:0] v); inc = v + 1; endfunction
        \\  always @(posedge clk) begin
        \\    if (a == 4'd1) b <= a + b; else b <= 0;
        \\    case (a) 4'd2: c = 1; default: c = 2; endcase
        \\    for (i = 0; i < 2; i = i + 1) c = inc(c);
        \\    #1 a = b;
        \\  end
        \\endmodule
        \\
    ;
    var pp: vams.Preprocessor = .init(a, .{ .std_defs = false });
    try pp.addUnit("t.v", src);
    while (try pp.run()) |_| return error.UnexpectedInclude;
    const out = pp.output();
    const tree = try a.create(vams.Ast);
    tree.* = try vams.Ast.parse(a, try a.dupeSentinel(u8, out.text, 0), .{});
    const vir = try vams.AstGen.generate(a, tree, .{ .directives = out.directives });
    var zcu: sema.Zcu = try .init(a);
    _ = try zcu.addFile("t.v", vir, 0);
    try sema.Sema.elaborate(&zcu, .{ .roots = .first });
    var why: digital.Why = .{};
    const outp = try a.create(vams.Preprocessor.Output);
    outp.* = out;
    const lowered = digital.lower(a, &zcu, .{ .sources = &.{.{ .tree = tree, .pp = outp }}, .vpi = true }, &why) catch |e| {
        std.debug.print("lowering {t}: {s}\n", .{ e, why.text });
        return error.TestUnexpectedResult;
    };
    const t = try vpi.emit(a, .{ .zcu = &zcu, .lowered = &lowered, .trees = &.{tree}, .pp = out });
    const tags = lowered.program.insts.items(.tag);
    var seen: [6]u32 = @splat(0);
    for (t.rows.items(.class), t.rows.items(.vtype), t.rows.items(.payload), 0..) |c, vt, pc, r| {
        if (c != .stmt) continue;
        const o: Obj = @fromBackingInt(@as(u32, @intCast(r)));
        const want: ?Program.Inst.Tag = switch (vt) {
            user.vpiAssignment => if ((t.propOf(o, @intCast(user.vpiBlocking)) orelse 1) == 1) .assign else .assign_nb,
            user.vpiIfElse => .branch,
            user.vpiCase => .case_select,
            user.vpiDelayControl => .delay,
            user.vpiWhile => .branch,
            else => null, // else: a block or a for starts where its first statement does
        };
        if (want) |w| {
            try std.testing.expectEqual(w, tags[pc]);
            seen[
                switch (vt) {
                    user.vpiAssignment => 0,
                    user.vpiIfElse => 1,
                    user.vpiCase => 2,
                    user.vpiDelayControl => 3,
                    else => 4,
                }
            ] += 1;
        }
        if (vt == user.vpiFor) {
            try std.testing.expectEqual(Program.Inst.Tag.assign, tags[pc]);
            seen[5] += 1;
        }
    }
    // Assignments: b <= a + b, b <= 0, c = 1, c = 2, i = 0, c = inc(c),
    // i = i + 1, a = b, and inc = v + 1 in the function.
    try std.testing.expectEqual([6]u32{ 9, 1, 1, 1, 0, 1 }, seen);
    var sums: u32 = 0;
    for (t.rows.items(.vtype), 0..) |vt, r| {
        if (vt != user.vpiOperation) continue;
        const o: Obj = @fromBackingInt(@as(u32, @intCast(r)));
        if ((t.propOf(o, @intCast(user.vpiOpType)) orelse 0) != user.vpiAddOp) continue;
        const text = t.string(@fromBackingInt(t.propOf(o, vpi.strKey(user.vpiDecompile)).?));
        try std.testing.expect(std.mem.indexOf(u8, src, text) != null);
        sums += 1;
    }
    try std.testing.expectEqual(@as(u32, 3), sums);
}
