//! diff-comp's judgement of one fixture: each driver run in a fresh
//! working directory of its own (as conform runs a test in its work
//! directory), and the two runs compared: the exit status, stderr (the
//! whole diagnostic stream, byte for byte), stdout, and every file the run
//! wrote outside `.zig-cache`. A disagreement is named with the agent and
//! stage that owns it: of the diagnostic codes one stream has and the
//! other lacks, the one the earliest stage owns (`tests/differential/
//! stages.zig`'s table) decides, since a later stage's code is downstream
//! of an earlier stage's (an old W0650 the new side lacks because it
//! stopped in Sema is Sema's debt), so a `comp.xfail` line says whose debt
//! it is.
//! No LRM clause: this checks VerA's rewrite against VerA.
//!
//! Contents:
//! - `pub const Run = struct` (`File`), `pub const Verdict = union(enum)`
//! - `pub fn run(arena: Allocator, io: Io, exe: []const u8, args: []const []const u8, work: []const u8, env: *const std.process.Environ.Map, exec: bool) !Run`
//! - `pub fn runTwice(arena: Allocator, io: Io, exe: []const u8, args: []const []const u8, work: []const u8, env: *const std.process.Environ.Map, again: *const std.process.Environ.Map) ![2]Run`
//! - `pub fn compare(arena: Allocator, old: Run, new: Run, digital: bool) !?[]const u8`
//! - `pub fn notBuilt(arena: Allocator, new: Run) !?[]const u8`
//! - `pub fn buildFailed(new: Run) ?[]const u8`
//! - `pub fn owner(arena: Allocator, old: Run, new: Run, digital: bool, rel: []const u8) ![]const u8`
//! - `pub fn withoutRemarks(arena: Allocator, text: []const u8, rel: []const u8) ![]const u8`
//! - `pub fn remarkTiebreak(arena: Allocator, old: Run, new: Run, rel: []const u8) !?[]const u8`
//! - `pub fn written(arena: Allocator, io: Io, work: []const u8, skip: ?[]const u8) ![]const Run.File`
//! - `pub const W0650 = struct`, `pub fn w0650Blocks(arena: Allocator, text: []const u8) ![]const W0650`
//! - `pub fn twoLines(b: []const u8) []const u8`
//! - `pub const Cert = struct`, `pub fn dropCertified(arena: Allocator, old: *[]const u8, new: *[]const u8, certs: []const Cert, used: []bool) !void`

const std = @import("std");
const assert = std.debug.assert;
const Io = std.Io;
const Allocator = std.mem.Allocator;
const stages = @import("../stages.zig");
const Code = @import("vams").Diag.Code;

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

/// The outcome the oracle records.
pub const Verdict = union(enum) { agree, differ: []const u8 };

/// `Compilation.not_built_status`.
const not_built_status = 126;

/// How long one driver may take on one fixture (conform's `-T 300`).
const timeout_s = 300;

/// Most files a run may write that are compared.
const files_max: u32 = 1 << 12;

/// The diagnostics of a rendered stream: each from its headline to the
/// next headline or the end.
const Blocks = struct {
    text: []const u8,
    at: usize = 0,

    fn next(it: *Blocks) ?[]const u8 {
        const start = headline(it.text, it.at) orelse return null;
        const end = headline(it.text, start + 1) orelse it.text.len;
        it.at = end;
        // A rendered diagnostic ends at its blank line; a summary may follow.
        const blank = std.mem.find(u8, it.text[start..end], "\n\n") orelse end - start;
        return it.text[start..][0..blank];
    }

    /// The offset of the first `error[`/`warning[` line at or after `from`.
    fn headline(text: []const u8, from: usize) ?usize {
        var k = from;
        // Bounded by the text's length: each turn moves one line on.
        while (k < text.len) {
            const line_start = k == 0 or text[k - 1] == '\n';
            if (line_start and (std.mem.startsWith(u8, text[k..], "error[") or std.mem.startsWith(u8, text[k..], "warning["))) return k;
            k = (std.mem.findScalarPos(u8, text, k, '\n') orelse return null) + 1;
        }
        return null;
    }
};

/// One W0650 block of a stream: the unit its headline names, and its bytes
/// (headline through the line before its blank line).
pub const W0650 = struct { unit: u32, text: []const u8 };

