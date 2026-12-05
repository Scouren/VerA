//! Signal access (the old `analog/expr_access.zig`, `branch.zig`): an
//! access function call (`V(a, b)`, `I(br)`, `I(<p>)`) in, its probe out.
//! What an access names is a target: the quantity (§3.6.2, the node's
//! discipline), the named or unnamed branch, and its node pair ordered by
//! row with a sign (§1.3.1.2: `I(n, p)` is `-I(p, n)`). A flow read is the
//! pair's flow unknown (§5.4.2), or inside a `<+` to the same branch the
//! implicit form (§5.6.6), or the value a flow source retains there.
//! Cites: VAMS-2023 §1.3.1.1, §1.3.1.2, §3.6.2, §3.6.3, §4.4, §4.4.2,
//! §5.4.1, §5.4.2, §5.4.3, §5.6.6, §6.3.6, §6.7.
//!
//! Contents:
//! - `pub const AccessCall`, `pub fn accessCall(s: *Sema, unit: *const Sema.Unit, r: Inst.Ref) Allocator.Error!?AccessCall`
//! - `pub fn accessOf(s: *Sema, b: *Block, name: []const u8) Allocator.Error!?Device.Access`
//! - `pub fn access(s: *Sema, b: *Block, name: []const u8, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!Value`
//! - `pub fn aliasChosen(s: *Sema, b: *Block, hi: Node.Index, lo: Node.Index, src: Inst.Ref) Allocator.Error!bool`
//! - `pub fn probe(s: *Sema, n: Node.Index) Allocator.Error!Air.Inst.Ref`
//! - `pub fn loadDisciplines(s: *Sema) Allocator.Error!void`
//! - `pub fn target(s: *Sema, b: *Block, name: []const u8, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!?contrib.Target`
//! - `pub fn nodeName(s: *const Sema, n: Node.Index) []const u8`
//! - `pub fn isPortBranch(unit: *const Sema.Unit, r: Inst.Ref) bool`
//! - `pub fn markPortReads(s: *Sema) Allocator.Error!void`, `pub fn ammeterUnknown(s: *Sema, internal: Node.Index) Allocator.Error!?Ammeter`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const Zcu = @import("../Zcu.zig");
const decl = @import("decl.zig");
const expr = @import("expr.zig");
const hier = @import("hier.zig");
const reactive = @import("reactive.zig");
const contrib = @import("contrib.zig");
const mfactor = @import("mfactor.zig");
const net = @import("net.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Device = Air.Device;
const Node = Device.Node;
const Block = Sema.Block;
const Value = Sema.Value;
const Ref = Air.Inst.Ref;

/// An access function call's name and arguments (`accessCall`).
pub const AccessCall = struct { name: []const u8, args: []const Inst.Ref };

/// The access function call `r` is (`V(a, b)`, `I(<p>)`): its name and its
/// arguments, or null for any other expression.
pub fn accessCall(s: *Sema, unit: *const Sema.Unit, r: Inst.Ref) Allocator.Error!?AccessCall {
    const vir = unit.vir;
    const i = r.toIndex() orelse return null;
    // §4.4 the generic `potential(...)`/`flow(...)` reach Vir as system calls.
    if (vir.instructions.items(.tag)[@backingInt(i)] == .call_sys) {
        const sc = decl.payloadOf(vir, Inst.SysCall, i);
        const name = vir.string(sc.name);
        if (!std.mem.eql(u8, name, "potential") and !std.mem.eql(u8, name, "flow")) return null;
        return .{ .name = name, .args = vir.list(Inst.Ref, sc.args) };
    }
    if (vir.instructions.items(.tag)[@backingInt(i)] != .call) return null;
    const c = decl.payloadOf(vir, Inst.Call, i);
    const callee = c.callee.toIndex() orelse return null;
    if (vir.instructions.items(.tag)[@backingInt(callee)] != .str_ref) return null;
    const name = vir.string(vir.instructions.items(.data)[@backingInt(callee)].str_tok.start);
    try loadDisciplines(s);
    if (s.access_kind.get(name) == null) return null;
    return .{ .name = name, .args = vir.list(Inst.Ref, c.args) };
}

/// The access `name` is under any discipline (§3.6.2: a nature's `access`
/// attribute), or null when no nature names it.
pub fn accessOf(s: *Sema, b: *Block, name: []const u8) Allocator.Error!?Device.Access {
    _ = b;
    if (std.mem.eql(u8, name, "potential")) return .potential;
    if (std.mem.eql(u8, name, "flow")) return .flow;
    try loadDisciplines(s);
    return s.access_kind.get(name);
}

/// §4.4 `name(args)` read as a value.
pub fn access(s: *Sema, b: *Block, name: []const u8, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!Value {
    if (b.restricted()) |ctx| {
        try s.fail(.E0421, b.unit.file, src, "not allowed in {s}", .{ctx});
        return expr.poison;
    }
    // VerA's `vera_timepoint` (§2.9): a probe is the iterate.
    if (try @import("timepoint.zig").refuse(s, b, src, "a probe (§4.4)")) return expr.poison;
    if (args.len == 1 and isPortBranch(b.unit, args[0])) {
        if (try primitivePortFlow(s, b, name, args[0], src)) |v| return v;
        // A port access that `portOf` refused was reported there.
        const p = (try portOf(s, b, args[0], src)) orelse return expr.poison;
        return portFlow(s, b, name, p, src);
    }
    const t = (try target(s, b, name, args, src)) orelse return expr.poison;
    try s.branch_reads.append(s.arena, .{ .access = t.access, .hi = t.hi, .lo = t.lo, .file = b.unit.file, .src = src });
    switch (t.access) {
        .potential => {
            const hi = try probeOf(s, b, t.hi);
            if (t.lo == .ground) return .{ .ref = if (t.neg) try expr.unOp(s, b, .fneg, hi) else hi, .ty = .real };
            const lo = try probeOf(s, b, t.lo);
            return .{ .ref = if (t.neg) try expr.binOp(s, b, .fsub, lo, hi) else try expr.binOp(s, b, .fsub, hi, lo), .ty = .real };
        },
        .flow => {
            if (try aliasChosen(s, b, t.hi, t.lo, src)) return expr.poison;
            // §5.6.6 inside a `<+` to the same branch, a flow read is the
            // implicit form: the unknown. Else, once a flow source is on the
            // branch (and no potential source of this instance), it is the
            // value retained there (§5.4.2.2, §5.6.1.2).
            const implicit = if (s.contrib_target) |ct| ct.access == .flow and ct.hi == t.hi and ct.lo == t.lo and ct.branch == t.branch else false;
            if (!implicit and !potentialSourceHere(s, b, t)) if (s.contrib_rows.get(.{ .access = .flow, .branch = t.branch, .hi = t.hi, .lo = t.lo })) |row| {
                // §5.4.1 an instance's own share of a row several write.
                const slot = s.unit_sums.get(.{ .row = row, .instance = (t.owner orelse b.unit).instance }) orelse s.device.contributions.items(.resist)[@backingInt(row)];
                var sum = try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = .fromIndex(slot) } });
                // §5.6.1.2 the retained value is the whole of what was
                // contributed, reactive half included: that half is held as a
                // charge, so the read differentiates it again with a `ddt` of
                // its own (the old `expr_access` flow read). Only when there is
                // one, so a resistive branch emits no operator.
                if (s.react_written.contains(row)) {
                    const q = try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = .fromIndex(s.device.contributions.items(.react)[@backingInt(row)]) } });
                    sum = try expr.binOp(s, b, .fadd, sum, try @import("op.zig").ddtOfCharge(s, b, q, try flowAbstol(s, t.hi)));
                }
                const v = try mfactor.scaled(s, b, sum, try mfactor.mfactorRef(s, b, b.unit), true);
                return .{ .ref = if (t.neg) try expr.unOp(s, b, .fneg, v) else v, .ty = .real };
            };
            // §6.3.6 "The value returned by any branch flow probe ... shall
            // be divided by $mfactor".
            const u = try flowUnknown(s, b.unit, t.hi, t.lo);
            const v = try mfactor.scaled(s, b, try probe(s, u), try mfactor.mfactorRef(s, b, b.unit), true);
            return .{ .ref = if (t.neg) try expr.unOp(s, b, .fneg, v) else v, .ty = .real };
        },
    }
}

