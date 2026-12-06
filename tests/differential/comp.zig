//! `zig build golden` and `zig build test-exe-native`: every conformance
//! test under the fixture root, run by `vera-next` with the command line
//! the suite's own harness gives it (`comp/fixture.zig`), each in a fresh
//! directory.
//! `golden` (research/plan/switch.md P5a): `-Dgolden-record=DIR` writes each
//! fixture's run to `<DIR>/<list>/<rel>.run` (`memo.encodeRun`, the work
//! directory, fixture root and checkout as tokens); `-Dgolden-against=DIR`
//! holds each run to its file on exit status, stderr byte for byte, stdout
//! and every file written (`comp/judge.zig` `compare`), and fails each
//! recorded run whose fixture is gone. Five rows (`v_options`): the
//! harness line itself (`comp`), and a `.v` fixture's line with `--run`
//! swapped for `--emit-exe` (then the binary it built: `digital_exe`),
//! `--emit-rtlil` (`rtlil`) or `--check` (`digital_device`), and a
//! `.va`/`.vams` fixture's with its mode flag swapped for `--emit-verilog
//! --allow=W0650` (`verilog`). A golden is "unchanged", not "right": it
//! guards refactors; its provenance is the snapshot's `PROVENANCE`.
//! Determinism: against a snapshot, `-Dgolden-j1=N` of the `comp` row's
//! fixtures run again at `--jobs=1` and must write the bytes they wrote at
//! the CPU count.
//! `test-exe-native` (list `native`, docs/rewrite/digital.md step 2): each
//! `.v` fixture's `--emit-exe` binary, and each `.v` under
//! `tests/differential/native/` (`tools/gen_native_v.py`), runs twice, as
//! built (its native step) and with `VERA_INTERPRET=1` (the interpreter
//! alone); the two runs must agree byte for byte. A known difference is a
//! line of `native.xfail` (`<path> <owner>: <first difference>`); a listed
//! fixture that agrees, or that is not in the corpus, fails the run until
//! its line goes.
//! `-Dgolden-filter=` runs a subset (`|` between alternatives).
//! No LRM clause: this holds VerA to its own recorded runs and its native
//! step to its interpreter.
//!
//! Contents: tests only.

const std = @import("std");
const Io = std.Io;
const Allocator = std.mem.Allocator;
const assert = std.debug.assert;
const options = @import("comp_options");
const repo_env = @import("repo_env");
/// Which row this is: `flag` replaces a fixture's mode flag ("" for the
/// harness line itself), `name` is its snapshot directory (or list
/// `native`), and `native` says this is `test-exe-native`.
const v_run = @import("v_options");
const fixture = @import("comp/fixture.zig");
const judge = @import("comp/judge.zig");
const memo = @import("comp/memo.zig");
const vpi = @import("comp/vpi.zig");
const Fixture = fixture.Fixture;

/// The snapshot this run records or is held to; null for `test-exe-native`.
const Golden = struct { dir: []const u8, record: bool };
const golden: ?Golden = if (v_run.native) null else if (options.golden_record) |d| .{ .dir = d, .record = true } else if (options.golden_against) |d| .{ .dir = d, .record = false } else null;

/// The `--emit-verilog` row: analog fixtures, the mode flag replaced by these.
const verilog_row = std.mem.eql(u8, v_run.flag, "--emit-verilog");
const verilog_flags = [_][]const u8{ "--emit-verilog", "--allow=W0650" };

comptime {
    // List `native` runs the binaries `--emit-exe` builds.
    assert(!v_run.native or std.mem.eql(u8, v_run.flag, "--emit-exe"));
}

/// One fixture's outcome.
const Outcome = union(enum) {
    pending,
    agree,
    /// The backend `vera-next` named.
    not_built: []const u8,
    differ: struct { owner: []const u8, why: []const u8 },
    /// `--jobs=1` wrote other bytes than the CPU count did.
    nondeterministic: []const u8,
};

