//! §4.6.4 the noise generators and §4.6.3 `ac_stim`, over `Air.Device.noise`
//! (old: `src/codegen/device/codegen/noise.zig`, `src/analog/noise_op.zig`).
//! A generator's placement (the branch it stamps) and its linear factor are
//! not precomputed by Sema (`Air.Device.Noise`'s own doc: "the call's value
//! reaches their sums"), so this reads them off the body: `plan` finds,
//! for each generator, every contribution its call's value reaches (a
//! forward taint fixpoint, `reachOf`, mirroring `Liveness.propagate`'s own
//! shape) and places it (`stamps.zig`'s row/col rule: a potential source is
//! in series on its branch unknown, a flow source on its nodes). The factor
//! itself, and each call's own `pwr`/`exp`/`mag`/`phase`, come from a second
//! body over the same `Air` (`genBody`, like `say.genBody`): every assigned
//! resistive sum is a root, and under `Function.Phase.noise` each call
//! captures its PSD/phasor arguments into function-top locals at its call
//! site (`genCall`) while forcing one call at a time to 1 (`hot`). For
//! §4.6.4.3/.4 tabulated spectra whose knots read `Model` parameters (an
//! array parameter or a pattern of scalar parameters), `noise_tables` holds
//! the declared defaults, `Model.noise_table_points__` (`genModelField`)
//! holds the row's own sorted copy, and `noiseTablePoints(model)` recomputes
//! and sorts them from `derive`.
//! Cites: VAMS-2023 §4.6.3, §4.6.4, §4.6.4.1, §4.6.4.3, §4.6.4.4, §4.6.4.6.
//!
//! Contents:
//! - `pub const Row = struct { gen, contrib, row, col, neg }`
//! - `pub const Table = struct { interp, points, refs, parametric }` (`Interp`)
//! - `pub const Body = struct { text, uses }`
//! - `pub fn plan(dg: *DeclGen) DeclGen.Error!void`
//! - `pub fn hasCardKnots(dg: *const DeclGen) bool`
//! - `pub fn cardKnotCount(dg: *const DeclGen) usize`
//! - `pub fn genModelField(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genBody(dg: *DeclGen) DeclGen.Error!Body`
//! - `pub fn genCall(f: *Function, inst: Air.Inst.Index, tag: SysFn.Tag, args: []const Air.Inst.Ref) DeclGen.Error!void`
//! - `pub fn genReturn(dg: *DeclGen, f: *Function) DeclGen.Error!void`
//! - `pub fn genTables(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`
//! - `pub fn genEntries(dg: *DeclGen, w: *std.Io.Writer, b: Body) DeclGen.Error!void`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const Air = @import("air");
const InternPool = @import("intern_pool");
const SysFn = @import("vams").SysFn;
const DeclGen = @import("DeclGen.zig");
const Function = @import("Function.zig");
const Ident = @import("Ident.zig");
const Liveness = @import("Liveness.zig");
const ops = @import("ops.zig");
const status = @import("status.zig");
const random = @import("random.zig");
const setup = @import("setup.zig");
const Real = Function.Real;
const Device = Air.Device;
const Ref = Air.Inst.Ref;
const Error = DeclGen.Error;

/// A generator's export row: `Device.noise[gen]` placed on contribution
/// `contrib`'s branch at (`row`, `col`); `neg` when that contribution is a
/// potential source (its sign is already in the row equation, `stamps.zig`).
pub const Row = struct {
    gen: u32,
    contrib: u32,
    row: u32,
    col: u32,
    neg: bool,
};

comptime {
    assert(@sizeOf(Row) <= 20);
}

/// Whether two of `rows` take one generator: §4.6.4.6 correlated noise, which
/// an OSDI 0.4 library cannot carry (W1098). `ac_stim` is no `noise_rows` row.
// ponytail: O(n²) in the noise rows, a handful per model.
pub fn sharesGenerator(rows: []const Row) bool {
    for (rows, 0..) |r, i| for (rows[i + 1 ..]) |s| {
        if (r.gen == s.gen) return true;
    };
    return false;
}

test sharesGenerator {
    const r: Row = .{ .gen = 0, .contrib = 0, .row = 0, .col = 1, .neg = false };
    var s = r;
    s.contrib = 1;
    try std.testing.expect(sharesGenerator(&.{ r, s }));
    s.gen = 1;
    try std.testing.expect(!sharesGenerator(&.{ r, s }));
    try std.testing.expect(!sharesGenerator(&.{}));
}

/// One §4.6.4.3/.4 tabulated spectrum: its interpolation mode, its declared
/// defaults sorted ascending in frequency (for `noise_tables` and the
/// `Model.noise_table_points__` default), and the original knot refs (when
/// `parametric` is true, `noiseTablePoints` renders them over `Model`).
pub const Table = struct {
    interp: Interp,
    points: []const [2]f64,
    refs: []const [2]Ref,
    parametric: bool,

    pub const Interp = enum(u8) { linear, log };
};

/// `noise.genBody`'s statements and what they read.
pub const Body = struct { text: []const u8 = "", uses: Function.Uses = .{} };
/// `noiseCore`'s body and, when `plan` made one, `noiseArgs`'s.
pub const Bodies = struct { core: Body = .{}, args: ?Body = null };

/// No branch-current unknown (`stamps.zig`'s own sentinel).
const branch_none: u32 = std.math.maxInt(u32);
/// `noiseCore`'s "no generator forced to 1" argument.
const hot_none: u32 = std.math.maxInt(u32);
/// Deepest knot expression `knotDefault`/`knotExpr` descends into (K5 bound).
const knot_depth_max: u32 = 32;

/// `ref`'s net sign along a pure `fadd`/`fsub`/`fneg`/`load` path down to
/// `gen`'s own call, `.absent` once `reach` (`reachOf`'s fixpoint, seeded
/// at `gen`) says a subtree carries none of it, and `.complex` the moment a
/// non-additive tag (`fmul`, `fdiv`, ...) carries it.
const Sign = enum(u8) { absent, pos, neg, complex };