/// A `float.certs` line of one fixture: `diff-float` certified that only
/// `side` rates `unit` `.strict` (research/plan/diag-text.md Z3), or, for
/// `label`, that both do and the new side's label points into the unit's
/// own slice (research/plan/rest.md ZL).
pub const Cert = struct { unit: u32, side: Side };

/// `old`/`new`: the one side that prints the unit's W0650. `label`: both
/// do; only the headline and the `-->` line are compared.
pub const Side = enum(u8) { old, new, label };

const w0650_head = "warning[W0650]: ";

/// Every W0650 block of `text`, in order (`unit N —` in the headline).
pub fn w0650Blocks(arena: Allocator, text: []const u8) ![]const W0650 {
    var out: std.ArrayList(W0650) = .empty;
    var it: Blocks = .{ .text = text };
    while (it.next()) |b| {
        if (!std.mem.startsWith(u8, b, w0650_head)) continue;
        const line = b[0 .. std.mem.findScalar(u8, b, '\n') orelse b.len];
        // The last `: unit N`: the headline's message also says "unit is".
        const at = std.mem.findLast(u8, line, ": unit ") orelse continue;
        const digits = line[at + ": unit ".len ..];
        const end = std.mem.findNone(u8, digits, "0123456789") orelse digits.len;
        const unit = std.fmt.parseInt(u32, digits[0..end], 10) catch continue;
        try out.append(arena, .{ .unit = unit, .text = b });
    }
    return out.items;
}

/// `old` and `new` without each W0650 block whose unit the other stream
/// has no W0650 for, when `certs` holds that (unit, side); and, when a
/// block went, without the warning count of either summary (`warning: N
/// warning(s) emitted`, the `; N warning(s) emitted` tail). `used[k]` is
/// set for each line of `certs` that dropped a block. A lone block with no
/// certificate stays; a block for a unit both streams have is never touched.
pub fn dropCertified(arena: Allocator, old: *[]const u8, new: *[]const u8, certs: []const Cert, used: []bool) !void {
    assert(certs.len == used.len);
    try keepLabelled(arena, old, new, certs, used);
    const blocks = [2][]const W0650{ try w0650Blocks(arena, old.*), try w0650Blocks(arena, new.*) };
    var gone = [2]std.ArrayList([]const u8){ .empty, .empty };
    for (blocks, 0..) |own, s| for (own) |b| {
        const other = for (blocks[1 - s]) |o| {
            if (o.unit == b.unit) break true;
        } else false;
        if (other) continue;
        for (certs, used) |c, *u| if (c.unit == b.unit and @backingInt(c.side) == s) {
            try gone[s].append(arena, b.text);
            u.* = true;
        };
    };
    if (gone[0].items.len + gone[1].items.len == 0) return;
    for ([2]*[]const u8{ old, new }, gone) |stream, g| stream.* = try withoutBlocks(arena, stream.*, g.items);
}

/// ZL: for each `label` certificate whose unit both streams have a W0650
/// block for, with the same first two lines (headline and `-->`), each
/// block shortened to those two lines and the certificate `used`. Blocks
/// that differ there stay whole; no summary count moves.
fn keepLabelled(arena: Allocator, old: *[]const u8, new: *[]const u8, certs: []const Cert, used: []bool) !void {
    const blocks = [2][]const W0650{ try w0650Blocks(arena, old.*), try w0650Blocks(arena, new.*) };
    var cut = [2]std.ArrayList([]const u8){ .empty, .empty };
    for (certs, used) |c, *u| {
        if (c.side != .label) continue;
        const o = for (blocks[0]) |b| {
            if (b.unit == c.unit) break b.text;
        } else continue;
        const n = for (blocks[1]) |b| {
            if (b.unit == c.unit) break b.text;
        } else continue;
        const head = twoLines(o);
        if (!std.mem.eql(u8, head, twoLines(n))) continue;
        try cut[0].append(arena, o);
        try cut[1].append(arena, n);
        u.* = true;
    }
    for ([2]*[]const u8{ old, new }, &cut) |stream, *c| {
        if (c.items.len == 0) continue;
        // In stream order, as `w0650Blocks` found them.
        std.mem.sort([]const u8, c.items, {}, struct {
            fn lt(_: void, x: []const u8, y: []const u8) bool {
                return @intFromPtr(x.ptr) < @intFromPtr(y.ptr);
            }
        }.lt);
        var out: std.ArrayList(u8) = .empty;
        var at: usize = 0;
        for (c.items) |b| {
            const start = @intFromPtr(b.ptr) - @intFromPtr(stream.*.ptr);
            assert(start >= at and start + b.len <= stream.*.len);
            try out.appendSlice(arena, stream.*[at..start]);
            try out.appendSlice(arena, twoLines(b));
            at = start + b.len;
        }
        try out.appendSlice(arena, stream.*[at..]);
        stream.* = out.items;
    }
}

