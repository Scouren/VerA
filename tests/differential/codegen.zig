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
//!   lane is printed per fixture that moved; a source the old side refuses
//!   is skipped and counted; one it builds and the new side refuses, or
//!   codegen failing on the new side, is a disagreement (`codegen refused:
//!   <first error code or stage>`);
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
//!   fresh instance whose host gives no parameter; `dt = 0` at each
//!   instance's first point, a transient's operating point, and at every
//!   eighth step from 5 on, with history present, `dt = 1e-9` elsewhere):
//!   the residual rows, their Jacobian (with `jac_const`), the reactive rows
//!   and theirs, bit for bit (NaN as NaN), save the named libm and fast-math
//!   ulp bounds below; `stateCtl(.query)` before the accept; after it,
//!   the §9.17.2 breakpoints and step bound, and the §4.6.3/§4.6.4 AC phasors and noise PSDs per branch;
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
/// A point's golden digest follows (eight words): the new strict device's
/// values there (`pointDigest`).
const digest_mark: u32 = done - 1;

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
    /// The slowest new-side batch build (`-Dcodegen-gate`'s F8 limit).
    slowest_new: Slow = .{ .rel = "", .bytes = 0, .ms = 0 },
    /// The batches both sides built (no cache hit), and their build times:
    /// what F8 compares.
    fresh_batches: u32 = 0,
    fresh_old_ns: u64 = 0,
    fresh_new_ns: u64 = 0,
    /// B1: each fresh batch's old build, `-Dcodegen-build-record`'s rows.
    fresh: std.ArrayList(Fresh) = .empty,
    /// P5b: per built fixture, its new strict device's golden digest
    /// (`compareIsolated`), when a golden option is given.
    golden: std.StringArrayHashMapUnmanaged([32]u8) = .empty,
};

/// One fresh batch: the old side's biggest device (the batch's name), how
/// many devices it built, and the old build's milliseconds.
const Fresh = struct { rel: []const u8, devices: u32, old_ms: u64 };

/// One side's library build, for `Tally.slow`'s slowest five: the biggest
/// device still in it when it was built, named so a human need not reach
/// for `ps` to find it (R3, research/builds.md).
const Slow = struct { rel: []const u8, bytes: usize, ms: u64 };

/// One versioned fixture's measured fast-math bound.
const Ulps = struct { rel: []const u8, value: u32, lane: u32 };

/// A fixture both sides wrote a device for.
const Ready = struct {
    rel: []const u8,
    old: []const u8,
    new: []const u8,
    ver: ?[]const u8,
    card: sides.Card,
    ruled: ?Ruled = null,
    /// Per new §9.4 site, one flag per value its records carry: set where
    /// the value is an i64's bits (`contract.SaySite.ints`, `newInts`).
    new_ints: []const []const bool = &.{},
};

/// What a `codegen.rulings` line's expected result settles, its parts joined
/// by `; `: `drops sites <i> <j> ...`, §9.4 sites only the old device has
/// (ascending old indices, none of which it may run), and `value <i>: old
/// <x>, new <y>`, the display record value `i` wherever it is `x` on the old
/// side and `y` on the new, bit for bit; `<y>` spelled `param <name>` or
/// `param <name> == <e>` is `settle.DrawnParam`'s want at each point.
const Ruled = struct {
    /// The clauses the fixture cites.
    cited: []const []const u8,
    drops_text: []const u8 = "",
    drops: []const u32 = &.{},
    /// `unknowns: old drops <name> ...`: old-side unknowns the new device
    /// has not, by `U` name, and the line's text. `runBatch` resolves them
    /// to `keep` (per new unknown, its old index; `Drop.check` holds every
    /// dropped one to zero and uncoupled at each point).
    unknowns_text: []const u8 = "",
    unknown_names: []const []const u8 = &.{},
    keep: []const u32 = &.{},
    gone: []const u32 = &.{},
    /// `gone`'s names, in its (old index) order.
    gone_names: []const []const u8 = &.{},
    /// Per old site, the values its records carry (`runBatch` reads it off
    /// the device), when `drops` is not empty.
    nargs: []u32 = &.{},
    values: []const Value = &.{},

    /// `new` is an integer record value's i64 bits when the line spells it
    /// as an integer literal, which is that value exactly; `drawn` replaces
    /// it when the line spells `param ...`.
    const Value = struct { at: u32, old: f64, new: f64, drawn: ?settle.DrawnParam = null, text: []const u8 };

    fn parse(arena: Allocator, expected: []const u8, cited: []const []const u8) !Ruled {
        var r: Ruled = .{ .cited = cited };
        var values: std.ArrayList(Value) = .empty;
        var parts = std.mem.splitSequence(u8, expected, "; ");
        while (parts.next()) |part| {
            if (std.mem.cutPrefix(u8, part, "unknowns: old drops ")) |rest| {
                if (r.unknown_names.len != 0) return error.RulingDropsUnknownsTwice;
                var names: std.ArrayList([]const u8) = .empty;
                var it = std.mem.splitScalar(u8, rest, ' ');
                while (it.next()) |name| try names.append(arena, name);
                r.unknown_names = names.items;
                r.unknowns_text = part;
                continue;
            }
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
            const drawn = try settle.DrawnParam.parse(y);
            const new: f64 = if (drawn != null) 0 else if (std.fmt.parseInt(i64, y, 10)) |n| @bitCast(n) else |_| try std.fmt.parseFloat(f64, y);
            const v: Value = .{ .at = try std.fmt.parseInt(u32, at, 10), .old = try std.fmt.parseFloat(f64, x), .new = new, .drawn = drawn, .text = part };
            if (drawn == null and ulps.sameBits(v.old, v.new)) return error.RulingOfNoDifference;
            try values.append(arena, v);
        }
        if (values.items.len > 32) return error.RulingOfTooManyValues; // `Counts` holds a bit each
        r.values = values.items;
        return r;
    }

    /// The bit of the `values` row that settles value `i`, `a` on the old
    /// side and `b` on the other (an integer cell's i64 bits when `int`),
    /// or null. `names` and `vals` are the point's card.
    fn settles(r: *const Ruled, i: usize, a: f64, b: f64, int: bool, names: []const [:0]const u8, vals: []const f64) ?u32 {
        assert(r.values.len <= 32);
        assert(names.len == vals.len);
        for (r.values, 0..) |v, k| {
            if (v.at != i or !ulps.sameBits(v.old, a)) continue;
            const ok = if (v.drawn) |d| ok: {
                const p = for (names, 0..) |n, p| {
                    if (std.mem.eql(u8, n, d.param)) break p;
                } else continue;
                const want = d.want(vals[p]);
                break :ok if (int) exactInt(want, @bitCast(b)) else ulps.sameBits(want, b);
            } else ulps.sameBits(v.new, b);
            if (ok) return @as(u32, 1) << @intCast(k);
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
            // The status record (`dyn.zig`), last: no site to renumber.
            if (say[at] < 0) {
                assert(at + 7 == say.len);
                return null;
            }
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
        if (r.keep.len != 0 or r.gone.len != 0) try parts.append(arena, r.unknowns_text);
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

/// `dyn.zig`'s `cg_<decl>_site`: a §9.4 site's format, value count and
/// integer flags.
const SiteFn = *const fn (u32, *usize, *u32, *?[*]const bool) callconv(.c) ?[*]const u8;

/// The f64s of display records one point may write.
/// `dyn.zig`'s `ac_dyn_cap`: the slots one side's list may hold.
const ac_dyn_cap = 1024;

const say_cap = 1 << 14;

/// A probe: evaluate the points from `start` to `point`, then only `side`.
const Probe = struct { point: u32, side: u2 };

/// What a forked child ended with: its counts and why, or the last record
/// before a signal stopped it.
const ChildRun = union(enum) {
    done: struct { counts: Counts, why: ?[]const u8 },
    stopped: struct { rec: u32, status: u32 },
};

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
    var decls: Decls = try .read(arena, io);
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
        switch (try sides.new(gpa, arena, io, path, source, &dirs, .none)) {
            // The old side built it: a refusal is a regression unless listed.
            .refused => |why| {
                tally.new_refused += 1;
                try whys.put(arena, rel, try arena.print("codegen refused: {s}", .{why}));
            },
            .fail => |why| try whys.put(arena, rel, try arena.print("codegen: {s}", .{why})), // `sides.new` copies `Failure.msg`
            .ok => |n| if (deepest(n.text) > indent_cap) {
                try whys.put(arena, rel, try arena.print("codegen: a line indented {d} spaces, past DV2's cap of {d}", .{ deepest(n.text), indent_cap }));
            } else {
                tally.optimized += n.optimized;
                tally.roots += n.roots;
                const ruled: ?Ruled = if (rulings.get(rel)) |r| try .parse(arena, r.expected, try citedBy(arena, source)) else null;
                try ready.append(arena, .{ .rel = rel, .old = old, .new = n.text, .ver = n.versioned, .card = n.card, .ruled = ruled });
                if (try decls.differ(arena, rel, try sides.declNames(arena, old), try sides.declNames(arena, n.text))) |why| try whys.put(arena, rel, why);
            },
        }
    }

    const work = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "zig-out", "codegen-work" });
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
        try runBatch(gpa, arena, io, &qs, work, batch, group, &rulings, &decls, &tally, &whys);
    }
    if (!options.codegen_keep) Io.Dir.cwd().deleteTree(io, work) catch {};

    var out: Io.Writer.Allocating = .init(gpa);
    defer out.deinit();
    for (whys.keys(), whys.values()) |rel, why| {
        if (xfail.get(rel)) |recorded| {
            // A line covers its first difference only (`settle.reasonMoved`).
            if (try settle.reasonMoved(arena, "codegen", rel, recorded, why)) |moved| {
                tally.failed += 1;
                try out.writer.print("{s}\n", .{moved});
                continue;
            }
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
    // Under a filter a listed difference may sit in a fixture left out.
    if (filter.len == 0) for (decls.listed.keys()) |key| if (!decls.seen.contains(key)) {
        tally.failed += 1;
        try out.writer.print("XPASS declaration {s}: no fixture differs so; delete its codegen.decls line\n", .{key});
    };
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
    std.debug.print("{s}diff-codegen: {d} fixtures ({d} named in lower.xfail, {d} the old side refused, {d} the new side refused), {d} built and compared at {d} points ({d} evaluations bit for bit, {d} values within the libm ulp bound), {d} agree ({d} by a ruling), {d} in codegen.xfail, {d} failures; device text old {d} B, new {d} B (median per device old {d} B, new {d} B); build old {d} ms, new {d} ms; roots .optimized {d}/{d}; versioned units: {d} points inside the box (at most {d} ulps apart), {d} outside (bit for bit); {d} points where every side stopped alike; library cache {d} hit, {d} miss\n", .{
        out.written(),      tally.fixtures,  tally.lower_listed,                   tally.old_refused,                    tally.new_refused,                 tally.compared,                    points,          tally.points, tally.values_libm, tally.agreed,    rulings.used.count(), tally.xfailed, tally.failed,
        tally.old_bytes,    tally.new_bytes, try median(arena, ready.items, .old), try median(arena, ready.items, .new), tally.old_ns / std.time.ns_per_ms, tally.new_ns / std.time.ns_per_ms, tally.optimized, tally.roots,  tally.inside,      tally.fast_ulps, tally.outside,        tally.stops,   tally.cache_hits,
        tally.cache_misses,
    });
    if (options.codegen_golden_record.len != 0 or options.codegen_golden_against.len != 0)
        tally.failed += try golden(arena, io, &tally.golden);
    if (options.codegen_build_record.len != 0) {
        // Sorted by name: batch order is the worker threads'.
        std.mem.sort(Fresh, tally.fresh.items, {}, struct {
            fn lessThan(_: void, a: Fresh, b: Fresh) bool {
                return std.mem.lessThan(u8, a.rel, b.rel);
            }
        }.lessThan);
        var text: Io.Writer.Allocating = .init(arena);
        try text.writer.print("batch\tdevices\told_ms\n", .{});
        for (tally.fresh.items) |f| try text.writer.print("{s}\t{d}\t{d}\n", .{ f.rel, f.devices, f.old_ms });
        try Io.Dir.cwd().writeFile(io, .{ .sub_path = try std.fs.path.resolve(arena, &.{ repo_env.repoRoot(), options.codegen_build_record }), .data = text.written() });
    }
    if (options.codegen_gate) {
        var gate_out: Io.Writer.Allocating = .init(arena);
        const sizes = try arena.alloc(Gate.Size, ready.items.len);
        for (sizes, ready.items) |*s, r| s.* = .{ .rel = r.rel, .old = r.old.len, .new = r.new.len };
        tally.failed += try (Gate{}).judge(&gate_out.writer, sizes, .{ .batches = tally.fresh_batches, .old = tally.fresh_old_ns / std.time.ns_per_ms, .new = tally.fresh_new_ns / std.time.ns_per_ms }, tally.slowest_new);
        std.debug.print("{s}", .{gate_out.written()});
    }
    if (tally.failed != 0) return error.DiffCodegenFailed;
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
            std.debug.print("GOLDEN {s}: its new device's values moved (digest {s}, recorded {s})\n", .{ rel, &hex, line[tab + 1 ..] });
        }
    }
    for (got.keys()) |rel| if (!seen.contains(rel)) {
        n += 1;
        std.debug.print("GOLDEN {s}: built here, not recorded\n", .{rel});
    };
    return n;
}

