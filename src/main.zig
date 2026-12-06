//! `vera`'s command-line driver (old-final:docs/rewrite/comp.md): argv -> one
//! `Compilation.Config` -> `Compilation.update` -> what it built printed, the
//! diagnostics on stderr, the exit status.
//!
//! Exit status: 0 on success (warnings do not fail), 1 on a diagnosed
//! error, 2 on a usage error, 126 (`Compilation.exitStatus`) when every
//! error names a stage `vera` does not have yet (E1106-E1110).
//!
//! Like Zig's `main.zig`, `main` owns the `Io`: an `Io.Threaded` whose
//! workers get `Config.stack_size` stacks and whose limits are `-j`.
//!
//! Cites: IEEE 1800 (refused, E1104); the rest are the stages'.
//!
//! Contents:
//! - `pub fn main(init: std.process.Init.Minimal) !u8`
//! - `pub const Options`: one command line as typed (every flag a field)
//! - `pub fn parse(cli: *Options, gpa: Allocator, args: anytype, out: *Io.Writer, err: *Io.Writer) ParseError!?u8`
//! - `pub fn resolve(cli: *Options, err: *Io.Writer) Io.Writer.Error!?u8`
//! - `pub fn configOf(cli: *const Options, paths: []const []const u8, thread_limit: u32) Config`
//! - `fn globalCache(...)`, `const usage_text`: the global cache directory, `--help`'s text

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const Io = std.Io;
const vams = @import("vams");
const Compilation = @import("vera");
const lsp = @import("lsp.zig");
const Diag = vams.Diag;
const Config = Compilation.Config;
const diag = vams.Diag;
const Display = Config.Display;
/// The VerA release: what `--version` prints.
const vera_version = @import("contract").vera_version;

/// Returns the process exit status (see the file header).
pub fn main(init: std.process.Init.Minimal) !u8 {
    // wasm32-wasi is single-threaded: `SmpAllocator` asserts threads.
    const gpa = if (@import("builtin").single_threaded) std.heap.wasm_allocator else std.heap.smp_allocator;
    var threaded: Io.Threaded = .init(gpa, .{ .stack_size = Config.stack_size, .argv0 = .init(init.args), .environ = init.environ });
    defer threaded.deinit();
    const io = threaded.io();
    var stdout_buf: [1 << 16]u8 = undefined;
    var stdout = Io.File.stdout().writerStreaming(io, &stdout_buf);
    var stderr_buf: [1 << 16]u8 = undefined;
    var stderr = Io.File.stderr().writerStreaming(io, &stderr_buf);
    const status = drive(gpa, io, &threaded, init, &stdout.interface, &stderr.interface);
    const out_flushed = stdout.interface.flush();
    const err_flushed = stderr.interface.flush();
    const code = try status;
    try out_flushed;
    try err_flushed;
    return code;
}

// ---- private ----

fn drive(gpa: Allocator, io: Io, threaded: *Io.Threaded, init: std.process.Init.Minimal, out: *Io.Writer, err: *Io.Writer) !u8 {
    var cli: Options = .{};
    defer cli.deinit(gpa);
    var argv = try init.args.iterateAllocator(gpa);
    defer argv.deinit();
    _ = argv.skip();
    if (try parse(&cli, gpa, &argv, out, err)) |code| return code;
    try backendWarning(&cli, err);
    if (try resolve(&cli, err)) |code| return code;
    if (cli.lsp) {
        var stdin_buf: [1 << 16]u8 = undefined;
        var stdin = Io.File.stdin().readerStreaming(io, &stdin_buf);
        return lsp.serve(gpa, io, &cli, &stdin.interface, out, err);
    }
    assert(cli.paths.items.len != 0);
    const in_path = cli.paths.items[0];
    const json = cli.json;
    const color = switch (cli.color) {
        .always => true,
        .never => false,
        .auto => Io.File.stderr().isTty(io) catch false,
    };
    if (try refuseLanguage(gpa, in_path, json, err)) |code| return code;
    const digital = std.mem.eql(u8, std.fs.path.extension(in_path), ".v");
    if (try refuseFlags(&cli, digital, in_path, err)) |code| return code;

    var arena_state: std.heap.ArenaAllocator = .init(gpa);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    if (try contractTree(io, arena, &cli, digital, err)) |code| return code;
    const threads: u32 = @intCast(@max(1, std.Thread.getCpuCount() catch 1));
    var config = configOf(&cli, cli.paths.items, threads);
    config.environ = init.environ;
    if (cli.emit_osdi) {
        var env = try init.environ.createMap(arena);
        config.artifact_cache = try globalCache(arena, &env, "vera-osdi");
    }
    // Zig's `setThreadLimit`: `thread_limit` threads, the main one included.
    threaded.setAsyncLimit(.limited(config.thread_limit - 1));
    threaded.concurrent_limit = .limited(config.thread_limit - 1);

    const comp = try Compilation.create(gpa, io, config);
    defer comp.destroy();
    try comp.update();
    var bundle = try comp.getAllErrors();
    defer bundle.deinit(gpa);
    const o = &comp.outputs;
    // A `--param` refusal (status 2) is the old driver's: the line alone.
    if (o.status == 2) {
        try err.writeAll(o.err.items);
        return 2;
    }
    // `--run`: the testbench runs first, inheriting both streams; the old
    // driver's buffered stderr put its own lines and the warnings after
    // the transcript.
    const ran: ?u8 = if (o.exe != null and config.target == .run and !bundle.failed()) try runTestbench(io, arena, o.exe.?, o.plusargs) else null;
    try out.writeAll(o.out.items);
    try err.writeAll(o.err.items);
    if (bundle.count() != 0 or bundle.header().suppressed != 0) {
        const sources = try comp.sources();
        if (json) try Diag.renderJson(bundle, sources, err) else try Diag.render(bundle, sources, err, .{ .palette = if (color) .on else .off });
        try err.flush();
    }
    if (bundle.failed()) return @max(o.status, Compilation.exitStatus(bundle));
    if (ran) |code| return code;
    const bin = o.exe orelse return o.status;
    try out.print("{s}\n", .{bin});
    return 0;
}

/// `--run`: the testbench inherits both streams, before anything else is
/// printed, and its exit status is `vera`'s (IEEE 1364-2005 §17.10: the
/// plusargs are its arguments).
fn runTestbench(io: Io, arena: Allocator, bin: []const u8, plusargs: []const []const u8) !u8 {
    const argv = try arena.alloc([]const u8, 1 + plusargs.len);
    argv[0] = bin;
    @memcpy(argv[1..], plusargs);
    var child = try std.process.spawn(io, .{ .argv = argv });
    return switch (try child.wait(io)) {
        .exited => |c| c,
        else => 1,
    };
}

/// Refuses an input whose language has no compilation path: IEEE 1800 is
/// E1104, VHDL a plain refusal. Null for any other extension.
fn refuseLanguage(gpa: Allocator, in_path: []const u8, json: bool, err: *Io.Writer) !?u8 {
    const ext = std.fs.path.extension(in_path);
    if (std.mem.eql(u8, ext, ".sv")) {
        var w: Diag.Wip = .init(gpa);
        defer w.deinit();
        try w.add(.parse, .E1104, .none, "`{s}` is an IEEE 1800 source", .{in_path});
        var d = try w.toOwnedBundle();
        defer d.deinit(gpa);
        if (json) try Diag.renderJson(d, &.{}, err) else try Diag.render(d, &.{}, err, .{});
        return 2;
    }
    if (std.mem.eql(u8, ext, ".vhd") or std.mem.eql(u8, ext, ".vhdl")) {
        try err.print("error: {s}: this language extension has no enabled compilation path\n", .{in_path});
        try err.writeAll("note: use --run FILE.v for the documented digital Verilog execution subset\n");
        return 2;
    }
    return null;
}

