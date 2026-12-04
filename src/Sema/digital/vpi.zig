//! The VPI side tables of the digital lowering (§C5 of research/plan/vpi.md):
//! a site per construct the object model places (`site`, written only under
//! `Options.vpi`) -> `Lowered.vpi` (`finish`) -> what the emitter
//! (`src/codegen/vpi.zig`) asks of it (`lookup`, `sitesOf`, `siteOf`). The
//! emitter never resolves a name, folds a constant or re-elaborates: the
//! frames and names that bound every declaration are kept as they were.
//! Cites: IEEE 1364-2005 §26.6, §12.4, §12.5.
//!
//! Contents:
//! - `pub fn site(l: *Lower, kind: VpiSite.Kind, inst: Inst.Index, value: u32) Error!void`
//! - `pub fn siteIn(l: *Lower, frame: u32, kind: VpiSite.Kind, inst: Inst.Index, value: u32) Error!void`
//! - `pub fn retain(l: *Lower, r: Inst.Ref) Error!u32`, `pub fn retainTree(l: *Lower, r: Inst.Ref) Error!void`
//! - `pub fn attrs(l: *Lower, f: u32, key: Inst.Index, list: Vir.List(Inst.Attr)) Error!void`, `pub fn itemAttrs(l: *Lower, f: u32, all: []const Inst.Index) Error!void`
//! - `pub fn primitive(l: *Lower, f: u32, i: Inst.Index, wires: usize, trans: usize) Error!void`
//! - `pub fn operandsOf(vir: *const Vir, i: Inst.Index, buf: *[3]Inst.Ref) []const Inst.Ref`
//! - `pub fn userOf(l: *const Lower, name: []const u8) ?u32`, `pub fn userType(l: *Lower, reg: u32) digital.Type`, `pub fn userCall(l: *Lower, i: Inst.Index, reg: u32, ty: ?Program.Ty) Error!u32`
//! - `pub fn finish(l: *Lower) Error!?Vpi`
//! - `pub fn lookup(v: *const Vpi, vir: *const Vir, from: u32, decl: Inst.Index) ?*const Name`
//! - `pub fn sitesOf(v: *const Vpi, frame: u32, inst: Inst.Index, kind: VpiSite.Kind) []const VpiSite`
//! - `pub fn siteOf(v: *const Vpi, frame: u32, inst: Inst.Index, kind: VpiSite.Kind) ?u32`

const std = @import("std");
const assert = std.debug.assert;
const vams = @import("vams");
const digital = @import("../digital.zig");
const canonical = @import("../decl.zig").canonical;
const expr = @import("expr.zig");
const eval = @import("../eval.zig");
const Lower = digital.Lower;
const Error = digital.Error;
const Vpi = digital.Vpi;
const VpiSite = digital.VpiSite;
const ImplicitNet = digital.ImplicitNet;
const Name = digital.Name;
const Vir = vams.Vir;
const Program = @import("std_sim").Program;
const Inst = Vir.Inst;

/// Records a site in the frame being compiled; a no-op unless `l.options.vpi`.
pub fn site(l: *Lower, kind: VpiSite.Kind, inst: Inst.Index, value: u32) Error!void {
    return siteIn(l, l.frame, kind, inst, value);
}

/// Records a site keyed by frame `frame`; a no-op unless `l.options.vpi`.
pub fn siteIn(l: *Lower, frame: u32, kind: VpiSite.Kind, inst: Inst.Index, value: u32) Error!void {
    if (!l.options.vpi) return;
    assert(frame < l.frames.items.len);
    try l.vpi_sites.append(l.a, .{ .frame = frame, .inst = inst, .kind = kind, .value = value });
}

/// Lowers `r` self-determined in `l.frame` and records an `.expr` site for
/// it: the row a §26.6.19(e) argument handle evaluates on each read; that
/// row, or `none` for a form with no value on its own (Unsupported or
/// Rejected: the why it left is cleared). `none` unless `l.options.vpi`.
pub fn retain(l: *Lower, r: Inst.Ref) Error!u32 {
    if (!l.options.vpi) return digital.none;
    const i = r.toIndex() orelse return digital.none;
    const why, const why_at = .{ l.why, l.why_at };
    const row = expr.self_(l, r, 0) catch |e| switch (e) {
        error.Unsupported, error.Rejected => {
            l.why, l.why_at = .{ why, why_at };
            return digital.none;
        },
        error.OutOfMemory => return error.OutOfMemory,
    };
    try site(l, .expr, i, row);
    return row;
}

