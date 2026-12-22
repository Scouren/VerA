//! The device's `$limit` ladder (`plan/limit.zig`) as straight-line
//! expressions: the kernel's unknowns at the iterate and at the previous
//! point in, the point to evaluate at out. SPICE3's clamps without their
//! branches: every arm is computed and a select keeps one, and the junction
//! clamp's three logarithms are one, of the argument the arm in force
//! takes. The clamps run in source order on the merged unknowns, each
//! moving the node the device's own `limit` moves.
//! Cites: §4.5.15, §9.17.3; SPICE3 `devsup.c` (`DEVpnjlim`, `DEVfetlim`,
//! `DEVlimvds`); ngspice `mos1load.c:351-384` (the MOS order).
//!
//! Contents:
//! - `pub fn point(trace: *Trace, count: u32) Error![]Node`: the limited potential of each kernel unknown.

const std = @import("std");
const assert = std.debug.assert;
const Mir = @import("ir").Mir;
const cg_limit = @import("../cg_limit.zig");
const plan_limit = @import("../codegen/plan/limit.zig");
const graph_file = @import("graph.zig");
const trace_file = @import("trace.zig");
const Graph = graph_file.Graph;
const Node = graph_file.Node;
const Error = graph_file.Error;
const Trace = trace_file.Trace;
const LimitCall = plan_limit.LimitCall;
const none_u32 = std.math.maxInt(u32);

