//! §3.6.3 the device's nets (the old `analog/node.zig`'s declarations):
//! one instance's ports, nets and implicit nets in, their `device.nodes`
//! rows out, a vector's msb first, each with its §3.6.2 discipline (Annex F's
//! resolution, a `port_discipline` attribute, the declaration's, or the
//! §10.2 `default_discipline` in force). A child's port is the parent's net
//! it connects to (`portbind.zig`); a `ground` net reads the reference
//! node.
//! Cites: VAMS-2023 §3.6.2, §3.6.3, §3.6.4, §6.5, §10.2, Annex E.3.2.1,
//! Annex F; IEEE 1364-2005 §4.5.
//!
//! Contents:
//! - `pub fn ports(s: *Sema, unit: *Unit) Allocator.Error!void`
//! - `pub fn nets(s: *Sema, unit: *Unit) Allocator.Error!void`
//! - `pub fn implicitNets(s: *Sema, unit: *Unit) Allocator.Error!void`
//! - `pub fn pullDrives(s: *Sema) Allocator.Error!void`
//! - `pub fn signalFlowPorts(s: *Sema) Allocator.Error!void`
//! - `pub fn isSignalFlow(s: *Sema, disc: InternPool.String) Allocator.Error!bool`
//! - `pub fn inputPortOf(s: *Sema, n: Node.Index) ?[]const u8`
//! - `pub fn tolerances(s: *Sema) Allocator.Error!void`
//! - `pub fn nodesets(s: *Sema) Allocator.Error!void`
//! - `pub fn noImplicitNet(s: *Sema, unit: *const Unit, name: []const u8, src: Inst.Ref) Allocator.Error!void`
//! - `pub fn netDiscipline(s: *Sema, unit: *const Unit, first: Inst.Index) Allocator.Error!InternPool.String`
//! - `pub fn isContinuous(s: *Sema, unit: *const Unit, d: Inst.Index) Allocator.Error!bool`
//! - `pub fn dirOf(unit: *const Unit, first: Inst.Index) Inst.Direction`, `pub fn insertOf`
//! - `pub fn internNode(s: *Sema, unit: *const Unit, name: []const u8, discipline: InternPool.String) Allocator.Error!Node.Index`
//! - `pub fn appendNode(s: *Sema, name: []const u8, kind: Node.Kind, of: Node.Index, discipline: InternPool.String, instance: Air.Device.Instance) Allocator.Error!Node.Index`
//! - `pub fn vectorRange(s: *Sema, unit: *Unit, first: Inst.Index) Allocator.Error!?[2]i64`
//! - `pub fn indexedRange(decl_: [2]i64, base: i64, width: i64, down: bool) [2]i64`
//! - `pub fn partOf(decl_: [2]i64, r: [2]i64) bool`
//! - `pub fn disciplineOf(unit: *const Unit, first: Inst.Index) Vir.String`, `pub fn ownDiscipline`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const InternPool = @import("intern_pool");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const Zcu = @import("../Zcu.zig");
const decl = @import("decl.zig");
const eval = @import("eval.zig");
const Vir = vams.Vir;
const Inst = Vir.Inst;
const Node = Air.Device.Node;
const Unit = Sema.Unit;
const canonical = decl.canonical;
const payloadOf = decl.payloadOf;
const portDecl = decl.portDecl;
const nameOf = decl.nameOf;
const rowInstance = decl.rowInstance;

/// §6.5 the root's ports, in header order: the first rows. IEEE 1364-2005
/// A.1.3's other two `port` shapes hold their position with no single
/// declaration: a concatenation (`{a, b}`) declares each member in its own
/// place, and a null port (`(p, , n)`) gets a row of its own that no access
/// ever reaches, named by the frontend's tab-led convention so it cannot
/// collide with a written identifier.
pub fn ports(s: *Sema, unit: *Unit) Allocator.Error!void {
    const vir = unit.vir;
    for (vir.body(unit.module.ports), 0..) |p, pos| {
        if (portDecl(vir, p)) |first| {
            // A discrete port is a host-written row (discrete.zig), no node;
            // a variable port is no net at all, read or not (A.2.1.2).
            if (std.mem.findScalar(Inst.Index, unit.discrete.items, first) != null) continue;
            if (@import("discrete.zig").isVariablePort(unit, first)) continue;
            try declareNet(s, unit, first);
            continue;
        }
        if (vir.instructions.items(.tag)[@backingInt(p)] != .port) continue; // else: an io already handled above
        const members = vir.body(payloadOf(vir, Inst.Port, p).value);
        if (members.len == 0) {
            _ = try internNode(s, unit, try std.fmt.allocPrint(s.arena, "\tnull{d}", .{pos + 1}), .empty);
            continue;
        }
        for (members) |m| {
            if (vir.instructions.items(.tag)[@backingInt(m)] != .decl_ref) continue; // else: not a simple port_reference (A.1.3)
            try declareNet(s, unit, canonical(vir, vir.instructions.items(.data)[@backingInt(m)].decl_tok.decl));
        }
    }
}

/// §3.6.3 the instance's nets: every `net` and `io` not bound yet. §3.6.4
/// a `ground` net is the reference node. A child's port waits for
/// `portbind.bindChildren`.
pub fn nets(s: *Sema, unit: *Unit) Allocator.Error!void {
    const vir = unit.vir;
    const tags = vir.instructions.items(.tag);
    var child_ports: std.AutoHashMapUnmanaged(Inst.Index, void) = .empty;
    if (unit.prefix.len != 0) for (vir.body(unit.module.ports)) |p| if (portDecl(vir, p)) |d| try child_ports.put(s.arena, d, {});
    // The old `resolveDiscipline`: a §3.6.5 implicit net is a row where the
    // first port that declares a discipline reaches it, before this
    // unit's own nets.
    // ponytail: a port given its discipline only out of context
    // (`ooc.oocDiscipline` on the old side) does not count here; add
    // resolve.zig's Oocs lookup when a fixture needs it.
    if (unit.prefix.len != 0) for (vir.body(unit.module.ports)) |p| {
        const first = portDecl(vir, p) orelse continue;
        if (disciplineOf(unit, first) == .empty) continue;
        const n = (try implicitAbove(s, unit, first)) orelse continue;
        try internImplicit(s, n.owner, n.name);
    };
    for (vir.body(unit.module.body)) |i| {
        const tag = tags[@backingInt(i)];
        if (tag != .net and tag != .io) continue;
        // Annex F.2.1 an out-of-context declaration names another scope's net.
        if (tag == .net and payloadOf(vir, Inst.Net, i).flags.out_of_context) continue;
        const first = canonical(vir, i);
        if (unit.binds.contains(first) or child_ports.contains(first)) continue;
        // §3.6.4 a ground node is the analog reference: a discrete net is none.
        if (isGround(unit, first)) {
            const d = try netDiscipline(s, unit, first);
            if (try declaredDiscrete(s, d)) try s.fail(.E0344, unit.file, groundDecl(unit, first).toRef(), "`{s}` is of discipline `{s}`, whose domain is discrete", .{ vir.string(nameOf(vir, first)), s.zcu.intern_pool.stringToSlice(d) });
        }
        if (std.mem.findScalar(Inst.Index, unit.discrete.items, first) != null) continue;
        // §7.2.2 a discrete net a child's discrete port reads is that
        // port's row (`discrete.parentRow` names it after the net), no node.
        if (try readByChildRow(s, unit, first)) continue;
        // §3.7 a `wreal` net is a real of the discrete domain: no node; so
        // is a net a child's `wreal` port merges it with (§3.7.1).
        if (@import("discrete.zig").isWreal(unit, first) or wrealByPort(s, unit, first)) continue;
        if (tag == .io and tags[@backingInt(first)] == .io and !hasNet(unit, first)) continue;
        try declareNet(s, unit, first);
    }
    try @import("portbind.zig").bridgeNets(s, unit.instance);
}

