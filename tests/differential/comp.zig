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
//! device the new side builds (`comp/device.zig`); a `run form:` ruling of
//! diff-digital-exe holds the new executable to old `vera --run` on the
//! fixture's own line, where only the old executable's one-line form of a
//! run diagnostic differs.
//! List `native` is no comparison with `vera`: each `.v` fixture's
//! `--emit-exe` binary runs twice, as built (its native step) and with
//! `VERA_INTERPRET=1` (the interpreter alone), and the two runs must agree
//! byte for byte (docs/rewrite/digital.md step 2). diff-digital-exe grades
//! it in the same pass (`v_run.native`): the binary it builds for the
//! comparison with `vera` is the one both runs need, so it is built once
//! and each list is reported on its own; `diff-native` is that step's alias.
//! The old driver's runs (`vera` is a frozen reference: `oldRun`) and
//! diff-digital-device's tiebreaker verdicts are memoized across runs
//! (`comp/memo.zig`, `comp/device.zig`) under the global Zig cache's
//! `vera-comp-memo/`, each memo within its byte budget;
//! `-Dcomp-memo=false` or `VERA_COMP_MEMO=0` turns the memos off.
//! The old driver also gets `--unknown-bound=` the new compiler's default
//! box (`old_bound_flag`), so both W0650 rules read the same probe bound.
//! Each list's agreeing fixtures go to `zig-out/<list>.agree`. `zig build
//! golden` (`golden`) replaces the old driver with a snapshot of the new
//! one's runs.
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
const cited = @import("clause.zig");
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

/// `zig build golden` (research/plan/switch.md P5a): `-Dgolden-record=DIR`
/// writes each fixture's new-side run to `<DIR>/<list>/<rel>.run`
/// (`memo.encodeRun`, the work directory, fixture root and checkout as
/// tokens); `-Dgolden-against=DIR` holds the new side to those files. The
/// old driver, the xfail lists, the rulings and `float.certs` are not read.
const Golden = struct { dir: []const u8, record: bool };
const golden: ?Golden = if (options.golden_record) |d| .{ .dir = d, .record = true } else if (options.golden_against) |d| .{ .dir = d, .record = false } else null;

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

/// `float.certs` read once: each fixture's certificates, and per line
/// whether a run used it (one fixture's lines are one worker's to set).
const Certs = struct {
    rows: std.StringHashMapUnmanaged(Row) = .empty,
    used: []bool = &.{},

    const Row = struct { first: u32, certs: []const judge.Cert };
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
    /// `float.certs` (diff-comp itself only): fixture to its certificates.
    certs: Certs,
    memos: Memos,
};