/// The clamps applied so far.
const Ladder = struct {
    trace: *Trace,
    graph: *Graph,
    /// Per kernel unknown: the point so far, the iterate and the previous point.
    x: []Node,
    iterate: []Node,
    old: []Node,

    /// The kernel unknown of device unknown `u`.
    fn at(l: *const Ladder, u: u32) Error!u32 {
        if (u == none_u32) return error.Unsupported;
        const position = l.trace.net.position[u];
        return if (position == none_u32) error.Unsupported else position;
    }

    /// An argument of a clamp: a value of the card.
    fn argument(l: *const Ladder, value: Mir.Value) Error!Node {
        const traced = try l.trace.node(value);
        return if (l.graph.isUniform(traced)) traced else error.Unsupported;
    }

    /// The frame a clamp runs in: -1 for a device whose sign argument is negative.
    fn sign(l: *const Ladder, value: Mir.Value) Error!Node {
        const g = l.graph;
        if (value == .f_zero) return g.constant(1);
        const traced = try l.argument(value);
        return g.pick(try g.less(traced, try g.constant(0)), try g.constant(-1), try g.constant(1));
    }

    /// One clamp of its own (`cg_limit.emitClamp`).
    fn clamp(l: *Ladder, given: LimitCall) Error!void {
        const g = l.graph;
        const hi = try l.at(given.hi);
        const lo = try l.at(given.lo);
        const vn = try g.sub(l.x[hi], l.x[lo]);
        const vo = try g.sub(l.old[hi], l.old[lo]);
        var frame = try l.sign(given.sign);
        const zero = try g.constant(0);
        if (given.alg == .limvds and given.sign != .f_zero) {
            // In the frame of the old channel voltage, the device's at zero.
            frame = try g.pick(try g.less(vo, zero), try g.constant(-1), try g.pick(try g.less(zero, vo), try g.constant(1), frame));
        }
        const new = try g.mul(vn, frame);
        const old = try g.mul(vo, frame);
        const limited = switch (given.alg) {
            .pnjlim => try junction(g, new, old, try l.argument(given.argv[0]), try l.argument(given.argv[1])),
            .fetlim => try gate(g, new, old, try l.argument(given.argv[0])),
            .limvds => try drain(g, new, old),
            .steplim => return error.Unsupported, // no built shape has one
            .fetlimds, .pnjlimds => unreachable, // `siteAt` gives the ladder or the rung
        };
        const moved = try g.sub(try g.mul(limited, frame), vn);
        if (l.trace.g.limits.writable(given.lo)) {
            l.x[lo] = try g.sub(l.x[lo], moved);
        } else l.x[hi] = try g.add(l.x[hi], moved);
    }

    /// The MOS gate ladder (`cg_limit.emitLadder`): the gate leg that
    /// controls the channel at the old drain voltage is clamped, then the
    /// channel, each arm moving the node the other leaves alone.
    fn channel(l: *Ladder, gs: LimitCall, gd: LimitCall, ds: LimitCall) Error!void {
        const g = l.graph;
        const s = try l.at(gs.lo);
        const d = try l.at(gd.lo);
        const vdso = try g.sub(l.old[d], l.old[s]);
        const frame = try l.sign(ds.sign);
        const normal = try g.lessEqual(try g.constant(0), try g.mul(vdso, frame));
        var arms: [2][2]Node = undefined; // per mode: the drain, the source
        for (&arms, [2]LimitCall{ gs, gd }, [2]bool{ false, true }) |*arm, leg, inverse| {
            const n_gate = try l.at(leg.hi);
            const near = if (inverse) d else s;
            const own = try l.sign(leg.sign);
            const vn = try g.sub(l.x[n_gate], l.x[near]);
            const vo = try g.sub(l.old[n_gate], l.old[near]);
            const vl = try g.mul(try gate(g, try g.mul(vn, own), try g.mul(vo, own), try l.argument(leg.argv[0])), own);
            const moved = try g.sub(l.x[near], try g.sub(vl, vn));
            const dn = if (inverse) try g.sub(moved, l.x[s]) else try g.sub(l.x[d], moved);
            const facing = if (inverse) try g.neg(frame) else frame;
            const dl = try g.mul(try drain(g, try g.mul(dn, facing), try g.mul(vdso, facing)), facing);
            const change = try g.sub(dl, dn);
            arm.* = if (inverse) .{ moved, try g.sub(l.x[s], change) } else .{ try g.add(l.x[d], change), moved };
        }
        l.x[d] = try g.pick(normal, arms[0][0], arms[1][0]);
        l.x[s] = try g.pick(normal, arms[0][1], arms[1][1]);
    }

    /// The MOS bulk rung (`cg_limit.emitRung`): the junction on the side
    /// the limited channel voltage makes the source is clamped from its raw
    /// voltage, and the bulk put where that leaves it.
    fn bulk(l: *Ladder, bs: LimitCall, bd: LimitCall, ds: LimitCall) Error!void {
        const g = l.graph;
        const b = try l.at(bs.hi);
        const s = try l.at(bs.lo);
        const d = try l.at(bd.lo);
        const vds = try g.sub(l.x[d], l.x[s]);
        const normal = try g.lessEqual(try g.constant(0), try g.mul(vds, try l.sign(ds.sign)));
        // One clamp of the selected side, not a select of two clamps.
        const own = try l.sign(bs.sign);
        if (own != try l.sign(bd.sign)) return error.Unsupported;
        const vn = try g.sub(l.iterate[b], try g.pick(normal, l.iterate[s], l.iterate[d]));
        const vo = try g.sub(l.old[b], try g.pick(normal, l.old[s], l.old[d]));
        var arguments: [2]Node = undefined;
        for (&arguments, 0..) |*argument_, k| argument_.* = try g.pick(normal, try l.argument(bs.argv[k]), try l.argument(bd.argv[k]));
        const vl = try g.mul(try junction(g, try g.mul(vn, own), try g.mul(vo, own), arguments[0], arguments[1]), own);
        l.x[b] = try g.add(try g.pick(normal, l.x[s], l.x[d]), vl);
    }
};

/// The potential each of the kernel's `count` unknowns is evaluated at.
/// `error.Unsupported` for a clamp whose arguments move with the solve or
/// that spans ground: its device keeps the entry VerA gives it.
pub fn point(trace: *Trace, count: u32) Error![]Node {
    const graph = trace.graph;
    var ladder: Ladder = .{
        .trace = trace,
        .graph = graph,
        .x = try graph.arena.alloc(Node, count),
        .iterate = try graph.arena.alloc(Node, count),
        .old = try graph.arena.alloc(Node, count),
    };
    for (ladder.x, ladder.iterate, ladder.old, 0..) |*x, *iterate, *old, k| {
        iterate.* = try graph.leaf(.potential, @intCast(k));
        old.* = try graph.leaf(.previous, @intCast(k));
        x.* = iterate.*;
    }
    const calls = trace.g.limits.calls;
    for (0..calls.len) |k| switch (cg_limit.siteAt(trace.g, k) orelse continue) {
        .clamp => |given| try ladder.clamp(given),
        .ladder => |given| try ladder.channel(calls[given.gs], calls[given.gd], calls[given.ds]),
        .rung => |given| try ladder.bulk(calls[given.bs], calls[given.bd], calls[given.ds]),
    };
    return ladder.x;
}