/// A block's headline and the line after it (its `-->`), or the whole
/// block when it has fewer.
pub fn twoLines(b: []const u8) []const u8 {
    const first = std.mem.findScalar(u8, b, '\n') orelse return b;
    const second = std.mem.findScalarPos(u8, b, first + 1, '\n') orelse return b;
    return b[0..second];
}

/// `text` less each of `blocks` (slices of it) with its blank line, and
/// less the summary's warning count.
fn withoutBlocks(arena: Allocator, text: []const u8, blocks: []const []const u8) ![]const u8 {
    var out: std.ArrayList(u8) = .empty;
    var at: usize = 0;
    for (blocks) |b| {
        const start = @intFromPtr(b.ptr) - @intFromPtr(text.ptr);
        assert(start >= at and start + b.len <= text.len);
        try out.appendSlice(arena, text[at..start]);
        at = start + b.len;
        if (std.mem.startsWith(u8, text[at..], "\n\n")) at += 2;
    }
    try out.appendSlice(arena, text[at..]);
    // The summary's count: the whole `warning: N warning(s) emitted` line,
    // or the `; N warning(s) emitted` tail of the error summary.
    var lines: std.ArrayList(u8) = .empty;
    var it = std.mem.splitScalar(u8, out.items, '\n');
    var first = true;
    while (it.next()) |line| {
        const tail = "warning(s) emitted";
        const keep: []const u8 = if (std.mem.endsWith(u8, line, tail) and std.mem.startsWith(u8, line, "warning: "))
            ""
        else if (std.mem.endsWith(u8, line, tail)) if (std.mem.findLast(u8, line, "; ")) |k| line[0..k] else line else line;
        if (keep.len == 0 and line.len != 0) continue;
        if (!first) try lines.append(arena, '\n');
        first = false;
        try lines.appendSlice(arena, keep);
    }
    return lines.items;
}

/// One headline's code, and whether it came after the run banner
/// (`=== <name> ===`): a code the run printed is the run stage's,
/// whatever stage owns it at compile time.
const Seen = struct { code: []const u8, run: bool };

/// Runs `exe args` in `work` (created fresh, removed after) and returns
/// what it printed and wrote, in `arena`. With `exec` (an `--emit-exe`),
/// a successful run's binary (the first line of its stdout) runs too, in
/// `work`: its status and stdout are the run's, its stderr follows the
/// build's.
pub fn run(arena: Allocator, io: Io, exe: []const u8, args: []const []const u8, work: []const u8, env: *const std.process.Environ.Map, exec: bool) !Run {
    return (try runWith(arena, io, exe, args, work, env, exec, null))[0];
}

/// `run` of an `--emit-exe` whose binary runs twice: under `env`, then
/// under `again` (diff-native's interpreter-only run). Both runs, in that
/// order; a failed build is both.
pub fn runTwice(arena: Allocator, io: Io, exe: []const u8, args: []const []const u8, work: []const u8, env: *const std.process.Environ.Map, again: *const std.process.Environ.Map) ![2]Run {
    return runWith(arena, io, exe, args, work, env, true, again);
}

/// "not built: " and the reason (`Outcome.not_built`'s text): the backend
/// `vera-next` named (exit status 126), or null.
pub fn notBuilt(arena: Allocator, new: Run) !?[]const u8 {
    if (new.status != not_built_status) return null;
    const at = std.mem.find(u8, new.stderr, "(backend `") orelse return "backend driver";
    const rest = new.stderr[at + "(backend `".len ..];
    const name = rest[0 .. std.mem.findScalar(u8, rest, '`') orelse rest.len];
    return try std.fmt.allocPrint(arena, "backend {s}", .{name});
}

/// A `--emit-exe` build that failed after accepting the design: the
/// driver's own "is an engine bug" marker (`next/Compilation/backend.zig`'s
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

