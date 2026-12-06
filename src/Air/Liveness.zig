//! Which values of an `Air` body are read and which slots are written,
//! whatever backend renders it (Zig's `Air/Liveness.zig`): per instruction
//! whether a live instruction of the main body reads it (`used`), and per
//! `alloc` whether anything writes it (`assigned`). An instruction is live
//! when it runs for what it does (`effect`) or its value is used; the main
//! body alone runs (a derived parameter's tree sits outside it). The spine
//! computes it once (`Compilation/air_passes.zig`); a backend's own view of
//! one rendered body (`codegen/zig/Lanes.zig`) narrows it.
//! Cites: VAMS-2023 §5.7 (assignments), §9.13 (a seed is written back).
//!
//! The data: in, one `Air`; out, two columns over its instructions, one
//! row per `Air.Inst.Index`, written once by `analyze` and read after.
//!
//! Contents:
//! - fields `used`, `assigned`
//! - `pub fn analyze(gpa: Allocator, air: Air) Allocator.Error!Liveness`, `pub fn deinit(l: *Liveness, gpa: Allocator) void`
//! - `pub fn verify(l: Liveness, gpa: Allocator, air: Air) Allocator.Error!?Air.Inst.Index`: the self-check
//! - `pub fn effect(air: Air, tag: Air.Inst.Tag, data: Air.Inst.Data) bool`
//! - `pub fn randomSeedSlot(air: Air, data: Air.Inst.Data) ?Air.Inst.Index`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const SysFn = @import("vams").SysFn;
const InternPool = @import("intern_pool");
const Air = @import("../Air.zig");
const Inst = Air.Inst;

/// Per instruction: a live instruction of the main body reads it.
used: []bool,
/// Per instruction: an `alloc` some `assign` or `eassign` writes, or a
/// §9.13 random call of the main body writes back as its seed.
assigned: []bool,

const Liveness = @This();

/// Computes both columns of `air` on `gpa`; the caller frees with `deinit`.
/// Asserts that `air` is well formed (`Verify`).
pub fn analyze(gpa: Allocator, air: Air) Allocator.Error!Liveness {
    const n = air.instructions.len;
    const reach = try reached(gpa, air);
    defer gpa.free(reach);
    const used = try gpa.alloc(bool, n);
    errdefer gpa.free(used);
    const assigned = try gpa.alloc(bool, n);
    @memset(used, false);
    @memset(assigned, false);
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    for (tags, datas, reach) |tag, data, r| switch (tag) {
        .assign => assigned[@backingInt(data.bin_op.lhs.toIndex().?)] = true,
        .eassign => {
            const x = air.extraData(Air.ElemAssign, data.pl_op.payload).data;
            @memset(assigned[@backingInt(x.base)..][0..Air.arraySlots(x.count)], true);
        },
        .call => if (r) if (randomSeedSlot(air, data)) |slot| {
            assigned[@backingInt(slot)] = true;
        },
        else => {}, // else: no other tag writes a slot
    };
    // Backward from the effects. Operands mostly precede their readers, so
    // a reverse sweep settles in a pass or two; each pass that changes
    // marks a new bit.
    var sweep: usize = 0;
    while (true) : (sweep += 1) {
        assert(sweep <= n);
        var grew = false;
        var i = n;
        while (i > 0) {
            i -= 1;
            if (!reach[i] or !(used[i] or effect(air, tags[i], datas[i]))) continue;
            const ops = Air.operands(air.extra, tags[i], datas[i]);
            for (ops.slice()) |o| if (o.toIndex()) |k| {
                grew = grew or !used[@backingInt(k)];
                used[@backingInt(k)] = true;
            };
        }
        if (!grew) break;
    }
    return .{ .used = used, .assigned = assigned };
}

/// Frees both columns.
pub fn deinit(l: *Liveness, gpa: Allocator) void {
    gpa.free(l.used);
    gpa.free(l.assigned);
    l.* = undefined;
}

