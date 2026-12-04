//! `libvera-vpi-next.a`, the new pipeline's VPI simulator: a design plus a C
//! application (its `vlog_startup_routines`, VAMS §12.33.2) -> the
//! application's exit code. `zig cc app.c -I<lib/vpi/include>
//! libvera-vpi-next.a -o app`, then `./app <design.v | design.va [app.c]>`.
//! A `.v` design compiles through `comp.Compilation` (target `.elab`), its
//! object model is emitted into a `vpi_rt.Table` and its lowered `Program`
//! runs under the session; a `.va` design is not built here yet.
//! The old host's messages and exit codes (`src/vpi/host.zig`): 2 for usage
//! and unreadable inputs, 1 for a design that fails, 126 for one this
//! library cannot run yet.
//!
//! Contents: none (C's `main` and file-private rows only)

const std = @import("std");
const builtin = @import("builtin");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const Io = std.Io;
const vams = @import("vams");
const Compilation = @import("comp");
const std_sim = @import("std_sim");
const vpi = @import("vpi_rt");
const Table = @import("vpi_table");
const codegen = @import("codegen");
const sema = @import("sema");
const Diag = vams.Diag;

/// The exit status of a design this library cannot run yet (as vera-next's
/// `Compilation.not_built_status`).
const not_built: u8 = 126;

// ---- private ----

/// C's `main`: this file is built once as a static library and linked into
/// one executable per application.
export fn main(argc: c_int, argv: [*]const [*:0]const u8) c_int {
    const gpa = std.heap.smp_allocator;
    if (argc < 2) {
        std.debug.print("usage: {s} <design.v | design.va [app.c]>\n", .{std.mem.span(argv[0])});
        return 2;
    }
    vpi.session.init(gpa);
    vpi.session.version = @import("build_options").version ++ "";
    // §12.17: the invocation a vpi_get_vlog_info() reports is this one.
    vpi.session.setInvocation(argc, @ptrCast(@constCast(argv)));
    // §12.26's log file: the application's name with `.log`, in the cwd.
    var log_buf: [256]u8 = undefined;
    const app_name = std.fs.path.basename(std.mem.span(argv[0]));
    vpi.print.setLogFile(std.fmt.bufPrint(&log_buf, "{s}.log", .{app_name}) catch "vera.log") catch |e| {
        std.debug.print("vpi_host: {t}\n", .{e});
        return 1;
    };
    const design = std.mem.span(argv[1]);
    // The compile recurses on the source's nesting and the run on the
    // design's activations: one thread with the run's stack for both.
    var code: u8 = 1;
    const t = std.Thread.spawn(.{ .stack_size = std_sim.State.stack_size }, host, .{ gpa, design, &code }) catch |e| {
        std.debug.print("vpi_host: {t}\n", .{e});
        return 1;
    };
    t.join();
    assert(vpi.session.s.table == null); // each host closes what it opened
    return code;
}

fn host(gpa: Allocator, design: []const u8, code: *u8) void {
    var threaded: Io.Threaded = .init(gpa, .{
        .stack_size = Compilation.Config.stack_size,
        .environ = .{
            .block = switch (builtin.os.tag) { // os: std reads the environment block differently on Windows
                .windows => .global,
                else => .{ .slice = std.mem.span(@as([*:null]const ?[*:0]const u8, @ptrCast(std.c.environ))) }, // os: the host links libc
            },
        },
    });
    defer threaded.deinit();
    const io = threaded.io();
    var ebuf: [4096]u8 = undefined;
    var ew = Io.File.stderr().writerStreaming(io, &ebuf);
    const err = &ew.interface;
    code.* = (if (std.mem.endsWith(u8, design, ".va")) analogHost(gpa, io, &threaded, design, err) else digitalHost(gpa, io, &threaded, design, err)) catch |e| fail: {
        err.print("vpi_host: {t}\n", .{e}) catch {};
        break :fail 1;
    };
    err.flush() catch {};
}

