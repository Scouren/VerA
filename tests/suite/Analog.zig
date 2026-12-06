//! VerA as a harness `Compiler` for `zig build suite`: fixture -> verdict.
//! `//! reject` must refuse with every substring in the diagnostic; `//! warn`
//! must compile with each substring in a warning; anything else must compile,
//! build a native testbench, run, and print `ok=1` for every assertion. The
//! `want` of an assertion is a hand-derived literal, so VerA never supplies its
//! own expectation and no golden transcript exists.
//!
//! VerA is a process, not a library: one `vera --run` child per fixture
//! (`Fixtures.vera_exe`, the command line the conformance harness gives it,
//! `tests/differential/comp/fixture.zig` `argv`), judged by its stderr and
//! exit status. So the suite judges whichever driver it is handed.
//!
//! Contents:
//! - `pub fn compiler(cfg: *const harness.Config) harness.Compiler`
//! - `pub fn acceptRejectCompiler(cfg: *const harness.Config) harness.Compiler`

const Fixtures = @import("Fixtures.zig");
const Digital = @import("Digital.zig");
const Reject = @import("Reject.zig");
const Child = @import("Child.zig");
const std = @import("std");
const tb = @import("codegen").bench;
const options = @import("suite_options");
const Io = std.Io;
const Fixture = harness.Fixture;
const Result = harness.Result;
const verifyRejected = Reject.verifyRejected;

const harness = Fixtures;
const digital = Digital;

const Tally = struct { total: usize, failed: usize };

/// VerA at full depth: compile, build a testbench, run it, read the `ok=`
/// columns. `cfg` must outlive the returned plug.
pub fn compiler(cfg: *const harness.Config) harness.Compiler {
    return .{
        .name = "vera",
        .runs = true,
        .owns_xfail = true,
        .ctx = cfg,
        .check = check,
    };
}

/// VerA held to what a foreign compiler is held to (accept or refuse only:
/// `vera --check`), so the timing table asks the question it times.
pub fn acceptRejectCompiler(cfg: *const harness.Config) harness.Compiler {
    return .{
        .name = "vera",
        .runs = false,
        // `//! xfail` marks debt against the full claim; a fixture that compiles
        // and then computes a wrong number is met here and would XPASS.
        .owns_xfail = false,
        .ctx = cfg,
        .check = checkAcceptReject,
    };
}

// ---- private ----

const Mode = enum { run, check, lint };

/// `vera`'s arguments for fixture `f`: `fixture.zig` `argv`'s rules (the
/// conformance harness's `vera.conf`), plus the suite's knobs. `work` is the
/// child's work directory (`--run` only).
fn argv(arena: std.mem.Allocator, cfg: *const harness.Config, f: Fixture, d: tb.Spec, mode: Mode, work: []const u8, spice: ?[]const u8) ![]const []const u8 {
    var a: std.ArrayList([]const u8) = .empty;
    try a.append(arena, harness.vera_exe orelse return error.NoVeraExe);
    try a.append(arena, switch (mode) {
        .run => "--run",
        .check => "--check",
        .lint => "--check",
    });
    const rel = f.path[@min(f.root.len + 1, f.path.len)..];
    if (std.mem.startsWith(u8, rel, "verilog-a/")) try a.append(arena, "--sim=verilogA");
    try a.appendSlice(arena, &.{ "--no-std-defs", "-I", try harness.includeDir(arena), "-I", f.dir() });
    // W0650 is about speed, and every fixture that probes a node trips it;
    // allowing it keeps the transcript about the model rather than about
    // float modes, unless a `//! warn` names it.
    for (d.harness.warn) |p| {
        if (std.mem.eql(u8, p, "W0650")) break;
    } else try a.append(arena, "--allow=W0650");
    if (mode == .run) {
        try a.appendSlice(arena, &.{ "--validate-contract", "--work-dir", work, "--zig", options.zigExe() });
        try a.append(arena, try arena.print("--optimize={s}", .{cfg.fixture_opt}));
        if (cfg.fixture_backend) |be| try a.append(arena, try arena.print("--zig-backend={s}", .{be}));
        // `--perturb`: check.vh moves every want by a relative δ.
        if (harness.perturb) |p| try a.append(arena, try arena.print("-DVERA_PERTURB={e}", .{p}));
        // A driver that refuses the flag FAILs the fixture with its usage
        // error: unsupported fails, never skips.
        if (harness.certify and d.harness.fd_exempt == null) try a.append(arena, "--certify");
    }
    if (spice) |p| try a.appendSlice(arena, &.{ "--spice", p });
    try a.append(arena, f.path);
    return a.items;
}

