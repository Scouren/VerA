//! A width, a lane type, a lane table and the reference family's options
//! in; the reference batch family out: `RefBatch(W, L, lane, opts)`, `W`
//! operating points per call, each value one `@Vector(W, f64)` beside one
//! `@Vector(W, L)` per carried unknown. Every point computes exactly what
//! `RefFamily(L, lane, opts)` computes for it alone, bit for bit, divergent
//! batches included: the arithmetic is the numerics table of `family.zig`
//! applied per element, a primitive without a vector form runs `RefFamily`
//! itself on each point, and a `batch_lead` device runs the lead protocol
//! (`LeadState`) through `Inner`. A host gives each point its own `Instance`
//! (`setInstances`, read by `instLane` for a `batch_inst` device) and reads
//! each point's region signature after the call (`regions`).
//! Cites: none (VerA's own batch protocol, `lead.zig`; the per-point
//! numerics are `family.zig`'s).
//!
//! Contents:
//! - `pub fn RefBatch(comptime W: usize, comptime L: type, comptime lane: anytype, comptime opts: RefOptions) type`,
//!   whose decls are the family's (`collapse_applied`, `V`, `Of`, `con`,
//!   `lift`, `probe`, `sel`), the protocol's (`Inner`, `Lane`, `lane_count`,
//!   `laneOf`, `fromLanes`, `instLane`, `leadBegin`, `leadNext`,
//!   `leadMerge`) and the host's (`setInstances`, `regions`, `pointOf`,
//!   `partialOf`); a value carries every primitive of `family_primitives`,
//!   `partial` and `leadKeep`

const std = @import("std");
const assert = std.debug.assert;
const family = @import("family.zig");
const gm = @import("gm.zig");
const lead = @import("lead.zig");
const masks = @import("masks.zig");
const testing = std.testing;

/// The most points one batched call evaluates: `LeadState`'s bit sets.
const points_max = 32;

/// Returns the batch family of `W` points over `RefFamily(L, lane, opts)`.
/// `Inner` is the family the lead protocol's runs use, with the decision
/// hooks; this one has none, so `contract.leads` runs the protocol for a
/// `batch_lead` device and a device that never decides evaluates in one
/// run. Both carry the same value types. The protocol's state and the
/// points' instances are thread-local: one batched call per thread at a time.
pub fn RefBatch(comptime W: usize, comptime L: type, comptime lane: anytype, comptime opts: family.RefOptions) type {
    const P = Points(W, L, lane, opts);
    return struct {
        pub const collapse_applied = opts.collapse_applied;
        /// One unknown's value: `W` operating points.
        pub const V = P.V;
        pub const Of = P.Of;
        pub const con = P.con;
        pub const lift = P.lift;
        pub const probe = P.probe;
        pub const sel = P.sel;
        /// The one-point family with the same lanes: each point's oracle.
        pub const Lane = P.Ref;
        /// The points of one call.
        pub const lane_count = W;
        pub const laneOf = P.laneOf;
        pub const fromLanes = P.fromLanes;
        pub const instLane = P.instLane;
        /// The family the lead protocol's runs use (`lead.zig`).
        pub const Inner = InnerBatch(W, L, lane, opts);
        /// Gives each point its `Instance` (`Points.setInstances`).
        pub const setInstances = P.setInstances;
        /// Each point's region signature after a protocol call.
        pub const regions = P.regions;
        /// Point `w` of a value, as `RefFamily` holds it.
        pub const pointOf = P.laneOf;
        /// A value's partial by an unknown at every point.
        pub const partialOf = P.partialOf;

        /// Starts the protocol for the batch about to be evaluated.
        pub fn leadBegin() void {
            P.state.begin();
        }
        /// Finishes a run; true while a point is left, whose run is next.
        pub fn leadNext() bool {
            return P.state.next();
        }
        /// Keeps, of `new`, the points the last run finished.
        pub fn leadMerge(out: anytype, new: @TypeOf(out.*)) void {
            lead.leadMergeInto(out, new, P.state.keep());
        }
    };
}

