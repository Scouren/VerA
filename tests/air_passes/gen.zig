//! The Air program generator of `test-air-passes`: a seeded `std.Random`
//! in, a well-formed structured `Air` (`Air.Verify` accepts every one) and
//! the host contract its samples honour out. A program reads three real
//! parameters with §3.4.2 range shapes and two §4.4 probes; computes over
//! the Table 4-14/4-15 math, `+ - * /`, integer casts, arithmetic,
//! comparisons, logic, bitwise operators, shifts and `**`, `?:`
//! as a `select`; guards a domain-restricted call by a comparison on its
//! operand (`if (x > c) ln(x)`, the shape a guard fact exists to prove) in
//! a `block` + `cond_br` with a result; writes and reads real slots in
//! nested bodies, and the elements of a §3.2.2 real or integer array at
//! integer indexes in and out of it; builds
//! §3.2.2 array versions by `anew` and `store` and reads their elements;
//! calls the `calls` callees, whose host (`host`) answers inside each
//! one's facts; runs counted `while` loops (a counter slot, 1-3 trips);
//! and returns a sum over its values and slots. A sample draws each
//! parameter inside its range and each probe inside the host's bound, or
//! from a wide spread of finite doubles when there is none. A box sample
//! (the Float oracle's) draws each input inside or outside its box: a
//! parameter's declared range, `[-bound, bound]` for a probe. Outside
//! reaches the overflowing magnitudes, ±inf and NaN; so does an unranged
//! parameter's inside, which is everything.
//! Cites: VAMS-2023 §3.4.2, §4.2.12, §4.3.1, §4.3.2, §4.4, §5.7, §5.8, §5.9.
//!
//! Contents:
//! - `pub const params_n`, `pub const probes_n`, `pub const Shape = enum`
//! - `pub const Program = struct` (`deinit`)
//! - `pub const calls: [6]Air.CallFacts`, `pub fn host(clock: *u32) interp.Calls`
//! - `pub fn generate(gpa: Allocator, ip: *InternPool, r: std.Random) !Program`
//! - `pub fn sample(p: *const Program, r: std.Random, args: *[params_n]interp.Value, probes: *[probes_n]f64) void`
//! - `pub fn sampleBox(p: *const Program, r: std.Random, bound: f64, args: *[params_n]interp.Value, probes: *[probes_n]f64) void`
//! - `pub fn admits(s: Shape, x: f64) bool`
//! - `pub fn ranges(s: Shape) []const Interval.Range`

const std = @import("std");
const assert = std.debug.assert;
const math = std.math;
const Allocator = std.mem.Allocator;
const Air = @import("air");
const InternPool = @import("intern_pool");
const Interval = Air.Interval;
const interp = Air.interp;
const Inst = Air.Inst;

/// What the passes know of the callees a program calls (`Air.Call.callee`);
/// callee `calls.len` is past the table, an unknown call.
pub const calls = [_]Air.CallFacts{
    .{},
    .{ .range = .positive, .invariant = true },
    .{ .range = .non_negative, .timepoint = true },
    .{ .range = .unit, .invariant = true },
    .{ .range = .finite },
    .{ .range = .int, .invariant = true },
};

/// The host's answers to `calls`, for `interp.Inputs.calls`. `clock`
/// advances with every call, and a callee not `invariant` reads it: its
/// value moves from one call to the next, as a simulator's may.
pub fn host(clock: *u32) interp.Calls {
    return .{ .ctx = clock, .value = hostValue };
}

/// Real parameters (`arg` 0..2) and probes (`probe` 0..1) a program reads.
pub const params_n = 3;
pub const probes_n = 2;

/// The §3.4.2 range shapes a parameter may carry.
pub const Shape = enum { none, positive_open, one_to_ten, unit_closed, negative, nonzero, unit_open, non_negative };

/// One program and its contract.
pub const Program = struct {
    air: Air,
    shapes: [params_n]Shape,
    bound: ?f64,
    /// The `ret` operand: the one root.
    root: Inst.Ref,
    /// The real slots allocated first in the main body: held-slot candidates.
    held: [slots_n]Inst.Index,

    pub fn deinit(p: *Program, gpa: Allocator) void {
        p.air.deinit(gpa);
        p.* = undefined;
    }
};

