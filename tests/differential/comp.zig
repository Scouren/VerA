//! The end-to-end oracle of the rewrite (`zig build diff-comp`,
//! docs/rewrite/comp.md): every conformance test under the fixture root,
//! run by `vera` and by `vera-next` with the command line the suite's own
//! harness gives it (`comp/fixture.zig`), each in a fresh directory, and
//! compared on exit status, stderr byte for byte, stdout and every file
//! written (`comp/judge.zig`). A disagreement is a line of `comp.xfail`
//! (`<path> <owner>: <reason>`, covering it only while that owner's
//! difference is the first; a -j1/-jN difference is never covered), or a ruling of `comp.rulings` (`<path>
//! <clause>`: the old side is wrong and the new one agrees with the
//! fixture's own verdict, its `//! reject` or its gold). A fixture whose
//! input needs a backend `vera-next` has not got (exit status 126) is
//! compared no further: its line names the backend. A listed fixture that
//! agrees, or that is not in the corpus, fails the run until its line goes.
//! Determinism: `-Dcomp-j1=N` fixtures' new side runs again at `--jobs=1`
//! and must write the same bytes as at the CPU count.
//! `-Dcomp-filter=` runs a subset (`|` between alternatives); `-Dcomp-rebaseline`
//! writes every disagreement to `zig-out/<list>.xfail.new` instead of failing.
//! The `.v` backends' runs (`v_options`: diff-digital-exe, diff-rtlil,
//! diff-digital-device) take every `.v` fixture through `--emit-exe` (then
//! the binary it built), `--emit-rtlil` or `--check` in place of `--run`,
//! each against its own list (`tests/differential/<name>.xfail`) and
//! rulings (`<name>.rulings`); a `--check` ruling's tiebreaker runs the
//! device the new side builds (`comp/device.zig`).
//! List `native` is no comparison with `vera`: each `.v` fixture's
//! `--emit-exe` binary runs twice, as built (its native step) and with
//! `VERA_INTERPRET=1` (the interpreter alone), and the two runs must agree
//! byte for byte (docs/rewrite/digital.md step 2). diff-digital-exe grades
//! it in the same pass (`v_run.native`): the binary it builds for the
//! comparison with `vera` is the one both runs need, so it is built once
//! and each list is reported on its own; `diff-native` is that step's alias.
//! The old driver's runs (`vera` is a frozen reference: `oldRun`), the
//! new driver's (`newRun`, keyed on `vera-next`'s own bytes, so any change
//! to the compiler misses) and
//! diff-digital-device's tiebreaker verdicts are memoized across runs
//! (`comp/memo.zig`, `comp/device.zig`) under the global Zig cache's
//! `vera-comp-memo/`, each memo within its byte budget;
//! `-Dcomp-memo=false` or `VERA_COMP_MEMO=0` turns the memos off.
//! The old driver also gets `--unknown-bound=` the new compiler's default
//! box (`old_bound_flag`), so both W0650 rules read the same probe bound.
//! No LRM clause: this checks VerA's rewrite against VerA.
//!
//! Contents: tests only.

const std = @import("std");
const Io = std.Io;
const Allocator = std.mem.Allocator;
const assert = std.debug.assert;
const options = @import("comp_options");
const repo_env = @import("repo_env");
/// Which run this is: `flag` replaces a `.v` fixture's `--run`/`--elab`
/// ("" for diff-comp itself), `name` is its xfail list's, and `native`
/// says it grades list `native` in the same pass.
const v_run = @import("v_options");
const fixture = @import("comp/fixture.zig");
const judge = @import("comp/judge.zig");
const device = @import("comp/device.zig");
const yosys = @import("comp/yosys.zig");
const memo = @import("comp/memo.zig");
const vpi = @import("comp/vpi.zig");
/// The old driver's own build options (its version, `-Dlanguage`): part
/// of the old-side memo's key.
const vera_build = @import("vera_build");
const Fixture = fixture.Fixture;
/// The probe bound the old driver runs at: the new compiler's default box
/// (`Air.Float.default_unknown_bound`, lib/TODO.md §11.9). `vera` leaves a
/// probe unbounded unless told, so without it the two W0650 rules read
/// different inputs (research/plan/diag-text.md Z1).
const old_bound_flag = std.fmt.comptimePrint("--unknown-bound={d}", .{@import("air").Float.default_unknown_bound});

/// One fixture's outcome.
const Outcome = union(enum) {
    pending,
    agree,
    /// The backend `vera-next` named.
    not_built: []const u8,
    differ: struct { owner: []const u8, why: []const u8 },
    /// `--jobs=1` wrote other bytes than the CPU count did.
    nondeterministic: []const u8,
    /// A `comp.rulings` line settled the difference: the old side is wrong
    /// and the new one meets the fixture's own verdict.
    ruled: []const u8,
    /// diff-rtlil: both built, and Yosys proves the two RTLIL texts
    /// equivalent (`comp/yosys.zig`).
    equivalent,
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
    /// List `native`'s outcomes when this pass grades it (`v_run.native`),
    /// else empty.
    native: []Outcome,
    /// `fixtures[0..main_len]` are the run's own list's; the rest are list
    /// `native`'s generated fixtures (`addGenerated`).
    main_len: u32,
    work: []const u8,
    exe_old: []const u8,
    exe_new: []const u8,
    /// Every `j1_every`-th compared fixture runs again at `--jobs=1`.
    j1_every: u32,
    lock: std.Io.Mutex = .init,
    failed: ?anyerror = null,
    /// `comp.rulings`: fixture to the clause that settles it.
    rulings: std.StringHashMapUnmanaged([]const u8),
    memos: Memos,
};

/// The run's memos (`comp/memo.zig`) and the key part each one's entries
/// share, read once per run (`openMemos`). A memo with no directory is off.
const Memos = struct {
    /// The old driver's runs (`oldRun`).
    old: memo.Memo = .{ .dir = null, .budget = old_budget },
    old_base: memo.Digest = @splat(0),
    /// The new driver's runs (`newRun`).
    new: memo.Memo = .{ .dir = null, .budget = old_budget },
    new_base: memo.Digest = @splat(0),
    /// diff-digital-device's tiebreaker verdicts (`comp/device.zig`).
    device: memo.Memo = .{ .dir = null, .budget = device_budget },
    device_base: memo.Digest = @splat(0),
};

