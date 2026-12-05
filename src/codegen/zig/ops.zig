//! §4.5 the stateful analog operators as the device's state: each call
//! site of `transition`, `slew`, a held `idt`, `idtmod`, `last_crossing`, `absdelay`
//! (`ops/delay.zig`: its ring), a §4.5.11/§4.5.12 filter (`ops/filter.zig`:
//! its cascade) or a §5.10.3 event `cross`, `above`, `timer`
//! (`ops/events.zig`) owns
//! `Instance` fields (`op<k>__<slot>`, the old `op_zig.zig` rows), `core`
//! evaluates it from them and returns its
//! input and control values (`o<k>`, `o<k>c<j>`), and `updateState` advances
//! the fields from those at an accepted point, `dt` after the last one
//! (`t_prev__`). `state.zig` keeps the fields across `stateCtl`. The
//! operator kernels are `std_kernels.ops`'s, called as the old device
//! called them (`call_operator.zig`, `accept.zig`), so both compute the
//! same bits.
//! Cites: VAMS-2023 §4.5 (an operator's output is a function of its input
//! and its internal state), §4.5.4 (idt's assert), §4.5.5 (idtmod), §4.5.8 (transition), §4.5.9
//! (slew), §4.5.10 (last_crossing), §5.10.3.1 (its direction), §10.3
//! (`default_transition`, which Air does not carry yet: 0), §5.10.3 (the
//! monitored events).
//!
//! Contents:
//! - `pub const Kind = enum { transition, slew, idt_hold, idtmod, last_crossing, absdelay, laplace, zi, cross, above, timer }`, `pub const Site = struct { call, kind, delay, filter }`
//! - `pub const Field = struct { name, ty, default }`
//! - `pub fn plan(dg: *DeclGen) DeclGen.Error!void`
//! - `pub fn fields(dg: *const DeclGen) DeclGen.Error![]const Field`
//! - `pub fn genCoreFields`, `pub fn genDecls`, `pub fn genReturn`: `core`'s side
//! - `pub fn gen(f: *Function, inst: Air.Inst.Index, kind: Kind, args: []const Air.Inst.Ref) DeclGen.Error!void`
//! - `pub fn genAccept(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genInstance`, `pub fn genState`, `pub fn genCommit`, `pub fn genRevertPre`, `pub fn genRevertPost`: what `state.zig` adds past the fields
//! - `pub fn genBreakpoints(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`: the timers' host hooks, `delays`, the filters' `op<k>__sec`
//! - `pub fn value(f: *Function, args: []const Air.Inst.Ref, i: usize, dflt: []const u8) DeclGen.Error!void`
//! - `pub fn siteArgs(dg: *const DeclGen, inst: Air.Inst.Index) []const Air.Inst.Ref`

const std = @import("std");
const assert = std.debug.assert;
const Air = @import("air");
const SysFn = @import("vams").SysFn;
const DeclGen = @import("DeclGen.zig");
const Function = @import("Function.zig");
const delay = @import("ops/delay.zig");
const events = @import("ops/events.zig");
const filter = @import("ops/filter.zig");
const Ref = Air.Inst.Ref;
const Error = DeclGen.Error;

/// The operators this file spells; `laplace` and `zi` are `filter.zig`'s,
/// the last three `events.zig`'s.
pub const Kind = enum { transition, slew, idt_hold, idtmod, last_crossing, absdelay, laplace, zi, cross, above, timer };

/// One operator call site, in `Air` order: its index is `k` in its names.
/// A filter's `filter` is null when Sema refused the call.
pub const Site = struct { call: Air.Inst.Index, kind: Kind, delay: delay.Delay = .{}, filter: ?filter.Cascade = null };

/// One `f64` `Instance` field the operators own, and its default.
pub const Field = struct { name: []const u8, ty: []const u8 = "f64", default: []const u8 = "0.0" };

/// One field an operator owns: `op<k>__<name>`, at `default`.
const Slot = struct { name: []const u8, default: []const u8 = "0.0" };