/// Real slots per program, statements per program, nesting below the main body.
const slots_n = 3;
const statements_max = 24;
const depth_max = 3;
const unary_ops = [_]Inst.Tag{ .exp, .ln, .sqrt, .sin, .cos, .tanh, .atan, .asin, .acos, .atanh, .acosh, .fneg, .fabs, .ln1p, .floor, .log10, .sinh, .cosh, .expm1, .asinh, .ceil, .tan };
const binary_ops = [_]Inst.Tag{ .fadd, .fsub, .fmul, .fdiv, .pow, .fmin, .fmax, .hypot, .atan2, .fmod };
const guarded_ops = [_]Inst.Tag{ .ln, .log10, .sqrt, .acosh, .ln1p, .asin, .atanh };
const cmp_ops = [_]Inst.Tag{ .flt, .fgt, .fle, .fge, .feq, .fne };
const int_ops = [_]Inst.Tag{ .iadd, .isub, .imul, .idiv, .imod, .imin, .imax, .iabs, .ineg, .ipow, .igt, .ile, .ige, .ieq, .logand, .logor, .bitand, .bitor, .bitxor, .bitxnor, .bitnot, .shl, .shr };
const real_consts = [_]f64{ 0.0, 1.0, -1.0, 0.5, 2.0, -0.0, 1e300, 3.0 };