/// IEEE 1364-2005 §3.8/§26.6.42: each spec of `list`, written in frame `f`,
/// folded there to a constant (no value is 1), as an `.attr` site keyed
/// by item `key`, in list order; `none` for a value that does not fold.
pub fn attrs(l: *Lower, f: u32, key: Inst.Index, list: Vir.List(Inst.Attr)) Error!void {
    if (!l.options.vpi) return;
    const vir = l.virOf(f);
    for (vir.list(Inst.Attr, list)) |a| {
        const b = vir.body(a.value);
        const row = if (b.len == 0) try oneRow(l) else try foldRow(l, f, b[b.len - 1].toRef());
        try siteIn(l, f, .attr, key, row);
    }
}

/// `attrs` of every item of frame `f`'s `all` Vir keeps specs on: a
/// process, a declaration, a module instance and its connections (in
/// that order, one key), a continuous assignment, a function or task
/// and its formals and locals (in its own frame).
pub fn itemAttrs(l: *Lower, f: u32, all: []const Inst.Index) Error!void {
    if (!l.options.vpi) return;
    const vir = l.virOf(f);
    for (all) |i| switch (Lower.tag(vir, i)) {
        .initial, .always => try attrs(l, f, i, Lower.payload(vir, Inst.Process, i).attrs),
        .io => try attrs(l, f, i, Lower.payload(vir, Inst.Io, i).attrs),
        .net => try attrs(l, f, i, Lower.payload(vir, Inst.Net, i).attrs),
        .variable => try attrs(l, f, i, Lower.payload(vir, Inst.Variable, i).attrs),
        .param => try attrs(l, f, i, Lower.payload(vir, Inst.Param, i).attrs),
        .event => try attrs(l, f, i, Lower.payload(vir, Inst.Name, i).attrs),
        .assign => try attrs(l, f, i, Lower.payload(vir, Inst.Assign, i).attrs),
        .instance => {
            const in = Lower.payload(vir, Inst.Instance, i);
            try attrs(l, f, i, in.attrs);
            for (vir.list(Inst.Arg, in.conns)) |c| try attrs(l, f, i, c.attrs);
        },
        .function => {
            try attrs(l, f, i, Lower.payload(vir, Inst.Function, i).attrs);
            const s = Lower.payload(vir, Inst.Function, i);
            const own = for (l.subs.items) |r| {
                if (r.decl == i and r.outer == f) break r.own.frame;
            } else continue;
            try itemAttrs(l, own, vir.body(s.formals));
            try itemAttrs(l, own, vir.body(s.body));
        },
        else => {}, // else: an item Vir keeps no attributes on
    };
}

/// §3.8 "If the attribute value is not specified ... the value 1".
fn oneRow(l: *Lower) Error!u32 {
    const logic = @import("std_sim").logic;
    const lit = try logic.filled(l.a, 32, true, .zero);
    logic.setBit(lit, 0, .one);
    return expr.constant(l, lit, .{ .width = 32, .signed = true });
}

/// Constant expression `r` of frame `f` (IEEE 1364 mode: any width, x and
/// z, constant functions) as an `exprs` constant row, or `none`.
fn foldRow(l: *Lower, f: u32, r: Inst.Ref) Error!u32 {
    const v = (try eval.v1364.value(try l.envAt(f), r)) orelse return digital.none;
    return switch (v) {
        .int => |lit| expr.constant(l, lit, .{ .width = lit.width, .signed = lit.signed }),
        .real => |x| blk: {
            break :blk expr.constant(l, try @import("std_sim").logic.realLiteral(l.a, x), digital.Type.real_type);
        },
    };
}

/// IEEE 1364-2005 §26.6.13 primitive instance `i` of frame `f`: a `.driver`
/// site per driver it made from `wires` on (its bridges onto a select are
/// the net's, not its own) and a `.tran` site per switch from `trans` on.
pub fn primitive(l: *Lower, f: u32, i: Inst.Index, wires: usize, trans: usize) Error!void {
    if (!l.options.vpi) return;
    for (l.wires.items[wires..], wires..) |w, k| if (w.source != .bridge) try siteIn(l, f, .driver, i, @intCast(k));
    for (trans..l.trans.items.len) |k| try siteIn(l, f, .tran, i, @intCast(k));
}

