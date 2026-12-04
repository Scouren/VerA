//! The differential oracle of codegen's Zig backend (docs/rewrite/codegen.md):
//! every `.va`/`.vams` fixture under the fixture root in, one line per
//! fixture whose old and new devices disagree out, and a failure unless
//! each disagreeing fixture is named in `codegen.xfail` (and each named one
//! still disagrees). Per fixture:
//! - a fixture `lower.xfail` names is diff-lower's business: skipped, counted;
//! - the OLD device: `vera.analyze` + `Result.generate`, every unit strict;
//!   the NEW device: Sema's `Air` + `Air.Device`, `Air.Float` over
//!   `codegen.floatRoots`, `codegen.generate` strict, and again versioned
//!   (§11.9) when a root is `.optimized`: the VERSIONED device, held to the
//!   old one bit for bit outside its box, within `fast_ulps` or `fast_rel` inside it,
//!   every value finite there (the box's promise), and red when no point
//!   lands inside; the most ulps a fixture's fast body moved a value and a
//!   lane is printed per fixture that moved; a side that refuses the source is
//!   skipped and counted; codegen failing on the new side is a disagreement;
//! - both devices are built by `link` (ReleaseFast, LLVM), each side's
//!   devices of a batch to one library, under `codegen/dyn.zig` (which holds
//!   every device to `contract.validate`), loaded, and evaluated in a forked
//!   child at `points` seeded points (every unknown in [-2, 2], every fourth
//!   point in [-40, 40], past the versioned units' default box; every
//!   unknown 0 at a device's `sides.releases` points when it calls §4.5.4
//!   `idt` with an assert, so the assert is held and released; every real
//!   parameter near its default inside its ranges; a time in [0, 1 ms],
//!   at uneven steps when the device calls a §4.5.11/§4.5.12 filter,
//!   `sides.timeOf`; the last `card_points` of them a second transient on a
//!   fresh instance whose host gives no parameter):
//!   the residual rows, their Jacobian (with `jac_const`), the reactive rows
//!   and theirs, bit for bit (NaN as NaN), save the named libm and fast-math
//!   ulp bounds below; after the accept, the §9.17.2 breakpoints and step
//!   bound, and the §4.6.3/§4.6.4 AC phasors and noise PSDs per branch;
//!   each device against itself (dyn.zig): every 7th step is first
//!   rejected and its rows must come back bit for bit after
//!   `stateCtl(.revert)`, and every lane must match a central difference
//!   (§9.17.3: at the limiters' fixed point); the §4.5.15 `limit` (from
//!   the point to a quarter of it), its verdict, `seed` and `limit_writes`;
//!   the §9.4 display records `say` writes at each
//!   accepted point and the `say_sites` formats, exactly (the old device
//!   built `.record`); each side runs in its own empty working directory
//!   (`zig-out/codegen-work/b<k>/w<j>/{o,n,v}`), and the §9.5 files it
//!   wrote there must be the old side's, path for path, byte for byte;
//!   where a side stops the process (§4.2.4's zero divisor), every side
//!   must stop there by the same signal, and the run goes on past the
//!   point;
//! - the bsource stack (`codegen.examples.stack`) against `Air.interp`, and
//!   the contract's hosts (`tests/host`) on the new devices of their
//!   fixtures (build/rewrite.zig's `codegenHosts`).
//! `-Dcodegen-filter=<a|b|...>` runs only the fixtures whose path holds one of them;
//! `-Dcodegen-keep` keeps the devices (`zig-out/codegen-work/b<k>/{o,n}<j>.zig`).
//! A batch's verdict is memoized (`comp/memo.zig`, `zig-out/codegen-memo/`):
//! keyed on its fixtures' devices, cards and rulings (`batchKey`), this
//! harness's own bytes, the spawned Zig, every file under the libraries'
//! module directories, the child's build settings, the CPU and the fixture
//! tree's pin (`baseKey`), a hit replays what the batch's builds and
//! comparisons found; the lists and the rulings' verdicts are applied after
//! it either way (`Verdict.apply`). An unfiltered run keeps only the
//! entries it used; `-Dcodegen-memo=false` bypasses the memo.
//! A difference the LRM settles for the new side is a line of
//! `codegen.rulings` (`settle.Rulings`), which names the display records it
//! is about and nothing else (`Ruled`): every other record, row, Jacobian,
//! charge and file of the fixture is still held to the old side's at every
//! point, and a ruled difference that does not occur fails the run.
//! No LRM clause: this checks VerA's rewrite against VerA.
//!
//! Contents: tests only.

