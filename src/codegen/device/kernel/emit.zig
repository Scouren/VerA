//! Graph nodes -> a straight-line Zig body: one `const` per node in the
//! order the outputs need them, a product read once fused into the sum that
//! reads it (`Fusions`, one plan a kernel), a card value read from the
//! kernel's table. `Constants` gives every uniform node a body reads its
//! table entry and writes the set-up program that fills the table from a
//! prepared card and answers whether the card is of the shape.
//! Cites: §4.2.4 (evaluation order is the graph's, not the source's).
//!
//! Contents:
//! - `pub const Error`
//! - `pub const Constants = struct`: `init`, `entry`, `writeSetup`
//! - `pub const Columns = struct`: where a body's inputs lie.
//! - `pub const Fusions = struct`: `init`
//! - `pub const Body = struct`: `write`
//! - members: `Number.format`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const graph_file = @import("graph.zig");
const partials = @import("partials.zig");
const Graph = graph_file.Graph;
const Node = graph_file.Node;
const Row = graph_file.Row;
const Writer = std.Io.Writer;

/// Every way writing fails.
pub const Error = Allocator.Error || Writer.Error;

/// The kernel's table of card values, one entry per uniform node a body reads.
pub const Constants = struct {
    graph: *const Graph,
    arena: Allocator,
    /// Per node of the finished graph, its entry, or `none_u32`.
    entry_of: []u32,
    nodes: std.ArrayList(Node) = .empty,

    /// Asserts nothing is added to `graph` from now on: `entry` checks it.
    pub fn init(graph: *const Graph, arena: Allocator) Allocator.Error!Constants {
        const entry_of = try arena.alloc(u32, graph.len());
        @memset(entry_of, none_u32);
        return .{ .graph = graph, .arena = arena, .entry_of = entry_of };
    }

    /// The table entry of uniform node `node`, new or known.
    pub fn entry(c: *Constants, node: Node) Allocator.Error!u32 {
        assert(c.graph.isUniform(node));
        assert(c.entry_of.len == c.graph.len());
        const known = &c.entry_of[node.index()];
        if (known.* == none_u32) {
            known.* = @intCast(c.nodes.items.len);
            try c.nodes.append(c.arena, node);
        }
        return known.*;
    }

    /// Writes `setup`: the uniform nodes the table and the graph's checks
    /// need, one `const` each, then the table and the checks' answer.
    pub fn writeSetup(c: *const Constants, writer: *Writer) Error!void {
        var wanted: std.ArrayList(Node) = .empty;
        defer wanted.deinit(c.arena);
        try wanted.appendSlice(c.arena, c.nodes.items);
        for (c.graph.checks.items) |check| try wanted.append(c.arena, check.node);
        const marks = try partials.reached(c.graph, c.arena, wanted.items);
        defer c.arena.free(marks);
        var reads_card = false;
        for (marks, 0..) |marked, position| {
            if (!marked) continue;
            const node: Node = @fromBackingInt(@intCast(position));
            const row = c.graph.row(node);
            assert(row.uniform); // what a uniform node reads is uniform
            if (row.op == .constant or row.op == .truth) continue;
            if (row.op == .card) reads_card = true;
            try writer.print("    const c{d}: {s} = ", .{ position, if (row.op.isCondition()) "bool" else "f64" });
            try c.writeUniform(writer, row);
            try writer.writeAll(";\n");
        }
        try writer.writeAll("    k.* = .{");
        for (c.nodes.items, 0..) |node, position| {
            try writer.writeAll(if (position % 8 == 0) "\n        " else " ");
            try c.writeOperand(writer, node);
            try writer.writeAll(",");
        }
        try writer.writeAll("\n    };\n");
        if (!reads_card) try writer.writeAll("    _ = model;\n");
        if (c.graph.checks.items.len == 0) return writer.writeAll("    return true;\n");
        try writer.writeAll("    var admitted = true;\n");
        for (c.graph.checks.items) |check| {
            if (c.graph.row(check.node).op.isCondition()) {
                try writer.print("    admitted = admitted and {s}c{d};\n", .{ if (check.expected != 0) "" else "!", check.node.index() });
            } else try writer.print("    admitted = admitted and c{d} == {f};\n", .{ check.node.index(), Number{ .x = check.expected } });
        }
        try writer.writeAll("    return admitted;\n");
    }

    // ---- private ----

    fn writeUniform(c: *const Constants, writer: *Writer, row: Row) Error!void {
        const operands = row.operands();
        switch (row.op) {
            .card => {
                const leaf: graph_file.Leaf = @fromBackingInt(row.a);
                const k = leaf.parameterOf() orelse return writer.print("{f}", .{leaf});
                const parameter = c.graph.parameters.items[k];
                return writer.print("{s}model.{s}{s}", .{ if (parameter.is_integer) "@as(f64, @floatFromInt(" else "", parameter.name, if (parameter.is_integer) "))" else "" });
            },
            .neg => try writer.writeAll("-"),
            .reciprocal => try writer.writeAll("1.0 / "),
            .invert => try writer.writeAll("!"),
            .sqrt => try writer.writeAll("@sqrt("),
            .exp => try writer.writeAll("exponential("),
            .log => try writer.writeAll("logarithm("),
            .pick => try writer.writeAll("if ("),
            .add, .sub, .mul, .less, .less_equal, .equal, .both => {},
            .whole => {
                try c.writeOperand(writer, operands[0].?);
                try writer.writeAll(" == @trunc(");
            },
            .constant, .truth, .branch, .potential, .previous, .held, .freeze => unreachable, // no uniform row
        }
        try c.writeOperand(writer, operands[0].?);
        switch (row.op) {
            .sqrt, .exp, .log, .whole => return writer.writeAll(")"),
            .pick => {
                try writer.writeAll(") ");
                try c.writeOperand(writer, operands[1].?);
                try writer.writeAll(" else ");
                return c.writeOperand(writer, operands[2].?);
            },
            else => {}, // else: a second operand or none
        }
        const second = operands[1] orelse return;
        try writer.print(" {s} ", .{operatorOf(row.op)});
        try c.writeOperand(writer, second);
    }

    fn writeOperand(c: *const Constants, writer: *Writer, node: Node) Error!void {
        const row = c.graph.row(node);
        if (c.graph.constantOf(node)) |x| return writer.print("{f}", .{Number{ .x = x }});
        if (row.op == .truth) return writer.writeAll(if (row.a != 0) "true" else "false");
        try writer.print("c{d}", .{node.index()});
    }
};

