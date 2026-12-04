//! diff-comp's VPI prong: a VPI fixture (a `.c` application, or a design
//! its same-stem `.c` names) -> the application built against one VPI
//! library and run on its design, as `vera.conf`'s `compile.vpi` and
//! `run.vpi` rows do; `comp.zig` runs it on the old library and the new and
//! compares the two runs with `judge.compare`.
//! No LRM clause: this checks VerA's rewrite against VerA.
//!
//! Contents:
//! - `pub const Side = enum`, `pub const App = struct`, `pub const cc_failed`
//! - `pub fn app(arena: Allocator, io: Io, root: []const u8, rel: []const u8) !App`
//! - `pub fn run(arena: Allocator, io: Io, zig_exe: []const u8, lib: []const u8, include: []const u8, a: App, work: []const u8, env: *const std.process.Environ.Map) !judge.Run`

const std = @import("std");
const assert = std.debug.assert;
const Io = std.Io;
const Allocator = std.mem.Allocator;
const judge = @import("judge.zig");

pub const Side = enum { old, new };

/// What a failed application build's stderr starts with (status 255).
pub const cc_failed = "zig cc failed:\n";

/// One application and what it runs on, every path absolute; "" = none.
pub const App = struct { c: []const u8, design: []const u8, protect_keys: []const u8 };

/// The application of fixture `rel`: itself when a `.c`, else its same-stem `.c`
/// (conform's `app_of`); `//! design` and `//@ protect-keys` are read from that `.c`,
/// each relative to it.
pub fn app(arena: Allocator, io: Io, root: []const u8, rel: []const u8) !App {
    const stem = rel[0 .. rel.len - std.fs.path.extension(rel).len];
    const c = try std.fmt.allocPrint(arena, "{s}/{s}.c", .{ root, stem });
    const dir = std.fs.path.dirname(c).?;
    const text = try Io.Dir.cwd().readFileAlloc(io, c, arena, .limited(1 << 22));
    var a: App = .{ .c = c, .design = "", .protect_keys = "" };
    var lines = std.mem.splitScalar(u8, text, '\n');
    while (lines.next()) |raw| {
        const line = std.mem.trimEnd(u8, raw, " \t\r");
        if (std.mem.cutPrefix(u8, line, "//! design ")) |d| {
            if (a.design.len == 0) a.design = try std.fs.path.join(arena, &.{ dir, d });
        } else if (std.mem.cutPrefix(u8, line, "//@ protect-keys ")) |k| {
            a.protect_keys = try std.fs.path.join(arena, &.{ dir, k });
        }
    }
    if (a.design.len == 0) return error.NoDesign;
    return a;
}

/// Compiles `a.c` against `lib`/`include` (`zig cc -std=c99 -I include -I dirname(c) c lib -o <work>b/<stem>`)
/// and runs it in `work` as vera.conf's `run.vpi`: argv `<stem> <design> [<c> when the design is a .va]`,
/// env `VERA_PROTECT_KEYS`, `VERA_ZIG`, `VERA_VPI_WORK=<work>b/vpi-work`. A compile failure is a Run
/// with status 255 and the compiler's stderr. `work` and `<work>b` are made fresh and removed after.
pub fn run(arena: Allocator, io: Io, zig_exe: []const u8, lib: []const u8, include: []const u8, a: App, work: []const u8, env: *const std.process.Environ.Map) !judge.Run {
    assert(a.design.len != 0);
    const cwd = Io.Dir.cwd();
    const bdir = try std.fmt.allocPrint(arena, "{s}b", .{work});
    for ([_][]const u8{ work, bdir }) |d| {
        cwd.deleteTree(io, d) catch {};
        try cwd.createDirPath(io, d);
    }
    defer for ([_][]const u8{ work, bdir }) |d| cwd.deleteTree(io, d) catch {};
    const stem = std.fs.path.stem(a.c);
    const bin = try std.fs.path.join(arena, &.{ bdir, stem });
    // The build hands `lib` relative to its own cwd; the compiler runs in `bdir`.
    const lib_abs = try cwd.realPathFileAlloc(io, lib, arena);
    const cc = try child(arena, io, &.{ zig_exe, "cc", "-std=c99", "-I", include, "-I", std.fs.path.dirname(a.c).?, a.c, lib_abs, "-o", bin }, bdir, env);
    if (cc.status != 0) return .{ .status = 255, .stdout = "", .stderr = try std.mem.concat(arena, u8, &.{ cc_failed, cc.stderr }), .files = &.{} };
    var app_env = try env.clone(arena);
    try app_env.put("VERA_PROTECT_KEYS", a.protect_keys);
    try app_env.put("VERA_ZIG", zig_exe);
    try app_env.put("VERA_VPI_WORK", try std.fs.path.join(arena, &.{ bdir, "vpi-work" }));
    const va = std.mem.endsWith(u8, a.design, ".va");
    const argv: []const []const u8 = if (va) &.{ bin, a.design, a.c } else &.{ bin, a.design };
    var r = try child(arena, io, argv, work, &app_env);
    r.files = try judge.written(arena, io, work, null);
    return r;
}

// ---- private ----

/// One child in `cwd` under `env`, as `judge.zig`'s `runWith` runs one: a
/// signal or the 300 s timeout is status 255.
fn child(arena: Allocator, io: Io, argv: []const []const u8, cwd: []const u8, env: *const std.process.Environ.Map) !judge.Run {
    const r = std.process.run(arena, io, .{
        .argv = argv,
        .cwd = .{ .path = cwd },
        .environ_map = env,
        .timeout = .{ .duration = .{ .raw = .fromSeconds(300), .clock = .awake } },
    }) catch |e| switch (e) {
        error.Timeout => return .{ .status = 255, .stdout = "", .stderr = "timed out", .files = &.{} },
        else => return e,
    };
    const status: u8 = switch (r.term) {
        .exited => |c| c,
        else => 255,
    };
    return .{ .status = status, .stdout = r.stdout, .stderr = r.stderr, .files = &.{} };
}