/// A `--check`/`--lint` child does not read a testbench's `//! spice` cards
/// (only `--run` does), so the fixture's cards are written to a file the
/// child is handed as `--spice`, as annex E.2 has it. Null without cards.
fn spiceFile(arena: std.mem.Allocator, io: Io, f: Fixture, d: tb.Spec) !?[]const u8 {
    if (d.harness.spice.len == 0) return null;
    const dir = try std.fs.path.join(arena, &.{ options.workRoot(), "spice-cards", std.fs.path.basename(f.root), f.slug });
    try Io.Dir.cwd().createDirPath(io, dir);
    const path = try std.fs.path.join(arena, &.{ dir, "cards.sp" });
    // `.INCLUDE`/`.LIB` resolve beside the netlist, which here is the work
    // directory: a quoted relative name is made absolute against the fixture's.
    var text: std.ArrayList(u8) = .empty;
    var rest = d.harness.spice;
    while (std.mem.findScalar(u8, rest, '"')) |open| {
        const close = std.mem.findScalarPos(u8, rest, open + 1, '"') orelse break;
        try text.appendSlice(arena, rest[0 .. open + 1]);
        if (!std.fs.path.isAbsolute(rest[open + 1 .. close])) try text.print(arena, "{s}/", .{f.dir()});
        try text.appendSlice(arena, rest[open + 1 .. close + 1]);
        rest = rest[close + 1 ..];
    }
    try text.appendSlice(arena, rest);
    try Io.Dir.cwd().writeFile(io, .{ .sub_path = path, .data = text.items });
    return path;
}

fn checkAcceptReject(
    ctx: *const anyopaque,
    _: std.mem.Allocator,
    io: Io,
    arena: std.mem.Allocator,
    f: Fixture,
    _: []const u8,
    d: tb.Spec,
    w: *Io.Writer,
) anyerror!Result {
    const cfg: *const harness.Config = @ptrCast(@alignCast(ctx));
    const got = try Child.capture(arena, io, try argv(arena, cfg, f, d, .check, "", try spiceFile(arena, io, f, d)));
    const must_reject = d.harness.reject.len != 0;
    if ((got.exit == 0) == !must_reject) return .met;
    if (must_reject) {
        try w.print("FAIL {s}: the LRM says this must not compile, and vera accepted it.\n", .{f.path});
    } else {
        try w.print("FAIL {s}: must compile, and vera refused it (exit {d}):\n{s}\n", .{ f.path, got.exit, got.stderr });
    }
    return .unmet;
}

fn check(
    ctx: *const anyopaque,
    _: std.mem.Allocator,
    io: Io,
    arena: std.mem.Allocator,
    f: Fixture,
    _: []const u8,
    d: tb.Spec,
    w: *Io.Writer,
) anyerror!Result {
    const cfg: *const harness.Config = @ptrCast(@alignCast(ctx));
    if (d.harness.reject.len != 0) return verifyRejected(arena, io, try argv(arena, cfg, f, d, .lint, "", try spiceFile(arena, io, f, d)), f, d, w);
    // One work directory per fixture, keyed on the whole relative path: two
    // fixtures may declare the same module name AND share a file name, and a
    // shared scratch would race them onto one `device.zig`. The child runs
    // there, so §9.5 file I/O resolves in a per-fixture namespace.
    const work = try std.fs.path.join(arena, &.{ options.workRoot(), "torture", std.fs.path.basename(f.root), f.slug });
    try Io.Dir.cwd().createDirPath(io, work);
    const got = Child.captureIn(arena, io, try argv(arena, cfg, f, d, .run, work, null), work) catch |err| {
        try w.print("FAIL {s}: spawning vera: {t}\n", .{ f.path, err });
        return .unmet;
    };
    return judgeRun(arena, f, d, got.stderr, got.exit, w);
}

