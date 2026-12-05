//! CP4: the card computed once. `Air.Setup.invariance` names the values
//! that are the same at every solve of one card; `plan` keeps those this
//! backend can compute in `setup` (`hoist`: no array, string slot, held
//! slot, loop or probe in what they read or in the control they sit under).
//! Every evaluation body (`core`, `say`, the display body) reads a used
//! hoisted value as a leaf, `Model.su.r[k]` or `Model.su.i[k]`, numbered in
//! the order the bodies first write one; `setup` is the main body once more
//! with those values as its roots, each stored after its statement. A noise
//! body's Air zeroes some addends (`noise.zig` `linearAir`), so it reads
//! only the hoisted values no zeroed instruction reaches (`leavesOf`).
//! Cites: VAMS-2023 §2.9, §3.4 (the card), §4.4 (a probe varies).
//!
//! Contents:
//! - `pub const none: u32`
//! - `pub fn plan(dg: *DeclGen) DeclGen.Error!void`
//! - `pub fn leavesOf(dg: *DeclGen, other: Air) DeclGen.Error![]const bool`
//! - `pub fn leaf(f: *Function, inst: Air.Inst.Index) DeclGen.Error!void`
//! - `pub fn store(f: *Function, inst: Air.Inst.Index) DeclGen.Error!void`
//! - `pub fn genBody(dg: *DeclGen) DeclGen.Error![]const u8`
//! - `pub fn genModelFields(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genEntries(dg: *DeclGen, w: *std.Io.Writer, body: []const u8) DeclGen.Error!void`
//! - `pub fn declared(dg: *const DeclGen) bool`, `pub fn cardGuards(guards: []const Air.Float.Guard) bool`

const std = @import("std");
const assert = std.debug.assert;
const Air = @import("air");
const InternPool = @import("intern_pool");
const SysFn = @import("vams").SysFn;
const DeclGen = @import("DeclGen.zig");
const Function = @import("Function.zig");
const Liveness = @import("Liveness.zig");
const array = @import("array.zig");
const strings = @import("strings.zig");
const Inst = Air.Inst;
const Ref = Inst.Ref;
const Error = DeclGen.Error;

/// No `Model.su` slot (`DeclGen.su_idx`).
pub const none: u32 = std.math.maxInt(u32);

/// Fills `dg.hoist` (per instruction: the evaluation bodies read it from
/// `Model.su`), `dg.setup_ctl` (its control is the card's and `setup` can
/// spell it) and `dg.su_idx` (all `none`; `leaf` numbers them). A value is
/// hoisted when it is invariant and placeable (`Air.Setup`), clean, outside
/// every loop, reads the card (a value of constants alone is a literal
/// LLVM folds, as the old `prove/setup.zig` `candidate` leaves it), and is
/// a lane-free real or integer. A device with §9.21 tables hoists nothing:
/// they sample on the first actual evaluation (the old `planSetup`).
pub fn plan(dg: *DeclGen) Error!void {
    const air = dg.air.*;
    const n = air.instructions.len;
    dg.hoist = try dg.arena.alloc(bool, n);
    @memset(dg.hoist, false);
    dg.su_idx = try dg.arena.alloc(u32, n);
    @memset(dg.su_idx, none);
    const ctl = try dg.arena.alloc(bool, n);
    dg.setup_ctl = ctl;
    @memset(ctl, false);
    if (dg.table_len.len != 0) return;
    var w: Walk = .{
        .dg = dg,
        .clean = try dg.arena.alloc(bool, n),
        .ctl = ctl,
        .in_loop = try dg.arena.alloc(bool, n),
        .bad_loop = try dg.arena.alloc(bool, n),
        .poison = try dg.arena.alloc(bool, n + 1),
    };
    @memset(w.clean, true);
    @memset(w.bad_loop, false);
    // Each outer pass only clears `clean` bits or sets `bad_loop` bits.
    var outer: usize = 0;
    while (true) : (outer += 1) {
        assert(outer <= 2 * n + 1);
        @memset(ctl, false);
        @memset(w.in_loop, false);
        @memset(w.poison, false);
        w.blocks.clearRetainingCapacity();
        w.loops.clearRetainingCapacity();
        w.grew = false;
        try w.body(air.mainBody(), true, 0);
        const cleared = try settleClean(dg, w.clean, ctl);
        if (!cleared and !w.grew) break;
    }
    const card = try readsCard(dg);
    var inv = try Air.Setup.invariance(dg.gpa, air, dg.ip, &@import("sema").call_facts.table);
    defer inv.deinit(dg.gpa);
    for (air.instructions.items(.tag), 0..) |tag, i| {
        // A value `block` is clean for its readers; `genBlock` writes it whole.
        if (!ctl[i] or !w.clean[i] or w.in_loop[i] or !card[i] or tag == .arg or tag == .block) continue;
        if (!inv.invariant.isSet(i) or !inv.placeable.isSet(i)) continue;
        const ty = air.typeOfIndex(dg.ip, @fromBackingInt(@as(u32, @intCast(i))));
        if (ty == .none or (ty != InternPool.Index.real_type and !Function.isInt(dg.ip, ty))) continue;
        if (!dg.live.mask(@intCast(i)).isZero()) continue;
        dg.hoist[i] = true;
    }
}

