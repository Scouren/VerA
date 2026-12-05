//! §4.5.11 `laplace_*` and §4.5.12 `zi_*` as `ops.zig` keeps them: Sema's
//! cascade (`sema.filter.Cascade`) in, the old device's `<unit>__sec`,
//! `zLaplace`/`zZiEval` and accepted-step rows out, so both compute the
//! same bits with `std_kernels.filter`'s kernels. Each site owns
//! `op<k>__sec`, its sections from the elements' values (a literal element
//! written as the literal, so a section of literals folds as the old one
//! did), and `Instance` fields: the direct-form histories (`op<k>__u`,
//! `__y`, `NS * D` each), §4.5.14's latched elements (`__k`), and a
//! `zi_*`'s clock (`__nk`, `__out`, and with τ or t0 `__from`, `__ts`).
//! `core` records the input, each element and a `zi_*`'s T, τ and t0 as
//! the site's controls; `updateState` advances the histories from them.
//! Cites: VAMS-2023 §4.5.11, §4.5.12 (T, τ, t0), §4.5.14 (a dynamic
//! coefficient), §9.17.2 (the step bound at T).
//!
//! Contents:
//! - `pub const Cascade = sema.filter.Cascade`
//! - `pub fn plan(dg: *const DeclGen, args: []const Air.Inst.Ref) ?Cascade`
//! - `pub fn controls(c: Cascade, z: bool) usize`
//! - `pub fn fields(dg: *DeclGen, k: usize, c: Cascade, z: bool, out: *std.ArrayList(ops.Field)) DeclGen.Error!void`
//! - `pub fn genSec(dg: *DeclGen, w: *std.Io.Writer, k: usize, c: Cascade, z: bool) DeclGen.Error!void`
//! - `pub fn genEval(f: *Function, k: usize, c: ?Cascade, z: bool, args: []const Air.Inst.Ref, m: Liveness.Mask) DeclGen.Error!void`
//! - `pub fn genAccept(dg: *DeclGen, w: *std.Io.Writer, k: usize, c: Cascade, z: bool) DeclGen.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Air = @import("air");
const sema_filter = @import("sema").filter;
const DeclGen = @import("../DeclGen.zig");
const Function = @import("../Function.zig");
const Liveness = @import("../Liveness.zig");
const ops = @import("../ops.zig");
const Ref = Air.Inst.Ref;
const Error = DeclGen.Error;

/// A site's sections, as Sema planned them.
pub const Cascade = sema_filter.Cascade;

/// The cascade of a filter call, or null for one Sema refused.
pub fn plan(dg: *const DeclGen, args: []const Ref) ?Cascade {
    const c = sema_filter.decode(dg.ip, args) orelse return null;
    assert(c.ns >= 1 and c.ns <= sema_filter.sections_max);
    assert(c.elems.len >= 1);
    return c;
}

/// The f64 controls a site records: each element, then a `zi_*`'s T, τ
/// and t0.
pub fn controls(c: Cascade, z: bool) usize {
    assert(c.elems.len == c.sampled.len);
    return c.elems.len + if (z) @as(usize, 3) else 0;
}

/// Site `k`'s `Instance` fields.
pub fn fields(dg: *DeclGen, k: usize, c: Cascade, z: bool, out: *std.ArrayList(ops.Field)) Error!void {
    const a = dg.arena;
    const before = out.items.len;
    const hist = try std.fmt.allocPrint(a, "[{d}]f64", .{c.ns * c.deg});
    // §4.5.11/§4.5.12 `deg` past inputs and outputs per section, newest first.
    try out.append(a, .{ .name = try std.fmt.allocPrint(a, "op{d}__u", .{k}), .ty = hist, .default = "@splat(0.0)" });
    try out.append(a, .{ .name = try std.fmt.allocPrint(a, "op{d}__y", .{k}), .ty = hist, .default = "@splat(0.0)" });
    // §4.5.14 the moving elements, latched at the start of the analysis.
    if (anySampled(dg, c)) try out.append(a, .{ .name = try std.fmt.allocPrint(a, "op{d}__k", .{k}), .ty = try std.fmt.allocPrint(a, "[{d}]f64", .{c.elems.len}), .default = "@splat(0.0)" });
    if (z) {
        // §4.5.12 the clock as a count of samples taken (`zZiDue`), and the
        // held output.
        try out.append(a, .{ .name = try std.fmt.allocPrint(a, "op{d}__nk", .{k}) });
        try out.append(a, .{ .name = try std.fmt.allocPrint(a, "op{d}__out", .{k}) });
        // τ/t0: where the running transition starts from, and when.
        if (c.has_ramp) {
            try out.append(a, .{ .name = try std.fmt.allocPrint(a, "op{d}__from", .{k}) });
            try out.append(a, .{ .name = try std.fmt.allocPrint(a, "op{d}__ts", .{k}), .default = "-std.math.inf(f64)" });
        }
    }
    assert(out.items.len >= before + 2);
}

