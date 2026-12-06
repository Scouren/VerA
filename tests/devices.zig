//! `test-devices`: codegen's Zig backend over every `.va`/`.vams` fixture
//! under the fixture root, each built device held to itself and to its
//! relations, one line per fixture that fails out. Per fixture:
//! - the STRICT device: Sema's `Air` + `Air.Device`, `Air.Float` over
//!   `Air.Float.roots`, `codegen.generate` strict (`sides.new`); a source
//!   a stage refuses, codegen included, is counted (whether it should be
//!   refused is `suite`'s and `conformance`'s to judge); the
//!   VERSIONED device (§11.9), when a root is `.optimized`, is held to the
//!   strict one bit for bit outside its box, within `fast_ulps` or
//!   `fast_rel` inside it, every value finite there (the box's promise),
//!   and red when no point lands inside; the most ulps a fixture's fast
//!   body moved a value and a lane is printed per fixture that moved;
//! - VAMS §3.4.5 and VD 2.9, a metamorphic relation: a host write to a row
//!   that is no card value (a `localparam`, a flattened child's parameter,
//!   `Card.host_only`) changes nothing. The strict device runs again as a
//!   TWIN instance whose host writes every such row at its default where
//!   the strict instance's host writes the point's draw; every value, record
//!   and file must be the strict instance's, bit for bit (d1510e92's class:
//!   the device honoured `c0.r` = 1030 where the design says 1000);
//! - every device is built by `link` (ReleaseFast, LLVM), a batch's to one
//!   library, under `codegen/dyn.zig` (which holds every device to
//!   `contract.validate` and to itself: every 7th step is first rejected
//!   and its rows must come back bit for bit after `stateCtl(.revert)`,
//!   every lane must match a central difference (§9.17.3: at the limiters'
//!   fixed point), and `limit` must not read outside `limit_reads`), loaded,
//!   and evaluated in a forked child at `points` seeded points (every
//!   unknown in [-2, 2], every fourth point in [-40, 40], past the versioned
//!   units' default box; every unknown 0 at a device's `sides.releases`
//!   points when it calls §4.5.4 `idt` with an assert, so the assert is
//!   held and released; every real parameter near its default inside its
//!   ranges; a time in [0, 1 ms], at uneven steps when the device calls a
//!   §4.5.11/§4.5.12 filter, `sides.timeOf`; the last `card_points` of them
//!   a second transient on a fresh instance whose host gives no parameter;
//!   `dt = 0` at each instance's first point, a transient's operating point,
//!   and at every eighth step from 5 on, with history present, `dt = 1e-9`
//!   elsewhere): the residual rows, their Jacobian (with `jac_const`), the
//!   reactive rows and theirs; `stateCtl(.query)` before the accept; after
//!   it, the §9.17.2 breakpoints and step bound, the §4.6.3/§4.6.4 AC
//!   phasors and noise PSDs per branch, the §4.5.15 `limit` (from the point
//!   to a quarter of it), its verdict, `seed` and `limit_writes`; the §9.4
//!   display records `say` writes at each accepted point; each side runs in
//!   its own empty working directory (`zig-out/codegen-work-<pid>/b<k>/w<j>/
//!   {n,v,t}`), and the §9.5 files the versioned device and the twin wrote
//!   there must be the strict device's, path for path, byte for byte; where
//!   a side stops the process (§4.2.4's zero divisor), every side must stop
//!   there by the same signal, and the run goes on past the point;
//! - the bsource stack (`codegen.examples.stack`) against `Air.interp`, and
//!   the contract's hosts (`tests/host`) on the devices of their fixtures
//!   (build/oracles.zig's `codegenHosts`).
//! `-Dcodegen-filter=<a|b|...>` runs only the fixtures whose path holds one
//! of them; `-Dcodegen-keep` keeps the devices
//! (`zig-out/codegen-work-<pid>/b<k>/{n,v}<j>.zig`). `-Dcodegen-golden-record` /
//! `-against` (P5b, `golden-devices`): each built fixture's digest of the
//! strict device's values. `-Dcodegen-gate` (F7, F8): the device text and
//! its build against the old backend's, frozen in `tests/baseline/
//! text-old.tsv` and `build-old.tsv` (B1).
//! Cites: VAMS-2023 §3.4.5 (the relation), §5.6 and §11.9 (the rest: VerA's
//! devices against themselves).
//!
//! Contents: tests only.

const std = @import("std");
const Io = std.Io;
const Allocator = std.mem.Allocator;
const assert = std.debug.assert;
const link = @import("link");
const DynLib = @import("dynlib").DynLib;
const options = @import("oracle_options");
const repo_env = @import("env");
const sides = @import("devices/sides.zig");
const ulps = @import("devices/ulps.zig");

/// Seeded points per fixture.
const points = 1000;
/// Point `p` takes every parameter-array element at its default when
/// `p % defaults_every == defaults_at`: a draw that breaks a root array's
/// conjugate pairs leaves both sides NaN, and these points compare the
/// array the fixture states.
const defaults_every = 8;
const defaults_at = 2;
/// The last `card_points` points are a second transient, from a fresh
/// instance at t = 0, whose host gives no parameter: every one at its
/// declared default for the whole run. A draw that moves each parameter at
/// each point reschedules what a design schedules from them, and hides a
/// device that keeps the old schedule (L11c: `timer_body_controls.va`).
const card_points = 32;
/// Point `p` gives a partial card when `p % partial_every == partial_at`:
/// entry `k` is left out (the device takes its declared or derived
/// default, §3.4/§6.3.4) when bit `k % partial_bits` of `p / partial_every`
/// is clear. Seeded by the point alone, so every run gives the same
/// subsets; over the run each entry is left out at some point and given at
/// another, with every other entry in each state, not only prefixes. A
/// default that reads another parameter is then compared with its source
/// moved and itself not given (8b68dde9's class).
const partial_every = 8;
const partial_at = 6;
const partial_bits = 6;
comptime {
    assert(partial_at < partial_every and partial_at != defaults_at);
    // Every bit pattern of `partial_bits` bits occurs among the given points.
    assert((points - card_points) / partial_every >= 1 << partial_bits);
    assert(defaults_at < defaults_every);
    assert(points >= defaults_every);
    assert(card_points < points);
    // `sides.releases` and the box points keep their phase in the second run.
    assert((points - card_points) % 8 == 0);
}
/// Fixtures per library, on average: each `zig` child analyses them all.
/// Batches are cut by `hash(rel) % batch_target == 0` (R2,
/// research/builds.md), not position, so a fixture joining or leaving the
/// corpus changes only the one batch it falls in, not every batch after it;
/// `batch_cap` bounds the rare long gap between two such cuts.
const batch_target = 24;
const batch_cap = 48;
/// Parallel `zig` children (the machine is shared).
const jobs = 2;

/// The sides one fixture runs, by index: the strict device (the
/// reference), the versioned one, and the strict device's twin instance.
const Side = enum(u2) { strict, versioned, twin };
const side_names = [3][]const u8{ "strict", "versioned", "host-only twin" };

/// What a child counted: points compared, points inside a versioned
/// unit's box, points outside it, and the most ulps a value inside moved
/// (a row or charge, then a derivative lane).
const Counts = [counts_len]u32;
const counts_len = 5;

/// How far a value the fast-math body computed may move from the strict
/// one: reassociation and contraction under `@setFloatMode(.optimized)`.
/// Mixed: `fast_ulps` away from zero, or `fast_rel` of its row's scale (the
/// largest magnitude of the row's value and lanes), where a lane cancels
/// to near zero and an ulp count means nothing (bench-fast: a tanh lane
/// 347022 ulps apart). The measured maximum is reported; a lowering bug is
/// far past both.
const fast_ulps: u64 = 1 << 12;
const fast_rel: f64 = 1e-13;

/// `compareIsolated`'s end-of-run record.
const done: u32 = std.math.maxInt(u32);
/// A point's golden digest follows (eight words): the strict device's
/// values there (`pointDigest`).
const digest_mark: u32 = done - 1;

const Tally = struct {
    fixtures: u32 = 0,
    refused: u32 = 0,
    compared: u32 = 0,
    /// Fixtures with a host-only row, so a twin.
    twins: u32 = 0,
    points: u64 = 0,
    inside: u64 = 0,
    outside: u64 = 0,
    fast_ulps: u32 = 0,
    /// Per fixture with a versioned device: its most ulps, values then lanes.
    ulps: std.ArrayList(Ulps) = .empty,
    /// Points where every side stopped alike (`compareIsolated`).
    stops: u32 = 0,
    failed: u32 = 0,
    bytes: u64 = 0,
    build_ns: u64 = 0,
    optimized: u32 = 0,
    roots: u32 = 0,
    /// R2, research/builds.md: `options.codegen_cache`'s hits and misses
    /// (`cacheEntries`), one per batch; both 0 when it is unset.
    cache_hits: u32 = 0,
    cache_misses: u32 = 0,
    /// R3, research/builds.md: every library build this run timed, oldest
    /// first; the summary names the slowest five.
    slow: std.ArrayList(Slow) = .empty,
    /// The slowest batch build (`-Dcodegen-gate`'s F8 limit).
    slowest: Slow = .{ .rel = "", .bytes = 0, .ms = 0 },
    /// The batches built (no cache hit), and their build time: what F8
    /// compares.
    fresh_batches: u32 = 0,
    fresh_ns: u64 = 0,
    /// P5b: per built fixture, its strict device's golden digest
    /// (`compareIsolated`), when a golden option is given.
    golden: std.StringArrayHashMapUnmanaged([32]u8) = .empty,
};

/// One library build, for `Tally.slow`'s slowest five: the biggest device
/// still in it when it was built, named so a human need not reach for
/// `ps` to find it (R3, research/builds.md).
const Slow = struct { rel: []const u8, bytes: usize, ms: u64 };

/// One versioned fixture's measured fast-math bound.
const Ulps = struct { rel: []const u8, value: u32, lane: u32 };