/// The old driver's refusals of the flags the source's language cannot
/// take (`src/main.zig` `refuseFlags`, `old-final:src/cli/digital.zig` `run`).
fn refuseFlags(cli: *const Options, digital: bool, in_path: []const u8, err: *Io.Writer) Io.Writer.Error!?u8 {
    assert(cli.paths.items.len != 0);
    if (cli.sim == .verilog and !digital) return refused(err, "error: --sim=verilog compiles IEEE 1364 designs (.v); `{s}` is not one\n", in_path);
    if (cli.sim == .verilog_a and digital) return refused(err, "error: --sim=verilogA compiles Verilog-A models (.va); `{s}` is a digital design\n", in_path);
    if (!digital) {
        if (cli.paths.items.len > 1) return refused(err, "error: more than one input file\n", "");
        if (cli.libmaps.items.len != 0 or cli.search.items.len != 0) return refused(err, "error: --libmap and -L configure a .v design's libraries\n", "");
    }
    if (cli.logic_flag) |f| if (!digital or cli.run_exe) return refused(err, "error: {s} builds a .v design's executable; it takes --emit-exe and a .v file\n", f);
    if (!digital and cli.emit_rtlil) return refused(err, "error: {s}: --emit-rtlil takes an IEEE 1364 design (.v)\n", in_path);
    if (!digital and cli.elab) return refused(err, "error: {s}: --elab takes an IEEE 1364 design (.v); --lint elaborates a Verilog-A/AMS source\n", in_path);
    if (digital and cli.emit_verilog) return refused(err, "error: {s}: --emit-verilog takes a Verilog-A model (.va)\n", in_path);
    if (digital) {
        const device = cli.emit_zig or cli.check or cli.emit_so;
        if (!cli.emit_rtlil and !cli.elab and ((cli.exe_flag == null) == !device or cli.lint_flag or (cli.out_path != null and !cli.emit_zig and !cli.emit_osdi)))
            return refused(err, "error: digital .v source takes --run or --emit-exe, or --emit-zig, --check or --emit-so for a contract device\n", "");
    }
    return null;
}

fn refused(err: *Io.Writer, comptime fmt: []const u8, arg: []const u8) Io.Writer.Error!?u8 {
    if (comptime std.mem.find(u8, fmt, "{s}") != null) try err.print(fmt, .{arg}) else try err.writeAll(fmt);
    return 2;
}

/// When a `zig` build needs a contract, checks a typed `--contract` and,
/// without one, writes this vera's own `lib/` tree under the work
/// directory and points `cli.contract_path` into it (the old driver's
/// `contractTree`).
fn contractTree(io: Io, arena: Allocator, cli: *Options, digital: bool, err: *Io.Writer) !?u8 {
    const builds = cli.check or cli.emit_so or (cli.exe_flag != null and !(digital and cli.run_exe));
    if (!builds) return null;
    if (cli.contract_path) |p| Io.Dir.cwd().access(io, p, .{}) catch |e| {
        try err.print("error: --contract {s}: {t}\n", .{ p, e });
        return 2;
    };
    const wd = cli.work_dir orelse ".zig-cache/vera-tb";
    const c = simTree(io, arena, wd) catch |e| {
        try err.print("error: writing the engine sources under {s} failed: {t}\n", .{ wd, e });
        return 1;
    };
    // `--contract` names the contract only: the runtime is this compiler's.
    cli.runtime_tree = std.fs.path.dirname(std.fs.path.dirname(std.fs.path.dirname(c).?).?).?; // c is <tree>/lib/std/contract.zig
    if (cli.contract_path == null) cli.contract_path = c;
    if (cli.emit_osdi) cli.dyn_path = try std.fs.path.join(arena, &.{ std.fs.path.dirname(c).?, "osdi.zig" });
    assert(cli.contract_path != null);
    return null;
}

/// Writes the embedded `lib/` and Gompute trees under `dir`, each file atomically (a
/// concurrent `vera` writing the same tree never exposes half a
/// file); returns the `contract` root.
fn simTree(io: Io, arena: Allocator, dir: []const u8) ![]const u8 {
    assert(dir.len != 0);
    const root = try std.fs.path.join(arena, &.{ dir, "vera-src" });
    var d = try Io.Dir.cwd().createDirPathOpen(io, root, .{});
    defer d.close(io);
    // `lib/`, then Gompute's math beside it as `gompute/` (std_kernels'
    // `gompute_math`), as the switch-over ships it (old-final:lib/TODO.md §12).
    const files = @import("sim_sources").files ++ @import("gompute_sources").files;
    comptime assert(files.len != 0);
    for (files) |f| {
        var af = try d.createFileAtomic(io, f[0], .{ .make_path = true, .replace = true });
        defer af.deinit(io);
        try af.file.writeStreamingAll(io, f[1]);
        try af.replace(io);
    }
    return std.fs.path.join(arena, &.{ root, "lib", "std", "contract.zig" });
}

/// The old driver's warning: the self-hosted backend takes `-O` and does not
/// optimise, so a Release testbench or library built with it is only as fast
/// as Debug minus the safety checks.
fn backendWarning(cli: *const Options, err: *Io.Writer) Io.Writer.Error!void {
    const opt = cli.optimize orelse if (cli.exe_flag != null) std.lang.Optimize.debug else .fast;
    const backend: Config.ZigBackend = if (cli.zig_backend) |b| switch (b) {
        .llvm => .llvm,
        .self_hosted => .self_hosted,
    } else .auto(opt, @import("builtin").target.cpu.arch);
    if ((cli.exe_flag != null or cli.emit_so) and backend == .self_hosted and opt != .debug)
        try err.print("warning: --zig-backend=native does not optimise; the {t} artifact is unoptimised\n", .{opt});
}

test backendWarning {
    // Oracle: src/main.zig's text and condition (a testbench or library,
    // self-hosted, above Debug).
    const gpa = std.testing.allocator;
    for ([_]struct { []const []const u8, []const u8 }{
        .{ &.{ "--zig-backend=native", "--optimize=ReleaseFast", "--emit-so", "a.va" }, "warning: --zig-backend=native does not optimise; the fast artifact is unoptimised\n" },
        .{ &.{ "--zig-backend=native", "--emit-so", "a.va" }, "warning: --zig-backend=native does not optimise; the fast artifact is unoptimised\n" },
        .{ &.{ "--zig-backend=llvm", "--emit-so", "a.va" }, "" },
        .{ &.{ "--zig-backend=native", "--run", "a.va" }, "" },
        .{ &.{ "--zig-backend=native", "--optimize=ReleaseFast", "a.va" }, "" },
    }) |r| {
        var cli: Options = .{};
        defer cli.deinit(gpa);
        var it: TestArgv = .{ .items = r[0] };
        var discard: Io.Writer.Discarding = .init(&.{});
        try std.testing.expectEqual(@as(?u8, null), try parse(&cli, gpa, &it, &discard.writer, &discard.writer));
        var err: Io.Writer.Allocating = .init(gpa);
        defer err.deinit();
        try backendWarning(&cli, &err.writer);
        try std.testing.expectEqualStrings(r[1], err.written());
    }
}

test {
    _ = lsp;
}

// ---- the command line as typed ----

