//! §9.4/§9.7 the display tasks performed by the device itself
//! (`codegen.Display.emit`, what a testbench builds): the body `say.zig`
//! records from, with each task's statement in its place, written as
//! `display` (one pass over the body at an accepted point) and, when a task
//! runs at every iteration or ends the run, `displayPass` (once per
//! `contract.SayPass`). The texts and the gates are the old device's
//! (`old-final:src/codegen/device/cg_display.zig`, `codegen/call_gate.zig`), so both
//! transcripts are one; what a format prints is `strings.zig`'s translation.
//! Cites: VAMS-2023 §4.2.4, §5.2.1, §5.10.2, §9.4.1 (`$debug`,
//! `$monitor`), §9.4.6 (output at an accepted point), §9.5.9, §9.7.1
//! (Table 9-25), §9.7.2, §9.7.3.
//!
//! Contents:
//! - `pub fn plan(dg: *DeclGen) DeclGen.Error!void`
//! - `pub fn genInstanceFields(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genEntries(dg: *DeclGen, w: *std.Io.Writer, b: say.Body) DeclGen.Error!void`
//! - `pub fn task(f: *Function, inst: Air.Inst.Index, tag: SysFn.Tag, args: []const Air.Inst.Ref) DeclGen.Error!void`
//! - `pub fn gate(f: *Function, inst: Air.Inst.Index, tag: SysFn.Tag) DeclGen.Error!void`
//! - `pub fn monitor(f: *Function, inst: Air.Inst.Index, t: strings.Text) DeclGen.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Air = @import("air");
const SysFn = @import("vams").SysFn;
const DeclGen = @import("DeclGen.zig");
const Function = @import("Function.zig");
const Lanes = @import("Lanes.zig");
const random = @import("random.zig");
const say = @import("say.zig");
const strings = @import("strings.zig");
const Inst = Air.Inst;
const Ref = Inst.Ref;
const Error = DeclGen.Error;

/// Fills `dg.say_live` (the liveness of the display body: every task of
/// `Device.displays` an effect), `dg.passes`, `dg.init_calls` and
/// `dg.monitors`, and sets `dg.says`, when the device has a task.
pub fn plan(dg: *DeclGen) Error!void {
    assert(dg.options.display == .emit);
    const rows = dg.device.displays.slice();
    if (rows.len == 0) return;
    const roots = try dg.arena.alloc(bool, dg.air.instructions.len);
    @memset(roots, false);
    var init: std.ArrayList(Inst.Index) = .empty;
    var monitors: std.ArrayList(Inst.Index) = .empty;
    for (rows.items(.name), rows.items(.call), rows.items(.analog_initial)) |n, call, in_init| {
        const tag = SysFn.Tag.fromName(dg.ip.stringToSlice(n)) orelse continue;
        roots[@backingInt(call)] = true;
        // A task of every iteration, or one the later tasks must not outlive.
        dg.passes = dg.passes or everyPass(tag) or tag == .@"$finish" or tag == .@"$stop";
        if (in_init) try init.append(dg.arena, call);
        // Sema numbers the `monitor$arm`s in this order.
        if (tag == .@"$monitor" or tag == .@"$fmonitor") try monitors.append(dg.arena, call);
    }
    // §9.4.1 each `monitor$arm` sets its latch, in the display body alone.
    for (dg.air.instructions.items(.tag), dg.air.instructions.items(.data), 0..) |t, d, i| {
        if (t == .call and dg.air.extraData(Air.Call, d.ty_pl.payload).data.callee == @backingInt(SysFn.Tag.@"monitor$arm")) roots[i] = true;
    }
    dg.init_calls = init.items;
    dg.monitors = monitors.items;
    dg.says = true;
    dg.say_live = try Lanes.init(dg.arena, dg.air.*, dg.nU(), .{
        .phase = .display,
        .ip = dg.ip,
        .roots = roots,
        .arrays = dg.device.arrays.items,
        .leaf = dg.hoist,
    });
}