/// §3.7.1 whether net `d` of `unit` is connected, as a whole, to a port
/// that a child declares `wreal`: the port merges the two into one wreal.
fn wrealByPort(s: *Sema, unit: *const Unit, d: Inst.Index) bool {
    const zcu = s.zcu;
    for (0..zcu.instances.len) |k| {
        if (zcu.instances.items(.parent)[k] != unit.instance) continue;
        const cu = decl.unitOf(s, @fromBackingInt(@intCast(k))) orelse continue;
        const list = zcu.instances.items(.ports)[k];
        for (zcu.ports.items(.formal)[list.start..][0..list.len], zcu.ports.items(.actual)[list.start..][0..list.len]) |f, a| {
            if (decl.refDecl(unit.vir, a) != d) continue;
            const formal = portDecl(cu.vir, f) orelse continue;
            if (@import("discrete.zig").isWreal(cu, formal)) return true;
        }
    }
    return false;
}

/// Whether discrete net `first` of `unit` is the connection of a child's
/// port that the child reads as a discrete row.
fn readByChildRow(s: *Sema, unit: *const Unit, first: Inst.Index) Allocator.Error!bool {
    const zcu = s.zcu;
    const vir = unit.vir;
    if (vir.instructions.items(.tag)[@backingInt(first)] != .net) return false;
    if (!try declaredDiscrete(s, try netDiscipline(s, unit, first))) return false;
    for (s.units.items) |*u| {
        if (zcu.instances.items(.parent)[@backingInt(u.instance)] != unit.instance) continue;
        const list = zcu.instances.items(.ports)[@backingInt(u.instance)];
        for (zcu.ports.items(.formal)[list.start..][0..list.len], zcu.ports.items(.actual)[list.start..][0..list.len]) |f, a| {
            const d = portDecl(u.vir, f) orelse continue;
            if (std.mem.findScalar(Inst.Index, u.discrete.items, d) == null) continue;
            if (s.bridged.contains(.{ u.instance, d })) continue;
            if (decl.refDecl(vir, a) == first) return true;
        }
    }
    return false;
}

/// §6.5.4 (IEEE 1364-2005 §4.5) a name an instance connects that no
/// declaration names is an implicit net of `unit`: the ones no disciplined
/// port reached in `nets`, after every unit's nets (the old side interns
/// them at their first read, after every declared net).
pub fn implicitNets(s: *Sema, unit: *Unit) Allocator.Error!void {
    const zcu = s.zcu;
    const vir = unit.vir;
    for (0..zcu.instances.len) |k| {
        if (zcu.instances.items(.parent)[k] != unit.instance) continue;
        const list = zcu.instances.items(.ports)[k];
        for (zcu.ports.items(.actual)[list.start..][0..list.len]) |actual| {
            const a = actual.toIndex() orelse continue;
            if (vir.instructions.items(.tag)[@backingInt(a)] != .str_ref) continue;
            const name = vir.string(vir.instructions.items(.data)[@backingInt(a)].str_tok.start);
            if (unit.module.stamp.flags.nettype == .none) {
                try noImplicitNet(s, unit, name, actual);
                continue;
            }
            try internImplicit(s, unit, name);
        }
    }
}

/// The row of `unit`'s implicit net `name`, with its resolved discipline.
fn internImplicit(s: *Sema, unit: *const Unit, name: []const u8) Allocator.Error!void {
    const zcu = s.zcu;
    const net = try zcu.intern_pool.getString(s.gpa, name);
    const disc = zcu.net_discipline.get(.{ .instance = unit.instance, .net = net }) orelse .empty;
    _ = try internNode(s, unit, try std.fmt.allocPrint(s.arena, "{s}{s}", .{ unit.prefix, name }), disc);
}

/// The first `zcu.inserts` row whose bridge is instance `i`, or null.
pub fn insertOf(zcu: *const Zcu, i: Zcu.Instance.Index) ?Zcu.Insert {
    for (0..zcu.inserts.len) |k| if (zcu.inserts.items(.bridge)[k] == i) return zcu.inserts.get(k);
    return null;
}

/// An implicit net and the unit that owns it.
const Implicit = struct { owner: *const Unit, name: []const u8 };