/// The self-check (Zig's `Liveness/Verify.zig`): checks `l.used` against
/// its definition, instruction by instruction, rather than rerunning the
/// sweep: a value is used exactly when a live reached instruction reads it.
/// A body is acyclic, so that equation has one solution. Returns the first
/// instruction whose mark breaks it (a dead read marked used, or a live
/// read left unmarked), null when every mark holds. Scratch on `gpa`.
pub fn verify(l: Liveness, gpa: Allocator, air: Air) Allocator.Error!?Inst.Index {
    const n = air.instructions.len;
    assert(l.used.len == n);
    const reach = try reached(gpa, air);
    defer gpa.free(reach);
    const read = try gpa.alloc(bool, n);
    defer gpa.free(read);
    @memset(read, false);
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    for (tags, datas, reach, l.used) |tag, data, r, u| {
        if (!r or !(u or effect(air, tag, data))) continue;
        const ops = Air.operands(air.extra, tag, data);
        for (ops.slice()) |o| if (o.toIndex()) |k| {
            read[@backingInt(k)] = true;
        };
    }
    for (read, l.used, 0..) |want, got, i| if (want != got) return @fromBackingInt(@as(u32, @intCast(i)));
    return null;
}

/// Whether an instruction runs for what it does, not for its value: control,
/// an assignment, a call that changes what a later evaluation sees (a §9.13
/// draw, a §4.5 operator the Zig backend's `ops.zig` keeps, a §9.7.3
/// `$fatal`/`$error` latched `core`-side, whose input `updateState`/`eval`/`q`
/// read from `core` even where only a print reads its value). A §9.4 print
/// or the rest of §9.7's tasks run in the device's display phase, so they
/// do not run in `core` for their own sake; nor does a §9.5 file call,
/// which a recording device never performs (its value is its type's zero).
pub fn effect(air: Air, tag: Inst.Tag, data: Inst.Data) bool {
    return switch (tag) {
        .block, .loop, .cond_br, .br, .repeat, .ret, .assign, .eassign, .path_prev, .path_acc => true,
        .call => {
            const callee = air.extraData(Air.Call, data.ty_pl.payload).data.callee;
            // §12.32 a user system function or task crosses to the VPI host.
            if (callee > max_sysfn_tag) return true;
            const fn_tag: SysFn.Tag = @fromBackingInt(@intCast(callee));
            if (fn_tag == .transition or fn_tag == .slew or fn_tag == .@"idt$hold" or fn_tag == .idtmod or fn_tag == .last_crossing or fn_tag == .absdelay) return true;
            // §4.5.11/§4.5.12 a filter's input feeds its history.
            switch (fn_tag) {
                .laplace_zd, .laplace_zp, .laplace_nd, .laplace_np, .zi_zd, .zi_zp, .zi_nd, .zi_np => return true,
                else => {}, // else: not a filter
            }
            // §5.10.3 an event records its input for `updateState`.
            if (fn_tag == .cross or fn_tag == .above or fn_tag == .timer) return true;
            if (fn_tag == .@"$fatal" or fn_tag == .@"$error") return true;
            return switch (SysFn.get(fn_tag).family) {
                .random => true,
                else => false, // else: a value, or a task of another phase
            };
        },
        else => false, // else: a value
    };
}

/// §9.13 the `alloc` slot a `.random` call's inout seed writes back to
/// (`args[0]` is a `.load` of that slot), or null for an omitted, constant,
/// or parameter seed.
pub fn randomSeedSlot(air: Air, data: Inst.Data) ?Inst.Index {
    const x = air.extraData(Air.Call, data.ty_pl.payload);
    if (x.data.callee > max_sysfn_tag or x.data.args_len == 0) return null;
    const fn_tag: SysFn.Tag = @fromBackingInt(@intCast(x.data.callee));
    if (SysFn.get(fn_tag).family != .random) return null;
    const arg0: Inst.Ref = @fromBackingInt(air.extra[x.end]);
    const ld = arg0.toIndex() orelse return null;
    const tags = air.instructions.items(.tag);
    if (tags[@backingInt(ld)] != .load) return null;
    const slot = air.instructions.items(.data)[@backingInt(ld)].un_op.toIndex() orelse return null;
    assert(tags[@backingInt(slot)] == .alloc);
    return slot;
}

// ---- private ----

