//! One system-function call's value (`Function`'s `call`): the §9.10
//! environment, §9.15 simulation parameters, §9.19 queries, §4.6 analysis
//! tests, §9.11 conversions and the §9.21 table lookup, each spelled as
//! the old device spelled it (`old-final:src/codegen/device/codegen/call.zig`,
//! `call_analysis.zig`, `render_sysfunc.zig`), so the two
//! compute the same bits. A §4.6.4 noise source is 0 in the residual, and
//! a §9.5 file call its type's zero (`fileZero`).
//! Cites: VAMS-2023 §4.5.4, §4.5.13, §4.6.1, §4.6.3, §4.6.4, §5.10.2, §9.5, §9.10,
//! §9.11, §9.14, §9.15, §9.18, §9.19, §9.21; IEEE 1364-2005 §17.8, §17.11.1.
//!
//! Contents:
//! - `pub fn genCall(f: *Function, inst: Air.Inst.Index, data: Air.Inst.Data) DeclGen.Error!void`
//! - `pub fn gen(f: *Function, inst: Air.Inst.Index, tag: SysFn.Tag, args: []const Air.Inst.Ref) DeclGen.Error!void`
//! - `pub const host_params`: the §9.15 parameters a host writes into `Model`
//! - `pub fn fileZero(f: *Function, inst: Air.Inst.Index) DeclGen.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Air = @import("air");
const InternPool = @import("intern_pool");
const SysFn = @import("vams").SysFn;
const DeclGen = @import("DeclGen.zig");
const Function = @import("Function.zig");
const setup = @import("setup.zig");
const state = @import("state.zig");
const ops = @import("ops.zig");
const Lanes = @import("Lanes.zig");
const say = @import("say.zig");
const emit = @import("emit.zig");
const files = @import("files.zig");
const status = @import("status.zig");
const systf = @import("systf.zig");
const random = @import("random.zig");
const strings = @import("strings.zig");
const noise = @import("noise.zig");
const Real = Function.Real;
const Ref = Air.Inst.Ref;
const Error = DeclGen.Error;

/// §9.15 a simulation parameter the host writes: its name, its `Model`
/// field and the field's default (the old `old-final:src/ir/simparam.zig` table).
pub const host_params = [_]struct { name: []const u8, field: []const u8, default: f64 }{
    .{ .name = "tnom", .field = "nom_temp__", .default = 27.0 },
    .{ .name = "reltol", .field = "reltol__", .default = 1e-3 },
    .{ .name = "abstol", .field = "abstol__", .default = 1e-12 },
    .{ .name = "vntol", .field = "vntol__", .default = 1e-6 },
    .{ .name = "gmin", .field = "gmin__", .default = 1e-12 },
    .{ .name = "sourceScaleFactor", .field = "source_scale__", .default = 1.0 },
};

/// The analysis names `analysis()` recognises (§4.6.1).
const analysis_names = [_][]const u8{ "static", "ic", "nodeset", "dc", "tran", "ac", "noise" };

