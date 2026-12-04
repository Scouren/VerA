//! `test-air-ref`: `Air.interp` held to oracles that do not need the old
//! pipeline (research/plan/switch.md P8a; `air.zig` holds it to the old
//! fold until C1). For the opcodes with a high-precision reference (exp,
//! pow, tan, log10) every answer over the specials (every pair, for pow)
//! and `random_per_opcode` seeded draws is within that opcode's documented
//! bound of the f128 value of `kernels/reference.zig` (error ~2^-100); an
//! operand set the reference has no value for is skipped and counted. Then
//! structured control against independent models: a loop summing 1..n
//! against n(n+1)/2, nested `cond_br`s against a Zig `if` chain, and the
//! metamorphic pair `select` / `block` + `cond_br`, bit for bit.
//! Cites: VAMS-2023 §4.2, §4.3 (Tables 4-14, 4-15), §4.2.12, §5.8.
//!
//! Contents: none public; tests only.

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const Air = @import("air");
const InternPool = @import("intern_pool");
const reference = @import("kernels/reference.zig");
const interp = Air.interp;
const Inst = Air.Inst;
const Value = interp.Value;

/// Seeded random operand sets per opcode.
const random_per_opcode = 100_000;
/// Failures printed per opcode.
const examples_max = 3;

/// An opcode the f128 reference judges, and the interpreter's documented
/// accuracy there, in ulps: each is computed in f128 and rounded once
/// (`src/Air/interp.zig`, `Air/tan.zig`), so half an ulp plus f128's error
/// and the reference's, far inside the 0.001 added.
const Judged = struct { tag: Inst.Tag, arity: u8, bound: f64 };
const judged = [_]Judged{
    .{ .tag = .exp, .arity = 1, .bound = 0.501 },
    .{ .tag = .pow, .arity = 2, .bound = 0.501 },
    .{ .tag = .tan, .arity = 1, .bound = 0.501 },
    .{ .tag = .log10, .arity = 1, .bound = 0.501 },
};

/// The real specials: ±0, ±inf, NaN, the smallest subnormal, the largest
/// double, ±1, the integer limits as reals, and §4.2.1.1's rounding ties.
const real_specials = [_]f64{
    0.0,                     -0.0,                       std.math.inf(f64),           -std.math.inf(f64),
    std.math.nan(f64),       std.math.floatTrueMin(f64), -std.math.floatTrueMin(f64), std.math.floatMax(f64),
    -std.math.floatMax(f64), 1.0,                        -1.0,                        2147483647.0,
    -2147483648.0,           9223372036854775807.0,      -9223372036854775808.0,      2.5,
    -2.5,                    0.5,
};

// ---- private ----

/// Returns the Air body `arg0 [, arg1]; op; ret`.
fn build(gpa: Allocator, tag: Inst.Tag, scalar: Air.Scalar, arity: u8) !Air {
    var b = try Air.Builder.init(gpa);
    defer b.deinit(gpa);
    const ty: InternPool.Index = if (scalar == .real) .real_type else .integer_type;
    var body: [4]Inst.Index = undefined;
    for (0..arity) |k| body[k] = try b.addInst(gpa, .{ .tag = .arg, .data = .{ .ty_index = .{ .ty = ty, .index = @intCast(k) } } });
    const a0: Inst.Ref = .fromIndex(body[0]);
    body[arity] = if (arity == 1) try b.addUnOp(gpa, tag, a0) else try b.addBinOp(gpa, tag, a0, .fromIndex(body[1]));
    body[arity + 1] = try b.addUnOp(gpa, .ret, .fromIndex(body[arity]));
    return b.finish(gpa, body[0 .. arity + 2]);
}

/// A real from one of four regions: any bit pattern, [-10, 10], [-1.5,
/// 1.5] (the Table 4-15 domains' edges), or a small integer.
fn randomReal(rnd: std.Random) f64 {
    return switch (rnd.uintLessThan(u8, 4)) {
        0 => @bitCast(rnd.int(u64)),
        1 => (rnd.float(f64) - 0.5) * 20,
        2 => (rnd.float(f64) - 0.5) * 3,
        else => @floatFromInt(rnd.intRangeAtMost(i8, -5, 5)),
    };
}

/// An integer from one of three regions: a small one (shift counts
/// included), any 32-bit one, any 64-bit one.
fn randomInt(rnd: std.Random) i64 {
    return switch (rnd.uintLessThan(u8, 3)) {
        0 => rnd.intRangeAtMost(i64, -70, 70),
        1 => rnd.int(i32),
        else => rnd.int(i64),
    };
}

