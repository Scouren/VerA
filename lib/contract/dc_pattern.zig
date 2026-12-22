//! A device, a prepared card and an instance in; per residual row, the
//! unknowns its current depends on at DC with that card out (`dcPattern`).
//! The device's own `eval` runs in a structure family whose values carry,
//! beside their value at a probe point, the set of unknowns they depend on:
//! a product or a quotient drops an operand's set only when the other
//! operand is a constant zero of the card, so a term the card switches off
//! (a gate current under `igcmod = 0`) leaves no dependence, while a term
//! that merely vanishes at the probe keeps it. Decisions on the solution
//! take the probe's path; the pattern is the union over three probe points
//! (the device's `seed`, or zero, and two spreads), so a region that one
//! point misses another covers. A host builds its DC graph from it (the
//! wave-order start) without evaluating the circuit.
//! Cites: VAMS-2023 §5.6 (the structural Jacobian `jac_pattern`, of which
//! this is the card's subset), §9.17.3 (`seed`).
//!
//! Contents:
//! - `pub fn dcPattern(comptime D: type, comptime opts: RefOptions, model: *const D.Model, inst: InstancePtr(D)) [nU(D)]Mask(D)`
//! - members of the structure family: `collapse_applied`, `V`, `Of`, `con`, `sel`, `strip`, `B`, `to`, `val`,
//!   `ddxAt`, `partial`, `add`, `sub`, `neg`, `mul`, `div`, `scale`, `addC`, `exp`, `log`, `expm1`,
//!   `log1p`, `sqrt`, `sin`, `cos`, `tanh`, `sinh`, `cosh`, `atan`, `pow`, `lt`, `le`, `eq`
//! - members of the tests' device: `U`, `num_ports`, `Instance`, `jac_rows`

const std = @import("std");
const assert = std.debug.assert;
const family = @import("family.zig");
const gm = @import("gm.zig");
const masks = @import("masks.zig");
const rows_file = @import("rows.zig");
const sim_state = @import("sim_state.zig");
const testing = std.testing;
const nU = masks.nU;
const Mask = masks.Mask;
const InstancePtr = sim_state.InstancePtr;

/// The probe points beside the seed: each unknown at `spread_volts` times
/// a fixed fraction of its index, then at `spread_volts` less that.
const spread_volts = 1.2;

/// A MOS-like device for the tests: drain and source rows carry a channel
/// current, the gate row a tunnelling current the card scales by `igc`,
/// the bulk row a junction that `junction` switches by a card decision.
const Gated = struct {
    pub const U = enum(u8) { d, g, s, b };
    pub const num_ports: usize = 4;
    pub const Model = struct { igc: f64 = 0.0, junction: bool = true };
    pub const Instance = struct {};
    pub const jac_pattern = [4]u64{ 0b1111, 0b0111, 0b1111, 0b1101 };
    pub const jac_rows: u64 = 0b1111;

    pub fn eval(comptime S: type, x: *const [4]S.V, model: *const Model, _: *const Instance, _: sim_state.SimState) @Tuple(&@as([4]type, @splat(S.Of(0b1111)))) {
        const d = S.probe(0, x[0]);
        const g = S.probe(1, x[1]);
        const s = S.probe(2, x[2]);
        const b = S.probe(3, x[3]);
        const vds = d.sub(s);
        const vgs = g.sub(s);
        // Cut off below a volt of gate drive: no channel at the first probe.
        const on = vgs.val() > 0.5;
        const channel = if (on) vgs.addC(-0.5).mul(vds) else S.con(0.0);
        const tunnel = vgs.mul(S.con(model.igc)).exp().addC(-1.0).mul(S.con(model.igc));
        const junction = if (model.junction) b.sub(d).exp().addC(-1.0) else S.con(0.0);
        return .{ channel.sub(junction).to(0b1111), tunnel.to(0b1111), channel.neg().to(0b1111), junction.to(0b1111) };
    }
};

