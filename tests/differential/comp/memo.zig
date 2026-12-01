//! The differential harness's memos (`comp.zig`): a result the run would
//! recompute from inputs that have not changed since a run stored it. Two
//! use it: the old driver's runs (`vera` is a frozen reference) and
//! diff-digital-device's tiebreaker (`device.zig`). A key is a SHA-256 over
//! every input the result reads, read once per run (`hashPaths`,
//! `hashZig`, `conformancePin`) plus the item's own; a value is the
//! result's text, with the paths that vary between runs (the work
//! directory, the checkout) as tokens (`encodeText`). A timeout, a signal
//! or an I/O error is never stored (`storable`). Each memo is a directory
//! under the global Zig cache with a byte budget: `Memo.evict` deletes its
//! oldest entries past it. `VERA_COMP_MEMO=0` or `-Dcomp-memo=false` turns
//! every memo off.
//! No LRM clause: harness plumbing.
//!
//! Contents:
//! - `pub const Hasher`, `pub const Digest`, `pub const env_off`
//! - `pub const Memo = struct` (`get`, `put`, `evict`)
//! - `pub fn cacheDir(arena: Allocator, env: *const std.process.Environ.Map) !?[]const u8`
//! - `pub fn hashPaths(h: *Hasher, arena: Allocator, io: Io, repo: []const u8, rels: []const []const u8) !void`
//! - `pub fn hashZig(h: *Hasher, arena: Allocator, io: Io, env: *const std.process.Environ.Map) !void`
//! - `pub fn conformancePin(arena: Allocator, io: Io, env: *const std.process.Environ.Map, dir: []const u8) !?[]const u8`
//! - `pub fn encodeText(arena: Allocator, text: []const u8, paths: []const []const u8) !?[]const u8`
//! - `pub fn decodeText(arena: Allocator, text: []const u8, paths: []const []const u8) ![]const u8`
//! - `pub fn storable(status: u8, texts: []const []const u8) bool`
//! - `pub fn encodeRun(arena: Allocator, r: Run, paths: []const []const u8) !?[]const u8`
//! - `pub fn decodeRun(arena: Allocator, bytes: []const u8, paths: []const []const u8) !?Run`

const std = @import("std");
const assert = std.debug.assert;
const Io = std.Io;
const Allocator = std.mem.Allocator;
const Run = @import("judge.zig").Run;

/// The key hash.
pub const Hasher = std.crypto.hash.sha2.Sha256;
pub const Digest = [Hasher.digest_length]u8;

/// The environment variable that turns every memo off when set to `0`.
pub const env_off = "VERA_COMP_MEMO";

/// The first bytes of every entry: a format change misses every old entry.
const magic = "vera-comp-memo 1\n";
/// Most bytes one entry's value may hold; a larger result is not stored.
const value_max: usize = 1 << 28;
/// Most entries `evict` looks at in one memo directory.
const entries_max: u32 = 1 << 22;
/// Most files `hashPaths` hashes in one call.
const hashed_max: u32 = 1 << 16;
/// Most bytes of one hashed source file.
const source_max: usize = 1 << 28;
/// The tokens `encodeText` writes for its paths, by index.
const tokens = [_][]const u8{ "\x00vera-memo-path-0\x00", "\x00vera-memo-path-1\x00", "\x00vera-memo-path-2\x00", "\x00vera-memo-path-3\x00" };
/// What every token starts with: a text that already holds it is not encoded.
const token_lead = "\x00vera-memo-path-";
/// Text that marks a result an I/O failure or a resource limit shaped:
/// never stored.
const failure_marks = [_][]const u8{ "NoSpaceLeft", "No space left", "ENOSPC", "DiskQuota", "InputOutput", "EIO", "OutOfMemory", "SystemResources", "FdQuotaExceeded", "timed out" };