/// Returns `ret select(c, x, y)` or `ret block { cond_br(c, br x, br y) }`
/// over args c (integer), x and y (real).
fn selectOrBranch(gpa: Allocator, form: Inst.Tag) !Air {
    var b = try Air.Builder.init(gpa);
    defer b.deinit(gpa);
    const c = try b.addInst(gpa, .{ .tag = .arg, .data = .{ .ty_index = .{ .ty = .integer_type, .index = 0 } } });
    const x = try b.addInst(gpa, .{ .tag = .arg, .data = .{ .ty_index = .{ .ty = .real_type, .index = 1 } } });
    const y = try b.addInst(gpa, .{ .tag = .arg, .data = .{ .ty_index = .{ .ty = .real_type, .index = 2 } } });
    const v = if (form == .select) try b.addInst(gpa, .{ .tag = .select, .data = .{ .pl_op = .{
        .operand = .fromIndex(c),
        .payload = try b.addExtra(gpa, Air.Bin{ .lhs = .fromIndex(x), .rhs = .fromIndex(y) }),
    } } }) else blk: {
        const v = try b.addInst(gpa, .{ .tag = .block, .data = undefined });
        const cb = try b.addCondBr(gpa, .fromIndex(c), &.{try brTo(&b, gpa, v, .fromIndex(x))}, &.{try brTo(&b, gpa, v, .fromIndex(y))});
        try b.setBody(gpa, v, .real_type, &.{cb});
        break :blk v;
    };
    const ret = try b.addUnOp(gpa, .ret, .fromIndex(v));
    return b.finish(gpa, &.{ c, x, y, v, ret });
}

fn brTo(b: *Air.Builder, gpa: Allocator, block: Inst.Index, operand: Inst.Ref) !Inst.Index {
    return b.addInst(gpa, .{ .tag = .br, .data = .{ .br = .{ .block_inst = block, .operand = operand } } });
}

test "air-ref: exp, pow, tan, log10 within their bound of the f128 reference" {
    const gpa = std.testing.allocator;
    var ip = try InternPool.init(gpa);
    defer ip.deinit(gpa);
    var prng = std.Random.DefaultPrng.init(0xA1_2_F01D);
    const rnd = prng.random();
    var failures: u64 = 0;
    for (judged) |j| {
        var air = try build(gpa, j.tag, .real, j.arity);
        defer air.deinit(gpa);
        try Air.Verify.check(gpa, air, &ip);
        var buf: [4096]u8 = undefined;
        var compared: u64 = 0;
        var no_reference: u64 = 0;
        var worst: f64 = 0;
        var printed: u32 = 0;
        const pairs = if (j.arity == 1) real_specials.len else real_specials.len * real_specials.len;
        for (0..pairs + random_per_opcode) |k| {
            var args: [2]Value = undefined;
            for (args[0..j.arity], 0..) |*a, i| {
                const special = if (i == 0) k % real_specials.len else k / real_specials.len;
                a.* = .{ .real = if (k < pairs) real_specials[special] else randomReal(rnd) };
            }
            var fba: std.heap.FixedBufferAllocator = .init(&buf);
            const got = (try interp.run(fba.allocator(), air, &ip, .{ .args = args[0..j.arity], .loop_cap = 0 })).real;
            const x = args[0].real;
            const y = if (j.arity > 1) args[1].real else 0;
            const q = switch (j.tag) {
                inline .exp, .pow, .tan, .log10 => |t| reference.of(@tagName(t), x, y),
                else => unreachable, // else: `judged` names these four
            } orelse {
                no_reference += 1;
                continue;
            };
            compared += 1;
            // The reference rounded to f64 (an overflow to inf included) is
            // the correctly rounded answer.
            if (@as(u64, @bitCast(got)) == @as(u64, @bitCast(@as(f64, @floatCast(q))))) continue;
            const e = reference.ulpErr(got, q);
            worst = @max(worst, e);
            if (e <= j.bound) continue;
            failures += 1;
            if (printed < examples_max) std.debug.print("air-ref: {s} at {e} {e}: interp {e}, {d:.3} ulp from f128 (bound {d})\n", .{ @tagName(j.tag), x, y, got, e, j.bound });
            printed += 1;
        }
        assert(compared + no_reference == pairs + random_per_opcode);
        std.debug.print("air-ref: {s}: {d} operand sets within {d:.3} ulp at most, {d} with no reference value\n", .{ @tagName(j.tag), compared, worst, no_reference });
    }
    try std.testing.expectEqual(@as(u64, 0), failures);
}

