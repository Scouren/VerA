//! Values no select takes, made finite: the outputs' graph in, the same
//! outputs over a graph whose every root, logarithm, reciprocal and
//! exponential of a dead arm is taken at a harmless number, out. The device
//! never runs an arm it does not take; a straight line does, and a NaN or
//! an infinity of that arm would survive the zero its select multiplies its
//! partials by. Where a value is needed, its operand is what it was.
//! Cites: §5.8, §4.2.10 (an arm not taken is not evaluated); docs/host/kernels.md.
//!
//! Contents:
//! - `pub fn settle(graph: *Graph, outputs: []const Node) Error![]Node`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const graph_file = @import("graph.zig");
const partials = @import("partials.zig");
const Graph = graph_file.Graph;
const Node = graph_file.Node;
const Row = graph_file.Row;
const Error = graph_file.Error;

/// Where a value is needed: under `condition` being `holds`, within
/// `parent`, `depth` conditions in all.
const Region = struct { parent: u32, condition: Node, holds: bool, depth: u32 };

/// What is known of a value at every finite point.
const Sign = enum { unknown, not_negative, positive };

/// The region every output is in, which has no condition.
const everywhere: u32 = 0;
/// The most regions a value is followed in. Needed in more, only what they
/// all share is kept, and where they share nothing the innermost condition
/// of the deepest is forgotten: either counts the value as needed more
/// widely than it is, never less.
const followed_max = 4;

/// The regions met so far, and per value those that need it.
const Needs = struct {
    arena: Allocator,
    regions: std.ArrayList(Region) = .empty,
    seen: std.AutoHashMapUnmanaged(Region, u32) = .empty,
    /// Per node of the graph as it stood; empty for one no output needs.
    of: []std.ArrayList(u32),

    /// `region` where `condition` also is `holds`; null where it cannot be.
    fn within(needs: *Needs, region: u32, condition: Node, holds: bool) Allocator.Error!?u32 {
        var at = region;
        while (at != everywhere) : (at = needs.regions.items[at].parent) {
            const known = needs.regions.items[at];
            if (known.condition == condition) return if (known.holds == holds) region else null;
        }
        const found = try needs.seen.getOrPut(needs.arena, .{ .parent = region, .condition = condition, .holds = holds, .depth = needs.regions.items[region].depth + 1 });
        if (!found.found_existing) {
            found.value_ptr.* = @intCast(needs.regions.items.len);
            try needs.regions.append(needs.arena, found.key_ptr.*);
        }
        return found.value_ptr.*;
    }

    /// The region of the conditions `a` and `b` share, wherever each stands.
    fn common(needs: *Needs, a: u32, b: u32) Allocator.Error!u32 {
        if (a == everywhere) return everywhere;
        const last = needs.regions.items[a];
        const outer = try needs.common(last.parent, b);
        var at = b;
        while (at != everywhere) : (at = needs.regions.items[at].parent) {
            const known = needs.regions.items[at];
            if (known.condition == last.condition and known.holds == last.holds) return (try needs.within(outer, last.condition, last.holds)).?;
        }
        return outer;
    }

    /// Adds `region` to those that need `node`; both arms of one condition are its parent.
    fn add(needs: *Needs, node: Node, region: u32) Allocator.Error!void {
        const list = &needs.of[node.index()];
        var new = region;
        next: while (true) {
            var at: usize = 0;
            while (at < list.items.len) {
                const known = list.items[at];
                if (needs.covers(known, new)) return;
                const a = needs.regions.items[known];
                const b = needs.regions.items[new];
                if (new != everywhere and a.parent == b.parent and a.condition == b.condition) {
                    _ = list.swapRemove(at);
                    new = b.parent;
                    continue :next;
                }
                if (needs.covers(new, known)) _ = list.swapRemove(at) else at += 1;
            }
            if (list.items.len < followed_max) return list.append(needs.arena, new);
            var shared = new;
            for (list.items) |known| shared = try needs.common(shared, known);
            if (shared != everywhere) {
                list.clearRetainingCapacity();
                return list.append(needs.arena, shared);
            }
            for (list.items) |*known| if (needs.regions.items[known.*].depth > needs.regions.items[new].depth) {
                std.mem.swap(u32, known, &new);
            };
            assert(new != everywhere); // the deepest of several, none of which holds another
            new = needs.regions.items[new].parent;
        }
    }

    /// Whether `outer` is `inner` or a region around it.
    fn covers(needs: *const Needs, outer: u32, inner: u32) bool {
        var at = inner;
        while (at != outer) : (at = needs.regions.items[at].parent) if (at == everywhere) return false;
        return true;
    }
};