/// §9.20 E0812 when node `hi` or `lo` has an alias a parameter chooses:
/// only a potential probe follows one (`probeOf`), as the old
/// `refuseRuntime` answered. True after the report.
pub fn aliasChosen(s: *Sema, b: *Block, hi: Node.Index, lo: Node.Index, src: Inst.Ref) Allocator.Error!bool {
    const n = if (s.alias_runtime.contains(hi)) hi else if (s.alias_runtime.contains(lo)) lo else return false;
    try s.fail(.E0812, b.unit.file, src, "`{s}` is aliased under a parameter condition; VerA answers only a potential probe of it, not a contribution, a flow or a ddx", .{nodeName(s, n)});
    return true;
}

/// §9.20 the potential of node `n`, following an alias a parameter
/// chooses (`Sema.alias_runtime`): its base node's probe, then for each
/// alias in call order its target's where all the `if` arms enclosing the
/// call hold (re-lowered here: parameters and `analysis()`, the same value
/// in any block). Else `probe`.
fn probeOf(s: *Sema, b: *Block, n: Node.Index) Allocator.Error!Ref {
    const choice = s.alias_runtime.get(n) orelse return probe(s, n);
    var v = try probe(s, choice.base);
    const reader = b.unit;
    defer b.unit = reader;
    for (choice.entries.items) |e| {
        assert(e.conds.len != 0);
        b.unit = e.unit;
        var c: ?Ref = null;
        for (e.conds) |cd| {
            var x = try expr.toBool(s, b, try expr.lower(s, b, cd.e));
            if (!cd.pol) x = try expr.unOp(s, b, .lognot, x);
            c = if (c) |prev| try expr.binOp(s, b, .logand, prev, x) else x;
        }
        const arms = try s.air.addExtra(s.gpa, Air.Bin{ .lhs = try probe(s, e.target), .rhs = v });
        v = try s.addInst(b, .{ .tag = .select, .data = .{ .pl_op = .{ .operand = c.?, .payload = arms } } });
    }
    return v;
}

/// Whether a net of `unit` that `$analog_port_alias` named is bound to
/// device port `p` (alias.zig rebinds it there).
fn portAliased(s: *const Sema, unit: *const Sema.Unit, p: Node.Index) bool {
    var it = s.alias_home.keyIterator();
    while (it.next()) |k| if (k[0] == unit.instance) if (unit.binds.get(k[1])) |bd| if (bd == .node and bd.node == p) return true;
    return false;
}

/// The flow `abstol` of node `n`'s discipline (§3.6.1.2), 1e-12 without
/// one: the tolerance of a retained charge's `ddt` (the old `flowAbstol`).
fn flowAbstol(s: *Sema, n: Node.Index) Allocator.Error!f64 {
    if (n == .ground) return 1e-12;
    const disc = s.device.nodes.items(.discipline)[@backingInt(n)];
    if (disc == .empty) return 1e-12;
    const c = (try @import("hier.zig").disciplineAttrOf(s, disc, 1, "abstol")) orelse return 1e-12;
    return c.asReal();
}

/// §4.4 the potential of node `n`: one `probe` per row, in the prologue;
/// ground is 0 (§1.3.1.1).
pub fn probe(s: *Sema, n: Node.Index) Allocator.Error!Ref {
    if (n == .ground) return .fromIntern(.zero_real);
    assert(@backingInt(n) < s.device.nodes.len);
    const gop = try s.probes.getOrPut(s.arena, n);
    if (gop.found_existing) return gop.value_ptr.*;
    const i = try s.air.addInst(s.gpa, .{ .tag = .probe, .data = .{ .ty_index = .{ .ty = .real_type, .index = @backingInt(n) } } });
    try s.prologue.append(s.arena, i);
    gop.value_ptr.* = .fromIndex(i);
    return gop.value_ptr.*;
}

/// Fills `s.access_kind` and `s.disc_access` from every discipline once.
pub fn loadDisciplines(s: *Sema) Allocator.Error!void {
    if (s.disciplines_loaded) return;
    s.disciplines_loaded = true;
    const zcu = s.zcu;
    // Every nature's access name, bound by a discipline or not (callExpr's
    // E0501 for an access no discipline binds).
    var nit = zcu.natures.iterator();
    while (nit.next()) |e| if (try natureAccess(s, zcu.intern_pool.stringToSlice(e.key_ptr.*), 0)) |a| try s.nature_access.put(s.arena, a, {});
    var it = zcu.disciplines.iterator();
    while (it.next()) |e| {
        const vir = zcu.fileVir(e.value_ptr.file);
        const d = decl.payloadOf(vir, Inst.Discipline, zcu.declRow(e.value_ptr.*).inst);
        var pair: [2][]const u8 = .{ "", "" };
        for (vir.list(Inst.DisciplineItem, d.items)) |item| {
            const half: usize = switch (item.kind) {
                .potential => 0,
                .flow => 1,
                else => continue, // else: a domain or an attribute binds no nature
            };
            pair[half] = (try natureAccess(s, vir.string(item.name), 0)) orelse "";
        }
        // A copy: the pool's bytes move as it grows.
        try s.disc_access.put(s.arena, try s.arena.dupe(u8, zcu.intern_pool.stringToSlice(e.key_ptr.*)), pair);
        for (pair, [_]Device.Access{ .potential, .flow }) |a, k| if (a.len != 0) {
            const gop = try s.access_kind.getOrPut(s.arena, a);
            if (!gop.found_existing) gop.value_ptr.* = k else if (gop.value_ptr.* != k) try s.access_both.put(s.arena, a, {});
        };
    }
}