/// The §3.6.5 implicit net port `formal` of `unit` reaches through its
/// ancestors' undeclared ports, or null when the chain ends at a declared
/// net, a bridged port (§7.8.4) or the root.
fn implicitAbove(s: *Sema, unit: *const Unit, formal: Inst.Index) Allocator.Error!?Implicit {
    const zcu = s.zcu;
    var u = unit;
    var f = formal;
    for (0..s.units.items.len) |_| {
        if (u.prefix.len == 0) return null;
        if (s.bridged.contains(.{ u.instance, f })) return null;
        const parent = zcu.instances.items(.parent)[@backingInt(u.instance)];
        const pu = for (s.units.items) |*x| {
            if (x.instance == parent) break x;
        } else return null;
        const actual = if (insertOf(zcu, u.instance)) |row| inserted: {
            // An inserted connect instance (Annex F.2.2 detail bridges every
            // digital leaf): its lower side was bound with the parent's
            // nets; its upper side is the bridged port's connection.
            // ponytail: the first insert row of a merged bridge; every port it merges is on one net.
            if (u.binds.contains(f)) return null;
            const cu = for (s.units.items) |*x| {
                if (x.instance == row.instance) break x;
            } else return null;
            if (cu.vir.instructions.items(.tag)[@backingInt(row.port)] == .instance) {
                const conns = cu.vir.list(Inst.Arg, payloadOf(cu.vir, Inst.Instance, row.port).conns);
                if (row.terminal >= conns.len) return null;
                const value = cu.vir.body(conns[row.terminal].value);
                if (value.len == 0) return null;
                break :inserted value[value.len - 1].toRef();
            }
            const clist = zcu.instances.items(.ports)[@backingInt(row.instance)];
            break :inserted for (zcu.ports.items(.formal)[clist.start..][0..clist.len], zcu.ports.items(.actual)[clist.start..][0..clist.len]) |fk, ak| {
                if (fk == row.port) break ak;
            } else return null;
        } else placed: {
            const run_ = zcu.instances.items(.ports)[@backingInt(u.instance)];
            break :placed for (zcu.ports.items(.formal)[run_.start..][0..run_.len], zcu.ports.items(.actual)[run_.start..][0..run_.len]) |fk, ak| {
                if (portDecl(u.vir, fk) == f) break ak;
            } else return null;
        };
        const a = actual.toIndex() orelse return null;
        const data = pu.vir.instructions.items(.data)[@backingInt(a)];
        switch (pu.vir.instructions.items(.tag)[@backingInt(a)]) {
            .str_ref => return .{ .owner = pu, .name = pu.vir.string(data.str_tok.start) },
            .decl_ref => {
                const d = canonical(pu.vir, data.decl_tok.decl);
                const header = for (pu.vir.body(pu.module.ports)) |p| {
                    if (portDecl(pu.vir, p) == d) break true;
                } else false;
                if (!header) return null;
                u = pu;
                f = d;
            },
            else => return null, // else: a select or concatenation names declared nets
        }
    }
    unreachable; // each pass moves one level up; a unit's ancestors are fewer than the units
}

/// §3.6.2 the discipline of net `first`: the one Annex F resolution gave
/// it (`zcu.net_discipline`: its declaration's, a `port_discipline`
/// attribute's, or its segments'), else its declaration's, else the §10.2
/// `default_discipline` in force at it (one qualified by its net type, else
/// the unqualified one), else none.
/// Whether net `d`'s discipline (`netDiscipline`, over the whole
/// declaration chain) is of the continuous domain (§3.6.2.2: a `domain`,
/// else a nature bound); no discipline is discrete.
pub fn isContinuous(s: *Sema, unit: *const Unit, d: Inst.Index) Allocator.Error!bool {
    const name = try netDiscipline(s, unit, canonical(unit.vir, d));
    return s.zcu.continuousDiscipline(if (name == .empty) "" else s.zcu.intern_pool.stringToSlice(name));
}

pub fn netDiscipline(s: *Sema, unit: *const Unit, first: Inst.Index) Allocator.Error!InternPool.String {
    const vir = unit.vir;
    const ip = &s.zcu.intern_pool;
    if (try portDisciplineAttr(s, unit, first)) |d| return d;
    const net = try ip.getString(s.gpa, vir.string(nameOf(vir, first)));
    if (s.zcu.net_discipline.get(.{ .instance = unit.instance, .net = net })) |d| return d;
    const declared = disciplineOf(unit, first);
    if (declared != .empty) return ip.getString(s.gpa, vir.string(declared));
    if (defaultOf(unit, first)) |dflt| return ip.getString(s.gpa, vir.string(dflt));
    return .empty;
}

/// §3.6.1.2 each net's and flow unknown's `Node.abstol`: the smallest over
/// the disciplines its segments declare (§7.2.4; a flow §6.5.8's the same way,
/// at its `of` node), annex D's 1e-6 and 1e-12 where none does. Runs after
/// lowering, which mints the flow rows; an operator unknown keeps the
/// tolerance `op.zig` gave it.
pub fn tolerances(s: *Sema) Allocator.Error!void {
    const n = s.device.nodes.len;
    const mins = try s.arena.alloc(f64, 2 * n);
    @memset(mins, std.math.inf(f64));
    const pot = mins[0..n];
    const flow = mins[n..];
    for (s.device.nodes.items(.discipline), 0..) |d, row| try minInto(s, d, row, pot, flow);
    for (s.units.items) |*u| {
        var it = u.binds.iterator();
        while (it.next()) |e| {
            var one: [1]Node.Index = undefined;
            const rows: []const Node.Index = switch (e.value_ptr.*) {
                .node => |x| blk: {
                    one[0] = x;
                    break :blk &one;
                },
                .vector => |v| u.vec_rows.items[v.first..][0..v.len],
                else => continue, // else: binds no node
            };
            const d = try netDiscipline(s, u, e.key_ptr.*);
            for (rows) |r| if (r != .ground) try minInto(s, d, @backingInt(r), pot, flow);
        }
    }
    const nodes = s.device.nodes.slice();
    for (nodes.items(.kind), nodes.items(.of), nodes.items(.abstol), nodes.items(.discipline), nodes.items(.flow_net), pot, flow) |kind, of, *tol, d, *fnet, p, fl| switch (kind) {
        .net => {
            // §3.6.2 a flow-only discipline's net is a signal-flow flow: its
            // unknown is the flow, so its tolerance is the flow nature's
            // (the old `abstolOf`'s `isFlowUnknown`).
            const halves = try disciplineNatures(s, d);
            fnet.* = halves.flow and !halves.potential;
            tol.* = if (halves.flow and !halves.potential) (if (fl < std.math.inf(f64)) fl else 1e-12) else if (p < std.math.inf(f64)) p else 1e-6;
        },
        .branch_flow, .port_flow => {
            const f = if (of == .ground or of == .none) std.math.inf(f64) else flow[@backingInt(of)];
            tol.* = if (f < std.math.inf(f64)) f else 1e-12;
        },
        .op_state => assert(tol.* >= 0),
    };
}