/// Where a body's inputs lie among its columns.
pub const Columns = struct {
    /// Kernel unknowns: the first columns, then as many previous
    /// potentials in a limiting body.
    unknowns: u32,
    reference: u32,
    floating: u64,
    /// The column of a held leaf, by the leaf's position.
    held: []const u32,
};

/// Which sums take a product into one rounding, decided once for every body
/// of a kernel, so a value two bodies compute has the same bits in both.
pub const Fusions = struct {
    /// Per node, the product it takes and what it adds.
    of: []const ?Fusion,
    /// Per node, whether the one sum that reads it takes it.
    absorbed: []const bool,

    /// The plan for bodies that compute any of `outputs`: a product all of
    /// them together read once goes into the sum that reads it.
    pub fn init(graph: *const Graph, arena: Allocator, outputs: []const Node) Allocator.Error!Fusions {
        const marks = try partials.reached(graph, arena, outputs);
        defer arena.free(marks);
        const uses = try arena.alloc(u32, graph.len());
        defer arena.free(uses);
        @memset(uses, 0);
        for (outputs) |output| uses[output.index()] += 1;
        for (marks, 0..) |marked, position| if (marked) {
            for (graph.rows.get(position).operands()) |operand| if (operand) |read| {
                uses[read.index()] += 1;
            };
        };
        const of = try arena.alloc(?Fusion, graph.len());
        const absorbed = try arena.alloc(bool, graph.len());
        @memset(of, null);
        @memset(absorbed, false);
        for (marks, 0..) |marked, position| if (marked) {
            of[position] = fusion(graph, @fromBackingInt(@intCast(position)), uses);
            if (of[position]) |taken| absorbed[taken.product.index()] = true;
        };
        return .{ .of = of, .absorbed = absorbed };
    }

    // ---- private ----

    fn fusion(graph: *const Graph, node: Node, uses: []const u32) ?Fusion {
        const row = graph.row(node);
        if (row.uniform or (row.op != .add and row.op != .sub)) return null;
        const a: Node, const b: Node = .{ row.operands()[0].?, row.operands()[1].? };
        if (fusible(graph, a, uses)) return .{ .product = a, .rest = b, .negate_product = false, .negate_rest = row.op == .sub };
        if (fusible(graph, b, uses)) return .{ .product = b, .rest = a, .negate_product = row.op == .sub, .negate_rest = false };
        return null;
    }

    fn fusible(graph: *const Graph, node: Node, uses: []const u32) bool {
        const row = graph.row(node);
        return row.op == .mul and !row.uniform and uses[node.index()] == 1;
    }
};