/// `RefBatch`'s `Inner`: the same family with the protocol's decision hooks.
fn InnerBatch(comptime W: usize, comptime L: type, comptime lane: anytype, comptime opts: family.RefOptions) type {
    const P = Points(W, L, lane, opts);
    return struct {
        pub const collapse_applied = opts.collapse_applied;
        pub const V = P.V;
        pub const Of = P.Of;
        pub const con = P.con;
        pub const lift = P.lift;
        pub const probe = P.probe;
        pub const sel = P.sel;
        pub const Lane = P.Ref;
        pub const lane_count = W;
        pub const laneOf = P.laneOf;
        pub const fromLanes = P.fromLanes;
        pub const instLane = P.instLane;
        pub const decide = P.decide;
        pub const decideI = P.decideI;
        pub const strip = P.strip;
    };
}

/// What both `RefBatch` and its `Inner` are made of: the value types, the
/// family functions, the decision hooks, and the thread's protocol state
/// and instances, one set per `(W, L, lane, opts)`.
fn Points(comptime W: usize, comptime L: type, comptime lane: anytype, comptime opts: family.RefOptions) type {
    comptime assert(W >= 2);
    comptime assert(W <= points_max);
    return struct {
        const Ref = family.RefFamily(L, lane, opts);
        const V = @Vector(W, f64);
        const M = masks.MaskOf(lane.len);
        const LV = @Vector(W, L);
        const carried: M = Ref.Of(~@as(M, 0)).mask;
        const zeros: V = @splat(0.0);
        const ones: V = @splat(1.0);

        threadlocal var state: lead.LeadState(W, true) = .{};
        threadlocal var instances: [W]*const anyopaque = undefined;

        /// The constant `c` at every point, with no lanes.
        fn con(c: f64) Of(0) {
            return .{ .v = @splat(c), .d = .{} };
        }
        /// A per-point value that depends on no unknown.
        fn lift(v: V) Of(0) {
            return .{ .v = v, .d = .{} };
        }
        /// Unknown `u` at `v`: its lane is exactly 1 at every point.
        fn probe(comptime u: usize, v: V) Of(@as(M, 1) << u) {
            var r: Of(@as(M, 1) << u) = .{ .v = v, .d = undefined };
            inline for (&r.d) |*d| d.* = @splat(1.0);
            return r;
        }
        /// Per point `c ≠ 0 ? a : b` (a NaN `c` picks `a`), the winner's lanes widened to both masks.
        fn sel(c: anytype, a: anytype, b: anytype) Of(@TypeOf(a).mask | @TypeOf(b).mask) {
            const r = @TypeOf(a).mask | @TypeOf(b).mask;
            const pick = c.v != zeros;
            const x = a.to(r);
            const y = b.to(r);
            var out: Of(r) = .{ .v = @select(f64, pick, x.v, y.v), .d = undefined };
            inline for (&out.d, x.d, y.d) |*o, p, q| o.* = @select(L, pick, p, q);
            return out;
        }

        /// The leader's outcome of `a op b`; a point that decides otherwise re-runs.
        fn decide(comptime op: std.math.CompareOperator, a: anytype, b: anytype) bool {
            const c: @Vector(W, bool) = switch (op) {
                .lt => a.v < b.v,
                .lte => a.v <= b.v,
                .gt => a.v > b.v,
                .gte => a.v >= b.v,
                .eq => a.v == b.v,
                .neq => a.v != b.v,
            };
            return state.mark(c);
        }
        /// The leader's `a` rounded to an integer; a point that rounds elsewhere re-runs.
        fn decideI(a: anytype) i64 {
            const values: [W]f64 = a.v;
            var r: [W]i64 = undefined;
            inline for (&r, values) |*i, v| i.* = std.math.lossyCast(i64, @round(v));
            return state.markI(r);
        }
        /// `a`'s values with no lanes.
        fn strip(a: anytype) Of(0) {
            return .{ .v = a.v, .d = .{} };
        }
        /// Point `w`'s `Instance`, as `setInstances` gave it.
        fn instLane(comptime T: type, comptime w: usize) *const T {
            return @ptrCast(@alignCast(instances[w]));
        }
        /// Gives point `w` the `Instance` at `points[w]` for this thread's
        /// next calls; the pointers must outlive them.
        fn setInstances(points: [W]*const anyopaque) void {
            instances = points;
        }
        /// Each point's region signature after a protocol call (a
        /// `batch_lead` device): `contract.region` at that point.
        fn regions() [W]u16 {
            return state.regions();
        }
        /// Point `w` of `a` as a `RefFamily` value, lanes included.
        fn laneOf(a: anytype, comptime w: usize) Ref.Of(@TypeOf(a).mask) {
            var d: [@TypeOf(a).k]L = undefined;
            inline for (&d, a.d) |*one, all| one.* = all[w];
            return .{ .v = a.v[w], .d = d };
        }
        /// The batch value whose point `w` is `points[w]`.
        fn fromLanes(comptime m: M, points: [W]Ref.Of(m)) Of(m) {
            const T = Of(m);
            var v: [W]f64 = undefined;
            var d: [T.k][W]L = undefined;
            inline for (points, 0..) |point, w| {
                v[w] = point.v;
                const one: [T.k]L = point.d;
                inline for (&d, one) |*all, x| all[w] = x;
            }
            var r: T = .{ .v = v, .d = undefined };
            inline for (&r.d, d) |*o, all| o.* = all;
            return r;
        }
        /// The partial of `a` by unknown `u` at every point; zero off its mask.
        fn partialOf(a: anytype, comptime u: usize) V {
            return a.partial(u).v;
        }

        /// The value type of mask `m`: `RefFamily`'s lanes (merged as its
        /// options merge them), each a vector of `W` points.
        fn Of(comptime m: M) type {
            return OfCarried(Ref.Of(m).mask);
        }

        fn OfCarried(comptime m: M) type {
            return struct {
                v: V,
                d: [@popCount(m)]LV,
                /// The unknowns this value carries lanes of.
                pub const mask = m;
                /// The lanes of one point.
                pub const k = @popCount(m);
                const T = @This();

                /// This value's lanes in `to_m`'s layout; new lanes are exactly +0.
                inline fn spread(a: T, comptime to_m0: M) [@popCount(to_m0 & carried)]LV {
                    const to_m = to_m0 & carried;
                    if (m & ~to_m != 0) @compileError(std.fmt.comptimePrint("RefBatch: mask 0x{x} does not widen to 0x{x}", .{ m, to_m }));
                    if (m == to_m) return a.d;
                    const index = comptime widen(m, to_m);
                    var out: [@popCount(to_m)]LV = undefined;
                    inline for (&out, index) |*o, i| o.* = if (i < 0) @splat(0.0) else a.d[@intCast(i)];
                    return out;
                }
                inline fn map(a: T, v: V, c: V) T {
                    var r: T = .{ .v = v, .d = undefined };
                    const s: LV = @floatCast(c);
                    inline for (&r.d, a.d) |*o, d| o.* = d * s;
                    return r;
                }
                fn Join(comptime B: type) type {
                    return Of(m | B.mask);
                }

                /// The same value, lanes widened to `to_m`; the new ones are exactly +0.
                pub fn to(a: T, comptime to_m: M) Of(to_m) {
                    return .{ .v = a.v, .d = a.spread(Of(to_m).mask) };
                }
                /// The lane unknown `u`'s partial is read from, or null where `a` has none.
                fn laneIndex(comptime u: usize) ?usize {
                    const one = Ref.Of(@as(M, 1) << u).mask;
                    if (one & m == 0) return null;
                    return @popCount(m & (one - 1));
                }
                /// The leader's value (a domain check, a host's read).
                pub fn val(a: T) f64 {
                    const values: [W]f64 = a.v;
                    return values[state.leader];
                }
                /// The leader's lane `u` (its root's, merged); 0 off the mask.
                pub fn ddxAt(a: T, comptime u: usize) f64 {
                    const index = comptime laneIndex(u);
                    if (index == null) return 0.0;
                    const values: [W]L = a.d[index.?];
                    return values[state.leader];
                }
                /// §4.5.14 lane `u` (its root's, merged) at every point as a value with no lanes; 0 off the mask.
                pub fn partial(a: T, comptime u: usize) Of(0) {
                    const index = comptime laneIndex(u);
                    if (index == null) return con(0.0);
                    return .{ .v = @floatCast(a.d[index.?]), .d = .{} };
                }
                /// Keeps `new` at the points `keep` names (`leadMergeInto`).
                pub fn leadKeep(a: *T, new: T, keep: @Vector(W, bool)) void {
                    a.v = @select(f64, keep, new.v, a.v);
                    inline for (&a.d, new.d) |*o, n| o.* = @select(L, keep, n, o.*);
                }

                /// a + b; each operand's lanes on its own unknowns.
                pub fn add(a: T, b: anytype) Join(@TypeOf(b)) {
                    const r = m | @TypeOf(b).mask;
                    var out: Of(r) = .{ .v = a.v + b.v, .d = undefined };
                    inline for (&out.d, a.spread(r), b.spread(r)) |*o, x, y| o.* = x + y;
                    return out;
                }
                /// a − b; `b`'s lanes negated.
                pub fn sub(a: T, b: anytype) Join(@TypeOf(b)) {
                    const r = m | @TypeOf(b).mask;
                    var out: Of(r) = .{ .v = a.v - b.v, .d = undefined };
                    inline for (&out.d, a.spread(r), b.spread(r)) |*o, x, y| o.* = x - y;
                    return out;
                }
                /// −a, every lane negated.
                pub fn neg(a: T) T {
                    var out: T = .{ .v = -a.v, .d = undefined };
                    inline for (&out.d, a.d) |*o, d| o.* = -d;
                    return out;
                }
                /// a·b; lanes mulAdd(b.d, a.v, a.d·b.v), one product for a one-sided operand.
                pub fn mul(a: T, b: anytype) Join(@TypeOf(b)) {
                    const B = @TypeOf(b);
                    const r = m | B.mask;
                    var out: Of(r) = .{ .v = a.v * b.v, .d = undefined };
                    const av: LV = @floatCast(a.v);
                    const bv: LV = @floatCast(b.v);
                    if (B.mask == 0) {
                        inline for (&out.d, a.spread(r)) |*o, x| o.* = x * bv;
                    } else if (m == 0) {
                        inline for (&out.d, b.spread(r)) |*o, y| o.* = y * av;
                    } else inline for (&out.d, a.spread(r), b.spread(r)) |*o, x, y| o.* = fma(y, av, x * bv);
                    return out;
                }
                /// a/b; lanes mulAdd(b.d, −q, a.d)·(1/b.v), a.d·(1/b.v) for an `Of(0)` divisor.
                pub fn div(a: T, b: anytype) Join(@TypeOf(b)) {
                    const B = @TypeOf(b);
                    const r = m | B.mask;
                    const inv: LV = @floatCast(ones / b.v);
                    const q = a.v / b.v;
                    var out: Of(r) = .{ .v = q, .d = undefined };
                    if (B.mask == 0) {
                        inline for (&out.d, a.spread(r)) |*o, x| o.* = x * inv;
                    } else {
                        const nq: LV = @floatCast(-q);
                        inline for (&out.d, a.spread(r), b.spread(r)) |*o, x, y| o.* = fma(y, nq, x) * inv;
                    }
                    return out;
                }
                /// a·c; lanes a.d·c.
                pub fn scale(a: T, c: f64) T {
                    const s: V = @splat(c);
                    return map(a, a.v * s, s);
                }
                /// a + c; lanes unchanged.
                pub fn addC(a: T, c: f64) T {
                    return .{ .v = a.v + @as(V, @splat(c)), .d = a.d };
                }
                /// gm.exp per point; lanes d·e.
                pub fn exp(a: T) T {
                    const e = gm.exp(a.v);
                    return map(a, e, e);
                }
                /// gm.log per point; lanes d·(1/v).
                pub fn log(a: T) T {
                    return map(a, gm.log(a.v), ones / a.v);
                }
                /// √a per point; lanes d·(0.5/s), 0 unless s > 0.
                pub fn sqrt(a: T) T {
                    const s = @sqrt(a.v);
                    return map(a, s, @select(f64, s > zeros, @as(V, @splat(0.5)) / s, zeros));
                }
                pub fn expm1(a: T) T {
                    return each(a, "expm1", {});
                }
                pub fn log1p(a: T) T {
                    return each(a, "log1p", {});
                }
                pub fn sin(a: T) T {
                    return each(a, "sin", {});
                }
                pub fn cos(a: T) T {
                    return each(a, "cos", {});
                }
                pub fn tanh(a: T) T {
                    return each(a, "tanh", {});
                }
                pub fn sinh(a: T) T {
                    return each(a, "sinh", {});
                }
                pub fn cosh(a: T) T {
                    return each(a, "cosh", {});
                }
                pub fn atan(a: T) T {
                    return each(a, "atan", {});
                }
                pub fn pow(a: T, c: f64) T {
                    return each(a, "pow", c);
                }
                /// 1.0 where a < b, else 0.0 (NaN gives 0); no lanes.
                pub fn lt(a: T, b: anytype) Of(0) {
                    return lift(@select(f64, a.v < b.v, ones, zeros));
                }
                /// 1.0 where a <= b, else 0.0 (NaN gives 0); no lanes.
                pub fn le(a: T, b: anytype) Of(0) {
                    return lift(@select(f64, a.v <= b.v, ones, zeros));
                }
                /// 1.0 where a == b, else 0.0 (NaN gives 0); no lanes.
                pub fn eq(a: T, b: anytype) Of(0) {
                    return lift(@select(f64, a.v == b.v, ones, zeros));
                }

                /// Primitive `op` of `RefFamily` on each point: the primitives
                /// with no vector form here, each exactly the one-point result.
                fn each(a: T, comptime op: []const u8, argument: anytype) T {
                    var points: [W]Ref.Of(m) = undefined;
                    inline for (&points, 0..) |*point, w| {
                        const one = laneOf(a, w);
                        point.* = if (@TypeOf(argument) == void) @field(Ref.Of(m), op)(one) else @field(Ref.Of(m), op)(one, argument);
                    }
                    return fromLanes(m, points);
                }
            };
        }

        inline fn fma(a: LV, b: LV, c: LV) LV {
            return if (family.fma_lanes) @mulAdd(LV, a, b, c) else a * b + c;
        }

        /// Per lane of `to_m`, the lane of `m` it copies, or -1 for a new one.
        fn widen(comptime m: M, comptime to_m: M) [@popCount(to_m)]i32 {
            @setEvalBranchQuota(100_000);
            var index: [@popCount(to_m)]i32 = undefined;
            var j: usize = 0;
            for (0..@bitSizeOf(M)) |u| if ((to_m >> u) & 1 != 0) {
                index[j] = if ((m >> u) & 1 != 0) @popCount(m & ((@as(M, 1) << u) - 1)) else -1;
                j += 1;
            };
            assert(j == index.len);
            return index;
        }
    };
}