/// IEEE 1364-2005 §26.6.19(e): `r` and every operand below it retained
/// (`retain`) in `l.frame`, so each expression object the model makes of
/// the statement reads its value; a name is the declared object, and a node
/// holding a user system call is left to that call's own rows (`userCall`).
/// A no-op unless `l.options.vpi`.
pub fn retainTree(l: *Lower, r: Inst.Ref) Error!void {
    if (!l.options.vpi) return;
    _ = try retainBelow(l, r, 0);
}

/// `retainTree` of every expression statement `i` holds (old
/// `code_stmt.stmtObj`'s vpiLhs, vpiRhs, vpiCondition, vpiDelay, vpiExpr
/// and vpiArgument), in `l.frame`, after its own instructions.
pub fn retainStmt(l: *Lower, i: Inst.Index) Error!void {
    if (!l.options.vpi) return;
    const vir = l.virOf(l.frame);
    const data = vir.instructions.items(.data)[@backingInt(i)];
    switch (Lower.tag(vir, i)) {
        .store, .store_nb, .proc_assign, .force => {
            const b = Lower.payload(vir, Inst.Bin, i);
            try retainTree(l, b.lhs);
            try retainTree(l, b.rhs);
        },
        .store_timed, .store_nb_timed => {
            const t = Lower.payload(vir, Inst.Timed, i);
            try retainTree(l, t.lhs);
            try retainTree(l, t.rhs);
            const ti = t.timing.toIndex() orelse return;
            switch (Lower.tag(vir, ti)) {
                .delay_ctl, .event_ctl => try retainTree(l, vir.instructions.items(.data)[@backingInt(ti)].un_node.operand),
                .repeat_ctl => {
                    const b = Lower.payload(vir, Inst.Bin, ti);
                    try retainTree(l, b.lhs);
                    if (b.rhs.toIndex()) |e| if (Lower.tag(vir, e) == .event_ctl) try retainTree(l, vir.instructions.items(.data)[@backingInt(e)].un_node.operand);
                },
                else => {}, // else: the lowering refused it
            }
        },
        .deassign, .release => try retainTree(l, data.un_node.operand),
        // §9.7.3 `-> a[e]`: the index, which a put onto the reference reads.
        .trigger => if (data.un_node.operand.toIndex()) |e| if (Lower.tag(vir, e) == .elem) {
            _ = try retain(l, Lower.payload(vir, Inst.Bin, e).rhs);
        },
        .condbr => try retainTree(l, Lower.payload(vir, Inst.CondBr, i).cond),
        .case => {
            const c = Lower.payload(vir, Inst.Case, i);
            try retainTree(l, c.operand);
            for (vir.list(Inst.Arm, c.arms)) |arm| for (vir.list(Inst.Ref, arm.values)) |x| try retainTree(l, x);
        },
        .loop => {
            const cond = vir.body(Lower.payload(vir, Inst.Loop, i).cond);
            if (cond.len != 0) try retainTree(l, cond[cond.len - 1].toRef());
        },
        .wait => {
            const cond = vir.body(Lower.payload(vir, Inst.Wait, i).cond);
            if (cond.len != 0) try retainTree(l, cond[cond.len - 1].toRef());
        },
        .repeat => try retainTree(l, Lower.payload(vir, Inst.Repeat, i).count),
        .delay => try retainTree(l, Lower.payload(vir, Inst.Delay, i).value),
        .event_wait => try retainTree(l, Lower.payload(vir, Inst.EventWait, i).event),
        // §2.9 a block's specs (a statement's, when AstGen wrapped it).
        .block => try attrs(l, l.frame, i, Lower.payload(vir, Inst.Block, i).attrs),
        .call, .call_sys => {
            try attrs(l, l.frame, i, vir.callAttrs(i));
            var buf: [3]Inst.Ref = undefined;
            if (Lower.tag(vir, i) == .call_sys and userOf(l, vir.string(Lower.payload(vir, Inst.SysCall, i).name)) != null) return;
            for (operandsOf(vir, i, &buf)) |x| try retainTree(l, x);
        },
        else => {}, // else: a statement that holds no expression of its own
    }
}

