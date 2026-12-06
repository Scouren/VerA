//! §5.10 the held variables as the device's state: each held slot an
//! `Instance` field the body starts from (`Function` reads it into the
//! slot), `core` returns it, `updateState` writes it back at an accepted
//! point, and `State` keeps the last committed copy for `stateCtl`'s
//! revert (the old device's `held` protocol, `old-final:src/codegen/device/codegen/
//! state.zig`). Fields are named `<name>__held`, a held array's one
//! `[n]` field (DV1: indexed in a loop, never one field per element); no
//! host reads them by name. The §9.21.1 `$table_model`
//! snapshots ride the same protocol (`table_<k>`, `table_ready`,
//! `table_kept`, the old `instance.zig`/`state_ctl.zig` names).
//! Cites: VAMS-2023 §5.10 (variables keep their value between
//! evaluations), §3.2 (a declaration initializer), §8.2 (it runs once),
//! §9.21.1 (an array source is read at the first call).
//!
//! Contents:
//! - `pub fn plan(dg: *DeclGen) DeclGen.Error!void`
//! - `pub fn genInstanceFields(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genEntries(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn intConst(dg: *const DeclGen, ref: Air.Inst.Ref) ?usize`
//! - `pub fn arrayLen(dg: *const DeclGen, i: usize) ?u32`
//! - `pub const patch_sites_max`, `pub const no_site`, `pub fn planPatches(dg: *DeclGen) DeclGen.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Air = @import("air");
const InternPool = @import("intern_pool");
const SysFn = @import("vams").SysFn;
const DeclGen = @import("DeclGen.zig");
const Function = @import("Function.zig");
const Ident = @import("Ident.zig");
const ops = @import("ops.zig");
const paths = @import("paths.zig");
const status = @import("status.zig");
const random = @import("random.zig");
const array = @import("array.zig");
const Lanes = @import("Lanes.zig");
const strings = @import("strings.zig");
const Real = Function.Real;

/// Fills `dg.held_field` (per `alloc`, its `Instance` field when held) and
/// `dg.table_len` (per §9.21.1 snapshot site, its sample count).
pub fn plan(dg: *DeclGen) DeclGen.Error!void {
    const d = dg.device;
    try planTables(dg);
    dg.held_field = try dg.arena.alloc(?[]const u8, dg.air.instructions.len);
    @memset(dg.held_field, null);
    const keep = try observable(dg);
    for (d.held.items(.name), d.held.items(.slot), d.held.items(.count), keep) |n, slot, count, kept| {
        if (!kept) continue;
        const name = dg.ip.stringToSlice(n);
        const i = @backingInt(slot);
        if (i >= dg.air.instructions.len or dg.air.instructions.items(.tag)[i] != .alloc) return dg.fail("held variable `{s}`'s slot is not an alloc", .{name});
        // A held array is one of `Device.arrays`: its first slot names the field.
        if (count != 1 and (array.base(dg, i) != i or arrayLen(dg, i) != count)) return dg.fail("held array `{s}` is not one declared array", .{name});
        dg.held_field[i] = try std.fmt.allocPrint(dg.arena, "{f}__held", .{Ident{ .name = name }});
    }
}

/// The most store sites a held array is patched in place through (#82); an
/// array with more keeps its whole local copy.
pub const patch_sites_max = 8;
/// `DeclGen.held_site_of` for an instruction that is no patched store.
pub const no_site: u8 = std.math.maxInt(u8);

