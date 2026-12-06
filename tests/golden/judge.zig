//! One fixture's run, judged: a driver run in a fresh working directory
//! of its own (as conform runs a test in its work directory), and two runs
//! compared: the exit status, stderr (the whole diagnostic stream, byte for
//! byte), stdout, and every file the run wrote outside `.zig-cache`.
//! `golden` holds a run to its recording with it, `test-exe-native` a
//! binary's native run to its interpreted one.
//! No LRM clause: this compares VerA's runs.
//!
//! Contents:
//! - `pub const Run = struct` (`File`)
//! - `pub fn run(arena: Allocator, io: Io, exe: []const u8, args: []const []const u8, work: []const u8, env: *const std.process.Environ.Map, exec: bool) !Run`
//! - `pub fn runTwice(arena: Allocator, io: Io, exe: []const u8, args: []const []const u8, work: []const u8, env: *const std.process.Environ.Map, again: *const std.process.Environ.Map) ![2]Run`
//! - `pub fn compare(arena: Allocator, old: Run, new: Run, digital: bool) !?[]const u8`
//! - `pub fn notBuilt(arena: Allocator, new: Run) !?[]const u8`
//! - `pub fn buildFailed(new: Run) ?[]const u8`
//! - `pub fn written(arena: Allocator, io: Io, work: []const u8, skip: ?[]const u8) ![]const Run.File`

const std = @import("std");
const assert = std.debug.assert;
const Io = std.Io;
const Allocator = std.mem.Allocator;
/// One driver's run of one fixture.
pub const Run = struct {
    /// The exit status; 255 for a signal or a timeout.
    status: u8,
    stdout: []const u8,
    stderr: []const u8,
    /// Every file the run wrote, sorted, with its bytes.
    files: []const File,

    pub const File = struct { path: []const u8, bytes: []const u8 };
};

/// `Compilation.exitStatus` of a bundle whose errors are all stages not built.
const not_built_status = 126;

/// How long one driver may take on one fixture (conform's `-T 300`).
const timeout_s = 300;

/// Most files a run may write that are compared.
const files_max: u32 = 1 << 12;

/// Runs `exe args` in `work` (created fresh, removed after) and returns
/// what it printed and wrote, in `arena`. With `exec` (an `--emit-exe`),
/// a successful run's binary (the first line of its stdout) runs too, in
/// `work`: its status and stdout are the run's, its stderr follows the
/// build's.
pub fn run(arena: Allocator, io: Io, exe: []const u8, args: []const []const u8, work: []const u8, env: *const std.process.Environ.Map, exec: bool) !Run {
    return (try runWith(arena, io, exe, args, work, env, exec, null))[0];
}

/// `run` of an `--emit-exe` whose binary runs twice: under `env`, then
/// under `again` (test-exe-native's interpreter-only run). Both runs, in that
/// order; a failed build is both.
pub fn runTwice(arena: Allocator, io: Io, exe: []const u8, args: []const []const u8, work: []const u8, env: *const std.process.Environ.Map, again: *const std.process.Environ.Map) ![2]Run {
    return runWith(arena, io, exe, args, work, env, true, again);
}

/// "not built: " and the reason (`Outcome.not_built`'s text): the first
/// code `vera` raised (E1106-E1110, exit status 126), or null.
pub fn notBuilt(arena: Allocator, new: Run) !?[]const u8 {
    if (new.status != not_built_status) return null;
    const at = std.mem.find(u8, new.stderr, "error[") orelse return "backend driver";
    const rest = new.stderr[at + "error[".len ..];
    const name = rest[0 .. std.mem.findScalar(u8, rest, ']') orelse rest.len];
    return try std.fmt.allocPrint(arena, "code {s}", .{name});
}

