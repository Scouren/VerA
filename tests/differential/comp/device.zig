//! diff-digital-device's tiebreaker (`digital_device.rulings`): where the
//! old `--check` of a `.v` is wrong, the new device must not only build but
//! run the design. `vera-next --emit-zig` writes the device, a generic host
//! (`tests/host/vdev_run.zig`) built over it steps it as a transient host
//! does, and the transcript the device commits must equal `vera-next
//! --run`'s stdout byte for byte: the interpreter's run, which diff-sim and
//! diff-comp hold to the old engine. With no pins to drive this is the
//! whole of what the device does; a design with pins must have its own
//! oracle (vdev_host), so it never agrees here.
//! The host build is most of the step's time, so the verdict is memoized
//! (`memo.zig`): keyed on the device text, `--run`'s whole result (it runs
//! first, so the host sees what it wrote), `reject`, and the inputs every
//! key shares (`Cache.base`: the runtime the host compiles, `vdev_run.zig`,
//! Zig). A timeout, a signal or an I/O error is never stored.
//! No LRM clause: this checks VerA's rewrite against VerA.
//!
//! Contents:
//! - `pub const Cache = struct`, `pub const inputs`
//! - `pub fn agrees(arena: Allocator, io: Io, env: *const std.process.Environ.Map, exe_new: []const u8, repo: []const u8, args: []const []const u8, work: []const u8, reject: bool, cache: Cache) !?[]const u8`

const std = @import("std");
const assert = std.debug.assert;
const Io = std.Io;
const Allocator = std.mem.Allocator;
const memo = @import("memo.zig");
const judge = @import("judge.zig");
const options = @import("comp_options");

/// The verdict memo and the key part every fixture shares (`inputs`
/// hashed, and Zig's identity). A memo with no directory is off.
pub const Cache = struct {
    memo: *memo.Memo,
    base: memo.Digest,
    /// The paths that vary between runs, most specific first (the work
    /// directory, the fixture root, the checkout): tokens in the memo.
    fixture_root: []const u8,
};

/// What the host's build reads besides the device, relative to the
/// checkout (`Cache.base` hashes them once per run).
pub const inputs = [_][]const u8{ "lib/std", "lib/contract.zig", "lib/contract", "tests/host/vdev_run.zig" };

comptime {
    assert(@sizeOf(Cache) <= 64);
    assert(inputs.len != 0);
}

/// The emitted device's file in the work directory.
const dev_name = "dev.zig";

/// One child's exit status and output.
const Out = struct { status: u8, stdout: []const u8, stderr: []const u8 };

/// How long each child (the emit, the host's build, its run, `--run`) may take.
const timeout_s = 300;

/// Null when the device built from the fixture's `--check` command line
/// `args` (its first argument the flag) runs the design as `--run` does,
/// and, for a `reject` fixture, `--run` fails; else why not. `work` is created fresh and removed after.
pub fn agrees(arena: Allocator, io: Io, env: *const std.process.Environ.Map, exe_new: []const u8, repo: []const u8, args: []const []const u8, work: []const u8, reject: bool, cache: Cache) !?[]const u8 {
    assert(args.len >= 2);
    assert(work.len != 0);
    assert(repo.len != 0);
    assert(std.mem.eql(u8, args[0], "--check"));
    const cwd = Io.Dir.cwd();
    cwd.deleteTree(io, work) catch {};
    try cwd.createDirPath(io, work);
    defer cwd.deleteTree(io, work) catch {};

    const emit = try std.mem.concat(arena, []const u8, &.{ &.{ exe_new, "--emit-zig" }, args[1..], &.{ "-o", dev_name } });
    const e = try child(arena, io, env, work, emit);
    if (e.status != 0) return try std.fmt.allocPrint(arena, "--emit-zig exited {d}: {s}", .{ e.status, e.stderr });
    // The device text can pass 64 MiB: it lives only until the key is made,
    // never beside the host's build and run.
    var text_arena: std.heap.ArenaAllocator = .init(std.heap.page_allocator);
    defer text_arena.deinit();
    const dev = try cwd.readFileAlloc(io, try std.fs.path.join(arena, &.{ work, dev_name }), text_arena.allocator(), .limited(1 << 30));
    if (std.mem.find(u8, dev, "num_ports: usize = 0;") == null)
        return "the device has pins: the transcript is no oracle for it (vdev_host is)";

    const run = try std.mem.concat(arena, []const u8, &.{ &.{ exe_new, "--run" }, args[1..] });
    const r = try child(arena, io, env, work, run);
    const paths = [_][]const u8{ work, cache.fixture_root, repo };
    const key = try keyOf(text_arena.allocator(), io, cache, dev, r, work, reject, &paths);
    _ = text_arena.reset(.free_all);
    if (key) |k| if (cache.memo.get(arena, io, k)) |stored| if (try decodeVerdict(arena, stored, &paths)) |hit| return hit.text;
    const v = try host(arena, io, env, repo, work, reject, r);
    const k = key orelse {
        if (cache.memo.dir != null) _ = cache.memo.refused.fetchAdd(1, .monotonic);
        return v.text;
    };
    const bytes = if (v.storable) try encodeVerdict(arena, v.text, &paths) else null;
    if (bytes) |b| cache.memo.put(arena, io, k, b) else _ = cache.memo.refused.fetchAdd(1, .monotonic);
    return v.text;
}