/// What `name(args)` names, ordered (`canonical`); null after a diagnostic.
pub fn target(s: *Sema, b: *Block, name: []const u8, args: []const Inst.Ref, src: Inst.Ref) Allocator.Error!?contrib.Target {
    const unit = b.unit;
    const global = (try accessOf(s, b, name)) orelse {
        // A name no nature declares, on a net bound to a node: the old
        // report names the access function that node's discipline binds.
        if (!s.nature_access.contains(name) and args.len != 0 and args.len <= 2) if (boundNode(b.unit, args[0])) |node| if (node != .ground) {
            if (s.device.nodes.items(.discipline)[@backingInt(node)] != .empty) {
                assert(!try accessMatches(s, b, name, .potential, node, .{}, src));
                return null;
            }
        };
        // The old did-you-mean: the nearest access function a discipline binds.
        var names: std.ArrayList([]const u8) = .empty;
        var it = s.access_kind.keyIterator();
        while (it.next()) |k| try names.append(s.arena, k.*);
        std.mem.sort([]const u8, names.items, {}, struct {
            fn lt(_: void, x: []const u8, y: []const u8) bool {
                return std.mem.lessThan(u8, x, y);
            }
        }.lt);
        if (vams.Diag.didYouMean(name, names.items)) |near|
            try s.failRule(.{ .suggest = near }, .E0501, unit.file, src, "`{s}`", .{name})
        else
            try s.fail(.E0501, unit.file, src, "`{s}`", .{name});
        return null;
    };
    // A.8.9 a branch has at most two terminals: the old parser stopped at
    // the `,` that opens a third.
    if (args.len > 2) {
        try s.failRule(.{ .part = .{ .before_arg = 2 }, .point = "expected `)`", .insert = ")" }, .E0207, unit.file, src, "found `,`", .{});
        return null;
    }
    if (args.len == 0) {
        try s.fail(.E0512, unit.file, src, "`{s}` with {d} arguments", .{ name, args.len });
        return null;
    }
    // §6.7.1 `u.branch(x, y)`: instance `u`'s unnamed branch, its
    // terminals named in `u`'s scope.
    if (args.len == 1) if (try instanceBranch(s, b, args[0], src)) |ib| {
        const hi = (try childNode(s, b, ib.unit, ib.args[0], src)) orelse return null;
        const lo: Node.Index = if (ib.args.len == 1) .ground else (try childNode(s, b, ib.unit, ib.args[1], src)) orelse return null;
        const a = accessOn(s, name, global, hi, lo);
        if (!try accessMatches(s, b, name, a, hi, .{}, src)) return null;
        var t = canonical(a, hi, lo, .unnamed);
        t.owner = ib.unit;
        return t;
    };
    var failed = false;
    if (args.len == 1) if (try branchOf(s, b, args[0], src, &failed)) |br| {
        const row = s.device.branches.get(@backingInt(br) - 1);
        const a = accessOn(s, name, global, row.hi, row.lo);
        if (!try accessMatches(s, b, name, a, row.hi, .{}, src)) return null;
        return canonical(a, row.hi, row.lo, br);
    };
    if (failed) return null;
    const hi = (try nodeOf(s, b, name, args[0], src)) orelse return null;
    const lo: Node.Index = if (args.len == 1) .ground else (try nodeOf(s, b, name, args[1], src)) orelse return null;
    const a = accessOn(s, name, global, hi, lo);
    if (!try accessMatches(s, b, name, a, hi, try declaredDiscipline(s, b, args[0]), src)) return null;
    // §4.4 one signal named twice in the source; two terminals an instance
    // ties to one net are a branch of zero length, as in `r u(p, p)`.
    if (args.len == 2 and hi == lo and hi != .ground and sameDecl(b.unit.vir, args[0], args[1])) {
        const msg = "`{s}({s}, {s})` names one signal twice";
        const margs = .{ name, nodeName(s, hi), nodeName(s, lo) };
        if (a == .flow)
            try s.failRule(.{ .help = try std.fmt.allocPrint(s.arena, "the flow into a port is `{s}(<{s}>)` (5.4.3)", .{ name, nodeName(s, hi) }) }, .E0315, unit.file, src, msg, margs)
        else
            try s.fail(.E0315, unit.file, src, msg, margs);
        return null;
    }
    return canonical(a, hi, lo, .unnamed);
}

/// Whether `x` and `y` both name one declaration, with no index.
fn sameDecl(vir: *const Vir, x: Inst.Ref, y: Inst.Ref) bool {
    const i = x.toIndex() orelse return false;
    const j = y.toIndex() orelse return false;
    const tags = vir.instructions.items(.tag);
    if (tags[@backingInt(i)] != .decl_ref or tags[@backingInt(j)] != .decl_ref) return false;
    const data = vir.instructions.items(.data);
    return decl.canonical(vir, data[@backingInt(i)].decl_tok.decl) == decl.canonical(vir, data[@backingInt(j)].decl_tok.decl);
}

/// The instance and terminals of `r` when it is `<inst path>.branch(x, y)`;
/// null for any other shape. An instance path that names no instance is
/// E0901 (and null).
fn instanceBranch(s: *Sema, b: *Block, r: Inst.Ref, src: Inst.Ref) Allocator.Error!?struct { unit: *Sema.Unit, args: []const Inst.Ref } {
    const vir = b.unit.vir;
    const i = r.toIndex() orelse return null;
    if (vir.instructions.items(.tag)[@backingInt(i)] != .call) return null;
    const c = decl.payloadOf(vir, Inst.Call, i);
    const callee = c.callee.toIndex() orelse return null;
    if (vir.instructions.items(.tag)[@backingInt(callee)] != .field) return null;
    const f = decl.payloadOf(vir, Inst.Field, callee);
    if (!std.mem.eql(u8, vir.string(f.name), "branch")) return null;
    const path = try hier.pathText(s, b.unit, f.operand);
    const prefix = try std.fmt.allocPrint(s.arena, "{s}{s}.", .{ b.unit.prefix, path });
    // ponytail: a child of the reader only, not §6.7's upward walk.
    const args = vir.list(Inst.Ref, c.args);
    if (args.len == 0 or args.len > 2) {
        try s.fail(.E0512, b.unit.file, src, "`{s}.branch` with {d} arguments", .{ path, args.len });
        return null;
    }
    for (s.units.items) |*u| if (std.mem.eql(u8, u.prefix, prefix)) return .{ .unit = u, .args = args };
    try s.fail(.E0901, b.unit.file, src, "`{s}` names no instance in the elaborated design", .{path});
    return null;
}

/// The node of terminal `r` of `u.branch(...)`: a scalar net of `cu` by
/// the name the caller spelled (the caller's Vir resolves it, if at all,
/// in its own scope).
fn childNode(s: *Sema, b: *Block, cu: *Sema.Unit, r: Inst.Ref, src: Inst.Ref) Allocator.Error!?Node.Index {
    const vir = b.unit.vir;
    const i = r.toIndex() orelse return null;
    const data = vir.instructions.items(.data)[@backingInt(i)];
    const spelled = switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .str_ref => vir.string(data.str_tok.start),
        .decl_ref => vir.string(decl.nameOf(vir, decl.canonical(vir, data.decl_tok.decl))),
        else => { // else: every other instruction takes the general case
            // ponytail: scalar terminals only; a vector element when a fixture needs it.
            try s.fail(.E0512, b.unit.file, src, "an access of a select in a hierarchical branch", .{});
            return null;
        },
    };
    const bind = if (hier.findDecl(cu, spelled)) |d| cu.binds.get(d) else null;
    if (bind == null or bind.? != .node) {
        try s.fail(.E0901, b.unit.file, src, "`{s}{s}` names no net in the elaborated design", .{ cu.prefix, spelled });
        return null;
    }
    return bind.?.node;
}

/// A node row's name; `gnd` for the reference node (one spelling of
/// ground: `Air.Device.nodeName`).
pub fn nodeName(s: *const Sema, n: Node.Index) []const u8 {
    return Device.nodeName(&s.device, &s.zcu.intern_pool, n);
}

/// Whether `r` is a §4.4.2 port reference (`<p>`) or names a §3.12.1 port
/// branch.
pub fn isPortBranch(unit: *const Sema.Unit, r: Inst.Ref) bool {
    const vir = unit.vir;
    const i = r.toIndex() orelse return false;
    return switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .port_branch => true,
        .decl_ref => if (unit.binds.get(decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl))) |x| x == .port else false,
        else => false, // else: a net or a branch
    };
}

/// An ammeter's flow unknown, and whether the port's flow is its negation.
pub const Ammeter = struct { unknown: Node.Index, neg: bool };

/// Fills `Sema.port_reads` (§5.4.3): below the root, a port whose flow its
/// own module reads (`I(<a>)`, `branch (<a>) pb;`), and a child's port
/// its parent reads (`I(<u.a>)`; never a Table E.1 primitive's).
pub fn markPortReads(s: *Sema) Allocator.Error!void {
    for (s.units.items) |*u| try scanPortReads(s, u, u.module.body, 0);
}

