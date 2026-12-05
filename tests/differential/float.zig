//! diff-float (research/plan/diag-text.md Z3): the certificates that let a
//! W0650 only one side prints leave diff-comp. `tests/differential/
//! float.certs` holds one line per unit, `<path> <unit> old|new`, the side
//! that prints the W0650. Each line is checked against the new compiler run
//! in process on the fixture's harness inputs (`comp/fixture.zig`), through
//! `Air.interp` and the oracle's slice (`air_passes/falsify.zig`
//! `oracleSlice`), which share no code with the prover:
//! - `new` (the new side rates the unit `.strict`, the old did not): the unit
//!   is `.strict`, and a witness exists: a point inside the model's legal
//!   inputs (each parameter in its declared ranges, each probe in `[-B, B]`)
//!   at which a value on the unit's slice is ±inf or NaN. So the old side's
//!   silence was the wrong one.
//! - `old` (the new side rates it `.optimized`): the unit is `.optimized`,
//!   and `points` seeded points inside its guard box leave every value on
//!   its slice finite. A non-finite value is a soundness bug of `Air.Float`.
//! `-Dfloat-rebaseline=true` writes `zig-out/float.certs.new`: every unit
//! of every analog fixture where the old driver (`vera --lint
//! --unknown-bound=B`) and the new verdict disagree on `.strict`, when its
//! certificate holds. `-Dfloat-filter=<a|b>` narrows the fixtures.
//! No LRM clause: this checks VerA's rewrite against VerA (§4.3.2 the rule).
//!
//! Contents: tests only.

const std = @import("std");
const Io = std.Io;
const math = std.math;
const Allocator = std.mem.Allocator;
const assert = std.debug.assert;
const options = @import("float_options");
const comp_options = @import("comp_options");
const repo_env = @import("repo_env");
const Compilation = @import("comp");
const Air = @import("air");
const codegen = @import("codegen");
const InternPool = @import("intern_pool");
const Analysis = @import("sema").Sema.Analysis;
const SysFn = @import("vams").SysFn;
const fixture = @import("comp/fixture.zig");
const judge = @import("comp/judge.zig");
const falsify = @import("air_passes/falsify.zig");
const interp = Air.interp;
const Value = interp.Value;
const Inst = Air.Inst;
const Device = Air.Device;

/// Candidate points a witness search tries in full; past it, seeded picks.
const witness_points_max = 4096;
/// Points an `old` certificate is falsified at.
const points = 1000;
/// The falsification's seed: every run replays the same points.
const seed: u64 = 0xF10A_7CE5;
/// Most `repeat`s one run may take.
const loop_cap = 1 << 16;
const bound = Air.Float.default_unknown_bound;

test {
    _ = judge;
}

test "diff-float: every float.certs line holds" {
    var arena_state: std.heap.ArenaAllocator = .init(std.heap.page_allocator);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    const io = std.testing.io;
    const certs = try readCerts(arena, io);
    const all = try fixture.collect(arena, io, repo_env.fixtureRoot());
    var failed: u32 = 0;
    var checked: u32 = 0;
    var seen: u32 = 0;
    var out: std.ArrayList(u8) = .empty;
    for (all) |f| {
        if (f.lang == .verilog or f.lang == .vpi or !picked(f.rel)) continue;
        const mine = certs.get(f.rel);
        if (mine == null and !options.rebaseline) continue;
        seen += 1;
        var unit_arena: std.heap.ArenaAllocator = .init(std.heap.page_allocator);
        defer unit_arena.deinit();
        const a = unit_arena.allocator();
        const comp = try newSide(a, io, f);
        defer comp.destroy();
        if (mine) |lines| for (lines) |c| {
            checked += 1;
            if (try check(a, comp, c)) |why| {
                failed += 1;
                std.debug.print("FAIL {s} {d} {t}: {s}\n", .{ f.rel, c.unit, c.side, why });
            }
        };
        if (options.rebaseline) try rebaseline(a, arena, io, f, comp, &out);
    }
    if (options.rebaseline) {
        const dir = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "zig-out" });
        try Io.Dir.cwd().createDirPath(io, dir);
        try Io.Dir.cwd().writeFile(io, .{ .sub_path = try std.fs.path.join(arena, &.{ dir, "float.certs.new" }), .data = out.items });
    }
    if (options.filter.len == 0) {
        var it = certs.keyIterator();
        while (it.next()) |rel| {
            const known = for (all) |f| {
                if (std.mem.eql(u8, f.rel, rel.*)) break true;
            } else false;
            if (known) continue;
            failed += 1;
            std.debug.print("STALE {s}: float.certs names a fixture that is not in the corpus\n", .{rel.*});
        }
    }
    std.debug.print("diff-float: {d} fixtures, {d} certificates checked, {d} failures\n", .{ seen, checked, failed });
    if (failed != 0) return error.DiffFloatFailed;
}