/// Fills `dg.noise_tables`, `dg.noise_table_idx`, `dg.noise_rows`,
/// `dg.ac_rows`, `dg.noise_air` and `dg.noise_live`. Every `Device.noise` entry is placed
/// on every contribution its call's value reaches (`reachOf`); a
/// contribution `stamps.plan` would have refused (an indirect or
/// conditional potential row) reaches none, since its `resist` slot is
/// never assigned or its `branch_u` stays `.none`.
pub fn plan(dg: *DeclGen) Error!void {
    const d = dg.device;
    if (d.noise.len == 0) return;

    const table_idx = try dg.arena.alloc(?u16, d.noise.len);
    @memset(table_idx, null);
    var tables: std.ArrayList(Table) = .empty;
    try tables.ensureTotalCapacity(dg.arena, d.noise.len);
    for (d.noise.items(.kind), d.noise.items(.call), 0..) |kind, call, i| {
        if (kind != .table and kind != .table_log) continue;
        const t = try foldTable(dg, call, kind == .table_log);
        table_idx[i] = @intCast(tables.items.len);
        tables.appendAssumeCapacity(t);
    }
    dg.noise_tables = tables.items;
    dg.noise_table_idx = table_idx;

    const n: u32 = @intCast(dg.air.instructions.len);
    const any_reach = try dg.arena.alloc(bool, n);
    @memset(any_reach, false);
    var noise_rows: std.ArrayList(Row) = .empty;
    var ac_rows: std.ArrayList(Row) = .empty;
    const reaches = try dg.arena.alloc([]const bool, d.noise.len);
    for (d.noise.items(.call), reaches) |call, *reach| {
        reach.* = try reachOf(dg.arena, dg.air.*, call);
        for (any_reach, reach.*) |*a, r| a.* = a.* or r;
    }
    // Contribution order first, then source order: the old `plan/noise.zig`'s
    // row order, which `noise_gens` indices name.
    for (d.contributions.items(.resist), 0..) |slot, k| {
        if (!dg.live.assigned[@backingInt(slot)]) continue;
        const c = d.contributions.get(k);
        // §1.3.1.1 ground is not an unknown, so a generator on a
        // ground-ground branch is a PSD no host can ask for (the old
        // `plan/noise.zig`'s E0520, at the branch's first source).
        if (c.hi == .ground and c.lo == .ground) for (d.noise.items(.call), reaches) |call, reach| {
            if (reach[@backingInt(slot)]) return dg.failCode(.E0520, call, "this small-signal source is on a ground-ground branch, which has no row or column to export it in", .{});
        };
        const p = placeOf(dg, @intCast(k), c) orelse continue;
        for (d.noise.items(.kind), reaches, 0..) |kind, reach, gi| {
            if (!reach[@backingInt(slot)]) continue;
            const row: Row = .{ .gen = @intCast(gi), .contrib = @intCast(k), .row = p.row, .col = p.col, .neg = c.access == .potential };
            if (kind == .ac_stim) try ac_rows.append(dg.arena, row) else try noise_rows.append(dg.arena, row);
        }
    }
    dg.noise_rows = noise_rows.items;
    dg.ac_rows = ac_rows.items;

    const roots = try dg.arena.alloc(bool, n);
    @memset(roots, false);
    for (d.contributions.items(.resist)) |slot| {
        if (dg.live.assigned[@backingInt(slot)]) roots[@backingInt(slot)] = true;
    }
    // The factor body zeroes an addend a PSD argument also reads (that
    // argument is no reader of any sum); `noiseArgs` keeps it, for the
    // argument, and exists only where the two differ.
    const coeff_linear = try linearOnly(dg, any_reach, roots, false);
    const args_linear = try linearOnly(dg, any_reach, roots, true);
    dg.noise_air = try linearAir(dg, any_reach, roots, coeff_linear);
    if (!std.mem.eql(bool, coeff_linear, args_linear)) {
        dg.noise_args_air = try linearAir(dg, any_reach, roots, args_linear);
        dg.noise_args_live = try Liveness.init(dg.arena, dg.noise_args_air.?, dg.nU(), .{
            .phase = .noise,
            .ip = dg.ip,
            .roots = roots,
            .arrays = dg.device.arrays.items,
            .leaf = try setup.leavesOf(dg, dg.noise_args_air.?),
        });
    }
    // Over `dg.live`'s unknowns, so its masks have `dg.live.mw` words.
    dg.noise_live = try Liveness.init(dg.arena, dg.noise_air, dg.nU(), .{
        .phase = .noise,
        .ip = dg.ip,
        .roots = roots,
        .arrays = dg.device.arrays.items,
        .leaf = try setup.leavesOf(dg, dg.noise_air),
    });
    assert(dg.noise_table_idx.len == d.noise.len);
}

/// Whether any §4.6.4.3/.4 noise table has a model-parameter knot, so
/// `Model` carries `noise_table_points__` and `derive` refreshes it via
/// `noiseTablePoints`.
pub fn hasCardKnots(dg: *const DeclGen) bool {
    for (dg.noise_tables) |t| if (t.parametric) return true;
    return false;
}

/// Total knots across every table in `noise_tables` (the length of
/// `Model.noise_table_points__` and `noiseTablePoints`'s return array).
pub fn cardKnotCount(dg: *const DeclGen) usize {
    var total: usize = 0;
    for (dg.noise_tables) |t| total += t.points.len;
    return total;
}

/// Writes `Model.noise_table_points__` initialized to the declared defaults
/// (`noise_tables` flattened), and accounts for its size in K6's layout.
pub fn genModelField(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    assert(hasCardKnots(dg));
    const total = cardKnotCount(dg);
    assert(total > 0);
    dg.lay(.model, 16 * @as(u64, total));
    try dg.print(w, "    noise_table_points__: [{d}][2]f64 = .{{", .{total});
    var first = true;
    for (dg.noise_tables) |t| for (t.points) |p| {
        try dg.print(w, "{s}.{{ {f}, {f} }}", .{ if (first) " " else ", ", Real{ .x = p[0] }, Real{ .x = p[1] } });
        first = false;
    };
    try dg.print(w, " }},\n", .{});
}

/// A second body, like `say.genBody`: `dg.air` swaps to `dg.noise_air`
/// (`linearAir`), `dg.live` to `dg.noise_live` (roots: every assigned
/// resist slot) and
/// `Function.Phase.noise` makes `calls.zig` capture each generator's PSD or
/// phasor arguments at its call site while forcing one call to 1 at a time
/// (`hot`).
pub fn genBody(dg: *DeclGen) Error!Bodies {
    if (dg.device.noise.len == 0) return .{};
    const core = try genOne(dg, &dg.noise_air, dg.noise_live);
    var args = if (dg.noise_args_air != null) try genOne(dg, &dg.noise_args_air.?, dg.noise_args_live) else null;
    // Two linearity sets that differ can render alike (an addend the
    // arguments keep that no statement writes): then `noiseArgs` would be
    // `noiseCore` again, so there is one body (research/plan/f7.md: asmhemt
    // -1.12 MB).
    if (args) |a| if (std.mem.eql(u8, a.text, core.text) and std.meta.eql(a.uses, core.uses)) {
        args = null;
        dg.noise_args_air = null;
    };
    return .{ .core = core, .args = args };
}

fn genOne(dg: *DeclGen, air: *const Air, live: Liveness) Error!Body {
    const core_live = dg.live;
    dg.live = live;
    defer dg.live = core_live;
    const core_air = dg.air;
    dg.air = air;
    defer dg.air = core_air;
    var body: std.Io.Writer.Allocating = .init(dg.arena);
    var f: Function = .{ .dg = dg, .w = &body.writer, .phase = .noise };
    try f.genTop(dg.air.mainBody());
    return .{ .text = body.written(), .uses = f.uses };
}

/// Renders one §4.6.4/§4.6.3 call inside `noiseCore`: captures its value
/// arguments into the generator's function-top locals (`g{gi}a`, `g{gi}b`)
/// right where the call executes (so a call under `if (analysis("noise"))`
/// reads operands in its own scope and stays 0 when skipped), then yields
/// 1 when `hot == inst` and 0 otherwise.
pub fn genCall(f: *Function, inst: Air.Inst.Index, tag: SysFn.Tag, args: []const Ref) Error!void {
    assert(f.phase == .noise);
    const gi = for (f.dg.device.noise.items(.call), 0..) |c, i| {
        if (c == inst) break i;
    } else unreachable; // every §4.6 call in Air is recorded in `Device.noise`
    const idx = @backingInt(inst);
    switch (tag) {
        .white_noise => {
            assert(args.len >= 1);
            try f.print("ng{d}: {{ g{d}a = (", .{ gi, gi });
            try f.real(args[0]);
            try f.print(").val(); break :ng{d} if (hot == {d}) S.con(1.0) else S.con(0.0); }}", .{ gi, idx });
        },
        .flicker_noise => {
            assert(args.len >= 2);
            try f.print("ng{d}: {{ g{d}a = (", .{ gi, gi });
            try f.real(args[0]);
            try f.print(").val(); g{d}b = (", .{gi});
            try f.real(args[1]);
            try f.print(").val(); break :ng{d} if (hot == {d}) S.con(1.0) else S.con(0.0); }}", .{ gi, idx });
        },
        .ac_stim => {
            try f.print("ng{d}: {{ g{d}a = ", .{ gi, gi });
            if (args.len > 1) {
                try f.print("(", .{});
                try f.real(args[1]);
                try f.print(").val()", .{});
            } else try f.print("1.0", .{});
            try f.print("; g{d}b = ", .{gi});
            if (args.len > 2) {
                try f.print("(", .{});
                try f.real(args[2]);
                try f.print(").val()", .{});
            } else try f.print("0.0", .{});
            try f.print("; break :ng{d} if (hot == {d}) S.con(1.0) else S.con(0.0); }}", .{ gi, idx });
        },
        .noise_table, .noise_table_log => try f.print("(if (hot == {d}) S.con(1.0) else S.con(0.0))", .{idx}),
        else => unreachable, // else: `calls.zig` routes only the §4.6 family here
    }
}