/// A `call`: a system function's value, or a task (a statement).
pub fn genCall(f: *Function, inst: Air.Inst.Index, data: Air.Inst.Data) Error!void {
    const air = f.dg.air;
    const x = air.extraData(Air.Call, data.ty_pl.payload);
    const args: []const Ref = @ptrCast(air.extra[x.end..][0..x.data.args_len]);
    const used = f.dg.live.used[@backingInt(inst)];
    const max_tag = std.math.maxInt(@typeInfo(SysFn.Tag).@"enum".tag_type);
    if (x.data.callee > max_tag) return systf.genCall(f, inst, args, used);
    const tag: SysFn.Tag = @fromBackingInt(@intCast(x.data.callee));
    const info = SysFn.get(tag);
    switch (info.family) {
        // §9.4/§9.7 a print or a simulation control task is not part of a
        // residual: the device's display phase runs it.
        .display, .simctl => {
            if (used) return f.dg.fail("the value of `{s}`", .{@tagName(tag)});
            if (f.phase == .say and f.dg.options.display == .emit) return emit.task(f, inst, tag, args);
            if (f.phase == .say) try say.record(f, inst);
            // §9.7.3 the status channel: `core` records the latch; `say`
            // only discards the arguments `Lanes.effect` keeps alive.
            if (tag == .@"$fatal" or tag == .@"$error") try if (f.dg.options.display == .emit) status.discard(f, inst) else status.record(f, inst);
            return;
        },
        // §9.5 a file task: a recording device performs none (`fileZero`).
        .file_out => {
            if (used) return f.dg.fail("the value of `{s}`", .{@tagName(tag)});
            if (f.phase == .say and files.active(f.dg)) return files.task(f, inst, tag, args);
            return;
        },
        else => {}, // else: a value, by tag below
    }
    // A printing device's display body performs each §9.5 call.
    const performed = f.phase == .say and info.family == .file_func and files.active(f.dg);
    if (!used and !performed and !Air.Liveness.effect(air.*, .call, data)) return;
    // A task with no value (a §9.5 file task) has no spelling here yet.
    if (air.typeOfIndex(f.dg.ip, inst) == .none) return f.dg.fail("the task `{s}`", .{@tagName(tag)});
    try f.line();
    try f.print("const v{d} = ", .{@backingInt(inst)});
    // CP4: a hoisted call is its `Model.su` field.
    if (f.dg.live.leaf) |lf| if (lf[@backingInt(inst)]) {
        try setup.leaf(f, inst);
        return f.print(";", .{});
    };
    try gen(f, inst, tag, args);
    try f.print(";", .{});
    if (f.phase == .setup) try setup.store(f, inst);
    // An effect whose value nothing reads (an operator only a print reads).
    if (!used) try f.print(" _ = v{d};", .{@backingInt(inst)});
}