// ---- private ----

/// A verdict and whether it may be stored (no timeout, signal or I/O
/// error shaped it).
const Verdict = struct { text: ?[]const u8, storable: bool };

/// Builds the host over `work/dev.zig`, runs it, and holds its transcript
/// to `--run`'s result `r`.
fn host(arena: Allocator, io: Io, env: *const std.process.Environ.Map, repo: []const u8, work: []const u8, reject: bool, r: Out) !Verdict {
    assert(repo.len != 0);
    assert(work.len != 0);
    const lib = try std.fs.path.join(arena, &.{ repo, "lib" });
    // The build hands Gompute's root relative to the build root; the host
    // builds in `work`, so the path is resolved here, as `exe_new` is.
    const gompute = try Io.Dir.cwd().realPathFileAlloc(io, options.gompute_math, arena);
    // The modules, each `--dep` naming one import of the `-M` after it.
    const build = [_][]const u8{
        "zig",                                                                        "build-exe",
        "--dep",                                                                      "device",
        try std.fmt.allocPrint(arena, "-Mroot={s}/tests/host/vdev_run.zig", .{repo}), "--dep",
        "std_sim",                                                                    "--dep",
        "contract",                                                                   "-Mdevice=dev.zig",
        "--dep",                                                                      "std_kernels",
        "--dep",                                                                      "contract",
        "--dep",                                                                      "vams",
        try std.fmt.allocPrint(arena, "-Mstd_sim={s}/std/sim.zig", .{lib}),           "--dep",
        "contract",                                                                   "--dep",
        "gompute_math",                                                               try std.fmt.allocPrint(arena, "-Mstd_kernels={s}/std/kernels.zig", .{lib}),
        try std.fmt.allocPrint(arena, "-Mgompute_math={s}", .{gompute}),              try std.fmt.allocPrint(arena, "-Mcontract={s}/contract.zig", .{lib}),
        try std.fmt.allocPrint(arena, "-Mvams={s}/std/vams.zig", .{lib}),             "-femit-bin=host",
    };
    const b = try child(arena, io, env, work, &build);
    if (b.status != 0) return .{ .text = try std.fmt.allocPrint(arena, "the host did not build: {s}", .{b.stderr}), .storable = memo.storable(b.status, &.{ b.stdout, b.stderr }) };
    const h = try child(arena, io, env, work, &.{"./host"});
    const ok = memo.storable(h.status, &.{ h.stdout, h.stderr });
    if (h.status != 0) return .{ .text = try std.fmt.allocPrint(arena, "the host exited {d}", .{h.status}), .storable = ok };

    // A design the fixture rejects is rejected at run time, as the device
    // stops: one rejected before it runs has no device to judge.
    if (reject and r.status == 0) return .{ .text = "a `//! reject` fixture `--run` accepts", .storable = ok };
    // Both print `$stop`'s line straight to stderr (`Interp.task`), never
    // into the transcript the device holds: it is no transcript line.
    var said: std.ArrayList(u8) = .empty;
    var lines = std.mem.splitScalar(u8, h.stderr, '\n');
    while (lines.next()) |line| if (!std.mem.startsWith(u8, line, "$stop at tick ")) {
        try said.appendSlice(arena, line);
        if (lines.index != null) try said.append(arena, '\n');
    };
    if (!std.mem.eql(u8, said.items, r.stdout)) return .{ .text = try std.fmt.allocPrint(arena, "the device's transcript is not --run's: device {d} bytes, run {d}", .{ said.items.len, r.stdout.len }), .storable = ok };
    return .{ .text = null, .storable = ok };
}