// ---- tests ----

/// Values a primitive meets at its edges: signed zeros, infinities, NaN,
/// subnormals, and ordinary magnitudes of both signs.
const edges = [_]f64{ 0.0, -0.0, 1.0, -2.5, 3.0e-310, -1.0e300, std.math.inf(f64), -std.math.inf(f64), std.math.nan(f64), 0.3, 7.25, -0.125, 1.0e-5, 42.0, -3.75, 0.5 };

fn bitsEqual(a: f64, b: f64) bool {
    return @as(u64, @bitCast(a)) == @as(u64, @bitCast(b));
}

/// Each point of batch value `got` against the one-point value `want[w]`,
/// value and every lane, by bits.
fn expectPoints(comptime B: type, got: anytype, want: anytype) !void {
    inline for (0..B.lane_count) |w| {
        const one = B.pointOf(got, w);
        try testing.expect(bitsEqual(one.v, want[w].v));
        const count = @typeInfo(@TypeOf(one.d)).vector.len;
        const a: [count]f64 = one.d;
        const b: [count]f64 = want[w].d;
        for (a, b) |x, y| try testing.expect(bitsEqual(x, y));
    }
}

test "RefBatch: every primitive is RefFamily's at each point, by bits" {
    // Oracle: `RefFamily` run on each point alone. Operands are drawn from
    // `edges` in a rotation, so every point of a batch differs.
    const W = 4;
    const R = family.RefFamily(f64, &.{ 0, 1, 2 }, .{});
    const B = RefBatch(W, f64, &.{ 0, 1, 2 }, .{});
    for (0..edges.len) |shift| {
        var xa: [W]f64 = undefined;
        var xb: [W]f64 = undefined;
        var xc: [W]f64 = undefined;
        for (0..W) |w| {
            xa[w] = edges[(shift + w) % edges.len];
            xb[w] = edges[(shift + 3 * w + 5) % edges.len];
            xc[w] = edges[(shift + 7 * w + 2) % edges.len];
        }
        // a depends on unknowns 0 and 1, b on 1 and 2, c on none.
        const a = B.probe(0, xa).mul(B.probe(1, xb));
        const b = B.probe(2, xc).add(B.probe(1, xa).scale(-1.5));
        const c = B.lift(xc);
        var ra: [W]R.Of(0b011) = undefined;
        var rb: [W]R.Of(0b110) = undefined;
        var rc: [W]R.Of(0) = undefined;
        for (0..W) |w| {
            ra[w] = R.probe(0, xa[w]).mul(R.probe(1, xb[w]));
            rb[w] = R.probe(2, xc[w]).add(R.probe(1, xa[w]).scale(-1.5));
            rc[w] = R.con(xc[w]);
        }
        try expectPoints(B, a, ra);
        inline for (.{ "add", "sub", "mul", "div" }) |op| {
            var want: [W]R.Of(0b111) = undefined;
            for (&want, ra, rb) |*o, x, y| o.* = @field(R.Of(0b011), op)(x, y);
            try expectPoints(B, @field(B.Of(0b011), op)(a, b), want);
            var by_constant: [W]R.Of(0b011) = undefined;
            for (&by_constant, ra, rc) |*o, x, y| o.* = @field(R.Of(0b011), op)(x, y);
            try expectPoints(B, @field(B.Of(0b011), op)(a, c), by_constant);
        }
        inline for (.{ "neg", "exp", "log", "expm1", "log1p", "sqrt", "sin", "cos", "tanh", "sinh", "cosh", "atan" }) |op| {
            var want: [W]R.Of(0b011) = undefined;
            for (&want, ra) |*o, x| o.* = @field(R.Of(0b011), op)(x);
            try expectPoints(B, @field(B.Of(0b011), op)(a), want);
        }
        inline for (.{ "pow", "scale", "addC" }) |op| {
            var want: [W]R.Of(0b011) = undefined;
            for (&want, ra) |*o, x| o.* = @field(R.Of(0b011), op)(x, 2.5);
            try expectPoints(B, @field(B.Of(0b011), op)(a, 2.5), want);
        }
        inline for (.{ "lt", "le", "eq" }) |op| {
            var want: [W]R.Of(0) = undefined;
            for (&want, ra, rb) |*o, x, y| o.* = @field(R.Of(0b011), op)(x, y);
            try expectPoints(B, @field(B.Of(0b011), op)(a, b), want);
        }
        var picked: [W]R.Of(0b111) = undefined;
        for (&picked, rc, ra, rb) |*o, k, x, y| o.* = R.sel(k, x, y);
        try expectPoints(B, B.sel(c, a, b), picked);
        var partial: [W]R.Of(0) = undefined;
        for (&partial, ra) |*o, x| o.* = R.con(x.ddxAt(1));
        try expectPoints(B, a.partial(1), partial);
        for (&partial, ra) |*o, x| o.* = R.con(x.ddxAt(2));
        try expectPoints(B, a.partial(2), partial);
    }
}