/// `noiseCore`'s `return`: every assigned contribution's resistive sum
/// (`.r{k}`, `Core(S)`'s own naming) and, for every thermal, flicker or
/// `ac_stim` generator, the locals `genCall` captured at its call site.
pub fn genReturn(dg: *DeclGen, f: *Function) Error!void {
    assert(f.phase == .noise);
    const d = dg.device;
    try dg.print(f.w, "return .{{", .{});
    for (d.contributions.items(.resist), 0..) |slot, k| if (dg.live.assigned[@backingInt(slot)])
        try dg.print(f.w, " .r{d} = s{d},", .{ k, @backingInt(slot) });
    for (d.noise.items(.kind), 0..) |kind, i| switch (kind) {
        .thermal => try dg.print(f.w, " .g{0d}a = g{0d}a,", .{i}),
        .flicker, .ac_stim => try dg.print(f.w, " .g{0d}a = g{0d}a, .g{0d}b = g{0d}b,", .{i}),
        .table, .table_log => {}, // its knots are `noise_tables` / `noiseTablePoints`
    };
    try dg.print(f.w, " }};", .{});
}

/// §4.6.4/§4.6.3 `noise_tables`, `noiseTablePoints` (when any knot reads a
/// `Model` parameter), `noise_gens` and `ac_gens`: `plan`'s rows placed on
/// a branch, every thermal/flicker/table kind to `noise_gens`, every
/// `ac_stim` to `ac_gens`. `source` is `Device.noise`'s own row index: one
/// call is one generator (§4.6.4.6), so it is already dense and unique; a
/// host that only sums independent PSDs never reads it.
pub fn genTables(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    const d = dg.device;
    if (d.noise.len == 0) return;
    assert(dg.noise_table_idx.len == d.noise.len);

    try dg.print(w, "\n/// §4.6.4.3/.4 the tabulated spectra `noise_gens[k].table` names.\npub const noise_tables = [_]contract.NoiseTable{{\n", .{});
    for (dg.noise_tables) |t| {
        try dg.print(w, "    .{{ .interp = .{s}, .points = &.{{", .{if (t.interp == .log) "log" else "linear"});
        for (t.points) |p| try dg.print(w, " .{{ {f}, {f} }},", .{ Real{ .x = p[0] }, Real{ .x = p[1] } });
        try dg.print(w, " }} }},\n", .{});
    }
    try dg.print(w, "}};\n", .{});

    if (hasCardKnots(dg)) try genNoiseTablePoints(dg, w);

    try dg.print(w, "\n/// §4.6.4 the noise generators `noisePsd` prices.\npub const noise_gens = [_]contract.NoiseGen(Self){{\n", .{});
    // §4.6.4.6 a row's `source` (its correlation identity) numbers the
    // sources in the order the rows first use them (the old numbering).
    const ordinal = try dg.arena.alloc(?u16, d.noise.len);
    @memset(ordinal, null);
    var next: u16 = 0;
    for (dg.noise_rows) |r| if (ordinal[r.gen] == null) {
        ordinal[r.gen] = next;
        next += 1;
    };
    for (dg.noise_rows) |r| {
        const kind = switch (d.noise.items(.kind)[r.gen]) {
            .thermal => "thermal",
            .flicker => "flicker",
            .table, .table_log => "table",
            .ac_stim => unreachable, // `plan` never routes `ac_stim` here
        };
        const name = dg.ip.stringToSlice(d.noise.items(.name)[r.gen]);
        try dg.print(w, "    .{{ .row = {d}, .col = {d}, .kind = .{s}, .source = {d}, .table = ", .{ r.row, r.col, kind, ordinal[r.gen].? });
        if (dg.noise_table_idx[r.gen]) |ti| try dg.print(w, "{d}", .{ti}) else try dg.print(w, "null", .{});
        try dg.print(w, ", .name = \"{f}\" }},\n", .{std.zig.fmtString(name)});
    }
    try dg.print(w, "}};\n", .{});

    try dg.print(w, "\n/// §4.6.3 the stimuli `acStim` prices.\npub const ac_gens = [_]contract.AcGen(Self){{\n", .{});
    for (dg.ac_rows) |r| {
        const name = acStimName(dg, d.noise.items(.call)[r.gen]);
        try dg.print(w, "    .{{ .row = {d}, .col = {d}, .name = \"{f}\" }},\n", .{ r.row, r.col, std.zig.fmtString(name) });
    }
    try dg.print(w, "}};\n", .{});
}

