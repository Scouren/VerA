//! `zig build measure` (research/plan/switch.md P4): what F5 (memory) and
//! F6 (speed) of the switch read. Every fixture `diff-comp` found agreeing
//! (`zig-out/comp.agree`, P5a) runs under `vera` and under `vera-next`,
//! the side order alternating by fixture, each as a fresh child whose wall
//! time, CPU time (user + system, its waited-for children included) and
//! peak RSS (`wait4`'s rusage) make one `Row`. `text` mode measures VerA
//! alone: an analog fixture's harness flag becomes `--emit-zig -o
//! <work>/d.zig`, a `.v` fixture's `--elab`; `harness` runs the harness
//! line unchanged (a `zig` child's time included). Each side has its own
//! `ZIG_LOCAL_CACHE_DIR`, emptied at the start, and the first five
//! fixtures per language run once per side unrecorded.
//! Output: `zig-out/measure/<mode>.tsv` and per language n, median and p90
//! of new/old for wall, CPU and RSS, and the ten worst wall ratios by name.
//! `-Dmeasure-gate` (text mode) fails by name a fixture whose new RSS
//! exceeds old + 2,048 kB (F5), and a language whose median or p90 wall
//! ratio exceeds 1.0 (F6). `-Dmeasure-models=DIR`: every `.va` under DIR,
//! new side only, held to 64 MB and 300 ms CPU (ESPice's budgets); without
//! it those rows print `not measured` and the gate fails.
//! `-Dmeasure-record=FILE` writes the old side's rows, the baseline that
//! outlives `vera`. `-Dmeasure-new=PATH` stands in for `vera-next` (the
//! gate's red test). Linux only (rusage).
//! No LRM clause: this measures VerA against VerA.
//!
//! Contents: tests only.

const std = @import("std");
const builtin = @import("builtin");
const assert = std.debug.assert;
const Io = std.Io;
const Allocator = std.mem.Allocator;
const comp_options = @import("comp_options");
const options = @import("measure_options");
const repo_env = @import("repo_env");
const fixture = @import("comp/fixture.zig");
const Fixture = fixture.Fixture;

const Mode = enum(u1) { text, harness };
const Side = enum(u1) { old, new };

/// One child's measurement: cold, appended once per side per fixture.
const Row = struct { cpu_us: u64, fixture: u32, wall_us: u32, rss_kb: u32, status: u8, mode: Mode, side: Side };
comptime {
    assert(@sizeOf(Row) <= 24);
}

const mode: Mode = std.meta.stringToEnum(Mode, options.mode) orelse @compileError("-Dmeasure-mode is text or harness");
/// Fixtures per language run once per side before any is recorded.
const warmup_per_lang = 5;
/// Most fixtures `comp.agree` may name (`Row.fixture` and the sample).
const agree_max = 1 << 16;
/// F5: the new side's peak RSS may exceed the old side's by this much.
const rss_slack_kb = 2048;
/// ESPice's budgets for one model's `--emit-zig` (F5, F6).
const model_rss_kb = 64 << 10;
const model_cpu_us = 300_000;

const Shared = struct {
    io: Io,
    fixtures: []const Fixture,
    exes: [2][]const u8,
    /// `measure_spawn`, absolute: each child runs in its own directory.
    launcher: []const u8,
    envs: [2]*const std.process.Environ.Map,
    work: []const u8,
    next: std.atomic.Value(u32) = .init(0),
    lock: Io.Mutex = .init,
    rows: std.ArrayList(Row),
    failed: ?anyerror = null,
};

const Measured = struct { cpu_us: u64, wall_us: u32, rss_kb: u32, status: u8 };