/// §9.4.1 one latch per `$monitor`/`$fmonitor` statement.
pub fn genInstanceFields(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    if (dg.monitors.len == 0) return;
    const ty = try std.fmt.allocPrint(dg.arena, "[{d}]K.str.ZMon", .{dg.monitors.len});
    try dg.layTerm(.instance, ty);
    try dg.print(w, "    zm__: {s} = @splat(.{{}}),\n", .{ty});
}

/// `zTasks` (the body `b`, from `say.genBody`) and the entries over it,
/// when the device has a task.
pub fn genEntries(dg: *DeclGen, w: *std.Io.Writer, b: say.Body) Error!void {
    if (!dg.says) return;
    const tables = dg.table_len.len != 0;
    var rng_decls: std.Io.Writer.Allocating = .init(dg.arena);
    try random.genDecls(dg, &rng_decls.writer);
    try dg.print(w, "\n/// §9.4 this module's tasks, each where it stands.\nfn zTasks(comptime S: type, {s}: *const [n_u]S.V, {s}: *const Model, {s}: InstancePtr, {s}: contract.SimState{s}) void {{\n    @setFloatMode(.strict);{s}{s}{s}{s}\n}}\n", .{
        if (b.uses.x) "x_in" else "_",
        if (b.uses.model) "model" else "_",
        if (b.uses.inst or tables or random.hasInternal(dg)) "inst" else "_",
        if (b.uses.sim) "sim" else "_",
        if (dg.passes) ", comptime pass: contract.SayPass" else "",
        if (b.uses.x) "\n    const x = D.zProbe(S, x_in);" else "",
        if (tables) "\n    inst.table_ready = inst.table_kept;" else "",
        rng_decls.written(),
        b.text,
    });
    try dg.print(w, "{s}", .{if (dg.passes) entries_passes else entries});
}

/// Writes task `inst`'s statement (a family-`.display` or `.simctl` call of
/// the display body).
pub fn task(f: *Function, inst: Inst.Index, tag: SysFn.Tag, args: []const Ref) Error!void {
    assert(f.phase == .say);
    assert(f.dg.options.display == .emit);
    try f.line();
    try gate(f, inst, tag);
    try f.print("{{ ", .{});
    switch (tag) {
        // §9.7.1/§9.7.2: recorded here; `zFinishPass` ends the run after the
        // pass, where the solution vector is in hand (§5.10.2).
        .@"$finish", .@"$stop" => {
            const level = levelOf(f, args);
            if (args.len != 0) try discard(f, args[0]);
            if (level >= 1) {
                try when(f, inst, @tagName(tag), level);
                try f.print("std.debug.print(\" ({{s}})\\n\", .{{\"{f}\"}}); ", .{std.zig.fmtString(f.dg.ip.stringToSlice(f.dg.device.name))});
            }
            try f.print("zFinish = {d}; ", .{@as(u8, if (tag == .@"$finish") 1 else 2)});
        },
        .@"monitor$arm" => {
            f.uses.inst = true;
            try f.print("_ = K.str.zMonitorArm(&inst.zm__[{d}]); ", .{armOf(f, args)});
        },
        .@"$monitor" => {
            const t = try strings.text(f, "", args, "\n");
            try strings.scratch(f, t);
            try f.print("if (", .{});
            try monitor(f, inst, t);
            try f.print(") |zt| std.debug.print(\"{{s}}\", .{{zt}}); ", .{});
        },
        else => { // else: §9.4.1's printing tasks and §9.7.3's severities
            // §9.7.3 Syntax 9-7: `$fatal`'s finish_number is a diagnostic
            // level, no part of the message.
            const numbered = tag == .@"$fatal" and args.len != 0 and !strings.isStr(f, args[0]);
            if (numbered) try discard(f, args[0]);
            const word = severity(tag);
            // §9.4.1 `$write` is the member that does not end the line.
            const t = try strings.text(f, if (word != null) " " else "", args[@intFromBool(numbered)..], if (tag == .@"$write") "" else "\n");
            try strings.scratch(f, t);
            const level = if (tag == .@"$fatal") levelOf(f, args) else 1;
            if (word) |s| try when(f, inst, s, level);
            try f.print("std.debug.print(\"{{s}}\", .{{", .{});
            try strings.format(f, @backingInt(inst), t);
            try f.print("}}); ", .{});
            // §9.7.3 `$fatal` "terminates the simulation with an errorcode":
            // the finish_number, at least 1, so it never reads as success.
            if (tag == .@"$fatal") try f.print("K.str.zHalt({d}); ", .{std.math.clamp(level, 1, 255)});
        },
    }
    try f.print("}}", .{});
}

