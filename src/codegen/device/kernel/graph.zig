//! The expression graph a straight-line kernel is emitted from: arithmetic
//! over leaves in, one hash-consed node per distinct expression out. Every
//! constructor folds what it can: constants, products with zero and one,
//! chains of card values, one reciprocal per divisor, a select whose
//! condition the cards decide. A node is uniform when it depends on the
//! card alone; it then carries its value on each of the shape's cards, is
//! computed once per card by the kernel's set-up program, and may decide a
//! select only together with a check that program makes. Folding `x*0` and
//! sharing reciprocals are not IEEE identities: a kernel is held to the
//! device by tolerance, never by bits.
//! Cites: §4.2.4, §4.2.12, §4.3.1.
//!
//! Contents:
//! - `pub const Node = enum(u32)`: `index`; `pub const Op = enum(u8)`: `isCondition`, `operandCount`;
//!   `pub const Row = struct`: `operands`
//! - `pub const Leaf = enum(u32)`: which value of a prepared card a leaf reads: `real`, `integer`, `flag`, `parameter`, `parameterOf`, `format`
//! - `pub const Check = struct`: a card value or decision the kernel holds for.
//! - `pub const cards_max: u32`, `pub const Error`
//! - `pub const Graph = struct`: `init`, `len`, `row`, `isUniform`, `value`, `constantOf`, `isZero`
//!   - leaves: `constant`, `truth`, `card`, `leaf`
//!   - arithmetic: `neg`, `add`, `sub`, `mul`, `div`, `reciprocal`, `function`, `tanh`, `power`, `freeze`
//!   - decisions: `less`, `lessEqual`, `equal`, `both`, `either`, `invert`, `pick`, `decided`, `check`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;

/// The most cards one shape may be built from.
pub const cards_max: u32 = 8;

/// Every way a constructor fails.
pub const Error = Allocator.Error || error{
    /// The shape's cards decide a select differently, so one straight line
    /// cannot serve them all.
    CardsDisagree,
    /// An expression this back end has no straight-line form for.
    Unsupported,
};

/// One expression, by position; operands always have lower positions.
pub const Node = enum(u32) {
    _,

    /// The node's position.
    pub fn index(node: Node) u32 {
        return @backingInt(node);
    }

    fn at(position: usize) Node {
        return @fromBackingInt(@intCast(position));
    }
};

/// What a node computes. Leaves first, then operations.
pub const Op = enum(u8) {
    /// A number: the bits in `a` (low) and `b` (high).
    constant,
    /// A condition that is fixed: `a` is 0 or 1.
    truth,
    /// A value of the prepared card: `a` is a `Leaf`.
    card,
    /// The voltage of unknown `a` against the kernel's reference, or
    /// against ground for an unknown that is no part of the floating net.
    branch,
    /// The potential of unknown `a`: limiting reads these.
    potential,
    /// The potential of unknown `a` at the previous point.
    previous,
    /// A value an element holds between evaluations: position `a` in the kernel's list.
    held,
    neg,
    add,
    sub,
    mul,
    reciprocal,
    sqrt,
    exp,
    log,
    /// `a`'s value with no derivative (`dstop`).
    freeze,
    less,
    less_equal,
    equal,
    both,
    invert,
    /// `a` is a whole number: asked of a card's exponent only.
    whole,
    /// `a ? b : c`.
    pick,

    /// Whether the node is a condition rather than a number.
    pub fn isCondition(op: Op) bool {
        return switch (op) {
            .truth, .less, .less_equal, .equal, .both, .invert, .whole => true,
            else => false, // else: every other row is a number
        };
    }

    /// How many of `a`, `b`, `c` name nodes.
    pub fn operandCount(op: Op) u2 {
        return switch (op) {
            .constant, .truth, .card, .branch, .potential, .previous, .held => 0,
            .neg, .reciprocal, .sqrt, .exp, .log, .freeze, .invert, .whole => 1,
            .add, .sub, .mul, .less, .less_equal, .equal, .both => 2,
            .pick => 3,
        };
    }
};

