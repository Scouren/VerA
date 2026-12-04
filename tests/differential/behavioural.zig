//! `--emit-verilog`'s rewrite oracle (`zig build diff-behavioural`): every
//! `.va`/`.vams` conformance test (its harness command line with the mode
//! flag replaced by `--emit-verilog`) and every `tests/beh_verilog` model
//! (with the arguments `build/external.zig` gives it), run by `vera` and by
//! `vera-next`, each in a fresh directory, compared on exit status, stdout
//! and stderr byte for byte (`comp/judge.zig`). Text emits only: no `zig`
//! child. A case the old side refuses before the backend (a nonzero status
//! with no `--emit-verilog: ` refusal: a front-end or Sema diagnostic) is
//! counted and not compared here: the same front end on the same command
//! line is diff-comp's, whose list holds its differences; every case the
//! old backend ran is compared whole, the new front end included. A known difference is a line of `behavioural.xfail` (`<path>
//! <reason>`); a listed fixture that agrees, or that is not in the corpus,
//! fails the run until its line goes. `-Dcomp-filter=` runs a subset,
//! `-Dcomp-rebaseline` writes `zig-out/behavioural.xfail.new` instead of
//! failing.
//! No LRM clause: this checks VerA's rewrite against VerA.
//!
//! Contents: tests only.

const std = @import("std");
const Io = std.Io;
const Allocator = std.mem.Allocator;
const assert = std.debug.assert;
const options = @import("comp_options");
const repo_env = @import("repo_env");
const fixture = @import("comp/fixture.zig");
const judge = @import("comp/judge.zig");

/// One command line both drivers run.
const Case = struct {
    /// The list key: a fixture's path under the fixture root, or
    /// `beh_verilog/<name>` (one per argument set).
    rel: []const u8,
    args: []const []const u8,
};

/// `build/external.zig`'s `--emit-verilog` rows, by model and arguments,
/// and `asym`.
const beh_rows = [_]struct { key: []const u8, va: []const u8, args: []const []const u8 }{
    .{ .key = "strongarm", .va = "strongarm", .args = &.{ "--power-pins", "--digital-pins", "clk,outp,outn" } },
    .{ .key = "async_ctrl", .va = "async_ctrl", .args = &.{ "--power-pins", "--digital-pins", "go adc_done xbar_rst adc_go latch_out done" } },
    .{ .key = "tq_chain", .va = "tq_chain", .args = &.{ "--power-pins", "--digital-pins", "in,tap1,tap2,tap3,tap4" } },
    .{ .key = "attrs", .va = "attrs", .args = &.{"--power-pins"} },
    .{ .key = "rc_charge", .va = "rc_charge", .args = &.{ "--digital-pins", "a,y" } },
    .{ .key = "rc_charge_c_inf", .va = "rc_charge", .args = &.{ "--digital-pins", "a,y", "--param", "c=inf" } },
    // Not an external row: rise != fall, so write.zig's rise/fall order shows.
    .{ .key = "asym", .va = "asym", .args = &.{ "--digital-pins", "a,y,z" } },
};

const Shared = struct {
    io: Io,
    cases: []const Case,
    /// Null where the drivers agree, else the first difference.
    outcomes: []?[]const u8,
    env: *const std.process.Environ.Map,
    work: []const u8,
    exe_old: []const u8,
    exe_new: []const u8,
    next: std.atomic.Value(usize) = .init(0),
    /// Cases the old side refused before its backend ran.
    frontend: std.atomic.Value(u32) = .init(0),
    lock: Io.Mutex = .init,
    failed: ?anyerror = null,
};

test "diff-behavioural: vera-next --emit-verilog writes what vera does" {
    const gpa = std.heap.smp_allocator;
    const io = std.testing.io;
    var arena_state: std.heap.ArenaAllocator = .init(gpa);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    const root = repo_env.fixtureRoot();
    var cases: std.ArrayList(Case) = .empty;
    for (beh_rows) |r| {
        const va = try std.fmt.allocPrint(arena, "{s}/tests/beh_verilog/{s}.va", .{ repo_env.repoRoot(), r.va });
        try cases.append(arena, .{ .rel = try std.fmt.allocPrint(arena, "beh_verilog/{s}", .{r.key}), .args = try std.mem.concat(arena, []const u8, &.{ &.{ "--emit-verilog", "--allow=W0650" }, r.args, &.{va} }) });
    }
    for (try fixture.collect(arena, io, root)) |f| {
        if (f.lang != .verilog_a and f.lang != .verilog_ams) continue;
        const argv = try fixture.argv(arena, f, root);
        // The mode flag (`--check`/`--run`) leads: `--emit-verilog` takes its place.
        assert(std.mem.startsWith(u8, argv[0], "--"));
        try cases.append(arena, .{ .rel = f.rel, .args = try std.mem.concat(arena, []const u8, &.{ &.{ "--emit-verilog", "--allow=W0650" }, argv[1..] }) });
    }
    var picked: std.ArrayList(Case) = .empty;
    for (cases.items) |c| {
        var alts = std.mem.splitScalar(u8, options.filter, '|');
        const hit = while (alts.next()) |alt| {
            if (std.mem.find(u8, c.rel, alt) != null) break true;
        } else false;
        if (hit) try picked.append(arena, c);
    }
    const env = try arena.create(std.process.Environ.Map);
    env.* = try std.testing.environ.createMap(arena);
    const outcomes = try arena.alloc(?[]const u8, picked.items.len);
    @memset(outcomes, null);
    var shared: Shared = .{
        .io = io,
        .cases = picked.items,
        .outcomes = outcomes,
        .env = env,
        .work = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "zig-out", "behavioural-work" }),
        // Absolute: each child runs in a directory of its own.
        .exe_old = try Io.Dir.cwd().realPathFileAlloc(io, options.vera, arena),
        .exe_new = try Io.Dir.cwd().realPathFileAlloc(io, options.vera_next, arena),
    };
    const threads = try arena.alloc(std.Thread, @max(1, options.jobs));
    for (threads) |*t| t.* = try std.Thread.spawn(.{}, worker, .{&shared});
    for (threads) |t| t.join();
    if (shared.failed) |e| return e;
    Io.Dir.cwd().deleteTree(io, shared.work) catch {};
    if (try report(arena, io, picked.items, outcomes, shared.frontend.load(.monotonic)) != 0 and !options.rebaseline) return error.DiffBehaviouralFailed;
}