/// `NoiseCore(S)`, `noiseCore`, `noisePsd` and `acStim`: the second body
/// (`b`, from `genBody`) run once at no call hot (`core`'s own value) and
/// once per generator a row needs, forced to 1 (`hot`); the difference
/// from the shared baseline is that generator's §4.6.4.6 linear factor. A
/// potential contribution's row carries its sign already (`stamps.zig`),
/// so a factor placed there negates once more. `genCoeff` reads the
/// exact ±1 off the structure for the common, unscaled case instead of
/// probing for it (its own doc comment: the probe's catastrophic
/// cancellation on a branch with other, deterministic terms).
pub fn genEntries(dg: *DeclGen, w: *std.Io.Writer, bodies: Bodies) Error!void {
    const d = dg.device;
    if (d.noise.len == 0) return;
    assert(dg.noise_table_idx.len == d.noise.len);
    assert(dg.noise_air.instructions.len == dg.air.instructions.len);
    // `r{k}` is the only field that reads `S` (`g{i}a`/`g{i}b` are plain
    // `f64`); discard it only when no row survives, or Zig's "pointless
    // discard of function parameter" rejects the usual case where it does.
    const any_row = for (d.contributions.items(.resist)) |slot| {
        if (dg.live.assigned[@backingInt(slot)]) break true;
    } else false;
    // Where the PSD and phasor arguments are read: `noiseArgs` when it exists.
    const has_args = bodies.args != null;
    const src = if (has_args) "args" else "base";

    // `base` (`noiseCore` at no call hot) is read by a row whose `rowSign`
    // stays null (the probe's baseline), and for the arguments when there
    // is no `noiseArgs`. With no reader, `NoiseCore` and `noiseCore` are not
    // written at all: the probe is the only reason the body exists.
    const psd_signs = try dg.arena.alloc(?i2, dg.noise_rows.len);
    var psd_base_used = false;
    var psd_args_used = false;
    for (dg.noise_rows, 0..) |r, i| {
        psd_signs[i] = try rowSign(dg, r);
        const kind = d.noise.items(.kind)[r.gen];
        const reads_g = kind == .thermal or kind == .flicker;
        if (psd_signs[i] == null or (reads_g and !has_args)) psd_base_used = true;
        if (reads_g and has_args) psd_args_used = true;
    }
    const ac_signs = try dg.arena.alloc(?i2, dg.ac_rows.len);
    var ac_base_used = false;
    for (dg.ac_rows, 0..) |r, i| {
        ac_signs[i] = try rowSign(dg, r);
        if (ac_signs[i] == null or !has_args) ac_base_used = true;
    }
    const ac_args_used = has_args and dg.ac_rows.len != 0;
    const core_used = psd_base_used or ac_base_used;

    for ([2][]const u8{ "NoiseCore", "NoiseArgs" }, [2]?*const Liveness{ if (core_used) &dg.noise_live else null, if (dg.noise_args_air != null) &dg.noise_args_live else null }) |ty, l| {
        const live = l orelse continue;
        try dg.print(w, "\nfn {s}(comptime S: type) type {{\n{s}    return struct {{", .{ ty, if (any_row) "" else "    _ = S;\n" });
        for (d.contributions.items(.resist), 0..) |slot, k| if (dg.live.assigned[@backingInt(slot)])
            try dg.print(w, " r{d}: F.zOf(S, 0x{f}),", .{ k, live.mask(@backingInt(slot)) });
        for (d.noise.items(.kind), 0..) |kind, i| switch (kind) {
            .thermal => try dg.print(w, " g{d}a: f64,", .{i}),
            .flicker, .ac_stim => try dg.print(w, " g{d}a: f64, g{d}b: f64,", .{ i, i }),
            .table, .table_log => {},
        };
        try dg.print(w, " }};\n}}\n", .{});
    }

    const tables = dg.table_len.len != 0;
    var decls: std.Io.Writer.Allocating = .init(dg.arena);
    // §9.21.1 `noisePsd`/`acStim` take `*const Instance` and must leave the
    // caller's instance untouched: when the body holds first-call tables,
    // run on a stack copy (`table_probe`, the old `setup.probeInstance`).
    if (tables) try dg.print(&decls.writer, "\n    var table_probe = inst_in.*;\n    const inst = &table_probe;\n    inst.table_ready = inst.table_kept;", .{});
    try ops.genDecls(dg, &decls.writer);
    try status.genDecls(dg, &decls.writer);
    try random.genDecls(dg, &decls.writer);
    for (d.noise.items(.kind), 0..) |kind, i| switch (kind) {
        .thermal => try dg.print(&decls.writer, "\n    var g{0d}a: f64 = 0.0; _ = &g{0d}a;", .{i}),
        .flicker, .ac_stim => try dg.print(&decls.writer, "\n    var g{0d}a: f64 = 0.0; var g{0d}b: f64 = 0.0; _ = &g{0d}a; _ = &g{0d}b;", .{i}),
        .table, .table_log => {},
    };
    // `noisePsd`/`acStim` take `*const Instance` always (`lib/std/contract/noise.zig`
    // `noisePsdError`, `lib/std/contract/ac.zig` `acStimError`), never `InstancePtr`:
    // a `mutable_eval` device's own `InstancePtr` is `*Instance`, and passing
    // that where the contract fixes `*const Instance` is the exact
    // "expected *Instance, found *const Instance" mismatch the doc comment on
    // `status_site_beside_noise.va` names. `noiseCore` is only ever called
    // from those two, so it takes `*const Instance` too.
    // `noiseArgs`: the same, for the PSD and phasor arguments only.
    for ([2][]const u8{ "noiseCore", "noiseArgs" }, [2][]const u8{ "NoiseCore", "NoiseArgs" }, [2]?Body{ if (core_used) bodies.core else null, bodies.args }) |name, ty, body| {
        const b = body orelse continue;
        try dg.print(w, "\n/// §4.6.3/§4.6.4 the body once more, `hot` forcing one §4.6 call to 1\n/// (`hot_none` for none), so a host that needs its linear factor reads\n/// the difference from the same evaluation with no call forced.\nfn {s}(comptime S: type, {s}: D.zX(S), {s}: *const Model, {s}: *const Instance, {s}: contract.SimState, hot: u32) {s}(S) {{\n    @setFloatMode(.strict);{s}{s}\n}}\n", .{
            name,
            if (b.uses.x) "x" else "_",
            if (b.uses.model) "model" else "_",
            if (tables) "inst_in" else if (b.uses.inst or random.hasInternal(dg)) "inst" else "_",
            if (b.uses.sim) "sim" else "_",
            ty,
            decls.written(),
            b.text,
        });
    }
    // `out` is only ever written by a row below; with none, Zig's "local
    // variable is never mutated" rejects `var`.
    try dg.print(w, "\n/// §4.6.4 one PSD term per `noise_gens` row.\npub fn noisePsd(comptime S: type, x: [n_u]f64, model: *const Model, inst: *const Instance, sim: contract.SimState) [noise_gens.len]contract.PsdTerm {{\n", .{});
    try genReads(dg, w, psd_base_used, psd_args_used);
    try dg.print(w, "    {s} out: [noise_gens.len]contract.PsdTerm = undefined;\n", .{if (dg.noise_rows.len == 0) "const" else "var"});
    for (dg.noise_rows, 0..) |r, k| {
        const kind = d.noise.items(.kind)[r.gen];
        try dg.print(w, "    {{\n", .{});
        try genCoeff(dg, w, r, psd_signs[k]);
        switch (kind) {
            .thermal => try dg.print(w, "        out[{d}] = .{{ .white = {s}.g{d}a, .coeff = coeff }};\n", .{ k, src, r.gen }),
            .flicker => try dg.print(w, "        out[{d}] = .{{ .white = 0, .flicker = {s}.g{d}a, .ef = {s}.g{d}b, .coeff = coeff }};\n", .{ k, src, r.gen, src, r.gen }),
            .table, .table_log => try dg.print(w, "        out[{d}] = .{{ .white = 0, .coeff = coeff }};\n", .{k}),
            .ac_stim => unreachable,
        }
        try dg.print(w, "    }}\n", .{});
    }
    try dg.print(w, "    return out;\n}}\n", .{});

    try dg.print(w, "\n/// §4.6.3 one phasor per `ac_gens` row.\npub fn acStim(comptime S: type, x: [n_u]f64, model: *const Model, inst: *const Instance, sim: contract.SimState) [ac_gens.len]contract.AcPhasor {{\n", .{});
    try genReads(dg, w, ac_base_used, ac_args_used);
    try dg.print(w, "    {s} out: [ac_gens.len]contract.AcPhasor = undefined;\n", .{if (dg.ac_rows.len == 0) "const" else "var"});
    for (dg.ac_rows, 0..) |r, k| {
        try dg.print(w, "    {{\n", .{});
        try genCoeff(dg, w, r, ac_signs[k]);
        try dg.print(w, "        out[{d}] = .{{ .mag = coeff * {s}.g{d}a, .phase = {s}.g{d}b }};\n    }}\n", .{ k, src, r.gen, src, r.gen });
    }
    try dg.print(w, "    return out;\n}}\n", .{});
}

// ---- private ----