const Gen = struct {
    gpa: Allocator,
    ip: *InternPool,
    r: std.Random,
    b: Air.Builder,
    /// The values the current point may read, real and integer.
    reals: std.ArrayList(Inst.Ref) = .empty,
    ints: std.ArrayList(Inst.Ref) = .empty,
    slots: std.ArrayList(Inst.Index) = .empty,
    /// §3.2.2 the declared array: `count` consecutive slots from `base`.
    array: struct { base: Inst.Index, count: u32, int: bool } = undefined,
    made: u32 = 0,

    fn deinit(g: *Gen) void {
        g.b.deinit(g.gpa);
        g.reals.deinit(g.gpa);
        g.ints.deinit(g.gpa);
        g.slots.deinit(g.gpa);
    }

    fn add(g: *Gen, body: *std.ArrayList(Inst.Index), inst: Inst) !Inst.Ref {
        const i = try g.b.addInst(g.gpa, inst);
        try body.append(g.gpa, i);
        return .fromIndex(i);
    }
    fn bin(g: *Gen, body: *std.ArrayList(Inst.Index), tag: Inst.Tag, a: Inst.Ref, b: Inst.Ref) !Inst.Ref {
        return g.add(body, .{ .tag = tag, .data = .{ .bin_op = .{ .lhs = a, .rhs = b } } });
    }
    fn un(g: *Gen, body: *std.ArrayList(Inst.Index), tag: Inst.Tag, a: Inst.Ref) !Inst.Ref {
        return g.add(body, .{ .tag = tag, .data = .{ .un_op = a } });
    }
    fn real(g: *Gen) !Inst.Ref {
        if (g.r.uintLessThan(u8, 5) == 0) return .fromIntern(try g.ip.get(g.gpa, .{ .float = real_consts[g.r.uintLessThan(usize, real_consts.len)] }));
        // Recent values more often: deeper expressions.
        const n = g.reals.items.len;
        const k = if (g.r.boolean()) n - 1 - g.r.uintLessThan(usize, @min(n, 4)) else g.r.uintLessThan(usize, n);
        return g.reals.items[k];
    }
    fn int(g: *Gen) !Inst.Ref {
        if (g.ints.items.len == 0 or g.r.uintLessThan(u8, 3) == 0) return .fromIntern(try g.ip.get(g.gpa, .{ .int = .{ .ty = .integer_type, .storage = .{ .small = g.r.intRangeAtMost(i64, -2, 3) } } }));
        return g.ints.items[g.r.uintLessThan(usize, g.ints.items.len)];
    }

    /// Appends statements to `body` (no terminator): its values stay visible
    /// to the caller only where `body` is the caller's own.
    fn statements(g: *Gen, body: *std.ArrayList(Inst.Index), depth: u32) anyerror!void {
        const n = 1 + g.r.uintLessThan(u32, if (depth == 0) 8 else 4);
        for (0..n) |_| {
            if (g.made >= statements_max) return;
            g.made += 1;
            const pick = g.r.uintLessThan(u8, 15);
            switch (pick) {
                0, 1, 2 => try g.reals.append(g.gpa, try g.un(body, unary_ops[g.r.uintLessThan(usize, unary_ops.len)], try g.real())),
                3, 4 => try g.reals.append(g.gpa, try g.bin(body, binary_ops[g.r.uintLessThan(usize, binary_ops.len)], try g.real(), try g.real())),
                5 => try g.integer(body),
                6 => {
                    const c = try g.cond(body);
                    const sel = try g.b.addExtra(g.gpa, Air.Bin{ .lhs = try g.real(), .rhs = try g.real() });
                    try g.reals.append(g.gpa, try g.add(body, .{ .tag = .select, .data = .{ .pl_op = .{ .operand = c, .payload = sel } } }));
                },
                7 => _ = try g.bin(body, .assign, .fromIndex(g.slots.items[g.r.uintLessThan(usize, g.slots.items.len)]), try g.real()),
                8 => try g.reals.append(g.gpa, try g.un(body, .load, .fromIndex(g.slots.items[g.r.uintLessThan(usize, g.slots.items.len)]))),
                9, 10 => if (depth < depth_max) try g.guarded(body, depth),
                11 => if (depth < depth_max) try g.loop(body, depth),
                12 => try g.element(body),
                13 => try g.version(body),
                14 => try g.call(body),
                else => unreachable,
            }
        }
    }

    /// An integer from a real, integer arithmetic, back to a real.
    fn integer(g: *Gen, body: *std.ArrayList(Inst.Index)) !void {
        try g.ints.append(g.gpa, try g.un(body, .fi_cast, try g.real()));
        const op = int_ops[g.r.uintLessThan(usize, int_ops.len)];
        const v = if (Air.tag_info.get(op).class == .un_op) try g.un(body, op, try g.int()) else try g.bin(body, op, try g.int(), try g.int());
        try g.ints.append(g.gpa, v);
        try g.reals.append(g.gpa, try g.un(body, .if_cast, v));
    }

    /// An element of the declared array at an integer that may lie outside
    /// it: read (`eload`) or written (`eassign`).
    fn element(g: *Gen, body: *std.ArrayList(Inst.Index)) !void {
        const a = g.array;
        const index = try g.int();
        if (g.r.boolean()) {
            const v = if (a.int) try g.int() else try g.real();
            const at = try g.b.addExtra(g.gpa, Air.ElemAssign{ .base = a.base, .count = a.count, .value = v });
            _ = try g.add(body, .{ .tag = .eassign, .data = .{ .pl_op = .{ .operand = index, .payload = at } } });
            return;
        }
        const e = try g.eload(body, index);
        try (if (a.int) &g.ints else &g.reals).append(g.gpa, e);
    }

    /// §3.2.2 array versions: a fresh one, up to two `store`s each from
    /// the one before (a version is dead once stored from), and an element
    /// of the last at an index that may lie outside it.
    fn version(g: *Gen, body: *std.ArrayList(Inst.Index)) !void {
        const ints = g.r.boolean();
        const ty = try g.ip.get(g.gpa, .{ .array_type = .{ .len = 1 + g.r.uintLessThan(u32, 3), .elem = if (ints) .integer_type else .real_type } });
        var v = try g.add(body, .{ .tag = .anew, .data = .{ .ty_pl = .{ .ty = ty, .payload = 0 } } });
        for (0..g.r.uintLessThan(u8, 3)) |_| {
            const at = try g.b.addExtra(g.gpa, Air.Bin{ .lhs = try g.int(), .rhs = if (ints) try g.int() else try g.real() });
            v = try g.add(body, .{ .tag = .store, .data = .{ .pl_op = .{ .operand = v, .payload = at } } });
        }
        const e = try g.bin(body, if (ints) .iload else .fload, v, try g.int());
        try (if (ints) &g.ints else &g.reals).append(g.gpa, e);
    }

    /// A call of a `calls` callee, or of the unknown one past them, over
    /// up to two real or integer arguments, typed real or integer.
    fn call(g: *Gen, body: *std.ArrayList(Inst.Index)) !void {
        var args: [2]Inst.Ref = undefined;
        const n = g.r.uintLessThan(u32, args.len + 1);
        for (args[0..n]) |*a| a.* = if (g.r.uintLessThan(u8, 4) == 0) try g.int() else try g.real();
        const at = try g.b.addExtra(g.gpa, Air.Call{ .callee = g.r.uintLessThan(u32, calls.len + 1), .args_len = n });
        try g.b.extra.appendSlice(g.gpa, @ptrCast(args[0..n]));
        const is_int = g.r.uintLessThan(u8, 4) == 0;
        const v = try g.add(body, .{ .tag = .call, .data = .{ .ty_pl = .{ .ty = if (is_int) .integer_type else .real_type, .payload = at } } });
        try (if (is_int) &g.ints else &g.reals).append(g.gpa, v);
    }

    fn eload(g: *Gen, body: *std.ArrayList(Inst.Index), index: Inst.Ref) !Inst.Ref {
        const a = g.array;
        const at = try g.b.addExtra(g.gpa, Air.Elem{ .base = a.base, .count = a.count, .zero = .fromIntern(if (a.int) .zero else .zero_real) });
        return g.add(body, .{ .tag = .eload, .data = .{ .pl_op = .{ .operand = index, .payload = at } } });
    }

    fn cond(g: *Gen, body: *std.ArrayList(Inst.Index)) !Inst.Ref {
        const c = try g.bin(body, cmp_ops[g.r.uintLessThan(usize, cmp_ops.len)], try g.real(), try g.real());
        return switch (g.r.uintLessThan(u8, 6)) {
            0 => g.un(body, .lognot, c),
            1 => g.bin(body, .ine, c, .fromIntern(.zero)),
            else => c,
        };
    }

    /// `block(real) { cond_br(x OP c, { y = f(x); ...; br y }, { ...; br z }) }`.
    fn guarded(g: *Gen, body: *std.ArrayList(Inst.Index), depth: u32) !void {
        const x = try g.real();
        const k: Inst.Ref = .fromIntern(try g.ip.get(g.gpa, .{ .float = ([_]f64{ 0, -1, 1, 0.5 })[g.r.uintLessThan(usize, 4)] }));
        const c = if (g.r.uintLessThan(u8, 4) == 0) try g.cond(body) else try g.bin(body, if (g.r.boolean()) .fgt else .fge, x, k);
        const blk = try g.b.addInst(g.gpa, .{ .tag = .block, .data = undefined });
        var arms: [2]std.ArrayList(Inst.Index) = .{ .empty, .empty };
        defer for (&arms) |*a| a.deinit(g.gpa);
        for (&arms, 0..) |*arm, side| {
            const mark = .{ g.reals.items.len, g.ints.items.len };
            if (side == 0 and g.r.boolean()) try g.reals.append(g.gpa, try g.un(arm, guarded_ops[g.r.uintLessThan(usize, guarded_ops.len)], x));
            try g.statements(arm, depth + 1);
            const out = try g.real();
            g.reals.shrinkRetainingCapacity(mark[0]);
            g.ints.shrinkRetainingCapacity(mark[1]);
            _ = try g.add(arm, .{ .tag = .br, .data = .{ .br = .{ .block_inst = blk, .operand = out } } });
        }
        const cb = try g.b.addCondBr(g.gpa, c, arms[0].items, arms[1].items);
        try g.b.setBody(g.gpa, blk, .real_type, &.{cb});
        try body.append(g.gpa, blk);
        try g.reals.append(g.gpa, .fromIndex(blk));
    }

    /// `k = 0; while (k < n) { ...; k = k + 1; }` with n in 1..3.
    fn loop(g: *Gen, body: *std.ArrayList(Inst.Index), depth: u32) !void {
        const k = (try g.add(body, .{ .tag = .alloc, .data = .{ .ty = .integer_type } })).toIndex().?;
        const out = try g.b.addInst(g.gpa, .{ .tag = .block, .data = undefined });
        const lp = try g.b.addInst(g.gpa, .{ .tag = .loop, .data = undefined });
        var head: std.ArrayList(Inst.Index) = .empty;
        defer head.deinit(g.gpa);
        var then: std.ArrayList(Inst.Index) = .empty;
        defer then.deinit(g.gpa);
        const k0 = try g.un(&head, .load, .fromIndex(k));
        const n: Inst.Ref = .fromIntern(try g.ip.get(g.gpa, .{ .int = .{ .ty = .integer_type, .storage = .{ .small = g.r.intRangeAtMost(i64, 1, 3) } } }));
        const go = try g.bin(&head, .ilt, k0, n);
        const mark = .{ g.reals.items.len, g.ints.items.len };
        try g.ints.append(g.gpa, k0);
        try g.statements(&then, depth + 1);
        g.reals.shrinkRetainingCapacity(mark[0]);
        g.ints.shrinkRetainingCapacity(mark[1]);
        const k1 = try g.bin(&then, .iadd, k0, .fromIntern(.one));
        _ = try g.bin(&then, .assign, .fromIndex(k), k1);
        _ = try g.add(&then, .{ .tag = .repeat, .data = .{ .repeat = .{ .loop_inst = lp } } });
        const leave = try g.b.addInst(g.gpa, .{ .tag = .br, .data = .{ .br = .{ .block_inst = out, .operand = .none } } });
        try head.append(g.gpa, try g.b.addCondBr(g.gpa, go, then.items, &.{leave}));
        try g.b.setBody(g.gpa, lp, .none, head.items);
        try g.b.setBody(g.gpa, out, .none, &.{lp});
        try body.append(g.gpa, out);
    }
};

