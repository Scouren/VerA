//! The float verdict job (research/airpasses.md T1): `Air.Float.roots`'
//! and the device's bare rows named and located as the user wrote them —
//! `V(hi,lo)`/`I(hi,lo)` at the first `<+` that opened a contribution row,
//! a parameter at its declaration, a probe by its node — so §4.3.2's
//! diagnostics (W0650 above all) read the old prover's words instead of
//! an empty headline (`unit N —  —`). Split out of `backend.zig` once this
//! grew past a backend job: it only names and locates the pass's inputs.
//! Cites: VAMS-2023 §4.3.2, §5.6.1.3 (a contribution is a float unit).
//!
//! Contents:
//! - `pub fn run(comp: *Compilation) !bool`: Verify, Liveness, Setup, Float, in §3.2's order
//! - `pub fn verify(comp: *Compilation) Allocator.Error!?Air.Verify.Violation`
//! - `pub fn instLocs(a: Allocator, comp: *Compilation) Allocator.Error![]const vams.Diag.Loc`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const Air = @import("air");
const InternPool = @import("intern_pool");
const sema = @import("sema");
const Compilation = @import("../Compilation.zig");
const errors = @import("errors.zig");
const Device = Air.Device;

/// The float verdict over `Air.Float.roots` (§11.9), each parameter's
/// ranges its box; a §4.3.2 error stops here.
pub fn run(comp: *Compilation) !bool {
    const an = &comp.analysis.?;
    const a = comp.arena();
    const ip = &comp.zcu.intern_pool;
    // §3.2's order: Verify, then Liveness, then Setup, then Float.
    if (try verify(comp)) |v| Air.Verify.fail(an.air, v);
    comp.liveness = try Air.Liveness.analyze(a, an.air);
    if (std.debug.runtime_safety) if (try comp.liveness.?.verify(a, an.air)) |i| std.debug.panic("Air.Liveness: instruction %{d}'s `used` breaks its definition", .{@backingInt(i)});
    comp.setup = try Air.Setup.dataInvariance(a, an.air, ip, &Air.call_facts.table.values);
    const device = &an.device;
    const roots = try Air.Float.roots(a, &an.air, device);
    assert(roots.len == device.contributions.len);
    const locs = try instLocs(a, comp);

    // VerA's `vera_timepoint` (§2.9): a region that reads a value moving
    // between the Newton iterations of one timepoint is E0531 (the old
    // `prepare.reportTimepoints`).
    for (device.timepoints.items) |region| {
        const v = try Air.Setup.timepoint(comp.gpa, an.air, ip, &Air.call_facts.table.values, region) orelse continue;
        // The old backend refused here, after its codegen line (`backend.codegen`'s).
        if (comp.outputs.status == 0) try comp.outputs.err.print(a, "error: {s}: codegen refused a construct; generated output is not usable\n", .{comp.config.paths[0]});
        comp.outputs.status = 1;
        var d = comp.wip.build(.codegen, .E0531, locs[@backingInt(region)]);
        if (!locs[@backingInt(v)].isNone()) d.label(locs[@backingInt(v)], "this value can change between iterations", .{});
        try d.emit();
    }
    try nameRoots(a, roots, device, ip, locs, an.srcs);
    const params = try paramsOf(a, &an.air, device, ip, locs);
    const probe_names = try a.alloc([]const u8, device.nodes.len);
    for (probe_names, 0..) |*n, k| n.* = Device.nodeName(device, ip, @fromBackingInt(@as(u32, @intCast(k))));

    comp.float = try Air.Float.analyze(comp.gpa, an.air, ip, .{
        .params = params,
        .roots = roots,
        .locs = locs,
        .probe_names = probe_names,
        .unknown_bound = comp.config.unknown_bound,
        .calls = &Air.call_facts.table.values,
        .levels = comp.config.levels,
    });
    // The block and the device agree (diag-text Z3): one W0650 per unit
    // compiled `.strict`, when the warning is on and the model is accepted.
    const f = &comp.float.?;
    const h = f.diag.header();
    // A deduplicated row (two units at one place) or a full table drops one.
    if (comp.wip.enabled(.W0650) and f.error_count == 0 and h.deduped == 0 and h.suppressed == 0) {
        var strict: u32 = 0;
        for (f.verdict.modes) |m| strict += @intFromBool(m == .strict);
        var warned: u32 = 0;
        for (f.diag.messages()) |i| warned += @intFromBool(f.diag.message(i).tag.code == .W0650);
        assert(warned == strict);
    }
    return !comp.wip.failed() and !f.diag.failed();
}

