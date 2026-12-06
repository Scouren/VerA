//! §9.13 probabilistic distributions (`$random`, `$arandom`, `$dist_*`,
//! `$rdist_*`): each `.random` call in `Air` -> one `Site` row in `plan`,
//! its `K.rng.<fn>` draw and seed update in `gen`, and for omitted or
//! constant/parameter seeds, its `Instance`/`State` fields and `initState`/
//! `updateState`/`stateCtl` hooks (`state.zig`).
//!
//! Six data questions (`Site` table):
//! 1. In: `Air` `.call` rows in the `.random` family. Out: `dg.rng_sites`.
//! 2. Count: one per `.random` call in the body (typically 0..30).
//! 3. Width: 16 bytes per `Site` (pinned at comptime), narrow `u32`/`i32`/`u8` fields.
//! 4. Read during `DeclGen`, `state.zig`, `say.zig`, `noise.zig`, and `calls.zig`.
//! 5. Lifetime: `dg.arena` (one `generate`).
//! 6. Cold at codegen time; emitted `Instance.rng<k>__seed: i32` is hot per eval.
//!
//! Cites: VAMS-2023 §9.13, §9.13.1, §9.13.2, §9.13.3, Tables 9-10 & 9-26;
//! IEEE 1364-2005 §17.9.2, §17.9.3.
//!
//! Contents:
//! - `pub const SeedKind = enum(u8)`
//! - `pub const Site = struct`
//! - `pub fn plan(dg: *DeclGen) DeclGen.Error!void`
//! - `pub fn hasState(dg: *const DeclGen) bool`
//! - `pub fn hasInternal(dg: *const DeclGen) bool`
//! - `pub fn genInstanceFields(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genStateFields(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genInit(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genCoreFields(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genDecls(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genReturn(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genAccept(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genCommit(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genRevert(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn gen(f: *Function, inst: Air.Inst.Index, tag: SysFn.Tag, args: []const Air.Inst.Ref) DeclGen.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Air = @import("air");
const SysFn = @import("vams").SysFn;
const rng_kernels = @import("std_kernels").rng;
const DeclGen = @import("DeclGen.zig");
const Function = @import("Function.zig");
const Lanes = @import("Lanes.zig");
const ops = @import("ops.zig");
const Ref = Air.Inst.Ref;
const Error = DeclGen.Error;

/// How a §9.13 call site owns and advances its seed.
pub const SeedKind = enum(u8) {
    /// Omitted seed (`$random`, `$arandom` with no seed): `Instance.rng<k>__seed`
    /// starts at `1 + 7919 * ordinal` and advances once per accepted point.
    auto,
    /// Integer variable seed (`args[0]` is a `.load` of an `.alloc`): inout
    /// writeback to the local slot at the call site.
    slot,
    /// Constant or parameter seed (`args[0]` is not a `.load`): per-site
    /// hidden seed + ready latch in `Instance`, initialized on first call.
    internal,
};

/// One §9.13 call site in `Air` order; its slice index is `k` in emitted names.
pub const Site = struct {
    call: Air.Inst.Index,
    /// The `alloc` slot written back when `seed_kind == .slot`, else `.none`.
    seed_slot: Ref,
    /// Initial seed `1 + 7919 * ordinal` for `.auto` sites; 0 otherwise.
    init_seed: i32,
    tag: SysFn.Tag,
    seed_kind: SeedKind,
};

const Spec = struct {
    draw: []const u8,
    next: []const u8,
    nparam: u8,
    integer: bool,
};

const max_sysfn_tag = std.math.maxInt(@typeInfo(SysFn.Tag).@"enum".tag_type);

