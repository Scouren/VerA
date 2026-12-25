//! The device's MIR, seen from one value, as expressions of `graph.zig`: a
//! `Mir.Value` in, its `Node` for one shape out. The setup roots, the
//! unknowns, the latches and the host's fields are leaves; a phi is the
//! select its controlling branches make between the arms that reach it, and
//! an arm the card rules out is never read. Values are made on demand, so
//! a construct with no straight-line form refuses the kernel only when an
//! output needs it.
//! Cites: §3.2, §4.2, §4.3, §4.5.14, §4.6.1, §5.6.1.2, §5.8, §5.9, §5.10, §9.15.
//!
//! Contents:
//! - `pub const Card = struct`: one card's values, as `Model.su` holds them.
//! - `pub const Trace = struct`
//!   - `pub fn init(g: *Gen, graph: *Graph, cards: []const Card, net: Net, refused: *[]const u8) Error!Trace`
//!   - `pub fn node(trace: *Trace, target: Mir.Value) Error!Node`
//!   - `pub fn condition(trace: *Trace, target: Mir.Value) Error!Node`
//!   - `pub fn holding(trace: *Trace, wanted: Held) Error!Node`
//! - `pub const Net = struct`: which unknown of the kernel each unknown of the device is; `floats`.
//! - `pub const Held = struct`: a value an element holds between evaluations.

const std = @import("std");
const assert = std.debug.assert;
const Mir = @import("ir").Mir;
const Analysis = @import("prove").Analysis;
const Gen = @import("../Gen.zig");
const call = @import("../codegen/call.zig");
const graph_file = @import("graph.zig");
const partials = @import("partials.zig");
const Graph = graph_file.Graph;
const Node = graph_file.Node;
const Leaf = graph_file.Leaf;
const Error = graph_file.Error;

/// One card of the shape: what `setup` left in its `Model.su`, and the
/// fields `eval` reads beside it.
pub const Card = struct {
    reals: []const f64,
    integers: []const f64,
    flags: []const f64,
    gmin: f64,
    temperature: f64,
    /// Every parameter by its field of `Model`, as the card gives it.
    parameters: []const Parameter = &.{},

    pub const Parameter = struct { name: []const u8, value: f64 };
};

/// The kernel's unknowns: the device's, merged as the shape's cards
/// collapse them. `position[u]` is the kernel unknown of device unknown
/// `u`; `floating` holds one bit per kernel unknown whose potential enters
/// only as a difference from the one at `reference`.
pub const Net = struct {
    position: []const u32,
    /// Per device unknown, whether the cards hold it at ground: it has no position and reads 0.
    grounded: []const bool,
    reference: u32,
    floating: u64,

    /// Whether kernel unknown `unknown` is a voltage against the reference.
    pub fn floats(net: Net, unknown: u32) bool {
        assert(unknown < 64);
        return net.floating >> @intCast(unknown) & 1 != 0;
    }
};

/// A value an element holds between evaluations, by its `Instance` field.
pub const Held = struct {
    kind: enum { path_prev, path_acc, variable, multiplier },
    /// Its position in the plan's list of that kind; 0 for the multiplier.
    index: u32,
};

