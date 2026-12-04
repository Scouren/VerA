//! The structure half of the VPI object model (`src/codegen/vpi.zig`), run
//! inside the code half's walk (`code.zig` `W`, whose expression rows it
//! shares): the design's UDP definitions; each instance's primitives (gates,
//! pull sources, switches, UDP instances, with their terminals), module
//! paths and timing checks, each with its written delays (`Table.k.delays`)
//! for §12.11; then every instance's connections (vpiHighConn,
//! vpiConnByName), parameter assignments and module-array ranges. Ports of
//! old `code_module.zig` (`primitive`, `modPath`, `timingCheck`, `term`),
//! `udp.zig`, `model_digital.zig` `addConnections`.
//! Cites: VAMS-2023 §11.6.13-§11.6.15; IEEE 1364-2005 §26.6.12-§26.6.16,
//! §26.3.4, §26.6.14 Details a, Annex G; A.7.5.1.
//!
//! Contents:
//! - `pub fn emit(b: *Table.Builder, cx: *vpi.Ctx) vpi.EmitError!void`
//! - `pub fn udpDefns(w: *W) EmitError!void`
//! - `pub fn primitives(w: *W, items: []const Inst.Index) EmitError!void`
//! - `pub fn specify(w: *W, items: []const Inst.Index) EmitError!void`
//! - `pub fn connections(w: *W) EmitError!void`
//! - `pub fn writtenDelays(w: *W, o: Obj, refs: []const Inst.Ref) EmitError!void`

const std = @import("std");
const assert = std.debug.assert;
const vams = @import("vams");
const sema = @import("sema");
const std_sim = @import("std_sim");
const Table = @import("vpi_table");
const user = @import("vpi_user");
const vpi = @import("../vpi.zig");
const code = @import("code.zig");
const digital = sema.digital;
const Lower = digital.Lower;
const Program = std_sim.Program;
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Obj = Table.Obj;
const EmitError = vpi.EmitError;
const W = code.W;

/// The structure half makes its rows inside `code.emit`'s walk.
pub fn emit(b: *Table.Builder, cx: *vpi.Ctx) vpi.EmitError!void {
    _ = b;
    _ = cx;
}

/// §11.6.14 the UDP definitions, design-wide (the circled arrow): each with
/// its io declarations (the output, then the inputs), its table entries
/// (vpiSize "number of symbol entries", the value the decompiled entry
/// `1 1 : ? : 1`) and its initial statement; `cx.udp_defns`.
pub fn udpDefns(w: *W) EmitError!void {
    const zcu = w.cx.in.zcu;
    var defns: std.ArrayList(Obj) = .empty;
    for (zcu.modules.values()) |d| {
        const decl = zcu.declRow(d);
        if (decl.kind != .primitive) continue;
        const x = zcu.fileVir(d.file);
        const saved_vir, const saved_tree, const saved_file = .{ w.vir, w.tree, w.file };
        defer w.vir, w.tree, w.file = .{ saved_vir, saved_tree, saved_file };
        w.vir, w.tree, w.file = .{ x, w.cx.in.trees[@backingInt(d.file)], d.file };
        const prim = Lower.payload(x, Inst.Primitive, decl.inst);
        const ports = x.list(Vir.String, prim.ports);
        const ios = try w.a.alloc(Obj, ports.len);
        for (ports, ios, 0..) |pn, *io, k| {
            io.* = try w.row(user.vpiIODecl, .none, .none, x.string(pn), 1, 0);
            try w.prop(io.*, user.vpiDirection, if (k == 0) user.vpiOutput else user.vpiInput);
            try w.prop(io.*, user.vpiScalar, true);
            try w.prop(io.*, user.vpiVector, false);
            try w.prop(io.*, user.vpiSigned, false);
        }
        const rows = x.list(Vir.String, prim.rows);
        const entries = try w.a.alloc(Obj, rows.len);
        for (rows, entries) |r, *e| {
            const text, const fields = try entryText(w.a, x.string(r));
            e.* = try w.row(user.vpiTableEntry, .none, .none, "", fields, 0);
            try w.b.strProp(e.*, Table.k.str_bit | Table.k.entry_text, try w.b.str(text));
        }
        // A.5.3's `initial output = init_val`.
        var init: Obj = .none;
        for (x.body(prim.init)) |i| if (Lower.tag(x, i) == .store) {
            const s = Lower.payload(x, Inst.Bin, i);
            const rhs = try w.expr(s.rhs);
            const assign = try w.row(user.vpiAssignment, .none, .none, "", 0, 0);
            try w.edge(assign, user.vpiLhs, ios[0]);
            try w.edge(assign, user.vpiRhs, rhs);
            try w.prop(assign, user.vpiBlocking, true);
            init = try w.row(user.vpiInitial, .none, .none, "", 0, 0);
            try w.edge(init, user.vpiStmt, assign);
        };
        const o = try w.row(user.vpiUdpDefn, .none, .none, "", @intCast(ports.len - 1), 0);
        try w.prop(o, user.vpiPrimType, if (prim.flags.sequential) user.vpiSeqPrim else user.vpiCombPrim);
        try w.b.strProp(o, vpi.strKey(user.vpiDefName), try w.b.str(x.string(prim.name)));
        try w.edge(o, user.vpiInitial, init);
        try w.list(o, user.vpiIODecl, ios);
        try w.list(o, user.vpiTableEntry, entries);
        try w.udp_defs.put(w.a, x.string(prim.name), o);
        try defns.append(w.a, o);
    }
    w.cx.udp_defns = defns.items;
}

