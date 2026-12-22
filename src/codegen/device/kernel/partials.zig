//! Derivatives of `graph.zig` expressions as more expressions of the same
//! graph: outputs in, their partials by the kernel's branch voltages out.
//! `eliminate` gives every output's partials at once by vertex elimination
//! on the linearised graph (each node a vertex, each local partial an edge
//! weight) in greedy Markowitz order: fewest products first. `byUnknown`
//! gives one value's partial by forward accumulation, for `ddx`. A select's
//! edge is its arm's under its condition, kept outermost, and a value every
//! select drops adds zero, so a dead arm's NaN never reaches a sum.
//! Cites: §4.5.14; Griewank and Walther, Evaluating Derivatives, 2nd ed.,
//! chapter 10 (vertex elimination, the Markowitz heuristic).
//!
//! Contents:
//! - `pub fn byUnknown(graph: *Graph, output: Node, net: Net, unknown: u32) Error!Node`
//! - `pub fn eliminate(graph: *Graph, outputs: []const Node, leaves: []const Node) Error![]Node`
//! - `pub fn reached(graph: *const Graph, arena: Allocator, outputs: []const Node) Allocator.Error![]bool`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const graph_file = @import("graph.zig");
const trace_file = @import("trace.zig");
const Graph = graph_file.Graph;
const Node = graph_file.Node;
const Error = graph_file.Error;
const Net = trace_file.Net;

/// An operand of a node, the node's partial by it, and the condition
/// outside which that partial is zero (null: none).
const Local = struct { operand: Node, weight: Node, when: ?Node = null };