/// One node: its operation and up to three operands.
pub const Row = struct {
    op: Op,
    uniform: bool = false,
    a: u32 = 0,
    b: u32 = 0,
    c: u32 = 0,

    /// The nodes this row reads.
    pub fn operands(row: *const Row) [3]?Node {
        const count = row.op.operandCount();
        const given = [3]u32{ row.a, row.b, row.c };
        var list: [3]?Node = @splat(null);
        for (list[0..count], given[0..count]) |*into, position| into.* = Node.at(position);
        return list;
    }

    comptime {
        assert(@sizeOf(Row) == 16);
    }
};

/// A value of a prepared card: `Model.su.r[k]`, `su.i[k]` or `su.b` bit `k`
/// from `real`, `integer` and `flag`, entry `k` of `Graph.parameters` from
/// `parameter`, or one of the card's own fields.
pub const Leaf = enum(u32) {
    gmin,
    temperature,
    _,

    const first_real = 2;
    const span = 1 << 24;

    /// `Model.su.r[k]`.
    pub fn real(k: u32) Leaf {
        assert(k < span);
        return @fromBackingInt(first_real + k);
    }

    /// `Model.su.i[k]`.
    pub fn integer(k: u32) Leaf {
        assert(k < span);
        return @fromBackingInt(first_real + span + k);
    }

    /// Bit `k` of `Model.su.b`.
    pub fn flag(k: u32) Leaf {
        assert(k < span);
        return @fromBackingInt(first_real + 2 * span + k);
    }

    /// The parameter at `k` of `Graph.parameters`.
    pub fn parameter(k: u32) Leaf {
        assert(k < span);
        return @fromBackingInt(first_real + 3 * span + k);
    }

    /// Its position in `Graph.parameters`, null for a leaf that is none.
    pub fn parameterOf(self: Leaf) ?u32 {
        const position = @backingInt(self);
        return if (position >= first_real + 3 * span) position - (first_real + 3 * span) else null;
    }

    /// The text reading this value of `model` as an `f64`. Asserts that it is no parameter, whose name the graph has.
    pub fn format(self: Leaf, writer: *std.Io.Writer) std.Io.Writer.Error!void {
        switch (self) {
            .gmin => return writer.writeAll("model.gmin__"),
            .temperature => return writer.writeAll("model.temperature__"),
            _ => {},
        }
        const k = @backingInt(self) - first_real;
        const index = k % span;
        return switch (k / span) {
            0 => writer.print("model.su.r[{d}]", .{index}),
            1 => writer.print("@as(f64, @floatFromInt(model.su.i[{d}]))", .{index}),
            2 => writer.print("@as(f64, @floatFromInt(@intFromBool(model.su.b.isSet({d}))))", .{index}),
            else => unreachable, // else: a parameter, or past what `span` allows
        };
    }
};

/// `node`, which is uniform, has the value `expected` on every card of the
/// shape, and the kernel is right only for a card where it does.
pub const Check = struct { node: Node, expected: f64 };

