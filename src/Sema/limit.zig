//! §4.5.15/§9.17.3 the string form of `$limit` (`$limit(V(a,b), "pnjlim",
//! vt, vcrit[, sign[, seed]])`) -> `device.limit_sites`, the sites the
//! device's `limit` clamps, and `device.limit_seed`, the cold-start tree
//! (the old `codegen/plan/limit.zig`). A site this device does not honour
//! returns its probe, which §9.17.3 permits ("the simulator may choose to
//! ignore the limiting request"): one under a condition (the clamp list has
//! no control flow), on no §4.4 potential of nets, naming no algorithm VerA
//! implements, with a string or the wrong count of arguments, across two
//! §6.5 ports (the host masks port writes: nothing private to correct), or
//! a `fetlimds`/`pnjlimds` leg no mode ladder or bulk rung completes.
//! Cites: VAMS-2023 §4.5.15, §9.17.3; ngspice mos1load.c:351-408.
//!
//! Contents:
//! - `pub fn site(s: *Sema, b: *Block, acall: access.AccessCall, args: []const Inst.Ref, vals: []const Ref, src: Inst.Ref) Allocator.Error!void`
//! - `pub fn finish(s: *Sema) Allocator.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const decl = @import("decl.zig");
const access = @import("access.zig");
const Device = Air.Device;
const Node = Device.Node;
const LimitSite = Device.LimitSite;
const Alg = LimitSite.Alg;
const SeedStep = Device.SeedStep;
const Inst = vams.Vir.Inst;
const Block = Sema.Block;
const Ref = Air.Inst.Ref;

/// Records the `$limit` call whose lowered arguments are `vals` (`args` as
/// written) when it can be honoured on its own: each numeric argument that
/// is no constant is assigned to a fresh slot beside the call, which `limit`
/// reads off `core` at the previous iterate. Whether a ladder or rung
/// completes it is `finish`'s question.
pub fn site(s: *Sema, b: *Block, acall: access.AccessCall, args: []const Inst.Ref, vals: []const Ref, src: Inst.Ref) Allocator.Error!void {
    assert(args.len == vals.len);
    assert(args.len >= 1);
    // A guard the clamp list cannot re-evaluate at the unlimited point.
    if (b.conditional != 0 or b.function != null or b.loop != null) return;
    if (args.len < 2 or args[1] == .none) return;
    const c = (try decl.foldRef(s, b.unit, args[1])) orelse return;
    if (c != .str) return;
    const alg = std.meta.stringToEnum(Alg, c.str) orelse return;
    for (acall.args) |a| if (access.isPortBranch(b.unit, a)) return;
    const t = (try access.target(s, b, acall.name, acall.args, src)) orelse return;
    if (t.access != .potential) return;
    const hi, const lo = if (t.neg) .{ t.lo, t.hi } else .{ t.hi, t.lo };
    // §5.4.2 a flow unknown is an ampere; these are voltage clamps.
    for ([_]Node.Index{ hi, lo }) |u| if (u != .ground and s.device.nodes.items(.kind)[@backingInt(u)] != .net) return;
    if (hi == .ground) return;
    const n = alg.arity();
    if (vals.len < 2 + n or vals.len > 4 + n) return;
    var row: LimitSite = .{ .alg = alg, .hi = hi, .lo = lo, .argv = @splat(.none), .sign = .none, .seed = .none, .emit = .clamp, .trio = @splat(0) };
    for (2..vals.len) |k| {
        // An empty optional argument is absent (`limit`'s unsigned frame).
        if (k >= 2 + n and args[k] == .none) continue;
        const v = try slotted(s, b, vals[k]);
        if (k < 2 + n) row.argv[k - 2] = v else if (k == 2 + n) row.sign = v else row.seed = v;
    }
    const before = s.device.limit_sites.len;
    try s.device.limit_sites.append(s.gpa, row);
    assert(s.device.limit_sites.len == before + 1);
}

/// Drops the sites that cannot be honoured with the others in hand (both
/// nets ports; a leg no ladder or rung completes), says what each kept one
/// renders, and plans the seed tree. Runs once, after the body is lowered.
pub fn finish(s: *Sema) Allocator.Error!void {
    const d = &s.device;
    if (d.limit_sites.len == 0) return;
    assert(d.limit_seed == null);
    var rows: std.ArrayList(LimitSite) = .empty;
    for (0..d.limit_sites.len) |i| {
        const r = d.limit_sites.get(i);
        if (r.alg != .pnjlimds and !writable(d, r.hi) and !writable(d, r.lo)) continue;
        try rows.append(s.arena, r);
    }
    // Validity is symmetric (both legs check both `lo`s), so dropping the
    // dangling legs never invalidates a surviving one.
    var keep: std.ArrayList(LimitSite) = .empty;
    for (rows.items, 0..) |r, i| {
        const ok = switch (r.alg) {
            .fetlimds => ladderOf(d, rows.items, i) != null,
            .pnjlimds => rungOf(rows.items, i) != null,
            .pnjlim, .fetlim, .limvds, .steplim => true,
        };
        if (ok) try keep.append(s.arena, r);
    }
    const all = keep.items;
    for (all, 0..) |*r, i| switch (r.alg) {
        .fetlimds, .pnjlimds => {
            r.trio = if (r.alg == .fetlimds) ladderOf(d, all, i).? else rungOf(all, i).?;
            r.emit = if (i != @min(r.trio[0], r.trio[1])) .none else if (r.alg == .fetlimds) .ladder else .rung;
        },
        .limvds => r.emit = if (claimed(d, all, i)) .none else .clamp,
        .pnjlim, .fetlim, .steplim => r.emit = .clamp,
    };
    d.limit_sites.shrinkRetainingCapacity(0);
    for (all) |r| try d.limit_sites.append(s.gpa, r);
    assert(d.limit_sites.len == all.len);
    try planSeed(s, all);
}