/// A fixture codegen wrote a device for.
const Ready = struct {
    rel: []const u8,
    text: []const u8,
    ver: ?[]const u8,
    card: sides.Card,
    /// Per §9.4 site, one flag per value its records carry: set where
    /// the value is an i64's bits (`contract.SaySite.ints`, `siteInts`).
    ints: []const []const bool = &.{},
};

/// Whether `r` has a row the relation writes (`Card.host_only`).
fn hasTwin(r: Ready) bool {
    return std.mem.findScalar(bool, r.card.host_only, true) != null;
}

/// Past `link.split_min_bytes`, where LLVM's cost is close to linear in a
/// device's bytes (R3, research/builds.md): one of these pays as much
/// build time as dozens of ordinary fixtures and must not hold them
/// hostage in the same batch.
fn isGiant(r: Ready) bool {
    return r.text.len >= link.split_min_bytes;
}

/// The C entry `dyn.zig` exports per device.
const RunFn = *const fn ([*]const [*:0]const u8, [*]const f64, u32, [*]const f64, u32, f64, u32, [*]f64, u32, [*]f64, u32, *u32) callconv(.c) i32;

/// `dyn.zig`'s `cg_<decl>_site`: a §9.4 site's format, value count and
/// integer flags.
const SiteFn = *const fn (u32, *usize, *u32, *?[*]const bool) callconv(.c) ?[*]const u8;

/// The f64s of display records one point may write.
const say_cap = 1 << 14;

/// A probe: evaluate the points from `start` to `point`, then only `side`.
const Probe = struct { point: u32, side: Side };

/// What a forked child ended with: its counts and why, or the last record
/// before a signal stopped it.
const ChildRun = union(enum) {
    done: struct { counts: Counts, why: ?[]const u8 },
    stopped: struct { rec: u32, status: u32 },
};

/// One fixture's entries, by `Side`; null where the fixture has no such side.
const Fns = [3]?RunFn;

// ---- private ----

fn run(result: *anyerror!void) void {
    result.* = runAll();
}

fn runAll() !void {
    const gpa = std.heap.smp_allocator;
    const io = std.testing.io;
    var arena_state: std.heap.ArenaAllocator = .init(std.heap.page_allocator);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    const filter = options.codegen_filter;

    var tally: Tally = .{};
    var whys: std.StringArrayHashMapUnmanaged([]const u8) = .empty;
    var ready: std.ArrayList(Ready) = .empty;
    const include = try std.fs.path.join(arena, &.{ repo_env.fixtureRoot(), "include" });
    for (try collect(arena, io)) |rel| {
        if (!sides.picked(rel, filter)) continue;
        tally.fixtures += 1;
        const path = try std.fs.path.join(arena, &.{ repo_env.fixtureRoot(), rel });
        const dirs = [_][]const u8{ std.fs.path.dirname(path).?, include };
        const source = try Io.Dir.cwd().readFileAlloc(io, path, arena, .limited(1 << 26));
        switch (try sides.new(gpa, arena, io, path, source, &dirs, .none)) {
            // A stage, codegen included, refused the source with its
            // diagnostic: whether it should is `suite`'s and
            // `conformance`'s to judge (a `//! reject` fixture is one).
            .refused, .fail => tally.refused += 1,
            .ok => |n| if (deepest(n.text) > indent_cap) {
                try whys.put(arena, rel, try arena.print("codegen: a line indented {d} spaces, past DV2's cap of {d}", .{ deepest(n.text), indent_cap }));
            } else {
                tally.optimized += n.optimized;
                tally.roots += n.roots;
                try ready.append(arena, .{ .rel = rel, .text = n.text, .ver = n.versioned, .card = n.card });
            },
        }
    }

    // Per process: two runs in one worktree must not share (or delete) each
    // other's directories (FX57). Removed at the end unless `-Dcodegen-keep`.
    const work = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "zig-out", try arena.print("codegen-work-{d}", .{std.os.linux.getpid()}) });
    // A killed run leaves its tree behind (tens of GB); a later run reaps
    // those whose pid is gone. Not under `-Dcodegen-keep`, whose trees stay.
    if (!options.codegen_keep) reapDead(io, std.fs.path.dirname(work).?);
    var slots: [jobs]link.Server = undefined;
    var q: link.Queue = .init(&slots, std.testing.environ);
    var at: usize = 0;
    var batch: u32 = 0;
    while (at < ready.items.len) : (batch += 1) {
        // The next cut is the first fixture after `at` whose own hash says
        // so, never a fixed offset (R2, research/builds.md): adding or
        // removing a fixture elsewhere leaves every other batch's members,
        // and so its cache key, exactly as they were. A giant (R3) never
        // shares a batch: alone when it starts one, or the cut lands right
        // before it when it would otherwise have joined one.
        var end = at + 1;
        if (!isGiant(ready.items[at])) {
            while (end < ready.items.len and end - at < batch_cap) : (end += 1) {
                if (isGiant(ready.items[end]) or std.hash.Wyhash.hash(0, ready.items[end].rel) % batch_target == 0) break;
            }
        }
        const group = ready.items[at..end];
        at = end;
        try runBatch(gpa, arena, io, &q, work, batch, group, &tally, &whys);
    }
    if (!options.codegen_keep) Io.Dir.cwd().deleteTree(io, work) catch {};

    var out: Io.Writer.Allocating = .init(gpa);
    defer out.deinit();
    for (whys.keys(), whys.values()) |rel, why| {
        tally.failed += 1;
        try out.writer.print("FAIL {s} {s}\n", .{ rel, why });
    }
    // The measured fast-math bound per versioned fixture that moved.
    for (tally.ulps.items) |u| if (u.value != 0 or u.lane != 0) try out.writer.print("ulps {d} values, {d} lanes: {s}\n", .{ u.value, u.lane, u.rel });
    // The five slowest library builds, named so a giant (R3, research/builds.md) shows here, not just under `ps`.
    std.mem.sort(Slow, tally.slow.items, {}, struct {
        fn lessThan(_: void, a: Slow, b: Slow) bool {
            return a.ms > b.ms;
        }
    }.lessThan);
    for (tally.slow.items[0..@min(5, tally.slow.items.len)]) |s| try out.writer.print("slow {d} ms, {d} B: {s}\n", .{ s.ms, s.bytes, s.rel });
    std.debug.print("{s}test-devices: {d} fixtures ({d} refused), {d} built and run at {d} points ({d} evaluations, {d} with a host-only twin), {d} failures; device text {d} B (median {d} B); build {d} ms; roots .optimized {d}/{d}; versioned units: {d} points inside the box (at most {d} ulps apart), {d} outside (bit for bit); {d} points where every side stopped alike; library cache {d} hit, {d} miss\n", .{
        out.written(), tally.fixtures,  tally.refused, tally.compared, points,           tally.points,       tally.twins, tally.failed, tally.bytes, try median(arena, ready.items), tally.build_ns / std.time.ns_per_ms, tally.optimized, tally.roots,
        tally.inside,  tally.fast_ulps, tally.outside, tally.stops,    tally.cache_hits, tally.cache_misses,
    });
    if (options.codegen_golden_record.len != 0 or options.codegen_golden_against.len != 0)
        tally.failed += try golden(arena, io, &tally.golden);
    if (options.codegen_gate) {
        var gate_out: Io.Writer.Allocating = .init(arena);
        const old = try Baseline.read(arena, io);
        const sizes = try arena.alloc(Gate.Size, ready.items.len);
        for (sizes, ready.items) |*s, r| s.* = .{ .rel = r.rel, .old = old.text.get(r.rel), .new = r.text.len };
        tally.failed += try (Gate{}).judge(&gate_out.writer, sizes, .{ .batches = tally.fresh_batches, .all = batch, .old = old.build_ms, .old_batches = old.batches, .new = tally.fresh_ns / std.time.ns_per_ms, .filtered = filter.len != 0 }, tally.slowest);
        std.debug.print("{s}", .{gate_out.written()});
    }
    if (tally.failed != 0) return error.TestDevicesFailed;
}

/// P5b: records the fixtures' golden digests (`-Dcodegen-golden-record`)
/// or holds them to a recorded file (`-Dcodegen-golden-against`), each
/// difference named; returns how many. A file recorded on another Zig or
/// CPU fails as such, never compares (its last bits may differ by right).
fn golden(arena: Allocator, io: Io, got: *std.StringArrayHashMapUnmanaged([32]u8)) !u32 {
    const builtin = @import("builtin");
    // The toolchain and machine the digests hold for; the commit follows,
    // for the reader, and is not compared.
    const machine = try std.fmt.allocPrint(arena, "# zig {s} {t} {s} vera {s} points={d}", .{ builtin.zig_version_string, builtin.cpu.arch, builtin.cpu.model.name, @import("contract").vera_version, points });
    got.sort(struct {
        keys: []const []const u8,
        pub fn lessThan(c: @This(), a: usize, b: usize) bool {
            return std.mem.lessThan(u8, c.keys[a], c.keys[b]);
        }
    }{ .keys = got.keys() });
    const repo = repo_env.repoRoot();
    if (options.codegen_golden_record.len != 0) {
        const head = std.process.run(arena, io, .{ .argv = &.{ "git", "-C", repo, "rev-parse", "HEAD" } }) catch null;
        var text: Io.Writer.Allocating = .init(arena);
        try text.writer.print("{s} commit {s}\n", .{ machine, if (head) |h| std.mem.trimEnd(u8, h.stdout, "\n") else "unknown" });
        for (got.keys(), got.values()) |rel, d| try text.writer.print("{s}\t{s}\n", .{ rel, &std.fmt.bytesToHex(d, .lower) });
        try Io.Dir.cwd().writeFile(io, .{ .sub_path = try std.fs.path.resolve(arena, &.{ repo, options.codegen_golden_record }), .data = text.written() });
        return 0;
    }
    const file = try Io.Dir.cwd().readFileAlloc(io, try std.fs.path.resolve(arena, &.{ repo, options.codegen_golden_against }), arena, .limited(1 << 26));
    var lines = std.mem.splitScalar(u8, file, '\n');
    const header = lines.next() orelse "";
    if (!std.mem.startsWith(u8, header, machine)) {
        std.debug.print("GOLDEN {s}: recorded on `{s}`, this build is `{s}`; re-record here\n", .{ options.codegen_golden_against, header, machine });
        return 1;
    }
    var n: u32 = 0;
    var seen: std.StringHashMapUnmanaged(void) = .empty;
    while (lines.next()) |line| {
        if (line.len == 0) continue;
        const tab = std.mem.findScalar(u8, line, '\t') orelse return error.GoldenLineHasNoTab;
        const rel = line[0..tab];
        try seen.put(arena, rel, {});
        const d = got.get(rel) orelse {
            // Under a filter a recorded fixture may not be built.
            if (options.codegen_filter.len == 0) {
                n += 1;
                std.debug.print("GOLDEN {s}: recorded, not built here\n", .{rel});
            }
            continue;
        };
        const hex = std.fmt.bytesToHex(d, .lower);
        if (!std.mem.eql(u8, &hex, line[tab + 1 ..])) {
            n += 1;
            std.debug.print("GOLDEN {s}: its device's values moved (digest {s}, recorded {s})\n", .{ rel, &hex, line[tab + 1 ..] });
        }
    }
    for (got.keys()) |rel| if (!seen.contains(rel)) {
        n += 1;
        std.debug.print("GOLDEN {s}: built here, not recorded\n", .{rel});
    };
    return n;
}