/// The linearised graph under elimination: vertices are the nodes that lie
/// between a leaf and an output, then one sink per output.
const Tape = struct {
    /// Edge lists per vertex: where its value comes from and goes to. A
    /// weight is held on both ends.
    before: []std.ArrayList(Edge),
    after: []std.ArrayList(Edge),
    /// Per vertex but the sinks, its node's position; ascending.
    nodes: []u32,
    alive: []bool,
    arena: Allocator,

    /// `when`: the condition outside which `weight` is exactly zero, since
    /// no select there takes a path the edge stands for (null: none).
    const Edge = struct { vertex: u32, weight: Node, when: ?Node };
    const Next = struct { cost: i32, vertex: u32 };

    fn sink(tape: *const Tape, output: usize) usize {
        return tape.nodes.len + output;
    }

    fn init(graph: *Graph, arena: Allocator, outputs: []const Node, leaves: []const Node) Error!Tape {
        const marks = try reached(graph, arena, outputs);
        const varies = try arena.alloc(bool, marks.len);
        @memset(varies, false);
        const vertex_of = try arena.alloc(u32, marks.len);
        var nodes: std.ArrayList(u32) = .empty;
        var given: std.ArrayList([2]?Local) = .empty;
        for (marks, 0..) |marked, position| {
            if (!marked) continue;
            const node: Node = @fromBackingInt(@intCast(position));
            const is_leaf = std.mem.findScalar(Node, leaves, node) != null;
            const partials_of: [2]?Local = if (is_leaf) .{ null, null } else try locals(graph, node);
            for (partials_of) |one| if (one) |local| {
                varies[position] = varies[position] or varies[local.operand.index()];
            };
            varies[position] = varies[position] or is_leaf;
            if (!varies[position]) continue;
            vertex_of[position] = @intCast(nodes.items.len);
            try nodes.append(arena, @intCast(position));
            try given.append(arena, partials_of);
        }
        const count = nodes.items.len + outputs.len;
        var tape: Tape = .{
            .before = try arena.alloc(std.ArrayList(Edge), count),
            .after = try arena.alloc(std.ArrayList(Edge), count),
            .nodes = nodes.items,
            .alive = try arena.alloc(bool, count),
            .arena = arena,
        };
        @memset(tape.before, .empty);
        @memset(tape.after, .empty);
        for (given.items, 0..) |pair, vertex| {
            // A leaf stays, and so does a sink: only what lies between goes.
            tape.alive[vertex] = pair[0] != null or pair[1] != null;
            for (pair) |one| if (one) |local| {
                if (varies[local.operand.index()]) try tape.connect(graph, vertex_of[local.operand.index()], .{ .vertex = @intCast(vertex), .weight = local.weight, .when = local.when });
            };
        }
        for (outputs, 0..) |output, k| {
            tape.alive[tape.sink(k)] = false;
            if (varies[output.index()]) try tape.connect(graph, vertex_of[output.index()], .{ .vertex = @intCast(tape.sink(k)), .weight = try graph.constant(1), .when = null });
        }
        return tape;
    }

    /// Eliminates every vertex that is neither a leaf nor a sink.
    fn run(tape: *Tape, graph: *Graph) Error!void {
        var queue: std.PriorityQueue(Next, void, struct {
            fn order(_: void, a: Next, b: Next) std.math.Order {
                const by_cost = std.math.order(a.cost, b.cost);
                return if (by_cost != .eq) by_cost else std.math.order(a.vertex, b.vertex);
            }
        }.order) = .empty;
        for (tape.alive, 0..) |alive, vertex| if (alive) {
            try queue.push(tape.arena, .{ .cost = tape.costOf(vertex), .vertex = @intCast(vertex) });
        };
        while (queue.pop()) |next| {
            if (!tape.alive[next.vertex]) continue;
            const now = tape.costOf(next.vertex);
            if (now > next.cost) {
                try queue.push(tape.arena, .{ .cost = now, .vertex = next.vertex });
                continue;
            }
            const incoming = tape.before[next.vertex].items;
            const outgoing = tape.after[next.vertex].items;
            tape.alive[next.vertex] = false;
            for (incoming) |edge| remove(&tape.after[edge.vertex], next.vertex);
            for (outgoing) |edge| remove(&tape.before[edge.vertex], next.vertex);
            for (incoming) |from| for (outgoing) |to| {
                try tape.connect(graph, from.vertex, .{ .vertex = to.vertex, .weight = try through(graph, from, to), .when = try bothOf(graph, from.when, to.when) });
            };
            for ([2][]const Edge{ incoming, outgoing }) |edges| for (edges) |edge| {
                if (tape.alive[edge.vertex]) try queue.push(tape.arena, .{ .cost = tape.costOf(edge.vertex), .vertex = edge.vertex });
            };
        }
        for (tape.alive) |alive| assert(!alive);
    }

    /// The products eliminating `vertex` makes, less a share for the edges it frees.
    fn costOf(tape: *const Tape, vertex: usize) i32 {
        const in: i32 = @intCast(tape.before[vertex].items.len);
        const out: i32 = @intCast(tape.after[vertex].items.len);
        return 10 * in * out - 3 * (in + out);
    }

    /// The product of `from`, the eliminated value's partial, and `to`,
    /// its reader's partial by it. Where every reader's select drops the
    /// value, `to` is zero but `from` may be the infinity or NaN of an arm
    /// not taken, so the product is kept under `to.when`.
    fn through(graph: *Graph, from: Edge, to: Edge) Error!Node {
        const product = try graph.mul(from.weight, to.weight);
        const when = to.when orelse return product;
        if (graph.isUniform(from.weight)) return product;
        return graph.pick(when, product, try graph.constant(0));
    }

    fn bothOf(graph: *Graph, a: ?Node, b: ?Node) Error!?Node {
        const known = a orelse return b;
        return try graph.both(known, b orelse return a);
    }

    /// Adds `edge.weight` to the edge from vertex `from` to `edge.vertex`,
    /// which it makes when there is none.
    fn connect(tape: *Tape, graph: *Graph, from: u32, edge: Edge) Error!void {
        const to = edge.vertex;
        assert(from < to);
        if (edgeTo(tape.before[to].items, from)) |known| {
            known.weight = try graph.add(known.weight, edge.weight);
            known.when = if (known.when != null and edge.when != null) try graph.either(known.when.?, edge.when.?) else null;
            const other = edgeTo(tape.after[from].items, to).?;
            other.weight = known.weight;
            other.when = known.when;
            return;
        }
        try tape.before[to].append(tape.arena, .{ .vertex = from, .weight = edge.weight, .when = edge.when });
        try tape.after[from].append(tape.arena, edge);
    }

    fn edgeTo(edges: []Edge, vertex: u32) ?*Edge {
        for (edges) |*edge| if (edge.vertex == vertex) return edge;
        return null;
    }

    fn remove(edges: *std.ArrayList(Edge), vertex: u32) void {
        for (edges.items, 0..) |edge, at| if (edge.vertex == vertex) {
            _ = edges.orderedRemove(at);
            return;
        };
        unreachable; // both ends of an edge hold it
    }
};