/// One command line, as typed: one field per flag, filled by `parse`, settled by
/// `resolve`, then turned into one `Compilation.Config` by `config`. Every slice
/// borrows from the argv iterator; the lists are owned and freed by `deinit`. A
/// later flag of the same kind overwrites an earlier one except where a field
/// says otherwise.
pub const Options = struct {
    levels: vams.Diag.Levels = .empty,
    include_dirs: std.ArrayList([]const u8) = .empty,
    defines: std.ArrayList([]const u8) = .empty,
    overrides: std.ArrayList(Config.Override) = .empty,
    /// The inputs; `paths[0]` is the one compiled.
    paths: std.ArrayList([]const u8) = .empty,
    libmaps: std.ArrayList([]const u8) = .empty,
    search: std.ArrayList([]const u8) = .empty,
    emit_zig: bool = false,
    json: bool = false,
    color: Color = .auto,
    unknown_bound: ?f64 = null,
    discipline_resolution: @FieldType(Config, "discipline_resolution") = .basic,
    std_defs: bool = true,
    language: vams.Ast.KeywordSet = .vams_2023,
    sim: Config.Sim = .verilog_ams,
    /// `--sim=` and `--std=` as typed, for `resolve`'s conflict.
    sim_flag: ?[]const u8 = null,
    std_flag: ?[]const u8 = null,
    out_path: ?[]const u8 = null,
    expect_module: ?[]const u8 = null,
    emit_verilog: bool = false,
    emit_rtlil: bool = false,
    digital_pins: ?[]const u8 = null,
    power_pins: bool = false,
    vdd: f64 = 1.8,
    check: bool = false,
    validate_contract: bool = false,
    emit_so: bool = false,
    emit_osdi: bool = false,
    /// `--emit-zig` typed, as opposed to implied by `-o`.
    emit_zig_typed: bool = false,
    run_exe: bool = false,
    display: Config.Display = .record,
    jac_f32: bool = false,
    jac_f32_host: bool = false,
    lint_flag: bool = false,
    elab: bool = false,
    lsp: bool = false,
    display_flag: ?Config.Display = null,
    /// The last flag that implies codegen.
    codegen_flag: ?[]const u8 = null,
    /// `--emit-exe` or `--run`, whichever was typed last.
    exe_flag: ?[]const u8 = null,
    contract_path: ?[]const u8 = null,
    /// The tree `simTree` wrote (`<work-dir>/vera-src`): the runtime a build
    /// reads, whatever `--contract` names (`Config.runtime`).
    runtime_tree: ?[]const u8 = null,
    dyn_path: ?[]const u8 = null,
    work_dir: ?[]const u8 = null,
    zig_exe: []const u8 = "zig",
    debug_info: bool = false,
    /// `--strict-units` (internal): every unit strict, ignoring the verdict.
    strict_units: bool = false,
    /// `--certify` (internal): `Config.certify`.
    certify: bool = false,
    /// Null: Debug for a testbench, ReleaseFast otherwise.
    optimize: ?std.lang.Optimize = null,
    /// `--zig-backend=`: null is `auto`.
    zig_backend: ?enum { llvm, self_hosted } = null,
    jobs: ?u32 = null,
    spice_path: ?[]const u8 = null,
    protect_keys: ?[]const u8 = null,
    schedule: Schedule = .static,
    event_budget: u64 = 10_000_000,
    logic: Logic = .auto,
    logic_flag: ?[]const u8 = null,
    negative_timing: bool = false,
    /// `--test-check-pause-ms=`, a test hook.
    check_pause_ms: u32 = 0,

    /// `--color=`.
    pub const Color = enum { auto, always, never };
    /// `--schedule=`: the native executable's process order.
    pub const Schedule = enum { static, fifo };
    /// `--state=` / `--two-state`.
    pub const Logic = enum { auto, two, four };

    /// Frees the lists; `gpa` is the one `parse` was given.
    pub fn deinit(o: *Options, gpa: Allocator) void {
        o.include_dirs.deinit(gpa);
        o.defines.deinit(gpa);
        o.overrides.deinit(gpa);
        o.paths.deinit(gpa);
        o.libmaps.deinit(gpa);
        o.search.deinit(gpa);
        o.* = undefined;
    }
};

// ---- argv to Options to Config ----

/// Every way `parse` fails: the lists could not grow, or `out`/`err` could
/// not take the answer. `cli` keeps what it read before the failure.
pub const ParseError = Allocator.Error || Io.Writer.Error;

/// A whole-argument flag. Those that take a value read the next argument.
const Switch = enum {
    help,
    version,
    explain,
    lint,
    elab,
    lsp,
    emit_zig,
    emit_verilog,
    emit_rtlil,
    digital_pins,
    power_pins,
    check,
    emit_so,
    emit_osdi,
    emit_exe,
    run,
    validate_contract,
    jac_f32,
    jac_f32_host,
    contract,
    param,
    dyn,
    work_dir,
    debug_info,
    strict_units,
    certify,
    zig,
    negative_timing,
    two_state,
    out,
    spice,
    libmap,
    protect_keys,
    library,
    include,
    no_std_defs,
    json,
    text,
    color_always,
    color_never,
    color_auto,
};

const switches = std.StaticStringMap(Switch).initComptime(.{
    .{ "--help", .help },                 .{ "-h", .help },
    .{ "--version", .version },           .{ "-v", .version },
    .{ "-V", .version },                  .{ "--explain", .explain },
    .{ "--lint", .lint },                 .{ "--elab", .elab },
    .{ "--lsp", .lsp },                   .{ "--emit-zig", .emit_zig },
    .{ "--emit-verilog", .emit_verilog }, .{ "--emit-rtlil", .emit_rtlil },
    .{ "--digital-pins", .digital_pins }, .{ "--power-pins", .power_pins },
    .{ "--check", .check },               .{ "--emit-so", .emit_so },
    .{ "--emit-osdi", .emit_osdi },       .{ "--emit-exe", .emit_exe },
    .{ "--run", .run },                   .{ "--validate-contract", .validate_contract },
    .{ "--jac-f32", .jac_f32 },           .{ "--jac-f32-host", .jac_f32_host },
    .{ "--contract", .contract },         .{ "--param", .param },
    .{ "--dyn", .dyn },                   .{ "--work-dir", .work_dir },
    .{ "--debug-info", .debug_info },     .{ "--zig", .zig },
    // Internal, not in `usage`: every unit strict (`DeclGen.Options.strict`), for test-probe's strict eval.
    .{ "--strict-units", .strict_units }, .{ "--negative-timing", .negative_timing },
    // Internal, not in `usage`: the runner's FD, finite-value and state gates (the suite's own flag).
    .{ "--certify", .certify },           .{ "--two-state", .two_state },
    .{ "-o", .out },                      .{ "--spice", .spice },
    .{ "--libmap", .libmap },             .{ "--protect-keys", .protect_keys },
    .{ "-L", .library },                  .{ "-I", .include },
    .{ "--no-std-defs", .no_std_defs },   .{ "--diagnostics=json", .json },
    .{ "--diagnostics=text", .text },     .{ "--color=always", .color_always },
    .{ "--color=never", .color_never },   .{ "--color=auto", .color_auto },
});

/// A `--name=value` flag, keyed by its text through the `=`.
const Valued = enum {
    vdd,
    display,
    optimize,
    state,
    schedule,
    event_budget,
    zig_backend,
    expect_module,
    std,
    sim,
    discipline_resolution,
    unknown_bound,
    jobs,
    /// Test hook, not in `--help`: `Config.check_pause` in milliseconds.
    test_check_pause_ms,
};

