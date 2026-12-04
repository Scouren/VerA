//! `test-kernels-ref`: the kernels' oracles that do not need the old
//! kernels (research/plan/switch.md P8b; `kernels.zig` holds `std_kernels`
//! to them until C1): (1) fold equals device (`kernels/fold_device.zig`);
//! (2) each library function's device error inside `Interval.libErr`
//! (`kernels/lib_err.zig`, against the f128 reference); (3) the `W == 1`
//! oracle of Gompute's vector math: `exp`, `log` and `pow` on a
//! `@Vector(4, f64)` equal, lane for lane and bit for bit (any NaN equals
//! any NaN), the scalar call on that lane, over the specials and seeded
//! draws.
//! Cites: VAMS-2023 §4.3 (Table 4-14).
//!
//! Contents: none public; tests only.

const std = @import("std");
const M = @import("gompute_math");
const fold_device = @import("kernels/fold_device.zig");
const lib_err = @import("kernels/lib_err.zig");

/// Seeded vectors per function.
const draws = 100_000;
const W = 4;
const V = @Vector(W, f64);

// ---- private ----

const specials = [_]f64{ 0.0, -0.0, std.math.inf(f64), -std.math.inf(f64), std.math.nan(f64), std.math.floatTrueMin(f64), std.math.floatMin(f64), std.math.floatMax(f64), -std.math.floatMax(f64), 1.0, -1.0, 0.5, 2.0, 709.78, -745.2, 1e-300, 1e300 };

/// One lane's operand: a special, any bit pattern, or a moderate real.
fn draw(rnd: std.Random, k: usize, lane: usize) f64 {
    if (k < specials.len) return specials[(k + lane * 5) % specials.len];
    return switch (rnd.uintLessThan(u8, 3)) {
        0 => @bitCast(rnd.int(u64)),
        1 => (rnd.float(f64) - 0.5) * 1400,
        else => (rnd.float(f64) - 0.5) * 8,
    };
}

fn same(a: f64, b: f64) bool {
    if (std.math.isNan(a) and std.math.isNan(b)) return true;
    return @as(u64, @bitCast(a)) == @as(u64, @bitCast(b));
}

test "kernels-ref: Sema's folded constant equals the device's run-time value" {
    try std.testing.expectEqual(@as(u32, 0), fold_device.run());
}

test "kernels-ref: each library function's device error is inside Interval.libErr" {
    try std.testing.expectEqual(@as(u32, 0), lib_err.run());
}

test "kernels-ref: Gompute's exp, log and pow on a vector equal the scalar call lane for lane" {
    var prng = std.Random.DefaultPrng.init(0x6_0_4D_E);
    const rnd = prng.random();
    var failures: u32 = 0;
    inline for (.{ "exp", "log", "pow" }) |name| {
        for (0..specials.len + draws) |k| {
            var x: [W]f64 = undefined;
            var y: [W]f64 = undefined;
            for (&x, &y, 0..) |*a, *b, lane| {
                a.* = draw(rnd, k, lane);
                b.* = draw(rnd, k, lane + 1);
            }
            const xv: V = x;
            const yv: V = y;
            const got: [W]f64 = if (comptime std.mem.eql(u8, name, "pow")) M.pow(xv, yv) else @field(M, name)(xv);
            for (got, x, y, 0..) |g, a, b, lane| {
                const want = if (comptime std.mem.eql(u8, name, "pow")) M.pow(a, b) else @field(M, name)(a);
                if (same(g, want)) continue;
                failures += 1;
                if (failures <= 5) std.debug.print("kernels-ref: {s} lane {d} at {e} {e}: vector {e}, scalar {e}\n", .{ name, lane, a, b, g, want });
            }
        }
    }
    try std.testing.expectEqual(@as(u32, 0), failures);
}