/// The operand refs of expression instruction `i` (none for a leaf), in order.
pub fn operandsOf(vir: *const Vir, i: Inst.Index, buf: *[3]Inst.Ref) []const Inst.Ref {
    const tg = Lower.tag(vir, i);
    const data = vir.instructions.items(.data)[@backingInt(i)];
    switch (tg) {
        .pos, .neg, .not, .bit_not, .red_and, .red_nand, .red_or, .red_nor, .red_xor, .red_xnor, .posedge, .negedge => {
            buf[0] = data.un_node.operand;
            return buf[0..1];
        },
        .add, .sub, .mul, .div, .mod, .pow, .shl, .shr, .ashl, .ashr, .lt, .gt, .lte, .gte, .eq, .neq, .case_eq, .case_neq, .bit_and, .bit_or, .bit_xor, .bit_xnor, .bool_and, .bool_or, .elem, .replicate, .event_or => {
            const b = Lower.payload(vir, Inst.Bin, i);
            buf.* = .{ b.lhs, b.rhs, .none };
            return buf[0..2];
        },
        .ternary, .mintypmax, .slice, .slice_up, .slice_down => {
            const t = Lower.payload(vir, Inst.Triple, i);
            buf.* = .{ t.a, t.b, t.c };
            return buf[0..3];
        },
        .concat => return vir.list(Inst.Ref, Lower.payload(vir, Inst.Refs, i)),
        .call => return vir.list(Inst.Ref, Lower.payload(vir, Inst.Call, i).args),
        .call_sys => return vir.list(Inst.Ref, Lower.payload(vir, Inst.SysCall, i).args),
        else => return &.{}, // else: a leaf, a name, or a form the model holds no operands of
    }
}

/// `retainTree` below depth `depth`: whether `r`'s tree holds a user call.
fn retainBelow(l: *Lower, r: Inst.Ref, depth: u32) Error!bool {
    const i = r.toIndex() orelse return false;
    if (depth >= 1 << 12) return true; // the lowering refused deeper trees already
    const vir = l.virOf(l.frame);
    switch (Lower.tag(vir, i)) {
        .decl_ref, .str_ref, .field, .pattern, .pattern_repl, .port_branch, .driver_update, .step_event => return false,
        .call_sys => if (userOf(l, vir.string(Lower.payload(vir, Inst.SysCall, i).name)) != null) return true,
        else => {}, // else: an operation, a select, a literal or a call
    }
    // §2.9 an operator's or a call's specs.
    try attrs(l, l.frame, i, vir.callAttrs(i));
    var buf: [3]Inst.Ref = undefined;
    var user_call = false;
    for (operandsOf(vir, i, &buf)) |op| user_call = (try retainBelow(l, op, depth + 1)) or user_call;
    if (!user_call) _ = try retain(l, r);
    return user_call;
}

/// The registered user system task or function named `name`
/// (`Options.user_systfs`), its `rows` index, or null.
pub fn userOf(l: *const Lower, name: []const u8) ?u32 {
    const u = l.options.user_systfs orelse return null;
    for (u.rows, 0..) |row, k| if (std.mem.eql(u8, row.name, name)) return @intCast(k);
    return null;
}

/// IEEE 1364-2005 §26.1.1 the type of a call of registration `reg` in an
/// expression: an int, a real, a time, or a sized function's width
/// (`UserSystfs.width`); a task called as a function (§20.3) is 32 bits and
/// noted in `Vpi.misuse`.
pub fn userType(l: *Lower, reg: u32) digital.Type {
    const u = l.options.user_systfs.?;
    const row = u.rows[reg];
    if (row.kind == .task) {
        if (l.vpi_misuse.len == 0) l.vpi_misuse = row.name;
        return .{ .width = 32, .signed = true };
    }
    return switch (row.functype) {
        .int => .{ .width = 32, .signed = true },
        .real => digital.Type.real_type,
        .time => .{ .width = 64, .signed = false },
        .sized, .sized_signed => .{ .width = @max(1, u.width(u.ctx, reg)), .signed = row.functype == .sized_signed },
    };
}