/// Fills `dg.op_sites`: every call of an operator `Kind` names.
pub fn plan(dg: *DeclGen) Error!void {
    var sites: std.ArrayList(Site) = .empty;
    const air = dg.air;
    for (air.instructions.items(.tag), air.instructions.items(.data), 0..) |tag, data, i| {
        if (tag != .call) continue;
        const callee = air.extraData(Air.Call, data.ty_pl.payload).data.callee;
        if (callee > std.math.maxInt(@typeInfo(SysFn.Tag).@"enum".tag_type)) continue;
        const kind: Kind = switch (@as(SysFn.Tag, @fromBackingInt(@intCast(callee)))) {
            .transition => .transition,
            .slew => .slew,
            .@"idt$hold" => .idt_hold,
            .idtmod => .idtmod,
            .last_crossing => .last_crossing,
            .absdelay => .absdelay,
            .laplace_zd, .laplace_zp, .laplace_nd, .laplace_np => .laplace,
            .zi_zd, .zi_zp, .zi_nd, .zi_np => .zi,
            .cross => .cross,
            .above => .above,
            .timer => .timer,
            else => continue, // else: not an operator this file spells
        };
        const x = air.extraData(Air.Call, data.ty_pl.payload);
        const args: []const Ref = @ptrCast(air.extra[x.end..][0..x.data.args_len]);
        try sites.append(dg.arena, .{
            .call = @fromBackingInt(@intCast(i)),
            .kind = kind,
            .delay = if (kind == .absdelay) delay.plan(dg, args) else .{},
            .filter = if (kind == .laplace or kind == .zi) filter.plan(dg, args) else null,
        });
    }
    dg.op_sites = sites.items;
    assert(dg.op_sites.len <= air.instructions.len);
}

/// Every operator field, then `t_prev__` (the last accepted time) when
/// there is one: what `Instance` declares and `stateCtl` keeps.
pub fn fields(dg: *const DeclGen) Error![]const Field {
    var out: std.ArrayList(Field) = .empty;
    for (dg.op_sites, 0..) |s, k| {
        if (s.kind == .absdelay) try delay.fields(@constCast(dg), k, s.delay, &out);
        if (s.filter) |c| try filter.fields(@constCast(dg), k, c, s.kind == .zi, &out);
        for (slots(s.kind)) |slot| try out.append(dg.arena, .{ .name = try std.fmt.allocPrint(dg.arena, "op{d}__{s}", .{ k, slot.name }), .default = slot.default });
        if (events.of(s.kind)) |e| for (events.fields(e)) |slot| try out.append(dg.arena, .{ .name = try std.fmt.allocPrint(dg.arena, "op{d}__{s}", .{ k, slot.name }), .default = slot.default });
    }
    // §5.10.3.1 where a late `cross` should have fired (`events.located`).
    if (events.anyLocated(dg)) try out.append(dg.arena, .{ .name = "vera_cross_retry__", .default = "std.math.inf(f64)" });
    if (out.items.len != 0) try out.append(dg.arena, .{ .name = "t_prev__", .default = "0.0" });
    assert(out.items.len == 0 or dg.op_sites.len != 0);
    return out.items;
}

/// `Core(S)`'s operator fields: each site's input and control values; then
/// §9.17.2 `$bound_step`'s own running minimum (`genAccept` reads it as
/// `m.bound_step`, independent of any operator), and `$vera_reject_step`'s
/// retry time (`state.genEntries` reads `m.reject_step`).
pub fn genCoreFields(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.op_sites, 0..) |s, k| {
        try dg.print(w, " o{d}: F.zOf(S, 0x{f}),", .{ k, dg.live.mask(@backingInt(s.call)) });
        for (0..controls(s)) |j| try dg.print(w, " o{d}c{d}: f64,", .{ k, j });
        if (events.latest(dg, s.call)) |t| try dg.print(w, " o{0d}s: F.zOf(S, 0x{1f}), o{0d}p: F.zOf(S, 0x{2f}),", .{ k, dg.live.mask(@backingInt(t.start)), dg.live.mask(@backingInt(t.period)) });
    }
    if (dg.device.kernel.bound_step) |a| try dg.print(w, " bound_step: F.zOf(S, 0x{f}),", .{dg.live.mask(@backingInt(a))});
    if (dg.device.kernel.reject_step) |a| try dg.print(w, " reject_step: F.zOf(S, 0x{f}),", .{dg.live.mask(@backingInt(a))});
}