test "control: a loop over two slots sums 1..n" {
    // Oracle: n(n+1)/2, exact in f64 for these n.
    //   s = 0.0; i = 0; block { loop { i = i + 1; if (i <= n) { s = s + if_cast(i); repeat } else br } }; ret s
    const gpa = std.testing.allocator;
    var ip = try InternPool.init(gpa);
    defer ip.deinit(gpa);
    var b = try Air.Builder.init(gpa);
    defer b.deinit(gpa);
    const n = try b.addInst(gpa, .{ .tag = .arg, .data = .{ .ty_index = .{ .ty = .integer_type, .index = 0 } } });
    const s = try b.addInst(gpa, .{ .tag = .alloc, .data = .{ .ty = .real_type } });
    const i = try b.addInst(gpa, .{ .tag = .alloc, .data = .{ .ty = .integer_type } });
    const out = try b.addInst(gpa, .{ .tag = .block, .data = undefined });
    const lp = try b.addInst(gpa, .{ .tag = .loop, .data = undefined });
    const i_old = try b.addUnOp(gpa, .load, .fromIndex(i));
    const i_new = try b.addBinOp(gpa, .iadd, .fromIndex(i_old), .fromIntern(.one));
    const set_i = try b.addBinOp(gpa, .assign, .fromIndex(i), .fromIndex(i_new));
    const go = try b.addBinOp(gpa, .ile, .fromIndex(i_new), .fromIndex(n));
    const s0 = try b.addUnOp(gpa, .load, .fromIndex(s));
    const ir = try b.addUnOp(gpa, .if_cast, .fromIndex(i_new));
    const s1 = try b.addBinOp(gpa, .fadd, .fromIndex(s0), .fromIndex(ir));
    const set_s = try b.addBinOp(gpa, .assign, .fromIndex(s), .fromIndex(s1));
    const again = try b.addInst(gpa, .{ .tag = .repeat, .data = .{ .repeat = .{ .loop_inst = lp } } });
    const done = try b.addInst(gpa, .{ .tag = .br, .data = .{ .br = .{ .block_inst = out, .operand = .none } } });
    const cb = try b.addCondBr(gpa, .fromIndex(go), &.{ s0, ir, s1, set_s, again }, &.{done});
    try b.setBody(gpa, lp, .none, &.{ i_old, i_new, set_i, go, cb });
    try b.setBody(gpa, out, .none, &.{lp});
    const r = try b.addUnOp(gpa, .load, .fromIndex(s));
    const ret = try b.addUnOp(gpa, .ret, .fromIndex(r));
    var air = try b.finish(gpa, &.{ n, s, i, out, r, ret });
    defer air.deinit(gpa);
    try Air.Verify.check(gpa, air, &ip);
    var arena: std.heap.ArenaAllocator = .init(gpa);
    defer arena.deinit();
    for ([_]i64{ 0, 1, 2, 3, 10, 99, 1000, -5 }) |k| {
        const got = try interp.run(arena.allocator(), air, &ip, .{ .args = &.{.{ .int = k }}, .loop_cap = 1001 });
        const want: f64 = if (k < 0) 0 else @floatFromInt(@divExact(k * (k + 1), 2));
        try std.testing.expectEqual(want, got.real);
    }
}