/// The agent and stage a disagreement belongs to: of the diagnostic codes
/// one stream has and the other lacks, the earliest stage's decides; with the same codes,
/// the driver's own text (a location, a plain line) is the spine's, and a
/// different transcript or status the lowering's. `rel` is the fixture's
/// path, the anchor `withoutRemarks` strips the old native codegen's build
/// remarks by.
pub fn owner(arena: Allocator, old: Run, new: Run, digital: bool, rel: []const u8) ![]const u8 {
    const a = try codes(arena, old.stderr);
    const b = try codes(arena, new.stderr);
    if (try earliestUnmatched(arena, a, b)) |c| return if (c.run) runOwner(digital) else ownerOf(c.code, digital);
    // The old native codegen's build remarks (`note: ... 4-state: ...`),
    // which the interpreted executable has no counterpart of.
    if (old.status == new.status and std.mem.eql(u8, try withoutRemarks(arena, old.stderr, rel), new.stderr) and std.mem.eql(u8, old.stdout, new.stdout)) return "digital_exe (build remarks)";
    if (std.mem.find(u8, new.stderr, "codegen refused") != null or std.mem.find(u8, new.stderr, "does not compile") != null) return "rw-codegen (codegen)";
    // A testbench transcript with lines missing and nothing else changed:
    // the device's §9.4 display phase (`$strobe`), which the Zig device
    // backend has not got yet.
    if (!digital and old.status == new.status and dropped(old.stderr, new.stderr)) return "rw-codegen (display phase)";
    // Every diagnostic block matches (only their order or the run's text
    // differs): the run's.
    if (a.len != 0 and !std.mem.eql(u8, old.stderr, new.stderr)) {
        const c = firstChanged(old.stderr, new.stderr) orelse return runOwner(digital);
        return try std.fmt.allocPrint(arena, "{s} {s}", .{ ownerOf(c, digital), part(old.stderr, new.stderr) });
    }
    return if (digital) "rw-dlower (digital lowering)" else "rw-lower (analog lowering)";
}

/// `text` without its lines that are one of the old native codegen's build
/// remarks about fixture `rel`: `note: <rel>: ` followed by one of its three
/// known shapes (digital_exe.rulings' clause `build remark:`, §2 of
/// research/vbackends.md). Narrower than the old `withoutNotes` (which
/// stripped every `note: ` line): an unrelated `note:`, or a remark-shaped
/// line naming a different fixture, stays, so a planted behaviour
/// difference beside a remark still shows.
pub fn withoutRemarks(arena: Allocator, text: []const u8, rel: []const u8) ![]const u8 {
    const anchor = try std.fmt.allocPrint(arena, "note: {s}: ", .{rel});
    var out: std.ArrayList(u8) = .empty;
    var it = std.mem.splitScalar(u8, text, '\n');
    var first = true;
    while (it.next()) |line| {
        if (isRemark(line, anchor)) continue;
        if (!first) try out.append(arena, '\n');
        first = false;
        try out.appendSlice(arena, line);
    }
    return out.items;
}