/// The hoisted values of `dg.air` that `other` (the same instructions, some
/// operands zeroed: `noise.linearAir`) computes alike: no instruction whose
/// data differs reaches them.
pub fn leavesOf(dg: *DeclGen, other: Air) Error![]const bool {
    const air = dg.air.*;
    const n = air.instructions.len;
    assert(other.instructions.len == n);
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    const odatas = other.instructions.items(.data);
    const dirty = try dg.arena.alloc(bool, n);
    for (dirty, datas, odatas) |*d, a, b| d.* = !std.mem.eql(u8, std.mem.asBytes(&a), std.mem.asBytes(&b));
    // Each pass only sets bits.
    var pass: usize = 0;
    var changed = true;
    while (changed) : (pass += 1) {
        assert(pass <= n + 1);
        changed = false;
        for (tags, datas, 0..) |tag, data, i| {
            const target: ?usize, const from = switch (tag) {
                .assign => .{ @backingInt(data.bin_op.lhs.toIndex().?), dirty[i] or refDirty(dirty, data.bin_op.rhs) },
                .br => .{ @backingInt(data.br.block_inst), dirty[i] or refDirty(dirty, data.br.operand) },
                .load => .{ i, if (data.un_op.toIndex()) |s| dirty[@backingInt(s)] else false },
                .alloc, .block, .loop, .cond_br, .repeat, .ret => .{ null, false },
                else => blk: { // else: any other value: dirty when an operand is
                    var ops: Liveness.Operands = .{};
                    ops.collect(air, tag, data, null, null);
                    var any = false;
                    for (ops.slice()) |r| any = any or refDirty(dirty, r);
                    break :blk .{ i, any };
                },
            };
            const t = target orelse continue;
            if (from and !dirty[t]) {
                dirty[t] = true;
                changed = true;
            }
        }
    }
    const leaves = try dg.arena.alloc(bool, n);
    for (leaves, dg.hoist, dirty) |*l, h, d| l.* = h and !d;
    return leaves;
}

fn refDirty(dirty: []const bool, ref: Ref) bool {
    const i = ref.toIndex() orelse return false;
    return dirty[@backingInt(i)];
}

/// Writes used hoisted value `inst` of an evaluation body: its `Model.su`
/// field, numbered at first use.
pub fn leaf(f: *Function, inst: Inst.Index) Error!void {
    const dg = f.dg;
    const i = @backingInt(inst);
    assert(f.phase != .setup);
    assert(dg.hoist[i]);
    f.uses.model = true;
    const int = Function.isInt(dg.ip, dg.air.typeOfIndex(dg.ip, inst));
    if (dg.su_idx[i] == none) {
        const k = if (int) &dg.su_n_i else &dg.su_n_r;
        dg.su_idx[i] = k.*;
        k.* += 1;
        try dg.su_vals.append(dg.arena, inst);
    }
    if (int) return f.print("model.su.i[{d}]", .{dg.su_idx[i]});
    try f.print("S.con(model.su.r[{d}])", .{dg.su_idx[i]});
}