/// The run's memos (`comp/memo.zig`) and the key part each one's entries
/// share, read once per run (`openMemos`). A memo with no directory is off.
const Memos = struct {
    /// The old driver's runs (`oldRun`).
    old: memo.Memo = .{ .dir = null, .budget = old_budget },
    old_base: memo.Digest = @splat(0),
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

/// A ruling on a fixture with no gold whose two sides both pass its own
/// rows and differ in digits below their tolerance, spelled
/// `reference test: <host> holds `<line>`; why`. The host (run in `test`)
/// asserts the new device's value equals a reference computed another way,
/// bit for bit; the tiebreak (`referenceTiebreak`) is that the new `--run`
/// prints `<line>`, the reference's digits, and exits 0.
const reference_test_ruling = "reference test:";

/// A comp.rulings clause whose two sides differ only in how many times a
/// run-time warning repeats (once per internal evaluation, a count the LRM
/// does not fix). Its tiebreaker: the new side runs to the end (status 0),
/// its checks pass (`ok=1`, never `ok=0`), and every `warning: ` line the
/// old side prints is present in each of its points (`eachPointWarns`).
const warns_each_point_ruling = "warns each point:";

/// A comp.rulings clause whose two sides differ only where the old side is
/// wrong about something the fixture's checks do not grade (its analog
/// point grid, say). Its tiebreaker: the new side runs to the end (status
/// 0) and passes as many checks as the old side ran, none failing
/// (`checksPass`).
const checks_pass_ruling = "checks pass:";
/// A digital_exe.rulings clause whose old side differs by the form of its
/// run diagnostics: the old native runtime prints each as one line
/// (lib/sim/rt/diagnostics.zig `diagnose`), the new executable prints what
/// `--run` prints. Held to old `vera --run` (`runFormTiebreak`).
const run_form_ruling = "run form:";
/// A comp.rulings clause whose two sides report one diagnostic at
/// different places, spelled `location holds: <code> `<text>`; why`. Its
/// tiebreaker (`locationHolds`): both sides report `<code>`, and the
/// source line the new side's first `<code>` report quotes under its
/// `-->` holds `<text>`, the construct the code is about.
const location_holds_ruling = "location holds:";
/// A comp.rulings clause whose two sides differ only in the sign of a zero
/// (IEEE 754 -0 vs +0, which compare equal). Its tiebreaker: the new side
/// runs to the end (status 0) and its stdout and stderr equal the old
/// side's once every zero's sign is dropped (`sameButZeroSign`).
const signed_zero_ruling = "signed zero:";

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
        if (picks(f.rel)) try picked.append(arena, f);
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
        .rulings = if (golden == null) try readRulings(arena, io) else .empty,
        .certs = if (v_run.flag.len == 0 and golden == null) try readCerts(arena, io) else .{},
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
    if (golden) |g| {
        if (try goldenReport(arena, &shared, g, picked.items[0..main_len], outcomes[0..main_len], @intCast(secs)) != 0) return error.GoldenFailed;
        return;
    }
    var failures = try report(v_run.name, arena, io, picked.items[0..main_len], outcomes[0..main_len], @intCast(secs));
    failures += staleCerts(&shared.certs, picked.items[0..main_len]);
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
        if (!picks(rel)) continue;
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
        const both = try judge.runTwice(arena, s.io, s.exe_new, &.{ "--emit-exe", path }, w_new, s.env, s.env_interp);
        return .{ .main = .pending, .native = try nativeOutcome(arena, both) };
    }
    const args = try arena.dupe([]const u8, try fixture.argv(arena, f, repo_env.fixtureRoot()));
    if (v_run.flag.len != 0) args[0] = v_run.flag;
    const exec = std.mem.eql(u8, v_run.flag, "--emit-exe");
    if (v_run.native) {
        comptime assert(std.mem.eql(u8, v_run.flag, "--emit-exe"));
        // `runTwice`'s first run is `judge.run`'s: the binary as built, under `env`.
        const both = try judge.runTwice(arena, s.io, s.exe_new, args, w_new, s.env, s.env_interp);
        return .{ .main = try compared(arena, s, k, f, args, exec, both[0]), .native = try nativeOutcome(arena, both) };
    }
    return .{ .main = try compared(arena, s, k, f, args, exec, try judge.run(arena, s.io, s.exe_new, args, w_new, s.env, exec)) };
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
    const w_new = try std.fmt.allocPrint(arena, "{s}/{d}-n", .{ s.work, k });
    var new = try vpi.run(arena, s.io, zig_exe, options.vpi_new_lib, new_include, a, w_new, env);
    if (golden != null) return goldenOutcome(arena, s.io, f, w_new, new);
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
    if (golden != null) return goldenOutcome(arena, s.io, f, w_new, new);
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
    // A W0650 only one side prints leaves the comparison only for the
    // (unit, side) `float.certs` names, which diff-float checks (Z3).
    if (f.lang != .verilog) if (s.certs.rows.get(f.rel)) |row|
        try judge.dropCertified(arena, &old.stderr, &new.stderr, row.certs, s.certs.used[row.first..][0..row.certs.len]);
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
        else if (std.mem.startsWith(u8, clause, reference_test_ruling))
            referenceTiebreak(clause, new)
        else if (std.mem.startsWith(u8, clause, warns_each_point_ruling))
            (if (new.status != 0) "the new side does not run to the end" else eachPointWarns(old.stderr, new.stderr))
        else if (std.mem.startsWith(u8, clause, checks_pass_ruling))
            (if (new.status != 0) "the new side does not run to the end" else checksPass(old.stderr, new.stderr))
        else if (std.mem.startsWith(u8, clause, run_form_ruling))
            try runFormTiebreak(arena, s, f, new, try std.fmt.allocPrint(arena, "{s}/{d}-r", .{ s.work, k }))
        else if (std.mem.startsWith(u8, clause, location_holds_ruling))
            locationHolds(clause, old.stderr, new.stderr)
        else if (std.mem.startsWith(u8, clause, signed_zero_ruling))
            (if (new.status != 0) "the new side does not run to the end" else if (try sameButZeroSign(arena, old.stdout, new.stdout) and try sameButZeroSign(arena, old.stderr, new.stderr)) null else "the two sides differ in more than a zero's sign")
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
    // `zig-out/<name>.agree`: every fixture the new side answers as the old
    // does, or as its ruling allows (P4's measure reads it).
    var agreed: std.ArrayList([]const u8) = .empty;
    for (fixtures, outcomes) |f, o| {
        if (o == .agree or o == .equivalent or o == .ruled) try agreed.append(arena, f.rel);
        if (o == .ruled) {
            t.ruled += 1;
            try out.writer.print("RULED {s}: an old-side bug the tiebreaker settles ({s})\n", .{ f.rel, o.ruled });
            if (xfail.contains(f.rel)) {
                t.failed += 1;
                try out.writer.print("STALE {s}: ruled and listed: delete its " ++ name ++ ".xfail line\n", .{f.rel});
            }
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
        // A line covers its fixture only while the first difference is the
        // one it records, and never a -j1/-jN difference.
        // (settle.zig's `reasonMoved`, over this file's `oneLine`.)
        const moved: ?[]const u8 = if (xfail.get(f.rel)) |r| (if (o != .nondeterministic and !std.mem.eql(u8, r, flat)) try std.fmt.allocPrint(arena, "REASON {s}: its " ++ name ++ ".xfail line says `{s}`, the step now finds `{s}`", .{ f.rel, r, flat }) else null) else null;
        const listed = xfail.contains(f.rel) and o != .nondeterministic and moved == null;
        if (listed) {
            t.listed += 1;
        } else if (!options.rebaseline or o == .nondeterministic) {
            t.failed += 1;
            if (moved) |m| try out.writer.print("{s}\n", .{m}) else try out.writer.print("FAIL {s} {s}\n", .{ f.rel, flat });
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
    std.mem.sort([]const u8, agreed.items, {}, struct {
        fn lt(_: void, a: []const u8, b: []const u8) bool {
            return std.mem.lessThan(u8, a, b);
        }
    }.lt);
    var agree_text: Io.Writer.Allocating = .init(arena);
    for (agreed.items) |rel| try agree_text.writer.print("{s}\n", .{rel});
    try Io.Dir.cwd().writeFile(io, .{ .sub_path = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "zig-out", name ++ ".agree" }), .data = agree_text.written() });
    var owners: Io.Writer.Allocating = .init(arena);
    for (by_owner.keys(), by_owner.values()) |k, v| try owners.writer.print("  {d} {s}\n", .{ v, k });
    std.debug.print("{s}" ++ name ++ ": {d} fixtures in {d} s: {d} agree ({d} by Yosys equivalence), {d} ruled (old-side bugs), {d} need a backend vera-next has not got, {d} differ; {d} in " ++ name ++ ".xfail, {d} failures. By owner:\n{s}", .{ out.written(), fixtures.len, secs, t.agree, t.equivalent, t.ruled, t.not_built, t.differ, t.listed, t.failed, owners.written() });
    return t.failed;
}