/// Returns a random well-formed program. Its `Air` is the caller's to free.
pub fn generate(gpa: Allocator, ip: *InternPool, r: std.Random) !Program {
    var g: Gen = .{ .gpa = gpa, .ip = ip, .r = r, .b = try .init(gpa) };
    defer g.deinit();
    var p: Program = .{ .air = undefined, .shapes = undefined, .bound = if (r.boolean()) 10.0 else null, .root = undefined, .held = undefined };
    var main: std.ArrayList(Inst.Index) = .empty;
    defer main.deinit(gpa);
    for (&p.shapes, 0..) |*s, i| {
        s.* = r.enumValue(Shape);
        try g.reals.append(gpa, try g.add(&main, .{ .tag = .arg, .data = .{ .ty_index = .{ .ty = .real_type, .index = @intCast(i) } } }));
    }
    for (0..probes_n) |i| try g.reals.append(gpa, try g.add(&main, .{ .tag = .probe, .data = .{ .ty_index = .{ .ty = .real_type, .index = @intCast(i) } } }));
    for (&p.held) |*h| {
        h.* = (try g.add(&main, .{ .tag = .alloc, .data = .{ .ty = .real_type } })).toIndex().?;
        try g.slots.append(gpa, h.*);
    }
    g.array = .{ .base = undefined, .count = 2 + r.uintLessThan(u32, 3), .int = r.boolean() };
    for (0..g.array.count) |k| {
        const s = try g.add(&main, .{ .tag = .alloc, .data = .{ .ty = if (g.array.int) .integer_type else .real_type } });
        if (k == 0) g.array.base = s.toIndex().?;
    }
    try g.statements(&main, 0);
    // The root reads the last values, every slot and an array element (on
    // the oracle's slice, every element write), so all are on its slice.
    var sum = g.reals.items[g.reals.items.len - 1];
    for (g.slots.items) |s| sum = try g.bin(&main, .fadd, sum, try g.add(&main, .{ .tag = .load, .data = .{ .un_op = .fromIndex(s) } }));
    sum = try g.bin(&main, .fadd, sum, g.reals.items[r.uintLessThan(usize, g.reals.items.len)]);
    const k: Inst.Ref = .fromIntern(try ip.get(gpa, .{ .int = .{ .ty = .integer_type, .storage = .{ .small = r.uintLessThan(u32, g.array.count) } } }));
    const e = try g.eload(&main, k);
    sum = try g.bin(&main, .fadd, sum, if (g.array.int) try g.un(&main, .if_cast, e) else e);
    _ = try g.add(&main, .{ .tag = .ret, .data = .{ .un_op = sum } });
    p.root = sum;
    p.air = try g.b.finish(gpa, main.items);
    return p;
}