/// The graph and what its cards decided so far. Everything lives in `arena`.
pub const Graph = struct {
    arena: Allocator,
    card_count: u32,
    /// Whether a card value that is 0, 1 or -1 on every card is that number
    /// (with a check) rather than a table entry.
    fold_units: bool,
    rows: std.MultiArrayList(Row) = .empty,
    /// A uniform node's value on each card, `card_count` a node; NaN for the others.
    values: std.ArrayList(f64) = .empty,
    seen: std.AutoHashMapUnmanaged(Row, Node) = .empty,
    checks: std.ArrayList(Check) = .empty,
    /// The parameters read as the card gives them, by their field of `Model`.
    parameters: std.ArrayList(Parameter) = .empty,

    pub const Parameter = struct { name: []const u8, is_integer: bool };

    /// An empty graph for a shape of `card_count` cards. Asserts 1 to `cards_max` cards.
    pub fn init(arena: Allocator, card_count: u32, fold_units: bool) Graph {
        assert(card_count >= 1);
        assert(card_count <= cards_max);
        return .{ .arena = arena, .card_count = card_count, .fold_units = fold_units };
    }

    /// How many nodes exist; every one has a lower position than this.
    pub fn len(g: *const Graph) u32 {
        return @intCast(g.rows.len);
    }

    /// The node's operation and operands.
    pub fn row(g: *const Graph, node: Node) Row {
        return g.rows.get(node.index());
    }

    /// Whether the node depends on the card alone.
    pub fn isUniform(g: *const Graph, node: Node) bool {
        return g.rows.items(.uniform)[node.index()];
    }

    /// A uniform node's value on card `which`: 0 or 1 for a condition.
    pub fn value(g: *const Graph, node: Node, which: u32) f64 {
        assert(which < g.card_count);
        assert(g.isUniform(node));
        return g.values.items[node.index() * g.card_count + which];
    }

    /// The number the node is, or null.
    pub fn constantOf(g: *const Graph, node: Node) ?f64 {
        return if (g.opOf(node) == .constant) g.value(node, 0) else null;
    }

    // ---- leaves ----

    /// The number `x`; zero has one node, whatever its sign.
    pub fn constant(g: *Graph, x: f64) Error!Node {
        const bits: u64 = if (x == 0) 0 else @bitCast(x);
        const node = try g.intern(.{ .op = .constant, .uniform = true, .a = @truncate(bits), .b = @truncate(bits >> 32) });
        return g.valued(node, &(@as([cards_max]f64, @splat(@bitCast(bits)))));
    }

    /// The condition that is always `holds`.
    pub fn truth(g: *Graph, holds: bool) Error!Node {
        const node = try g.intern(.{ .op = .truth, .uniform = true, .a = @intFromBool(holds) });
        return g.valued(node, &(@as([cards_max]f64, @splat(@floatFromInt(@intFromBool(holds))))));
    }

    /// The card value `which`, whose value on each card is `values`.
    pub fn card(g: *Graph, which: Leaf, values: []const f64) Error!Node {
        assert(values.len == g.card_count);
        const node = try g.intern(.{ .op = .card, .uniform = true, .a = @backingInt(which) });
        _ = g.valued(node, values);
        const first = values[0];
        const unit = first == 0 or first == 1 or first == -1;
        if (!g.fold_units or !unit or !g.agree(node)) return node;
        try g.check(node, first);
        return g.constant(first);
    }

    /// A leaf that differs per element: `op` is `branch`, `potential`,
    /// `previous` or `held`, and `position` counts in that kind.
    pub fn leaf(g: *Graph, op: Op, position: u32) Error!Node {
        assert(op == .branch or op == .potential or op == .previous or op == .held);
        return g.intern(.{ .op = op, .a = position });
    }

    // ---- arithmetic ----

    /// `-a`.
    pub fn neg(g: *Graph, a: Node) Error!Node {
        if (g.isUniform(a)) return g.uniformOf(.neg, .{ a, null, null });
        const r = g.row(a);
        switch (r.op) {
            .neg => return Node.at(r.a),
            .sub => return g.sub(Node.at(r.b), Node.at(r.a)),
            .mul => if (g.isUniform(Node.at(r.b))) return g.mul(Node.at(r.a), try g.neg(Node.at(r.b))),
            .pick => if (g.isZero(Node.at(r.c))) return g.pick(Node.at(r.a), try g.neg(Node.at(r.b)), Node.at(r.c)),
            else => {}, // else: no cheaper form
        }
        return g.intern(.{ .op = .neg, .a = a.index() });
    }

    /// `a + b`; a chain of card values is one card value.
    pub fn add(g: *Graph, a0: Node, b0: Node) Error!Node {
        if (g.isUniform(a0) and g.isUniform(b0)) return g.uniformOf(.add, .{ a0, b0, null });
        if (g.isZero(a0)) return b0;
        if (g.isZero(b0)) return a0;
        if (a0 == b0) return g.mul(a0, try g.constant(2));
        // The uniform operand, when there is one, second.
        const a, const b = if (g.isUniform(a0)) .{ b0, a0 } else .{ a0, b0 };
        const ra = g.row(a);
        const rb = g.row(b);
        if (rb.op == .neg and !rb.uniform) return g.sub(a, Node.at(rb.a));
        if (ra.op == .neg) return g.sub(b, Node.at(ra.a));
        if (rb.uniform and ra.op == .add and g.isUniform(Node.at(ra.b))) return g.add(Node.at(ra.a), try g.add(Node.at(ra.b), b));
        if (rb.uniform and ra.op == .sub and g.isUniform(Node.at(ra.a))) return g.sub(try g.add(Node.at(ra.a), b), Node.at(ra.b));
        return g.ordered(.add, a, b);
    }

    /// `a - b`.
    pub fn sub(g: *Graph, a: Node, b: Node) Error!Node {
        if (g.isUniform(a) and g.isUniform(b)) return g.uniformOf(.sub, .{ a, b, null });
        if (a == b) return g.constant(0);
        if (g.isZero(b)) return a;
        if (g.isZero(a)) return g.neg(b);
        if (g.isUniform(b)) return g.add(a, try g.neg(b));
        const rb = g.row(b);
        if (rb.op == .neg) return g.add(a, Node.at(rb.a));
        if (g.isUniform(a) and rb.op == .add and g.isUniform(Node.at(rb.b))) return g.sub(try g.sub(a, Node.at(rb.b)), Node.at(rb.a));
        if (g.isUniform(a) and rb.op == .sub and g.isUniform(Node.at(rb.a))) return g.add(Node.at(rb.b), try g.sub(a, Node.at(rb.a)));
        return g.intern(.{ .op = .sub, .a = a.index(), .b = b.index() });
    }

    /// `a * b`; a product with a value kept under a condition is kept
    /// under it, so a dead arm's NaN never enters a sum.
    pub fn mul(g: *Graph, a0: Node, b0: Node) Error!Node {
        if (g.isUniform(a0) and g.isUniform(b0)) return g.uniformOf(.mul, .{ a0, b0, null });
        const a, const b = if (g.isUniform(a0)) .{ b0, a0 } else .{ a0, b0 };
        if (g.constantOf(b)) |k| {
            if (k == 1) return a;
            if (k == -1) return g.neg(a);
            if (k == 0) return b;
        }
        for ([2][2]Node{ .{ a, b }, .{ b, a } }) |pair| {
            const kept = g.row(pair[0]);
            if (kept.op == .pick and !kept.uniform and g.isZero(Node.at(kept.c)))
                return g.pick(Node.at(kept.a), try g.mul(Node.at(kept.b), pair[1]), Node.at(kept.c));
        }
        const ra = g.row(a);
        const rb = g.row(b);
        if (rb.uniform and ra.op == .mul and g.isUniform(Node.at(ra.b))) return g.mul(Node.at(ra.a), try g.mul(Node.at(ra.b), b));
        if (ra.op == .neg and rb.uniform) return g.mul(Node.at(ra.a), try g.neg(b));
        if (ra.op == .neg) return g.neg(try g.mul(Node.at(ra.a), b));
        if (rb.op == .neg and !rb.uniform) return g.neg(try g.mul(a, Node.at(rb.a)));
        return g.ordered(.mul, a, b);
    }

    /// `a / b`, as `a` times the one reciprocal of `b`.
    pub fn div(g: *Graph, a: Node, b: Node) Error!Node {
        if (g.isZero(a)) return a;
        return g.mul(a, try g.reciprocal(b));
    }

    /// `1 / a`.
    pub fn reciprocal(g: *Graph, a: Node) Error!Node {
        if (g.isUniform(a)) return g.uniformOf(.reciprocal, .{ a, null, null });
        const r = g.row(a);
        if (r.op == .reciprocal) return Node.at(r.a);
        if (r.op == .neg) return g.neg(try g.reciprocal(Node.at(r.a)));
        return g.intern(.{ .op = .reciprocal, .a = a.index() });
    }

    /// `sqrt`, `exp` or `log` of `a`.
    pub fn function(g: *Graph, op: Op, a: Node) Error!Node {
        assert(op == .sqrt or op == .exp or op == .log);
        if (g.isUniform(a)) return g.uniformOf(op, .{ a, null, null });
        const r = g.row(a);
        if (op == .exp and r.op == .log) return Node.at(r.a);
        return g.intern(.{ .op = op, .a = a.index() });
    }

    /// `tanh a` as `1 - 2 / (exp(2 a) + 1)`, whose error is one of 1, not of
    /// a small `a`. Past 20 it is 1 to the last bit, and there `a` is held, so
    /// that neither the exponential nor its square in the partial overflows.
    pub fn tanh(g: *Graph, a: Node) Error!Node {
        const most = try g.constant(20);
        const least = try g.constant(-20);
        const low = try g.pick(try g.less(a, most), a, most);
        const held = try g.pick(try g.less(least, low), low, least);
        const grown = try g.add(try g.function(.exp, try g.mul(try g.constant(2), held)), try g.constant(1));
        return g.sub(try g.constant(1), try g.div(try g.constant(2), grown));
    }

    /// `a ** b` (§4.3.1). A uniform exponent that is a small integer or a
    /// half is products, a reciprocal or a root; any other power is
    /// `exp(b * log(a))`, which is NaN for a negative base as `pow` is for
    /// a fraction. `error.Unsupported` for a uniform exponent that is an
    /// integer on some cards only, or a large one.
    pub fn power(g: *Graph, a: Node, b: Node) Error!Node {
        if (!g.isUniform(b)) return g.function(.exp, try g.mul(b, try g.function(.log, a)));
        const k = g.value(b, 0);
        const same = g.agree(b);
        if (same and (k == 0.5 or (k == @trunc(k) and @abs(k) <= 8))) {
            try g.check(b, k);
            if (k == 0.5) return g.function(.sqrt, a);
            return g.integerPower(a, k);
        }
        for (0..g.card_count) |which| {
            const exponent = g.value(b, @intCast(which));
            if (exponent == @trunc(exponent)) return error.Unsupported;
        }
        if (g.isUniform(a)) return g.uniformOf(.exp, .{ try g.mul(b, try g.function(.log, a)), null, null });
        // A card whose exponent is an integer takes the device's own path.
        try g.check(try g.uniformOf(.whole, .{ b, null, null }), 0);
        // At zero a power above one is zero and flat, where the partial of
        // `exp(b log(a))` is a zero times an infinity (§4.3.1's `pow`).
        const above = try g.decided(try g.less(try g.constant(1), b)) orelse false;
        if (!above) return g.function(.exp, try g.mul(try g.function(.log, a), b));
        const zero = try g.constant(0);
        const at_zero = try g.equal(a, zero);
        const elsewhere = try g.pick(at_zero, try g.constant(1), a);
        return g.pick(at_zero, zero, try g.function(.exp, try g.mul(try g.function(.log, elsewhere), b)));
    }

    /// `a` with no derivative.
    pub fn freeze(g: *Graph, a: Node) Error!Node {
        if (g.isUniform(a) or g.opOf(a) == .freeze or g.opOf(a) == .held) return a;
        return g.intern(.{ .op = .freeze, .a = a.index() });
    }

    // ---- decisions ----

    /// `a < b`.
    pub fn less(g: *Graph, a: Node, b: Node) Error!Node {
        return g.compare(.less, a, b);
    }

    /// `a <= b`.
    pub fn lessEqual(g: *Graph, a: Node, b: Node) Error!Node {
        return g.compare(.less_equal, a, b);
    }

    /// `a == b`.
    pub fn equal(g: *Graph, a: Node, b: Node) Error!Node {
        return g.compare(.equal, a, b);
    }

    /// Both conditions.
    pub fn both(g: *Graph, a: Node, b: Node) Error!Node {
        assert(g.opOf(a).isCondition());
        assert(g.opOf(b).isCondition());
        if (g.fixed(a)) |holds| return if (holds) b else a;
        if (g.fixed(b)) |holds| return if (holds) a else b;
        if (a == b) return a;
        if (g.isUniform(a) and g.isUniform(b)) return g.uniformOf(.both, .{ a, b, null });
        return g.ordered(.both, a, b);
    }

    /// Either condition.
    pub fn either(g: *Graph, a: Node, b: Node) Error!Node {
        return g.invert(try g.both(try g.invert(a), try g.invert(b)));
    }

    /// The opposite condition.
    pub fn invert(g: *Graph, a: Node) Error!Node {
        assert(g.opOf(a).isCondition());
        if (g.fixed(a)) |holds| return g.truth(!holds);
        const r = g.row(a);
        if (r.op == .invert) return Node.at(r.a);
        if (r.uniform) return g.uniformOf(.invert, .{ a, null, null });
        return g.intern(.{ .op = .invert, .a = a.index() });
    }

    /// `condition ? a : b`. A condition of the card alone picks here, with
    /// a check, when every card agrees; when they do not, a value of the
    /// card alone is still one, and any other is `error.CardsDisagree`.
    pub fn pick(g: *Graph, condition: Node, a0: Node, b0: Node) Error!Node {
        assert(g.opOf(condition).isCondition());
        if (a0 == b0) return a0;
        if (try g.decided(condition)) |holds| return if (holds) a0 else b0;
        if (g.isUniform(condition)) {
            if (!g.isUniform(a0) or !g.isUniform(b0)) return error.CardsDisagree;
            return g.uniformOf(.pick, .{ condition, a0, b0 });
        }
        if (g.opOf(condition) == .invert) return g.pick(Node.at(g.row(condition).a), b0, a0);
        // Zero, when there is one, last: `mul` and `neg` move into the kept arm.
        if (g.isZero(a0)) return g.pickRow(try g.invert(condition), b0, a0);
        return g.pickRow(condition, a0, b0);
    }

    /// Whether a condition holds, or null when the element decides it. A
    /// uniform one every card agrees on is answered under a check.
    pub fn decided(g: *Graph, condition: Node) Error!?bool {
        assert(g.opOf(condition).isCondition());
        if (g.fixed(condition)) |holds| return holds;
        if (!g.isUniform(condition) or !g.agree(condition)) return null;
        const holds = g.value(condition, 0);
        try g.check(condition, holds);
        return holds != 0;
    }

    /// Whether the node is the number zero.
    pub fn isZero(g: *const Graph, node: Node) bool {
        return if (g.constantOf(node)) |k| k == 0 else false;
    }

    /// Records that the kernel holds only where `node` is `expected`.
    pub fn check(g: *Graph, node: Node, expected: f64) Error!void {
        assert(g.isUniform(node));
        if (g.opOf(node) == .constant or g.opOf(node) == .truth) return;
        for (g.checks.items) |known| if (known.node == node) return assert(known.expected == expected);
        try g.checks.append(g.arena, .{ .node = node, .expected = expected });
    }

    // ---- private ----

    fn opOf(g: *const Graph, node: Node) Op {
        return g.rows.items(.op)[node.index()];
    }

    /// What a `truth` node says, or null for any other.
    fn fixed(g: *const Graph, node: Node) ?bool {
        const r = g.row(node);
        return if (r.op == .truth) r.a != 0 else null;
    }

    /// Whether a uniform node has one value on every card.
    fn agree(g: *const Graph, node: Node) bool {
        for (1..g.card_count) |which| if (g.value(node, @intCast(which)) != g.value(node, 0)) return false;
        return !std.math.isNan(g.value(node, 0));
    }

    /// The node of `r`, new or known.
    fn intern(g: *Graph, r: Row) Error!Node {
        for (r.operands()) |operand| if (operand) |node| assert(node.index() < g.rows.len);
        const found = try g.seen.getOrPut(g.arena, r);
        if (found.found_existing) return found.value_ptr.*;
        const node = Node.at(g.rows.len);
        found.value_ptr.* = node;
        try g.rows.append(g.arena, r);
        try g.values.appendNTimes(g.arena, std.math.nan(f64), g.card_count);
        assert(g.values.items.len == g.rows.len * g.card_count);
        return node;
    }

    /// `node` with its value on each card set.
    fn valued(g: *Graph, node: Node, values: []const f64) Node {
        @memcpy(g.values.items[node.index() * g.card_count ..][0..g.card_count], values[0..g.card_count]);
        return node;
    }

    /// A commutative row with its operands in one order, the uniform one second.
    fn ordered(g: *Graph, op: Op, a: Node, b: Node) Error!Node {
        const swap = !g.isUniform(b) and a.index() > b.index();
        return g.intern(.{ .op = op, .a = if (swap) b.index() else a.index(), .b = if (swap) a.index() else b.index() });
    }

    /// `op` over uniform operands: a number when every operand is one, else
    /// a row of the set-up program with its value on each card.
    fn uniformOf(g: *Graph, op: Op, operands: [3]?Node) Error!Node {
        var values: [cards_max]f64 = undefined;
        var numbers = true;
        for (operands) |operand| if (operand) |node| {
            assert(g.isUniform(node));
            numbers = numbers and (g.opOf(node) == .constant or g.opOf(node) == .truth);
        };
        for (values[0..g.card_count], 0..) |*result, which| {
            var given: [3]f64 = @splat(0);
            for (&given, operands) |*into, operand| if (operand) |node| {
                into.* = g.value(node, @intCast(which));
            };
            result.* = evaluate(op, given);
        }
        if (numbers) return if (op.isCondition()) g.truth(values[0] != 0) else g.constant(values[0]);
        const node = try g.intern(.{
            .op = op,
            .uniform = true,
            .a = operands[0].?.index(),
            .b = if (operands[1]) |node| node.index() else 0,
            .c = if (operands[2]) |node| node.index() else 0,
        });
        _ = g.valued(node, values[0..g.card_count]);
        // A term the shape's cards switch off, by a product with no zero
        // factor of its own (a difference of two equal card values).
        if (!g.fold_units or op.isCondition() or values[0] != 0 or !g.agree(node)) return node;
        try g.check(node, 0);
        return g.constant(0);
    }

    /// A comparison. One side a tree of picks between numbers and the other
    /// a number is a condition over the picks' own conditions: the integer
    /// flags a model branches on are such trees.
    fn compare(g: *Graph, op: Op, a: Node, b: Node) Error!Node {
        if (g.isUniform(a) and g.isUniform(b)) return g.uniformOf(op, .{ a, b, null });
        for ([2]Node{ a, b }, [2]Node{ b, a }, 0..) |tree, number, side| {
            const r = g.row(tree);
            if (r.op != .pick or r.uniform or g.constantOf(number) == null) continue;
            if (!g.isNumberTree(tree)) continue;
            const arms = [2]Node{ Node.at(r.b), Node.at(r.c) };
            var held: [2]Node = undefined;
            for (&held, arms) |*into, arm| into.* = if (side == 0) try g.compare(op, arm, number) else try g.compare(op, number, arm);
            const condition = Node.at(r.a);
            return g.either(try g.both(condition, held[0]), try g.both(try g.invert(condition), held[1]));
        }
        if (a == b and op == .equal) return g.intern(.{ .op = op, .a = a.index(), .b = b.index() }); // false for a NaN
        return g.intern(.{ .op = op, .a = a.index(), .b = b.index() });
    }

    /// Whether the node is a number or picks between number trees.
    // ponytail: recursion as deep as the source nests the ifs that set one
    // integer variable; an explicit stack if a model ever nests thousands.
    fn isNumberTree(g: *const Graph, node: Node) bool {
        const r = g.row(node);
        if (r.op == .constant) return true;
        return r.op == .pick and !r.uniform and g.isNumberTree(Node.at(r.b)) and g.isNumberTree(Node.at(r.c));
    }

    fn pickRow(g: *Graph, condition: Node, a: Node, b: Node) Error!Node {
        // An arm that asks the same condition again has its answer.
        const kept = g.armOf(a, condition, true);
        const other = g.armOf(b, condition, false);
        if (kept == other) return kept;
        return g.intern(.{ .op = .pick, .a = condition.index(), .b = kept.index(), .c = other.index() });
    }

    fn armOf(g: *const Graph, arm: Node, condition: Node, holds: bool) Node {
        const r = g.row(arm);
        if (r.op != .pick or r.a != condition.index()) return arm;
        return Node.at(if (holds) r.b else r.c);
    }

    /// `a` to the integer power `k`, by squaring.
    fn integerPower(g: *Graph, a: Node, k: f64) Error!Node {
        assert(@abs(k) <= 8);
        var rest: u32 = @intFromFloat(@abs(k));
        var square = a;
        var product = try g.constant(1);
        while (rest != 0) : (rest >>= 1) {
            if (rest & 1 != 0) product = try g.mul(product, square);
            square = try g.mul(square, square);
        }
        return if (k < 0) g.reciprocal(product) else product;
    }
};