/// `op<k>__sec`: the cascade's sections from its elements' values `e`,
/// each formula the old `__sec`'s text (`cg_filters.constRoots`), a
/// literal element written as the literal.
pub fn genSec(dg: *DeclGen, w: *std.Io.Writer, k: usize, c: Cascade, z: bool) Error!void {
    const ip = dg.ip;
    var body: std.Io.Writer.Allocating = .init(dg.arena);
    const b = &body.writer;
    var reads = false;
    for (0..c.lets.len / 2) |l| {
        const let = c.let(ip, l);
        try dg.print(b, "    const zr{d} = K.filter.zRootSecs({d}, {}, .{{ ", .{ l, let.m, z });
        for (0..2 * let.m) |j| {
            if (j != 0) try dg.print(b, ", ", .{});
            reads = try elem(dg, b, c, let.start + j) or reads;
        }
        try dg.print(b, " }});\n", .{});
    }
    try dg.print(b, "    return .{{\n", .{});
    for (0..c.ns) |i| {
        try dg.print(b, "        .{{ ", .{});
        for ([2]bool{ false, true }) |den| {
            if (den) try dg.print(b, ", ", .{});
            try dg.print(b, ".{{ ", .{});
            const x = c.section(ip, i, den);
            var n: usize = 0;
            switch (x.form) {
                .one => {
                    try dg.print(b, "1.0", .{});
                    n = 1;
                },
                .poly => {
                    const len = intOf(dg, x.b);
                    for (0..len) |j| {
                        if (j != 0) try dg.print(b, ", ", .{});
                        reads = try elem(dg, b, c, x.a + j) or reads;
                    }
                    n = len;
                },
                // §4.5.11.1 a root at zero "is implemented as s"; §4.5.12's
                // causal dual is z⁻¹.
                .s_term => {
                    try dg.print(b, "0.0, 1.0", .{});
                    n = 2;
                },
                // §4.5.11 (1 − s/ρ), §4.5.12 (1 − z⁻¹ρ).
                .real_root => {
                    try dg.print(b, "1.0, ", .{});
                    try dg.print(b, "{s}", .{if (z) "-(" else "-1.0 / ("});
                    reads = try elem(dg, b, c, x.a) or reads;
                    try dg.print(b, ")", .{});
                    n = 2;
                },
                // (1 − s/ρ)(1 − s/ρ*) = 1 − 2a/(a²+b²)·s + 1/(a²+b²)·s²;
                // (1 − z⁻¹ρ)(1 − z⁻¹ρ*) = 1 − 2a·z⁻¹ + (a²+b²)·z⁻².
                .pair => {
                    var mag: std.Io.Writer.Allocating = .init(dg.arena);
                    try dg.print(&mag.writer, "((", .{});
                    reads = try elem(dg, &mag.writer, c, x.a) or reads;
                    try dg.print(&mag.writer, ") * (", .{});
                    _ = try elem(dg, &mag.writer, c, x.a);
                    try dg.print(&mag.writer, ") + {f})", .{Function.Real{ .x = realOf(dg, x.b) }});
                    try dg.print(b, "1.0, -2.0 * (", .{});
                    _ = try elem(dg, b, c, x.a);
                    if (z) try dg.print(b, "), {s}", .{mag.written()}) else try dg.print(b, ") / {0s}, 1.0 / {0s}", .{mag.written()});
                    n = 3;
                },
                .roots => {
                    const s = intOf(dg, x.b);
                    try dg.print(b, "zr{0d}[{1d}][0], zr{0d}[{1d}][1], zr{0d}[{1d}][2]", .{ x.a, s });
                    n = 3;
                },
            }
            // `deg` is the widest section's degree.
            assert(n >= 1 and n <= c.deg + 1);
            for (n..c.deg + 1) |_| try dg.print(b, ", 0.0", .{});
            try dg.print(b, " }}", .{});
        }
        try dg.print(b, " }},\n", .{});
    }
    try dg.print(b, "    }};\n", .{});
    try dg.print(w, "\n/// §4.5.{s} site {d}'s cascade: H = ∏ [i][0]({s}) / [i][1]({s}), coefficients\n/// ascending, from its elements' values.\nfn op{d}__sec({s}: [{d}]f64) [{d}][2][{d}]f64 {{\n{s}}}\n", .{
        if (z) "12" else "11", k,
        if (z) "z⁻¹" else "s",
        if (z) "z⁻¹" else "s",
        k,                     if (reads) "e" else "_",
        c.elems.len,           c.ns,
        c.deg + 1,             body.written(),
    });
}