/// A `.v` design under the application.
fn digitalHost(gpa: Allocator, io: Io, threaded: *Io.Threaded, path: []const u8, err: *Io.Writer) !u8 {
    assert(vpi.session.s.table == null);
    var arena_state: std.heap.ArenaAllocator = .init(gpa);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    var obuf: [4096]u8 = undefined;
    var ow = Io.File.stdout().writerStreaming(io, &obuf);
    const out = &ow.interface;

    const source = Io.Dir.cwd().readFileAlloc(io, path, arena, .limited(16 * 1024 * 1024)) catch |e| {
        try err.print("vpi_host: cannot read `{s}`: {t}\n", .{ path, e });
        return 2;
    };
    // §12.33.2 first: IEEE 1364-2005 §26.2.4 allows only the two
    // registration routines there, and elaboration reads the systfs they
    // register (§20.4) and sizes them (§26.1.1).
    vpi.session.runStartupRoutines();
    const keys = switch (try protectKeys(io, arena, err)) {
        .none => null,
        .path => |p| p,
        .refused => return 2,
    };
    const overlay = [_]Compilation.Config.Overlay{.{ .path = path, .bytes = source }};
    // §20.4: the registered system tasks and functions, looked up before
    // the built-in ones; a sized function's width asked through `width`.
    const rows = try vpi.systf.userRows(arena);
    const user_rows = try arena.alloc(sema.digital.UserSystf, rows.len);
    for (rows, user_rows) |r, *u| u.* = .{
        .name = r.name,
        .kind = if (r.task) .task else .function,
        .functype = switch (r.functype) {
            1 => .real,
            2 => .time,
            3 => .sized,
            4 => .sized_signed,
            else => .int,
        },
    };
    const comp = try compile(gpa, threaded, .{
        .paths = &.{path},
        .include_dirs = &.{std.fs.path.dirname(path) orelse "."},
        .target = .elab,
        .vpi = true,
        .user_systfs = .{ .rows = user_rows, .width = vpi.systf.width },
        .protect_keys = keys,
        .overlays = &overlay,
    });
    defer comp.destroy();
    if (try refused(comp, path, err, "did not elaborate: DigitalFailed")) |c| return c;

    var table = try emitTable(arena, comp);
    try vpi.session.open(gpa, &table);
    defer vpi.session.close();
    const l = &comp.lowered.?;
    var state = try std_sim.State.init(arena, &l.program, out);
    state.budget = comp.config.event_budget;
    state.io = io;
    try vpi.session.attachDigital(&l.program, &state);

    // §12.31.4's "end of simulation data structure compilation or build",
    // then time 0.
    vpi.callback_fire.endOfCompile();
    // IEEE 1364-2005 §20.3: a registered task called as a function; the
    // run is refused where old `run.simulate` refused it.
    if (l.vpi.?.misuse.len != 0) {
        try out.flush();
        try err.print("vpi_host: `{s}` is registered as a system task and called as a function (IEEE 1364-2005 §20.3)\n", .{l.vpi.?.misuse});
        return 1;
    }
    const result = vpi.run.simulate();
    try out.flush();
    try Compilation.reportRun(comp, &state, result);
    // The library's own warnings (W0251 of an inter-module path put).
    for (vpi.delays.notes.items) |n| {
        const loc = if (n.at == std.math.maxInt(u32)) vams.Diag.Loc.none else Compilation.relocate(comp.pp.output(), n.at, n.at);
        try comp.wip.add(.run, .W0251, loc, "{s}", .{n.text});
    }
    try render(comp, err);
    if (result) |_| return 0 else |_| {
        try err.print("vpi_host: the run of `{s}` failed: DigitalFailed\n", .{path});
        return 1;
    }
}