/// Comptime map from every `.random` `SysFn.Tag` to its `std_kernels.rng` pair.
const specs: std.EnumArray(SysFn.Tag, ?Spec) = blk: {
    var t: std.EnumArray(SysFn.Tag, ?Spec) = .initFill(null);
    t.set(.@"$random", .{ .draw = "zRngRand", .next = "zRngRandNext", .nparam = 0, .integer = true });
    t.set(.@"$arandom", .{ .draw = "zRngRand", .next = "zRngRandNext", .nparam = 0, .integer = true });
    t.set(.@"$dist_uniform", .{ .draw = "zRngIUniform", .next = "zRngIUniformNext", .nparam = 2, .integer = true });
    t.set(.@"$dist_normal", .{ .draw = "zRngNormal", .next = "zRngNormalNext", .nparam = 2, .integer = true });
    t.set(.@"$dist_exponential", .{ .draw = "zRngExponential", .next = "zRngExponentialNext", .nparam = 1, .integer = true });
    t.set(.@"$dist_poisson", .{ .draw = "zRngPoisson", .next = "zRngPoissonNext", .nparam = 1, .integer = true });
    t.set(.@"$dist_chi_square", .{ .draw = "zRngChiSquare", .next = "zRngChiSquareNext", .nparam = 1, .integer = true });
    t.set(.@"$dist_t", .{ .draw = "zRngT", .next = "zRngTNext", .nparam = 1, .integer = true });
    t.set(.@"$dist_erlang", .{ .draw = "zRngErlang", .next = "zRngErlangNext", .nparam = 2, .integer = true });
    t.set(.@"$rdist_uniform", .{ .draw = "zRngUniform", .next = "zRngUniformNext", .nparam = 2, .integer = false });
    t.set(.@"$rdist_normal", .{ .draw = "zRngNormal", .next = "zRngNormalNext", .nparam = 2, .integer = false });
    t.set(.@"$rdist_exponential", .{ .draw = "zRngExponential", .next = "zRngExponentialNext", .nparam = 1, .integer = false });
    t.set(.@"$rdist_poisson", .{ .draw = "zRngPoisson", .next = "zRngPoissonNext", .nparam = 1, .integer = false });
    t.set(.@"$rdist_chi_square", .{ .draw = "zRngChiSquare", .next = "zRngChiSquareNext", .nparam = 1, .integer = false });
    t.set(.@"$rdist_t", .{ .draw = "zRngT", .next = "zRngTNext", .nparam = 1, .integer = false });
    t.set(.@"$rdist_erlang", .{ .draw = "zRngErlang", .next = "zRngErlangNext", .nparam = 2, .integer = false });
    break :blk t;
};

comptime {
    @setEvalBranchQuota(10_000);
    assert(@sizeOf(Site) == 16);
    for (std.enums.values(SysFn.Tag)) |tag| {
        const spec = specs.get(tag);
        assert((SysFn.get(tag).family == .random) == (spec != null));
        if (spec) |s| {
            assert(@hasDecl(rng_kernels, s.draw));
            assert(@hasDecl(rng_kernels, s.next));
        }
    }
}

/// Fills `dg.rng_sites`: every `.random` call in `Air`, in index order.
/// Non-variable sites share one monotonic ordinal so `.auto` seeds match the
/// old device's `1 + 7919 * ordinal` sequence (`old-final:src/analog/random.zig`).
pub fn plan(dg: *DeclGen) Error!void {
    const air = dg.air;
    var sites: std.ArrayList(Site) = .empty;
    var ordinal: u32 = 0;
    for (air.instructions.items(.tag), air.instructions.items(.data), 0..) |tag, data, i| {
        if (tag != .call) continue;
        const x = air.extraData(Air.Call, data.ty_pl.payload);
        if (x.data.callee > max_sysfn_tag) continue;
        const fn_tag: SysFn.Tag = @fromBackingInt(@intCast(x.data.callee));
        if (specs.get(fn_tag) == null) continue;
        const seed_slot = Air.Liveness.randomSeedSlot(air.*, data);
        const seed_kind: SeedKind = if (seed_slot != null) .slot else if (x.data.args_len == 0) .auto else .internal;
        const init_seed: i32 = if (seed_kind == .auto) autoSeed(ordinal) else 0;
        if (seed_kind != .slot) ordinal += 1;
        try sites.append(dg.arena, .{
            .call = @fromBackingInt(@intCast(i)),
            .seed_slot = if (seed_slot) |s| .fromIndex(s) else .none,
            .init_seed = init_seed,
            .tag = fn_tag,
            .seed_kind = seed_kind,
        });
    }
    dg.rng_sites = sites.items;
    assert(dg.rng_sites.len <= air.instructions.len);
    assert(ordinal <= dg.rng_sites.len);
}