const valued = std.StaticStringMap(Valued).initComptime(.{
    .{ "--vdd=", .vdd },                                     .{ "--display=", .display },
    .{ "--optimize=", .optimize },                           .{ "--state=", .state },
    .{ "--schedule=", .schedule },                           .{ "--event-budget=", .event_budget },
    .{ "--zig-backend=", .zig_backend },                     .{ "--expect-module=", .expect_module },
    .{ "--std=", .std },                                     .{ "--sim=", .sim },
    .{ "--discipline-resolution=", .discipline_resolution }, .{ "--unknown-bound=", .unknown_bound },
    .{ "--jobs=", .jobs },                                   .{ "--test-check-pause-ms=", .test_check_pause_ms },
});

/// `--optimize=` names. Zig 0.17 renamed `std.lang.Optimize`'s tags
/// (`fast`, ...); the flag keeps the names it always took.
const optimize_names = std.StaticStringMap(std.lang.Optimize).initComptime(.{
    .{ "Debug", .debug },
    .{ "ReleaseSafe", .safe },
    .{ "ReleaseFast", .fast },
    .{ "ReleaseSmall", .small },
});

/// The arguments one command line may hold: past this the line is refused,
/// so a runaway generator cannot grow the lists without bound.
const args_max: u32 = 1 << 20;

/// A fixed command line, the iterator shape `parse` reads.
pub const TestArgv = struct {
    items: []const []const u8,
    i: usize = 0,

    fn next(a: *TestArgv) ?[]const u8 {
        if (a.i == a.items.len) return null;
        defer a.i += 1;
        return a.items[a.i];
    }
};

/// Reads every argument after argv[0] into `cli`, in order. Returns null to
/// go on, or the process exit code when the line is answered here: 0 after
/// `--help` (usage on `out`), `--version` (`vera <contract.vera_version>` on
/// `out`) or `--explain CODE` (the explanation on `out`), 2 after a
/// malformed flag (the reason on `err`). Stops at the first such flag, so
/// the rest of the line is never read. `args` is any iterator whose `next()`
/// returns each argument as a `?[]const u8` (`std.process.Args.Iterator`, a
/// tokenizer, a test's fixed list); `cli` borrows every argument it keeps, so
/// the iterator's storage must outlive `cli`. The lists grow in `gpa`, which
/// `Options.deinit` takes.
pub fn parse(cli: *Options, gpa: Allocator, args: anytype, out: *Io.Writer, err: *Io.Writer) ParseError!?u8 {
    const paths_before = cli.paths.items.len;
    var n: u32 = 0;
    while (args.next()) |arg| : (n += 1) {
        if (n == args_max) {
            try err.print("error: more than {d} arguments\n", .{args_max});
            return 2;
        }
        if (switches.get(arg)) |s| {
            if (try takeSwitch(cli, gpa, s, arg, args, out, err)) |code| return code;
        } else if (valuedKey(arg)) |v| {
            if (try takeValued(cli, v, arg, arg[std.mem.findScalar(u8, arg, '=').? + 1 ..], err)) |code| return code;
        } else if (std.mem.startsWith(u8, arg, "-D")) {
            const d = if (arg.len > 2) arg[2..] else args.next() orelse return try missing(err, "-D", "NAME[=TEXT]");
            const name = d[0 .. std.mem.findScalar(u8, d, '=') orelse d.len];
            if (!isMacroName(name)) {
                try err.print("error: -D {s}: `{s}` is not a macro name (a simple identifier, IEEE 1364-2005 3.7.1)\n", .{ d, name });
                return 2;
            }
            try cli.defines.append(gpa, d);
        } else if (std.mem.startsWith(u8, arg, "--")) {
            // --allow=X / --warn=X / --deny=X / --forbid=X
            const applied = cli.levels.parseFlag(arg[2..]) catch |e| switch (e) {
                error.CannotAllowError => {
                    try err.print("error: `{s}`: an error code cannot be allowed or warned away — it is a statement about the program, not a preference\n", .{arg});
                    return 2;
                },
                error.Forbidden => {
                    try err.print("error: `{s}`: this code was already --forbid'd\n", .{arg});
                    return 2;
                },
            };
            if (!applied) {
                try err.print("error: unknown option `{s}`\n", .{arg});
                return 2;
            }
        } else {
            if (try nameTooLong(err, "an input", arg)) return 2;
            try cli.paths.append(gpa, arg);
        }
    }
    assert(cli.paths.items.len >= paths_before);
    assert(n <= args_max);
    return null;
}

/// Refuses the well-formed flags that conflict, whatever order they came in,
/// and settles what they derive: `--display=record` beside a testbench makes
/// it print the device's records, `--sim=verilog` without a `--std` reads as
/// IEEE 1364-2005, and `--emit-rtlil`/`--emit-osdi` make `-o` name their own
/// file rather than a device. Returns null to go on, or exit status 2 with
/// the reason on `err`, or the usage when the line names no input. Runs
/// once, after `parse` returned null.
pub fn resolve(cli: *Options, err: *Io.Writer) Io.Writer.Error!?u8 {
    // `--sim=verilog` is IEEE 1364 Verilog and the other two are Verilog-AMS
    // keyword sets, so a `--std=` of the other family conflicts.
    if (cli.sim_flag) |f| {
        const is_1364 = @backingInt(cli.language) < @backingInt(vams.Ast.KeywordSet.vams_2_3);
        if (cli.std_flag) |s| if (is_1364 != (cli.sim == .verilog)) {
            try err.print("error: `{s}` and `{s}` conflict: {s}\n", .{ f, s, if (cli.sim == .verilog) "--sim=verilog compiles IEEE 1364 Verilog" else "Verilog-A is a Verilog-AMS keyword set" });
            return 2;
        };
        if (cli.sim == .verilog and cli.std_flag == null) cli.language = .v1364_2005;
    }
    if (cli.exe_flag) |f| if (cli.display_flag == Display.drop) {
        try err.print("error: `{s}` and `--display=drop` conflict: the testbench IS the display output, and `--display=drop` discards every print\n", .{f});
        return 2;
    };
    // §9.4 a testbench over the device a host gets: it prints the records
    // the device's `say` makes, whichever flag came first.
    if (cli.exe_flag != null and cli.display_flag == Display.record) cli.display = .record;
    if (cli.validate_contract and cli.exe_flag == null) {
        try err.writeAll("error: `--validate-contract` turns the checks on in an --emit-exe or --run testbench; --check always runs them\n");
        return 2;
    }
    const elab_other: ?[]const u8 = cli.codegen_flag orelse if (cli.lint_flag) "--lint" else if (cli.emit_rtlil) "--emit-rtlil" else null;
    if (cli.elab) if (elab_other) |f| {
        try err.print("error: `--elab` and `{s}` conflict: --elab stops after elaboration\n", .{f});
        return 2;
    };
    if (cli.lint_flag) if (cli.codegen_flag) |f| {
        try err.print("error: `--lint` and `{s}` conflict: --lint stops after the frontend and `{s}` needs codegen\n", .{ f, f });
        return 2;
    };
    if (cli.lsp) {
        if (cli.lint_flag or cli.codegen_flag != null) {
            try err.print("error: `--lsp` and `{s}` conflict: the server lints each open document itself\n", .{cli.codegen_flag orelse "--lint"});
            return 2;
        }
        if (cli.paths.items.len != 0) {
            try err.writeAll("error: `--lsp` takes no input file: the editor sends the documents\n");
            return 2;
        }
        return null;
    }
    if (cli.emit_verilog) if (cli.check or cli.emit_so or cli.exe_flag != null) {
        try err.writeAll("error: `--emit-verilog` builds no device: it takes neither --check, --emit-so, --emit-exe nor --run\n");
        return 2;
    };
    if (cli.emit_rtlil) {
        if (cli.check or cli.emit_so or cli.emit_zig_typed or cli.exe_flag != null or cli.emit_verilog) {
            try err.writeAll("error: `--emit-rtlil` builds no device: it takes neither --check, --emit-zig, --emit-so, --emit-verilog, --emit-exe nor --run\n");
            return 2;
        }
        cli.emit_zig = false; // `-o` names the RTLIL file
    }
    if (cli.emit_osdi) {
        if (cli.dyn_path != null or cli.emit_zig_typed or cli.exe_flag != null) {
            try err.writeAll("error: `--emit-osdi` builds under this vera's own OSDI dyn: it takes neither --dyn, --emit-zig, --emit-exe nor --run\n");
            return 2;
        }
        cli.emit_zig = false; // `-o` names the .osdi
    }
    // A testbench is its own artifact: beside it a library or a device text
    // was silently not built. `-o` names the executable, so only a typed
    // `--emit-zig` conflicts.
    if (cli.exe_flag) |f| if (cli.emit_so or cli.emit_zig_typed) {
        try err.print("error: `{s}` and `{s}` conflict: one run builds one artifact\n", .{ f, if (cli.emit_so) "--emit-so" else "--emit-zig" });
        return 2;
    };
    if (cli.paths.items.len == 0) {
        try err.writeAll(usage_text);
        return 2;
    }
    assert(!(cli.emit_rtlil and cli.emit_zig));
    assert(!(cli.emit_osdi and cli.emit_zig));
    return null;
}

