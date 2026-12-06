//! `libvera-vpi-next.a`, the new pipeline's VPI simulator: a design plus a C
//! application (its `vlog_startup_routines`, VAMS §12.33.2) -> the
//! application's exit code. `zig cc app.c -I<lib/vpi/include>
//! libvera-vpi-next.a -o app`, then `./app <design.v | design.va [app.c]>`.
//! A `.v` design compiles through `comp.Compilation` (target `.elab`), its
//! object model is emitted into a `vpi_rt.Table` and its lowered `Program`
//! runs under the session; a `.va` design's object model is emitted from
//! its analysis (`analogHost`).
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
const Compilation = @import("vera");
const std_sim = @import("std_sim");
const vpi = @import("vpi_rt");
const Table = @import("vpi_table");
const codegen = @import("codegen");
const sema = @import("sema");
const Diag = vams.Diag;
const DynLib = @import("dynlib").DynLib;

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
    const app: ?[]const u8 = if (argc > 2) std.mem.span(argv[2]) else null;
    // The compile recurses on the source's nesting and the run on the
    // design's activations: one thread with the run's stack for both.
    var code: u8 = 1;
    const t = std.Thread.spawn(.{ .stack_size = std_sim.State.stack_size }, host, .{ gpa, design, app, &code }) catch |e| {
        std.debug.print("vpi_host: {t}\n", .{e});
        return 1;
    };
    t.join();
    assert(vpi.session.s.table == null); // each host closes what it opened
    return code;
}

