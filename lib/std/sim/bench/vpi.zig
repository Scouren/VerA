//! The Clause 12 analog host library (`contract.VpiLib`): the device and
//! the fixed solver behind a C table, stepped by a VPI host that owns the
//! time walk (`vpi_rt.Binding`), since §12.31.3 lets an application force or
//! reject a solution time. Shipped, never spliced: the library's root (the
//! compiler's `writeVpiLib`) declares `D` and `vera_bench` and exports
//! `lib`. Only an accepted solve writes history, so a rejected point needs
//! no undo. Every unknown is solved for (§3.6.1) unless a `//! bias` or
//! `//! wave` line pins it; the sweeps are not read. The old library's
//! text (`src/codegen/exe/text/vpi_head.zig.txt`, `vpi_tail.zig.txt`).
//! Cites: VAMS-2023 §3.6.1, §4.6.3, §5.4.1, §5.6, §5.10.3.3, §7.3.3,
//! §12.7-§12.10, §12.22, §12.31.3, §12.32.
//!
//! Contents:
//! - `pub const lib: contract.VpiLib`

const std = @import("std");
const contract = @import("contract");
const hub = @import("../bench.zig");
const Dual = @import("batch.zig").Dual;
const Val = @import("batch.zig").Val;
const State = @import("step.zig").State;
const newState = @import("step.zig").newState;
const stepPost = @import("step.zig").stepPost;
const retryUnsupported = @import("step.zig").retryUnsupported;
const sayPoint = @import("step.zig").sayPoint;
const q_prev = &@import("step.zig").q_prev;
const set = @import("solve.zig").set;
const solve = @import("solve.zig").solve;
const run_part = @import("run.zig");
const gates = @import("gates.zig");
const D = hub.D;
const n_u = hub.n_u;
const bench = hub.cfg.bench;
const HostCall = contract.vpi_lib.HostCall;
const HostOut = contract.vpi_lib.HostOut;

/// The entry points, as the library's root exports them (`vera_vpi_lib`).
pub const lib: contract.VpiLib = .{
    .open = open,
    .solve = solveAt,
    .accept = accept,
    .x = x,
    .n_u = nU,
    .n_rows = nRows,
    .row = row,
    .rows = rows,
    .n_shares = nShares,
    .shares = shares,
    .systf = systf,
    .n_systf = nSystf,
    .systf_outs = systfOuts,
    .ac = ac,
    .breakpoint = breakpoint,
    .node = node,
};

// ---- private ----

var g_model: D.Model = .{};
var g_inst: D.Instance = .{};
var g_x: [n_u]f64 = @splat(0.0);
var g_forced: [n_u]?f64 = @splat(null);
var g_state: State = undefined;
var g_solved: bool = false;

/// §12.32 the host's calls, through C functions: `contract.SystfHost.call`
/// is a Zig-ABI pointer taking slices, which may not cross a shared-library
/// boundary. The library keeps the `SystfHost` the device calls and
/// forwards each call with the host's `ctx` and instance 0, the one this
/// library holds.
var host_call: ?HostCall = null;
var host_out: ?HostOut = null;
var host_ctx: ?*anyopaque = null;
var host_systf: contract.SystfHost = .{ .ctx = undefined, .call = viaHost };

fn viaHost(_: *anyopaque, k: usize, args: []const f64, partials: []f64) f64 {
    return host_call.?(host_ctx, 0, k, args.ptr, args.len, partials.ptr);
}

fn viaHostOut(_: *anyopaque, k: usize, j: usize, args: []const f64, partials: []f64) f64 {
    return host_out.?(host_ctx, 0, k, j, args.ptr, args.len, partials.ptr);
}

const n_systf = if (@hasDecl(D, "systf_calls")) D.systf_calls.len else 0;
const n_rows = if (@hasDecl(D, "vpiContribs")) D.vpi_contrib_access.len else 0;
const n_shares = if (@hasDecl(D, "vpiShares")) D.vpi_share_row.len else 0;