/// The shared state of one run, read by every worker.
const Shared = struct {
    io: Io,
    fixtures: []const Fixture,
    outcomes: []Outcome,
    next: std.atomic.Value(u32) = .init(0),
    env: *const std.process.Environ.Map,
    /// `env` with `VERA_INTERPRET=1`: list `native`'s interpreter-only run.
    env_interp: *const std.process.Environ.Map,
    /// `fixtures[0..main_len]` are the corpus's; the rest are list
    /// `native`'s generated fixtures (`addGenerated`).
    main_len: u32,
    work: []const u8,
    exe: []const u8,
    /// Every `j1_every`-th fixture runs again at `--jobs=1`.
    j1_every: u32,
    lock: std.Io.Mutex = .init,
    failed: ?anyerror = null,
};

/// `one`'s fixtures prefix this on a `rel` that names a file under
/// `tests/differential/native/` (`addGenerated`) instead of the fixture
/// root: `fixture.argv` cannot build its path.
const gen_prefix = "native-gen/";

// ---- private ----

fn runAll() !void {
    const gpa = std.heap.smp_allocator;
    const io = std.testing.io;
    var arena_state: std.heap.ArenaAllocator = .init(gpa);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    const all = try fixture.collect(arena, io, repo_env.fixtureRoot());
    var picked: std.ArrayList(Fixture) = .empty;
    for (all) |f| {
        if (verilog_row and f.lang != .verilog_a and f.lang != .verilog_ams) continue;
        if (!verilog_row and v_run.flag.len != 0 and f.lang != .verilog) continue;
        if (picks(f.rel)) try picked.append(arena, f);
    }
    const main_len: u32 = @intCast(picked.items.len);
    if (v_run.native) try addGenerated(arena, io, &picked);
    const env = try arena.create(std.process.Environ.Map);
    env.* = try std.testing.environ.createMap(arena);
    // One directory per row: the rows run in parallel under `golden`.
    const work = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "zig-out", "comp-work-" ++ v_run.name });
    try env.put("ZIG_LOCAL_CACHE_DIR", try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "zig-out", "comp-zig-cache" }));
    const env_interp = try arena.create(std.process.Environ.Map);
    env_interp.* = try std.testing.environ.createMap(arena);
    try env_interp.put("ZIG_LOCAL_CACHE_DIR", env.get("ZIG_LOCAL_CACHE_DIR").?);
    try env_interp.put("VERA_INTERPRET", "1");
    const outcomes = try arena.alloc(Outcome, picked.items.len);
    @memset(outcomes, .pending);
    const resample = golden != null and !golden.?.record and options.j1_sample != 0 and v_run.flag.len == 0;
    var shared: Shared = .{
        .io = io,
        .fixtures = picked.items,
        .outcomes = outcomes,
        .env = env,
        .env_interp = env_interp,
        .main_len = main_len,
        .work = work,
        // Absolute: each child runs in a directory of its own.
        .exe = try Io.Dir.cwd().realPathFileAlloc(io, options.vera_next, arena),
        .j1_every = if (resample) @max(1, main_len / options.j1_sample) else std.math.maxInt(u32),
    };
    const t0 = Io.Clock.awake.now(io);
    const threads = try arena.alloc(std.Thread, @max(1, options.jobs));
    for (threads) |*t| t.* = try std.Thread.spawn(.{}, worker, .{&shared});
    for (threads) |t| t.join();
    if (shared.failed) |e| return e;
    Io.Dir.cwd().deleteTree(io, work) catch {};
    const secs: u32 = @intCast(@divTrunc(t0.durationTo(Io.Clock.awake.now(io)).toNanoseconds(), std.time.ns_per_s));
    if (golden) |g| {
        if (try goldenReport(arena, &shared, g, picked.items[0..main_len], outcomes[0..main_len], secs) != 0) return error.GoldenFailed;
        return;
    }
    if (try report(arena, io, picked.items, outcomes, secs) != 0) return error.NativeFailed;
}