/// One memo: entries named by their key's hex digest in `dir`, at most
/// `budget` bytes after `evict`. Shared by a run's workers: the tallies are
/// atomic and each entry lands by an atomic rename.
pub const Memo = struct {
    /// The entries' directory; null when the memo is off.
    dir: ?[]const u8,
    /// Bytes `evict` keeps.
    budget: u64,
    hits: std.atomic.Value(u32) = .init(0),
    misses: std.atomic.Value(u32) = .init(0),
    /// Results never stored (`storable` said no, or a token in the text).
    refused: std.atomic.Value(u32) = .init(0),

    /// The value stored under `key`, or null (a miss: none, unreadable, or
    /// not this format).
    pub fn get(m: *Memo, arena: Allocator, io: Io, key: Digest) ?[]const u8 {
        const dir = m.dir orelse return null;
        const bytes = Io.Dir.cwd().readFileAlloc(io, entryPath(arena, dir, key) catch return null, arena, .limited(magic.len + key.len + value_max)) catch {
            _ = m.misses.fetchAdd(1, .monotonic);
            return null;
        };
        if (bytes.len < magic.len + key.len or !std.mem.startsWith(u8, bytes, magic) or !std.mem.eql(u8, bytes[magic.len..][0..key.len], &key)) {
            _ = m.misses.fetchAdd(1, .monotonic);
            return null;
        }
        _ = m.hits.fetchAdd(1, .monotonic);
        return bytes[magic.len + key.len ..];
    }

    /// Stores `value` under `key`. A memo that cannot be written (a full
    /// disk) is no error: the next run misses and recomputes.
    pub fn put(m: *Memo, arena: Allocator, io: Io, key: Digest, value: []const u8) void {
        const dir = m.dir orelse return;
        if (value.len > value_max) return;
        const path = entryPath(arena, dir, key) catch return;
        var af = Io.Dir.cwd().createFileAtomic(io, path, .{ .make_path = true, .replace = true }) catch return;
        defer af.deinit(io);
        af.file.writeStreamingAll(io, magic) catch return;
        af.file.writeStreamingAll(io, &key) catch return;
        af.file.writeStreamingAll(io, value) catch return;
        af.replace(io) catch return;
    }

    /// Deletes the oldest entries (by modification time) until the rest
    /// fit `budget`. Errors leave the memo as it is: it is only a cache.
    pub fn evict(m: *Memo, arena: Allocator, io: Io) void {
        const dir_path = m.dir orelse return;
        var dir = Io.Dir.cwd().openDir(io, dir_path, .{ .iterate = true }) catch return;
        defer dir.close(io);
        const Entry = struct { name: []const u8, size: u64, mtime: i96 };
        var list: std.ArrayList(Entry) = .empty;
        var total: u64 = 0;
        var it = dir.iterate();
        // Bounded by `entries_max`.
        while (list.items.len < entries_max) {
            const e = (it.next(io) catch return) orelse break;
            if (e.kind != .file or e.name.len != 2 * @sizeOf(Digest)) continue;
            const st = dir.statFile(io, e.name, .{}) catch continue;
            list.append(arena, .{ .name = arena.dupe(u8, e.name) catch return, .size = st.size, .mtime = st.mtime.nanoseconds }) catch return;
            total += st.size;
        }
        if (total <= m.budget) return;
        std.mem.sort(Entry, list.items, {}, struct {
            fn lt(_: void, a: Entry, b: Entry) bool {
                return a.mtime < b.mtime;
            }
        }.lt);
        for (list.items) |e| {
            if (total <= m.budget) break;
            dir.deleteFile(io, e.name) catch continue;
            total -= e.size;
        }
        assert(total <= m.budget or list.items.len == entries_max);
    }

    fn entryPath(arena: Allocator, dir: []const u8, key: Digest) ![]const u8 {
        return std.fmt.allocPrint(arena, "{s}/{s}", .{ dir, &std.fmt.bytesToHex(key, .lower) });
    }
};

/// The global Zig cache directory the run's children use
/// (`ZIG_GLOBAL_CACHE_DIR`, else `$XDG_CACHE_HOME/zig`, else
/// `$HOME/.cache/zig`), or null when the environment names none.
pub fn cacheDir(arena: Allocator, env: *const std.process.Environ.Map) !?[]const u8 {
    if (env.get("ZIG_GLOBAL_CACHE_DIR")) |d| if (d.len != 0) return d;
    if (env.get("XDG_CACHE_HOME")) |d| if (d.len != 0) return try std.fs.path.join(arena, &.{ d, "zig" });
    if (env.get("HOME")) |d| if (d.len != 0) return try std.fs.path.join(arena, &.{ d, ".cache", "zig" });
    return null;
}