/// A `.va` design: compiled, then refused by name until V8/V9a.
fn analogHost(gpa: Allocator, io: Io, threaded: *Io.Threaded, path: []const u8, err: *Io.Writer) !u8 {
    _ = io;
    const dir = std.fs.path.dirname(path) orelse ".";
    var up_buf: [Io.Dir.max_path_bytes]u8 = undefined;
    const up = try std.fmt.bufPrint(&up_buf, "{s}/../../include", .{dir});
    const comp = try compile(gpa, threaded, .{ .paths = &.{path}, .include_dirs = &.{ dir, up }, .target = .lint });
    defer comp.destroy();
    if (try refused(comp, path, err, "did not compile: AnalogFailed")) |c| return c;
    try err.print("vpi_host: `{s}`: analog designs are not built in vera-vpi-next yet\n", .{path});
    return not_built;
}

/// One compilation of `config` on a thread limit of the CPU count, as
/// vera-next's `drive`.
fn compile(gpa: Allocator, threaded: *Io.Threaded, config: Compilation.Config) !*Compilation {
    var c = config;
    c.thread_limit = @intCast(@max(1, std.Thread.getCpuCount() catch 1));
    threaded.setAsyncLimit(.limited(c.thread_limit - 1));
    threaded.concurrent_limit = .limited(c.thread_limit - 1);
    const comp = try Compilation.create(gpa, threaded.io(), c);
    errdefer comp.destroy();
    try comp.update();
    return comp;
}

/// The exit status when `comp` did not reach its target (its diagnostics
/// and lines on `err`, then the host's line), or null.
fn refused(comp: *Compilation, path: []const u8, err: *Io.Writer, why: []const u8) !?u8 {
    const o = &comp.outputs;
    var bundle = try comp.getAllErrors();
    defer bundle.deinit(comp.gpa);
    if (o.not_built != null) {
        try err.print("vpi_host: `{s}`: the {t} stage is not built in vera-vpi-next yet\n", .{ path, o.not_built.? });
        try err.writeAll(o.err.items);
        return not_built;
    }
    if (!bundle.failed() and o.status == 0) return null;
    try err.writeAll(o.err.items);
    try render(comp, err);
    try err.print("vpi_host: `{s}` {s}\n", .{ path, why });
    return 1;
}

/// The compilation's diagnostics, as vera-next renders them (no colour).
fn render(comp: *Compilation, err: *Io.Writer) !void {
    var bundle = try comp.getAllErrors();
    defer bundle.deinit(comp.gpa);
    if (bundle.count() == 0 and bundle.header().suppressed == 0) return;
    try Diag.render(bundle, try comp.sources(), err, .{ .palette = .off });
}

/// `$VERA_PROTECT_KEYS`: the IEEE 1364-2005 §28.2 key file, checked as the
/// old host checked it (its two messages, then exit 2). `.none` when the
/// variable is unset or empty.
fn protectKeys(io: Io, arena: Allocator, err: *Io.Writer) !union(enum) { none, path: []const u8, refused } {
    const k = std.c.getenv("VERA_PROTECT_KEYS") orelse return .none; // os: the host links libc
    const kpath = std.mem.span(k);
    if (kpath.len == 0) return .none;
    const text = Io.Dir.cwd().readFileAlloc(io, kpath, arena, .limited(1 << 20)) catch |e| {
        try err.print("vpi_host: cannot read VERA_PROTECT_KEYS `{s}`: {t}\n", .{ kpath, e });
        return .refused;
    };
    _ = vams.Preprocessor.protect.parseKeys(arena, text) catch |e| {
        try err.print("vpi_host: VERA_PROTECT_KEYS `{s}`: not a key file ({t})\n", .{ kpath, e });
        return .refused;
    };
    return .{ .path = kpath };
}

/// The design's object model: `codegen.vpi.emit` over the compilation's
/// trees and its lowering's side tables.
fn emitTable(arena: Allocator, comp: *Compilation) !Table {
    const trees = try arena.alloc(*const vams.Ast, comp.units.items.len);
    for (trees, comp.units.items) |*t, *u| t.* = &u.tree;
    return codegen.vpi.emit(arena, .{ .zcu = &comp.zcu, .lowered = &comp.lowered.?, .trees = trees, .pp = comp.pp.output() });
}

comptime {
    _ = vpi; // every `vpi_*` export
}