/// List `native`'s own fixtures (`tools/gen_native_v.py`'s checked-in `.v`
/// files, the oracle-set hole fixtures rarely hit): every `.v` under
/// `tests/differential/native/`, appended to `picked` with `rel` prefixed
/// `gen_prefix` so `one` resolves its path there, not under the fixture
/// root. A missing directory is nothing to add.
fn addGenerated(arena: Allocator, io: Io, picked: *std.ArrayList(Fixture)) !void {
    const dir_path = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "tests/differential/native" });
    var dir = Io.Dir.cwd().openDir(io, dir_path, .{ .iterate = true }) catch |e| switch (e) {
        error.FileNotFound => return,
        else => return e,
    };
    defer dir.close(io);
    var walker = try dir.walk(arena);
    defer walker.deinit();
    const start = picked.items.len;
    while (try walker.next(io)) |e| {
        if (e.kind != .file or !std.mem.endsWith(u8, e.path, ".v")) continue;
        const rel = try std.fmt.allocPrint(arena, gen_prefix ++ "{s}", .{e.path});
        if (!picks(rel)) continue;
        try picked.append(arena, .{ .rel = rel, .lang = .verilog, .compile_only = false, .reject = false });
    }
    std.mem.sort(Fixture, picked.items[start..], {}, struct {
        fn lt(_: void, a: Fixture, b: Fixture) bool {
            return std.mem.lessThan(u8, a.rel, b.rel);
        }
    }.lt);
}

fn worker(s: *Shared) void {
    var arena_state: std.heap.ArenaAllocator = .init(std.heap.smp_allocator);
    defer arena_state.deinit();
    // Bounded by the fixture count: each turn takes one index.
    while (true) {
        const k = s.next.fetchAdd(1, .monotonic);
        if (k >= s.fixtures.len) return;
        // Cap retained arena per worker so one giant device/transcript does not pin tens of MiB across every thread.
        _ = arena_state.reset(.{ .retain_with_limit = 4 << 20 });
        const out = one(arena_state.allocator(), s, k) catch |e| {
            s.lock.lockUncancelable(s.io);
            defer s.lock.unlock(s.io);
            s.failed = e;
            return;
        };
        // A fixture's directory goes once it is judged: kept to the run's
        // end they peaked at tens of GB of child caches (ESPice, 2026-11-26).
        const dir = std.fmt.allocPrint(arena_state.allocator(), "{s}/{d}-n", .{ s.work, k }) catch continue;
        Io.Dir.cwd().deleteTree(s.io, dir) catch {};
        s.lock.lockUncancelable(s.io);
        defer s.lock.unlock(s.io);
        s.outcomes[k] = kept(out);
    }
}

/// `o` with its texts copied out of the worker's arena, which the next
/// fixture resets.
fn kept(o: Outcome) Outcome {
    const gpa = std.heap.smp_allocator;
    return switch (o) {
        .pending, .agree => o,
        .not_built => |b| .{ .not_built = gpa.dupe(u8, b) catch "?" },
        .differ => |d| .{ .differ = .{ .owner = gpa.dupe(u8, d.owner) catch "?", .why = gpa.dupe(u8, d.why) catch "?" } },
        .nondeterministic => |w| .{ .nondeterministic = gpa.dupe(u8, w) catch "?" },
    };
}

/// Runs fixture `k`: its golden outcome, or (`v_run.native`) the binary
/// it built run twice; a generated fixture (`k >= main_len`) is list
/// `native`'s alone.
fn one(arena: Allocator, s: *Shared, k: u32) !Outcome {
    const f = s.fixtures[k];
    const w = try std.fmt.allocPrint(arena, "{s}/{d}-n", .{ s.work, k });
    if (f.lang == .vpi) {
        assert(golden != null);
        return goldenOutcome(arena, s.io, f, w, try vpiRun(arena, s, f, w));
    }
    const args = if (k >= s.main_len) gen: {
        assert(v_run.native and std.mem.startsWith(u8, f.rel, gen_prefix));
        break :gen try arena.dupe([]const u8, &.{ "--emit-exe", try std.fmt.allocPrint(arena, "{s}/tests/differential/native/{s}", .{ repo_env.repoRoot(), f.rel[gen_prefix.len..] }) });
    } else row: {
        const harness = try fixture.argv(arena, f, repo_env.fixtureRoot());
        if (verilog_row) break :row try std.mem.concat(arena, []const u8, &.{ &verilog_flags, harness[1..] });
        const a = try arena.dupe([]const u8, harness);
        if (v_run.flag.len != 0) a[0] = v_run.flag;
        break :row a;
    };
    const exec = std.mem.eql(u8, v_run.flag, "--emit-exe");
    if (v_run.native) return nativeOutcome(arena, try judge.runTwice(arena, s.io, s.exe, args, w, s.env, s.env_interp));
    const new = try judge.run(arena, s.io, s.exe, args, w, s.env, exec);
    if (k % s.j1_every == 0) {
        const one_job = try std.mem.concat(arena, []const u8, &.{ &.{"--jobs=1"}, args });
        const again = try judge.run(arena, s.io, s.exe, one_job, w, s.env, exec);
        if (try judge.compare(arena, new, again, f.lang == .verilog)) |why| return .{ .nondeterministic = why };
    }
    return goldenOutcome(arena, s.io, f, w, new);
}