// ---------------------------------------------------------------------------
// The run half: the expected behavior is a transcript the model asserts itself
// ---------------------------------------------------------------------------

/// One `vera --run`'s verdict from its stderr (the transcript, then the
/// compile's diagnostics) and its exit status (the testbench's, or the
/// compile's refusal).
fn judgeRun(arena: std.mem.Allocator, f: Fixture, d: tb.Spec, stderr: []const u8, exit: u8, w: *Io.Writer) !Result {
    // Exit status is part of the oracle, even when earlier assertions passed.
    // Fatal-task fixtures opt into their expected status with `//! exit`.
    const got = if (exit == d.harness.expected_exit) stderr else try arena.print("{s}FAIL: <vera --run exit {d}, expected {d}>\n", .{ stderr, exit, d.harness.expected_exit });

    if (d.harness.nowarn and headline(got, "warning[")) {
        try w.print("FAIL {s}: `//! nowarn`, and the run warned:\n{s}\n", .{ f.path, got });
        return .unmet;
    }
    // `//! warn`: every pattern is a code or a substring of one rendered
    // warning (the compile's, or one the built device prints, W1051).
    for (d.harness.warn) |pattern| if (!warned(got, pattern)) {
        try w.print("FAIL {s}: no warning matches: \"{s}\" (neither the compile nor the run printed one)\n{s}\n", .{ f.path, pattern, got });
        return .unmet;
    };

    // THE ASSERTION, and the only one there is.
    const tally = countVerdicts(got);
    if (harness.perturb != null) return perturbed(f, got, w);
    if (d.harness.expected_checks) |expected| {
        if (tally.total != expected) {
            try w.print("FAIL {s}: observed {d} assertion(s), expected exactly {d}\n", .{
                f.path, tally.total, expected,
            });
            return .unmet;
        }
    }
    if (tally.failed != 0) {
        try w.print("FAIL {s}: {d} of {d} assertion(s) reported ok=0:\n", .{
            f.path, tally.failed, tally.total,
        });
        var lines = std.mem.splitScalar(u8, got, '\n');
        while (lines.next()) |line| {
            if (std.mem.find(u8, line, "ok=0") != null) try w.print("    {s}\n", .{line});
        }
        return .unmet;
    }

    // `//! reject-run`: the run refused, by name, and only for the named
    // rules (`reject-only`'s test, on the run's `error[...]` lines).
    for (d.harness.reject_run) |pattern| if (!digital.errorSays(got, &.{pattern}, .any)) {
        try w.print("FAIL {s}: `//! reject-run`: no run-time `error[` line holds \"{s}\":\n{s}\n", .{ f.path, pattern, got });
        return .unmet;
    };
    if (d.harness.reject_run.len != 0 and !digital.errorSays(got, d.harness.reject_run, .every)) {
        try w.print("FAIL {s}: `//! reject-run`, and a second run-time error fired:\n{s}\n", .{ f.path, got });
        return .unmet;
    }

    // A fixture may also report failure in prose — a §9.7.3 severity task, or a
    // computed verdict that is not an `ok=` column. A run-time refusal's run
    // may say FAIL about itself (the mixed runner's "the digital half did not
    // run"); it is judged by its status and `error[` lines above, so only
    // `judgeRun`'s status line counts against it.
    if (std.mem.find(u8, got, if (d.harness.reject_run.len != 0) "FAIL: <vera --run" else "FAIL") != null) {
        try w.print("FAIL {s}: the testbench itself reported a failure:\n{s}\n", .{ f.path, got });
        return .unmet;
    }

    // A run-time refusal is its own assertion (`decide` lets it through lint).
    if (tally.total == 0 and d.harness.reject_run.len == 0) {
        try w.print(
            "{s}: compiled and ran, but asserted nothing.\n",
            .{f.path},
        );
        return .unasserted;
    }
    return .met;
}

