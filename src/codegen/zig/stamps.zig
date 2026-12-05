//! The §5.6 stamp plan: `Air.Device`'s contributions, flow unknowns and
//! charge sites in, the residual's rows as an ordered list of stamps out
//! (each contribution added at hi and subtracted at lo, §1.3.1.2; a
//! potential source's branch relation `V(hi) - V(lo) - c`; a §5.4.2.1 flow
//! probe's short; a §5.6.6 implicit flow's `x[u] - Σ`; a §5.4.3 port
//! probe's mirror; a §5.6.1.3 switch branch's selected row; a §5.6.7
//! indirect row), the Jacobian pattern each row gains, and the reactive
//! rows as `q_stamps`. In the old device's order
//! (`src/codegen/device/codegen/stamps.zig`, `plan/qsite.zig`), so both sum
//! the same terms in the same order.
//! Cites: VAMS-2023 §1.3.1.2, §5.4.2.1, §5.4.3, §5.6, §5.6.1.2, §5.6.1.3,
//! §5.6.5, §5.6.6, §5.6.7.
//!
//! Contents:
//! - `pub const Term = union(enum)`, `pub const CollapsedSwitch = struct`, `pub const Stamp = struct` (`Op`), `pub const QStamp = struct`, `pub const Plan = struct`
//! - `pub fn unknowns(dg: *DeclGen) DeclGen.Error!void`
//! - `pub fn plan(dg: *DeclGen) DeclGen.Error!Plan`
//! - `pub const Retention`, `pub fn retention(dg: *const DeclGen, slot: Air.Inst.Index) DeclGen.Error!Retention`
//! - `pub fn partnerOf(d: *const Device, k: u32) ?Device.Contribution.Index`

const std = @import("std");
const assert = std.debug.assert;
const Air = @import("air");
const InternPool = @import("intern_pool");
const DeclGen = @import("DeclGen.zig");
const Liveness = @import("Liveness.zig");
const collapse = @import("collapse.zig");
const Device = Air.Device;
/// What a stamp writes into its row.
pub const Term = union(enum) {
    /// Contribution `k`'s resistive sum (`m.r<k>`), or 0 when it has none.
    resist: u32,
    /// Unknown `u`'s value and lane (`xs[u]`).
    x: u32,
    /// `V(hi) - V(lo)`, less contribution `k`'s resistive sum when set.
    branch: struct { hi: u32, lo: u32, k: u32 },
    /// `xs[u] - res[p]`: port `p`'s flow as KCL has summed it so far.
    port: struct { u: u32, p: u32 },
    /// §1.3.4.2 a flow-only signal-flow port's defining equation: `xs[u] - m.r<k>`.
    flow_eq: struct { u: u32, k: u32 },
    /// §5.6.1.3 a switch branch's row, picked per evaluation on `pot`'s
    /// retention flag: `V(hi) - V(lo) - r<pot>`, else `flow`'s `x[u] - r`
    /// (null or not retained: `x[u]`, the open circuit). `switch_row.zig`.
    @"switch": struct { pot: Device.Contribution.Index, flow: ?Device.Contribution.Index },
    /// §5.6.5 a collapsible zero-short switch branch: splits on `pot`'s
    /// retention flag, stamping ±I_b + branch row when short (unless
    /// `collapse_applied`) and `flow` directly into KCL when open.
    collapsed_switch: CollapsedSwitch,
};

/// Payload of `Term.collapsed_switch`.
pub const CollapsedSwitch = struct {
    hi: u32,
    lo: u32,
    u: u32,
    pot: Device.Contribution.Index,
    flow: ?Device.Contribution.Index,
};

/// §5.6.1.3 what is known before any evaluation of a retention flag's
/// value at the end of the main body.
pub const Retention = enum { on, off, runtime };

/// One residual stamp: `res[row] op term`, or `res[row] = term` (`set`).
pub const Stamp = struct {
    row: u32,
    op: Op,
    term: Term,

    /// `res[row] = res[row].add(term)`, `.sub(term)`, or `= term`.
    pub const Op = enum { add, sub, set };
};

/// Row `row` of the reactive residual gains `sign · q[site]`.
pub const QStamp = struct { row: u32, site: u32, sign: f64 };