/// The flow unknown of the ammeter whose own node is `internal`, minted
/// on first use; null when `internal` is no ammeter's. The pair is ordered
/// by row, `neg` when the port's own node has the lower one.
pub fn ammeterUnknown(s: *Sema, internal: Node.Index) Allocator.Error!?Ammeter {
    const am = for (s.ammeters.items) |a| {
        if (a.internal == internal) break a;
    } else return null;
    const unit = &s.units.items[am.unit];
    const neg = @backingInt(am.internal) < @backingInt(am.bound);
    const unknown = if (neg) try flowUnknown(s, unit, am.internal, am.bound) else try flowUnknown(s, unit, am.bound, am.internal);
    return .{ .unknown = unknown, .neg = neg };
}

fn scanPortReads(s: *Sema, u: *Sema.Unit, body: Vir.Body, depth: u32) Allocator.Error!void {
    @setEvalBranchQuota(4000);
    if (depth > expr.depth_max) return;
    const vir = u.vir;
    for (vir.body(body)) |i| {
        const data = vir.instructions.items(.data)[@backingInt(i)];
        try operandPortReads(s, u, i, 0);
        switch (vir.instructions.items(.tag)[@backingInt(i)]) {
            .port_branch => try portRead(s, u, data.un_node.operand),
            .branch => {
                const br = decl.payloadOf(vir, Inst.Branch, i);
                const hi = vir.body(br.hi);
                if (hi.len != 0 and vir.instructions.items(.tag)[@backingInt(hi[hi.len - 1])] == .port_branch)
                    try portRead(s, u, vir.instructions.items(.data)[@backingInt(hi[hi.len - 1])].un_node.operand);
            },
            inline else => |t| if (comptime Inst.dataKind(t) == .pl_node) { // else: every other instruction by its own tag (comptime)
                const P = Inst.Payload(t);
                if (P != void) {
                    const p = vir.extraData(P, data.pl_node.payload_index);
                    inline for (@typeInfo(P).@"struct".field_names) |name| {
                        const F = @FieldType(P, name);
                        if (F == Vir.Body) try scanPortReads(s, u, @field(p, name), depth + 1);
                        if (F == Vir.List(Inst.Arm)) for (vir.list(Inst.Arm, @field(p, name))) |arm| try scanPortReads(s, u, arm.body, depth + 1);
                    }
                }
            },
        }
    }
}

/// The `<...>` port accesses among instruction `i`'s operands, deep.
fn operandPortReads(s: *Sema, u: *Sema.Unit, top: Inst.Index, depth: u32) Allocator.Error!void {
    _ = depth;
    const vir = u.vir;
    var stack: std.ArrayList(Inst.Index) = .empty;
    defer stack.deinit(s.gpa);
    var ops: std.AutoHashMapUnmanaged(Inst.Index, void) = .empty;
    defer ops.deinit(s.gpa);
    try stack.append(s.gpa, top);
    // Bounded by the instructions: each is an operand of one parent.
    for (0..vir.instructions.len) |_| {
        const i = stack.pop() orelse return;
        if (vir.instructions.items(.tag)[@backingInt(i)] == .port_branch) {
            try portRead(s, u, vir.instructions.items(.data)[@backingInt(i)].un_node.operand);
            continue;
        }
        ops.clearRetainingCapacity();
        try @import("control.zig").operands(s.gpa, vir, i, &ops);
        var it = ops.keyIterator();
        while (it.next()) |o| try stack.append(s.gpa, o.*);
    }
}

/// Records the port `<operand>` names when it is below the root.
fn portRead(s: *Sema, u: *Sema.Unit, operand: Inst.Ref) Allocator.Error!void {
    const vir = u.vir;
    const o = operand.toIndex() orelse return;
    switch (vir.instructions.items(.tag)[@backingInt(o)]) {
        .decl_ref => if (u.prefix.len != 0) {
            const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(o)].decl_tok.decl);
            for (vir.body(u.module.ports)) |p| if (decl.portDecl(vir, p) == d) {
                try s.port_reads.put(s.arena, .{ u.instance, d }, {});
                return;
            };
        },
        .field => if (try childPort(s, u, o)) |cp| try s.port_reads.put(s.arena, cp, {}),
        else => {}, // else: an element, judged where it is read
    }
}

/// The (child, port declaration) `<u.p>`'s `.field` `o` names: `u` one of
/// `unit`'s child instances, not a Table E.1 primitive, `p` its header
/// port; null otherwise.
fn childPort(s: *Sema, unit: *const Sema.Unit, o: Inst.Index) Allocator.Error!?struct { Zcu.Instance.Index, Inst.Index } {
    const cp = (try childPortAny(s, unit, o)) orelse return null;
    if (s.zcu.isBuiltin(s.zcu.instances.items(.module)[@backingInt(cp[0])])) return null;
    return cp;
}

/// `childPort`, a Table E.1 primitive's port included.
fn childPortAny(s: *Sema, unit: *const Sema.Unit, o: Inst.Index) Allocator.Error!?struct { Zcu.Instance.Index, Inst.Index } {
    const vir = unit.vir;
    const zcu = s.zcu;
    const f = decl.payloadOf(vir, Inst.Field, o);
    const head = f.operand.toIndex() orelse return null;
    const inst_name = switch (vir.instructions.items(.tag)[@backingInt(head)]) {
        .str_ref => vir.string(vir.instructions.items(.data)[@backingInt(head)].str_tok.start),
        .decl_ref => vir.string(decl.nameOf(vir, decl.canonical(vir, vir.instructions.items(.data)[@backingInt(head)].decl_tok.decl))),
        else => return null, // else: a deeper path
    };
    for (0..zcu.instances.len) |k| {
        if (zcu.instances.items(.parent)[k] != unit.instance) continue;
        if (!std.mem.eql(u8, zcu.intern_pool.stringToSlice(zcu.instances.items(.name)[k]), inst_name)) continue;
        const m = zcu.instances.items(.module)[k];
        const cvir = zcu.fileVir(m.file);
        const mod = decl.payloadOf(cvir, Inst.Module, zcu.declRow(m).inst);
        for (cvir.body(mod.ports)) |p| if (decl.portDecl(cvir, p)) |d| if (std.mem.eql(u8, cvir.string(decl.nameOf(cvir, d)), vir.string(f.name)))
            return .{ @fromBackingInt(@intCast(k)), d };
        return null;
    }
    return null;
}

/// The node of the child's port `<u.p>` names, when its flow is read.
fn childPortNode(s: *Sema, unit: *const Sema.Unit, o: Inst.Index) Allocator.Error!?Node.Index {
    const cp = (try childPort(s, unit, o)) orelse return null;
    for (s.units.items) |*cu| if (cu.instance == cp[0]) {
        const bind = cu.binds.get(cp[1]) orelse return null;
        return if (bind == .node) bind.node else null;
    };
    return null;
}

// ---- private ----

/// A nature's `access` attribute, its parent's when it has none.
fn natureAccess(s: *Sema, name: []const u8, depth: u32) Allocator.Error!?[]const u8 {
    if (depth > 64) return null;
    const zcu = s.zcu;
    const d = zcu.natures.get(try zcu.intern_pool.getString(s.gpa, name)) orelse return null;
    const vir = zcu.fileVir(d.file);
    const n = decl.payloadOf(vir, Inst.Nature, zcu.declRow(d).inst);
    for (vir.list(Inst.Attr, n.attrs)) |a| {
        if (!std.mem.eql(u8, vir.string(a.name), "access")) continue;
        const insts = vir.body(a.value);
        if (insts.len == 0) continue;
        const last = insts[insts.len - 1];
        return switch (vir.instructions.items(.tag)[@backingInt(last)]) {
            .str_ref => vir.string(vir.instructions.items(.data)[@backingInt(last)].str_tok.start),
            else => null, // else: an access is an identifier
        };
    }
    if (n.parent == .empty) return null;
    if (n.flags.parent_kind == .none) return natureAccess(s, vir.string(n.parent), depth + 1);
    // `nature n : disc.potential`: the discipline's nature of that half.
    const dd = zcu.disciplines.get(try zcu.intern_pool.getString(s.gpa, vir.string(n.parent))) orelse return null;
    const dvir = zcu.fileVir(dd.file);
    const want: @FieldType(Inst.DisciplineItem, "kind") = if (n.flags.parent_kind == .potential) .potential else .flow;
    for (dvir.list(Inst.DisciplineItem, decl.payloadOf(dvir, Inst.Discipline, zcu.declRow(dd).inst).items)) |item|
        if (item.kind == want) return natureAccess(s, dvir.string(item.name), depth + 1);
    return null;
}