/// One point's golden digest (P5b): every value `compare` reads of the
/// strict device (its rows, Jacobian, charges and theirs, breakpoint and
/// step bound, the small-signal tables, `limit`'s results), each NaN as one
/// quiet NaN (the comparison's "NaN as NaN"), then its display records'
/// bits as recorded.
fn pointDigest(out: []const f64, says: []const f64) [32]u8 {
    var h: std.crypto.hash.sha2.Sha256 = .init(.{});
    for (out) |v| {
        const x: f64 = if (std.math.isNan(v)) std.math.nan(f64) else v;
        h.update(std.mem.asBytes(&x));
    }
    h.update(std.mem.sliceAsBytes(says));
    var d: [32]u8 = undefined;
    h.final(&d);
    return d;
}

test pointDigest {
    const a = [_]f64{ 1.5, std.math.nan(f64), -0.0 };
    const b = [_]f64{ 1.5, -std.math.nan(f64), -0.0 };
    const c = [_]f64{ 1.5, std.math.nan(f64), 0.0 };
    try std.testing.expectEqual(pointDigest(&a, &.{}), pointDigest(&b, &.{}));
    try std.testing.expect(!std.mem.eql(u8, &pointDigest(&a, &.{}), &pointDigest(&c, &.{})));
    try std.testing.expect(!std.mem.eql(u8, &pointDigest(&a, &.{}), &pointDigest(&a, &.{1.0})));
}

/// The old backend's numbers G0's F7 and F8 compare with, frozen by B1
/// (`tests/baseline/text-old.tsv`: each fixture's old `--emit-zig` bytes;
/// `build-old.tsv`: the old build milliseconds of each fresh batch). Each
/// file's first line is its `#` provenance, its second the column names.
const Baseline = struct {
    text: std.StringHashMapUnmanaged(usize),
    build_ms: u64,
    batches: u32,

    fn read(arena: Allocator, io: Io) !Baseline {
        var b: Baseline = .{ .text = .empty, .build_ms = 0, .batches = 0 };
        for (try rows(arena, io, "tests/baseline/text-old.tsv", 4)) |r| {
            if (!std.mem.eql(u8, r[2], "0")) continue; // the old driver refused it: no text
            try b.text.put(arena, r[1], try std.fmt.parseInt(usize, r[3], 10));
        }
        for (try rows(arena, io, "tests/baseline/build-old.tsv", 3)) |r| {
            b.build_ms += try std.fmt.parseInt(u64, r[2], 10);
            b.batches += 1;
        }
        return b;
    }

    /// The data rows of a baseline file, `width` tab-separated fields each.
    fn rows(arena: Allocator, io: Io, rel: []const u8, comptime width: usize) ![]const [width][]const u8 {
        const text = try Io.Dir.cwd().readFileAlloc(io, try std.fs.path.join(arena, &.{ repo_env.repoRoot(), rel }), arena, .limited(1 << 24));
        var lines = std.mem.splitScalar(u8, text, '\n');
        const provenance = lines.next() orelse return error.BaselineEmpty;
        if (!std.mem.startsWith(u8, provenance, "# ")) return error.BaselineHasNoProvenance;
        _ = lines.next() orelse return error.BaselineEmpty; // the column names
        var out: std.ArrayList([width][]const u8) = .empty;
        while (lines.next()) |line| {
            if (line.len == 0) continue;
            var fields = std.mem.splitScalar(u8, line, '\t');
            var r: [width][]const u8 = undefined;
            for (&r) |*f| f.* = fields.next() orelse return error.BaselineRowShort;
            try out.append(arena, r);
        }
        return out.items;
    }
};

/// G0's F7 and F8 (`-Dcodegen-gate`, research/plan/switch.md P5b): the
/// device text and its build against the old backend's (`Baseline`), every
/// breach named.
const Gate = struct {
    /// A device's new text over `ratio` times its old (F7).
    ratio: f64 = 1.5,
    /// A device's new text over this many bytes (F7).
    max_bytes: usize = 1 << 20,
    /// A batch build over this many milliseconds (F8).
    batch_ms: u64 = 10_000,

    /// A fixture's device text, and the old one's when the baseline has it.
    const Size = struct { rel: []const u8, old: ?usize, new: usize };
    /// Fresh batches built of all `all`, their milliseconds, the
    /// baseline's total over its `old_batches`, and whether a filter ran.
    const Build = struct { batches: u32, all: u32, new: u64, old: u64, old_batches: u32, filtered: bool = false };

    /// Prints a `GATE` line per breach; returns how many.
    fn judge(g: Gate, w: *Io.Writer, sizes: []const Size, build_ms: Build, slowest: Slow) !u32 {
        var n: u32 = 0;
        var old_total: usize = 0;
        var new_total: usize = 0;
        for (sizes) |s| {
            if (s.old) |old| {
                old_total += old;
                new_total += s.new;
                if (@as(f64, @floatFromInt(s.new)) > g.ratio * @as(f64, @floatFromInt(old))) {
                    n += 1;
                    try w.print("GATE {s}: device text {d} B, over {d:.1}x the old {d} B (F7)\n", .{ s.rel, s.new, g.ratio, old });
                }
            }
            if (s.new > g.max_bytes) {
                n += 1;
                try w.print("GATE {s}: device text {d} B, over {d} B (F7)\n", .{ s.rel, s.new, g.max_bytes });
            }
        }
        if (2 * new_total > old_total) {
            n += 1;
            try w.print("GATE total: device text {d} B, over half the old {d} B, over the fixtures both have (F7)\n", .{ new_total, old_total });
        }
        // Unmeasured is no pass: a run whose batches came from the cache,
        // or a filtered run, does not build what the baseline built.
        if (build_ms.batches == 0 or build_ms.batches != build_ms.all or build_ms.filtered) {
            n += 1;
            try w.print("GATE build: {d} of {d} batches built (the rest came from the library cache, or a filter ran), so F8 is not measured; rerun unfiltered with an empty -Dcodegen-cache\n", .{ build_ms.batches, build_ms.all });
        } else if (build_ms.new > build_ms.old) {
            n += 1;
            try w.print("GATE build: {d} ms over {d} batches, over the old {d} ms over {d} (F8)\n", .{ build_ms.new, build_ms.batches, build_ms.old, build_ms.old_batches });
        }
        if (slowest.ms > g.batch_ms) {
            n += 1;
            try w.print("GATE batch: a build took {d} ms, over {d} ms; its biggest device {s} ({d} B) (F8)\n", .{ slowest.ms, g.batch_ms, slowest.rel, slowest.bytes });
        }
        return n;
    }
};

test "Gate: every breach is named, and nothing under the limits is" {
    var out: Io.Writer.Allocating = .init(std.testing.allocator);
    defer out.deinit();
    const ok = [_]Gate.Size{ .{ .rel = "a.va", .old = 1000, .new = 400 }, .{ .rel = "b.va", .old = 1000, .new = 500 }, .{ .rel = "c.va", .old = null, .new = 4000 } };
    try std.testing.expectEqual(@as(u32, 0), try (Gate{}).judge(&out.writer, &ok, .{ .batches = 1, .all = 1, .old = 10, .old_batches = 1, .new = 9 }, .{ .rel = "a.va", .bytes = 400, .ms = 9_000 }));
    try std.testing.expectEqualStrings("", out.written());
    const bad = [_]Gate.Size{ .{ .rel = "big.va", .old = 1 << 20, .new = (1 << 20) + 1 }, .{ .rel = "x.va", .old = 100, .new = 151 } };
    // big.va: over 1 MiB (not over 1.5x); x.va: over 1.5x; the total; the
    // build; the batch: five lines.
    try std.testing.expectEqual(@as(u32, 5), try (Gate{}).judge(&out.writer, &bad, .{ .batches = 1, .all = 1, .old = 10, .old_batches = 1, .new = 11 }, .{ .rel = "big.va", .bytes = 1 << 20, .ms = 10_001 }));
    try std.testing.expect(std.mem.find(u8, out.written(), "GATE x.va") != null);
    try std.testing.expect(std.mem.find(u8, out.written(), "GATE big.va") != null);
    // A batch served by the cache: F8 unmeasured fails, never passes.
    try std.testing.expectEqual(@as(u32, 1), try (Gate{}).judge(&out.writer, &ok, .{ .batches = 1, .all = 2, .old = 10, .old_batches = 1, .new = 1 }, .{ .rel = "", .bytes = 0, .ms = 0 }));
}