/// `outputs` with every dead root, logarithm, reciprocal and exponential
/// taken at one or zero. A condition made after the value it would guard is
/// left out, which keeps the graph acyclic and the value needed more widely
/// than it is: right, though a NaN there is kept.
pub fn settle(graph: *Graph, outputs: []const Node) Error![]Node {
    var scratch: std.heap.ArenaAllocator = .init(graph.arena);
    defer scratch.deinit();
    const arena = scratch.allocator();
    const count = graph.len();
    var needs = try needsOf(graph, arena, outputs);
    const signs = try arena.alloc(Sign, count);
    const settled = try arena.alloc(Node, count);
    for (settled, signs, 0..) |*into, *sign, position| {
        const node: Node = @fromBackingInt(@intCast(position));
        into.* = node;
        const row = graph.row(node);
        sign.* = signOf(graph, signs[0..position], node, row);
        if (row.uniform or needs.of[position].items.len == 0) continue;
        into.* = try remade(graph, settled[0..position], &needs, signs, node, row);
    }
    const result = try graph.arena.alloc(Node, outputs.len);
    for (result, outputs) |*into, output| into.* = settled[output.index()];
    return result;
}

// ---- private ----

/// Where each value the outputs read is needed: a pick needs its condition
/// where it is needed, and an arm there under the condition.
fn needsOf(graph: *const Graph, arena: Allocator, outputs: []const Node) Allocator.Error!Needs {
    var needs: Needs = .{ .arena = arena, .of = try arena.alloc(std.ArrayList(u32), graph.len()) };
    @memset(needs.of, .empty);
    try needs.regions.append(arena, .{ .parent = everywhere, .condition = outputs[0], .holds = true, .depth = 0 });
    for (outputs) |output| try needs.add(output, everywhere);
    // Operands lie below their readers: when a value is met, all that need it are known.
    var position = graph.len();
    while (position > 0) {
        position -= 1;
        const row = graph.rows.get(position);
        if (row.uniform) continue;
        for (needs.of[position].items) |region| for (row.operands(), 0..) |operand, k| if (operand) |read| {
            const where = if (row.op == .pick and k != 0) try armOf(graph, &needs, region, row.operands()[0].?, k == 1) else region;
            if (where) |known| try needs.add(read, known);
        };
    }
    return needs;
}

/// The part of `region` where `condition` is `holds`, by the conditions it
/// is made of: they are older than it, so older than the arms they choose.
/// Null where it cannot be.
fn armOf(graph: *const Graph, needs: *Needs, region: u32, condition: Node, holds: bool) Allocator.Error!?u32 {
    var asked = condition;
    var wanted = holds;
    while (graph.row(asked).op == .invert) {
        asked = graph.row(asked).operands()[0].?;
        wanted = !wanted;
    }
    const row = graph.row(asked);
    if (row.op != .both or !wanted) return needs.within(region, asked, wanted);
    // ponytail: recursion as deep as the source chains `&&`.
    const first = try armOf(graph, needs, region, row.operands()[0].?, true) orelse return null;
    return armOf(graph, needs, first, row.operands()[1].?, true);
}