/// Prints `error: <flag> needs <what>` on `w`; returns exit status 2.
pub fn missing(w: *Io.Writer, flag: []const u8, what: []const u8) Io.Writer.Error!u8 {
    assert(flag.len != 0);
    assert(what.len != 0);
    try w.print("error: {s} needs {s}\n", .{ flag, what });
    return 2;
}

/// The resolved command line as one `Compilation.Config` over `paths`
/// (`cli.paths` for the command line, the open document for the LSP); its
/// slices borrow `cli`'s and `paths`. `thread_limit` is used unless
/// `--jobs=` was typed. Asserts that `resolve` returned null.
pub fn configOf(cli: *const Options, paths: []const []const u8, thread_limit: u32) Config {
    assert(paths.len != 0);
    assert(thread_limit >= 1);
    const target: Config.Target = if (cli.elab) .elab else if (cli.emit_rtlil) .rtlil else if (cli.emit_verilog) .verilog else if (cli.exe_flag != null)
        (if (cli.run_exe) .run else .exe)
    else if (cli.emit_osdi) .osdi else if (cli.emit_so) .so else if (cli.emit_zig) .zig else if (cli.check) .check else .lint;
    return .{
        .paths = paths,
        .include_dirs = cli.include_dirs.items,
        .defines = cli.defines.items,
        .std_defs = cli.std_defs,
        .language = cli.language,
        .sim = cli.sim,
        .levels = cli.levels,
        .overrides = cli.overrides.items,
        .discipline_resolution = cli.discipline_resolution,
        .display = cli.display,
        .unknown_bound = cli.unknown_bound,
        .spice_path = cli.spice_path,
        .protect_keys = cli.protect_keys,
        .libmaps = cli.libmaps.items,
        .search = cli.search.items,
        .event_budget = cli.event_budget,
        .negative_timing = cli.negative_timing,
        .zig_backend = if (cli.zig_backend) |b| switch (b) {
            .llvm => .llvm,
            .self_hosted => .self_hosted,
        } else null,
        .target = target,
        .verilog = if (cli.emit_verilog) .{ .digital_pins = cli.digital_pins, .power_pins = cli.power_pins, .vdd = cli.vdd } else null,
        .check = cli.check,
        .validate_contract = cli.validate_contract,
        .zig = cli.emit_zig,
        .expect_module = cli.expect_module,
        .out_path = cli.out_path,
        .work_dir = cli.work_dir,
        .contract = cli.contract_path,
        .runtime = cli.runtime_tree,
        .dyn = cli.dyn_path,
        .zig_exe = cli.zig_exe,
        .optimize = cli.optimize orelse if (cli.exe_flag != null) .debug else .fast,
        .debug_info = cli.debug_info,
        .strict_units = cli.strict_units,
        .certify = cli.certify,
        .jac_f32 = cli.jac_f32,
        .jac_f32_host = cli.jac_f32_host,
        .thread_limit = cli.jobs orelse thread_limit,
        .check_pause = .fromMilliseconds(cli.check_pause_ms),
    };
}

// ---- private ----

/// Applies one `switches` row; reads its value from `args` when it takes one.
fn takeSwitch(cli: *Options, gpa: Allocator, s: Switch, arg: []const u8, args: anytype, out: *Io.Writer, err: *Io.Writer) ParseError!?u8 {
    assert(arg.len != 0);
    assert(switches.get(arg) == s);
    switch (s) {
        .help => {
            try out.writeAll(usage_text);
            return 0;
        },
        .version => {
            try out.writeAll("vera " ++ vera_version ++ "\n");
            return 0;
        },
        .explain => {
            const name = args.next() orelse return try missing(err, "--explain", "a code, e.g. --explain W0650");
            const code = std.meta.stringToEnum(diag.Code, name) orelse {
                try err.print("error: unknown diagnostic code `{s}`\n", .{name});
                return 2;
            };
            try diag.explain(code, out, if (cli.color == .never) .off else .on);
            return 0;
        },
        .lint => cli.lint_flag = true,
        .elab => cli.elab = true,
        .lsp => cli.lsp = true,
        .emit_zig => {
            cli.emit_zig = true;
            cli.emit_zig_typed = true;
            cli.codegen_flag = arg;
        },
        .emit_verilog => {
            cli.emit_verilog = true;
            cli.codegen_flag = arg;
        },
        .emit_rtlil => {
            cli.emit_rtlil = true;
            cli.codegen_flag = arg;
        },
        .digital_pins => cli.digital_pins = args.next() orelse return try missing(err, "--digital-pins", "a list of ports or a file"),
        .power_pins => cli.power_pins = true,
        .check => {
            cli.check = true;
            cli.codegen_flag = arg;
        },
        .emit_so => {
            cli.emit_so = true;
            cli.codegen_flag = arg;
        },
        .emit_osdi => {
            cli.emit_so = true;
            cli.emit_osdi = true;
            cli.codegen_flag = arg;
        },
        .emit_exe, .run => {
            // The testbench IS the display output, so asking for one and then
            // dropping the prints would build an artifact with nothing to say.
            cli.run_exe = cli.run_exe or s == .run;
            cli.display = .emit;
            cli.codegen_flag = arg;
            cli.exe_flag = arg;
        },
        .validate_contract => cli.validate_contract = true,
        .jac_f32 => cli.jac_f32 = true,
        .jac_f32_host => cli.jac_f32_host = true,
        .contract => cli.contract_path = try pathValue(args, err, arg, "a path") orelse return 2,
        .param => {
            const kv = args.next() orelse return try missing(err, "--param", "NAME=VALUE");
            const eq = std.mem.findScalar(u8, kv, '=') orelse return try missing(err, "--param", "NAME=VALUE");
            // `=1`: no name, which no design declares.
            if (eq == 0) return try missing(err, "--param", "NAME=VALUE");
            // A string parameter takes the text; a numeric one refuses a NaN
            // once its type is known (the analysis, the digital elaboration).
            const text = kv[eq + 1 ..];
            const value = std.fmt.parseFloat(f64, text) catch std.math.nan(f64);
            try cli.overrides.append(gpa, .{ .name = kv[0..eq], .value = value, .text = text });
        },
        .dyn => cli.dyn_path = try pathValue(args, err, arg, "a path") orelse return 2,
        .work_dir => cli.work_dir = try pathValue(args, err, arg, "a directory") orelse return 2,
        .debug_info => cli.debug_info = true,
        .strict_units => cli.strict_units = true,
        .certify => cli.certify = true,
        .zig => cli.zig_exe = try pathValue(args, err, arg, "a path") orelse return 2,
        .negative_timing => cli.negative_timing = true,
        .two_state => {
            // Q2 (research/vbackends.md): the .v executable is IEEE 1364
            // §4.1 4-state throughout, with no 2-state mode to honour;
            // refuse rather than silently run 4-state (compiler-construction
            // rule 6, Zig mirror: `fatal("unrecognized parameter")`).
            try err.print("error: `{s}`: the .v executable is IEEE 1364 §4.1 4-state; it has no 2-state mode\n", .{arg});
            return 2;
        },
        .out => {
            cli.out_path = try pathValue(args, err, arg, "a path") orelse return 2;
            cli.emit_zig = true;
            cli.codegen_flag = arg;
        },
        .spice => cli.spice_path = try pathValue(args, err, arg, "a path") orelse return 2,
        .libmap => try cli.libmaps.append(gpa, try pathValue(args, err, arg, "a library map file") orelse return 2),
        .protect_keys => cli.protect_keys = try pathValue(args, err, arg, "a key file") orelse return 2,
        .library => try cli.search.append(gpa, try pathValue(args, err, arg, "a library name") orelse return 2),
        .include => try cli.include_dirs.append(gpa, try pathValue(args, err, arg, "a directory") orelse return 2),
        .no_std_defs => cli.std_defs = false,
        .json => cli.json = true,
        .text => cli.json = false,
        .color_always => cli.color = .always,
        .color_never => cli.color = .never,
        .color_auto => cli.color = .auto,
    }
    return null;
}