/// §11.6.13 the module's primitives, as old built them: gates in source
/// order, then pull sources, then switches, then UDP instances; each with
/// its terminals in A.3.3's order.
pub fn primitives(w: *W, items: []const Inst.Index) EmitError!void {
    const x = w.vir;
    var all: std.ArrayList(Obj) = .empty;
    for ([_]Group{ .gate, .pull, .switch_, .udp }) |group| for (items) |i| {
        if (Lower.tag(x, i) != .instance) continue;
        const in = Lower.payload(x, Inst.Instance, i);
        const kw = x.string(in.target);
        const g: Group = switch (in.flags.kind) {
            .module => if (w.udp_defs.contains(kw)) .udp else continue,
            .udp => .udp,
            .gate => if (std.mem.startsWith(u8, kw, "pull")) .pull else if (switchType(kw) != null) .switch_ else .gate,
        };
        if (g != group) continue;
        try all.append(w.a, try primitiveRow(w, i, in, g));
    };
    try w.list(w.module, user.vpiPrimitive, all.items);
}

const Group = enum { gate, pull, switch_, udp };

/// One primitive instance `i`: its row (`Class.driver` over the drivers it
/// made, `Class.tran` for a pass switch), its props, delay and terminals.
fn primitiveRow(w: *W, i: Inst.Index, in: Inst.Instance, g: Group) EmitError!Obj {
    const x = w.vir;
    const kw = x.string(in.target);
    const conns = x.list(Inst.Arg, in.conns);
    const terms = try w.a.alloc(Inst.Ref, conns.len);
    for (conns, terms) |c, *t| t.* = code.last(x, c.value);
    const drivers = digital.vpi.sitesOf(w.v, w.frame, i, .driver);
    const trans = digital.vpi.sitesOf(w.v, w.frame, i, .tran);
    const pass = g == .switch_ and std.mem.startsWith(u8, if (kw[0] == 'r') kw[1..] else kw, "tran");
    // A.3.3 directions: a pass switch's two inouts, then its enable; any
    // other's output first, then its inputs.
    var inputs: u32 = 0;
    for (0..terms.len) |k| inputs += @intFromBool(termDir(pass, k) == user.vpiInput);
    const vtype: c_int = switch (g) {
        .gate, .pull => user.vpiGate,
        .switch_ => user.vpiSwitch,
        .udp => user.vpiUdp,
    };
    const class: Table.Class = if (pass and trans.len != 0) .tran else if (drivers.len != 0) .driver else .none;
    const payload: u32 = if (class == .tran) trans[0].value else if (class == .driver) drivers[0].value else 0;
    const defn = if (g == .udp) w.udp_defs.get(kw) orelse .none else Obj.none;
    const prim_type: c_int = switch (g) {
        .gate => gateType(kw) orelse return error.Unsupported,
        .pull => if (kw[4] == 'u') user.vpiPullupPrim else user.vpiPulldownPrim,
        .switch_ => switchType(kw).?,
        .udp => if (defn == .none) user.vpiCombPrim else @intCast(w.propNow(defn, user.vpiPrimType) orelse user.vpiCombPrim),
    };
    const o = try w.row(vtype, class, w.module, x.string(in.name), inputs, payload);
    if (class == .driver) try w.b.prop(o, Table.k.drivers, @intCast(drivers.len));
    try w.prop(o, user.vpiPrimType, prim_type);
    try w.prop(o, user.vpiArray, in.range.len != 0 and g != .pull and g != .switch_);
    const s = strengths(x.string(in.strength));
    switch (g) {
        .gate, .udp => {
            try w.prop(o, user.vpiStrength0, drive(s[0]));
            try w.prop(o, user.vpiStrength1, drive(s[1]));
        },
        // §7.8: a pull source drives its own side only.
        .pull => try w.prop(o, if (kw[4] == 'u') user.vpiStrength1 else user.vpiStrength0, drive(s[@intFromBool(kw[4] == 'u')])),
        .switch_ => {},
    }
    if (x.string(in.name).len != 0) try w.nameable(o);
    // §11.6.13/§11.6.14 vpiDefName: a gate's or switch's keyword, a UDP's definition's name.
    try w.b.strProp(o, vpi.strKey(user.vpiDefName), try w.b.str(kw));
    const items = try w.a.alloc(Obj, terms.len);
    for (terms, items, 0..) |t, *item, k| {
        const e = try w.expr(t);
        item.* = try w.row(user.vpiPrimTerm, .none, w.module, "", 0, 0);
        try w.edge(item.*, user.vpiExpr, e);
        try w.edge(item.*, user.vpiPrimitive, o);
        try w.prop(item.*, user.vpiDirection, termDir(pass, k));
        try w.prop(item.*, user.vpiTermIndex, k);
    }
    try w.list(o, user.vpiPrimTerm, items);
    if (g == .gate or g == .udp) {
        // A.5.4: a UDP instance's `#( )` is its delay2.
        const params = x.list(Inst.Arg, in.params);
        var refs: std.ArrayList(Inst.Ref) = .empty;
        if (g == .udp and params.len != 0) {
            for (params) |p| try refs.append(w.a, code.last(x, p.value));
        } else try refs.appendSlice(w.a, x.list(Inst.Ref, in.delay.values));
        try w.edge(o, user.vpiDelay, try w.delayExprOf(refs.items));
        try writtenDelays(w, o, refs.items);
        try w.line(o, i);
    }
    if (g == .udp) try w.edge(o, user.vpiUdpDefn, defn);
    return o;
}

