//! A native design's tables and dispatch -> a contract device (ABI 5) an
//! analog host loads like a `.va` one: one pin per port bit of the top
//! module, an `input` bit sensed by an A2D bridge, an `output` bit driven by
//! a D2A bridge, and the digital engine behind `updateState`/`stateCtl`.
//! The bridges are the connect modules VAMS §7.8 inserts on a port that
//! meets an electrical net, with VerA's defaults (the LRM supplies none):
//!
//!     D2A: I(a) <+ transition(g, 0, trise, tfall) * (V(a) - transition(lvl, 0, trise, tfall))
//!          0 -> vss, 1 -> vdd, x -> (vdd + vss)/2 at g = 1/rout; z -> g = gz
//!     A2D: rising through vth + vhys/2 -> 1, falling through vth - vhys/2 -> 0;
//!          a static solve reads 1 above the band, 0 below, x inside it
//!
//! The engine is `State.zig` rebuilt from a saved tick boundary
//! (`snapshot.save`) whenever it has work, run, and saved again:
//! `Instance` holds two boundaries, the accepted one and the one this step
//! made.
//! Only a visible event synchronizes: after each save the engine runs on
//! with its inputs held (`look`) to the first tick an output's level or
//! drive changes or the transcript grows, and the host lands there, not on an internal tick. The
//! engine catches up from the saved boundary when that time or an input
//! edge comes.
//! Clauses: VAMS §7.3.6 (synchronization), §7.8, §8.4.3.3 (an A2D event at
//! the nearest tick), §4.5.8 (the ramps), §5.10.3.1 (`cross`); IEEE 1364-2005
//! §9.7.2 (which edges wake a process), §11.4 (a tick boundary).
//!
//! Contents:
//! - `pub const Pin = struct`
//! - `pub const Spec = struct`
//! - `pub fn Device(comptime spec: Spec) type`
//! - `Device.U`
//! - `Device.Model = struct`
//! - `Device.Instance = struct`
//! - `Device.State = struct`
//! - `Device.state_class: contract.StateClass`
//! - `Device.deriv_reads: M`
//! - `Device.ddx_reads: M`
//! - `Device.jac_pattern: [n_u]M`
//! - `Device.eval(comptime S: type, x: *const [n_u]S.V, _: *const Model, inst: *const Instance, sim: contract.SimState) contract.Rows(Self, S)`
//! - `Device.initState(m: *const Model, inst: *Instance) State`
//! - `Device.updateState(comptime S: type, m: *const Model, inst: *Instance, x: [n_u]f64, st: *State, sim: contract.SimState) contract.UpdateResult`
//! - `Device.stateCtl(_: *const Model, inst: *Instance, st: *State, op: contract.StateCtlOp) bool`
//! - `Device.pendingBreakpoint(inst: *const Instance, t: f64) ?f64`
//! - `Device.look_cap`

const std = @import("std");
const assert = std.debug.assert;
const contract = @import("contract");
const design = @import("design.zig");
const entry = @import("main.zig");
const RtState = @import("State.zig");
const snapshot = @import("snapshot.zig");
const logic = @import("logic/root.zig");
const time = @import("../time.zig");

/// One pin: bit `bit` of the top module's port slot `slot`, whose first word
/// is word `off` of the planes.
pub const Pin = struct { out: bool, slot: u32, off: u32, bit: u32 };

/// What `src/codegen/digital/device.zig`'s device root passes `Device`, all comptime.
pub const Spec = struct {
    /// The pins' enum, `U` of the device.
    U: type,
    design: *const design.Design,
    dispatch: design.Dispatch,
    /// In `U` order: the ports in declaration order, a vector's bits from
    /// its left index to its right.
    pins: []const Pin,
    /// The design's finest precision: a tick is 10^`units` s.
    units: i32,
};