test "measure: vera-next against vera on every agreeing fixture" {
    if (builtin.os.tag != .linux) return error.MeasureNeedsLinux;
    const io = std.testing.io;
    var arena_state: std.heap.ArenaAllocator = .init(std.heap.smp_allocator);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    const repo = repo_env.repoRoot();
    const out_dir = try std.fs.path.join(arena, &.{ repo, "zig-out", "measure" });
    const picked = try agreeing(arena, io, repo);
    var envs: [2]*const std.process.Environ.Map = undefined;
    for (&envs, [_][]const u8{ "old", "new" }) |*e, side| {
        const cache = try std.fmt.allocPrint(arena, "{s}/{s}-cache", .{ out_dir, side });
        Io.Dir.cwd().deleteTree(io, cache) catch {};
        const m = try arena.create(std.process.Environ.Map);
        m.* = try std.testing.environ.createMap(arena);
        try m.put("ZIG_LOCAL_CACHE_DIR", cache);
        e.* = m;
    }
    var s: Shared = .{
        .io = io,
        .fixtures = picked,
        .exes = .{
            try Io.Dir.cwd().realPathFileAlloc(io, comp_options.vera, arena),
            try Io.Dir.cwd().realPathFileAlloc(io, options.new_exe orelse comp_options.vera_next, arena),
        },
        .envs = envs,
        .launcher = try Io.Dir.cwd().realPathFileAlloc(io, options.launcher, arena),
        .work = try std.fs.path.join(arena, &.{ out_dir, "work" }),
        .rows = try .initCapacity(arena, 2 * picked.len),
    };
    try warmUp(arena, &s);
    const threads = try arena.alloc(std.Thread, @max(1, options.jobs));
    for (threads) |*t| t.* = try std.Thread.spawn(.{}, worker, .{&s});
    for (threads) |t| t.join();
    if (s.failed) |e| return e;
    Io.Dir.cwd().deleteTree(io, s.work) catch {};
    assert(s.rows.items.len == 2 * picked.len); // One row per side per fixture.
    std.mem.sort(Row, s.rows.items, {}, struct {
        fn lt(_: void, a: Row, b: Row) bool {
            return if (a.fixture != b.fixture) a.fixture < b.fixture else @backingInt(a.side) < @backingInt(b.side);
        }
    }.lt);
    try writeRows(arena, io, try std.fmt.allocPrint(arena, "{s}/{t}.tsv", .{ out_dir, mode }), picked, s.rows.items, null);
    if (options.record) |file| try writeRows(arena, io, file, picked, s.rows.items, .old);
    var failures = try summarize(arena, picked, s.rows.items);
    failures += try models(arena, &s);
    if (options.gate and failures != 0) return error.MeasureGateFailed;
}

// ---- private ----

/// The fixtures `zig-out/comp.agree` names, in its order, as `collect`
/// finds them (a `.c` application has no `vera` line and is left out),
/// every `-Dmeasure-sample`-th one when a sample is asked for.
fn agreeing(arena: Allocator, io: Io, repo: []const u8) ![]const Fixture {
    const text = try Io.Dir.cwd().readFileAlloc(io, try std.fs.path.join(arena, &.{ repo, "zig-out", "comp.agree" }), arena, .limited(1 << 24));
    var by_rel: std.StringHashMapUnmanaged(Fixture) = .empty;
    for (try fixture.collect(arena, io, repo_env.fixtureRoot())) |f| try by_rel.put(arena, f.rel, f);
    var all: std.ArrayList(Fixture) = .empty;
    var lines = std.mem.tokenizeScalar(u8, text, '\n');
    while (lines.next()) |rel| {
        const f = by_rel.get(rel) orelse return error.AgreeNamesAnUnknownFixture;
        if (f.lang != .vpi) try all.append(arena, f);
    }
    assert(all.items.len <= agree_max);
    if (options.sample == 0 or options.sample >= all.items.len) return all.items;
    const out = try arena.alloc(Fixture, options.sample);
    for (out, 0..) |*o, k| o.* = all.items[k * all.items.len / out.len];
    return out;
}

/// The first `warmup_per_lang` fixtures of each language, once per side,
/// unrecorded: the page cache and each side's Zig cache warm.
fn warmUp(arena: Allocator, s: *Shared) !void {
    var seen: std.EnumArray(fixture.Lang, u32) = .initFill(0);
    for (s.fixtures, 0..) |f, k| {
        const n = seen.getPtr(f.lang);
        if (n.* == warmup_per_lang) continue;
        n.* += 1;
        for ([_]Side{ .old, .new }) |side| _ = try run(arena, s, @intCast(k), side);
    }
}

fn worker(s: *Shared) void {
    var arena_state: std.heap.ArenaAllocator = .init(std.heap.smp_allocator);
    defer arena_state.deinit();
    // Bounded by the fixture count: each turn takes one index.
    while (true) {
        const k = s.next.fetchAdd(1, .monotonic);
        if (k >= s.fixtures.len) return;
        _ = arena_state.reset(.retain_capacity);
        // The side order alternates, so neither side always runs second
        // on a warm page cache.
        const order: [2]Side = if (k % 2 == 0) .{ .old, .new } else .{ .new, .old };
        for (order) |side| {
            const m = run(arena_state.allocator(), s, k, side) catch |e| {
                s.lock.lockUncancelable(s.io);
                defer s.lock.unlock(s.io);
                s.failed = e;
                return;
            };
            s.lock.lockUncancelable(s.io);
            defer s.lock.unlock(s.io);
            s.rows.appendAssumeCapacity(.{ .cpu_us = m.cpu_us, .fixture = k, .wall_us = m.wall_us, .rss_kb = m.rss_kb, .status = m.status, .mode = mode, .side = side });
        }
    }
}