/// Bytes the tiebreaker memo keeps: a verdict is a line of text.
const device_budget: u64 = 64 << 20;

/// Bytes the old-side memo keeps: a run's status, streams and files, KB
/// each, about 7k entries per gate.
const old_budget: u64 = 2 << 30;

/// What the old driver reads besides the fixture tree, relative to the
/// checkout: its sources (none imports a module of the rewrite), the
/// Gompute pin, and the parts of `lib/` its test benches, devices and OSDI
/// dyns compile. Not its binary: every build of it differs.
const old_inputs = [_][]const u8{
    "build.zig.zon",    "src/main.zig",        "src/cli",             "src/Compilation.zig", "src/Compilation",
    "src/elab",         "src/ir",              "src/analog",          "src/prove",           "src/codegen/device",
    "src/codegen/exe",  "src/codegen/digital", "src/codegen/verilog", "src/zigbuild",        "src/dynlib.zig",
    "lib/contract.zig", "lib/contract",        "lib/sim",             "lib/base",            "lib/diag",
    "lib/frontend",     "lib/kernels",         "lib/osdi_dyn.zig",    "lib/osdi_dyn",        "src/vpi",
};

comptime {
    assert(@sizeOf(Memos) <= 256);
    assert(old_inputs.len != 0);
}

/// A diff-rtlil ruling whose clause starts with this: old `--emit-rtlil`
/// preprocessed the design with front-end options of its own (no
/// `--protect-keys`, no IEEE 1364 macro-text warning), and the new side
/// follows the front end `--run` uses.
const front_end_ruling = "front end:";

/// A digital_exe.rulings clause whose old side is wrong only by a native
/// codegen build remark on stderr (T1, research/vbackends.md §2: outside
/// the `--emit-exe` contract — exit status, stdout, diagnostics about the
/// design, files written).
const build_remark_ruling = "build remark:";

/// A comp.rulings clause whose two sides differ only in how many times a
/// run-time warning repeats (once per internal evaluation, a count the LRM
/// does not fix). Its tiebreaker: the new side runs to the end (status 0),
/// its checks pass (`ok=1`, never `ok=0`), and every `warning: ` line the
/// old side prints is present in each of its points (`eachPointWarns`).
const warns_each_point_ruling = "warns each point:";

/// What `one` judged of a fixture: its outcome on the run's own list, and
/// on list `native` when this pass grades it (else `.pending`).
const Judged = struct { main: Outcome, native: Outcome = .pending };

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
        if (v_run.flag.len != 0 and f.lang != .verilog) continue;
        var alts = std.mem.splitScalar(u8, options.filter, '|');
        const hit = while (alts.next()) |alt| {
            if (std.mem.find(u8, f.rel, alt) != null) break true;
        } else false;
        if (hit) try picked.append(arena, f);
    }
    const main_len: u32 = @intCast(picked.items.len);
    if (v_run.native) try addGenerated(arena, io, &picked);
    const env = try arena.create(std.process.Environ.Map);
    env.* = try std.testing.environ.createMap(arena);
    // One directory per run: the four runs go in parallel under `rewrite`.
    const work = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "zig-out", "comp-work-" ++ v_run.name });
    try env.put("ZIG_LOCAL_CACHE_DIR", try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "zig-out", "comp-zig-cache" }));
    const env_interp = try arena.create(std.process.Environ.Map);
    env_interp.* = try std.testing.environ.createMap(arena);
    try env_interp.put("ZIG_LOCAL_CACHE_DIR", env.get("ZIG_LOCAL_CACHE_DIR").?);
    try env_interp.put("VERA_INTERPRET", "1");
    const outcomes = try arena.alloc(Outcome, picked.items.len);
    @memset(outcomes, .pending);
    const memos = try openMemos(arena, io, env);
    const native = try arena.alloc(Outcome, if (v_run.native) picked.items.len else 0);
    @memset(native, .pending);
    var shared: Shared = .{
        .io = io,
        .fixtures = picked.items,
        .outcomes = outcomes,
        .env = env,
        .env_interp = env_interp,
        .native = native,
        .main_len = main_len,
        .work = work,
        // Absolute: each child runs in a directory of its own.
        .exe_old = try Io.Dir.cwd().realPathFileAlloc(io, options.vera, arena),
        .exe_new = try Io.Dir.cwd().realPathFileAlloc(io, options.vera_next, arena),
        .rulings = try readRulings(arena, io),
        .memos = memos,
        .j1_every = if (options.j1_sample == 0 or v_run.flag.len != 0) std.math.maxInt(u32) else @max(1, @as(u32, @intCast(picked.items.len)) / options.j1_sample),
    };
    const t0 = Io.Clock.awake.now(io);
    const threads = try arena.alloc(std.Thread, @max(1, options.jobs));
    for (threads) |*t| t.* = try std.Thread.spawn(.{}, worker, .{&shared});
    for (threads) |t| t.join();
    if (shared.failed) |e| return e;
    Io.Dir.cwd().deleteTree(io, work) catch {};
    const secs = @divTrunc(t0.durationTo(Io.Clock.awake.now(io)).toNanoseconds(), std.time.ns_per_s);
    var failures = try report(v_run.name, arena, io, picked.items[0..main_len], outcomes[0..main_len], @intCast(secs));
    if (v_run.native) failures += try report("native", arena, io, picked.items, native, @intCast(secs));
    reportMemos(arena, io, &shared.memos);
    if (failures != 0 and !options.rebaseline) return error.DiffCompFailed;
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
        var alts = std.mem.splitScalar(u8, options.filter, '|');
        const hit = while (alts.next()) |alt| {
            if (std.mem.find(u8, rel, alt) != null) break true;
        } else false;
        if (!hit) continue;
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
        // A fixture's directories go once it is judged: kept to the run's
        // end they peaked at tens of GB of child caches (ESPice, 2026-11-26).
        for ([_][]const u8{ "n", "o", "y", "d", "r", "nb", "ob" }) |tag| {
            const dir = std.fmt.allocPrint(arena_state.allocator(), "{s}/{d}-{s}", .{ s.work, k, tag }) catch continue;
            Io.Dir.cwd().deleteTree(s.io, dir) catch {};
        }
        s.lock.lockUncancelable(s.io);
        defer s.lock.unlock(s.io);
        s.outcomes[k] = kept(out.main);
        if (v_run.native) s.native[k] = kept(out.native) else assert(out.native == .pending);
    }
}