/// Whether any site owns `Instance`/`State` seed fields (`.auto` or `.internal`).
pub fn hasState(dg: *const DeclGen) bool {
    for (dg.rng_sites) |s| if (s.seed_kind != .slot) return true;
    return false;
}

/// Whether any site owns an `.internal` seed that `core` updates and returns.
pub fn hasInternal(dg: *const DeclGen) bool {
    for (dg.rng_sites) |s| if (s.seed_kind == .internal) return true;
    return false;
}

/// `Instance` fields for `.auto` and `.internal` sites, tracked in K6 layout.
pub fn genInstanceFields(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.rng_sites, 0..) |s, k| switch (s.seed_kind) {
        .slot => {},
        .auto => {
            dg.lay(.instance, 4);
            try dg.print(w, "    rng{d}__seed: i32 = {d},\n", .{ k, s.init_seed });
        },
        .internal => {
            dg.lay(.instance, 4);
            dg.lay(.instance, 1);
            try dg.print(w, "    rng{0d}__seed: i32 = 0,\n    rng{0d}__ready: bool = false,\n", .{k});
        },
    };
}

/// `State` fields mirroring `genInstanceFields` for `stateCtl` commit/revert.
pub fn genStateFields(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.rng_sites, 0..) |s, k| switch (s.seed_kind) {
        .slot => {},
        .auto => try dg.print(w, "    rng{d}__seed: i32 = {d},\n", .{ k, s.init_seed }),
        .internal => try dg.print(w, "    rng{0d}__seed: i32 = 0,\n    rng{0d}__ready: bool = false,\n", .{k}),
    };
}

/// `initState` resets every `.auto`/`.internal` seed back to its initial value.
pub fn genInit(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.rng_sites, 0..) |s, k| switch (s.seed_kind) {
        .slot => {},
        .auto => try dg.print(w, "    inst.rng{d}__seed = {d};\n", .{ k, s.init_seed }),
        .internal => try dg.print(w, "    inst.rng{0d}__seed = 0;\n    inst.rng{0d}__ready = false;\n", .{k}),
    };
}

/// `Core(S)` fields for `.internal` sites' updated seeds and ready flags.
pub fn genCoreFields(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.rng_sites, 0..) |s, k| if (s.seed_kind == .internal) {
        try dg.print(w, " rs{0d}: i64, rr{0d}: bool,", .{k});
    };
}

/// Per-evaluation locals for `.internal` sites at the top of `core`/`say`/`noiseCore`.
pub fn genDecls(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.rng_sites, 0..) |s, k| if (s.seed_kind == .internal) {
        try dg.print(w, "\n    var rng{0d}__s: i64 = inst.rng{0d}__seed; var rng{0d}__r: bool = inst.rng{0d}__ready; _ = &rng{0d}__s; _ = &rng{0d}__r;", .{k});
    };
}

/// `core`'s `return` entries for `.internal` sites.
pub fn genReturn(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.rng_sites, 0..) |s, k| if (s.seed_kind == .internal) {
        try dg.print(w, " .rs{0d} = rng{0d}__s, .rr{0d} = rng{0d}__r,", .{k});
    };
}

/// `updateState`: steps every `.auto` seed by one `zRngNext` and commits every
/// `.internal` seed from `m`.
pub fn genAccept(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.rng_sites, 0..) |s, k| switch (s.seed_kind) {
        .slot => {},
        .auto => try dg.print(w, "    inst.rng{0d}__seed = @intFromFloat(K.rng.zRngNext(inst.rng{0d}__seed));\n", .{k}),
        .internal => try dg.print(w, "    inst.rng{0d}__seed = @truncate(m.rs{0d});\n    inst.rng{0d}__ready = m.rr{0d};\n", .{k}),
    };
}

