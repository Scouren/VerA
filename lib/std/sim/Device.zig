//! A `.v` design's `Program` -> a contract device (ABI 5) an analog host
//! loads like a `.va` one: one pin per port bit of the top module, an
//! `input` bit sensed by an A2D bridge, an `output` bit driven by a D2A
//! bridge, and the interpreter (`Interp`) behind `updateState`/`stateCtl`.
//! The old `old-final:lib/sim/rt/device.zig` over `State` instead of the native
//! engine. The bridges are the connect modules VAMS §7.8 inserts on a port
//! that meets an electrical net, with VerA's defaults (the LRM supplies
//! none):
//!
//!     D2A: I(a) <+ transition(g, 0, trise, tfall) * (V(a) - transition(lvl, 0, trise, tfall))
//!          0 -> vss, 1 -> vdd, x -> (vdd + vss)/2 at g = 1/rout; z -> g = gz
//!     A2D: rising through vth + vhys/2 -> 1, falling through vth - vhys/2 -> 0;
//!          a static solve reads 1 above the band, 0 below, x inside it
//!
//! The engine is rebuilt from a saved tick boundary (`snapshot.save`)
//! whenever a step has work, run, and saved again: `Instance` holds two
//! boundaries, the accepted one and the one this step made, as plain bytes,
//! so a host's byte copy of an `Instance` and its `State` is a deep copy.
//! A run lives inside one call. Only a visible event synchronizes: after
//! each save a copy of the run runs on with the inputs held (`look`) to the
//! first tick an output's level or drive changes or the transcript grows,
//! and the host lands there, not on an internal tick; the engine catches up
//! from the saved boundary when that time or an input edge comes. Clauses: VAMS §7.3.6 (synchronization), §7.8, §8.4.3.3 (an A2D event
//! at the nearest tick), §4.5.8 (the ramps), §5.10.3.1 (`cross`); IEEE
//! 1364-2005 §9.7.2 (which edges wake a process), §11.4 (a tick boundary).
//!
//! Contents:
//! - `pub const Pin = struct`, `pub const Spec = struct`
//! - `pub fn Device(comptime spec: Spec) type`
//! - `Device.U`, `Device.Model`, `Device.Instance`, `Device.State`
//! - `Device.state_class`, `Device.deriv_reads`, `Device.ddx_reads`, `Device.jac_pattern`
//! - `Device.eval(comptime S: type, x: *const [n_u]S.V, _: *const Model, inst: *const Instance, sim: contract.SimState) contract.Rows(Self, S)`
//! - `Device.initState(m: *const Model, inst: *Instance) State`
//! - `Device.initProgram(m: *const Model, inst: *Instance, p: *const Program) State`
//! - `Device.updateState(comptime S: type, m: *const Model, inst: *Instance, x: [n_u]f64, st: *State, sim: contract.SimState) contract.UpdateResult`
//! - `Device.stateCtl(_: *const Model, inst: *Instance, st: *State, op: contract.StateCtlOp) bool`
//! - `Device.pendingBreakpoint(inst: *const Instance, t: f64) ?f64`
//! - `Device.look_cap`

const std = @import("std");
const assert = std.debug.assert;
const contract = @import("contract");
const Program = @import("Program.zig");
const SimState = @import("State.zig");
const Interp = @import("Interp.zig");
const serial = @import("serial.zig");
const snapshot = @import("snapshot.zig");
const exe = @import("exe.zig");
const Run = @import("Device/Run.zig");
const logic = @import("logic.zig");
const time = @import("time.zig");
const Bit = logic.Bit;

/// One pin: bit `bit` (counted from the slot's least significant bit) of
/// the top module's port slot `slot`.
pub const Pin = struct { out: bool, slot: u32, bit: u32 };