/// `o` with its texts copied out of the worker's arena, which the next
/// fixture resets.
fn kept(o: Outcome) Outcome {
    const gpa = std.heap.smp_allocator;
    return switch (o) {
        .pending, .agree, .equivalent => o,
        .not_built => |b| .{ .not_built = gpa.dupe(u8, b) catch "?" },
        .differ => |d| .{ .differ = .{ .owner = gpa.dupe(u8, d.owner) catch "?", .why = gpa.dupe(u8, d.why) catch "?" } },
        .nondeterministic => |w| .{ .nondeterministic = gpa.dupe(u8, w) catch "?" },
        .ruled => |w| .{ .ruled = gpa.dupe(u8, w) catch "?" },
    };
}

/// Runs fixture `k` through both drivers (the new one first: a fixture
/// it cannot build costs the old side nothing). With `v_run.native`, the
/// new side's binary runs a second time, under `VERA_INTERPRET=1`, for
/// list `native`; a generated fixture (`k >= main_len`) is that list's
/// alone.
fn one(arena: Allocator, s: *Shared, k: u32) !Judged {
    const f = s.fixtures[k];
    if (f.lang == .vpi) return .{ .main = try vpiOutcome(arena, s, k, f) };
    const w_new = try std.fmt.allocPrint(arena, "{s}/{d}-n", .{ s.work, k });
    if (k >= s.main_len) {
        assert(v_run.native);
        assert(std.mem.startsWith(u8, f.rel, gen_prefix));
        const path = try std.fmt.allocPrint(arena, "{s}/tests/differential/native/{s}", .{ repo_env.repoRoot(), f.rel[gen_prefix.len..] });
        const both = try newRun(arena, s, &.{ "--emit-exe", path }, w_new, true, s.env_interp);
        return .{ .main = .pending, .native = try nativeOutcome(arena, both) };
    }
    const args = try arena.dupe([]const u8, try fixture.argv(arena, f, repo_env.fixtureRoot()));
    if (v_run.flag.len != 0) args[0] = v_run.flag;
    const exec = std.mem.eql(u8, v_run.flag, "--emit-exe");
    if (v_run.native) {
        comptime assert(std.mem.eql(u8, v_run.flag, "--emit-exe"));
        // `runTwice`'s first run is `judge.run`'s: the binary as built, under `env`.
        const both = try newRun(arena, s, args, w_new, true, s.env_interp);
        return .{ .main = try compared(arena, s, k, f, args, exec, both[0]), .native = try nativeOutcome(arena, both) };
    }
    return .{ .main = try compared(arena, s, k, f, args, exec, (try newRun(arena, s, args, w_new, exec, null))[0]) };
}

/// A VPI fixture's outcome: its application built against the new library
/// and run, then against the old one (through the old-side memo), and the
/// two runs compared. A new side that says `vpi_host: ... not built in
/// vera-vpi-next yet` is not built, named by its phrase. No -j1 resample:
/// the library takes no jobs.
fn vpiOutcome(arena: Allocator, s: *Shared, k: u32, f: Fixture) !Outcome {
    const env = s.env;
    const zig_exe = env.get("VERA_ZIG_EXE") orelse return error.NoZigExe;
    const a = try vpi.app(arena, s.io, repo_env.fixtureRoot(), f.rel);
    const new_include = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "lib/vpi/include" });
    var new = try vpi.run(arena, s.io, zig_exe, options.vpi_new_lib, new_include, a, try std.fmt.allocPrint(arena, "{s}/{d}-n", .{ s.work, k }), env);
    if (std.mem.startsWith(u8, new.stderr, "vpi_host: ")) {
        const line = new.stderr[0 .. std.mem.findScalar(u8, new.stderr, '\n') orelse new.stderr.len];
        if (std.mem.find(u8, line, " not built in vera-vpi-next yet")) |end| {
            const from = if (std.mem.find(u8, line, "`: ")) |at| at + "`: ".len else "vpi_host: ".len;
            const said = line[from..end];
            const phrase = std.mem.cutSuffix(u8, said, " is") orelse std.mem.cutSuffix(u8, said, " are") orelse said;
            return .{ .not_built = try std.fmt.allocPrint(arena, "backend vpi ({s})", .{phrase}) };
        }
    }
    var old = try vpiOld(arena, s, a, try std.fmt.allocPrint(arena, "{s}/{d}-o", .{ s.work, k }));
    const root = try std.fmt.allocPrint(arena, "{s}/", .{repo_env.fixtureRoot()});
    old.stderr = try std.mem.replaceOwned(u8, arena, old.stderr, root, "");
    new.stderr = try std.mem.replaceOwned(u8, arena, new.stderr, root, "");
    const why = (try judge.compare(arena, old, new, true)) orelse return .agree;
    if (s.rulings.get(f.rel)) |clause| {
        if (try vpiTiebreak(arena, s.io, a, new)) return .{ .ruled = clause };
        return .{ .differ = .{ .owner = v_run.name ++ ".rulings", .why = try std.fmt.allocPrint(arena, "the ruling ({s}) does not hold: the new side misses the fixture's own verdict; {s}", .{ clause, why }) } };
    }
    const built = std.mem.startsWith(u8, old.stderr, vpi.cc_failed) or std.mem.startsWith(u8, new.stderr, vpi.cc_failed);
    return .{ .differ = .{ .owner = if (built) "rw-vpi (build)" else "rw-vpi (run)", .why = why } };
}