// ---- private ----

/// `DEVpnjlim`: damps a step past `critical` logarithmically; below zero a
/// floor on how far a junction turns off.
fn junction(g: *Graph, new: Node, old: Node, thermal: Node, critical: Node) Error!Node {
    const zero = try g.constant(0);
    const two = try g.constant(2);
    const one = try g.constant(1);
    const step = try g.sub(new, old);
    const forward = try g.less(zero, old);
    const large = try g.less(try g.mul(two, thermal), try magnitude(g, step));
    const damped = try g.both(try g.less(critical, new), large);
    const floor = try g.pick(forward, try g.sub(try g.neg(old), one), try g.sub(try g.mul(old, two), one));
    const floored = try g.pick(try g.both(try g.less(new, zero), try g.less(new, floor)), floor, new);
    const turns = try g.div(step, thermal);
    const rising = try g.less(zero, turns);
    // The one logarithm: of the arm in force, and of one where nothing is damped.
    const inside = try g.pick(rising, try g.sub(turns, two), try g.sub(two, turns));
    const argument = try g.pick(forward, inside, try g.div(new, thermal));
    const log = try g.function(.log, try g.pick(damped, argument, one));
    const span = try g.mul(try g.add(log, two), thermal);
    const about = try g.pick(rising, try g.add(old, span), try g.sub(old, span));
    return g.pick(damped, try g.pick(forward, about, try g.mul(log, thermal)), floored);
}

/// `DEVfetlim`: keeps a gate from stepping across `threshold` at once.
fn gate(g: *Graph, new: Node, old: Node, threshold: Node) Error!Node {
    const two = try g.constant(2);
    const zero = try g.constant(0);
    const high = try g.add(try magnitude(g, try g.mul(try g.sub(old, threshold), two)), two);
    const low = try g.add(try g.mul(high, try g.constant(0.5)), two);
    const strong = try g.add(threshold, try g.constant(3.5));
    const step = try g.sub(new, old);
    const down = try g.lessEqual(step, zero);
    const drop = try g.neg(step);
    // Strongly on: a floor going off, a cap on the step staying on.
    const floor = try g.add(threshold, two);
    const going_off = try g.pick(
        try g.lessEqual(strong, new),
        try g.pick(try g.less(low, drop), try g.sub(old, low), new),
        try g.pick(try g.less(floor, new), new, floor),
    );
    const staying = try g.pick(try g.lessEqual(high, step), try g.add(old, high), new);
    const above = try g.pick(down, going_off, staying);
    // On, near threshold: a clamp about it.
    const under = try g.sub(threshold, try g.constant(0.5));
    const over = try g.add(threshold, try g.constant(4));
    const near = try g.pick(down, try g.pick(try g.less(under, new), new, under), try g.pick(try g.less(new, over), new, over));
    // Off: bounds on the step, and a ceiling going on.
    const ceiling = try g.add(threshold, try g.constant(0.5));
    const deeper = try g.pick(try g.less(high, drop), try g.sub(old, high), new);
    const rising = try g.pick(try g.lessEqual(new, ceiling), try g.pick(try g.less(low, step), try g.add(old, low), new), ceiling);
    const off = try g.pick(down, deeper, rising);
    return g.pick(try g.lessEqual(threshold, old), try g.pick(try g.lessEqual(strong, old), above, near), off);
}

/// `DEVlimvds`: bounds a drain-source step.
fn drain(g: *Graph, new: Node, old: Node) Error!Node {
    const two = try g.constant(2);
    const edge = try g.constant(3.5);
    const up = try g.less(old, new);
    const cap = try g.add(try g.mul(old, try g.constant(3)), two);
    const far = try g.pick(up, try least(g, new, cap), try g.pick(try g.less(new, edge), try most(g, new, two), new));
    const near = try g.pick(up, try least(g, new, try g.constant(4)), try most(g, new, try g.constant(-0.5)));
    return g.pick(try g.lessEqual(edge, old), far, near);
}

fn magnitude(g: *Graph, a: Node) Error!Node {
    return g.pick(try g.less(try g.constant(0), a), a, try g.neg(a));
}

fn least(g: *Graph, a: Node, b: Node) Error!Node {
    return g.pick(try g.less(b, a), b, a);
}

fn most(g: *Graph, a: Node, b: Node) Error!Node {
    return g.pick(try g.less(a, b), b, a);
}