const max_sysfn_tag = std.math.maxInt(@typeInfo(SysFn.Tag).@"enum".tag_type);

/// Per instruction: it sits in the main body or a body nested in it.
fn reached(gpa: Allocator, air: Air) Allocator.Error![]bool {
    const reach = try gpa.alloc(bool, air.instructions.len);
    @memset(reach, false);
    markReach(air, air.mainBody(), reach, 0);
    return reach;
}

/// Marks every instruction of `insts` and of the bodies nested in it. Each
/// instruction sits in one body, and bodies nest at most `nesting_max` deep.
fn markReach(air: Air, insts: []const Inst.Index, reach: []bool, depth: u32) void {
    assert(depth <= Air.nesting_max);
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    for (insts) |inst| {
        const i = @backingInt(inst);
        assert(!reach[i]);
        reach[i] = true;
        const bs = Air.bodies(air, tags[i], datas[i]);
        for (bs.slice()) |b| markReach(air, b, reach, depth + 1);
    }
}

/// `%0 = probe 0, %1 = fmul(%0, 2.0)` (dead), `%2 = alloc`, `assign(%2, %0)`,
/// `%4 = load(%2)`, `ret(%4)`.
fn buildDeadRead(gpa: Allocator) Allocator.Error!struct { air: Air, p: Inst.Index, mul: Inst.Index, s: Inst.Index, ld: Inst.Index } {
    var b = try Air.Builder.init(gpa);
    defer b.deinit(gpa);
    const p = try b.addInst(gpa, .{ .tag = .probe, .data = .{ .ty_index = .{ .ty = .real_type, .index = 0 } } });
    const mul = try b.addBinOp(gpa, .fmul, .fromIndex(p), .fromIntern(InternPool.Index.two_real));
    const s = try b.addInst(gpa, .{ .tag = .alloc, .data = .{ .ty = .real_type } });
    const a = try b.addBinOp(gpa, .assign, .fromIndex(s), .fromIndex(p));
    const ld = try b.addUnOp(gpa, .load, .fromIndex(s));
    const ret = try b.addUnOp(gpa, .ret, .fromIndex(ld));
    const air = try b.finish(gpa, &.{ p, mul, s, a, ld, ret });
    return .{ .air = air, .p = p, .mul = mul, .s = s, .ld = ld };
}

test "Liveness: a value only a dead instruction reads is unused; the self-check names a planted dead read" {
    // Oracle: the hand-traced liveness of `buildDeadRead`'s body, and
    // `verify`'s per-instruction equation, which shares no sweep with `analyze`.
    const gpa = std.testing.allocator;
    const t = try buildDeadRead(gpa);
    var air = t.air;
    defer air.deinit(gpa);
    var l = try analyze(gpa, air);
    defer l.deinit(gpa);
    try std.testing.expect(l.used[@backingInt(t.p)]); // `assign` reads it
    try std.testing.expect(!l.used[@backingInt(t.mul)]); // nothing reads it
    try std.testing.expect(l.used[@backingInt(t.s)] and l.used[@backingInt(t.ld)]);
    try std.testing.expect(l.assigned[@backingInt(t.s)]);
    try std.testing.expectEqual(@as(?Inst.Index, null), try l.verify(gpa, air));
    // Plant a dead read: `%1` marked used, though nothing reads it.
    l.used[@backingInt(t.mul)] = true;
    try std.testing.expectEqual(@as(?Inst.Index, t.mul), try l.verify(gpa, air));
    l.used[@backingInt(t.mul)] = false;
    // And a live read left unmarked.
    l.used[@backingInt(t.p)] = false;
    try std.testing.expectEqual(@as(?Inst.Index, t.p), try l.verify(gpa, air));
}

test "Liveness: every allocation failure is freed" {
    const gpa = std.testing.allocator;
    const t = try buildDeadRead(gpa);
    var air = t.air;
    defer air.deinit(gpa);
    try std.testing.checkAllAllocationFailures(gpa, struct {
        fn run(a: Allocator, x: Air) !void {
            var l = try analyze(a, x);
            l.deinit(a);
        }
    }.run, .{air});
}
