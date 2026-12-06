//! The runner templates compiled: one emitted runner per variant of
//! `src/codegen/exe/text/*.zig.txt`, each type-checked by `zig` the way its
//! build compiles it, without emitting a binary.
//!
//!   vera-runners DIR INCLUDE (KIND FIXTURE)...   (`test-runners`, in `test`)
//!
//! KIND is the variant a fixture must render, checked before compiling:
//! `fixed` (head, body, big_stack), `mixed` (mixed_head, pwl, mixed_tail,
//! adapter_head/tail, big_stack), `mixed_d2a` (the same with explicit D2A
//! events, mixed_tail's `EventPort` rows) and `vpi` (vpi_head, pwl,
//! vpi_tail, the analog VPI library). The oracle is the compiler: no other
//! step under `test` compiles these templates, and a syntax error in
//! mixed_tail passed `check`, `test-exe` and `test-vpi`.
//!
//! Each runner is compiled as `vera --emit-exe` (target `.exe`, Debug as
//! the CLI defaults it) or the VPI host (target `.vpi_lib`) compiles it,
//! through `Compilation` against the `lib/` and Gompute trees this
//! executable embeds, written under DIR as `vera` writes them, with this
//! executable as its `zig`: invoked as
//! `zig build-exe|build-lib --listen=- ...` it runs the real compiler
//! (`VERA_RUNNERS_ZIG`) with `-fno-emit-bin` added and its own cache
//! (`VERA_RUNNERS_CACHE`, a per-checkout directory build.zig names, so
//! runs reuse it instead of piling up in the shared one), passing the
//! compiler protocol through, and leaves an empty binary where the caller
//! copies it from on the `emit_digest` reply: the argv checked is exactly
//! the one a build uses.
//!
//! Contents:
//! - `pub fn main(init: std.process.Init) !u8`

const std = @import("std");
const assert = std.debug.assert;
const Compilation = @import("vera");
const Io = std.Io;
const Allocator = std.mem.Allocator;

const Kind = enum { fixed, mixed, mixed_d2a, vpi };

pub fn main(init: std.process.Init) !u8 {
    const io = init.io;
    var arena_state: std.heap.ArenaAllocator = .init(init.gpa);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    const args = try init.minimal.args.toSlice(arena);
    if (args.len > 1 and (std.mem.eql(u8, args[1], "build-exe") or std.mem.eql(u8, args[1], "build-lib")))
        return asZig(arena, io, init.environ_map, args);

    var buf: [4096]u8 = undefined;
    var stderr = Io.File.stderr().writerStreaming(io, &buf);
    const w = &stderr.interface;
    defer w.flush() catch {};
    if (args.len < 3 or (args.len - 3) % 2 != 0) {
        try w.writeAll("usage: vera-runners DIR INCLUDE (KIND FIXTURE)...\n");
        return 2;
    }
    const dir, const include = .{ args[1], args[2] };
    const contract = try simTree(io, arena, dir);
    const self = try std.process.executablePathAlloc(io, arena);
    var bad: usize = 0;
    var i: usize = 3;
    while (i < args.len) : (i += 2) {
        const kind = std.meta.stringToEnum(Kind, args[i]) orelse return error.UnknownKind;
        const fixture = args[i + 1];
        const work = try std.fs.path.join(arena, &.{ dir, @tagName(kind) });
        if (try one(init.gpa, io, init.minimal.environ, arena, kind, fixture, contract, include, work, self)) |why| {
            try w.print("BAD {t} {s}: {s}\n", .{ kind, fixture, why });
            bad += 1;
        }
    }
    var out_buf: [256]u8 = undefined;
    var stdout = Io.File.stdout().writerStreaming(io, &out_buf);
    // The census on stdout: `zig build` prints a passing step's stderr as noise.
    const census = if (bad == 0) &stdout.interface else w;
    try census.print("runners: {d} variants compiled, {d} BAD\n", .{ (args.len - 3) / 2, bad });
    try census.flush();
    return if (bad == 0) 0 else 1;
}

// ---- private ----

/// Writes the embedded `lib/` and Gompute trees under `<dir>/vera-src`, as
/// `vera` writes them beside a build; returns the `contract` root.
fn simTree(io: Io, arena: Allocator, dir: []const u8) ![]const u8 {
    const root = try std.fs.path.join(arena, &.{ dir, "vera-src" });
    var d = try Io.Dir.cwd().createDirPathOpen(io, root, .{});
    defer d.close(io);
    for (@import("sim_sources").files ++ @import("gompute_sources").files) |f| {
        var af = try d.createFileAtomic(io, f[0], .{ .make_path = true, .replace = true });
        defer af.deinit(io);
        try af.file.writeStreamingAll(io, f[1]);
        try af.replace(io);
    }
    return std.fs.path.join(arena, &.{ root, "lib", "std", "contract.zig" });
}