/// The values traced so far. Everything lives in the graph's arena.
pub const Trace = struct {
    g: *Gen,
    graph: *Graph,
    cards: []const Card,
    net: Net,
    /// Per `Mir.Value`, its node, or `none_u32`.
    known: []u32,
    /// The values the traced ones hold between evaluations, by the
    /// position their `held` leaf carries.
    held: std.ArrayList(Held) = .empty,
    /// Where the construct an `error.Unsupported` met is named, for the
    /// refusal's message.
    refused: *[]const u8,

    /// Asserts that every card has the plan's setup roots.
    pub fn init(g: *Gen, graph: *Graph, cards: []const Card, net: Net, refused: *[]const u8) Error!Trace {
        assert(cards.len == graph.card_count);
        assert(net.position.len == g.names.n_u);
        for (cards) |card| assert(card.reals.len == g.su.real and card.integers.len == g.su.int);
        const known = try graph.arena.alloc(u32, g.an.nv);
        @memset(known, none_u32);
        return .{ .g = g, .graph = graph, .cards = cards, .net = net, .known = known, .refused = refused };
    }

    /// `target` as a number.
    pub fn node(trace: *Trace, target: Mir.Value) Error!Node {
        const traced = try trace.resolve(target);
        if (!trace.graph.row(traced).op.isCondition()) return traced;
        return trace.graph.pick(traced, try trace.graph.constant(1), try trace.graph.constant(0));
    }

    /// `target`, an integer, as whether it is nonzero.
    pub fn condition(trace: *Trace, target: Mir.Value) Error!Node {
        return trace.truthOf(try trace.resolve(target));
    }

    /// The leaf of a held value, known or new.
    pub fn holding(trace: *Trace, wanted: Held) Error!Node {
        const position = for (trace.held.items, 0..) |known, k| {
            if (known.kind == wanted.kind and known.index == wanted.index) break k;
        } else trace.held.items.len;
        if (position == trace.held.items.len) try trace.held.append(trace.graph.arena, wanted);
        return trace.graph.leaf(.held, @intCast(position));
    }

    // ---- private ----

    /// What one attempt at a value came to: its node, or a value it needs first.
    const Step = union(enum) { node: Node, wait: Mir.Value };

    /// The node of `target`, tracing what it needs first. A worklist, so a
    /// chain of statements as long as the source is traced on a bounded stack.
    fn resolve(trace: *Trace, target: Mir.Value) Error!Node {
        const wanted = trace.g.an.rv(target);
        var waiting: std.ArrayList(Mir.Value) = .empty;
        try waiting.append(trace.graph.arena, wanted);
        while (waiting.last()) |value| {
            assert(waiting.items.len <= trace.g.an.nv + 1); // each waits on a value not yet known
            if (trace.lookup(value) == null) switch (try trace.attempt(value)) {
                .wait => |needed| {
                    if (std.mem.findScalar(Mir.Value, waiting.items, needed) != null) return trace.refuse("a loop whose count the card does not fix");
                    try waiting.append(trace.graph.arena, needed);
                    continue;
                },
                .node => |made| trace.known[@backingInt(value)] = made.index(),
            };
            _ = waiting.pop();
        }
        return trace.lookup(wanted).?;
    }

    fn lookup(trace: *const Trace, value: Mir.Value) ?Node {
        const position = trace.known[@backingInt(value)];
        return if (position == none_u32) null else @fromBackingInt(position);
    }

    fn refuse(trace: *Trace, what: []const u8) Error {
        assert(what.len != 0);
        trace.refused.* = what;
        return error.Unsupported;
    }

    /// One attempt at `value`: a leaf, or its operation over operands that
    /// are all known, or the first operand that is not.
    fn attempt(trace: *Trace, value: Mir.Value) Error!Step {
        const g = trace.g;
        const graph = trace.graph;
        assert(g.an.rv(value) == value);
        if (g.su.vals.len != 0 and g.su.idx[@backingInt(value)] != none_u32) return .{ .node = try trace.root(value) };
        const inst = switch (g.mir.valueDef(value)) {
            .undef => return .{ .node = try graph.constant(0) },
            .float_const => |x| return .{ .node = try graph.constant(x) },
            .int_const => |x| return .{ .node = try graph.constant(@floatFromInt(x)) },
            .block_param => |unknown| {
                const position = trace.net.position[unknown];
                if (trace.net.grounded[unknown]) return .{ .node = try graph.constant(0) };
                if (position == none_u32) return trace.refuse("a branch current");
                return .{ .node = try graph.leaf(if (trace.net.floats(position)) .potential else .branch, position) };
            },
            .param_ref => |parameter| return .{ .node = try trace.given(parameter) },
            .str_const => return trace.refuse("a string"),
            .inst_result => |inst| inst,
        };
        switch (g.mir.instData(inst)) {
            .unary => |d| {
                const a = trace.lookup(g.an.rv(d.operand)) orelse return .{ .wait = g.an.rv(d.operand) };
                return .{ .node = try trace.unary(g.mir.instOp(inst), a, d.operand) };
            },
            .binary => |d| {
                const a = trace.lookup(g.an.rv(d.lhs)) orelse return .{ .wait = g.an.rv(d.lhs) };
                const b = trace.lookup(g.an.rv(d.rhs)) orelse return .{ .wait = g.an.rv(d.rhs) };
                return .{ .node = try trace.binary(g.mir.instOp(inst), a, b) };
            },
            .ternary => |d| {
                const asked = trace.lookup(g.an.rv(d.cond)) orelse return .{ .wait = g.an.rv(d.cond) };
                return trace.select(try trace.truthOf(asked), g.an.rv(d.then_val), g.an.rv(d.else_val));
            },
            .phi => return trace.phi(inst),
            .call => |d| return trace.called(d.callee, d.args),
            .anew, .load, .store => return trace.refuse("an array"),
            .branch, .jump => unreachable, // a terminator has no result
        }
    }

    /// The leaf of a setup root, with its value on every card.
    fn root(trace: *Trace, value: Mir.Value) Error!Node {
        const g = trace.g;
        const k = g.su.idx[@backingInt(value)];
        const def = g.mir.valueDef(value);
        const flag = def == .inst_result and Mir.opcode.get(g.mir.instOp(def.inst_result)).bool01;
        const real = g.an.vty[@backingInt(value)] == .real;
        var values: [graph_file.cards_max]f64 = undefined;
        for (values[0..trace.cards.len], trace.cards) |*into, card| {
            into.* = if (real) card.reals[k] else if (flag) card.flags[k] else card.integers[k];
        }
        const leaf: Leaf = if (real) .real(k) else if (flag) .flag(k) else .integer(k);
        return trace.graph.card(leaf, values[0..trace.cards.len]);
    }

    /// The leaf of parameter `index` of the device, which `eval` reads as the card gives it.
    fn given(trace: *Trace, index: u32) Error!Node {
        const g = trace.g;
        const graph = trace.graph;
        const name = g.names.p_names[index];
        const kind = Analysis.tyOfParam(g.lowered.params.items[index].ty);
        if (kind != .real and kind != .int) return trace.refuse("a parameter that is no number");
        var values: [graph_file.cards_max]f64 = undefined;
        for (values[0..trace.cards.len], trace.cards) |*into, card| {
            into.* = for (card.parameters) |parameter| {
                if (std.mem.eql(u8, parameter.name, name)) break parameter.value;
            } else return trace.refuse(try std.fmt.allocPrint(graph.arena, "the shape file has no parameter `{s}`", .{name}));
        }
        const k = for (graph.parameters.items, 0..) |known, at| {
            if (std.mem.eql(u8, known.name, name)) break at;
        } else graph.parameters.items.len;
        if (k == graph.parameters.items.len) try graph.parameters.append(graph.arena, .{ .name = name, .is_integer = kind == .int });
        return graph.card(.parameter(@intCast(k)), values[0..trace.cards.len]);
    }

    /// A number as whether it is nonzero.
    fn truthOf(trace: *Trace, traced: Node) Error!Node {
        const graph = trace.graph;
        if (graph.row(traced).op.isCondition()) return traced;
        return graph.invert(try graph.equal(traced, try graph.constant(0)));
    }

    /// `asked ? kept : other`, an arm the card rules out never traced.
    fn select(trace: *Trace, asked: Node, kept: Mir.Value, other: Mir.Value) Error!Step {
        const graph = trace.graph;
        if (try graph.decided(asked)) |holds| {
            const arm = if (holds) kept else other;
            return if (trace.lookup(arm)) |known| .{ .node = known } else .{ .wait = arm };
        }
        const a = trace.lookup(kept) orelse return .{ .wait = kept };
        const b = trace.lookup(other) orelse return .{ .wait = other };
        return .{ .node = try graph.pick(asked, try trace.number(a), try trace.number(b)) };
    }

    /// A node where a number is wanted: a condition is 0 or 1.
    fn number(trace: *Trace, traced: Node) Error!Node {
        if (!trace.graph.row(traced).op.isCondition()) return traced;
        return trace.graph.pick(traced, try trace.graph.constant(1), try trace.graph.constant(0));
    }

    /// `op` over one operand; `operand` is the value `a` came from.
    fn unary(trace: *Trace, op: Mir.Opcode, a0: Node, operand: Mir.Value) Error!Node {
        const graph = trace.graph;
        if (op == .lognot) return graph.invert(try trace.truthOf(a0));
        const a = try trace.number(a0);
        const zero = try graph.constant(0);
        return switch (op) {
            .fneg, .ineg => graph.neg(a),
            .sqrt => graph.function(.sqrt, a),
            .exp => graph.function(.exp, a),
            .ln => graph.function(.log, a),
            .log10 => graph.mul(try graph.function(.log, a), try graph.constant(1.0 / @log(10.0))),
            .tanh => graph.tanh(a),
            .fabs, .iabs => graph.pick(try graph.less(zero, a), a, try graph.neg(a)),
            .if_cast, .opt_barrier => a,
            .dstop => graph.freeze(a),
            .path_prev, .path_acc => trace.latch(op, operand),
            else => trace.refuse(@tagName(op)), // else: no table-free vector form, or an integer operation on the solve
        };
    }

    fn binary(trace: *Trace, op: Mir.Opcode, a0: Node, b0: Node) Error!Node {
        const graph = trace.graph;
        switch (op) {
            .logand => return graph.both(try trace.truthOf(a0), try trace.truthOf(b0)),
            .logor => return graph.either(try trace.truthOf(a0), try trace.truthOf(b0)),
            else => {}, // else: over numbers, below
        }
        const a = try trace.number(a0);
        const b = try trace.number(b0);
        return switch (op) {
            .fadd => graph.add(a, b),
            .fsub => trace.difference(a, b),
            .fmul => graph.mul(a, b),
            .fdiv => graph.div(a, b),
            .pow => graph.power(a, b),
            .flt, .ilt => graph.less(a, b),
            .fgt, .igt => graph.less(b, a),
            .fle, .ile => graph.lessEqual(a, b),
            .fge, .ige => graph.lessEqual(b, a),
            .feq, .ieq => graph.equal(a, b),
            .fne, .ine => graph.invert(try graph.equal(a, b)),
            // `zMin`, `zMax`: the first operand on a tie or a NaN beside it.
            .fmin, .imin => graph.pick(try graph.less(a, b), a, b),
            .fmax, .imax => graph.pick(try graph.less(b, a), a, b),
            else => trace.refuse(@tagName(op)), // else: no straight-line form
        };
    }

    /// `a - b`; between two potentials, the kernel's own branch voltages.
    fn difference(trace: *Trace, a: Node, b: Node) Error!Node {
        const graph = trace.graph;
        const ra = graph.row(a);
        const rb = graph.row(b);
        if (ra.op != .potential or rb.op != .potential) return graph.sub(a, b);
        if (!trace.net.floats(ra.a) or !trace.net.floats(rb.a)) return graph.sub(a, b);
        return graph.sub(try trace.branch(ra.a), try trace.branch(rb.a));
    }

    /// Floating unknown `unknown` against the reference.
    fn branch(trace: *Trace, unknown: u32) Error!Node {
        if (unknown == trace.net.reference) return trace.graph.constant(0);
        return trace.graph.leaf(.branch, unknown);
    }

    /// §5.6.1.2 the latch of `operand`, which the plan gave a field.
    fn latch(trace: *Trace, op: Mir.Opcode, operand: Mir.Value) Error!Node {
        const list = if (op == .path_prev) trace.g.core.prev_vals else trace.g.core.acc_vals;
        const k = std.mem.findScalar(Mir.Value, list, trace.g.an.rv(operand)).?; // `plan_core.plan` queued every site
        return trace.holding(.{ .kind = if (op == .path_prev) .path_prev else .path_acc, .index = @intCast(k) });
    }

    /// A phi: the value on the edge taken, chosen by the branches between
    /// its block's immediate dominator and the block. Blocks are answered
    /// from the join backwards, so each region is walked once.
    fn phi(trace: *Trace, inst: Mir.Inst) Error!Step {
        const g = trace.g;
        const join: u32 = @backingInt(g.mir.instBlock(inst));
        if (g.an.is_loop[join]) return trace.refuse("a loop whose count the card does not fix");
        const arena = trace.graph.arena;
        const answers = try arena.alloc(u32, g.an.nb);
        defer arena.free(answers);
        @memset(answers, none_u32);
        var waiting: std.ArrayList(u32) = .empty;
        defer waiting.deinit(arena);
        const from = g.an.idom[join];
        try waiting.append(arena, from);
        while (waiting.last()) |block| {
            assert(waiting.items.len <= g.an.nb); // the region is acyclic, so no block waits twice
            if (g.an.is_loop[block]) return trace.refuse("a loop whose count the card does not fix");
            const successors = g.an.succsOf(block);
            if (successors.len == 0) return trace.refuse("a branch that leaves the model");
            const term = g.mir.instData(g.an.term[block]);
            const taken: ?bool = if (term == .branch) asked: {
                const cond = g.an.rv(term.branch.cond);
                const traced = trace.lookup(cond) orelse return .{ .wait = cond };
                break :asked try trace.graph.decided(try trace.truthOf(traced));
            } else true;
            var arms: [2]Node = undefined;
            const more = for (successors, 0..) |next, side| {
                if (taken) |holds| if (term == .branch and side != @intFromBool(!holds)) continue;
                if (next == join) {
                    const incoming = g.an.rv(g.mir.phiIn(inst, @fromBackingInt(block)).?);
                    const traced = trace.lookup(incoming) orelse return .{ .wait = incoming };
                    arms[side] = try trace.number(traced);
                } else if (answers[next] != none_u32) {
                    arms[side] = @fromBackingInt(answers[next]);
                } else break next;
            } else null;
            if (more) |next| {
                try waiting.append(arena, next);
                continue;
            }
            const answer = if (taken) |holds| arms[if (term == .branch) @intFromBool(!holds) else 0] else picked: {
                const asked = try trace.truthOf(trace.lookup(g.an.rv(term.branch.cond)).?);
                break :picked try trace.graph.pick(asked, arms[0], arms[1]);
            };
            answers[block] = answer.index();
            _ = waiting.pop();
        }
        return .{ .node = @fromBackingInt(answers[from]) };
    }

    /// The calls `eval` makes that are not a state machine's: the ones a
    /// kernel's host fixes (no noise, a DC-shaped analysis, no first step),
    /// `ddx`, and the held and host values.
    fn called(trace: *Trace, callee: Mir.Callee, args: []const Mir.Value) Error!Step {
        const g = trace.g;
        const graph = trace.graph;
        switch (callee) {
            .limexp, .@"$exp", .@"$ln", .@"$sqrt" => {
                const a = trace.lookup(g.an.rv(args[0])) orelse return .{ .wait = g.an.rv(args[0]) };
                return .{
                    .node = try graph.function(switch (callee) {
                        .@"$ln" => .log,
                        .@"$sqrt" => .sqrt,
                        else => .exp, // else: the outer arm's two exponentials
                    }, a),
                };
            },
            // §4.5.15 the host has limited the point already.
            .@"$limit" => {
                const probe = g.an.rv(args[0]);
                return if (trace.lookup(probe)) |known| .{ .node = known } else .{ .wait = probe };
            },
            .ddx => {
                const operand = g.an.rv(args[0]);
                const a = trace.lookup(operand) orelse return .{ .wait = operand };
                const unknown = g.an.foldConst(args[1], true) orelse return trace.refuse("ddx of an unknown that varies");
                return .{ .node = try trace.derivative(try trace.number(a), operand, @intFromFloat(unknown)) };
            },
            .white_noise, .flicker_noise, .noise_table, .noise_table_log, .ac_stim => return .{ .node = try graph.constant(0) },
            .analysis => return .{ .node = try graph.constant(@floatFromInt(@intFromBool(try trace.isStatic(args)))) },
            .@"$mfactor" => return .{ .node = try trace.holding(.{ .kind = .multiplier, .index = 0 }) },
            .@"$held_real", .@"$held_int" => return .{ .node = try trace.holding(.{ .kind = .variable, .index = @intCast(call.heldIdx(g, args)) }) },
            .@"$temperature" => return .{ .node = try trace.field(.temperature) },
            .@"$simparam" => {
                const name = g.strArg(args, 0) orelse "";
                return switch (g.lowered.simparamAnswer(name, args.len > 1)) {
                    .host => |h| if (std.mem.eql(u8, h.field, "gmin__")) .{ .node = try trace.field(.gmin) } else trace.refuse(name),
                    .value => |x| .{ .node = try graph.constant(x) },
                    .unknown => .{ .node = try graph.constant(0) },
                    .fallback, .runtime => trace.refuse(name),
                };
            },
            else => return trace.refuse(@tagName(callee)), // else: state, files, tables and text have no straight line
        }
    }

    /// §4.6.1 whether the analysis names in `args` hold at the DC operating
    /// point every evaluation of a kernel's host is (`contract.SimState{}`).
    fn isStatic(trace: *Trace, args: []const Mir.Value) Error!bool {
        for (0..args.len) |k| {
            const name = trace.g.strArg(args, k) orelse return trace.refuse("analysis() of a string that varies");
            if (std.mem.eql(u8, name, "dc") or std.mem.eql(u8, name, "static")) return true;
        }
        return false;
    }

    /// One of the card's own fields.
    fn field(trace: *Trace, which: Leaf) Error!Node {
        var values: [graph_file.cards_max]f64 = undefined;
        for (values[0..trace.cards.len], trace.cards) |*into, card| into.* = if (which == .gmin) card.gmin else card.temperature;
        return trace.graph.card(which, values[0..trace.cards.len]);
    }

    /// §4.5.14 the partial of `traced` by device unknown `unknown`, the
    /// others held. The kernel's leaves are merged unknowns, so an operand
    /// that also reads another unknown merged into the same one is refused:
    /// the device's lane would hold only `unknown`'s share.
    fn derivative(trace: *Trace, traced: Node, operand: Mir.Value, unknown: u32) Error!Node {
        const g = trace.g;
        if (trace.net.grounded[unknown]) return trace.refuse("ddx of a node at ground");
        const merged = trace.net.position[unknown];
        const reads = g.deps[@as(usize, @backingInt(operand)) * g.mw ..][0..g.mw];
        for (trace.net.position, 0..) |position, other| {
            if (position == merged and other != unknown and reads[other / 64] >> @intCast(other % 64) & 1 != 0) return trace.refuse("ddx across a merged branch");
        }
        return partials.byUnknown(trace.graph, traced, trace.net, merged);
    }
};

const none_u32 = std.math.maxInt(u32);