/// The card, the instance and the unknowns of a fresh analysis of kind
/// ordinal `kind` (`contract.AnalysisKind`).
fn open(kind: u8) callconv(.c) void {
    g_model = .{};
    inline for (bench.params) |p| run_part.setCard(&g_model, p.name, p.value);
    run_part.deriveCard(&g_model, bench.temperature_k);
    g_inst = .{};
    hub.run_kind = @fromBackingInt(@intCast(kind));
    hub.sim_state = .{ .kind = hub.run_kind };
    if (comptime @hasDecl(D, "systf_calls")) g_inst.systf = if (host_call != null) &host_systf else &hub.no_vpi_app;
    if (comptime @hasField(D.Instance, "plusargs")) g_inst.plusargs = &.{};
    if (comptime @hasField(D.Instance, "cwd")) g_inst.cwd = hub.cwdPath();
    if (comptime @hasField(D.Instance, "analysis_name")) g_inst.analysis_name = @tagName(hub.sim_state.kind);
    if (comptime @hasDecl(D, "setup")) D.setup(Dual, &g_model);
    if (comptime @hasDecl(D, "setupInstance")) D.setupInstance(&g_model, &g_inst);
    g_x = @splat(0.0);
    g_forced = @splat(null);
    if (comptime @hasDecl(D, "u_nodeset")) for (D.u_nodeset, 0..) |nodeset_i, i| {
        if (nodeset_i) |v| g_x[i] = v;
    };
    inline for (bench.bias) |b| set(&g_x, &g_forced, b.name, b.value);
    g_state = newState(&g_model, &g_inst);
    q_prev.* = @splat(0.0);
    g_solved = false;
}

/// One tentative solve at `t`, `dt` after the last accepted point.
fn solveAt(t: f64, dt: f64, first: bool, last: bool) callconv(.c) bool {
    inline for (bench.waves) |wv| set(&g_x, &g_forced, wv.name, hub.pwl(wv.values, t));
    hub.atPoint(t, dt);
    hub.sim_state.initial_step = first;
    hub.sim_state.final_step = last;
    hub.sim_state.analog_initial = first;
    g_solved = solve(&g_x, &g_forced, &g_model, &g_inst);
    return g_solved;
}

/// §5.6.1.3/§9.4.6: the last solution is final. The model's own §9.4
/// output for it, then the accepted-step bookkeeping every §4.5 operator
/// reads its history from.
fn accept() callconv(.c) void {
    sayPoint(&g_x, &g_model, &g_inst);
    if (stepPost(&g_model, &g_inst, &g_x, &g_state, g_solved)) |r| retryUnsupported(r);
}

fn x() callconv(.c) [*]const f64 {
    return &g_x;
}

fn nU() callconv(.c) usize {
    return n_u;
}

fn nRows() callconv(.c) usize {
    return n_rows;
}

/// Row k's shape: access (0 potential, 1 flow), the terminal unknowns and
/// a potential source's flow unknown, -1 for ground / none.
fn row(k: usize, out: *[4]i32) callconv(.c) void {
    if (comptime n_rows == 0) return;
    out.* = .{ D.vpi_contrib_access[k], D.vpi_contrib_hi[k], D.vpi_contrib_lo[k], D.vpi_contrib_flow_u[k] };
}

/// Every row's (resistive, reactive) value at the current x, 2 per row.
fn rows(out: [*]f64) callconv(.c) void {
    if (comptime n_rows == 0) return;
    for (D.vpiContribs(Dual, &g_x, &g_model, &g_inst, hub.sim_state), 0..) |r, k| {
        out[2 * k] = r[0];
        out[2 * k + 1] = r[1];
    }
}

fn nShares() callconv(.c) usize {
    return n_shares;
}

/// Each instance's share of a shared row, 2 per share.
fn shares(out: [*]f64) callconv(.c) void {
    if (comptime n_shares == 0) return;
    for (D.vpiShares(Dual, &g_x, &g_model, &g_inst, hub.sim_state), 0..) |r, k| {
        out[2 * k] = r[0];
        out[2 * k + 1] = r[1];
    }
}

fn systf(ctx: ?*anyopaque, h: ?HostCall, o: ?HostOut) callconv(.c) void {
    host_ctx = ctx;
    host_call = h;
    host_out = o;
    host_systf.out = if (o != null) viaHostOut else null;
}

fn nSystf() callconv(.c) usize {
    return n_systf;
}

/// `systf_calls[k].outs`: the arguments the device reads back.
fn systfOuts(k: usize) callconv(.c) u64 {
    if (comptime n_systf == 0) unreachable;
    return D.systf_calls[k].outs;
}

/// §5.10.3.3 the device's next timer instant after `t`, or inf.
fn breakpoint(t: f64) callconv(.c) f64 {
    const m: ?f64 = if (comptime @hasDecl(D, "nextBreakpoint")) D.nextBreakpoint(&g_model, t) else null;
    const i: ?f64 = if (comptime @hasDecl(D, "pendingBreakpoint")) D.pendingBreakpoint(&g_inst, t) else null;
    return (if (m != null and i != null) @min(m.?, i.?) else m orelse i) orelse std.math.inf(f64);
}