/// In `setup`, after value `inst`'s `const v<i> = ...;`: its store, when an
/// evaluation body reads it.
pub fn store(f: *Function, inst: Inst.Index) Error!void {
    assert(f.phase == .setup);
    const dg = f.dg;
    const i = @backingInt(inst);
    const k = dg.su_idx[i];
    if (k == none) return;
    if (Function.isInt(dg.ip, dg.air.typeOfIndex(dg.ip, inst))) return f.print(" model.su.i[{d}] = v{d};", .{ k, i });
    try f.print(" model.su.r[{d}] = (v{d}).val();", .{ k, i });
}

/// `setup`'s statements: the main body with the leaves the evaluation
/// bodies read (`su_vals`) as roots; empty when they read none. Fails when
/// it would read the solution, the instance or the simulator.
pub fn genBody(dg: *DeclGen) Error![]const u8 {
    if (dg.su_vals.items.len == 0) return "";
    const n = dg.air.instructions.len;
    const roots = try dg.arena.alloc(bool, n);
    @memset(roots, false);
    for (dg.su_vals.items) |v| roots[@backingInt(v)] = true;
    const eval_live = dg.live;
    dg.live = try Liveness.init(dg.arena, dg.air.*, dg.nU(), .{
        .phase = .setup,
        .ip = dg.ip,
        .roots = roots,
        .arrays = dg.device.arrays.items,
        .ctl = dg.setup_ctl,
    });
    defer dg.live = eval_live;
    for (dg.su_vals.items) |v| assert(dg.live.used[@backingInt(v)]);
    var body: std.Io.Writer.Allocating = .init(dg.arena);
    var f: Function = .{ .dg = dg, .w = &body.writer, .phase = .setup };
    try f.genBody(dg.air.mainBody());
    if (f.uses.x or f.uses.inst or f.uses.sim) return dg.fail("`setup` reads the {s}", .{if (f.uses.x) "solution" else if (f.uses.inst) "instance" else "simulator state"});
    return body.written();
}

/// Whether the device declares `Setup`/`setup`: a body reads a hoisted
/// value, or (CP6) the versioned unit's box tests a card parameter.
pub fn declared(dg: *const DeclGen) bool {
    return dg.su_vals.items.len != 0 or cardGuards(dg.guards orelse &.{});
}

/// Whether `guards` test a card parameter (`setup` computes their bit).
pub fn cardGuards(guards: []const Air.Float.Guard) bool {
    for (guards) |g| if (g.leaf == .arg) return true;
    return false;
}

/// `Model`'s `su` and `su_ok`, before `given__`, when `setup` is declared.
pub fn genModelFields(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    if (!declared(dg)) return;
    try dg.layTerm(.model, "Setup");
    try dg.layTerm(.model, su_ok_type);
    try dg.print(w,
        \\    /// The solve-invariant values `setup` fills and `eval` reads.
        \\    su: Setup = .{{}},
        \\    /// Set by `setup`; `core` asserts it, so a forgotten `setup` panics
        \\    /// (safe builds of a program with `contract.validating`; else `void`).
        \\    su_ok: {s} = if (std.debug.runtime_safety and contract.validating) false else {{}},
        \\
    , .{su_ok_type});
}

const su_ok_type = "if (std.debug.runtime_safety and contract.validating) bool else void";