/// The named branch `r` names (`br`, or §6.7's `x1.br`), or null.
fn branchOf(s: *Sema, b: *Block, r: Inst.Ref, src: Inst.Ref, failed: *bool) Allocator.Error!?Device.Branch.Index {
    const vir = b.unit.vir;
    const i = r.toIndex() orelse return null;
    return switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .decl_ref => blk: {
            const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl);
            const x = b.unit.binds.get(d) orelse break :blk null;
            if (x == .branches) {
                try s.fail(.E0351, b.unit.file, src, "`{s}` is a vector [{d}:{d}]; name one element of it", .{ vir.string(decl.nameOf(vir, d)), x.branches.msb, x.branches.lsb });
                failed.* = true;
                return null;
            }
            break :blk if (x == .branch) x.branch else null;
        },
        // §3.12 an element of a vector branch or branch array.
        .elem => blk: {
            const e = decl.payloadOf(vir, Inst.Bin, i);
            const base = e.lhs.toIndex() orelse break :blk null;
            if (vir.instructions.items(.tag)[@backingInt(base)] != .decl_ref) break :blk null;
            const d = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(base)].decl_tok.decl);
            const x = b.unit.binds.get(d) orelse break :blk null;
            if (x != .branches) break :blk null;
            const v = x.branches;
            const name = vir.string(decl.nameOf(vir, d));
            const k = ((try decl.foldRef(s, b.unit, e.rhs)) orelse {
                try s.fail(.E0352, b.unit.file, src, "index into `{s}` is not a constant expression", .{name});
                failed.* = true;
                return null;
            }).asIntExact() orelse {
                failed.* = true;
                return null;
            };
            if (k < @min(v.msb, v.lsb) or k > @max(v.msb, v.lsb)) {
                try s.fail(.E0352, b.unit.file, src, "`{s}` is [{d}:{d}], so {d} is not one of its elements", .{ name, v.msb, v.lsb, k });
                failed.* = true;
                return null;
            }
            const off: u32 = @intCast(if (v.msb >= v.lsb) v.msb - k else k - v.msb);
            break :blk @fromBackingInt(v.first + off);
        },
        .field => blk: {
            if (!try hier.isBranch(s, b, r)) break :blk null;
            const hit = (try hier.resolve(s, b, r, src)) orelse break :blk null;
            break :blk hit.bind.bind.branch;
        },
        else => null, // else: a terminal, not a branch
    };
}

/// The bind a terminal's name has (`p`, or §6.7's `x1.p`) and the unit it
/// is in; null after a diagnostic.
fn terminalBind(s: *Sema, b: *Block, name: []const u8, r: Inst.Ref, src: Inst.Ref) Allocator.Error!?struct { Sema.Bind, *Sema.Unit } {
    const unit = b.unit;
    const vir = unit.vir;
    const i = r.toIndex() orelse return null;
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .decl_ref => {
            const first = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl);
            const bind = unit.binds.get(first) orelse {
                try failNoNode(s, unit, first, name, src);
                return null;
            };
            return .{ bind, unit };
        },
        .field => {
            // The old caret: on the path's first name, not the call.
            const hit = (try hier.resolveAs(s, b, r, r, "no net")) orelse return null;
            // §6.7 a path to a variable or a parameter is no net.
            if (hit != .bind or switch (hit.bind.bind) {
                .node, .vector, .branch, .branches, .port => false,
                else => true,
            }) {
                try s.failRule(.{ .part = .first }, .E0901, unit.file, r, "`{s}` names no net in the elaborated design", .{try hier.pathText(s, unit, r)});
                return null;
            }
            // §6.7 a child's net no discipline reaches (an uncoerced implicit
            // net) is no analog node a path can name.
            if (hit.bind.bind == .node) if (hit.bind.bind.node != .ground and s.device.nodes.items(.discipline)[@backingInt(hit.bind.bind.node)] == .empty) {
                // The old words: the net the path reaches, at the path's first name.
                try s.failRule(.{ .part = .first }, .E0901, unit.file, r, "`{s}` names no net in the elaborated design", .{s.zcu.intern_pool.stringToSlice(s.device.nodes.items(.name)[@backingInt(hit.bind.bind.node)])});
                return null;
            };
            return .{ hit.bind.bind, hit.bind.unit };
        },
        // §6.5.4 an implicit net an instance connection made (net.zig).
        .str_ref => {
            // IEEE 1364 §19.2 `default_nettype none: an undeclared name is no net.
            if (unit.module.stamp.flags.nettype == .none) {
                try net.noImplicitNet(s, unit, vir.string(vir.instructions.items(.data)[@backingInt(i)].str_tok.start), r);
                return null;
            }
            const flat = try std.fmt.allocPrint(s.arena, "{s}{s}", .{ unit.prefix, vir.string(vir.instructions.items(.data)[@backingInt(i)].str_tok.start) });
            if (s.node_rows.get(try s.zcu.intern_pool.getString(s.gpa, flat))) |n| return .{ .{ .node = n }, unit };
            try s.fail(.E0512, unit.file, src, "an access of a name with no node", .{});
            return null;
        },
        else => { // else: every other instruction takes the general case
            try s.fail(.E0512, unit.file, src, "an access of a select or a hierarchical name is not lowered by Sema yet", .{});
            return null;
        },
    }
}

/// The node a terminal names: a scalar net, or an element of a vector by
/// a constant index (§3.6.3); null after a diagnostic.
/// The node a plain name `r` is bound to in `unit`, or null (no report).
fn boundNode(unit: *const Sema.Unit, r: Inst.Ref) ?Node.Index {
    const vir = unit.vir;
    const i = r.toIndex() orelse return null;
    if (vir.instructions.items(.tag)[@backingInt(i)] != .decl_ref) return null;
    const bind = unit.binds.get(decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl)) orelse return null;
    return switch (bind) {
        .node => |n| n,
        else => null, // else: no single node
    };
}

fn nodeOf(s: *Sema, b: *Block, name: []const u8, r: Inst.Ref, src: Inst.Ref) Allocator.Error!?Node.Index {
    const unit = b.unit;
    const vir = unit.vir;
    const i = r.toIndex() orelse return null;
    if (vir.instructions.items(.tag)[@backingInt(i)] != .elem) {
        const bind, _ = (try terminalBind(s, b, name, r, src)) orelse return null;
        switch (bind) {
            .node => |n| return n,
            .vector => {
                const v = bind.vector;
                try s.fail(.E0351, unit.file, r, "`{s}` is a vector [{d}:{d}]; name one element of it", .{ vir.string(decl.nameOf(vir, decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl))), v.msb, v.lsb });
                return null;
            },
            else => {
                // A variable or parameter is no net: the old `branchOf`'s E0501.
                const tag = vir.instructions.items(.tag)[@backingInt(i)];
                if (tag == .decl_ref) {
                    try failNoNode(s, unit, decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl), name, src);
                } else try s.fail(.E0512, unit.file, src, "an access of a name with no node", .{});
                return null;
            },
        }
    }
    const x = decl.payloadOf(vir, Inst.Bin, i);
    const base_tag = if (x.lhs.toIndex()) |base| vir.instructions.items(.tag)[@backingInt(base)] else .str_ref;
    if (base_tag != .decl_ref and base_tag != .field) {
        try s.fail(.E0512, unit.file, src, "an access of a select of a select", .{});
        return null;
    }
    const bind, const owner = (try terminalBind(s, b, name, x.lhs, src)) orelse return null;
    if (bind != .vector) {
        try s.fail(.E0351, unit.file, src, "the net was not declared with a range", .{});
        return null;
    }
    const v = bind.vector;
    const k = ((try decl.foldRef(s, unit, x.rhs)) orelse {
        try s.fail(.E0352, unit.file, x.lhs, "index into `{s}` is not a constant expression", .{baseName(vir, x.lhs)});
        return null;
    }).asIntExact() orelse return null;
    if (k < @min(v.msb, v.lsb) or k > @max(v.msb, v.lsb)) {
        try s.fail(.E0352, unit.file, src, "{d} is not an element of [{d}:{d}]", .{ k, v.msb, v.lsb });
        return null;
    }
    const off: u32 = @intCast(if (v.msb >= v.lsb) v.msb - k else k - v.msb);
    return owner.vec_rows.items[v.first + off];
}