test "FC1: a timer's event is the host's answer, so an `old` certificate completes" {
    // Oracle: §5.10.3 a timer fires or not; the body is finite either way.
    try expectCert(
        \\`include "disciplines.vams"
        \\module fc1(p, n); inout p, n; electrical p, n; real x;
        \\  analog begin @(timer(1n)) x = 1; I(p, n) <+ V(p, n) + x; end
        \\endmodule
    , .old, null);
}

test "FC2: a divisor guarded at a closed 0 has the smallest subnormal as its witness" {
    // Oracle: r = 5e-324 passes `r > 0` and V(p,n)/r overflows for |V| >= 1.
    try expectCert(
        \\`include "disciplines.vams"
        \\module fc2(p, n); inout p, n; electrical p, n;
        \\  parameter real r = 1 from [0:inf);
        \\  analog if (r > 0) I(p, n) <+ V(p, n) / r;
        \\endmodule
    , .new, null);
}

test "WITNESS: $mfactor is any positive real, so a divisor of it has a witness" {
    // Oracle: §6.3.6 an instance's multiplicity is a positive real the
    // netlist sets; at $mfactor = 5e-324, V(p,n) / $mfactor overflows
    // (a potential contribution: §6.3.6 scales a flow one by it already).
    try expectCert(
        \\`include "disciplines.vams"
        \\module wm(p, n); inout p, n; electrical p, n;
        \\  analog V(p, n) <+ I(p, n) / $mfactor;
        \\endmodule
    , .new, null);
}

test "WITNESS: $simparam$str is any string, so a branch on it being empty has a witness" {
    // Oracle: §9.15 Table 9-28's strings are the host's; at a nonempty "cwd"
    // and R = 5e-324, 1.0 / R overflows (simparam_str_cwd_host_table.va).
    try expectCert(
        \\`include "disciplines.vams"
        \\module ws(p, n); inout p, n; electrical p, n; parameter real R = 1 from (0:inf); string c;
        \\  analog begin c = $simparam$str("cwd"); I(p, n) <+ ((c == "") ? 0.0 : 1.0 / R) * V(p, n); end
        \\endmodule
    , .new, null);
}