/// `node` over its settled operands, its own operand guarded where a dead
/// one could give a value that is no number. A select asked only where its
/// condition is known is the arm it takes.
fn remade(graph: *Graph, settled: []const Node, needs: *Needs, signs: []const Sign, node: Node, row: Row) Error!Node {
    if (row.op == .pick) {
        var taken: [2]bool = @splat(false);
        for (needs.of[node.index()].items) |region| for (&taken, [2]bool{ true, false }) |*arm, holds| {
            if (try armOf(graph, needs, region, row.operands()[0].?, holds) != null) arm.* = true;
        };
        assert(taken[0] or taken[1]);
        if (!taken[1]) return settled[row.b];
        if (!taken[0]) return settled[row.c];
    }
    var given = row.operands();
    var same = true;
    for (&given) |*operand| if (operand.*) |read| {
        operand.* = settled[read.index()];
        same = same and operand.* == read;
    };
    const wild = switch (row.op) {
        .sqrt, .log, .reciprocal => signs[row.a] != .positive,
        .exp => true,
        else => false, // else: finite on finite operands
    };
    if (wild) if (try guard(graph, settled, needs, node)) |needed| {
        given[0] = try graph.pick(needed, given[0].?, try graph.constant(if (row.op == .exp) 0 else 1));
        same = false;
    };
    if (same) return node;
    const a = given[0].?;
    return switch (row.op) {
        .neg => graph.neg(a),
        .add => graph.add(a, given[1].?),
        .sub => graph.sub(a, given[1].?),
        .mul => graph.mul(a, given[1].?),
        .reciprocal => graph.reciprocal(a),
        .sqrt, .exp, .log => graph.function(row.op, a),
        .freeze => graph.freeze(a),
        .less => graph.less(a, given[1].?),
        .less_equal => graph.lessEqual(a, given[1].?),
        .equal => graph.equal(a, given[1].?),
        .both => graph.both(a, given[1].?),
        .invert => graph.invert(a),
        .pick => graph.pick(a, given[1].?, given[2].?),
        .constant, .truth, .card, .branch, .potential, .previous, .held, .whole => unreachable, // a leaf, or uniform
    };
}

/// The condition under which `node` is needed, or null for always.
fn guard(graph: *Graph, settled: []const Node, needs: *const Needs, node: Node) Error!?Node {
    var any: ?Node = null;
    for (needs.of[node.index()].items) |region| {
        var all: ?Node = null;
        var at = region;
        while (at != everywhere) : (at = needs.regions.items[at].parent) {
            const known = needs.regions.items[at];
            if (known.condition.index() >= node.index()) continue;
            const condition = settled[known.condition.index()];
            const literal = if (known.holds) condition else try graph.invert(condition);
            all = if (all) |others| try graph.both(others, literal) else literal;
        }
        const one = all orelse return null;
        any = if (any) |others| try graph.either(others, one) else one;
    }
    return any;
}

/// The sign of `node` from its operands', which lie below it.
fn signOf(graph: *const Graph, signs: []const Sign, node: Node, row: Row) Sign {
    if (graph.constantOf(node)) |x| return if (x > 0) .positive else if (x == 0) .not_negative else .unknown;
    if (row.uniform) return .unknown;
    return switch (row.op) {
        .exp => .positive,
        .reciprocal => signs[row.a],
        .sqrt => if (signs[row.a] == .positive) .positive else .not_negative,
        .add => if (signs[row.a] == .unknown or signs[row.b] == .unknown) .unknown else @fromBackingInt(@max(@backingInt(signs[row.a]), @backingInt(signs[row.b]))),
        .mul => if (row.a == row.b and signs[row.a] != .positive) .not_negative else @fromBackingInt(@min(@backingInt(signs[row.a]), @backingInt(signs[row.b]))),
        .pick => @fromBackingInt(@min(@backingInt(signs[row.b]), @backingInt(signs[row.c]))),
        else => .unknown, // else: either sign
    };
}

