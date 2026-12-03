//! §5.6.1.2 path-integrated reactive latches (`path_prev`, `path_acc`):
//! each `path_prev` reads `Instance.pb__<k>` (the operand's value at the last
//! accepted point) and stages its operand into `State.wb__<k>`; each
//! `path_acc` reads `Instance.pq__<k>` (the sum of committed increments) and
//! stages its operand into `State.wq__<k>`. `stateCtl(.commit)` latches
//! `pb = wb`, `pq += wq`, `wq = 0`; `.revert` leaves `pb` and `pq` untouched
//! because `updateState` stages only into `State`.
//! Cites: VAMS-2023 §5.6.1.2 (charge in capacitance form), §4.5 (accepted
//! points and rejected steps).
//!
//! Contents:
//! - `pub const Kind = enum(u8) { prev, acc }`
//! - `pub const Site = struct { inst, operand, slot, kind }`
//! - `pub fn plan(dg: *DeclGen) DeclGen.Error!void`
//! - `pub fn genInstanceFields(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genStateFields(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genInit(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genCoreFields(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genDecls(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genReturn(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genInst(f: *Function, inst: Air.Inst.Index, tag: Air.Inst.Tag, data: Air.Inst.Data) DeclGen.Error!void`
//! - `pub fn genStage(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genCommit(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Air = @import("air");
const DeclGen = @import("DeclGen.zig");
const Function = @import("Function.zig");
const Error = DeclGen.Error;

/// Which latch family a `Site` belongs to.
pub const Kind = enum(u8) { prev, acc };

/// One path-latch instruction in `Air` order: its index in `dg.path_sites`
/// names its `Core(S)` field (`pl<k>`); `slot` names its `Instance`/`State`
/// field within its family (`pb__<slot>`/`wb__<slot>` or `pq__<slot>`/`wq__<slot>`).
pub const Site = struct {
    inst: Air.Inst.Index,
    operand: Air.Inst.Ref,
    slot: u32,
    kind: Kind,
};

comptime {
    assert(@sizeOf(Site) == 16);
}

/// Fills `dg.path_sites` with every `.path_prev` and `.path_acc` instruction
/// in `dg.air`, in instruction order.
pub fn plan(dg: *DeclGen) Error!void {
    const air = dg.air;
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    assert(tags.len == datas.len);
    var sites: std.ArrayList(Site) = .empty;
    var prev_n: u32 = 0;
    var acc_n: u32 = 0;
    for (tags, datas, 0..) |tag, data, i| {
        if (tag != .path_prev and tag != .path_acc) continue;
        const kind: Kind = if (tag == .path_prev) .prev else .acc;
        const slot = if (kind == .prev) prev_n else acc_n;
        if (kind == .prev) prev_n += 1 else acc_n += 1;
        try sites.append(dg.arena, .{
            .inst = @fromBackingInt(@intCast(i)),
            .operand = data.un_op,
            .slot = slot,
            .kind = kind,
        });
    }
    dg.path_sites = sites.items;
    assert(prev_n + acc_n == dg.path_sites.len);
    assert(dg.path_sites.len <= tags.len);
}

/// `Instance`'s latch fields (`pb__<k>`, `pq__<k>`), each accounted for K6.
pub fn genInstanceFields(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.path_sites) |s| {
        dg.lay(.instance, 8);
        try dg.print(w, "    {s}__{d}: f64 = 0.0,\n", .{ fieldPrefix(s.kind), s.slot });
    }
}

/// `State`'s staged twins (`wb__<k>`, `wq__<k>`).
pub fn genStateFields(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.path_sites) |s| {
        try dg.print(w, "    {s}__{d}: f64 = 0.0,\n", .{ stagePrefix(s.kind), s.slot });
    }
}

/// `initState`: resets every `Instance` latch to 0.0 at the start of an analysis.
pub fn genInit(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.path_sites) |s| {
        try dg.print(w, "    inst.{s}__{d} = 0.0;\n", .{ fieldPrefix(s.kind), s.slot });
    }
}

/// `Core(S)`'s staged-operand fields (`pl<k>`).
pub fn genCoreFields(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.path_sites, 0..) |s, k| {
        try dg.print(w, " pl{d}: F.zOf(S, 0x{f}),", .{ k, dg.live.maskOf(s.operand) });
    }
}