/// Sema's Air checked against `Air.zig`'s invariants: the first one
/// broken, or null when every one holds or the build has no runtime
/// safety (a release build skips the walk). A violation is a Sema bug.
pub fn verify(comp: *Compilation) Allocator.Error!?Air.Verify.Violation {
    if (!std.debug.runtime_safety) return null;
    return Air.Verify.verify(comp.gpa, comp.analysis.?.air, &comp.zcu.intern_pool);
}

/// Where each instruction of the analysis points a diagnostic: the
/// expression Sema lowered it from (`Analysis.srcs`'s alloc/arg rule),
/// `.none` where it has none. In `a`.
pub fn instLocs(a: Allocator, comp: *Compilation) Allocator.Error![]const vams.Diag.Loc {
    const an = &comp.analysis.?;
    const locs = try a.alloc(vams.Diag.Loc, an.srcs.len);
    for (locs, an.srcs) |*l, s| l.* = if (s.src == .none) .none else errors.instLoc(comp.pp.output(), &comp.units.items[@backingInt(s.file)], s.src);
    assert(locs.len == an.srcs.len);
    return locs;
}

// ---- private ----

/// Names and locates each contribution root as the user wrote its first
/// `<+` (`V(hi,lo)`/`I(hi,lo)`, ground spelled `gnd` by `Device.nodeName`):
/// W0650's headline. Asserts every root gets one: a pass input built with
/// no name is the bug class `Air.Float.roots` used to leave (airpasses.md §0).
fn nameRoots(a: Allocator, roots: []Air.Float.Root, device: *const Device, ip: *const InternPool, locs: []const vams.Diag.Loc, srcs: []const sema.Sema.Analysis.Src) Allocator.Error!void {
    assert(roots.len == device.contributions.len);
    const access = device.contributions.items(.access);
    const hi = device.contributions.items(.hi);
    const lo = device.contributions.items(.lo);
    const resist = device.contributions.items(.resist);
    for (roots, 0..) |*r, k| {
        r.name = try std.fmt.allocPrint(a, "{s}({s},{s})", .{
            if (access[k] == .potential) "V" else "I",
            Device.nodeName(device, ip, hi[k]),
            Device.nodeName(device, ip, lo[k]),
        });
        r.loc = locs[@backingInt(resist[k])];
    }
    // Roots one source `<+` wrote (instances of one module) share a site.
    var first: std.AutoHashMapUnmanaged(sema.Sema.Analysis.Src, u32) = .empty;
    for (roots, 0..) |*r, k| {
        const at = srcs[@backingInt(resist[k])];
        if (at.src == .none) continue;
        const got = try first.getOrPut(a, at);
        if (!got.found_existing) got.value_ptr.* = @intCast(k);
        r.site = got.value_ptr.*;
    }
    for (roots) |r| assert(r.name.len != 0);
}

/// Each `device.params` row, named and located at its declaration
/// (`Sema/param.zig`'s `setSrc` calls): one pass over every `arg`
/// instruction maps a row to it, since lowering mints exactly one per row.
fn paramsOf(a: Allocator, air: *const Air, device: *const Device, ip: *const InternPool, locs: []const vams.Diag.Loc) Allocator.Error![]Air.Float.Param {
    const n = device.params.len;
    const arg_of = try a.alloc(u32, n);
    @memset(arg_of, std.math.maxInt(u32));
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    for (tags, datas, 0..) |tag, data, i| {
        if (tag != .arg) continue;
        const k = data.ty_index.index;
        if (k < n) arg_of[k] = @intCast(i);
    }
    const names = device.params.items(.name);
    const params = try a.alloc(Air.Float.Param, n);
    for (params, 0..) |*p, k| {
        assert(arg_of[k] != std.math.maxInt(u32)); // every row gets its `arg`
        p.* = .{
            .ranges = try floatRanges(a, device.paramRanges(@fromBackingInt(@as(u32, @intCast(k))))),
            .name = ip.stringToSlice(names[k]),
            .loc = locs[arg_of[k]],
        };
    }
    assert(params.len == device.params.len);
    return params;
}

/// A parameter's `Device` ranges as `Float` reads them; a bound that does
/// not fold proves nothing.
fn floatRanges(a: Allocator, ranges: []const Device.Range) Allocator.Error![]const Air.Interval.Range {
    var out: std.ArrayList(Air.Interval.Range) = .empty;
    for (ranges) |r| {
        if (r.strings) continue;
        try out.append(a, .{ .kind = if (r.exclude) .exclude else .from, .lo = r.lo, .hi = r.hi, .lo_inclusive = r.lo_closed, .hi_inclusive = r.hi_closed });
    }
    return out.items;
}