/// One point's golden digest (P5b): every value `compare` reads of the new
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

/// G0's F7 and F8 (`-Dcodegen-gate`, research/plan/switch.md P5b): the
/// device text and its build against the old backend's, every breach named.
const Gate = struct {
    /// A device's new text over `ratio` times its old (F7).
    ratio: f64 = 1.5,
    /// A device's new text over this many bytes (F7).
    max_bytes: usize = 1 << 20,
    /// A new-side batch build over this many milliseconds (F8).
    batch_ms: u64 = 10_000,

    const Size = struct { rel: []const u8, old: usize, new: usize };

    /// Prints a `GATE` line per breach; returns how many.
    fn judge(g: Gate, w: *Io.Writer, sizes: []const Size, build_ms: struct { batches: u32, old: u64, new: u64 }, slowest_new: Slow) !u32 {
        var n: u32 = 0;
        var old_total: usize = 0;
        var new_total: usize = 0;
        for (sizes) |s| {
            old_total += s.old;
            new_total += s.new;
            if (@as(f64, @floatFromInt(s.new)) > g.ratio * @as(f64, @floatFromInt(s.old))) {
                n += 1;
                try w.print("GATE {s}: device text {d} B, over {d:.1}x the old {d} B (F7)\n", .{ s.rel, s.new, g.ratio, s.old });
            }
            if (s.new > g.max_bytes) {
                n += 1;
                try w.print("GATE {s}: device text {d} B, over {d} B (F7)\n", .{ s.rel, s.new, g.max_bytes });
            }
        }
        if (2 * new_total > old_total) {
            n += 1;
            try w.print("GATE total: device text {d} B, over half the old {d} B (F7)\n", .{ new_total, old_total });
        }
        // Unmeasured is no pass: a run whose every batch came from the
        // cache compares nothing (`--codegen-cache` to an empty directory).
        if (build_ms.batches == 0) {
            n += 1;
            try w.print("GATE build: no batch built both sides (each came from the library cache), so F8 is not measured; rerun with an empty -Dcodegen-cache\n", .{});
        } else if (build_ms.new > build_ms.old) {
            n += 1;
            try w.print("GATE build: new {d} ms, over the old {d} ms, over {d} batches both sides built (F8)\n", .{ build_ms.new, build_ms.old, build_ms.batches });
        }
        if (slowest_new.ms > g.batch_ms) {
            n += 1;
            try w.print("GATE batch: a new-side build took {d} ms, over {d} ms; its biggest device {s} ({d} B) (F8)\n", .{ slowest_new.ms, g.batch_ms, slowest_new.rel, slowest_new.bytes });
        }
        return n;
    }
};