/// §11.6.15 the module's specify blocks: module paths, then timing checks.
pub fn specify(w: *W, items: []const Inst.Index) EmitError!void {
    const x = w.vir;
    var paths: std.ArrayList(Obj) = .empty;
    var checks: std.ArrayList(Obj) = .empty;
    for (items) |sp| if (Lower.tag(x, sp) == .specify) {
        const body = x.body(Lower.payload(x, Inst.Process, sp).body);
        for (body) |i| if (Lower.tag(x, i) == .path) try paths.append(w.a, try modPath(w, i));
        for (body) |i| if (Lower.tag(x, i) == .timing_check) if (try timingCheck(w, i)) |o| try checks.append(w.a, o);
    };
    try w.list(w.module, user.vpiModPath, paths.items);
    try w.list(w.module, user.vpiTchk, checks.items);
}

/// §11.6.15 a module path: vpiModPathIn / vpiModPathOut terms, vpiCondition,
/// vpiDelay, vpiModDataPathIn, and its path type and polarities. Its delays
/// are the model's (old: no run applies one).
fn modPath(w: *W, i: Inst.Index) EmitError!Obj {
    const x = w.vir;
    const p = Lower.payload(x, Inst.Path, i);
    const edge: c_int = switch (p.flags.edge) {
        .none => user.vpiNoEdge,
        .posedge => user.vpiPosedge,
        .negedge => user.vpiNegedge,
    };
    const in_refs = x.list(Inst.Ref, p.inputs.values);
    const ins = try w.a.alloc(Obj, in_refs.len);
    for (in_refs, ins) |r, *t| t.* = try w.term(user.vpiPathTerm, r, user.vpiInput, edge);
    const out_refs = x.list(Inst.Ref, p.outputs.values);
    const outs = try w.a.alloc(Obj, out_refs.len);
    for (out_refs, outs) |r, *t| t.* = try w.term(user.vpiPathTerm, r, user.vpiOutput, user.vpiNoEdge);
    const cond = try w.expr(code.last(x, p.cond));
    const data = if (p.data.len == 0) Obj.none else try w.term(user.vpiPathTerm, code.last(x, p.data), user.vpiInput, user.vpiNoEdge);
    const delays = x.list(Inst.Ref, p.delays.values);
    const d = try w.delayListExpr(delays);
    const o = try w.row(user.vpiModPath, .none, w.module, "", 0, 0);
    try w.edge(o, user.vpiCondition, cond);
    try w.edge(o, user.vpiDelay, d);
    try w.edge(o, user.vpiModDataPathIn, data);
    try w.list(o, user.vpiModPathIn, ins);
    try w.list(o, user.vpiModPathOut, outs);
    try w.prop(o, user.vpiPathType, if (p.flags.full) user.vpiPathFull else user.vpiPathParallel);
    try w.prop(o, user.vpiPolarity, polarity(p.flags.polarity));
    try w.prop(o, user.vpiDataPolarity, polarity(p.flags.data_polarity));
    try w.prop(o, user.vpiModPathHasIfNone, p.flags.ifnone);
    try writtenDelays(w, o, delays);
    try w.line(o, i);
    return o;
}