/// Fixture `k`'s line for this mode, run by `side` in a fresh directory.
fn run(arena: Allocator, s: *Shared, k: u32, side: Side) !Measured {
    const f = s.fixtures[k];
    const work = try std.fmt.allocPrint(arena, "{s}/{d}-{t}", .{ s.work, k, side });
    Io.Dir.cwd().deleteTree(s.io, work) catch {};
    try Io.Dir.cwd().createDirPath(s.io, work);
    defer Io.Dir.cwd().deleteTree(s.io, work) catch {};
    const harness = try fixture.argv(arena, f, repo_env.fixtureRoot());
    const args: []const []const u8 = switch (mode) {
        .harness => harness,
        .text => if (f.lang == .verilog)
            try std.mem.concat(arena, []const u8, &.{ &.{"--elab"}, harness[1..] })
        else
            try std.mem.concat(arena, []const u8, &.{ &.{ "--emit-zig", "-o", try std.fs.path.join(arena, &.{ work, "d.zig" }) }, harness[1..] }),
    };
    return measured(arena, s, s.exes[@backingInt(side)], args, work, s.envs[@backingInt(side)]);
}

/// `exe args` run to completion in `work`, its output discarded, under
/// `measure_spawn` (a child of this big process would start at its RSS).
fn measured(arena: Allocator, s: *const Shared, exe: []const u8, args: []const []const u8, work: []const u8, env: *const std.process.Environ.Map) !Measured {
    const argv = try std.mem.concat(arena, []const u8, &.{ &.{ s.launcher, exe }, args });
    const r = try std.process.run(arena, s.io, .{ .argv = argv, .cwd = .{ .path = work }, .environ_map = env });
    if (r.term != .exited or r.term.exited != 0) return error.LauncherFailed;
    var it = std.mem.tokenizeAny(u8, r.stdout, " \n");
    var v: [4]u64 = undefined;
    for (&v) |*x| x.* = try std.fmt.parseInt(u64, it.next() orelse return error.LauncherFailed, 10);
    assert(v[0] > 0);
    return .{ .wall_us = @intCast(v[0]), .cpu_us = v[1], .rss_kb = @intCast(v[2]), .status = @intCast(v[3]) };
}

/// The rows as a table (`only`: one side's rows alone).
fn writeRows(arena: Allocator, io: Io, path: []const u8, fixtures: []const Fixture, rows: []const Row, only: ?Side) !void {
    var w: Io.Writer.Allocating = .init(arena);
    try w.writer.writeAll("fixture\tlang\tmode\tside\twall_us\tcpu_us\trss_kb\tstatus\n");
    for (rows) |r| {
        if (only) |o| if (r.side != o) continue;
        const f = fixtures[r.fixture];
        try w.writer.print("{s}\t{t}\t{t}\t{t}\t{d}\t{d}\t{d}\t{d}\n", .{ f.rel, f.lang, r.mode, r.side, r.wall_us, r.cpu_us, r.rss_kb, r.status });
    }
    if (std.fs.path.dirname(path)) |d| try Io.Dir.cwd().createDirPath(io, d);
    try Io.Dir.cwd().writeFile(io, .{ .sub_path = path, .data = w.written() });
}