/// `noisePsd`'s or `acStim`'s opening reads: `base` and `args` only when a
/// row reads them, and a discard of every parameter when neither is.
fn genReads(dg: *DeclGen, w: *std.Io.Writer, base: bool, args: bool) Error!void {
    if (!base and !args) return dg.print(w, "    _ = S;\n    _ = x;\n    _ = model;\n    _ = inst;\n    _ = sim;\n", .{});
    try dg.print(w, "    const xs = D.zProbe(S, &x);\n", .{});
    if (base) try dg.print(w, "    const base = noiseCore(S, xs, model, inst, sim, {d});\n", .{hot_none});
    if (args) try dg.print(w, "    const args = noiseArgs(S, xs, model, inst, sim, {d});\n", .{hot_none});
}

/// `dg.air` with every deterministic addend of a §4.6.4.6 linear path
/// replaced by 0: `noiseCore` then computes `c * n`, not `D + c * n`, and
/// the probe's `hot - base` is `c` itself instead of `(D + c) - D`, which
/// rounds (the old `noise_op.coeffAt` differentiates to the same `c`). An
/// addend is an operand of `fadd`/`fsub`, an `assign`'s right side or a
/// `br`'s value that no §4.6 call reaches (`any_reach`), where the sum it
/// joins carries a call and goes only to linear readers (`linearOnly`).
/// ponytail: a `select`'s arms keep their addends (Sema makes one only for
/// a run-time array index); they cancel in the probe, to rounding.
fn linearAir(dg: *const DeclGen, any_reach: []const bool, resist: []const bool, linear: []const bool) Allocator.Error!Air {
    const n = dg.air.instructions.len;
    assert(any_reach.len == n);
    assert(resist.len == n);
    assert(linear.len == n);
    var air = dg.air.*;
    var list = air.instructions.toMultiArrayList();
    air.instructions = (try list.clone(dg.arena)).slice();
    const real_zero: Ref = .fromIntern(InternPool.Index.zero_real);
    for (air.instructions.items(.tag), air.instructions.items(.data), 0..) |tag, *data, i| {
        if (dg.fuse[i] != .none) continue;
        switch (tag) {
            .fadd, .fsub => {
                if (!linear[i] or !any_reach[i]) continue;
                const b = &data.bin_op;
                assert(refReach(any_reach, b.lhs) or refReach(any_reach, b.rhs));
                if (!refReach(any_reach, b.lhs)) b.lhs = real_zero;
                if (!refReach(any_reach, b.rhs)) b.rhs = real_zero;
            },
            .assign => {
                const slot = data.bin_op.lhs.toIndex().?;
                const s = @backingInt(slot);
                if (!linear[s] or refReach(any_reach, data.bin_op.rhs)) continue;
                if (!any_reach[s] and !resist[s]) continue;
                if (dg.air.typeOfIndex(dg.ip, slot) == InternPool.Index.real_type) data.bin_op.rhs = real_zero;
            },
            .br => {
                if (data.br.operand == .none or refReach(any_reach, data.br.operand)) continue;
                const b = @backingInt(data.br.block_inst);
                if (!linear[b] or !any_reach[b]) continue;
                if (dg.air.typeOfIndex(dg.ip, data.br.block_inst) == InternPool.Index.real_type) data.br.operand = real_zero;
            },
            else => {}, // else: no addend
        }
    }
    assert(air.instructions.len == n);
    return air;
}

/// Per instruction: every value `noiseCore` makes of it is linear in it, up
/// to the resistive sums it returns (`resist`). A PSD argument, a condition,
/// a factor or any other call or kernel is not linear, so what it reads
/// keeps its whole value; a §4.6 call's own argument too when
/// `psd_blocks`, else it reads nothing the sums carry (its call yields
/// 0 or 1 whatever the argument). The greatest fixpoint: each pass only
/// clears marks, so it settles in at most one pass per instruction.
fn linearOnly(dg: *const DeclGen, any_reach: []const bool, resist: []const bool, psd_blocks: bool) Allocator.Error![]const bool {
    const air = dg.air.*;
    const n = air.instructions.len;
    // A reader another phase alone writes (a `$strobe`'s `ddx`) is none here.
    const live = try Liveness.init(dg.arena, air, dg.nU(), .{ .phase = .noise, .ip = dg.ip, .roots = resist, .arrays = dg.device.arrays.items });
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    const calls = dg.device.noise.items(.call);
    const linear = try dg.arena.alloc(bool, n);
    @memset(linear, true);
    var changed = true;
    var pass: usize = 0;
    while (changed) : (pass += 1) {
        assert(pass <= n + 1);
        changed = false;
        var i = n;
        while (i > 0) {
            i -= 1;
            const tag = tags[i];
            const data = datas[i];
            if (!live.used[i] and !resist[i] and !Liveness.effect(air, tag, data)) continue;
            var operands: Liveness.Operands = .{};
            operands.collect(air, tag, data, .noise, dg.ip);
            const refs = operands.slice();
            for (refs, 0..) |r, k| {
                const o = @backingInt(r.toIndex() orelse continue);
                const keep = dg.fuse[i] == .none and switch (tag) {
                    .load, .fneg, .opt_barrier, .dstop, .fadd, .fsub => linear[i],
                    .fmul => linear[i] and !refReach(any_reach, refs[1 - k]),
                    .fdiv => k == 0 and linear[i] and !refReach(any_reach, refs[1]),
                    .select => k != 0 and linear[i],
                    // Operand 0 is the slot: written, not read.
                    .assign => k == 0 or linear[@backingInt(data.bin_op.lhs.toIndex().?)],
                    .br => linear[@backingInt(data.br.block_inst)],
                    else => !psd_blocks and std.mem.findScalar(Air.Inst.Index, calls, @fromBackingInt(@as(u32, @intCast(i)))) != null, // else: a call, a condition, a nonlinear function
                };
                if (keep or !linear[o]) continue;
                linear[o] = false;
                changed = true;
            }
        }
    }
    return linear;
}

/// Contribution `k`'s (row, col): a potential source in series on its
/// branch unknown (`row == col == dg.branch_u[k]`, null when `stamps.plan`
/// would have refused it, so it reaches nothing); a flow source on its
/// nodes, `row == col` when one end is ground (the old `plan/noise.zig`).
fn placeOf(dg: *DeclGen, k: u32, c: Device.Contribution) ?struct { row: u32, col: u32 } {
    const ground = @backingInt(Device.Node.Index.ground);
    if (c.access == .potential) {
        const u = dg.branch_u[k];
        if (u == branch_none) return null;
        return .{ .row = u, .col = u };
    }
    const hi = @backingInt(c.hi);
    const lo = @backingInt(c.lo);
    const row = if (hi != ground) hi else lo;
    const col = if (lo != ground) lo else row;
    return .{ .row = row, .col = col };
}