/// The old library's run of `a`, served from the old-side memo when a run
/// with the same key stored it. The key: `Memos.old_base` (which hashes
/// `src/vpi`), "vpi", and the application's and design's paths relative
/// to the fixture root.
fn vpiOld(arena: Allocator, s: *Shared, a: vpi.App, work: []const u8) !judge.Run {
    const env = s.env;
    const zig_exe = env.get("VERA_ZIG_EXE") orelse return error.NoZigExe;
    const include = env.get("VERA_VPI_INCLUDE") orelse return error.NoVpiInclude;
    const m = &s.memos.old;
    if (m.dir == null) return vpi.run(arena, s.io, zig_exe, options.vpi_old_lib, include, a, work, env);
    const root = repo_env.fixtureRoot();
    const paths = [_][]const u8{ work, root, repo_env.repoRoot() };
    var h: memo.Hasher = .init(.{});
    h.update(&s.memos.old_base);
    h.update("vpi\x00");
    for ([_][]const u8{ a.c, a.design, a.protect_keys }) |p| {
        h.update(std.mem.cutPrefix(u8, p, root) orelse p);
        h.update("\x00");
    }
    const key = h.finalResult();
    if (m.get(arena, s.io, key)) |bytes| if (try memo.decodeRun(arena, bytes, &paths)) |r| return r;
    const r = try vpi.run(arena, s.io, zig_exe, options.vpi_old_lib, include, a, work, env);
    if (try memo.encodeRun(arena, r, &paths)) |bytes| m.put(arena, s.io, key, bytes) else _ = m.refused.fetchAdd(1, .monotonic);
    return r;
}

