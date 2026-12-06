//! `test-format`: `format_gen.zig`'s modules through `vera-next --run`,
//! each in a fresh directory, held to `tests/format.sha256`: one SHA-256
//! per module over the run's status, stdout (the `$strobe` text of every
//! conversion at every swept point), stderr and files, in `digests.zig`'s
//! format, recorded when the old driver's `appendConv` still agreed with
//! it byte for byte or by a ruling (B1; the rulings' clauses are in
//! `research/baseline/rulings.tsv`). `tests/printf_reference.zig` holds the
//! conversions to glibc's `snprintf` besides.
//! `-Dformat-filter=<k|k|...>` runs only those modules;
//! `-Dformat-record=FILE` writes the digests instead,
//! `-Dformat-against=FILE` holds them to another file.
//! No LRM clause of its own: `format_gen.zig` cites the conversions.
//!
//! Contents: tests only.

const std = @import("std");
const Io = std.Io;
const Allocator = std.mem.Allocator;
const options = @import("golden_options");
const format_options = @import("format_options");
const repo_env = @import("env");
const judge = @import("golden/judge.zig");
const format_gen = @import("format_gen.zig");
const digests = @import("digests.zig");

/// Modules run at once: each `--run` spawns `zig` (about 1.5 GB).
const jobs = 3;

// ---- private ----

const Shared = struct {
    io: Io,
    env: *const std.process.Environ.Map,
    exe: []const u8,
    work: []const u8,
    include: []const u8,
    /// Per module: its run's digest, or the error that stopped it.
    results: []anyerror![32]u8,
    next: std.atomic.Value(u32) = .init(0),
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
        var a: std.heap.ArenaAllocator = .init(std.heap.smp_allocator);
        defer a.deinit();
        s.results[k] = if (runOne(a.allocator(), s, k)) |r| runDigest(r) else |e| e;
    }
}

/// SHA-256 of a run: status, then each stream and file with its length.
fn runDigest(r: judge.Run) [32]u8 {
    var h: std.crypto.hash.sha2.Sha256 = .init(.{});
    h.update(&.{r.status});
    for ([_][]const u8{ r.stdout, r.stderr }) |t| {
        h.update(std.mem.asBytes(&@as(u64, t.len)));
        h.update(t);
    }
    for (r.files) |f| for ([_][]const u8{ f.path, f.bytes }) |t| {
        h.update(std.mem.asBytes(&@as(u64, t.len)));
        h.update(t);
    };
    return h.finalResult();
}

/// Module `k` through `vera-next --run`, in a fresh directory.
fn runOne(arena: Allocator, s: *Shared, k: u32) !judge.Run {
    const dir = try std.fmt.allocPrint(arena, "{s}/src{d}n", .{ s.work, k });
    try Io.Dir.cwd().createDirPath(s.io, dir);
    const src = try std.fmt.allocPrint(arena, "{s}/format{d}.va", .{ dir, k });
    try Io.Dir.cwd().writeFile(s.io, .{ .sub_path = src, .data = try format_gen.source(arena, k, .literal) });
    // `golden/fixture.zig`'s Verilog-A command line.
    const args = [_][]const u8{ "--run", "--sim=verilogA", "--no-std-defs", "-I", s.include, "-I", dir, src };
    const work = try std.fmt.allocPrint(arena, "{s}/{d}-n", .{ s.work, k });
    return judge.run(arena, s.io, s.exe, &args, work, s.env, false);
}

test "test-format: every literal $swrite conversion prints its recorded text" {
    const io = std.testing.io;
    var a: std.heap.ArenaAllocator = .init(std.heap.smp_allocator);
    defer a.deinit();
    const arena = a.allocator();
    const env = try arena.create(std.process.Environ.Map);
    env.* = try std.testing.environ.createMap(arena);
    try env.put("ZIG_LOCAL_CACHE_DIR", try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "zig-out", "comp-zig-cache" }));
    const results = try arena.alloc(anyerror![32]u8, format_gen.count);
    @memset(results, error.NotRun);
    var s: Shared = .{
        .io = io,
        .env = env,
        .exe = try Io.Dir.cwd().realPathFileAlloc(io, options.vera_next, arena),
        .work = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "zig-out", "format-work" }),
        .include = try std.fs.path.join(arena, &.{ repo_env.fixtureRoot(), "include" }),
        .results = results,
    };
    var threads: [jobs]std.Thread = undefined;
    for (&threads) |*t| t.* = try std.Thread.spawn(.{}, worker, .{&s});
    for (threads) |t| t.join();

    var got: std.StringArrayHashMapUnmanaged([32]u8) = .empty;
    for (results, 0..) |r, k| {
        if (!picked(@intCast(k))) continue;
        try got.put(arena, try std.fmt.allocPrint(arena, "format{d}", .{k}), try r);
    }
    const moved = try digests.settle(arena, io, repo_env.repoRoot(), "format", format_options.record, format_options.against, format_options.filter.len != 0, &got);
    std.debug.print("test-format: {d} modules, {d} digests named\n", .{ got.count(), moved });
    try std.testing.expect(got.count() != 0);
    try std.testing.expectEqual(@as(u32, 0), moved);
}