/// `Setup`, `setup_simparams` and `setup` (`body`, from `genBody`).
pub fn genEntries(dg: *DeclGen, w: *std.Io.Writer, body: []const u8) Error!void {
    if (!declared(dg)) return;
    assert((body.len != 0) == (dg.su_vals.items.len != 0));
    const guards = dg.guards orelse &.{};
    const card = cardGuards(guards);
    try dg.print(w, "\n/// Solve-invariant values: functions of `Model` (its card and\n/// `temperature__`) only, which `eval` would otherwise recompute at\n/// every Newton iterate. `setup` fills them; until it runs the reals\n/// are NaN.\npub const Setup = struct {{\n", .{});
    if (dg.su_n_r != 0) try dg.print(w, "    r: [{d}]f64 = @splat(std.math.nan(f64)),\n", .{dg.su_n_r});
    if (dg.su_n_i != 0) try dg.print(w, "    i: [{d}]i64 = @splat(0),\n", .{dg.su_n_i});
    // CP6: the card's half of the versioned unit's box, 0 (strict) until `setup`.
    if (card) try dg.print(w, "    box: u1 = 0,\n", .{});
    try dg.print(w, "}};\n", .{});
    var tail: std.Io.Writer.Allocating = .init(dg.arena);
    if (card) {
        try dg.print(&tail.writer, "\n    model.su.box = ", .{});
        var k: usize = 0;
        for (guards) |g| {
            if (g.leaf != .arg) continue;
            if (k != 0) try dg.print(&tail.writer, " & ", .{});
            k += 1;
            try dg.guard(&tail.writer, g);
        }
        try dg.print(&tail.writer, ";", .{});
    }
    // §9.15 a `$simparam` is never solve-invariant (`sema.call_facts`), so
    // `setup` reads none.
    try dg.print(w, "\n/// §9.15 the `$simparam` names `setup` reads.\npub const setup_simparams = [_][]const u8{{}};\n", .{});
    try dg.print(w, "\n/// Fill `model.su`: after `derive`, and again after every write to\n/// `Model`. Once per Model row.\npub fn setup(comptime S: type, model: *Model) void {{\n    @setFloatMode(.strict);{s}{s}{s}\n    if (std.debug.runtime_safety and contract.validating) model.su_ok = true;\n}}\n", .{
        if (DeclGen.namesIdent(body, "S")) "" else "\n    _ = S;",
        body,
        tail.written(),
    });
}

// ---- private ----

/// `plan`'s control walk: `ctl[i]` when instruction `i` runs under control
/// `setup` can spell: every `if` around it on a `clean` condition, no
/// jump out of an unclean region to a block around it before it (`poison`,
/// per block; `poison[n]`: a return), and every loop around it good. A
/// loop is bad (`bad_loop`, kept across passes) once a jump inside it sits
/// in an unclean region: its trip count is then not the card's.
const Walk = struct {
    dg: *DeclGen,
    clean: []bool,
    ctl: []bool,
    in_loop: []bool,
    bad_loop: []bool,
    poison: []bool,
    blocks: std.ArrayList(u32) = .empty,
    loops: std.ArrayList(u32) = .empty,
    /// A loop turned bad this pass.
    grew: bool = false,

    /// Recursion is bounded by `Air.nesting_max`.
    fn body(w: *Walk, insts: []const Inst.Index, ok: bool, depth: u32) Error!void {
        assert(depth <= Air.nesting_max + 1);
        const air = w.dg.air;
        const n = air.instructions.len;
        for (insts) |inst| {
            const i = @backingInt(inst);
            var here = ok and !w.poison[n];
            for (w.blocks.items) |b| here = here and !w.poison[b];
            w.ctl[i] = here;
            w.in_loop[i] = w.loops.items.len != 0;
            const data = air.instructions.items(.data)[i];
            switch (air.instructions.items(.tag)[i]) {
                .block => {
                    const x = air.extraData(Air.Block, data.ty_pl.payload);
                    try w.blocks.append(w.dg.arena, i);
                    defer _ = w.blocks.pop();
                    // A value `block` `setup` writes is written whole: every
                    // `br` to it carries a value `setup` computes.
                    const whole = data.ty_pl.ty == .none or w.clean[i];
                    try w.body(air.body(x.end, x.data.body_len), here and whole, depth + 1);
                },
                .loop => {
                    const x = air.extraData(Air.Block, data.ty_pl.payload);
                    try w.loops.append(w.dg.arena, i);
                    defer _ = w.loops.pop();
                    try w.body(air.body(x.end, x.data.body_len), here and !w.bad_loop[i], depth + 1);
                },
                .cond_br => {
                    const x = air.extraData(Air.CondBr, data.pl_op.payload);
                    const c = here and refClean(w.clean, data.pl_op.operand);
                    try w.body(air.body(x.end, x.data.then_body_len), c, depth + 1);
                    try w.body(air.body(x.end + x.data.then_body_len, x.data.else_body_len), c, depth + 1);
                },
                .br, .repeat, .ret => if (!here) {
                    switch (air.instructions.items(.tag)[i]) {
                        .br => w.poison[@backingInt(data.br.block_inst)] = true,
                        .ret => w.poison[n] = true,
                        else => {}, // else: a `repeat` leaves no block
                    }
                    for (w.loops.items) |l| if (!w.bad_loop[l]) {
                        w.bad_loop[l] = true;
                        w.grew = true;
                    };
                },
                else => {}, // else: no nested body, no jump
            }
        }
    }
};