/// The deepest indentation codegen may write (DV2: 32 levels of four spaces,
/// research/finish.md M3), stated here and not read from codegen.
const indent_cap = 4 * 32;

/// The longest run of leading spaces on any line of `text`.
fn deepest(text: []const u8) usize {
    var most: usize = 0;
    var it = std.mem.splitScalar(u8, text, '\n');
    while (it.next()) |l| most = @max(most, l.len - std.mem.trimStart(u8, l, " ").len);
    return most;
}

/// The median text size of the strict devices.
fn median(arena: Allocator, ready: []const Ready) !usize {
    if (ready.len == 0) return 0;
    const sizes = try arena.alloc(usize, ready.len);
    for (sizes, ready) |*s, r| s.* = r.text.len;
    std.mem.sort(usize, sizes, {}, std.sort.asc(usize));
    return sizes[sizes.len / 2];
}

/// How many digest directories `cache_dir`'s `o/` holds, or 0 when there is
/// no cache (`cache_dir` null) or it cannot be read. `link.File.flush`
/// returns `Artifact.ok` alike on a hit (a copy, nothing built) and a miss
/// (a build, then stored); this count's change around one `flush` call is
/// the only hit/miss signal outside it (R2, research/builds.md), without
/// widening `flush`'s own signature for every one of its callers.
/// Deletes every `codegen-work-<pid>` under `parent` whose process is gone
/// (no `/proc/<pid>`); a live pid's tree and anything else stay.
fn reapDead(io: Io, parent: []const u8) void {
    var dir = Io.Dir.cwd().openDir(io, parent, .{ .iterate = true }) catch return;
    defer dir.close(io);
    var it = dir.iterate();
    const prefix = "codegen-work-";
    while (it.next(io) catch null) |e| {
        if (e.kind != .directory or !std.mem.startsWith(u8, e.name, prefix)) continue;
        const pid = std.fmt.parseInt(u32, e.name[prefix.len..], 10) catch continue;
        var buf: [32]u8 = undefined;
        const proc = std.fmt.bufPrint(&buf, "/proc/{d}", .{pid}) catch continue;
        if (Io.Dir.cwd().access(io, proc, .{})) |_| continue else |_| {}
        dir.deleteTree(io, e.name) catch {};
    }
}

test "reapDead: a dead pid's work dir is removed, a live one's and an unrelated one stay (FX57)" {
    const io = std.testing.io;
    const parent = try std.fs.path.join(std.testing.allocator, &.{ repo_env.repoRoot(), "zig-out" });
    defer std.testing.allocator.free(parent);
    var live_buf: [64]u8 = undefined;
    const names = [_][]const u8{
        "codegen-work-2147483646", // no such process
        try std.fmt.bufPrint(&live_buf, "codegen-work-{d}", .{std.os.linux.getpid()}),
        "codegen-work-notapid",
    };
    var dir = try Io.Dir.cwd().createDirPathOpen(io, parent, .{});
    defer dir.close(io);
    for (names) |n| try dir.createDirPath(io, n);
    defer for (names[1..]) |n| dir.deleteTree(io, n) catch {};
    reapDead(io, parent);
    try std.testing.expectError(error.FileNotFound, dir.access(io, names[0], .{}));
    try dir.access(io, names[1], .{});
    try dir.access(io, names[2], .{});
}

fn cacheEntries(io: Io, cache_dir: ?[]const u8) u32 {
    const base = cache_dir orelse return 0;
    const path = std.fmt.allocPrint(std.heap.page_allocator, "{s}/o", .{base}) catch return 0;
    defer std.heap.page_allocator.free(path);
    var dir = Io.Dir.cwd().openDir(io, path, .{ .iterate = true }) catch return 0;
    defer dir.close(io);
    var n: u32 = 0;
    var it = dir.iterate();
    while (it.next(io) catch null) |_| n += 1;
    return n;
}

/// Builds one library of `group`'s devices, loads it, and runs each
/// fixture's sides at `points` points; a failure goes to `whys`.
fn runBatch(gpa: Allocator, arena: Allocator, io: Io, q: *link.Queue, work: []const u8, batch: u32, group: []const Ready, tally: *Tally, whys: *std.StringArrayHashMapUnmanaged([]const u8)) !void {
    tally.compared += @intCast(group.len);
    const dir = try arena.print("{s}/b{d}", .{ work, batch });
    try Io.Dir.cwd().createDirPath(io, dir);
    defer if (!options.codegen_keep) Io.Dir.cwd().deleteTree(io, dir) catch {};
    const contract = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "lib", "std", "contract.zig" });
    const kernels = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "lib", "std", "kernels.zig" });
    const dyn = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "tests", "devices", "dyn.zig" });
    var index: Io.Writer.Allocating = .init(arena);
    for (group, 0..) |r, k| {
        for ([2][]const u8{ "n", "v" }, [2]?[]const u8{ r.text, r.ver }) |side, text| if (text) |t|
            try Io.Dir.cwd().writeFile(io, .{ .sub_path = try arena.print("{s}/{s}{d}.zig", .{ dir, side, k }), .data = t });
        try index.writer.print("{d} {s}\n", .{ k, r.rel });
        tally.bytes += r.text.len;
    }
    try Io.Dir.cwd().writeFile(io, .{ .sub_path = try arena.print("{s}/index.txt", .{dir}), .data = index.written() });
    // A device that does not build is named by its file in the compiler's
    // report, recorded, and left out of the next try: each try drops one at
    // least, so there is at most one per fixture.
    const left = try arena.alloc(bool, group.len);
    @memset(left, true);
    for (0..group.len + 1) |attempt| {
        const cache_before = cacheEntries(io, options.codegen_cache);
        var b: Built = .{};
        try buildOne(gpa, io, q, dir, contract, kernels, dyn, attempt, left, group, options.codegen_cache, &b);
        if (b.empty) return;
        defer b.built.deinit(gpa);
        if (b.built == .ok) {
            // A build, not a copy from the cache: its time counts (F8).
            const miss = options.codegen_cache == null or cacheEntries(io, options.codegen_cache) > cache_before;
            if (options.codegen_cache != null) {
                if (miss) tally.cache_misses += 1 else tally.cache_hits += 1;
            }
            if (miss and attempt == 0) {
                tally.fresh_ns += b.elapsed_ns;
                tally.fresh_batches += 1;
            }
        }
        tally.build_ns += b.elapsed_ns;
        try tally.slow.append(arena, .{ .rel = b.biggest_rel, .bytes = b.biggest, .ms = b.elapsed_ns / std.time.ns_per_ms });
        if (b.elapsed_ns / std.time.ns_per_ms > tally.slowest.ms) tally.slowest = tally.slow.items[tally.slow.items.len - 1];
        const path = switch (b.built) {
            .ok => |lp| try arena.dupe(u8, lp),
            .failed => |rep| {
                if (try blame(arena, rep, group, left, whys)) continue;
                var text: Io.Writer.Allocating = .init(arena);
                try rep.renderToWriter(.{}, &text.writer);
                for (group, left) |r, l| if (l) try whys.put(arena, r.rel, try arena.print("the batch does not build: {s}", .{text.written()}));
                return;
            },
        };
        var lib = try DynLib.open(path);
        defer lib.close();
        for (group, left, 0..) |r, l, k| if (l) {
            const fns: Fns = .{
                lib.lookup(RunFn, try arena.printSentinel("cg_n{d}", .{k}, 0)).?,
                if (r.ver != null) lib.lookup(RunFn, try arena.printSentinel("cg_v{d}", .{k}, 0)).? else null,
                if (hasTwin(r)) lib.lookup(RunFn, try arena.printSentinel("cg_n{d}_twin", .{k}, 0)).? else null,
            };
            tally.twins += @intFromBool(fns[2] != null);
            // The OSDI host tables the device carries are the ones the
            // host derives (`Tables(D).literal_error`, lib/std/osdi/tables.zig).
            const LiteralFn = *const fn () callconv(.c) ?[*:0]const u8;
            if (lib.lookup(LiteralFn, try arena.printSentinel("cg_n{d}_literal", .{k}, 0)).?()) |m| {
                try whys.put(arena, r.rel, try arena.print("carried host table: {s}", .{std.mem.span(m)}));
                continue;
            }
            const NuFn = *const fn () callconv(.c) u32;
            var rn = r;
            rn.card.n_u = lib.lookup(NuFn, try arena.printSentinel("cg_n{d}_nu", .{k}, 0)).?();
            rn.ints = try siteInts(arena, lib.lookup(SiteFn, try arena.printSentinel("cg_n{d}_site", .{k}, 0)).?);
            // §9.5 each side runs in its own empty directory, so a file a
            // device writes lands under it by its relative path.
            var cwds: Cwds = undefined;
            for (&cwds, [3][]const u8{ "n", "v", "t" }) |*c, side| {
                c.* = try arena.printSentinel("{s}/w{d}/{s}", .{ dir, k, side }, 0);
                try Io.Dir.cwd().createDirPath(io, c.*);
            }
            var digest: [32]u8 = @splat(0);
            const isolated = try compareIsolated(arena, rn, fns, &cwds, tally, &digest);
            if (options.codegen_golden_record.len != 0 or options.codegen_golden_against.len != 0) try tally.golden.put(arena, r.rel, digest);
            if (isolated orelse try filesDiffer(arena, io, &cwds, fns)) |why| try whys.put(arena, r.rel, why);
        };
        return;
    }
}

/// One attempt's build: `empty` when nothing is left to build, else the
/// artifact, its time and the biggest device in it.
const Built = struct {
    empty: bool = false,
    built: link.File.Artifact = undefined,
    elapsed_ns: u64 = 0,
    biggest: usize = 0,
    biggest_rel: []const u8 = "",
};