/// Opens `if (...)` over call `inst` when the display body runs in passes:
/// the passes of `contract.SayPass` that perform it, and none after a
/// `$finish`/`$stop` (§9.7.1, §9.7.2).
///   `$debug`, `$fdebug`, `$fatal`: every pass but `.accepted` (§9.4.1 "for
///     each iteration of the analog solver", §9.5.9; §9.7.3 `$fatal` does not
///     wait for the iteration to be accepted).
///   one of those or a §9.5 call in `analog initial`: once, at `.all` or the
///     first iterate (§5.2.1).
///   every other task: every pass but `.iteration` (§9.4.6, §9.5.9).
pub fn gate(f: *Function, inst: Inst.Index, tag: SysFn.Tag) Error!void {
    if (!f.dg.passes) return;
    const every = everyPass(tag);
    const file = switch (SysFn.get(tag).family) {
        .file_out, .file_func => true,
        else => false, // else: a print or a simulation control
    };
    const once = isInit(f, inst) and (every or file);
    if (once) f.uses.sim = true;
    try f.print("if (zFinish == 0 and ({s})) ", .{if (once)
        "pass == .all or (pass == .iteration and sim.iteration == 1)"
    else if (every)
        "pass != .accepted"
    else
        "pass != .iteration"});
}

/// Writes `K.str.zMonitor(...)` for report `inst`: `t`'s text when a watched
/// value differs from the step last reported, else null. §9.4.1 watches
/// every argument "with the exception of the $abstime or $realtime system
/// functions".
pub fn monitor(f: *Function, inst: Inst.Index, t: strings.Text) Error!void {
    f.uses.inst = true;
    const k = std.mem.findScalar(Inst.Index, f.dg.monitors, inst).?;
    try f.print("K.str.zMonitor(&inst.zm__[{d}], &[_]u64{{", .{k});
    var first = true;
    for (t.ops) |o| {
        if (o.ref == .none or isTime(f.dg.air, o.ref)) continue;
        try f.print("{s}", .{if (first) " " else ", "});
        first = false;
        if (strings.isStr(f, o.ref)) {
            try f.print("std.hash.Wyhash.hash(0, ", .{});
            try strings.operand(f, o.ref);
            try f.print(")", .{});
        } else if (f.isIntRef(o.ref)) {
            try f.print("@as(u64, @bitCast(", .{});
            try f.int(o.ref);
            try f.print("))", .{});
        } else {
            try f.print("@as(u64, @bitCast((", .{});
            try f.real(o.ref);
            try f.print(").val()))", .{});
        }
    }
    try f.print("{s}}}, ", .{if (first) "" else " "});
    try strings.format(f, @backingInt(inst), t);
    try f.print(")", .{});
}

// ---- private ----

const entries =
    \\
    \\/// §9.4 runs the display tasks once, at an accepted point.
    \\pub fn display(comptime S: type, x: *const [n_u]S.V, model: *const Model, inst: InstancePtr, sim: contract.SimState) void {
    \\    zTasks(S, x, model, inst, sim);
    \\}
    \\
;