/// Fills `dg.held_sites` and `dg.held_site_of` (#82, the old device's
/// 534bb814): a held real or integer array whose every write is a store
/// site outside any loop, at most `patch_sites_max` of them, is not copied
/// into `core`'s frame. A read checks the sites' `(written, index, value)`
/// locals, latest first, then the `Instance` field; `updateState` writes
/// each written site's element back. A site outside a loop runs at most
/// once an evaluation, so one triple holds its write.
/// ponytail: a store in a loop, a random seed in the array, or more than 8
/// sites keeps the copy; a per-site ring buffer lifts the loop case.
pub fn planPatches(dg: *DeclGen) DeclGen.Error!void {
    const n = dg.air.instructions.len;
    dg.held_sites = try dg.arena.alloc(?[]const Air.Inst.Index, n);
    @memset(dg.held_sites, null);
    dg.held_site_of = try dg.arena.alloc(u8, n);
    @memset(dg.held_site_of, no_site);
    const tags = dg.air.instructions.items(.tag);
    const datas = dg.air.instructions.items(.data);
    // The candidates: held real or integer arrays.
    const cand = try dg.arena.alloc(bool, n);
    @memset(cand, false);
    var any = false;
    for (dg.held_field, 0..) |field, i| if (field != null and arrayLen(dg, i) != null and !isStr(dg, i)) {
        cand[i] = true;
        any = true;
    };
    if (!any) return;
    const in_loop = try dg.arena.alloc(bool, n);
    @memset(in_loop, false);
    markLoops(dg, dg.air.mainBody(), false, in_loop, 0);
    var sites: std.AutoArrayHashMapUnmanaged(u32, std.ArrayList(Air.Inst.Index)) = .empty;
    for (tags, datas, 0..) |tag, data, t| {
        const fuse = dg.fuse[t];
        const b: u32 = switch (fuse) {
            .none => if (tag == .assign) (array.base(dg, @backingInt(data.bin_op.lhs.toIndex().?)) orelse continue) else continue,
            _ => |x| blk: {
                const row = dg.fused[@backingInt(x)];
                if (row.kind != .write) continue;
                break :blk @backingInt(dg.device.arrays.items[row.group].slot);
            },
        };
        if (!cand[b]) continue;
        // A store inside a loop may run twice an evaluation: keep the copy.
        if (in_loop[t]) cand[b] = false;
        const gop = try sites.getOrPut(dg.arena, b);
        if (!gop.found_existing) gop.value_ptr.* = .empty;
        try gop.value_ptr.append(dg.arena, @fromBackingInt(@as(u32, @intCast(t))));
    }
    // A random seed in the array is written by its call: keep the copy.
    for (tags, datas) |tag, data| if (tag == .call) if (Air.Liveness.randomSeedSlot(dg.air.*, data)) |seed| {
        if (array.base(dg, @backingInt(seed))) |b| cand[b] = false;
    };
    for (cand, 0..) |c, b| {
        if (!c) continue;
        const list: []const Air.Inst.Index = if (sites.get(@intCast(b))) |l| @ptrCast(l.items) else &.{};
        if (list.len > patch_sites_max) continue;
        dg.held_sites[b] = list;
        for (list, 0..) |t, j| dg.held_site_of[@backingInt(t)] = @intCast(j);
    }
}

/// Marks every instruction of `body` that a `loop` encloses.
fn markLoops(dg: *const DeclGen, body: []const Air.Inst.Index, looped: bool, out: []bool, depth: u32) void {
    assert(depth <= Air.nesting_max + 1);
    const tags = dg.air.instructions.items(.tag);
    const datas = dg.air.instructions.items(.data);
    for (body) |inst| {
        const i = @backingInt(inst);
        out[i] = looped;
        switch (tags[i]) {
            .block, .loop => {
                const x = dg.air.extraData(Air.Block, datas[i].ty_pl.payload);
                markLoops(dg, dg.air.body(x.end, x.data.body_len), looped or tags[i] == .loop, out, depth + 1);
            },
            .cond_br => {
                const x = dg.air.extraData(Air.CondBr, datas[i].pl_op.payload);
                markLoops(dg, dg.air.body(x.end, x.data.then_body_len + x.data.else_body_len), looped, out, depth + 1);
            },
            else => {}, // else: no nested body
        }
    }
}

/// Whether slot `i` starts a buffer array (`Air.arraySlots`) with no #82
/// patch sites: its working copy is `Instance` field `work<i>`, refilled
/// from the held field (or zero) at each evaluation's start, never a
/// frame of megabytes on the stack. Its elements carry no lanes
/// (`Function.genArraySlot` refuses one that does, E1015).
pub fn isWork(dg: *const DeclGen, i: usize) bool {
    const n = arrayLen(dg, i) orelse return false;
    return Air.arraySlots(n) != n and dg.held_sites[i] == null;
}

/// The element count when slot `i` starts a §3.2.2 array, else null (a
/// scalar).
pub fn arrayLen(dg: *const DeclGen, i: usize) ?u32 {
    const g = dg.group[i];
    if (g == .none) return null;
    const a = dg.device.arrays.items[@backingInt(g)];
    if (@backingInt(a.slot) != i) return null;
    assert(a.count > 1);
    return a.count;
}