test "control: nested cond_br with block results against an if chain" {
    // Oracle: the same piecewise function as a Zig `if` chain, over seeded
    // random x and the specials:
    //   x < 0 ? (x < -1 ? -2 : -1) : (x > 1 ? 2 : (x == 0 ? 0 : 1)), NaN -> 1
    const gpa = std.testing.allocator;
    var ip = try InternPool.init(gpa);
    defer ip.deinit(gpa);
    var b = try Air.Builder.init(gpa);
    defer b.deinit(gpa);
    const two: Inst.Ref = .fromIntern(.two_real);
    const neg_two: Inst.Ref = .fromIntern(try ip.get(gpa, .{ .float = -2.0 }));
    const x = try b.addInst(gpa, .{ .tag = .arg, .data = .{ .ty_index = .{ .ty = .real_type, .index = 0 } } });
    const outer = try b.addInst(gpa, .{ .tag = .block, .data = undefined });
    const neg = try b.addBinOp(gpa, .flt, .fromIndex(x), .fromIntern(.zero_real));
    // then: x < -1 ? -2 : -1
    const lt1 = try b.addBinOp(gpa, .flt, .fromIndex(x), .fromIntern(.neg_one_real));
    const t_cb = try b.addCondBr(gpa, .fromIndex(lt1), &.{try brTo(&b, gpa, outer, neg_two)}, &.{try brTo(&b, gpa, outer, .fromIntern(.neg_one_real))});
    // else: x > 1 ? 2 : (x == 0 ? 0 : 1), the inner choice its own block
    const gt1 = try b.addBinOp(gpa, .fgt, .fromIndex(x), .fromIntern(.one_real));
    const inner = try b.addInst(gpa, .{ .tag = .block, .data = undefined });
    const is0 = try b.addBinOp(gpa, .feq, .fromIndex(x), .fromIntern(.zero_real));
    const i_cb = try b.addCondBr(gpa, .fromIndex(is0), &.{try brTo(&b, gpa, inner, .fromIntern(.zero_real))}, &.{try brTo(&b, gpa, inner, .fromIntern(.one_real))});
    try b.setBody(gpa, inner, .real_type, &.{ is0, i_cb });
    const e_cb = try b.addCondBr(gpa, .fromIndex(gt1), &.{try brTo(&b, gpa, outer, two)}, &.{ inner, try brTo(&b, gpa, outer, .fromIndex(inner)) });
    const o_cb = try b.addCondBr(gpa, .fromIndex(neg), &.{ lt1, t_cb }, &.{ gt1, e_cb });
    try b.setBody(gpa, outer, .real_type, &.{ neg, o_cb });
    const ret = try b.addUnOp(gpa, .ret, .fromIndex(outer));
    var air = try b.finish(gpa, &.{ x, outer, ret });
    defer air.deinit(gpa);
    try Air.Verify.check(gpa, air, &ip);

    var arena: std.heap.ArenaAllocator = .init(gpa);
    defer arena.deinit();
    var prng = std.Random.DefaultPrng.init(0xC0_4D);
    for (0..20_000) |k| {
        const xv: f64 = if (k < real_specials.len) real_specials[k] else (prng.random().float(f64) - 0.5) * 6;
        const want: f64 = if (xv < 0) (if (xv < -1) -2 else -1) else if (xv > 1) 2 else if (xv == 0) 0 else 1;
        const got = try interp.run(arena.allocator(), air, &ip, .{ .args = &.{.{ .real = xv }}, .loop_cap = 0 });
        try std.testing.expectEqual(want, got.real);
    }
}

test "control: select and block + cond_br agree bit for bit (metamorphic)" {
    // `select(c, a, b)` and `block { cond_br(c, br a, br b) }` are the same
    // value (§4.2.12 / Legalize's if-conversion): same bits, NaN payloads
    // and -0.0 included.
    const gpa = std.testing.allocator;
    var ip = try InternPool.init(gpa);
    defer ip.deinit(gpa);
    var air_sel = try selectOrBranch(gpa, .select);
    defer air_sel.deinit(gpa);
    var air_br = try selectOrBranch(gpa, .cond_br);
    defer air_br.deinit(gpa);
    try Air.Verify.check(gpa, air_sel, &ip);
    try Air.Verify.check(gpa, air_br, &ip);

    var arena: std.heap.ArenaAllocator = .init(gpa);
    defer arena.deinit();
    var prng = std.Random.DefaultPrng.init(0x5E1EC7);
    const rnd = prng.random();
    for (0..20_000) |_| {
        const args = [_]Value{ .{ .int = randomInt(rnd) }, .{ .real = randomReal(rnd) }, .{ .real = randomReal(rnd) } };
        const in: interp.Inputs = .{ .args = &args, .loop_cap = 0 };
        const p = try interp.run(arena.allocator(), air_sel, &ip, in);
        const q = try interp.run(arena.allocator(), air_br, &ip, in);
        try std.testing.expectEqual(@as(u64, @bitCast(p.real)), @as(u64, @bitCast(q.real)));
        const want = if (args[0].int != 0) args[1].real else args[2].real;
        try std.testing.expectEqual(@as(u64, @bitCast(want)), @as(u64, @bitCast(p.real)));
    }
}

test {
    // The f128 reference's own cross-check.
    _ = reference;
}