const entries_passes =
    \\
    \\/// §9.7 the `$finish` (1) or `$stop` (2) this pass ran.
    \\// ponytail: one per process, as a printing device is its process's only
    \\// transcript; an `Instance` field the day two such devices share one.
    \\var zFinish: u8 = 0;
    \\
    \\/// §9.4 runs the display tasks once, at an accepted point.
    \\pub fn display(comptime S: type, x: *const [n_u]S.V, model: *const Model, inst: InstancePtr, sim: contract.SimState) void {
    \\    displayPass(S, x, model, inst, sim, .all);
    \\}
    \\
    \\/// §9.4.1/§9.5.9 runs the display tasks of one pass.
    \\pub fn displayPass(comptime S: type, x: *const [n_u]S.V, model: *const Model, inst: InstancePtr, sim: contract.SimState, comptime pass: contract.SayPass) void {
    \\    zTasks(S, x, model, inst, sim, pass);
    \\    zFinishPass(S, x, model, inst, sim);
    \\}
    \\
    \\/// §5.10.2 ends the run after a pass that ran `$finish` or `$stop`;
    \\/// `$finish` first raises `final_step` and evaluates once more (the old
    \\/// device's: its tasks stay gated by `zFinish`), then the run ends.
    \\fn zFinishPass(comptime S: type, x: *const [n_u]S.V, model: *const Model, inst: InstancePtr, sim: contract.SimState) void {
    \\    if (zFinish == 0) return;
    \\    if (zFinish == 1 and !sim.final_step) {
    \\        var zfs = sim;
    \\        zfs.final_step = true;
    \\        _ = eval(S, x, model, inst, zfs);
    \\        display(S, x, model, inst, zfs);
    \\    }
    \\    K.str.zHalt(0);
    \\}
    \\
;

/// Whether `tag` runs at every iteration of the solver.
fn everyPass(tag: SysFn.Tag) bool {
    return tag == .@"$debug" or tag == .@"$fdebug" or tag == .@"$fatal";
}

fn isInit(f: *const Function, inst: Inst.Index) bool {
    return std.mem.findScalar(Inst.Index, f.dg.init_calls, inst) != null;
}

/// §9.7.3 the word that opens a severity task's line, or null.
fn severity(tag: SysFn.Tag) ?[]const u8 {
    return switch (tag) {
        .@"$fatal" => "FATAL",
        .@"$error" => "ERROR",
        .@"$warning" => "WARNING",
        .@"$info" => "INFO",
        else => null, // else: §9.7.3 has exactly these four
    };
}

/// A diagnostic's opening: the task and the moment it reports, which in an
/// `analog initial` block is "that the call was made during initialization"
/// (§9.7.1, §9.7.3), else the host's (`zWhen`) at Table 9-25's `level`.
fn when(f: *Function, inst: Inst.Index, word: []const u8, level: i64) Error!void {
    assert(word.len != 0);
    if (isInit(f, inst)) return f.print("std.debug.print(\"{s}: initialization\", .{{}}); ", .{word});
    f.uses.sim = true;
    try f.print("std.debug.print(\"{s}: \", .{{}}); K.str.zWhen(sim.t, {d}); ", .{ word, std.math.clamp(level, 0, 2) });
}

/// Table 9-25's diagnostic argument, `args[0]` folded; 1 without one.
fn levelOf(f: *const Function, args: []const Ref) i64 {
    const i = (if (args.len != 0) args[0].toInterned() else null) orelse return 1;
    return switch (f.dg.ip.indexToKey(i)) {
        .int => |n| if (n.storage == .small) n.storage.small else 1,
        .float => |x| std.math.lossyCast(i64, x),
        else => 1, // else: not a number
    };
}

fn armOf(f: *const Function, args: []const Ref) i64 {
    const k = f.dg.ip.indexToKey(args[0].toInterned().?).int.storage.small;
    assert(k >= 0 and k < f.dg.monitors.len);
    return k;
}

/// Reads an operand the text leaves out, so it is never an unused local.
fn discard(f: *Function, ref: Ref) Error!void {
    if (ref.toIndex()) |i| try f.print("_ = &v{d}; ", .{@backingInt(i)});
}

fn isTime(air: *const Air, ref: Ref) bool {
    const i = @backingInt(ref.toIndex() orelse return false);
    if (air.instructions.items(.tag)[i] != .call) return false;
    const callee = air.extraData(Air.Call, air.instructions.items(.data)[i].ty_pl.payload).data.callee;
    return callee == @backingInt(SysFn.Tag.@"$abstime") or callee == @backingInt(SysFn.Tag.@"$realtime");
}