/// The memo key of one tiebreak: `cache.base`, the device text, `--run`'s
/// result and every other file in `work` after it, and `reject`; null when a
/// text holds a memo token or `--run` timed out (no memo then).
fn keyOf(arena: Allocator, io: Io, cache: Cache, dev: []const u8, r: Out, work: []const u8, reject: bool, paths: []const []const u8) !?memo.Digest {
    assert(work.len != 0);
    assert(paths.len != 0);
    if (cache.memo.dir == null or !memo.storable(r.status, &.{ r.stdout, r.stderr })) return null;
    var h: memo.Hasher = .init(.{});
    h.update(&cache.base);
    h.update(if (reject) "reject\x00" else "accept\x00");
    h.update(&.{r.status});
    for ([_][]const u8{ dev, r.stdout, r.stderr }) |t| hashText(&h, (try memo.encodeText(arena, t, paths)) orelse return null);
    const files = try judge.written(arena, io, work, dev_name);
    h.update(std.mem.asBytes(&@as(u64, files.len)));
    for (files) |f| {
        hashText(&h, (try memo.encodeText(arena, f.path, paths)) orelse return null);
        hashText(&h, (try memo.encodeText(arena, f.bytes, paths)) orelse return null);
    }
    return h.finalResult();
}

fn hashText(h: *memo.Hasher, t: []const u8) void {
    h.update(std.mem.asBytes(&@as(u64, t.len)));
    h.update(t);
}

/// A verdict as a memo value: `0` (it holds) or `1` and the reason.
fn encodeVerdict(arena: Allocator, text: ?[]const u8, paths: []const []const u8) !?[]const u8 {
    const t = text orelse return "0";
    const enc = (try memo.encodeText(arena, t, paths)) orelse return null;
    return try std.mem.concat(arena, u8, &.{ "1", enc });
}

/// `encodeVerdict`'s inverse, or null when `v` is not one (a miss).
fn decodeVerdict(arena: Allocator, v: []const u8, paths: []const []const u8) !?Verdict {
    if (std.mem.eql(u8, v, "0")) return .{ .text = null, .storable = true };
    if (v.len == 0 or v[0] != '1') return null;
    return .{ .text = try memo.decodeText(arena, v[1..], paths), .storable = true };
}

/// Most bytes captured from a tiebreaker child's stdout or stderr (matching `judge.written`).
const output_max = 1 << 26;

fn child(arena: Allocator, io: Io, env: *const std.process.Environ.Map, work: []const u8, argv: []const []const u8) !Out {
    assert(argv.len != 0);
    const r = std.process.run(arena, io, .{
        .argv = argv,
        .cwd = .{ .path = work },
        .environ_map = env,
        .stdout_limit = .limited(output_max),
        .stderr_limit = .limited(output_max),
        .timeout = .{ .duration = .{ .raw = .fromSeconds(timeout_s), .clock = .awake } },
    }) catch |e| switch (e) {
        error.Timeout => return .{ .status = 255, .stdout = "", .stderr = "timed out" },
        error.StreamTooLong => return .{ .status = 255, .stdout = "", .stderr = "output limit exceeded" },
        else => return e,
    };
    return .{ .status = switch (r.term) {
        .exited => |c| c,
        else => 255,
    }, .stdout = r.stdout, .stderr = r.stderr };
}