/// The `valued` row whose `--name=` begins `arg`, if any. `arg` is user text
/// and may be empty (`vera ""`), which matches no row.
fn valuedKey(arg: []const u8) ?Valued {
    const eq = std.mem.findScalar(u8, arg, '=') orelse return null;
    return valued.get(arg[0 .. eq + 1]);
}

/// Applies one `valued` row to the `value` after its `=`.
fn takeValued(cli: *Options, v: Valued, arg: []const u8, value: []const u8, err: *Io.Writer) Io.Writer.Error!?u8 {
    assert(valuedKey(arg) == v);
    assert(std.mem.endsWith(u8, arg, value));
    switch (v) {
        .vdd => {
            cli.vdd = std.fmt.parseFloat(f64, value) catch 0;
            if (!(cli.vdd > 0) or !std.math.isFinite(cli.vdd)) {
                try err.print("error: `{s}`: not a positive number\n", .{arg});
                return 2;
            }
        },
        .display => {
            const d = std.meta.stringToEnum(Display, value) orelse {
                try err.print("error: unknown option `{s}`\n", .{arg});
                return 2;
            };
            cli.display = d;
            cli.display_flag = d;
        },
        .optimize => cli.optimize = optimize_names.get(value) orelse {
            try err.print("error: `{s}`: not Debug|ReleaseSafe|ReleaseFast|ReleaseSmall\n", .{arg});
            return 2;
        },
        .state => {
            // Q2 (research/vbackends.md): `2` asks for a mode the .v
            // executable does not have (IEEE 1364 §4.1 4-state throughout);
            // refuse it by name rather than folding it into "not auto|4".
            cli.logic = if (std.mem.eql(u8, value, "auto")) .auto else if (std.mem.eql(u8, value, "4")) .four else if (std.mem.eql(u8, value, "2")) {
                try err.print("error: `{s}`: the .v executable is IEEE 1364 §4.1 4-state; it has no 2-state mode\n", .{arg});
                return 2;
            } else {
                try err.print("error: `{s}`: not auto|4\n", .{arg});
                return 2;
            };
            cli.logic_flag = arg;
        },
        .schedule => cli.schedule = std.meta.stringToEnum(Options.Schedule, value) orelse {
            try err.print("error: `{s}`: not static|fifo\n", .{arg});
            return 2;
        },
        .test_check_pause_ms => cli.check_pause_ms = std.fmt.parseInt(u32, value, 10) catch {
            try err.print("error: `{s}`: not a non-negative integer\n", .{arg});
            return 2;
        },
        .event_budget, .jobs => {
            const n = std.fmt.parseInt(u64, value, 10) catch 0;
            if (n == 0 or (v == .jobs and n > std.math.maxInt(u32))) {
                try err.print("error: `{s}`: not a positive integer\n", .{arg});
                return 2;
            }
            if (v == .jobs) cli.jobs = @intCast(n) else cli.event_budget = n;
        },
        .zig_backend => cli.zig_backend = if (std.mem.eql(u8, value, "auto")) null else if (std.mem.eql(u8, value, "llvm")) .llvm else if (std.mem.eql(u8, value, "native")) .self_hosted else {
            try err.print("error: `{s}`: not auto|llvm|native\n", .{arg});
            return 2;
        },
        .expect_module => cli.expect_module = value,
        .std => {
            const set = vams.Ast.KeywordSet.fromSpecifier(value) orelse {
                try err.print("error: `{s}`: not a `begin_keywords version specifier\n", .{arg});
                return 2;
            };
            // VerA compiles Verilog-AMS as VAMS-2023 only. "VAMS-2.3" stays a
            // `begin_keywords specifier in source, which §10.6 requires.
            if (set == .vams_2_3) {
                try err.print("error: `{s}`: Verilog-AMS is compiled as VAMS-2023; use `begin_keywords \"VAMS-2.3\" in the source for its keyword set\n", .{arg});
                return 2;
            }
            cli.language = set;
            cli.std_flag = arg;
        },
        .sim => {
            cli.sim = simFromFlag(value) orelse {
                try err.print("error: `{s}`: not verilogAMS|verilogA|verilog\n", .{arg});
                return 2;
            };
            cli.sim_flag = arg;
        },
        .discipline_resolution => {
            cli.discipline_resolution = std.meta.stringToEnum(@FieldType(Config, "discipline_resolution"), value) orelse {
                try err.print("error: `{s}`: not basic|detail\n", .{arg});
                return 2;
            };
            // §5 Q3: Annex F.2.2's detail mode is not lowered yet; the
            // `//! discipline-resolution detail` directive is not refused.
            if (cli.discipline_resolution == .detail) {
                try err.print("error: `{s}`: Annex F.2.2's detail mode is not built yet; the basic mode would answer in its place\n", .{arg});
                return 2;
            }
        },
        .unknown_bound => {
            const b = std.fmt.parseFloat(f64, value) catch std.math.nan(f64);
            if (std.math.isNan(b)) {
                try err.print("error: `{s}` is not a number\n", .{arg});
                return 2;
            }
            cli.unknown_bound = b;
        },
    }
    return null;
}

/// The value after the path-valued `flag`, or null once `missing` printed
/// `error: <flag> needs <what>`: the line ended there, or the value is empty,
/// which names no file. Every path flag reads its value here, so an empty
/// one is refused before anything opens or spawns it (#47).
fn pathValue(args: anytype, err: *Io.Writer, flag: []const u8, what: []const u8) Io.Writer.Error!?[]const u8 {
    assert(switches.get(flag) != null);
    assert(what.len != 0);
    const v = args.next() orelse "";
    if (v.len == 0) {
        _ = try missing(err, flag, what);
        return null;
    }
    if (try nameTooLong(err, flag, v)) return null;
    return v;
}