/// A VPI ruling's tiebreaker: the application's own verdict, as conform
/// judges it: exit 0 and stdout equal to the `.expected.txt` beside the
/// `.c`, else to its `//! stdout` lines.
fn vpiTiebreak(arena: Allocator, io: Io, a: vpi.App, new: judge.Run) !bool {
    if (new.status != 0) return false;
    const stem = a.c[0 .. a.c.len - 2];
    if (Io.Dir.cwd().readFileAlloc(io, try std.fmt.allocPrint(arena, "{s}.expected.txt", .{stem}), arena, .limited(1 << 24))) |gold|
        return std.mem.eql(u8, gold, new.stdout)
    else |_| {}
    var want: std.ArrayList(u8) = .empty;
    var lines = std.mem.splitScalar(u8, try Io.Dir.cwd().readFileAlloc(io, a.c, arena, .limited(1 << 22)), '\n');
    while (lines.next()) |raw| {
        const line = std.mem.trimEnd(u8, raw, "\r");
        const out = std.mem.cutPrefix(u8, line, "//! stdout ") orelse continue;
        try want.appendSlice(arena, out);
        try want.append(arena, '\n');
    }
    return std.mem.eql(u8, want.items, new.stdout);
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

/// The run's own list's outcome of fixture `k`, whose new side ran
/// `args` and gave `new_run`: the old side runs the same line and the two
/// are compared, then held to the fixture's ruling if it has one.
fn compared(arena: Allocator, s: *Shared, k: u32, f: Fixture, args: []const []const u8, exec: bool, new_run: judge.Run) !Outcome {
    var new = new_run;
    const w_new = try std.fmt.allocPrint(arena, "{s}/{d}-n", .{ s.work, k });
    if (try judge.notBuilt(arena, new)) |b| return .{ .not_built = b };
    if (k % s.j1_every == 0) {
        const one_job = try std.mem.concat(arena, []const u8, &.{ &.{"--jobs=1"}, args });
        const again = try judge.run(arena, s.io, s.exe_new, one_job, w_new, s.env, exec);
        if (try judge.compare(arena, new, again, f.lang == .verilog)) |why| return .{ .nondeterministic = why };
    }
    const w_old = try std.fmt.allocPrint(arena, "{s}/{d}-o", .{ s.work, k });
    // A fixture that sets its own bound keeps it (none does today).
    const own_bound = for (args) |a| {
        if (std.mem.startsWith(u8, a, "--unknown-bound=")) break true;
    } else false;
    const old_args = if (f.lang == .verilog or own_bound) args else try std.mem.concat(arena, []const u8, &.{ &.{old_bound_flag}, args });
    var old = try oldRun(arena, s, old_args, w_old, exec);
    // Paths under the fixture root read the same on both sides; the
    // reasons `comp.xfail` keeps name them relative, whatever checkout ran.
    const root = try std.fmt.allocPrint(arena, "{s}/", .{repo_env.fixtureRoot()});
    old.stderr = try std.mem.replaceOwned(u8, arena, old.stderr, root, "");
    new.stderr = try std.mem.replaceOwned(u8, arena, new.stderr, root, "");
    const why = (try judge.compare(arena, old, new, f.lang == .verilog)) orelse return .agree;
    // Two RTLIL texts of one circuit agree: Yosys is the judge.
    if (std.mem.eql(u8, v_run.flag, "--emit-rtlil") and old.status == 0 and new.status == 0 and old.stdout.len != 0 and new.stdout.len != 0 and std.mem.eql(u8, old.stderr, new.stderr)) {
        const miss = try yosys.equivalent(arena, s.io, options.yosys, try std.fmt.allocPrint(arena, "{s}/{d}-y", .{ s.work, k }), old.stdout, new.stdout);
        if (miss == null) return .equivalent;
    }
    if (s.rulings.get(f.rel)) |clause| {
        const miss: ?[]const u8 = if (std.mem.eql(u8, v_run.flag, "--check"))
            try deviceTiebreak(arena, s, f, new, args, try std.fmt.allocPrint(arena, "{s}/{d}-d", .{ s.work, k }))
        else if (std.mem.startsWith(u8, clause, front_end_ruling))
            try frontEndTiebreak(arena, s, f, new, try std.fmt.allocPrint(arena, "{s}/{d}-r", .{ s.work, k }))
        else if (std.mem.startsWith(u8, clause, build_remark_ruling))
            try remarkRuling(arena, s.io, f, old, new)
        else if (std.mem.startsWith(u8, clause, warns_each_point_ruling))
            (if (new.status != 0) "the new side does not run to the end" else eachPointWarns(old.stderr, new.stderr))
        else if (try tiebreak(arena, s.io, f, new)) null else "the new side misses the fixture's own verdict";
        if (miss == null) return .{ .ruled = clause };
        return .{ .differ = .{ .owner = v_run.name ++ ".rulings", .why = try std.fmt.allocPrint(arena, "the ruling ({s}) does not hold: {s}; {s}", .{ clause, miss.?, why }) } };
    }
    return .{ .differ = .{ .owner = try judge.owner(arena, old, new, f.lang == .verilog, f.rel), .why = why } };
}

/// Holds the outcomes to list `name`'s `.xfail` (`comp.xfail`,
/// `comp.rulings` for diff-comp itself), prints the tally, and returns the
/// failures: each unlisted difference and stale line.
fn report(comptime name: []const u8, arena: Allocator, io: Io, fixtures: []const Fixture, outcomes: []const Outcome, secs: u32) !u32 {
    assert(fixtures.len == outcomes.len);
    const xfail = try readList(arena, io, "tests/differential/" ++ name ++ ".xfail");
    var out: Io.Writer.Allocating = .init(arena);
    var new_list: Io.Writer.Allocating = .init(arena);
    var t: struct { equivalent: u32 = 0, ruled: u32 = 0, agree: u32 = 0, not_built: u32 = 0, differ: u32 = 0, listed: u32 = 0, failed: u32 = 0 } = .{};
    var by_owner: std.StringArrayHashMapUnmanaged(u32) = .empty;
    for (fixtures, outcomes) |f, o| {
        if (o == .ruled) {
            t.ruled += 1;
            try out.writer.print("RULED {s}: an old-side bug the tiebreaker settles ({s})\n", .{ f.rel, o.ruled });
            continue;
        }
        const line: ?[]const u8 = switch (o) {
            .pending => unreachable, // Every worker finished its fixtures.
            .agree, .equivalent => null,
            .not_built => |b| try std.fmt.allocPrint(arena, "not built: {s}", .{b}),
            .differ => |d| try std.fmt.allocPrint(arena, "{s}: {s}", .{ d.owner, d.why }),
            .nondeterministic => |w| try std.fmt.allocPrint(arena, "rw-comp (determinism): -j1 and -jN differ: {s}", .{w}),
            .ruled => unreachable, // Counted above.
        };
        switch (o) {
            .agree => t.agree += 1,
            .equivalent => {
                t.agree += 1;
                t.equivalent += 1;
            },
            .not_built => t.not_built += 1,
            else => t.differ += 1,
        }
        const l = line orelse {
            if (xfail.contains(f.rel)) {
                t.failed += 1;
                try out.writer.print("XPASS {s}: agrees now; delete its " ++ name ++ ".xfail line\n", .{f.rel});
            }
            continue;
        };
        const flat = try oneLine(arena, l);
        try new_list.writer.print("{s} {s}\n", .{ f.rel, flat });
        const key = flat[0 .. std.mem.find(u8, flat, ":") orelse flat.len];
        const gop = try by_owner.getOrPut(arena, key);
        gop.value_ptr.* = if (gop.found_existing) gop.value_ptr.* + 1 else 1;
        // A line covers its fixture only while its owner is the one that
        // differs now, and never a -j1/-jN difference.
        const listed = if (xfail.get(f.rel)) |r| o != .nondeterministic and std.mem.eql(u8, key, r[0 .. std.mem.find(u8, r, ":") orelse r.len]) else false;
        if (listed) {
            t.listed += 1;
        } else if (!options.rebaseline or o == .nondeterministic) {
            t.failed += 1;
            try out.writer.print("FAIL {s} {s}{s}\n", .{ f.rel, flat, if (xfail.contains(f.rel)) " (its " ++ name ++ ".xfail line names another owner)" else "" });
        }
    }
    if (options.filter.len == 0) {
        var it = xfail.keyIterator();
        while (it.next()) |rel| {
            const known = for (fixtures) |f| {
                if (std.mem.eql(u8, f.rel, rel.*)) break true;
            } else false;
            if (known) continue;
            t.failed += 1;
            try out.writer.print("STALE {s}: " ++ name ++ ".xfail names a fixture that is not in the corpus\n", .{rel.*});
        }
    }
    if (options.rebaseline) try Io.Dir.cwd().writeFile(io, .{ .sub_path = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "zig-out", name ++ ".xfail.new" }), .data = new_list.written() });
    var owners: Io.Writer.Allocating = .init(arena);
    for (by_owner.keys(), by_owner.values()) |k, v| try owners.writer.print("  {d} {s}\n", .{ v, k });
    std.debug.print("{s}" ++ name ++ ": {d} fixtures in {d} s: {d} agree ({d} by Yosys equivalence), {d} ruled (old-side bugs), {d} need a backend vera-next has not got, {d} differ; {d} in " ++ name ++ ".xfail, {d} failures. By owner:\n{s}", .{ out.written(), fixtures.len, secs, t.agree, t.equivalent, t.ruled, t.not_built, t.differ, t.listed, t.failed, owners.written() });
    return t.failed;
}

/// The tiebreaker of a ruling: the fixture's own verdict, as conform
/// judges it. A `//! reject` fixture must be refused (a status other than
/// 0, and never "not built"); an accept-only fixture must compile; a
/// fixture with an `.expected.txt` gold must print it.
fn tiebreak(arena: Allocator, io: Io, f: Fixture, new: judge.Run) !bool {
    if (f.reject) return new.status >= 1 and new.status <= 125;
    if (new.status != 0) return false;
    if (f.compile_only) return true;
    const stem = f.rel[0 .. f.rel.len - std.fs.path.extension(f.rel).len];
    const gold_path = try std.fmt.allocPrint(arena, "{s}/{s}.expected.txt", .{ repo_env.fixtureRoot(), stem });
    const gold = Io.Dir.cwd().readFileAlloc(io, gold_path, arena, .limited(1 << 24)) catch return false;
    return std.mem.eql(u8, gold, new.stdout);
}