/// What `codegen/digital`'s device root passes `Device`, all comptime.
pub const Spec = struct {
    /// The pins' enum, `U` of the device.
    U: type,
    /// The design, saved by `serial.save`.
    program: []const u8,
    /// In `U` order: the ports in declaration order, a vector's bits from
    /// its left index to its right.
    pins: []const Pin,
    /// The design's finest precision: a tick is 10^`units` s.
    units: i32,
    /// The most bytes one tick boundary saves (`snapshot.bound`).
    cap: usize,
};

/// The contract device (`contract.validate`'s decls) of the design in
/// `spec`. The program is loaded once per process; each instance keeps
/// two tick boundaries of it.
///
/// Its cost grows with the pins, never with their square: output row u
/// reads unknown u alone, so `jac_pattern` gives a sparse family one lane
/// per row; a step's A2D work is one compare per input, and the engine runs
/// only when an input crossed or an event is due.
pub fn Device(comptime spec: Spec) type {
    const n_u = spec.pins.len;
    @setEvalBranchQuota(100 * n_u + 1000);
    const M = contract.MaskOf(n_u);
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
    comptime assert(n_in + n_out == n_u);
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
    const nan = std.math.nan(f64);
    const inf = std.math.inf(f64);
    // `Instance.seen` when `look` ran the queue dry.
    const never = std.math.maxInt(u64);

    return struct {
        const Self = @This();
        /// The contract's unknowns: one per pin, in `spec.pins` order.
        pub const U = spec.U;

        /// The bridge parameters, one card for every instance. A NaN `vth`
        /// is (vdd + vss)/2. A ramp time <= 0 is 1 ps: an ideal step would
        /// need the solve at the event time repeated after the events.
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
            /// min(trise, tfall)/50.
            ttol: f64 = nan,
        };

        /// What `eval` reads, and the A2D samples. `dc_lvl`/`dc_g` are the
        /// levels a static solve iterates on: `stateCtl(.revert)` leaves
        /// them, since each static `updateState` rebuilds from the accepted
        /// run and compares against them (VAMS §7.3.6's fixed point).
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
            /// The last tick `look` ran, or `never` when the queue ran dry
            /// or no `look` ran. A crossing at a later tick is treated as
            /// waking.
            seen: u64 = never,
            /// Whether the design looks ahead (`quiet`): false for one that
            /// touches a file or a dump, whose run ahead would write, close
            /// or read what the kept run shares; such a design lands on its
            /// every internal event instead.
            looks: bool = true,
            /// A crossing this step took more than `ttol` before its end, in
            /// a step where some process woke.
            late_cross: bool = false,
            /// `$finish` ran or the run failed: the outputs hold from then on.
            stopped: bool = false,
            /// The engine's two tick boundaries (`snapshot.save`): the
            /// accepted one `bufs[cur]` and, while `State.work` is set, the
            /// one this step's `updateState` made. Here and not in `State`:
            /// `initState` returns a `State` by value, which costs its size
            /// in the caller's stack, and a boundary grows with the design.
            /// Plain bytes: a byte copy of an `Instance` and its `State` is
            /// a deep copy.
            bufs: [2][spec.cap]u8 = undefined,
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
            looks: bool = true,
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
        /// retry prints once. A plain value: copy it with its `Instance`.
        pub const State = struct {
            work: bool = false,
            acc: Accepted = .{},
            say: [say_cap]u8 = undefined,
            say_len: u32 = 0,
        };

        /// A step's transcript past this many bytes keeps its head and ends
        /// in `say_cut` (the old device's cut, which the twin tests compare).
        const say_cap = 4096;
        const say_cut = "...[device transcript cut at 4096 bytes]\n";

        /// The program, loaded from `spec.program` once per process (or
        /// handed to `initProgram`) and never freed: the contract has no
        /// teardown.
        var loaded: std.atomic.Value(?*const Program) = .init(null);

        /// `loaded`, loading it on the first call; a loser of the race
        /// frees its own copy.
        fn program() !*const Program {
            if (loaded.load(.acquire)) |p| return p;
            const gpa = std.heap.smp_allocator;
            const arena = try gpa.create(std.heap.ArenaAllocator);
            arena.* = .init(gpa);
            errdefer {
                arena.deinit();
                gpa.destroy(arena);
            }
            const p = try arena.allocator().create(Program);
            p.* = try serial.load(arena.allocator(), spec.program);
            if (loaded.cmpxchgStrong(null, p, .acq_rel, .acquire)) |won| {
                arena.deinit();
                gpa.destroy(arena);
                return won.?;
            }
            return p;
        }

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

        /// Time 0 of `spec.program`: `initProgram` over it, loaded once
        /// per process (never freed: the contract has no teardown).
        pub fn initState(m: *const Model, inst: *Instance) State {
            return initProgram(m, inst, program() catch return dead(inst));
        }

        /// Time 0 of `p`, which must outlive every instance and be the
        /// one program of this device type: every input x, then the tick-0
        /// events (initial blocks, continuous assignments); the outputs as
        /// they stand are both the static and the ramp levels.
        pub fn initProgram(m: *const Model, inst: *Instance, p: *const Program) State {
            _ = loaded.cmpxchgStrong(null, p, .acq_rel, .acquire);
            assert(loaded.load(.acquire) == p);
            var st: State = .{};
            // Each analysis calls `initState` again: a fresh boundary.
            inst.lens = .{ 0, 0 };
            inst.cur = 0;
            birth(m, inst, &st, p) catch poison(inst);
            accept(&st, inst);
            assert(!st.work); // No step is in flight.
            if (!inst.stopped) assert(inst.lens[inst.cur] != 0);
            return st;
        }

        fn birth(m: *const Model, inst: *Instance, st: *State, p: *const Program) !void {
            assert(!st.work); // A fresh `State`.
            assert(inst.lens[inst.cur] == 0);
            const r = try Run.init(p);
            defer r.free();
            inst.looks = snapshot.quiet(p);
            // A design with no pins of a direction never indexes them.
            if (n_in != 0) for (ins) |u| try drive(&r.s, spec.pins[u], .x);
            try run(&r.s, 0);
            outputs(m, inst, &r.s, 0, true);
            try keep(m, inst, st, r);
            inst.cur ^= 1;
            st.work = false;
            // Time 0 is never rejected: printed now, whole.
            st.say_len = 0;
            r.flush();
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
            assert(inst.lens[0] <= spec.cap);
            assert(inst.lens[1] <= spec.cap);
            st.work = false;
            st.say_len = 0;
            if (inst.stopped) return .ok;
            if (sim.kind != .tran) {
                const moved = static(m, inst, x, st, sim.t) catch {
                    poison(inst);
                    return .ok;
                };
                return if (moved) .{ .request_reject_at = sim.t } else .ok;
            }
            const retry = transient(m, inst, x, st, sim.t) catch {
                poison(inst);
                return .ok;
            };
            return if (retry) |r| .{ .request_reject_at = r } else .ok;
        }

        fn static(m: *const Model, inst: *Instance, x: [n_u]f64, st: *State, t: f64) !bool {
            assert(!inst.stopped);
            const r = try open(inst);
            defer r.free();
            const s = &r.s;
            if (n_in != 0) for (ins, 0..) |u, i| {
                try drive(s, spec.pins[u], threshold(m, x[u]));
                inst.a2d_v[i] = x[u];
            };
            inst.a2d_t = t;
            try run(s, s.scheduler.now);
            const before = inst.dc_lvl ++ inst.dc_g;
            outputs(m, inst, s, t, true);
            try keep(m, inst, st, r);
            return !std.mem.eql(f64, &before, &(inst.dc_lvl ++ inst.dc_g));
        }

        const Edge = struct { tick: u64, pin: u32, bit: Bit };

        /// The step's run, and the time the step should have ended at when
        /// a crossing in it ran late (`updateState`).
        fn transient(m: *const Model, inst: *Instance, x: [n_u]f64, st: *State, t: f64) !?f64 {
            assert(!inst.stopped);
            const horizon = time.tickAtOrBefore(t, tick);
            const hi = vth(m) + m.vhys / 2;
            const lo = vth(m) - m.vhys / 2;
            var edges: [2 * n_in]Edge = undefined;
            var n: usize = 0;
            // A crossing's time matters only if the step wakes a process: one
            // that wakes nothing runs at its secant tick, unlocated.
            var late: f64 = inf; // The earliest late crossing.
            var woke = false;
            if (n_in != 0) for (ins, 0..) |u, i| {
                const v0 = inst.a2d_v[i];
                const v1 = x[u];
                if (std.math.isNan(v0)) {
                    // The first sample is the reference: no crossing, delivered
                    // at the engine's own tick.
                    edges[n] = .{ .tick = 0, .pin = u, .bit = threshold(m, v1) };
                    n += 1;
                } else for ([2]f64{ hi, lo }, [2]f64{ 1, -1 }, [2]Bit{ .one, .zero }, [2]u2{ 1, 2 }) |th, dir, bit, wake| {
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
            };
            inst.a2d_t = t;
            assert(n <= edges.len); // At most two edges per input.
            const due = inst.next_ev != inf and time.tickAtOrBefore(inst.next_ev, tick) <= horizon;
            const retry: ?f64 = if (late != inf and (woke or due)) late + ttol(m) / 2 else null;
            if (retry) |r| {
                inst.late_cross = true;
                assert(r < t); // `late` is more than `ttol` before `t`.
            }
            if (n == 0 and !due) return retry;
            // Stable, at most two edges per input.
            std.sort.insertion(Edge, edges[0..n], {}, struct {
                fn lt(_: void, l: Edge, r: Edge) bool {
                    return l.tick < r.tick;
                }
            }.lt);
            const r = try open(inst);
            defer r.free();
            const s = &r.s;
            if (n_in != 0) for (edges[0..n]) |e| {
                if (e.tick > s.scheduler.now) {
                    try run(s, e.tick - 1);
                    // Nothing is left before `e.tick`, so the clock may move there.
                    if (s.scheduler.phase != .stopped) s.scheduler.now = e.tick;
                }
                try drive(s, spec.pins[e.pin], e.bit);
            };
            try run(s, @max(horizon, s.scheduler.now));
            outputs(m, inst, s, t, false);
            try keep(m, inst, st, r);
            return retry;
        }

        /// This step's run, loaded from the accepted boundary; the caller
        /// frees it.
        fn open(inst: *const Instance) !*Run {
            // A running engine has an accepted boundary (`birth`, `keep`).
            assert(!inst.stopped);
            assert(inst.lens[inst.cur] != 0);
            return Run.load(loaded.load(.acquire).?, inst.bufs[inst.cur][0..inst.lens[inst.cur]]);
        }

        /// Every event at a tick up to `limit`, on a `exe.stack_size`
        /// thread as `vera --run` runs (the activations nest with the
        /// design, past a host thread's stack); a run-time error fails.
        fn run(s: *SimState, limit: u64) !void {
            assert(limit >= s.scheduler.now); // The clock never runs back.
            var result: SimState.Error!Interp.Stop = .idle;
            // ponytail: one thread per run, as `exe.run`; keep one parked
            // per instance if hosts step fast enough for the spawn to show.
            const t = std.Thread.spawn(.{ .stack_size = exe.stack_size }, struct {
                fn go(st: *SimState, l: u64, r: *SimState.Error!Interp.Stop) void {
                    r.* = Interp.runUntil(st, l);
                }
            }.go, .{ s, limit, &result }) catch return error.OutOfMemory;
            t.join();
            const stop = try result;
            assert(stop == .idle); // No analog link: only `idle` stops it.
            assert(s.scheduler.now <= limit);
        }

        /// The A2D store of `bit` into pin `p`, with every wake it causes.
        fn drive(s: *SimState, p: Pin, bit: Bit) !void {
            assert(!p.out); // An A2D bridge drives an input pin.
            const sl = s.p.slots.get(p.slot);
            const n = Program.words(sl.ty.width);
            assert(p.bit < sl.ty.width);
            const planes = try s.scratch.allocator().alloc(u64, 2 * n);
            @memcpy(planes[0..n], s.v[sl.word..][0..n]);
            @memcpy(planes[n..], s.x[sl.word..][0..n]);
            const value: logic.Literal = .{ .width = sl.ty.width, .signed = sl.ty.signed, .sized = true, .planes = planes };
            logic.setBit(value, p.bit, bit);
            try s.store(p.slot, value);
        }

        /// Each output's level and conductance from the engine: the static
        /// ones when `static_`, else a ramp from its value at `t`.
        fn outputs(m: *const Model, inst: *Instance, s: *const SimState, t: f64, static_: bool) void {
            assert(s.v.len == s.x.len);
            if (n_out != 0) for (levels(s), 0..) |b, k| {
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
            };
        }

        /// This step's transcript (`State.say`), whether the run `r` stopped
        /// and which input edges wake a process now, and its boundary as
        /// this step's work; then `look` from it. A boundary longer than
        /// `spec.cap` fails.
        fn keep(m: *const Model, inst: *Instance, st: *State, r: *Run) !void {
            const s = &r.s;
            assert(s.v.len == s.x.len);
            const said = r.say.written();
            if (said.len <= say_cap) {
                @memcpy(st.say[0..said.len], said);
                st.say_len = @intCast(said.len);
            } else {
                @memcpy(st.say[0 .. say_cap - say_cut.len], said[0 .. say_cap - say_cut.len]);
                @memcpy(st.say[say_cap - say_cut.len ..], say_cut);
                st.say_len = say_cap;
            }
            assert(st.say_len <= say_cap);
            inst.stopped = s.scheduler.phase == .stopped;
            inst.wakes = wakeBits(s);
            inst.next_ev = inf;
            inst.land = inf;
            inst.seen = never;
            // A stopped engine is never run again: nothing is ahead of it,
            // and its state is not kept.
            if (inst.stopped) return;
            const into = inst.cur ^ 1;
            var w: std.Io.Writer = .fixed(&inst.bufs[into]);
            snapshot.save(s, &w) catch |e| {
                std.debug.print("error: a .v contract device's tick boundary passed its {d}-byte bound (std_sim.snapshot.bound); the device stops here\n", .{spec.cap});
                return e;
            };
            inst.lens[into] = @intCast(w.end);
            st.work = true;
            assert(inst.lens[into] != 0);
            assert(inst.lens[into] <= spec.cap);
            if (!inst.looks) {
                // Every internal event is a landing: no crossing passes one.
                inst.next_ev = if (s.scheduler.peekTime()) |k| seconds(k) else inf;
                inst.land = inst.next_ev;
                return;
            }
            try look(m, inst, r);
            assert(inst.land >= inst.next_ev);
        }

        /// The most event ticks `look` runs past a kept boundary before it
        /// reports the last one as a landing: the host's cost of an internal
        /// clock no output sees is one landing per this many of its ticks.
        pub const look_cap = 1024;

        /// A copy of `r` run on with the inputs held, one event tick at a
        /// time (`scan`), on a `exe.stack_size` thread as `run` runs; the
        /// copy prints nowhere (its transcript is counted, never kept) and
        /// has no filesystem, and is freed before this returns: only
        /// `Instance` learns from it.
        fn look(m: *const Model, inst: *Instance, r: *const Run) !void {
            assert(!inst.stopped);
            assert(inst.next_ev == inf and inst.land == inf); // `keep`'s reset.
            const f = try r.fork();
            defer f.free();
            var sink: std.Io.Writer.Discarding = .init(&.{});
            f.s.out = &sink.writer;
            // `quiet` holds no file task runs; none could reach one here.
            f.s.io = null;
            f.s.ahead = true; // `$stop`'s line is the kept run's to print.
            const t = std.Thread.spawn(.{ .stack_size = exe.stack_size }, scan, .{ m, inst, &f.s, &sink }) catch return error.OutOfMemory;
            t.join();
            assert(inst.next_ev != inf or inst.seen == never); // Only a dry queue lands nowhere.
        }

        /// `look`'s run: up to `look_cap` event ticks of `s`, setting
        /// `next_ev`, `land` and `seen` (see `Instance`) and adding to
        /// `wakes` every edge a process waits on at a tick it runs. A tick
        /// that prints into `said` (`s.out`) is visible: a transcript line
        /// is printed when a step commits, so a run no output reads still
        /// prints at its time. A tick that fails is reported as `next_ev`:
        /// the run that reaches it meets the failure.
        fn scan(m: *const Model, inst: *Instance, s: *SimState, said: *const std.Io.Writer.Discarding) void {
            assert(s.scheduler.phase != .stopped);
            assert(inst.seen == never); // `keep`'s reset.
            assert(s.out == &said.writer);
            var printed = said.fullCount();
            var prev = levels(s);
            var first: ?u64 = null;
            const window = ticks(ttol(m));
            for (0..look_cap) |_| {
                const k = s.scheduler.peekTime() orelse return; // Dry: `seen` stays `never`.
                assert(k >= s.scheduler.now); // The clock never runs back.
                if (first) |f| if (@as(f64, @floatFromInt(k - f)) >= window) break;
                const was = s.scheduler.now;
                const stop = Interp.runUntil(s, k) catch {
                    inst.seen = was;
                    if (first == null) inst.next_ev = seconds(k);
                    if (first == null) inst.land = seconds(k);
                    return;
                };
                assert(stop == .idle); // No analog link: only `idle` stops it.
                const woken = wakeBits(s);
                for (&inst.wakes, woken) |*w, b| w.* |= b;
                const now = levels(s);
                const stopped = s.scheduler.phase == .stopped;
                const spoke = said.fullCount() != printed;
                printed = said.fullCount();
                if (stopped or spoke or !std.mem.eql(u2, &prev, &now)) {
                    if (first == null) inst.next_ev = seconds(k);
                    first = first orelse k;
                    inst.land = seconds(k);
                    prev = now;
                }
                if (stopped) break;
            }
            inst.seen = s.scheduler.now;
            // `look_cap` ticks and nothing visible: land on the last.
            if (first == null) inst.next_ev = seconds(s.scheduler.now);
            if (first == null) inst.land = inst.next_ev;
            assert(inst.land >= inst.next_ev);
        }

        /// Each output pin's (v, x) bits in the engine: 0 = 00, 1 = 10,
        /// z = 01, x = 11.
        fn levels(s: *const SimState) [n_out]u2 {
            assert(s.v.len == s.x.len);
            var b: [n_out]u2 = undefined;
            if (n_out != 0) for (outs, &b) |u, *o| {
                const p = spec.pins[u];
                assert(p.out);
                const word = s.p.slots.get(p.slot).word + p.bit / 64;
                const at: u6 = @intCast(p.bit % 64);
                o.* = @intCast(((s.v[word] >> at) & 1) | (((s.x[word] >> at) & 1) << 1));
            };
            return b;
        }

        /// Per input, the edges a process waits on now (`Instance.wakes`).
        fn wakeBits(s: *const SimState) [n_in]u2 {
            assert(s.terms.len == s.p.slots.len);
            var b: [n_in]u2 = undefined;
            if (n_in != 0) for (ins, &b) |u, *o| {
                const p = spec.pins[u];
                assert(!p.out);
                var up = false;
                var down = false;
                for (s.terms[p.slot].items) |t| {
                    const su = s.susps.items[t.susp];
                    if (!su.alive or su.gen != t.gen) continue; // Stale.
                    if (t.width != 0 and (p.bit < t.lo or p.bit >= t.lo + t.width)) continue;
                    // An edge term sees only its least significant bit.
                    const lsb = p.bit == t.lo;
                    up = up or t.edge == .any or lsb and t.edge == .posedge;
                    down = down or t.edge == .any or lsb and t.edge == .negedge;
                }
                // A continuous driver reading the slot wakes on any change.
                const p_ = s.p;
                if (p.slot + 1 < p_.fan_start.len) for (p_.fan[p_.fan_start[p.slot]..p_.fan_start[p.slot + 1]]) |pc| if (s.armed[pc]) {
                    up = true;
                    down = true;
                };
                o.* = @as(u2, @intFromBool(up)) | @as(u2, @intFromBool(down)) << 1;
            };
            return b;
        }

        /// `query`: a crossing ran late; `commit`: this step's run and
        /// `Instance` are the accepted ones; `revert`: the accepted ones are
        /// restored, the static levels excepted (see `Instance`).
        pub fn stateCtl(_: *const Model, inst: *Instance, st: *State, op: contract.StateCtlOp) bool {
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
            assert(!st.work);
            assert(st.say_len == 0);
            return false;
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

        fn seconds(k: u64) f64 {
            const f: f64 = @floatFromInt(k);
            const t = if (spec.units < 0) f / decade else f * decade;
            assert(t >= 0); // A tick count is never before time 0.
            return t;
        }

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
        fn threshold(m: *const Model, v: f64) Bit {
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

        fn dead(inst: *Instance) State {
            poison(inst);
            var st: State = .{};
            accept(&st, inst);
            return st;
        }

        /// The held transcript of an accepted step, to stderr: a host's
        /// stdout may carry its own results.
        fn flush(st: *State) void {
            assert(st.say_len <= say_cap);
            if (st.say_len != 0) std.debug.print("{s}", .{st.say[0..st.say_len]});
            st.say_len = 0;
        }
    };
}

test "Device: a step over a one-slot design keeps a boundary its next step loads" {
    // Oracle: the asserts above, which pair `open`'s load with `keep`'s save.
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    var b: @import("Builder.zig") = .init(arena.allocator());
    _ = try b.slot(.int(2, false), &.{0}, &.{3});
    const p = b.finish();
    const Dev = Device(.{
        .U = enum { a, y },
        .program = "",
        .pins = &.{ .{ .out = false, .slot = 0, .bit = 0 }, .{ .out = true, .slot = 0, .bit = 1 } },
        .units = -9,
        .cap = 1 << 16,
    });
    const m: Dev.Model = .{};
    var inst: Dev.Instance = .{};
    var st = Dev.initProgram(&m, &inst, &p);
    try std.testing.expect(!inst.stopped);
    // A static solve reads 5 V on the input as 1; the output, x, holds.
    try std.testing.expectEqual(contract.UpdateResult.ok, Dev.updateState(void, &m, &inst, .{ 5, 0 }, &st, .{}));
    _ = Dev.stateCtl(&m, &inst, &st, .commit);
    _ = Dev.updateState(void, &m, &inst, .{ 0, 0 }, &st, .{ .kind = .tran, .t = 1e-9 });
    _ = Dev.stateCtl(&m, &inst, &st, .revert);
    try std.testing.expectEqual(@as(?f64, null), Dev.pendingBreakpoint(&inst, 1));
    try std.testing.expect(inst.lens[inst.cur] <= try snapshot.bound(std.testing.allocator, &p));
    // No pins: every bridge loop is empty and never indexes a pin.
    const None = Device(.{ .U = enum(u8) { _ }, .program = "", .pins = &.{}, .units = 0, .cap = 1 << 16 });
    const m0: None.Model = .{};
    var inst0: None.Instance = .{};
    var st0 = None.initProgram(&m0, &inst0, &p);
    _ = None.updateState(void, &m0, &inst0, .{}, &st0, .{ .kind = .tran, .t = 2 });
    _ = None.stateCtl(&m0, &inst0, &st0, .commit);
    try std.testing.expect(!inst0.stopped);
}