/// A `--emit-exe` build that failed after accepting the design: the
/// driver's own "is an engine bug" marker (`src/Compilation/backend.zig`'s
/// "the generated executable does not compile — this is an engine bug, not
/// a problem with the design"), never a design-level refusal (a `//!
/// reject` fixture's status is never this marker). Distinct from
/// `notBuilt`'s status-126 "no backend": this build genuinely broke, and
/// `runWith`'s same-binary-twice path (`runTwice`) duplicates one failed
/// build into both runs, so it must never be left to compare as `agree`
/// against itself.
pub fn buildFailed(new: Run) ?[]const u8 {
    if (std.mem.find(u8, new.stderr, "is an engine bug") == null) return null;
    return "the generated executable does not compile (engine bug)";
}

/// Null when the runs agree on everything compared, else the first
/// difference. A dump's `$date` (the wall clock) is not compared.
pub fn compare(arena: Allocator, old: Run, new: Run, digital: bool) !?[]const u8 {
    _ = digital;
    if (old.status != new.status) return try std.fmt.allocPrint(arena, "exit status old {d}, new {d}", .{ old.status, new.status });
    const old_err = try unmeasured(arena, old.stderr);
    const new_err = try unmeasured(arena, new.stderr);
    if (!std.mem.eql(u8, old_err, new_err)) return try std.fmt.allocPrint(arena, "stderr: {s}", .{try firstDiff(arena, old_err, new_err)});
    if (!std.mem.eql(u8, old.stdout, new.stdout)) return try std.fmt.allocPrint(arena, "stdout: {s}", .{try firstDiff(arena, old.stdout, new.stdout)});
    if (old.files.len != new.files.len) return try std.fmt.allocPrint(arena, "the runs wrote {d} and {d} files", .{ old.files.len, new.files.len });
    for (old.files, new.files) |a, b| {
        if (!std.mem.eql(u8, a.path, b.path)) return try std.fmt.allocPrint(arena, "the runs wrote `{s}` and `{s}`", .{ a.path, b.path });
        if (!std.mem.eql(u8, undated(a.bytes), undated(b.bytes))) return try std.fmt.allocPrint(arena, "file `{s}`: {s}", .{ a.path, try firstDiff(arena, a.bytes, b.bytes) });
    }
    return null;
}

/// Every file under `work` outside `.zig-cache` but the one named `skip`,
/// sorted, with its bytes.
pub fn written(arena: Allocator, io: Io, work: []const u8, skip: ?[]const u8) ![]const Run.File {
    var dir = try Io.Dir.cwd().openDir(io, work, .{ .iterate = true });
    defer dir.close(io);
    var walker = try dir.walk(arena);
    defer walker.deinit();
    var list: std.ArrayList(Run.File) = .empty;
    while (try walker.next(io)) |e| {
        if (e.kind != .file) continue;
        if (std.mem.startsWith(u8, e.path, ".zig-cache")) continue;
        if (skip) |name| if (std.mem.eql(u8, e.path, name)) continue;
        if (list.items.len == files_max) return error.TooManyFiles;
        try list.append(arena, .{ .path = try arena.dupe(u8, e.path), .bytes = try dir.readFileAlloc(io, e.path, arena, .limited(1 << 26)) });
    }
    std.mem.sort(Run.File, list.items, {}, struct {
        fn lt(_: void, x: Run.File, y: Run.File) bool {
            return std.mem.lessThan(u8, x.path, y.path);
        }
    }.lt);
    return list.items;
}

// ---- private ----