/// `stateCtl(.commit)`: snapshots every `.auto`/`.internal` seed into `state`.
pub fn genCommit(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.rng_sites, 0..) |s, k| switch (s.seed_kind) {
        .slot => {},
        .auto => try dg.print(w, "            state.rng{0d}__seed = inst.rng{0d}__seed;\n", .{k}),
        .internal => try dg.print(w, "            state.rng{0d}__seed = inst.rng{0d}__seed;\n            state.rng{0d}__ready = inst.rng{0d}__ready;\n", .{k}),
    };
}

/// `stateCtl(.revert)`: restores every `.auto`/`.internal` seed from `state`.
pub fn genRevert(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    for (dg.rng_sites, 0..) |s, k| switch (s.seed_kind) {
        .slot => {},
        .auto => try dg.print(w, "            inst.rng{0d}__seed = state.rng{0d}__seed;\n", .{k}),
        .internal => try dg.print(w, "            inst.rng{0d}__seed = state.rng{0d}__seed;\n            inst.rng{0d}__ready = state.rng{0d}__ready;\n", .{k}),
    };
}

/// Writes random call `inst`'s block expression: evaluates the seed and
/// distribution parameters once, calls `K.rng.<draw>`, updates the inout slot
/// or internal seed via `K.rng.<next>`, and yields the `i64` or `S.con` result.
pub fn gen(f: *Function, inst: Air.Inst.Index, tag: SysFn.Tag, args: []const Ref) Error!void {
    const spec = specs.get(tag) orelse unreachable; // caller routes `.random` tags only
    const k = siteOf(f.dg, inst);
    const site = f.dg.rng_sites[k];
    assert(site.tag == tag);
    assert(spec.nparam <= 2);

    try f.print("rng{d}: {{ const zr_s: i64 = ", .{k});
    switch (site.seed_kind) {
        .auto => {
            f.uses.inst = true;
            try f.print("inst.rng{d}__seed", .{k});
        },
        .slot => {
            assert(args.len >= 1);
            try f.int(args[0]);
        },
        .internal => {
            assert(args.len >= 1);
            f.uses.inst = true;
            try f.print("if (rng{0d}__r) rng{0d}__s else ", .{k});
            try f.int(args[0]);
        },
    }
    try f.print("; ", .{});
    if (site.seed_kind == .internal) try f.print("rng{d}__r = true; ", .{k});

    for (0..spec.nparam) |p| {
        try f.print("const zr_p{d}: f64 = ", .{p});
        try ops.value(f, args, p + 1, "0.0");
        try f.print("; ", .{});
    }

    try f.print("const zr_v = K.rng.{s}(zr_s", .{spec.draw});
    for (0..spec.nparam) |p| try f.print(", zr_p{d}", .{p});
    try f.print("); ", .{});

    switch (site.seed_kind) {
        .auto => {},
        .slot => {
            try f.writeSlot(site.seed_slot.toIndex().?);
            try writeNext(f, spec);
        },
        .internal => {
            try f.print("rng{d}__s", .{k});
            try writeNext(f, spec);
        },
    }

    if (spec.integer)
        try f.print("break :rng{d} M.zRoundI(S, S.con(zr_v)); }}", .{k})
    else
        try f.print("break :rng{d} S.con(zr_v); }}", .{k});
}

// ---- private ----

/// §9.13.1 omitted-seed progression matching `old-final:src/analog/random.zig`.
fn autoSeed(ordinal: u32) i32 {
    const raw: i64 = 1 + 7919 * @as(i64, ordinal);
    assert(raw <= std.math.maxInt(i32));
    return @intCast(raw);
}

fn siteOf(dg: *const DeclGen, inst: Air.Inst.Index) usize {
    for (dg.rng_sites, 0..) |s, k| if (s.call == inst) return k;
    unreachable; // `plan` indexed every `.random` call
}

fn writeNext(f: *Function, spec: Spec) Error!void {
    try f.print(" = @intFromFloat(K.rng.{s}(zr_s", .{spec.next});
    for (0..spec.nparam) |p| try f.print(", zr_p{d}", .{p});
    try f.print(")); ", .{});
}

test "autoSeed matches old random.zig initial seeds" {
    try std.testing.expectEqual(@as(i32, 1), autoSeed(0));
    try std.testing.expectEqual(@as(i32, 7920), autoSeed(1));
}