/// Builds the library of `group`'s devices still `left` (each strict
/// device `n<k>`, its versioned twin `v<k>` when it has one) in
/// `<dir>/lib`. The per-device source files (`n<k>.zig`/`v<k>.zig`) sit
/// directly under `dir`: `runBatch`'s own write, done once before any
/// attempt.
fn buildOne(gpa: Allocator, io: Io, q: *link.Queue, dir: []const u8, contract: []const u8, kernels: []const u8, dyn: []const u8, attempt: usize, left: []const bool, group: []const Ready, cache_dir: ?[]const u8, result: *Built) !void {
    var arena_state: std.heap.ArenaAllocator = .init(std.heap.smp_allocator);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    var mods: std.ArrayList(link.Module) = .empty;
    try mods.appendSlice(arena, &.{
        .{ .name = "contract", .root = contract, .deps = &.{"gompute_math"} },
        .{ .name = "gompute_math", .root = options.gompute_math },
        .{ .name = "std_kernels", .root = kernels, .deps = &.{ "contract", "gompute_math" } },
        .{ .name = "osdi", .root = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "lib", "std", "osdi.zig" }), .deps = &.{"contract"} },
        .{ .name = "dyn", .root = dyn, .deps = &.{ "contract", "std_kernels", "osdi" } },
    });
    var devices: Io.Writer.Allocating = .init(arena);
    var names: Io.Writer.Allocating = .init(arena);
    // One `u64` row-skip mask per device (research/codegen.md T0d):
    // `sides.zig` computed it from the fixture's Air; strict and versioned
    // share it since it names rows, not a body.
    var fd_skip: Io.Writer.Allocating = .init(arena);
    // Per device, whether `dyn.zig` exports its host-only twin.
    var twins: Io.Writer.Allocating = .init(arena);
    var biggest: usize = 0;
    var biggest_rel: []const u8 = "";
    for (left, group, 0..) |l, r, k| if (l) {
        if (r.text.len > biggest) {
            biggest = r.text.len;
            biggest_rel = r.rel;
        }
        for ([2]u8{ 'n', 'v' }) |c| {
            if (c == 'v' and r.ver == null) continue;
            const name = try arena.print("{c}{d}", .{ c, k });
            try mods.append(arena, .{ .name = name, .root = try arena.print("{s}/{s}.zig", .{ dir, name }), .deps = &.{ "contract", "std_kernels" } });
            try devices.writer.print(" @import(\"{s}\"),", .{name});
            try names.writer.print(" \"{s}\",", .{name});
            try fd_skip.writer.print(" 0x{x},", .{r.card.fd_skip});
            try twins.writer.print(" {},", .{c == 'n' and hasTwin(r)});
        }
    };
    if (names.written().len == 0) {
        result.empty = true;
        return;
    }
    const bundle = try arena.print("pub const devices = .{{{s} }};\npub const names = .{{{s} }};\npub const fd_skip = .{{{s} }};\npub const twins = .{{{s} }};\n", .{ devices.written(), names.written(), fd_skip.written(), twins.written() });
    const f: link.File = .{ .kind = .so, .work_dir = try arena.print("{s}/lib", .{dir}), .name = try arena.print("cg{d}", .{attempt}), .optimize = .fast, .backend = .llvm, .modules = mods.items, .split = .whole, .cache_dir = cache_dir };
    const t0 = Io.Clock.awake.now(io);
    result.built = try f.flush(gpa, io, q, .{ .text = bundle }, 1);
    result.elapsed_ns = @intCast(t0.durationTo(Io.Clock.awake.now(io)).toNanoseconds());
    result.biggest = biggest;
    result.biggest_rel = biggest_rel;
}

/// Records each device the compiler's report names (`n<k>.zig`/`v<k>.zig`)
/// as its fixture's failure and drops it from `left`; returns whether the
/// report named any.
fn blame(arena: Allocator, b: std.zig.ErrorBundle, group: []const Ready, left: []bool, whys: *std.StringArrayHashMapUnmanaged([]const u8)) !bool {
    var named = false;
    for (b.getMessages()) |m| {
        const msg = b.getErrorMessage(m);
        if (msg.src_loc == .none) continue;
        const loc = b.getSourceLocation(msg.src_loc);
        const base = std.fs.path.basename(b.nullTerminatedString(loc.src_path));
        if (base.len < 2 or (base[0] != 'n' and base[0] != 'v')) continue;
        const k = std.fmt.parseInt(usize, std.fs.path.stem(base)[1..], 10) catch continue;
        if (k >= group.len or !left[k]) continue;
        left[k] = false;
        named = true;
        try whys.put(arena, group[k].rel, try arena.print("the {s} device does not build: {s}:{d}: {s}", .{ if (base[0] == 'n') "strict" else "versioned", base, loc.line + 1, b.nullTerminatedString(msg.msg) }));
    }
    return named;
}

/// `compare` in a child process, so a device that stops (§4.2.4's zero
/// integer divisor reaches a safety check) is compared like a value: where
/// one side stops, every side must stop, by the same signal; the run then
/// resumes past the point in a new child, every side from a fresh instance
/// (`dyn.zig`), so each point is evaluated a bounded number of times. A
/// side that stops alone is the fixture's failure. Bounded: each resume
/// starts past a new point of `stops`.
fn compareIsolated(arena: Allocator, r: Ready, fns: Fns, cwds: *const Cwds, tally: *Tally, digest: *[32]u8) !?[]const u8 {
    var stops: std.ArrayList(u32) = .empty;
    // P5b: each compared point's digest, in point order (every point is
    // compared by one child: a resumed child starts past the stop).
    var digests: std.ArrayList([32]u8) = .empty;
    for (0..points + 1) |_| {
        const start: u32 = if (stops.items.len == 0) 0 else stops.items[stops.items.len - 1] + 1;
        const first = try child(arena, r, fns, cwds, stops.items, start, null, &digests);
        const stop = switch (first) {
            .done => |d| {
                tally.points += d.counts[0];
                tally.inside += d.counts[1];
                tally.outside += d.counts[2];
                tally.fast_ulps = @max(tally.fast_ulps, d.counts[3], d.counts[4]);
                if (fns[1] != null) try tally.ulps.append(arena, .{ .rel = r.rel, .value = d.counts[3], .lane = d.counts[4] });
                tally.stops += @intCast(stops.items.len);
                // The fixture's golden digest: its points' digests, then
                // the points where every side stopped.
                var h: std.crypto.hash.sha2.Sha256 = .init(.{});
                for (digests.items) |pd| h.update(&pd);
                for (stops.items) |s| h.update(std.mem.asBytes(&s));
                h.final(digest);
                return d.why;
            },
            .stopped => |st| st,
        };
        const p = stop.rec >> 2;
        const side: Side = @fromBackingInt(@intCast(@as(u2, @intCast(stop.rec & 3))));
        for (fns, 0..) |f, o| {
            if (f == null or o == @backingInt(side)) continue;
            const other = try child(arena, r, fns, cwds, stops.items, start, .{ .point = p, .side = @fromBackingInt(@intCast(@as(u2, @intCast(o)))) }, null);
            switch (other) {
                .done => return try arena.print("the {s} device stopped the process at point {d} (wait status 0x{x}), the {s} device did not", .{ side_names[@backingInt(side)], p, stop.status, side_names[o] }),
                .stopped => |os| if (os.rec != (stop.rec & ~@as(u32, 3)) | @as(u32, @intCast(o)) or os.status != stop.status)
                    return try arena.print("at point {d} the {s} device stopped (wait status 0x{x}), the {s} device stopped at record 0x{x} (wait status 0x{x})", .{ p, side_names[@backingInt(side)], stop.status, side_names[o], os.rec, os.status }),
            }
        }
        try stops.append(arena, p);
    }
    unreachable; // every rerun adds a distinct point below `points`
}

/// Runs `compare` in a forked child. The child writes a `u32` record
/// before each call (point << 2 | side), then `done`, its counts and the
/// why; a child that dies leaves its last record.
fn child(arena: Allocator, r: Ready, fns: Fns, cwds: ?*const Cwds, stops: []const u32, start: u32, probe: ?Probe, digests: ?*std.ArrayList([32]u8)) !ChildRun {
    const linux = std.os.linux;
    var fds: [2]i32 = undefined;
    if (linux.errno(linux.pipe2(&fds, .{})) != .SUCCESS) return error.PipeFailed;
    const pid: i32 = @bitCast(@as(u32, @truncate(linux.fork())));
    if (pid < 0) return error.ForkFailed;
    if (pid == 0) {
        _ = linux.close(fds[0]);
        // A stopping device is expected here: no core dump (each one took
        // seconds and a share of the machine's coredump store).
        _ = linux.prctl(@backingInt(linux.PR.SET_DUMPABLE), 0, 0, 0, 0);
        // Nor a stack trace: the oracle's handler symbolizes its own debug
        // information at each stop, most of a second per child.
        const dfl: std.posix.Sigaction = .{ .handler = .{ .handler = std.posix.SIG.DFL }, .mask = std.posix.sigemptyset(), .flags = 0 };
        std.debug.updateSegfaultHandler(&dfl);
        var counts: Counts = @splat(0);
        const why = compare(arena, r, fns, cwds, fds[1], &counts, stops, start, probe) catch "the oracle ran out of memory";
        const tail = [_]u32{done} ++ counts;
        _ = linux.write(fds[1], @ptrCast(&tail), @sizeOf(@TypeOf(tail)));
        if (why) |w| _ = linux.write(fds[1], w.ptr, w.len);
        linux.exit_group(0);
    }
    _ = linux.close(fds[1]);
    var got: std.ArrayList(u8) = .empty;
    var buf: [4096]u8 = undefined;
    // Bounded by what the child writes: three records per point and a why.
    while (true) {
        const k = linux.read(fds[0], &buf, buf.len);
        if (linux.errno(k) != .SUCCESS or k == 0) break;
        try got.appendSlice(arena, buf[0..k]);
    }
    _ = linux.close(fds[0]);
    var status: i32 = 0;
    _ = linux.waitpid(pid, &status, 0);
    const words = got.items.len / 4;
    var last: u32 = 0;
    var w: usize = 0;
    // One pass; a digest record skips its eight words.
    while (w < words) : (w += 1) {
        const rec = std.mem.readInt(u32, got.items[4 * w ..][0..4], .little);
        if (rec == digest_mark and w + 8 < words) {
            if (digests) |ds| try ds.append(arena, got.items[4 * (w + 1) ..][0..32].*);
            w += 8;
            continue;
        }
        if (rec == done and w + counts_len < words) {
            var counts: Counts = undefined;
            for (&counts, 0..) |*c, i| c.* = std.mem.readInt(u32, got.items[4 * (w + 1 + i) ..][0..4], .little);
            const why = got.items[4 * (w + 1 + counts_len) ..];
            return .{ .done = .{ .counts = counts, .why = if (why.len == 0) null else why } };
        }
        last = rec;
    }
    return .{ .stopped = .{ .rec = last, .status = @bitCast(status) } };
}

