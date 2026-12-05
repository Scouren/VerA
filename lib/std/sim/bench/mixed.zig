//! The §8 mixed-signal runner: the device beside its digital half, a
//! `std_sim.Program` the compiler embedded (`Config.mixed`, `std_sim.serial`
//! bytes), so nothing is elaborated at run time (A.4 finding F12). Each
//! point loads it afresh into a `State`, watches the values the analog
//! block reads, and `std_sim.mixed.run` steps both halves on one time line.
//! Cites: VAMS-2023 §7.3.1, §7.3.2, §7.3.6.3, §7.3.6.5, §8.2, §8.4, §8.5;
//! IEEE 1364-2005 §19.8.
//!
//! Contents:
//! - `pub fn main(init: std.process.Init.Minimal) void`, `pub fn run(init: std.process.Init.Minimal) void`
//! - `pub const Analog = struct` (`std_sim.mixed.run`'s analog side: `setInputs`, `breakpoint`, `snapshot`, `latch`, `solveAt`, `finish`, `probe`)
//! - VAMS §6.3.4 the card's parameters into the digital half: `param_ports`, `folded_ports`
//! - VAMS §7.3.6.4 the A2D reads: `a2d_ports`, `has_free_reads`, `a2dPut`; §8.5 the explicit D2A rows: `snap_ports`, `snapField`, `d2aField`

const std = @import("std");
const contract = @import("contract");
const hub = @import("../bench.zig");
const Dual = @import("batch.zig").Dual;
const Val = @import("batch.zig").Val;
const State = @import("step.zig").State;
const fieldName = @import("report.zig").fieldName;
const newState = @import("step.zig").newState;
const point = @import("report.zig").point;
const retryUnsupported = @import("step.zig").retryUnsupported;
const set = @import("solve.zig").set;
const solve = @import("solve.zig").solve;
const stepPost = @import("step.zig").stepPost;
const spec = @import("spec.zig");
const sim = @import("../../sim.zig");
const run_part = @import("run.zig");
const D = hub.D;
const n_u = hub.n_u;
const bench = hub.cfg.bench;
const Name = spec.Digital.Name;