/// One straight-line function over the finished graph.
pub const Body = struct {
    graph: *const Graph,
    constants: *Constants,
    columns: Columns,
    fusions: Fusions,

    /// Writes the statements that compute `outputs` and store output `j` in
    /// column `j`: scaled by the element's multiplier when `scaled`, and the
    /// first `tainted` of them NaN where a voltage they read is not finite
    /// (`x - x` is zero for a number), which a clamp inside `exp` would hide.
    pub fn write(body: Body, writer: *Writer, outputs: []const Node, scaled: bool, tainted: usize) Error!void {
        const graph = body.graph;
        const arena = body.constants.arena;
        assert(tainted == 0 or scaled);
        const order = try body.ordered(outputs);
        defer arena.free(order);
        const read = try body.writePotentials(writer, order);
        if (scaled) try writer.print("            const m = L.load(in[{d}], i);\n", .{body.columns.unknowns});
        if (tainted != 0) {
            try writer.writeAll("            const taint = ");
            var first = true;
            for (0..body.columns.unknowns) |unknown| if (read >> @intCast(unknown) & 1 != 0) {
                try writer.print("{s}(x{d} - x{d})", .{ if (first) "" else " + ", unknown, unknown });
                first = false;
            };
            try writer.writeAll(if (first) "L.con(0.0);\n" else ";\n");
        }
        for (order) |node| {
            if (body.fusions.absorbed[node.index()]) continue;
            const row = graph.row(node);
            try writer.print("            const v{d}: {s} = ", .{ node.index(), if (row.op.isCondition()) "L.M" else "L.V" });
            if (body.fusions.of[node.index()]) |taken| try body.writeFused(writer, taken) else try body.writeRow(writer, row);
            try writer.writeAll(";\n");
        }
        for (outputs, 0..) |output, j| {
            try writer.print("            L.store(out[{d}], i, ", .{j});
            if (j < tainted) try writer.writeAll("L.fma(m, ") else if (scaled) try writer.writeAll("m * ");
            try body.writeOperand(writer, output);
            if (j < tainted) try writer.writeAll(", taint)");
            try writer.writeAll(");\n");
        }
    }

    // ---- private ----

    /// Every node the outputs read that varies per element, operands first,
    /// depth first from each output in turn: a value is made near its use.
    fn ordered(body: Body, outputs: []const Node) Allocator.Error![]Node {
        const graph = body.graph;
        const arena = body.constants.arena;
        const state = try arena.alloc(enum(u8) { new, open, done }, graph.len());
        defer arena.free(state);
        @memset(state, .new);
        var order: std.ArrayList(Node) = .empty;
        var waiting: std.ArrayList(Node) = .empty;
        defer waiting.deinit(arena);
        for (outputs) |output| {
            try waiting.append(arena, output);
            while (waiting.pop()) |node| {
                const seen = &state[node.index()];
                if (seen.* == .done or graph.isUniform(node)) continue;
                if (seen.* == .open) {
                    seen.* = .done;
                    try order.append(arena, node);
                    continue;
                }
                seen.* = .open;
                try waiting.append(arena, node);
                const operands = graph.row(node).operands();
                for (0..operands.len) |k| if (operands[operands.len - 1 - k]) |operand| {
                    if (state[operand.index()] == .new) try waiting.append(arena, operand);
                };
            }
        }
        assert(order.items.len <= graph.len());
        return order.toOwnedSlice(arena);
    }

    /// Loads each potential the nodes of `order` read, and returns which:
    /// one bit per kernel unknown.
    fn writePotentials(body: Body, writer: *Writer, order: []const Node) Error!u64 {
        var read: u64 = 0;
        for (order) |node| {
            const row = body.graph.row(node);
            if (row.op != .branch and row.op != .potential) continue;
            read |= @as(u64, 1) << @intCast(row.a);
            if (row.op == .branch and body.columns.floating >> @intCast(row.a) & 1 != 0) read |= @as(u64, 1) << @intCast(body.columns.reference);
        }
        for (0..body.columns.unknowns) |unknown| {
            if (read >> @intCast(unknown) & 1 != 0) try writer.print("            const x{d} = L.load(in[{d}], i);\n", .{ unknown, unknown });
        }
        return read;
    }

    fn writeFused(body: Body, writer: *Writer, given: Fusion) Error!void {
        const product = body.graph.row(given.product).operands();
        try writer.writeAll(if (given.negate_product) "L.fma(-" else "L.fma(");
        try body.writeOperand(writer, product[0].?);
        try writer.writeAll(", ");
        try body.writeOperand(writer, product[1].?);
        try writer.writeAll(if (given.negate_rest) ", -" else ", ");
        try body.writeOperand(writer, given.rest);
        try writer.writeAll(")");
    }

    fn writeRow(body: Body, writer: *Writer, row: Row) Error!void {
        const columns = body.columns;
        const operands = row.operands();
        const open: []const u8 = switch (row.op) {
            .branch => {
                if (columns.floating >> @intCast(row.a) & 1 == 0) return writer.print("x{d}", .{row.a});
                return writer.print("x{d} - x{d}", .{ row.a, columns.reference });
            },
            .potential => return writer.print("x{d}", .{row.a}),
            .previous => return writer.print("L.load(in[{d}], i)", .{columns.unknowns + row.a}),
            .held => return writer.print("L.load(in[{d}], i)", .{columns.held[row.a]}),
            .neg => "-",
            .reciprocal => "L.con(1.0) / ",
            .sqrt => "@sqrt(",
            .exp => "L.exp(",
            .log => "L.log(",
            .both => "L.both(",
            .invert => "L.invert(",
            .pick => "L.pick(",
            .add, .sub, .mul, .less, .less_equal, .equal, .freeze => "",
            .constant, .truth, .card, .whole => unreachable, // uniform rows live in the table
        };
        try writer.writeAll(open);
        try body.writeOperand(writer, operands[0].?);
        const called = std.mem.endsWith(u8, open, "(");
        for (operands[1..]) |operand| if (operand) |node| {
            if (called) try writer.writeAll(", ") else try writer.print(" {s} ", .{operatorOf(row.op)});
            try body.writeOperand(writer, node);
        };
        if (called) try writer.writeAll(")");
    }

    fn writeOperand(body: Body, writer: *Writer, node: Node) Error!void {
        if (!body.graph.isUniform(node)) return writer.print("v{d}", .{node.index()});
        assert(!body.graph.row(node).op.isCondition()); // a decided condition picks at generation
        if (body.graph.constantOf(node)) |x| return writer.print("L.con({f})", .{Number{ .x = x }});
        try writer.print("L.con(k[{d}])", .{try body.constants.entry(node)});
    }
};

/// A sum with a product folded into it: `±(product) ± rest`.
const Fusion = struct { product: Node, rest: Node, negate_product: bool, negate_rest: bool };

const none_u32 = std.math.maxInt(u32);

/// An `f64` as an exact Zig literal.
const Number = struct {
    x: f64,

    pub fn format(self: Number, writer: *Writer) Writer.Error!void {
        if (std.math.isFinite(self.x)) return writer.print("{s}{x}", .{ if (self.x < 0) "-" else "", @abs(self.x) });
        try writer.print("@as(f64, @bitCast(@as(u64, 0x{x})))", .{@as(u64, @bitCast(self.x))});
    }
};

// ---- private ----

fn operatorOf(op: graph_file.Op) []const u8 {
    return switch (op) {
        .add => "+",
        .sub => "-",
        .mul => "*",
        .less => "<",
        .less_equal => "<=",
        .equal => "==",
        .both => "and",
        else => unreachable, // else: rows written as calls or prefixes
    };
}