/// Evaluates the fixture's sides at `points` seeded points, writing a
/// progress record to `fd` before each call; returns the first failure, or
/// null.
fn compare(arena: Allocator, r: Ready, fns: Fns, cwds: ?*const Cwds, fd: i32, counts: *Counts, stops: []const u32, start: u32, probe: ?Probe) !?[]const u8 {
    const n = r.card.n_u;
    // dyn.zig's `len + extras`: the rows, Jacobians and charges, then the
    // breakpoints, `stateCtl(.query)`, the noise PSDs at 3 frequencies, the AC phasors, `acDyn` at 2 and the
    // limiting hooks (`limit`'s x and verdict, `seed`, `limit_writes`).
    const rows_len = 2 * n + 2 * n * n;
    const len = rows_len + 4 + 9 * n * n + 3 * n + 1;
    const outs = [3][]f64{ try arena.alloc(f64, len), try arena.alloc(f64, len), try arena.alloc(f64, len) };
    const says = [3][]f64{ try arena.alloc(f64, say_cap), try arena.alloc(f64, say_cap), try arena.alloc(f64, say_cap) };
    const kinds = try arena.alloc(Cell, say_cap);
    var say_lens: [3]u32 = @splat(0);
    var say_why: ?[]const u8 = null;
    const x = try arena.alloc(f64, n);
    const vals = try arena.alloc(f64, r.card.names.len);
    const names = try arena.alloc([*:0]const u8, r.card.names.len);
    for (names, r.card.names) |*p, s| p.* = s.ptr;
    var prng: std.Random.DefaultPrng = .init(std.hash.Wyhash.hash(0, r.rel));
    const rand = prng.random();
    const args = try arena.dupe(f64, r.card.args);
    const pnames = try arena.alloc([*:0]const u8, names.len);
    // Per side, the values its host writes: the twin's host writes each
    // host-only row at its default.
    const pvals = [3][]f64{ try arena.alloc(f64, names.len), try arena.alloc(f64, names.len), try arena.alloc(f64, names.len) };
    const left_out = try arena.alloc(bool, names.len);
    for (0..points) |p| {
        // Every fourth point reaches past `default_unknown_bound` (10), so
        // a versioned unit's strict body runs there.
        const span: f64 = if (p % 4 == 3) 80 else 4;
        for (x) |*v| v.* = (rand.float(f64) - 0.5) * span;
        for (vals, r.card.defaults, r.card.ranges) |*v, def, ranges| v.* = drawIn(rand, def, ranges);
        // Every fourth point is drawn from the versioned unit's box: each
        // guarded unknown and parameter inside its guard, so the fast body
        // runs whatever the ranges' defaults are.
        if (p % 4 == 1) if (r.card.box) |box| for (box) |g| {
            const lo = @max(g.iv.lo, -1e3);
            const hi = @min(g.iv.hi, 1e3);
            if (!(lo <= hi)) continue;
            const v = lo + rand.float(f64) * (hi - lo);
            switch (g.leaf) {
                .probe => x[g.index] = v,
                .arg => for (r.card.arg_of, vals) |k, *val| {
                    if (k == g.index) val.* = v;
                },
            }
        };
        // Every eighth point takes each parameter-array element at its
        // default: the draws above move each entry alone, so an array that
        // holds §4.5.11/§4.5.12 conjugate roots (`r[0]`..`r[7]` are separate
        // entries) loses its pairs and every side reads NaN at every drawn
        // point, which compares nothing (`sameBits` matches NaN with NaN).
        // Scalars keep their draws, and the draws still run, so the other
        // points stay as they were.
        if (p % defaults_every == defaults_at) {
            assert(r.card.elements.len == vals.len);
            for (vals, r.card.defaults, r.card.elements) |*v, def, el| {
                if (el) v.* = def;
            }
        }
        // The default run draws as every point does and gives none of it.
        const given = p < points - card_points;
        if (!given) @memcpy(vals, r.card.defaults);
        // A partial card: the entries the device is given, `pnames`/`pvals`.
        const partial = given and p % partial_every == partial_at;
        var n_given: u32 = 0;
        for (names, vals, r.card.defaults, r.card.host_only, left_out, 0..) |nm, v, def, ho, *out, e| {
            out.* = !given or (partial and (p / partial_every) >> @intCast(e % partial_bits) & 1 == 0);
            if (out.*) continue;
            pnames[n_given] = nm;
            pvals[0][n_given] = v;
            pvals[1][n_given] = v;
            pvals[2][n_given] = if (ho) def else v;
            n_given += 1;
        }
        // A given point's card is never empty: the host gives a card to
        // start a sub-task (dyn.zig's `analog_initial`, §8.2), and an empty
        // one would continue the last with a changed model.
        if (partial and n_given == 0 and names.len != 0) {
            left_out[0] = false;
            pnames[0] = names[0];
            for (pvals) |pv| pv[0] = vals[0];
            if (r.card.host_only[0]) pvals[2][0] = r.card.defaults[0];
            n_given = 1;
        }
        const step: u32 = @intCast(if (given) p else p - (points - card_points));
        // A host-only entry's write is ignored by the device, so its `arg`
        // (the box's view) keeps the default.
        // A left-out one's is its default (a derived default's own value is
        // the device's).
        for (r.card.arg_of, vals, r.card.defaults, r.card.host_only, left_out) |k, v, def, ho, out| {
            args[k] = if (ho or out) def else v;
        }
        // §4.5.4 an assert read off an unknown is released here and held
        // at the other points (the draws above still run, so the other
        // points stay as they were).
        if (r.card.holds and sides.releases(p)) @memset(x, 0.0);
        // A transient: the points in time order, each accepted.
        const t = sides.timeOf(step, r.card.filters);
        _ = rand.float(f64);
        // The versioned device's fast body runs inside the box: its values
        // may move by fast-math's reassociation, bounded by `fast_ulps`;
        // outside, its strict body runs and every bit must match.
        const inside = if (r.card.box) |box| admitted(box, x, args) else false;
        if (fns[1] != null) counts[if (inside) 1 else 2] += 1;
        // A point where every side stops is drawn but not evaluated.
        if (std.mem.findScalar(u32, stops, @intCast(p)) != null) continue;
        // An earlier child compared it (only the ulp tallies are lost).
        if (p < start) {
            counts[0] += 1;
            continue;
        }
        if (probe) |pr| if (pr.point == p) {
            const s = @backingInt(pr.side);
            const rec: u32 = @intCast(p << 2 | s);
            _ = std.os.linux.write(fd, @ptrCast(&rec), 4);
            enter(cwds, s);
            _ = fns[s].?(pnames.ptr, pvals[s].ptr, n_given, x.ptr, n, t, step, outs[s].ptr, @intCast(len), says[s].ptr, say_cap, &say_lens[s]);
            return null;
        };
        for (fns, outs, pvals, 0..) |f, out, pv, s| {
            const run_fn = f orelse continue;
            const rec: u32 = @intCast(p << 2 | s);
            _ = std.os.linux.write(fd, @ptrCast(&rec), 4);
            enter(cwds, s);
            const side = side_names[s];
            const rc = run_fn(pnames.ptr, pv.ptr, n_given, x.ptr, n, t, step, out.ptr, @intCast(len), says[s].ptr, say_cap, &say_lens[s]);
            switch (rc) {
                0 => {},
                -5 => return try arena.print("point {d}: the {s} device's rejected step moved value {d}: {e} after stateCtl(.revert), {e} before the step", .{ p, side, @as(u32, @intFromFloat(out[0])), out[2], out[1] }),
                -6 => return try arena.print("point {d}: the {s} device's {s} {d} lane {d} is {e}, a central difference (h {e}) {e}", .{ p, side, if (out[0] < @as(f64, @floatFromInt(n))) "row" else "q row", @as(u32, @intFromFloat(out[0])) % n, @as(u32, @intFromFloat(out[1])), out[2], out[4], out[3] }),
                -10 => return try arena.print("point {d}: the {s} device's {s} {d} moves by {e} under a unit step of unknown {d}, outside deriv_reads, whose jac_const partial is {e}", .{ p, side, if (out[0] < @as(f64, @floatFromInt(n))) "row" else "q row", @as(u32, @intFromFloat(out[0])) % n, out[3], @as(u32, @intFromFloat(out[1])), out[2] }),
                -9 => return try arena.print("point {d}: the {s} device's limiters did not settle in 256 iterates (dyn.zig settle_max)", .{ p, side }),
                -8 => return try arena.print("point {d}: the {s} device's limit wrote unknown {d} as {e}, and {e} with the unknowns outside limit_reads poisoned", .{ p, side, @as(u32, @intFromFloat(out[0])), out[1], out[2] }),
                else => return try arena.print("the {s} device's entry returned {d} (card: {s})", .{ side, rc, try std.mem.join(arena, ",", @ptrCast(r.card.names)) }),
            }
        }
        // §11.9 the box promises no inf or NaN on the fast body's slice.
        if (fns[1] != null and inside) for (outs[1][0..rows_len], 0..) |b, i| {
            if (!std.math.isFinite(b)) return try arena.print("point {d}: versioned value {d} is {e} inside the box", .{ p, i, b });
        };
        for (fns[1..], outs[1..], 1..) |f, other, s| {
            if (f == null) continue;
            for (outs[0], other, 0..) |a, b, i| {
                if (ulps.sameBits(a, b)) continue;
                const part, const at = if (i < n) .{ "row", i } else if (i < n + n * n) .{ "d row", i - n } else if (i < 2 * n + n * n) .{ "q row", i - n - n * n } else if (i < rows_len) .{ "d q row", i - 2 * n - n * n } else ulps.extra(i - rows_len, n);
                if (s == 1 and inside) {
                    const apart = ulps.apart(a, b);
                    if (apart <= fast_ulps) {
                        const k: usize = if (part[0] == 'd') 4 else 3;
                        counts[k] = @max(counts[k], @as(u32, @intCast(apart)));
                        continue;
                    }
                    if (i < rows_len and @abs(a - b) <= fast_rel * ulps.rowScale(outs[0], n, i)) continue;
                }
                if (s == 2) return try arena.print("point {d}: {s} {d}: {e} with the host-only rows written, {e} with them at their defaults: the device honours a write to a row that is no card value (VAMS §3.4.5, VD 2.9)", .{ p, part, at, a, b });
                return try arena.print("point {d}: {s} {d}: strict {e}, versioned {e}{s}", .{ p, part, at, a, b, if (!inside) " (outside the box: the strict body ran)" else "" });
            }
        }
        // §9.4 the point's display records: bit for bit, save the
        // versioned rows' own bound. The first difference is kept and the
        // rows go on through every point, so a print never hides a wrong
        // Jacobian.
        // ponytail: a child that stops later loses it; the resumed child
        // finds it again only past the stop.
        if (say_why == null) sides: for (fns[1..], 1..) |f, s| {
            if (f == null) continue;
            const a = says[0][0..say_lens[0]];
            const b = says[s][0..say_lens[s]];
            if (a.len != b.len) {
                say_why = try arena.print("point {d}: the strict device recorded {d} display values, the {s} {d}", .{ p, a.len, side_names[s], b.len });
                break :sides;
            }
            markCells(r.ints, a, kinds);
            for (a, b, kinds[0..a.len], 0..) |va, vb, kind, i| {
                // An integer, a status code and the mask are held to their bits.
                const real = kind == .real or kind == .status_real;
                if (if (real) ulps.sameBits(va, vb) else @as(u64, @bitCast(va)) == @as(u64, @bitCast(vb))) continue;
                if (real and s == 1 and inside and ulps.apart(va, vb) <= fast_ulps) continue;
                const what = if (kind == .real or kind == .int) "display record" else "status (§9.7.3) record";
                say_why = if (real)
                    try arena.print("point {d}: {s} value {d}: strict {e}, {s} {e}", .{ p, what, i, va, side_names[s], vb })
                else
                    try arena.print("point {d}: {s} value {d}: strict {d}, {s} {d}", .{ p, what, i, @as(i64, @bitCast(va)), side_names[s], @as(i64, @bitCast(vb)) });
                break :sides;
            }
        };
        // P5b: the point's golden digest, from a primary child only (a
        // probe replays a point another child already hashed).
        if (probe == null) {
            const d = pointDigest(outs[0], says[0][0..say_lens[0]]);
            var rec: [9]u32 = undefined;
            rec[0] = digest_mark;
            for (rec[1..], 0..) |*word, k| word.* = std.mem.readInt(u32, d[4 * k ..][0..4], .little);
            _ = std.os.linux.write(fd, @ptrCast(&rec), @sizeOf(@TypeOf(rec)));
        }
        counts[0] += 1;
    }
    // A device versioned on a box no point reached proved nothing.
    if (fns[1] != null and counts[1] == 0) return "the versioned device's box admitted none of the points";
    return say_why;
}