test "WITNESS: a VPI user function's value is any finite real, so a run goes past it" {
    // Oracle: §12.22.2 a user system function's value is its host's; the run
    // must reach V(p,n) / r, which overflows at r = 5e-324 (sampnhold.va's
    // `$sampler` before its load's divisor).
    try expectCert(
        \\`include "disciplines.vams"
        \\module wu(p, n); inout p, n; electrical p, n; parameter real r = 1 from (0:inf); real y;
        \\  analog begin y = $myfunc(1.0); I(p, n) <+ V(p, n) / r; end
        \\endmodule
    , .new, null);
}

test "WITNESS: an integer input tries 1, so a branch on `s == 1` has a witness" {
    // Oracle: §3.4 an integer parameter with no range admits 1; there V(p,n)
    // / r overflows at r = 5e-324 (supply_sensitive_bridge_via_connect_rule.va's
    // `lvl == 1'b1` branch).
    try expectCert(
        \\`include "disciplines.vams"
        \\module wi(p, n); inout p, n; electrical p, n; parameter integer s = 0; parameter real r = 1 from (0:inf);
        \\  analog if (s == 1) I(p, n) <+ V(p, n) / r;
        \\endmodule
    , .new, null);
}

/// Checks unit 0 of the one-module source `src` as certificate `side`
/// and expects `check`'s answer: null (it holds) or its reason's prefix.
fn expectCert(src: []const u8, side: judge.Side, want: ?[]const u8) !void {
    const io = std.testing.io;
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    try tmp.dir.writeFile(io, .{ .sub_path = "m.va", .data = src });
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const path = try tmp.dir.realPathFileAlloc(io, "m.va", a);
    const comp = try Compilation.create(std.heap.page_allocator, io, .{
        .paths = try a.dupe([]const u8, &.{path}),
        .include_dirs = try a.dupe([]const u8, &.{try std.fs.path.join(a, &.{ repo_env.fixtureRoot(), "include" })}),
        .std_defs = false,
        .sim = .verilog_a,
        .target = .lint,
    });
    defer comp.destroy();
    try comp.update();
    const got = try check(a, comp, .{ .unit = 0, .side = side });
    if (want) |w| {
        try std.testing.expect(got != null);
        try std.testing.expect(std.mem.startsWith(u8, got.?, w));
    } else if (got) |why| {
        std.debug.print("certificate fails: {s}\n", .{why});
        return error.TestUnexpectedResult;
    }
}

// ---- private ----

fn picked(rel: []const u8) bool {
    if (options.filter.len == 0) return true;
    var alts = std.mem.splitScalar(u8, options.filter, '|');
    while (alts.next()) |alt| if (std.mem.find(u8, rel, alt) != null) return true;
    return false;
}

/// `float.certs`: fixture to its lines.
fn readCerts(arena: Allocator, io: Io) !std.StringHashMapUnmanaged([]const judge.Cert) {
    const path = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "tests/differential/float.certs" });
    const text = Io.Dir.cwd().readFileAlloc(io, path, arena, .limited(1 << 24)) catch |e| switch (e) {
        error.FileNotFound => return .empty,
        else => return e,
    };
    var lists: std.StringArrayHashMapUnmanaged(std.ArrayList(judge.Cert)) = .empty;
    var lines = std.mem.splitScalar(u8, text, '\n');
    while (lines.next()) |line| {
        if (line.len == 0 or line[0] == '#') continue;
        var f = std.mem.tokenizeScalar(u8, line, ' ');
        const rel = f.next() orelse return error.CertLineMalformed;
        const unit = try std.fmt.parseInt(u32, f.next() orelse return error.CertLineMalformed, 10);
        const side = std.meta.stringToEnum(judge.Side, f.next() orelse return error.CertLineMalformed) orelse return error.CertLineMalformed;
        const gop = try lists.getOrPut(arena, rel);
        if (!gop.found_existing) gop.value_ptr.* = .empty;
        try gop.value_ptr.append(arena, .{ .unit = unit, .side = side });
    }
    var map: std.StringHashMapUnmanaged([]const judge.Cert) = .empty;
    for (lists.keys(), lists.values()) |k, v| try map.put(arena, k, v.items);
    return map;
}

/// The new compiler on fixture `f`'s harness inputs, stopped after the
/// analysis (`.lint`): what `vera-next` rates before it builds.
fn newSide(arena: Allocator, io: Io, f: fixture.Fixture) !*Compilation {
    const root = repo_env.fixtureRoot();
    const src = try std.fs.path.join(arena, &.{ root, f.rel });
    const dirs = try arena.dupe([]const u8, &.{ try std.fs.path.join(arena, &.{ root, "include" }), std.fs.path.dirname(src).? });
    const comp = try Compilation.create(std.heap.page_allocator, io, .{
        .paths = try arena.dupe([]const u8, &.{src}),
        .include_dirs = dirs,
        .std_defs = false,
        .sim = if (f.lang == .verilog_a) .verilog_a else .verilog_ams,
        .target = .lint,
    });
    errdefer comp.destroy();
    try comp.update();
    return comp;
}

/// Whether certificate `c` holds on `comp`'s verdict; null when it does,
/// else why not.
fn check(arena: Allocator, comp: *Compilation, c: judge.Cert) !?[]const u8 {
    const an = if (comp.analysis) |*x| x else return "the new side has no analysis";
    const f = if (comp.float) |*x| x else return "the new side has no float verdict";
    if (c.unit >= f.verdict.modes.len) return "no such unit";
    const mode = f.verdict.modes[c.unit];
    const roots = try codegen.floatRoots(arena, &an.air, &an.device);
    assert(roots.len == f.verdict.modes.len);
    const slice = try falsify.oracleSlice(arena, an.air, roots[c.unit].refs);
    var model: Model = try .init(arena, an, &comp.zcu.intern_pool);
    return switch (c.side) {
        .new => if (mode != .strict)
            "the new side rates the unit .optimized"
        else if (try witness(arena, &model, slice))
            null
        else
            "no witness: no legal input makes the unit's slice non-finite",
        .old => if (mode != .optimized)
            "the new side rates the unit .strict"
        else
            try falsifyBox(arena, &model, slice, f.verdict.box(c.unit)),
        .label => if (mode != .strict)
            "the new side rates the unit .optimized"
        else
            try labelInSlice(arena, comp, c.unit, slice),
    };
}

/// ZL: null when the new side's W0650 for `unit` labels no location (the
/// culprit had none) or labels one an instruction on `slice` has
/// (`Compilation.instLocs`, Sema's sources: nothing of the prover's walk);
/// else why not.
fn labelInSlice(arena: Allocator, comp: *Compilation, unit: u32, slice: []const bool) !?[]const u8 {
    const locs = try Compilation.instLocs(arena, comp);
    assert(locs.len == slice.len);
    const d = try comp.getAllErrors();
    const head = try std.fmt.allocPrint(arena, "unit {d} ", .{unit});
    for (d.messages()) |i| {
        const m = d.message(i);
        if (m.tag.code != .W0650 or !std.mem.startsWith(u8, d.string(m.msg), head)) continue;
        const labels = d.labels(i);
        if (labels.len == 0) return null;
        const at = labels[0].loc;
        for (locs, slice) |l, in| if (in and std.meta.eql(l, at)) return null;
        return "the label points outside the unit's slice";
    }
    return "the new side prints no W0650 for the unit";
}

/// The interpreter's inputs over one device: every `arg` at its default,
/// every probe at 0, and what each `arg` may take.
const Model = struct {
    an: *const Analysis,
    ip: *const InternPool,
    args: []Value,
    probes: []f64,
    /// Per `arg` index: its row's §3.4.2 ranges, its type, its default.
    ranges: []const []const Device.Range,
    kind: []const Kind,
    defaults: []const Value,
    /// The `arg` indexes and probe indexes on the slice being checked.
    slice_args: []const u32 = &.{},
    slice_probes: []const u32 = &.{},
    /// The host's draws (`hostCall`), seeded.
    prng: std.Random.DefaultPrng = .init(seed),

    const Kind = enum { real, integer, string };

    fn init(arena: Allocator, an: *const Analysis, ip: *const InternPool) !Model {
        const d = &an.device;
        const n: u32 = @intCast(d.params.len);
        const kind = try arena.alloc(Kind, n);
        @memset(kind, .real);
        var n_probes: u32 = 0;
        for (an.air.instructions.items(.tag), an.air.instructions.items(.data)) |t, data| switch (t) {
            .arg => if (data.ty_index.index < n) {
                const ty = data.ty_index.ty;
                kind[data.ty_index.index] = if (ty == InternPool.Index.integer_type) .integer else if (ty == InternPool.Index.string_type) .string else .real;
            },
            .probe => n_probes = @max(n_probes, data.ty_index.index + 1),
            else => {}, // else: not an input
        };
        const ranges = try arena.alloc([]const Device.Range, n);
        const defaults = try arena.alloc(Value, n);
        for (ranges, defaults, kind, d.params.items(.default), 0..) |*r, *v, k, def, i| {
            r.* = d.paramRanges(@fromBackingInt(@as(u32, @intCast(i))));
            const c: Value = switch (ip.indexToKey(def)) {
                .float => |x| .{ .real = x },
                .int => |x| .{ .int = if (x.storage == .small) x.storage.small else 0 },
                .str => |x| .{ .str = ip.stringToSlice(x) },
                else => .{ .real = 0 }, // else: no folded default
            };
            v.* = switch (k) {
                .real => .{ .real = if (c == .int) @floatFromInt(c.int) else if (c == .real) c.real else 0 },
                .integer => .{ .int = if (c == .int) c.int else if (c == .real) math.lossyCast(i64, @round(c.real)) else 0 },
                .string => if (c == .str) c else .{ .str = "" },
            };
        }
        const probes = try arena.alloc(f64, n_probes);
        @memset(probes, 0);
        return .{ .an = an, .ip = ip, .args = try arena.dupe(Value, defaults), .probes = probes, .ranges = ranges, .kind = kind, .defaults = defaults };
    }

    /// Restricts the varied inputs to the leaves of `slice`.
    fn onSlice(m: *Model, arena: Allocator, slice: []const bool) !void {
        var args: std.ArrayList(u32) = .empty;
        var probes: std.ArrayList(u32) = .empty;
        for (m.an.air.instructions.items(.tag), m.an.air.instructions.items(.data), slice) |t, data, in| {
            if (!in) continue;
            switch (t) {
                .arg => if (data.ty_index.index < m.args.len and m.kind[data.ty_index.index] != .string) try args.append(arena, data.ty_index.index),
                .probe => try probes.append(arena, data.ty_index.index),
                else => {}, // else: not an input
            }
        }
        m.slice_args = args.items;
        m.slice_probes = probes.items;
    }

    /// One run at the current inputs: whether a value on `slice` was ±inf
    /// or NaN, and whether the run reached its end.
    fn run(m: *Model, scratch: Allocator, slice: []const bool) !Ran {
        var w: Watch = .{ .slice = slice, .rand = m.prng.random() };
        const r = interp.run(scratch, m.an.air, m.ip, .{
            .args = m.args,
            .probes = m.probes,
            .loop_cap = loop_cap,
            .observe = .{ .ctx = &w, .seen = Watch.seen },
            .calls = .{ .ctx = &w, .value = hostCall },
            .paths_zero = true,
            .math = .device,
        });
        _ = r catch |e| switch (e) {
            error.OutOfMemory => return e,
            error.NoValue, error.LoopCap, error.Unsupported => return .{ .nonfinite = w.nonfinite, .complete = false, .why = e, .callee = w.unsupported, .drew = w.drew },
        };
        return .{ .nonfinite = w.nonfinite, .complete = true, .drew = w.drew };
    }
};

/// One run: whether a value on the slice was ±inf or NaN, whether it
/// reached its end, and if not why (and the callee `hostCall` refused).
/// `drew`: the host answered a call, so a replay of the point may differ.
const Ran = struct { nonfinite: bool, complete: bool, why: ?anyerror = null, callee: ?u32 = null, drew: bool = false };

/// A run's observer: whether a real on the slice was ±inf or NaN.
const Watch = struct {
    slice: []const bool,
    nonfinite: bool = false,
    /// The last callee `hostCall` could not answer.
    unsupported: ?u32 = null,
    /// Draws the host's answers that vary (events fired, the time).
    rand: std.Random,
    /// The host answered some call (`hostCall`).
    drew: bool = false,

    fn seen(ctx: *anyopaque, inst: Inst.Index, v: Value) void {
        const w: *Watch = @ptrCast(@alignCast(ctx));
        if (v == .real and w.slice[@backingInt(inst)] and !math.isFinite(v.real)) w.nonfinite = true;
    }
};

/// The host's answers a device's analog body asks for, as a first point
/// sees them; anything else the run cannot compute.
fn hostCall(ctx: *anyopaque, callee: u32, args: []const Value) interp.Error!Value {
    const w: *Watch = @ptrCast(@alignCast(ctx));
    errdefer w.unsupported = callee;
    w.drew = true;
    // §12.22.2 a VPI user function (a callee past the table): its host's
    // value, any finite real.
    if (callee > math.maxInt(@typeInfo(SysFn.Tag).@"enum".tag_type)) return .{ .real = drawReal(w.rand) };
    const tag: SysFn.Tag = @fromBackingInt(@intCast(callee));
    // A task's call has no value anything reads.
    if (SysFn.get(tag).ty == .none) return .{ .int = 0 };
    return switch (tag) {
        .transition, .absdelay, .slew => args[0],
        // §3.3 Table 3-3's string comparison.
        .@"str$cmp" => if (args[0] != .str or args[1] != .str) error.Unsupported else .{ .int = switch (std.mem.order(u8, args[0].str, args[1].str)) {
            .lt => -1,
            .eq => 0,
            .gt => 1,
        } },
        .limexp => .{ .real = @exp(if (args[0] == .real) args[0].real else @floatFromInt(args[0].int)) },
        // §6.3.6 the multiplicity is any positive real the netlist sets.
        .@"$mfactor" => .{ .real = drawPositive(w.rand) },
        .@"$hflip", .@"$vflip" => .{ .real = 1 },
        .@"$xposition", .@"$yposition", .@"$angle" => .{ .real = 0 },
        .@"$temperature" => .{ .real = 300.15 },
        // A §5.10 event or analysis phase fires or not: either, drawn.
        .initial_step, .final_step, .@"analog$initial", .cross, .above => .{ .int = @intFromBool(w.rand.boolean()) },
        // §9.18 time is non-negative and finite, and may be late.
        .@"$abstime" => .{ .real = drawTime(w.rand) },
        // A print operand's width record: the operand.
        .@"display$width" => args[0],
        // The rest from the LRM's value set of the function, drawing its
        // extremes: never `Air.CallFacts`, which the prover reads.
        else => switch (SysFn.get(tag).family) {
            // §5.10.3 a monitored event fires or not.
            .event => .{ .int = @intFromBool(w.rand.boolean()) },
            // §9.13: an integer generator returns a 32-bit integer; a real one any finite real.
            .random => switch (SysFn.get(tag).ty) {
                .int => .{ .int = drawInt(w.rand) },
                else => .{ .real = drawReal(w.rand) }, // else: `$rdist_*`
            },
            else => switch (tag) {
                // §4.5.9 `analysis()`, §9.19 `$param_given`, `$port_connected`, §9.6 plusargs: 0 or 1.
                .analysis, .@"$param_given", .@"$port_connected", .@"$test$plusargs", .@"$value$plusargs" => .{ .int = @intFromBool(w.rand.boolean()) },
                // §9.15 kT/q at a positive finite temperature.
                .@"$vt" => .{ .real = 8.617333262e-5 * (1 + 1e4 * w.rand.float(f64)) },
                // §9.18 time is non-negative and finite.
                .@"$realtime" => .{ .real = drawTime(w.rand) },
                else => switch (SysFn.get(tag).ty) {
                    .int => .{ .int = drawInt(w.rand) }, // a file function's count or status, `$clog2`, a query
                    .real => .{ .real = drawReal(w.rand) }, // `ddx`, `idt`, a filter's output, `$simparam`: any finite real
                    .str => .{ .str = if (w.rand.boolean()) "" else "x" }, // `$simparam$str`: the host's, empty or not
                    .none => unreachable, // a task returned above
                },
            },
        },
    };
}

/// A 32-bit integer, its extremes and small values one in five each.
fn drawInt(r: std.Random) i64 {
    return switch (r.uintLessThan(u8, 10)) {
        0 => 0,
        1 => 1,
        2 => -1,
        3 => math.minInt(i32),
        4 => math.maxInt(i32),
        else => r.int(i32),
    };
}

/// Any finite real: 0, ±1 and ±floatMax one in six each, else within ±1e3.
fn drawReal(r: std.Random) f64 {
    const max = math.floatMax(f64);
    return switch (r.uintLessThan(u8, 6)) {
        0 => 0,
        1 => 1,
        2 => -1,
        3 => max,
        4 => -max,
        else => (r.float(f64) * 2 - 1) * 1e3,
    };
}

/// A positive finite real: 1, the smallest subnormal, floatMax, else in (0, 1e3].
fn drawPositive(r: std.Random) f64 {
    return switch (r.uintLessThan(u8, 4)) {
        0 => 1,
        1 => math.floatTrueMin(f64),
        2 => math.floatMax(f64),
        else => (1 - r.float(f64)) * 1e3,
    };
}

/// A time: 0, a draw in [0, 1) or 1e300, one in three each.
fn drawTime(r: std.Random) f64 {
    return switch (r.uintLessThan(u8, 3)) {
        0 => 0,
        1 => r.float(f64),
        else => 1e300,
    };
}

/// Whether `x` lies in parameter ranges `ranges`: inside some `from` range
/// (when there is one) and inside no `exclude` one (§3.4.2).
fn admits(ranges: []const Device.Range, x: f64) bool {
    var from = false;
    var inside = false;
    for (ranges) |r| {
        if (r.strings) continue;
        const in = (if (r.lo) |lo| (if (r.lo_closed) x >= lo else x > lo) else true) and
            (if (r.hi) |hi| (if (r.hi_closed) x <= hi else x < hi) else true);
        if (r.exclude) {
            if (in) return false;
        } else {
            from = true;
            inside = inside or in;
        }
    }
    return !from or inside;
}

/// The candidate values of real or integer `arg` `k` inside its ranges:
/// each finite end (a closed one itself) and the next double inside it,
/// ±floatMax with no bound, ±the smallest subnormal, ±1 for an integer, the
/// default.
fn candidates(arena: Allocator, m: *const Model, k: u32) ![]const Value {
    var xs: std.ArrayList(f64) = .empty;
    const max = math.floatMax(f64);
    var ranged = false;
    for (m.ranges[k]) |r| {
        if (r.strings or r.exclude) continue;
        ranged = true;
        // A finite end itself when closed, and the next double inside it
        // either way (`nextAfter` of 0 is the smallest subnormal).
        if (r.lo) |lo| if (math.isFinite(lo)) {
            if (r.lo_closed) try xs.append(arena, lo);
            try xs.append(arena, math.nextAfter(f64, lo, math.inf(f64)));
        } else try xs.append(arena, -max) else try xs.append(arena, -max);
        if (r.hi) |hi| if (math.isFinite(hi)) {
            if (r.hi_closed) try xs.append(arena, hi);
            try xs.append(arena, math.nextAfter(f64, hi, -math.inf(f64)));
        } else try xs.append(arena, max) else try xs.append(arena, max);
    }
    if (!ranged) try xs.appendSlice(arena, &.{ -max, max, 0 });
    // A divisor's smallest magnitudes, where the range admits them; an
    // integer's own (a digital level the analog half tests, `lvl == 1`).
    try xs.appendSlice(arena, &.{ math.floatTrueMin(f64), -math.floatTrueMin(f64) });
    if (m.kind[k] == .integer) try xs.appendSlice(arena, &.{ 1, -1 });
    const def = m.defaults[k];
    try xs.append(arena, if (def == .real) def.real else @floatFromInt(def.int));
    var out: std.ArrayList(Value) = .empty;
    for (xs.items) |x| {
        if (!admits(m.ranges[k], x)) continue;
        const v: Value = if (m.kind[k] == .integer) .{ .int = math.lossyCast(i64, @round(x)) } else .{ .real = x };
        const dup = for (out.items) |o| {
            if (std.meta.eql(o, v)) break true;
        } else false;
        if (!dup) try out.append(arena, v);
    }
    if (out.items.len == 0) try out.append(arena, def);
    return out.items;
}

/// Whether some point of the candidate product (every combination up to
/// `witness_points_max`, replayed up to it while the host draws, else that
/// many seeded picks) makes a value on `slice` ±inf or NaN.
fn witness(arena: Allocator, m: *Model, slice: []const bool) !bool {
    try m.onSlice(arena, slice);
    const probe_values = [_]f64{ -bound, -1, 0, 1, bound };
    const arg_cands = try arena.alloc([]const Value, m.slice_args.len);
    for (arg_cands, m.slice_args) |*c, k| c.* = try candidates(arena, m, k);
    var total: u64 = 1;
    for (arg_cands) |c| total = std.math.mul(u64, total, c.len) catch math.maxInt(u64);
    for (m.slice_probes) |_| total = std.math.mul(u64, total, probe_values.len) catch math.maxInt(u64);
    const full = total <= witness_points_max;
    var prng: std.Random.DefaultPrng = .init(seed);
    const rand = prng.random();
    var scratch: std.heap.ArenaAllocator = .init(std.heap.page_allocator);
    defer scratch.deinit();
    // A point whose run asks the host is replayed (its draws differ, a late
    // `$abstime` among them) until the budget is spent.
    var drew = false;
    for (0..witness_points_max) |p| {
        if (full and p >= total and !drew) break;
        _ = scratch.reset(.retain_capacity);
        var digit = if (full) p % total else p;
        for (arg_cands, m.slice_args) |c, k| {
            const pick = if (full) digit % c.len else rand.uintLessThan(usize, c.len);
            digit /= c.len;
            m.args[k] = c[pick];
        }
        for (m.slice_probes) |u| {
            const pick = if (full) digit % probe_values.len else rand.uintLessThan(usize, probe_values.len);
            digit /= probe_values.len;
            m.probes[u] = probe_values[pick];
        }
        const r = try m.run(scratch.allocator(), slice);
        if (r.nonfinite) return true;
        drew = drew or r.drew;
    }
    return false;
}

/// Null when `points` seeded points inside `box` leave every value on
/// `slice` finite; else the point that did not.
fn falsifyBox(arena: Allocator, m: *Model, slice: []const bool, box: []const Air.Float.Guard) !?[]const u8 {
    try m.onSlice(arena, slice);
    var prng: std.Random.DefaultPrng = .init(seed);
    const rand = prng.random();
    var scratch: std.heap.ArenaAllocator = .init(std.heap.page_allocator);
    defer scratch.deinit();
    var complete: u32 = 0;
    var last: Ran = .{ .nonfinite = false, .complete = false };
    for (0..points) |_| {
        _ = scratch.reset(.retain_capacity);
        for (m.slice_args) |k| {
            const x = sampleIn(rand, guardOf(box, .arg, k), m.ranges[k]);
            m.args[k] = if (m.kind[k] == .integer) .{ .int = math.lossyCast(i64, @round(x)) } else .{ .real = x };
        }
        for (m.slice_probes) |u| m.probes[u] = sampleIn(rand, guardOf(box, .probe, u) orelse Air.Interval{ .lo = -bound, .hi = bound }, &.{});
        // The point must lie in the box the proof assumed.
        const inside = for (box) |g| {
            const x = switch (g.leaf) {
                .arg => switch (m.args[g.index]) {
                    .real => |r| r,
                    .int => |n| @as(f64, @floatFromInt(n)),
                    .array, .str => continue,
                },
                .probe => m.probes[g.index],
            };
            if (!g.admits(x)) break false;
        } else true;
        if (!inside) continue;
        const r = try m.run(scratch.allocator(), slice);
        if (r.nonfinite) return try std.fmt.allocPrint(arena, "a non-finite value on the slice inside the guard box (args {any}, probes {any}): a soundness bug of Air.Float", .{ m.args, m.probes });
        complete += @intFromBool(r.complete);
        if (!r.complete) last = r;
    }
    if (complete == 0) return try std.fmt.allocPrint(arena, "no run completed: {?t}{s}{s}", .{ last.why, if (last.callee != null) " at callee " else "", if (last.callee) |c| calleeName(c) else "" });
    return null;
}

fn guardOf(box: []const Air.Float.Guard, leaf: Air.Float.Guard.Leaf, index: u32) ?Air.Interval {
    for (box) |g| if (g.leaf == leaf and g.index == index) return g.iv;
    return null;
}

/// A value inside `iv` (or, with no guard, any value `ranges` admit): an
/// end a tenth of the time each, else a uniform draw between the finite
/// ends.
fn sampleIn(rand: std.Random, iv: ?Air.Interval, ranges: []const Device.Range) f64 {
    const max = math.floatMax(f64);
    const lo0, const hi0, const lo_open, const hi_open = if (iv) |v| .{ v.lo, v.hi, v.lo_open, v.hi_open } else .{ -max, max, false, false };
    const lo = if (math.isFinite(lo0)) (if (lo_open) math.nextAfter(f64, lo0, math.inf(f64)) else lo0) else -max;
    const hi = if (math.isFinite(hi0)) (if (hi_open) math.nextAfter(f64, hi0, -math.inf(f64)) else hi0) else max;
    // Bounded: a draw ranges reject is retried a few times, then the end.
    for (0..16) |_| {
        const t = rand.float(f64);
        const x = if (t < 0.1) lo else if (t < 0.2) hi else lo * (1 - t) + hi * t;
        if (admits(ranges, x)) return x;
    }
    return lo;
}

/// `float.certs` lines for fixture `f`: every unit one driver warns W0650
/// for and the other does not (`vera` at the default bound, `vera-next`,
/// each `--lint` on the harness's inputs), when its certificate holds.
fn rebaseline(a: Allocator, arena: Allocator, io: Io, f: fixture.Fixture, comp: *Compilation, out: *std.ArrayList(u8)) !void {
    const args = try fixture.argv(a, f, repo_env.fixtureRoot());
    const work = try std.fs.path.join(a, &.{ repo_env.repoRoot(), "zig-out", "float-work" });
    try Io.Dir.cwd().createDirPath(io, std.fs.path.dirname(work).?);
    const env = try a.create(std.process.Environ.Map);
    env.* = try std.testing.environ.createMap(a);
    var units: [2][]const judge.W0650 = undefined;
    for ([2][]const u8{ comp_options.vera, comp_options.vera_next }, &units, 0..) |path, *u, side| {
        var argv: std.ArrayList([]const u8) = .empty;
        try argv.append(a, "--lint");
        if (side == 0) try argv.append(a, std.fmt.comptimePrint("--unknown-bound={d}", .{bound}));
        try argv.appendSlice(a, args[1..]); // past `--run`/`--check`
        // Absolute: the child runs in `work`.
        const exe = try Io.Dir.cwd().realPathFileAlloc(io, path, a);
        const run = try judge.run(a, io, exe, argv.items, work, env, false);
        if (run.status != 0) return;
        u.* = try judge.w0650Blocks(a, run.stderr);
    }
    for (units, 0..) |own, side| for (own) |b| {
        const twin: ?judge.W0650 = for (units[1 - side]) |o| {
            if (o.unit == b.unit) break o;
        } else null;
        if (twin) |o| {
            // ZL: a unit both print, once (from the old side), whose blocks
            // differ past the headline and `-->` line.
            if (side == 1 or std.mem.eql(u8, b.text, o.text) or !std.mem.eql(u8, judge.twoLines(b.text), judge.twoLines(o.text))) continue;
            if (try check(a, comp, .{ .unit = b.unit, .side = .label })) |why| {
                std.debug.print("UNCERTIFIED {s} {d} label: {s}\n", .{ f.rel, b.unit, why });
                continue;
            }
            try out.print(arena, "{s} {d} label\n", .{ f.rel, b.unit });
            continue;
        }
        const c: judge.Cert = .{ .unit = b.unit, .side = if (side == 0) .old else .new };
        if (try check(a, comp, c)) |why| {
            std.debug.print("UNCERTIFIED {s} {d} {t}: {s}\n", .{ f.rel, b.unit, c.side, why });
            continue;
        }
        try out.print(arena, "{s} {d} {t}\n", .{ f.rel, b.unit, c.side });
    };
}

fn calleeName(c: u32) []const u8 {
    if (c > math.maxInt(@typeInfo(SysFn.Tag).@"enum".tag_type)) return "(a user function)";
    const tag: SysFn.Tag = @fromBackingInt(@intCast(c));
    return @tagName(tag);
}