/// §3.6.3.2 every net initializer of every instance (`electrical a = 5.0;`,
/// a vector's `'{2.75, , 0.0}`, whose hole says nothing): a `nodesets` row
/// per element that folds, in declaration order; then the out-of-context
/// ones (`electrical u.w = 2.75;`, `oocNodesets`), which a host reads last
/// and so win.
pub fn nodesets(s: *Sema) Allocator.Error!void {
    for (s.units.items) |*u| {
        const vir = u.vir;
        for ([_]Vir.Body{ u.module.ports, u.module.body }) |body| for (vir.body(body)) |i| {
            if (vir.instructions.items(.tag)[@backingInt(i)] != .net) continue;
            const init = vir.body(payloadOf(vir, Inst.Net, i).init);
            if (init.len == 0) continue;
            if (!try nodesetRules(s, u, i)) continue;
            var one: [1]Node.Index = undefined;
            const rows: []const Node.Index = switch (u.binds.get(canonical(vir, i)) orelse continue) {
                .node => |x| blk: {
                    one[0] = x;
                    break :blk &one;
                },
                .vector => |v| u.vec_rows.items[v.first..][0..v.len],
                else => continue, // else: binds no node
            };
            const last = init[init.len - 1];
            const elems: []const Inst.Ref = if (vir.instructions.items(.tag)[@backingInt(last)] == .pattern) vir.list(Inst.Ref, payloadOf(vir, Inst.Refs, last)) else &.{last.toRef()};
            if (elems.len != rows.len) continue;
            for (rows, elems) |r, e| {
                if (r == .ground or e == .none) continue;
                const c = (try decl.foldRef(s, u, e)) orelse continue;
                try s.device.nodesets.append(s.gpa, .{ .node = r, .value = c.asReal() });
            }
        };
    }
    try oocNodesets(s);
}

/// Annex F.2.1 step 3 with §3.6.3.2 (the old `elab/ooc.zig`'s
/// `applyOocInits`): an out-of-context declaration's initializer
/// (`electrical u.w = 2.75;`) replaces the local one of the net it reaches,
/// through port connections. Of two on one net, the one declared nearer the
/// root wins, then the first in instance order. A scalar initializer only;
/// one that does not fold was refused by `nodesetRules` above.
fn oocNodesets(s: *Sema) Allocator.Error!void {
    const zcu = s.zcu;
    const Cand = struct { row: Node.Index, depth: u32, value: f64 };
    var cands: std.ArrayList(Cand) = .empty;
    var paths: std.StringHashMapUnmanaged(*Unit) = .empty;
    for (s.units.items) |*u| try paths.put(s.arena, try std.fmt.allocPrint(s.arena, "{f}", .{zcu.fmtPath(u.instance)}), u);
    for (s.units.items) |*u| {
        const vir = u.vir;
        for (vir.body(u.module.body)) |i| {
            if (vir.instructions.items(.tag)[@backingInt(i)] != .net) continue;
            const n = payloadOf(vir, Inst.Net, i);
            if (!n.flags.out_of_context) continue;
            const init = vir.body(n.init);
            if (init.len == 0) continue;
            const text = vir.string(n.name);
            const abs = if (std.mem.startsWith(u8, text, "$root.")) text["$root.".len..] else try std.fmt.allocPrint(s.arena, "{f}.{s}", .{ zcu.fmtPath(u.instance), text });
            const dot = std.mem.findScalarLast(u8, abs, '.') orelse continue;
            const owner = paths.get(abs[0..dot]) orelse continue;
            const row = netRow(owner, abs[dot + 1 ..]) orelse continue;
            if (row == .ground) continue;
            const c = (try decl.foldRef(s, u, init[init.len - 1].toRef())) orelse continue;
            try cands.append(s.arena, .{ .row = row, .depth = depthOf(zcu, u.instance), .value = c.asReal() });
        }
    }
    for (cands.items, 0..) |o, k| {
        const beaten = for (cands.items, 0..) |q, j| {
            if (j == k or q.row != o.row) continue;
            if (q.depth < o.depth or (q.depth == o.depth and j < k)) break true;
        } else false;
        if (!beaten) try s.device.nodesets.append(s.gpa, .{ .node = o.row, .value = o.value });
    }
}

/// The row unit `u`'s scalar net or port `name` is bound to, or null.
fn netRow(u: *const Unit, name: []const u8) ?Node.Index {
    const vir = u.vir;
    for ([_]Vir.Body{ u.module.ports, u.module.body }) |body| for (vir.body(body)) |i| {
        const tag = vir.instructions.items(.tag)[@backingInt(i)];
        if (tag != .net and tag != .io) continue;
        const first = canonical(vir, i);
        if (!std.mem.eql(u8, vir.string(nameOf(vir, first)), name)) continue;
        return switch (u.binds.get(first) orelse continue) {
            .node => |x| x,
            else => null, // else: a vector or no node; a scalar initializer names one row
        };
    };
    return null;
}

/// How many parents instance `i` has (0 for a root).
fn depthOf(zcu: *const Zcu, i: Zcu.Instance.Index) u32 {
    var d: u32 = 0;
    var at = i;
    while (zcu.instances.items(.parent)[@backingInt(at)] != .none) : (d += 1) {
        assert(d < zcu.instances.len);
        at = zcu.instances.items(.parent)[@backingInt(at)];
    }
    return d;
}

/// §3.6.3.2 net `i`'s initializer: on a continuous net (E0366), and a
/// constant expression (E0365). False after a diagnostic.
fn nodesetRules(s: *Sema, u: *Unit, i: Inst.Index) Allocator.Error!bool {
    const vir = u.vir;
    const n = payloadOf(vir, Inst.Net, i);
    const name = try std.fmt.allocPrint(s.arena, "{s}{s}", .{ u.prefix, vir.string(n.name) });
    const d = try netDiscipline(s, u, canonical(vir, i));
    // A wire of no declared discipline (`wire w = e;`) is IEEE 1364's net
    // declaration assignment, no nodeset.
    if (d == .empty or !s.zcu.disciplines.contains(d)) return false;
    if (try declaredDiscrete(s, d)) {
        try s.failRule(.{ .note = "a nodeset is an initial guess for a POTENTIAL, and §3.6.2.2 leaves a discrete discipline with no nature to have one" }, .E0366, u.file, i.toRef(), "`{s}` is of discipline `{s}`, whose domain is discrete", .{ name, s.zcu.intern_pool.stringToSlice(d) });
        return false;
    }
    const init = vir.body(n.init);
    const last = init[init.len - 1];
    const elems: []const Inst.Ref = if (vir.instructions.items(.tag)[@backingInt(last)] == .pattern) vir.list(Inst.Ref, payloadOf(vir, Inst.Refs, last)) else &.{last.toRef()};
    for (elems) |e| {
        if (e == .none or try decl.foldRef(s, u, e) != null) continue;
        try s.failRule(.{ .note = try std.fmt.allocPrint(s.arena, "§3.6.3.2 gives it to the analog solver as a nodeset value for the potential of `{s}`, which is fixed before the solve starts", .{name}) }, .E0365, u.file, i.toRef(), "the initializer of `{s}` is not a constant expression", .{name});
        return false;
    }
    return true;
}