/// Per instruction: its value reads the card (an `arg`, an invariant
/// call, or a slot some write of which does), so it is no literal.
fn readsCard(dg: *DeclGen) Error![]bool {
    const air = dg.air.*;
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    const n = tags.len;
    const card = try dg.arena.alloc(bool, n);
    @memset(card, false);
    // Each pass only sets bits.
    var pass: usize = 0;
    var changed = true;
    while (changed) : (pass += 1) {
        assert(pass <= n + 1);
        changed = false;
        for (tags, datas, 0..) |tag, data, i| {
            if (card[i]) continue;
            const reads = switch (tag) {
                .arg => true,
                .call => blk: {
                    const x = air.extraData(Air.Call, data.ty_pl.payload);
                    if (x.data.callee <= std.math.maxInt(@typeInfo(SysFn.Tag).@"enum".tag_type)) switch (@as(SysFn.Tag, @fromBackingInt(@intCast(x.data.callee)))) {
                        .@"$temperature", .@"$vt", .@"$param_given", .@"$port_connected" => break :blk true,
                        else => {}, // else: by its arguments
                    } else break :blk true;
                    for (air.extra[x.end..][0..x.data.args_len]) |r| if ((@as(Ref, @fromBackingInt(r))).toIndex()) |o| if (card[@backingInt(o)]) break :blk true;
                    break :blk false;
                },
                .assign => blk: {
                    const r = data.bin_op.rhs.toIndex() orelse break :blk false;
                    if (!card[@backingInt(r)]) break :blk false;
                    const s = @backingInt(data.bin_op.lhs.toIndex().?);
                    if (!card[s]) {
                        card[s] = true;
                        changed = true;
                    }
                    break :blk false;
                },
                .load => if (data.un_op.toIndex()) |s| card[@backingInt(s)] else false,
                .br => blk: {
                    const r = data.br.operand.toIndex() orelse break :blk false;
                    const b = @backingInt(data.br.block_inst);
                    if (card[@backingInt(r)] and !card[b]) {
                        card[b] = true;
                        changed = true;
                    }
                    break :blk false;
                },
                .alloc, .block, .loop, .cond_br, .repeat, .ret => false,
                else => blk: { // else: any other value: card when an operand is
                    var ops: Liveness.Operands = .{};
                    ops.collect(air, tag, data, null, null);
                    for (ops.slice()) |r| if (r.toIndex()) |o| if (card[@backingInt(o)]) break :blk true;
                    break :blk false;
                },
            };
            if (reads) {
                card[i] = true;
                changed = true;
            }
        }
    }
    return card;
}

