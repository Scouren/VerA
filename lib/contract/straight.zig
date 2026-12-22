//! The arithmetic of a straight-line kernel (`vera --kernel`): `W` operating
//! points in one `@Vector`, IEEE operations and fused multiply-add only, no
//! table and no branch, so a point's bits do not depend on `W` or on its
//! neighbours. `exp` and `log` hold about one unit in the last place over
//! the range a device reaches and are defined, not exact, outside it: both
//! clamp a NaN away, so a kernel's caller tests its voltages once.
//! Cites: §4.3.1; fdlibm `e_log.c` (the reduction and the kernel's
//! coefficients); Cody and Waite, Software Manual for the Elementary
//! Functions (the two-part ln 2).
//!
//! Contents:
//! - `pub fn Straight(comptime W: usize) type`: `V`, `M`, `con`, `load`, `store`, `fma`,
//!   `pick`, `both`, `invert`, `exp`, `log`

const std = @import("std");
const assert = std.debug.assert;

/// Arithmetic on `W` points at once.
pub fn Straight(comptime W: usize) type {
    comptime assert(W >= 1);
    return struct {
        /// One value per point.
        pub const V = @Vector(W, f64);
        /// One condition per point.
        pub const M = @Vector(W, bool);
        const U = @Vector(W, u64);
        const I = @Vector(W, i64);

        /// `x` at every point.
        pub inline fn con(x: f64) V {
            return @splat(x);
        }

        /// The `W` values of `column` from element `first`.
        pub inline fn load(column: [*]const f64, first: usize) V {
            return column[first..][0..W].*;
        }

        /// Writes the `W` values of `column` from element `first`.
        pub inline fn store(column: [*]f64, first: usize, x: V) void {
            column[first..][0..W].* = x;
        }

        /// `a * b + c`, rounded once.
        pub inline fn fma(a: V, b: V, c: V) V {
            return @mulAdd(V, a, b, c);
        }

        /// `m ? a : b`, per point.
        pub inline fn pick(m: M, a: V, b: V) V {
            return @select(f64, m, a, b);
        }

        /// Both conditions, per point.
        pub inline fn both(a: M, b: M) M {
            return @select(bool, a, b, @as(M, @splat(false)));
        }

        /// The opposite condition, per point.
        pub inline fn invert(a: M) M {
            return @select(bool, a, @as(M, @splat(false)), @as(M, @splat(true)));
        }

        /// `e ** x`, `x` clamped to [-745, 709.7] first, so a large argument
        /// gives a large number and a NaN one some number. `x = n ln 2 + r`
        /// with |r| <= 0.347; Taylor's series to degree 13 leaves 4e-18 of
        /// `e ** r`; `2 ** n` enters as two factors, so a subnormal result
        /// rounds once.
        pub inline fn exp(x0: V) V {
            @setFloatMode(.strict);
            const x = @min(@max(x0, con(-745.0)), con(709.7));
            const shift = con(0x1.8p52);
            const t = fma(x, con(0x1.71547652b82fep0), shift);
            const n = t - shift;
            const r = fma(-n, con(0x1.abc9e3b39803fp-56), fma(-n, con(0x1.62e42fefa39efp-1), x));
            const r2 = r * r;
            const r4 = r2 * r2;
            const a = fma(con(1.0 / 6.0), r, con(0.5));
            const b = fma(con(1.0 / 120.0), r, con(1.0 / 24.0));
            const c = fma(con(1.0 / 5040.0), r, con(1.0 / 720.0));
            const d = fma(con(1.0 / 362880.0), r, con(1.0 / 40320.0));
            const e = fma(con(1.0 / 39916800.0), r, con(1.0 / 3628800.0));
            const f = fma(con(1.0 / 6227020800.0), r, con(1.0 / 479001600.0));
            const high = fma(fma(f, r2, e), r4, fma(d, r2, c));
            const y = fma(fma(high, r4, fma(b, r2, a)), r2, r) + con(1.0);
            const power: U = @as(U, @bitCast(t)) -% @as(U, @bitCast(shift));
            const half: U = @bitCast(@as(I, @bitCast(power)) >> @splat(1));
            const one: U = @bitCast(con(1.0));
            const first: V = @bitCast(one +% (half << @splat(52)));
            const second: V = @bitCast(one +% ((power -% half) << @splat(52)));
            return y * first * second;
        }

        /// The natural logarithm: NaN below zero, -inf at zero, `x` at +inf,
        /// and a subnormal's as the least normal number's. fdlibm's
        /// reduction to [sqrt(1/2), sqrt 2) and its degree-14 kernel.
        pub inline fn log(x0: V) V {
            @setFloatMode(.strict);
            const x = @max(x0, con(std.math.floatMin(f64)));
            const bits: U = @bitCast(x);
            const root_half: U = @splat(0x3fe6a09e667f3bcd);
            const exponent: U = @bitCast(@as(I, @bitCast(bits -% root_half)) >> @splat(52));
            const m: V = @bitCast(bits -% (exponent << @splat(52)));
            const shift = con(0x1.8p52);
            const n = @as(V, @bitCast(@as(U, @bitCast(shift)) +% exponent)) - shift;
            const f = m - con(1.0);
            const z = f / (con(2.0) + f);
            const w = z * z;
            const w2 = w * w;
            const even = w2 * fma(w2, fma(w2, con(1.531383769920937332e-01), con(2.222219843214978396e-01)), con(3.999999999940941908e-01));
            const odd = w * fma(w2, fma(w2, fma(w2, con(1.479819860511658591e-01), con(1.818357216161805012e-01)), con(2.857142874366239149e-01)), con(6.666666666666735130e-01));
            const half = con(0.5) * f * f;
            const y = n * con(6.93147180369123816490e-01) - ((half - fma(z, half + odd + even, n * con(1.90821492927058770002e-10))) - f);
            const outside = pick(x0 < con(0.0), con(std.math.nan(f64)), con(-std.math.inf(f64)));
            return pick(x0 > con(0.0), pick(x0 < con(std.math.inf(f64)), y, x0), outside);
        }
    };
}