/// `std_sim.mixed.run`'s analog side over the device.
pub const Analog = struct {
    model: *D.Model,
    inst: *D.Instance,
    x: *[n_u]f64,
    forced: *[n_u]?f64,
    state: *State,
    dout: *std.Io.Writer.Allocating,
    n: *usize,
    dig: *sim.State,
    t: f64 = 0.0,
    solved: bool = false,
    /// The last finished solution, for §7.3.6.3's interpolation.
    x_prev: [n_u]f64 = @splat(0.0),
    t_prev: ?f64 = null,
    /// §7.3.6.1 each `a2d_ports` count as the last finished solution left it.
    counts: [a2d_ports.len]i64 = @splat(0),
    /// §8.5.3.6 the region-1b values of the last explicit D2A event.
    snaps: [snap_ports.len]f64 = @splat(0),

    /// §7.3.6.5 / Table 7-1: every input as the digital engine holds it for
    /// the latest tick. The fields are parameters to the device, so its
    /// parameter-only prep is redone.
    pub fn setInputs(a: *Analog, dig: *sim.State, fired: u64) !void {
        a.flush();
        inline for (input_ports) |p| if (comptime @hasField(D.Model, fieldName(p.path ++ "__xz"))) {
            // §7.3.2 a value the analog block compares four-state (Sema C10's
            // `<name>__xz` row): both planes, x or z a value, not an error.
            const w = mixedPlanes(dig, p);
            setField(a.model, comptime fieldName(p.path), w.v);
            setField(a.model, comptime fieldName(p.path ++ "__xz"), w.x);
        } else if (comptime @hasField(D.Model, fieldName(p.path ++ "__w1"))) {
            // §7.3.1 a `reg` past 32 bits: word 0 in its own row, word k in
            // `<name>__w<k>` (Sema's `regsel.declare`).
            setField(a.model, comptime fieldName(p.path), mixedWord(dig, p, 0));
            comptime var k: u32 = 1;
            inline while (comptime @hasField(D.Model, wordField(p.path, k))) : (k += 1)
                setField(a.model, comptime wordField(p.path, k), mixedWord(dig, p, k));
        } else setField(a.model, comptime fieldName(p.path), mixedInput(dig, p));
        inline for (snap_ports, a.snaps) |p, v| setField(a.model, comptime snapField(p.path), v);
        inline for (0..digital.events.len) |k| setField(a.model, comptime d2aField(k), @intFromBool(fired >> k & 1 != 0));
        if (comptime @hasDecl(D, "setup")) D.setup(Dual, a.model);
        if (comptime @hasDecl(D, "setupInstance")) D.setupInstance(a.model, a.inst);
    }

    /// §5.10.3.3 the device's next timer instant after `t`, if it has one.
    pub fn breakpoint(a: *Analog, t: f64) ?f64 {
        const m: ?f64 = if (comptime @hasDecl(D, "nextBreakpoint")) D.nextBreakpoint(a.model, t) else null;
        const i: ?f64 = if (comptime @hasDecl(D, "pendingBreakpoint")) D.pendingBreakpoint(a.inst, t) else null;
        return if (m != null and i != null) @min(m.?, i.?) else m orelse i;
    }

    /// §8.5.3.6 region 1b: the guarded values as they stand now, for the
    /// next `setInputs`.
    pub fn snapshot(a: *Analog, dig: *sim.State) !void {
        inline for (snap_ports, &a.snaps) |p, *v| v.* = mixedInput(dig, p);
    }

    /// §8.5.3.6 one region-1b evaluation: what the tentative solution's
    /// explicit D2A event statements assigned (`d2a_held`) is committed,
    /// and no other history moves, so the tick's own solution still steps
    /// from the last finished one.
    pub fn latch(a: *Analog) !void {
        if (comptime State == void or digital.d2a_held.len == 0) return;
        var inst = a.inst.*;
        var state = a.state.*;
        _ = D.updateState(Val, a.model, &inst, a.x.*, &state, hub.sim_state);
        inline for (digital.d2a_held) |h| {
            const f = comptime fieldName(h) ++ "__held";
            @field(a.inst, f) = @field(inst, f);
        }
    }

    pub fn solveAt(a: *Analog, t: f64, dt: f64, first: bool, last: bool) !void {
        hub.atPoint(t, dt);
        hub.sim_state.initial_step = first;
        hub.sim_state.final_step = last;
        hub.sim_state.analog_initial = first;
        inline for (bench.waves) |wv| set(a.x, a.forced, wv.name, hub.pwl(wv.values, t));
        a.solved = solve(a.x, a.forced, a.model, a.inst);
        a.t = t;
        try a.publish();
    }

    /// VAMS §7.3.3 / §7.3.6.3 a continuous variable no event statement
    /// assigns, read by a digital expression: its value on the tentative
    /// solution, which `sim.mixed.run` steps to every digital event time
    /// (`has_probes`) before the digital engine runs it.
    // ponytail: the solution's value, not one interpolated to the tick:
    // they differ only where an A2D crossing rounds to a tick.
    fn publish(a: *Analog) !void {
        if (comptime State == void or !has_free_reads) return;
        var inst = a.inst.*;
        var state = a.state.*;
        _ = D.updateState(Val, a.model, &inst, a.x.*, &state, hub.sim_state);
        inline for (a2d_ports) |p| if (p.count == null) try a2dPut(a.dig, p.name.slot, @field(inst, p.field), false);
    }

    pub fn finish(a: *Analog) !void {
        a.flush();
        point(a.n.*, a.x, a.model, a.inst);
        if (stepPost(a.model, a.inst, a.x, a.state, a.solved)) |r| retryUnsupported(r);
        // §7.3.6.4: what the accepted solution left in each held variable;
        // §7.3.6.1 an event statement's assignment is an event even when
        // the value does not change.
        inline for (a2d_ports, &a.counts) |p, *last| {
            const assigned = if (p.count) |c| blk: {
                const n = std.math.lossyCast(i64, @field(a.inst, c));
                defer last.* = n;
                break :blk n != last.*;
            } else false;
            try a2dPut(a.dig, p.name.slot, @field(a.inst, p.field), assigned);
        }
        a.n.* += 1;
        a.x_prev = a.x.*;
        a.t_prev = a.t;
    }

    /// VAMS §7.3.6.3 `V(n1)` / `V(n1, n2)` for a digital expression: the
    /// tentative solution (`t` null), or the value "calculated for the time
    /// corresponding to a real promotion of the digital time", linear
    /// between the last finished solution and the tentative one.
    pub fn probe(a: *Analog, t: ?f64, n1: []const u8, n2: ?[]const u8) !f64 {
        const now = potential(a.x, n1, n2);
        const tq = t orelse return now;
        const tp = a.t_prev orelse return now;
        if (tq >= a.t or a.t <= tp) return now;
        const before = potential(&a.x_prev, n1, n2);
        if (tq <= tp) return before;
        return before + (now - before) * (tq - tp) / (a.t - tp);
    }

    /// The digital half's own §17 output, in time order with the analog
    /// points: everything it printed up to the tick being solved.
    fn flush(a: *Analog) void {
        std.debug.print("{s}", .{a.dout.written()});
        a.dout.clearRetainingCapacity();
    }
};