/// The held fields of `Instance`, each at its §3.2 initializer (0 without),
/// then the §9.21.1 snapshots: each site's samples, `table_ready` (captured
/// this evaluation) and `table_kept` (captured at an accepted point).
pub fn genInstanceFields(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void {
    for (0..dg.device.limit_slots.len) |k| {
        dg.lay(.instance, 8);
        w.print("    limiter_previous__{d}: f64 = 0.0,\n", .{k}) catch return error.OutOfMemory;
    }
    for (dg.table_len, 0..) |n, k| {
        if (n != 0) dg.lay(.instance, 8 * @as(u64, n));
        w.print("    table_{d}: [{d}]f64 = @splat(0.0),\n", .{ k, n }) catch return error.OutOfMemory;
    }
    if (dg.table_len.len != 0) {
        const flag_ty = try std.fmt.allocPrint(dg.arena, "[{d}]bool", .{dg.table_len.len});
        try dg.layTerm(.instance, flag_ty);
        try dg.layTerm(.instance, flag_ty);
        w.print("    table_ready: {0s} = @splat(false),\n    table_kept: {0s} = @splat(false),\n", .{flag_ty}) catch return error.OutOfMemory;
    }
    for (try ops.fields(dg)) |o| {
        try dg.layTerm(.instance, o.ty);
        w.print("    {s}: {s} = {s},\n", .{ o.name, o.ty, o.default }) catch return error.OutOfMemory;
    }
    try ops.genInstance(dg, w);
    try random.genInstanceFields(dg, w);
    try paths.genInstanceFields(dg, w);
    try @import("emit.zig").genInstanceFields(dg, w);
    try @import("files.zig").genInstanceFields(dg, w);
    for (dg.held_field, 0..) |field, i| if (field) |f| {
        if (isStr(dg, i))
            try dg.layTerm(.instance, if (arrayLen(dg, i)) |n|
                try std.fmt.allocPrint(dg.arena, "[{d}]K.str.ZStrHeldN({d})", .{ n, try heldCap(dg, i) })
            else
                try std.fmt.allocPrint(dg.arena, "K.str.ZStrHeldN({d})", .{try heldCap(dg, i)}))
        else
            dg.lay(.instance, 8 * @as(u64, arrayLen(dg, i) orelse 1));
        w.print("    {s}: ", .{f}) catch return error.OutOfMemory;
        try writeType(dg, w, i);
        w.writeAll(" = ") catch return error.OutOfMemory;
        try writeHeldInit(dg, w, i);
        w.writeAll(",\n") catch return error.OutOfMemory;
    };
    for (0..dg.air.instructions.len) |i| if (isWork(dg, i)) {
        const n = arrayLen(dg, i).?;
        const p = try workLanes(dg, i);
        dg.lay(.instance, 8 * @as(u64, n) * (1 + p.len));
        if (p.len == 0)
            w.print("    work{d}: [{d}]{s} = @splat(0),\n", .{ i, n, if (isInt(dg, i)) "i64" else "f64" }) catch return error.OutOfMemory
        else
            w.print("    work{d}: [{d}][{d}]f64 = @splat(@splat(0)),\n", .{ i, n, 1 + p.len }) catch return error.OutOfMemory;
    };
}

/// The unknowns whose derivative lane work array `i`'s elements carry
/// (`live.mask(i)`), ascending: its field keeps each element's value then
/// one `ddxAt` per unknown, so a lane survives the store (§4.5.14).
pub fn workLanes(dg: *const DeclGen, i: usize) DeclGen.Error![]const u32 {
    var out: std.ArrayList(u32) = .empty;
    for (dg.live.mask(@intCast(i)).words, 0..) |word, k| {
        var bits = word;
        while (bits != 0) : (bits &= bits - 1) try out.append(dg.arena, @intCast(64 * k + @ctz(bits)));
    }
    return out.items;
}

/// Per work array with lanes (`workLanes`), `work<i>Get` and `work<i>Put`:
/// an element to and from its field row. `Get` rebuilds the value from the
/// family's own primitives, exactly: each lane is `probe(u, 0)` scaled by
/// it (lane `1·d`, exact), lifted to value +0 (`addC(0)`), the parts summed
/// (`add` copies a lane only one operand holds), then the value added
/// (`+0 + v` is `v`) or, for a value of -0, the negated lanes' sum negated.
pub fn genWorkFns(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void {
    for (0..dg.air.instructions.len) |i| if (isWork(dg, i)) {
        const p = try workLanes(dg, i);
        if (p.len == 0) continue;
        const m = dg.live.mask(@intCast(i));
        try dg.print(w, "\nfn work{d}Get(comptime S: type, e: *const [{d}]f64) F.zOf(S, 0x{f}) {{\n", .{ i, 1 + p.len, m });
        for ([_][]const u8{ "", "-" }, [_][]const u8{ "d", "n" }) |sign, name| {
            try dg.print(w, "    const {s} = ", .{name});
            for (p, 0..) |u, k| {
                if (k != 0) try dg.print(w, ".add(", .{});
                try dg.print(w, "S.probe({d}, 0.0).scale({s}e[{d}]).addC(0.0)", .{ u, sign, k + 1 });
                if (k != 0) try dg.print(w, ")", .{});
            }
            try dg.print(w, ";\n", .{});
        }
        try dg.print(w, "    return if (e[0] == 0 and std.math.signbit(e[0])) F.zTo(S, 0x{f}, n.neg()) else F.zTo(S, 0x{f}, d.addC(e[0]));\n}}\n", .{ m, m });
        try dg.print(w, "\nfn work{d}Put(e: *[{d}]f64, v: anytype) void {{\n    e[0] = v.val();\n", .{ i, 1 + p.len });
        for (p, 0..) |u, k| try dg.print(w, "    e[{d}] = v.ddxAt({d});\n", .{ k + 1, u });
        try dg.print(w, "}}\n", .{});
    };
}

/// Whether any slot is a work array (`isWork`): `eval` then writes its
/// `Instance` (`mutable_eval`).
fn anyWork(dg: *const DeclGen) bool {
    for (0..dg.air.instructions.len) |i| if (isWork(dg, i)) return true;
    return false;
}

/// `State`, `initState`, `updateState`, `stateCtl` and `state_class` when
/// the device holds a variable, snapshots a table or reports §9.7.3 status
/// (either then `mutable_eval`), or keeps a §9.17.3 `$limit` slot (then
/// `advanceIteration`).
pub fn genEntries(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void {
    var held = false;
    for (dg.held_field) |f| held = held or f != null;
    const tables = dg.table_len.len != 0;
    const limits = dg.device.limit_slots.len;
    // §4.5 the operators' fields, kept like the held values.
    const opf = try ops.fields(dg);
    const st = status.hasStatus(dg);
    const rng_state = random.hasState(dg);
    const rng_internal = random.hasInternal(dg);
    // T36: `$bound_step` and `$vera_reject_step` need `run`'s `m` even with
    // no held variable, table, limiter, operator or status (`ops.genAccept`
    // writes the one, the reject request below reads the other).
    const reject = dg.device.kernel.reject_step != null;
    const bound_step = dg.device.kernel.bound_step != null or reject;
    const has_paths = dg.path_sites.len != 0;
    const work = anyWork(dg);
    if (!held and !tables and limits == 0 and opf.len == 0 and !st and !bound_step and !rng_state and !has_paths) {
        if (work) w.print("\npub const mutable_eval = true;\n", .{}) catch return error.OutOfMemory;
        return;
    }
    const p = struct {
        fn f(out: *std.Io.Writer, comptime fmt: []const u8, args: anytype) DeclGen.Error!void {
            out.print(fmt, args) catch return error.OutOfMemory;
        }
    }.f;
    // §9.21.1 the first call of a site captures its samples into `inst`
    // (and, the same way, a status call: `eval`/`q` latch `inst` directly).
    // A work array (`isWork`) is written by every evaluation.
    if (tables or st or work) try p(w, "\npub const mutable_eval = true;\n", .{});
    try p(w, "\n/// §5.10 the held values as last committed (`stateCtl`).\npub const State = struct {{\n", .{});
    if (tables) try p(w, "    table_kept: [{d}]bool = @splat(false),\n", .{dg.table_len.len});
    for (0..limits) |k| try p(w, "    limiter_previous__{d}: f64 = 0.0,\n", .{k});
    for (opf) |o| try p(w, "    {s}: {s} = {s},\n", .{ o.name, o.ty, o.default });
    try ops.genState(dg, w);
    try random.genStateFields(dg, w);
    try paths.genStateFields(dg, w);
    for (dg.held_field, 0..) |field, i| if (field) |f| {
        try p(w, "    {s}: ", .{f});
        try writeType(dg, w, i);
        try p(w, " = ", .{});
        try writeHeldInit(dg, w, i);
        try p(w, ",\n", .{});
    };
    try p(w, "}};\n\n/// Every held value back to its initializer: the start of an analysis.\npub fn initState(_: *const Model, {s}: *Instance) State {{\n", .{if (held or opf.len != 0 or st or rng_state or has_paths) "inst" else "_"});
    for (opf) |o| try p(w, "    inst.{s} = {s};\n", .{ o.name, o.default });
    try random.genInit(dg, w);
    try paths.genInit(dg, w);
    for (dg.held_field, 0..) |field, i| if (field) |f| {
        try p(w, "    inst.{s} = ", .{f});
        try writeHeldInit(dg, w, i);
        try p(w, ";\n", .{});
    };
    // §9.7.3 a latched status is re-initialized like any other variable
    // (§4.6.2: "re-initialized to zero ... at the start of each new analysis").
    if (st) try p(w, "    inst.vera_status__ = 0;\n    inst.vera_status_args__ = @splat(0.0);\n", .{});
    try p(w, "    return .{{}};\n}}\n\n/// §5.10 an accepted point: the body's held values become the instance's.\npub fn updateState(comptime S: type, model: *const Model, inst: *Instance, x: [n_u]f64, {s}: *State, sim: contract.SimState) contract.UpdateResult {{\n", .{if (has_paths) "state" else "_"});
    // A status-only or limiter-only device reads none of these in its own
    // right; `run` (held values, table captures, operators, `$bound_step`,
    // path latches) is what would otherwise, and the status latch reads
    // `inst`. The parameter list stays the contract's either way.
    const runs = tables or held or opf.len != 0 or bound_step or rng_internal or has_paths;
    assert(runs or st or limits != 0 or rng_state); // the early return above
    if (!runs) try p(w, "    _ = .{{ S, model, x, sim }};{s}\n", .{if (st or rng_state) "" else " _ = inst;"});
    // §9.7.3 a latched status: the device stopped, so its state stays put.
    if (st) try p(w, "    if (inst.vera_status__ != 0) return .ok;\n", .{});
    // §9.21.1 a capture an iterate made is kept only at an accepted point:
    // the body runs once more at `x` while a site is uncaptured.
    if (tables) try p(w, "    if (std.mem.findScalar(bool, &inst.table_kept, false) != null) {{\n        _ = run(S, &x, D.zProbe(S, &x), model, inst, sim);\n        inst.table_kept = inst.table_ready;\n    }}\n", .{});
    if (held or opf.len != 0 or bound_step or rng_internal or has_paths) try p(w, "    const m = run(S, &x, D.zProbe(S, &x), model, inst, sim);\n", .{});
    try paths.genStage(dg, w);
    try ops.genAccept(dg, w);
    try random.genAccept(dg, w);
    // VerA's `$vera_reject_step`: in a transient, a retry time before this
    // point rejects it (the old backend's `state.zig`); the host undoes
    // every write this call made (bench/step.zig `step`).
    if (reject) try p(w, "    if (sim.kind == .tran and m.reject_step.val() < sim.t) return .{{ .request_reject_at = m.reject_step.val() }};\n", .{});
    for (dg.held_field, 0..) |field, i| if (field) |f| {
        if (isStr(dg, i) and arrayLen(dg, i) != null)
            try p(w, "    for (&inst.{s}, m.h{d}) |*e, v| e.* = K.str.zStrHeldN({d}, v);\n", .{ f, i, try heldCap(dg, i) })
        else if (isStr(dg, i))
            try p(w, "    inst.{s} = K.str.zStrHeldN({d}, m.h{d});\n", .{ f, try heldCap(dg, i), i })
        else if (dg.held_sites[i]) |sites| {
            // #82: each written site's element, in site order.
            for (0..sites.len) |j| try p(w, "    if (m.h{0d}_w{1d}) inst.{2s}[@intCast(m.h{0d}_k{1d})] = m.h{0d}_v{1d}{3s};\n", .{ i, j, f, if (isInt(dg, i)) "" else ".val()" });
        } else if (isWork(dg, i))
            try p(w, "    _ = &m;\n    {s}\n", .{if ((try workLanes(dg, i)).len == 0)
                try std.fmt.allocPrint(dg.arena, "@memcpy(&inst.{s}, &inst.work{d});", .{ f, i })
            else
                try std.fmt.allocPrint(dg.arena, "for (&inst.{s}, &inst.work{d}) |*h, *e| h.* = e[0];", .{ f, i })})
        else if (arrayLen(dg, i) != null and !isInt(dg, i))
            try p(w, "    for (&inst.{s}, m.h{d}) |*e, v| e.* = v.val();\n", .{ f, i })
        else
            try p(w, "    inst.{s} = m.h{d}{s};\n", .{ f, i, if (isInt(dg, i)) "" else ".val()" });
    };
    // A status-only device's `commit`/`revert` copy nothing: `inst` and
    // `state` would otherwise go unused.
    const copies = tables or held or limits != 0 or opf.len != 0 or rng_state or has_paths;
    try p(w, "    return .ok;\n}}\n\n/// `commit` keeps the instance's held values; `revert` restores them;\n/// `query` is true when the point flipped a `cross`/`above` latch: an\n/// event-held value differs from the accepted one.\npub fn stateCtl(_: *const Model, {s}: *Instance, {s}: *State, op: contract.StateCtlOp) bool {{\n    switch (op) {{\n        .query => return false", .{ if (copies) "inst" else "_", if (copies) "state" else "_" });
    try genQuery(dg, w);
    try p(w, ",\n        .commit => {{\n", .{});
    if (tables) try p(w, "            state.table_kept = inst.table_kept;\n            inst.table_ready = inst.table_kept;\n", .{});
    try paths.genCommit(dg, w);
    for (dg.held_field) |field| if (field) |f| try p(w, "            state.{s} = inst.{s};\n", .{ f, f });
    for (0..limits) |k| try p(w, "            state.limiter_previous__{0d} = inst.limiter_previous__{0d};\n", .{k});
    for (opf) |o| try p(w, "            state.{0s} = inst.{0s};\n", .{o.name});
    try ops.genCommit(dg, w);
    try random.genCommit(dg, w);
    try p(w, "        }},\n        .revert => {{\n", .{});
    try ops.genRevertPre(dg, w);
    if (tables) try p(w, "            inst.table_kept = state.table_kept;\n            inst.table_ready = inst.table_kept;\n", .{});
    for (dg.held_field) |field| if (field) |f| try p(w, "            inst.{s} = state.{s};\n", .{ f, f });
    for (0..limits) |k| try p(w, "            inst.limiter_previous__{0d} = state.limiter_previous__{0d};\n", .{k});
    for (opf) |o| try p(w, "            inst.{0s} = state.{0s};\n", .{o.name});
    try ops.genRevertPost(dg, w);
    try random.genRevert(dg, w);
    try p(w, "        }},\n    }}\n    return false;\n}}\n\npub const state_class: contract.StateClass = .history;\n", .{});
    if (limits == 0) return;
    // §9.17.3 after each Newton iterate, each `$limit` slot's value is the
    // next iterate's previous one (`limit$old`).
    try p(w, "\n/// §9.17.3 an iterate's limited values become the next one's previous ones.\npub fn advanceIteration(comptime S: type, model: *const Model, inst: *Instance, x: [n_u]f64, sim: contract.SimState) void {{\n    const m = run(S, &x, D.zProbe(S, &x), model, inst, sim);\n", .{});
    for (0..limits) |k| try p(w, "    inst.limiter_previous__{0d} = m.l{0d}.val();\n", .{k});
    try p(w, "}}\n", .{});
}

// ---- private ----

/// Per held row, whether it stays held: §3.2 a `prunable` row no
/// evaluation can observe (`Air.Setup.pruneHeld`: written before every
/// read, under card-fixed control) is a local instead. Its slot then starts
/// each evaluation at its type's zero, so only a row whose initializer is
/// that zero is dropped.
/// ponytail: a row with a nonzero initializer stays held; emit the
/// initializer at the local's declaration to drop it too.
fn observable(dg: *DeclGen) DeclGen.Error![]const bool {
    const d = dg.device;
    const keep = try dg.arena.alloc(bool, d.held.len);
    @memset(keep, true);
    var slots: std.ArrayList(Air.Inst.Index) = .empty;
    for (d.held.items(.slot), d.held.items(.count), d.held.items(.init), d.held.items(.prunable)) |slot, count, init, prunable| {
        if (!prunable or !zeroInit(dg, init)) continue;
        for (0..Air.arraySlots(count)) |k| try slots.append(dg.arena, @fromBackingInt(@backingInt(slot) + @as(u32, @intCast(k))));
    }
    if (slots.items.len == 0) return keep;
    const seen = try Air.Setup.pruneHeld(dg.arena, dg.air.*, dg.ip, &Air.call_facts.table.values, slots.items);
    var at: usize = 0;
    for (d.held.items(.count), d.held.items(.init), d.held.items(.prunable), keep) |count, init, prunable, *k| {
        if (!prunable or !zeroInit(dg, init)) continue;
        // An array stays whole when any element is observable.
        k.* = std.mem.findScalar(bool, seen[at..][0..Air.arraySlots(count)], true) != null;
        at += Air.arraySlots(count);
    }
    assert(at == slots.items.len);
    return keep;
}

/// Whether held initializer `init` is its type's zero: none, 0, "", or an
/// aggregate of them.
fn zeroInit(dg: *const DeclGen, init: InternPool.Index) bool {
    if (init == InternPool.Index.undef or init == .none) return true;
    return switch (dg.ip.indexToKey(init)) {
        .float => |x| x == 0 and !std.math.signbit(x),
        .int => |n| n.storage == .small and n.storage.small == 0,
        .str => |t| dg.ip.stringToSlice(t).len == 0,
        .aggregate => |agg| for (agg.elems) |e| {
            if (!zeroInit(dg, e)) break false;
        } else true,
        else => false, // else: no other key is a held initializer
    };
}

/// `dg.table_len`: each `$table_model` call's snapshot site (`args[5]`,
/// 1-based; 0 for a file source) and its `NP * NCOL` samples.
fn planTables(dg: *DeclGen) DeclGen.Error!void {
    var len: std.ArrayList(u32) = .empty;
    const air = dg.air;
    for (air.instructions.items(.tag), air.instructions.items(.data)) |tag, data| {
        if (tag != .call) continue;
        const x = air.extraData(Air.Call, data.ty_pl.payload);
        if (x.data.callee != @backingInt(SysFn.Tag.@"$table_model") or x.data.args_len < 7) continue;
        const args: []const Air.Inst.Ref = @ptrCast(air.extra[x.end..][0..x.data.args_len]);
        const site = intConst(dg, args[5]) orelse continue;
        if (site == 0) continue;
        const n = (intConst(dg, args[1]) orelse 0) * (intConst(dg, args[2]) orelse 0);
        while (len.items.len < site) try len.append(dg.arena, 0);
        len.items[site - 1] = @intCast(n);
    }
    dg.table_len = len.items;
}

/// The non-negative integer constant `ref` reads, or null.
pub fn intConst(dg: *const DeclGen, ref: Air.Inst.Ref) ?usize {
    const i = ref.toInterned() orelse return null;
    return switch (dg.ip.indexToKey(i)) {
        .int => |n| switch (n.storage) {
            .small => |v| if (v >= 0) @intCast(v) else null,
            .big => null, // past any table's size
        },
        else => null, // else: not an integer literal
    };
}

fn isInt(dg: *const DeclGen, i: usize) bool {
    const ty = dg.air.instructions.items(.data)[i].ty;
    return ty != InternPool.Index.real_type and !strings.isStrType(ty);
}

/// Whether held slot `i` is §3.3's string (an `Instance` field of its bytes).
fn isStr(dg: *const DeclGen, i: usize) bool {
    return strings.isStrType(dg.air.instructions.items(.data)[i].ty);
}

/// Held string slot `i`'s field capacity: the most of its row's elements'
/// (`strings.capOf`), so an array's elements share one type.
fn heldCap(dg: *DeclGen, i: usize) DeclGen.Error!u64 {
    const d = dg.device;
    for (d.held.items(.slot), d.held.items(.count)) |slot, count| {
        const s = @backingInt(slot);
        if (i < s or i >= s + Air.arraySlots(count)) continue;
        var cap: u64 = 0;
        for (s..s + Air.arraySlots(count)) |k| cap = @max(cap, try strings.capOf(dg, k));
        return cap;
    }
    unreachable; // `plan` named only held slots
}

/// Writes held slot `i`'s field type: a scalar, or an array's `[n]` of them.
/// The `or` terms of `stateCtl(.query)` (the old `fsmStateCtl`): each
/// event-held value against its accepted twin, only in a device with a
/// `cross` or `above`, whose latches those values are. Strings by text.
fn genQuery(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void {
    const latches = for (dg.op_sites) |site| {
        if (site.kind == .cross or site.kind == .above) break true;
    } else false;
    if (!latches) return;
    const d = dg.device;
    for (d.held.items(.slot), d.held.items(.event)) |slot, event| {
        if (!event) continue;
        const i = @backingInt(slot);
        // A row `pruneHeld` dropped is no field: no evaluation observes it.
        const f = dg.held_field[i] orelse continue;
        if (isStr(dg, i))
            try dg.print(w, " or !std.mem.eql(u8, inst.{s}.get(), state.{s}.get())", .{ f, f })
        else if (arrayLen(dg, i) != null)
            try dg.print(w, " or !std.meta.eql(inst.{s}, state.{s})", .{ f, f })
        else
            try dg.print(w, " or inst.{s} != state.{s}", .{ f, f });
    }
}

fn writeType(dg: *DeclGen, w: *std.Io.Writer, i: usize) DeclGen.Error!void {
    if (isStr(dg, i)) {
        if (arrayLen(dg, i)) |n| w.print("[{d}]", .{n}) catch return error.OutOfMemory;
        return w.print("K.str.ZStrHeldN({d})", .{try heldCap(dg, i)}) catch error.OutOfMemory;
    }
    if (arrayLen(dg, i)) |n| w.print("[{d}]", .{n}) catch return error.OutOfMemory;
    w.writeAll(if (isInt(dg, i)) "i64" else "f64") catch return error.OutOfMemory;
}

/// Writes held slot `i`'s initial value: `writeInit`'s, or an array's
/// elements (`@splat` when they agree, as they do without an initializer).
fn writeHeldInit(dg: *DeclGen, w: *std.Io.Writer, i: usize) DeclGen.Error!void {
    const n = arrayLen(dg, i) orelse return writeInit(dg, w, i);
    var first: std.Io.Writer.Allocating = .init(dg.arena);
    try writeInit(dg, &first.writer, i);
    // A buffer (`Air.arraySlots`) has one slot and no initializer (E1015).
    if (Air.arraySlots(n) != n) return w.print("@splat({s})", .{first.written()}) catch error.OutOfMemory;
    var all: std.Io.Writer.Allocating = .init(dg.arena);
    var same = true;
    for (0..n) |e| {
        var one: std.Io.Writer.Allocating = .init(dg.arena);
        try writeInit(dg, &one.writer, i + e);
        same = same and std.mem.eql(u8, one.written(), first.written());
        all.writer.print("{s}{s}", .{ if (e == 0) "" else ", ", one.written() }) catch return error.OutOfMemory;
    }
    assert(n > 1);
    const r = if (same) w.print("@splat({s})", .{first.written()}) else w.print(".{{ {s} }}", .{all.written()});
    r catch return error.OutOfMemory;
}

/// Writes held slot `i`'s initial value: its row's initializer (an array's
/// element `k`), else the type's zero.
fn writeInit(dg: *DeclGen, w: *std.Io.Writer, i: usize) DeclGen.Error!void {
    const d = dg.device;
    const row, const k = for (d.held.items(.slot), d.held.items(.count), 0..) |slot, count, r| {
        const s = @backingInt(slot);
        if (i >= s and i < s + Air.arraySlots(count)) break .{ r, i - s };
    } else unreachable; // `plan` named only held slots
    var init = d.held.items(.init)[row];
    if (init != InternPool.Index.undef and init != .none) switch (dg.ip.indexToKey(init)) {
        .aggregate => |agg| init = if (k < agg.elems.len) agg.elems[k] else InternPool.Index.undef,
        else => {}, // else: one value for the scalar
    };
    const key = if (init == InternPool.Index.undef or init == .none) InternPool.Key{ .undef = .none } else dg.ip.indexToKey(init);
    if (isStr(dg, i)) {
        // §3.3 the initializer's bytes, "" without one.
        const text = switch (key) {
            .str => |t| dg.ip.stringToSlice(t),
            else => "", // else: no initializer
        };
        w.print("K.str.zStrHeldN({d}, \"", .{try heldCap(dg, i)}) catch return error.OutOfMemory;
        for (text) |c| if (c != 0) w.print("{f}", .{std.zig.fmtString(&.{c})}) catch return error.OutOfMemory;
        return w.writeAll("\")") catch error.OutOfMemory;
    }
    const r = switch (key) {
        .float => |x| if (isInt(dg, i)) w.print("{d}", .{@as(i64, @intFromFloat(@round(x)))}) else w.print("{f}", .{Real{ .x = x }}),
        .int => |n| if (n.storage == .small) (if (isInt(dg, i)) w.print("{d}", .{n.storage.small}) else w.print("{d}.0", .{n.storage.small})) else return dg.fail("a held initializer wider than 64 bits", .{}),
        else => w.writeAll(if (isInt(dg, i)) "0" else "0.0"), // else: no initializer, or one that does not fold
    };
    r catch return error.OutOfMemory;
    assert(i < dg.air.instructions.len);
}