/// digital_exe.rulings' clause `build remark:` (T1, research/vbackends.md
/// §2): holds when `old` and `new` agree on exit status and every file, and
/// on stderr except the old native codegen's own build remarks about `rel`
/// (`withoutRemarks`). Null when it holds, else why not. The stdout check
/// against the fixture's own transcript is the caller's: only it knows the
/// fixture root and whether a `.expected.txt` gold exists.
pub fn remarkTiebreak(arena: Allocator, old: Run, new: Run, rel: []const u8) !?[]const u8 {
    if (old.status != new.status) return try std.fmt.allocPrint(arena, "exit status old {d}, new {d}", .{ old.status, new.status });
    if (old.files.len != new.files.len) return try std.fmt.allocPrint(arena, "the runs wrote {d} and {d} files", .{ old.files.len, new.files.len });
    for (old.files, new.files) |a, b| {
        if (!std.mem.eql(u8, a.path, b.path)) return try std.fmt.allocPrint(arena, "the runs wrote `{s}` and `{s}`", .{ a.path, b.path });
        if (!std.mem.eql(u8, undated(a.bytes), undated(b.bytes))) return try std.fmt.allocPrint(arena, "file `{s}`: {s}", .{ a.path, try firstDiff(arena, a.bytes, b.bytes) });
    }
    const without = try withoutRemarks(arena, old.stderr, rel);
    if (!std.mem.eql(u8, without, new.stderr)) return try std.fmt.allocPrint(arena, "stderr differs beyond the build remarks: {s}", .{try firstDiff(arena, without, new.stderr)});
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

/// Of the codes in `a` and not `b` or in `b` and not `a` (as multisets),
/// the one the earliest stage owns; null when the two agree. A code the
/// catalogue lacks counts as the run stage's. W0650 is not counted: its
/// rule differs by design (lib/TODO.md §11.9), so its presence alone names
/// no stage.
fn earliestUnmatched(arena: Allocator, a: []const Seen, b: []const Seen) !?Seen {
    const used = try arena.alloc(bool, b.len);
    @memset(used, false);
    var best: ?Seen = null;
    for (a) |x| {
        if (std.mem.eql(u8, x.code, "W0650")) continue;
        const hit = for (b, used) |y, *u| {
            if (!u.* and x.run == y.run and std.mem.eql(u8, x.code, y.code)) {
                u.* = true;
                break true;
            }
        } else false;
        if (!hit and earlier(x, best)) best = x;
    }
    for (b, used) |y, u| if (!u and !std.mem.eql(u8, y.code, "W0650") and earlier(y, best)) {
        best = y;
    };
    return best;
}

/// Whether `line` is one of the old native codegen's three remark shapes,
/// anchored on `anchor` (`note: <rel>: `).
fn isRemark(line: []const u8, anchor: []const u8) bool {
    if (!std.mem.startsWith(u8, line, anchor)) return false;
    const rest = line[anchor.len..];
    return std.mem.startsWith(u8, rest, "2-state once a time step begins") or
        std.mem.startsWith(u8, rest, "4-state: ") or
        std.mem.startsWith(u8, rest, "not native (");
}

/// Whether `b` differs from `a` only by transcript lines `a` has and `b`
/// lacks: `b`'s lines are a subsequence of `a`'s, and no line dropped is a
/// diagnostic's `= note:`/`= help:` (those are Sema's, not the display
/// phase's).
fn dropped(a: []const u8, b: []const u8) bool {
    if (std.mem.eql(u8, a, b)) return false;
    var la = std.mem.splitScalar(u8, a, '\n');
    var lb = std.mem.splitScalar(u8, b, '\n');
    while (lb.next()) |y| {
        while (la.next()) |x| {
            if (std.mem.eql(u8, x, y)) break;
            if (isNote(x)) return false;
        } else return false;
    }
    while (la.next()) |x| if (isNote(x)) return false;
    return true;
}

fn isNote(line: []const u8) bool {
    return std.mem.startsWith(u8, line, "   = note:") or std.mem.startsWith(u8, line, "   = help:");
}

fn earlier(x: Seen, than: ?Seen) bool {
    const t = than orelse return true;
    return @backingInt(stageOf(x)) < @backingInt(stageOf(t));
}

fn stageOf(x: Seen) stages.Owner {
    if (x.run) return .run;
    const c = std.meta.stringToEnum(Code, x.code) orelse return .run;
    return stages.owner(c);
}

/// The run stage's agent.
fn runOwner(digital: bool) []const u8 {
    return if (digital) "rw-dlower (run)" else "rw-codegen (run)";
}

/// The stage that owns `code` (`E0405`) by `stages.owner`, and its agent:
/// the front end is rw-comp's, Sema's lowering rw-lower's or rw-dlower's.
fn ownerOf(code: []const u8, digital: bool) []const u8 {
    assert(code.len == 5);
    const c = std.meta.stringToEnum(Code, code) orelse return "rw-comp (driver)";
    return switch (stages.owner(c)) {
        .preprocess => "rw-comp (preprocess)",
        .parse => "rw-comp (parse)",
        .astgen => "rw-comp (astgen)",
        .elab => "rw-comp (elab)",
        .sema => if (digital) "rw-dlower (digital lowering)" else "rw-lower (analog lowering)",
        .proof => "rw-zero (air passes)",
        .codegen => "rw-codegen (codegen)",
        .run => runOwner(digital),
    };
}

/// Which part of a rendered diagnostic the first differing line is: its
/// headline (`message`), a `= note:`/`= help:` line (`notes`), or the
/// location and snippet (`location`).
fn part(a: []const u8, b: []const u8) []const u8 {
    var la = std.mem.splitScalar(u8, a, '\n');
    var lb = std.mem.splitScalar(u8, b, '\n');
    while (la.next()) |x| {
        const y = lb.next() orelse return "notes";
        if (std.mem.eql(u8, x, y)) continue;
        if (std.mem.startsWith(u8, x, "error") or std.mem.startsWith(u8, x, "warning")) return "message";
        if (std.mem.find(u8, x, "= note") != null or std.mem.find(u8, x, "= help") != null or std.mem.find(u8, y, "= help") != null) return "notes";
        return "location";
    }
    return "notes";
}

/// The code of the first diagnostic of `a` whose rendering differs from
/// the same code's same occurrence in `b` (the stage that changed it),
/// or null when every one matches and only their order differs.
fn firstChanged(a: []const u8, b: []const u8) ?[]const u8 {
    var blocks = Blocks{ .text = a };
    // Bounded by `a`'s length: each turn takes one diagnostic.
    while (blocks.next()) |x| {
        if (codeOf(x).len == 0) continue;
        var seen: u32 = 0;
        var mine = Blocks{ .text = a };
        while (mine.next()) |m| {
            if (m.ptr == x.ptr) break;
            if (std.mem.eql(u8, codeOf(m), codeOf(x))) seen += 1;
        }
        var theirs = Blocks{ .text = b };
        const y = while (theirs.next()) |t| {
            if (!std.mem.eql(u8, codeOf(t), codeOf(x))) continue;
            if (seen == 0) break t;
            seen -= 1;
        } else return codeOf(x);
        if (!std.mem.eql(u8, x, y)) return codeOf(x);
    }
    return null;
}

/// A diagnostic block's code (`E0405`), or empty.
fn codeOf(block: []const u8) []const u8 {
    const open = std.mem.findScalar(u8, block, '[') orelse return "";
    return if (block.len >= open + 7 and block[open + 6] == ']') block[open + 1 .. open + 6] else "";
}

/// The codes of a rendered stream's headlines (`error[E0405]:`), in order,
/// each marked when it follows the run banner.
fn codes(arena: Allocator, text: []const u8) ![]const Seen {
    var list: std.ArrayList(Seen) = .empty;
    var lines = std.mem.splitScalar(u8, text, '\n');
    var after_banner = false;
    while (lines.next()) |line| {
        if (std.mem.startsWith(u8, line, "=== ") and std.mem.endsWith(u8, line, " ===")) after_banner = true;
        const open = std.mem.findScalar(u8, line, '[') orelse continue;
        if (!(std.mem.startsWith(u8, line, "error[") or std.mem.startsWith(u8, line, "warning["))) continue;
        if (line.len < open + 7 or line[open + 6] != ']') continue;
        try list.append(arena, .{ .code = line[open + 1 .. open + 6], .run = after_banner });
    }
    return list.items;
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

test "owner: matching blocks with a different transcript are the run's (J0)" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    const block = "warning[W0650]: x\n --> a.va:1:1\n\n";
    const old: Run = .{ .status = 0, .stdout = "", .stderr = block ++ "=== t ===\n1\n", .files = &.{} };
    const new: Run = .{ .status = 0, .stdout = "", .stderr = block ++ "=== t ===\n2\n", .files = &.{} };
    try std.testing.expectEqualStrings("rw-codegen (run)", try owner(arena.allocator(), old, new, false, "a.va"));
}

test "owner: W0650 presence alone names no stage (J1); a code after the banner is the run's (J3)" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    const old: Run = .{ .status = 1, .stdout = "", .stderr = "warning[W0650]: x\n\n=== t ===\nerror[E0601]: y\n\n", .files = &.{} };
    const new: Run = .{ .status = 0, .stdout = "", .stderr = "=== t ===\n", .files = &.{} };
    try std.testing.expectEqualStrings("rw-codegen (run)", try owner(arena.allocator(), old, new, false, "a.va"));
}