/// `core`'s locals the sites write, before the body.
pub fn genDecls(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.op_sites, 0..) |s, k| {
        const m = dg.live.mask(@backingInt(s.call));
        try dg.print(w, "\n    var o{0d}: F.zOf(S, 0x{1f}) = F.zTo(S, 0x{1f}, S.con(0.0)); _ = &o{0d};", .{ k, m });
        for (0..controls(s)) |j| try dg.print(w, "\n    var o{0d}c{1d}: f64 = 0.0; _ = &o{0d}c{1d};", .{ k, j });
    }
}

/// `core`'s `return` entries of the sites, then `$bound_step`'s and
/// `$vera_reject_step`'s slots.
pub fn genReturn(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.op_sites, 0..) |s, k| {
        try dg.print(w, " .o{0d} = o{0d},", .{k});
        for (0..controls(s)) |j| try dg.print(w, " .o{0d}c{1d} = o{0d}c{1d},", .{ k, j });
        if (events.latest(dg, s.call)) |t| {
            try dg.retSlot(w, " .o{0d}s = s{1d},", .{ k, @backingInt(t.start) }, t.start);
            try dg.retSlot(w, " .o{0d}p = s{1d},", .{ k, @backingInt(t.period) }, t.period);
        }
    }
    if (dg.device.kernel.bound_step) |a| try dg.retSlot(w, " .bound_step = s{d},", .{@backingInt(a)}, a);
    if (dg.device.kernel.reject_step) |a| try dg.retSlot(w, " .reject_step = s{d},", .{@backingInt(a)}, a);
}

/// Writes operator call `inst`'s value: in `core` a block that records the
/// input and controls for `updateState`, then the kernel; in `say` the
/// kernel alone.
pub fn gen(f: *Function, inst: Air.Inst.Index, kind: Kind, args: []const Ref) Error!void {
    const dg = f.dg;
    const k = for (dg.op_sites, 0..) |s, k| {
        if (s.call == inst) break k;
    } else unreachable; // `plan` named every operator call
    const m = dg.live.mask(@backingInt(inst));
    const event = events.of(kind);
    f.uses.inst = true;
    // §5.10.3.2 above() and §4.5.4 a held idt() read no analysis state.
    f.uses.sim = f.uses.sim or (kind != .above and kind != .idt_hold);
    const core = f.phase == .core;
    try f.print("op{d}: {{", .{k});
    if (kind == .laplace or kind == .zi) return filter.genEval(f, k, dg.op_sites[k].filter, kind == .zi, args, m);
    // An event's tolerances (and, outside `core`, its controls) are read
    // by `updateState` alone: the operands `Liveness` keeps are named here.
    if (event != null) for (args) |a| if (a.toIndex()) |ai| try f.print(" _ = &v{d};", .{@backingInt(ai)});
    if (core) {
        try f.print(" o{d} = F.zTo(S, 0x{f}, ", .{ k, m });
        // An event's input (a timer's start_time) may be an integer.
        if (event != null) {
            try f.print("S.con(", .{});
            try value(f, args, 0, "0.0");
            try f.print(")", .{});
        } else try f.real(args[0]);
        try f.print(");", .{});
        for (0..controls(dg.op_sites[k])) |j| {
            try f.print(" o{d}c{d} = ", .{ k, j });
            try control(f, kind, args, j);
            try f.print(";", .{});
        }
    }
    if (kind == .absdelay) return delay.genEval(f, k, dg.op_sites[k].delay, args, m);
    if (event) |e| return events.genValue(f, k, e, args);
    try f.print(" break :op{d} F.zLu(S, 0x{f}, K.ops.{s}(F.zL(S, 0x{f}), F.zLw(S, 0x{f}, ", .{
        k, m,
        switch (kind) {
            .transition => "zTransition",
            .slew => "zSlew",
            .idt_hold => "zIdtHold",
            .idtmod => "zIdtmod",
            .last_crossing => "zLastCross",
            .absdelay => unreachable, // `delay.genEval`
            .laplace, .zi => unreachable, // `filter.genEval`
            .cross, .above, .timer => unreachable, // `events.genValue`
        },
        m, m,
    });
    try f.real(args[0]);
    switch (kind) {
        .transition => try f.print("), inst.op{0d}__from, inst.op{0d}__to, inst.op{0d}__t0, sim.t, sim.dt, ", .{k}),
        .slew => try f.print("), inst.op{d}__prev, sim.dt, ", .{k}),
        // §4.5.4 ic while assert is nonzero, else V(s) less the latched offset.
        .idt_hold => try f.print("), inst.op{d}__off, ", .{k}),
        .idtmod => try f.print("), inst.op{d}__acc, sim.dt, ", .{k}),
        .absdelay => unreachable, // `delay.genEval`
        .laplace, .zi => unreachable, // `filter.genEval`
        .cross, .above, .timer => unreachable, // `events.genValue`
        // §4.5.10 a crossing since the last accepted point is the last one;
        // `sim.dt > 0` is the seeding rule `updateState` keeps too.
        .last_crossing => {
            try f.print("), inst.op{0d}__prev, sim.t, sim.dt, inst.op{0d}__t_last, sim.dt > 0.0 and K.ops.zCrossDir(", .{k});
            try control(f, kind, args, 0);
            try f.print(", inst.op{d}__prev, (", .{k});
            try f.real(args[0]);
            return f.print(").val()))); }}", .{});
        },
    }
    // The rates and times the kernel reads; `transition`'s td is the accept's.
    const first: usize = if (kind == .transition) 1 else 0;
    for (first..controls(dg.op_sites[k]), 0..) |j, n| {
        if (n != 0) try f.print(", ", .{});
        if (kind == .slew and j == 1) try f.print("@abs(", .{});
        try control(f, kind, args, j);
        if (kind == .slew and j == 1) try f.print(")", .{});
    }
    try f.print(")); }}", .{});
}