/// The partial of `output` by the potential of kernel unknown `unknown`,
/// every other held. The reference's is minus the sum of the others', since
/// floating potentials enter as differences from it.
pub fn byUnknown(graph: *Graph, output: Node, net: Net, unknown: u32) Error!Node {
    if (!net.floats(unknown) or unknown != net.reference) return forward(graph, output, try graph.leaf(.branch, unknown));
    var sum = try graph.constant(0);
    for (0..64) |other| {
        if (other == unknown or !net.floats(@intCast(other))) continue;
        sum = try graph.add(sum, try forward(graph, output, try graph.leaf(.branch, @intCast(other))));
    }
    return graph.neg(sum);
}

/// Marks every node the `outputs` read, themselves included, one flag a
/// node of the graph as it stands. Caller owns the slice.
pub fn reached(graph: *const Graph, arena: Allocator, outputs: []const Node) Allocator.Error![]bool {
    const marks = try arena.alloc(bool, graph.len());
    @memset(marks, false);
    for (outputs) |output| marks[output.index()] = true;
    // Operands lie below their readers: one descending pass marks them all.
    var position = marks.len;
    while (position > 0) {
        position -= 1;
        if (!marks[position]) continue;
        const row = graph.rows.get(position);
        for (row.operands()) |operand| if (operand) |node| {
            assert(node.index() < position);
            marks[node.index()] = true;
        };
    }
    return marks;
}

/// The partials of every output by every leaf, `leaves.len` an output, in
/// output order. Scratch and result live in the graph's arena.
pub fn eliminate(graph: *Graph, outputs: []const Node, leaves: []const Node) Error![]Node {
    const arena = graph.arena;
    const result = try arena.alloc(Node, outputs.len * leaves.len);
    @memset(result, try graph.constant(0));
    var scratch: std.heap.ArenaAllocator = .init(arena);
    defer scratch.deinit();
    var tape: Tape = try .init(graph, scratch.allocator(), outputs, leaves);
    try tape.run(graph);
    // What is left are the edges from leaves to sinks.
    for (outputs, 0..) |_, k| {
        for (tape.before[tape.sink(k)].items) |edge| {
            const at = std.mem.findScalar(Node, leaves, @fromBackingInt(tape.nodes[edge.vertex])).?;
            result[k * leaves.len + at] = edge.weight;
        }
    }
    return result;
}

// ---- private ----