/// Writes filter site `k`'s value after `ops.gen` opened its block: in
/// `core` the input and controls recorded, then the kernel over
/// `op<k>__sec`; in `say` the kernel alone.
pub fn genEval(f: *Function, k: usize, c_opt: ?Cascade, z: bool, args: []const Ref, m: Liveness.Mask) Error!void {
    const dg = f.dg;
    // §4.5.11/§4.5.12 a rule the call breaks is E0540 at the call (the old
    // `call_operator.zig`); a shape Sema let through is not spelled yet.
    const c = c_opt orelse if (sema_filter.refusal(dg.ip, args)) |why| {
        // Every call that breaks a rule is reported, in site order (the old
        // device's one E0540 per call): the first is the refusal.
        var all: std.ArrayList(@typeInfo(@FieldType(DeclGen, "failure_also")).pointer.child) = .empty;
        for (dg.op_sites) |site| {
            if (site.filter != null or (site.kind != .laplace and site.kind != .zi)) continue;
            const x = dg.air.extraData(Air.Call, dg.air.instructions.items(.data)[@backingInt(site.call)].ty_pl.payload);
            const site_args: []const Ref = @ptrCast(dg.air.extra[x.end..][0..x.data.args_len]);
            const text = sema_filter.refusal(dg.ip, site_args) orelse continue;
            try all.append(dg.arena, .{ .inst = site.call, .msg = text });
        }
        if (all.items.len == 0) return dg.failCode(.E0540, dg.op_sites[k].call, "{s}", .{why});
        dg.failure_also = all.items[1..];
        return dg.failCode(.E0540, all.items[0].inst, "{s}", .{all.items[0].msg});
    } else return dg.fail("a malformed filter call", .{});
    const core = f.phase == .core;
    assert(controls(c, z) >= c.elems.len);
    if (core) {
        try f.print(" o{d} = F.zTo(S, 0x{f}, ", .{ k, m });
        try f.real(c.x);
        try f.print(");", .{});
        for (0..controls(c, z)) |j| {
            try f.print(" o{d}c{d} = ", .{ k, j });
            try live(f, c, j);
            try f.print(";", .{});
        }
    }
    // §4.5.14 a moving element is its value at the static point, the
    // start of the analysis, and `updateState`'s latch after it.
    try f.print(" const zs = op{d}__sec(.{{ ", .{k});
    for (0..c.elems.len) |j| {
        if (j != 0) try f.print(", ", .{});
        const sampled = c.isSampled(dg.ip, j);
        if (sampled) try f.print("if (sim.dt > 0.0) inst.op{d}__k[{d}] else ", .{ k, j });
        if (core) try f.print("o{d}c{d}", .{ k, j }) else try live(f, c, j);
    }
    try f.print(" }});", .{});
    try f.print(" break :op{d} F.zLu(S, 0x{f}, if (comptime @hasDecl(S.Of(0), \"acMul\")) ", .{ k, m });
    if (z) {
        try f.print("K.ac.zAcZi(F.zL(S, 0x{f}), {d}, {d}, ", .{ m, c.ns, c.deg });
        try input(f, c, m);
        try f.print(", zs, ", .{});
        try zcontrol(f, c, k, 0);
        try f.print(")", .{});
    } else {
        try f.print("K.ac.zAcLaplace(F.zL(S, 0x{f}), {d}, {d}, ", .{ m, c.ns, c.deg });
        try input(f, c, m);
        try f.print(", zs, K.filter.zLaplaceH0({d}, {d}, zs))", .{ c.ns, c.deg });
    }
    try f.print(" else K.ac.zSs(F.zL(S, 0x{f}), sim.kind, ", .{m});
    if (!z) {
        // §4.5.11 the cascade is linear in the current input: its
        // Jacobian `b0/a0` is exact.
        try f.print("K.filter.zLaplace(F.zL(S, 0x{f}), {d}, {d}, ", .{ m, c.ns, c.deg });
        try input(f, c, m);
        try f.print(", zs, sim.dt, &inst.op{0d}__u, &inst.op{0d}__y))); }}", .{k});
        return;
    }
    // §4.5.12 "samples every T seconds and exhibits no delay": the held
    // output between samples, that sample's output at an instant.
    try f.print("K.filter.{s}(F.zL(S, 0x{f}), {d}, {d}, ", .{ if (c.has_ramp) "zZiEvalRamp" else "zZiEval", m, c.ns, c.deg });
    try input(f, c, m);
    try f.print(", zs, sim.dt, inst.op{0d}__out, ", .{k});
    if (c.has_ramp) try f.print("inst.op{0d}__from, inst.op{0d}__ts, ", .{k});
    try f.print("sim.t, inst.op{d}__nk, ", .{k});
    try zcontrol(f, c, k, 0);
    if (c.has_ramp) {
        try f.print(", ", .{});
        try zcontrol(f, c, k, 2);
        try f.print(", ", .{});
        try zcontrol(f, c, k, 1);
    }
    try f.print(", &inst.op{0d}__u, &inst.op{0d}__y))); }}", .{k});
}