// ---- private ----

/// `v` as `limit` reads it: a constant as it is, else a slot assigned `v`.
fn slotted(s: *Sema, b: *Block, v: Ref) Allocator.Error!Ref {
    if (v.toIndex() == null) return v;
    const slot = try decl.addAlloc(s, .real);
    _ = try s.addInst(b, .{ .tag = .assign, .data = .{ .bin_op = .{ .lhs = .fromIndex(slot), .rhs = v } } });
    assert(slot != v.toIndex().?);
    return .fromIndex(slot);
}

/// Can the device correct unknown `u`? Only its own nets: the host masks
/// writes to §6.5 ports, where a limiter would fight the sources.
fn writable(d: *const Device, u: Node.Index) bool {
    if (u == .ground or u == .none) return false;
    assert(@backingInt(u) < d.nodes.len);
    return @backingInt(u) >= d.num_ports;
}

/// The mode ladder `rows[i]` (a `fetlimds` leg) belongs to, as (vgs leg,
/// vgd leg, limvds): exactly two `fetlimds` legs share its gate, one
/// `limvds` spans their second nodes, both channel nodes the device's own.
fn ladderOf(d: *const Device, rows: []const LimitSite, i: usize) ?[3]u32 {
    assert(i < rows.len);
    const me = rows[i];
    assert(me.alg == .fetlimds);
    const partner = pair(rows, i) orelse return null;
    const other = rows[partner];
    if (!writable(d, me.lo) or !writable(d, other.lo)) return null;
    for (rows, 0..) |r, k| {
        if (r.alg != .limvds) continue;
        if (r.hi == me.lo and r.lo == other.lo) return .{ @intCast(partner), @intCast(i), @intCast(k) };
        if (r.hi == other.lo and r.lo == me.lo) return .{ @intCast(i), @intCast(partner), @intCast(k) };
    }
    return null;
}

/// The bulk rung `rows[i]` (a `pnjlimds` leg) belongs to, as (vbs leg,
/// vbd leg, limvds); null when any of its three nets is ground.
fn rungOf(rows: []const LimitSite, i: usize) ?[3]u32 {
    assert(i < rows.len);
    const me = rows[i];
    assert(me.alg == .pnjlimds);
    const partner = pair(rows, i) orelse return null;
    const other = rows[partner];
    if (me.lo == .ground or other.lo == .ground) return null;
    for (rows, 0..) |r, k| {
        if (r.alg != .limvds) continue;
        if (r.hi == me.lo and r.lo == other.lo) return .{ @intCast(partner), @intCast(i), @intCast(k) };
        if (r.hi == other.lo and r.lo == me.lo) return .{ @intCast(i), @intCast(partner), @intCast(k) };
    }
    return null;
}

/// The one other leg of `rows[i]`'s algorithm on its first-named node, or
/// null unless there are exactly two.
fn pair(rows: []const LimitSite, i: usize) ?usize {
    const me = rows[i];
    var partner: ?usize = null;
    var legs: u32 = 0;
    for (rows, 0..) |r, j| {
        if (r.alg != me.alg or r.hi != me.hi) continue;
        legs += 1;
        if (j != i) partner = j;
    }
    assert(legs >= 1);
    return if (legs == 2) partner else null;
}

/// Whether the `limvds` at `k` is the channel of a ladder, which then owns it.
fn claimed(d: *const Device, rows: []const LimitSite, k: usize) bool {
    assert(rows[k].alg == .limvds);
    for (rows, 0..) |r, i| {
        if (r.alg != .fetlimds) continue;
        const l = ladderOf(d, rows, i) orelse continue;
        if (l[2] == k) return true;
    }
    return false;
}