/// Writes call `inst`'s value: a family value for a real result, an `i64`
/// for an integer. Fails on a callee this backend does not spell yet.
pub fn gen(f: *Function, inst: Air.Inst.Index, tag: SysFn.Tag, args: []const Ref) Error!void {
    const int = Function.isInt(f.dg.ip, f.dg.air.typeOfIndex(f.dg.ip, inst));
    switch (tag) {
        .@"$temperature" => {
            f.uses.model = true;
            try f.print("S.con(model.temperature__)", .{});
        },
        // §9.10 $vt = kT/q, k/q = 8.617333262e-5 V/K.
        .@"$vt" => if (args.len == 0) {
            f.uses.model = true;
            try f.print("S.con(model.temperature__ * 8.617333262145179e-5)", .{});
        } else {
            try f.print("(", .{});
            try f.real(args[0]);
            try f.print(").scale(8.617333262145179e-5)", .{});
        },
        .@"$abstime", .@"$realtime" => {
            f.uses.sim = true;
            try f.print("S.con(sim.t)", .{});
        },
        .@"$mfactor" => {
            f.uses.inst = true;
            try f.print("M.zInst(S, inst, \"mfactor\")", .{});
        },
        // §9.18 Table 9-29: a top-level device's hierarchical parameters.
        .@"$xposition", .@"$yposition", .@"$angle" => try f.print("S.con(0.0)", .{}),
        .@"$hflip", .@"$vflip" => try f.print("S.con(1.0)", .{}),
        // §9.19 `$param_given`: the card named the parameter (`setGiven`).
        .@"$param_given" => {
            const bit = bit: {
                const i = (if (args.len == 1) args[0].toIndex() else null) orelse break :bit DeclGen.no_bit;
                if (f.dg.air.instructions.items(.tag)[@backingInt(i)] != .arg) break :bit DeclGen.no_bit;
                break :bit f.dg.given_bit[f.dg.air.instructions.items(.data)[@backingInt(i)].ty_index.index];
            };
            if (bit == DeclGen.no_bit) return f.print("@as(i64, 0)", .{});
            f.uses.model = true;
            try f.print("@as(i64, @intFromBool(model.given__.isSet({d})))", .{bit});
        },
        // §4.5.13: limexp is `exp`'s own text (VD-121, as the old device).
        .limexp => {
            try f.print("(", .{});
            try f.real(args[0]);
            try f.print(").exp()", .{});
        },
        // §4.5.4/§4.5.5 the solve an operator's DC form keys on.
        .@"op$static" => {
            f.uses.sim = true;
            try open(f, int);
            try f.print("sim.dt == 0.0 and sim.kind != .ac and sim.kind != .noise", .{});
            try close(f, int);
        },
        // §5.2.1 the `analog initial` guard. Not `initial_step`: §5.2.1
        // re-runs the block per sweep sub-task (the old `call_analysis.zig`).
        .@"analog$initial" => {
            f.uses.sim = true;
            try open(f, int);
            try f.print("sim.analog_initial", .{});
            try close(f, int);
        },
        // §9.19 a top-level device's own port k (Sema folded a child's):
        // bit k of the host-written `Model.port_connected__`.
        .@"$port_connected" => {
            const k = (if (args.len == 1) state.intConst(f.dg, args[0]) else null) orelse return f.dg.fail("a malformed `$port_connected` call", .{});
            if (k >= 64) return f.dg.fail("`$port_connected` of port {d}, past the 64-bit mask", .{k});
            f.uses.model = true;
            f.dg.port_connected = true;
            try open(f, int);
            try f.print("(model.port_connected__ >> {d}) & 1 != 0", .{k});
            try close(f, int);
        },
        // §9.12 / IEEE 1364 §17.10: a search of the host-written
        // `Instance.plusargs` in supplied order; `$value$plusargs`'s
        // destination is its `scan$item` (`strings.zig`).
        .@"$test$plusargs", .@"$value$plusargs" => {
            if (args.len != 1) return f.dg.fail("a malformed `{s}` call", .{@tagName(tag)});
            f.uses.inst = true;
            f.dg.plusargs = true;
            try open(f, int);
            try f.print("K.str.zPlusarg(inst.plusargs, ", .{});
            try strings.operand(f, args[0]);
            try f.print(", {}) != null", .{tag == .@"$value$plusargs"});
            try close(f, int);
        },
        // §5.10.2 the global events, an analysis list narrowing them.
        .initial_step, .final_step => {
            f.uses.sim = true;
            try open(f, int);
            try f.print("sim.{t}", .{tag});
            if (args.len != 0) {
                try f.print(" and (", .{});
                try analysisMatch(f, args);
                try f.print(")", .{});
            }
            try close(f, int);
        },
        // §4.6.1 analysis("dc"|"tran"|...).
        .analysis => {
            try open(f, int);
            try analysisMatch(f, args);
            try close(f, int);
        },
        // §4.6.4 a noise source is 0 in the residual; `noisePsd` reads it.
        // `noise.zig`'s own second body renders this call a second way,
        // capturing its PSD arguments at the call site and forcing one
        // generator to 1 at a time (`hot`), to price it there.
        .white_noise, .flicker_noise, .noise_table, .noise_table_log => {
            if (f.phase == .noise) return noise.genCall(f, inst, tag, args);
            try f.print("S.con(0.0)", .{});
        },
        // §4.6.3 `ac_stim([name[, mag[, phase]]])`: zero outside the
        // small-signal analysis it names (`contract.acStimActive`).
        // `noise.zig`'s own second body prices this call by capturing its
        // `mag`/`phase` at the call site and forcing it to 1 (`hot`) or 0,
        // NEVER the real `sim.kind` gate: the oracle sets `sim.kind` to `.ac`
        // before calling `acStim`, so the real gate is already open at the
        // "no call hot" baseline and a hot-minus-base subtraction against it
        // collapses to zero. Forcing both sides measures the call's own
        // topological factor only.
        .ac_stim => {
            if (f.phase == .noise) return noise.genCall(f, inst, tag, args);
            f.uses.sim = true;
            const name = if (args.len > 0) (str(f, args[0]) orelse return f.dg.fail("an `ac_stim` name that is not a string literal", .{})) else "ac";
            // Both branches are already `S` (`.mul`/`.cos` return `S`, and
            // the else is `S.con(0.0)`): no outer `S.con(...)` here, or
            // `S.con` sees an `S` where its own signature wants `f64`. And
            // an `S` if/else needs its own peer type, unlike a numeric one:
            // both branches widen to this call's own mask (`widened`'s
            // pattern), which conservatively covers `mag`'s (Lanes's
            // call mask is the union of what a call may read, §5.6).
            const m = f.dg.live.mask(@backingInt(inst));
            // §4.6.3 a name other than a Table 4-21 kind is the host's
            // Table 9-28 `analysis_name` label (the old `acStimMatch`).
            const kind = std.mem.eql(u8, name, "ac") or std.mem.eql(u8, name, "noise");
            if (!kind) strings.hostStrings(f);
            // The stimulus is the excitation, its `mag`/`phase` read at the
            // operating point: a value with no lanes (`.val()`), or the AC
            // matrix would gain a controlled source (ac_stim_host).
            try f.print("(if (contract.acStimActive(\"{f}\", sim.kind, {s})) F.zTo(S, 0x{f}, S.con(((", .{ std.zig.fmtString(name), if (kind) "\"\"" else "contract.hostString(model.analysis_name_idx__, inst.analysis_name)", m });
            if (args.len > 1) try f.real(args[1]) else try f.print("S.con(1.0)", .{});
            try f.print(").mul((", .{});
            if (args.len > 2) try f.real(args[2]) else try f.print("S.con(0.0)", .{});
            try f.print(").cos())).val())) else F.zTo(S, 0x{f}, S.con(0.0)))", .{m});
        },
        // §9.15 a known name's value; the fallback where it is not known.
        .@"$simparam" => try simparam(f, args),
        // §9.11 conversions.
        .@"$rtoi" => {
            // Truncation toward zero, saturating (`std.math.lossyCast`).
            try f.print("std.math.lossyCast(i64, @trunc((", .{});
            try f.real(args[0]);
            try f.print(").val()))", .{});
        },
        .@"$itor" => {
            try f.print("S.con(@as(f64, @floatFromInt(", .{});
            try f.int(args[0]);
            try f.print(")))", .{});
        },
        .@"$realtobits" => {
            try f.print("@as(i64, @bitCast((", .{});
            try f.real(args[0]);
            try f.print(").val()))", .{});
        },
        .@"$bitstoreal" => {
            try f.print("S.con(@as(f64, @bitCast(", .{});
            try f.int(args[0]);
            try f.print(")))", .{});
        },
        // §9.14 / IEEE 1364-2005 §17.11.1 at §3.2's 32 bits.
        .@"$clog2" => {
            try f.print("M.zClog2(", .{});
            try f.int(args[0]);
            if (args.len > 1) {
                try f.print(", ", .{});
                try f.int(args[1]);
                try f.print(")", .{});
            } else try f.print(", 32)", .{});
        },
        // §4.5.14 the partial derivative along unknown `u`'s lane, which
        // `ddx_reads` (and so `deriv_reads`) then carries.
        .ddx => {
            const u = state.intConst(f.dg, args[1]) orelse return f.dg.fail("a `ddx` along no constant unknown", .{});
            // A lane of `contract.MaskOf(n_u)`: `u64` up to 64 unknowns.
            if (u >= @max(64, f.dg.nU())) return f.dg.fail("a `ddx` along unknown {d}, past `U`", .{u});
            assert(u / 64 < f.dg.ddx_reads.len);
            f.dg.ddx_reads[@intCast(u / 64)] |= @as(u64, 1) << @intCast(u % 64);
            try f.print("S.con((", .{});
            try f.real(args[0]);
            try f.print(").ddxAt({d}))", .{u});
        },
        // §9.17.3 a user-function `$limit`: Sema inlined the function and
        // kept its value in the row's slot; the result carries the access
        // function's derivative (`M.zLimitUf`).
        .@"limit$uf" => {
            if (args.len != 2) return f.dg.fail("a malformed `limit$uf` call", .{});
            try f.kernel(f.dg.live.mask(@backingInt(inst)), "zLimitUf", args);
        },
        // §12.22.2 output argument `j` of user system task `k` (`systf.zig`).
        .@"systf$out" => try systf.genOut(f, inst, args),
        // The slot's value at the end of the previous iterate
        // (`advanceIteration`, `state.zig`).
        .@"limit$old" => {
            const k = state.intConst(f.dg, args[0]) orelse return f.dg.fail("a malformed `limit$old` call", .{});
            f.uses.inst = true;
            try f.print("M.zInst(S, inst, \"limiter_previous__{d}\")", .{k});
        },
        // A port access keys no state, so §4.5.15 lets the request be
        // declined: the access function's value.
        .@"$limit" => {
            // §9.17.3 phase A: the host clamps before `eval`, so the old
            // device's value is the access function's (`cg_limit.zig`).
            // The algorithm's arguments are still read, so none is an
            // unused local (`&` reads it however often else it is read).
            if (args.len == 0) return f.dg.fail("a malformed `$limit` call", .{});
            const i = @backingInt(inst);
            try f.print("lim{d}: {{ ", .{i});
            for (args[1..]) |a| if (a.toIndex()) |ai| try f.print("_ = &v{d}; ", .{@backingInt(ai)});
            try f.print("break :lim{d} ", .{i});
            try f.real(args[0]);
            try f.print("; }}", .{});
        },
        // §9.21 a table lookup (`K.table.zTable`), the old `emitTable`.
        .@"$table_model" => try table(f, inst, args),
        // §4.5.4/§4.5.5/§4.5.8-§4.5.10 an operator over its `Instance` state (`ops.zig`).
        .transition => try ops.gen(f, inst, .transition, args),
        .slew => try ops.gen(f, inst, .slew, args),
        .@"idt$hold" => try ops.gen(f, inst, .idt_hold, args),
        .idtmod => try ops.gen(f, inst, .idtmod, args),
        .last_crossing => try ops.gen(f, inst, .last_crossing, args),
        .absdelay => try ops.gen(f, inst, .absdelay, args),
        // §4.5.11/§4.5.12 a filter's cascade (`ops/filter.zig`).
        .laplace_zd, .laplace_zp, .laplace_nd, .laplace_np => try ops.gen(f, inst, .laplace, args),
        .zi_zd, .zi_zp, .zi_nd, .zi_np => try ops.gen(f, inst, .zi, args),
        // §5.10.3 the monitored events (`ops/events.zig`).
        .cross => try ops.gen(f, inst, .cross, args),
        .above => try ops.gen(f, inst, .above, args),
        .timer => try ops.gen(f, inst, .timer, args),
        // §9.13 random numbers and distributions (`random.zig`).
        .@"$random",
        .@"$arandom",
        .@"$dist_uniform",
        .@"$dist_normal",
        .@"$dist_exponential",
        .@"$dist_poisson",
        .@"$dist_chi_square",
        .@"$dist_t",
        .@"$dist_erlang",
        .@"$rdist_uniform",
        .@"$rdist_normal",
        .@"$rdist_exponential",
        .@"$rdist_poisson",
        .@"$rdist_chi_square",
        .@"$rdist_t",
        .@"$rdist_erlang",
        => try random.gen(f, inst, tag, args),
        else => {
            if (SysFn.get(tag).family == .file_func) return if (files.active(f.dg)) files.value(f, inst, tag, args) else fileZero(f, inst);
            // §3.3/§9.5.3/§9.5.4.2/§9.15 the string calls (`strings.zig`).
            if (try strings.gen(f, inst, tag, args)) return;
            // rw-lower's `display$phase` guards a print's operands: `core`
            // drops prints, so it answers 0, and `say` 1. By name, so this
            // spells it before and after the tag lands.
            if (std.mem.eql(u8, @tagName(tag), "display$phase")) return f.print("@as(i64, {d})", .{@intFromBool(f.phase == .say)});
            // §9.4 a print operand's width marker (`say.zig`): its value.
            if (std.mem.eql(u8, @tagName(tag), "display$width") and args.len >= 2) return if (int) f.int(args[0]) else f.real(args[0]);
            return f.dg.fail("a call of `{s}`", .{@tagName(tag)}); // not yet spelled by this backend
        },
    }
}

