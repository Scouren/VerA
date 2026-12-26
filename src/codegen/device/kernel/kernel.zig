//! A planned device and a card shape (`shape.zig`) -> a straight-line
//! vector kernel as Zig text: every flag of the shape fixed, every
//! bias-dependent branch a select, the partials by vertex elimination, one
//! body per use (`transient`, `static`, `values`, `accept`, `limit`), each
//! generic over how many points it computes at once. The device's
//! contributions and charge sites become the currents and charges of the
//! unknowns the shape's cards leave free; those of the reference terminal
//! are minus the others' sum and are not computed. A device or a shape
//! with no straight line is refused with E0541, never approximated.
//! Cites: §1.3.1.2, §4.5.15, §5.6, §5.6.1.2, §5.6.1.3, §5.10.
//!
//! Contents:
//! - `pub fn emit(g: *Gen, shape_text: []const u8) Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Mir = @import("ir").Mir;
const Lowered = @import("ir").Lowered;
const codegen = @import("../codegen.zig");
const Gen = codegen.Gen;
const plan_topo = @import("../codegen/plan/topology.zig");
const vera_version = @import("kernels").vera_version;
const graph_file = @import("graph.zig");
const guards = @import("guards.zig");
const partials = @import("partials.zig");
const limits = @import("limits.zig");
const emit_file = @import("emit.zig");
const trace_file = @import("trace.zig");
const Shape = @import("shape.zig").Shape;
const Graph = graph_file.Graph;
const Node = graph_file.Node;
const Trace = trace_file.Trace;
const Net = trace_file.Net;

/// Everything the device's own generation can fail with; a refusal of the
/// kernel is a diagnostic and `Gen.any_fatal`.
pub const Error = codegen.Error;

const none_u32 = std.math.maxInt(u32);
const ground = @backingInt(Lowered.ground);

/// One output of a body: what it is of (`row`), and for a partial by what.
const Output = struct { node: Node, row: u32, column: u32 = 0 };