/// A VPI fixture's run: its application built against `vera-vpi-next`
/// and run on its design (`comp/vpi.zig`). No -j1 resample: the library
/// takes no jobs.
fn vpiRun(arena: Allocator, s: *Shared, f: Fixture, w: []const u8) !judge.Run {
    const zig_exe = s.env.get("VERA_ZIG_EXE") orelse return error.NoZigExe;
    const a = try vpi.app(arena, s.io, repo_env.fixtureRoot(), f.rel);
    const include = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "lib/vpi/include" });
    return vpi.run(arena, s.io, zig_exe, options.vpi_lib, include, a, w, s.env);
}

/// List `native`'s outcome of one `--emit-exe` build run twice (`runTwice`):
/// the interpreter's run is the oracle ("old"), the native one "new".
fn nativeOutcome(arena: Allocator, both: [2]judge.Run) !Outcome {
    if (try judge.notBuilt(arena, both[0])) |b| return .{ .not_built = b };
    // `runTwice`'s same-binary-twice path never ran when the build
    // itself failed: both halves are one failed build, duplicated, and
    // would otherwise `compare` as agreeing with itself.
    if (judge.buildFailed(both[0])) |b| return .{ .not_built = b };
    const why = (try judge.compare(arena, both[1], both[0], true)) orelse return .agree;
    return .{ .differ = .{ .owner = "native", .why = why } };
}

/// Holds the outcomes to `native.xfail`, prints the tally, and returns the
/// failures: each unlisted difference and stale line.
fn report(arena: Allocator, io: Io, fixtures: []const Fixture, outcomes: []const Outcome, secs: u32) !u32 {
    assert(fixtures.len == outcomes.len);
    const xfail = try readList(arena, io, "tests/differential/native.xfail");
    var out: Io.Writer.Allocating = .init(arena);
    var t: struct { agree: u32 = 0, not_built: u32 = 0, differ: u32 = 0, listed: u32 = 0, failed: u32 = 0 } = .{};
    for (fixtures, outcomes) |f, o| {
        const line: ?[]const u8 = switch (o) {
            .pending => unreachable, // Every worker finished its fixtures.
            .agree => null,
            .not_built => |b| try std.fmt.allocPrint(arena, "not built: {s}", .{b}),
            .differ => |d| try std.fmt.allocPrint(arena, "{s}: {s}", .{ d.owner, d.why }),
            .nondeterministic => unreachable, // `one` resamples golden runs only.
        };
        switch (o) {
            .agree => t.agree += 1,
            .not_built => t.not_built += 1,
            else => t.differ += 1,
        }
        const l = line orelse {
            if (xfail.contains(f.rel)) {
                t.failed += 1;
                try out.writer.print("XPASS {s}: agrees now; delete its native.xfail line\n", .{f.rel});
            }
            continue;
        };
        const flat = try oneLine(arena, l);
        // A line covers its fixture only while the first difference is the
        // one it records.
        if (xfail.get(f.rel)) |r| {
            if (std.mem.eql(u8, r, flat)) {
                t.listed += 1;
                continue;
            }
            t.failed += 1;
            try out.writer.print("REASON {s}: its native.xfail line says `{s}`, the step now finds `{s}`\n", .{ f.rel, r, flat });
            continue;
        }
        t.failed += 1;
        try out.writer.print("FAIL {s} {s}\n", .{ f.rel, flat });
    }
    if (options.filter.len == 0) {
        var it = xfail.keyIterator();
        while (it.next()) |rel| {
            const known = for (fixtures) |f| {
                if (std.mem.eql(u8, f.rel, rel.*)) break true;
            } else false;
            if (known) continue;
            t.failed += 1;
            try out.writer.print("STALE {s}: native.xfail names a fixture that is not in the corpus\n", .{rel.*});
        }
    }
    std.debug.print("{s}native: {d} fixtures in {d} s: {d} agree, {d} not built, {d} differ; {d} in native.xfail, {d} failures\n", .{ out.written(), fixtures.len, secs, t.agree, t.not_built, t.differ, t.listed, t.failed });
    return t.failed;
}