test "a point's bits do not depend on the width or on its neighbours" {
    // Oracle: the one-point instantiation. Arguments cross every reduction
    // seam, the clamps and the specials, each beside unrelated neighbours.
    var prng: std.Random.DefaultPrng = .init(0x57a1);
    const random = prng.random();
    const one = Straight(1);
    inline for (.{ 2, 4, 8 }) |W| {
        const wide = Straight(W);
        for (0..2000) |_| {
            var x: [W]f64 = undefined;
            for (&x) |*value| value.* = switch (random.uintLessThan(u32, 8)) {
                0 => 0,
                1 => std.math.inf(f64),
                2 => -std.math.inf(f64),
                3 => std.math.nan(f64),
                4 => 1600 * random.float(f64) - 800,
                else => @exp(40 * random.float(f64) - 20) * @as(f64, if (random.boolean()) 1 else -1),
            };
            const e: [W]f64 = wide.exp(x);
            const l: [W]f64 = wide.log(x);
            for (x, e, l) |value, got_exp, got_log| {
                const want_exp: [1]f64 = one.exp(.{value});
                const want_log: [1]f64 = one.log(.{value});
                try std.testing.expectEqual(@as(u64, @bitCast(want_exp[0])), @as(u64, @bitCast(got_exp)));
                if (std.math.isNan(want_log[0])) try std.testing.expect(std.math.isNan(got_log)) else try std.testing.expectEqual(want_log[0], got_log);
            }
        }
    }
}

test "log at its ends: NaN below zero, -inf at zero, inf at inf" {
    // Oracle: C99 F.9.3.7, except that a NaN argument is outside the contract.
    const one = Straight(1);
    const got: [3][1]f64 = .{ one.log(.{-1}), one.log(.{0}), one.log(.{std.math.inf(f64)}) };
    try std.testing.expect(std.math.isNan(got[0][0]));
    try std.testing.expectEqual(-std.math.inf(f64), got[1][0]);
    try std.testing.expectEqual(std.math.inf(f64), got[2][0]);
}
