//! `diff-format`: `format_gen.zig`'s modules through `vera --run` and
//! `vera-next --run`, each in a fresh directory, compared by diff-comp's
//! judge (`comp/judge.zig`): exit status, stderr, stdout (the `$strobe`
//! text of every conversion at every swept point) and every file written,
//! byte for byte. The old driver is the oracle (its `appendConv`); a
//! difference is a wrong conversion to fix on the new side, unless a line of
//! `format.rulings` names the module and the tiebreaker holds: the new
//! side's text is the old driver's for the same formats held in a variable
//! (`format_gen.Form.run_time`, the old run-time format kernel), byte for
//! byte. No `.xfail` list.
//! `-Dformat-filter=<k|k|...>` runs only those modules.
//! `-Dformat-record=FILE` / `-Dformat-against=FILE`: one SHA-256 per module
//! over the new run's status, stdout, stderr and files, in `digests.zig`'s
//! format (tests/format.sha256, B1).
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
const settle = @import("settle.zig");
const digests = @import("digests.zig");

/// The probe bound diff-comp gives the old driver (`comp.zig`
/// `old_bound_flag`): both W0650 rules read the same box.
const old_bound_flag = std.fmt.comptimePrint("--unknown-bound={d}", .{@import("air").Float.default_unknown_bound});
/// Modules run at once: each `--run` spawns `zig` (about 1.5 GB).
const jobs = 3;

// ---- private ----

/// One module's outcome, in `smp_allocator` (the workers share it).
const Result = struct {
    /// The first difference, or null when the drivers agree.
    why: ?[]const u8 = null,
    /// With a ruling: what the tiebreaker says the new side gave.
    got: []const u8 = "",
    /// The new run's digest (record/against).
    digest: [32]u8 = @splat(0),
};

/// What `got` is when the new side's text is the old side's for the same
/// formats held in a variable (`format_gen.Form.run_time`): a ruling's
/// `<expected>`.
const run_time_text = "the old run-time format's text";

const Shared = struct {
    io: Io,
    env: *const std.process.Environ.Map,
    old: []const u8,
    new: []const u8,
    work: []const u8,
    include: []const u8,
    /// Per module: a `format.rulings` line names it.
    ruled: []const bool,
    results: []Result,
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
        const r = one(a.allocator(), s, k) catch |e| Result{ .why = @errorName(e) };
        const gpa = std.heap.smp_allocator;
        s.results[k] = .{
            .why = if (r.why) |w| gpa.dupe(u8, w) catch "out of memory" else null,
            .got = gpa.dupe(u8, r.got) catch "out of memory",
            .digest = r.digest,
        };
    }
}