/// The contract device (`contract.validate`'s decls) of the native design in
/// `spec`. Every instance of the device shares `spec.design`'s tables; an
/// `Instance` holds only its bridges.
///
/// Its cost grows with the pins, never with their square: output row u reads
/// unknown u alone, so `jac_pattern` (in `contract.MaskOf(|U|)`, past 64 pins
/// too) gives a sparse family one lane per row; a step's A2D work is one
/// compare per input, and the engine runs only when an input crossed or an
/// event is due, so a bus that holds still costs no engine run.
pub fn Device(comptime spec: Spec) type {
    const n_u = spec.pins.len;
    @setEvalBranchQuota(100 * n_u + 1000);
    const M = contract.MaskOf(n_u);
    // The pins of each direction, in `U` order.
    const ins, const outs = comptime blk: {
        var i: [n_u]u32 = undefined;
        var o: [n_u]u32 = undefined;
        var ni: usize = 0;
        var no: usize = 0;
        for (spec.pins, 0..) |p, u| if (p.out) {
            o[no] = u;
            no += 1;
        } else {
            i[ni] = u;
            ni += 1;
        };
        const ii = i[0..ni].*;
        const oo = o[0..no].*;
        break :blk .{ ii, oo };
    };
    const n_out = outs.len;
    const n_in = ins.len;
    // Every pin is an input or an output, never both.
    comptime assert(n_in + n_out == n_u);
    // Per pin, its index among the outputs or among the inputs.
    const index = comptime blk: {
        var ix: [n_u]usize = undefined;
        for (ins, 0..) |u, i| ix[u] = i;
        for (outs, 0..) |u, k| ix[u] = k;
        break :blk ix;
    };
    const out_mask: M = comptime blk: {
        var m: M = 0;
        for (outs) |u| m |= @as(M, 1) << u;
        break :blk m;
    };
    const tick: f64 = comptime std.fmt.parseFloat(f64, std.fmt.comptimePrint("1e{d}", .{spec.units})) catch unreachable;
    // 10^|units|, exact for every precision 1364 allows, so a tick count
    // converts with one rounding: k * 1e-9 is not k / 1e9.
    const decade: f64 = comptime std.fmt.parseFloat(f64, std.fmt.comptimePrint("1e{d}", .{@abs(spec.units)})) catch unreachable;
    comptime assert(tick > 0);
    comptime assert(decade >= 1);
    const cap = snapshot.bound(spec.design);
    const nan = std.math.nan(f64);
    const inf = std.math.inf(f64);
    // `Instance.seen` when `look` ran the queue dry.
    const never = std.math.maxInt(u64);

    return struct {
        const Self = @This();
        /// The contract's unknowns: one per pin, in `spec.pins` order.
        pub const U = spec.U;

        /// The bridge parameters, one card for every instance (§1.3 of the
        /// design). A NaN `vth` is (vdd + vss)/2. A ramp time <= 0 is 1 ps:
        /// an ideal step would need the solve at the event time repeated
        /// after the events.
        pub const Model = struct {
            vdd: f64 = 5,
            vss: f64 = 0,
            vth: f64 = nan,
            vhys: f64 = 0,
            trise: f64 = 1e-9,
            tfall: f64 = 1e-9,
            rout: f64 = 1,
            /// The conductance of a released (z) output: 0 would leave a net
            /// only it drives with no path, and the host's matrix singular.
            gz: f64 = 1e-12,
            /// How late after an A2D crossing the host may accept a point
            /// (the `time_tol` VAMS §5.10.3.1 leaves to the tool). NaN is
            /// min(trise, tfall)/50: the response starts at the accepted
            /// point, so an output ramp it arms runs at most 2% of its
            /// length late. The digital event's tick comes from the secant,
            /// not from this.
            ttol: f64 = nan,
        };

        /// What `eval` reads, and the A2D samples. `dc_lvl`/`dc_g` are the
        /// levels a static solve iterates on: `stateCtl(.revert)` leaves
        /// them, since each static `updateState` rebuilds from the accepted
        /// boundary and compares against them (the fixed point of VAMS
        /// §7.3.6's digital initialization).
        pub const Instance = struct {
            /// Per output, its level and conductance ramps: from `from` at
            /// `t0` to `to` at `t1` (§4.5.8 `transition`, zero delay).
            lvl_from: [n_out]f64 = @splat(0),
            lvl_to: [n_out]f64 = @splat(0),
            lvl_t0: [n_out]f64 = @splat(0),
            lvl_t1: [n_out]f64 = @splat(0),
            g_from: [n_out]f64 = @splat(0),
            g_to: [n_out]f64 = @splat(0),
            g_t0: [n_out]f64 = @splat(0),
            g_t1: [n_out]f64 = @splat(0),
            dc_lvl: [n_out]f64 = @splat(0),
            dc_g: [n_out]f64 = @splat(0),
            /// Each input's voltage at the last sample, NaN before the first,
            /// which is then the reference and never a crossing.
            a2d_v: [n_in]f64 = @splat(nan),
            a2d_t: f64 = 0,
            /// Per input, which of its crossings would wake a process at the
            /// accepted boundary or at any tick `look` ran up to `seen`: bit
            /// 0 a rising one, bit 1 a falling one.
            wakes: [n_in]u2 = @splat(3),
            /// The next visible event (`look`), in seconds: the first tick
            /// an output's level or drive changes, the transcript grows or
            /// the engine stops, or
            /// the last tick `look` ran when `look_cap` cut it short. A step
            /// that reaches it runs the engine though no input crossed.
            next_ev: f64 = inf,
            /// Where the host should land for `next_ev`: the last visible
            /// change less than `ttol` after it, so a skewed bus is one
            /// landing.
            land: f64 = inf,
            /// The last tick `look` ran, or `never` when the queue ran dry.
            /// A crossing at a later tick is treated as waking.
            seen: u64 = never,
            /// A crossing this step took more than `ttol` before its end, in
            /// a step where some process woke.
            late_cross: bool = false,
            /// `$finish` or `$stop` ran: the outputs hold from then on.
            stopped: bool = false,
            /// The engine's two tick boundaries (`snapshot.save`): the
            /// accepted one `bufs[cur]` and, while `State.work` is set, the
            /// one this step's `updateState` made. Here and not in `State`:
            /// `initState` returns a `State` by value, which costs its size
            /// in the caller's stack, and a boundary is 256 bytes per
            /// process. Plain bytes: a byte copy of an `Instance` and its
            /// `State` is a deep copy.
            bufs: [2][cap]u8 = undefined,
            lens: [2]u32 = .{ 0, 0 },
            cur: u1 = 0,
        };

        /// What `stateCtl(.commit)` keeps of `Instance` and `.revert`
        /// restores: every field but the boundaries, with `Instance`'s
        /// defaults.
        pub const Accepted = struct {
            lvl_from: [n_out]f64 = @splat(0),
            lvl_to: [n_out]f64 = @splat(0),
            lvl_t0: [n_out]f64 = @splat(0),
            lvl_t1: [n_out]f64 = @splat(0),
            g_from: [n_out]f64 = @splat(0),
            g_to: [n_out]f64 = @splat(0),
            g_t0: [n_out]f64 = @splat(0),
            g_t1: [n_out]f64 = @splat(0),
            dc_lvl: [n_out]f64 = @splat(0),
            dc_g: [n_out]f64 = @splat(0),
            a2d_v: [n_in]f64 = @splat(nan),
            a2d_t: f64 = 0,
            wakes: [n_in]u2 = @splat(3),
            next_ev: f64 = inf,
            land: f64 = inf,
            seen: u64 = never,
            late_cross: bool = false,
            stopped: bool = false,
        };

        comptime {
            const acc = @typeInfo(Accepted).@"struct";
            // Pair of `accept`/`restore`: `Instance` is `Accepted` plus
            // `bufs`, `lens`, `cur`.
            assert(@typeInfo(Instance).@"struct".field_names.len == acc.field_names.len + 3);
            for (acc.field_names, acc.field_types) |name, T| assert(@FieldType(Instance, name) == T);
            // `State` is returned by value: its size is stack in every caller.
            assert(@sizeOf(State) <= @sizeOf(Accepted) + say_cap + 64);
        }

        fn accept(st: *State, inst: *const Instance) void {
            inline for (@typeInfo(Accepted).@"struct".field_names) |name| @field(st.acc, name) = @field(inst.*, name);
        }

        fn restore(inst: *Instance, st: *const State) void {
            inline for (@typeInfo(Accepted).@"struct".field_names) |name| @field(inst.*, name) = @field(st.acc, name);
        }

        /// The working flag (`Instance.bufs[cur ^ 1]` holds this step's
        /// boundary) and the accepted `Instance` (`Accepted`); the
        /// boundaries themselves live in `Instance`. `say[0..say_len]` is
        /// what this step's run printed: `commit` writes it to stderr,
        /// `revert` drops it, so a rejected step prints nothing and its
        /// retry prints once.
        pub const State = struct {
            work: bool = false,
            acc: Accepted = .{},
            say: [say_cap]u8 = undefined,
            say_len: u32 = 0,
        };

        /// A step's transcript past this many bytes keeps its head and ends
        /// in `say_cut`.
        const say_cap = 4096;
        const say_cut = "...[device transcript cut at 4096 bytes]\n";

        /// The digital engine keeps history across accepted steps.
        pub const state_class: contract.StateClass = .history;
        /// Only an output pin's own voltage enters `eval` (`g · (V - level)`).
        pub const deriv_reads: M = out_mask;
        /// No `ddx` reads any unknown.
        pub const ddx_reads: M = 0;
        /// Output row u depends on unknown u alone; an input row on nothing.
        pub const jac_pattern: [n_u]M = blk: {
            @setEvalBranchQuota(100 * n_u + 1000);
            var p: [n_u]M = @splat(0);
            for (outs) |u| p[u] = @as(M, 1) << u;
            break :blk p;
        };

        /// Output pin k: g · (V - level), with the static levels in any
        /// analysis but a transient. An input pin draws nothing.
        pub fn eval(comptime S: type, x: *const [n_u]S.V, _: *const Model, inst: *const Instance, sim: contract.SimState) contract.Rows(Self, S) {
            var r: contract.Rows(Self, S) = undefined;
            comptime assert(r.len == n_u);
            inline for (spec.pins, 0..) |p, u| {
                if (!p.out) {
                    r[u] = S.con(0).to(contract.rowMask(Self, u));
                } else {
                    const k = index[u];
                    comptime assert(k < n_out);
                    const g = if (sim.kind != .tran) inst.dc_g[k] else ramp(inst.g_from[k], inst.g_to[k], inst.g_t0[k], inst.g_t1[k], sim.t);
                    const v = if (sim.kind != .tran) inst.dc_lvl[k] else ramp(inst.lvl_from[k], inst.lvl_to[k], inst.lvl_t0[k], inst.lvl_t1[k], sim.t);
                    r[u] = S.probe(u, x[u]).addC(-v).scale(g).to(contract.rowMask(Self, u));
                }
            }
            return r;
        }

        /// Time 0: every input x, then the tick-0 events (initial blocks,
        /// continuous assignments); the outputs as they stand are both the
        /// static and the ramp levels.
        pub fn initState(m: *const Model, inst: *Instance) State {
            var st: State = .{};
            // Each analysis calls `initState` again: a fresh boundary.
            inst.lens = .{ 0, 0 };
            inst.cur = 0;
            var arena: std.heap.ArenaAllocator = .init(std.heap.smp_allocator);
            defer arena.deinit();
            birth(arena.allocator(), m, inst, &st) catch poison(inst);
            accept(&st, inst);
            // No step is in flight; a live engine has an accepted boundary.
            assert(!st.work);
            if (!inst.stopped) assert(inst.lens[inst.cur] != 0);
            return st;
        }

        fn birth(a: std.mem.Allocator, m: *const Model, inst: *Instance, st: *State) !void {
            assert(!st.work); // A fresh `State`.
            assert(inst.lens[inst.cur] == 0);
            const s = try open(a, null);
            for (ins) |u| try drive(s, spec.pins[u], .x);
            try run(s, 0);
            outputs(m, inst, s, 0, true);
            try keep(m, inst, st, s);
            inst.cur ^= 1;
            st.work = false;
            // Time 0 is never rejected.
            flush(st);
            assert(st.say_len == 0);
        }

        /// At a static solve (any analysis but a transient) the inputs are
        /// read by threshold at the engine's tick, whose events run again,
        /// and an output that moved asks the host to iterate once more. In
        /// a transient every crossing since the last sample is delivered at
        /// its nearest tick and every tick up to `sim.t` runs; an output
        /// that moved starts its ramp at `sim.t`, where its value has not
        /// changed. A crossing more than `ttol` before `sim.t` in a step
        /// that wakes a process asks the host to end the step `ttol`/2
        /// after the earliest such crossing (`.request_reject_at`), and
        /// sets `late_cross` for a host that queries instead.
        pub fn updateState(comptime S: type, m: *const Model, inst: *Instance, x: [n_u]f64, st: *State, sim: contract.SimState) contract.UpdateResult {
            _ = S;
            // Pair of `keep`: each boundary fits its buffer.
            assert(inst.lens[0] <= cap);
            assert(inst.lens[1] <= cap);
            st.say_len = 0;
            if (inst.stopped) return .ok;
            var arena: std.heap.ArenaAllocator = .init(std.heap.smp_allocator);
            defer arena.deinit();
            if (sim.kind != .tran) {
                const moved = static(arena.allocator(), m, inst, x, st, sim.t) catch {
                    poison(inst);
                    return .ok;
                };
                return if (moved) .{ .request_reject_at = sim.t } else .ok;
            }
            if (profile) prof = .{};
            const tr = transient(arena.allocator(), m, inst, x, st, sim.t) catch {
                poison(inst);
                return .ok;
            };
            if (profile and st.work) std.debug.print("vera-device-profile: t={e} rebuild_ns={d} restore_ns={d} run_ns={d} save_ns={d} look_ns={d} restored_bytes={d} saved_bytes={d} arena_bytes={d}\n", .{ sim.t, prof.rebuild, prof.restore, prof.run, prof.save, prof.look, prof.restored, prof.saved, arena.queryCapacity() });
            return if (tr) |r| .{ .request_reject_at = r } else .ok;
        }

        fn static(a: std.mem.Allocator, m: *const Model, inst: *Instance, x: [n_u]f64, st: *State, t: f64) !bool {
            // A running engine has an accepted boundary (`birth`, `keep`).
            assert(!inst.stopped);
            assert(inst.lens[inst.cur] != 0);
            const s = try open(a, inst.bufs[inst.cur][0..inst.lens[inst.cur]]);
            for (ins, 0..) |u, i| {
                try drive(s, spec.pins[u], threshold(m, x[u]));
                inst.a2d_v[i] = x[u];
            }
            inst.a2d_t = t;
            try run(s, s.sched.now);
            const before = inst.dc_lvl ++ inst.dc_g;
            outputs(m, inst, s, t, true);
            try keep(m, inst, st, s);
            return !std.mem.eql(f64, &before, &(inst.dc_lvl ++ inst.dc_g));
        }

        const Edge = struct { tick: u64, pin: u32, bit: logic.Bit };

        /// The step's run, and the time the step should have ended at when
        /// a crossing in it ran late (`updateState`).
        fn transient(a: std.mem.Allocator, m: *const Model, inst: *Instance, x: [n_u]f64, st: *State, t: f64) !?f64 {
            // A running engine has an accepted boundary (`birth`, `keep`).
            assert(!inst.stopped);
            assert(inst.lens[inst.cur] != 0);
            const horizon = time.tickAtOrBefore(t, tick);
            const hi = vth(m) + m.vhys / 2;
            const lo = vth(m) - m.vhys / 2;
            var edges: [2 * n_in]Edge = undefined;
            var n: usize = 0;
            // A crossing's time matters only if the step wakes a process: one
            // that wakes nothing runs at its secant tick, unlocated.
            var late: f64 = inf; // The earliest late crossing.
            var woke = false;
            for (ins, 0..) |u, i| {
                const v0 = inst.a2d_v[i];
                const v1 = x[u];
                if (std.math.isNan(v0)) {
                    // The first sample is the reference: no crossing, delivered
                    // at the engine's own tick.
                    edges[n] = .{ .tick = 0, .pin = u, .bit = threshold(m, v1) };
                    n += 1;
                } else for ([2]f64{ hi, lo }, [2]f64{ 1, -1 }, [2]logic.Bit{ .one, .zero }, [2]u2{ 1, 2 }) |th, dir, bit, wake| {
                    if (!time.crosses(dir, v0 - th, v1 - th)) continue;
                    // The secant between the two samples, as `cross` finds it.
                    const tc = inst.a2d_t + (t - inst.a2d_t) * (th - v0) / (v1 - v0);
                    if (t - tc > ttol(m)) late = @min(late, tc);
                    // ponytail: a crossing that rounds past `horizon` runs at it,
                    // a tick early, rather than holding an event past `t`.
                    const k = @min(@as(u64, @intFromFloat(@max(@round(ticks(tc)), 0))), horizon);
                    // Past `seen` the processes waiting are unknown: it wakes.
                    woke = woke or inst.wakes[i] & wake != 0 or k > inst.seen;
                    edges[n] = .{ .tick = k, .pin = u, .bit = bit };
                    n += 1;
                }
                inst.a2d_v[i] = v1;
            }
            inst.a2d_t = t;
            assert(n <= edges.len); // At most two edges per input.
            const due = inst.next_ev != inf and time.tickAtOrBefore(inst.next_ev, tick) <= horizon;
            const retry: ?f64 = if (late != inf and (woke or due)) late + ttol(m) / 2 else null;
            if (retry) |r| {
                inst.late_cross = true;
                assert(r < t); // `late` is more than `ttol` before `t`.
            }
            if (n == 0 and !due) return retry;
            // Stable, as `std.mem.sort`, without its 28 KB block sort: at
            // most two edges per input.
            std.sort.insertion(Edge, edges[0..n], {}, struct {
                fn lt(_: void, l: Edge, r: Edge) bool {
                    return l.tick < r.tick;
                }
            }.lt);
            const s = try open(a, inst.bufs[inst.cur][0..inst.lens[inst.cur]]);
            const t_run = clock();
            for (edges[0..n]) |e| {
                if (e.tick > s.sched.now) {
                    try run(s, e.tick - 1);
                    // Nothing is left before `e.tick`, so the clock may move there.
                    if (s.sched.phase != .stopped) s.sched.now = e.tick;
                }
                try drive(s, spec.pins[e.pin], e.bit);
            }
            try run(s, @max(horizon, s.sched.now));
            if (profile) prof.run += clock() - t_run;
            outputs(m, inst, s, t, false);
            try keep(m, inst, st, s);
            return retry;
        }

        /// The engine at the boundary `saved`, or at time 0 for null, with
        /// no file or dump (`State.quiet`) and its transcript in memory
        /// until `keep` holds it in `State.say`.
        fn open(a: std.mem.Allocator, saved: ?[]const u8) !*RtState {
            // Pair of `keep`: a boundary `saveTo` wrote into `cap` bytes.
            if (saved) |b| assert(b.len != 0);
            if (saved) |b| assert(b.len <= cap);
            const t0 = clock();
            const s = try RtState.quietState(a, spec.design, spec.units);
            const t1 = clock();
            if (saved) |b| try s.restore(b);
            if (profile) prof.rebuild += t1 - t0;
            if (profile) prof.restore += clock() - t1;
            if (profile) prof.restored += if (saved) |b| b.len else 0;
            assert(s.quiet); // No file, dump or transcript leaves the engine.
            return s;
        }

        /// Every event at a tick up to `limit`.
        fn run(s: *RtState, limit: u64) !void {
            assert(s.quiet);
            assert(limit >= s.sched.now); // The clock never runs back.
            if (entry.loop(s, spec.dispatch, null, limit)) |e| return e;
            assert(s.sched.now <= limit);
        }

        /// The A2D store of `bit` into pin `p`, with every wake it causes.
        fn drive(s: *RtState, p: Pin, bit: logic.Bit) !void {
            assert(!p.out); // An A2D bridge drives an input pin.
            assert(p.off + p.bit / 64 < s.v.len);
            const one = @as(u64, 1) << @intCast(p.bit % 64);
            const b: u2 = @backingInt(bit);
            // (v, x) planes: 0 = 00, 1 = 10, z = 01, x = 11.
            const v: u64 = if (b == 1 or b == 3) one else 0;
            const xb: u64 = if (b >= 2) one else 0;
            try s.putWordAs(false, .all, p.slot, p.off, p.bit / 64, .{ .v = v, .x = xb }, one);
        }

        /// Each output's level and conductance from the engine: the static
        /// ones when `static`, else a ramp from its value at `t`.
        fn outputs(m: *const Model, inst: *Instance, s: *const RtState, t: f64, static_: bool) void {
            assert(s.quiet);
            assert(s.v.len == s.x.len);
            for (levels(s), 0..) |b, k| {
                const lvl = switch (b) {
                    0 => m.vss,
                    1 => m.vdd,
                    else => (m.vdd + m.vss) / 2,
                };
                const g = if (b == 2) m.gz else 1 / m.rout;
                if (static_) {
                    inst.dc_lvl[k] = lvl;
                    inst.dc_g[k] = g;
                    inst.lvl_from[k] = lvl;
                    inst.lvl_to[k] = lvl;
                    inst.g_from[k] = g;
                    inst.g_to[k] = g;
                } else {
                    arm(m, &inst.lvl_from[k], &inst.lvl_to[k], &inst.lvl_t0[k], &inst.lvl_t1[k], t, lvl);
                    arm(m, &inst.g_from[k], &inst.g_to[k], &inst.g_t0[k], &inst.g_t1[k], t, g);
                }
            }
        }

        /// Whether the engine stopped, which input edges wake it, and its
        /// boundary as this step's work; then `look` from that boundary. A
        /// boundary longer than `cap` fails.
        fn keep(m: *const Model, inst: *Instance, st: *State, s: *RtState) !void {
            assert(s.quiet);
            assert(s.out == s.buffers.sink); // No `capture` is left open.
            const said = s.buffers.sink.buffered();
            if (said.len <= say_cap) {
                @memcpy(st.say[0..said.len], said);
                st.say_len = @intCast(said.len);
            } else {
                @memcpy(st.say[0 .. say_cap - say_cut.len], said[0 .. say_cap - say_cut.len]);
                @memcpy(st.say[say_cap - say_cut.len ..], say_cut);
                st.say_len = say_cap;
            }
            assert(st.say_len <= say_cap);
            inst.stopped = s.sched.phase == .stopped;
            inst.wakes = wakeBits(s);
            inst.next_ev = inf;
            inst.land = inf;
            inst.seen = never;
            // A stopped engine is never run again, so its state is not kept.
            if (inst.stopped) return;
            const into = inst.cur ^ 1;
            const t0 = clock();
            inst.lens[into] = @intCast(try snapshot.saveTo(s, &inst.bufs[into]));
            const t1 = clock();
            st.work = true;
            assert(inst.lens[into] != 0);
            assert(inst.lens[into] <= cap);
            look(m, inst, s);
            if (profile) prof.save += t1 - t0;
            if (profile) prof.look += clock() - t1;
            if (profile) prof.saved += inst.lens[into];
        }

        /// The most event ticks `look` runs past a saved boundary before it
        /// reports the last one as a landing: the host's cost of an internal
        /// clock no output sees is one landing per this many of its ticks.
        pub const look_cap = 1024;

        /// `s`, at the boundary `keep` saved, run on with the inputs held
        /// one event tick at a time, setting `next_ev`, `land` and `seen`
        /// (see `Instance`) and adding to `wakes` every edge a process waits
        /// on at a tick it runs. A tick that prints is visible: a transcript
        /// line is printed when a step commits, so a run no output reads
        /// still prints at its time. A tick that fails is reported as
        /// `next_ev`: the run that reaches it meets the failure. `s` is
        /// spent: its transcript was kept already, and nothing it does here
        /// is kept.
        fn look(m: *const Model, inst: *Instance, s: *RtState) void {
            assert(!inst.stopped);
            assert(inst.next_ev == inf and inst.land == inf); // `keep`'s reset.
            assert(s.out == s.buffers.sink); // The quiet sink counts the transcript.
            s.ahead = true; // `$stop`'s line is the kept run's to print.
            var printed = s.buffers.sink.buffered().len;
            var prev = levels(s);
            var first: ?u64 = null;
            const window = ticks(ttol(m));
            for (0..look_cap) |_| {
                const k = s.sched.peekTime() orelse return; // Dry: `seen` stays `never`.
                if (first) |f| if (@as(f64, @floatFromInt(k - f)) >= window) break;
                const was = s.sched.now;
                run(s, k) catch {
                    inst.seen = was;
                    if (first == null) inst.next_ev = seconds(k);
                    if (first == null) inst.land = seconds(k);
                    return;
                };
                for (&inst.wakes, wakeBits(s)) |*w, b| w.* |= b;
                const now = levels(s);
                const stop = s.sched.phase == .stopped;
                const spoke = s.buffers.sink.buffered().len != printed;
                printed = s.buffers.sink.buffered().len;
                if (stop or spoke or !std.mem.eql(u2, &prev, &now)) {
                    if (first == null) inst.next_ev = seconds(k);
                    first = first orelse k;
                    inst.land = seconds(k);
                    prev = now;
                }
                if (stop) break;
            }
            inst.seen = s.sched.now;
            // `look_cap` ticks and nothing visible: land on the last.
            if (first == null) inst.next_ev = seconds(s.sched.now);
            if (first == null) inst.land = inst.next_ev;
            assert(inst.land >= inst.next_ev);
        }

        /// Each output pin's (v, x) bits in the engine: 0 = 00, 1 = 10,
        /// z = 01, x = 11.
        fn levels(s: *const RtState) [n_out]u2 {
            assert(s.v.len == s.x.len);
            var b: [n_out]u2 = undefined;
            for (outs, &b) |u, *o| {
                const p = spec.pins[u];
                assert(p.out);
                const w = s.get(p.off + p.bit / 64);
                const at: u6 = @intCast(p.bit % 64);
                o.* = @intCast(((w.v >> at) & 1) | (((w.x >> at) & 1) << 1));
            }
            return b;
        }

        /// Per input, the edges a process waits on now (`Instance.wakes`).
        fn wakeBits(s: *const RtState) [n_in]u2 {
            var b: [n_in]u2 = undefined;
            for (ins, &b) |u, *o| {
                const p = spec.pins[u];
                assert(!p.out);
                const e = s.wakes(p.slot);
                // An edge term sees only the slot's least significant bit.
                const lsb = p.bit == 0;
                const up = e.contains(.any) or lsb and e.contains(.posedge);
                const down = e.contains(.any) or lsb and e.contains(.negedge);
                o.* = @as(u2, @intFromBool(up)) | @as(u2, @intFromBool(down)) << 1;
            }
            return b;
        }

        /// `query`: a crossing ran late; `commit`: this step's boundary and
        /// `Instance` are the accepted ones; `revert`: the accepted ones are
        /// restored, the static levels excepted (see `Instance`).
        pub fn stateCtl(_: *const Model, inst: *Instance, st: *State, op: contract.StateCtlOp) bool {
            assert(inst.lens[0] <= cap);
            assert(inst.lens[1] <= cap);
            switch (op) {
                .query => return inst.late_cross,
                .commit => {
                    flush(st);
                    if (st.work) inst.cur ^= 1;
                    st.work = false;
                    inst.late_cross = false;
                    accept(st, inst);
                    assert(st.say_len == 0); // `flush` wrote it.
                },
                .revert => {
                    const lvl = inst.dc_lvl;
                    const g = inst.dc_g;
                    restore(inst, st);
                    inst.dc_lvl = lvl;
                    inst.dc_g = g;
                    st.work = false;
                    st.say_len = 0;
                },
            }
            assert(!st.work or op == .query);
            return false;
        }

        /// The held transcript of an accepted step, to stderr: a host's
        /// stdout may carry its own results.
        fn flush(st: *State) void {
            assert(st.say_len <= say_cap);
            if (st.say_len == 0) return;
            std.debug.print("{s}", .{st.say[0..st.say_len]});
            st.say_len = 0;
            assert(st.say_len == 0);
        }

        /// The next visible digital event's landing (`Instance.land`) or
        /// end of an output ramp after `t`.
        pub fn pendingBreakpoint(inst: *const Instance, t: f64) ?f64 {
            var best = if (inst.land > t) inst.land else inf;
            for (inst.lvl_t1 ++ inst.g_t1) |t1| {
                if (t1 > t) best = @min(best, t1);
            }
            if (best == inf) return null;
            assert(best > t); // Never a time at or before `t`, nor a NaN.
            return best;
        }

        /// A debug flag: when set, each transient step that runs the engine
        /// prints the split of its cost (`vera-device-profile:` on stderr):
        /// the nanoseconds `open` spends in `quietState` (rebuild) and in
        /// `restore`, the run, `keep`'s save and `look`, and the bytes
        /// restored, saved and allocated.
        const profile = false;
        /// The current step's split while `profile` is set.
        var prof: struct { rebuild: u64 = 0, restore: u64 = 0, run: u64 = 0, save: u64 = 0, look: u64 = 0, restored: usize = 0, saved: usize = 0 } = .{};

        /// A monotonic clock in nanoseconds while `profile` is set, else 0.
        fn clock() u64 {
            if (!profile or @import("builtin").os.tag != .linux) return 0; // os: a comptime test; other targets get 0
            var ts: std.os.linux.timespec = undefined; // os: analyzed only for linux with `profile` set
            assert(std.os.linux.clock_gettime(.MONOTONIC, &ts) == 0); // os: analyzed only for linux with `profile` set
            return @as(u64, @intCast(ts.sec)) * std.time.ns_per_s + @as(u64, @intCast(ts.nsec));
        }

        /// The ramp from `from` at `t0` to `to` at `t1`, at `t`.
        fn ramp(from: f64, to: f64, t0: f64, t1: f64, t: f64) f64 {
            if (from == to) return to;
            return from + (to - from) * std.math.clamp((t - t0) / (t1 - t0), 0, 1);
        }

        /// A ramp toward `target` from its value at `t`, unless it is headed
        /// there already; `trise` long upward, `tfall` downward.
        fn arm(m: *const Model, from: *f64, to: *f64, t0: *f64, t1: *f64, t: f64, target: f64) void {
            if (to.* == target) return;
            from.* = ramp(from.*, to.*, t0.*, t1.*, t);
            to.* = target;
            t0.* = t;
            t1.* = t + if (target > from.*) rise(m) else fall(m);
        }

        /// `k` ticks in seconds.
        fn seconds(k: u64) f64 {
            const f: f64 = @floatFromInt(k);
            const t = if (spec.units < 0) f / decade else f * decade;
            assert(t >= 0); // A tick count is never before time 0.
            return t;
        }

        /// `t` seconds in ticks.
        fn ticks(t: f64) f64 {
            return if (spec.units < 0) t * decade else t / decade;
        }

        fn rise(m: *const Model) f64 {
            const r = if (m.trise > 0) m.trise else 1e-12;
            assert(r > 0); // A NaN or non-positive card value is 1 ps.
            return r;
        }

        fn fall(m: *const Model) f64 {
            const f = if (m.tfall > 0) m.tfall else 1e-12;
            assert(f > 0); // A NaN or non-positive card value is 1 ps.
            return f;
        }

        fn vth(m: *const Model) f64 {
            return if (std.math.isNan(m.vth)) (m.vdd + m.vss) / 2 else m.vth;
        }

        fn ttol(m: *const Model) f64 {
            return if (std.math.isNan(m.ttol)) @min(rise(m), fall(m)) / 50 else m.ttol;
        }

        /// A static read of `v`: 1 above the band, 0 below, x inside it.
        fn threshold(m: *const Model, v: f64) logic.Bit {
            if (v > vth(m) + m.vhys / 2) return .one;
            if (v < vth(m) - m.vhys / 2) return .zero;
            return if (m.vhys > 0) .x else .zero;
        }

        /// A failed engine run: every output reads NaN, which the host
        /// reports as a failed step.
        fn poison(inst: *Instance) void {
            inst.dc_lvl = @splat(nan);
            inst.lvl_from = @splat(nan);
            inst.lvl_to = @splat(nan);
            inst.stopped = true;
            assert(inst.stopped); // `updateState` never runs the engine again.
        }
    };
}