const digital = hub.cfg.mixed.?;
const count = spec.pointCount(&bench) catch unreachable;

/// VAMS §6.3.4 the root's parameters the device's card also has: the
/// digital half's rows of them, written from the point's derived card.
const param_ports = blk: {
    @setEvalBranchQuota(1000 + 100 * digital.params.len);
    var out: []const Name = &.{};
    for (digital.params) |d| {
        if (@hasField(D.Model, fieldName(d.path))) out = out ++ [_]Name{d};
    }
    break :blk out;
};

/// The card's parameters the digital half folded into a constant (a range,
/// a width) at elaboration: a point whose derived card moves one is refused.
const folded_ports = blk: {
    @setEvalBranchQuota(1000 + 100 * digital.folded.len);
    var out: []const Name = &.{};
    for (digital.folded) |d| {
        if (@hasField(D.Model, fieldName(d.path))) out = out ++ [_]Name{d};
    }
    break :blk out;
};

/// The digital values the device's card reads: Sema declares one card row
/// per digital-owned value its analog blocks read (§7.3.1), named by path
/// and spelled as the device spells a field (`fieldName`).
const input_ports = blk: {
    @setEvalBranchQuota(1000 + 100 * digital.names.len);
    var out: []const Name = &.{};
    for (digital.names) |d| {
        if (@hasField(D.Model, fieldName(d.path))) out = out ++ [_]Name{d};
    }
    break :blk out;
};

/// §8.5.3.6 the digital values a statement an explicit D2A event guards
/// reads: each has the region-1b snapshot row `<name>__1b` (Sema, plan
/// lower-codes C11).
const snap_ports = blk: {
    @setEvalBranchQuota(1000 + 100 * digital.names.len);
    var out: []const Name = &.{};
    for (digital.names) |d| {
        if (@hasField(D.Model, snapField(d.path))) out = out ++ [_]Name{d};
    }
    break :blk out;
};

comptime {
    std.debug.assert(digital.events.len <= 64); // E0437: `watchEvent`'s site is a `u6`.
}

/// The snapshot row of digital value `path`.
fn snapField(comptime path: []const u8) []const u8 {
    return fieldName(path ++ "__1b");
}

/// The card row of explicit D2A site `k`.
fn d2aField(comptime k: usize) []const u8 {
    return fieldName(std.fmt.comptimePrint("__d2a{d}", .{k}));
}

/// VAMS §7.3.6.4 an analog variable a digital expression reads: its digital
/// name, the held `Instance` field the device keeps it in (`<name>__held`,
/// kept because a digital process reads it) and, when an event statement
/// assigns it, its §7.3.6.1 assignment count's field (`$assigned.<name>`).
const A2dPort = struct { name: Name, field: []const u8, count: ?[]const u8 };