/// Each side's own working directory (strict, versioned, twin), absolute.
const Cwds = [3][:0]const u8;

/// Makes side `s`'s directory the forked child's working directory, so a
/// §9.5 file the side opens by a relative path is its own. Null: stay.
fn enter(cwds: ?*const Cwds, s: usize) void {
    const c = cwds orelse return;
    assert(s < c.len);
    const rc = std.os.linux.chdir(c[s].ptr);
    // The directory was made before the child forked.
    assert(std.os.linux.errno(rc) == .SUCCESS);
}

/// §9.5 why the files the sides wrote differ, or null: every file under
/// the strict device's directory and the versioned device's and the
/// twin's, by its path relative to that directory, byte for byte, none
/// missing or extra.
fn filesDiffer(arena: Allocator, io: Io, cwds: *const Cwds, fns: Fns) !?[]const u8 {
    const strict = try filesUnder(arena, io, cwds[0]);
    for (fns[1..], 1..) |f, s| {
        if (f == null) continue;
        const name = side_names[s];
        const got = try filesUnder(arena, io, cwds[s]);
        for (strict.keys(), strict.values()) |path, bytes| {
            const b = got.get(path) orelse return try arena.print("the strict device wrote the file `{s}`, the {s} did not", .{ path, name });
            if (std.mem.eql(u8, bytes, b)) continue;
            const at = std.mem.indexOfDiff(u8, bytes, b).?;
            return try arena.print("file `{s}` byte {d}: strict {d} bytes, {s} {d} bytes", .{ path, at, bytes.len, name, b.len });
        }
        for (got.keys()) |path| if (!strict.contains(path))
            return try arena.print("the {s} device wrote the file `{s}`, the strict did not", .{ name, path });
    }
    return null;
}

/// Every regular file under `root`, by relative path, with its bytes.
fn filesUnder(arena: Allocator, io: Io, root: []const u8) !std.StringArrayHashMapUnmanaged([]const u8) {
    var out: std.StringArrayHashMapUnmanaged([]const u8) = .empty;
    var dir = try Io.Dir.cwd().openDir(io, root, .{ .iterate = true });
    defer dir.close(io);
    var walker = try dir.walk(arena);
    defer walker.deinit();
    while (try walker.next(io)) |e| {
        if (e.kind != .file) continue;
        const bytes = try dir.readFileAlloc(io, e.path, arena, .limited(1 << 26));
        try out.put(arena, try arena.dupe(u8, e.path), bytes);
    }
    return out;
}

/// Per §9.4 site of a device, one flag per value its records carry, set
/// where the value is an i64's bits.
fn siteInts(arena: Allocator, site: SiteFn) ![]const []const bool {
    var out: std.ArrayList([]const bool) = .empty;
    var len: usize = 0;
    var nargs: u32 = 0;
    var ints: ?[*]const bool = null;
    // One pass per site; a device has finitely many.
    while (site(@intCast(out.items.len), &len, &nargs, &ints) != null) {
        const flags = try arena.alloc(bool, nargs);
        if (ints) |p| @memcpy(flags, p[0..nargs]) else @memset(flags, false);
        try out.append(arena, flags);
    }
    return out.items;
}

/// What one cell of a side's records is (`dyn.zig`'s `run`): a value of
/// a §9.4 record or of the §9.7.3 status record, a real or an i64's bits,
/// or the status record's int mask.
const Cell = enum { real, int, status_real, status_int, mask };

/// Labels each cell of `say`, a device's records (sites per `ints`) and
/// its status record (`-1`, code, 4 arguments, mask); a site past the
/// table ends the walk (its cells stay real).
fn markCells(ints: []const []const bool, say: []const f64, kinds: []Cell) void {
    assert(kinds.len >= say.len);
    @memset(kinds[0..say.len], .real);
    var at: usize = 0;
    // Each pass moves past one whole record.
    while (at < say.len) {
        if (say[at] < 0) {
            if (at + 7 > say.len) return;
            const mask: u32 = @intFromFloat(say[at + 6]);
            kinds[at + 1] = .status_real;
            for (0..4) |j| kinds[at + 2 + j] = if (mask >> @intCast(j) & 1 != 0) .status_int else .status_real;
            kinds[at + 6] = .mask;
            at += 7;
            continue;
        }
        const site: usize = @intFromFloat(say[at]);
        if (site >= ints.len or at + 1 + ints[site].len > say.len) return;
        for (kinds[at + 1 ..][0..ints[site].len], ints[site]) |*k, int| k.* = if (int) .int else .real;
        at += 1 + ints[site].len;
    }
}

/// Whether every guard of `box` admits the point (`Float.Guard.admits`, the
/// check the device's entry makes): a probe reads `x`, an `arg` `args`.
fn admitted(box: []const @import("air").Float.Guard, x: []const f64, args: []const f64) bool {
    for (box) |g| if (!g.admits(switch (g.leaf) {
        .probe => x[g.index],
        .arg => args[g.index],
    })) return false;
    return true;
}

/// A value near `def` inside every `from` range, outside every `exclude`;
/// `def` when none is found.
fn drawIn(rand: std.Random, def: f64, ranges: []const @import("air").Device.Range) f64 {
    for (0..16) |_| {
        const x = def * (0.5 + rand.float(f64)) + (rand.float(f64) - 0.5) * 1e-3;
        if (admits(x, ranges)) return x;
    }
    return def;
}

fn admits(x: f64, ranges: []const @import("air").Device.Range) bool {
    for (ranges) |r| {
        if (r.strings) continue;
        const lo = r.lo orelse -std.math.inf(f64);
        const hi = r.hi orelse std.math.inf(f64);
        const in = (if (r.lo_closed) x >= lo else x > lo) and (if (r.hi_closed) x <= hi else x < hi);
        if (in == r.exclude) return false;
    }
    return true;
}