/// A device in the shape VerA generates for `batch_lead` and `batch_inst`:
/// its entry runs the lead protocol, and its body decides on a comparison
/// and a rounding, strips lanes, reads a partial (`ddx`) and an instance
/// field per point. `contract.region`'s family evaluates it too.
const LeadDevice = struct {
    pub const U = enum(u8) { p, n };
    pub const num_ports: usize = 2;
    pub const batch_ok = true;
    pub const batch_lead = true;
    pub const batch_inst = true;
    pub const Model = struct { k: f64 = 3.0 };
    pub const Instance = struct { m: f64 = 1.0 };

    fn evalQ(comptime S: type, x: *const [2]S.V, model: *const Model, inst: *const Instance) [2]S.Of(0b11) {
        if (comptime lead.leads(S)) {
            S.leadBegin();
            var out = evalQ(S.Inner, x, model, inst);
            while (S.leadNext()) S.leadMerge(&out, @call(.never_inline, evalQ, .{ S.Inner, x, model, inst }));
            return out;
        }
        const p = S.probe(0, x[0]);
        const n = S.probe(1, x[1]);
        const v = p.sub(n);
        const m = if (comptime lead.instLanes(S)) instField(S) else S.con(inst.m);
        const on = if (comptime @hasDecl(S, "decide")) S.decide(.gt, v, S.con(0.0)) else v.val() > 0.0;
        const i = if (on) v.mul(v).scale(model.k).exp().log1p() else v.div(p.addC(2.0)).to(0b11);
        const steps: f64 = @floatFromInt(if (comptime @hasDecl(S, "decideI")) S.decideI(n) else std.math.lossyCast(i64, @round(n.val())));
        const slope = if (comptime @typeInfo(S.V) == .vector) i.partial(0) else S.con(i.ddxAt(0));
        const flat = if (comptime @hasDecl(S, "strip")) S.strip(i) else S.con(i.val());
        const current = i.mul(m).add(flat.scale(steps)).add(slope.mul(p));
        return .{ current, current.neg() };
    }
    fn instField(comptime S: type) S.Of(0) {
        var points: [S.lane_count]S.Lane.Of(0) = undefined;
        inline for (&points, 0..) |*point, w| point.* = S.Lane.con(S.instLane(Instance, w).m);
        return S.fromLanes(0, points);
    }
};