/// Refuses (on `err`, true) a path with a name longer than any filesystem
/// holds (`Io.Dir.max_name_bytes`). It is user text: Windows reports such a
/// name as OBJECT_NAME_INVALID, which std treats as a programmer bug and
/// panics on, so it never reaches a file call.
fn nameTooLong(err: *Io.Writer, what: []const u8, path: []const u8) Io.Writer.Error!bool {
    var it = std.mem.tokenizeAny(u8, path, "/\\");
    while (it.next()) |name| if (name.len > Io.Dir.max_name_bytes) {
        try err.print("error: {s}: a name in `{s}...` is {d} bytes, longer than a file name can be ({d})\n", .{ what, path[0..@min(path.len, 40)], name.len, Io.Dir.max_name_bytes });
        return true;
    };
    return false;
}

/// A simple identifier (IEEE 1364-2005 §3.7.1), what `define names.
fn isMacroName(name: []const u8) bool {
    if (name.len == 0 or !(std.ascii.isAlphabetic(name[0]) or name[0] == '_')) return false;
    for (name[1..]) |c| if (!(std.ascii.isAlphanumeric(c) or c == '_' or c == '$')) return false;
    return true;
}

/// `--sim=`'s value: `verilogAMS`, `verilogA` or `verilog`.
fn simFromFlag(text: []const u8) ?Config.Sim {
    const map = std.StaticStringMap(Config.Sim).initComptime(.{ .{ "verilogAMS", .verilog_ams }, .{ "verilogA", .verilog_a }, .{ "verilog", .verilog } });
    return map.get(text);
}

test "the old driver's command lines settle to their targets" {
    // Oracle: old-final:src/cli/args.zig's `resolve` and the old compile spine's
    // target order (`--check` alone checks; `-o` implies `--emit-zig`).
    const gpa = std.testing.allocator;
    const Case = struct { argv: []const []const u8, target: Config.Target, check: bool = false, backend: ?Config.ZigBackend = null };
    for ([_]Case{
        .{ .argv = &.{"a.va"}, .target = .lint },
        .{ .argv = &.{ "--check", "a.va" }, .target = .check, .check = true },
        .{ .argv = &.{ "--emit-zig", "--check", "-o", "x.zig", "a.va" }, .target = .zig, .check = true },
        .{ .argv = &.{ "--run", "a.v" }, .target = .run },
        .{ .argv = &.{ "--elab", "a.v" }, .target = .elab },
        .{ .argv = &.{ "--emit-so", "a.va" }, .target = .so },
        .{ .argv = &.{ "--zig-backend=native", "--emit-so", "a.va" }, .target = .so, .backend = .self_hosted },
        .{ .argv = &.{ "--zig-backend=llvm", "a.va" }, .target = .lint, .backend = .llvm },
    }) |c| {
        var cli: Options = .{};
        defer cli.deinit(gpa);
        var it: TestArgv = .{ .items = c.argv };
        var discard: Io.Writer.Discarding = .init(&.{});
        try std.testing.expectEqual(@as(?u8, null), try parse(&cli, gpa, &it, &discard.writer, &discard.writer));
        try std.testing.expectEqual(@as(?u8, null), try resolve(&cli, &discard.writer));
        const cfg = configOf(&cli, cli.paths.items, 4);
        try std.testing.expectEqual(c.target, cfg.target);
        try std.testing.expectEqual(c.check, cfg.check);
        try std.testing.expectEqual(@as(u32, 4), cfg.thread_limit);
        try std.testing.expectEqual(c.backend, cfg.zig_backend);
    }
}

test "--state=2 and --two-state are refused: the .v executable has no 2-state mode (Q2, research/vbackends.md)" {
    // Oracle: the decision in research/vbackends.md Q2 — refuse rather than
    // silently run 4-state (an operating error returns to the caller, a
    // wrong answer with no crash is not acceptable). Red before the fix:
    // today both parse clean (`.logic = .two`, no refusal).
    const gpa = std.testing.allocator;
    for ([_][]const u8{ "--state=2", "--two-state" }) |flag| {
        var cli: Options = .{};
        defer cli.deinit(gpa);
        var it: TestArgv = .{ .items = &.{ flag, "a.v" } };
        var out: Io.Writer.Allocating = .init(gpa);
        defer out.deinit();
        var err: Io.Writer.Allocating = .init(gpa);
        defer err.deinit();
        try std.testing.expectEqual(@as(?u8, 2), try parse(&cli, gpa, &it, &out.writer, &err.writer));
        const want = try std.fmt.allocPrint(gpa, "error: `{s}`: the .v executable is IEEE 1364 §4.1 4-state; it has no 2-state mode\n", .{flag});
        defer gpa.free(want);
        try std.testing.expectEqualStrings(want, err.written());
    }
    // §5 Q3 (research/plan/drivers.md): a typed flag whose lowering is not
    // built refuses, by name, rather than answer as if it were absent.
    for ([_][2][]const u8{
        .{ "--discipline-resolution=detail", "error: `--discipline-resolution=detail`: Annex F.2.2's detail mode is not built yet; the basic mode would answer in its place\n" },
    }) |r| {
        var cli: Options = .{};
        defer cli.deinit(gpa);
        var it: TestArgv = .{ .items = &.{ r[0], "a.v" } };
        var out: Io.Writer.Allocating = .init(gpa);
        defer out.deinit();
        var err: Io.Writer.Allocating = .init(gpa);
        defer err.deinit();
        try std.testing.expectEqual(@as(?u8, 2), try parse(&cli, gpa, &it, &out.writer, &err.writer));
        try std.testing.expectEqualStrings(r[1], err.written());
    }
    // --state=auto, --state=4, --schedule=static|fifo and
    // --discipline-resolution=basic still parse clean.
    for ([_][]const u8{ "--state=auto", "--state=4", "--schedule=static", "--schedule=fifo", "--discipline-resolution=basic" }) |flag| {
        var cli: Options = .{};
        defer cli.deinit(gpa);
        var it: TestArgv = .{ .items = &.{ flag, "a.v" } };
        var discard: Io.Writer.Discarding = .init(&.{});
        try std.testing.expectEqual(@as(?u8, null), try parse(&cli, gpa, &it, &discard.writer, &discard.writer));
    }
}

test "a malformed flag is the old driver's refusal, byte for byte" {
    // Oracle: old-final:src/cli/args.zig's message (frozen, user-visible).
    const gpa = std.testing.allocator;
    var cli: Options = .{};
    defer cli.deinit(gpa);
    var it: TestArgv = .{ .items = &.{ "--jobs=0", "a.va" } };
    var out: Io.Writer.Allocating = .init(gpa);
    defer out.deinit();
    var err: Io.Writer.Allocating = .init(gpa);
    defer err.deinit();
    try std.testing.expectEqual(@as(?u8, 2), try parse(&cli, gpa, &it, &out.writer, &err.writer));
    try std.testing.expectEqualStrings("error: `--jobs=0`: not a positive integer\n", err.written());
}

// ---- `--help` ----