/// Whether `-Dcomp-filter=` picks `rel` (`|` between alternatives; the
/// empty filter picks every fixture).
fn picks(rel: []const u8) bool {
    var alts = std.mem.splitScalar(u8, options.filter, '|');
    while (alts.next()) |alt| if (std.mem.find(u8, rel, alt) != null) return true;
    return false;
}

/// Golden mode's outcome of fixture `f`, whose new side ran in `w_new` and
/// gave `new`: recorded to its `.run` file (`.agree`, or a difference when
/// the run is not storable: a timeout, a signal or an I/O failure), or
/// compared with it (a missing or unreadable file is a difference).
fn goldenOutcome(arena: Allocator, io: Io, f: Fixture, w_new: []const u8, new: judge.Run) !Outcome {
    const g = golden.?;
    const paths = [_][]const u8{ w_new, repo_env.fixtureRoot(), repo_env.repoRoot() };
    const path = try std.fmt.allocPrint(arena, "{s}/" ++ v_run.name ++ "/{s}.run", .{ g.dir, f.rel });
    if (g.record) {
        const bytes = (try memo.encodeRun(arena, new, &paths)) orelse
            return .{ .differ = .{ .owner = "golden", .why = "the run is not storable (a timeout, a signal or an I/O failure)" } };
        try Io.Dir.cwd().createDirPath(io, std.fs.path.dirname(path).?);
        try Io.Dir.cwd().writeFile(io, .{ .sub_path = path, .data = bytes });
        return .agree;
    }
    const bytes = Io.Dir.cwd().readFileAlloc(io, path, arena, .unlimited) catch |e| switch (e) {
        error.FileNotFound => return .{ .differ = .{ .owner = "golden", .why = "no recorded run" } },
        else => return e,
    };
    const old = (try memo.decodeRun(arena, bytes, &paths)) orelse
        return .{ .differ = .{ .owner = "golden", .why = "the recorded run does not decode" } };
    const why = (try judge.compare(arena, old, new, f.lang == .verilog)) orelse return .agree;
    return .{ .differ = .{ .owner = "golden", .why = why } };
}