const a2d_ports = blk: {
    @setEvalBranchQuota(1000 + 200 * digital.names.len);
    var out: []const A2dPort = &.{};
    for (digital.names) |d| {
        const field = fieldName(d.path) ++ "__held";
        // A value no digital process reads is no A2D (an analog-only
        // `integer` the digital half declares too, ungetc_cancelled_by_fseek).
        if (!d.a2d or !@hasField(D.Instance, field) or @hasField(D.Model, fieldName(d.path))) continue;
        const c = fieldName("$assigned." ++ d.path) ++ "__held";
        out = out ++ [_]A2dPort{.{ .name = d, .field = field, .count = if (@hasField(D.Instance, c)) c else null }};
    }
    break :blk out;
};

/// Some digital expression reads a free continuous variable.
const has_free_reads = for (a2d_ports) |p| {
    if (p.count == null) break true;
} else false;

/// VAMS §7.3.6.4 / Table 7-1 in reverse: a held value into its digital
/// slot; `assigned`: an event statement assigned it (§7.3.6.1).
fn a2dPut(dig: *sim.State, slot: u32, v: anytype, assigned: bool) !void {
    try sim.analog.a2dWrite(dig, slot, std.math.lossyCast(f64, v), assigned);
}

/// Each VAMS §7.3.6.3 probe terminal by the name the program spells it.
const probes = std.StaticStringMap(spec.Digital.Probe).initComptime(blk: {
    var kvs: [digital.probes.len]struct { []const u8, spec.Digital.Probe } = undefined;
    for (digital.probes, &kvs) |p, *kv| kv.* = .{ p.name, p };
    break :blk kvs;
});

/// The runner's `main`: `run`, on a big-stack thread when the device needs one.
pub fn main(init: std.process.Init.Minimal) void {
    if (comptime hub.big_stack) return hub.bigStack(init);
    @call(.never_inline, run, .{init});
}

/// The card, the instance and the host bindings, then one `runMixed`
/// analysis per point.
pub fn run(init: std.process.Init.Minimal) void {
    var model: D.Model = .{};
    inline for (bench.params) |p| run_part.setCard(&model, p.name, p.value);
    run_part.deriveCard(&model, bench.temperature_k);
    var inst: D.Instance = .{};
    hub.run_kind = @field(contract.AnalysisKind, @tagName(bench.analysis));
    hub.sim_state = .{ .kind = hub.run_kind };
    if (comptime @hasDecl(D, "systf_calls")) inst.systf = &hub.no_vpi_app;
    if (comptime @hasField(D.Instance, "plusargs")) inst.plusargs = hub.plusargs(init);
    if (comptime @hasField(D.Instance, "cwd")) inst.cwd = hub.cwdPath();
    if (comptime @hasField(D.Instance, "analysis_name")) inst.analysis_name = hub.analysis_name;
    if (comptime @hasDecl(D, "setup")) D.setup(Dual, &model);
    if (comptime @hasDecl(D, "setupInstance")) D.setupInstance(&model, &inst);
    if (hub.print_residual) std.debug.print("=== {s} ===\n", .{hub.title});
    var n: usize = 0;
    var state: State = undefined;
    for (0..count) |pi| {
        const p: u32 = @intCast(pi);
        hub.diag_sweep = run_part.sweepPoint(p);
        // §9.5.1.1, as in the fixed-grid runner: every point here is an analysis.
        if (p != 0) if (contract.fileIo(D, &inst)) |f| if (f.new_analysis) |g| g(f.ctx);
        var pm = model;
        const card = if (bench.psweeps.len == 0) &model else &pm;
        if (bench.psweeps.len != 0) {
            var row: spec.Row = .init(&bench, count, p);
            inline for (0..bench.sweeps.len + bench.psweeps.len) |k| {
                const v = row.next().?;
                if (k >= bench.sweeps.len) run_part.setCard(&pm, bench.psweeps[k - bench.sweeps.len].name, v);
            }
            run_part.deriveCard(&pm, null);
        }
        var x: [n_u]f64 = @splat(0.0);
        var forced: [n_u]?f64 = @splat(if (bench.solve_free) null else 0.0);
        if (comptime @hasDecl(D, "u_nodeset")) for (D.u_nodeset, 0..) |nodeset_i, i| {
            if (nodeset_i) |v| x[i] = v;
        };
        state = newState(card, &inst);
        run_part.pointUnknowns(&x, &forced, .init(&bench, count, p));
        runMixed(card, &inst, &x, &forced, &state, &n);
    }
}