/// A `--perturb` transcript's verdict: every want was moved, so every check
/// must now print a failing verdict. Each `ok=1` left is LOOSE, named
/// here. The runner's own directive checks (`//! noise`,
/// `acstim`, `acdyn`, `qsite`, `seed`, `limit`, `abstol`) are not the
/// fixture's: check.vh does not move their wants, and whether they can fail
/// is the runner's property (its exact or 1e-12 comparisons, pinned by
/// src/codegen/exe/tb/test.zig and tests/canary), so they are left out.
fn perturbed(f: Fixture, got: []const u8, w: *Io.Writer) !Result {
    var own: Tally = .{ .total = 0, .failed = 0 };
    var runner_checks: usize = 0;
    var lines = std.mem.splitScalar(u8, got, '\n');
    while (lines.next()) |line| {
        const at = std.mem.find(u8, line, "ok=") orelse continue;
        if (directiveCheck(line)) {
            runner_checks += 1;
            continue;
        }
        own.total += 1;
        const rest = line[at + 3 ..];
        if (!(rest.len != 0 and rest[0] == '1' and (rest.len == 1 or std.ascii.isWhitespace(rest[1])))) own.failed += 1;
    }
    if (own.total == 0) return if (runner_checks != 0) .met else .unasserted;
    if (own.failed == own.total) return .met;
    try w.print("FAIL {s}: {d} of {d} check(s) still pass with their want perturbed:\n", .{ f.path, own.total - own.failed, own.total });
    lines = std.mem.splitScalar(u8, got, '\n');
    while (lines.next()) |line| {
        if (directiveCheck(line)) continue;
        const at = std.mem.find(u8, line, "ok=1") orelse continue;
        if (at + 4 == line.len or std.ascii.isWhitespace(line[at + 4])) try w.print("LOOSE {s}: {s}\n", .{ f.path, line });
    }
    return .unmet;
}

/// Whether a verdict line is one the runner prints for a device-table
/// directive (`tb/runner.zig`), not a check the fixture wrote.
fn directiveCheck(line: []const u8) bool {
    const tags = [_][]const u8{ "noise[", "noise count", "acstim[", "acstim count", "acdyn[", "qsite[", "qsite count", "seed[", "limit[", "abstol[", "meta[", "meta count" };
    for (tags) |t| if (std.mem.startsWith(u8, line, t)) return true;
    return false;
}

/// Count the `ok=` verdicts a transcript carries. `ok=1` passes, anything else
/// fails — a malformed verdict is not a pass.
fn countVerdicts(text: []const u8) Tally {
    var t: Tally = .{ .total = 0, .failed = 0 };
    var rest = text;
    while (std.mem.find(u8, rest, "ok=")) |at| {
        rest = rest[at + "ok=".len ..];
        t.total += 1;
        const is_one = rest.len != 0 and rest[0] == '1' and
            (rest.len == 1 or std.ascii.isWhitespace(rest[1]));
        if (!is_one) t.failed += 1;
    }
    return t;
}

/// Whether a line of `text` starts with `prefix` (leading blanks skipped):
/// a rendered diagnostic's headline.
fn headline(text: []const u8, prefix: []const u8) bool {
    var lines = std.mem.splitScalar(u8, text, '\n');
    while (lines.next()) |line| {
        if (std.mem.startsWith(u8, std.mem.trimStart(u8, line, " \t"), prefix)) return true;
    }
    return false;
}

/// Whether one rendered `warning[...]` diagnostic in `text` says `pattern`:
/// its headline or a line under it, up to a blank line or the next headline.
fn warned(text: []const u8, pattern: []const u8) bool {
    std.debug.assert(pattern.len != 0);
    var in = false;
    var lines = std.mem.splitScalar(u8, text, '\n');
    while (lines.next()) |raw| {
        const line = std.mem.trim(u8, raw, " \t\r");
        if (std.mem.startsWith(u8, line, "warning[")) in = true //
        else if (line.len == 0 or std.mem.startsWith(u8, line, "error[")) in = false;
        if (in and std.mem.find(u8, line, pattern) != null) return true;
    }
    return false;
}