/// Whether instruction `i`'s value may depend on `gen`'s call: a forward
/// taint fixpoint over the same tags `Liveness.propagate` reads lanes
/// through, seeded at `gen` (true at depth 0, matching old's `coeffAt`).
/// Bounded the same way `Liveness.init` bounds its own passes: each pass
/// only turns a bit on, so it settles in at most one pass per instruction.
fn reachOf(arena: Allocator, air: Air, gen: Air.Inst.Index) Allocator.Error![]bool {
    const n = air.instructions.len;
    assert(@backingInt(gen) < n);
    const reach = try arena.alloc(bool, n);
    @memset(reach, false);
    reach[@backingInt(gen)] = true;
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    var changed = true;
    var pass: usize = 0;
    while (changed) : (pass += 1) {
        assert(pass <= n + 1);
        changed = false;
        for (tags, datas, 0..) |tag, data, i| {
            switch (tag) {
                // A slot's or block's reach joins every value written to
                // it, exactly as `Liveness.propagate` joins their masks.
                .assign => {
                    const slot = @backingInt(data.bin_op.lhs.toIndex().?);
                    if (!reach[slot] and refReach(reach, data.bin_op.rhs)) {
                        reach[slot] = true;
                        changed = true;
                    }
                },
                // An element write reaches every element it may write.
                .eassign => {
                    const x = air.extraData(Air.ElemAssign, data.pl_op.payload).data;
                    if (refReach(reach, x.value)) for (reach[@backingInt(x.base)..][0..Air.arraySlots(x.count)]) |*r| if (!r.*) {
                        r.* = true;
                        changed = true;
                    };
                },
                .br => {
                    if (data.br.operand != .none) {
                        const blk = @backingInt(data.br.block_inst);
                        if (!reach[blk] and refReach(reach, data.br.operand)) {
                            reach[blk] = true;
                            changed = true;
                        }
                    }
                },
                else => { // else: every other Air instruction takes the general case
                    if (!reach[i] and reachInst(air, tag, data, reach)) {
                        reach[i] = true;
                        changed = true;
                    }
                },
            }
        }
    }
    return reach;
}

fn refReach(reach: []const bool, ref: Ref) bool {
    const i = ref.toIndex() orelse return false;
    return reach[@backingInt(i)];
}

/// `reachOf`'s one-instruction step, over the arithmetic and control tags a
/// §4.6 argument or a `<+` accumulation can hold (`Liveness.propagate`'s
/// own tag list). Anything else (an integer op, a kernel this walk does not
/// know) answers false: a conservative "does not reach", good enough since
/// a §4.6.4.6 generator's use is required linear over these tags alone.
fn reachInst(air: Air, tag: Air.Inst.Tag, data: Air.Inst.Data, reach: []const bool) bool {
    return switch (tag) {
        .load => refReach(reach, data.un_op),
        .eload => blk: {
            const x = air.extraData(Air.Elem, data.pl_op.payload).data;
            break :blk std.mem.findScalar(bool, reach[@backingInt(x.base)..][0..Air.arraySlots(x.count)], true) != null;
        },
        .fload => refReach(reach, data.bin_op.lhs),
        .fadd, .fsub, .fmul, .fdiv, .fmod, .pow, .hypot, .fmin, .fmax, .atan2 => refReach(reach, data.bin_op.lhs) or refReach(reach, data.bin_op.rhs),
        .fneg, .sqrt, .exp, .expm1, .ln, .ln1p, .log10, .floor, .ceil, .fabs, .sin, .cos, .tan, .asin, .acos, .atan, .sinh, .cosh, .tanh, .asinh, .acosh, .atanh, .opt_barrier, .dstop => refReach(reach, data.un_op),
        .select => blk: {
            const bin = air.extraData(Air.Bin, data.pl_op.payload).data;
            break :blk refReach(reach, bin.lhs) or refReach(reach, bin.rhs);
        },
        .call => blk: {
            const x = air.extraData(Air.Call, data.ty_pl.payload);
            for (air.extra[x.end..][0..x.data.args_len]) |w| {
                const r: Ref = @fromBackingInt(w);
                if (refReach(reach, r)) break :blk true;
            }
            break :blk false;
        },
        else => false, // else: an integer op, `alloc`, a control tag: no real lanes to carry
    };
}

/// The unique `.assign`'s right-hand `Ref` writing to `slot` (a resist
/// slot, a parameter-array element slot, or a plain local, e.g. `ntab` in
/// `ntab = noise_table(...); ... + ntab;`), null when zero or more than one
/// write it.
fn assignedValue(air: Air, slot: Air.Inst.Index) ?Ref {
    const tags = air.instructions.items(.tag);
    const datas = air.instructions.items(.data);
    var rhs: ?Ref = null;
    for (tags, datas) |tag, data| {
        // An element write may write this slot: no unique value.
        if (tag == .eassign) {
            const x = air.extraData(Air.ElemAssign, data.pl_op.payload).data;
            if (@backingInt(slot) >= @backingInt(x.base) and @backingInt(slot) < @backingInt(x.base) + Air.arraySlots(x.count)) return null;
            continue;
        }
        if (tag != .assign) continue;
        const lhs = data.bin_op.lhs.toIndex() orelse continue;
        if (@backingInt(lhs) != @backingInt(slot)) continue;
        if (rhs != null) return null; // more than one write to this slot: ambiguous, bail
        rhs = data.bin_op.rhs;
    }
    return rhs;
}

/// `visiting`'s own slot is mid-resolution (an accumulator's `s = load(s)
/// + term`): its pre-accumulation baseline is untainted, so the revisit
/// answers `.absent` instead of recursing forever.
fn signOf(air: Air, reach: []const bool, ref: Ref, gen: Air.Inst.Index, visiting: []bool) Sign {
    const idx = ref.toIndex() orelse return .absent; // an interned constant: never the call
    if (@backingInt(idx) == @backingInt(gen)) return .pos;
    if (!reach[@backingInt(idx)]) return .absent;
    const tag = air.instructions.items(.tag)[@backingInt(idx)];
    const data = air.instructions.items(.data)[@backingInt(idx)];
    return switch (tag) {
        .fadd => combineSign(signOf(air, reach, data.bin_op.lhs, gen, visiting), signOf(air, reach, data.bin_op.rhs, gen, visiting)),
        .fsub => combineSign(signOf(air, reach, data.bin_op.lhs, gen, visiting), negateSign(signOf(air, reach, data.bin_op.rhs, gen, visiting))),
        .fneg => negateSign(signOf(air, reach, data.un_op, gen, visiting)),
        .load => blk: {
            const lslot = data.un_op.toIndex() orelse break :blk .complex;
            const li = @backingInt(lslot);
            if (visiting[li]) break :blk .absent; // self-accumulation's own baseline
            const rhs = assignedValue(air, lslot) orelse break :blk .complex;
            visiting[li] = true;
            defer visiting[li] = false;
            break :blk signOf(air, reach, rhs, gen, visiting);
        },
        else => .complex, // else: tainted but not a pure +/-/neg/load path: a real scale
    };
}

fn combineSign(a: Sign, b: Sign) Sign {
    return if (a == .absent) b else if (b == .absent) a else .complex;
}

fn negateSign(a: Sign) Sign {
    return switch (a) {
        .absent => .absent,
        .pos => .neg,
        .neg => .pos,
        .complex => .complex,
    };
}

/// Whether resist slot `slot`'s value is call `gen`'s own result added,
/// subtracted or negated in with nothing else along the path: an exact
/// §4.6.4.6 factor of ±1, read off the structure instead of probed (avoids
/// catastrophic cancellation in `(D + 1.0) - D`). A slot written more than
/// once (a branch with two `<+`) qualifies when every write accumulates
/// (`accumulated`) and exactly one carries the call; a reset, a second
/// carrier or a scale keeps the probe.
fn additiveSign(dg: *DeclGen, reach: []const bool, slot: Air.Inst.Index, gen: Air.Inst.Index) Error!?i2 {
    const air = dg.air.*;
    const visiting = try dg.arena.alloc(bool, air.instructions.len);
    @memset(visiting, false);
    // One write: its own `load(slot)` is the untouched baseline. Several:
    // `visiting[slot]` stays clear, so a term that reads the slot again
    // (`s = s + s`, a doubling) is `.complex` through `assignedValue`.
    const sign: Sign = if (assignedValue(air, slot)) |rhs| one: {
        visiting[@backingInt(slot)] = true;
        break :one signOf(air, reach, rhs, gen, visiting);
    } else blk: {
        var sum: Sign = .absent;
        var writes: u32 = 0;
        for (air.instructions.items(.tag), air.instructions.items(.data)) |tag, data| {
            if (tag != .assign) continue;
            const lhs = data.bin_op.lhs.toIndex() orelse continue;
            if (@backingInt(lhs) != @backingInt(slot)) continue;
            const acc = accumulated(air, data.bin_op.rhs, slot) orelse return null; // a reset or a select
            const term = signOf(air, reach, acc.term, gen, visiting);
            sum = combineSign(sum, if (acc.neg) negateSign(term) else term);
            writes += 1;
        }
        break :blk if (writes == 0) .absent else sum;
    };
    return switch (sign) {
        .absent, .complex => null,
        .pos => 1,
        .neg => -1,
    };
}