/// Whether `d` is a declared discipline (not the tool's `$behavioral` of
/// an undisciplined wire) whose domain is discrete.
fn declaredDiscrete(s: *Sema, d: InternPool.String) Allocator.Error!bool {
    if (d == .empty or !s.zcu.disciplines.contains(d)) return false;
    return !try s.zcu.continuousDiscipline(s.zcu.intern_pool.stringToSlice(d));
}

/// IEEE 1364 §19.2 `default_nettype none: `name` would be an implicit net (E0367).
pub fn noImplicitNet(s: *Sema, unit: *const Unit, name: []const u8, src: Inst.Ref) Allocator.Error!void {
    try s.failRule(.{
        .note = "§3.6.5 would make it an implicit net; IEEE 1364 §19.2's `none` is what withdraws that",
        .help = try std.fmt.allocPrint(s.arena, "declare it — `electrical {s};` — or go back to `default_nettype wire", .{name}),
    }, .E0367, unit.file, src, "`{s}` was never declared, and `default_nettype none is in force", .{name});
}

/// §1.3.4 a signal-flow port (its discipline binds one nature) has the
/// direction of its one quantity, so the root's `inout` one is E0360.
/// §1.3.4.2 a directional (`input`/`output`) flow-only port has no potential,
/// so its node row is marked `flow_only` for codegen's defining equation.
pub fn signalFlowPorts(s: *Sema) Allocator.Error!void {
    assert(s.units.items.len != 0);
    const unit = &s.units.items[0];
    const vir = unit.vir;
    for (vir.body(unit.module.ports)) |p| {
        const first = portDecl(vir, p) orelse continue;
        const dir = dirOf(unit, first);
        const bind = unit.binds.get(first) orelse continue;
        var one: [1]Node.Index = undefined;
        const nodes: []const Node.Index = switch (bind) {
            .node => |x| blk: {
                one[0] = x;
                break :blk &one;
            },
            .vector => |v| unit.vec_rows.items[v.first..][0..v.len],
            else => continue,
        };
        if (nodes.len == 0 or nodes[0] == .ground) continue;
        const disc = s.device.nodes.items(.discipline)[@backingInt(nodes[0])];
        const nat = try disciplineNatures(s, disc);
        if (nat.potential == nat.flow) continue;
        if (dir == .inout) {
            // At the port list's name, as the old report.
            const name = vir.string(nameOf(vir, first));
            const help = try std.fmt.allocPrint(s.arena, "declare `{s}` as `input` or `output`", .{name});
            try s.failRule(.{ .help = help }, .E0360, unit.file, p.toRef(), "`{s}` is an `inout` port of discipline `{s}`, which binds a {s} nature only", .{ name, s.zcu.intern_pool.stringToSlice(disc), if (nat.potential) "potential" else "flow" });
            continue;
        }
        if (nat.flow and (dir == .input or dir == .output)) {
            const flags = s.device.nodes.items(.flow_only);
            for (nodes) |n| if (n != .ground) {
                assert(@backingInt(n) < flags.len);
                flags[@backingInt(n)] = true;
            };
        }
    }
}

/// §1.3.4 whether discipline `disc` binds exactly one of potential and flow.
pub fn isSignalFlow(s: *Sema, disc: InternPool.String) Allocator.Error!bool {
    const nat = try disciplineNatures(s, disc);
    return nat.potential != nat.flow;
}

/// The name of the root's `input` port whose node is `n`, or null.
pub fn inputPortOf(s: *Sema, n: Node.Index) ?[]const u8 {
    if (n == .ground or @backingInt(n) >= s.device.num_ports) return null;
    const unit = &s.units.items[0];
    const vir = unit.vir;
    for (vir.body(unit.module.ports)) |p| {
        const first = portDecl(vir, p) orelse continue;
        const bind = unit.binds.get(first) orelse continue;
        if (bind != .node or bind.node != n) continue;
        if (dirOf(unit, first) == .input) return vir.string(nameOf(vir, first));
    }
    return null;
}

/// IEEE 1364-2005 §19.9 `unconnected_drive`: each child's `input` port its
/// instance leaves unconnected is held at potential 0 (`pull0`) or 1
/// (`pull1`) by a potential source, when its discipline binds a potential
/// (the old `applyUnconnectedDrive`). Runs before any analog block lowers.
/// ponytail: 1.0 stands in for §19.9's Pu1 strength (the old's choice).
pub fn pullDrives(s: *Sema) Allocator.Error!void {
    const zcu = s.zcu;
    for (s.units.items[1..]) |*unit| {
        const drive = unit.module.stamp.flags.drive;
        if (drive == .float) continue;
        const list = zcu.instances.items(.ports)[@backingInt(unit.instance)];
        for (zcu.ports.items(.formal)[list.start..][0..list.len], zcu.ports.items(.actual)[list.start..][0..list.len]) |formal, actual| {
            if (actual != .none) continue;
            const first = portDecl(unit.vir, formal) orelse continue;
            if (dirOf(unit, first) != .input) continue;
            const bind = unit.binds.get(first) orelse continue;
            if (bind != .node or bind.node == .ground) continue;
            const disc = s.device.nodes.items(.discipline)[@backingInt(bind.node)];
            const d = zcu.disciplines.get(disc) orelse continue;
            const dvir = zcu.fileVir(d.file);
            const binds_potential = for (dvir.list(Inst.DisciplineItem, payloadOf(dvir, Inst.Discipline, zcu.declRow(d).inst).items)) |it| {
                if (it.kind == .potential) break true;
            } else false;
            if (!binds_potential) continue;
            const b: Sema.Block = .{ .parent = null, .unit = unit };
            // The old `applyUnconnectedDrive`'s row points at the port's own
            // declaration (`site.main_tok`): no `<+` wrote this one.
            const row = try @import("contrib.zig").rowOf(s, &b, .{ .access = .potential, .branch = .unnamed, .hi = bind.node, .lo = .ground, .neg = false }, first.toRef());
            const c = s.device.contributions.get(@backingInt(row));
            const level: InternPool.Index = if (drive == .pull1) .one_real else .zero_real;
            try s.entry.append(s.arena, try s.air.addInst(s.gpa, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(c.resist), .rhs = .fromIntern(level) } } }));
            try s.entry.append(s.arena, try s.air.addInst(s.gpa, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(c.wrote), .rhs = .fromIntern(.one_real) } } }));
        }
    }
}