const std = @import("std");
const Io = std.Io;
const Allocator = std.mem.Allocator;
const assert = std.debug.assert;
const link = @import("link");
const DynLib = @import("dynlib").DynLib;
const options = @import("rewrite_options");
const repo_env = @import("repo_env");
const sides = @import("codegen/sides.zig");
const ulps = @import("codegen/ulps.zig");
const settle = @import("settle.zig");
const memo = @import("comp/memo.zig");
const builtin = @import("builtin");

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
comptime {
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

/// What a child counted: points compared, values within the libm bound,
/// points inside a versioned unit's box, points outside it, the most
/// ulps a value inside moved (a row or charge, then a derivative lane), and
/// a bit per `Ruled.values` row seen.
const Counts = [counts_len]u32;
const counts_len = 7;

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

/// The std_kernels transcendentals whose value is Gompute's where the old
/// text ran gm's (diff-kernels: log10 1 ulp apart; the inverse hyperbolics
/// and atan2 compose them). A family method (`.exp()`, `.cosh()`) is the
/// host's on both sides.
const libm_kernels = [_][]const u8{ "M.zLog10", "M.zAsinh", "M.zAcosh", "M.zAtanh", "M.zAtan2" };

/// How far apart a value reached through one of `libm_kernels` may be:
/// diff-lower's bound (a few ulps per operation, grown by the arithmetic
/// after them); a codegen bug is far past it.
const libm_ulps: u64 = 1 << 10;

const Tally = struct {
    fixtures: u32 = 0,
    lower_listed: u32 = 0,
    old_refused: u32 = 0,
    new_refused: u32 = 0,
    compared: u32 = 0,
    points: u64 = 0,
    values_libm: u64 = 0,
    inside: u64 = 0,
    outside: u64 = 0,
    fast_ulps: u32 = 0,
    /// Per fixture with a versioned device: its most ulps, values then lanes.
    ulps: std.ArrayList(Ulps) = .empty,
    /// Points where every side stopped alike (`compareIsolated`).
    stops: u32 = 0,
    agreed: u32 = 0,
    xfailed: u32 = 0,
    failed: u32 = 0,
    old_bytes: u64 = 0,
    new_bytes: u64 = 0,
    old_ns: u64 = 0,
    new_ns: u64 = 0,
    optimized: u32 = 0,
    roots: u32 = 0,
    /// R2, research/builds.md: `options.codegen_cache`'s hits and misses
    /// (`cacheEntries`), one per side per batch; both 0 when it is unset.
    cache_hits: u32 = 0,
    cache_misses: u32 = 0,
    /// R3, research/builds.md: every library build this run timed, oldest
    /// first; the summary names the slowest five.
    slow: std.ArrayList(Slow) = .empty,
};

/// One side's library build, for `Tally.slow`'s slowest five: the biggest
/// device still in it when it was built, named so a human need not reach
/// for `ps` to find it (R3, research/builds.md).
const Slow = struct { rel: []const u8, bytes: usize, ms: u64 };

/// One versioned fixture's measured fast-math bound.
const Ulps = struct { rel: []const u8, value: u32, lane: u32 };

/// A fixture both sides wrote a device for.
const Ready = struct { rel: []const u8, old: []const u8, new: []const u8, ver: ?[]const u8, card: sides.Card, ruled: ?Ruled = null };

/// What a `codegen.rulings` line's expected result settles, its parts joined
/// by `; `: `drops sites <i> <j> ...`, §9.4 sites only the old device has
/// (ascending old indices, none of which it may run), and `value <i>: old
/// <x>, new <y>`, the display record value `i` wherever it is `x` on the old
/// side and `y` on the new, bit for bit.
const Ruled = struct {
    /// The clauses the fixture cites.
    cited: []const []const u8,
    drops_text: []const u8 = "",
    drops: []const u32 = &.{},
    /// Per old site, the values its records carry (`runBatch` reads it off
    /// the device), when `drops` is not empty.
    nargs: []u32 = &.{},
    values: []const Value = &.{},

    const Value = struct { at: u32, old: f64, new: f64, text: []const u8 };

    fn parse(arena: Allocator, expected: []const u8, cited: []const []const u8) !Ruled {
        var r: Ruled = .{ .cited = cited };
        var values: std.ArrayList(Value) = .empty;
        var parts = std.mem.splitSequence(u8, expected, "; ");
        while (parts.next()) |part| {
            if (std.mem.cutPrefix(u8, part, "drops sites ")) |rest| {
                if (r.drops.len != 0) return error.RulingDropsSitesTwice;
                var drops: std.ArrayList(u32) = .empty;
                var it = std.mem.splitScalar(u8, rest, ' ');
                while (it.next()) |x| {
                    const site = try std.fmt.parseInt(u32, x, 10);
                    if (drops.last()) |before| if (before >= site) return error.RulingDropsOutOfOrder;
                    try drops.append(arena, site);
                }
                r.drops = drops.items;
                r.drops_text = part;
                continue;
            }
            const rest = std.mem.cutPrefix(u8, part, "value ") orelse return error.RulingNamesNoRecord;
            const at, const pair = std.mem.cutScalar(u8, rest, ':') orelse return error.RulingNamesNoRecord;
            const both = std.mem.cutPrefix(u8, pair, " old ") orelse return error.RulingNamesNoRecord;
            const x, const y = std.mem.cut(u8, both, ", new ") orelse return error.RulingNamesNoRecord;
            const v: Value = .{ .at = try std.fmt.parseInt(u32, at, 10), .old = try std.fmt.parseFloat(f64, x), .new = try std.fmt.parseFloat(f64, y), .text = part };
            if (ulps.sameBits(v.old, v.new)) return error.RulingOfNoDifference;
            try values.append(arena, v);
        }
        if (values.items.len > 32) return error.RulingOfTooManyValues; // `Counts` holds a bit each
        r.values = values.items;
        return r;
    }

    /// The bit of the `values` row that settles value `i`, `a` on the old
    /// side and `b` on the other, or null.
    fn settles(r: *const Ruled, i: usize, a: f64, b: f64) ?u32 {
        assert(r.values.len <= 32);
        for (r.values, 0..) |v, k| {
            if (v.at == i and ulps.sameBits(v.old, a) and ulps.sameBits(v.new, b)) return @as(u32, 1) << @intCast(k);
        }
        return null;
    }

    /// Rewrites the old records `say` to the sites the new device has;
    /// returns a dropped site the old device ran, or null.
    fn renumber(r: *const Ruled, say: []f64) ?u32 {
        if (r.drops.len == 0) return null;
        assert(r.drops[r.drops.len - 1] < r.nargs.len);
        var at: usize = 0;
        while (at < say.len) {
            const site: u32 = @intFromFloat(say[at]);
            var below: u32 = 0;
            for (r.drops) |d| {
                if (d == site) return site;
                below += @intFromBool(d < site);
            }
            say[at] = @floatFromInt(site - below);
            at += 1 + r.nargs[site];
        }
        assert(at == say.len); // whole records
        return null;
    }

    /// The parts that occurred, as the line spells them: the old device has
    /// the dropped sites (`sitesDiffer`) and `seen` the values.
    fn got(r: *const Ruled, arena: Allocator, seen: u32) ![]const u8 {
        var parts: std.ArrayList([]const u8) = .empty;
        if (r.drops.len != 0) try parts.append(arena, r.drops_text);
        for (r.values, 0..) |v, k| if (seen >> @intCast(k) & 1 != 0) try parts.append(arena, v.text);
        return std.mem.join(arena, "; ", parts.items);
    }
};

/// Past `link.split_min_bytes`, where LLVM's cost is close to linear in a
/// device's bytes (R3, research/builds.md): one of these pays as much
/// build time as dozens of ordinary fixtures and must not hold them
/// hostage in the same batch.
fn isGiant(r: Ready) bool {
    return r.old.len >= link.split_min_bytes or r.new.len >= link.split_min_bytes;
}

/// The C entry `dyn.zig` exports per device.
const RunFn = *const fn ([*]const [*:0]const u8, [*]const f64, u32, [*]const f64, u32, f64, u32, [*]f64, u32, [*]f64, u32, *u32) callconv(.c) i32;

/// `dyn.zig`'s `cg_<decl>_site`: a §9.4 site's format and value count.
const SiteFn = *const fn (u32, *usize, *u32) callconv(.c) ?[*]const u8;

/// The f64s of display records one point may write.
const say_cap = 1 << 14;

/// A probe: evaluate the points from `start` to `point`, then only `side`.
const Probe = struct { point: u32, side: u2 };

/// What a forked child ended with: its counts and why, or the last record
/// before a signal stopped it.
const ChildRun = union(enum) {
    done: struct { counts: Counts, why: ?[]const u8 },
    stopped: struct { rec: u32, status: u32 },
};

/// What one batch's builds and comparisons found: all a memo entry holds
/// (`encode`). The counters `compareIsolated` adds, and per fixture in
/// group order its difference, the ruling text it gave (`Ruled.got`, held
/// to `codegen.rulings` only in `apply`) and its fast-math ulps.
const Verdict = struct {
    points: u64 = 0,
    values_libm: u64 = 0,
    inside: u64 = 0,
    outside: u64 = 0,
    fast_ulps: u32 = 0,
    stops: u32 = 0,
    fixtures: []Fixture,

    const Fixture = struct { why: ?[]const u8 = null, got: ?[]const u8 = null, ulps: ?[2]u32 = null };

    fn init(arena: Allocator, n: usize) !Verdict {
        const f = try arena.alloc(Fixture, n);
        @memset(f, .{});
        return .{ .fixtures = f };
    }

    /// `v` as a memo value, its texts with `paths` as tokens, or null when
    /// a text says what the machine did (`memo.storable`) or holds a token.
    fn encode(v: Verdict, arena: Allocator, paths: []const []const u8) !?[]const u8 {
        var out: std.ArrayList(u8) = .empty;
        for ([_]u64{ v.points, v.values_libm, v.inside, v.outside, v.fast_ulps, v.stops, v.fixtures.len }) |x| try out.appendSlice(arena, std.mem.asBytes(&x));
        for (v.fixtures) |f| {
            const flags: u8 = @as(u8, @intFromBool(f.why != null)) | @as(u8, @intFromBool(f.got != null)) << 1 | @as(u8, @intFromBool(f.ulps != null)) << 2;
            try out.append(arena, flags);
            for ([2]?[]const u8{ f.why, f.got }) |text| if (text) |t| {
                if (!memo.storable(0, &.{t}) or std.mem.eql(u8, t, oom_why)) return null;
                try memo.putText(arena, &out, (try memo.encodeText(arena, t, paths)) orelse return null);
            };
            if (f.ulps) |u| try out.appendSlice(arena, std.mem.asBytes(&u));
        }
        return out.items;
    }

    /// `encode`'s inverse for a batch of `n` fixtures, or null when `bytes`
    /// is not one (a miss).
    fn decode(arena: Allocator, bytes: []const u8, paths: []const []const u8, n: usize) !?Verdict {
        var head: [7]u64 = undefined;
        if (bytes.len < @sizeOf(@TypeOf(head))) return null;
        @memcpy(std.mem.asBytes(&head), bytes[0..@sizeOf(@TypeOf(head))]);
        if (head[6] != n or head[4] > std.math.maxInt(u32) or head[5] > std.math.maxInt(u32)) return null;
        var v: Verdict = try .init(arena, n);
        v.points, v.values_libm, v.inside, v.outside = head[0..4].*;
        v.fast_ulps = @intCast(head[4]);
        v.stops = @intCast(head[5]);
        var at: usize = @sizeOf(@TypeOf(head));
        for (v.fixtures) |*f| {
            if (at == bytes.len) return null;
            const flags = bytes[at];
            at += 1;
            if (flags >> 3 != 0) return null;
            if (flags & 1 != 0) f.why = try memo.decodeText(arena, memo.takeText(bytes, &at) orelse return null, paths);
            if (flags & 2 != 0) f.got = try memo.decodeText(arena, memo.takeText(bytes, &at) orelse return null, paths);
            if (flags & 4 != 0) {
                if (bytes.len - at < 8) return null;
                var u: [2]u32 = undefined;
                @memcpy(std.mem.asBytes(&u), bytes[at..][0..8]);
                f.ulps = u;
                at += 8;
            }
        }
        if (at != bytes.len) return null;
        return v;
    }

    /// Adds `v` to the run: its counters to `tally`, each difference to
    /// `whys`, and each ruling text held to `codegen.rulings` now, so a
    /// replayed batch meets today's rulings.
    fn apply(v: Verdict, arena: Allocator, group: []const Ready, rulings: *settle.Rulings, tally: *Tally, whys: *std.StringArrayHashMapUnmanaged([]const u8)) !void {
        assert(v.fixtures.len == group.len);
        tally.points += v.points;
        tally.values_libm += v.values_libm;
        tally.inside += v.inside;
        tally.outside += v.outside;
        tally.fast_ulps = @max(tally.fast_ulps, v.fast_ulps);
        tally.stops += v.stops;
        for (group, v.fixtures) |r, f| {
            if (f.ulps) |u| try tally.ulps.append(arena, .{ .rel = r.rel, .value = u[0], .lane = u[1] });
            const why = f.why orelse if (f.got) |g| try rulings.settle(arena, r.rel, r.ruled.?.cited, g) else null;
            if (why) |w| try whys.put(arena, r.rel, w);
        }
    }
};

/// A forked comparison that ran out of memory: the machine's, never stored.
const oom_why = "the oracle ran out of memory";

/// How the `zig` child builds each side's library: part of every memo key.
const Child = struct { kind: link.File.Kind, optimize: std.lang.Optimize, backend: link.Backend, split: link.Split };
const child_build: Child = .{ .kind = .so, .optimize = .fast, .backend = .llvm, .split = .whole };

/// diff-codegen's batch memo and the key part every batch shares
/// (`baseKey`); a memo with no directory is off.
const BatchMemo = struct { m: memo.Memo, base: memo.Digest };

/// Bytes the batch memo may hold; `keepOnly` keeps it to one run's entries.
const memo_budget: u64 = 1 << 30;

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
    const xfail = try readList(arena, io, "tests/differential/codegen.xfail");
    const lower_listed = try readList(arena, io, "tests/differential/lower.xfail");
    const filter = options.codegen_filter;
    var rulings = try settle.Rulings.read(arena, io, repo_env.repoRoot(), "codegen");
    // A ruling on a fixture the filter leaves out is not stale.
    var nth = rulings.map.count();
    while (nth > 0) {
        nth -= 1;
        if (!sides.picked(rulings.map.keys()[nth], filter)) rulings.map.orderedRemoveAt(nth);
    }

    var tally: Tally = .{};
    var whys: std.StringArrayHashMapUnmanaged([]const u8) = .empty;
    var ready: std.ArrayList(Ready) = .empty;
    const include = try std.fs.path.join(arena, &.{ repo_env.fixtureRoot(), "include" });
    for (try collect(arena, io)) |rel| {
        if (!sides.picked(rel, filter)) continue;
        tally.fixtures += 1;
        if (lower_listed.contains(rel)) {
            tally.lower_listed += 1;
            continue;
        }
        const path = try std.fs.path.join(arena, &.{ repo_env.fixtureRoot(), rel });
        const dirs = [_][]const u8{ std.fs.path.dirname(path).?, include };
        const source = try Io.Dir.cwd().readFileAlloc(io, path, arena, .limited(1 << 26));
        const old = (try sides.old(gpa, arena, path, source, &dirs)) orelse {
            tally.old_refused += 1;
            continue;
        };
        switch (try sides.new(gpa, arena, io, path, source, &dirs)) {
            .refused => tally.new_refused += 1,
            .fail => |why| try whys.put(arena, rel, try arena.print("codegen: {s}", .{why})), // `sides.new` copies `Failure.msg`
            .ok => |n| if (deepest(n.text) > indent_cap) {
                try whys.put(arena, rel, try arena.print("codegen: a line indented {d} spaces, past DV2's cap of {d}", .{ deepest(n.text), indent_cap }));
            } else {
                tally.optimized += n.optimized;
                tally.roots += n.roots;
                const ruled: ?Ruled = if (rulings.get(rel)) |r| try .parse(arena, r.expected, try citedBy(arena, source)) else null;
                try ready.append(arena, .{ .rel = rel, .old = old, .new = n.text, .ver = n.versioned, .card = n.card, .ruled = ruled });
            },
        }
    }

    const work = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "zig-out", "codegen-work" });
    const roots: Roots = .{
        .contract = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "lib", "contract.zig" }),
        .kernels = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "lib", "std", "kernels.zig" }),
        .dyn = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "tests", "differential", "codegen", "dyn.zig" }),
    };
    var bm = try openBatchMemo(arena, io, roots);
    var used: std.ArrayList(memo.Digest) = .empty;
    var slots: [jobs]link.Server = undefined;
    // Two exclusive one-slot queues over the same slots (R8,
    // research/builds.md): `runBatch` threads one side per queue instead of
    // one shared `Queue`, since `Queue.run`'s `started`/`waited` counters
    // are local to one call and two concurrent calls sharing one `Queue`
    // would race on the same `Server`.
    var qs = [2]link.Queue{ .init(slots[0..1]), .init(slots[1..2]) };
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
        tally.compared += @intCast(group.len);
        for (group) |r| {
            tally.old_bytes += r.old.len;
            tally.new_bytes += r.new.len;
        }
        // Every batch goes through the memo: a hit skips its builds and
        // comparisons, and both ways the verdict meets the lists below.
        const key = batchKey(bm.base, group);
        try used.append(arena, key);
        const dir = try arena.print("{s}/b{d}", .{ work, batch });
        const paths = [_][]const u8{ dir, repo_env.repoRoot() };
        const v = if (bm.m.get(arena, io, key)) |bytes| try Verdict.decode(arena, bytes, &paths, group.len) else null;
        const verdict = v orelse fresh: {
            var fresh: Verdict = try .init(arena, group.len);
            try runBatch(gpa, arena, io, &qs, dir, roots, group, &tally, &fresh);
            if (try fresh.encode(arena, &paths)) |bytes| bm.m.put(arena, io, key, bytes) else _ = bm.m.refused.fetchAdd(1, .monotonic);
            break :fresh fresh;
        };
        try verdict.apply(arena, group, &rulings, &tally, &whys);
    }
    if (filter.len == 0) bm.m.keepOnly(arena, io, used.items);
    if (!options.codegen_keep) Io.Dir.cwd().deleteTree(io, work) catch {};

    var out: Io.Writer.Allocating = .init(gpa);
    defer out.deinit();
    for (whys.keys(), whys.values()) |rel, why| {
        if (xfail.contains(rel)) {
            tally.xfailed += 1;
            if (options.codegen_why) try out.writer.print("LISTED {s} {s}\n", .{ rel, why });
        } else {
            tally.failed += 1;
            try out.writer.print("FAIL {s} {s}\n", .{ rel, why });
        }
    }
    var it = xfail.iterator();
    while (it.next()) |e| {
        const rel = e.key_ptr.*;
        if (!sides.picked(rel, filter)) continue;
        if (whys.contains(rel)) continue;
        tally.failed += 1;
        const agreed = for (ready.items) |r| {
            if (std.mem.eql(u8, r.rel, rel)) break true;
        } else false;
        try out.writer.print("{s} {s}: {s}\n", .{ if (agreed) "XPASS" else "STALE", rel, if (agreed) "agrees now; delete its codegen.xfail line" else "codegen.xfail names a fixture that was not compared" });
    }
    tally.failed += try rulings.finish(&out.writer);
    tally.agreed = tally.compared - countCompared(&whys, ready.items);
    // The measured fast-math bound per versioned fixture that moved.
    for (tally.ulps.items) |u| if (u.value != 0 or u.lane != 0) try out.writer.print("ulps {d} values, {d} lanes: {s}\n", .{ u.value, u.lane, u.rel });
    // The five slowest library builds, named so a giant (R3, research/builds.md) shows here, not just under `ps`.
    std.mem.sort(Slow, tally.slow.items, {}, struct {
        fn lessThan(_: void, a: Slow, b: Slow) bool {
            return a.ms > b.ms;
        }
    }.lessThan);
    for (tally.slow.items[0..@min(5, tally.slow.items.len)]) |s| try out.writer.print("slow {d} ms, {d} B: {s}\n", .{ s.ms, s.bytes, s.rel });
    std.debug.print("{s}diff-codegen: {d} fixtures ({d} named in lower.xfail, {d} the old side refused, {d} the new side refused), {d} built and compared at {d} points ({d} evaluations bit for bit, {d} values within the libm ulp bound), {d} agree ({d} by a ruling), {d} in codegen.xfail, {d} failures; device text old {d} B, new {d} B (median per device old {d} B, new {d} B); build old {d} ms, new {d} ms; roots .optimized {d}/{d}; versioned units: {d} points inside the box (at most {d} ulps apart), {d} outside (bit for bit); {d} points where every side stopped alike; library cache {d} hit, {d} miss; batch memo {d} hit, {d} miss, {d} not stored\n", .{
        out.written(),      tally.fixtures,             tally.lower_listed,                   tally.old_refused,                    tally.new_refused,                 tally.compared,                    points,          tally.points, tally.values_libm, tally.agreed,    rulings.used.count(), tally.xfailed, tally.failed,
        tally.old_bytes,    tally.new_bytes,            try median(arena, ready.items, .old), try median(arena, ready.items, .new), tally.old_ns / std.time.ns_per_ms, tally.new_ns / std.time.ns_per_ms, tally.optimized, tally.roots,  tally.inside,      tally.fast_ulps, tally.outside,        tally.stops,   tally.cache_hits,
        tally.cache_misses, bm.m.hits.load(.monotonic), bm.m.misses.load(.monotonic),         bm.m.refused.load(.monotonic),
    });
    if (tally.failed != 0) return error.DiffCodegenFailed;
}