test "a perturbed run judges the fixture's checks, not the runner's directive tables" {
    var aw: Io.Writer.Allocating = .init(std.testing.allocator);
    defer aw.deinit();
    const f: Fixture = .{ .path = "x.va", .root = ".", .slug = "x" };
    // Every own check flipped; a directive check still ok=1 is not LOOSE.
    try std.testing.expectEqual(Result.met, try perturbed(f, "own got=1 want=1.001 ok=0\nnoise[0] got=a want=a ok=1\n", &aw.writer));
    // Only directive checks: the runner's comparisons are what can fail.
    try std.testing.expectEqual(Result.met, try perturbed(f, "limit[0].g got=1 want=1 ok=1\n", &aw.writer));
    try std.testing.expectEqual(Result.unasserted, try perturbed(f, "nothing\n", &aw.writer));
    // An own check that survives is LOOSE, by name.
    try std.testing.expectEqual(Result.unmet, try perturbed(f, "loose got=1 want=1.001 ok=1\n", &aw.writer));
    try std.testing.expect(std.mem.find(u8, aw.written(), "LOOSE x.va: loose") != null);
}

test "verdicts are counted, and a malformed one is not a pass" {
    try std.testing.expectEqual(Tally{ .total = 0, .failed = 0 }, countVerdicts("no verdicts here"));
    try std.testing.expectEqual(Tally{ .total = 2, .failed = 0 }, countVerdicts("a ok=1\nb ok=1\n"));
    try std.testing.expectEqual(Tally{ .total = 2, .failed = 1 }, countVerdicts("a ok=1\nb ok=0\n"));
    try std.testing.expectEqual(Tally{ .total = 1, .failed = 1 }, countVerdicts("a ok=\n"));
    try std.testing.expectEqual(Tally{ .total = 1, .failed = 0 }, countVerdicts("a ok=1"));
    for ([_][]const u8{ "ok=10", "ok=1garbage", "ok=1.0", "ok=-1", "ok=" }) |bad| {
        try std.testing.expectEqual(Tally{ .total = 1, .failed = 1 }, countVerdicts(bad));
    }
}

test "declared check count rejects missing and duplicated observations" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    var report: Io.Writer.Allocating = .init(arena);
    const f: Fixture = .{ .path = "x.va", .root = ".", .slug = "x" };
    const one = "single observation ok=1\n";
    try std.testing.expectEqual(Result.unmet, try judgeRun(arena, f, .{ .harness = .{ .expected_checks = 2 } }, one, 0, &report.writer));
    try std.testing.expect(std.mem.find(u8, report.written(), "observed 1 assertion(s), expected exactly 2") != null);
    try std.testing.expectEqual(Result.met, try judgeRun(arena, f, .{ .harness = .{ .expected_checks = 1 } }, one, 0, &report.writer));
    try std.testing.expectEqual(Result.unmet, try judgeRun(arena, f, .{ .harness = .{ .expected_checks = 1 } }, one ++ one, 0, &report.writer));
    try std.testing.expect(std.mem.find(u8, report.written(), "observed 2 assertion(s), expected exactly 1") != null);
}

test "a fatal exit after a passing assertion must be explicitly expected" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    var report: Io.Writer.Allocating = .init(arena);
    const f: Fixture = .{ .path = "x.va", .root = ".", .slug = "x" };
    const got = "before fatal got=1 want=1 ok=1\n";
    try std.testing.expectEqual(Result.unmet, try judgeRun(arena, f, .{}, got, 1, &report.writer));
    try std.testing.expect(std.mem.find(u8, report.written(), "exit 1, expected 0") != null);
    try std.testing.expectEqual(Result.met, try judgeRun(arena, f, .{ .harness = .{ .expected_exit = 1 } }, got, 1, &report.writer));
}

test "a warning is matched in its own rendered block, by code or text" {
    const text = "a got=1 want=1 ok=1\nwarning[W0750]: the testbench inserts no timepoint at it\n  --> x.va:3:5\n  = note: grid\n\nerror[E0101]: other\n";
    try std.testing.expect(warned(text, "W0750"));
    try std.testing.expect(warned(text, "grid"));
    try std.testing.expect(!warned(text, "E0101"));
    try std.testing.expect(!warned(text, "ok=1"));
    try std.testing.expect(headline(text, "warning["));
    try std.testing.expect(!headline("no warning[ here\n", "warning["));
}