/// Site `k`'s accepted step, reading `core`'s `m` (the old `accept.zig`
/// rows): §4.5.14 the latch at the static point, then §4.5.11 the cascade
/// advanced on the accepted input, or §4.5.12 the samples the step reached
/// taken and the step bounded at T (and τ).
pub fn genAccept(dg: *DeclGen, w: *std.Io.Writer, k: usize, c: Cascade, z: bool) Error!void {
    const ip = dg.ip;
    const ne = c.elems.len;
    // §4.5.12 runs on the analysis' own step, §4.5.11 on the accepted one.
    const dt = if (z) "sim.dt" else "dt";
    try dg.print(w, "    {{\n", .{});
    if (anySampled(dg, c)) {
        try dg.print(w, "        if (!({s} > 0.0)) {{", .{dt});
        for (0..ne) |j| if (c.isSampled(ip, j)) try dg.print(w, " inst.op{0d}__k[{1d}] = m.o{0d}c{1d};", .{ k, j });
        try dg.print(w, " }}\n", .{});
    }
    try dg.print(w, "        const zs = op{d}__sec(.{{ ", .{k});
    for (0..ne) |j| {
        if (j != 0) try dg.print(w, ", ", .{});
        if (c.isSampled(ip, j)) try dg.print(w, "inst.op{d}__k[{d}]", .{ k, j }) else try dg.print(w, "m.o{d}c{d}", .{ k, j });
    }
    try dg.print(w, " }});\n        const in = m.o{d}.val();\n", .{k});
    if (!z) {
        try dg.print(w, "        K.filter.zLaplaceStep({d}, {d}, in, zs, dt, &inst.op{d}__u, &inst.op{d}__y);\n    }}\n", .{ c.ns, c.deg, k, k });
        return;
    }
    try dg.print(w, "        const period = m.o{d}c{d};\n", .{ k, ne });
    if (c.has_ramp) {
        // §4.5.12 τ/t0: the samples fall on t0 + k·T, each the start of a
        // τ-long transition from where the last had reached (`zZiRamp`);
        // before a positive t0 the output holds H(1)·in.
        try dg.print(w,
            \\        const zi_t0: f64 = m.o{0d}c{3d};
            \\        const zi_tau: f64 = m.o{0d}c{4d};
            \\        if (!(sim.dt > 0.0) and inst.op{0d}__nk == 0.0 and zi_t0 > 0.0) {{
            \\            inst.op{0d}__out = in * K.filter.zZiGain({1d}, {2d}, zs);
            \\            inst.op{0d}__from = inst.op{0d}__out;
            \\        }}
            \\        var zi_k = K.filter.zZiDue(sim.t - zi_t0, inst.op{0d}__nk, period);
            \\        if (zi_k > 0) {{
            \\            const zi_ts = zi_t0 + (inst.op{0d}__nk + @as(f64, @floatFromInt(zi_k)) - 1.0) * period;
            \\            inst.op{0d}__from = K.filter.zZiRamp(inst.op{0d}__from, inst.op{0d}__out, inst.op{0d}__ts, zi_tau, zi_ts);
            \\            inst.op{0d}__ts = zi_ts;
            \\            inst.op{0d}__nk += @as(f64, @floatFromInt(zi_k));
            \\            while (zi_k > 0) : (zi_k -= 1)
            \\                inst.op{0d}__out = K.filter.zZiStep({1d}, {2d}, in, zs, &inst.op{0d}__u, &inst.op{0d}__y);
            \\        }}
            \\        inst.bound_step = @min(inst.bound_step, period);
            \\        if (zi_tau > 0.0) inst.bound_step = @min(inst.bound_step, zi_tau);
            \\    }}
            \\
        , .{ k, c.ns, c.deg, ne + 2, ne + 1 });
        return;
    }
    // §4.5.12 "T specifies the sampling period": a step that crosses k
    // instants of the k·T grid runs the recurrence k times (`zZiDue`, the
    // count `core` takes too).
    try dg.print(w,
        \\        var zi_k = K.filter.zZiDue(sim.t, inst.op{0d}__nk, period);
        \\        if (zi_k > 0) {{
        \\            inst.op{0d}__nk += @as(f64, @floatFromInt(zi_k));
        \\            while (zi_k > 0) : (zi_k -= 1)
        \\                inst.op{0d}__out = K.filter.zZiStep({1d}, {2d}, in, zs, &inst.op{0d}__u, &inst.op{0d}__y);
        \\        }}
        \\        inst.bound_step = @min(inst.bound_step, period);
        \\    }}
        \\
    , .{ k, c.ns, c.deg });
}