/// Golden mode's tally, printed: every picked fixture whose run was not
/// recorded or does not match its record fails by name, and against a
/// snapshot so does every record under `<dir>/<list>` the filter picks
/// that no fixture has. Recording writes `<dir>/<list>/PROVENANCE` (one
/// per list: the four lists run as four processes). Returns the failures.
fn goldenReport(arena: Allocator, s: *const Shared, g: Golden, fixtures: []const Fixture, outcomes: []const Outcome, secs: u32) !u32 {
    assert(fixtures.len == outcomes.len);
    const io = s.io;
    var failed: u32 = 0;
    var seen: std.StringHashMapUnmanaged(void) = .empty;
    for (fixtures, outcomes) |f, o| {
        try seen.put(arena, f.rel, {});
        switch (o) {
            .agree => {},
            .differ => |d| {
                failed += 1;
                std.debug.print("FAIL {s} golden: {s}\n", .{ f.rel, try oneLine(arena, d.why) });
            },
            else => unreachable, // `goldenOutcome` gives only these two.
        }
    }
    const list_dir = try std.fs.path.join(arena, &.{ g.dir, v_run.name });
    if (g.record) {
        const version = try std.process.run(arena, io, .{ .argv = &.{ s.exe_new, "--version" }, .environ_map = s.env });
        const head = try std.process.run(arena, io, .{ .argv = &.{ "git", "-C", repo_env.repoRoot(), "rev-parse", "HEAD" }, .environ_map = s.env });
        const now: u64 = @intCast(@max(0, Io.Clock.real.now(io).toSeconds()));
        const year_day = (std.time.epoch.EpochSeconds{ .secs = now }).getEpochDay().calculateYearDay();
        const month_day = year_day.calculateMonthDay();
        const text = try std.fmt.allocPrint(arena, "{s} commit {s} recorded {d}-{d:0>2}-{d:0>2} by zig build golden -Dgolden-record\n" ++ v_run.name ++ ": {d} runs\n", .{
            std.mem.trim(u8, version.stdout, " \n"), std.mem.trim(u8, head.stdout, " \n"), year_day.year, month_day.month.numeric(), month_day.day_index + 1, fixtures.len - failed,
        });
        try Io.Dir.cwd().createDirPath(io, list_dir);
        try Io.Dir.cwd().writeFile(io, .{ .sub_path = try std.fs.path.join(arena, &.{ list_dir, "PROVENANCE" }), .data = text });
    } else {
        var dir = try Io.Dir.cwd().openDir(io, list_dir, .{ .iterate = true });
        defer dir.close(io);
        var walker = try dir.walk(arena);
        defer walker.deinit();
        while (try walker.next(io)) |e| {
            if (e.kind != .file) continue;
            const rel = std.mem.cutSuffix(u8, e.path, ".run") orelse continue;
            if (!picks(rel) or seen.contains(rel)) continue;
            failed += 1;
            std.debug.print("FAIL {s} golden: a recorded run whose fixture is not in the corpus\n", .{rel});
        }
    }
    std.debug.print(v_run.name ++ " golden {s} {s}: {d} fixtures in {d} s, {d} failures\n", .{ if (g.record) "record" else "against", g.dir, fixtures.len, secs, failed });
    return failed;
}