/// Whether `-Dgolden-filter=` picks `rel` (`|` between alternatives; the
/// empty filter picks every fixture).
fn picks(rel: []const u8) bool {
    var alts = std.mem.splitScalar(u8, options.filter, '|');
    while (alts.next()) |alt| if (std.mem.find(u8, rel, alt) != null) return true;
    return false;
}

/// Golden mode's outcome of fixture `f`, whose run in `w` gave `new`:
/// recorded to its `.run` file (`.agree`, or a difference when the run is
/// not storable: a timeout, a signal or an I/O failure), or compared with
/// it (a missing or unreadable file is a difference).
fn goldenOutcome(arena: Allocator, io: Io, f: Fixture, w: []const u8, new: judge.Run) !Outcome {
    const g = golden.?;
    const paths = [_][]const u8{ w, repo_env.fixtureRoot(), repo_env.repoRoot() };
    const path = try std.fmt.allocPrint(arena, "{s}/" ++ v_run.name ++ "/{s}.run", .{ g.dir, f.rel });
    if (g.record) {
        const bytes = (try memo.encodeRun(arena, new, &paths)) orelse
            return .{ .differ = .{ .owner = "golden", .why = "the run is not storable (a timeout, a signal or an I/O failure)" } };
        try Io.Dir.cwd().createDirPath(io, std.fs.path.dirname(path).?);
        try Io.Dir.cwd().writeFile(io, .{ .sub_path = path, .data = bytes });
        return .agree;
    }
    const bytes = Io.Dir.cwd().readFileAlloc(io, path, arena, .unlimited) catch |e| switch (e) {
        error.FileNotFound => return .{ .differ = .{ .owner = "golden", .why = "no recorded run" } },
        else => return e,
    };
    const old = (try memo.decodeRun(arena, bytes, &paths)) orelse
        return .{ .differ = .{ .owner = "golden", .why = "the recorded run does not decode" } };
    const why = (try judge.compare(arena, old, new, f.lang == .verilog)) orelse return .agree;
    return .{ .differ = .{ .owner = "golden", .why = why } };
}

/// Golden mode's tally, printed: every picked fixture whose run was not
/// recorded, does not match its record or is not deterministic fails by
/// name, and against a snapshot so does every record under `<dir>/<list>`
/// the filter picks that no fixture has. Recording writes
/// `<dir>/<list>/PROVENANCE` (one per row: the rows run as processes of
/// their own). Returns the failures.
fn goldenReport(arena: Allocator, s: *const Shared, g: Golden, fixtures: []const Fixture, outcomes: []const Outcome, secs: u32) !u32 {
    assert(fixtures.len == outcomes.len);
    const io = s.io;
    var failed: u32 = 0;
    var seen: std.StringHashMapUnmanaged(void) = .empty;
    for (fixtures, outcomes) |f, o| {
        try seen.put(arena, f.rel, {});
        switch (o) {
            .agree => {},
            .differ => |d| {
                failed += 1;
                std.debug.print("FAIL {s} golden: {s}\n", .{ f.rel, try oneLine(arena, d.why) });
            },
            .nondeterministic => |w| {
                failed += 1;
                std.debug.print("FAIL {s} golden: -j1 and -jN differ: {s}\n", .{ f.rel, try oneLine(arena, w) });
            },
            .pending, .not_built => unreachable, // `one` gives a golden row only these.
        }
    }
    const list_dir = try std.fs.path.join(arena, &.{ g.dir, v_run.name });
    if (g.record) {
        const version = try std.process.run(arena, io, .{ .argv = &.{ s.exe, "--version" }, .environ_map = s.env });
        const head = try std.process.run(arena, io, .{ .argv = &.{ "git", "-C", repo_env.repoRoot(), "rev-parse", "HEAD" }, .environ_map = s.env });
        const now: u64 = @intCast(@max(0, Io.Clock.real.now(io).toSeconds()));
        const year_day = (std.time.epoch.EpochSeconds{ .secs = now }).getEpochDay().calculateYearDay();
        const month_day = year_day.calculateMonthDay();
        const text = try std.fmt.allocPrint(arena, "{s} commit {s} recorded {d}-{d:0>2}-{d:0>2} by zig build golden -Dgolden-record\n" ++ v_run.name ++ ": {d} runs\n", .{
            std.mem.trim(u8, version.stdout, " \n"), std.mem.trim(u8, head.stdout, " \n"), year_day.year, month_day.month.numeric(), month_day.day_index + 1, fixtures.len - failed,
        });
        try Io.Dir.cwd().createDirPath(io, list_dir);
        try Io.Dir.cwd().writeFile(io, .{ .sub_path = try std.fs.path.join(arena, &.{ list_dir, "PROVENANCE" }), .data = text });
    } else {
        var dir = try Io.Dir.cwd().openDir(io, list_dir, .{ .iterate = true });
        defer dir.close(io);
        var walker = try dir.walk(arena);
        defer walker.deinit();
        while (try walker.next(io)) |e| {
            if (e.kind != .file) continue;
            const rel = std.mem.cutSuffix(u8, e.path, ".run") orelse continue;
            if (!picks(rel) or seen.contains(rel)) continue;
            failed += 1;
            std.debug.print("FAIL {s} golden: a recorded run whose fixture is not in the corpus\n", .{rel});
        }
    }
    std.debug.print(v_run.name ++ " golden {s} {s}: {d} fixtures in {d} s, {d} failures\n", .{ if (g.record) "record" else "against", g.dir, fixtures.len, secs, failed });
    return failed;
}