/// Feeds `h` every file under `rels` (each a file or a directory, relative
/// to `repo`), sorted by path: the path relative to `repo`, the length and
/// the bytes. A missing path feeds its name and a marker.
pub fn hashPaths(h: *Hasher, arena: Allocator, io: Io, repo: []const u8, rels: []const []const u8) !void {
    assert(rels.len != 0);
    const cwd = Io.Dir.cwd();
    var paths: std.ArrayList([]const u8) = .empty;
    for (rels) |rel| {
        assert(rel.len != 0 and rel[0] != '/');
        const full = try std.fs.path.join(arena, &.{ repo, rel });
        const st = cwd.statFile(io, full, .{}) catch |e| switch (e) {
            error.FileNotFound => {
                h.update(rel);
                h.update("\x00missing\x00");
                continue;
            },
            else => return e,
        };
        if (st.kind != .directory) {
            try paths.append(arena, rel);
            continue;
        }
        var dir = try cwd.openDir(io, full, .{ .iterate = true });
        defer dir.close(io);
        var walker = try dir.walk(arena);
        defer walker.deinit();
        while (try walker.next(io)) |e| {
            if (e.kind != .file) continue;
            if (paths.items.len == hashed_max) return error.TooManyHashedFiles;
            try paths.append(arena, try std.fmt.allocPrint(arena, "{s}/{s}", .{ rel, e.path }));
        }
    }
    std.mem.sort([]const u8, paths.items, {}, struct {
        fn lt(_: void, a: []const u8, b: []const u8) bool {
            return std.mem.lessThan(u8, a, b);
        }
    }.lt);
    for (paths.items) |rel| {
        const bytes = try cwd.readFileAlloc(io, try std.fs.path.join(arena, &.{ repo, rel }), arena, .limited(source_max));
        h.update(rel);
        h.update("\x00");
        h.update(std.mem.asBytes(&@as(u64, bytes.len)));
        h.update(bytes);
    }
}

/// Feeds `h` the identity of the Zig the run's children spawn: `zig
/// version`'s output and the bytes of each executable (`VERA_ZIG_EXE`,
/// which the drivers run, and `zig` on `PATH`, which the device host's
/// build runs).
pub fn hashZig(h: *Hasher, arena: Allocator, io: Io, env: *const std.process.Environ.Map) !void {
    const cwd = Io.Dir.cwd();
    var exes: [2][]const u8 = undefined;
    var n: u32 = 0;
    if (env.get("VERA_ZIG_EXE")) |z| {
        exes[n] = try cwd.realPathFileAlloc(io, z, arena);
        n += 1;
    }
    var dirs = std.mem.splitScalar(u8, env.get("PATH") orelse "", ':');
    while (dirs.next()) |d| {
        if (d.len == 0) continue;
        const z = try std.fs.path.join(arena, &.{ d, "zig" });
        cwd.access(io, z, .{ .execute = true }) catch continue;
        const real = try cwd.realPathFileAlloc(io, z, arena);
        if (n == 0 or !std.mem.eql(u8, exes[0], real)) {
            exes[n] = real;
            n += 1;
        }
        break;
    }
    if (n == 0) return error.NoZig;
    for (exes[0..n]) |exe| {
        const v = try std.process.run(arena, io, .{ .argv = &.{ exe, "version" }, .environ_map = env });
        if (v.term != .exited or v.term.exited != 0) return error.ZigVersionFailed;
        h.update(v.stdout);
        h.update("\x00");
        try hashExe(h, arena, io, env, exe);
    }
}