/// §11.6.15 a timing check: vpiTchkType, its reference and data terms, its
/// notifier, every argument (vpiExpr), its limits as vpiDelay and as its
/// written delays; null for a check A.7.5.1 does not name.
fn timingCheck(w: *W, i: Inst.Index) EmitError!?Obj {
    const x = w.vir;
    const t = Lower.payload(x, Inst.TimingCheck, i);
    const kind = tchk_kinds.get(x.string(t.name)) orelse return null;
    const args = x.list(Inst.Ref, t.args.values);
    const arg = struct {
        fn at(a: []const Inst.Ref, k: usize) Inst.Ref {
            return if (k < a.len) a[k] else .none;
        }
    }.at;
    // A.7.5.1: `$setup` alone writes its data event first.
    const r: usize = if (kind.data_first) 1 else 0;
    const dt: usize = 1 - r;
    const ref = try eventTerm(w, arg(args, r));
    const data = if (kind.data) try eventTerm(w, arg(args, dt)) else Obj.none;
    const notifier = try w.expr(arg(args, kind.notifier));
    const items = try w.a.alloc(Obj, args.len);
    for (args, items, 0..) |a, *out, k| out.* = if (k == r) ref else if (kind.data and k == dt) data else if (k == kind.notifier) notifier else try w.expr(a);
    var limits: [2]Inst.Ref = undefined;
    for (kind.limits[0..kind.n_limits], limits[0..kind.n_limits]) |k, *l| l.* = arg(args, k);
    const check = digital.vpi.siteOf(w.v, w.frame, i, .check);
    const o = try w.row(user.vpiTchk, if (check != null) .check else .none, w.module, "", 0, check orelse 0);
    try w.edge(o, user.vpiTchkRefTerm, ref);
    try w.edge(o, user.vpiTchkDataTerm, data);
    try w.edge(o, user.vpiTchkNotifier, notifier);
    try w.edge(o, user.vpiDelay, try w.delayListExpr(limits[0..kind.n_limits]));
    try w.list(o, user.vpiExpr, items);
    try w.prop(o, user.vpiTchkType, kind.type);
    try writtenDelays(w, o, limits[0..kind.n_limits]);
    try w.line(o, i);
    return o;
}

/// A timing check's event argument as its vpiTchkTerm: the term with its
/// edge (a `timing_event`), else the expression with none.
fn eventTerm(w: *W, r: Inst.Ref) EmitError!Obj {
    const i = r.toIndex() orelse return .none;
    if (Lower.tag(w.vir, i) != .timing_event) return w.term(user.vpiTchkTerm, r, 0, user.vpiNoEdge);
    const ev = Lower.payload(w.vir, Inst.TimingEvent, i);
    return w.term(user.vpiTchkTerm, ev.term, 0, switch (ev.flags.edge) {
        .none => user.vpiNoEdge,
        .posedge => user.vpiPosedge,
        .negedge => user.vpiNegedge,
        .edge => user.vpiAnyEdge,
    });
}

/// IEEE 1364-2005 §26.6.12 and §26.6.5, after every instance's rows: each
/// child instance's ports' vpiHighConn and vpiConnByName, one vpiParamAssign
/// per `#(...)` entry, an instance array's range and its connections as one
/// vpiListOp operation; each module parameter's range bounds.
///
/// ponytail: only instances written directly in a module body, as old.
pub fn connections(w: *W) EmitError!void {
    const zcu = w.cx.in.zcu;
    const n: u32 = @intCast(w.cx.module_of_instance.len);
    for (0..n) |k| {
        const d = zcu.instances.items(.module)[k];
        const decl = zcu.declRow(d);
        if (decl.kind == .primitive) continue;
        w.setInstance(@intCast(k));
        const mod = Lower.payload(w.vir, Inst.Module, decl.inst);
        const f = w.v.instance_frame[k];
        try paramRanges(w, mod);
        // Each port row's header port, by position (a null port has no row).
        var at: usize = 0;
        const port_rows = w.listNow(w.module, user.vpiPort);
        for (w.vir.body(mod.ports)) |pi| {
            if (!portNamed(w.vir, pi)) continue;
            if (at < port_rows.len) if (w.offsetOf(pi)) |off| try w.b.prop(port_rows[at], Table.k.src_offset, @bitCast(off));
            if (at < port_rows.len and Lower.tag(w.vir, pi) == .io) try w.attach(port_rows[at], f, pi, Lower.payload(w.vir, Inst.Io, pi).attrs, false, 0);
            at += 1;
        }
        for (w.vir.body(mod.body)) |i| {
            if (Lower.tag(w.vir, i) != .instance) continue;
            const in = Lower.payload(w.vir, Inst.Instance, i);
            if (in.flags.kind != .module) continue;
            const sites = digital.vpi.sitesOf(w.v, f, i, .instance);
            if (in.range.len != 0) try arrayConns(w, i, in);
            for (sites) |s| {
                try w.attach(w.cx.module_of_instance[s.value], f, i, in.attrs, false, 0);
                try childConns(w, in, s.value, f, i);
            }
        }
        try declAttrs(w, f, if (mod.flags.ansi) mod.ports else .empty, mod.body, 0);
    }
}