/// Prints each language's ratios and worst ten; returns the gate's
/// failures (F5 by fixture, F6 by language), counted whether or not the
/// gate is on.
fn summarize(arena: Allocator, fixtures: []const Fixture, rows: []const Row) !u32 {
    var failures: u32 = 0;
    for (std.enums.values(fixture.Lang)) |lang| {
        var wall: std.ArrayList(f64) = .empty;
        var cpu: std.ArrayList(f64) = .empty;
        var rss: std.ArrayList(f64) = .empty;
        var worst: std.ArrayList(struct { ratio: f64, rel: []const u8 }) = .empty;
        // Sorted by fixture, then old before new: each pair is one fixture.
        var k: usize = 0;
        while (k < rows.len) : (k += 2) {
            const old = rows[k];
            const new = rows[k + 1];
            assert(old.fixture == new.fixture and old.side == .old and new.side == .new);
            const f = fixtures[old.fixture];
            if (f.lang != lang) continue;
            const r = ratio(new.wall_us, old.wall_us);
            try wall.append(arena, r);
            try cpu.append(arena, ratio(new.cpu_us, old.cpu_us));
            try rss.append(arena, ratio(new.rss_kb, old.rss_kb));
            try worst.append(arena, .{ .ratio = r, .rel = f.rel });
            if (mode == .text and new.rss_kb > old.rss_kb + rss_slack_kb) {
                failures += 1;
                std.debug.print("FAIL {s} F5: new RSS {d} kB > old {d} kB + {d} kB\n", .{ f.rel, new.rss_kb, old.rss_kb, rss_slack_kb });
            }
        }
        if (wall.items.len == 0) continue;
        const w = quantiles(wall.items);
        const c = quantiles(cpu.items);
        const m = quantiles(rss.items);
        std.debug.print("{t} ({t}): n={d}  new/old wall median {d:.3} p90 {d:.3}, cpu median {d:.3} p90 {d:.3}, rss median {d:.3} p90 {d:.3}\n", .{ lang, mode, wall.items.len, w[0], w[1], c[0], c[1], m[0], m[1] });
        if (mode == .text and (w[0] > 1.0 or w[1] > 1.0)) {
            failures += 1;
            std.debug.print("FAIL {t} F6: wall ratio median {d:.3}, p90 {d:.3} (both must be <= 1.0)\n", .{ lang, w[0], w[1] });
        }
        std.mem.sort(@TypeOf(worst.items[0]), worst.items, {}, struct {
            fn gt(_: void, a: @TypeOf(worst.items[0]), b: @TypeOf(worst.items[0])) bool {
                return a.ratio > b.ratio;
            }
        }.gt);
        for (worst.items[0..@min(10, worst.items.len)]) |x| std.debug.print("  x{d:.3} {s}\n", .{ x.ratio, x.rel });
    }
    if (options.gate and mode != .text) {
        failures += 1;
        std.debug.print("FAIL the gate reads text mode only (-Dmeasure-mode=text)\n", .{});
    }
    return failures;
}

/// `-Dmeasure-models=DIR`: every `.va` under DIR through the new side's
/// `--emit-zig`, held to ESPice's budgets; returns the failures, one when
/// no DIR was given (`not measured`).
fn models(arena: Allocator, s: *Shared) !u32 {
    const dir_path = options.models orelse {
        std.debug.print("F5 models (<= 64 MB): not measured\nF6 models (<= 300 ms CPU): not measured\n", .{});
        return 1;
    };
    var dir = try Io.Dir.cwd().openDir(s.io, dir_path, .{ .iterate = true });
    defer dir.close(s.io);
    var walker = try dir.walk(arena);
    defer walker.deinit();
    var failures: u32 = 0;
    var n: u32 = 0;
    while (try walker.next(s.io)) |e| {
        if (e.kind != .file or !std.mem.endsWith(u8, e.path, ".va")) continue;
        n += 1;
        const path = try std.fs.path.join(arena, &.{ dir_path, e.path });
        const work = try std.fmt.allocPrint(arena, "{s}/model-{d}", .{ s.work, n });
        try Io.Dir.cwd().createDirPath(s.io, work);
        defer Io.Dir.cwd().deleteTree(s.io, work) catch {};
        const m = try measured(arena, s, s.exes[@backingInt(Side.new)], &.{ "--emit-zig", "-o", try std.fs.path.join(arena, &.{ work, "d.zig" }), "-I", std.fs.path.dirname(path).?, path }, work, s.envs[@backingInt(Side.new)]);
        const ok = m.rss_kb <= model_rss_kb and m.cpu_us <= model_cpu_us;
        if (!ok) failures += 1;
        std.debug.print("{s} model {s}: {d} kB, {d} us CPU, status {d}\n", .{ if (ok) "    " else "FAIL", e.path, m.rss_kb, m.cpu_us, m.status });
    }
    std.debug.print("models: {d} under {s}, {d} over budget\n", .{ n, dir_path, failures });
    return failures;
}

fn ratio(new: u64, old: u64) f64 {
    return @as(f64, @floatFromInt(new)) / @as(f64, @floatFromInt(@max(old, 1)));
}

/// The median and the 90th percentile (nearest rank) of `xs`, sorted in place.
fn quantiles(xs: []f64) [2]f64 {
    assert(xs.len != 0);
    std.mem.sort(f64, xs, {}, std.sort.asc(f64));
    return .{ xs[(xs.len - 1) / 2], xs[@min(xs.len - 1, (xs.len * 9 + 9) / 10 - 1)] };
}

test "quantiles: the median and the 90th percentile by nearest rank" {
    var xs = [_]f64{ 10, 1, 9, 2, 8, 3, 7, 4, 6, 5 };
    const q = quantiles(&xs);
    try std.testing.expectEqual(@as(f64, 5), q[0]);
    try std.testing.expectEqual(@as(f64, 9), q[1]);
    var one = [_]f64{3};
    try std.testing.expectEqual([2]f64{ 3, 3 }, quantiles(&one));
}
