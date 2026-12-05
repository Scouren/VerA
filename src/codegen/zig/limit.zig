//! §4.5.15/§9.17.3 the host's half of `$limit` (`device.limit_sites`,
//! `device.limit_seed`, Sema's `limit.zig`) -> the device's `limit` (the
//! clamps in source order, each writing a corrected `x`), the
//! `limit_reads`/`limit_writes` masks and the cold-start `seed` (SPICE
//! `MODEINITJCT`), as the old `cg_limit.zig`/`cg_limit_seed.zig` render
//! them. `eval` renders the string form as its probe: the host clamps
//! before `eval`. An argument that is no constant is a slot `core` returns
//! (`k<slot>`), so `limit` runs `core` at `old` (ngspice takes every
//! limiter argument from the previous load, mos1load.c:351) and `seed` at
//! 0 V. A §9.17.1 `$discontinuity(-1)` is `limit`'s `converged` verdict,
//! read off the same `core` (`rj`).
//! Cites: VAMS-2023 §4.5.15, §9.17.1, §9.17.3; ngspice devsup.c, mos1load.c.
//!
//! Contents:
//! - `pub fn coreReals(dg: *const DeclGen) usize`
//! - `pub fn genCoreFields(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genReturn(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genEntries(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Air = @import("air");
const DeclGen = @import("DeclGen.zig");
const Real = @import("Function.zig").Real;
const Device = Air.Device;
const Node = Device.Node;
const LimitSite = Device.LimitSite;
const Ref = Air.Inst.Ref;

/// How many `F.zOf` fields `genCoreFields` adds to `Core`.
pub fn coreReals(dg: *const DeclGen) usize {
    var n: usize = 0;
    var it: Args = .{ .d = dg.device };
    while (it.next()) |r| n += @intFromBool(r.toIndex() != null);
    assert(n <= 4 * dg.device.limit_sites.len);
    return n;
}