/// §20.3 call `i` of registration `reg` in `l.frame`: its `Program.Systf`
/// in `extra` (a function's hidden result slot, typed `ty`, when `value`),
/// each value argument retained, its `.systf` site recorded.
pub fn userCall(l: *Lower, i: Inst.Index, reg: u32, ty: ?Program.Ty) Error!u32 {
    const vir = l.virOf(l.frame);
    const c = Lower.payload(vir, Inst.SysCall, i);
    const args = vir.list(Inst.Ref, c.args);
    const rows = try l.a.alloc(u32, args.len);
    for (args, rows) |a, *row| {
        row.* = digital.none;
        if (a == .none) continue;
        // A scope, an array or a named event is an object, not a value.
        if (try nonValue(l, a)) continue;
        row.* = try retain(l, a);
    }
    const result = if (ty) |t| blk: {
        const n = Program.words(t.width);
        const zeros = try l.a.alloc(u64, n);
        @memset(zeros, 0);
        break :blk try l.b.slot(t, zeros, zeros);
    } else digital.none;
    const at = try l.b.extraOf(Program.Systf{ .reg = reg, .result = result, .args = try l.b.listOf(rows) });
    try site(l, .systf, i, at);
    return at;
}

/// `Lowered.vpi`: the frames, names and implicit nets as bound, and the
/// sites sorted by (frame, inst, kind), stable. Null unless `l.options.vpi`.
pub fn finish(l: *Lower) Error!?Vpi {
    if (!l.options.vpi) return null;
    const implicit = try l.a.alloc(ImplicitNet, l.implicit.count());
    var it = l.implicit.iterator();
    var k: usize = 0;
    while (it.next()) |e| : (k += 1) implicit[k] = .{ .frame = e.key_ptr.frame, .name = e.key_ptr.name, .row = e.value_ptr.* };
    assert(k == implicit.len);
    // The order they were made: each one's `names` row.
    std.mem.sort(ImplicitNet, implicit, {}, struct {
        fn lt(_: void, a: ImplicitNet, b: ImplicitNet) bool {
            if (a.frame != b.frame) return a.frame < b.frame;
            return a.row < b.row;
        }
    }.lt);
    const sites = l.vpi_sites.items;
    std.sort.block(VpiSite, sites, {}, siteLess);
    return .{
        .misuse = l.vpi_misuse,
        .frames = l.frames.items,
        .names = l.names.items,
        .instance_frame = l.instance_frame,
        .implicit = implicit,
        .sites = sites,
    };
}

/// The name declaration `decl` is bound to from frame `from` (its first
/// declaration's, `canonical`), climbing `parent`; null when none binds it.
pub fn lookup(v: *const Vpi, vir: *const Vir, from: u32, decl: Inst.Index) ?*const Name {
    const d = canonical(vir, decl);
    var f = from;
    var steps: usize = 0;
    while (f != digital.none) : (f = v.frames[f].parent) {
        assert(steps <= v.frames.len);
        steps += 1;
        if (v.frames[f].names.get(d)) |n| return &v.names[n];
    }
    return null;
}

/// The sites of (`frame`, `inst`, `kind`), in emission order: a binary search.
pub fn sitesOf(v: *const Vpi, frame: u32, inst: Inst.Index, kind: VpiSite.Kind) []const VpiSite {
    const key: VpiSite = .{ .frame = frame, .inst = inst, .kind = kind, .value = 0 };
    const lo = std.sort.partitionPoint(VpiSite, v.sites, key, struct {
        fn before(k: VpiSite, s: VpiSite) bool {
            return siteLess({}, s, k);
        }
    }.before);
    var hi = lo;
    while (hi < v.sites.len and !siteLess({}, key, v.sites[hi])) hi += 1;
    assert(lo <= hi);
    return v.sites[lo..hi];
}

/// The first site's value of (`frame`, `inst`, `kind`), or null.
pub fn siteOf(v: *const Vpi, frame: u32, inst: Inst.Index, kind: VpiSite.Kind) ?u32 {
    const s = sitesOf(v, frame, inst, kind);
    return if (s.len == 0) null else s[0].value;
}

// ---- private ----