/// SPICE `MODEINITJCT` (mos1load.c:397-408) as a tree over the nets: the
/// edges are the sites carrying a seed and the pnjlim/pnjlimds legs at
/// their vcrit (a derived leg, the vgd or vbd one, is none). Two sites on
/// one net pair are one edge, an explicit seed beating a default; a second
/// explicit seed or an edge closing a loop is dropped. Each component's
/// root is ground if it holds it, else its lowest port, else its lowest
/// net, at 0 V.
fn planSeed(s: *Sema, rows: []const LimitSite) Allocator.Error!void {
    const d = &s.device;
    var tree_wanted = false;
    for (rows) |r| tree_wanted = tree_wanted or r.seed != .none or r.alg == .pnjlimds;
    if (!tree_wanted) return;
    var edges: std.ArrayList(u32) = .empty;
    for (rows, 0..) |r, i| {
        const derived = switch (r.alg) {
            .fetlimds, .pnjlimds => r.trio[1] == i,
            .pnjlim, .fetlim, .limvds, .steplim => false,
        };
        if (derived) continue;
        const explicit = r.seed != .none;
        if (!explicit and !((r.alg == .pnjlim or r.alg == .pnjlimds) and r.argv[1] != .none)) continue;
        const k = for (edges.items, 0..) |e, k| {
            const o = rows[e];
            if ((o.hi == r.hi and o.lo == r.lo) or (o.hi == r.lo and o.lo == r.hi)) break k;
        } else {
            try edges.append(s.arena, @intCast(i));
            continue;
        };
        if (explicit and rows[edges.items[k]].seed == .none) edges.items[k] = @intCast(i);
    }
    // Union-find over the nets plus ground (`n`).
    const n: u32 = @intCast(d.nodes.len);
    const up = try s.arena.alloc(u32, n + 1);
    for (up, 0..) |*p, i| p.* = @intCast(i);
    var tree: std.ArrayList(u32) = .empty;
    for (edges.items) |e| {
        const a = find(up, at(rows[e].hi, n));
        const c = find(up, at(rows[e].lo, n));
        if (a == c) continue;
        up[a] = c;
        try tree.append(s.arena, e);
    }
    var steps: std.ArrayList(SeedStep) = .empty;
    const placed = try s.arena.alloc(bool, n + 1);
    @memset(placed, false);
    for (tree.items) |e0| {
        if (placed[at(rows[e0].hi, n)]) continue;
        const comp = find(up, at(rows[e0].hi, n));
        var root: ?u32 = null;
        for (0..n + 1) |u| {
            if (find(up, @intCast(u)) != comp) continue;
            if (u == n) {
                root = n;
                break;
            }
            if (root == null or (u < d.num_ports and root.? >= d.num_ports)) root = @intCast(u);
        }
        const r0 = root.?; // `rows[e0].hi` is in the component
        placed[r0] = true;
        if (r0 != n) try steps.append(s.arena, .{ .node = @fromBackingInt(@intCast(r0)), .from = .ground, .site = SeedStep.root });
        // Bound: every round but the last places one of `n + 1` nodes.
        var grew = true;
        var rounds: u32 = 0;
        while (grew) : (rounds += 1) {
            assert(rounds <= n + 1);
            grew = false;
            for (tree.items) |e| {
                const hi = at(rows[e].hi, n);
                const lo = at(rows[e].lo, n);
                if (placed[hi] == placed[lo]) continue;
                const to = if (placed[hi]) lo else hi;
                const from = if (placed[hi]) hi else lo;
                placed[to] = true;
                grew = true;
                try steps.append(s.arena, .{ .node = @fromBackingInt(@intCast(to)), .from = if (from == n) .ground else @fromBackingInt(@intCast(from)), .site = e });
            }
        }
    }
    assert(steps.items.len <= n);
    d.limit_seed = try s.gpa.dupe(SeedStep, steps.items);
}

/// Node `u`'s union-find element: ground is `n`.
fn at(u: Node.Index, n: u32) u32 {
    assert(u != .none);
    if (u == .ground) return n;
    assert(@backingInt(u) < n);
    return @backingInt(u);
}

/// The root of `x`'s set; a parent chain visits each element at most once.
fn find(parent: []const u32, x0: u32) u32 {
    var x = x0;
    var hops: usize = 0;
    while (parent[x] != x) : (hops += 1) {
        assert(hops < parent.len);
        x = parent[x];
    }
    return x;
}

test rungOf {
    // b=0, si=1, di=2: V(b,si) and V(b,di) pnjlimds legs, limvds V(di,si).
    const leg = struct {
        fn f(alg: Alg, hi: u32, lo: Node.Index) LimitSite {
            return .{ .alg = alg, .hi = @fromBackingInt(@intCast(hi)), .lo = lo, .argv = @splat(.none), .sign = .none, .seed = .none, .emit = .clamp, .trio = @splat(0) };
        }
    }.f;
    var rows = [_]LimitSite{ leg(.pnjlimds, 0, @fromBackingInt(@intCast(1))), leg(.pnjlimds, 0, @fromBackingInt(@intCast(2))), leg(.limvds, 2, @fromBackingInt(@intCast(1))) };
    try std.testing.expectEqual([3]u32{ 0, 1, 2 }, rungOf(&rows, 0).?);
    try std.testing.expectEqual([3]u32{ 0, 1, 2 }, rungOf(&rows, 1).?);
    // A leg to ground completes no rung; a third leg on the bulk none.
    rows[1].lo = .ground;
    try std.testing.expectEqual(null, rungOf(&rows, 0));
    rows[1].lo = @fromBackingInt(@intCast(2));
    rows[2] = leg(.pnjlimds, 0, @fromBackingInt(@intCast(3)));
    try std.testing.expectEqual(null, pair(&rows, 0));
}