/// The local partials of `node`, at most two; none for a leaf, a condition,
/// a frozen or a uniform value.
fn locals(graph: *Graph, node: Node) Error![2]?Local {
    const row = graph.row(node);
    if (row.uniform or row.op.isCondition()) return .{ null, null };
    const a, const b, const c = row.operands();
    const one = try graph.constant(1);
    return switch (row.op) {
        .branch, .potential, .previous, .held, .freeze => .{ null, null },
        .neg => .{ .{ .operand = a.?, .weight = try graph.constant(-1) }, null },
        .add => .{ .{ .operand = a.?, .weight = one }, .{ .operand = b.?, .weight = one } },
        .sub => .{ .{ .operand = a.?, .weight = one }, .{ .operand = b.?, .weight = try graph.constant(-1) } },
        .mul => .{ .{ .operand = a.?, .weight = b.? }, .{ .operand = b.?, .weight = a.? } },
        .reciprocal => .{ .{ .operand = a.?, .weight = try graph.neg(try graph.mul(node, node)) }, null },
        .sqrt => .{ .{ .operand = a.?, .weight = try graph.mul(try graph.reciprocal(node), try graph.constant(0.5)) }, null },
        .exp => .{ .{ .operand = a.?, .weight = node }, null },
        .log => .{ .{ .operand = a.?, .weight = try graph.reciprocal(a.?) }, null },
        .pick => .{
            .{ .operand = b.?, .weight = try graph.pick(a.?, one, try graph.constant(0)), .when = a.? },
            .{ .operand = c.?, .weight = try graph.pick(a.?, try graph.constant(0), one), .when = try graph.invert(a.?) },
        },
        .constant, .truth, .card, .less, .less_equal, .equal, .both, .invert, .whole => unreachable, // uniform or a condition
    };
}

/// Forward accumulation of `d output / d leaf` over the nodes `output` reads.
fn forward(graph: *Graph, output: Node, leaf: Node) Error!Node {
    const zero = try graph.constant(0);
    if (output == leaf) return graph.constant(1);
    if (output.index() < leaf.index()) return zero; // it cannot read a later node
    const marks = try reached(graph, graph.arena, &.{output});
    defer graph.arena.free(marks);
    if (!marks[leaf.index()]) return zero;
    // Per node of the graph as it stood, its partial by `leaf`.
    const partial = try graph.arena.alloc(Node, output.index() + 1);
    defer graph.arena.free(partial);
    for (partial, 0..) |*result, position| {
        result.* = zero;
        const node: Node = @fromBackingInt(@intCast(position));
        if (node == leaf) result.* = try graph.constant(1);
        if (!marks[position] or node == leaf) continue;
        const row = graph.row(node);
        // One select of the arms' partials, not the sum of two kept ones.
        if (row.op == .pick and !row.uniform) {
            const condition, const kept, const other = row.operands();
            result.* = try graph.pick(condition.?, partial[kept.?.index()], partial[other.?.index()]);
            continue;
        }
        for (try locals(graph, node)) |given| if (given) |local| {
            if (graph.isZero(partial[local.operand.index()])) continue;
            result.* = try graph.add(result.*, try graph.mul(partial[local.operand.index()], local.weight));
        };
    }
    return partial[output.index()];
}

/// `node` at the leaves' `values`, by the operations' own definitions: what
/// the tests hold a graph to.
fn valueAt(graph: *const Graph, values: []const f64, node: Node) f64 {
    const row = graph.row(node);
    if (row.uniform) return graph.value(node, 0);
    const given = row.operands();
    var x: [3]f64 = @splat(0);
    for (&x, given) |*into, operand| if (operand) |read| {
        into.* = valueAt(graph, values, read);
    };
    return switch (row.op) {
        .branch => values[row.a],
        .neg => -x[0],
        .add => x[0] + x[1],
        .sub => x[0] - x[1],
        .mul => x[0] * x[1],
        .reciprocal => 1 / x[0],
        .sqrt => @sqrt(x[0]),
        .exp => @exp(x[0]),
        .log => @log(x[0]),
        .freeze => x[0],
        .less => @floatFromInt(@intFromBool(x[0] < x[1])),
        .less_equal => @floatFromInt(@intFromBool(x[0] <= x[1])),
        .both => x[0] * x[1],
        .invert => 1 - x[0],
        .pick => if (x[0] != 0) x[1] else x[2],
        else => unreachable, // else: rows the tests' functions do not make
    };
}