/// `Core`'s fields `k<slot>` (each argument slot) and `rj` (the §9.17.1
/// reject flag, when the body can raise it).
pub fn genCoreFields(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void {
    var it: Args = .{ .d = dg.device };
    while (it.next()) |r| if (r.toIndex()) |i| try dg.print(w, " k{d}: F.zOf(S, 0x{f}),", .{ @backingInt(i), dg.live.mask(@backingInt(i)) });
    if (dg.device.kernel.reject_iteration != null) try dg.print(w, " rj: i64,", .{});
}

/// `core`'s `return` entries for `genCoreFields`' fields.
pub fn genReturn(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void {
    var it: Args = .{ .d = dg.device };
    while (it.next()) |r| if (r.toIndex()) |i| try dg.retSlot(w, " .k{0d} = s{0d},", .{@backingInt(i)}, i);
    if (dg.device.kernel.reject_iteration) |i| try dg.retSlot(w, " .rj = s{d},", .{@backingInt(i)}, i);
}

/// `limit`, `limit_reads`/`limit_writes` and `seed`, for a device with an
/// honoured site or a §9.17.1 `$discontinuity(-1)`; nothing otherwise.
pub fn genEntries(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void {
    const d = dg.device;
    const sites = d.limit_sites.slice();
    const rejects = d.kernel.reject_iteration != null;
    if (sites.len == 0 and !rejects) return;
    assert(dg.nU() >= 1);
    const core = rejects or usesCore(d, false);
    // What `limit` reads of `SimState`: `core`'s reads when it runs `core`.
    const sr: @import("contract").SimReads = if (core) dg.live.simReads(dg.air.*, dg.ip) else .{ .t = false, .dt = false, .iteration = false };
    try dg.print(w, "\n/// What `limit` reads of `SimState`.\npub const limit_sim_reads: contract.SimReads = .{{ .t = {}, .dt = {}, .iteration = {} }};\n", .{ sr.t, sr.dt, sr.iteration });
    var any_ok = false;
    for (sites.items(.alg)) |a| any_ok = any_ok or a == .pnjlim or a == .pnjlimds or a == .steplim;
    try dg.print(w, "\n/// §4.5.15 `$limit`: SPICE voltage limiting, applied by the host between\n/// the linear solve and the next `eval`, the clamps in source order, each\n/// reading the `x` the one before left; the arguments are `core`'s at `old`.\n", .{});
    if (rejects) try dg.print(w, "/// §9.17.1 `$discontinuity(-1)`: `converged` is false when the model,\n/// evaluated at `old`, requests that iterate be rejected.\n", .{});
    try dg.print(w, "pub fn limit(comptime {s}: type, {s}: *const Model, {s}: *const Instance, cur: [n_u]f64, {s}: [n_u]f64, {s}: contract.SimState) contract.LimitResult(n_u) {{\n", .{
        if (core) "S" else "_",
        if (core) "model" else "_",
        if (core) "inst" else "_",
        if (core or sites.len != 0) "old" else "_",
        if (core) "sim" else "_",
    });
    if (core) try dg.print(w, "    var ic = inst.*;\n    _ = &ic;\n    const m = run(S, &old, D.zProbe(S, &old), model, &ic, sim);\n", .{});
    try dg.print(w, "    {s} x = cur;\n", .{if (sites.len != 0) "var" else "const"});
    if (any_ok) try dg.print(w, "    var ok = true;\n", .{});
    try genSigns(dg, w);
    for (0..sites.len) |i| switch (sites.items(.emit)[i]) {
        .clamp => try genClamp(dg, w, sites.get(i)),
        .ladder => try genLadder(dg, w, sites.items(.trio)[i]),
        .rung => try genRung(dg, w, sites.items(.trio)[i]),
        .none => {},
    };
    try dg.print(w, "    return .{{ .x = x, .converged = {s}{s}{s} }};\n}}\n", .{
        if (any_ok) "ok" else "",
        if (any_ok and rejects) " and " else "",
        if (rejects) "m.rj == 0" else if (!any_ok) "true" else "",
    });
    try genMasks(dg, w, core);
    try genSeed(dg, w);
}

// ---- private ----

/// Walks every argument a site's clamp or seed reads, in row order: the
/// algorithm's `arity` arguments, the sign, the seed; `.none` skipped.
const Args = struct {
    d: *const Device,
    row: usize = 0,
    k: u32 = 0,

    fn next(it: *Args) ?Ref {
        const sites = it.d.limit_sites.slice();
        // Bound: each round advances `k`, and `row` every 4th.
        while (it.row < sites.len) {
            const row = it.row;
            const k = it.k;
            it.k += 1;
            if (it.k == 4) {
                it.k = 0;
                it.row += 1;
            }
            const r: Ref = switch (k) {
                0, 1 => if (k < sites.items(.alg)[row].arity()) sites.items(.argv)[row][k] else .none,
                2 => sites.items(.sign)[row],
                3 => sites.items(.seed)[row],
                else => unreachable, // `k` wraps at 4
            };
            if (r != .none) return r;
        }
        assert(it.k == 0);
        return null;
    }
};

/// Whether `limit` (`for_seed` false: a clamp's sign or arguments) or
/// `seed` (true: a seeded edge's value and sign) reads a slot of `core`.
fn usesCore(d: *const Device, for_seed: bool) bool {
    const sites = d.limit_sites.slice();
    if (!for_seed) {
        for (0..sites.len) |i| {
            if (sites.items(.sign)[i].toIndex() != null) return true;
            for (sites.items(.argv)[i][0..sites.items(.alg)[i].arity()]) |r| if (r.toIndex() != null) return true;
        }
        return false;
    }
    if (d.limit_seed) |steps| {
        for (steps) |st| {
            if (st.site == Device.SeedStep.root) continue;
            const r = sites.get(st.site);
            if (seedValue(r).toIndex() != null or r.sign.toIndex() != null) return true;
        }
        return false;
    }
    for (0..sites.len) |i| {
        const r = sites.get(i);
        if (r.alg != .pnjlim or r.argv[1] == .none) continue;
        if (r.argv[1].toIndex() != null or r.sign.toIndex() != null) return true;
    }
    return false;
}

/// A seeded edge's value: its seed argument, else its junction's vcrit.
fn seedValue(r: LimitSite) Ref {
    if (r.seed != .none) return r.seed;
    assert(r.alg.arity() == 2);
    return r.argv[1];
}

/// Writes argument `r`: a constant, or `core`'s slot (`m.k<slot>`).
fn arg(dg: *DeclGen, w: *std.Io.Writer, r: Ref) DeclGen.Error!void {
    assert(r != .none);
    if (r.toIndex()) |i| return dg.print(w, "m.k{d}.val()", .{@backingInt(i)});
    switch (dg.ip.indexToKey(r.toInterned().?)) {
        .float => |x| try dg.print(w, "{f}", .{Real{ .x = x }}),
        .int => |n| try dg.print(w, "{d}.0", .{n.storage.small}),
        else => return dg.fail("a `$limit` argument that is not a number", .{}), // else: Sema coerced every argument to real
    }
}

/// `x[u]` (or `old`, `cur`): the unknown's entry; ground reads 0.
fn at(dg: *DeclGen, w: *std.Io.Writer, arr: []const u8, u: Node.Index) DeclGen.Error!void {
    assert(u != .none);
    if (u == .ground) return dg.print(w, "0.0", .{});
    assert(@backingInt(u) < dg.nU());
    try dg.print(w, "{s}[{d}]", .{ arr, @backingInt(u) });
}

/// `arr[hi] - arr[lo]`, or `arr[hi]` when `lo` is ground.
fn probe(dg: *DeclGen, w: *std.Io.Writer, arr: []const u8, r: LimitSite) DeclGen.Error!void {
    assert(r.hi != .ground);
    try at(dg, w, arr, r.hi);
    if (r.lo == .ground) return;
    try dg.print(w, " - ", .{});
    try at(dg, w, arr, r.lo);
}

/// Can the device correct unknown `u`? Its own nets only (Sema's rule).
fn writable(dg: *const DeclGen, u: Node.Index) bool {
    if (u == .ground or u == .none) return false;
    assert(@backingInt(u) < dg.device.nodes.len);
    return @backingInt(u) >= dg.device.num_ports;
}

/// The name of sign `r`'s `const`: `zsg<slot>` or `zsgc<interned>`.
fn signName(dg: *DeclGen, w: *std.Io.Writer, r: Ref) DeclGen.Error!void {
    assert(r != .none);
    if (r.toIndex()) |i| return dg.print(w, "zsg{d}", .{@backingInt(i)});
    try dg.print(w, "zsgc{d}", .{@backingInt(r.toInterned().?)});
}

/// One `const zsg…: f64 = ±1.0` per distinct sign a rendered site reads.
fn genSigns(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void {
    const sites = dg.device.limit_sites.slice();
    var seen: std.ArrayList(Ref) = .empty;
    for (0..sites.len) |i| {
        const trio = sites.items(.trio)[i];
        const own = [3]u32{ @intCast(i), @intCast(i), @intCast(i) };
        const legs = switch (sites.items(.emit)[i]) {
            .clamp => own,
            .ladder, .rung => trio,
            .none => continue,
        };
        for (legs) |k| {
            const r = sites.items(.sign)[k];
            if (r == .none or std.mem.findScalar(Ref, seen.items, r) != null) continue;
            try seen.append(dg.arena, r);
            try dg.print(w, "    const ", .{});
            try signName(dg, w, r);
            try dg.print(w, ": f64 = if (", .{});
            try arg(dg, w, r);
            try dg.print(w, " < 0) -1.0 else 1.0;\n", .{});
        }
    }
    assert(seen.items.len <= 3 * sites.len);
}

/// One site's own clamp, its whole correction written to one net: the
/// second-named when the device's own, else the first.
fn genClamp(dg: *DeclGen, w: *std.Io.Writer, r: LimitSite) DeclGen.Error!void {
    assert(r.alg != .fetlimds and r.alg != .pnjlimds);
    assert(r.hi != .ground);
    const signed = r.sign != .none;
    try dg.print(w, "    {{ // $limit(V({s},{s}), \"{t}\")\n        const vn = ", .{ name(dg, r.hi), name(dg, r.lo), r.alg });
    try probe(dg, w, "x", r);
    try dg.print(w, ";\n        const vo = ", .{});
    try probe(dg, w, "old", r);
    try dg.print(w, ";\n", .{});
    if (signed) {
        // `limvds` frames on the old vds sign (mos1load's `vdsold >= 0`).
        try dg.print(w, "        const sg: f64 = {s}", .{if (r.alg == .limvds) "if (vo < 0) -1.0 else if (vo > 0) 1.0 else " else ""});
        try signName(dg, w, r.sign);
        try dg.print(w, ";\n", .{});
    }
    const pre = if (signed) "sg * " else "";
    try dg.print(w, "        const vl = {s}K.limit.z{s}({s}vn, {s}vo", .{
        pre,
        switch (r.alg) {
            .pnjlim => @as([]const u8, "Pnjlim"),
            .fetlim => "Fetlim",
            .limvds => "Limvds",
            .steplim => "Steplim",
            .fetlimds, .pnjlimds => unreachable, // a ladder or rung renders these
        },
        pre,
        pre,
    });
    for (r.argv[0..r.alg.arity()]) |v| {
        try dg.print(w, ", ", .{});
        try arg(dg, w, v);
    }
    try dg.print(w, ");\n", .{});
    if (writable(dg, r.lo)) {
        try dg.print(w, "        x[{d}] -= vl - vn;\n", .{@backingInt(r.lo)});
    } else try dg.print(w, "        x[{d}] += vl - vn;\n", .{@backingInt(r.hi)});
    // ngspice's `icheck`: pnjlim (and B4SOIlimit) report a clamp.
    if (r.alg == .pnjlim or r.alg == .steplim) try dg.print(w, "        if (vl != vn) ok = false;\n", .{});
    try dg.print(w, "    }}\n", .{});
}

/// `const name: f64 = ±1` from a sign, 1 when unsigned.
fn genSgt(dg: *DeclGen, w: *std.Io.Writer, r: Ref) DeclGen.Error!void {
    try dg.print(w, "        const sgt: f64 = ", .{});
    if (r == .none) try dg.print(w, "1.0", .{}) else try signName(dg, w, r);
    try dg.print(w, ";\n", .{});
}

/// ngspice's MOS gate ladder (mos1load.c:351-373): by the old vds sign,
/// fetlim the controlling gate leg, limvds the channel, derive the other.
fn genLadder(dg: *DeclGen, w: *std.Io.Writer, trio: [3]u32) DeclGen.Error!void {
    const sites = dg.device.limit_sites.slice();
    const gs = sites.get(trio[0]);
    const gd = sites.get(trio[1]);
    const ds = sites.get(trio[2]);
    assert(gs.hi == gd.hi and ds.hi == gd.lo and ds.lo == gs.lo);
    assert(gs.alg == .fetlimds and gd.alg == .fetlimds and ds.alg == .limvds);
    const nd = @backingInt(gd.lo);
    const ns = @backingInt(gs.lo);
    try dg.print(w, "    {{ // \"fetlimds\" mode ladder (ngspice mos1load.c)\n        const vdso = old[{d}] - old[{d}];\n", .{ nd, ns });
    try genSgt(dg, w, ds.sign);
    try dg.print(w, "        if (sgt * vdso >= 0.0) {{\n", .{});
    try genLeg(dg, w, gs, nd, ns, false);
    try dg.print(w, "        }} else {{\n", .{});
    try genLeg(dg, w, gd, nd, ns, true);
    try dg.print(w, "        }}\n    }}\n", .{});
}

/// One ladder arm (`cg_limit.emitLeg`).
fn genLeg(dg: *DeclGen, w: *std.Io.Writer, leg: LimitSite, nd: u32, ns: u32, inv: bool) DeclGen.Error!void {
    assert(leg.alg == .fetlimds);
    assert(writable(dg, leg.lo));
    const g = @backingInt(leg.hi);
    const nw = @backingInt(leg.lo);
    try dg.print(w, "            const vn = x[{0d}] - x[{1d}];\n            const vo = old[{0d}] - old[{1d}];\n", .{ g, nw });
    if (leg.sign == .none) {
        try dg.print(w, "            const vl = K.limit.zFetlim(vn, vo, ", .{});
    } else {
        try dg.print(w, "            const sg: f64 = ", .{});
        try signName(dg, w, leg.sign);
        try dg.print(w, ";\n            const vl = sg * K.limit.zFetlim(sg * vn, sg * vo, ", .{});
    }
    try arg(dg, w, leg.argv[0]);
    const neg: []const u8 = if (inv) "-" else "";
    try dg.print(w, ");\n            x[{d}] -= vl - vn;\n            const dn = x[{d}] - x[{d}];\n            const dl = {s}sgt * K.limit.zLimvds({s}sgt * dn, {s}sgt * vdso);\n", .{ nw, nd, ns, neg, neg, neg });
    if (inv) try dg.print(w, "            x[{d}] -= dl - dn;\n", .{ns}) else try dg.print(w, "            x[{d}] += dl - dn;\n", .{nd});
}

/// ngspice's MOS bulk rung (mos1load.c:376-384): by the limited vds sign,
/// pnjlim vbs or vbd from its raw value, and move only the bulk.
fn genRung(dg: *DeclGen, w: *std.Io.Writer, trio: [3]u32) DeclGen.Error!void {
    const sites = dg.device.limit_sites.slice();
    const bs = sites.get(trio[0]);
    const bd = sites.get(trio[1]);
    const ds = sites.get(trio[2]);
    assert(bs.hi == bd.hi and ds.hi == bd.lo and ds.lo == bs.lo);
    assert(bs.alg == .pnjlimds and bd.alg == .pnjlimds and ds.alg == .limvds);
    try dg.print(w, "    {{ // \"pnjlimds\" bulk rung (ngspice mos1load.c)\n", .{});
    try genSgt(dg, w, ds.sign);
    try dg.print(w, "        if (sgt * (x[{d}] - x[{d}]) >= 0.0) {{\n", .{ @backingInt(bd.lo), @backingInt(bs.lo) });
    try genJunction(dg, w, bs);
    try dg.print(w, "        }} else {{\n", .{});
    try genJunction(dg, w, bd);
    try dg.print(w, "        }}\n    }}\n", .{});
}

/// One rung arm (`cg_limit.emitJunction`).
fn genJunction(dg: *DeclGen, w: *std.Io.Writer, leg: LimitSite) DeclGen.Error!void {
    assert(leg.alg == .pnjlimds);
    assert(leg.hi != .ground and leg.lo != .ground);
    const b = @backingInt(leg.hi);
    const j = @backingInt(leg.lo);
    try dg.print(w, "            const vn = cur[{0d}] - cur[{1d}];\n            const vo = old[{0d}] - old[{1d}];\n", .{ b, j });
    if (leg.sign == .none) {
        try dg.print(w, "            const vl = K.limit.zPnjlim(vn, vo, ", .{});
    } else {
        try dg.print(w, "            const sg: f64 = ", .{});
        try signName(dg, w, leg.sign);
        try dg.print(w, ";\n            const vl = sg * K.limit.zPnjlim(sg * vn, sg * vo, ", .{});
    }
    try arg(dg, w, leg.argv[0]);
    try dg.print(w, ", ", .{});
    try arg(dg, w, leg.argv[1]);
    try dg.print(w, ");\n            x[{d}] = x[{d}] + vl;\n            if (vl != vn) ok = false;\n", .{ b, j });
}

/// `limit_reads`/`limit_writes` (`cg_limit.liveSets`): every unknown read
/// when `limit` runs `core`, else the probes; the nets a clamp or `seed`
/// stores; `writes ⊆ reads`.
fn genMasks(dg: *DeclGen, w: *std.Io.Writer, core: bool) DeclGen.Error!void {
    const d = dg.device;
    const sites = d.limit_sites.slice();
    const n = dg.nU();
    const words = (@max(64, n) + 63) / 64;
    const reads = try dg.arena.alloc(u64, words);
    const writes = try dg.arena.alloc(u64, words);
    @memset(reads, 0);
    @memset(writes, 0);
    if (core) {
        if (words == 1) reads[0] = std.math.maxInt(u64) else for (0..n) |u| put(reads, @fromBackingInt(@intCast(u)));
    }
    for (0..sites.len) |i| {
        const r = sites.get(i);
        switch (r.emit) {
            .ladder => {
                const gs = sites.get(r.trio[0]);
                const gd = sites.get(r.trio[1]);
                for ([_]Node.Index{ gs.hi, gs.lo, gd.lo }) |u| put(reads, u);
                put(writes, gs.lo);
                put(writes, gd.lo);
            },
            .rung => {
                const bs = sites.get(r.trio[0]);
                for ([_]Node.Index{ bs.hi, bs.lo, sites.get(r.trio[1]).lo }) |u| put(reads, u);
                put(writes, bs.hi);
            },
            .clamp => {
                put(reads, r.hi);
                put(reads, r.lo);
                put(writes, if (writable(dg, r.lo)) r.lo else r.hi);
            },
            .none => {},
        }
    }
    if (d.limit_seed) |steps| {
        for (steps) |st| put(writes, st.node);
    } else for (0..sites.len) |i| {
        const r = sites.get(i);
        if (r.alg != .pnjlim or r.argv[1] == .none) continue;
        put(writes, if (writable(dg, r.lo)) r.lo else r.hi);
    }
    for (reads, writes) |*rd, wr| rd.* |= wr;
    // `contract.Mask`: `deriv_reads`' type.
    const ty = @max(64, n);
    try dg.print(w, "\n/// The unknowns `limit` and `seed` load (`limit_reads`) and can store\n/// (`limit_writes`); both supersets.\npub const limit_reads: u{d} = 0x", .{ty});
    try hex(dg, w, reads);
    try dg.print(w, ";\npub const limit_writes: u{d} = 0x", .{ty});
    try hex(dg, w, writes);
    try dg.print(w, ";\n", .{});
}

/// Sets unknown `u`'s bit; ground sets none.
fn put(m: []u64, u: Node.Index) void {
    if (u == .ground) return;
    assert(u != .none);
    const b = @backingInt(u);
    assert(b / 64 < m.len);
    m[b / 64] |= @as(u64, 1) << @intCast(b % 64);
}

/// `m` as one hex literal, most significant word first.
fn hex(dg: *DeclGen, w: *std.Io.Writer, m: []const u64) DeclGen.Error!void {
    assert(m.len >= 1);
    var k = m.len;
    while (k > 0) {
        k -= 1;
        try dg.print(w, "{x:0>16}", .{m[k]});
    }
}

/// `seed` (`cg_limit_seed.zig`): the tree's node values from a root at
/// 0 V, or each pnjlim junction at its vcrit; nothing when neither seeds.
fn genSeed(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void {
    try refuseMovingSeed(dg);
    const d = dg.device;
    const sites = d.limit_sites.slice();
    var any = false;
    if (d.limit_seed) |steps| {
        any = steps.len != 0;
    } else for (0..sites.len) |i| {
        any = any or (sites.items(.alg)[i] == .pnjlim and sites.items(.argv)[i][1] != .none);
    }
    if (!any) return;
    const core = usesCore(d, true);
    try dg.print(w, "\n/// SPICE `MODEINITJCT`: the limited image a solve starts from.\npub fn seed(comptime {0s}: type, {1s}: *const Model, {2s}: *const Instance, {3s}: contract.SimState) [n_u]?f64 {{\n", .{
        if (core) "S" else "_",
        if (core) "model" else "_",
        if (core) "inst" else "_",
        if (core) "sim" else "_",
    });
    if (core) try dg.print(w, "    const xr: [n_u]f64 = @splat(0.0);\n    var ic = inst.*;\n    _ = &ic;\n    const m = run(S, &xr, D.zProbe(S, &xr), model, &ic, sim);\n", .{});
    try dg.print(w, "    var s: [n_u]?f64 = @splat(null);\n", .{});
    if (d.limit_seed) |steps| {
        for (steps) |st| {
            assert(st.node != .ground);
            const u = @backingInt(st.node);
            if (st.site == Device.SeedStep.root) {
                try dg.print(w, "    s[{d}] = 0.0; // root\n", .{u});
                continue;
            }
            const r = sites.get(st.site);
            assert(st.node == r.hi or st.node == r.lo);
            try dg.print(w, "    s[{d}] = ", .{u});
            if (st.from == .ground) try dg.print(w, "0.0", .{}) else try dg.print(w, "s[{d}].?", .{@backingInt(st.from)});
            try dg.print(w, " {s} ", .{if (st.node == r.hi) "+" else "-"});
            if (r.sign != .none) {
                try dg.print(w, "@as(f64, if (", .{});
                try arg(dg, w, r.sign);
                try dg.print(w, " < 0) -1.0 else 1.0) * ", .{});
            }
            try dg.print(w, "(", .{});
            try arg(dg, w, seedValue(r));
            try dg.print(w, ");\n", .{});
        }
    } else for (0..sites.len) |i| {
        const r = sites.get(i);
        if (r.alg != .pnjlim or r.argv[1] == .none) continue;
        const on_lo = writable(dg, r.lo);
        try dg.print(w, "    s[{d}] = ", .{@backingInt(if (on_lo) r.lo else r.hi)});
        if (r.sign != .none) {
            try dg.print(w, "if (", .{});
            try arg(dg, w, r.sign);
            try dg.print(w, " < 0) {s}", .{if (on_lo) "" else "-"});
            try arg(dg, w, r.argv[1]);
            try dg.print(w, " else {s}", .{if (on_lo) "-" else ""});
            try arg(dg, w, r.argv[1]);
        } else {
            try dg.print(w, "{s}", .{if (on_lo) "-" else ""});
            try arg(dg, w, r.argv[1]);
        }
        try dg.print(w, ";\n", .{});
    }
    try dg.print(w, "    return s;\n}}\n", .{});
}

/// §9.17.3 `seed` runs before any solve, so a seed that moves with the
/// solution has no value there: E0527 at its call (the old `cg_limit.emit`'s
/// `xDep`). "Moves" is `Air.Setup.dataInvariance` over the value assigned to
/// the seed's slot: by its reaching definitions, as the old SSA's `xDep`, so
/// a scratch slot written with a solution-dependent value only later does
/// not move it (ESPice bsim3.va's `t0`); a probe read through a condition
/// carries no Jacobian lane (`Liveness` would miss `(V(a) > 0.3) ? 0.6 :
/// 0.0`) but is not invariant.
fn refuseMovingSeed(dg: *DeclGen) DeclGen.Error!void {
    const seeds = dg.device.limit_sites.items(.seed);
    const any = for (seeds) |r| {
        if (r.toIndex() != null) break true;
    } else false;
    if (!any) return;
    var inv = try Air.Setup.dataInvariance(dg.gpa, dg.air.*, dg.ip, &@import("sema").call_facts.table);
    defer inv.deinit(dg.gpa);
    const tags = dg.air.instructions.items(.tag);
    const datas = dg.air.instructions.items(.data);
    for (seeds) |r| {
        const slot = r.toIndex() orelse continue;
        for (tags, datas) |t, d| {
            // An element write to the seed's array may write the seed.
            const rhs: Ref = switch (t) {
                .assign => if (d.bin_op.lhs != r) continue else d.bin_op.rhs,
                .eassign => blk: {
                    const x = dg.air.extraData(Air.ElemAssign, d.pl_op.payload).data;
                    if (@backingInt(slot) < @backingInt(x.base) or @backingInt(slot) >= @backingInt(x.base) + Air.arraySlots(x.count)) continue;
                    if (d.pl_op.operand.toIndex()) |k| if (!inv.invariant.isSet(@backingInt(k))) return dg.failCode(.E0527, slot, "", .{});
                    break :blk x.value;
                },
                else => continue, // else: no other tag writes a slot
            };
            const v = rhs.toIndex() orelse continue; // a constant does not move
            if (!inv.invariant.isSet(@backingInt(v))) return dg.failCode(.E0527, slot, "", .{});
        }
    }
}

/// Unknown `u`'s name for a comment; `0` for ground.
fn name(dg: *const DeclGen, u: Node.Index) []const u8 {
    if (u == .ground) return "0";
    return dg.u_names[@backingInt(u)];
}