/// Each parameter row's vpiLeftRange and vpiRightRange: its declared
/// range's bounds (drawn, absent without one).
fn paramRanges(w: *W, mod: Inst.Module) EmitError!void {
    const x = w.vir;
    for (w.listNow(w.module, user.vpiParameter)) |pr| {
        const name = w.strOf(w.b.rows.items(.name)[@backingInt(pr)]);
        const all = try std.mem.concat(w.a, Inst.Index, &.{ x.body(mod.params), x.body(mod.body) });
        const p: Inst.Param = for (all) |i| {
            if (Lower.tag(x, i) != .param) continue;
            const p = Lower.payload(x, Inst.Param, i);
            if (std.mem.eql(u8, x.string(p.name), name)) break p;
        } else continue;
        var left: Obj = .none;
        var right: Obj = .none;
        for (x.body(p.range)) |r| if (Lower.tag(x, r) == .range) {
            const rg = Lower.payload(x, Inst.Bin, r);
            left = try w.expr(rg.lhs);
            right = try w.expr(rg.rhs);
        };
        try w.edge(pr, user.vpiLeftRange, left);
        try w.edge(pr, user.vpiRightRange, right);
    }
}

/// An instance array's vpiLeftRange, vpiRightRange and vpiExpr (its
/// connections as a vpiListOp).
fn arrayConns(w: *W, i: Inst.Index, in: Inst.Instance) EmitError!void {
    const x = w.vir;
    const name = try w.b.str(x.string(in.name));
    const a = w.by_name.get(.{ .scope = w.module, .name = name }) orelse return;
    if (w.b.rows.items(.vtype)[@backingInt(a)] != user.vpiModuleArray) return;
    _ = i;
    var range: ?Inst.Bin = null;
    for (x.body(in.range)) |r| if (Lower.tag(x, r) == .range) {
        range = Lower.payload(x, Inst.Bin, r);
    };
    const rg = range orelse return;
    const left = try w.expr(rg.lhs);
    const right = try w.expr(rg.rhs);
    const conns = x.list(Inst.Arg, in.conns);
    const refs = try w.a.alloc(Inst.Ref, conns.len);
    for (conns, refs) |c, *r| r.* = code.last(x, c.value);
    const list = try w.listOp(refs);
    try w.edge(a, user.vpiLeftRange, left);
    try w.edge(a, user.vpiRightRange, right);
    try w.edge(a, user.vpiExpr, list);
}

/// Child instance `child`'s ports and parameter assignments from `in`.
fn childConns(w: *W, in: Inst.Instance, child: u32, f: u32, i: Inst.Index) EmitError!void {
    const x = w.vir;
    const zcu = w.cx.in.zcu;
    const c = w.cx.module_of_instance[child];
    const cd = zcu.instances.items(.module)[child];
    const cvir = zcu.fileVir(cd.file);
    const cmod = Lower.payload(cvir, Inst.Module, zcu.declRow(cd).inst);
    const conns = x.list(Inst.Arg, in.conns);
    const named = conns.len != 0 and conns[0].name != .empty;
    const ports = w.listNow(c, user.vpiPort);
    for (ports) |pt| try w.prop(pt, user.vpiConnByName, named);
    // §12.3.6: by name, the port whose external name it is; in order, the
    // k-th port (only ports with a name have a row).
    const port_insts = cvir.body(cmod.ports);
    // §26.6.42 a connection's specs are its port's; their `.attr` sites
    // follow the instance's own.
    var skip: usize = x.list(Inst.Attr, in.attrs).len;
    for (conns, 0..) |conn, k| {
        defer skip += x.list(Inst.Attr, conn.attrs).len;
        const j: usize = if (named) blk: {
            const want = x.string(conn.name);
            for (ports, 0..) |pt, j| if (std.mem.eql(u8, w.strOf(w.b.rows.items(.name)[@backingInt(pt)]), want)) break :blk j;
            continue;
        } else blk: {
            if (k >= port_insts.len) continue;
            // The k-th header port; null ports have no row.
            var at: usize = 0;
            for (port_insts[0..k]) |pi| at += @intFromBool(portNamed(cvir, pi));
            if (!portNamed(cvir, port_insts[k])) continue;
            break :blk at;
        };
        if (j >= ports.len) continue;
        const high = try w.expr(code.last(x, conn.value));
        try w.edge(ports[j], user.vpiHighConn, high);
        try w.attach(ports[j], f, i, conn.attrs, false, skip);
    }
    // §12.2.2.1: in order, the k-th parameter that is not local.
    const params = x.list(Inst.Arg, in.params);
    const child_params = w.listNow(c, user.vpiParameter);
    var assigns: std.ArrayList(Obj) = .empty;
    for (params, 0..) |pa, k| {
        var ordinal: usize = 0;
        const lhs: Obj = for (child_params) |cp| {
            if ((w.propNow(cp, user.vpiLocalParam) orelse 0) == 1) continue;
            const nm = w.strOf(w.b.rows.items(.name)[@backingInt(cp)]);
            if (if (pa.name != .empty) std.mem.eql(u8, nm, x.string(pa.name)) else ordinal == k) break cp;
            ordinal += 1;
        } else .none;
        const rhs = try w.expr(code.last(x, pa.value));
        const o = try w.row(user.vpiParamAssign, .none, c, "", 0, 0);
        try w.edge(o, user.vpiLhs, lhs);
        try w.edge(o, user.vpiRhs, rhs);
        try w.prop(o, user.vpiConnByName, pa.name != .empty);
        try assigns.append(w.a, o);
    }
    try w.list(c, user.vpiParamAssign, assigns.items);
}