/// `updateState`'s operator steps, reading `core`'s `m` and `dt`; then
/// §9.17.2 `$bound_step`'s own running minimum (T36), composed with any
/// ring's by `@min`, independent of whether the device has an operator.
pub fn genAccept(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    const bound_step = dg.device.kernel.bound_step != null;
    if (dg.op_sites.len == 0 and !bound_step) return;
    // §9.17.2 reset first: a bound last step set must not bind this one.
    if (delays(dg) or bound_step) try dg.print(w, "    inst.bound_step = std.math.inf(f64);\n", .{});
    if (events.anyLocated(dg)) try dg.print(w, "    inst.vera_cross_retry__ = std.math.inf(f64);\n", .{});
    if (dg.op_sites.len != 0) {
        try dg.print(w, "    const dt = sim.t - inst.t_prev__;\n    _ = &dt;\n", .{});
        for (dg.op_sites, 0..) |s, k| switch (s.kind) {
            // §4.5.8 the accepted input arms or readjusts the excursion.
            .transition => try dg.print(w, "    K.ops.zTransStep(m.o{0d}.val(), &inst.op{0d}__from, &inst.op{0d}__to, &inst.op{0d}__t0, sim.t, dt, m.o{0d}c0, m.o{0d}c1, m.o{0d}c2);\n", .{k}),
            // §4.5.9 the output the rates allowed is the next step's origin.
            .slew => try dg.print(w, "    inst.op{0d}__prev = K.ops.zSlew(F.zL(S, 0), F.zL(S, 0).con(m.o{0d}.val()), inst.op{0d}__prev, dt, m.o{0d}c0, @abs(m.o{0d}c1)).val();\n", .{k}),
            // §4.5.5 the accepted integral, wrapped.
            // §4.5.4 "Once assert becomes zero, idt() returns the integral
            // of the argument starting from the last instant where assert
            // was nonzero": latch V(s) - ic at each accepted held point.
            .idt_hold => try dg.print(w, "    if (m.o{0d}c1 != 0.0) inst.op{0d}__off = m.o{0d}.val() - m.o{0d}c0;\n", .{k}),
            .idtmod => try dg.print(w, "    inst.op{0d}__acc = K.ops.zWrap(K.ops.zIdtAcc(m.o{0d}.val(), inst.op{0d}__acc, dt, m.o{0d}c0), m.o{0d}c1, m.o{0d}c2);\n", .{k}),
            // §4.5.10 latch the crossing `eval` answered with (the same
            // operations, so the same bits), then move the history.
            .last_crossing => try dg.print(w,
                \\    if (dt > 0.0 and K.ops.zCrossDir(m.o{0d}c0, inst.op{0d}__prev, m.o{0d}.val())) inst.op{0d}__t_last = (sim.t - sim.dt) + inst.op{0d}__prev / (inst.op{0d}__prev - m.o{0d}.val()) * sim.dt;
                \\    inst.op{0d}__prev = m.o{0d}.val();
                \\
            , .{k}),
            .absdelay => try delay.genAccept(dg, w, k, s.delay),
            .laplace, .zi => try filter.genAccept(dg, w, k, s.filter.?, s.kind == .zi),
            .cross => try events.genAccept(dg, w, k, .cross, events.located(dg, siteArgs(dg, s.call))),
            .above => try events.genAccept(dg, w, k, .above, false),
            .timer => try events.genAccept(dg, w, k, .timer, events.latest(dg, s.call) != null),
        };
    }
    // T36: the device never wrote the `$bound_step()` calls' own running
    // minimum back to `Instance` (only an absdelay ring's `zad_td` did);
    // `m.bound_step` is `core`'s copy of the alloc `kernel.zig`'s
    // `runningMin` already accumulated correctly along the executed CFG.
    if (bound_step) try dg.print(w, "    inst.bound_step = @min(inst.bound_step, m.bound_step.val());\n", .{});
    if (dg.op_sites.len != 0) try dg.print(w, "    inst.t_prev__ = sim.t;\n", .{});
}