/// Builds and runs `exe args` in `work` under `env`; when `again` is given
/// (an `--emit-exe` build, `exec`), the built binary runs a second time
/// under it and both runs come back, in that order. A failed build (or a
/// build with no exec) is both.
fn runWith(arena: Allocator, io: Io, exe: []const u8, args: []const []const u8, work: []const u8, env: *const std.process.Environ.Map, exec: bool, again: ?*const std.process.Environ.Map) ![2]Run {
    assert(exe.len != 0);
    assert(again == null or exec);
    const cwd = Io.Dir.cwd();
    cwd.deleteTree(io, work) catch {};
    try cwd.createDirPath(io, work);
    defer cwd.deleteTree(io, work) catch {};
    const argv = try std.mem.concat(arena, []const u8, &.{ &.{exe}, args });
    const r = std.process.run(arena, io, .{
        .argv = argv,
        .cwd = .{ .path = work },
        .environ_map = env,
        .timeout = .{ .duration = .{ .raw = .fromSeconds(timeout_s), .clock = .awake } },
    }) catch |e| switch (e) {
        error.Timeout => return @splat(.{ .status = 255, .stdout = "", .stderr = "timed out", .files = &.{} }),
        else => return e,
    };
    const status: u8 = switch (r.term) {
        .exited => |c| c,
        else => 255,
    };
    if (exec and status == 0) {
        const bin = std.mem.trimEnd(u8, r.stdout[0 .. std.mem.findScalar(u8, r.stdout, '\n') orelse r.stdout.len], " \r");
        if (bin.len != 0) {
            const first = try execBin(arena, io, bin, work, env, r.stderr);
            return .{ first, if (again) |e| try execBin(arena, io, bin, work, e, r.stderr) else first };
        }
    }
    return @splat(.{ .status = status, .stdout = r.stdout, .stderr = try unthreaded(arena, r.stderr), .files = try written(arena, io, work, null) });
}

/// The built binary `bin` run in `work` under `env`: its status and
/// stdout, its stderr after the build's `built`.
fn execBin(arena: Allocator, io: Io, bin: []const u8, work: []const u8, env: *const std.process.Environ.Map, built: []const u8) !Run {
    const x = std.process.run(arena, io, .{
        .argv = &.{bin},
        .cwd = .{ .path = work },
        .environ_map = env,
        .timeout = .{ .duration = .{ .raw = .fromSeconds(timeout_s), .clock = .awake } },
    }) catch |e| switch (e) {
        error.Timeout => return .{ .status = 255, .stdout = "", .stderr = "timed out", .files = &.{} },
        else => return e,
    };
    const x_status: u8 = switch (x.term) {
        .exited => |c| c,
        else => 255,
    };
    return .{ .status = x_status, .stdout = x.stdout, .stderr = try unthreaded(arena, try std.mem.concat(arena, u8, &.{ built, x.stderr })), .files = try written(arena, io, work, null) };
}

/// The first line the two texts differ on, both sides shown, short.
fn firstDiff(arena: Allocator, a: []const u8, b: []const u8) ![]const u8 {
    var la = std.mem.splitScalar(u8, a, '\n');
    var lb = std.mem.splitScalar(u8, b, '\n');
    var n: u32 = 1;
    while (true) : (n += 1) {
        const x = la.next();
        const y = lb.next();
        if (x == null and y == null) return "the same lines, different bytes";
        const xs = x orelse "<end>";
        const ys = y orelse "<end>";
        if (!std.mem.eql(u8, xs, ys)) return std.fmt.allocPrint(arena, "line {d}: old `{s}`, new `{s}`", .{ n, xs[0..@min(xs.len, 160)], ys[0..@min(ys.len, 160)] });
    }
}

/// `text` with a panic's `thread <id> panic` as `thread panic`: the id is
/// the OS's, not the compiler's output.
fn unthreaded(arena: Allocator, text: []const u8) ![]const u8 {
    const at = std.mem.find(u8, text, "thread ") orelse return text;
    var k = at + "thread ".len;
    while (k < text.len and std.ascii.isDigit(text[k])) k += 1;
    if (k == at + "thread ".len or !std.mem.startsWith(u8, text[k..], " panic")) return text;
    return std.mem.concat(arena, u8, &.{ text[0 .. at + "thread".len], text[k..] });
}