/// The index into `x` of the unknown named `name`, or -1 (§7.3.3).
fn node(name_ptr: [*]const u8, len: usize) callconv(.c) isize {
    const name = name_ptr[0..len];
    inline for (@typeInfo(D.U).@"enum".field_names, 0..) |f, i| if (std.mem.eql(u8, f, name)) return i;
    return -1;
}

/// §4.6.3/§12.8 the small-signal solution at angular frequency `w` around
/// the last solution, the AC sweep's operating point:
///
///     (G + jw·C + acDyn) X = -B
///
/// G and C the resistive and reactive Jacobians there, evaluated as `.ac`,
/// B the `ac_gens` phasors as the residual carries a contribution. A forced
/// unknown is a DC source, so X is 0 there; a column with no usable pivot
/// is a free direction and reads 0. False when nothing pivots.
fn ac(w: f64, re: [*]f64, im: [*]f64) callconv(.c) bool {
    const C = std.math.Complex(f64);
    const kind = hub.sim_state.kind;
    defer hub.sim_state.kind = kind;
    hub.sim_state.kind = .ac;
    var a: [n_u][n_u]C = undefined;
    var b: [n_u]C = @splat(.init(0.0, 0.0));
    const r = gates.withConst(Dual, D.eval(Dual, &g_x, &g_model, &g_inst, hub.sim_state), &g_model, false);
    for (0..n_u) |i| for (0..n_u) |j| {
        a[i][j] = .init(r[i].d[j], 0.0);
    };
    if (comptime @hasDecl(D, "q")) {
        const qq = gates.withConst(Dual, gates.qRowsOf(Dual, &g_x, &g_model, &g_inst), &g_model, true);
        for (0..n_u) |i| for (0..n_u) |j| {
            a[i][j].im += w * qq[i].d[j];
        };
    }
    if (comptime @hasDecl(D, "ac_dyn_slots")) {
        var dyn: [D.ac_dyn_slots.len]C = undefined;
        D.acDyn(f64, &g_model, &g_inst, &g_x, hub.sim_state, w, &dyn);
        for (D.ac_dyn_slots, dyn) |s, v| a[s / n_u][s % n_u] = a[s / n_u][s % n_u].add(v);
    }
    if (comptime @hasDecl(D, "ac_gens")) {
        const ph = D.acStim(Val, g_x, &g_model, &g_inst, hub.sim_state);
        for (D.ac_gens, ph) |g, p| {
            // §4.6.3 only the stimuli of this analysis.
            if (!contract.acStimActive(g.name, .ac, "")) continue;
            const v = C.init(p.mag * @cos(p.phase), p.mag * @sin(p.phase));
            b[g.row] = b[g.row].sub(v);
            // row == col: a branch to ground, which has no row.
            if (g.col != g.row) b[g.col] = b[g.col].add(v);
        }
    }
    for (0..n_u) |i| if (g_forced[i] != null) {
        a[i] = @splat(.init(0.0, 0.0));
        a[i][i] = .init(1.0, 0.0);
        b[i] = .init(0.0, 0.0);
    };
    // Gaussian elimination with partial pivoting, `luSolve`'s rule for what
    // is usable, relative to the largest entry.
    var big: f64 = 0.0;
    for (a) |ar| for (ar) |e| {
        big = @max(big, e.magnitude());
    };
    const eps = 1e-14 * big;
    var used: [n_u]bool = @splat(false);
    var pivot: [n_u]?usize = @splat(null);
    var any = false;
    for (0..n_u) |k| {
        var best: ?usize = null;
        var best_v: f64 = eps;
        for (0..n_u) |i| if (!used[i] and a[i][k].magnitude() > best_v) {
            best = i;
            best_v = a[i][k].magnitude();
        };
        const p = best orelse continue;
        used[p] = true;
        pivot[k] = p;
        any = true;
        for (0..n_u) |i| if (i != p and a[i][k].magnitude() != 0.0) {
            const f = a[i][k].div(a[p][k]);
            for (0..n_u) |j| a[i][j] = a[i][j].sub(f.mul(a[p][j]));
            b[i] = b[i].sub(f.mul(b[p]));
        };
    }
    for (0..n_u) |k| {
        const v = if (pivot[k]) |p| b[p].div(a[p][k]) else C.init(0.0, 0.0);
        re[k] = v.re;
        im[k] = v.im;
    }
    return any or n_u == 0;
}