/// The plan, in the arena.
pub const Plan = struct {
    stamps: []const Stamp,
    /// Per row, the unknowns `eval`'s row may depend on (`jac_pattern`):
    /// `mw` words a row, row `r` at `pattern[r * mw ..][0..mw]`.
    pattern: []const u64,
    /// Words per row mask (`Liveness.wordsOf(n_u)`).
    mw: u32,
    /// Sorted by (row, site), no repeated pair, no zero sign.
    q: []const QStamp,

    /// Row `r`'s mask.
    pub fn row(p: Plan, r: u32) Liveness.Mask {
        assert(r < p.pattern.len / p.mw);
        return .{ .words = p.pattern[r * p.mw ..][0..p.mw] };
    }
};

const none: u32 = std.math.maxInt(u32);

/// Fills `dg.u_names` and `dg.branch_u`: lowering mints a branch's flow
/// unknown only where the model probes its current (§5.4.2), so a
/// potential or §5.6.7 indirect source without one gets an unknown here,
/// appended after `nodes` in contribution order, spelled `flow(hi,lo)`
/// (`#k` added while the spelling is taken). A source whose unknown an
/// earlier source already drives gets its own: two sources in one branch
/// carry two currents (§5.6.7.1). The old codegen's `plan/names.zig`, so
/// `U` numbers the unknowns alike.
pub fn unknowns(dg: *DeclGen) DeclGen.Error!void {
    const d = dg.device;
    const a = dg.arena;
    var names: std.ArrayList([]const u8) = .empty;
    for (d.nodes.items(.name)) |n| try names.append(a, dg.ip.stringToSlice(n));
    dg.branch_u = try a.alloc(u32, d.contributions.len);
    @memset(dg.branch_u, none);
    for (d.contributions.items(.access), d.contributions.items(.kind), d.contributions.items(.flow), d.contributions.items(.hi), d.contributions.items(.lo), 0..) |access, kind, flow, hi, lo, k| {
        if (access != .potential and kind != .indirect) continue;
        var found: u32 = if (flow == .none) none else @backingInt(flow);
        if (found != none and std.mem.findScalar(u32, dg.branch_u[0..k], found) != null) found = none;
        if (found == none) {
            const base = try std.fmt.allocPrint(a, "flow({s},{s})", .{ name(dg, hi), name(dg, lo) });
            var spelled = base;
            // Each try is a distinct taken spelling, of finitely many.
            for (1..names.items.len + 2) |t| {
                const taken = for (names.items) |nm| {
                    if (std.mem.eql(u8, nm, spelled)) break true;
                } else false;
                if (!taken) break;
                spelled = try std.fmt.allocPrint(a, "{s}#{d}", .{ base, t });
            }
            found = @intCast(names.items.len);
            try names.append(a, spelled);
        }
        dg.branch_u[k] = found;
    }
    dg.u_names = names.items;
    // `contract.MaskOf(n_u)` is one `u<n_u>`, at most Zig's `u65535`.
    if (dg.u_names.len > Liveness.unknowns_max) return dg.fail("limit-unknowns: more than {d} unknowns (a contract mask is one u{d})", .{ Liveness.unknowns_max, Liveness.unknowns_max });
    assert(dg.u_names.len >= d.nodes.len);
}

fn name(dg: *DeclGen, n: Device.Node.Index) []const u8 {
    if (n == .ground) return "gnd";
    return dg.ip.stringToSlice(dg.device.nodes.items(.name)[@backingInt(n)]);
}

