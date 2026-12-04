//! `diff-format`: `format_gen.zig`'s modules through `vera --run` and
//! `vera-next --run`, each in a fresh directory, compared by diff-comp's
//! judge (`comp/judge.zig`): exit status, stderr, stdout (the `$strobe`
//! text of every conversion at every swept point) and every file written,
//! byte for byte. The old driver is the oracle (its `appendConv`); no
//! list: a difference is a wrong conversion to fix on the new side.
//! `-Dformat-filter=<k|k|...>` runs only those modules.
//! No LRM clause of its own: `format_gen.zig` cites the conversions.
//!
//! Contents: tests only.

const std = @import("std");
const Io = std.Io;
const Allocator = std.mem.Allocator;
const options = @import("comp_options");
const format_options = @import("format_options");
const repo_env = @import("repo_env");
const judge = @import("comp/judge.zig");
const format_gen = @import("format_gen.zig");

/// The probe bound diff-comp gives the old driver (`comp.zig`
/// `old_bound_flag`): both W0650 rules read the same box.
const old_bound_flag = std.fmt.comptimePrint("--unknown-bound={d}", .{@import("air").Float.default_unknown_bound});
/// Modules run at once: each `--run` spawns `zig` (about 1.5 GB).
const jobs = 3;

// ---- private ----

const Shared = struct {
    io: Io,
    env: *const std.process.Environ.Map,
    old: []const u8,
    new: []const u8,
    work: []const u8,
    include: []const u8,
    next: std.atomic.Value(u32) = .init(0),
    failures: std.atomic.Value(u32) = .init(0),
    ran: std.atomic.Value(u32) = .init(0),
};

fn picked(k: u32) bool {
    const f = format_options.filter;
    if (f.len == 0) return true;
    var it = std.mem.splitScalar(u8, f, '|');
    while (it.next()) |p| if ((std.fmt.parseInt(u32, p, 10) catch continue) == k) return true;
    return false;
}

fn worker(s: *Shared) void {
    // Ends when every module is claimed: `next` only grows.
    while (true) {
        const k = s.next.fetchAdd(1, .monotonic);
        if (k >= format_gen.count) return;
        if (!picked(k)) continue;
        _ = s.ran.fetchAdd(1, .monotonic);
        var a: std.heap.ArenaAllocator = .init(std.heap.smp_allocator);
        defer a.deinit();
        const why: ?[]const u8 = one(a.allocator(), s, k) catch |e| @errorName(e);
        if (why) |w| {
            _ = s.failures.fetchAdd(1, .monotonic);
            std.debug.print("FAIL format{d}: {s}\n", .{ k, w });
        }
    }
}

/// Module `k` through both drivers; null when they agree.
fn one(arena: Allocator, s: *Shared, k: u32) !?[]const u8 {
    const dir = try std.fmt.allocPrint(arena, "{s}/src{d}", .{ s.work, k });
    try Io.Dir.cwd().createDirPath(s.io, dir);
    const src = try std.fmt.allocPrint(arena, "{s}/format{d}.va", .{ dir, k });
    try Io.Dir.cwd().writeFile(s.io, .{ .sub_path = src, .data = try format_gen.source(arena, k) });
    // `comp/fixture.zig`'s Verilog-A command line.
    const args = [_][]const u8{ "--run", "--sim=verilogA", "--no-std-defs", "-I", s.include, "-I", dir, src };
    const new = try judge.run(arena, s.io, s.new, &args, try std.fmt.allocPrint(arena, "{s}/{d}-n", .{ s.work, k }), s.env, false);
    const old = try judge.run(arena, s.io, s.old, &([_][]const u8{old_bound_flag} ++ args), try std.fmt.allocPrint(arena, "{s}/{d}-o", .{ s.work, k }), s.env, false);
    if (old.status != 0) return try std.fmt.allocPrint(arena, "the old driver failed ({d}): {s}", .{ old.status, old.stderr[0..@min(old.stderr.len, 400)] });
    return judge.compare(arena, old, new, false);
}

test "diff-format: every literal $swrite conversion prints the old driver's text" {
    const io = std.testing.io;
    var a: std.heap.ArenaAllocator = .init(std.heap.smp_allocator);
    defer a.deinit();
    const arena = a.allocator();
    const env = try arena.create(std.process.Environ.Map);
    env.* = try std.testing.environ.createMap(arena);
    try env.put("ZIG_LOCAL_CACHE_DIR", try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "zig-out", "comp-zig-cache" }));
    var s: Shared = .{
        .io = io,
        .env = env,
        .old = try Io.Dir.cwd().realPathFileAlloc(io, options.vera, arena),
        .new = try Io.Dir.cwd().realPathFileAlloc(io, options.vera_next, arena),
        .work = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "zig-out", "format-work" }),
        .include = try std.fs.path.join(arena, &.{ repo_env.fixtureRoot(), "include" }),
    };
    var threads: [jobs]std.Thread = undefined;
    for (&threads) |*t| t.* = try std.Thread.spawn(.{}, worker, .{&s});
    for (threads) |t| t.join();
    std.debug.print("diff-format: {d} modules, {d} differ\n", .{ s.ran.load(.monotonic), s.failures.load(.monotonic) });
    try std.testing.expect(s.ran.load(.monotonic) != 0);
    try std.testing.expectEqual(@as(u32, 0), s.failures.load(.monotonic));
}