/// Per row of `D.eval`, the unknowns its current depends on at DC with
/// card `model` and instance `inst`: a subset of `jac_pattern` (and of the
/// columns `jac_const` stamps). `opts` is the host's family option
/// (`collapse_applied`), which decides the rows the device writes. Cost:
/// three evaluations of `eval` in the structure family.
pub fn dcPattern(comptime D: type, comptime opts: family.RefOptions, model: *const D.Model, inst: InstancePtr(D)) [nU(D)]Mask(D) {
    const n = nU(D);
    const S = Structure(Mask(D), opts);
    var seeded: [n]f64 = @splat(0.0);
    if (@hasDecl(D, "seed")) {
        const Bare = family.RefFamily(f64, &@as([n]u8, @splat(family.no_lane)), opts);
        for (&seeded, D.seed(Bare, model, inst, .{})) |*value, given| value.* = given orelse 0.0;
    }
    var spread: [n]f64 = undefined;
    var mirrored: [n]f64 = undefined;
    for (&spread, &mirrored, 0..) |*a, *b, u| {
        const fraction = @mod(@as(f64, @floatFromInt(u + 1)) * 0.6180339887498949, 1.0);
        a.* = spread_volts * fraction;
        b.* = spread_volts - a.*;
    }
    var pattern: [n]Mask(D) = @splat(0);
    for ([_]*const [n]f64{ &seeded, &spread, &mirrored }) |point| {
        const result = D.eval(S, point, model, inst, .{});
        inline for (&pattern, 0..) |*row, r| row.* |= result[r].d;
    }
    inline for (pattern, 0..) |row, r| assert(row & ~(masks.rowMask(D, r) | constColumns(D, r)) == 0);
    return pattern;
}

// ---- private ----

/// The columns `jac_const` gives row `r` a constant partial in, of any card.
fn constColumns(comptime D: type, r: usize) Mask(D) {
    var columns: Mask(D) = 0;
    for (masks.jacConst(D)) |entry| {
        if (@backingInt(entry.row) == r and entry.g != 0) columns |= @as(Mask(D), 1) << @intCast(@backingInt(entry.col));
    }
    return columns;
}