/// Whether argument `a` names a scope, an array or a named event.
fn nonValue(l: *Lower, a: Inst.Ref) Error!bool {
    const n = expr.nameOf(l, a) catch |e| switch (e) {
        error.Unsupported, error.Rejected => return false,
        error.OutOfMemory => return error.OutOfMemory,
    };
    const name = n orelse return false;
    return switch (name.kind) {
        .scope, .sub, .event => true,
        .variable, .net, .param, .genvar => name.dims.len != 0,
    };
}

fn siteLess(_: void, a: VpiSite, b: VpiSite) bool {
    if (a.frame != b.frame) return a.frame < b.frame;
    if (@backingInt(a.inst) != @backingInt(b.inst)) return @backingInt(a.inst) < @backingInt(b.inst);
    return @backingInt(a.kind) < @backingInt(b.kind);
}

// ---- tests ----

/// `src` through the front end, elaboration and the digital lowering with
/// `vpi` on and `user` registered.
fn lowerWith(a: std.mem.Allocator, src: []const u8, user: digital.UserSystfs) !digital.Lowered {
    const Zcu = @import("../../Zcu.zig");
    var pp: vams.Preprocessor = .init(a, .{ .std_defs = false });
    try pp.addUnit("t.v", src);
    while (try pp.run()) |_| return error.UnexpectedInclude;
    const out = try a.create(vams.Preprocessor.Output);
    out.* = pp.output();
    const tree = try a.create(vams.Ast);
    tree.* = try vams.Ast.parse(a, try a.dupeSentinel(u8, out.text, 0), .{});
    const vir = try vams.AstGen.generate(a, tree, .{ .directives = out.directives });
    var zcu: Zcu = try .init(a);
    _ = try zcu.addFile("t.v", vir, 0);
    try @import("../../Sema.zig").elaborate(&zcu, .{ .roots = .first });
    var why: digital.Why = .{};
    return digital.lower(a, &zcu, .{ .sources = &.{.{ .tree = tree, .pp = out }}, .vpi = true, .user_systfs = user }, &why) catch |e| {
        std.debug.print("lowering {t}: {s}\n", .{ e, why.text });
        return error.TestUnexpectedResult;
    };
}

var width_asks: [2]u32 = .{ 0, 0 };

fn widthOnce(_: ?*anyopaque, reg: u32) u32 {
    width_asks[reg] += 1;
    return 12;
}

// Oracle: IEEE 1364-2005 §26.6.19(e) an argument is evaluated on each
// read, so its row is the expression, not a folded constant; §26.1.1
// sizetf is asked only for a function the design calls.
test "§20.3 a registered function call lowers to a systf row; its arguments are live rows; width is asked of the called one only" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    const a = arena.allocator();
    const rows = [_]digital.UserSystf{
        .{ .name = "$u", .kind = .function, .functype = .sized },
        .{ .name = "$never", .kind = .function, .functype = .sized },
    };
    width_asks = .{ 0, 0 };
    const l = try lowerWith(a,
        \\module t; reg [7:0] a, b; reg [11:0] r;
        \\  initial begin a = 1; b = 2; r = $u(a + 1, b); r = $u(b, a); end
        \\endmodule
        \\
    , .{ .rows = &rows, .width = widthOnce });
    const p = &l.program;
    var calls: u32 = 0;
    for (p.exprs.items(.tag), p.exprs.items(.data)) |tag, d| {
        if (tag != .systf) continue;
        calls += 1;
        const sf = p.extraData(Program.Systf, d.a);
        try std.testing.expectEqual(@as(u32, 0), sf.reg);
        const args = p.list(sf.args);
        try std.testing.expectEqual(@as(usize, 2), args.len);
        for (args) |row| {
            try std.testing.expect(row != digital.none);
            try std.testing.expect(p.exprs.items(.tag)[row] != .constant);
        }
    }
    try std.testing.expectEqual(@as(u32, 2), calls);
    // Asked for the function the design calls (the host's `width` caches
    // the answer, §26.1.1's "at most once"), never for the other.
    try std.testing.expect(width_asks[0] >= 1);
    try std.testing.expectEqual(@as(u32, 0), width_asks[1]);
    try std.testing.expectEqual(@as(usize, 2), l.vpi.?.sites.len - countNot(l.vpi.?.sites, .systf));
}

fn countNot(sites: []const VpiSite, kind: VpiSite.Kind) usize {
    var n: usize = 0;
    for (sites) |s| n += @intFromBool(s.kind != kind);
    return n;
}