fn host(gpa: Allocator, design: []const u8, app: ?[]const u8, code: *u8) void {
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
    code.* = (if (std.mem.endsWith(u8, design, ".va")) analogHost(gpa, io, &threaded, design, app, err) else digitalHost(gpa, io, &threaded, design, err)) catch |e| fail: {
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

/// A `.va` design (old `host.zig` `analogHost`): compiled (`.lint`, its
/// bindings kept), its object model opened, the application's banner read
/// and its startup routines run. When the banner asks for analyses (or
/// `*! external` points), the device is built as a shared library
/// (`.vpi_lib`, after the registrations: a vpiIntFunc call's type is
/// compiled in) and bound (`vpi.Binding`); then cbEndOfCompile, and each
/// analysis walked. The include path is the design's directory and the
/// corpus's `include/` two above it, where the suite keeps `check.vh`.
fn analogHost(gpa: Allocator, io: Io, threaded: *Io.Threaded, path: []const u8, app: ?[]const u8, err: *Io.Writer) !u8 {
    assert(vpi.session.s.table == null);
    var arena_state: std.heap.ArenaAllocator = .init(gpa);
    defer arena_state.deinit();
    const arena = arena_state.allocator();
    const dir = std.fs.path.dirname(path) orelse ".";
    const up = try std.fs.path.join(arena, &.{ dir, "..", "..", "include" });
    const include: []const []const u8 = &.{ dir, up };
    const comp = (try compileAnalog(gpa, threaded, path, include, err)) orelse return 1;
    defer comp.destroy();
    var table = try emitAnalog(arena, comp);
    try vpi.session.open(gpa, &table);
    defer vpi.session.close();

    // The analyses the application asks for (`*! analysis` lines in its
    // banner, grammar at `readAnalyses`). None: declarations only.
    const analyses = if (app) |c| try readAnalyses(arena, io, c) else &.{};
    const points = if (app) |c| try readPoints(arena, io, c) else &.{};
    if (analyses.len != 0 and points.len != 0) return error.BadAnalysis;
    const second = if (app) |c| try bannerWord(arena, io, c, "*! library") else null;
    const instances = if (app) |c| (if (try bannerWord(arena, io, c, "*! instances")) |w| try std.fmt.parseInt(usize, w, 10) else 1) else 1;
    // A second library and several instances are the external host's shape.
    if ((second != null or instances != 1) and points.len == 0) return error.BadAnalysis;
    // ponytail: research/plan/vpi.md Q5, every mixed-signal design refused by
    // name (old ran a transient-only one through `Binding.runMixed`, which
    // no fixture uses); port it when one does.
    if (analyses.len != 0 and comp.analysis.?.mixed) {
        try err.print("vpi_host: `{s}` is a mixed-signal design, and only a transient analysis runs a mixed-signal design here; VerA's VPI host does not run that yet\n", .{path});
        return 1;
    }
    // §12.33.2 the registrations come before the device is built: a call's
    // type is its function's sysfunctype (§12.32.1), which compiling needs.
    vpi.session.runStartupRoutines();
    var loaded: ?DynLib = null;
    defer if (loaded) |*l| l.close();
    var loaded2: ?DynLib = null;
    defer if (loaded2) |*l| l.close();
    // Detached before the libraries close and the table does: these defers run first.
    var ext: vpi.analog.Lib = undefined;
    var ext2: vpi.analog.Lib = undefined;
    var table2: Table = undefined;
    var binding: vpi.Binding = .{};
    defer binding.detach();
    var binding2: vpi.Binding = .{};
    defer binding2.detach();
    if (analyses.len != 0 or points.len != 0) {
        const app_stem = std.fs.path.stem(app.?);
        const real = (try loadLib(gpa, arena, threaded, path, app_stem, include, &loaded, err)) orelse return 1;
        ext = External.lib(real.*);
        try binding.attach(if (points.len != 0) &ext else real, null);
        if (second) |name| {
            const path2 = try std.fs.path.join(arena, &.{ dir, name });
            const comp2 = (try compileAnalog(gpa, threaded, path2, include, err)) orelse return 1;
            defer comp2.destroy();
            table2 = try emitAnalog(arena, comp2);
            // Its own work directory: two libraries built into one race.
            const real2 = (try loadLib(gpa, arena, threaded, path2, try std.fmt.allocPrint(arena, "{s}-library", .{app_stem}), include, &loaded2, err)) orelse return 1;
            ext2 = External.lib(real2.*);
            try binding2.attach(&ext2, &table2);
        }
    }
    vpi.callback_fire.endOfCompile();
    if (points.len != 0) {
        const all = [_]*vpi.Binding{ &binding, &binding2 };
        return External.run(points, all[0..if (second != null) 2 else 1], instances);
    }
    if (analyses.len == 0) return 0;
    vpi.callback_fire.startOfSimulation();
    for (analyses) |a| binding.run(a) catch |e| {
        try err.print("vpi_host: the {t} analysis of `{s}` failed: {t}\n", .{ a.kind, path, e });
        return 1;
    };
    vpi.callback_fire.endOfSimulation();
    return 0;
}

/// ESPice's shape (VerA #83, #84): a host that solves the circuit itself
/// and binds VerA only to run the application's calltf. Each `Lib` is a
/// built library's call table with no solution (`n_u = n_rows = n_shares =
/// 0`), so `vpi_get_analog_value` refuses NOSOLUTION; its hop is unused,
/// since this host calls `Binding.call` directly. It sets each point with
/// `analog.setPoint`, then, per library and instance, calls every call once
/// with no arguments.
const External = struct {
    const none = [0]f64{};

    fn zero() callconv(.c) usize {
        return 0;
    }
    fn x() callconv(.c) [*]const f64 {
        return &none;
    }
    fn ignore(_: ?*anyopaque, _: ?vpi.analog.HostCall, _: ?vpi.analog.HostOut) callconv(.c) void {}

    /// `real` with no solution, and the device's own call table.
    fn lib(real: vpi.analog.Lib) vpi.analog.Lib {
        var l = real;
        l.n_u = zero;
        l.n_rows = zero;
        l.n_shares = zero;
        l.x = x;
        l.systf = ignore;
        return l;
    }

    fn run(points: []const ExternalPoint, bindings: []const *vpi.Binding, instances: usize) u8 {
        assert(bindings.len >= 1);
        assert(bindings.len <= 2); // the design's library and one `*! library`
        vpi.callback_fire.startOfSimulation();
        for (points) |p| {
            vpi.analog.setPoint(.{ .kind = p.kind }, p.t, p.dt, p.freq);
            for (bindings) |b| for (0..instances) |i| for (0..b.lib.?.n_systf()) |k| {
                _ = b.call(i, k, &.{}, &.{});
            };
        }
        vpi.analog.setPoint(null, 0, 0, 0);
        vpi.callback_fire.endOfSimulation();
        return 0;
    }
};

/// The `.lint` compilation of `path` with its VPI bindings kept, or null
/// with the old host's line on `err` (a design that compiles prints nothing:
/// old passed no diagnostic bag).
fn compileAnalog(gpa: Allocator, threaded: *Io.Threaded, path: []const u8, include: []const []const u8, err: *Io.Writer) !?*Compilation {
    const comp = try compile(gpa, threaded, .{ .paths = &.{path}, .include_dirs = include, .target = .lint, .vpi = true });
    if (comp.outputs.not_built == null and comp.analysis != null and comp.analysis.?.vpi != null) return comp;
    defer comp.destroy();
    if (try refused(comp, path, err, "did not compile: AnalogFailed") == null)
        try err.print("vpi_host: `{s}` did not compile: AnalogFailed\n", .{path});
    return null;
}

/// Builds `path`'s device as the analog library (old `buildAnalogLib`):
/// target `.vpi_lib` under `$VERA_VPI_WORK` (else `.zig-cache/vera-vpi`)
/// `/<stem>`, against the `lib/` tree this host embeds, with `$VERA_ZIG`
/// (else `zig`); loads it into `slot` and returns its table, or null with
/// the old host's line on `err`.
fn loadLib(gpa: Allocator, arena: Allocator, threaded: *Io.Threaded, path: []const u8, stem: []const u8, include: []const []const u8, slot: *?DynLib, err: *Io.Writer) !?*const vpi.analog.Lib {
    const io = threaded.io();
    const root = if (std.c.getenv("VERA_VPI_WORK")) |w| std.mem.span(w) else ".zig-cache/vera-vpi"; // os: the host links libc
    const zig_exe = if (std.c.getenv("VERA_ZIG")) |z| std.mem.span(z) else "zig"; // os: the host links libc
    const contract = try simTree(io, arena, root);
    const work = try std.fs.path.join(arena, &.{ root, stem });
    const lib_path = built: {
        const comp = try compile(gpa, threaded, .{
            .paths = &.{path},
            .include_dirs = include,
            .target = .vpi_lib,
            .vpi = true,
            .int_systfs = try vpi.systf.intAnalogNames(arena),
            .contract = contract,
            .work_dir = work,
            .zig_exe = zig_exe,
        });
        defer comp.destroy();
        var bundle = try comp.getAllErrors();
        defer bundle.deinit(comp.gpa);
        if (comp.outputs.exe) |p| if (comp.outputs.status == 0 and !bundle.failed()) break :built try arena.dupe(u8, p);
        var text: Io.Writer.Allocating = .init(arena);
        try text.writer.writeAll(comp.outputs.err.items);
        if (bundle.count() != 0) try Diag.render(bundle, try comp.sources(), &text.writer, .{ .palette = .off });
        try err.print("vpi_host: the analog library for `{s}` did not compile:\n{s}\n", .{ path, text.written() });
        try err.print("vpi_host: `{s}` has no analog library: LibraryFailed\n", .{path});
        return null;
    };
    slot.* = DynLib.open(lib_path) catch |e| {
        try err.print("vpi_host: `{s}` has no analog library: {t}\n", .{ path, e });
        return null;
    };
    return slot.*.?.lookup(*const vpi.analog.Lib, "vera_vpi_lib") orelse error.MissingSymbol;
}

/// Writes the embedded `lib/` and Gompute trees under `<dir>/vera-src`,
/// each file atomically (another application writing the same tree never
/// exposes half a file); returns the `contract` root (`src/main.zig`'s).
fn simTree(io: Io, arena: Allocator, dir: []const u8) ![]const u8 {
    const root = try std.fs.path.join(arena, &.{ dir, "vera-src" });
    var d = try Io.Dir.cwd().createDirPathOpen(io, root, .{});
    defer d.close(io);
    const files = @import("sim_sources").files ++ @import("gompute_sources").files;
    for (files) |f| {
        var af = try d.createFileAtomic(io, f[0], .{ .make_path = true, .replace = true });
        defer af.deinit(io);
        try af.file.writeStreamingAll(io, f[1]);
        try af.replace(io);
    }
    return std.fs.path.join(arena, &.{ root, "lib", "std", "contract.zig" });
}

/// The banner's `*! analysis <op | tran <start> <stop> [<max step>] |
/// ac <fstart> <fstop> <points>>`, one per line, run in order. Numbers take
/// SPICE's scale suffixes, as the banners write them (`tran 0 5m`). An `ac`
/// sweep's points are evenly spaced, both ends included.
fn readAnalyses(arena: Allocator, io: Io, c_path: []const u8) ![]const vpi.analog.Analysis {
    const text = try Io.Dir.cwd().readFileAlloc(io, c_path, arena, .limited(1 << 20));
    var out: std.ArrayList(vpi.analog.Analysis) = .empty;
    var lines = std.mem.splitScalar(u8, text, '\n');
    while (lines.next()) |raw| {
        const line = std.mem.trim(u8, raw, " \t\r");
        if (!std.mem.startsWith(u8, line, "*! analysis")) continue;
        var words = std.mem.tokenizeAny(u8, line["*! analysis".len..], " \t");
        const kind = words.next() orelse return error.BadAnalysis;
        if (std.mem.eql(u8, kind, "op")) {
            try out.append(arena, .{ .kind = .op });
        } else if (std.mem.eql(u8, kind, "tran")) {
            const start = try spiceNumber(words.next() orelse return error.BadAnalysis);
            const stop = try spiceNumber(words.next() orelse return error.BadAnalysis);
            const step = if (words.next()) |w| try spiceNumber(w) else 0;
            // A window forward from 0, and no more steps than a run's grid holds.
            if (start < 0 or stop <= start or step < 0) return error.BadAnalysis;
            if (step > 0 and (stop - start) / step > vpi.analog.tran_steps_max) return error.BadAnalysis;
            try out.append(arena, .{ .kind = .tran, .start = start, .stop = stop, .max_step = step });
        } else if (std.mem.eql(u8, kind, "ac")) {
            const fstart = try spiceNumber(words.next() orelse return error.BadAnalysis);
            const fstop = try spiceNumber(words.next() orelse return error.BadAnalysis);
            const n = try std.fmt.parseInt(u32, words.next() orelse return error.BadAnalysis, 10);
            if (n == 0 or fstart <= 0 or fstop < fstart) return error.BadAnalysis;
            try out.append(arena, .{ .kind = .ac, .fstart = fstart, .fstop = fstop, .points = n });
        } else return error.UnsupportedAnalysis;
    }
    return out.items;
}

/// One `*! external <op | tran | ac> <t> <dt> <freq>` line: a point
/// `External.run` stands a calltf on.
const ExternalPoint = struct { kind: vpi.analog.Kind, t: f64, dt: f64, freq: f64 };

/// The banner's `*! external` lines, in order.
fn readPoints(arena: Allocator, io: Io, c_path: []const u8) ![]const ExternalPoint {
    const text = try Io.Dir.cwd().readFileAlloc(io, c_path, arena, .limited(1 << 20));
    var out: std.ArrayList(ExternalPoint) = .empty;
    var lines = std.mem.splitScalar(u8, text, '\n');
    while (lines.next()) |raw| {
        const line = std.mem.trim(u8, raw, " \t\r");
        if (!std.mem.startsWith(u8, line, "*! external")) continue;
        var words = std.mem.tokenizeAny(u8, line["*! external".len..], " \t");
        const kind = std.meta.stringToEnum(vpi.analog.Kind, words.next() orelse return error.BadAnalysis) orelse return error.UnsupportedAnalysis;
        var v: [3]f64 = undefined;
        for (&v) |*x| x.* = try spiceNumber(words.next() orelse return error.BadAnalysis);
        // `analog.setPoint`'s contract: no negative step, and only an AC
        // point has a frequency.
        if (v[1] < 0 or v[2] < 0 or (v[2] != 0 and kind != .ac)) return error.BadAnalysis;
        try out.append(arena, .{ .kind = kind, .t = v[0], .dt = v[1], .freq = v[2] });
    }
    return out.items;
}

/// The first word after `key` on the banner's first line opening with it,
/// or null when no line does (`*! library <file.va>`, `*! instances <n>`).
fn bannerWord(arena: Allocator, io: Io, c_path: []const u8, key: []const u8) !?[]const u8 {
    assert(std.mem.startsWith(u8, key, "*! "));
    const text = try Io.Dir.cwd().readFileAlloc(io, c_path, arena, .limited(1 << 20));
    var lines = std.mem.splitScalar(u8, text, '\n');
    while (lines.next()) |raw| {
        const line = std.mem.trim(u8, raw, " \t\r");
        if (!std.mem.startsWith(u8, line, key)) continue;
        var words = std.mem.tokenizeAny(u8, line[key.len..], " \t");
        return words.next() orelse error.BadAnalysis;
    }
    return null;
}

/// A SPICE number: a float with an optional scale suffix (`5m`, `1meg`).
fn spiceNumber(w: []const u8) !f64 {
    assert(w.len != 0);
    const scales = [_]struct { s: []const u8, v: f64 }{
        .{ .s = "meg", .v = 1e6 }, .{ .s = "f", .v = 1e-15 }, .{ .s = "p", .v = 1e-12 },
        .{ .s = "n", .v = 1e-9 },  .{ .s = "u", .v = 1e-6 },  .{ .s = "m", .v = 1e-3 },
        .{ .s = "k", .v = 1e3 },   .{ .s = "g", .v = 1e9 },   .{ .s = "t", .v = 1e12 },
    };
    const v = for (scales) |sc| {
        if (std.ascii.endsWithIgnoreCase(w, sc.s)) break (try std.fmt.parseFloat(f64, w[0 .. w.len - sc.s.len])) * sc.v;
    } else try std.fmt.parseFloat(f64, w);
    // `nan`, `inf` and an overflowing scale are no time or frequency.
    if (!std.math.isFinite(v)) return error.BadAnalysis;
    return v;
}

test "spiceNumber: scale suffixes, and no infinity" {
    try std.testing.expectEqual(@as(f64, 5e-3), try spiceNumber("5m"));
    try std.testing.expectEqual(@as(f64, 2e6), try spiceNumber("2MEG"));
    try std.testing.expectError(error.BadAnalysis, spiceNumber("inf"));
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
        try err.print("vpi_host: `{s}`: the {s} stage is not built in vera-vpi-next yet\n", .{ path, o.not_built.?.name() });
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

/// An analysed design's object model (`codegen.vpi.emit`'s `.va` half).
fn emitAnalog(arena: Allocator, comp: *Compilation) !Table {
    const trees = try arena.alloc(*const vams.Ast, comp.units.items.len);
    for (trees, comp.units.items) |*t, *u| t.* = &u.tree;
    return codegen.vpi.emit(arena, .{ .zcu = &comp.zcu, .lowered = null, .analysis = &comp.analysis.?, .trees = trees, .pp = comp.pp.output() });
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