/// §3.6.2 the access `name` is on the discipline of the pair's non-ground node.
fn accessOn(s: *Sema, name: []const u8, global: Device.Access, hi: Node.Index, lo: Node.Index) Device.Access {
    const node = if (hi == .ground) lo else hi;
    if (node == .ground) return global;
    const dname = s.zcu.intern_pool.stringToSlice(s.device.nodes.items(.discipline)[@backingInt(node)]);
    const pair = s.disc_access.get(dname) orelse return global;
    if (std.mem.eql(u8, pair[0], name)) return .potential;
    if (std.mem.eql(u8, pair[1], name)) return .flow;
    return global;
}

/// §1.3.1.2 the pair with the lower row first, `neg` when that swapped it.
fn canonical(a: Device.Access, hi: Node.Index, lo: Node.Index, br: Device.Branch.Index) contrib.Target {
    const t: contrib.Target = if (@backingInt(hi) <= @backingInt(lo))
        .{ .access = a, .branch = br, .hi = hi, .lo = lo, .neg = false }
    else
        .{ .access = a, .branch = br, .hi = lo, .lo = hi, .neg = true };
    assert(@backingInt(t.hi) <= @backingInt(t.lo));
    return t;
}

/// §5.4.2 the unknown carrying branch (hi, lo)'s current, spelled
/// `flow(hi,lo)`; one per pair.
fn flowUnknown(s: *Sema, unit: *const Sema.Unit, hi: Node.Index, lo: Node.Index) Allocator.Error!Node.Index {
    const gop = try s.flow_rows.getOrPut(s.arena, .{ hi, lo });
    if (gop.found_existing) return gop.value_ptr.*;
    // Deduped on the node pair (the §5.4.1 identity) above, not the printed
    // name: a net called `gnd` (§2.7) prints like the reference node, so
    // two different pairs can want this exact spelling (`net.appendNode`
    // gives the later one `flow(a,gnd)#1`).
    const name = try std.fmt.allocPrint(s.arena, "flow({s},{s})", .{ nodeName(s, hi), nodeName(s, lo) });
    const row = try net.appendNode(s, name, .branch_flow, hi, .empty, decl.rowInstance(unit.instance));
    try s.device.flows.append(s.gpa, .{ .unknown = row, .hi = hi, .lo = lo, .kind = .branch });
    gop.value_ptr.* = row;
    return row;
}

/// The port node `r` reaches: `<p>` (§4.4.2) or a §3.12.1 port branch;
/// null for any other argument, or after a diagnostic.
fn portOf(s: *Sema, b: *Block, r: Inst.Ref, src: Inst.Ref) Allocator.Error!?Node.Index {
    const unit = b.unit;
    const vir = unit.vir;
    if (!isPortBranch(unit, r)) return null;
    const i = r.toIndex().?;
    if (vir.instructions.items(.tag)[@backingInt(i)] == .decl_ref)
        return unit.binds.get(decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl)).?.port;
    const operand = vir.instructions.items(.data)[@backingInt(i)].un_node.operand;
    if (operand.toIndex()) |o| switch (vir.instructions.items(.tag)[@backingInt(o)]) {
        .decl_ref, .elem => {},
        // §5.4.3 `<u.p>`: a child's port whose flow is read has its node.
        .field => if (try childPortNode(s, unit, o)) |n| return n else {
            try s.fail(.E0512, unit.file, src, "a port access of an instance's port (`<u.p>`) is not lowered by Sema yet", .{});
            return null;
        },
        else => { // else: every other instruction takes the general case
            try s.fail(.E0512, unit.file, src, "a port access of an instance's port (`<u.p>`) is not lowered by Sema yet", .{});
            return null;
        },
    };
    return nodeOf(s, b, "", operand, src);
}

/// §5.4.3/§6.7.1 `I(<u.p>)` on a Table E.1 primitive `u` (which has no
/// ammeter, `markPortReads`): by KCL the flow `u`'s hierarchy conducts
/// away from `p`'s net, the sum of its flow contributions to rows at that
/// net, an instance's own share of a row several write (contrib.zig
/// `unitShare`). Null when `r` is no primitive's port. E0997 when a block
/// of the hierarchy is not lowered yet, or a branch of it at the net is
/// no flow source (its current is a solver unknown).
fn primitivePortFlow(s: *Sema, b: *Block, name: []const u8, r: Inst.Ref, src: Inst.Ref) Allocator.Error!?Value {
    const unit = b.unit;
    const vir = unit.vir;
    const zcu = s.zcu;
    const i = r.toIndex() orelse return null;
    if (vir.instructions.items(.tag)[@backingInt(i)] != .port_branch) return null;
    const o = vir.instructions.items(.data)[@backingInt(i)].un_node.operand.toIndex() orelse return null;
    if (vir.instructions.items(.tag)[@backingInt(o)] != .field) return null;
    const cp = (try childPortAny(s, unit, o)) orelse return null;
    if (!zcu.isBuiltin(zcu.instances.items(.module)[@backingInt(cp[0])])) return null;
    const cu = for (s.units.items) |*u| {
        if (u.instance == cp[0]) break u;
    } else return null;
    const bind = cu.binds.get(cp[1]) orelse return null;
    if (bind != .node) return null;
    const p = bind.node;
    const file = unit.file;
    const global = (try accessOf(s, b, name)) orelse {
        try s.fail(.E0501, file, src, "`{s}`", .{name});
        return expr.poison;
    };
    if (accessOn(s, name, global, p, .ground) == .potential) {
        try s.fail(.E0507, file, src, "`{s}` is a potential access function", .{name});
        return expr.poison;
    }
    if (!try accessMatches(s, b, name, .flow, p, .{}, src)) return expr.poison;
    const path = zcu.intern_pool.stringToSlice(zcu.instances.items(.name)[@backingInt(cp[0])]);
    for (s.units.items) |*u| if (!u.lowered and inHierarchy(zcu, u.instance, cp[0])) {
        try s.failRule(.{ .note = "VerA sums the instance's contributions at the port; read it from a module instantiated above it, after it" }, .E0997, file, src, "`{s}(<{s}.{s}>)` is read before `{s}`'s own analog blocks are lowered", .{ name, path, vir.string(decl.payloadOf(vir, Inst.Field, o).name), path });
        return expr.poison;
    };
    var sum: Ref = .fromIntern(.zero_real);
    const rows = s.device.contributions.slice();
    for (0..rows.len) |k| {
        const c = rows.get(k);
        if (c.hi != p and c.lo != p) continue;
        const row: Device.Contribution.Index = @fromBackingInt(@intCast(k));
        const owner: Zcu.Instance.Index = @fromBackingInt(@backingInt(c.instance));
        var shared = false;
        var it = s.unit_sums.iterator();
        while (it.next()) |e| if (e.key_ptr.row == row) {
            shared = true;
            if (inHierarchy(zcu, e.key_ptr.instance, cp[0])) sum = try addSigned(s, b, sum, e.value_ptr.*, c.lo == p);
        };
        if (shared or !inHierarchy(zcu, owner, cp[0])) continue;
        if (c.kind != .direct or c.access != .flow) {
            try s.failRule(.{ .note = "that branch's current is a solver unknown; VerA sums only flow contributions at a hierarchical port" }, .E0997, file, src, "`{s}` drives the port through a {s}", .{ path, if (c.kind != .direct) "§5.6.7 indirect branch" else "potential source" });
            return expr.poison;
        }
        if (s.react_written.contains(row)) {
            // ponytail: the reactive half (old: one `ddt` of the summed charges) when a fixture reads a primitive capacitor's port.
            try s.fail(.E0512, file, src, "a port flow of a primitive with a reactive contribution is not lowered by Sema yet", .{});
            return expr.poison;
        }
        sum = try addSigned(s, b, sum, c.resist, c.lo == p);
    }
    return .{ .ref = sum, .ty = .real };
}