/// The structure family: a value at the probe point (`v`, which steers the
/// device's decisions there), the unknowns it may depend on (`d`), and
/// whether it may differ from one point to another (`varies`: a comparison
/// or a stripped value varies with no unknown of its own). One value type
/// for every mask.
fn Structure(comptime M: type, comptime opts: family.RefOptions) type {
    return struct {
        pub const collapse_applied = opts.collapse_applied;
        pub const V = f64;
        pub fn Of(comptime _: M) type {
            return B;
        }
        pub fn con(c: f64) B {
            return .{ .v = c, .d = 0, .varies = false };
        }
        pub fn probe(comptime u: usize, v: f64) B {
            return .{ .v = v, .d = @as(M, 1) << u, .varies = true };
        }
        /// A condition of the card picks an arm; one that varies may pick either, so both count.
        pub fn sel(c: B, a: B, b: B) B {
            if (!c.varies) return if (c.v != 0.0) a else b;
            return .{ .v = if (c.v != 0.0) a.v else b.v, .d = a.d | b.d, .varies = true };
        }
        /// The protocol's strip: the value, no unknowns, still varying.
        pub fn strip(a: B) B {
            return .{ .v = a.v, .d = 0, .varies = a.varies };
        }

        pub const B = struct {
            v: f64,
            d: M,
            varies: bool,

            /// Whether the value may be other than a constant zero.
            fn live(a: B) bool {
                return a.varies or a.v != 0.0;
            }
            fn unary(a: B, v: f64) B {
                return .{ .v = v, .d = a.d, .varies = a.varies };
            }
            pub fn to(a: B, comptime _: M) B {
                return a;
            }
            pub fn val(a: B) f64 {
                return a.v;
            }
            /// The partial's value is not this family's to know: it reads 0,
            /// as a family without lanes reads it.
            pub fn ddxAt(_: B, comptime _: usize) f64 {
                return 0.0;
            }
            /// §4.5.14 `ddx(a, V(u))`: it depends on what `a` does, where `a` depends on `u`.
            pub fn partial(a: B, comptime u: usize) B {
                if ((a.d >> u) & 1 == 0) return con(0.0);
                return .{ .v = 0.0, .d = a.d, .varies = true };
            }
            pub fn add(a: B, b: B) B {
                return .{ .v = a.v + b.v, .d = a.d | b.d, .varies = a.varies or b.varies };
            }
            pub fn sub(a: B, b: B) B {
                return .{ .v = a.v - b.v, .d = a.d | b.d, .varies = a.varies or b.varies };
            }
            pub fn neg(a: B) B {
                return a.unary(-a.v);
            }
            /// A factor that is a constant zero of the card takes the other's dependence away.
            pub fn mul(a: B, b: B) B {
                const d = (if (b.live()) a.d else 0) | (if (a.live()) b.d else 0);
                return .{ .v = a.v * b.v, .d = d, .varies = (a.varies and b.live()) or (b.varies and a.live()) };
            }
            /// d(a/b) = a'/b - a b'/b^2: `b`'s dependence counts where `a` is live.
            pub fn div(a: B, b: B) B {
                const d = a.d | (if (a.live()) b.d else 0);
                return .{ .v = a.v / b.v, .d = d, .varies = a.varies or (b.varies and a.live()) };
            }
            pub fn scale(a: B, c: f64) B {
                if (c == 0.0) return con(a.v * c);
                return a.unary(a.v * c);
            }
            pub fn addC(a: B, c: f64) B {
                return a.unary(a.v + c);
            }
            pub fn exp(a: B) B {
                return a.unary(gm.exp(a.v));
            }
            pub fn log(a: B) B {
                return a.unary(gm.log(a.v));
            }
            pub fn expm1(a: B) B {
                return a.unary(gm.expm1(a.v));
            }
            pub fn log1p(a: B) B {
                return a.unary(gm.log1p(a.v));
            }
            pub fn sqrt(a: B) B {
                return a.unary(@sqrt(a.v));
            }
            pub fn sin(a: B) B {
                return a.unary(gm.sin(a.v));
            }
            pub fn cos(a: B) B {
                return a.unary(gm.cos(a.v));
            }
            pub fn tanh(a: B) B {
                return a.unary(gm.tanh(a.v));
            }
            pub fn sinh(a: B) B {
                return a.unary(gm.sinh(a.v));
            }
            pub fn cosh(a: B) B {
                return a.unary(gm.cosh(a.v));
            }
            pub fn atan(a: B) B {
                return a.unary(gm.atan(a.v));
            }
            /// x^0 is the constant one.
            pub fn pow(a: B, c: f64) B {
                if (c == 0.0) return con(gm.pow(a.v, c));
                return a.unary(gm.pow(a.v, c));
            }
            pub fn lt(a: B, b: B) B {
                return .{ .v = @floatFromInt(@intFromBool(a.v < b.v)), .d = 0, .varies = a.varies or b.varies };
            }
            pub fn le(a: B, b: B) B {
                return .{ .v = @floatFromInt(@intFromBool(a.v <= b.v)), .d = 0, .varies = a.varies or b.varies };
            }
            pub fn eq(a: B, b: B) B {
                return .{ .v = @floatFromInt(@intFromBool(a.v == b.v)), .d = 0, .varies = a.varies or b.varies };
            }
        };
    };
}

test "dcPattern: a term the card switches off leaves no dependence; one that vanishes at a probe keeps it" {
    // Oracle: the pattern derived by hand from `Gated`'s equations: the
    // drain row depends on d, g, s (channel) and b (junction); the gate row
    // on g and s only when `igc` is nonzero; the bulk row on b and d only
    // when the junction is there. The channel is cut off at the zero probe
    // (vgs = 0), so only the spread probes see it.
    const off = dcPattern(Gated, .{}, &.{}, &.{});
    try testing.expectEqual(@as(u64, 0b1111), off[0]);
    try testing.expectEqual(@as(u64, 0), off[1]);
    try testing.expectEqual(@as(u64, 0b0111), off[2]);
    try testing.expectEqual(@as(u64, 0b1001), off[3]);
    const leaky = dcPattern(Gated, .{}, &.{ .igc = 1e-3, .junction = false }, &.{});
    try testing.expectEqual(@as(u64, 0b0111), leaky[0]);
    try testing.expectEqual(@as(u64, 0b0110), leaky[1]);
    try testing.expectEqual(@as(u64, 0), leaky[3]);
}