// ---- private ----

/// Whether some element is latched (§4.5.14).
fn anySampled(dg: *const DeclGen, c: Cascade) bool {
    for (0..c.elems.len) |j| if (c.isSampled(dg.ip, j)) return true;
    return false;
}

/// Writes element `j` in `op<k>__sec`: a literal as the literal (so a
/// formula of literals folds at compile time, as the old `__sec`'s did),
/// else `e[j]`. Returns whether it read `e`.
fn elem(dg: *DeclGen, w: *std.Io.Writer, c: Cascade, j: usize) Error!bool {
    assert(j < c.elems.len);
    const r = c.elems[j];
    if (r.toInterned()) |i| switch (dg.ip.indexToKey(i)) {
        .float => |x| {
            try dg.print(w, "{f}", .{Function.Real{ .x = x }});
            return false;
        },
        .int => |n| {
            try dg.print(w, "{d}.0", .{n.storage.small});
            return false;
        },
        else => {}, // else: no literal number: read through `e`
    };
    try dg.print(w, "e[{d}]", .{j});
    return true;
}

/// Writes control `j`'s live value as an f64: element `j`, or past the
/// elements a `zi_*`'s T, τ, t0.
fn live(f: *Function, c: Cascade, j: usize) Error!void {
    if (j < c.elems.len) return ops.value(f, c.elems, j, "0.0");
    const extra = [3]Ref{ c.period, c.tau, c.t0 };
    return ops.value(f, &extra, j - c.elems.len, "0.0");
}

/// Writes a `zi_*`'s T (0), τ (1) or t0 (2) in the current body.
fn zcontrol(f: *Function, c: Cascade, k: usize, which: usize) Error!void {
    assert(which < 3);
    if (f.phase == .core) return f.print("o{d}c{d}", .{ k, c.elems.len + which });
    return live(f, c, c.elems.len + which);
}

/// The site's input, at the call's mask.
fn input(f: *Function, c: Cascade, m: Liveness.Mask) Error!void {
    try f.print("F.zLw(S, 0x{f}, ", .{m});
    try f.real(c.x);
    try f.print(")", .{});
}

fn intOf(dg: *const DeclGen, r: Ref) u32 {
    return switch (dg.ip.indexToKey(r.toInterned().?)) {
        .int => |n| @intCast(n.storage.small),
        else => unreachable, // else: Sema interns a section's count as an int
    };
}

fn realOf(dg: *const DeclGen, r: Ref) f64 {
    return switch (dg.ip.indexToKey(r.toInterned().?)) {
        .float => |x| x,
        else => unreachable, // Sema interns a pair's b² as a real
    };
}