/// §9.5 a descriptor call's value in a device: its type's zero, with no
/// file effect. This is the device contract: a device has no host file
/// table, so VAMS §9.5.1's zero descriptor is the answer (W0850,
/// `src/Compilation/analyze.zig`; `Config.display` defaults to `.drop`, and
/// `.record` is the harness's), as the old device answers it
/// (`old-final:src/codegen/device/codegen/call_gate.zig:104`, `emitFileCallDropped`):
/// §9.5.1 a failed `$fopen`, §9.5.4.1 a read error, §9.5.8 no end of file,
/// §9.5.7 no error. Real §9.5 I/O (`--display=emit`, `--emit-exe`: the old
/// `cg_file_io.zig` over `Instance.zf__`) is not this path.
pub fn fileZero(f: *Function, inst: Air.Inst.Index) Error!void {
    const ty = f.dg.air.typeOfIndex(f.dg.ip, inst);
    assert(ty != .none); // a file task (`file_out`) has no value to spell
    if (ty == InternPool.Index.string_type) return f.print("@as([]const u8, \"\")", .{});
    try f.print("{s}", .{if (Function.isInt(f.dg.ip, ty)) "@as(i64, 0)" else "S.con(0.0)"});
}

// ---- private ----

/// Opens a 0/1 value: an `i64` or a real `S.con`.
fn open(f: *Function, int: bool) Error!void {
    try f.print("{s}", .{if (int) "@as(i64, @intFromBool(" else "S.con(if ("});
}