/// Writes one sample inside the contract: each parameter in its range, each
/// probe inside the bound (or anywhere finite).
pub fn sample(p: *const Program, r: std.Random, args: *[params_n]interp.Value, probes: *[probes_n]f64) void {
    for (args, p.shapes) |*a, s| a.* = .{ .real = inShape(r, s) };
    for (probes) |*x| x.* = if (p.bound) |b| (if (r.uintLessThan(u8, 8) == 0) (if (r.boolean()) b else -b) else (r.float(f64) * 2 - 1) * b) else wide(r);
    for (args) |a| assert(math.isFinite(a.real));
}

/// Writes one sample for the Float oracle: with probability 1/2 every input
/// inside its box, else each input inside or outside it at random.
pub fn sampleBox(p: *const Program, r: std.Random, bound: f64, args: *[params_n]interp.Value, probes: *[probes_n]f64) void {
    assert(bound > 0);
    const all_in = r.boolean();
    for (args, p.shapes) |*a, s| a.* = .{ .real = if (all_in or r.boolean()) inBox(r, s) else outShape(r, s) };
    for (probes) |*x| x.* = if (all_in or r.boolean()) inBound(r, bound) else outBound(r, bound);
    if (all_in) for (args, p.shapes) |a, s| assert(admits(s, a.real));
}