test "Device: a step over a one-slot design keeps a boundary its next step restores" {
    // Oracle: the contract asserts above, which pair `keep`'s write of a
    // boundary with `open`'s restore of it; this is their one host here.
    const Dev = Device(.{
        .U = enum { a, y },
        .design = &design.one_slot,
        .dispatch = struct {
            fn none(_: *RtState, _: u32) design.Error!void {}
        }.none,
        .pins = &.{ .{ .out = false, .slot = 0, .off = 0, .bit = 0 }, .{ .out = true, .slot = 0, .off = 0, .bit = 1 } },
        .units = -9,
    });
    const m: Dev.Model = .{};
    var inst: Dev.Instance = .{};
    var st = Dev.initState(&m, &inst);
    try std.testing.expect(!inst.stopped);
    // A static solve reads 5 V on the input as 1; the output, x, holds.
    try std.testing.expectEqual(contract.UpdateResult.ok, Dev.updateState(void, &m, &inst, .{ 5, 0 }, &st, .{}));
    _ = Dev.stateCtl(&m, &inst, &st, .commit);
    _ = Dev.updateState(void, &m, &inst, .{ 0, 0 }, &st, .{ .kind = .tran, .t = 1e-9 });
    _ = Dev.stateCtl(&m, &inst, &st, .revert);
    try std.testing.expectEqual(@as(?f64, null), Dev.pendingBreakpoint(&inst, 1));
}