/// diff-digital-device's tiebreaker: the old side failed the design, and
/// the new side's device builds and runs it as `--run` does
/// (`comp/device.zig`); a `//! reject` fixture's `--run` must fail too.
/// A `//! reject` fixture the new side refuses with a diagnostic (status
/// 1..125) holds by `tiebreak`'s rule. Null when it holds, else why not.
fn deviceTiebreak(arena: Allocator, s: *Shared, f: Fixture, new: judge.Run, args: []const []const u8, work: []const u8) !?[]const u8 {
    if (f.reject and new.status >= 1 and new.status <= 125) return null;
    if (new.status != 0) return "the new side builds no device";
    return device.agrees(arena, s.io, s.env, s.exe_new, repo_env.repoRoot(), args, work, f.reject, .{ .memo = &s.memos.device, .base = s.memos.device_base, .fixture_root = repo_env.fixtureRoot() });
}

/// `judge.run` of the old driver, served from the old-side memo
/// (`memoRun`, `Memos.old_base`).
fn oldRun(arena: Allocator, s: *Shared, args: []const []const u8, work: []const u8, exec: bool) !judge.Run {
    return (try memoRun(arena, s, &s.memos.old, &s.memos.old_base, s.exe_old, args, work, exec, null))[0];
}

/// `judge.run` of the new driver, or with `again` `judge.runTwice`'s two
/// runs (one run is both), served from the new-side memo (`memoRun`,
/// `Memos.new_base`).
fn newRun(arena: Allocator, s: *Shared, args: []const []const u8, work: []const u8, exec: bool, again: ?*const std.process.Environ.Map) ![2]judge.Run {
    return memoRun(arena, s, &s.memos.new, &s.memos.new_base, s.exe_new, args, work, exec, again);
}

/// `exe`'s run of `args` (`runOnce`), served from `m` when a run with the
/// same key stored it. The key: `base` (the inputs every run of `exe`
/// shares), `exec`, whether it runs twice, and `args` with the fixture
/// root as a token; the work directory, the fixture root and the checkout
/// are tokens in the stored run, so it replays under any of them.
fn memoRun(arena: Allocator, s: *Shared, m: *memo.Memo, base: *const memo.Digest, exe: []const u8, args: []const []const u8, work: []const u8, exec: bool, again: ?*const std.process.Environ.Map) ![2]judge.Run {
    assert(args.len != 0);
    assert(work.len != 0);
    if (m.dir == null) return runOnce(arena, s, exe, args, work, exec, again);
    const paths = [_][]const u8{ work, repo_env.fixtureRoot(), repo_env.repoRoot() };
    var h: memo.Hasher = .init(.{});
    h.update(base);
    h.update(if (exec) "exec\x00" else "no exec\x00");
    // Only a second run moves the key: an old-side entry keeps its key.
    if (again != null) h.update("twice\x00");
    for (args) |a| {
        const t = (try memo.encodeText(arena, a, paths[1..])) orelse return runOnce(arena, s, exe, args, work, exec, again);
        h.update(std.mem.asBytes(&@as(u64, t.len)));
        h.update(t);
    }
    const key = h.finalResult();
    if (m.get(arena, s.io, key)) |bytes| if (try decodeRuns(arena, bytes, &paths, again != null)) |r| return r;
    const r = try runOnce(arena, s, exe, args, work, exec, again);
    if (try encodeRuns(arena, r, &paths, again != null)) |bytes| m.put(arena, s.io, key, bytes) else _ = m.refused.fetchAdd(1, .monotonic);
    return r;
}

/// `judge.run`, both halves the one run, or with `again` `judge.runTwice`.
fn runOnce(arena: Allocator, s: *Shared, exe: []const u8, args: []const []const u8, work: []const u8, exec: bool, again: ?*const std.process.Environ.Map) ![2]judge.Run {
    if (again) |env| return judge.runTwice(arena, s.io, exe, args, work, s.env, env);
    const r = try judge.run(arena, s.io, exe, args, work, s.env, exec);
    return .{ r, r };
}

/// `r` as a memo value: one run as `memo.encodeRun` writes it, two as two
/// texts. Null when either is not to be stored.
fn encodeRuns(arena: Allocator, r: [2]judge.Run, paths: []const []const u8, twice: bool) !?[]const u8 {
    if (!twice) return memo.encodeRun(arena, r[0], paths);
    var out: std.ArrayList(u8) = .empty;
    for (r) |one_run| try memo.putText(arena, &out, (try memo.encodeRun(arena, one_run, paths)) orelse return null);
    return out.items;
}

/// `encodeRuns`'s inverse, or null when `bytes` is not one (a miss).
fn decodeRuns(arena: Allocator, bytes: []const u8, paths: []const []const u8, twice: bool) !?[2]judge.Run {
    if (!twice) {
        const r = (try memo.decodeRun(arena, bytes, paths)) orelse return null;
        return .{ r, r };
    }
    var at: usize = 0;
    var r: [2]judge.Run = undefined;
    for (&r) |*one_run| one_run.* = (try memo.decodeRun(arena, memo.takeText(bytes, &at) orelse return null, paths)) orelse return null;
    if (at != bytes.len) return null;
    return r;
}