/// Whether `x` lies in shape `s`'s §3.4.2 range, read off the shape itself
/// (not through `Interval.fromRanges`): the oracle's own box. An unranged
/// parameter admits everything, NaN included; `exclude 0` admits ±inf but
/// not NaN, which fails every comparison of an entry check.
pub fn admits(s: Shape, x: f64) bool {
    return switch (s) {
        .none => true,
        .positive_open => x > 0 and x < math.inf(f64),
        .one_to_ten => x >= 1 and x <= 10,
        .unit_closed => x >= -1 and x <= 1,
        .negative => x >= -10 and x <= -1,
        .nonzero => x != 0 and !math.isNan(x),
        .unit_open => x > -1 and x < 1,
        .non_negative => x >= 0 and x <= 10,
    };
}

/// Returns shape `s` as §3.4.2 ranges.
pub fn ranges(s: Shape) []const Interval.Range {
    const inf = math.inf(f64);
    return switch (s) {
        .none => &.{},
        .positive_open => &.{.{ .kind = .from, .lo = 0, .hi = inf, .lo_inclusive = false, .hi_inclusive = false }},
        .one_to_ten => &.{.{ .kind = .from, .lo = 1, .hi = 10 }},
        .unit_closed => &.{.{ .kind = .from, .lo = -1, .hi = 1 }},
        .negative => &.{.{ .kind = .from, .lo = -10, .hi = -1 }},
        .nonzero => &.{.{ .kind = .exclude, .lo = 0, .hi = 0 }},
        .unit_open => &.{.{ .kind = .from, .lo = -1, .hi = 1, .lo_inclusive = false, .hi_inclusive = false }},
        .non_negative => &.{.{ .kind = .from, .lo = 0, .hi = 10 }},
    };
}

// ---- private ----

/// Each callee's value over the sum of its arguments, read off the
/// callee's row by hand (not through `Interval.call`): an `invariant`
/// callee's a function of the arguments alone, the rest's of the clock too;
/// inside the row's range, and reaching its ends (0, the huge, inf and NaN
/// where the range admits them).
fn hostValue(ctx: *anyopaque, callee: u32, args: []const interp.Value) interp.Error!interp.Value {
    assert(callee <= calls.len);
    const clock: *u32 = @ptrCast(@alignCast(ctx));
    clock.* +%= 1;
    const t: f64 = @floatFromInt(clock.* % 3);
    var x: f64 = 0;
    for (args) |a| x += switch (a) {
        .real => |v| v,
        .int => |v| @floatFromInt(v),
        .array, .str => unreachable, // the generator passes numbers
    };
    const finite = math.isFinite(x);
    return switch (callee) {
        0 => .{ .real = 1 / (x - t) },
        1 => .{ .real = if (finite and x != 0) @abs(x) else 1 },
        2 => .{ .real = if (finite) @abs(x) + t else t },
        3 => .{ .int = @intFromBool(x > 0) },
        4 => .{ .real = if (finite) x + t else t },
        5 => .{ .int = if (finite) math.lossyCast(i64, x) else 0 },
        else => .{ .real = x + t }, // else: the unknown callee past the table
    };
}