test "owner: a build-remark-only difference is tagged digital_exe (build remarks) (T1)" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    const old: Run = .{ .status = 0, .stdout = "1\n", .stderr = "note: a.v: 4-state: nothing delays\n", .files = &.{} };
    const new: Run = .{ .status = 0, .stdout = "1\n", .stderr = "", .files = &.{} };
    try std.testing.expectEqualStrings("digital_exe (build remarks)", try owner(arena.allocator(), old, new, true, "a.v"));
}

test "withoutRemarks: the three shapes strip, an unrelated note and another fixture's remark do not (T1)" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    const a = arena.allocator();
    try std.testing.expectEqualStrings("", try withoutRemarks(a, "note: a.v: 4-state: nothing delays, so the run never leaves time 0", "a.v"));
    try std.testing.expectEqualStrings("", try withoutRemarks(a, "note: a.v: 2-state once a time step begins with no live x or z; 4-state until then", "a.v"));
    try std.testing.expectEqualStrings("", try withoutRemarks(a, "note: a.v: not native (a §15 timing check)", "a.v"));
    // An unrelated note stays: narrower than the old withoutNotes, which
    // stripped every `note: ` line.
    try std.testing.expectEqualStrings("note: unrelated to the remark\n", try withoutRemarks(a, "note: unrelated to the remark\n", "a.v"));
    // A remark-shaped line naming a different fixture stays too.
    try std.testing.expectEqualStrings("note: b.v: 4-state: nothing delays", try withoutRemarks(a, "note: b.v: 4-state: nothing delays", "a.v"));
}