/// §26.6.42 the declarations' specs of frame `f`'s `header` and `body`
/// (each generate iteration in its own frame): on the object each names.
fn declAttrs(w: *W, f: u32, header: Vir.Body, body: Vir.Body, depth: u32) EmitError!void {
    if (depth >= 1 << 12) return error.Unsupported;
    const x = w.vir;
    const saved = w.frame;
    defer w.frame = saved;
    w.frame = f;
    const all = try std.mem.concat(w.a, Inst.Index, &.{ x.body(header), x.body(body) });
    for (all) |i| {
        const list = switch (Lower.tag(x, i)) {
            .io => Lower.payload(x, Inst.Io, i).attrs,
            .net => Lower.payload(x, Inst.Net, i).attrs,
            .variable => Lower.payload(x, Inst.Variable, i).attrs,
            .param => Lower.payload(x, Inst.Param, i).attrs,
            .gen_block => {
                for (digital.vpi.sitesOf(w.v, f, i, .frame)) |s| try declAttrs(w, s.value, .empty, Lower.payload(x, Inst.GenBlock, i).body, depth + 1);
                continue;
            },
            .gen_for => {
                try declAttrs(w, f, .empty, Lower.payload(x, Inst.GenFor, i).body, depth + 1);
                continue;
            },
            .gen_if => {
                const g = Lower.payload(x, Inst.GenIf, i);
                try declAttrs(w, f, g.then, g.@"else", depth + 1);
                continue;
            },
            .gen_case => {
                for (x.list(Inst.Arm, Lower.payload(x, Inst.GenCase, i).arms)) |arm| try declAttrs(w, f, .empty, arm.body, depth + 1);
                continue;
            },
            else => continue, // else: specs Vir keeps elsewhere, or none
        };
        if (x.list(Inst.Attr, list).len == 0) continue;
        try w.attach(w.declObj(i), f, i, list, false, 0);
    }
}

fn portNamed(x: *const Vir, i: Inst.Index) bool {
    return switch (Lower.tag(x, i)) {
        .io => Lower.payload(x, Inst.Io, i).name != .empty,
        .port => Lower.payload(x, Inst.Port, i).name != .empty,
        else => false, // else: a header holds only ports
    };
}

/// Old `foldAll`: every delay of `refs` folded to a literal, as row `o`'s
/// written delays (`Table.k.delays`), or none when one does not fold.
pub fn writtenDelays(w: *W, o: Obj, refs: []const Inst.Ref) EmitError!void {
    if (refs.len == 0) return;
    const out = try w.a.alloc(Obj, refs.len);
    for (refs, out) |r, *c| {
        const v = literalReal(w.vir, r) orelse return;
        const k = try w.b.constant(@bitCast(Program.Ty.real_ty), &.{@as(u64, @bitCast(v))}, &.{0});
        c.* = try w.row(user.vpiConstant, .constant, .none, "", 64, k);
    }
    try w.b.list(o, Table.k.delays, out);
}

/// A delay written as a literal, as a real; null otherwise.
fn literalReal(x: *const Vir, r: Inst.Ref) ?f64 {
    const i = r.toIndex() orelse return null;
    return switch (Lower.tag(x, i)) {
        .real => x.instructions.items(.data)[@backingInt(i)].float,
        else => if (code.literalValue(x, r)) |v| @floatFromInt(v) else null, // else: every other literal type is an integer one, whose value literalValue reads
    };
}