test "Gate: every breach is named, and nothing under the limits is" {
    var out: Io.Writer.Allocating = .init(std.testing.allocator);
    defer out.deinit();
    const ok = [_]Gate.Size{ .{ .rel = "a.va", .old = 1000, .new = 400 }, .{ .rel = "b.va", .old = 1000, .new = 500 } };
    try std.testing.expectEqual(@as(u32, 0), try (Gate{}).judge(&out.writer, &ok, .{ .batches = 1, .old = 10, .new = 9 }, .{ .rel = "a.va", .bytes = 400, .ms = 9_000 }));
    try std.testing.expectEqualStrings("", out.written());
    const bad = [_]Gate.Size{ .{ .rel = "big.va", .old = 1 << 20, .new = (1 << 20) + 1 }, .{ .rel = "x.va", .old = 100, .new = 151 } };
    // big.va: over 1 MiB (not over 1.5x); x.va: over 1.5x; the total; the
    // build; the batch: five lines.
    try std.testing.expectEqual(@as(u32, 5), try (Gate{}).judge(&out.writer, &bad, .{ .batches = 1, .old = 10, .new = 11 }, .{ .rel = "big.va", .bytes = 1 << 20, .ms = 10_001 }));
    try std.testing.expect(std.mem.find(u8, out.written(), "GATE x.va") != null);
    try std.testing.expect(std.mem.find(u8, out.written(), "GATE big.va") != null);
    // No batch built both sides: F8 unmeasured fails, never passes.
    try std.testing.expectEqual(@as(u32, 1), try (Gate{}).judge(&out.writer, &ok, .{ .batches = 0, .old = 0, .new = 0 }, .{ .rel = "", .bytes = 0, .ms = 0 }));
}

/// `dyn.zig`'s `masks_cap`: 1 + the most unknowns a u64 mask holds.
const masks_cap = 65;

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