/// A finite double from a wide spread: small, log-uniform, and the edges.
fn wide(r: std.Random) f64 {
    return switch (r.uintLessThan(u8, 10)) {
        0...3 => (r.float(f64) * 2 - 1) * 10,
        4...6 => (if (r.boolean()) @as(f64, 1) else -1) * @exp((r.float(f64) * 2 - 1) * 100),
        7 => ([_]f64{ 0, 1, -1, 1e-300, -1e-300, 1e300, -1e300, math.floatMax(f64), -math.floatMax(f64), math.floatTrueMin(f64) })[r.uintLessThan(usize, 10)],
        else => r.floatNorm(f64),
    };
}

/// ±inf or NaN.
fn special(r: std.Random) f64 {
    return ([_]f64{ math.inf(f64), -math.inf(f64), math.nan(f64) })[r.uintLessThan(usize, 3)];
}

/// A parameter inside its box: an unranged one is sometimes ±inf or NaN.
fn inBox(r: std.Random, s: Shape) f64 {
    if (s == .none and r.uintLessThan(u8, 8) == 0) return special(r);
    return inShape(r, s);
}

/// A parameter outside its box, or, for `.none` (no outside), anything.
fn outShape(r: std.Random, s: Shape) f64 {
    // Bound: a few draws, most of which miss a narrow range.
    for (0..8) |_| {
        const x = if (r.uintLessThan(u8, 4) == 0) special(r) else wide(r);
        if (!admits(s, x)) return x;
    }
    return math.nan(f64);
}

/// A probe inside `[-b, b]`, often at an end.
fn inBound(r: std.Random, b: f64) f64 {
    if (r.uintLessThan(u8, 8) == 0) return if (r.boolean()) b else -b;
    return (r.float(f64) * 2 - 1) * b;
}

/// A probe outside `[-b, b]`: just past it, a few times it, an overflowing
/// magnitude, ±inf or NaN.
fn outBound(r: std.Random, b: f64) f64 {
    const sign: f64 = if (r.boolean()) 1 else -1;
    const u = r.float(f64);
    const x = switch (r.uintLessThan(u8, 6)) {
        0 => sign * math.nextAfter(f64, b, math.inf(f64)),
        1 => sign * b * (2 + 9 * u),
        2 => sign * ([_]f64{ 1e300, math.floatMax(f64), math.inf(f64) })[r.uintLessThan(usize, 3)],
        3 => math.nan(f64),
        else => sign * b * (2 + @exp(u * 700)),
    };
    assert(!(@abs(x) <= b));
    return x;
}

fn inShape(r: std.Random, s: Shape) f64 {
    const u = r.float(f64);
    const edge = r.uintLessThan(u8, 8) == 0;
    return switch (s) {
        .none => wide(r),
        .positive_open => blk: {
            const x = @abs(wide(r));
            break :blk if (x == 0) math.floatTrueMin(f64) else x;
        },
        .one_to_ten => if (edge) (if (r.boolean()) @as(f64, 1) else 10) else 1 + 9 * u,
        .unit_closed => if (edge) (if (r.boolean()) @as(f64, 1) else -1) else u * 2 - 1,
        .negative => if (edge) (if (r.boolean()) @as(f64, -1) else -10) else -1 - 9 * u,
        .nonzero => blk: {
            const x = wide(r);
            break :blk if (x == 0) 1 else x;
        },
        .unit_open => blk: {
            const x = u * 2 - 1;
            break :blk if (x == -1) 0 else x;
        },
        .non_negative => if (edge) (if (r.boolean()) @as(f64, 0) else 10) else 10 * u,
    };
}