/// The stamp plan of `dg.device`, and `dg.switch_flag`: the retention
/// flags a §5.6.1.3 switch row selects on, which `core` returns.
pub fn plan(dg: *DeclGen) DeclGen.Error!Plan {
    const d = dg.device;
    const a = dg.arena;
    const n_u: u32 = @intCast(dg.u_names.len);
    var stamps: std.ArrayList(Stamp) = .empty;
    const mw = dg.live.mw;
    assert(mw == Liveness.wordsOf(n_u));
    const pattern: Pattern = .{ .words = try a.alloc(u64, n_u * mw), .mw = mw, .bit = try a.alloc(u64, mw) };
    @memset(pattern.words, 0);
    // Each contribution's charge row: its branch unknown, a merged flow's
    // the potential's (§5.6.1.3, `Role.merged`), `none` for a flow row.
    const flows = try a.alloc(u32, d.contributions.len);
    const roles = try a.alloc(Role, d.contributions.len);
    dg.switch_flag = try a.alloc(bool, d.contributions.len);
    @memset(dg.switch_flag, false);
    for (flows, roles, 0..) |*fl, *role, k| {
        role.* = try roleOf(dg, @intCast(k));
        fl.* = switch (role.*) {
            .flow => none,
            .merged => dg.branch_u[@backingInt(partnerOf(d, @intCast(k)).?)],
            .branch, .switched, .discarded, .indirect => dg.branch_u[k],
        };
        if (role.* == .switched) {
            dg.switch_flag[k] = true;
            const j = partnerOf(d, @intCast(k)) orelse continue;
            if (try retention(dg, d.contributions.items(.wrote)[@backingInt(j)]) == .runtime) dg.switch_flag[@backingInt(j)] = true;
        }
    }
    for (flows, roles, 0..) |fl, role, k| {
        const c = d.contributions.get(k);
        const hi = @backingInt(c.hi);
        const lo = @backingInt(c.lo);
        const m = dg.live.mask(@backingInt(c.resist)).words;
        switch (role) {
            // Consumed by its potential's switch row (`I_b - value`), whose
            // ±I_b is its KCL current; stamping it too would count it twice.
            .merged, .discarded => continue,
            .flow => {
                if (flowOnlyNet(d, c)) |n| {
                    // §1.3.4.2 a flow-only signal-flow port has no potential;
                    // its one unknown is its flow, so `I(out) <+ e` writes
                    // `xs[n] - c = 0` rather than a KCL injection.
                    const has_r = dg.live.assigned[@backingInt(c.resist)];
                    const has_q = dg.live.assigned[@backingInt(c.react)];
                    if (!has_r and !has_q) continue;
                    try add(a, &stamps, pattern, n, .set, .{ .flow_eq = .{ .u = n, .k = if (has_r) @intCast(k) else none } }, pattern.bitsOr(&.{n}, m));
                    continue;
                }
                if (!dg.live.assigned[@backingInt(c.resist)]) continue; // a zero half stamps nothing
                try add(a, &stamps, pattern, hi, .add, .{ .resist = @intCast(k) }, m);
                try add(a, &stamps, pattern, lo, .sub, .{ .resist = @intCast(k) }, m);
                if (freeOf(dg, flows, hi, lo)) |u| try add(a, &stamps, pattern, u, .sub, .{ .resist = @intCast(k) }, m);
                continue;
            },
            .branch, .switched, .indirect => {},
        }
        if (role == .switched and collapse.isCollapsible(dg, @intCast(k))) {
            const j = partnerOf(d, @intCast(k));
            // No partner: the flow unknown alone (`bits` reuses the scratch
            // row `bitsOr` writes, so an empty mask from it would alias).
            const kcl_mask = try a.dupe(u64, if (j) |f|
                pattern.bitsOr(&.{fl}, dg.live.mask(@backingInt(d.contributions.items(.resist)[@backingInt(f)])).words)
            else
                pattern.bits(&.{fl}));
            const gnd = @backingInt(Device.Node.Index.ground);
            if (hi != gnd) for (pattern.words[hi * mw ..][0..mw], kcl_mask) |*x, y| {
                x.* |= y;
            };
            if (lo != gnd) for (pattern.words[lo * mw ..][0..mw], kcl_mask) |*x, y| {
                x.* |= y;
            };
            const both = try a.dupe(u64, m);
            if (j) |f| for (both, dg.live.mask(@backingInt(d.contributions.items(.resist)[@backingInt(f)])).words) |*x, y| {
                x.* |= y;
            };
            try add(a, &stamps, pattern, fl, .set, .{ .collapsed_switch = .{ .hi = hi, .lo = lo, .u = fl, .pot = @fromBackingInt(@intCast(k)), .flow = j } }, pattern.bitsOr(&.{ fl, hi, lo }, both));
            continue;
        }
        try add(a, &stamps, pattern, hi, .add, .{ .x = fl }, pattern.bits(&.{fl}));
        try add(a, &stamps, pattern, lo, .sub, .{ .x = fl }, pattern.bits(&.{fl}));
        switch (role) {
            .branch => try add(a, &stamps, pattern, fl, .set, .{ .branch = .{ .hi = hi, .lo = lo, .k = @intCast(k) } }, pattern.bitsOr(&.{ hi, lo }, m)),
            // §5.6.7 "the source voltage needs to be adjusted so that the
            // given equation is satisfied": the row is `probe - eqn` alone.
            .indirect => {
                assert(dg.live.assigned[@backingInt(c.resist)]);
                try add(a, &stamps, pattern, fl, .set, .{ .resist = @intCast(k) }, m);
            },
            .switched => {
                const j = partnerOf(d, @intCast(k));
                // Every arm's columns: the row picks one per evaluation.
                const both = try a.dupe(u64, m);
                if (j) |f| for (both, dg.live.mask(@backingInt(d.contributions.items(.resist)[@backingInt(f)])).words) |*x, y| {
                    x.* |= y;
                };
                try add(a, &stamps, pattern, fl, .set, .{ .@"switch" = .{ .pot = @fromBackingInt(@intCast(k)), .flow = j } }, pattern.bitsOr(&.{ fl, hi, lo }, both));
            },
            .flow, .merged, .discarded => unreachable,
        }
    }
    // §5.4.2.1/§5.6.6 the flow unknowns no branch relation defines, in
    // unknown order: a sourced one closes `x[u] - Σ`, a probe is a short.
    for (d.flows.items(.unknown), d.flows.items(.hi), d.flows.items(.lo), d.flows.items(.kind)) |un, hi, lo, kind| {
        const u: u32 = @backingInt(un);
        if (kind != .branch or std.mem.findScalar(u32, flows, u) != null) continue;
        const ends = [2]u32{ @backingInt(hi), @backingInt(lo) };
        if (sourcedSignalFlow(dg, ends[0], ends[1])) continue;
        if (sourced(dg, ends[0], ends[1])) {
            try add(a, &stamps, pattern, u, .add, .{ .x = u }, pattern.bits(&.{u}));
        } else {
            try add(a, &stamps, pattern, ends[0], .add, .{ .x = u }, pattern.bits(&.{u}));
            try add(a, &stamps, pattern, ends[1], .sub, .{ .x = u }, pattern.bits(&.{u}));
            try add(a, &stamps, pattern, u, .set, .{ .branch = .{ .hi = ends[0], .lo = ends[1], .k = none } }, pattern.bits(&ends));
        }
    }
    // §5.4.3 a port probe reads the finished KCL row of its port.
    for (d.flows.items(.unknown), d.flows.items(.hi), d.flows.items(.kind)) |un, port, kind| {
        if (kind != .port) continue;
        const u: u32 = @backingInt(un);
        const p: u32 = @backingInt(port);
        try add(a, &stamps, pattern, u, .set, .{ .port = .{ .u = u, .p = p } }, pattern.bitsOr(&.{u}, try a.dupe(u64, pattern.words[p * mw ..][0..mw])));
    }
    return .{ .stamps = stamps.items, .pattern = pattern.words, .mw = mw, .q = try qPlan(dg, flows) };
}