/// Appends a node row named `name` (or returns the row already named so).
pub fn internNode(s: *Sema, unit: *const Unit, name: []const u8, discipline: InternPool.String) Allocator.Error!Node.Index {
    const ip = &s.zcu.intern_pool;
    const key = try ip.getString(s.gpa, name);
    const gop = try s.node_rows.getOrPut(s.arena, key);
    if (gop.found_existing) {
        // A later declaration of the name may be the one that gives it a
        // discipline (a port whose net declaration AstGen did not chain).
        const disc = &s.device.nodes.items(.discipline)[@backingInt(gop.value_ptr.*)];
        if (disc.* == .empty) disc.* = discipline;
        return gop.value_ptr.*;
    }
    const row = try appendNode(s, name, .net, .none, discipline, rowInstance(unit.instance));
    gop.value_ptr.* = row;
    assert(@backingInt(row) + 1 == s.device.nodes.len);
    return row;
}

/// The one place a `device.nodes` row is created, fixing its kind and
/// spelling together: the caller owns identity (`node_rows` for a net,
/// `flow_rows` for a branch, `port_rows` for a port), and two distinct
/// unknowns may ask for one name (a net named `gnd`, §2.7, against the
/// reference node's own spelling in a generated `flow(a,gnd)`).
pub fn appendNode(s: *Sema, name: []const u8, kind: Node.Kind, of: Node.Index, discipline: InternPool.String, instance: Air.Device.Instance) Allocator.Error!Node.Index {
    const spelling = try uniqueSpelling(s, name);
    try s.spellings.put(s.arena, spelling, {});
    const row: Node.Index = @fromBackingInt(@intCast(s.device.nodes.len));
    try s.device.nodes.append(s.gpa, .{ .name = try s.zcu.intern_pool.getString(s.gpa, spelling), .kind = kind, .of = of, .discipline = discipline, .instance = instance });
    return row;
}

/// The folded `[msb:lsb]` any declaration of `first`'s name carries, or
/// null. §6.5.2.2: a port's type declaration and its direction declaration
/// may each carry a range, and once folded the two must agree (E0350).
pub fn vectorRange(s: *Sema, unit: *Unit, first: Inst.Index) Allocator.Error!?[2]i64 {
    const vir = unit.vir;
    var found: ?[2]i64 = null;
    var found_io = false;
    for ([_]Vir.Body{ unit.module.ports, unit.module.body }) |body| for (vir.body(body)) |i| {
        const tag = vir.instructions.items(.tag)[@backingInt(i)];
        if (tag != .net and tag != .io) continue;
        if (canonical(vir, i) != first) continue;
        const range = if (tag == .net) payloadOf(vir, Inst.Net, i).range else payloadOf(vir, Inst.Io, i).range;
        const insts = vir.body(range);
        if (insts.len == 0) continue;
        const bin = payloadOf(vir, Inst.Bin, insts[insts.len - 1]);
        var env = try decl.envOf(s, unit);
        defer env.deinit();
        env.shaping = 1; // §3.4 the range lays the nets out: a shape
        const msb = ((try env.ref(bin.lhs)) orelse return found).asIntExact() orelse return found;
        const lsb = ((try env.ref(bin.rhs)) orelse return found).asIntExact() orelse return found;
        if (s.zcu.instances.items(.parent)[@backingInt(unit.instance)] == .none) try @import("walk.zig").rootShapes(s, &env);
        if (found) |f| {
            if (f[0] == msb and f[1] == lsb) continue;
            // §6.5.2.2's own shape: a direction declaration's range against a
            // discipline declaration's. Two of the same kind (unreachable
            // for a port today: a second same-kind declaration is E0902
            // first) fall back to a plain pair.
            const is_io = tag == .io;
            if (is_io != found_io) {
                const dir_r: [2]i64 = if (found_io) f else .{ msb, lsb };
                const disc_r: [2]i64 = if (found_io) .{ msb, lsb } else f;
                try s.fail(.E0350, unit.file, headerPort(vir, unit.module.ports, first), "`{s}` is [{d}:{d}] where it is given a direction and [{d}:{d}] where it is given a discipline", .{ vir.string(nameOf(vir, first)), dir_r[0], dir_r[1], disc_r[0], disc_r[1] });
            } else {
                try s.fail(.E0350, unit.file, headerPort(vir, unit.module.ports, first), "`{s}`'s declarations disagree: [{d}:{d}] against [{d}:{d}]", .{ vir.string(nameOf(vir, first)), f[0], f[1], msb, lsb });
            }
        } else {
            found = .{ msb, lsb };
            found_io = tag == .io;
        }
    };
    return found;
}

/// IEEE 1364-2005 §5.2.1's `base +: width` (`down` false) or `base -: width`
/// (`down` true) on a net declared `[decl_[0]:decl_[1]]`: `+:` counts up
/// from `base`, `-:` down, and the part reads in the declaration's own
/// direction.
pub fn indexedRange(decl_: [2]i64, base: i64, width: i64, down: bool) [2]i64 {
    const lo_i = if (down) base -| (width - 1) else base;
    const hi_i = if (down) base else base +| (width - 1);
    return if (decl_[0] < decl_[1]) .{ lo_i, hi_i } else .{ hi_i, lo_i };
}

/// Whether `[r[0]:r[1]]` is a part of `[decl_[0]:decl_[1]]` (IEEE
/// 1364-2005 §5.2.1): both bounds lie within it, and the msb is on the
/// declared msb's side.
pub fn partOf(decl_: [2]i64, r: [2]i64) bool {
    const lo = @min(decl_[0], decl_[1]);
    const hi = @max(decl_[0], decl_[1]);
    const has = struct {
        fn f(l: i64, h: i64, v: i64) bool {
            return v >= l and v <= h;
        }
    }.f;
    return has(lo, hi, r[0]) and has(lo, hi, r[1]) and (r[0] == r[1] or (r[0] < r[1]) == (decl_[0] < decl_[1]));
}

// ---- private ----

/// Lowers `pot[row]` and `flow[row]` to discipline `disc`'s potential and
/// flow `abstol`s.
fn minInto(s: *Sema, disc: InternPool.String, row: usize, pot: []f64, flow: []f64) Allocator.Error!void {
    if (disc == .empty) return;
    const hier = @import("hier.zig");
    if (try hier.disciplineAttrOf(s, disc, 0, "abstol")) |c| pot[row] = @min(pot[row], c.asReal());
    if (try hier.disciplineAttrOf(s, disc, 1, "abstol")) |c| flow[row] = @min(flow[row], c.asReal());
}