test "RefBatch: a lead device's batch is each point's own evaluation, divergent points included" {
    // Oracle: the same device in `RefFamily`, one point at a time, by bits;
    // the batch's signatures against `region`'s family, which hashes the
    // same decisions in a separate evaluation.
    const R = family.RefFamily(f64, &.{ 0, 1 }, .{});
    inline for (.{ 4, 8 }) |W| {
        const B = RefBatch(W, f64, &.{ 0, 1 }, .{});
        const model: LeadDevice.Model = .{};
        var points: [W]LeadDevice.Instance = undefined;
        var pointers: [W]*const anyopaque = undefined;
        var p: [W]f64 = undefined;
        var n: [W]f64 = undefined;
        for (0..W) |w| {
            const f: f64 = @floatFromInt(w);
            points[w] = .{ .m = 1.0 + 0.25 * f };
            pointers[w] = &points[w];
            // Points 1, 2, 4 and 7 sit below zero: two paths through `decide`.
            p[w] = if (w % 3 == 1 or w == 2) -0.4 * f else 0.3 + 0.1 * f;
            n[w] = 0.05 * f;
        }
        const x: [2]B.V = .{ p, n };
        B.setInstances(pointers);
        const got = LeadDevice.evalQ(B, &x, &model, &points[0]);
        inline for (0..W) |w| {
            const want = LeadDevice.evalQ(R, &.{ p[w], n[w] }, &model, &points[w]);
            inline for (0..2) |row| {
                const one = B.pointOf(got[row], w);
                try testing.expect(bitsEqual(one.v, want[row].v));
                const lanes: [2]f64 = one.d;
                const expected: [2]f64 = want[row].d;
                for (lanes, expected) |got_lane, want_lane| try testing.expect(bitsEqual(got_lane, want_lane));
            }
        }
        const signatures = B.regions();
        try testing.expect(signatures[0] != signatures[1]);
        try testing.expectEqual(signatures[0], signatures[3]);
    }
}