/// Module `k` through both drivers; a difference on a ruled module also
/// through the tiebreaker: the old driver on the run-time-format form.
fn one(arena: Allocator, s: *Shared, k: u32) !Result {
    const new = try runOne(arena, s, k, .new, .literal, "n");
    const old = try runOne(arena, s, k, .old, .literal, "o");
    const digest = runDigest(new);
    if (old.status != 0) return .{ .digest = digest, .why = try std.fmt.allocPrint(arena, "the old driver failed ({d}): {s}", .{ old.status, old.stderr[0..@min(old.stderr.len, 400)] }) };
    const why = (try judge.compare(arena, old, new, false)) orelse return .{ .digest = digest };
    if (!s.ruled[k]) return .{ .digest = digest, .why = why };
    const tie = try runOne(arena, s, k, .old, .run_time, "t");
    const tie_why = try tiebreak(arena, old, new, tie);
    return .{ .digest = digest, .why = why, .got = if (tie_why) |w| try std.fmt.allocPrint(arena, "against the old run-time format: {s}", .{w}) else run_time_text };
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

/// Null when every line where `old` and `new` differ (stdout, then stderr)
/// is `tie`'s line there: the run-time path differs from the literal one on
/// other conversions too (no recorded width, a run-time string's §2.7
/// value), so only the differing lines are its to settle. Same status and
/// files, and the same line counts, or why not.
fn tiebreak(arena: Allocator, old: judge.Run, new: judge.Run, tie: judge.Run) !?[]const u8 {
    if (old.status != new.status or tie.status != new.status) return "the exit statuses differ";
    if (old.files.len != 0 or new.files.len != 0) return "a run wrote a file";
    for ([_][3][]const u8{ .{ old.stdout, new.stdout, tie.stdout }, .{ old.stderr, new.stderr, tie.stderr } }) |t| {
        var lo = std.mem.splitScalar(u8, t[0], '\n');
        var ln = std.mem.splitScalar(u8, t[1], '\n');
        var lt = std.mem.splitScalar(u8, t[2], '\n');
        var n: u32 = 0;
        // Ends at the end of `new`'s text; a shorter `old` or `tie` is a miss.
        while (ln.next()) |b| : (n += 1) {
            const a = lo.next() orelse return "the old run printed fewer lines";
            const c = lt.next() orelse return "the run-time-format run printed fewer lines";
            if (std.mem.eql(u8, a, b) or std.mem.eql(u8, b, c)) continue;
            return try std.fmt.allocPrint(arena, "line {d}: old `{s}`, new `{s}`, old run-time `{s}`", .{ n + 1, a, b, c });
        }
        if (lo.next() != null or lt.next() != null) return "the new run printed fewer lines";
    }
    return null;
}

/// One driver on module `k` in `form`, in a fresh directory (`tag` names it).
fn runOne(arena: Allocator, s: *Shared, k: u32, side: enum { old, new }, form: format_gen.Form, tag: []const u8) !judge.Run {
    const dir = try std.fmt.allocPrint(arena, "{s}/src{d}{s}", .{ s.work, k, tag });
    try Io.Dir.cwd().createDirPath(s.io, dir);
    const src = try std.fmt.allocPrint(arena, "{s}/format{d}.va", .{ dir, k });
    try Io.Dir.cwd().writeFile(s.io, .{ .sub_path = src, .data = try format_gen.source(arena, k, form) });
    // `comp/fixture.zig`'s Verilog-A command line; the old driver also
    // gets diff-comp's probe bound.
    const args = [_][]const u8{ old_bound_flag, "--run", "--sim=verilogA", "--no-std-defs", "-I", s.include, "-I", dir, src };
    const work = try std.fmt.allocPrint(arena, "{s}/{d}-{s}", .{ s.work, k, tag });
    return switch (side) {
        .old => judge.run(arena, s.io, s.old, &args, work, s.env, false),
        .new => judge.run(arena, s.io, s.new, args[1..], work, s.env, false),
    };
}

test "diff-format: every literal $swrite conversion prints the old driver's text" {
    const io = std.testing.io;
    var a: std.heap.ArenaAllocator = .init(std.heap.smp_allocator);
    defer a.deinit();
    const arena = a.allocator();
    const env = try arena.create(std.process.Environ.Map);
    env.* = try std.testing.environ.createMap(arena);
    try env.put("ZIG_LOCAL_CACHE_DIR", try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "zig-out", "comp-zig-cache" }));
    var rulings = try settle.Rulings.read(arena, io, repo_env.repoRoot(), "format");
    // A ruling on a module the filter leaves out is not stale.
    var nth = rulings.map.count();
    while (nth > 0) {
        nth -= 1;
        const k = std.fmt.parseInt(u32, rulings.map.keys()[nth]["format".len..], 10) catch return error.BadRulingName;
        if (!picked(k)) rulings.map.orderedRemoveAt(nth);
    }
    const ruled = try arena.alloc(bool, format_gen.count);
    for (ruled, 0..) |*r, k| r.* = rulings.get(try std.fmt.allocPrint(arena, "format{d}", .{k})) != null;
    const results = try arena.alloc(Result, format_gen.count);
    @memset(results, .{});
    var s: Shared = .{
        .io = io,
        .env = env,
        .old = try Io.Dir.cwd().realPathFileAlloc(io, options.vera, arena),
        .new = try Io.Dir.cwd().realPathFileAlloc(io, options.vera_next, arena),
        .work = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "zig-out", "format-work" }),
        .include = try std.fs.path.join(arena, &.{ repo_env.fixtureRoot(), "include" }),
        .ruled = ruled,
        .results = results,
    };
    var threads: [jobs]std.Thread = undefined;
    for (&threads) |*t| t.* = try std.Thread.spawn(.{}, worker, .{&s});
    for (threads) |t| t.join();

    var ran: u32 = 0;
    var failures: u32 = 0;
    for (results, 0..) |r, k| {
        if (!picked(@intCast(k))) continue;
        ran += 1;
        const why = r.why orelse continue;
        const name = try std.fmt.allocPrint(arena, "format{d}", .{k});
        // Every module cites §9.4.3 (`format_gen.source`'s `//! lrm`).
        const unsettled = try rulings.settle(arena, name, &.{"9.4.3"}, r.got);
        if (unsettled == null) continue;
        failures += 1;
        std.debug.print("FAIL {s}: {s} ({s})\n", .{ name, why, unsettled.? });
    }
    var digested: u32 = 0;
    if (format_options.record.len != 0 or format_options.against.len != 0) {
        var got: std.StringArrayHashMapUnmanaged([32]u8) = .empty;
        for (results, 0..) |r, k| if (picked(@intCast(k))) try got.put(arena, try std.fmt.allocPrint(arena, "format{d}", .{k}), r.digest);
        digested = try digests.settle(arena, io, repo_env.repoRoot(), "format", format_options.record, format_options.against, format_options.filter.len != 0, &got);
    }
    var out: std.Io.Writer.Allocating = .init(arena);
    const stale = try rulings.finish(&out.writer);
    std.debug.print("{s}diff-format: {d} modules, {d} differ unsettled, {d} stale rulings\n", .{ out.written(), ran, failures, stale });
    try std.testing.expect(ran != 0);
    try std.testing.expectEqual(@as(u32, 0), failures + stale + digested);
}