/// The greatest fixpoint of `clean` under `ctl`: a value `setup` can
/// compute from the card alone. Returns whether any bit cleared.
fn settleClean(dg: *DeclGen, clean: []bool, ctl: []const bool) Error!bool {
    const air = dg.air.*;
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    const n = tags.len;
    // Per slot: every write is an `assign` of a clean value under `ctl`;
    // per value `block`: every `br` to it likewise (`?:`, `MAX`).
    const slot_ok = try dg.arena.alloc(bool, n);
    var any = false;
    var pass: usize = 0;
    var changed = true;
    while (changed) : (pass += 1) {
        assert(pass <= n + 1);
        changed = false;
        @memset(slot_ok, true);
        for (tags, datas, 0..) |tag, data, a| switch (tag) {
            .assign => {
                const s = @backingInt(data.bin_op.lhs.toIndex().?);
                slot_ok[s] = slot_ok[s] and ctl[a] and refClean(clean, data.bin_op.rhs);
            },
            .call => if (Liveness.randomSeedSlot(air, data)) |s| {
                slot_ok[@backingInt(s)] = false;
            },
            .br => {
                const b = @backingInt(data.br.block_inst);
                slot_ok[b] = slot_ok[b] and ctl[a] and refClean(clean, data.br.operand);
            },
            else => {}, // else: writes no slot
        };
        for (tags, datas, 0..) |tag, data, i| {
            if (!clean[i]) continue;
            if (!ctl[i] or !valueClean(dg, clean, slot_ok, tag, data, @intCast(i))) {
                clean[i] = false;
                changed = true;
                any = true;
            }
        }
    }
    return any;
}

/// Whether value `i` reads only the card, through what `setup` spells.
fn valueClean(dg: *DeclGen, clean: []const bool, slot_ok: []const bool, tag: Inst.Tag, data: Inst.Data, i: u32) bool {
    const air = dg.air.*;
    if (dg.fuse[i] != .none) return false;
    if (tag == .arg) return true;
    if (strings.isStrType(air.typeOfIndex(dg.ip, @fromBackingInt(i)))) return false;
    switch (tag) {
        .block => return data.ty_pl.ty != .none and slot_ok[i],
        .probe, .alloc, .loop, .cond_br, .br, .repeat, .ret, .assign, .eload, .eassign, .anew, .store, .fload, .iload, .path_prev, .path_acc => return false,
        // §4.2.4 a zero integer modulus stops the process: in the evaluation that runs it.
        .imod => return false,
        .load => {
            const s = @backingInt(data.un_op.toIndex() orelse return false);
            if (air.instructions.items(.tag)[s] != .alloc or !slot_ok[s]) return false;
            const sty = air.instructions.items(.data)[s].ty;
            if (sty != InternPool.Index.real_type and !Function.isInt(dg.ip, sty)) return false;
            return array.base(dg, s) == null and dg.held_field[s] == null;
        },
        .call => {
            const x = air.extraData(Air.Call, data.ty_pl.payload);
            if (x.data.callee > std.math.maxInt(@typeInfo(SysFn.Tag).@"enum".tag_type)) return false;
            if (Liveness.effect(air, tag, data)) return false;
            switch (SysFn.get(@fromBackingInt(@intCast(x.data.callee))).family) {
                .math, .query, .convert => {},
                else => return false, // else: a task, a draw, an operator, a kernel, a string
            }
            for (air.extra[x.end..][0..x.data.args_len]) |a| if (!refClean(clean, @fromBackingInt(a))) return false;
            return true;
        },
        else => {}, // else: a pure value, by its operands
    }
    var ops: Liveness.Operands = .{};
    ops.collect(air, tag, data, null, null);
    for (ops.slice()) |r| if (!refClean(clean, r)) return false;
    return true;
}

fn refClean(clean: []const bool, ref: Ref) bool {
    const i = ref.toIndex() orelse return true;
    return clean[@backingInt(i)];
}