/// The kernel being written.
const Kernel = struct {
    g: *Gen,
    graph: *Graph,
    /// Why the last `error.Unsupported` was one.
    refused: []const u8 = "",
    /// The device unknown each kernel unknown is; ports first.
    unknowns: []u32 = &.{},
    net: Net = undefined,
    /// The latches some body reads, of all the device's (`allLatches`), ascending.
    kept: []const u32 = &.{},

    const Failure = graph_file.Error || emit_file.Error || Error;

    fn unsupported(k: *Kernel, why: []const u8) Failure {
        k.refused = why;
        return error.Unsupported;
    }

    fn write(k: *Kernel, shape: Shape) Failure!void {
        const g = k.g;
        try k.planNet(shape);
        var trace: Trace = try .init(g, k.graph, shape.cards, k.net, &k.refused);
        for (g.jobs.list) |job| switch (job.kind) {
            .resist, .react, .held, .limit_arg, .retained, .noise, .op_var => {},
            // §9.7.3 whether the model stops the run: the card says so, and a host asks it once, before any kernel.
            .status => if (!(try plan_topo.fixedValues(g.input(), false))[@backingInt(g.an.rv(g.lowered.status))]) return k.unsupported("a voltage may make it stop the run"),
            else => return k.unsupported("it keeps state the kernel does not advance"), // else: operators, events, tasks and tables
        };
        const currents = try k.sumCurrents(&trace);
        const charges = try k.sumCharges(&trace);
        const traced = try std.mem.concat(g.arena, Node, &.{ try nodesOf(g.arena, &.{ currents, charges }), try k.latches(&trace) });
        const settled = try guards.settle(k.graph, traced);
        for (currents, settled[0..currents.len]) |*current, node| current.node = node;
        for (charges, settled[currents.len..][0..charges.len]) |*charge, node| charge.node = node;
        const latched = settled[currents.len + charges.len ..];
        const limited = if (g.limits.calls.len == 0) &[_]Node{} else limits.point(&trace, @intCast(k.unknowns.len)) catch |failure| switch (failure) {
            error.OutOfMemory => |e| return e,
            error.Unsupported, error.CardsDisagree => &[_]Node{}, // the device's own `limit` serves
        };

        const leaves = try k.leafNodes();
        const both = try nodesOf(g.arena, &.{ currents, charges });
        const by_leaf = try partials.eliminate(k.graph, both, leaves);
        const alone = try nodesOf(g.arena, &.{currents});
        const static_by_leaf = try partials.eliminate(k.graph, alone, leaves);
        const conductances = try k.partialsOf(currents, by_leaf[0 .. currents.len * leaves.len]);
        const capacitances = try k.partialsOf(charges, by_leaf[currents.len * leaves.len ..]);
        const static_conductances = try k.staticPartials(conductances, currents, static_by_leaf);
        try k.floatsAlone(&.{ currents, charges, conductances, capacitances });

        const evaluated = try std.mem.concat(g.arena, Node, &.{ both, try nodesOf(g.arena, &.{ conductances, capacitances, static_conductances }), limited });
        k.kept = try k.readLatches(&trace, evaluated, latched);
        const accepted = try g.arena.alloc(Node, k.kept.len);
        for (accepted, k.kept) |*node, latch| node.* = latched[latch];
        var held_columns: std.ArrayList(u32) = .empty;
        for (trace.held.items) |held| try held_columns.append(g.arena, k.columnOf(held));
        var constants: emit_file.Constants = try .init(k.graph, g.arena);
        const computed = try std.mem.concat(g.arena, Node, &.{ evaluated, accepted });
        const body: emit_file.Body = .{ .graph = k.graph, .constants = &constants, .columns = .{
            .unknowns = @intCast(k.unknowns.len),
            .reference = k.net.reference,
            .floating = k.net.floating,
            .held = held_columns.items,
        }, .fusions = try .init(k.graph, g.arena, computed) };

        var bodies: std.Io.Writer.Allocating = .init(g.arena);
        const w = &bodies.writer;
        try w.writeAll("pub fn Kernel(comptime W: usize) type {\n    return struct {\n        const L = contract.Straight(W);\n");
        const Line = struct { name: []const u8, doc: []const u8, outputs: []const Node, scaled: bool, tainted: usize };
        for ([_]Line{
            .{ .name = "transient", .doc = "Currents, conductances, charges, capacitances.", .outputs = try nodesOf(g.arena, &.{ currents, conductances, charges, capacitances }), .scaled = true, .tainted = currents.len },
            .{ .name = "static", .doc = "Currents, conductances.", .outputs = try nodesOf(g.arena, &.{ currents, static_conductances }), .scaled = true, .tainted = currents.len },
            .{ .name = "values", .doc = "Currents, charges.", .outputs = both, .scaled = true, .tainted = currents.len },
            .{ .name = "accept", .doc = "The latches an accepted point leaves, in `latches` order.", .outputs = accepted, .scaled = false, .tainted = 0 },
            .{ .name = "limit", .doc = "The point to evaluate at: the inputs are the iterate, then the previous point.", .outputs = limited, .scaled = false, .tainted = 0 },
        }) |line| {
            if (line.outputs.len == 0) continue;
            try w.print("\n        /// {s}\n        pub noinline fn {s}(k: *const [constant_count]f64, in: [*]const [*]const f64, out: [*]const [*]f64, i: usize) void {{\n            @setEvalBranchQuota(1_000_000);\n            @setFloatMode(.strict);\n", .{ line.doc, line.name });
            const at = bodies.written().len;
            try body.write(w, line.outputs, line.scaled, line.tainted);
            if (std.mem.find(u8, bodies.written()[at..], "L.con(k[") == null) try w.writeAll("            _ = k;\n");
            try w.writeAll("        }\n");
        }
        try w.writeAll("    };\n}\n");
        try k.writeTables(shape, currents, conductances, charges, capacitances, constants, limited.len != 0);
        try g.w("{s}", .{bodies.written()});
    }

    /// The kernel's unknowns: every net the cards leave its own root, and
    /// which of them float with the reference: joined to it by
    /// contributions, none of which reaches ground.
    fn planNet(k: *Kernel, shape: Shape) Failure!void {
        const g = k.g;
        const lowered = g.lowered;
        if (g.topo.free_flows.len != 0 or lowered.port_probes.items.len != 0) return k.unsupported("it probes a branch current");
        const position = try g.arena.alloc(u32, g.names.n_u);
        var unknowns: std.ArrayList(u32) = .empty;
        for (shape.roots, position, 0..) |root, *into, unknown| {
            into.* = none_u32;
            if (shape.grounded[unknown]) continue;
            if (!isNet(lowered, root)) {
                if (root == unknown) return k.unsupported("a branch current stays an unknown");
                continue;
            }
            if (root == unknown) {
                into.* = @intCast(unknowns.items.len);
                try unknowns.append(g.arena, @intCast(unknown));
            }
        }
        for (shape.roots, position, 0..) |root, *into, unknown| {
            if (isNet(lowered, @intCast(unknown))) into.* = position[root];
        }
        if (unknowns.items.len > 64) return k.unsupported("it has more than 64 unknowns");
        k.unknowns = unknowns.items;
        // The nets each contribution joins, one group per floating net; ground's is last.
        const group = try g.arena.alloc(u32, unknowns.items.len + 1);
        for (group, 0..) |*of, unknown| of.* = @intCast(unknown);
        for (lowered.contributions.items) |c| {
            const ends = [2]u32{ @backingInt(c.hi), @backingInt(c.lo) };
            var joined: [2]u32 = undefined;
            for (&joined, ends) |*into, end| into.* = group[if (end == ground or shape.grounded[end]) unknowns.items.len else position[end]];
            for (group) |*of| if (of.* == joined[0]) {
                of.* = joined[1];
            };
        }
        const reference = position[shape.reference];
        const grounded = group[unknowns.items.len];
        if (group[reference] == grounded) return k.unsupported("its reference terminal is tied to ground");
        var floating: u64 = 0;
        for (group[0..unknowns.items.len], 0..) |of, unknown| {
            if (of == group[reference]) floating |= @as(u64, 1) << @intCast(unknown);
        }
        k.net = .{ .position = position, .grounded = shape.grounded, .reference = reference, .floating = floating };
        assert(k.net.floats(reference));
    }

    /// §5.6 the current leaving each kernel unknown but the reference, as
    /// the device's rows sum its contributions; the rows no contribution
    /// reaches on this shape left out.
    fn sumCurrents(k: *Kernel, trace: *Trace) Failure![]Output {
        const g = k.g;
        const sums = try g.arena.alloc(Node, k.unknowns.len);
        @memset(sums, try k.graph.constant(0));
        for (g.lowered.contributions.items, 0..) |c, i| {
            if (c.kind == .indirect) return k.unsupported("an indirect contribution");
            if (c.access == .flow) {
                if (plan_topo.flowOnlySignalFlowNet(g.input(), c) != null) return k.unsupported("a signal-flow net");
                if (plan_topo.flowIsMerged(g.input(), i)) continue; // its switch branch stamps it
                try k.stamp(sums, c, try trace.node(c.resist_val));
                continue;
            }
            // §5.6.1.3 a branch the cards short is gone; one they open
            // carries its partner's flow.
            const flag = switch (plan_topo.retention(g.input(), c)) {
                .runtime => |flag| flag,
                .off => continue,
                .on => return k.unsupported("a potential source"),
            };
            const shorted = try k.graph.decided(try trace.condition(flag)) orelse return k.unsupported("a switch branch the card does not decide");
            if (shorted) {
                if (k.rowOf(@backingInt(c.hi)) != k.rowOf(@backingInt(c.lo))) return k.unsupported("a potential source");
                continue;
            }
            const partner = plan_topo.switchFlowOf(g.input(), i) orelse continue;
            const flow = g.lowered.contributions.items[partner];
            const value = try trace.node(flow.resist_val);
            try k.stamp(sums, c, switch (plan_topo.retention(g.input(), flow)) {
                .off => continue,
                .on => value,
                .runtime => |kept| try k.graph.pick(try trace.condition(kept), value, try k.graph.constant(0)),
            });
        }
        return k.rowsOf(sums);
    }

    /// Adds `value` into the row of `c.hi` and takes it from `c.lo`'s (§1.3.1.2).
    fn stamp(k: *Kernel, sums: []Node, c: Lowered.Contribution, value: Node) Failure!void {
        const hi = k.rowOf(@backingInt(c.hi));
        const lo = k.rowOf(@backingInt(c.lo));
        if (hi == lo) return; // merged ends
        if (hi != none_u32) sums[hi] = try k.graph.add(sums[hi], value);
        if (lo != none_u32) sums[lo] = try k.graph.sub(sums[lo], value);
    }

    /// The kernel unknown net `end` of the device is, `none_u32` for ground.
    fn rowOf(k: *const Kernel, end: u32) u32 {
        return if (end == ground or k.net.grounded[end]) none_u32 else k.net.position[end];
    }

    /// §5.6.1.2 the charge of each kernel unknown but the reference: its
    /// sites', signed as the device stamps them.
    fn sumCharges(k: *Kernel, trace: *Trace) Failure![]Output {
        const g = k.g;
        const sums = try g.arena.alloc(Node, k.unknowns.len);
        @memset(sums, try k.graph.constant(0));
        for (g.qs.stamps) |given| {
            if (k.net.grounded[given.row]) continue;
            const row = k.net.position[given.row];
            if (row == none_u32) return k.unsupported("a flux");
            assert(@abs(given.sign) == 1); // a site enters a row once
            const site = try trace.node(g.lowered.charge_sites.items[g.qs.sites[given.slot]].final);
            sums[row] = if (given.sign > 0) try k.graph.add(sums[row], site) else try k.graph.sub(sums[row], site);
        }
        return k.rowsOf(sums);
    }

    /// The rows of `sums` that are not zero on this shape, but the reference's.
    fn rowsOf(k: *const Kernel, sums: []const Node) Failure![]Output {
        var rows: std.ArrayList(Output) = .empty;
        for (sums, 0..) |sum, unknown| {
            if (unknown == k.net.reference or k.graph.isZero(sum)) continue;
            try rows.append(k.g.arena, .{ .node = sum, .row = @intCast(unknown) });
        }
        return rows.items;
    }

    /// What an accepted point leaves in each latch (`contract.StateCtlOp`'s
    /// `.commit`): §5.6.1.2 the operands and the charge bases with this
    /// step's share added, then §5.10 the held variables' final values.
    fn latches(k: *Kernel, trace: *Trace) Failure![]Node {
        const g = k.g;
        var list: std.ArrayList(Node) = .empty;
        for (g.core.prev_vals) |value| try list.append(g.arena, try trace.node(value));
        for (g.core.acc_vals, 0..) |value, at| {
            const base = try trace.holding(.{ .kind = .path_acc, .index = @intCast(at) });
            try list.append(g.arena, try k.graph.add(base, try trace.node(value)));
        }
        for (g.lowered.held_vars.items) |held| {
            if (held.array != .none or (held.ty != .real and held.ty != .integer)) return k.unsupported("a held array or string");
            try list.append(g.arena, try trace.node(held.final));
        }
        return list.items;
    }

    /// The latches an evaluation of this shape reads, or that a latch it
    /// reads is made of, ascending: the rest a host would carry for nothing.
    /// The noise densities stay the device's and read the `Instance`, so what
    /// they read is kept as well, and everything where one cannot be followed.
    fn readLatches(k: *Kernel, trace: *Trace, evaluated: []const Node, latched: []const Node) Failure![]const u32 {
        const arena = k.g.arena;
        var kept: std.ArrayList(u32) = .empty;
        var outputs: std.ArrayList(Node) = .empty;
        try outputs.appendSlice(arena, evaluated);
        const followed = if (k.densities(trace, &outputs)) true else |failure| switch (failure) {
            error.Unsupported, error.CardsDisagree => false,
            else => |e| return e, // else: memory and the writer's own
        };
        const read = try arena.alloc(bool, latched.len);
        @memset(read, !followed);
        // A latch joins once, so a pass that adds none ends it.
        var grew = followed;
        for (0..latched.len + 1) |_| {
            if (!grew) break;
            grew = false;
            const marks = try partials.reached(k.graph, arena, outputs.items);
            for (marks, k.graph.rows.items(.op), k.graph.rows.items(.a)) |marked, op, position| {
                if (!marked or op != .held) continue;
                const latch = k.latchOf(trace.held.items[position]) orelse continue;
                if (read[latch]) continue;
                read[latch] = true;
                try outputs.append(arena, latched[latch]);
                grew = true;
            }
        }
        assert(!grew);
        for (read, 0..) |is, latch| if (is) try kept.append(arena, @intCast(latch));
        return kept.items;
    }

    /// Adds what every contribution's noise densities are computed from (§4.6.4).
    fn densities(k: *Kernel, trace: *Trace, outputs: *std.ArrayList(Node)) Failure!void {
        for (k.g.lowered.contributions.items) |c| for (c.noise_srcs) |source| {
            for ([_]Mir.Value{ source.pwr, source.exp }) |value| try outputs.append(k.g.arena, try trace.node(value));
            // A coefficient the card fixes reads no latch, and followed it would be one more condition on
            // the cards the kernel admits.
            if (!k.g.sinv.invariant[@backingInt(k.g.an.rv(source.coeff))]) try outputs.append(k.g.arena, try trace.node(source.coeff));
            for (source.table) |value| try outputs.append(k.g.arena, try trace.node(value));
        };
    }

    /// Which of the device's latches a held value is; null for the multiplier.
    fn latchOf(k: *const Kernel, held: trace_file.Held) ?u32 {
        const prev: u32 = @intCast(k.g.core.prev_vals.len);
        const acc: u32 = @intCast(k.g.core.acc_vals.len);
        return switch (held.kind) {
            .multiplier => null,
            .path_prev => held.index,
            .path_acc => prev + held.index,
            .variable => prev + acc + held.index,
        };
    }

    /// The column a held value is read from: the multiplier after the
    /// unknowns, then the kept latches in order; none for one no body reads.
    fn columnOf(k: *const Kernel, held: trace_file.Held) u32 {
        const first: u32 = @intCast(k.unknowns.len);
        const latch = k.latchOf(held) orelse return first;
        const position = std.mem.findScalar(u32, k.kept, latch) orelse return none_u32;
        return first + 1 + @as(u32, @intCast(position));
    }

    /// The voltages the kernel differentiates by: every unknown but the reference.
    fn leafNodes(k: *Kernel) Failure![]Node {
        var leaves: std.ArrayList(Node) = .empty;
        for (0..k.unknowns.len) |unknown| {
            if (unknown != k.net.reference) try leaves.append(k.g.arena, try k.graph.leaf(.branch, @intCast(unknown)));
        }
        return leaves.items;
    }

    /// The partials of `rows` that are not zero, row by row.
    fn partialsOf(k: *const Kernel, rows: []const Output, by_leaf: []const Node) Failure![]Output {
        const leaf_count = k.unknowns.len - 1;
        assert(by_leaf.len == rows.len * leaf_count);
        var list: std.ArrayList(Output) = .empty;
        for (rows, 0..) |row, at| for (by_leaf[at * leaf_count ..][0..leaf_count], 0..) |partial, leaf| {
            if (k.graph.isZero(partial)) continue;
            const column: u32 = @intCast(leaf + @intFromBool(leaf >= k.net.reference));
            try list.append(k.g.arena, .{ .node = partial, .row = row.row, .column = column });
        };
        return list.items;
    }

    /// The entries of `wanted` out of the currents' own elimination, which
    /// shares no work with the charges'.
    fn staticPartials(k: *const Kernel, wanted: []const Output, rows: []const Output, by_leaf: []const Node) Failure![]Output {
        const list = try k.g.arena.dupe(Output, wanted);
        for (list) |*output| {
            const row = for (rows, 0..) |row, at| {
                if (row.row == output.row) break at;
            } else unreachable; // `wanted` came from `rows`
            const leaf = output.column - @intFromBool(output.column > k.net.reference);
            output.node = by_leaf[row * (k.unknowns.len - 1) + leaf];
        }
        return list;
    }

    /// Refuses a kernel that reads a floating net's potential other than
    /// in a difference: the reference's row would not be minus the others'.
    fn floatsAlone(k: *Kernel, lists: []const []const Output) Failure!void {
        const marks = try partials.reached(k.graph, k.g.arena, try nodesOf(k.g.arena, lists));
        for (marks, k.graph.rows.items(.op)) |marked, op| {
            if (marked and op == .potential) return k.unsupported("it reads a terminal's own potential");
        }
    }

    /// Writes what a host needs beside the bodies: the unknowns, the
    /// outputs' places, the latches and the set-up program.
    fn writeTables(k: *Kernel, shape: Shape, rows: []const Output, conductances: []const Output, charges: []const Output, capacitances: []const Output, constants: emit_file.Constants, limited: bool) Failure!void {
        const g = k.g;
        var text: std.Io.Writer.Allocating = .init(g.arena);
        const w = &text.writer;
        try w.print(
            \\//! Generated by VerA (`vera --emit-zig --kernel`): a straight-line kernel
            \\//! of `{s}` for one card shape. Hosts read `contract.Straight`'s doc and
            \\//! docs/host/kernels.md.
            \\
            \\const contract = @import("contract");
            \\
            \\pub const vera_version = "{s}";
            \\/// The device unknown each kernel unknown is.
            \\pub const unknowns = [_]u8{{
        , .{ g.mir.name, vera_version });
        for (k.unknowns) |unknown| try w.print(" {d},", .{unknown});
        try w.writeAll(" };\n/// Per device unknown, the one the shape's cards merge it into.\n");
        if (std.mem.findScalar(bool, shape.grounded, true) != null) try w.writeAll("/// 255 for one they hold at ground, which is no unknown here.\n");
        try w.writeAll("pub const roots = [_]u8{");
        for (shape.roots, shape.grounded) |root, held| try w.print(" {d},", .{if (held) std.math.maxInt(u8) else root});
        try w.print(
            \\ }};
            \\/// The unknown whose row and column are not computed: minus the sum of
            \\/// the others' over `floating`, one bit per unknown.
            \\pub const reference: u8 = {d};
            \\pub const floating: u64 = 0x{x};
            \\/// Whether `Kernel` has `limit`; a device that limits without it keeps its own.
            \\pub const limits = {};
            \\
        , .{ k.net.reference, k.net.floating, limited });
        for ([_][]const u8{ "currents", "charges" }, [_][]const Output{ rows, charges }) |name, list| {
            try w.print("/// The unknowns whose {s} are computed.\npub const {s} = [_]u8{{", .{ name, name });
            for (list) |output| try w.print(" {d},", .{output.row});
            try w.writeAll(" };\n");
        }
        for ([_][]const u8{ "conductances", "capacitances" }, [_][]const Output{ conductances, capacitances }) |name, list| {
            try w.print("/// The partials computed: row, column.\npub const {s} = [_][2]u8{{", .{name});
            for (list) |output| try w.print(" .{{ {d}, {d} }},", .{ output.row, output.column });
            try w.writeAll(" };\n");
        }
        try w.writeAll("/// The `Instance` fields an evaluation of this shape reads back, in the order of its input and `accept` columns.\npub const latches = [_][]const u8{");
        const prev = g.core.prev_vals.len;
        const latches_end = prev + g.core.acc_vals.len;
        for (k.kept) |latch| {
            if (latch < prev) try w.print(" \"pb__{d}\",", .{latch}) else if (latch < latches_end) try w.print(" \"pq__{d}\",", .{latch - prev}) else try w.print(" \"{s}\",", .{g.names.held_names[latch - latches_end]});
        }
        try w.print(
            \\ }};
            \\/// Entries of the card's table.
            \\pub const constant_count = {d};
            \\
            \\/// Fills the table of a card `setup` prepared, and returns whether the
            \\/// kernel is this card's: every value and decision it was generated on holds.
            \\pub fn setup(model: anytype, k: *[constant_count]f64) bool {{
            \\    @setEvalBranchQuota(1_000_000);
            \\    @setFloatMode(.strict);
            \\
        , .{constants.nodes.items.len});
        try constants.writeSetup(w);
        try w.writeAll(
            \\}
            \\
            \\const One = contract.Straight(1);
            \\
            \\fn exponential(x: f64) f64 {
            \\    return One.exp(@splat(x))[0];
            \\}
            \\
            \\fn logarithm(x: f64) f64 {
            \\    return One.log(@splat(x))[0];
            \\}
            \\
            \\
        );
        try g.w("{s}", .{text.written()});
    }
};