// ---- private ----

/// VAMS §7.3.1 Table 7-1: a bit grouping, a net and an `integer` reach the
/// continuous context as an integer, a `real` with no conversion. §7.3.2:
/// "It is an error if these operands return x or z bit values when
/// solved", and a solve is where this is read, so an x or z bit fails the
/// run by name.
fn mixedInput(dig: *sim.State, p: Name) f64 {
    var tmp: std.heap.ArenaAllocator = .init(std.heap.page_allocator);
    defer tmp.deinit();
    const v = sim.eval.read(dig, tmp.allocator(), p.slot) catch |e| mixedFail(dig, e);
    if (p.real) return @bitCast(v.values()[0]);
    const i = v.asInt() orelse {
        std.debug.print("{s}: FAIL §7.3.2: the discrete input `{s}` holds an x or z bit when the analog block reads it\n", .{ hub.title, p.path });
        std.process.exit(1);
    };
    return @floatFromInt(i);
}

/// VAMS §7.3.1 word `k` (bits 32k to 32k + 31) of a `reg` input wider than
/// 32 bits, exact at any width (the old runner's `mixedWord`); an x or z
/// bit anywhere fails the run as `mixedInput` does.
fn mixedWord(dig: *sim.State, p: Name, k: u32) i64 {
    var tmp: std.heap.ArenaAllocator = .init(std.heap.page_allocator);
    defer tmp.deinit();
    const v = sim.eval.read(dig, tmp.allocator(), p.slot) catch |e| mixedFail(dig, e);
    for (v.unknowns()) |u| if (u != 0) {
        std.debug.print("{s}: FAIL §7.3.2: the discrete input `{s}` holds an x or z bit when the analog block reads it\n", .{ hub.title, p.path });
        std.process.exit(1);
    };
    const words = v.values();
    const w64: u64 = if (k / 2 < words.len) words[k / 2] else 0;
    return @intCast((w64 >> @intCast(32 * (k % 2))) & 0xffff_ffff);
}

/// The `Model` field of word `k` of wide `reg` input `path`.
fn wordField(comptime path: []const u8, comptime k: u32) []const u8 {
    return fieldName(std.fmt.comptimePrint("{s}__w{d}", .{ path, k }));
}

/// VAMS §7.3.2 a four-state read: the value plane as an integer (its bits
/// where an x or z bit leaves no integer) and the unknown plane, as the old
/// runner's `xz` ports read them.
fn mixedPlanes(dig: *sim.State, p: Name) struct { v: i64, x: i64 } {
    var tmp: std.heap.ArenaAllocator = .init(std.heap.page_allocator);
    defer tmp.deinit();
    const w = sim.eval.read(dig, tmp.allocator(), p.slot) catch |e| mixedFail(dig, e);
    return .{ .v = w.asInt() orelse @bitCast(w.values()[0]), .x = @bitCast(w.unknowns()[0]) };
}

/// The potential of terminal `n1` (minus `n2`) in `x`.
fn potential(x: *const [n_u]f64, n1: []const u8, n2: ?[]const u8) f64 {
    return terminal(x, n1) - if (n2) |m| terminal(x, m) else 0.0;
}

/// Probe terminal `name`'s potential: its unknowns as codegen resolved
/// them (`Digital.probes`), which name every terminal the program probes.
fn terminal(x: *const [n_u]f64, name: []const u8) f64 {
    const p = probes.get(name) orelse unreachable; // codegen.bench.digital resolves every probe terminal
    const hi = if (p.hi) |i| x[i] else 0.0;
    return hi - if (p.lo) |i| x[i] else 0.0;
}