/// A decompiled table entry, `1 1 : ? : 1`, and its vpiSize: one per input
/// field (an edge `(01)` is one), one for a sequential entry's state, one
/// for the output. `row` is the entry's symbols with `:` between columns.
fn entryText(a: std.mem.Allocator, row: []const u8) EmitError!struct { []const u8, u32 } {
    var cols = std.mem.splitScalar(u8, row, ':');
    var text: std.ArrayList(u8) = .empty;
    var fields: u32 = 0;
    var in_edge = false;
    const inputs = cols.first();
    for (inputs) |ch| switch (ch) {
        ' ', '\t' => {},
        else => {
            if (!in_edge and text.items.len != 0) try text.append(a, ' ');
            try text.append(a, ch);
            if (ch == '(') in_edge = true;
            if (ch == ')') in_edge = false;
            if (!in_edge) fields += 1;
        },
    };
    while (cols.next()) |col| {
        const sym = std.mem.trim(u8, col, " \t");
        try text.print(a, " : {s}", .{sym});
        fields += 1;
    }
    return .{ text.items, fields };
}

/// A.3.3: terminal `k`'s direction.
fn termDir(pass: bool, k: usize) c_int {
    if (pass) return if (k < 2) user.vpiInout else user.vpiInput;
    return if (k == 0) user.vpiOutput else user.vpiInput;
}

/// Annex G vpiPrimType of a §7.2 gate keyword, 1-12.
fn gateType(kw: []const u8) ?c_int {
    const names = [_][]const u8{ "and", "nand", "nor", "or", "xor", "xnor", "buf", "not", "bufif0", "bufif1", "notif0", "notif1" };
    for (names, 1..) |n, t| if (std.mem.eql(u8, kw, n)) return @intCast(t);
    return null;
}

/// Annex G vpiPrimType of a §7.1 switch keyword, 13-24.
fn switchType(kw: []const u8) ?c_int {
    const names = [_][]const u8{ "nmos", "pmos", "cmos", "rnmos", "rpmos", "rcmos", "rtran", "rtranif0", "rtranif1", "tran", "tranif0", "tranif1" };
    for (names, 13..) |n, t| if (std.mem.eql(u8, kw, n)) return @intCast(t);
    return null;
}

/// A.2.2.2's drive strengths as written (`strong0,pull1`), strong unless
/// one is: the 0 and the 1 side's levels, highz 0 up to supply 7.
fn strengths(text: []const u8) [2]u3 {
    var out: [2]u3 = .{ 6, 6 };
    var parts = std.mem.splitScalar(u8, text, ',');
    while (parts.next()) |raw| {
        const p = std.mem.trim(u8, raw, " \t");
        if (p.len < 2) continue;
        const side: usize = if (p[p.len - 1] == '1') 1 else 0;
        const levels = [_][]const u8{ "highz", "small", "medium", "weak", "large", "pull", "strong", "supply" };
        for (levels, 0..) |lv, k| if (std.mem.eql(u8, p[0 .. p.len - 1], lv)) {
            out[side] = @intCast(k);
        };
    }
    return out;
}

/// Annex G's strength code: one bit per level, vpiHiZ 0x01 to vpiSupplyDrive 0x80.
fn drive(level: u3) c_int {
    return @as(c_int, 1) << level;
}

fn polarity(p: anytype) c_int {
    return switch (p) {
        .none => user.vpiUnknown,
        .positive => user.vpiPositive,
        .negative => user.vpiNegative,
    };
}

/// A.7.5.1's twelve checks (old `code_tables.tchk_kinds`): vpiTchkType,
/// whether a data event follows the reference (and `$setup` writes it
/// first), the 0-based slots of its limits and of its notifier.
const TchkKind = struct { type: c_int, data: bool, limits: [2]usize, n_limits: usize, notifier: usize, data_first: bool = false };