/// §5.6.1.3 retention flag `slot`'s value at the end of the main body,
/// as far as the body's shape decides it: every path that reaches the end
/// last wrote one constant (an `alloc` starts at 0), else `runtime` (the
/// old side's `plan/topology.zig` `retention`, read off the folded
/// `wrote_val`, whose phi of equal constants folds too).
pub fn retention(dg: *const DeclGen, slot: Air.Inst.Index) DeclGen.Error!Retention {
    assert(@backingInt(slot) < dg.air.instructions.len);
    var exits: std.ArrayList(Exit) = .empty;
    // The body's end: where it falls through and where a `ret` leaves.
    try exits.append(dg.arena, .{ .block = none, .at = null });
    const fall = try walkFlag(dg, dg.air.mainBody(), slot, .off, &exits, 1);
    assert(exits.items.len == 1);
    const end = join(fall, exits.items[0].at) orelse .runtime;
    assert(end == .off or dg.live.assigned[@backingInt(slot)]);
    return end;
}

/// The §5.6.5 switch-branch partner of contribution `k`: the one direct
/// contribution of the other access over the same (hi, lo, branch), or
/// null. Sema keys rows on (access, branch, hi, lo), so there is at most one.
pub fn partnerOf(d: *const Device, k: u32) ?Device.Contribution.Index {
    assert(k < d.contributions.len);
    const c = d.contributions.get(k);
    if (c.kind != .direct) return null;
    for (d.contributions.items(.access), d.contributions.items(.kind), d.contributions.items(.hi), d.contributions.items(.lo), d.contributions.items(.branch), 0..) |acc, kind, h, l, br, j| {
        if (j == k or kind != .direct or acc == c.access) continue;
        if (h == c.hi and l == c.lo and br == c.branch) return @fromBackingInt(@intCast(j));
    }
    return null;
}