/// `acc ± load(slot)`.
fn addSigned(s: *Sema, b: *Block, acc: Ref, slot: Air.Inst.Index, neg: bool) Allocator.Error!Ref {
    const v = try s.addInst(b, .{ .tag = .load, .data = .{ .un_op = .fromIndex(slot) } });
    return expr.binOp(s, b, if (neg) .fsub else .fadd, acc, v);
}

/// Whether instance `i` is `top` or below it.
fn inHierarchy(zcu: *const Zcu, i: Zcu.Instance.Index, top: Zcu.Instance.Index) bool {
    var at = i;
    for (0..zcu.instances.len + 1) |_| {
        if (at == top) return true;
        if (at == .none) return false;
        at = zcu.instances.items(.parent)[@backingInt(at)];
    }
    return false;
}

/// §5.4.3 `I(<p>)`: the flow into the module's port `p`, its own unknown
/// `flow(<p>)`. "The expression V(<a>) is invalid for ports and nets"
/// (E0507); `p` must be a port of the module (E0508).
fn portFlow(s: *Sema, b: *Block, name: []const u8, p: Node.Index, src: Inst.Ref) Allocator.Error!Value {
    const file = b.unit.file;
    const global = (try accessOf(s, b, name)) orelse {
        try s.fail(.E0501, file, src, "`{s}`", .{name});
        return expr.poison;
    };
    if (accessOn(s, name, global, p, .ground) == .potential) {
        try s.fail(.E0507, file, src, "`{s}` is a potential access function", .{name});
        return expr.poison;
    }
    if (!try accessMatches(s, b, name, .flow, p, .{}, src)) return expr.poison;
    // §5.4.3 a port below the root: its ammeter's flow unknown.
    if (try ammeterUnknown(s, p)) |u| {
        const v = try probe(s, u.unknown);
        return .{ .ref = if (u.neg) try expr.unOp(s, b, .fneg, v) else v, .ty = .real };
    }
    if (p == .ground or @backingInt(p) >= s.device.num_ports) {
        try s.fail(.E0508, file, src, "`{s}(<{s}>)`", .{ name, nodeName(s, p) });
        return expr.poison;
    }
    // §9.20 a net `$analog_port_alias` bound to a device port measures that
    // port's flow, from any instance.
    if (b.unit.prefix.len != 0 and !portAliased(s, b.unit, p)) {
        try s.fail(.E0512, file, src, "a port access in an instance below the root is not lowered by Sema yet", .{});
        return expr.poison;
    }
    const gop = try s.port_rows.getOrPut(s.arena, p);
    if (!gop.found_existing) {
        gop.value_ptr.* = @fromBackingInt(@intCast(s.device.nodes.len));
        const ip = &s.zcu.intern_pool;
        try s.device.nodes.append(s.gpa, .{ .name = try ip.getString(s.gpa, try std.fmt.allocPrint(s.arena, "flow(<{s}>)", .{nodeName(s, p)})), .kind = .port_flow, .of = p, .discipline = .empty, .instance = decl.rowInstance(b.unit.instance) });
        try s.device.flows.append(s.gpa, .{ .unknown = gop.value_ptr.*, .hi = p, .lo = .ground, .kind = .port });
    }
    return .{ .ref = try probe(s, gop.value_ptr.*), .ty = .real };
}

/// §4.4 `name` is the access its node's discipline binds for `a` (or the
/// generic `potential`/`flow`): E0501 when the discipline binds no such
/// nature or another name; E0337 when the node has none (§3.6.2.4 reads a
/// net with no discipline in behavioral code as discrete).
fn accessMatches(s: *Sema, b: *Block, name: []const u8, a: Device.Access, node: Node.Index, own: Declared, src: Inst.Ref) Allocator.Error!bool {
    if (node == .ground) return true;
    // A Table E.1 primitive reads its ports with Annex D's names, whatever
    // the source binds `electrical` to.
    if (s.zcu.isBuiltin(s.zcu.instances.items(.module)[@backingInt(b.unit.instance)])) return true;
    const file = b.unit.file;
    const where = if (own.net.len != 0) own.net else nodeName(s, node);
    // §3.6.2 the module's own declaration of the net decides, not the
    // discipline resolution gave the node (the old `portDiscipline`).
    const dname = if (own.none) "" else if (own.disc.len != 0) own.disc else s.zcu.intern_pool.stringToSlice(s.device.nodes.items(.discipline)[@backingInt(node)]);
    if (dname.len == 0) {
        if (hier.findDecl(b.unit, where)) |d| if (portOfChild(s, b.unit, d)) |module| {
            try failUntypedPort(s, b.unit, src, where, module, name);
            return false;
        };
        try s.failRule(.{ .note = try std.fmt.allocPrint(s.arena, "§3.6.2.4 treats a net with no discipline that is referenced in behavioral code as discrete; declare one, e.g. `electrical {s};`", .{where}) }, .E0337, file, src, "`{s}` has no discipline, so `{s}` names nothing on it", .{ where, name });
        return false;
    }
    const pair = s.disc_access.get(dname) orelse return true;
    const want = pair[@backingInt(a)];
    const half = if (a == .potential) "potential" else "flow";
    // §3.6.2 a discipline that binds no nature for this half (a discrete
    // one, or one with no `flow`) has no access function for it.
    if (want.len == 0) {
        try s.failRule(.{ .note = try std.fmt.allocPrint(s.arena, "`{s}` is of discipline `{s}`, which binds no {s} nature, so `{s}` has no {s} to access", .{ where, dname, half, where, half }) }, .E0501, file, src, "`{s}` is not an access function of `{s}`", .{ name, where });
        return false;
    }
    if (std.mem.eql(u8, want, name) or std.mem.eql(u8, name, "potential") or std.mem.eql(u8, name, "flow")) return true;
    if (own.disc.len != 0 and own.net.len != 0) {
        try s.fail(.E0501, file, src, "`{s}` is not an access function of `{s}`, which this module declares `{s}`", .{ name, where, dname });
        return false;
    }
    try s.failRule(.{ .suggest = want, .note = try std.fmt.allocPrint(s.arena, "`{s}` is of discipline `{s}`, whose {s} nature declares `access = {s}`", .{ where, dname, half, want }) }, .E0501, file, src, "`{s}` is not an access function of `{s}`", .{ name, where });
    return false;
}

/// The name a select's base spells (`a` of `a[k]`), for a message.
fn baseName(vir: *const Vir, r: Inst.Ref) []const u8 {
    const i = r.toIndex() orelse return "";
    return switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .decl_ref => vir.string(decl.nameOf(vir, decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl))),
        .field => vir.string(decl.payloadOf(vir, Inst.Field, i).name),
        else => "", // else: no name to give
    };
}