/// `--help`, and what a command line naming no input prints to stderr.
const usage_text =
    \\usage: vera [options] FILE.va
    \\       vera --run|--emit-exe [options] FILE.v [MORE.v ...]
    \\       vera --emit-zig|--check|--emit-so|--emit-osdi|--emit-rtlil [options] FILE.v [MORE.v ...]
    \\       vera --explain CODE
    \\       vera --version | -v | -V
    \\       vera --lsp [options]
    \\
    \\  --lint                  frontend only (parse, lower, prove); no codegen
    \\  --elab                  a .v design: preprocess, parse and elaborate it
    \\                          (IEEE 1364-2005 12.1.3), then stop: nothing runs
    \\  --lsp                   a language server on stdin/stdout: --lint's
    \\                          diagnostics and fix-its for each open document;
    \\                          the options here, then the workspace's .vera-flags
    \\  --emit-zig              generate the device; to stdout unless -o is given
    \\  -o PATH                 write the generated device.zig here
    \\  --expect-module=NAME    fail unless the compiled module is called NAME
    \\  --emit-verilog          a behavioural Verilog module of the .va for digital
    \\                          simulation (same name and ports; -o PATH, else stdout)
    \\  --digital-pins LIST|FILE   ports that are logic: a comma/space-separated
    \\                          list, or a file of names (also `(* vera_pin *)`)
    \\  --power-pins            --emit-verilog: supply pins only under
    \\                          `ifdef USE_POWER_PINS
    \\  --vdd=X                 --emit-verilog: logic-high potential in V (default 1.8)
    \\  --emit-rtlil            a .v design as Yosys RTLIL, for synthesis (-o PATH,
    \\                          else stdout); a construct outside the synthesizable
    \\                          subset is refused by name
    \\  --check                 type-check the generated device with zig, running
    \\                          the contract's conformance checks
    \\  --emit-so               build lib<name>.<gen>.so via the orchestrator
    \\  --emit-osdi             build an OSDI 0.4 library (ngspice `pre_osdi`) of a
    \\                          .va or .v: --emit-so under this vera's lib/std/osdi.zig,
    \\                          copied to -o PATH (default <module>.osdi); print it
    \\  --emit-exe              build a runnable Verilog-A testbench,
    \\                          or a .v design's executable; print its path
    \\                          (--emit-zig, --check, --emit-so and --emit-osdi of
    \\                          a .v build its top module as a contract device,
    \\                          4-state, E1103)
    \\  --schedule=static|fifo  a .v executable's order of same-time events:
    \\                          combinational logic levelized (static, the
    \\                          default; IEEE 1364 §11.4.1), or the interpreter's
    \\  --state=auto|4          a .v executable's logic: IEEE 1364 §4.1 4-state
    \\                          throughout (auto and 4 both mean this; --state=2
    \\                          and --two-state are refused, exit 2: there is no
    \\                          2-state mode)
    \\  --negative-timing       let a .v design's $setuphold and $recrem take
    \\                          negative limits (IEEE 1364 §15.5.4's option)
    \\  --event-budget=N        a .v design's events at one time step before a
    \\                          zero-delay loop is refused (default 10000000)
    \\  --run                   run a .v initial-process program, or an analog testbench
    \\  --libmap FILE           read an IEEE 1364 §13.2 library map (repeatable, read
    \\                          in order); each .v file compiles into the library
    \\                          whose file_path_spec matches it, else `work`
    \\  --protect-keys FILE     the keys and CBC IV for IEEE 1364 §28 decryption
    \\                          envelopes in a .v design (JSON: profile.iv_hex,
    \\                          keys[] of owner, name, key_hex)
    \\  -L LIB                  search LIB for an instance's cell (repeatable, in
    \\                          order; IEEE 1364 §13.7.1); default: map order, then work
    \\  --display=record|drop|emit
    \\                          ch9 display tasks: recorded by the device's `say`
    \\                          for its host to print (default), void, or
    \\                          printed (--emit-exe's default; with record the
    \\                          testbench prints the device's records)
    \\  --jac-f32               mark the device as tolerating an f32 Jacobian
    \\  --jac-f32-host          ...and ask the host to use it on its CPU path
    \\  --validate-contract     run the contract's conformance checks (validate,
    \\                          validateHost, checkFamily, Debug su_ok) in the
    \\                          --emit-exe/--run testbench; off by default. A host
    \\                          gets them only by opting in: `pub const
    \\                          vera_validate_contract = true` in its root module
    \\                          (--emit-so: in the --dyn module). The version check
    \\                          (`vera_version`) is always on
    \\  --contract PATH         root of the `contract` module (default: this vera's
    \\                          own, written under the work directory)
    \\  --dyn PATH              root of the `dyn` module (--emit-so)
    \\  --work-dir DIR          scratch + artifact directory (--emit-so)
    \\  --zig PATH              zig executable to drive (default: zig)
    \\  --optimize=MODE         Debug|ReleaseSafe|ReleaseFast|ReleaseSmall (default: exe Debug, so ReleaseFast)
    \\  --zig-backend=auto|llvm|native   auto: native for Debug on x86_64, else llvm
    \\  --jobs=N                most zig processes a build runs at once (default: the CPU count)
    \\  --debug-info            keep DWARF in a ReleaseFast/ReleaseSmall --emit-so or
    \\                          --emit-exe artifact (default: stripped; same machine
    \\                          code, about half the LLVM time of a large device)
    \\  -I DIR                  add an `include search directory
    \\  -D NAME[=TEXT]          `define NAME TEXT before the source (bare: 1);
    \\                          also -DNAME[=TEXT]; repeatable
    \\  --param NAME=VALUE      compile with the top module's parameter NAME set
    \\                          to VALUE (LRM 3.4): a number, or a string parameter's
    \\                          text (`--param mode=fast`). A parameter that sizes an
    \\                          array, vector or replication, or bounds a genvar
    \\                          loop or selects a generate arm, is fixed at VALUE and
    \\                          the device refuses a card that moves it
    \\                          (`checkShape`); any other stays a card value
    \\  --spice PATH            read a SPICE netlist alongside the source; Annex
    \\                          E.2's .MODEL and .SUBCKT cards in it become
    \\                          module definitions the .va can instantiate
    \\  --no-std-defs           do not prepend the annex D prelude
    \\  --std=SPEC              source language, a `begin_keywords specifier:
    \\                          1364-1995|1364-2001|1364-2005|VAMS-2023
    \\                          (default).
    \\                          A 1364 language frees every AMS keyword as an
    \\                          identifier and refuses AMS constructs (E0242)
    \\  --sim=verilogAMS|verilogA|verilog
    \\                          the language family: all of Verilog-AMS (the
    \\                          default), annex C's Verilog-A subset (a digital
    \\                          or mixed-signal construct is E0250; no .v), or
    \\                          IEEE 1364-2005 alone (--std=1364-2005 unless
    \\                          --std names another 1364 set; no .va)
    \\  --diagnostics=text|json how to report (default: text)
    \\  --color=auto|always|never
    \\  --allow/--warn/--deny/--forbid=CODE   per-code lint level
    \\  --unknown-bound=X       solver compliance limit (see --explain W0650)
    \\  --discipline-resolution=basic|detail
    \\                          LRM 7.4.4's mode for undeclared interconnect
    \\                          (default: basic; detail is Annex F.2.2)
    \\
;

// ---- the global cache ----

/// Returns `sub` in Zig's global cache directory (`ZIG_GLOBAL_CACHE_DIR`,
/// else `XDG_CACHE_HOME/zig`, else `HOME/.cache/zig`, else Windows'
/// `LOCALAPPDATA/zig`), in `arena`; null when the environment names none.
/// Asserts that `sub` is a single relative name.
fn globalCache(arena: Allocator, env: *const std.process.Environ.Map, sub: []const u8) Allocator.Error!?[]const u8 {
    assert(sub.len != 0);
    assert(!std.fs.path.isAbsolute(sub));
    const global = if (env.get("ZIG_GLOBAL_CACHE_DIR")) |d|
        d
    else if (env.get("XDG_CACHE_HOME")) |d|
        try std.fs.path.join(arena, &.{ d, "zig" })
    else if (env.get("HOME")) |d|
        try std.fs.path.join(arena, &.{ d, ".cache", "zig" })
    else if (env.get("LOCALAPPDATA")) |d|
        try std.fs.path.join(arena, &.{ d, "zig" })
    else
        return null;
    return try std.fs.path.join(arena, &.{ global, sub });
}