/// `rhs`'s added term when it accumulates into `slot`: `load(slot) + t`
/// and `t + load(slot)` give `t`, `load(slot) - t` gives `t` negated;
/// null for any other write.
fn accumulated(air: Air, rhs: Ref, slot: Air.Inst.Index) ?struct { term: Ref, neg: bool } {
    const i = rhs.toIndex() orelse return null;
    const tag = air.instructions.items(.tag)[@backingInt(i)];
    const op = air.instructions.items(.data)[@backingInt(i)].bin_op;
    return switch (tag) {
        .fadd => if (isLoadOf(air, op.lhs, slot)) .{ .term = op.rhs, .neg = false } else if (isLoadOf(air, op.rhs, slot)) .{ .term = op.lhs, .neg = false } else null,
        .fsub => if (isLoadOf(air, op.lhs, slot)) .{ .term = op.rhs, .neg = true } else null,
        else => null, // else: not an accumulation (a reset, a select, a scale)
    };
}

/// Whether `ref` is `load(slot)`.
fn isLoadOf(air: Air, ref: Ref, slot: Air.Inst.Index) bool {
    const i = ref.toIndex() orelse return false;
    if (air.instructions.items(.tag)[@backingInt(i)] != .load) return false;
    return air.instructions.items(.data)[@backingInt(i)].un_op == Ref.fromIndex(slot);
}

/// Call `call`'s argument `k`, or null past its length.
fn argRef(dg: *DeclGen, call: Air.Inst.Index, k: usize) ?Ref {
    const data = dg.air.instructions.items(.data)[@backingInt(call)];
    const x = dg.air.extraData(Air.Call, data.ty_pl.payload);
    if (k >= x.data.args_len) return null;
    return @fromBackingInt(dg.air.extra[x.end + k]);
}

/// `ac_stim`'s own `name` argument, `"ac"` when absent (`AcGen`'s default).
fn acStimName(dg: *DeclGen, call: Air.Inst.Index) []const u8 {
    const r = argRef(dg, call, 0) orelse return "ac";
    const ii = r.toInterned() orelse return "ac";
    return switch (dg.ip.indexToKey(ii)) {
        .str => |s| dg.ip.stringToSlice(s),
        else => "ac", // else: Sema already required a string literal here
    };
}

/// Interned numeric constant `idx` as `f64`, or null.
fn internFloat(ip: *const InternPool, idx: InternPool.Index) ?f64 {
    if (idx == .none or idx == InternPool.Index.undef) return null;
    return switch (ip.indexToKey(idx)) {
        .float => |x| x,
        .int => |n| switch (n.storage) {
            .small => |v| @floatFromInt(v),
            .big => null,
        },
        else => null, // else: not a number
    };
}

fn foldCount(dg: *DeclGen, ref: Ref) ?usize {
    const i = ref.toInterned() orelse return null;
    return switch (dg.ip.indexToKey(i)) {
        .int => |n| switch (n.storage) {
            .small => |v| if (v >= 0) @intCast(v) else null,
            .big => null,
        },
        else => null, // else: not an integer literal
    };
}

/// Evaluates knot operand `ref` at the model's declared defaults (setting
/// `is_param.*` when any `Model` parameter is read), or null when the knot
/// reads something beyond constants and model parameters.
// tidy: allow-fn(recursion) bounded by knot_depth_max
fn knotDefault(dg: *const DeclGen, ref: Ref, is_param: *bool, depth: u32) ?f64 {
    if (depth > knot_depth_max) return null;
    if (ref.toInterned()) |c| return internFloat(dg.ip, c);
    const i = ref.toIndex() orelse return null;
    const idx = @backingInt(i);
    const tag = dg.air.instructions.items(.tag)[idx];
    const data = dg.air.instructions.items(.data)[idx];
    return switch (tag) {
        .arg => blk: {
            is_param.* = true;
            const p = data.ty_index.index;
            assert(p < dg.device.params.len);
            if (internFloat(dg.ip, dg.device.params.items(.default)[p])) |x| break :blk x;
            const der = dg.device.params.items(.derive)[p];
            if (der != .none) break :blk knotDefault(dg, der, is_param, depth + 1);
            break :blk null;
        },
        .load => blk: {
            const slot = data.un_op.toIndex() orelse break :blk null;
            if (dg.held_field[@backingInt(slot)] != null) break :blk null;
            const rhs = assignedValue(dg.air.*, slot) orelse break :blk null;
            break :blk knotDefault(dg, rhs, is_param, depth + 1);
        },
        .if_cast, .opt_barrier => knotDefault(dg, data.un_op, is_param, depth + 1),
        .fneg => -(knotDefault(dg, data.un_op, is_param, depth + 1) orelse return null),
        .fadd => (knotDefault(dg, data.bin_op.lhs, is_param, depth + 1) orelse return null) + (knotDefault(dg, data.bin_op.rhs, is_param, depth + 1) orelse return null),
        .fsub => (knotDefault(dg, data.bin_op.lhs, is_param, depth + 1) orelse return null) - (knotDefault(dg, data.bin_op.rhs, is_param, depth + 1) orelse return null),
        .fmul => (knotDefault(dg, data.bin_op.lhs, is_param, depth + 1) orelse return null) * (knotDefault(dg, data.bin_op.rhs, is_param, depth + 1) orelse return null),
        .fdiv => (knotDefault(dg, data.bin_op.lhs, is_param, depth + 1) orelse return null) / (knotDefault(dg, data.bin_op.rhs, is_param, depth + 1) orelse return null),
        else => null, // else: moves with the solve or not a parameter expression
    };
}

/// Renders knot operand `ref` as an `f64` Zig expression over `model: *const
/// Model`, matching `knotDefault`'s exact tag set.
// tidy: allow-fn(recursion) bounded by knot_depth_max
fn knotExpr(dg: *DeclGen, w: *std.Io.Writer, ref: Ref, reads_model: *bool, depth: u32) Error!void {
    assert(depth <= knot_depth_max);
    if (ref.toInterned()) |c| {
        const x = internFloat(dg.ip, c).?;
        return dg.print(w, "{f}", .{Real{ .x = x }});
    }
    const i = ref.toIndex().?;
    const idx = @backingInt(i);
    const tag = dg.air.instructions.items(.tag)[idx];
    const data = dg.air.instructions.items(.data)[idx];
    switch (tag) {
        .arg => {
            reads_model.* = true;
            const name = Ident{ .name = dg.paramName(data.ty_index.index) };
            if (Function.isInt(dg.ip, data.ty_index.ty))
                try dg.print(w, "@as(f64, @floatFromInt(model.{f}))", .{name})
            else
                try dg.print(w, "model.{f}", .{name});
        },
        .load => {
            const slot = data.un_op.toIndex().?;
            const rhs = assignedValue(dg.air.*, slot).?;
            try knotExpr(dg, w, rhs, reads_model, depth + 1);
        },
        .if_cast, .opt_barrier => try knotExpr(dg, w, data.un_op, reads_model, depth + 1),
        .fneg => {
            try dg.print(w, "(-", .{});
            try knotExpr(dg, w, data.un_op, reads_model, depth + 1);
            try dg.print(w, ")", .{});
        },
        .fadd, .fsub, .fmul, .fdiv => {
            try dg.print(w, "(", .{});
            try knotExpr(dg, w, data.bin_op.lhs, reads_model, depth + 1);
            try dg.print(w, " {s} ", .{switch (tag) {
                .fadd => "+",
                .fsub => "-",
                .fmul => "*",
                else => "/", // else: the prong's four tags
            }});
            try knotExpr(dg, w, data.bin_op.rhs, reads_model, depth + 1);
            try dg.print(w, ")", .{});
        },
        else => unreachable, // else: `knotDefault` already admitted only these tags
    }
}