// ---- private ----

/// How `plan` stamps one contribution.
const Role = enum {
    /// ±value at hi and lo (§1.3.1.2).
    flow,
    /// §5.6 ±I_b and the branch relation, retained on every path.
    branch,
    /// §5.6.1.3 ±I_b and a row picked per evaluation (`Term.switch`).
    switched,
    /// A flow consumed by its potential's `switched` row.
    merged,
    /// A potential discarded on every path: no stamp (§5.6.1.3).
    discarded,
    /// §5.6.7 ±I_b and the row `probe - eqn`.
    indirect,
};

fn roleOf(dg: *const DeclGen, k: u32) DeclGen.Error!Role {
    const d = dg.device;
    const c = d.contributions.get(k);
    if (c.kind == .indirect) return .indirect;
    switch (c.access) {
        .potential => return switch (try retention(dg, c.wrote)) {
            .on => .branch,
            .off => .discarded,
            .runtime => .switched,
        },
        .flow => {
            const p = partnerOf(d, k) orelse return .flow;
            const pot = @backingInt(p);
            assert(d.contributions.items(.access)[pot] == .potential);
            return if (try retention(dg, d.contributions.items(.wrote)[pot]) == .runtime) .merged else .flow;
        },
    }
}

/// A `block` being walked and the flag's value on the paths that left it
/// by a `br` so far (null: none yet).
const Exit = struct { block: u32, at: ?Retention };

/// Two paths' flag values where they meet.
fn join(a: ?Retention, b: ?Retention) ?Retention {
    const x = a orelse return b;
    const y = b orelse return a;
    return if (x == y) x else .runtime;
}

/// The flag's value where `body` falls through, entered with `in` (null:
/// `body` does not fall through). A constant write decides it, paths join
/// at their `block` or `if`, and a loop that writes it leaves `runtime`.
/// `depth` is the nesting, below the instruction count since each body
/// nests in one.
fn walkFlag(dg: *const DeclGen, body: []const Air.Inst.Index, slot: Air.Inst.Index, in: ?Retention, exits: *std.ArrayList(Exit), depth: u32) DeclGen.Error!?Retention {
    assert(depth <= dg.air.instructions.len + 1);
    assert(exits.items.len >= 1 and exits.items.len <= depth);
    const tags = dg.air.instructions.items(.tag);
    const datas = dg.air.instructions.items(.data);
    var r = in;
    for (body) |inst| {
        if (r == null) break; // the rest of `body` is unreachable
        const i = @backingInt(inst);
        switch (tags[i]) {
            .assign => {
                if (datas[i].bin_op.lhs.toIndex() != slot) continue;
                const v = datas[i].bin_op.rhs.toInterned();
                r = if (v == InternPool.Index.one_real) .on else if (v == InternPool.Index.zero_real) .off else .runtime;
            },
            .block => {
                const x = dg.air.extraData(Air.Block, datas[i].ty_pl.payload);
                try exits.append(dg.arena, .{ .block = i, .at = null });
                const fall = try walkFlag(dg, dg.air.body(x.end, x.data.body_len), slot, r, exits, depth + 1);
                const e = exits.pop().?;
                assert(e.block == i);
                r = join(fall, e.at);
            },
            // `while (true)`: left only by a `br`, after any iteration.
            .loop => {
                const x = dg.air.extraData(Air.Block, datas[i].ty_pl.payload);
                const inner = dg.air.body(x.end, x.data.body_len);
                const entry: Retention = if (writes(dg, inner, slot, depth + 1)) .runtime else r.?;
                _ = try walkFlag(dg, inner, slot, entry, exits, depth + 1);
                r = null;
            },
            .cond_br => {
                const x = dg.air.extraData(Air.CondBr, datas[i].pl_op.payload);
                const then = try walkFlag(dg, dg.air.body(x.end, x.data.then_body_len), slot, r, exits, depth + 1);
                const els = try walkFlag(dg, dg.air.body(x.end + x.data.then_body_len, x.data.else_body_len), slot, r, exits, depth + 1);
                r = join(then, els);
            },
            .br => {
                const target = @backingInt(datas[i].br.block_inst);
                var k = exits.items.len;
                // A `br` leaves an enclosing block: one of `exits`.
                while (k > 0) {
                    k -= 1;
                    if (exits.items[k].block == target) break;
                } else unreachable;
                exits.items[k].at = join(exits.items[k].at, r);
                r = null;
            },
            .ret => {
                exits.items[0].at = join(exits.items[0].at, r);
                r = null;
            },
            .repeat => r = null,
            else => {}, // else: no nested body, no write of a slot, falls through
        }
    }
    return r;
}