/// `l` on one line: newlines and tabs as spaces, at most 300 bytes.
fn oneLine(arena: Allocator, l: []const u8) ![]const u8 {
    const s = try arena.dupe(u8, l[0..@min(l.len, 300)]);
    for (s) |*c| if (c.* == '\n' or c.* == '\t' or c.* == '\r') {
        c.* = ' ';
    };
    return s;
}

/// The fixture paths a list file names (`<path> <reason>` lines, `#`
/// comments).
fn readList(arena: Allocator, io: Io, rel: []const u8) !std.StringHashMapUnmanaged([]const u8) {
    const path = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), rel });
    const text = Io.Dir.cwd().readFileAlloc(io, path, arena, .limited(1 << 24)) catch |e| switch (e) {
        error.FileNotFound => return .empty,
        else => return e,
    };
    var set: std.StringHashMapUnmanaged([]const u8) = .empty;
    var lines = std.mem.splitScalar(u8, text, '\n');
    while (lines.next()) |line| {
        if (line.len == 0 or line[0] == '#') continue;
        const sp = std.mem.findScalar(u8, line, ' ') orelse return error.ListLineHasNoReason;
        // One line per fixture: its first difference.
        const gop = try set.getOrPut(arena, line[0..sp]);
        if (gop.found_existing) {
            std.debug.print("{s} names {s} twice: keep one line, its first difference\n", .{ rel, line[0..sp] });
            return error.ListNamesAFixtureTwice;
        }
        gop.value_ptr.* = line[sp + 1 ..];
    }
    return set;
}

test {
    _ = judge;
    _ = memo;
}

test "golden or native: every conformance test's run" {
    try runAll();
}

test "the harness's command lines are vera.conf's" {
    // Oracle: tests/conformance/tools/vera.conf's run.verilog-a row, by hand.
    const a = std.testing.allocator;
    var arena: std.heap.ArenaAllocator = .init(a);
    defer arena.deinit();
    const f: Fixture = .{ .rel = "verilog-a/ch04/x.va", .lang = .verilog_a, .compile_only = true, .reject = false };
    const got = try fixture.argv(arena.allocator(), f, "/r");
    const want = [_][]const u8{ "--check", "--sim=verilogA", "--no-std-defs", "-I", "/r/include", "-I", "/r/verilog-a/ch04", "/r/verilog-a/ch04/x.va" };
    try std.testing.expectEqual(want.len, got.len);
    for (want, got) |w, g| try std.testing.expectEqualStrings(w, g);
}