test "RefBatch with merged unknowns: a merged unknown reads its root's lane, which carries the sum of both" {
    // Oracle: the unmerged `RefFamily` on the same point, whose root and
    // alias lanes, summed, are the merged lane's derivative along the
    // direction both unknowns move together (worked: f = 3 p + 2 q + p q at
    // p = q = 0.5, so df/dp + df/dq = 3 + 0.5 + 2 + 0.5 = 6). Unknown 1
    // merges into unknown 0 (a collapse); unknown 2 stays.
    const merged = [_]?u8{ null, 0, null };
    const R = family.RefFamily(f64, &.{ 0, 1, 2 }, .{ .merged = &merged });
    const Plain = family.RefFamily(f64, &.{ 0, 1, 2 }, .{});
    const B = RefBatch(4, f64, &.{ 0, 1, 2 }, .{ .merged = &merged });
    const p = R.probe(0, 0.5);
    const q = R.probe(1, 0.5);
    const f = p.scale(3).add(q.scale(2)).add(p.mul(q));
    try testing.expectEqual(@as(u64, 0b001), @TypeOf(f).mask);
    try testing.expectEqual(@as(f64, 6), f.ddxAt(0));
    try testing.expectEqual(@as(f64, 6), f.ddxAt(1));
    const pp = Plain.probe(0, 0.5);
    const qq = Plain.probe(1, 0.5);
    const g = pp.scale(3).add(qq.scale(2)).add(pp.mul(qq));
    try testing.expectEqual(f.ddxAt(0), g.ddxAt(0) + g.ddxAt(1));
    try testing.expectEqual(f.val(), g.val());
    // The batch family merges the same lanes, point by point.
    const bp = B.probe(0, @splat(0.5));
    const bq = B.probe(1, @splat(0.5));
    const bf = bp.scale(3).add(bq.scale(2)).add(bp.mul(bq)).add(B.probe(2, @splat(1.0)));
    try testing.expectEqual(@as(u64, 0b101), @TypeOf(bf).mask);
    try testing.expectEqual(@as(f64, 6), B.pointOf(bf, 3).ddxAt(1));
    try testing.expectEqual(@as(f64, 6), B.partialOf(bf, 1)[2]);
}