test "elimination and forward accumulation give the partials of a two-region function" {
    // Oracle: the function's derivatives by hand. With s = sqrt(1 + x y):
    //   x < y:  f = exp(x) / s + log(1 + y^2)
    //   else:   f = x s - x ** 1.5
    // and h = f * freeze(y), whose partials take f's alone.
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    var graph: Graph = .init(arena_state.allocator(), 1, false);
    const g = &graph;
    const x = try g.leaf(.branch, 0);
    const y = try g.leaf(.branch, 1);
    const one = try g.constant(1);
    const s = try g.function(.sqrt, try g.add(one, try g.mul(x, y)));
    const low = try g.add(try g.div(try g.function(.exp, x), s), try g.function(.log, try g.add(one, try g.mul(y, y))));
    const high = try g.sub(try g.mul(x, s), try g.power(x, try g.constant(1.5)));
    const f = try g.pick(try g.less(x, y), low, high);
    const h = try g.mul(f, try g.freeze(y));
    const by_leaf = try eliminate(g, &.{ f, h }, &.{ x, y });
    const forward_x = try forward(g, f, x);
    for ([_][2]f64{ .{ 0.3, 0.9 }, .{ 1.4, 0.2 }, .{ 0.5, 0.5 }, .{ 2, 3 } }) |at| {
        const a = at[0];
        const b = at[1];
        const root = @sqrt(1 + a * b);
        const by_x, const by_y = if (a < b) .{
            @exp(a) / root - @exp(a) * b / (2 * root * root * root),
            -@exp(a) * a / (2 * root * root * root) + 2 * b / (1 + b * b),
        } else .{ root + a * b / (2 * root) - 1.5 * @sqrt(a), a * a / (2 * root) };
        for ([_]f64{ by_x, by_y, by_x * b, by_y * b }, by_leaf) |want, got| {
            try std.testing.expectApproxEqRel(want, valueAt(g, &at, got), 1e-13);
        }
        try std.testing.expectApproxEqRel(by_x, valueAt(g, &at, forward_x), 1e-13);
    }
}

test "a dead arm's NaN reaches neither the value nor a partial" {
    // Oracle: x < 1 takes log(1 - x), whose partial is -1 / (1 - x); past
    // it the function is the constant 2, with no partial, though the
    // logarithm is a NaN there.
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    var graph: Graph = .init(arena_state.allocator(), 1, false);
    const g = &graph;
    const x = try g.leaf(.branch, 0);
    const one = try g.constant(1);
    const inside = try g.function(.log, try g.sub(one, x));
    const f = try g.mul(try g.add(try g.pick(try g.less(x, one), inside, try g.constant(2)), x), x);
    const by_leaf = try eliminate(g, &.{f}, &.{x});
    try std.testing.expectApproxEqRel(@log(0.5) + 0.5 + 0.5 * (1 - 1 / 0.5), valueAt(g, &.{0.5}, by_leaf[0]), 1e-14);
    try std.testing.expectApproxEqRel(@as(f64, 2 + 2 * 3), valueAt(g, &.{3}, by_leaf[0]), 1e-14);
}

test "a dead value that two selects read adds zero, whatever its own partial" {
    // Oracle: r = sqrt(x) is read under x > 1 and under y > 1 only; at
    // x = 0, y = 0.5 the function is x + y, whose partial by x is 1, though
    // r's own is infinite there. At x = 4 it is x + y + r, partial 1.25.
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    var graph: Graph = .init(arena_state.allocator(), 1, false);
    const g = &graph;
    const x = try g.leaf(.branch, 0);
    const y = try g.leaf(.branch, 1);
    const one = try g.constant(1);
    const r = try g.function(.sqrt, x);
    const zero = try g.constant(0);
    const first = try g.pick(try g.less(one, x), r, zero);
    const second = try g.pick(try g.less(one, y), try g.mul(r, y), zero);
    const by_leaf = try eliminate(g, &.{try g.add(try g.add(first, second), try g.add(x, y))}, &.{ x, y });
    try std.testing.expectEqual(@as(f64, 1), valueAt(g, &.{ 0, 0.5 }, by_leaf[0]));
    try std.testing.expectEqual(@as(f64, 1.25), valueAt(g, &.{ 4, 0.5 }, by_leaf[0]));
}