const tchk_kinds = std.StaticStringMap(TchkKind).initComptime(.{
    .{ "$setup", TchkKind{ .type = 1, .data = true, .limits = .{ 2, 0 }, .n_limits = 1, .notifier = 3, .data_first = true } },
    .{ "$hold", TchkKind{ .type = 2, .data = true, .limits = .{ 2, 0 }, .n_limits = 1, .notifier = 3 } },
    .{ "$period", TchkKind{ .type = 3, .data = false, .limits = .{ 1, 0 }, .n_limits = 1, .notifier = 2 } },
    .{ "$width", TchkKind{ .type = 4, .data = false, .limits = .{ 1, 0 }, .n_limits = 1, .notifier = 3 } },
    .{ "$skew", TchkKind{ .type = 5, .data = true, .limits = .{ 2, 0 }, .n_limits = 1, .notifier = 3 } },
    .{ "$recovery", TchkKind{ .type = 6, .data = true, .limits = .{ 2, 0 }, .n_limits = 1, .notifier = 3 } },
    .{ "$nochange", TchkKind{ .type = 7, .data = true, .limits = .{ 2, 3 }, .n_limits = 2, .notifier = 4 } },
    .{ "$setuphold", TchkKind{ .type = 8, .data = true, .limits = .{ 2, 3 }, .n_limits = 2, .notifier = 4 } },
    .{ "$fullskew", TchkKind{ .type = 9, .data = true, .limits = .{ 2, 3 }, .n_limits = 2, .notifier = 4 } },
    .{ "$recrem", TchkKind{ .type = 10, .data = true, .limits = .{ 2, 3 }, .n_limits = 2, .notifier = 4 } },
    .{ "$removal", TchkKind{ .type = 11, .data = true, .limits = .{ 2, 0 }, .n_limits = 1, .notifier = 3 } },
    .{ "$timeskew", TchkKind{ .type = 12, .data = true, .limits = .{ 2, 0 }, .n_limits = 1, .notifier = 3 } },
});

test "Annex G vpiPrimType: gates 1-12, switches 13-24; a strength is one bit" {
    var seen: u32 = 0;
    for ([_][]const u8{ "and", "nand", "nor", "or", "xor", "xnor", "buf", "not", "bufif0", "bufif1", "notif0", "notif1" }) |g| seen |= @as(u32, 1) << @intCast(gateType(g).?);
    for ([_][]const u8{ "nmos", "pmos", "cmos", "rnmos", "rpmos", "rcmos", "rtran", "rtranif0", "rtranif1", "tran", "tranif0", "tranif1" }) |s| seen |= @as(u32, 1) << @intCast(switchType(s).?);
    try std.testing.expectEqual(@as(u32, 0x1FFFFFE), seen);
    try std.testing.expectEqual([2]u3{ 6, 5 }, strengths("strong0,pull1"));
    try std.testing.expectEqual([2]u3{ 7, 0 }, strengths("supply0, highz1"));
    try std.testing.expectEqual(@as(c_int, 0x40), drive(6));
}

// Gates and continuous assignments through the front end, elaboration and
// the digital lowering under `vpi`, emitted. Oracle: the source (which
// net each gate output and each assignment drives, and how many outputs a
// gate has) against the lowering's own drivers: each such row is
// `Class.driver` over exactly its drivers, and each drives the net its
// output terminal or left side names.
test "emit: a gate or continuous assignment row is Class.driver over the drivers of the net it drives" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const src =
        \\module t; reg a, b, c; wire y, z1, z2, w, n;
        \\  and #(2, 3) g1(y, a, b);
        \\  buf b1(z1, z2, c);
        \\  assign #4 w = a & b;
        \\  wire m = a;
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
    const p = &lowered.program;
    const top = t.top[0];
    const slotOf = struct {
        fn of(tb: *const Table, o: Obj) u32 {
            return tb.rows.items(.payload)[@backingInt(o)];
        }
    }.of;
    // §11.6.13: and (one output), buf (two).
    const prims = t.listOf(top, @intCast(user.vpiPrimitive));
    try std.testing.expectEqual(@as(usize, 2), prims.len);
    for (prims, [_]usize{ 1, 2 }) |o, outputs| {
        try std.testing.expectEqual(Table.Class.driver, t.rows.items(.class)[@backingInt(o)]);
        const first = t.rows.items(.payload)[@backingInt(o)];
        const count = t.propOf(o, Table.k.drivers).?;
        try std.testing.expectEqual(outputs, count);
        const terms = t.listOf(o, @intCast(user.vpiPrimTerm));
        for (0..count) |k| {
            const d = p.drivers[first + k];
            try std.testing.expect(d.source == .gate);
            // Its net is the k-th output terminal's (buf's outputs lead).
            const named = t.edgeTo(terms[k], @intCast(user.vpiExpr));
            try std.testing.expectEqual(slotOf(&t, named), p.nets[d.net].slot);
        }
    }
    // §11.6.17 and the net declaration assignment: one driver each, of its lhs.
    const assigns = t.listOf(top, @intCast(user.vpiContAssign));
    try std.testing.expectEqual(@as(usize, 2), assigns.len);
    for (assigns) |o| {
        try std.testing.expectEqual(Table.Class.driver, t.rows.items(.class)[@backingInt(o)]);
        const d = p.drivers[t.rows.items(.payload)[@backingInt(o)]];
        try std.testing.expect(d.source == .expr);
        try std.testing.expectEqual(slotOf(&t, t.edgeTo(o, @intCast(user.vpiLhs))), p.nets[d.net].slot);
    }
}