/// `Instance`'s fields past `fields`: the rings, and `bound_step` (§9.17.2,
/// the host reads it after an accepted step) when a ring bounds it or the
/// device calls `$bound_step` itself (T36).
pub fn genInstance(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.op_sites, 0..) |s, k| if (s.kind == .absdelay) try delay.genRing(dg, w, k, s.delay);
    if (delays(dg) or dg.device.kernel.bound_step != null) {
        dg.lay(.instance, 8);
        try dg.print(w, "    bound_step: f64 = std.math.inf(f64),\n", .{});
    }
}

/// `State`'s fields past `fields`.
pub fn genState(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.op_sites, 0..) |s, k| if (s.kind == .absdelay) try delay.genState(dg, w, k);
}

/// The timers' host hooks (`events.genBreakpoints`), the delays
/// (`delay.genDelays`), then each filter's
/// sections (`filter.genSec`).
pub fn genBreakpoints(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    try events.genBreakpoints(dg, w);
    try delay.genDelays(dg, w);
    for (dg.op_sites, 0..) |s, k| if (s.filter) |c| try filter.genSec(dg, w, k, c, s.kind == .zi);
}

/// `stateCtl(.commit)`'s lines past the field copies.
pub fn genCommit(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.op_sites, 0..) |s, k| if (s.kind == .absdelay) try delay.genCommit(dg, w, k, s.delay);
}

/// `stateCtl(.revert)`'s lines before the field copies.
pub fn genRevertPre(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.op_sites, 0..) |s, k| if (s.kind == .absdelay) try delay.genRevertPre(dg, w, k);
}

/// `stateCtl(.revert)`'s lines after the field copies.
pub fn genRevertPost(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.op_sites, 0..) |s, k| if (s.kind == .absdelay) try delay.genRevertPost(dg, w, k);
}

/// Writes argument `i` as an `f64`, or `dflt` when the call has none.
pub fn value(f: *Function, args: []const Ref, i: usize, dflt: []const u8) Error!void {
    if (i >= args.len or args[i] == .none) return f.print("{s}", .{dflt});
    if (f.isIntRef(args[i])) {
        try f.print("@as(f64, @floatFromInt(", .{});
        try f.int(args[i]);
        return f.print("))", .{});
    }
    try f.print("(", .{});
    try f.real(args[i]);
    try f.print(").val()", .{});
}