test "remarkTiebreak: holds only when status, files and stderr but the remark agree (T1)" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    const a = arena.allocator();
    const base_old: Run = .{ .status = 0, .stdout = "1\n", .stderr = "note: a.v: 4-state: nothing delays, so the run never leaves time 0", .files = &.{} };
    const matching_new: Run = .{ .status = 0, .stdout = "1\n", .stderr = "", .files = &.{} };
    try std.testing.expectEqual(null, try remarkTiebreak(a, base_old, matching_new, "a.v"));
    // Red first: a planted behaviour difference beside the remark (an extra
    // stderr line the old side never had) must still fail the ruling.
    const planted: Run = .{ .status = 0, .stdout = "1\n", .stderr = "note: x\n", .files = &.{} };
    try std.testing.expect((try remarkTiebreak(a, base_old, planted, "a.v")) != null);
    // A status difference fails, even beside the remark.
    const bad_status: Run = .{ .status = 1, .stdout = "1\n", .stderr = "", .files = &.{} };
    try std.testing.expect((try remarkTiebreak(a, base_old, bad_status, "a.v")) != null);
    // A file difference fails.
    const old_f: Run = .{ .status = 0, .stdout = "", .stderr = "", .files = &.{.{ .path = "x", .bytes = "1" }} };
    const new_f: Run = .{ .status = 0, .stdout = "", .stderr = "", .files = &.{.{ .path = "x", .bytes = "2" }} };
    try std.testing.expect((try remarkTiebreak(a, old_f, new_f, "a.v")) != null);
}

test "buildFailed: the engine-bug marker is a failure, a clean run and a design refusal are not" {
    // Oracle: the exact marker `next/Compilation/backend.zig` prints when
    // `--emit-exe`'s generated executable fails to compile (grammar_
    // nullable_statement.v's regression, exit status old 0 new 1, slipped
    // past diff-native's agree-with-itself `@splat`); a plain design
    // refusal's stderr never contains it.
    const broken: Run = .{ .status = 1, .stdout = "", .stderr = "error: x.v: the generated executable does not compile — this is an engine bug, not a problem with the design:\nx.tb.zig:1:1: error: unused local constant\n", .files = &.{} };
    try std.testing.expect(buildFailed(broken) != null);
    const ok: Run = .{ .status = 0, .stdout = "/tmp/x\n", .stderr = "", .files = &.{} };
    try std.testing.expect(buildFailed(ok) == null);
    const refused: Run = .{ .status = 1, .stdout = "", .stderr = "error[E1234]: the design does something the LRM forbids\n", .files = &.{} };
    try std.testing.expect(buildFailed(refused) == null);
}