/// The conformance tree's commit (`dir`, a git work tree), or null when
/// its tree is not clean (a fixture edited or added by hand) or git
/// cannot say: no memo then.
pub fn conformancePin(arena: Allocator, io: Io, env: *const std.process.Environ.Map, dir: []const u8) !?[]const u8 {
    const head = std.process.run(arena, io, .{ .argv = &.{ "git", "-C", dir, "rev-parse", "HEAD" }, .environ_map = env }) catch return null;
    if (head.term != .exited or head.term.exited != 0) return null;
    const status = std.process.run(arena, io, .{ .argv = &.{ "git", "-C", dir, "status", "--porcelain", "--untracked-files=normal" }, .environ_map = env }) catch return null;
    if (status.term != .exited or status.term.exited != 0 or status.stdout.len != 0) return null;
    const pin = std.mem.trim(u8, head.stdout, " \n");
    if (pin.len < 40) return null;
    return pin;
}

/// `text` with each of `paths` (most specific first: one that holds
/// another comes before it) as its token, or null when `text` already
/// holds a token (it is not stored then).
pub fn encodeText(arena: Allocator, text: []const u8, paths: []const []const u8) !?[]const u8 {
    assert(paths.len <= tokens.len);
    if (std.mem.find(u8, text, token_lead) != null) return null;
    var out = text;
    for (paths, tokens[0..paths.len]) |p, t| {
        assert(p.len != 0);
        out = try std.mem.replaceOwned(u8, arena, out, p, t);
    }
    return out;
}

/// `encodeText`'s inverse under this run's `paths` (the same order).
pub fn decodeText(arena: Allocator, text: []const u8, paths: []const []const u8) ![]const u8 {
    assert(paths.len <= tokens.len);
    var out = text;
    var k = paths.len;
    while (k > 0) {
        k -= 1;
        out = try std.mem.replaceOwned(u8, arena, out, tokens[k], paths[k]);
    }
    return out;
}

/// Whether a result may be stored: no timeout or signal (status 255) and
/// no I/O or resource failure in its text. Such a result says what the
/// machine did, not what the inputs make.
pub fn storable(status: u8, texts: []const []const u8) bool {
    if (status == 255) return false;
    for (texts) |t| for (failure_marks) |m| if (std.mem.find(u8, t, m) != null) return false;
    return true;
}

/// `r` as an entry's value (status, stdout, stderr, then each file's path
/// and bytes, every text through `encodeText`), or null when it is not
/// to be stored (`storable`, or a token already in a text).
pub fn encodeRun(arena: Allocator, r: Run, paths: []const []const u8) !?[]const u8 {
    if (!storable(r.status, &.{ r.stdout, r.stderr })) return null;
    for (r.files) |f| if (!storable(r.status, &.{f.path})) return null;
    var out: std.ArrayList(u8) = .empty;
    try out.append(arena, r.status);
    for ([_][]const u8{ r.stdout, r.stderr }) |t| try putText(arena, &out, (try encodeText(arena, t, paths)) orelse return null);
    try out.appendSlice(arena, std.mem.asBytes(&@as(u32, @intCast(r.files.len))));
    for (r.files) |f| {
        try putText(arena, &out, (try encodeText(arena, f.path, paths)) orelse return null);
        try putText(arena, &out, (try encodeText(arena, f.bytes, paths)) orelse return null);
    }
    return out.items;
}

/// `encodeRun`'s inverse under this run's `paths`, or null when `bytes`
/// is not one (a miss).
pub fn decodeRun(arena: Allocator, bytes: []const u8, paths: []const []const u8) !?Run {
    var at: usize = 0;
    if (bytes.len < 1) return null;
    const status = bytes[0];
    at = 1;
    const stdout = try decodeText(arena, takeText(bytes, &at) orelse return null, paths);
    const stderr = try decodeText(arena, takeText(bytes, &at) orelse return null, paths);
    if (bytes.len - at < 4) return null;
    const n = std.mem.readInt(u32, bytes[at..][0..4], .native);
    at += 4;
    if (n > bytes.len) return null;
    const files = try arena.alloc(Run.File, n);
    for (files) |*f| {
        f.path = try decodeText(arena, takeText(bytes, &at) orelse return null, paths);
        f.bytes = try decodeText(arena, takeText(bytes, &at) orelse return null, paths);
    }
    if (at != bytes.len) return null;
    return .{ .status = status, .stdout = stdout, .stderr = stderr, .files = files };
}

// ---- private ----

fn putText(arena: Allocator, out: *std.ArrayList(u8), t: []const u8) !void {
    try out.appendSlice(arena, std.mem.asBytes(&@as(u64, t.len)));
    try out.appendSlice(arena, t);
}