fn setField(model: *D.Model, comptime field: []const u8, v: anytype) void {
    @field(model, field) = std.math.lossyCast(@TypeOf(@field(model, field)), v);
}

/// The digital half stopped: its run-time error, then the run's own.
fn mixedFail(dig: *const sim.State, e: anyerror) noreturn {
    if (dig.failure) |f| std.debug.print("{s}\n", .{f.text});
    std.debug.print("FAIL {s}: the digital half did not run: {t}\n", .{ hub.title, e });
    std.process.exit(1);
}

/// One analysis: the digital half afresh from the embedded program, the
/// inputs watched, and `std_sim.mixed.run` owning the global time.
fn runMixed(model: *D.Model, inst: *D.Instance, x: *[n_u]f64, forced: *[n_u]?f64, state: *State, n: *usize) void {
    var arena_state = std.heap.ArenaAllocator.init(std.heap.page_allocator);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    const p = sim.serial.load(arena, digital.program) catch |e| {
        std.debug.print("FAIL {s}: the digital half does not load: {t}\n", .{ hub.title, e });
        std.process.exit(1);
    };
    var dout = std.Io.Writer.Allocating.init(arena);
    var dig = sim.State.init(arena, &p, &dout.writer) catch |e| {
        std.debug.print("FAIL {s}: the digital half did not start: {t}\n", .{ hub.title, e });
        std.process.exit(1);
    };
    // VAMS §9.5.1.2: one descriptor table per simulation, the instance's,
    // as the old runner's mixed tail installs it (`dig.tasks.file_io`); a
    // device with none (no §9.5 call in its analog half) leaves the
    // digital half its own table, beside the runner's cwd.
    dig.io = std.Io.Threaded.global_single_threaded.io();
    if (contract.fileIo(D, inst)) |f| dig.file_io = f;
    var a: Analog = .{ .model = model, .inst = inst, .x = x, .forced = forced, .state = state, .dout = &dout, .n = n, .dig = &dig };
    // §6.3.4 a parameter folded into a constant keeps its elaborated value:
    // a card that moves one would run the digital half stale, so refuse it,
    // as `shapeCheck` refuses a card that moves a §3.4 shape parameter.
    inline for (folded_ports) |fp| {
        const card = std.math.lossyCast(f64, @field(model, fieldName(fp.path)));
        const was = sim.eval.read(&dig, arena, fp.slot) catch |e| mixedFail(&dig, e);
        const elaborated: f64 = if (fp.real) @bitCast(was.values()[0]) else @floatFromInt(was.asInt() orelse 0);
        if (card != elaborated) {
            std.debug.print("error: LRM 6.3.4: the model card sets parameter `{s}` to {d}, but the digital half folded it into a constant (a range, a width) at {d}; this point is refused\n", .{ fp.path, card, elaborated });
            std.process.exit(1);
        }
    }
    // §6.3.4 this point's card, as the device derived it, before any digital
    // process reads a parameter (an analog event's `delta`, `threshold`).
    inline for (param_ports) |pp| sim.analog.a2dWrite(&dig, pp.slot, std.math.lossyCast(f64, @field(model, fieldName(pp.path))), false) catch |e| mixedFail(&dig, e);
    // §7.3.6.3 a free variable is an analog primary like a probe: read at
    // the promoted digital time, so the analog steps to each digital event.
    if (has_free_reads) dig.analog.has_probes = true;
    // §8.4.3.2: an unguarded read makes the block implicitly sensitive.
    inline for (input_ports) |port| sim.analog.watchAnalog(&dig, port.slot) catch |e| mixedFail(&dig, e);
    // §8.5: each explicit D2A term, reported as its site's bit.
    inline for (digital.events, 0..) |ev, k| sim.analog.watchEvent(&dig, ev.slot, ev.edge, k) catch |e| mixedFail(&dig, e);
    // IEEE 1364 §19.8 the digital half's tick: the finest precision of all.
    sim.mixed.run(Analog, &a, &dig, .{ .times = hub.times, .tick = sim.time.secondsAt(1, p.finest) }) catch |e| {
        a.flush();
        mixedFail(&dig, e);
    };
    a.flush();
}