fn close(f: *Function, int: bool) Error!void {
    try f.print("{s}", .{if (int) "))" else ") 1.0 else 0.0)"});
}

/// §4.6.1 whether the running analysis is one of `args`' names.
fn analysisMatch(f: *Function, args: []const Ref) Error!void {
    f.uses.sim = true;
    var first = true;
    for (args) |a| {
        const s = str(f, a) orelse continue;
        if (!first) try f.print(" or ", .{});
        first = false;
        if (std.mem.eql(u8, s, "static")) {
            // Any analysis that computes a DC operating point.
            try f.print("(sim.kind == .static or sim.kind == .ic or sim.kind == .nodeset or sim.kind == .dc)", .{});
        } else if (std.mem.eql(u8, s, "tran")) {
            // "the initial DC and time-sweep phases of a transient".
            try f.print("(sim.kind == .tran or sim.kind == .ic)", .{});
        } else if (for (analysis_names) |n| {
            if (std.mem.eql(u8, n, s)) break true;
        } else false) {
            try f.print("sim.kind == .{s}", .{s});
        } else try f.print("false", .{});
    }
    if (first) try f.print("false", .{});
    assert(f.uses.sim);
}

/// §9.15 `$simparam(name [, fallback])`.
fn simparam(f: *Function, args: []const Ref) Error!void {
    const name = (if (args.len > 0) str(f, args[0]) else null) orelse {
        // A name known only at run time is not known (the old device's
        // answer): the fallback, else 0; the name is still read.
        if (args.len == 0) return f.print("S.con(0.0)", .{});
        try f.print("sp: {{ std.mem.doNotOptimizeAway(", .{});
        try strings.operand(f, args[0]);
        try f.print("); break :sp ", .{});
        if (args.len > 1) try f.real(args[1]) else try f.print("S.con(0.0)", .{});
        return f.print("; }}", .{});
    };
    if (std.mem.eql(u8, name, "iteration")) {
        f.uses.sim = true;
        return f.print("S.con(@floatFromInt(sim.iteration))", .{});
    }
    if (std.mem.eql(u8, name, "dt")) {
        f.uses.sim = true;
        return f.print("S.con(sim.dt)", .{});
    }
    if (std.mem.eql(u8, name, "scale") or std.mem.eql(u8, name, "shrink")) return f.print("S.con(1e0)", .{});
    for (host_params, 0..) |h, k| if (std.mem.eql(u8, h.name, name)) {
        f.uses.model = true;
        f.dg.host_params |= @as(u8, 1) << @intCast(k);
        return f.print("S.con(model.{s})", .{h.field});
    };
    // Not known here (`timeUnit` with no `timescale`, an unknown name).
    if (args.len > 1) return f.real(args[1]);
    try f.print("S.con(0.0)", .{});
}