/// Whether discipline `disc` binds a potential nature and/or a flow nature.
fn disciplineNatures(s: *Sema, disc: InternPool.String) Allocator.Error!struct { potential: bool, flow: bool } {
    if (disc == .empty) return .{ .potential = false, .flow = false };
    const zcu = s.zcu;
    const d = zcu.disciplines.get(disc) orelse return .{ .potential = false, .flow = false };
    const dvir = zcu.fileVir(d.file);
    var potential = false;
    var flow = false;
    for (dvir.list(Inst.DisciplineItem, payloadOf(dvir, Inst.Discipline, zcu.declRow(d).inst).items)) |it| switch (it.kind) {
        .potential => potential = true,
        .flow => flow = true,
        .domain, .potential_attr, .flow_attr, .attr => {},
    };
    return .{ .potential = potential, .flow = flow };
}

/// `name`, or the first `name#k` nobody has taken: `#` is not a §2.7
/// identifier character, so a suffixed name cannot collide with a written
/// one. The suffix falls on the later slot, so it depends only on creation
/// order, which is fixed (determinism is a test).
fn uniqueSpelling(s: *Sema, name: []const u8) Allocator.Error![]const u8 {
    if (!s.spellings.contains(name)) return name;
    var k: u32 = 1;
    while (true) : (k += 1) {
        const cand = try std.fmt.allocPrint(s.arena, "{s}#{d}", .{ name, k });
        if (!s.spellings.contains(cand)) return cand;
    }
}

/// The direction a declaration of `first`'s name gives, or `.none`.
pub fn dirOf(unit: *const Unit, first: Inst.Index) Inst.Direction {
    const vir = unit.vir;
    for ([_]Vir.Body{ unit.module.ports, unit.module.body }) |body| for (vir.body(body)) |i| {
        if (vir.instructions.items(.tag)[@backingInt(i)] != .io or canonical(vir, i) != first) continue;
        const d = payloadOf(vir, Inst.Io, i).flags.dir;
        if (d != .none) return d;
    };
    return .none;
}

/// Annex E.3.2.1 a shipped primitive's port under its instance's
/// `port_discipline` attribute (a string naming a discipline; elaboration
/// judged it, E0358): that discipline. Null for any other net.
fn portDisciplineAttr(s: *Sema, unit: *const Unit, first: Inst.Index) Allocator.Error!?InternPool.String {
    const zcu = s.zcu;
    const k = @backingInt(unit.instance);
    if (!zcu.isBuiltin(zcu.instances.items(.module)[k])) return null;
    if (unit.vir.instructions.items(.tag)[@backingInt(first)] != .io) return null;
    const parent = zcu.instances.items(.parent)[k];
    if (parent == .none) return null;
    const src = zcu.instances.items(.src)[k].toIndex() orelse return null;
    const pfile = (decl.unitOf(s, parent) orelse return null).file;
    const pvir = zcu.fileVir(pfile);
    if (pvir.instructions.items(.tag)[@backingInt(src)] != .instance) return null;
    for (pvir.list(Inst.Attr, payloadOf(pvir, Inst.Instance, src).attrs)) |a| {
        if (!std.mem.eql(u8, pvir.string(a.name), "port_discipline") or a.value.len == 0) continue;
        var env: eval.Env = try .init(s.gpa, s.arena, &zcu.intern_pool, pvir, &.{});
        defer env.deinit();
        const c = (try env.body(a.value)) orelse continue;
        if (c == .str and zcu.disciplines.contains(try zcu.intern_pool.getString(s.gpa, c.str))) return try zcu.intern_pool.getString(s.gpa, c.str);
    }
    return null;
}

/// §10.2 the `default_discipline` in force at any declaration of `first`'s
/// name: one qualified by the declaration's net type (`wire` when none is
/// written by any declaration of the name), else the unqualified one.
fn defaultOf(unit: *const Unit, first: Inst.Index) ?Vir.String {
    const vir = unit.vir;
    const tags = vir.instructions.items(.tag);
    // `inout q; tri q;`: the net type is the declaration that writes one.
    var net: Inst.NetKind = .none;
    var defaults: ?Vir.List(Inst.Default) = null;
    for ([_]Vir.Body{ unit.module.ports, unit.module.body }) |body| for (vir.body(body)) |i| {
        if (canonical(vir, i) != first) continue;
        const kind: Inst.NetKind, const stamps = switch (tags[@backingInt(i)]) {
            .net => .{ payloadOf(vir, Inst.Net, i).flags.net, payloadOf(vir, Inst.Net, i).defaults },
            .io => .{ payloadOf(vir, Inst.Io, i).flags.net, payloadOf(vir, Inst.Io, i).defaults },
            else => continue, // else: only a net or a direction carries the stamps
        };
        if (defaults == null) defaults = stamps;
        if (net == .none and kind != .none) net = kind;
    };
    const want = std.meta.stringToEnum(@FieldType(@FieldType(Inst.Default, "flags"), "qualifier"), if (net == .none) "wire" else @tagName(net));
    var fallback: ?Vir.String = null;
    for (vir.list(Inst.Default, defaults orelse return null)) |x| {
        if (x.flags.qualified and want != null and x.flags.qualifier == want.?) return x.discipline;
        if (!x.flags.qualified) fallback = x.discipline;
    }
    return fallback;
}

/// The discipline any declaration of `first`'s name in the module gives it.
/// The discipline the module itself gives `first`: declared, else the
/// `default_discipline` in force; `.empty` for none (no resolution read).
pub fn ownDiscipline(unit: *const Unit, first: Inst.Index) Vir.String {
    const d = disciplineOf(unit, first);
    if (d != .empty) return d;
    return defaultOf(unit, first) orelse .empty;
}

pub fn disciplineOf(unit: *const Unit, first: Inst.Index) Vir.String {
    const vir = unit.vir;
    const tags = vir.instructions.items(.tag);
    if (tags[@backingInt(first)] == .net) {
        const n = payloadOf(vir, Inst.Net, first);
        if (n.discipline != .empty) return n.discipline;
    }
    for (vir.body(unit.module.body)) |i| {
        if (canonical(vir, i) != first) continue;
        switch (tags[@backingInt(i)]) {
            .net => {
                const n = payloadOf(vir, Inst.Net, i);
                if (n.discipline != .empty) return n.discipline;
            },
            .io => {
                const io = payloadOf(vir, Inst.Io, i);
                if (io.discipline != .empty) return io.discipline;
            },
            else => {}, // else: only a net or a direction carries a discipline
        }
    }
    return .empty;
}

/// The `ground` declaration of `first`'s name (E0344's place), else `first`.
fn groundDecl(unit: *const Unit, first: Inst.Index) Inst.Index {
    const vir = unit.vir;
    for (vir.body(unit.module.body)) |i| {
        if (vir.instructions.items(.tag)[@backingInt(i)] != .net or canonical(vir, i) != first) continue;
        if (payloadOf(vir, Inst.Net, i).flags.net == .ground) return i;
    }
    return first;
}