/// `reference_test_ruling`'s tiebreaker: the new run exits 0 and prints the
/// clause's quoted line (the reference's digits, which the named host test
/// holds the device to). Null when it holds, else why not.
fn referenceTiebreak(clause: []const u8, new: judge.Run) ?[]const u8 {
    const at = std.mem.find(u8, clause, " holds `") orelse return "the clause quotes no reference line";
    const line = clause[at + " holds `".len ..];
    const want = line[0 .. std.mem.findScalar(u8, line, '`') orelse return "the clause quotes no reference line"];
    if (new.status != 0) return "the new side fails the fixture's own rows";
    if (std.mem.find(u8, new.stdout, want) == null and std.mem.find(u8, new.stderr, want) == null) return "the new side does not print the reference";
    return null;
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

/// `judge.run` of the old driver, served from the old-side memo when a run
/// with the same key stored it. The key: the inputs every old run shares
/// (`Memos.old_base`), `exec`, and `args` with the fixture root as a
/// token; the work directory, the fixture root and the checkout are
/// tokens in the stored run, so it replays under any of them.
fn oldRun(arena: Allocator, s: *Shared, args: []const []const u8, work: []const u8, exec: bool) !judge.Run {
    assert(args.len != 0);
    assert(work.len != 0);
    const m = &s.memos.old;
    if (m.dir == null) return judge.run(arena, s.io, s.exe_old, args, work, s.env, exec);
    const paths = [_][]const u8{ work, repo_env.fixtureRoot(), repo_env.repoRoot() };
    var h: memo.Hasher = .init(.{});
    h.update(&s.memos.old_base);
    h.update(if (exec) "exec\x00" else "no exec\x00");
    for (args) |a| {
        const t = (try memo.encodeText(arena, a, paths[1..])) orelse return judge.run(arena, s.io, s.exe_old, args, work, s.env, exec);
        h.update(std.mem.asBytes(&@as(u64, t.len)));
        h.update(t);
    }
    const key = h.finalResult();
    if (m.get(arena, s.io, key)) |bytes| if (try memo.decodeRun(arena, bytes, &paths)) |r| return r;
    const r = try judge.run(arena, s.io, s.exe_old, args, work, s.env, exec);
    if (try memo.encodeRun(arena, r, &paths)) |bytes| m.put(arena, s.io, key, bytes) else _ = m.refused.fetchAdd(1, .monotonic);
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
    return m;
}

/// Prints each open memo's tally and evicts past its budget.
fn reportMemos(arena: Allocator, io: Io, m: *Memos) void {
    if (m.old.dir) |d| {
        std.debug.print("memo old-side: {d} hits, {d} misses, {d} not stored ({s})\n", .{ m.old.hits.load(.monotonic), m.old.misses.load(.monotonic), m.old.refused.load(.monotonic), d });
        m.old.evict(arena, io);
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

/// `run_form_ruling`'s tiebreaker: old `vera` on the fixture's own `--run`
/// line and the new executable agree on everything `judge.compare`
/// compares (status, stderr, stdout, files). Null when it holds, else why
/// not.
fn runFormTiebreak(arena: Allocator, s: *Shared, f: Fixture, new: judge.Run, work: []const u8) !?[]const u8 {
    if (comptime !std.mem.eql(u8, v_run.flag, "--emit-exe")) return "a `run form:` ruling outside diff-digital-exe";
    const run_args = try fixture.argv(arena, f, repo_env.fixtureRoot());
    if (!std.mem.eql(u8, run_args[0], "--run")) return "the fixture's own line is no --run";
    var ref = try oldRun(arena, s, run_args, work, false);
    const root = try std.fmt.allocPrint(arena, "{s}/", .{repo_env.fixtureRoot()});
    ref.stderr = try std.mem.replaceOwned(u8, arena, ref.stderr, root, "");
    const why = (try judge.compare(arena, ref, new, true)) orelse return null;
    return try std.fmt.allocPrint(arena, "old --run and the new executable differ: {s}", .{why});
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

/// `checks_pass_ruling`'s check of the two stderr texts: `new` prints no
/// failed check (`ok=0`) and as many passed ones (`ok=1`) as `old` prints
/// checks (`ok=`), at least one. Null when it holds, else why not.
fn checksPass(old: []const u8, new: []const u8) ?[]const u8 {
    if (std.mem.find(u8, new, " ok=0") != null) return "a check of the fixture fails";
    const want = std.mem.count(u8, old, " ok=");
    if (want == 0) return "the old side runs no check";
    if (std.mem.count(u8, new, " ok=1") != want) return "the new side runs another number of checks";
    return null;
}

test "a checks-pass ruling holds only when the new side passes every check the old side ran" {
    const old = "--- point 0 ---\na got=1 want=1 ok=1\n--- point 1 ---\nb got=2 want=2 ok=1\n";
    try std.testing.expectEqual(@as(?[]const u8, null), checksPass(old, "a got=1 want=1 ok=1\nb got=2 want=2 ok=1\n--- point 0 ---\n"));
    // Red on a failed check, a missing check, or nothing to grade.
    try std.testing.expect(checksPass(old, "a got=1 want=1 ok=1\nb got=2 want=2 ok=1\nc got=3 want=2 ok=0\n") != null);
    try std.testing.expect(checksPass(old, "a got=1 want=1 ok=1\n") != null);
    try std.testing.expect(checksPass("--- point 0 ---\n", "--- point 0 ---\n") != null);
}

/// `location_holds_ruling`'s check: `clause`'s code is reported by both
/// sides, and the first source line quoted after the new side's first
/// report of it (`NN | text`) holds `clause`'s backquoted text. Null when
/// it holds, else why not.
fn locationHolds(clause: []const u8, old: []const u8, new: []const u8) ?[]const u8 {
    const rest = std.mem.trimStart(u8, clause[location_holds_ruling.len..], " ");
    const sp = std.mem.findScalar(u8, rest, ' ') orelse return "the ruling names no code";
    const code = rest[0..sp];
    const open = std.mem.findScalar(u8, rest, '`') orelse return "the ruling quotes no text";
    const close = std.mem.findScalarPos(u8, rest, open + 1, '`') orelse return "the ruling quotes no text";
    const text = rest[open + 1 .. close];
    if (code.len == 0 or text.len == 0) return "the ruling names no code or text";
    var head_buf: [16]u8 = undefined;
    const head = std.fmt.bufPrint(&head_buf, "[{s}]:", .{code}) catch return "the ruling's code is too long";
    if (std.mem.find(u8, old, head) == null) return "the old side does not report the code";
    const at = std.mem.find(u8, new, head) orelse return "the new side does not report the code";
    var lines = std.mem.splitScalar(u8, new[at..], '\n');
    _ = lines.next(); // the headline
    var arrow = false;
    while (lines.next()) |line| {
        if (!arrow) {
            arrow = std.mem.startsWith(u8, std.mem.trimStart(u8, line, " "), "--> ");
            continue;
        }
        const bar = std.mem.find(u8, line, " | ") orelse continue;
        const num = std.mem.trim(u8, line[0..bar], " ");
        if (num.len == 0 or std.mem.trimStart(u8, num, "0123456789").len != 0) continue;
        return if (std.mem.find(u8, line[bar + 3 ..], text) != null) null else "the new side's location quotes a line without the ruled text";
    }
    return "the new side's report quotes no source line";
}

test "a location-holds ruling holds only when the new report quotes the ruled text" {
    const clause = "location holds: E0365 `V(`; why";
    const old = "error[E0365]: x\n  --> a.va:14:14\n   |\n14 |   electrical w;\n";
    const new = "error[E0365]: x\n  --> a.va:20:14\n   |\n20 |   electrical u.w = V(g);\n   |              ^\n";
    try std.testing.expectEqual(@as(?[]const u8, null), locationHolds(clause, old, new));
    // Red: the new side points at the old side's line, reports another
    // code, or the old side does not report the code at all.
    try std.testing.expect(locationHolds(clause, old, old) != null);
    try std.testing.expect(locationHolds(clause, old, "error[E0366]: x\n  --> a.va:20:14\n20 |   electrical u.w = V(g);\n") != null);
    try std.testing.expect(locationHolds(clause, "error[E0366]: x\n", new) != null);
    try std.testing.expect(locationHolds("location holds: E0365 no quote", old, new) != null);
}

/// `signed_zero_ruling`'s check: `a` and `b` are equal once the `-` of every
/// number token that reads as zero (`-0`, `-0.000000e0`) is dropped.
fn sameButZeroSign(arena: Allocator, a: []const u8, b: []const u8) Allocator.Error!bool {
    return std.mem.eql(u8, try unsignZeros(arena, a), try unsignZeros(arena, b));
}

fn unsignZeros(arena: Allocator, text: []const u8) Allocator.Error![]const u8 {
    var out: std.ArrayList(u8) = .empty;
    var k: usize = 0;
    while (k < text.len) : (k += 1) {
        const c = text[k];
        const starts = c == '-' and k + 1 < text.len and std.ascii.isDigit(text[k + 1]) and (k == 0 or !(std.ascii.isAlphanumeric(text[k - 1]) or text[k - 1] == '.'));
        if (starts) {
            var end = k + 1;
            while (end < text.len and (std.ascii.isAlphanumeric(text[end]) or text[end] == '.' or ((text[end] == '-' or text[end] == '+') and (text[end - 1] == 'e' or text[end - 1] == 'E')))) end += 1;
            const x = std.fmt.parseFloat(f64, text[k + 1 .. end]) catch 1.0;
            if (x == 0.0) continue; // the zero's sign: dropped
        }
        try out.append(arena, c);
    }
    return out.items;
}

test "a signed-zero ruling holds only when the two sides differ in a zero's sign" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    try std.testing.expect(try sameButZeroSign(a, "v got=-0 want=0 ok=1\n  x = -0.000000e0\n", "v got=0 want=0 ok=1\n  x = 0.000000e0\n"));
    // Red when a magnitude differs, or a nonzero's sign does.
    try std.testing.expect(!try sameButZeroSign(a, "v got=-0 want=0", "v got=0.5 want=0"));
    try std.testing.expect(!try sameButZeroSign(a, "v got=-1 want=0", "v got=1 want=0"));
    try std.testing.expect(!try sameButZeroSign(a, "x = -1.0e-3", "x = 1.0e-3"));
    // A name's dash is no sign.
    try std.testing.expect(!try sameButZeroSign(a, "a-0", "a0"));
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
/// lines, `#` comments. A line whose cited clause its fixture's own `//! lrm`
/// or `//! inherited` lines do not cite fails the run (`cited.uncited`, clause.zig).
fn readRulings(arena: Allocator, io: Io) !std.StringHashMapUnmanaged([]const u8) {
    const path = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "tests/differential/" ++ v_run.name ++ ".rulings" });
    const text = Io.Dir.cwd().readFileAlloc(io, path, arena, .limited(1 << 22)) catch |e| switch (e) {
        error.FileNotFound => return .empty,
        else => return e,
    };
    var map: std.StringHashMapUnmanaged([]const u8) = .empty;
    var lines = std.mem.splitScalar(u8, text, '\n');
    var miscited: u32 = 0;
    while (lines.next()) |line| {
        if (line.len == 0 or line[0] == '#') continue;
        const sp = std.mem.findScalar(u8, line, ' ') orelse return error.RulingHasNoClause;
        try map.put(arena, line[0..sp], line[sp + 1 ..]);
        // ponytail: digital_device's 659 rulings cite VAMS §7.8, the contract
        // device's rule, not their fixture's clause: the lead decides that list.
        if (comptime std.mem.eql(u8, v_run.name, "digital_device")) continue;
        const fx = try Io.Dir.cwd().readFileAlloc(io, try std.fs.path.join(arena, &.{ repo_env.fixtureRoot(), line[0..sp] }), arena, .limited(1 << 26));
        if (cited.uncited(line[sp + 1 ..], fx)) |c| {
            std.debug.print("RULING " ++ v_run.name ++ ".rulings: {s} cites {s}, which the fixture's //! lrm and //! inherited lines do not\n", .{ line[0..sp], c });
            miscited += 1;
        }
    }
    if (miscited != 0) return error.RulingCitesAnotherClause;
    return map;
}

/// `tests/differential/float.certs`: `<path> <unit> old|new` per line,
/// `#` comments; a missing file is no certificate.
fn readCerts(arena: Allocator, io: Io) !Certs {
    const path = try std.fs.path.join(arena, &.{ repo_env.repoRoot(), "tests/differential/float.certs" });
    const text = Io.Dir.cwd().readFileAlloc(io, path, arena, .limited(1 << 24)) catch |e| switch (e) {
        error.FileNotFound => return .{},
        else => return e,
    };
    var rows: std.StringArrayHashMapUnmanaged(std.ArrayList(judge.Cert)) = .empty;
    var n: u32 = 0;
    var lines = std.mem.splitScalar(u8, text, '\n');
    while (lines.next()) |line| {
        if (line.len == 0 or line[0] == '#') continue;
        var f = std.mem.tokenizeScalar(u8, line, ' ');
        const rel = f.next() orelse return error.CertLineMalformed;
        const unit = try std.fmt.parseInt(u32, f.next() orelse return error.CertLineMalformed, 10);
        const side = std.meta.stringToEnum(judge.Side, f.next() orelse return error.CertLineMalformed) orelse return error.CertLineMalformed;
        const gop = try rows.getOrPut(arena, rel);
        if (!gop.found_existing) gop.value_ptr.* = .empty;
        try gop.value_ptr.append(arena, .{ .unit = unit, .side = side });
        n += 1;
    }
    var out: Certs = .{ .used = try arena.alloc(bool, n) };
    @memset(out.used, false);
    var first: u32 = 0;
    for (rows.keys(), rows.values()) |rel, list| {
        try out.rows.put(arena, rel, .{ .first = first, .certs = list.items });
        first += @intCast(list.items.len);
    }
    assert(first == n);
    return out;
}

/// Each `float.certs` line of a fixture this run compared that dropped no
/// block: printed and counted, as a stale `comp.xfail` line is.
fn staleCerts(c: *const Certs, fixtures: []const Fixture) u32 {
    var failed: u32 = 0;
    for (fixtures) |f| {
        const row = c.rows.get(f.rel) orelse continue;
        for (row.certs, c.used[row.first..][0..row.certs.len]) |cert, used| {
            if (used) continue;
            failed += 1;
            std.debug.print("STALE {s} {d} {t}: a float.certs line no block of this run needed\n", .{ f.rel, cert.unit, cert.side });
        }
    }
    return failed;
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
        // One line per fixture: its first difference (`report`'s `moved`).
        const gop = try set.getOrPut(arena, line[0..sp]);
        if (gop.found_existing) {
            std.debug.print("{s} names {s} twice: keep one line, its first difference\n", .{ rel, line[0..sp] });
            return error.ListNamesAFixtureTwice;
        }
        gop.value_ptr.* = line[sp + 1 ..];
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