/// Writes the kernel of `shape_text`'s cards into `g.out`. Asserts that the
/// device is planned and nothing was written. On a refusal it reports
/// E0541, sets `g.any_fatal` and leaves a `@compileError`.
pub fn emit(g: *Gen, shape_text: []const u8) Error!void {
    assert(g.out.items.len == 0);
    const flags: u32 = @intCast(g.su.vals.len - g.su.real - g.su.int);
    const shape = Shape.parse(g.arena, shape_text, g.names.n_u, g.su.real, g.su.int, flags) catch |failure| switch (failure) {
        error.OutOfMemory => |e| return e,
        error.BadShape => return refuse(g, "the shape file was written for another device or another VerA"),
    };
    var graph: Graph = .init(g.arena, @intCast(shape.cards.len), shape.units);
    var kernel: Kernel = .{ .g = g, .graph = &graph };
    kernel.write(shape) catch |failure| switch (failure) {
        error.OutOfMemory, error.DomainErrors, error.UnsupportedParameterDefault => |e| return e,
        error.WriteFailed => return error.OutOfMemory, // the writer only allocates
        error.CardsDisagree => return refuse(g, "its cards take different arms of one branch"),
        error.Unsupported => return refuse(g, if (kernel.refused.len != 0) kernel.refused else "a power whose exponent is a whole number on some cards"),
    };
    assert(g.out.items.len != 0);
}

// ---- private ----

fn refuse(g: *Gen, why: []const u8) Error!void {
    if (g.diags) |bag| try bag.add(.codegen, .E0541, g.lowered.tokenSpan(0), "no straight-line kernel of `{s}`: {s}", .{ g.mir.name, why });
    g.any_fatal = true;
    g.out.clearRetainingCapacity();
    try g.w("comptime {{\n    @compileError(\"no straight-line kernel\");\n}}\n", .{});
}

/// Whether device unknown `unknown` is a net: the branch flows follow the
/// nodes in `U` (§5.4.2), and an operator's state or a port's flow is a
/// node of its own kind.
fn isNet(lowered: *const Lowered, unknown: u32) bool {
    return unknown < lowered.nodes.len and lowered.nodes.items(.kind)[unknown] == .net;
}

fn nodesOf(arena: std.mem.Allocator, lists: []const []const Output) std.mem.Allocator.Error![]Node {
    var nodes: std.ArrayList(Node) = .empty;
    for (lists) |list| for (list) |output| try nodes.append(arena, output.node);
    return nodes.items;
}