/// Compiles `fixture`'s runner, checks it is the `kind` variant, and builds
/// it with `zig` = `self`. Null when it compiled, else why not.
fn one(gpa: Allocator, io: Io, environ: std.process.Environ, arena: Allocator, kind: Kind, fixture: []const u8, contract: []const u8, include: []const u8, work: []const u8, self: []const u8) !?[]const u8 {
    const comp = try Compilation.create(gpa, io, .{
        .paths = try arena.dupe([]const u8, &.{fixture}),
        .include_dirs = try arena.dupe([]const u8, &.{ include, std.fs.path.dirname(fixture).? }),
        .target = if (kind == .vpi) .vpi_lib else .exe,
        .optimize = if (kind == .vpi) .fast else .debug,
        .contract = contract,
        .work_dir = work,
        .zig_exe = self,
        .environ = environ,
    });
    defer comp.destroy();
    try comp.update();
    var errors = try comp.getAllErrors();
    defer errors.deinit(gpa);
    if (errors.failed() or comp.outputs.status != 0) {
        var why: std.ArrayList(u8) = .empty;
        try why.print(arena, "status {d}: {s}", .{ comp.outputs.status, comp.outputs.err.items });
        for (errors.messages()) |m| try why.print(arena, "{t} {s}\n", .{ errors.message(m).tag.code, errors.string(errors.message(m).msg) });
        return why.items;
    }
    // The fixture must render the variant it stands for, or the step
    // silently stops covering that template.
    const an = &comp.analysis.?;
    const is = if (!an.mixed) Kind.fixed else if (an.d2a_events.len != 0) Kind.mixed_d2a else Kind.mixed;
    if (kind != .vpi and is != kind) return try arena.print("renders the {t} runner, not {t}", .{ is, kind });
    if (kind == .vpi and is != .fixed) return try arena.print("is a {t} design; the VPI library is analog only", .{is});
    assert(comp.outputs.exe != null);
    return null;
}

/// `zig build-exe|build-lib --listen=- ...` as the real compiler with
/// `-fno-emit-bin` and the private cache, its protocol passed through; on
/// the `emit_digest` reply an empty binary where `link` copies it from
/// (`<cache>/o/<digest>/<file>`, the caller's cache), so the caller's
/// build reads as one. Returns zig's exit code.
fn asZig(arena: Allocator, io: Io, env: *const std.process.Environ.Map, args: []const []const u8) !u8 {
    const zig = env.get("VERA_RUNNERS_ZIG") orelse return error.NoVeraRunnersZig;
    const cache = env.get("VERA_RUNNERS_CACHE") orelse return error.NoVeraRunnersCache;
    var argv: std.ArrayList([]const u8) = .empty;
    try argv.appendSlice(arena, &.{ zig, args[1], "-fno-emit-bin", "--cache-dir", cache });
    var theirs: ?[]const u8 = null;
    var name: ?[]const u8 = null;
    var k: usize = 2;
    while (k < args.len) : (k += 1) {
        if (std.mem.eql(u8, args[k], "--cache-dir") and k + 1 < args.len) {
            k += 1;
            theirs = args[k];
        } else {
            if (std.mem.eql(u8, args[k], "--name") and k + 1 < args.len) name = args[k + 1];
            try argv.append(arena, args[k]);
        }
    }
    const t = &@import("builtin").target;
    const file = if (std.mem.eql(u8, args[1], "build-lib"))
        try arena.print("{s}{s}{s}", .{ t.libPrefix(), name orelse return error.NoName, t.dynamicLibSuffix() })
    else
        try arena.print("{s}{s}", .{ name orelse return error.NoName, t.exeFileExt() });
    var child = try std.process.spawn(io, .{ .argv = argv.items, .stdout = .pipe });
    var in_buf: [4096]u8 = undefined;
    var from = child.stdout.?.readerStreaming(io, &in_buf);
    var out_buf: [4096]u8 = undefined;
    var to = Io.File.stdout().writerStreaming(io, &out_buf);
    const Msg = std.zig.Server.Message;
    while (true) {
        const header = from.interface.takeStruct(Msg.Header, .little) catch break;
        const body = try from.interface.readAlloc(arena, header.bytes_len);
        try to.interface.writeStruct(header, .little);
        if (header.tag == .emit_digest and body.len >= @sizeOf(Msg.EmitDigest) + std.Build.Cache.bin_digest_len) {
            const digest = body[@sizeOf(Msg.EmitDigest)..][0..std.Build.Cache.bin_digest_len];
            const dir = try std.fs.path.join(arena, &.{ theirs orelse return error.NoCacheDir, "o", &std.Build.Cache.binToHex(digest.*) });
            try Io.Dir.cwd().createDirPath(io, dir);
            try Io.Dir.cwd().writeFile(io, .{ .sub_path = try std.fs.path.join(arena, &.{ dir, file }), .data = "" });
        }
        try to.interface.writeAll(body);
        try to.interface.flush();
    }
    return switch (try child.wait(io)) {
        .exited => |c| c,
        else => 1,
    };
}