/// The library modules' roots every batch's `zig` child imports, besides
/// the devices and Gompute (`options.gompute_math`).
const Roots = struct { contract: []const u8, kernels: []const u8, dyn: []const u8 };

/// Opens `zig-out/codegen-memo` (one per checkout, so `keepOnly` prunes
/// only this checkout's runs) and reads the key part every batch shares,
/// unless `-Dcodegen-memo=false` bypasses it.
fn openBatchMemo(arena: Allocator, io: Io, roots: Roots) !BatchMemo {
    var bm: BatchMemo = .{ .m = .{ .dir = null, .budget = memo_budget }, .base = @splat(0) };
    if (!options.codegen_memo) return bm;
    const env = try arena.create(std.process.Environ.Map);
    env.* = try std.testing.environ.createMap(arena);
    var zh: memo.Hasher = .init(.{});
    try memo.hashZig(&zh, arena, io, env);
    const fixture_root = repo_env.fixtureRoot();
    // A device may read a data file under the fixture tree at run time.
    const pin = (try memo.conformancePin(arena, io, env, std.fs.path.dirname(fixture_root).?, std.fs.path.basename(fixture_root))) orelse {
        std.debug.print("diff-codegen batch memo: off: {s} is not a git checkout\n", .{fixture_root});
        return bm;
    };
    // A Zig module imports nothing outside its root's directory: these
    // trees hold every file the child reads besides the devices and Zig's own.
    const dirs = [_][]const u8{ std.fs.path.dirname(roots.contract).?, std.fs.path.dirname(roots.kernels).?, std.fs.path.dirname(roots.dyn).?, std.fs.path.dirname(options.gompute_math).? };
    bm.base = try baseKey(arena, io, env, "/proc/self/exe", zh.finalResult(), &dirs, child_build, pin);
    bm.m.dir = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "zig-out", "codegen-memo" });
    return bm;
}