/// §3.6.4 whether any declaration of `first`'s name is `ground`.
fn isGround(unit: *const Unit, first: Inst.Index) bool {
    const vir = unit.vir;
    for (vir.body(unit.module.body)) |i| {
        if (vir.instructions.items(.tag)[@backingInt(i)] != .net or canonical(vir, i) != first) continue;
        if (payloadOf(vir, Inst.Net, i).flags.net == .ground) return true;
    }
    return false;
}

/// One net or port: a row, or a §3.6.3 vector's rows msb first (`name[k]`).
/// §3.6.4 a `ground` net keeps its row, and its name reads the reference node.
fn declareNet(s: *Sema, unit: *Unit, first: Inst.Index) Allocator.Error!void {
    const vir = unit.vir;
    const name = try leafName(s, vir.string(nameOf(vir, first)));
    const disc = try netDiscipline(s, unit, first);
    if (try vectorRange(s, unit, first)) |r| {
        const at: u32 = @intCast(unit.vec_rows.items.len);
        const n: u32 = @intCast(@abs(r[0] - r[1]) + 1);
        for (0..n) |k| {
            const i: i64 = if (r[0] >= r[1]) r[0] - @as(i64, @intCast(k)) else r[0] + @as(i64, @intCast(k));
            try unit.vec_rows.append(s.arena, try internNode(s, unit, try std.fmt.allocPrint(s.arena, "{s}{s}[{d}]", .{ unit.prefix, name, i }), disc));
        }
        try unit.binds.put(s.arena, first, .{ .vector = .{ .first = at, .len = n, .msb = r[0], .lsb = r[1] } });
        return;
    }
    const row = try internNode(s, unit, try std.fmt.allocPrint(s.arena, "{s}{s}", .{ unit.prefix, name }), disc);
    try unit.binds.put(s.arena, first, .{ .node = if (isGround(unit, first)) .ground else row });
}

/// A declared net's name as the old flat names spell it (the old parser's
/// `internTok`, `node_ref.netKey`): only an escaped identifier can hold a
/// `.` or end in `]` here, and its `.` is no hierarchy separator, so it
/// becomes a space, and one ending in `]` keeps its `\` (no vector element).
fn leafName(s: *Sema, name: []const u8) Allocator.Error![]const u8 {
    assert(name.len != 0);
    const bracket = name[name.len - 1] == ']';
    if (!bracket and std.mem.findScalar(u8, name, '.') == null) return name;
    const out = try std.mem.concat(s.arena, u8, &.{ if (bracket) "\\" else "", name });
    std.mem.replaceScalar(u8, out, '.', ' ');
    assert(out.len >= name.len);
    return out;
}

/// Whether a `net` declares the name `first` (an `io`) names too.
fn hasNet(unit: *const Unit, first: Inst.Index) bool {
    const vir = unit.vir;
    for (vir.body(unit.module.body)) |i| {
        if (vir.instructions.items(.tag)[@backingInt(i)] == .net and canonical(vir, i) == first) return true;
    }
    return false;
}

test uniqueSpelling {
    // One `U` member per row: a taken spelling gets the first free `#k`.
    // Only `arena` and `spellings` matter here, so the rest of `Sema` is
    // its bare defaults (ported from `analog/node.zig`'s
    // `Lower.Harness`-backed version, which a module source no longer buys).
    const gpa = std.testing.allocator;
    var zcu: Zcu = try .init(gpa);
    defer zcu.deinit();
    var arena_state: std.heap.ArenaAllocator = .init(gpa);
    defer arena_state.deinit();
    var s: Sema = .{ .zcu = &zcu, .gpa = gpa, .arena = arena_state.allocator(), .config = .{} };
    try std.testing.expectEqualStrings("x", try uniqueSpelling(&s, "x"));
    try s.spellings.put(s.arena, "x", {});
    try std.testing.expectEqualStrings("x#1", try uniqueSpelling(&s, "x"));
    try s.spellings.put(s.arena, "x#1", {});
    try std.testing.expectEqualStrings("x#2", try uniqueSpelling(&s, "x"));
}

test indexedRange {
    // IEEE 1364-2005 §5.2.1: `base +: w` counts up from base and `base -: w`
    // down, and the part reads in the declaration's direction.
    const desc: [2]i64 = .{ 7, 0 };
    const asc: [2]i64 = .{ 0, 7 };
    const cases = [_]struct { decl: [2]i64, base: i64, width: i64, down: bool, want: [2]i64 }{
        .{ .decl = desc, .base = 3, .width = 2, .down = false, .want = .{ 4, 3 } },
        .{ .decl = desc, .base = 3, .width = 2, .down = true, .want = .{ 3, 2 } },
        .{ .decl = asc, .base = 3, .width = 2, .down = false, .want = .{ 3, 4 } },
        .{ .decl = asc, .base = 3, .width = 2, .down = true, .want = .{ 2, 3 } },
        .{ .decl = desc, .base = 5, .width = 1, .down = false, .want = .{ 5, 5 } },
    };
    for (cases) |c| try std.testing.expectEqual(c.want, indexedRange(c.decl, c.base, c.width, c.down));
    // Saturated rather than overflowed, and then no part of anything.
    const far = indexedRange(desc, std.math.maxInt(i64), 2, false);
    try std.testing.expectEqual(std.math.maxInt(i64), far[0]);
    try std.testing.expect(!partOf(desc, far));
}

test partOf {
    const desc: [2]i64 = .{ 7, 0 };
    try std.testing.expect(partOf(desc, .{ 4, 3 }));
    try std.testing.expect(partOf(desc, .{ 5, 5 }));
    try std.testing.expect(partOf(desc, .{ 7, 0 }));
    // The msb on the declared lsb's side.
    try std.testing.expect(!partOf(desc, .{ 3, 4 }));
    try std.testing.expect(!partOf(desc, .{ 8, 7 }));
    try std.testing.expect(!partOf(desc, .{ 0, -1 }));
}

/// The module header's `port` that declaration `first` declares (E0350's place,
/// the old side's), else `first` itself.
fn headerPort(vir: *const Vir, header: Vir.Body, first: Inst.Index) Inst.Ref {
    for (vir.body(header)) |i| {
        if (vir.instructions.items(.tag)[@backingInt(i)] != .port) continue;
        if (decl.portDecl(vir, i) == first) return i.toRef();
    }
    return first.toRef();
}