/// Whether `body`, or a body nested in it, assigns `slot`.
fn writes(dg: *const DeclGen, body: []const Air.Inst.Index, slot: Air.Inst.Index, depth: u32) bool {
    assert(depth <= dg.air.instructions.len + 2);
    const tags = dg.air.instructions.items(.tag);
    const datas = dg.air.instructions.items(.data);
    for (body) |inst| {
        const i = @backingInt(inst);
        switch (tags[i]) {
            .assign => if (datas[i].bin_op.lhs.toIndex() == slot) return true,
            .block, .loop => {
                const x = dg.air.extraData(Air.Block, datas[i].ty_pl.payload);
                if (writes(dg, dg.air.body(x.end, x.data.body_len), slot, depth + 1)) return true;
            },
            .cond_br => {
                const x = dg.air.extraData(Air.CondBr, datas[i].pl_op.payload);
                if (writes(dg, dg.air.body(x.end, x.data.then_body_len), slot, depth + 1)) return true;
                if (writes(dg, dg.air.body(x.end + x.data.then_body_len, x.data.else_body_len), slot, depth + 1)) return true;
            },
            else => {}, // else: no nested body and no write of a slot
        }
    }
    return false;
}

/// The row masks `plan` fills, and one row of scratch (`bit`) for the
/// mask a stamp adds.
const Pattern = struct {
    words: []u64,
    mw: u32,
    bit: []u64,

    /// The unknowns `us` (ground names none), in `bit`.
    fn bits(p: Pattern, us: []const u32) []const u64 {
        @memset(p.bit, 0);
        for (us) |u| {
            if (u == @backingInt(Device.Node.Index.ground)) continue;
            assert(u / 64 < p.mw);
            p.bit[u / 64] |= @as(u64, 1) << @intCast(u % 64);
        }
        return p.bit;
    }

    /// The unknowns `us` and `m`'s, in `bit`. `m` must not be `bit`.
    fn bitsOr(p: Pattern, us: []const u32, m: []const u64) []const u64 {
        assert(m.len == p.mw and m.ptr != p.bit.ptr);
        _ = p.bits(us);
        for (p.bit, m) |*x, y| x.* |= y;
        return p.bit;
    }
};

fn add(a: std.mem.Allocator, stamps: *std.ArrayList(Stamp), pattern: Pattern, row: u32, op: Stamp.Op, term: Term, m: []const u64) !void {
    if (row == @backingInt(Device.Node.Index.ground)) return; // §1.3.1.1 ground has no equation
    assert(m.len == pattern.mw);
    assert(row < pattern.words.len / pattern.mw);
    for (pattern.words[row * pattern.mw ..][0..pattern.mw], m) |*x, y| x.* |= y;
    try stamps.append(a, .{ .row = row, .op = op, .term = term });
}