/// The arguments of call `inst`.
pub fn siteArgs(dg: *const DeclGen, inst: Air.Inst.Index) []const Ref {
    const data = dg.air.instructions.items(.data)[@backingInt(inst)];
    const x = dg.air.extraData(Air.Call, data.ty_pl.payload);
    return @ptrCast(dg.air.extra[x.end..][0..x.data.args_len]);
}

// ---- private ----

/// Whether some site bounds the step (§9.17.2): an `absdelay` at td, a
/// `zi_*` at T.
fn delays(dg: *const DeclGen) bool {
    for (dg.op_sites) |s| if (s.kind == .absdelay or s.kind == .zi) return true;
    return false;
}

fn slots(kind: Kind) []const Slot {
    return switch (kind) {
        // §4.5.8 the ramp's origin, destination and start time.
        .transition => &.{ .{ .name = "from" }, .{ .name = "to" }, .{ .name = "t0" } },
        // §4.5.9 the last accepted output.
        .slew => &.{.{ .name = "prev" }},
        // §4.5.5 the accepted integral.
        // §4.5.4 V(s) - ic at the last accepted point where assert was nonzero.
        .idt_hold => &.{.{ .name = "off" }},
        .idtmod => &.{.{ .name = "acc" }},
        // §4.5.10 the last accepted input, and the crossing time (-1: none yet).
        .last_crossing => &.{ .{ .name = "prev" }, .{ .name = "t_last", .default = "-1.0" } },
        // `delay.fields`, `filter.fields`: their shape is the call's.
        .absdelay, .laplace, .zi => &.{},
        // `events.fields`.
        .cross, .above, .timer => &.{},
    };
}

/// The f64 controls a site records: `transition`'s td, rise and fall,
/// `slew`'s positive and negative rates, a held `idt`'s ic and assert,
/// `idtmod`'s ic, modulus and offset,
/// `last_crossing`'s direction, a filter's (`filter.controls`).
fn controls(s: Site) usize {
    return switch (s.kind) {
        .laplace, .zi => if (s.filter) |c| filter.controls(c, s.kind == .zi) else 0,
        .transition, .idtmod => 3,
        .slew, .absdelay, .idt_hold => 2,
        .last_crossing => 1,
        .cross => events.controls(.cross),
        .above => events.controls(.above),
        .timer => events.controls(.timer),
    };
}

/// Writes control `j` of a site as an `f64`, with §4.5.8's and §4.5.9's
/// defaults: td 0; a rise time absent or 0 is the `default_transition`
/// (0 here), a fall time absent or 0 the rise time; a positive slew rate
/// absent is 1e300, a negative one the positive one.
fn control(f: *Function, kind: Kind, args: []const Ref, j: usize) Error!void {
    switch (kind) {
        .transition => switch (j) {
            0 => try value(f, args, 1, "0.0"),
            1 => try value(f, args, 2, "0.0"),
            else => {
                if (args.len <= 3) return value(f, args, 2, "0.0");
                // ponytail: re-evaluates the operands; the old device did too.
                try f.print("(if ((", .{});
                try value(f, args, 3, "0.0");
                try f.print(") != 0.0) (", .{});
                try value(f, args, 3, "0.0");
                try f.print(") else (", .{});
                try value(f, args, 2, "0.0");
                try f.print("))", .{});
            },
        },
        .slew => if (j == 0) try value(f, args, 1, "1e300") else if (args.len > 2) try value(f, args, 2, "0.0") else try value(f, args, 1, "1e300"),
        // §4.5.4 ic and assert, Sema's `idt$hold` operands 1 and 2.
        .idt_hold, .idtmod => try value(f, args, j + 1, "0.0"),
        .last_crossing => try value(f, args, 1, "0.0"),
        // §4.5.7 td and maxdelay, as written.
        .absdelay => try value(f, args, j + 1, "0.0"),
        .laplace, .zi => unreachable, // `filter.genEval` records its own
        .cross => try events.control(f, .cross, args, j),
        .above => try events.control(f, .above, args, j),
        .timer => try events.control(f, .timer, args, j),
    }
}