/// `core`'s locals for the staged operands, declared before the body.
pub fn genDecls(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.path_sites, 0..) |s, k| {
        const m = dg.live.maskOf(s.operand);
        try dg.print(w, "\n    var pl{0d}: F.zOf(S, 0x{1f}) = F.zTo(S, 0x{1f}, S.con(0.0)); _ = &pl{0d};", .{ k, m });
    }
}

/// `core`'s `return` entries for the staged operands.
pub fn genReturn(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (0..dg.path_sites.len) |k| {
        try dg.print(w, " .pl{0d} = pl{0d},", .{k});
    }
}

/// Writes one `.path_prev` or `.path_acc` instruction: in `core` stages its
/// operand into `pl<k>` and reads `Instance.pb__`/`pq__` through `M.zInst`;
/// in `say`/`noise` only reads the `Instance` field (discarding the operand
/// local `Liveness.effect` kept alive).
pub fn genInst(f: *Function, inst: Air.Inst.Index, tag: Air.Inst.Tag, data: Air.Inst.Data) Error!void {
    assert(tag == .path_prev or tag == .path_acc);
    const dg = f.dg;
    const i = @backingInt(inst);
    const k = findSite(dg.path_sites, inst);
    const s = dg.path_sites[k];
    assert(s.operand == data.un_op);
    const used = dg.live.used[i];
    if (f.phase != .core) {
        if (!used) {
            if (s.operand.toIndex()) |oi| {
                try f.line();
                try f.print("_ = &v{d};", .{@backingInt(oi)});
            }
            return;
        }
        f.uses.inst = true;
        try f.line();
        if (s.operand.toIndex()) |oi| {
            return f.print("const v{d} = plb{d}: {{ _ = &v{d}; break :plb{d} M.zInst(S, inst, \"{s}__{d}\"); }};", .{
                i, i, @backingInt(oi), i, fieldPrefix(s.kind), s.slot,
            });
        }
        return f.print("const v{d} = M.zInst(S, inst, \"{s}__{d}\");", .{ i, fieldPrefix(s.kind), s.slot });
    }
    const m = dg.live.maskOf(s.operand);
    try f.line();
    if (!used) {
        try f.print("pl{d} = F.zTo(S, 0x{f}, ", .{ k, m });
        try f.real(s.operand);
        return f.print(");", .{});
    }
    f.uses.inst = true;
    try f.print("const v{d} = plb{d}: {{ pl{d} = F.zTo(S, 0x{f}, ", .{ i, i, k, m });
    try f.real(s.operand);
    try f.print("); break :plb{d} M.zInst(S, inst, \"{s}__{d}\"); }};", .{ i, fieldPrefix(s.kind), s.slot });
}

/// `updateState`: stages each latch operand from `m` into `State.wb__`/`wq__`.
pub fn genStage(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.path_sites, 0..) |s, k| {
        try dg.print(w, "    state.{s}__{d} = m.pl{d}.val();\n", .{ stagePrefix(s.kind), s.slot, k });
    }
}

/// `stateCtl(.commit)`: moves staged `wb__` into `pb__`, accumulates `wq__`
/// into `pq__`, and zeroes `wq__` so a stray double commit adds 0.
pub fn genCommit(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.path_sites) |s| switch (s.kind) {
        .prev => try dg.print(w, "            inst.pb__{0d} = state.wb__{0d};\n", .{s.slot}),
        .acc => try dg.print(w, "            inst.pq__{0d} += state.wq__{0d};\n            state.wq__{0d} = 0.0;\n", .{s.slot}),
    };
}

// ---- private ----

fn fieldPrefix(kind: Kind) []const u8 {
    return switch (kind) {
        .prev => "pb",
        .acc => "pq",
    };
}

fn stagePrefix(kind: Kind) []const u8 {
    return switch (kind) {
        .prev => "wb",
        .acc => "wq",
    };
}

/// Index of `inst` in `sites` (sorted ascending by `inst` from `plan`).
fn findSite(sites: []const Site, inst: Air.Inst.Index) usize {
    assert(sites.len != 0);
    const target = @backingInt(inst);
    var lo: usize = 0;
    var hi: usize = sites.len;
    // Binary search shrinks `[lo, hi)` by at least half each step.
    while (lo < hi) {
        const mid = lo + (hi - lo) / 2;
        const cur = @backingInt(sites[mid].inst);
        if (cur == target) return mid;
        if (cur < target) lo = mid + 1 else hi = mid;
    }
    unreachable; // `plan` recorded every `.path_prev`/`.path_acc` instruction
}