/// Opens the memos this run uses, unless `-Dcomp-memo=false` or
/// `VERA_COMP_MEMO=0` (or no global cache directory) turns them off, and
/// reads the inputs every key shares once: Zig's identity, `old_inputs`
/// with the conformance tree's commit (a tree that is not clean has no
/// old-side memo) and the old driver's build, and for the device
/// tiebreaker `device.inputs`.
fn openMemos(arena: Allocator, io: Io, env: *const std.process.Environ.Map) !Memos {
    var m: Memos = .{};
    assert(m.old.budget == old_budget);
    assert(m.device.budget == device_budget);
    const off = if (env.get(memo.env_off)) |v| std.mem.eql(u8, v, "0") else false;
    if (!options.memo or off) return m;
    const memo_root = (try memo.memoRoot(arena, env)) orelse return m;
    const repo = repo_env.repoRoot();
    assert(repo.len != 0);
    var zh: memo.Hasher = .init(.{});
    try memo.hashZig(&zh, arena, io, env);
    const zig_id = zh.finalResult();
    if (comptime std.mem.eql(u8, v_run.flag, "--check")) {
        var h: memo.Hasher = .init(.{});
        h.update("diff-digital-device tiebreaker\x00");
        try memo.hashPaths(&h, arena, io, repo, &device.inputs);
        h.update(&zig_id);
        m.device.dir = try std.fs.path.join(arena, &.{ memo_root, "device" });
        m.device_base = h.finalResult();
    }
    const fixture_root = repo_env.fixtureRoot();
    const conformance = std.fs.path.dirname(fixture_root).?;
    const conformance_sub = std.fs.path.basename(fixture_root);
    const pin = (try memo.conformancePin(arena, io, env, conformance, conformance_sub)) orelse {
        std.debug.print("memo old-side: off: {s} is not a git checkout\n", .{conformance});
        return m;
    };
    var h: memo.Hasher = .init(.{});
    h.update("old vera\x00");
    try memo.hashPaths(&h, arena, io, repo, &old_inputs);
    h.update(&zig_id);
    h.update(pin);
    h.update("\x00");
    h.update(options.vera_optimize);
    h.update(if (vera_build.ams) "\x00ams\x00" else "\x00verilog-a\x00");
    h.update(vera_build.version);
    h.update("\x00");
    h.update(env.get("VERA_INTERPRET") orelse "");
    // The old driver's default `--jobs`.
    h.update(std.mem.asBytes(&@as(u64, std.Thread.getCpuCount() catch 0)));
    m.old.dir = try std.fs.path.join(arena, &.{ memo_root, "old" });
    m.old_base = h.finalResult();
    // The new driver embeds the whole of `lib/` and Gompute's sources and
    // writes them out beside a build: its bytes cover what it reads but
    // the fixture tree and Zig.
    var nh: memo.Hasher = .init(.{});
    nh.update("new vera\x00");
    try memo.hashExe(&nh, arena, io, env, try Io.Dir.cwd().realPathFileAlloc(io, options.vera_next, arena));
    nh.update(&zig_id);
    nh.update(pin);
    nh.update("\x00");
    nh.update(env.get("VERA_INTERPRET") orelse "");
    // The new driver's default `--jobs`.
    nh.update(std.mem.asBytes(&@as(u64, std.Thread.getCpuCount() catch 0)));
    m.new.dir = try std.fs.path.join(arena, &.{ memo_root, "new" });
    m.new_base = nh.finalResult();
    return m;
}

/// Prints each open memo's tally and evicts past its budget.
fn reportMemos(arena: Allocator, io: Io, m: *Memos) void {
    if (m.old.dir) |d| {
        std.debug.print("memo old-side: {d} hits, {d} misses, {d} not stored ({s})\n", .{ m.old.hits.load(.monotonic), m.old.misses.load(.monotonic), m.old.refused.load(.monotonic), d });
        m.old.evict(arena, io);
    }
    if (m.new.dir) |d| {
        std.debug.print("memo new-side: {d} hits, {d} misses, {d} not stored ({s})\n", .{ m.new.hits.load(.monotonic), m.new.misses.load(.monotonic), m.new.refused.load(.monotonic), d });
        m.new.evict(arena, io);
    }
    if (m.device.dir) |d| {
        std.debug.print("memo device-tiebreak: {d} hits, {d} misses, {d} not stored ({s})\n", .{ m.device.hits.load(.monotonic), m.device.misses.load(.monotonic), m.device.refused.load(.monotonic), d });
        m.device.evict(arena, io);
    }
}

/// The tiebreaker of a `front_end_ruling`: old `vera` on the fixture's own
/// `--run` line reports the preprocessor's diagnostics (codes E01xx/W01xx)
/// the new side does, in order. Null when it holds, else why not.
fn frontEndTiebreak(arena: Allocator, s: *Shared, f: Fixture, new: judge.Run, work: []const u8) !?[]const u8 {
    const run_args = try fixture.argv(arena, f, repo_env.fixtureRoot());
    const ref = try oldRun(arena, s, run_args, work, false);
    const want = try preprocessCodes(arena, ref.stderr);
    const got = try preprocessCodes(arena, new.stderr);
    if (std.mem.eql(u8, want, got)) return null;
    return try std.fmt.allocPrint(arena, "old --run's preprocessor reports `{s}`, the new side `{s}`", .{ want, got });
}

/// `build_remark_ruling`'s tiebreaker (T1): `judge.remarkTiebreak`'s
/// status/files/stderr-without-the-remark agreement, then `new`'s stdout
/// against the fixture's own transcript (its `.expected.txt` gold when it
/// has one — README rule 3's independent tiebreaker — else `old`'s
/// stdout). Null when it holds, else why not.
fn remarkRuling(arena: Allocator, io: Io, f: Fixture, old: judge.Run, new: judge.Run) !?[]const u8 {
    if (try judge.remarkTiebreak(arena, old, new, f.rel)) |why| return why;
    const stem = f.rel[0 .. f.rel.len - std.fs.path.extension(f.rel).len];
    const gold_path = try std.fmt.allocPrint(arena, "{s}/{s}.expected.txt", .{ repo_env.fixtureRoot(), stem });
    const gold = Io.Dir.cwd().readFileAlloc(io, gold_path, arena, .limited(1 << 24)) catch null;
    const want = gold orelse old.stdout;
    if (!std.mem.eql(u8, want, new.stdout)) return "stdout does not meet the fixture's own transcript";
    return null;
}