/// §4.6.4.3/.4 `noise_table`/`noise_table_log`'s call: `count, f0, p0, ...`
/// (`src/Sema/op.zig`'s own shape), defaults sorted ascending by frequency.
/// Accepts literal knots and `Model`-parameter knots (array parameters or
/// patterns of scalar parameters); refuses (E0519) a table with a knot that
/// moves with the solve or one the old planner refused.
fn foldTable(dg: *DeclGen, call: Air.Inst.Index, log: bool) Error!Table {
    const flat = foldCount(dg, argRef(dg, call, 0) orelse return noVector(dg, call)) orelse return noVector(dg, call);
    assert(flat % 2 == 0); // one frequency, one power per knot
    const count = flat / 2;
    if (count == 0) return noVector(dg, call);
    const pts = try dg.arena.alloc([2]f64, count);
    const refs = try dg.arena.alloc([2]Ref, count);
    var is_param = false;
    for (0..count) |k| {
        const fr = argRef(dg, call, 1 + k * 2) orelse return noVector(dg, call);
        const pr = argRef(dg, call, 2 + k * 2) orelse return noVector(dg, call);
        const f = knotDefault(dg, fr, &is_param, 0);
        const p = knotDefault(dg, pr, &is_param, 0);
        if (f == null or p == null) return dg.failCode(.E0519, call, "the table has no value at compile time: a knot is computed during the solve, and 4.6.4.3's input is a vector, a file or a parameter", .{});
        pts[k] = .{ f.?, p.? };
        refs[k] = .{ fr, pr };
    }
    std.mem.sort([2]f64, pts, {}, struct {
        fn lt(_: void, a: [2]f64, b: [2]f64) bool {
            return a[0] < b[0];
        }
    }.lt);
    // The old `plan/noise.zig` `foldTable`'s checks, in its order and words.
    for (pts, 0..) |p, k| {
        if (!(p[0] > 0) or !std.math.isFinite(p[0])) return dg.failCode(.E0519, call, "frequency {d} is not a positive number of hertz", .{p[0]});
        if (!(p[1] >= 0) or !std.math.isFinite(p[1])) return dg.failCode(.E0519, call, "power {d} is not a non-negative spectral density", .{p[1]});
        // §4.6.4.4 interpolates log(power): log(0) is no point on its line.
        if (log and p[1] == 0) return dg.failCode(.E0519, call, "noise_table_log interpolates log(power), so a zero power at {d} Hz has no logarithm", .{p[0]});
        if (k != 0 and pts[k - 1][0] == p[0]) return dg.failCode(.E0519, call, "frequency {d} Hz appears twice, and LRM 4.6.4.3 requires each frequency value to be unique", .{p[0]});
    }
    for (pts[1..], pts[0 .. pts.len - 1]) |p, q| assert(q[0] < p[0]);
    return .{
        .interp = if (log) .log else .linear,
        .points = pts,
        .refs = refs,
        .parametric = is_param,
    };
}

/// §4.6.4.3 E0519: the table argument is no vector of pairs.
fn noVector(dg: *DeclGen, call: Air.Inst.Index) Error {
    return dg.failCode(.E0519, call, "the argument is not a vector of (frequency, power) pairs", .{});
}

/// Emits `noiseTablePoints(model)`: every §4.6.4.3/.4 table's knots at the
/// active card, in `noise_tables` order, each table segment re-sorted in
/// ascending frequency via `contract.sortNoiseTable`.
fn genNoiseTablePoints(dg: *DeclGen, w: *std.Io.Writer) Error!void {
    assert(hasCardKnots(dg));
    const total = cardKnotCount(dg);
    assert(total > 0);
    var body: std.Io.Writer.Allocating = .init(dg.arena);
    var reads_model = false;
    for (dg.noise_tables) |t| {
        assert(t.points.len == t.refs.len);
        for (t.points, t.refs) |p, r| {
            try dg.print(&body.writer, "        .{{ ", .{});
            if (t.parametric) {
                try knotExpr(dg, &body.writer, r[0], &reads_model, 0);
                try dg.print(&body.writer, ", ", .{});
                try knotExpr(dg, &body.writer, r[1], &reads_model, 0);
            } else {
                try dg.print(&body.writer, "{f}, {f}", .{ Real{ .x = p[0] }, Real{ .x = p[1] } });
            }
            try dg.print(&body.writer, " }},\n", .{});
        }
    }
    try dg.print(w, "\n/// §4.6.4.3 every tabulated knot at this card, in `noise_tables` order\n/// and ascending in frequency within each table.\npub fn noiseTablePoints({s}: *const Model) [{d}][2]f64 {{\n    var pts: [{d}][2]f64 = .{{\n{s}    }};\n", .{
        if (reads_model) "model" else "_",
        total,
        total,
        body.written(),
    });
    var at: usize = 0;
    for (dg.noise_tables) |t| {
        try dg.print(w, "    contract.sortNoiseTable(pts[{d}..{d}]);\n", .{ at, at + t.points.len });
        at += t.points.len;
    }
    assert(at == total);
    try dg.print(w, "    return pts;\n}}\n", .{});
}

/// Row `r`'s exact §4.6.4.6 factor (±1, `r.neg` folded in) when
/// `additiveSign` can read it off the structure, null when `genCoeff`
/// must fall back to the hot/base probe.
fn rowSign(dg: *DeclGen, r: Row) Error!?i2 {
    const gen_call = dg.device.noise.items(.call)[r.gen];
    const slot = dg.device.contributions.items(.resist)[r.contrib];
    const reach = try reachOf(dg.arena, dg.air.*, gen_call);
    const sign = (try additiveSign(dg, reach, slot, gen_call)) orelse return null;
    return if (r.neg) -sign else sign;
}

/// Row `r`'s `const coeff = ...;` statement, given its own `rowSign`:
/// the exact literal when non-null (no probe, no `hot` render), the
/// hot/base probe otherwise.
fn genCoeff(dg: *DeclGen, w: *std.Io.Writer, r: Row, sign: ?i2) Error!void {
    if (sign) |s| {
        try dg.print(w, "        const coeff: f64 = {f};\n", .{Real{ .x = @floatFromInt(s) }});
    } else {
        try dg.print(w, "        const hot = noiseCore(S, xs, model, inst, sim, {d});\n        const coeff = (hot.r{d}.sub(base.r{d})){s}.val();\n", .{
            @backingInt(dg.device.noise.items(.call)[r.gen]), r.contrib, r.contrib, if (r.neg) ".neg()" else "",
        });
    }
}