test "a dead arm is finite and a live one is what it was" {
    // Oracle: r = sqrt(x) is read under x > 1 and under y > 1 only, and
    // log(1 - y) under y < 1. At x = 0, y = 0.5 the function is x + y +
    // log(0.5), its partials 1 and 1 - 1 / 0.5, though r's own partial is
    // infinite there; at x = 4, y = 3 it is x + y + r + r y, with partials
    // 1 + (1 + y) / (2 r) and 1 + r, though the logarithm is a NaN.
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    var graph: Graph = .init(arena_state.allocator(), 1, false);
    const g = &graph;
    const x = try g.leaf(.branch, 0);
    const y = try g.leaf(.branch, 1);
    const one = try g.constant(1);
    const zero = try g.constant(0);
    const x_above = try g.less(one, x);
    const y_above = try g.less(one, y);
    const y_below = try g.less(y, one);
    const r = try g.function(.sqrt, x);
    var f = try g.add(try g.pick(x_above, r, zero), try g.pick(y_above, try g.mul(r, y), zero));
    f = try g.add(f, try g.pick(y_below, try g.function(.log, try g.sub(one, y)), zero));
    f = try g.add(f, try g.add(x, y));
    const settled = try settle(g, &.{f});
    const by_leaf = try partials.eliminate(g, settled, &.{ x, y });
    const cases = [_]struct { at: [2]f64, value: f64, by_x: f64, by_y: f64 }{
        .{ .at = .{ 0, 0.5 }, .value = 0.5 + @log(0.5), .by_x = 1, .by_y = -1 },
        .{ .at = .{ 4, 3 }, .value = 15, .by_x = 2, .by_y = 3 },
        .{ .at = .{ 4, 0.5 }, .value = 6.5 + @log(0.5), .by_x = 1.25, .by_y = -1 },
    };
    for (cases) |case| {
        try std.testing.expectApproxEqRel(case.value, partials.valueAt(g, &case.at, settled[0]), 1e-15);
        try std.testing.expectApproxEqRel(case.by_x, partials.valueAt(g, &case.at, by_leaf[0]), 1e-15);
        try std.testing.expectApproxEqRel(case.by_y, partials.valueAt(g, &case.at, by_leaf[1]), 1e-15);
        const marks = try partials.reached(g, g.arena, settled);
        for (marks, 0..) |marked, position| if (marked) {
            try std.testing.expect(std.math.isFinite(partials.valueAt(g, &case.at, @fromBackingInt(@intCast(position)))));
        };
    }
}

test "a select within its own condition is the arm it takes, and the other arm is gone" {
    // Oracle: under x > 1 the inner select has its answer, so f is x + y
    // there and y elsewhere, and exp(x), the arm never taken, is not read.
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    var graph: Graph = .init(arena_state.allocator(), 1, false);
    const g = &graph;
    const x = try g.leaf(.branch, 0);
    const y = try g.leaf(.branch, 1);
    const above = try g.less(try g.constant(1), x);
    const dead = try g.function(.exp, x);
    const inner = try g.add(try g.pick(above, x, dead), y);
    const settled = try settle(g, &.{try g.pick(above, inner, y)});
    try std.testing.expectEqual(@as(f64, 5), partials.valueAt(g, &.{ 2, 3 }, settled[0]));
    try std.testing.expectEqual(@as(f64, 3), partials.valueAt(g, &.{ 0, 3 }, settled[0]));
    const marks = try partials.reached(g, g.arena, settled);
    for (marks, 0..) |marked, position| if (marked) try std.testing.expect(g.rows.get(position).op != .exp);
}

test "a root read in more regions than are followed is guarded by what they share" {
    // Oracle: s = sqrt(x - 1) is read under x > 1 in five arms, each inside
    // another y > k, so f = (1 + 2 + 3 + 4 + 5) s at y = 10 and x = 5, with
    // the partials 15 / (2 s) = 3.75 and 0; at x = 0 it is 0 and flat, though
    // the root and its own partial are NaN there.
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    var graph: Graph = .init(arena_state.allocator(), 1, false);
    const g = &graph;
    const x = try g.leaf(.branch, 0);
    const y = try g.leaf(.branch, 1);
    const zero = try g.constant(0);
    const one = try g.constant(1);
    const above = try g.less(one, x);
    const s = try g.function(.sqrt, try g.sub(x, one));
    var f = zero;
    for (1..followed_max + 2) |k| {
        const times: f64 = @floatFromInt(k);
        const kept = try g.pick(above, try g.mul(s, try g.constant(times)), zero);
        f = try g.add(f, try g.pick(try g.less(try g.constant(times), y), kept, zero));
    }
    const settled = try settle(g, &.{f});
    const by_leaf = try partials.eliminate(g, settled, &.{ x, y });
    for ([_][5]f64{ .{ 5, 10, 30, 3.75, 0 }, .{ 0, 10, 0, 0, 0 } }) |case| {
        for ([_]Node{ settled[0], by_leaf[0], by_leaf[1] }, case[2..]) |node, want| {
            try std.testing.expectApproxEqAbs(want, partials.valueAt(g, case[0..2], node), 1e-14);
        }
    }
}