/// §9.21 `$table_model(ND, NP, NCOL, dep, "<ctl>", site, previous, in...,
/// row...)` (`Sema/table.zig`'s shape): the samples go in as `f64` (§9.21.1
/// fixes them at the first call, so they carry no derivative), the lookup
/// point as `F.zL(S, m)` at the call's mask.
fn table(f: *Function, inst: Air.Inst.Index, args: []const Ref) Error!void {
    const head_fixed = 7;
    if (args.len < head_fixed) return f.dg.fail("a malformed `$table_model` call", .{});
    const nd = state.intConst(f.dg, args[0]) orelse 0;
    const np = state.intConst(f.dg, args[1]) orelse 0;
    const ncol = state.intConst(f.dg, args[2]) orelse 0;
    const dep = state.intConst(f.dg, args[3]) orelse 0;
    const ext = str(f, args[4]) orelse "";
    const site = state.intConst(f.dg, args[5]) orelse 0;
    const head = head_fixed + nd;
    if (nd == 0 or ncol == 0 or args.len != head + np * ncol) return f.dg.fail("a malformed `$table_model` call", .{});
    const m = f.dg.live.mask(@backingInt(inst));
    const i = @backingInt(inst);
    // `previous` orders the sites; its value is unused.
    try f.print("tbl{d}: {{ _ = ", .{i});
    try f.real(args[6]);
    try f.print("; ", .{});
    // §9.21.1 an array source's samples are captured at the site's first
    // call (`state.zig`); a file's are constants.
    if (site != 0) {
        f.uses.inst = true;
        try f.print("if (!inst.table_ready[{d}]) {{ inst.table_{d} = [_]f64{{", .{ site - 1, site - 1 });
    } else try f.print("const rows = [_]f64{{", .{});
    for (args[head..], 0..) |v, k| {
        if (k != 0) try f.print(", ", .{});
        try f.print("(", .{});
        try f.real(v);
        try f.print(").val()", .{});
    }
    if (site != 0) try f.print("}}; inst.table_ready[{d}] = true; }} const rows = inst.table_{d};", .{ site - 1, site - 1 }) else try f.print("}};", .{});
    try f.print(" break :tbl{d} F.zLu(S, 0x{f}, K.table.zTable(F.zL(S, 0x{f}), {d}, {d}, {d}, {d}, \"{f}\", rows, [_]F.zL(S, 0x{f}){{", .{ i, m, m, np, ncol, nd, dep, std.zig.fmtString(ext), m });
    for (args[head_fixed..head], 0..) |v, k| {
        if (k != 0) try f.print(", ", .{});
        try f.print("F.zLw(S, 0x{f}, ", .{m});
        try f.real(v);
        try f.print(")", .{});
    }
    try f.print("}})); }}", .{});
}

/// The string constant `ref` reads, or null.
fn str(f: *Function, ref: Ref) ?[]const u8 {
    const i = ref.toInterned() orelse return null;
    return switch (f.dg.ip.indexToKey(i)) {
        .str => |s| f.dg.ip.stringToSlice(s),
        else => null, // else: not a string literal
    };
}

test "host_params: every field is a reserved `__` name" {
    for (host_params) |h| {
        try std.testing.expect(std.mem.endsWith(u8, h.field, "__"));
        try std.testing.expect(Lanes.isKnownSimparamName(h.name));
    }
    try std.testing.expect(host_params.len <= 8);
    _ = Real;
}