/// The key part every batch shares: this harness's bytes (`exe`: the
/// oracle, its constants and how it reads the lists), the spawned Zig
/// (`zig_id`), every file under each of `dirs`, the child's build
/// settings, the CPU the libraries are built for, and the fixture tree's
/// pin. Absolute paths never enter it.
fn baseKey(arena: Allocator, io: Io, env: *const std.process.Environ.Map, exe: []const u8, zig_id: memo.Digest, dirs: []const []const u8, build: Child, pin: []const u8) !memo.Digest {
    var h: memo.Hasher = .init(.{});
    h.update("diff-codegen batch 1\x00");
    try memo.hashExe(&h, arena, io, env, exe);
    h.update(&zig_id);
    for (dirs) |d| try memo.hashPaths(&h, arena, io, d, &.{"."});
    hashDeep(&h, build);
    h.update(builtin.cpu.model.name);
    h.update(std.mem.asBytes(&builtin.cpu.features.ints));
    h.update(pin);
    return h.finalResult();
}

/// `base` and every byte of `group` that reaches its builds or its
/// comparisons: each fixture's name, device texts, card and ruling.
fn batchKey(base: memo.Digest, group: []const Ready) memo.Digest {
    var h: memo.Hasher = .init(.{});
    h.update(&base);
    hashDeep(&h, group);
    return h.finalResult();
}