/// Builds one library of `group`'s old and new devices, loads it, and
/// compares each fixture's two at `points` points; a disagreement goes to
/// `whys`.
fn runBatch(gpa: Allocator, arena: Allocator, io: Io, qs: *[2]link.Queue, work: []const u8, batch: u32, group: []const Ready, rulings: *settle.Rulings, decls: *Decls, tally: *Tally, whys: *std.StringArrayHashMapUnmanaged([]const u8)) !void {
    tally.compared += @intCast(group.len);
    const dir = try arena.print("{s}/b{d}", .{ work, batch });
    try Io.Dir.cwd().createDirPath(io, dir);
    defer if (!options.codegen_keep) Io.Dir.cwd().deleteTree(io, dir) catch {};
    const contract = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "lib", "contract.zig" });
    const kernels = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "lib", "std", "kernels.zig" });
    const dyn = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "tests", "differential", "codegen", "dyn.zig" });
    var index: Io.Writer.Allocating = .init(arena);
    for (group, 0..) |r, k| {
        for ([3][]const u8{ "o", "n", "v" }, [3]?[]const u8{ r.old, r.new, r.ver }) |side, text| if (text) |t|
            try Io.Dir.cwd().writeFile(io, .{ .sub_path = try arena.print("{s}/{s}{d}.zig", .{ dir, side, k }), .data = t });
        try index.writer.print("{d} {s}\n", .{ k, r.rel });
        tally.old_bytes += r.old.len;
        tally.new_bytes += r.new.len;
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
        // Both sides built, not copied from the cache: the batch's times
        // compare (`-Dcodegen-gate`'s F8).
        var fresh = true;
        if (options.codegen_cache != null) {
            const cache_after = cacheEntries(io, options.codegen_cache);
            var ok_count: u32 = 0;
            if (builds[0].built == .ok) ok_count += 1;
            if (builds[1].built == .ok) ok_count += 1;
            const new_entries = cache_after -| cache_before;
            const misses = @min(new_entries, ok_count);
            tally.cache_misses += misses;
            tally.cache_hits += ok_count - misses;
            fresh = misses == 2;
        }
        if (fresh) {
            tally.fresh_old_ns += builds[0].elapsed_ns;
            tally.fresh_new_ns += builds[1].elapsed_ns;
            tally.fresh_batches += 1;
            var in_batch: u32 = 0;
            for (left) |l| in_batch += @intFromBool(l);
            try tally.fresh.append(arena, .{ .rel = builds[0].biggest_rel, .devices = in_batch, .old_ms = builds[0].elapsed_ns / std.time.ns_per_ms });
        }
        tally.old_ns += builds[0].elapsed_ns;
        tally.new_ns += builds[1].elapsed_ns;
        try tally.slow.append(arena, .{ .rel = builds[0].biggest_rel, .bytes = builds[0].biggest, .ms = builds[0].elapsed_ns / std.time.ns_per_ms });
        try tally.slow.append(arena, .{ .rel = builds[1].biggest_rel, .bytes = builds[1].biggest, .ms = builds[1].elapsed_ns / std.time.ns_per_ms });
        if (builds[1].elapsed_ns / std.time.ns_per_ms > tally.slowest_new.ms) tally.slowest_new = tally.slow.items[tally.slow.items.len - 1];
        // Old first, same as the serial loop's iteration order: when old
        // fails and is not attributable to a device, the whole batch fails
        // off its report alone and new's result (already built, same as
        // old used to sometimes build for nothing when new alone failed)
        // is discarded unread, exactly as the serial `break` discarded it.
        var failed = false;
        switch (builds[0].built) {
            .ok => |lp| paths[0] = try arena.dupe(u8, lp),
            .failed => |rep| {
                if (!try blame(arena, rep, group, left, whys)) {
                    var text: Io.Writer.Allocating = .init(arena);
                    try rep.renderToWriter(.{}, &text.writer);
                    for (group, left) |r, l| if (l) try whys.put(arena, r.rel, try arena.print("the batch does not build: {s}", .{text.written()}));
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
                if (!try blame(arena, rep, group, left, whys)) {
                    var text: Io.Writer.Allocating = .init(arena);
                    try rep.renderToWriter(.{}, &text.writer);
                    for (group, left) |r, l| if (l) try whys.put(arena, r.rel, try arena.print("the batch does not build: {s}", .{text.written()}));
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
            var rn = r;
            if (nu[0] != nu[1]) {
                const names = [2]Drop.NameFn{
                    libs[0].lookup(Drop.NameFn, try arena.printSentinel("cg_o{d}_u_name", .{k}, 0)).?,
                    libs[1].lookup(Drop.NameFn, try arena.printSentinel("cg_n{d}_u_name", .{k}, 0)).?,
                };
                const ru = if (rn.ruled) |*x| x else null;
                const why = if (ru) |x| try Drop.resolve(arena, x, nu, names) else "no ruling drops them";
                if (why) |w| {
                    try whys.put(arena, r.rel, try arena.print("the unknowns differ: old {d}, new {d}: {s}", .{ nu[0], nu[1], w }));
                    continue;
                }
                // `num_ports` is host-visible ABI: the new count is the old
                // less the dropped unknowns that were ports.
                const PortsFn = *const fn () callconv(.c) u32;
                const ports = [2]u32{ libs[0].lookup(PortsFn, try arena.printSentinel("cg_o{d}_ports", .{k}, 0)).?(), libs[1].lookup(PortsFn, try arena.printSentinel("cg_n{d}_ports", .{k}, 0)).?() };
                if (Drop.portsDiffer(ports, ru.?.gone)) |want| {
                    try whys.put(arena, r.rel, try arena.print("num_ports: old {d} less the dropped ports is {d}, new {d}", .{ ports[0], want, ports[1] }));
                    continue;
                }
            }
            // The OSDI host tables the new device carries are the ones the
            // host derives (`Tables(D).literal_error`, lib/osdi_dyn/tables.zig).
            const LiteralFn = *const fn () callconv(.c) ?[*:0]const u8;
            if (libs[1].lookup(LiteralFn, try arena.printSentinel("cg_n{d}_literal", .{k}, 0)).?()) |m| {
                try whys.put(arena, r.rel, try arena.print("carried host table: {s}", .{std.mem.span(m)}));
                continue;
            }
            const old_site = libs[0].lookup(SiteFn, try arena.printSentinel("cg_o{d}_site", .{k}, 0)).?;
            if (rn.ruled) |*ru| if (ru.drops.len != 0) {
                ru.nargs = try siteArgs(arena, old_site);
            };
            const new_site = libs[1].lookup(SiteFn, try arena.printSentinel("cg_n{d}_site", .{k}, 0)).?;
            if (try sitesDiffer(arena, if (r.ruled) |ru| ru.drops else &.{}, old_site, new_site)) |why| {
                try whys.put(arena, r.rel, why);
                continue;
            }
            rn.new_ints = try newInts(arena, new_site);
            rn.card.n_u = nu[1];
            // §9.5 each side runs in its own empty directory, so a file a
            // device writes lands under it by its relative path.
            var cwds: Cwds = undefined;
            for (&cwds, [3][]const u8{ "o", "n", "v" }) |*c, side| {
                c.* = try arena.printSentinel("{s}/w{d}/{s}", .{ dir, k, side }, 0);
                try Io.Dir.cwd().createDirPath(io, c.*);
            }
            var seen: u32 = 0;
            var digest: [32]u8 = @splat(0);
            const isolated = try compareIsolated(arena, rn, old_fn, new_fn, ver_fn, &cwds, tally, &seen, &digest);
            if (options.codegen_golden_record.len != 0 or options.codegen_golden_against.len != 0) try tally.golden.put(arena, r.rel, digest);
            const why = isolated orelse
                try filesDiffer(arena, io, &cwds, ver_fn != null) orelse
                if (rn.ruled) |ru| try rulings.settle(arena, r.rel, ru.cited, try ru.got(arena, seen)) else null;
            const FactsFn = *const fn (*[32]u64) callconv(.c) void;
            const NameFn = *const fn (u32) callconv(.c) ?[*:0]const u8;
            var facts: [2][32]u64 = @splat(@splat(0));
            libs[0].lookup(FactsFn, try arena.printSentinel("cg_o{d}_facts", .{k}, 0)).?(&facts[0]);
            libs[1].lookup(FactsFn, try arena.printSentinel("cg_n{d}_facts", .{k}, 0)).?(&facts[1]);
            const MasksFn = *const fn (*[masks_cap]u64) callconv(.c) u32;
            var mask_buf: [2][masks_cap]u64 = undefined;
            const masks = [2][]const u64{
                mask_buf[0][0..libs[0].lookup(MasksFn, try arena.printSentinel("cg_o{d}_masks", .{k}, 0)).?(&mask_buf[0])],
                mask_buf[1][0..libs[1].lookup(MasksFn, try arena.printSentinel("cg_n{d}_masks", .{k}, 0)).?(&mask_buf[1])],
            };
            const SlotsFn = *const fn (*[ac_dyn_cap]u32) callconv(.c) u32;
            var slot_buf: [2][ac_dyn_cap]u32 = undefined;
            const slot_n = [2]u32{
                libs[0].lookup(SlotsFn, try arena.printSentinel("cg_o{d}_ac_dyn_slots", .{k}, 0)).?(&slot_buf[0]),
                libs[1].lookup(SlotsFn, try arena.printSentinel("cg_n{d}_ac_dyn_slots", .{k}, 0)).?(&slot_buf[1]),
            };
            const slots: ?[2][]const u32 = if (slot_n[0] <= ac_dyn_cap and slot_n[1] <= ac_dyn_cap) .{ slot_buf[0][0..slot_n[0]], slot_buf[1][0..slot_n[1]] } else null;
            const UseFn = *const fn (u32, *u8) callconv(.c) ?[*:0]const u8;
            const uses = [2]UseFn{
                libs[0].lookup(UseFn, try arena.printSentinel("cg_o{d}_field_use", .{k}, 0)).?,
                libs[1].lookup(UseFn, try arena.printSentinel("cg_n{d}_field_use", .{k}, 0)).?,
            };
            // ponytail: a fact indexed by unknown (`Drop.perUnknown`) is
            // not reindexed past an
            // `unknowns: old drops` ruling, so it is not compared; the values
            // it shapes are, and `Drop.check` holds the dropped ones. Every
            // other fact is compared as ever.
            if (rn.ruled) |ru| if (ru.gone.len != 0) for (&facts[0], facts[1], 0..) |*a, b, i| {
                const name = std.mem.span(libs[0].lookup(NameFn, "cg_fact_name").?(@intCast(i)) orelse break);
                if (Drop.perUnknown(name)) a.* = b;
            };
            if (why orelse try decls.factsDiffer(arena, r.rel, libs[0].lookup(NameFn, "cg_fact_name").?, facts, masks, slots) orelse try decls.fieldUseDiffer(arena, r.rel, uses)) |w|
                // A declaration difference recorded before the build stays.
                try whys.put(arena, r.rel, if (whys.get(r.rel)) |prev| try arena.print("{s}; {s}", .{ prev, w }) else w);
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
        .{ .name = "osdi_dyn", .root = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "lib", "osdi_dyn.zig" }), .deps = &.{"contract"} },
        .{ .name = "dyn", .root = dyn, .deps = &.{ "contract", "std_kernels", "osdi_dyn" } },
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
    const f: link.File = .{ .kind = .so, .work_dir = side_dir, .name = try arena.print("cg{d}{s}", .{ attempt, side }), .optimize = .fast, .backend = .llvm, .modules = mods.items, .split = .whole, .cache_dir = cache_dir };
    const t0 = Io.Clock.awake.now(io);
    result.built = try f.flush(gpa, io, q, .{ .text = bundle }, 1);
    result.elapsed_ns = @intCast(t0.durationTo(Io.Clock.awake.now(io)).toNanoseconds());
    result.biggest = biggest;
    result.biggest_rel = biggest_rel;
}

/// Records each device the compiler's report names (`o<k>.zig`/`n<k>.zig`)
/// as its fixture's disagreement and drops it from `left`; returns whether
/// the report named any.
fn blame(arena: Allocator, b: std.zig.ErrorBundle, group: []const Ready, left: []bool, whys: *std.StringArrayHashMapUnmanaged([]const u8)) !bool {
    var named = false;
    for (b.getMessages()) |m| {
        const msg = b.getErrorMessage(m);
        if (msg.src_loc == .none) continue;
        const loc = b.getSourceLocation(msg.src_loc);
        const base = std.fs.path.basename(b.nullTerminatedString(loc.src_path));
        if (base.len < 2 or (base[0] != 'o' and base[0] != 'n' and base[0] != 'v')) continue;
        const k = std.fmt.parseInt(usize, std.fs.path.stem(base)[1..], 10) catch continue;
        if (k >= group.len or !left[k]) continue;
        left[k] = false;
        named = true;
        try whys.put(arena, group[k].rel, try arena.print("the {s} device does not build: {s}:{d}: {s}", .{ switch (base[0]) {
            'o' => "old",
            'n' => "new",
            else => "versioned",
        }, base, loc.line + 1, b.nullTerminatedString(msg.msg) }));
    }
    return named;
}

/// A `codegen.rulings` `unknowns: old drops <name> ...` part: old-side
/// unknowns the new device has not. Strict, not a waiver: at every compared
/// point each dropped unknown is 0 (the input), its residual and charge are
/// exactly 0, its Jacobian rows and columns are zero (resistive and
/// reactive), and so is every small-signal table entry on its row or
/// column; the kept unknowns are then compared bit for bit, in order.
const Drop = struct {
    const NameFn = *const fn (u32) callconv(.c) ?[*:0]const u8;
    /// The noise, AC and `acDyn` tables of `dyn.zig`'s extras, n·n each.
    const tables = 9;

    /// dyn.zig's output length at |U| = `n`.
    fn outLen(n: usize) usize {
        return 2 * n + 2 * n * n + 4 + tables * n * n + 3 * n + 1;
    }

    /// Fills `ru.keep` and `ru.gone` from the two devices' `U` names: every
    /// named unknown is the old device's and not the new one's, and the
    /// old names left are the new names in order. Null when they resolve,
    /// else why not.
    fn resolve(arena: Allocator, ru: *Ruled, nu: [2]u32, names: [2]NameFn) !?[]const u8 {
        if (ru.unknown_names.len == 0) return "no ruling drops them";
        if (nu[0] != nu[1] + ru.unknown_names.len) return try arena.print("the ruling drops {d}", .{ru.unknown_names.len});
        var keep: std.ArrayList(u32) = .empty;
        var gone: std.ArrayList(u32) = .empty;
        var gone_names: std.ArrayList([]const u8) = .empty;
        var j: u32 = 0;
        for (0..nu[0]) |i| {
            const name = std.mem.span(names[0](@intCast(i)).?);
            const named = for (ru.unknown_names) |d| {
                if (std.mem.eql(u8, d, name)) break true;
            } else false;
            if (named) {
                try gone.append(arena, @intCast(i));
                try gone_names.append(arena, name);
                continue;
            }
            const there = std.mem.span(names[1](j) orelse return try arena.print("old unknown {s} has no new twin", .{name}));
            if (!std.mem.eql(u8, name, there)) return try arena.print("old unknown {s} meets new unknown {s}", .{ name, there });
            try keep.append(arena, @intCast(i));
            j += 1;
        }
        if (gone.items.len != ru.unknown_names.len) return "a dropped name is no old unknown";
        assert(j == nu[1]);
        ru.keep = keep.items;
        ru.gone = gone.items;
        ru.gone_names = gone_names.items;
        return null;
    }

    /// Whether `dyn.zig`'s fact `name` is indexed by, or counts, unknowns
    /// (`deriv_reads` is a mask over `U`; `num_ports` its leading ports).
    fn perUnknown(name: []const u8) bool {
        for ([_][]const u8{ "u_", "jac_", "q_", "lane_masks", "ac_dyn_slots", "deriv_reads", "ddx_reads", "num_ports" }) |p| if (std.mem.startsWith(u8, name, p)) return true;
        return false;
    }

    /// The new `num_ports` the old one less the `gone` unknowns among its
    /// leading ports makes, when `ports[1]` is not it; else null.
    fn portsDiffer(ports: [2]u32, gone: []const u32) ?u32 {
        var dropped: u32 = 0;
        for (gone) |d| dropped += @intFromBool(d < ports[0]);
        const want = ports[0] - dropped;
        return if (ports[1] == want) null else want;
    }

    const Miss = struct { which: usize, what: []const u8 };

    /// Whether old output `o` (|U| = `n`) holds each `gone` unknown to
    /// zero and uncoupled; the first miss, else null.
    fn check(o: []const f64, n: usize, gone: []const u32) ?Miss {
        assert(o.len == outLen(n));
        const nn = n * n;
        const q = n + nn; // the reactive rows
        const dq = 2 * n + nn; // their Jacobian
        const t0 = 2 * n + 2 * nn + 4; // the small-signal tables
        for (gone, 0..) |d, which| {
            if (o[d] != 0) return .{ .which = which, .what = "its residual is not 0" };
            if (o[q + d] != 0) return .{ .which = which, .what = "its charge is not 0" };
            for (0..n) |k| {
                if (o[n + d * n + k] != 0) return .{ .which = which, .what = "its Jacobian row is not zero" };
                if (o[n + k * n + d] != 0) return .{ .which = which, .what = "a row depends on it (its Jacobian column is not zero)" };
                if (o[dq + d * n + k] != 0) return .{ .which = which, .what = "its reactive Jacobian row is not zero" };
                if (o[dq + k * n + d] != 0) return .{ .which = which, .what = "a charge depends on it" };
                for (0..tables) |t| if (o[t0 + t * nn + d * n + k] != 0 or o[t0 + t * nn + k * n + d] != 0)
                    return .{ .which = which, .what = "a small-signal table names it" };
            }
        }
        return null;
    }

    /// `o` (|U| = `n`) onto the kept unknowns `keep` (per new unknown its
    /// old index), in `out`'s layout.
    fn project(o: []const f64, n: usize, keep: []const u32, out: []f64) void {
        const m = keep.len;
        assert(o.len == outLen(n));
        assert(out.len == outLen(m));
        assert(m < n);
        for (keep, 0..) |a, i| {
            out[i] = o[a];
            out[m + m * m + i] = o[n + n * n + a];
            for (keep, 0..) |b, j| {
                out[m + i * m + j] = o[n + a * n + b];
                out[2 * m + m * m + i * m + j] = o[2 * n + n * n + a * n + b];
                for (0..tables) |t| out[2 * m + 2 * m * m + 4 + t * m * m + i * m + j] = o[2 * n + 2 * n * n + 4 + t * n * n + a * n + b];
            }
        }
        @memcpy(out[2 * m + 2 * m * m ..][0..4], o[2 * n + 2 * n * n ..][0..4]);
        // The limiting hooks: `limit`'s x, its verdict, `seed`, `limit_writes`.
        const lo = 2 * n + 2 * n * n + 4 + tables * n * n;
        const lm = 2 * m + 2 * m * m + 4 + tables * m * m;
        out[lm + m] = o[lo + n];
        for (keep, 0..) |a, i| {
            out[lm + i] = o[lo + a];
            out[lm + m + 1 + i] = o[lo + n + 1 + a];
            out[lm + 2 * m + 1 + i] = o[lo + 2 * n + 1 + a];
        }
    }
};

test "Drop: `num_ports` is the old count less the dropped ports" {
    // Old (p, o, t, x): 3 ports, o and t dropped; x is internal.
    try std.testing.expectEqual(@as(?u32, null), Drop.portsDiffer(.{ 3, 1 }, &.{ 1, 2 }));
    // A dropped internal unknown takes no port away.
    try std.testing.expectEqual(@as(?u32, null), Drop.portsDiffer(.{ 1, 1 }, &.{2}));
    // The plant: the new device kept a dropped port in its count.
    try std.testing.expectEqual(@as(?u32, 1), Drop.portsDiffer(.{ 3, 2 }, &.{ 1, 2 }));
}

test "Drop: a dropped unknown that couples fails by name; one that is zero and alone projects" {
    // Old |U| = 3 (a, z, b), z dropped: new |U| = 2 (a, b).
    const n = 3;
    var o: [Drop.outLen(n)]f64 = @splat(0);
    o[0] = 1; // res[a]
    o[2] = 2; // res[b]
    o[n + 0 * n + 2] = 5; // d res[a]/d x[b]
    try std.testing.expectEqual(@as(?Drop.Miss, null), Drop.check(&o, n, &.{1}));
    var got: [Drop.outLen(2)]f64 = undefined;
    Drop.project(&o, n, &.{ 0, 2 }, &got);
    try std.testing.expectEqual(@as(f64, 1), got[0]);
    try std.testing.expectEqual(@as(f64, 2), got[1]);
    try std.testing.expectEqual(@as(f64, 5), got[2 + 0 * 2 + 1]);
    // The plant: res[a] depends on the dropped z.
    o[n + 0 * n + 1] = 1e-3;
    const miss = Drop.check(&o, n, &.{1}) orelse return error.TestExpectedMiss;
    try std.testing.expectEqualStrings("a row depends on it (its Jacobian column is not zero)", miss.what);
    o[n + 0 * n + 1] = 0;
    o[1] = 1e-300; // res[z] not exactly 0
    try std.testing.expect(Drop.check(&o, n, &.{1}) != null);
}

/// `compare` in a child process, so a device that stops (§4.2.4's zero
/// integer divisor reaches a safety check) is compared like a value: where
/// one side stops, every side must stop, by the same signal; the run then
/// resumes past the point in a new child, every side from a fresh instance
/// (`dyn.zig`), so each point is evaluated a bounded number of times. A
/// side that stops alone is the fixture's disagreement. Bounded: each
/// resume starts past a new point of `stops`. `seen` gets the bits of the
/// `Ruled.values` rows that occurred.
fn compareIsolated(arena: Allocator, r: Ready, old_fn: RunFn, new_fn: RunFn, ver_fn: ?RunFn, cwds: *const Cwds, tally: *Tally, seen: *u32, digest: *[32]u8) !?[]const u8 {
    const sides_n: u2 = if (ver_fn != null) 3 else 2;
    const side_names = [3][]const u8{ "old", "new", "versioned" };
    var stops: std.ArrayList(u32) = .empty;
    // P5b: each compared point's digest, in point order (every point is
    // compared by one child: a resumed child starts past the stop).
    var digests: std.ArrayList([32]u8) = .empty;
    for (0..points + 1) |_| {
        const start: u32 = if (stops.items.len == 0) 0 else stops.items[stops.items.len - 1] + 1;
        const first = try child(arena, r, old_fn, new_fn, ver_fn, cwds, stops.items, start, null, &digests);
        const stop = switch (first) {
            .done => |d| {
                tally.points += d.counts[0];
                tally.values_libm += d.counts[1];
                tally.inside += d.counts[2];
                tally.outside += d.counts[3];
                tally.fast_ulps = @max(tally.fast_ulps, d.counts[4], d.counts[5]);
                if (ver_fn != null) try tally.ulps.append(arena, .{ .rel = r.rel, .value = d.counts[4], .lane = d.counts[5] });
                tally.stops += @intCast(stops.items.len);
                // ponytail: the last child's alone; a row seen only before a
                // stop reads as not seen, which fails.
                seen.* = d.counts[6];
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
        const side: u2 = @intCast(stop.rec & 3);
        for (0..sides_n) |o| {
            if (o == side) continue;
            const other = try child(arena, r, old_fn, new_fn, ver_fn, cwds, stops.items, start, .{ .point = p, .side = @intCast(o) }, null);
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
fn child(arena: Allocator, r: Ready, old_fn: RunFn, new_fn: RunFn, ver_fn: ?RunFn, cwds: ?*const Cwds, stops: []const u32, start: u32, probe: ?Probe, digests: ?*std.ArrayList([32]u8)) !ChildRun {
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
        const why = compare(arena, r, old_fn, new_fn, ver_fn, cwds, fds[1], &counts, stops, start, probe) catch "the oracle ran out of memory";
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

/// Evaluates both devices at `points` seeded points, writing a progress
/// record to `fd` before each call; returns the first difference, or null.
fn compare(arena: Allocator, r: Ready, old_fn: RunFn, new_fn: RunFn, ver_fn: ?RunFn, cwds: ?*const Cwds, fd: i32, counts: *Counts, stops: []const u32, start: u32, probe: ?Probe) !?[]const u8 {
    const libm = for (libm_kernels) |k| {
        if (std.mem.find(u8, r.new, k) != null) break true;
    } else false;
    const n = r.card.n_u;
    // dyn.zig's `len + extras`: the rows, Jacobians and charges, then the
    // breakpoints, `stateCtl(.query)`, the noise PSDs at 3 frequencies, the AC phasors, `acDyn` at 2 and the
    // limiting hooks (`limit`'s x and verdict, `seed`, `limit_writes`).
    const rows_len = 2 * n + 2 * n * n;
    const len = rows_len + 4 + 9 * n * n + 3 * n + 1;
    const outs = [3][]f64{ try arena.alloc(f64, len), try arena.alloc(f64, len), try arena.alloc(f64, len) };
    // An `unknowns: old drops` ruling: the old device runs at its own
    // |U|, every dropped unknown at 0, and its output is checked
    // (`Drop.check`) then projected onto the new unknowns.
    const keep: []const u32 = if (r.ruled) |ru| ru.keep else &.{};
    const gone: []const u32 = if (r.ruled) |ru| ru.gone else &.{};
    const n_old: usize = n + gone.len;
    const len_old = Drop.outLen(n_old);
    const old_out = if (gone.len != 0) try arena.alloc(f64, len_old) else outs[0];
    const x_old = try arena.alloc(f64, if (gone.len != 0) n_old else 0);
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
    const pvals = try arena.alloc(f64, names.len);
    // An entry a drawn-parameter ruling names is always given: its want is
    // the card's value (`settle.DrawnParam`).
    const always = try arena.alloc(bool, names.len);
    const left_out = try arena.alloc(bool, names.len);
    for (always, r.card.names) |*kp, nm| {
        kp.* = false;
        if (r.ruled) |ru| for (ru.values) |v| if (v.drawn) |d| {
            if (std.mem.eql(u8, d.param, nm)) kp.* = true;
        };
    }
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
        // A partial card: the entries the device is given, `pnames`/`pvals`.
        const partial = given and p % partial_every == partial_at;
        var n_given: u32 = 0;
        for (names, vals, always, left_out, 0..) |nm, v, ruled_entry, *out, e| {
            out.* = !given or (partial and !ruled_entry and (p / partial_every) >> @intCast(e % partial_bits) & 1 == 0);
            if (out.*) continue;
            pnames[n_given] = nm;
            pvals[n_given] = v;
            n_given += 1;
        }
        // A given point's card is never empty: the host gives a card to
        // start a sub-task (dyn.zig's `analog_initial`, §8.2), and an empty
        // one would continue the last with a changed model.
        if (partial and n_given == 0 and names.len != 0) {
            left_out[0] = false;
            pnames[0] = names[0];
            pvals[0] = vals[0];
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
            if (pr.side == 0 and gone.len != 0) {
                @memset(x_old, 0.0);
                for (keep, x) |o, v| x_old[o] = v;
                _ = fns[0].?(pnames.ptr, pvals.ptr, n_given, x_old.ptr, @intCast(n_old), t, step, old_out.ptr, @intCast(len_old), says[0].ptr, say_cap, &say_lens[0]);
            } else _ = fns[pr.side].?(pnames.ptr, pvals.ptr, n_given, x.ptr, n, t, step, outs[pr.side].ptr, @intCast(len), says[pr.side].ptr, say_cap, &say_lens[pr.side]);
            return null;
        };
        if (gone.len != 0) {
            @memset(x_old, 0.0);
            for (keep, x) |o, v| x_old[o] = v;
        }
        for (fns[0..sides_n], outs[0..sides_n], ([3][]const u8{ "old", "new", "versioned" })[0..sides_n], 0..) |f, out_new, side, s| {
            const rec: u32 = @intCast(p << 2 | s);
            _ = std.os.linux.write(fd, @ptrCast(&rec), 4);
            enter(cwds, s);
            const wide = s == 0 and gone.len != 0;
            const out = if (wide) old_out else out_new;
            const rc = if (wide)
                f.?(pnames.ptr, pvals.ptr, n_given, x_old.ptr, @intCast(n_old), t, step, out.ptr, @intCast(len_old), says[s].ptr, say_cap, &say_lens[s])
            else
                f.?(pnames.ptr, pvals.ptr, n_given, x.ptr, n, t, step, out.ptr, @intCast(len), says[s].ptr, say_cap, &say_lens[s]);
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
        if (gone.len != 0) {
            if (Drop.check(old_out, n_old, gone)) |w| return try arena.print("point {d}: {s}: the ruling drops it, and {s}", .{ p, r.ruled.?.gone_names[w.which], w.what });
            Drop.project(old_out, n_old, keep, outs[0]);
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
            markCells(r.new_ints, b, kinds);
            for (a, b, kinds[0..b.len], 0..) |va, vb, kind, i| {
                // The new side's int mask, which the old side does not have.
                if (kind == .mask) continue;
                const int = kind == .int or kind == .status_int;
                // An integer is held to its exact value, never an ulp off.
                if (int and exactInt(va, @bitCast(vb))) continue;
                if (!int and ulps.sameBits(va, vb)) continue;
                const apart = if (int) std.math.maxInt(u64) else ulps.apart(va, vb);
                if (libm and apart <= libm_ulps) continue;
                if (s == 2 and inside and apart <= fast_ulps) continue;
                if (r.ruled) |*ru| if (ru.settles(i, va, vb, int, r.card.names, vals)) |bit| {
                    counts[6] |= bit;
                    continue;
                };
                const side = if (s == 1) "new" else "versioned";
                const what = if (kind == .status_real or kind == .status_int) "status (§9.7.3) record" else "display record";
                say_why = if (int)
                    try arena.print("point {d}: {s} value {d}: old {e}, {s} {d}", .{ p, what, i, va, side, @as(i64, @bitCast(vb)) })
                else
                    try arena.print("point {d}: {s} value {d}: old {e}, {s} {e}", .{ p, what, i, va, side, vb });
                break :sides;
            }
        };
        // P5b: the point's golden digest, from a primary child only (a
        // probe replays a point another child already hashed).
        if (probe == null) {
            const d = pointDigest(outs[1], says[1][0..say_lens[1]]);
            var rec: [9]u32 = undefined;
            rec[0] = digest_mark;
            for (rec[1..], 0..) |*word, k| word.* = std.mem.readInt(u32, d[4 * k ..][0..4], .little);
            _ = std.os.linux.write(fd, @ptrCast(&rec), @sizeOf(@TypeOf(rec)));
        }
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
        var ints: ?[*]const bool = null;
        const a = old(i, &la, &nargs, &ints);
        if (dropped < drops.len and drops[dropped] == i) {
            if (a == null) return try arena.print("its ruling drops display site {d}, which the old device does not have", .{i});
            dropped += 1;
            continue;
        }
        const b = new(i - dropped, &lb, &nargs, &ints);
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
    var ints: ?[*]const bool = null;
    // One pass per site; a device has finitely many.
    while (site(@intCast(out.items.len), &len, &nargs, &ints) != null) try out.append(arena, nargs);
    return out.items;
}

/// Per §9.4 site of a device, one flag per value its records carry, set
/// where the value is an i64's bits.
fn newInts(arena: Allocator, site: SiteFn) ![]const []const bool {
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

/// Labels each cell of `say`, the new side's records (sites per
/// `new_ints`) and its status record (`-1`, code, 4 arguments, mask); a
/// site past the table ends the walk (its cells stay real).
fn markCells(new_ints: []const []const bool, say: []const f64, kinds: []Cell) void {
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
        if (site >= new_ints.len or at + 1 + new_ints[site].len > say.len) return;
        for (kinds[at + 1 ..][0..new_ints[site].len], new_ints[site]) |*k, int| k.* = if (int) .int else .real;
        at += 1 + new_ints[site].len;
    }
}

/// Whether old record value `v` is integer `n` exactly: the old device
/// rounds a 64-bit integer to an f64, so past 2^53 it may not be.
fn exactInt(v: f64, n: i64) bool {
    return v == @trunc(v) and @abs(v) < 0x1p63 and @as(i64, @intFromFloat(v)) == n;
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

/// `codegen.decls`: the contract declarations one side makes and the other
/// does not (`<name> old-only|new-only <card>`), or whose values differ
/// where both make them (`<name> value <card>`), across the corpus; each
/// line keyed by its first two words; a name `*<suffix>` covers every name
/// ending in `<suffix>`. A difference no line names is its
/// fixture's disagreement; a line no fixture shows fails an unfiltered run.
const Decls = struct {
    listed: std.StringArrayHashMapUnmanaged(void),
    seen: std.StringHashMapUnmanaged(void) = .empty,

    fn read(arena: Allocator, io: Io) !Decls {
        const path = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "tests/differential/codegen.decls" });
        const text = try Io.Dir.cwd().readFileAlloc(io, path, arena, .limited(1 << 20));
        var d: Decls = .{ .listed = .empty };
        var lines = std.mem.splitScalar(u8, text, '\n');
        while (lines.next()) |line| {
            if (line.len == 0 or line[0] == '#') continue;
            var words = std.mem.splitScalar(u8, line, ' ');
            // `<fixture> <name> value <card>`: one fixture's difference.
            const fixture = std.mem.findScalar(u8, words.first(), '/') != null;
            if (!fixture) words.reset();
            _ = words.next().?; // the name
            const kind = words.next() orelse return error.DeclsLineHasNoKind;
            const known = for ([_][]const u8{ "old-only", "new-only", "value" }) |k| {
                if (std.mem.eql(u8, kind, k)) break true;
            } else false;
            if (!known) return error.DeclsLineHasNoKind;
            if (words.rest().len == 0) return error.ListLineHasNoReason;
            try d.listed.put(arena, line[0 .. words.index.? - 1], {});
        }
        return d;
    }

    /// Why the name sets `old` and `new` (sorted, unique) disagree past
    /// the listed differences, or null.
    fn differ(d: *Decls, arena: Allocator, rel: []const u8, old: []const []const u8, new: []const []const u8) !?[]const u8 {
        var why: std.ArrayList(u8) = .empty;
        var i: usize = 0;
        var j: usize = 0;
        while (i < old.len or j < new.len) {
            assert(i + j < old.len + new.len);
            const order: std.math.Order = if (i == old.len) .gt else if (j == new.len) .lt else std.mem.order(u8, old[i], new[j]);
            if (order == .eq) {
                i += 1;
                j += 1;
                continue;
            }
            const name, const side = if (order == .lt) .{ old[i], "old-only" } else .{ new[j], "new-only" };
            if (order == .lt) i += 1 else j += 1;
            if (order == .gt and setupEntry(name)) continue;
            try d.judge(arena, &why, rel, name, side);
        }
        assert(i == old.len);
        assert(j == new.len);
        return if (why.items.len == 0) null else why.items;
    }

    /// Why two devices' `facts` (`dyn.zig`, 0 for undeclared) disagree
    /// where both declare a fact, past the listed ones, or null. A
    /// `deriv_reads` or `jac_pattern` whose new mask holds every bit of the
    /// old (`masks`, `dyn.zig`'s `cg_<dev>_masks`) passes by itself: the
    /// new device then computes every lane the old one does; so does a
    /// `sim_reads` or `limit_sim_reads` that sets every bit the old sets. The other
    /// direction is how an undeclared lane reads as a wrong number (D1).
    /// `ac_dyn_slots` likewise when the new list holds every old slot
    /// (`slots`, `dyn.zig`'s `cg_<dev>_ac_dyn_slots`): `acDyn`'s values on
    /// every slot are compared at two frequencies besides (NX3).
    fn factsDiffer(d: *Decls, arena: Allocator, rel: []const u8, name_of: *const fn (u32) callconv(.c) ?[*:0]const u8, facts: [2][32]u64, masks: [2][]const u64, slots: ?[2][]const u32) !?[]const u8 {
        var why: std.ArrayList(u8) = .empty;
        for (facts[0], facts[1], 0..) |a, b, i| {
            if (a == 0 or b == 0 or a == b) continue;
            const name = std.mem.span(name_of(@intCast(i)) orelse unreachable); // unreachable: a nonzero fact has a name
            if (newCovers(name, masks)) continue;
            if (std.mem.eql(u8, name, "ac_dyn_slots")) if (slots) |sl| if (slotsCover(sl[0], sl[1])) continue;
            // A `SimReads` set bit is always legal: the new reads hold the old.
            if ((std.mem.eql(u8, name, "sim_reads") or std.mem.eql(u8, name, "limit_sim_reads")) and a & ~b == 0) continue;
            try d.judge(arena, &why, rel, name, "value");
        }
        return if (why.items.len == 0) null else why.items;
    }

    /// Why the new device's `field_use` (`dyn.zig`'s `cg_<dev>_field_use`)
    /// clears a bit the old one sets on an `Instance` field both name, or
    /// null. A set bit is always legal (a superset, `contract.FieldUse`); a
    /// clear one a host trusts, so the new set must hold the old. A field
    /// one side lacks is a layout difference, not judged here.
    fn fieldUseDiffer(d: *Decls, arena: Allocator, rel: []const u8, uses: [2]*const fn (u32, *u8) callconv(.c) ?[*:0]const u8) !?[]const u8 {
        var why: std.ArrayList(u8) = .empty;
        var old_bits: u8 = 0;
        var i: u32 = 0;
        // One pass per old field; an `Instance` has far fewer than 2^16.
        while (uses[0](i, &old_bits)) |old_name| : (i += 1) {
            assert(i < 1 << 16);
            var new_bits: u8 = 0;
            var j: u32 = 0;
            const found = while (uses[1](j, &new_bits)) |new_name| : (j += 1) {
                if (std.mem.orderZ(u8, old_name, new_name) == .eq) break true;
            } else false;
            if (found and old_bits & ~new_bits != 0) try d.judge(arena, &why, rel, try arena.print("field_use {s}", .{std.mem.span(old_name)}), "value");
        }
        return if (why.items.len == 0) null else why.items;
    }

    fn judge(d: *Decls, arena: Allocator, why: *std.ArrayList(u8), rel: []const u8, name: []const u8, kind: []const u8) !void {
        const key = try arena.print("{s} {s}", .{ name, kind });
        if (d.listed.contains(key)) return d.seen.put(arena, key, {});
        const own = try arena.print("{s} {s}", .{ rel, key });
        if (d.listed.contains(own)) return d.seen.put(arena, own, {});
        // A line `*<suffix> <kind>` covers every per-device name ending so
        // (`*__sec`: a filter's cascade coefficients, named by module).
        for (d.listed.keys()) |k| if (k[0] == '*' and std.mem.endsWith(u8, key, k[1..])) return d.seen.put(arena, k, {});
        if (why.items.len != 0) try why.appendSlice(arena, "; ");
        try why.print(arena, "declaration {s}: {s}", .{ name, kind });
    }
};

/// Whether every slot of `old` is in `new` (both ascending).
fn slotsCover(old: []const u32, new: []const u32) bool {
    var j: usize = 0;
    for (old) |s| {
        while (j < new.len and new[j] < s) j += 1;
        if (j == new.len or new[j] != s) return false;
    }
    return true;
}

test slotsCover {
    try std.testing.expect(slotsCover(&.{ 2, 5, 8 }, &.{ 2, 5, 6, 7, 8 }));
    try std.testing.expect(!slotsCover(&.{ 5, 10, 15, 20 }, &.{ 5, 10, 15 }));
    try std.testing.expect(slotsCover(&.{}, &.{1}));
}

/// Whether `name` is `deriv_reads` or `jac_pattern` and the new side's
/// value holds every bit of the old's. `masks` per side (`dyn.zig`
/// `masks`): `deriv_reads` then the `jac_pattern` rows, empty when a side
/// declares either one past 64 unknowns or not at all.
fn newCovers(name: []const u8, masks: [2][]const u64) bool {
    const old, const new = masks;
    if (old.len == 0 or old.len != new.len) return false;
    const range: [2]usize = if (std.mem.eql(u8, name, "deriv_reads")) .{ 0, 1 } else if (std.mem.eql(u8, name, "jac_pattern")) .{ 1, old.len } else return false;
    for (old[range[0]..range[1]], new[range[0]..range[1]]) |o, n| if (o & ~n != 0) return false;
    return true;
}

test newCovers {
    const old = [_]u64{ 0b011, 0b01, 0b10 };
    try std.testing.expect(newCovers("deriv_reads", .{ &old, &.{ 0b111, 0b01, 0b10 } }));
    try std.testing.expect(!newCovers("deriv_reads", .{ &old, &.{ 0b101, 0b11, 0b11 } }));
    try std.testing.expect(newCovers("jac_pattern", .{ &old, &.{ 0b001, 0b11, 0b10 } }));
    try std.testing.expect(!newCovers("jac_pattern", .{ &old, &.{ 0b111, 0b01, 0b00 } }));
    try std.testing.expect(!newCovers("q_site_pattern", .{ &old, &old }));
    try std.testing.expect(!newCovers("deriv_reads", .{ &.{}, &.{} }));
}

/// Whether `name` is one of the new device's setup entry points (CP4,
/// research/plan/codegen-perf.md): `Setup`, `setup`, `setup_simparams`.
/// New-only, they are the safe direction for every fixture: an added entry
/// point a host calls once per Model row, holding card-only values `eval`
/// would otherwise recompute, and this step already holds `eval`'s rows,
/// Jacobians and charges bit for bit with `setup` called. Old-only is not
/// covered: the new device would lose the old's hoisting.
fn setupEntry(name: []const u8) bool {
    for ([_][]const u8{ "Setup", "setup", "setup_simparams" }) |e| if (std.mem.eql(u8, name, e)) return true;
    return false;
}

test setupEntry {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    var d: Decls = .{ .listed = .empty };
    try std.testing.expectEqual(null, try d.differ(arena, "f.va", &.{"eval"}, &.{ "Setup", "eval", "setup", "setup_simparams" }));
    try std.testing.expectEqualStrings("declaration Setup: old-only", (try d.differ(arena, "f.va", &.{ "Setup", "eval" }, &.{"eval"})).?);
    try std.testing.expectEqualStrings("declaration setupInstance: new-only", (try d.differ(arena, "f.va", &.{"eval"}, &.{ "eval", "setupInstance" })).?);
}

/// The fixture paths a list file names (`<path> <reason>` lines, `#`
/// comments).
fn readList(arena: Allocator, io: Io, rel: []const u8) !std.StringHashMapUnmanaged([]const u8) {
    const path = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), rel });
    const text = try Io.Dir.cwd().readFileAlloc(io, path, arena, .limited(1 << 22));
    var set: std.StringHashMapUnmanaged([]const u8) = .empty;
    var lines = std.mem.splitScalar(u8, text, '\n');
    while (lines.next()) |line| {
        if (line.len == 0 or line[0] == '#') continue;
        const sp = std.mem.findScalar(u8, line, ' ') orelse return error.ListLineHasNoReason;
        try set.put(arena, line[0..sp], line[sp + 1 ..]);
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
    try std.testing.expectEqual(@as(?u32, 1), r.settles(1, 0.0, -0.0, false, &.{}, &.{}));
    try std.testing.expectEqual(@as(?u32, null), r.settles(1, -0.0, 0.0, false, &.{}, &.{})); // the other way round
    try std.testing.expectEqual(@as(?u32, null), r.settles(2, 0.0, -0.0, false, &.{}, &.{})); // another value
    try std.testing.expectEqual(@as(?u32, null), r.settles(1, 1.0, -0.0, false, &.{}, &.{})); // another old value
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

test "Ruled: a drawn-parameter value is the point's card value, or its == flag" {
    // Oracle: by hand. The point draws p2 = 1.25; the old side folded the
    // default 1, so its value 5 is 1 and its flag (value 7) 1.
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const r: Ruled = try .parse(arena_state.allocator(), "value 5: old 1e0, new param p2; value 7: old 1e0, new param p2 == 1", &.{"5.3.2"});
    const names = [_][:0]const u8{ "p1", "p2" };
    const vals = [_]f64{ 1, 1.25 };
    try std.testing.expectEqual(@as(?u32, 1), r.settles(5, 1, 1.25, false, &names, &vals));
    try std.testing.expectEqual(@as(?u32, null), r.settles(5, 1, 1.5, false, &names, &vals)); // not the drawn value
    try std.testing.expectEqual(@as(?u32, null), r.settles(5, 1, 1.25, false, names[0..1], vals[0..1])); // no p2 on the card
    try std.testing.expectEqual(@as(?u32, 2), r.settles(7, 1, @bitCast(@as(i64, 0)), true, &names, &vals));
    try std.testing.expectEqual(@as(?u32, null), r.settles(7, 1, @bitCast(@as(i64, 1)), true, &names, &vals)); // the default's flag
}

test "an integer record value is held to its exact i64; a ruling spells it as an integer" {
    // Oracle: by hand. 64'h4142434445464748 = 4702394921427289928, which
    // the old device rounds to the f64 4702394921427290112 (2^62's ulp is
    // 1024); 2^53 + 1 likewise rounds to 2^53.
    const n: i64 = 4702394921427289928;
    const rounded: f64 = @floatFromInt(n);
    try std.testing.expect(!exactInt(rounded, n));
    try std.testing.expect(exactInt(3.0, 3));
    try std.testing.expect(!exactInt(0x1p53, (1 << 53) + 1));
    try std.testing.expect(!exactInt(std.math.nan(f64), 0));
    try std.testing.expect(!exactInt(std.math.inf(f64), std.math.maxInt(i64)));
    // Site 0 carries a real then an integer, site 1 nothing.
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
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const r: Ruled = try .parse(arena_state.allocator(), "value 2: old 4.70239492142729e18, new 4702394921427289928", &.{"9.4.3"});
    try std.testing.expectEqual(@as(?u32, 1), r.settles(2, rounded, @bitCast(n), true, &.{}, &.{}));
    try std.testing.expectEqual(@as(?u32, null), r.settles(2, rounded, rounded, true, &.{}, &.{}));
}

test "citedBy: a fixture with no `//! lrm` line cites the clauses its comments name" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    try std.testing.expectEqualSlices(u8, "4.3.2", (try citedBy(arena, "// §4.3.2 hyperbolic, as §4.3.\nmodule m; // §9.9\n"))[0]);
    try std.testing.expectEqual(@as(usize, 2), (try citedBy(arena, "// §4.3.2 hyperbolic, as §4.3.\nmodule m; // §9.9\n")).len);
    try std.testing.expectEqual(@as(usize, 1), (try citedBy(arena, "// §4.3.2\n//! lrm 4.2.4\n")).len);
}