fn takeText(bytes: []const u8, at: *usize) ?[]const u8 {
    if (bytes.len - at.* < 8) return null;
    const n = std.mem.readInt(u64, bytes[at.*..][0..8], .native);
    at.* += 8;
    if (n > bytes.len - at.*) return null;
    defer at.* += @intCast(n);
    return bytes[at.*..][0..@intCast(n)];
}

/// Feeds `h` the SHA-256 of the file at `path`: `sha256sum`'s when it
/// runs (a Debug harness hashes a 185 MB Zig in about 30 s), else
/// `hashFile`'s.
fn hashExe(h: *Hasher, arena: Allocator, io: Io, env: *const std.process.Environ.Map, path: []const u8) !void {
    if (std.process.run(arena, io, .{ .argv = &.{ "sha256sum", "-b", path }, .environ_map = env })) |r| {
        const hex = r.term == .exited and r.term.exited == 0 and r.stdout.len >= 64 and for (r.stdout[0..64]) |c| {
            if (!std.ascii.isHex(c)) break false;
        } else true;
        if (hex) {
            h.update(r.stdout[0..64]);
            return;
        }
    } else |_| {}
    var inner: Hasher = .init(.{});
    try hashFile(&inner, io, path);
    h.update(&std.fmt.bytesToHex(inner.finalResult(), .lower));
}

/// Feeds `h` the bytes of the file at `path`, read in chunks.
fn hashFile(h: *Hasher, io: Io, path: []const u8) !void {
    var file = try Io.Dir.cwd().openFile(io, path, .{});
    defer file.close(io);
    var buf: [1 << 16]u8 = undefined;
    var reader = file.reader(io, &buf);
    var total: u64 = 0;
    // Bounded by the file's length: each turn takes at least one byte.
    while (true) {
        const chunk = reader.interface.peekGreedy(1) catch |e| switch (e) {
            error.EndOfStream => break,
            else => return e,
        };
        h.update(chunk);
        total += chunk.len;
        reader.interface.toss(chunk.len);
    }
    h.update(std.mem.asBytes(&total));
}

test "encodeText and decodeText round-trip, and move a result to another checkout" {
    // Oracle: the substitution by hand.
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    const here = [_][]const u8{ "/r/zig-out/w/3-o", "/r" };
    const text = "error: /r/zig-out/w/3-o/x.v and /r/lib/a.zig";
    const enc = (try encodeText(arena, text, &here)).?;
    try std.testing.expectEqualStrings(text, try decodeText(arena, enc, &here));
    const there = [_][]const u8{ "/s/zig-out/w/9-o", "/s" };
    try std.testing.expectEqualStrings("error: /s/zig-out/w/9-o/x.v and /s/lib/a.zig", try decodeText(arena, enc, &there));
    // A text that already holds a token is never stored.
    try std.testing.expect((try encodeText(arena, "a\x00vera-memo-path-1\x00", &here)) == null);
}

test "encodeRun and decodeRun round-trip; a timeout and an I/O error are refused" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    const paths = [_][]const u8{"/r"};
    const r: Run = .{ .status = 1, .stdout = "out /r/x\n", .stderr = "err\n", .files = &.{.{ .path = "dump.vcd", .bytes = "$date x $end" }} };
    const got = (try decodeRun(arena, (try encodeRun(arena, r, &paths)).?, &paths)).?;
    try std.testing.expectEqual(r.status, got.status);
    try std.testing.expectEqualStrings(r.stdout, got.stdout);
    try std.testing.expectEqualStrings(r.stderr, got.stderr);
    try std.testing.expectEqualStrings(r.files[0].bytes, got.files[0].bytes);
    try std.testing.expect((try encodeRun(arena, .{ .status = 255, .stdout = "", .stderr = "timed out", .files = &.{} }, &paths)) == null);
    try std.testing.expect((try encodeRun(arena, .{ .status = 1, .stdout = "", .stderr = "error: failed to write: NoSpaceLeft", .files = &.{} }, &paths)) == null);
    try std.testing.expect((try decodeRun(arena, "\x01\x05", &paths)) == null);
}