/// Feeds `h` `x` by value, field by field, never its padding or its pointers.
fn hashDeep(h: *memo.Hasher, x: anytype) void {
    const T = @TypeOf(x);
    switch (@typeInfo(T)) {
        .bool, .int, .float, .@"enum" => h.update(std.mem.asBytes(&x)),
        .optional => if (x) |y| {
            h.update("\x01");
            hashDeep(h, y);
        } else h.update("\x00"),
        .pointer => |p| {
            comptime assert(p.size == .slice);
            h.update(std.mem.asBytes(&@as(u64, x.len)));
            if (p.child == u8) h.update(x) else for (x) |e| hashDeep(h, e);
        },
        .@"struct" => |s| inline for (s.field_names) |name| hashDeep(h, @field(x, name)),
        else => @compileError("hashDeep: " ++ @typeName(T)),
    }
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

/// The median text size of one side's devices.
fn median(arena: Allocator, ready: []const Ready, comptime side: enum { old, new }) !usize {
    if (ready.len == 0) return 0;
    const sizes = try arena.alloc(usize, ready.len);
    for (sizes, ready) |*s, r| s.* = @field(r, @tagName(side)).len;
    std.mem.sort(usize, sizes, {}, std.sort.asc(usize));
    return sizes[sizes.len / 2];
}

/// How many of `whys` are fixtures that were built and compared.
fn countCompared(whys: *const std.StringArrayHashMapUnmanaged([]const u8), ready: []const Ready) u32 {
    var n: u32 = 0;
    for (ready) |r| n += @intFromBool(whys.contains(r.rel));
    return n;
}

/// How many digest directories `cache_dir`'s `o/` holds, or 0 when there is
/// no cache (`cache_dir` null) or it cannot be read. `link.File.flush`
/// returns `Artifact.ok` alike on a hit (a copy, nothing built) and a miss
/// (a build, then stored); this count's change around one `flush` call is
/// the only hit/miss signal outside it (R2, research/builds.md), without
/// widening `flush`'s own signature for every one of its callers.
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

/// Builds one library of `group`'s old and new devices in `dir`, loads
/// it, and compares each fixture's two at `points` points into `v`;
/// `tally` gets only the builds' times and cache counts.
fn runBatch(gpa: Allocator, arena: Allocator, io: Io, qs: *[2]link.Queue, dir: []const u8, roots: Roots, group: []const Ready, tally: *Tally, v: *Verdict) !void {
    assert(v.fixtures.len == group.len);
    try Io.Dir.cwd().createDirPath(io, dir);
    defer if (!options.codegen_keep) Io.Dir.cwd().deleteTree(io, dir) catch {};
    const contract = roots.contract;
    const kernels = roots.kernels;
    const dyn = roots.dyn;
    var index: Io.Writer.Allocating = .init(arena);
    for (group, 0..) |r, k| {
        for ([3][]const u8{ "o", "n", "v" }, [3]?[]const u8{ r.old, r.new, r.ver }) |side, text| if (text) |t|
            try Io.Dir.cwd().writeFile(io, .{ .sub_path = try arena.print("{s}/{s}{d}.zig", .{ dir, side, k }), .data = t });
        try index.writer.print("{d} {s}\n", .{ k, r.rel });
    }
    try Io.Dir.cwd().writeFile(io, .{ .sub_path = try arena.print("{s}/index.txt", .{dir}), .data = index.written() });
    // A device that does not build is named by its file in the compiler's
    // report, recorded, and left out of the next try: each try drops one at
    // least, so there is at most one per fixture.
    const left = try arena.alloc(bool, group.len);
    @memset(left, true);
    for (0..group.len + 1) |attempt| {
        // One library per side, so each side's build time is its own. R8
        // (research/builds.md): each side builds on its own thread, with
        // its own exclusive one-slot queue (`qs`), so the slot that used
        // to sit idle through the other side's whole build now spends that
        // time on it instead. All shared-state mutation (`tally`, `whys`,
        // `left`, `blame`) stays below, single-threaded, after both join.
        var paths: [2][]const u8 = undefined;
        var builds: [2]SideBuild = .{ .{}, .{} };
        // R2's hit/miss signal (`cacheEntries`'s directory-entry count) is
        // read once bracketing both builds, not around each one: reading it
        // around each side while they build at once would blame one side's
        // hit on the other's concurrent miss into the same cache_dir.
        const cache_before = cacheEntries(io, options.codegen_cache);
        {
            var threads: [2]std.Thread = undefined;
            for ([2][]const u8{ "o", "n" }, &threads, &builds, 0..) |side, *t, *s, i| {
                t.* = try std.Thread.spawn(.{}, buildSide, .{ gpa, io, &qs[i], dir, contract, kernels, dyn, attempt, side, left, group, options.codegen_cache, s });
            }
            for (threads) |t| t.join();
        }
        for (builds) |s| if (s.err) |e| return e;
        // Both builds share one `left`/`group`, so one side finding nothing
        // left to build means the other did too (R8 preserves R2's return,
        // just checked after both join instead of mid-loop).
        if (builds[0].empty or builds[1].empty) return;
        if (options.codegen_cache != null) {
            const cache_after = cacheEntries(io, options.codegen_cache);
            var ok_count: u32 = 0;
            if (builds[0].built == .ok) ok_count += 1;
            if (builds[1].built == .ok) ok_count += 1;
            const new_entries = cache_after -| cache_before;
            const misses = @min(new_entries, ok_count);
            tally.cache_misses += misses;
            tally.cache_hits += ok_count - misses;
        }
        tally.old_ns += builds[0].elapsed_ns;
        tally.new_ns += builds[1].elapsed_ns;
        try tally.slow.append(arena, .{ .rel = builds[0].biggest_rel, .bytes = builds[0].biggest, .ms = builds[0].elapsed_ns / std.time.ns_per_ms });
        try tally.slow.append(arena, .{ .rel = builds[1].biggest_rel, .bytes = builds[1].biggest, .ms = builds[1].elapsed_ns / std.time.ns_per_ms });
        // Old first, same as the serial loop's iteration order: when old
        // fails and is not attributable to a device, the whole batch fails
        // off its report alone and new's result (already built, same as
        // old used to sometimes build for nothing when new alone failed)
        // is discarded unread, exactly as the serial `break` discarded it.
        var failed = false;
        switch (builds[0].built) {
            .ok => |lp| paths[0] = try arena.dupe(u8, lp),
            .failed => |rep| {
                if (!try blame(arena, rep, left, v.fixtures)) {
                    var text: Io.Writer.Allocating = .init(arena);
                    try rep.renderToWriter(.{}, &text.writer);
                    const why = try arena.print("the batch does not build: {s}", .{text.written()});
                    for (left, v.fixtures) |l, *f| if (l) {
                        f.why = why;
                    };
                    builds[0].built.deinit(gpa);
                    builds[1].built.deinit(gpa);
                    return;
                }
                failed = true;
            },
        }
        if (!failed) switch (builds[1].built) {
            .ok => |lp| paths[1] = try arena.dupe(u8, lp),
            .failed => |rep| {
                if (!try blame(arena, rep, left, v.fixtures)) {
                    var text: Io.Writer.Allocating = .init(arena);
                    try rep.renderToWriter(.{}, &text.writer);
                    const why = try arena.print("the batch does not build: {s}", .{text.written()});
                    for (left, v.fixtures) |l, *f| if (l) {
                        f.why = why;
                    };
                    builds[0].built.deinit(gpa);
                    builds[1].built.deinit(gpa);
                    return;
                }
                failed = true;
            },
        };
        builds[0].built.deinit(gpa);
        builds[1].built.deinit(gpa);
        if (failed) continue;
        var libs = [2]DynLib{ try DynLib.open(paths[0]), try DynLib.open(paths[1]) };
        defer for (&libs) |*lib| lib.close();
        for (group, left, 0..) |r, l, k| if (l) {
            const old_fn = libs[0].lookup(RunFn, try arena.printSentinel("cg_o{d}", .{k}, 0)).?;
            const new_fn = libs[1].lookup(RunFn, try arena.printSentinel("cg_n{d}", .{k}, 0)).?;
            const ver_fn = if (r.ver != null) libs[1].lookup(RunFn, try arena.printSentinel("cg_v{d}", .{k}, 0)).? else null;
            const NuFn = *const fn () callconv(.c) u32;
            const nu = [2]u32{ libs[0].lookup(NuFn, try arena.printSentinel("cg_o{d}_nu", .{k}, 0)).?(), libs[1].lookup(NuFn, try arena.printSentinel("cg_n{d}_nu", .{k}, 0)).?() };
            if (nu[0] != nu[1]) {
                v.fixtures[k].why = try arena.print("the unknowns differ: old {d}, new {d}", .{ nu[0], nu[1] });
                continue;
            }
            var rn = r;
            const old_site = libs[0].lookup(SiteFn, try arena.printSentinel("cg_o{d}_site", .{k}, 0)).?;
            if (rn.ruled) |*ru| if (ru.drops.len != 0) {
                ru.nargs = try siteArgs(arena, old_site);
            };
            if (try sitesDiffer(arena, if (r.ruled) |ru| ru.drops else &.{}, old_site, libs[1].lookup(SiteFn, try arena.printSentinel("cg_n{d}_site", .{k}, 0)).?)) |why| {
                v.fixtures[k].why = why;
                continue;
            }
            rn.card.n_u = nu[0];
            // §9.5 each side runs in its own empty directory, so a file a
            // device writes lands under it by its relative path.
            var cwds: Cwds = undefined;
            for (&cwds, [3][]const u8{ "o", "n", "v" }) |*c, side| {
                c.* = try arena.printSentinel("{s}/w{d}/{s}", .{ dir, k, side }, 0);
                try Io.Dir.cwd().createDirPath(io, c.*);
            }
            var seen: u32 = 0;
            const why = try compareIsolated(arena, rn, old_fn, new_fn, ver_fn, &cwds, v, &v.fixtures[k], &seen) orelse
                try filesDiffer(arena, io, &cwds, ver_fn != null);
            if (why) |w| {
                v.fixtures[k].why = w;
            } else if (rn.ruled) |ru| v.fixtures[k].got = try ru.got(arena, seen);
        };
        return;
    }
}

/// One thread's half of an attempt (R8, research/builds.md): `empty` is
/// `runBatch`'s "nothing left to build" return, `err` a Zig error (not a
/// compiler report, which `built` carries), and otherwise `built`,
/// `elapsed_ns`, `biggest` and `biggest_rel` are exactly what the old
/// serial loop body computed inline. `runBatch` reads these only after
/// `std.Thread.join`, so no lock guards them: each thread writes only its
/// own `*SideBuild`, never the other's.
const SideBuild = struct {
    err: ?anyerror = null,
    empty: bool = false,
    built: link.File.Artifact = undefined,
    elapsed_ns: u64 = 0,
    biggest: usize = 0,
    biggest_rel: []const u8 = "",
};

/// `std.Thread.spawn`'s entry point: `buildOne`, with its error folded into
/// `result` instead of printed and dropped (`std.Thread`'s own handling of
/// an `!void` thread function).
fn buildSide(gpa: Allocator, io: Io, q: *link.Queue, dir: []const u8, contract: []const u8, kernels: []const u8, dyn: []const u8, attempt: usize, side: []const u8, left: []const bool, group: []const Ready, cache_dir: ?[]const u8, result: *SideBuild) void {
    buildOne(gpa, io, q, dir, contract, kernels, dyn, attempt, side, left, group, cache_dir, result) catch |e| {
        result.err = e;
    };
}

/// Builds `side`'s library of `group`'s devices still `left`, on `arena`'s
/// own thread-local arena (an `ArenaAllocator` is not thread-safe, and two
/// sides build at once): the same work the serial loop used to do inline,
/// split out so it can run on either side of `std.Thread.spawn`. Each
/// side's `link.File` gets its own `work_dir` (`<dir>/<side>`): `tree.zig`'s
/// `writeTree` names its files by fixed stem (`device.zig`, `shim.zig`,
/// `h.zig`, `u/<unit>.zig`), not by `f.name`, so two sides sharing one
/// `work_dir` would each overwrite the other's (the reverted first attempt
/// at R8, 9fc5b83b). The per-device source files (`o<k>.zig`/`n<k>.zig`)
/// stay directly under `dir`: they are already disjoint by name and are
/// `runBatch`'s own write, done once before any attempt.
fn buildOne(gpa: Allocator, io: Io, q: *link.Queue, dir: []const u8, contract: []const u8, kernels: []const u8, dyn: []const u8, attempt: usize, side: []const u8, left: []const bool, group: []const Ready, cache_dir: ?[]const u8, result: *SideBuild) !void {
    var arena_state: std.heap.ArenaAllocator = .init(std.heap.smp_allocator);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    var mods: std.ArrayList(link.Module) = .empty;
    try mods.appendSlice(arena, &.{
        .{ .name = "contract", .root = contract },
        .{ .name = "gompute_math", .root = options.gompute_math },
        .{ .name = "std_kernels", .root = kernels, .deps = &.{ "contract", "gompute_math" } },
        .{ .name = "dyn", .root = dyn, .deps = &.{ "contract", "std_kernels" } },
    });
    var devices: Io.Writer.Allocating = .init(arena);
    var names: Io.Writer.Allocating = .init(arena);
    // One `u64` row-skip mask per device (research/codegen.md T0d):
    // `sides.zig` computed it from the fixture's Air, old, new and
    // versioned share it since it names rows, not a pipeline.
    var fd_skip: Io.Writer.Allocating = .init(arena);
    // The biggest device still in this build, for the slowest-five summary
    // (R3, research/builds.md); updated alongside the membership check this
    // loop already makes.
    var biggest: usize = 0;
    var biggest_rel: []const u8 = "";
    for (left, group, 0..) |l, r, k| if (l) {
        const len = if (side[0] == 'o') r.old.len else r.new.len;
        if (len > biggest) {
            biggest = len;
            biggest_rel = r.rel;
        }
        for ([2]u8{ side[0], 'v' }) |c| {
            // The versioned device rides in the new side's library.
            if (c == 'v' and (side[0] == 'o' or r.ver == null)) continue;
            const name = try arena.print("{c}{d}", .{ c, k });
            try mods.append(arena, .{ .name = name, .root = try arena.print("{s}/{s}.zig", .{ dir, name }), .deps = if (c == 'o') &.{"contract"} else &.{ "contract", "std_kernels" } });
            try devices.writer.print(" @import(\"{s}\"),", .{name});
            try names.writer.print(" \"{s}\",", .{name});
            try fd_skip.writer.print(" 0x{x},", .{r.card.fd_skip});
        }
    };
    if (names.written().len == 0) {
        result.empty = true;
        return;
    }
    const bundle = try arena.print("pub const devices = .{{{s} }};\npub const names = .{{{s} }};\npub const fd_skip = .{{{s} }};\n", .{ devices.written(), names.written(), fd_skip.written() });
    const side_dir = try arena.print("{s}/{s}", .{ dir, side });
    const f: link.File = .{ .kind = child_build.kind, .work_dir = side_dir, .name = try arena.print("cg{d}{s}", .{ attempt, side }), .optimize = child_build.optimize, .backend = child_build.backend, .modules = mods.items, .split = child_build.split, .cache_dir = cache_dir };
    const t0 = Io.Clock.awake.now(io);
    result.built = try f.flush(gpa, io, q, .{ .text = bundle }, 1);
    result.elapsed_ns = @intCast(t0.durationTo(Io.Clock.awake.now(io)).toNanoseconds());
    result.biggest = biggest;
    result.biggest_rel = biggest_rel;
}

/// Records each device the compiler's report names (`o<k>.zig`/`n<k>.zig`)
/// as its fixture's disagreement and drops it from `left`; returns whether
/// the report named any.
fn blame(arena: Allocator, b: std.zig.ErrorBundle, left: []bool, fixtures: []Verdict.Fixture) !bool {
    assert(left.len == fixtures.len);
    var named = false;
    for (b.getMessages()) |m| {
        const msg = b.getErrorMessage(m);
        if (msg.src_loc == .none) continue;
        const loc = b.getSourceLocation(msg.src_loc);
        const base = std.fs.path.basename(b.nullTerminatedString(loc.src_path));
        if (base.len < 2 or (base[0] != 'o' and base[0] != 'n' and base[0] != 'v')) continue;
        const k = std.fmt.parseInt(usize, std.fs.path.stem(base)[1..], 10) catch continue;
        if (k >= left.len or !left[k]) continue;
        left[k] = false;
        named = true;
        fixtures[k].why = try arena.print("the {s} device does not build: {s}:{d}: {s}", .{ switch (base[0]) {
            'o' => "old",
            'n' => "new",
            else => "versioned",
        }, base, loc.line + 1, b.nullTerminatedString(msg.msg) });
    }
    return named;
}

/// `compare` in a child process, so a device that stops (§4.2.4's zero
/// integer divisor reaches a safety check) is compared like a value: where
/// one side stops, every side must stop, by the same signal; the run then
/// resumes past the point in a new child, every side from a fresh instance
/// (`dyn.zig`), so each point is evaluated a bounded number of times. A
/// side that stops alone is the fixture's disagreement. Bounded: each
/// resume starts past a new point of `stops`. `seen` gets the bits of the
/// `Ruled.values` rows that occurred; `tally` the counts, `f` the ulps.
fn compareIsolated(arena: Allocator, r: Ready, old_fn: RunFn, new_fn: RunFn, ver_fn: ?RunFn, cwds: *const Cwds, tally: *Verdict, f: *Verdict.Fixture, seen: *u32) !?[]const u8 {
    const sides_n: u2 = if (ver_fn != null) 3 else 2;
    const side_names = [3][]const u8{ "old", "new", "versioned" };
    var stops: std.ArrayList(u32) = .empty;
    for (0..points + 1) |_| {
        const start: u32 = if (stops.items.len == 0) 0 else stops.items[stops.items.len - 1] + 1;
        const first = try child(arena, r, old_fn, new_fn, ver_fn, cwds, stops.items, start, null);
        const stop = switch (first) {
            .done => |d| {
                tally.points += d.counts[0];
                tally.values_libm += d.counts[1];
                tally.inside += d.counts[2];
                tally.outside += d.counts[3];
                tally.fast_ulps = @max(tally.fast_ulps, d.counts[4], d.counts[5]);
                if (ver_fn != null) f.ulps = .{ d.counts[4], d.counts[5] };
                tally.stops += @intCast(stops.items.len);
                // ponytail: the last child's alone; a row seen only before a
                // stop reads as not seen, which fails.
                seen.* = d.counts[6];
                return d.why;
            },
            .stopped => |st| st,
        };
        const p = stop.rec >> 2;
        const side: u2 = @intCast(stop.rec & 3);
        for (0..sides_n) |o| {
            if (o == side) continue;
            const other = try child(arena, r, old_fn, new_fn, ver_fn, cwds, stops.items, start, .{ .point = p, .side = @intCast(o) });
            switch (other) {
                .done => return try arena.print("the {s} device stopped the process at point {d} (wait status 0x{x}), the {s} device did not", .{ side_names[side], p, stop.status, side_names[o] }),
                .stopped => |os| if (os.rec != (stop.rec & ~@as(u32, 3)) | @as(u32, @intCast(o)) or os.status != stop.status)
                    return try arena.print("at point {d} the {s} device stopped (wait status 0x{x}), the {s} device stopped at record 0x{x} (wait status 0x{x})", .{ p, side_names[side], stop.status, side_names[o], os.rec, os.status }),
            }
        }
        try stops.append(arena, p);
    }
    unreachable; // every rerun adds a distinct point below `points`
}

/// Runs `compare` in a forked child. The child writes a `u32` record
/// before each call (point << 2 | side), then `done`, its counts and the
/// why; a child that dies leaves its last record.
fn child(arena: Allocator, r: Ready, old_fn: RunFn, new_fn: RunFn, ver_fn: ?RunFn, cwds: ?*const Cwds, stops: []const u32, start: u32, probe: ?Probe) !ChildRun {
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
        const why = compare(arena, r, old_fn, new_fn, ver_fn, cwds, fds[1], &counts, stops, start, probe) catch oom_why;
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
    for (0..words) |w| {
        const rec = std.mem.readInt(u32, got.items[4 * w ..][0..4], .little);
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

/// Evaluates both devices at `points` seeded points, writing a progress
/// record to `fd` before each call; returns the first difference, or null.
fn compare(arena: Allocator, r: Ready, old_fn: RunFn, new_fn: RunFn, ver_fn: ?RunFn, cwds: ?*const Cwds, fd: i32, counts: *Counts, stops: []const u32, start: u32, probe: ?Probe) !?[]const u8 {
    const libm = for (libm_kernels) |k| {
        if (std.mem.find(u8, r.new, k) != null) break true;
    } else false;
    const n = r.card.n_u;
    // dyn.zig's `len + extras`: the rows, Jacobians and charges, then the
    // breakpoints, the noise PSDs at 3 frequencies, the AC phasors and the
    // limiting hooks (`limit`'s x and verdict, `seed`, `limit_writes`).
    const rows_len = 2 * n + 2 * n * n;
    const len = rows_len + 3 + 5 * n * n + 3 * n + 1;
    const outs = [3][]f64{ try arena.alloc(f64, len), try arena.alloc(f64, len), try arena.alloc(f64, len) };
    const says = [3][]f64{ try arena.alloc(f64, say_cap), try arena.alloc(f64, say_cap), try arena.alloc(f64, say_cap) };
    var say_lens: [3]u32 = @splat(0);
    var say_why: ?[]const u8 = null;
    const x = try arena.alloc(f64, n);
    const vals = try arena.alloc(f64, r.card.names.len);
    const names = try arena.alloc([*:0]const u8, r.card.names.len);
    for (names, r.card.names) |*p, s| p.* = s.ptr;
    var prng: std.Random.DefaultPrng = .init(std.hash.Wyhash.hash(0, r.rel));
    const rand = prng.random();
    const args = try arena.dupe(f64, r.card.args);
    const sides_n: usize = if (ver_fn != null) 3 else 2;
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
        // entries) loses its pairs and both sides read NaN at every drawn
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
        const n_given: u32 = if (given) @intCast(vals.len) else 0;
        const step: u32 = @intCast(if (given) p else p - (points - card_points));
        for (r.card.arg_of, vals) |k, v| args[k] = v;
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
        if (ver_fn != null) counts[if (inside) 2 else 3] += 1;
        // A point where every side stops is drawn but not evaluated.
        if (std.mem.findScalar(u32, stops, @intCast(p)) != null) continue;
        // An earlier child compared it (only the libm and ulp tallies are lost).
        if (p < start) {
            counts[0] += 1;
            continue;
        }
        const fns = [3]?RunFn{ old_fn, new_fn, ver_fn };
        if (probe) |pr| if (pr.point == p) {
            const rec: u32 = @intCast(p << 2 | pr.side);
            _ = std.os.linux.write(fd, @ptrCast(&rec), 4);
            enter(cwds, pr.side);
            _ = fns[pr.side].?(names.ptr, vals.ptr, n_given, x.ptr, n, t, step, outs[pr.side].ptr, @intCast(len), says[pr.side].ptr, say_cap, &say_lens[pr.side]);
            return null;
        };
        for (fns[0..sides_n], outs[0..sides_n], ([3][]const u8{ "old", "new", "versioned" })[0..sides_n], 0..) |f, out, side, s| {
            const rec: u32 = @intCast(p << 2 | s);
            _ = std.os.linux.write(fd, @ptrCast(&rec), 4);
            enter(cwds, s);
            const rc = f.?(names.ptr, vals.ptr, n_given, x.ptr, n, t, step, out.ptr, @intCast(len), says[s].ptr, say_cap, &say_lens[s]);
            switch (rc) {
                0 => {},
                -5 => return try arena.print("point {d}: the {s} device's rejected step moved value {d}: {e} after stateCtl(.revert), {e} before the step", .{ p, side, @as(u32, @intFromFloat(out[0])), out[2], out[1] }),
                -6 => return try arena.print("point {d}: the {s} device's {s} {d} lane {d} is {e}, a central difference (h {e}) {e}", .{ p, side, if (out[0] < @as(f64, @floatFromInt(n))) "row" else "q row", @as(u32, @intFromFloat(out[0])) % n, @as(u32, @intFromFloat(out[1])), out[2], out[4], out[3] }),
                -9 => return try arena.print("point {d}: the {s} device's limiters did not settle in 256 iterates (dyn.zig settle_max)", .{ p, side }),
                -8 => return try arena.print("point {d}: the {s} device's limit wrote unknown {d} as {e}, and {e} with the unknowns outside limit_reads poisoned", .{ p, side, @as(u32, @intFromFloat(out[0])), out[1], out[2] }),
                else => return try arena.print("the {s} device's entry returned {d} (card: {s})", .{ side, rc, try std.mem.join(arena, ",", @ptrCast(r.card.names)) }),
            }
        }
        // §11.9 the box promises no inf or NaN on the fast body's slice.
        if (sides_n == 3 and inside) for (outs[2][0..rows_len], 0..) |b, i| {
            if (!std.math.isFinite(b)) return try arena.print("point {d}: versioned value {d} is {e} inside the box", .{ p, i, b });
        };
        for (1..sides_n) |s| for (outs[0], outs[s], 0..) |a, b, i| {
            if (ulps.sameBits(a, b)) continue;
            const apart = ulps.apart(a, b);
            if (libm and apart <= libm_ulps) {
                counts[1] += 1;
                continue;
            }
            const part, const at = if (i < n) .{ "row", i } else if (i < n + n * n) .{ "d row", i - n } else if (i < 2 * n + n * n) .{ "q row", i - n - n * n } else if (i < rows_len) .{ "d q row", i - 2 * n - n * n } else ulps.extra(i - rows_len, n);
            if (s == 2 and inside and apart <= fast_ulps) {
                const k: usize = if (part[0] == 'd') 5 else 4;
                counts[k] = @max(counts[k], @as(u32, @intCast(apart)));
                continue;
            }
            if (s == 2 and inside and i < rows_len and @abs(a - b) <= fast_rel * ulps.rowScale(outs[0], n, i)) continue;
            return try arena.print("point {d}: {s} {d}: old {e}, {s} {e}{s}", .{ p, part, at, a, if (s == 1) "new" else "versioned", b, if (s == 2 and !inside) " (outside the box: the strict body ran)" else "" });
        };
        // §9.4 the point's display records: bit for bit, save the rows'
        // own bounds. The first difference is kept and the rows go on
        // through every point, so a print never hides a wrong Jacobian.
        // ponytail: a child that stops later loses it; the resumed child
        // finds it again only past the stop.
        if (r.ruled) |*ru| if (ru.renumber(says[0][0..say_lens[0]])) |site|
            return try arena.print("point {d}: the old device ran display site {d}, which its ruling drops", .{ p, site });
        if (say_why == null) sides: for (1..sides_n) |s| {
            const a = says[0][0..say_lens[0]];
            const b = says[s][0..say_lens[s]];
            if (a.len != b.len) {
                say_why = try arena.print("point {d}: the old device recorded {d} display values, the {s} {d}", .{ p, a.len, if (s == 1) "new" else "versioned", b.len });
                break :sides;
            }
            for (a, b, 0..) |va, vb, i| {
                if (ulps.sameBits(va, vb)) continue;
                const apart = ulps.apart(va, vb);
                if (libm and apart <= libm_ulps) continue;
                if (s == 2 and inside and apart <= fast_ulps) continue;
                if (r.ruled) |*ru| if (ru.settles(i, va, vb)) |bit| {
                    counts[6] |= bit;
                    continue;
                };
                say_why = try arena.print("point {d}: display record value {d}: old {e}, {s} {e}", .{ p, i, va, if (s == 1) "new" else "versioned", vb });
                break :sides;
            }
        };
        counts[0] += 1;
    }
    // A device versioned on a box no point reached proved nothing.
    if (ver_fn != null and counts[2] == 0) return "the versioned device's box admitted none of the points";
    return say_why;
}

/// Each side's own working directory (old, new, versioned), absolute.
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
/// the old side's directory and the new (and versioned) side's, by its
/// path relative to that directory, byte for byte, none missing or extra.
fn filesDiffer(arena: Allocator, io: Io, cwds: *const Cwds, versioned: bool) !?[]const u8 {
    const old = try filesUnder(arena, io, cwds[0]);
    for ([2]usize{ 1, 2 }) |s| {
        if (s == 2 and !versioned) continue;
        const name = if (s == 1) "new" else "versioned";
        const got = try filesUnder(arena, io, cwds[s]);
        for (old.keys(), old.values()) |path, bytes| {
            const b = got.get(path) orelse return try arena.print("the old device wrote the file `{s}`, the {s} did not", .{ path, name });
            if (std.mem.eql(u8, bytes, b)) continue;
            const at = std.mem.indexOfDiff(u8, bytes, b).?;
            return try arena.print("file `{s}` byte {d}: old {d} bytes, {s} {d} bytes", .{ path, at, bytes.len, name, b.len });
        }
        for (got.keys()) |path| if (!old.contains(path))
            return try arena.print("the {s} device wrote the file `{s}`, the old did not", .{ name, path });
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

/// Why the two devices' §9.4 `say_sites` formats differ, or null; `drops`
/// (ascending) are old sites the new device is ruled not to have.
fn sitesDiffer(arena: Allocator, drops: []const u32, old: SiteFn, new: SiteFn) !?[]const u8 {
    var i: u32 = 0;
    var dropped: u32 = 0;
    var nargs: u32 = 0;
    // Each pass reads one site of each; a device has finitely many.
    while (true) : (i += 1) {
        var la: usize = 0;
        var lb: usize = 0;
        const a = old(i, &la, &nargs);
        if (dropped < drops.len and drops[dropped] == i) {
            if (a == null) return try arena.print("its ruling drops display site {d}, which the old device does not have", .{i});
            dropped += 1;
            continue;
        }
        const b = new(i - dropped, &lb, &nargs);
        if (a == null and b == null) {
            assert(dropped == drops.len or drops[dropped] > i);
            return if (dropped == drops.len) null else try arena.print("its ruling drops display site {d}, which the old device does not have", .{drops[dropped]});
        }
        if (a == null or b == null) return try arena.print("the display sites differ in number: {s} has site {d}", .{ if (a != null) "only the old" else "only the new", if (a != null) i else i - dropped });
        if (!std.mem.eql(u8, a.?[0..la], b.?[0..lb])) return try arena.print("display site {d}: old format \"{f}\", new \"{f}\"", .{ i, std.zig.fmtString(a.?[0..la]), std.zig.fmtString(b.?[0..lb]) });
    }
}

/// Per §9.4 site of a device, the values one of its records carries.
fn siteArgs(arena: Allocator, site: SiteFn) ![]u32 {
    var out: std.ArrayList(u32) = .empty;
    var len: usize = 0;
    var nargs: u32 = 0;
    // One pass per site; a device has finitely many.
    while (site(@intCast(out.items.len), &len, &nargs) != null) try out.append(arena, nargs);
    return out.items;
}

/// The clauses a fixture cites: its `//! lrm` lines' (`settle.clauses`), or,
/// when it has none (`exhaustive/*.va`), the `§` clauses its `//` comments
/// name.
fn citedBy(arena: Allocator, source: []const u8) ![]const []const u8 {
    const cited = try settle.clauses(arena, source);
    if (cited.len != 0) return cited;
    var out: std.ArrayList([]const u8) = .empty;
    var lines = std.mem.splitScalar(u8, source, '\n');
    while (lines.next()) |line| {
        if (!std.mem.startsWith(u8, line, "//")) continue;
        var it = std.mem.splitSequence(u8, line, "§");
        _ = it.next(); // before the first `§`
        while (it.next()) |rest| {
            const end = std.mem.findNone(u8, rest, "0123456789.") orelse rest.len;
            const clause = std.mem.trimEnd(u8, rest[0..end], ".");
            if (clause.len != 0) try out.append(arena, clause);
        }
    }
    return out.items;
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

/// A value near `def` inside every `from` range, outside every `exclude`
/// (diff-lower's draw); `def` when none is found.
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

/// The fixture paths a list file names (`<path> <reason>` lines, `#`
/// comments).
fn readList(arena: Allocator, io: Io, rel: []const u8) !std.StringHashMapUnmanaged(void) {
    const path = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), rel });
    const text = try Io.Dir.cwd().readFileAlloc(io, path, arena, .limited(1 << 22));
    var set: std.StringHashMapUnmanaged(void) = .empty;
    var lines = std.mem.splitScalar(u8, text, '\n');
    while (lines.next()) |line| {
        if (line.len == 0 or line[0] == '#') continue;
        const sp = std.mem.findScalar(u8, line, ' ') orelse return error.ListLineHasNoReason;
        try set.put(arena, line[0..sp], {});
    }
    return set;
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

test "diff-codegen: the new device computes the old device's rows, Jacobians and charges" {
    var result: anyerror!void = {};
    // The old lowering recurses with the tree.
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

test "compare: a display difference only the strict new device makes is named new, not versioned" {
    // Oracle: the sides by construction. Old records 1, new and versioned
    // both 2: the first side to differ is new, and a later side must not
    // overwrite the reason (red-checked: an unlabelled `break` in the say
    // loop reads "versioned").
    const Fake = struct {
        fn side(comptime v: f64) RunFn {
            return struct {
                fn f(_: [*]const [*:0]const u8, _: [*]const f64, _: u32, _: [*]const f64, _: u32, _: f64, _: u32, out: [*]f64, len: u32, say: [*]f64, _: u32, say_len: *u32) callconv(.c) i32 {
                    @memset(out[0..len], 0);
                    say[0] = v;
                    say_len.* = 1;
                    return 0;
                }
            }.f;
        }
    };
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    const box = [_]@import("air").Float.Guard{.{ .iv = .{ .lo = -10, .hi = 10 }, .index = 0, .leaf = .probe }};
    const r: Ready = .{ .rel = "fake.va", .old = "", .new = "", .ver = "", .card = .{ .names = &.{}, .defaults = &.{}, .ranges = &.{}, .n_u = 1, .box = &box } };
    var counts: Counts = @splat(0);
    const why = try compare(arena.allocator(), r, Fake.side(1), Fake.side(2), Fake.side(2), null, -1, &counts, &.{}, 0, null);
    try std.testing.expectEqualStrings("point 0: display record value 0: old 1e0, new 2e0", why.?);
}

test "picked: a `|`-separated filter picks a path holding any of its parts" {
    try std.testing.expect(sides.picked("ch04/abs.va", ""));
    try std.testing.expect(sides.picked("ch04/abs.va", "cosh|abs"));
    try std.testing.expect(!sides.picked("ch04/abs.va", "cosh|fmod"));
    try std.testing.expect(!sides.picked("ch04/abs.va", "|"));
}

test "Ruled: a ruling settles its own difference and no other" {
    // Oracle: by hand. Old sites 0 (one value), 1 (two) and 2 (none), of
    // which 1 is dropped, so old site 2 is new site 1.
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    const expected = "drops sites 1; value 1: old 0e0, new -0e0";
    var r: Ruled = try .parse(arena, expected, &.{"4.2.4"});
    var nargs = [_]u32{ 1, 2, 0 };
    r.nargs = &nargs;
    try std.testing.expectEqual(@as(?u32, 1), r.settles(1, 0.0, -0.0));
    try std.testing.expectEqual(@as(?u32, null), r.settles(1, -0.0, 0.0)); // the other way round
    try std.testing.expectEqual(@as(?u32, null), r.settles(2, 0.0, -0.0)); // another value
    try std.testing.expectEqual(@as(?u32, null), r.settles(1, 1.0, -0.0)); // another old value
    var ran = [_]f64{ 0, 5, 2 };
    try std.testing.expectEqual(@as(?u32, null), r.renumber(&ran));
    try std.testing.expectEqualSlices(f64, &.{ 0, 5, 1 }, &ran);
    var dropped = [_]f64{ 0, 5, 1, 6, 7 };
    try std.testing.expectEqual(@as(?u32, 1), r.renumber(&dropped));
    try std.testing.expectEqualStrings(expected, try r.got(arena, 1));
    try std.testing.expectEqualStrings("drops sites 1", try r.got(arena, 0));
    for ([_][]const u8{ "codes E0101", "value 1: old 0e0", "drops sites 2 1", "value 1: old 1e0, new 1e0" }) |bad|
        try std.testing.expect(if (Ruled.parse(arena, bad, &.{})) |_| false else |_| true);
}

test "citedBy: a fixture with no `//! lrm` line cites the clauses its comments name" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    try std.testing.expectEqualSlices(u8, "4.3.2", (try citedBy(arena, "// §4.3.2 hyperbolic, as §4.3.\nmodule m; // §9.9\n"))[0]);
    try std.testing.expectEqual(@as(usize, 2), (try citedBy(arena, "// §4.3.2 hyperbolic, as §4.3.\nmodule m; // §9.9\n")).len);
    try std.testing.expectEqual(@as(usize, 1), (try citedBy(arena, "// §4.3.2\n//! lrm 4.2.4\n")).len);
}

test "the batch memo misses on a change to each key input and replays a verdict that did not change" {
    // Oracle: the filesystem (an entry is there or not) and the verdict
    // written by hand; each key input is changed by one byte in turn.
    const io = std.testing.io;
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    const root = try tmp.dir.realPathFileAlloc(io, ".", arena);
    try tmp.dir.createDirPath(io, "mod/sub");
    try tmp.dir.writeFile(io, .{ .sub_path = "mod/sub/a.zig", .data = "pub const a = 1;\n" });
    try tmp.dir.writeFile(io, .{ .sub_path = "exe", .data = "harness 1" });
    const exe = try std.fs.path.join(arena, &.{ root, "exe" });
    const dirs = [_][]const u8{try std.fs.path.join(arena, &.{ root, "mod" })};
    const env = try arena.create(std.process.Environ.Map);
    env.* = try std.testing.environ.createMap(arena);
    const zig_id: memo.Digest = @splat(7);
    var m: memo.Memo = .{ .dir = try std.fs.path.join(arena, &.{ root, "memo" }), .budget = memo_budget };
    const card: sides.Card = .{ .names = &.{"r"}, .defaults = &.{1.5}, .ranges = &.{&.{}}, .n_u = 2 };
    var group = [_]Ready{.{ .rel = "a/b.va", .old = "old text", .new = "new text", .ver = null, .card = card }};
    const paths = [_][]const u8{ "/w/b3", "/w" };

    const base = try baseKey(arena, io, env, exe, zig_id, &dirs, child_build, "pin");
    const key = batchKey(base, &group);
    try std.testing.expect(m.get(arena, io, key) == null);
    var v: Verdict = try .init(arena, 1);
    v.points = 1000;
    v.fast_ulps = 3;
    v.fixtures[0] = .{ .why = "the batch does not build: /w/b3/o0.zig:1: x", .ulps = .{ 3, 4 } };
    m.put(arena, io, key, (try v.encode(arena, &paths)).?);
    // Nothing changed: a hit, and the verdict as it was stored, under
    // another checkout's paths.
    const again = (try Verdict.decode(arena, m.get(arena, io, key).?, &.{ "/x/b9", "/x" }, 1)).?;
    try std.testing.expectEqual(@as(u64, 1000), again.points);
    try std.testing.expectEqual(@as(u32, 3), again.fast_ulps);
    try std.testing.expectEqualStrings("the batch does not build: /x/b9/o0.zig:1: x", again.fixtures[0].why.?);
    try std.testing.expectEqual([2]u32{ 3, 4 }, again.fixtures[0].ulps.?);
    try std.testing.expect(again.fixtures[0].got == null);
    try std.testing.expect(try Verdict.decode(arena, m.get(arena, io, key).?, &paths, 2) == null);
    try std.testing.expectEqual(@as(u32, 1), m.misses.load(.monotonic));
    try std.testing.expectEqual(@as(u32, 2), m.hits.load(.monotonic));

    // One device byte.
    group[0].new = "new texT";
    try std.testing.expect(m.get(arena, io, batchKey(base, &group)) == null);
    group[0].new = "new text";
    // One card value.
    group[0].card.n_u = 3;
    try std.testing.expect(m.get(arena, io, batchKey(base, &group)) == null);
    group[0].card.n_u = 2;
    try std.testing.expect(m.get(arena, io, batchKey(base, &group)) != null);
    // One byte of a file the child imports, deep in a module directory.
    try tmp.dir.writeFile(io, .{ .sub_path = "mod/sub/a.zig", .data = "pub const a = 2;\n" });
    try std.testing.expect(m.get(arena, io, batchKey(try baseKey(arena, io, env, exe, zig_id, &dirs, child_build, "pin"), &group)) == null);
    try tmp.dir.writeFile(io, .{ .sub_path = "mod/sub/a.zig", .data = "pub const a = 1;\n" });
    // The harness's own bytes.
    try tmp.dir.writeFile(io, .{ .sub_path = "exe", .data = "harness 2" });
    try std.testing.expect(m.get(arena, io, batchKey(try baseKey(arena, io, env, exe, zig_id, &dirs, child_build, "pin"), &group)) == null);
    try tmp.dir.writeFile(io, .{ .sub_path = "exe", .data = "harness 1" });
    // The child's build settings (its argv), Zig and the fixture pin.
    var other = child_build;
    other.split = .parts;
    try std.testing.expect(m.get(arena, io, batchKey(try baseKey(arena, io, env, exe, zig_id, &dirs, other, "pin"), &group)) == null);
    try std.testing.expect(m.get(arena, io, batchKey(try baseKey(arena, io, env, exe, @splat(8), &dirs, child_build, "pin"), &group)) == null);
    try std.testing.expect(m.get(arena, io, batchKey(try baseKey(arena, io, env, exe, zig_id, &dirs, child_build, "pin2"), &group)) == null);
    // Restored, the first key again: a hit.
    try std.testing.expect(m.get(arena, io, batchKey(try baseKey(arena, io, env, exe, zig_id, &dirs, child_build, "pin"), &group)) != null);

    // A run keeps only the entries it used.
    m.put(arena, io, batchKey(base, &.{}), "x");
    m.keepOnly(arena, io, &.{key});
    try std.testing.expect(m.get(arena, io, key) != null);
    try std.testing.expect(m.get(arena, io, batchKey(base, &.{})) == null);
    // A machine failure is never stored.
    v.fixtures[0].why = oom_why;
    try std.testing.expect(try v.encode(arena, &paths) == null);
}