/// `warns_each_point_ruling`'s check of the two stderr texts: a check
/// passes and none fails (`ok=0`), the old side warns, and each of `new`'s points (from a
/// `--- point ` line to the next) prints every distinct `warning: ` line
/// `old` prints. Null when it holds, else why not.
fn eachPointWarns(old: []const u8, new: []const u8) ?[]const u8 {
    if (std.mem.find(u8, new, "ok=0") != null) return "a check of the fixture fails";
    if (std.mem.find(u8, new, "ok=1") == null) return "no check of the fixture ran";
    if (std.mem.find(u8, old, "\nwarning: ") == null and !std.mem.startsWith(u8, old, "warning: ")) return "the old side prints no warning";
    var points: usize = 0;
    var sections = std.mem.splitSequence(u8, new, "--- point ");
    _ = sections.next(); // the text before the first point
    while (sections.next()) |section| : (points += 1) {
        var lines = std.mem.splitScalar(u8, old, '\n');
        while (lines.next()) |w| {
            if (!std.mem.startsWith(u8, w, "warning: ")) continue;
            const at = std.mem.find(u8, section, w) orelse return "a point of the new side prints none of an old-side warning";
            // A whole line: it starts one and ends one.
            if ((at != 0 and section[at - 1] != '\n') or (at + w.len < section.len and section[at + w.len] != '\n'))
                return "a point of the new side prints none of an old-side warning";
        }
    }
    if (points == 0) return "the new side runs no point";
    return null;
}

test "a warns-each-point ruling holds only when every point warns and every check passes" {
    const w = "warning: $sformat: LRM 9.5.3: too many arguments";
    const old = "=== m ===\n--- point 0 ---\n" ++ w ++ "\n" ++ w ++ "\n" ++ w ++ "\nc got=7 want=7 ok=1\n";
    try std.testing.expectEqual(@as(?[]const u8, null), eachPointWarns(old, "=== m ===\n--- point 0 ---\n" ++ w ++ "\nc got=7 want=7 ok=1\n--- point 1 ---\n" ++ w ++ "\n"));
    // Red without the warning, at any point; or with a failed check.
    try std.testing.expect(eachPointWarns(old, "=== m ===\n--- point 0 ---\nc got=7 want=7 ok=1\n") != null);
    try std.testing.expect(eachPointWarns(old, "=== m ===\n--- point 0 ---\n" ++ w ++ "\n--- point 1 ---\nc ok=1\n") != null);
    try std.testing.expect(eachPointWarns(old, "=== m ===\n--- point 0 ---\n" ++ w ++ "\nc got=0 want=7 ok=0\n") != null);
    try std.testing.expect(eachPointWarns(old, "=== m ===\n--- point 0 ---\n" ++ w ++ "X\nc ok=1\n") != null);
    try std.testing.expect(eachPointWarns(old, "=== m ===\n--- point 0 ---\n" ++ w ++ "\n") != null);
}

/// The `[E01xx]`/`[W01xx]` codes of `stderr`'s headlines, in order.
fn preprocessCodes(arena: Allocator, stderr: []const u8) ![]const u8 {
    var out: Io.Writer.Allocating = .init(arena);
    var lines = std.mem.splitScalar(u8, stderr, '\n');
    while (lines.next()) |line| {
        const at = std.mem.find(u8, line, "[") orelse continue;
        if (at + 7 > line.len or line[at + 6] != ']') continue;
        if (!std.mem.startsWith(u8, line, "error[") and !std.mem.startsWith(u8, line, "warning[")) continue;
        const code = line[at + 1 .. at + 6];
        if (std.mem.startsWith(u8, code[1..], "01")) try out.writer.print("{s} ", .{code});
    }
    return out.written();
}

/// The run's rulings (`<name>.rulings`): `<path> <clause and reason>`
/// lines, `#` comments.
fn readRulings(arena: Allocator, io: Io) !std.StringHashMapUnmanaged([]const u8) {
    const path = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "tests/differential/" ++ v_run.name ++ ".rulings" });
    const text = Io.Dir.cwd().readFileAlloc(io, path, arena, .limited(1 << 22)) catch |e| switch (e) {
        error.FileNotFound => return .empty,
        else => return e,
    };
    var map: std.StringHashMapUnmanaged([]const u8) = .empty;
    var lines = std.mem.splitScalar(u8, text, '\n');
    while (lines.next()) |line| {
        if (line.len == 0 or line[0] == '#') continue;
        const sp = std.mem.findScalar(u8, line, ' ') orelse return error.RulingHasNoClause;
        try map.put(arena, line[0..sp], line[sp + 1 ..]);
    }
    return map;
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
        try set.put(arena, line[0..sp], line[sp + 1 ..]);
    }
    return set;
}

test {
    _ = judge;
    _ = memo;
}

test "diff-comp: vera-next does what vera does on every conformance test" {
    try runAll();
}

test "the old side runs at the new default bound" {
    // Oracle: lib/TODO.md §11.9's settled box, by hand. Red when
    // `default_unknown_bound` moves: the old-side memo is then stale.
    try std.testing.expectEqualStrings("--unknown-bound=10", old_bound_flag);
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

test "a memoized run twice replays both runs in order, under another checkout's paths" {
    // Oracle: the two runs written by hand; an old-side entry (one run)
    // keeps `memo.encodeRun`'s own bytes, so its stored entries still hit.
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    const here = [_][]const u8{ "/r/zig-out/w/3-n", "/r" };
    const runs = [2]judge.Run{
        .{ .status = 0, .stdout = "native /r/zig-out/w/3-n/a\n", .stderr = "", .files = &.{} },
        .{ .status = 1, .stdout = "interp\n", .stderr = "err\n", .files = &.{.{ .path = "x.vcd", .bytes = "$end" }} },
    };
    const two = (try encodeRuns(arena, runs, &here, true)).?;
    const back = (try decodeRuns(arena, two, &.{ "/s/zig-out/w/9-n", "/s" }, true)).?;
    try std.testing.expectEqualStrings("native /s/zig-out/w/9-n/a\n", back[0].stdout);
    try std.testing.expectEqual(@as(u8, 1), back[1].status);
    try std.testing.expectEqualStrings("$end", back[1].files[0].bytes);
    try std.testing.expectEqualStrings((try memo.encodeRun(arena, runs[0], &here)).?, (try encodeRuns(arena, runs, &here, false)).?);
    // A single run's bytes are no twice entry, and a timed-out half stores nothing.
    try std.testing.expect(try decodeRuns(arena, (try memo.encodeRun(arena, runs[0], &here)).?, &here, true) == null);
    try std.testing.expect(try encodeRuns(arena, .{ runs[0], .{ .status = 255, .stdout = "", .stderr = "timed out", .files = &.{} } }, &here, true) == null);
}