/// Every `.va`/`.vams` fixture path relative to the fixture root, sorted.
fn collect(arena: Allocator, io: Io) ![]const []const u8 {
    var dir = try Io.Dir.cwd().openDir(io, repo_env.fixtureRoot(), .{ .iterate = true });
    defer dir.close(io);
    var walker = try dir.walk(arena);
    defer walker.deinit();
    var list: std.ArrayList([]const u8) = .empty;
    while (try walker.next(io)) |entry| {
        if (entry.kind != .file) continue;
        const ext = std.fs.path.extension(entry.path);
        if (!std.mem.eql(u8, ext, ".va") and !std.mem.eql(u8, ext, ".vams")) continue;
        try list.append(arena, try arena.dupe(u8, entry.path));
    }
    std.mem.sort([]const u8, list.items, {}, struct {
        fn lt(_: void, a: []const u8, b: []const u8) bool {
            return std.mem.order(u8, a, b) == .lt;
        }
    }.lt);
    return list.items;
}

test "test-devices: every device holds to itself, its versioned twin and its host-only twin" {
    var result: anyerror!void = {};
    // Sema recurses with the tree.
    const t = try std.Thread.spawn(.{ .stack_size = 256 << 20 }, run, .{&result});
    t.join();
    try result;
}

test "§11.10 the bsource stack device (a written-element mask, no memset) computes Air.interp's values" {
    // Oracle: Air.interp over the same body, bit for bit, and the Jacobian
    // by hand: I(p, n) = V(p)V(n) + V(n), so dI/dV(p) = V(n), dI/dV(n) =
    // V(p) + 1. Row m holds only st[5] (read before any write), st[20] and
    // st[-1] (outside the array): exactly +0, so a read of an unwritten
    // element's storage shows whole there (red-checked: reading storage
    // without its mask bit fails here, not in the p row, where a garbage
    // 1e-103 rounds away).
    const Air = @import("air");
    const contract = @import("contract");
    const D = @import("scratch_device");
    const gpa = std.testing.allocator;
    var ip: @import("intern_pool") = try .init(gpa);
    defer ip.deinit(gpa);
    var e = try @import("codegen").examples.stack(gpa, &ip);
    defer e.deinit(gpa);
    const S = contract.RefFamily(f64, &std.simd.iota(u8, 3), .{});
    const Watch = struct {
        slots: [2]Air.Inst.Index,
        air: *const Air,
        last: [2]f64 = .{ std.math.nan(f64), std.math.nan(f64) },
        fn seen(ctx: *anyopaque, inst: Air.Inst.Index, v: Air.interp.Value) void {
            const w: *@This() = @ptrCast(@alignCast(ctx));
            const i = @backingInt(inst);
            if (w.air.instructions.items(.tag)[i] != .assign) return;
            const lhs = w.air.instructions.items(.data)[i].bin_op.lhs.toIndex();
            for (w.slots, &w.last) |slot, *l| if (lhs == slot) {
                l.* = v.real;
            };
        }
    };
    var prng: std.Random.DefaultPrng = .init(0x5c7a7c4);
    const rand = prng.random();
    var arena: std.heap.ArenaAllocator = .init(gpa);
    defer arena.deinit();
    const resist = e.device.contributions.items(.resist);
    for (0..points) |_| {
        _ = arena.reset(.retain_capacity);
        const x = [3]f64{ (rand.float(f64) - 0.5) * 8, (rand.float(f64) - 0.5) * 8, rand.float(f64) };
        var w: Watch = .{ .slots = .{ resist[0], resist[1] }, .air = &e.air };
        _ = try Air.interp.run(arena.allocator(), e.air, &ip, .{ .probes = &x, .loop_cap = 16, .observe = .{ .ctx = &w, .seen = Watch.seen } });
        const m: D.Model = .{};
        const inst: D.Instance = .{};
        const r = D.eval(S, &x, &m, &inst, .{});
        try std.testing.expectEqual(@as(u64, @bitCast(0.0 + w.last[0])), @as(u64, @bitCast(r[0].val())));
        try std.testing.expectEqual(@as(u64, @bitCast(0.0 - w.last[0])), @as(u64, @bitCast(r[1].val())));
        try std.testing.expectEqual(@as(u64, @bitCast(@as(f64, 0.0))), @as(u64, @bitCast(w.last[1])));
        try std.testing.expectEqual(@as(u64, @bitCast(0.0 + w.last[1])), @as(u64, @bitCast(r[2].val())));
        const jp = contract.denseRow(3, r[0]);
        try std.testing.expectEqual(x[1], jp[0]);
        try std.testing.expectEqual(x[0] + 1, jp[1]);
    }
}

test "sides.new: a versioned device whose text is the strict one's is not built again (F8)" {
    // Oracle: the two texts themselves. sequential_ifs_10000's shape has a
    // box (its one root is rated) but nothing to version, so the versioned
    // text was byte-identical and its library built every `if` twice
    // (33 s cold). A unit `exp` reaches is versioned: its text differs and
    // stays.
    const gpa = std.testing.allocator;
    var arena: std.heap.ArenaAllocator = .init(gpa);
    defer arena.deinit();
    const same = try sides.new(gpa, arena.allocator(), std.testing.io, "same.va",
        \\module m(p); inout p; electrical p; real x;
        \\  analog begin
        \\    x = 0.0;
        \\    if (V(p) > -1.0) x = x + sqrt(V(p) + 1.0);
        \\    if (V(p) > -2.0) x = x + sqrt(V(p) + 2.0);
        \\    $strobe("%g", x);
        \\    I(p) <+ V(p);
        \\  end
        \\endmodule
    , &.{}, .none);
    try std.testing.expect(same == .ok);
    try std.testing.expect(same.ok.card.box != null);
    try std.testing.expectEqual(@as(?[]const u8, null), same.ok.versioned);
    const differs = try sides.new(gpa, arena.allocator(), std.testing.io, "differs.va",
        \\module m(p, n); inout p, n; electrical p, n;
        \\  analog I(p, n) <+ exp(V(p, n));
        \\endmodule
    , &.{}, .none);
    try std.testing.expect(differs == .ok);
    try std.testing.expect(!std.mem.eql(u8, differs.ok.text, differs.ok.versioned.?));
}

test "compare: a display difference only the versioned device makes is named, and a host-only write that moves a value fails by the relation" {
    // Oracle: the sides by construction. Strict records 1 and versioned 2
    // outside the box: the versioned side differs. Then a twin whose rows
    // differ from the strict device's: the relation's message.
    const Fake = struct {
        fn side(comptime v: f64, comptime row: f64) RunFn {
            return struct {
                fn f(_: [*]const [*:0]const u8, _: [*]const f64, _: u32, _: [*]const f64, _: u32, _: f64, _: u32, out: [*]f64, len: u32, say: [*]f64, _: u32, say_len: *u32) callconv(.c) i32 {
                    @memset(out[0..len], 0);
                    out[0] = row;
                    say[0] = v;
                    say_len.* = 1;
                    return 0;
                }
            }.f;
        }
    };
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    const box = [_]@import("air").Float.Guard{.{ .iv = .{ .lo = 100, .hi = 200 }, .index = 0, .leaf = .probe }};
    const r: Ready = .{ .rel = "fake.va", .text = "", .ver = "", .card = .{ .names = &.{}, .defaults = &.{}, .ranges = &.{}, .n_u = 1, .box = &box } };
    var counts: Counts = @splat(0);
    const why = try compare(arena.allocator(), r, .{ Fake.side(1, 0), Fake.side(2, 0), null }, null, -1, &counts, &.{}, 0, null);
    try std.testing.expectStringStartsWith(why.?, "point 0: display record value 0: strict 1e0, versioned 2e0");
    const plain: Ready = .{ .rel = "fake.va", .text = "", .ver = null, .card = .{ .names = &.{}, .defaults = &.{}, .ranges = &.{}, .n_u = 1 } };
    const twin = try compare(arena.allocator(), plain, .{ Fake.side(1, 0), null, Fake.side(1, 1) }, null, -1, &counts, &.{}, 0, null);
    try std.testing.expectStringStartsWith(twin.?, "point 0: row 0: 0e0 with the host-only rows written, 1e0 with them at their defaults");
    const same = try compare(arena.allocator(), plain, .{ Fake.side(1, 0), null, Fake.side(1, 0) }, null, -1, &counts, &.{}, 0, null);
    try std.testing.expectEqual(@as(?[]const u8, null), same);
}

test "picked: a `|`-separated filter picks a path holding any of its parts" {
    try std.testing.expect(sides.picked("ch04/abs.va", ""));
    try std.testing.expect(sides.picked("ch04/abs.va", "cosh|abs"));
    try std.testing.expect(!sides.picked("ch04/abs.va", "cosh|fmod"));
    try std.testing.expect(!sides.picked("ch04/abs.va", "|"));
}

test "markCells: an integer record value and a status record's cells are labelled" {
    // Oracle: by hand. Site 0 carries a real then an integer, site 1 nothing.
    const n: i64 = 4702394921427289928;
    const sites = [_][]const bool{ &.{ false, true }, &.{} };
    const say = [_]f64{ 0, 0.5, @bitCast(n), 1, 0, 0.5, @bitCast(@as(i64, 7)) };
    var kinds: [say.len]Cell = undefined;
    markCells(&sites, &say, &kinds);
    try std.testing.expectEqualSlices(Cell, &.{ .real, .real, .int, .real, .real, .real, .int }, &kinds);
    // A status record after them: its second argument an integer.
    const both = say ++ [_]f64{ -1, 0x0100_0001, 0.5, @bitCast(n), 0, 0, 2 };
    var all: [both.len]Cell = undefined;
    markCells(&sites, &both, &all);
    try std.testing.expectEqualSlices(Cell, &.{ .real, .status_real, .status_real, .status_int, .status_real, .status_real, .mask }, all[say.len..]);
}