fn worker(s: *Shared) void {
    var arena_state: std.heap.ArenaAllocator = .init(std.heap.smp_allocator);
    defer arena_state.deinit();
    // Bounded by the case count: each turn takes one index.
    while (true) {
        const k = s.next.fetchAdd(1, .monotonic);
        if (k >= s.cases.len) return;
        _ = arena_state.reset(.{ .retain_with_limit = 4 << 20 });
        const why = one(arena_state.allocator(), s, k) catch |e| {
            s.lock.lockUncancelable(s.io);
            defer s.lock.unlock(s.io);
            s.failed = e;
            return;
        };
        s.lock.lockUncancelable(s.io);
        defer s.lock.unlock(s.io);
        s.outcomes[k] = if (why) |w| std.heap.smp_allocator.dupe(u8, w) catch "?" else null;
    }
}

fn one(arena: Allocator, s: *Shared, k: usize) !?[]const u8 {
    const c = s.cases[k];
    const new = try judge.run(arena, s.io, s.exe_new, c.args, try std.fmt.allocPrint(arena, "{s}/{d}-n", .{ s.work, k }), s.env, false);
    const old = try judge.run(arena, s.io, s.exe_old, c.args, try std.fmt.allocPrint(arena, "{s}/{d}-o", .{ s.work, k }), s.env, false);
    if (old.status != 0 and std.mem.find(u8, old.stderr, "--emit-verilog: ") == null) {
        _ = s.frontend.fetchAdd(1, .monotonic);
        return null;
    }
    return judge.compare(arena, old, new, false);
}

/// Prints every unlisted difference, every listed agreement and every
/// stale line; returns their count.
fn report(arena: Allocator, io: Io, cases: []const Case, outcomes: []const ?[]const u8, frontend: u32) !u32 {
    const list_path = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "tests/differential/behavioural.xfail" });
    const text = Io.Dir.cwd().readFileAlloc(io, list_path, arena, .limited(1 << 24)) catch |e| switch (e) {
        error.FileNotFound => "",
        else => return e,
    };
    var listed: std.StringHashMapUnmanaged(void) = .empty;
    var lines = std.mem.splitScalar(u8, text, '\n');
    while (lines.next()) |line| {
        if (line.len == 0 or line[0] == '#') continue;
        try listed.put(arena, line[0 .. std.mem.findScalar(u8, line, ' ') orelse line.len], {});
    }
    var out: Io.Writer.Allocating = .init(arena);
    var new_list: Io.Writer.Allocating = .init(arena);
    var failed: u32 = 0;
    var differ: u32 = 0;
    for (cases, outcomes) |c, o| {
        const known = listed.contains(c.rel);
        if (o) |why| {
            differ += 1;
            const flat = try std.mem.replaceOwned(u8, arena, why, "\n", " ");
            try new_list.writer.print("{s} {s}\n", .{ c.rel, flat });
            if (known) continue;
            if (!options.rebaseline) failed += 1;
            try out.writer.print("FAIL {s} {s}\n", .{ c.rel, flat });
        } else if (known) {
            failed += 1;
            try out.writer.print("XPASS {s}: agrees now; delete its behavioural.xfail line\n", .{c.rel});
        }
    }
    if (options.filter.len == 0) {
        var it = listed.keyIterator();
        while (it.next()) |rel| {
            const there = for (cases) |c| {
                if (std.mem.eql(u8, c.rel, rel.*)) break true;
            } else false;
            if (there) continue;
            failed += 1;
            try out.writer.print("STALE {s}: behavioural.xfail names a case that is not in the corpus\n", .{rel.*});
        }
    }
    if (options.rebaseline) try Io.Dir.cwd().writeFile(io, .{ .sub_path = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "zig-out", "behavioural.xfail.new" }), .data = new_list.written() });
    std.debug.print("{s}behavioural: {d} cases ({d} refused by the old front end, diff-comp's), {d} differ, {d} failures\n", .{ out.written(), cases.len, frontend, differ, failed });
    return failed;
}