// ---- private ----

/// `op` over numbers, for folding and for the cards' own values. Follows
/// the device's: a comparison with a NaN is false.
fn evaluate(op: Op, given: [3]f64) f64 {
    const a = given[0];
    const b = given[1];
    return switch (op) {
        .neg => -a,
        .add => a + b,
        .sub => a - b,
        .mul => a * b,
        .reciprocal => 1 / a,
        .sqrt => @sqrt(a),
        .exp => @exp(a),
        .log => @log(a),
        .less => @floatFromInt(@intFromBool(a < b)),
        .less_equal => @floatFromInt(@intFromBool(a <= b)),
        .equal => @floatFromInt(@intFromBool(a == b)),
        .both => @floatFromInt(@intFromBool(a != 0 and b != 0)),
        .invert => @floatFromInt(@intFromBool(a == 0)),
        .whole => @floatFromInt(@intFromBool(a == @trunc(a))),
        .pick => if (a != 0) b else given[2],
        .constant, .truth, .card, .branch, .potential, .previous, .held, .freeze => unreachable,
    };
}

test "folding: one reciprocal a divisor, card values gathered, a decision checked" {
    // Oracle: the identities by hand, on two cards that agree on `gmin`
    // and differ in the temperature.
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    var g: Graph = .init(arena_state.allocator(), 2, true);
    const x = try g.leaf(.branch, 0);
    const y = try g.leaf(.branch, 1);
    const zero = try g.card(.gmin, &.{ 0, 0 });
    const kelvin = try g.card(.temperature, &.{ 300, 350 });
    // A card value that is zero on both cards is a number, under a check.
    try std.testing.expect(g.isZero(zero));
    try std.testing.expectEqual(1, g.checks.items.len);
    try std.testing.expect(g.isZero(try g.mul(x, zero)));
    // (x / y) and (kelvin / y) share 1 / y; (x k) / k' is x times one card value.
    const before = g.len();
    _ = try g.div(x, y);
    _ = try g.div(kelvin, y);
    try std.testing.expectEqual(before + 3, g.len());
    const scaled = try g.mul(try g.mul(x, kelvin), kelvin);
    try std.testing.expect(g.isUniform(Node.at(g.row(scaled).b)));
    try std.testing.expectEqual(@as(f64, 350 * 350), g.value(Node.at(g.row(scaled).b), 1));
    // Both cards are above 273 K: the select is gone, and the card must say so.
    const cold = try g.less(kelvin, try g.constant(273));
    try std.testing.expectEqual(y, try g.pick(cold, x, y));
    try std.testing.expectEqual(2, g.checks.items.len);
    // They disagree about 320 K, which no one line can serve.
    try std.testing.expectError(error.CardsDisagree, g.pick(try g.less(kelvin, try g.constant(320)), x, y));
}