test "dropped: a missing note line is not the display phase's" {
    try std.testing.expect(dropped("a\nb\n", "a\n"));
    try std.testing.expect(!dropped("a\n   = note: n\n", "a\n"));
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

test "dropCertified: a lone block with a certificate goes, with the count" {
    // Oracle: the streams written by hand.
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    const a = arena.allocator();
    var old: []const u8 = "warning[W0650]: unit is not provably finite, so it compiles in strict float mode: unit 1 — I(p,n) — x\n  -->  f.va:3:5\n\nwarning: 1 warning(s) emitted\n";
    var new: []const u8 = "";
    var used = [_]bool{false};
    try dropCertified(a, &old, &new, &.{.{ .unit = 1, .side = .old }}, &used);
    try std.testing.expectEqualStrings("", old);
    try std.testing.expect(used[0]);
    var e_old: []const u8 = "error[E0001]: x\n\nwarning[W0650]: unit is not provably finite, so it compiles in strict float mode: unit 0 — V(a) — y\n\nerror: could not compile due to 1 previous error(s); 1 warning(s) emitted\n";
    var e_new: []const u8 = "error[E0001]: x\n\nerror: could not compile due to 1 previous error(s)\n";
    var used2 = [_]bool{false};
    try dropCertified(a, &e_old, &e_new, &.{.{ .unit = 0, .side = .old }}, &used2);
    try std.testing.expectEqualStrings(e_new, e_old);
}

test "dropCertified: without a certificate a lone block stays" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    const text = "warning[W0650]: unit is not provably finite, so it compiles in strict float mode: unit 2 — I(p,n) — x\n\nwarning: 1 warning(s) emitted\n";
    var old: []const u8 = "";
    var new: []const u8 = text;
    var used = [_]bool{false};
    // A certificate for another unit, and one for this unit on the other side.
    try dropCertified(arena.allocator(), &old, &new, &.{.{ .unit = 2, .side = .old }}, &used);
    try std.testing.expectEqualStrings(text, new);
    try std.testing.expect(!used[0]);
}

test "dropCertified: a label certificate keeps headline and location, drops the snippet (ZL)" {
    // Oracle: the streams written by hand.
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    const head = "warning[W0650]: unit is not provably finite, so it compiles in strict float mode: unit 0 — I(p,n) — x\n  --> f.va:3:5";
    var old: []const u8 = head ++ "\n  | ^ an expression of parameter `g`\n\nwarning: 1 warning(s) emitted\n";
    var new: []const u8 = head ++ "\n  | ^\n  | - a computed expression\n\nwarning: 1 warning(s) emitted\n";
    var used = [_]bool{false};
    try dropCertified(arena.allocator(), &old, &new, &.{.{ .unit = 0, .side = .label }}, &used);
    try std.testing.expectEqualStrings(head ++ "\n\nwarning: 1 warning(s) emitted\n", old);
    try std.testing.expectEqualStrings(old, new);
    try std.testing.expect(used[0]);
}

test "dropCertified: a label certificate drops nothing when the --> lines differ (ZL)" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    const o = "warning[W0650]: unit is not provably finite, so it compiles in strict float mode: unit 0 — I(p,n) — x\n  --> f.va:3:5\n  | a\n";
    const n = "warning[W0650]: unit is not provably finite, so it compiles in strict float mode: unit 0 — I(p,n) — x\n  --> f.va:4:5\n  | b\n";
    var old: []const u8 = o;
    var new: []const u8 = n;
    var used = [_]bool{false};
    try dropCertified(arena.allocator(), &old, &new, &.{.{ .unit = 0, .side = .label }}, &used);
    try std.testing.expectEqualStrings(o, old);
    try std.testing.expectEqualStrings(n, new);
    try std.testing.expect(!used[0]);
}

test "dropCertified: a block both streams have stays, bytes equal" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    const o = "warning[W0650]: unit is not provably finite, so it compiles in strict float mode: unit 0 — I(p,n) — x\n  | - a\n\nwarning: 1 warning(s) emitted\n";
    const n = "warning[W0650]: unit is not provably finite, so it compiles in strict float mode: unit 0 — I(p,n) — x\n  | - b\n\nwarning: 1 warning(s) emitted\n";
    var old: []const u8 = o;
    var new: []const u8 = n;
    var used = [_]bool{ false, false };
    try dropCertified(arena.allocator(), &old, &new, &.{ .{ .unit = 0, .side = .old }, .{ .unit = 0, .side = .new } }, &used);
    try std.testing.expectEqualStrings(o, old);
    try std.testing.expectEqualStrings(n, new);
    try std.testing.expect(!used[0] and !used[1]);
}