/// What the declaring module says of an access's net: its discipline and
/// its own name (empty: the node's discipline decides), or that a port was
/// declared with none (E0337).
const Declared = struct { disc: []const u8 = "", net: []const u8 = "", none: bool = false };

/// The discipline the declaring module gives the scalar net `r` names
/// (`p`, or a child's `u.p` through §6.7), or "" (a select, a net declared
/// with none). Called after `nodeOf` resolved `r`, so it raises nothing.
fn declaredDiscipline(s: *Sema, b: *Block, r: Inst.Ref) Allocator.Error!Declared {
    const vir = b.unit.vir;
    const i = r.toIndex() orelse return .{};
    switch (vir.instructions.items(.tag)[@backingInt(i)]) {
        .decl_ref => {
            const first = decl.canonical(vir, vir.instructions.items(.data)[@backingInt(i)].decl_tok.decl);
            // §3.6.2.4 a child's port this module declares with no
            // discipline names nothing, whatever the parent connects to it.
            if (b.unit.prefix.len != 0 and vir.instructions.items(.tag)[@backingInt(first)] == .io and net.ownDiscipline(b.unit, first) == .empty) return .{ .net = vir.string(decl.nameOf(vir, first)), .none = true };
            // The module's own declaration first (a connect module's port
            // keeps its `electrical` whatever the segment resolves to).
            const own = net.ownDiscipline(b.unit, first);
            const local: []const u8 = if (b.unit.prefix.len != 0) vir.string(decl.nameOf(vir, first)) else "";
            if (own != .empty) return .{ .disc = vir.string(own), .net = local };
            const d = try net.netDiscipline(s, b.unit, first);
            if (d == .empty) return .{};
            return .{ .disc = s.zcu.intern_pool.stringToSlice(d), .net = local };
        },
        .field => {
            const hit = (try hier.resolve(s, b, r, r)) orelse return .{};
            if (hit != .bind) return .{};
            const owner = hit.bind.unit;
            // Annex F.2.1 an out-of-context declaration here overrides the
            // child's own: the node's resolved discipline decides.
            if (try outOfContext(s, b, i)) return .{};
            // A Table E.1 primitive's ports take `port_discipline` (Annex E).
            if (s.zcu.isBuiltin(s.zcu.instances.items(.module)[@backingInt(owner.instance)])) return .{};
            const want = vir.string(decl.payloadOf(vir, Inst.Field, i).name);
            const ov = owner.vir;
            for (ov.body(owner.module.body)) |k| switch (ov.instructions.items(.tag)[@backingInt(k)]) {
                .net, .io => if (std.mem.eql(u8, ov.string(decl.nameOf(ov, k)), want)) {
                    const d = net.disciplineOf(owner, decl.canonical(ov, k));
                    if (d != .empty) return .{ .disc = ov.string(d) };
                },
                else => {}, // else: no net declaration
            };
            return .{};
        },
        else => return .{}, // else: a select or an implicit net: the node's
    }
}

/// Whether this module declares path `.field` `i` out of context
/// (`electrical c1.mid;`, Annex F.2.1).
fn outOfContext(s: *Sema, b: *const Block, i: Inst.Index) Allocator.Error!bool {
    const vir = b.unit.vir;
    var path: std.ArrayList(u8) = .empty;
    var at = i;
    for (0..64) |_| {
        switch (vir.instructions.items(.tag)[@backingInt(at)]) {
            .field => {
                const f = decl.payloadOf(vir, Inst.Field, at);
                try path.insertSlice(s.arena, 0, vir.string(f.name));
                try path.insert(s.arena, 0, '.');
                at = f.operand.toIndex() orelse return false;
            },
            .decl_ref => {
                try path.insertSlice(s.arena, 0, vir.string(decl.nameOf(vir, decl.canonical(vir, vir.instructions.items(.data)[@backingInt(at)].decl_tok.decl))));
                break;
            },
            .str_ref => {
                try path.insertSlice(s.arena, 0, vir.string(vir.instructions.items(.data)[@backingInt(at)].str_tok.start));
                break;
            },
            else => return false, // else: no plain path
        }
    } else return false;
    for (vir.body(b.unit.module.body)) |n| {
        if (vir.instructions.items(.tag)[@backingInt(n)] != .net) continue;
        const net_ = decl.payloadOf(vir, Inst.Net, n);
        if (net_.flags.out_of_context and std.mem.eql(u8, vir.string(net_.name), path.items)) return true;
    }
    return false;
}

/// An access of declaration `first`, which is no node: E0337 for a net no
/// discipline reaches, E0501 for one whose discipline is discrete or binds
/// no such nature, and for a name that is no net.
fn failNoNode(s: *Sema, unit: *const Sema.Unit, first: Inst.Index, name: []const u8, src: Inst.Ref) Allocator.Error!void {
    const vir = unit.vir;
    assert(@backingInt(first) < vir.instructions.len);
    const what = vir.string(decl.nameOf(vir, first));
    switch (vir.instructions.items(.tag)[@backingInt(first)]) {
        .net, .io => {
            const d = try net.netDiscipline(s, unit, first);
            if (d == .empty) if (portOfChild(s, unit, first)) |module| return failUntypedPort(s, unit, src, what, module, name);
            if (d == .empty) return s.failRule(.{ .note = try std.fmt.allocPrint(s.arena, "§3.6.2.4 treats a net with no discipline that is referenced in behavioral code as discrete; declare one, e.g. `electrical {s};`", .{what}) }, .E0337, unit.file, src, "`{s}` has no discipline, so `{s}` names nothing on it", .{ what, name });
            const half = if ((s.access_kind.get(name) orelse .potential) == .potential) "potential" else "flow";
            return s.failRule(.{ .note = try std.fmt.allocPrint(s.arena, "`{s}` is of discipline `{s}`, which binds no {s} nature, so `{s}` has no {s} to access", .{ what, s.zcu.intern_pool.stringToSlice(d), half, what, half }) }, .E0501, unit.file, src, "`{s}` is not an access function of `{s}`", .{ name, what });
        },
        else => {}, // else: a variable or parameter is no net at all
    }
    try s.fail(.E0501, unit.file, src, "`{s}` is not an access function of `{s}`", .{ name, what });
}

/// §6.5.2.1 the module name when declaration `d` is a port of `unit`'s
/// module and `unit` is no root instance, else null.
fn portOfChild(s: *const Sema, unit: *const Sema.Unit, d: Inst.Index) ?[]const u8 {
    if (s.zcu.instances.items(.parent)[@backingInt(unit.instance)] == .none) return null;
    for (unit.vir.body(unit.module.ports)) |p| if (decl.portDecl(unit.vir, p) == d)
        return unit.vir.string(s.zcu.declRow(s.zcu.instances.items(.module)[@backingInt(unit.instance)]).name);
    return null;
}

/// E0337 for a child's port with no discipline, in the old words.
fn failUntypedPort(s: *Sema, unit: *const Sema.Unit, src: Inst.Ref, what: []const u8, module: []const u8, name: []const u8) Allocator.Error!void {
    try s.fail(.E0337, unit.file, src, "`{s}` is a port of `{s}` with no discipline, so `{s}` names nothing on it (§6.5.2.1: an untyped port is structural only); declare one, e.g. `electrical {s};`", .{ what, module, name, what });
}

/// Whether this instance has a potential source on `t`'s branch.
fn potentialSourceHere(s: *const Sema, b: *const Block, t: contrib.Target) bool {
    const row = s.contrib_rows.get(.{ .access = .potential, .branch = t.branch, .hi = t.hi, .lo = t.lo }) orelse return false;
    return s.device.contributions.items(.instance)[@backingInt(row)] == decl.rowInstance(b.unit.instance);
}