/// The reactive rows: each charge site at its contribution's rows, a port
/// probe's row the negation of its port's. A merged flow's sites join its
/// switch row with the potential's, both `-sign`, summed whichever arm the
/// row picks: the old side's `plan/qsite.zig` (the `.potential` case), so
/// a potential and a flow of two instances, both retained, keep both
/// charges on I_b's row on both sides.
fn qPlan(dg: *DeclGen, flows: []const u32) DeclGen.Error![]const QStamp {
    const d = dg.device;
    var out: std.ArrayList(QStamp) = .empty;
    for (d.charge_sites.items(.contrib), d.charge_sites.items(.sign), 0..) |ci, sign, k| {
        const c = d.contributions.get(@backingInt(ci));
        const site: u32 = @intCast(k);
        const fl = flows[@backingInt(ci)];
        if (fl != none) {
            // §5.6.5 a collapsible switch partner's reactive charge stamps at
            // +hi/-lo (the open arm has no I_b; the short arm zeroes the site).
            if (c.access == .flow) if (partnerOf(d, @backingInt(ci))) |pot| if (collapse.isCollapsible(dg, @backingInt(pot))) {
                try qAdd(dg, &out, @backingInt(c.hi), site, sign);
                try qAdd(dg, &out, @backingInt(c.lo), site, -sign);
                continue;
            };
            try qAdd(dg, &out, fl, site, -sign);
            continue;
        }
        if (flowOnlyNet(d, c)) |n| {
            try qAdd(dg, &out, n, site, -sign);
            continue;
        }
        try qAdd(dg, &out, @backingInt(c.hi), site, sign);
        try qAdd(dg, &out, @backingInt(c.lo), site, -sign);
        if (freeOf(dg, flows, @backingInt(c.hi), @backingInt(c.lo))) |u| try qAdd(dg, &out, u, site, -sign);
    }
    for (d.flows.items(.unknown), d.flows.items(.hi), d.flows.items(.kind)) |un, port, kind| {
        if (kind != .port) continue;
        const port_rows = try dg.arena.dupe(QStamp, out.items);
        for (port_rows) |s| if (s.row == @backingInt(port)) try qAdd(dg, &out, @backingInt(un), s.site, -s.sign);
    }
    std.mem.sort(QStamp, out.items, {}, struct {
        fn lt(_: void, x: QStamp, y: QStamp) bool {
            return x.row < y.row or (x.row == y.row and x.site < y.site);
        }
    }.lt);
    // Merge repeats; drop what cancels.
    var n: usize = 0;
    for (out.items) |s| {
        if (n != 0 and out.items[n - 1].row == s.row and out.items[n - 1].site == s.site) {
            out.items[n - 1].sign += s.sign;
            if (out.items[n - 1].sign == 0) n -= 1;
            continue;
        }
        out.items[n] = s;
        n += 1;
    }
    return out.items[0..n];
}

fn qAdd(dg: *DeclGen, out: *std.ArrayList(QStamp), row: u32, site: u32, sign: f64) !void {
    if (row == @backingInt(Device.Node.Index.ground)) return;
    try out.append(dg.arena, .{ .row = row, .site = site, .sign = sign });
}

/// The §5.6.6 free flow of a flow contribution's pair: its flow unknown
/// when no potential source defines it.
fn freeOf(dg: *DeclGen, flows: []const u32, hi: u32, lo: u32) ?u32 {
    const u = flowUnknown(dg, hi, lo) orelse return null;
    if (std.mem.findScalar(u32, flows, u) != null) return null;
    return u;
}

/// Whether a flow contribution writes pair (hi, lo).
fn sourced(dg: *DeclGen, hi: u32, lo: u32) bool {
    const d = dg.device;
    for (d.contributions.items(.access), d.contributions.items(.hi), d.contributions.items(.lo)) |acc, h, l| {
        if (acc == .flow and @backingInt(h) == hi and @backingInt(l) == lo) return true;
    }
    return false;
}

/// §1.3.4.2 whether a flow contribution on (hi, lo) drives a flow-only
/// signal-flow port (whose own row already defines that flow).
fn sourcedSignalFlow(dg: *const DeclGen, hi: u32, lo: u32) bool {
    const d = dg.device;
    for (0..d.contributions.len) |k| {
        const c = d.contributions.get(k);
        if (c.kind != .direct or c.access != .flow) continue;
        if (@backingInt(c.hi) == hi and @backingInt(c.lo) == lo and flowOnlyNet(d, c) != null) return true;
    }
    return false;
}

/// §1.3.4.2 the flow-only signal-flow port touched by direct flow
/// contribution `c`, or null.
fn flowOnlyNet(d: *const Device, c: Device.Contribution) ?u32 {
    if (c.kind != .direct or c.access != .flow) return null;
    const flow_only = d.nodes.items(.flow_only);
    for ([_]Device.Node.Index{ c.hi, c.lo }) |node| {
        if (node == .ground or node == .none) continue;
        const n = @backingInt(node);
        assert(n < flow_only.len);
        if (flow_only[n]) return n;
    }
    return null;
}

/// The `branch` flow unknown of pair (hi, lo) (`Device.flows`), or null.
fn flowUnknown(dg: *DeclGen, hi: u32, lo: u32) ?u32 {
    const d = dg.device;
    for (d.flows.items(.unknown), d.flows.items(.hi), d.flows.items(.lo), d.flows.items(.kind)) |u, h, l, kind| {
        if (kind == .branch and @backingInt(h) == hi and @backingInt(l) == lo) return @backingInt(u);
    }
    return null;
}