/// `text` with the numbers of §9.7.1 Table 9-25's level-2 statistics
/// (`bench.veraDiag`'s ` memory=<n> kB cpu=<x> s`) as `#`: the run's memory
/// and CPU time differ run to run, the line itself is compared.
fn unmeasured(arena: Allocator, text: []const u8) ![]const u8 {
    var out: std.ArrayList(u8) = .empty;
    var rest = text;
    while (std.mem.find(u8, rest, " memory=")) |at| {
        const mem = at + " memory=".len;
        const mem_end = digitsEnd(rest, mem);
        const cpu = mem_end + " kB cpu=".len;
        if (mem_end == mem or !std.mem.startsWith(u8, rest[mem_end..], " kB cpu=")) {
            try out.appendSlice(arena, rest[0..mem]);
            rest = rest[mem..];
            continue;
        }
        const cpu_end = digitsEnd(rest, cpu);
        if (cpu_end == cpu or !std.mem.startsWith(u8, rest[cpu_end..], " s")) {
            try out.appendSlice(arena, rest[0..mem]);
            rest = rest[mem..];
            continue;
        }
        try out.appendSlice(arena, rest[0..mem]);
        try out.appendSlice(arena, "# kB cpu=# s");
        rest = rest[cpu_end + " s".len ..];
    }
    try out.appendSlice(arena, rest);
    return out.items;
}

/// The end of the run of digits and dots in `text` from `from`.
fn digitsEnd(text: []const u8, from: usize) usize {
    var k = from;
    while (k < text.len and (std.ascii.isDigit(text[k]) or text[k] == '.')) k += 1;
    return k;
}

/// A dump past its `$date ... $end` section; any other file whole.
fn undated(bytes: []const u8) []const u8 {
    const at = std.mem.find(u8, bytes, "$date") orelse return bytes;
    const end = std.mem.findPos(u8, bytes, at, "$end") orelse return bytes;
    return bytes[end..];
}

test "buildFailed: the engine-bug marker is a failure, a clean run and a design refusal are not" {
    // Oracle: the exact marker `src/Compilation/backend.zig` prints when
    // `--emit-exe`'s generated executable fails to compile (grammar_
    // nullable_statement.v's regression, exit status old 0 new 1, slipped
    // past the native list's agree-with-itself `@splat`); a plain design
    // refusal's stderr never contains it.
    const broken: Run = .{ .status = 1, .stdout = "", .stderr = "error: x.v: the generated executable does not compile — this is an engine bug, not a problem with the design:\nx.tb.zig:1:1: error: unused local constant\n", .files = &.{} };
    try std.testing.expect(buildFailed(broken) != null);
    const ok: Run = .{ .status = 0, .stdout = "/tmp/x\n", .stderr = "", .files = &.{} };
    try std.testing.expect(buildFailed(ok) == null);
    const refused: Run = .{ .status = 1, .stdout = "", .stderr = "error[E1234]: the design does something the LRM forbids\n", .files = &.{} };
    try std.testing.expect(buildFailed(refused) == null);
}

test "compare: level-2 statistics agree whatever their numbers, and a missing statistics line still differs" {
    // Oracle: §9.7.1 Table 9-25 level 2 "prints simulation time, location,
    // and statistics about the memory and CPU time used"; the numbers are
    // the run's, the line is the driver's.
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    const a = arena.allocator();
    const old: Run = .{ .status = 0, .stdout = "", .stderr = "$finish: t=1 memory=15912 kB cpu=0.001 s (m)\n", .files = &.{} };
    const same: Run = .{ .status = 0, .stdout = "", .stderr = "$finish: t=1 memory=16040 kB cpu=0.012 s (m)\n", .files = &.{} };
    try std.testing.expectEqual(null, try compare(a, old, same, false));
    const missing: Run = .{ .status = 0, .stdout = "", .stderr = "$finish: t=1 (m)\n", .files = &.{} };
    try std.testing.expect((try compare(a, old, missing, false)) != null);
    // The time beside the statistics is still compared.
    const later: Run = .{ .status = 0, .stdout = "", .stderr = "$finish: t=2 memory=15912 kB cpu=0.001 s (m)\n", .files = &.{} };
    try std.testing.expect((try compare(a, old, later, false)) != null);
}
