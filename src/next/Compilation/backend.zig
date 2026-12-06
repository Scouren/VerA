//! The jobs after elaboration: the analog lowering (answering its
//! `$table_model` data requests), the float verdict, the backend dispatch
//! with one prong per backend of lib/TODO.md §5, the link through one
//! `link.Queue` sized by `thread_limit`, and the digital lowering and run.
//! A backend that is not merged yet reports "not built" (exit status 126,
//! `frontend.notBuilt`), so the fixtures that need it are named, never
//! silently skipped. `--check` type-checks under a scratch directory of
//! its own, removed afterwards (lib/TODO.md §12: concurrent checks of one
//! model in one directory raced on a fixed path).
//!
//! Cites: VAMS-2023 §3.4 (`--param`), §9.21.1 (`$table_model` files),
//! §5.6.1.3 (the float units); IEEE 1364-2005 §12.1.3 (`--elab`), §15.5
//! (W1199), §17 (the run's transcript).
//!
//! Contents:
//! - `pub fn semaAnalog(comp: *Compilation) !bool`
//! - `pub fn analogBackend(comp: *Compilation) !?Job`
//! - `pub fn codegen(comp: *Compilation, b: Compilation.Backend) !?Job`
//! - `pub fn link(comp: *Compilation, task: @FieldType(Job, "link")) !?Job`
//! - `pub fn semaDigital(comp: *Compilation) !?Job`
//! - `pub fn runDigital(comp: *Compilation) !?Job`
//! - `pub fn scratchDir(comp: *Compilation) ![]const u8`
//! - `pub fn reportRun(comp: *Compilation, s: *const std_sim.State, result: std_sim.State.Error!void) !void`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const Io = std.Io;
const vams = @import("vams");
const Air = @import("air");
const sema = @import("sema");
const codegen_mod = @import("codegen");
const link_mod = @import("link");
const std_sim = @import("std_sim");
const Compilation = @import("../Compilation.zig");
const frontend = @import("frontend.zig");
const errors = @import("errors.zig");
const Job = Compilation.Job;

/// Lowers the root and everything below it (docs/rewrite/lower.md),
/// answering each data file it asks for: the name as written, then each
/// include directory. Checks `--param` and `--expect-module` against it.
pub fn semaAnalog(comp: *Compilation) !bool {
    const zcu = &comp.zcu;
    zcu.vpi = comp.config.vpi;
    zcu.int_systfs = comp.config.int_systfs;
    var asked: u32 = 0;
    const a = while (asked <= frontend.requests_max) : (asked += 1) {
        if (try sema.Sema.analyze(zcu)) |a| break a;
        const want = zcu.data_want orelse return false;
        try zcu.answerData(try findData(comp, want));
    } else return error.OutOfMemory;
    comp.analysis = a;
    if (!try checkTop(comp)) return false;
    // §3.4 a testbench card of a shape parameter is a compile-time value
    // (the old spine's `shapeCards`): elaborate again with it as a
    // `--param`, which a `--param` of the same name beats. Once: the
    // second pass finds every such card already given.
    if (try shapeCards(comp)) {
        comp.analysis.?.deinit(comp.gpa);
        comp.analysis = null;
        comp.zcu.deinit();
        comp.zcu = try .init(comp.gpa);
        if (!try frontend.semaTop(comp)) return false;
        return semaAnalog(comp);
    }
    try warnDropped(comp);
    // VAMS §7, §8: a mixed design's digital half, for the §8 runner.
    if (a.mixed and (comp.config.target == .exe or comp.config.target == .run)) {
        const sources = try comp.arena().alloc(sema.digital.Source, comp.units.items.len);
        const out = try comp.arena().create(vams.Preprocessor.Output);
        out.* = comp.pp.output();
        for (sources, comp.units.items) |*s, *u| s.* = .{ .tree = &u.tree, .pp = out };
        var why: sema.digital.Why = .{};
        comp.analysis.?.digital = sema.digital.lower(comp.arena(), zcu, .{ .sources = sources, .mixed = true, .negative_timing = comp.config.negative_timing }, &why) catch |e| switch (e) {
            // The §8 runner has no digital half to run: not built, named.
            error.Unsupported => {
                try frontend.notBuilt(comp, .exe, try comp.arena().print("the mixed-signal testbench's digital half ({s})", .{why.text}));
                return false;
            },
            error.Rejected => {
                try comp.wip.add(.lower, why.code, errors.relocate(out.*, why.at, why.at), "{s}", .{why.text});
                return false;
            },
            error.OutOfMemory => return error.OutOfMemory,
        };
    }
    return true;
}

/// The backend the target names (`--lint` stops here).
pub fn analogBackend(comp: *Compilation) !?Job {
    return switch (comp.config.target) {
        .lint => null,
        .zig, .check, .so, .osdi => .{ .codegen = .zig },
        .exe, .run, .vpi_lib => .{ .codegen = .exe },
        .verilog => .{ .codegen = .verilog },
        .elab, .rtlil => unreachable, // `main` refuses these for a `.va`.
    };
}

/// `sema.locate.placeDisplays`' answer for the driver: the call's
/// diagnostic location (`errors.instLoc`) in the preprocessor's files.
const DriverPlace = struct {
    comp: *Compilation,

    pub fn place(d: DriverPlace, file: sema.Zcu.File.Index, src: vams.Vir.Inst.Ref) ?sema.locate.Place {
        const out = d.comp.pp.output();
        const loc = errors.instLoc(out, &d.comp.units.items[@backingInt(file)], src);
        if (loc.isNone() or @backingInt(loc.file) >= out.files.len) return null;
        const f = out.files[@backingInt(loc.file)];
        return .{ .name = f.name, .text = f.source, .offset = loc.start };
    }
};

/// One backend over the analysed device; only `zig` is merged.
pub fn codegen(comp: *Compilation, b: Compilation.Backend) !?Job {
    const c = comp.config;
    switch (b) {
        .zig, .exe => {},
        .verilog => return behavioural(comp),
        .rtlil => return rtlilText(comp),
        .digital_device => return digitalDevice(comp),
        .digital_exe => return digitalExe(comp),
        .digital_lowering => unreachable, // A stage, not a backend: `semaDigital` names it.
    }
    const an = &comp.analysis.?;
    // VAMS §8 under a VPI host: refused by name (research/plan/vpi.md Q5).
    if (c.target == .vpi_lib and an.mixed) return notBuilt(comp, b, "a mixed-signal design under a VPI host");
    // §8: the mixed runner needs the digital half Sema lowers beside it.
    if (b == .exe and an.mixed and an.digital == null) return notBuilt(comp, b, "the mixed-signal testbench (VAMS §8, a design with a digital half)");
    // An OSDI 0.4 library has no slot for a step-rejection request.
    if (c.target == .osdi and an.device.kernel.reject_step != null) {
        try comp.wip.add(.codegen, .E1099, .none, "`$vera_reject_step` asks the host to reject a step, and an OSDI 0.4 library has no slot to carry the request", .{});
        return null;
    }
    try sema.locate.placeDisplays(comp.gpa, &comp.zcu.intern_pool, &an.device, an.srcs, DriverPlace{ .comp = comp });
    var facts: codegen_mod.Facts = .{};
    // CP6 Q2 (research/plan/codegen-perf.md F6): an OSDI library versions
    // nothing. On the OSDI host the versioned diode ran 16 ns against 14 strict
    // (dv0.py versions, ReleaseFast): callgrind counts 178 Ir per `eval` against
    // 147, because with two bodies LLVM no longer inlines `exp` (46 Ir out of
    // line), and fast-math buys the gm kernels nothing. mos_exp 24/18 and
    // tanh_amp 33/30 lose too. Gompute in the fast body changed no checksum
    // and won nothing (diode 16/14, mos_exp 19/19).
    var r = try codegen_mod.generate(comp.gpa, .zig, .{
        .air = &an.air,
        .ip = &comp.zcu.intern_pool,
        .device = &an.device,
        .verdict = &comp.float.?.verdict,
    }, .{ .strict = c.strict_units or c.target == .osdi, .display = displayMode(comp), .jac_f32 = c.jac_f32, .jac_f32_host = c.jac_f32_host, .facts = &facts, .vpi_contribs = c.target == .vpi_lib });
    switch (r) {
        .fail => |why| {
            defer r.deinit(comp.gpa);
            try comp.outputs.err.print(comp.arena(), "error: {s}: codegen refused a construct; generated output is not usable\n", .{c.paths[0]});
            // A refusal the catalogue names is reported with its code at
            // the instruction (the old backend's `abort`).
            if (why.code) |code| {
                try comp.wip.add(.codegen, code, if (why.inst) |i| errors.airLoc(comp, an, i) else .none, "{s}", .{why.msg});
                for (why.also) |a| try comp.wip.add(.codegen, code, errors.airLoc(comp, an, a.inst), "{s}", .{a.msg});
            }
            comp.outputs.status = 1;
            return null;
        },
        .ok => |out| comp.device = out,
    }
    // §12.32.3 a user task the device keeps is left to a VPI host, as a
    // function call is (Sema's W0852), where the old device warned of it.
    defer comp.gpa.free(facts.live_tasks);
    for (facts.live_tasks) |call| {
        const name = for (an.device.systf.items(.call), an.device.systf.items(.name)) |site, n| {
            if (site == call) break comp.zcu.intern_pool.stringToSlice(n);
        } else unreachable; // a live task is a `Device.systf` row
        try comp.wip.add(.codegen, .W0852, errors.airLoc(comp, an, call), "`{s}` is not a system function this compiler defines, so it is exported in `systf_calls` for a VPI application to supply; a host that binds none will not build", .{name});
    }
    if (comp.wip.failed()) return null;
    // VD-102: OSDI 0.4 has no slot for two rows' correlation.
    if (c.target == .osdi and facts.shared_noise) {
        try comp.wip.add(.codegen, .W1098, .none, "two noise rows share one generator (§4.6.4.6), and OSDI 0.4 has no slot for their correlation: this library's noise analysis treats them as independent sources", .{});
        if (comp.wip.failed()) return null;
    }
    if (b == .exe) return if (c.target == .vpi_lib) vpiLib(comp) else testbench(comp);
    if (c.check or c.target == .check) return .{ .link = .check };
    if (c.target == .so or c.target == .osdi) return .{ .link = .so };
    try writeText(comp);
    return null;
}

/// `--check` or `--emit-so` of the device, through a `link.Queue` of
/// `thread_limit` slots.
pub fn link(comp: *Compilation, task: @FieldType(Job, "link")) !?Job {
    const c = comp.config;
    const a = comp.arena();
    const slots = try a.alloc(link_mod.Server, c.thread_limit);
    var q: link_mod.Queue = .init(slots);
    const engine = try deviceModules(comp);
    switch (task) {
        .check => {
            const dir = scratchDir(comp) catch |e| switch (e) {
                error.OutOfMemory => return error.OutOfMemory,
                else => |io_error| {
                    try comp.outputs.err.print(a, "error: {s}: cannot create the check's scratch directory: {t}\n", .{ c.paths[0], io_error });
                    comp.outputs.status = 1;
                    return null;
                },
            };
            defer Io.Dir.cwd().deleteTree(comp.io, dir) catch {};
            var err: Io.Writer.Allocating = .init(a);
            const f: link_mod.File = .{ .kind = .check, .work_dir = dir, .name = "check", .optimize = c.optimize, .modules = engine, .zig_exe = c.zig_exe, .check_pause = c.check_pause, .backend = c.zig_backend };
            const v = link_mod.typeCheck(f, comp.gpa, comp.io, &q, comp.device.?.text, c.paths[0], &err.writer) catch |e| {
                try comp.outputs.err.print(a, "error: {s}: type check failed: {t}\n", .{ c.paths[0], e });
                comp.outputs.status = 1;
                return null;
            };
            try comp.outputs.err.appendSlice(a, err.written());
            if (v == .fails) {
                comp.outputs.status = 1;
                return null;
            }
            if (c.target == .so or c.target == .osdi) return .{ .link = .so };
            if (c.target == .zig) try writeText(comp);
            return null;
        },
        .so => {
            // `--emit-osdi`: the library under `lib/std/osdi.zig`, built in
            // the default work directory, its finished bytes cached for every
            // work directory (`artifact_cache`), copied to `-o`.
            const osdi = c.target == .osdi;
            const wd = c.work_dir orelse if (osdi) ".zig-cache/vera-tb" else return refuse(comp, 2, "error: --emit-so needs --work-dir DIR\n");
            const dyn = c.dyn orelse return refuse(comp, 2, "error: --emit-so needs --dyn PATH\n");
            const top = comp.zcu.intern_pool.stringToSlice(comp.zcu.instances.items(.name)[0]);
            const mods = try std.mem.concat(a, link_mod.Module, &.{ engine, &.{.{ .name = "dyn", .root = dyn, .deps = &.{"contract"} }} });
            const f: link_mod.File = .{ .kind = if (osdi) .osdi else .so, .work_dir = wd, .name = try link_mod.fileStem(a, top), .optimize = c.optimize, .modules = mods, .zig_exe = c.zig_exe, .debug_info = c.debug_info, .backend = c.zig_backend, .cache_dir = if (osdi and comp.lowered == null) c.artifact_cache else null };
            var built = f.flush(comp.gpa, comp.io, &q, comp.device.?, 1) catch |e| {
                try comp.outputs.err.print(a, "error: {s}: building the device failed: {t}\n", .{ c.paths[0], e });
                comp.outputs.status = 1;
                return null;
            };
            defer built.deinit(comp.gpa);
            switch (built) {
                .ok => |p| if (osdi) {
                    const dest = c.out_path orelse try a.print("{s}.osdi", .{top});
                    Io.Dir.cwd().copyFile(p, Io.Dir.cwd(), dest, comp.io, .{}) catch |e| {
                        try comp.outputs.err.print(a, "error: cannot write `{s}`: {t}\n", .{ dest, e });
                        comp.outputs.status = 1;
                        return null;
                    };
                    try comp.outputs.out.print(a, "{s}\n", .{dest});
                } else try comp.outputs.out.print(a, "{s}\n", .{p}),
                .failed => |bundle| {
                    var w: Io.Writer.Allocating = .init(a);
                    try link_mod.printDoesNotCompile(&w.writer, c.paths[0]);
                    try bundle.renderToWriter(.{}, &w.writer);
                    try comp.outputs.err.appendSlice(a, w.written());
                    comp.outputs.status = 1;
                },
            }
            if (c.zig) try writeText(comp);
            return null;
        },
    }
}

/// The digital lowering (docs/rewrite/dlower.md) of the elaborated
/// design, then the target's job: `--run` runs it, `--elab` stops.
pub fn semaDigital(comp: *Compilation) !?Job {
    const sources = try comp.arena().alloc(sema.digital.Source, comp.units.items.len);
    const out = try comp.arena().create(vams.Preprocessor.Output);
    out.* = comp.pp.output();
    for (sources, comp.units.items) |*s, *u| s.* = .{ .tree = &u.tree, .pp = out };
    if (comp.config.target == .rtlil and try rtlilRefused(comp, out.*)) return null;
    var why: sema.digital.Why = .{};
    comp.lowered = sema.digital.lower(comp.arena(), &comp.zcu, .{ .sources = sources, .std_1364 = @backingInt(comp.config.language) < @backingInt(vams.Ast.KeywordSet.vams_2_3), .negative_timing = comp.config.negative_timing, .vpi = comp.config.vpi, .user_systfs = comp.config.user_systfs }, &why) catch |e| switch (e) {
        error.Unsupported => return notBuiltFmt(comp, "the digital lowering", why.text),
        error.Rejected => {
            // A refusal before the run: a compile error, under the summary.
            try comp.wip.add(.lower, why.code, errors.relocate(out.*, why.at, why.at), "{s}", .{why.text});
            return null;
        },
        error.OutOfMemory => return error.OutOfMemory,
    };
    // §15.5.1 the checks whose limits no delays could meet, relaxed (N1).
    for (comp.lowered.?.tchk_relaxed) |i| {
        const at = comp.lowered.?.check_sites[i];
        try comp.wip.add(.lower, .W1162, errors.relocate(out.*, at, at), "the limits of the timing checks on this instance's signals cannot all be met by delayed signals; the most negative one is set to 0 (IEEE 1364-2005 §15.5.1)", .{});
    }
    return switch (comp.config.target) {
        .run => .run_digital,
        // `.lint` stops after the analysis: an in-process caller (diff-float)
        // reaches here with a design that has no analog half.
        .elab, .lint => null,
        .exe => .{ .codegen = .digital_exe },
        .zig, .check, .so, .osdi => .{ .codegen = .digital_device },
        .rtlil => .{ .codegen = .rtlil },
        .verilog, .vpi_lib => unreachable, // `main` (and the VPI host) refuse these for a `.v`.
    };
}

/// Runs the lowered program in `std_sim` (IEEE 1364-2005 §17's
/// transcript on stdout) on a 1 GiB stack, as the activations nest; a
/// run-time error is E1100, a violated timing check W1199.
pub fn runDigital(comp: *Compilation) !?Job {
    const l = &comp.lowered.?;
    var out: Io.Writer.Allocating = .init(comp.arena());
    var s: std_sim.State = std_sim.State.init(comp.arena(), &l.program, &out.writer) catch |e| switch (e) {
        error.SimFailed => unreachable, // `init` lays out tables; only a run fails.
        error.OutOfMemory, error.WriteFailed => |x| return x,
    };
    s.budget = comp.config.event_budget;
    s.io = comp.io;
    const result = std_sim.exe.run(&s);
    try comp.outputs.out.appendSlice(comp.arena(), out.written());
    try reportRun(comp, &s, result);
    return null;
}

/// A run's diagnostics (`std_sim.exe.report`) into the compilation's, each
/// blamed where the user wrote it: `--run`'s, and a VPI host's run of the
/// lowered program (`src/vpi_host.zig`).
pub fn reportRun(comp: *Compilation, s: *const std_sim.State, result: std_sim.State.Error!void) !void {
    const sites = try runSites(comp);
    // A failure no instruction raised (`State.pc` none: a VPI host's own
    // refusal of the run) is the design's, blamed at its `module` keyword.
    if (s.failure) |f| if (f.of == .pc and f.at == std.math.maxInt(u32)) {
        try std_sim.exe.report(s, {}, &comp.wip, sites.pc, sites.check);
        const at = comp.lowered.?.top_at;
        try comp.wip.add(.run, f.code, errors.relocate(comp.pp.output(), at, at), "{s}", .{f.text});
        return;
    };
    try std_sim.exe.report(s, result, &comp.wip, sites.pc, sites.check);
}

/// A directory no other invocation uses: `<base>/vera-<16 hex>`, under the
/// `-o` output's directory, else under `--work-dir` (default
/// `.zig-cache/vera-tb`). Created here; the caller removes it.
pub fn scratchDir(comp: *Compilation) ![]const u8 {
    const c = comp.config;
    const base = if (c.out_path) |o| (std.fs.path.dirname(o) orelse ".") else c.work_dir orelse ".zig-cache/vera-tb";
    var bytes: [8]u8 = undefined;
    comp.io.random(&bytes);
    const dir = try std.fs.path.join(comp.arena(), &.{ base, &std.fmt.bytesToHex(bytes, .lower) });
    try Io.Dir.cwd().createDirPath(comp.io, dir);
    assert(dir.len > base.len);
    return dir;
}

// ---- private ----

/// `.v --emit-exe`: an executable that runs the lowered Program through
/// `std_sim.exe`, as `--run` does (`codegen.digital_next.writeExe`), built
/// through `link` under `--work-dir` (default `.zig-cache/vera-tb`), named
/// for the input's stem; `main` prints its path.
fn digitalExe(comp: *Compilation) !?Job {
    const c = comp.config;
    const a = comp.arena();
    const all = try comp.sources();
    const sources = try a.alloc(std_sim.exe.Source, all.len);
    for (sources, all) |*s, d| s.* = .{ .name = d.name, .text = d.text };
    var root: Io.Writer.Allocating = .init(a);
    const sites = try runSites(comp);
    try codegen_mod.digital_next.writeExe(&root.writer, a, &comp.lowered.?.program, sources, sites.pc, sites.check, c.event_budget);
    const slots = try a.alloc(link_mod.Server, c.thread_limit);
    var q: link_mod.Queue = .init(slots);
    const mods = try engineModules(a, c) ++ try simModules(a, c);
    const f: link_mod.File = .{ .kind = .exe, .work_dir = c.work_dir orelse ".zig-cache/vera-tb", .name = std.fs.path.stem(c.paths[0]), .optimize = c.optimize, .modules = &mods, .zig_exe = c.zig_exe, .debug_info = c.debug_info, .out_path = c.out_path, .backend = c.zig_backend };
    var built = link_mod.buildExe(f, comp.gpa, comp.io, &q, null, root.written()) catch |e| {
        try comp.outputs.err.print(a, "error: {s}: building the executable failed: {t}\n", .{ c.paths[0], e });
        comp.outputs.status = 1;
        return null;
    };
    defer built.deinit(comp.gpa);
    switch (built) {
        .ok => |p| comp.outputs.exe = try a.dupe(u8, p),
        .failed => |bundle| {
            try comp.outputs.err.print(a, "error: {s}: the generated executable does not compile — this is an engine bug, not a problem with the design:\n", .{c.paths[0]});
            var w: Io.Writer.Allocating = .init(a);
            try bundle.renderToWriter(.{}, &w.writer);
            try comp.outputs.err.appendSlice(a, w.written());
            comp.outputs.status = 1;
        },
    }
    return null;
}

/// `--emit-rtlil`'s refusal (`codegen.rtlil.refusal`), read from the
/// files' Vir before the lowering as the old emitter read its own parse:
/// reported, and true, when the design is outside the subset.
fn rtlilRefused(comp: *Compilation, out: vams.Preprocessor.Output) !bool {
    const a = comp.arena();
    const trees = try a.alloc(*const vams.Ast, comp.units.items.len);
    for (trees, comp.units.items) |*t, *u| t.* = &u.tree;
    const s = try sema.digital.sites.collect(a, &comp.zcu, trees);
    const r = (try codegen_mod.rtlil.refusal(a, &s)) orelse return false;
    try comp.wip.add(.codegen, r.code, errors.relocate(out, r.at, r.at), "{s}", .{r.detail});
    return true;
}

/// `--emit-rtlil`'s text (`codegen.rtlil.emit`, over the lowered design and
/// `Zcu.instances`' parents and names) to `-o`, else on stdout.
fn rtlilText(comp: *Compilation) !?Job {
    const a = comp.arena();
    const zi = comp.zcu.instances.slice();
    const parent = try a.alloc(u32, zi.len);
    const name = try a.alloc([]const u8, zi.len);
    for (parent, name, zi.items(.parent), zi.items(.name)) |*p, *n, zp, zn| {
        p.* = @backingInt(zp);
        n.* = comp.zcu.intern_pool.stringToSlice(zn);
    }
    var text: Io.Writer.Allocating = .init(a);
    codegen_mod.rtlil.emit(&text.writer, a, .{ .lowered = &comp.lowered.?, .parent = parent, .name = name }) catch |e| switch (e) {
        error.Unsupported => return notBuilt(comp, .rtlil, "the RTLIL text of a shape outside the subset"),
        error.OutOfMemory, error.WriteFailed => |x| return x,
    };
    comp.device = .{ .text = try comp.gpa.dupe(u8, text.written()) };
    try writeText(comp);
    return null;
}

/// `--emit-verilog` (`codegen.behavioural`, the old `Compilation/
/// verilog.zig` `emit`): `--digital-pins` names a file of pins when one
/// exists, else is the list; a pin file that exists and cannot be read is
/// status 2, a model the abstraction cannot take status 1 with nothing
/// written; the module goes to `-o`, else stdout.
fn behavioural(comp: *Compilation) !?Job {
    const c = comp.config;
    const v = c.verilog orelse Compilation.Config.Verilog{};
    const a = comp.arena();
    const an = &comp.analysis.?;
    var digital: std.ArrayList([]const u8) = .empty;
    if (v.digital_pins) |spec| {
        const text = switch (try comp.read(spec)) {
            .bytes => |bytes| bytes,
            .failed => |e| if (e == error.FileNotFound) spec else {
                try frontend.readFailed(comp, spec, e);
                comp.outputs.status = 2;
                return null;
            },
        };
        var it = std.mem.tokenizeAny(u8, text, ", \t\r\n");
        while (it.next()) |n| try digital.append(a, n);
    }
    var why: codegen_mod.behavioural.Refusal = undefined;
    var text: Io.Writer.Allocating = .init(a);
    codegen_mod.behavioural.emit(comp.gpa, .{ .air = &an.air, .ip = &comp.zcu.intern_pool, .device = &an.device }, .{
        .digital = digital.items,
        .power_pins = v.power_pins,
        .vdd = v.vdd,
        .source = std.fs.path.basename(c.paths[0]),
    }, &text.writer, &why) catch |e| switch (e) {
        error.Refused => {
            try comp.outputs.err.print(a, "error: {s}: --emit-verilog: {f}\n", .{ c.paths[0], why });
            comp.outputs.status = 1;
            return null;
        },
        // `Allocating` reports its own allocation failure as `WriteFailed`.
        error.OutOfMemory, error.WriteFailed => return error.OutOfMemory,
    };
    comp.device = .{ .text = try comp.gpa.dupe(u8, text.written()) };
    try writeText(comp);
    return null;
}

/// A `.v` top as a contract device (`codegen.digital_next.writeDevice`):
/// E1103 when it cannot be one, W1155 when its tick is 1 s, then the
/// target's link (`--check`, `--emit-so`) or the text (`--emit-zig`).
fn digitalDevice(comp: *Compilation) !?Job {
    const c = comp.config;
    const a = comp.arena();
    const dn = codegen_mod.digital_next;
    if (c.target == .osdi) return notBuilt(comp, .digital_device, "the digital device backend (a .v --emit-osdi)");
    const l = &comp.lowered.?;
    const ports = try topPorts(comp);
    const top = comp.zcu.intern_pool.stringToSlice(comp.zcu.instances.items(.name)[0]);
    const at = topLoc(comp);
    if (dn.deviceRefusal(&l.program, ports)) |why| {
        try comp.wip.add(.lower, .E1103, at, "module `{s}`: {s}", .{ top, why });
        return null;
    }
    if (l.program.finest == 0) try comp.wip.add(.lower, .W1155, at, "module `{s}`: no `timescale sets a finer precision", .{top});
    var text: Io.Writer.Allocating = .init(a);
    try dn.writeDevice(&text.writer, a, &l.program, ports);
    assert(text.written().len != 0);
    comp.device = .{ .text = try comp.gpa.dupe(u8, text.written()) };
    if (c.check or c.target == .check) return .{ .link = .check };
    if (c.target == .so) return .{ .link = .so };
    try writeText(comp);
    return null;
}

/// The root's ports as the device reads them (`Lowered.ports`).
fn topPorts(comp: *Compilation) ![]const codegen_mod.digital_next.Port {
    const l = &comp.lowered.?;
    const out = try comp.arena().alloc(codegen_mod.digital_next.Port, l.ports.len);
    for (out, l.ports) |*o, p| o.* = .{ .name = p.name, .dir = switch (p.dir) {
        .input => .input,
        .output => .output,
        .inout => .inout,
    }, .slot = p.slot, .ty = p.ty, .msb = p.msb, .lsb = p.lsb, .scalar = p.scalar, .integer = p.integer };
    return out;
}

/// Where the device's diagnostics point: the root module's `module`
/// keyword (`Lowered.top_at`).
fn topLoc(comp: *Compilation) vams.Diag.Loc {
    const at = comp.lowered.?.top_at;
    return errors.relocate(comp.pp.output(), at, at);
}

/// The modules a device compiles against: `engineModules`, and for a `.v`
/// one `std_sim` and what it imports, from the same tree.
fn deviceModules(comp: *Compilation) ![]const link_mod.Module {
    const a = comp.arena();
    const engine = try engineModules(a, comp.config);
    if (comp.lowered == null) return a.dupe(link_mod.Module, &engine);
    return a.dupe(link_mod.Module, &(engine ++ try simModules(a, comp.config)));
}

/// `std_sim` and the module it imports besides `engineModules`' (`contract`,
/// `std_kernels`), from the compiler's runtime tree (`runtimeTree`). Every
/// build that links `std_sim` takes `engineModules` and this list, so an
/// import `std_sim` gains reaches each of them.
fn simModules(a: Allocator, c: Compilation.Config) ![2]link_mod.Module {
    const tree = runtimeTree(c);
    return .{
        .{ .name = "std_sim", .root = try std.fs.path.join(a, &.{ tree, "lib", "std", "sim.zig" }), .deps = &.{ "std_kernels", "contract", "vams" } },
        .{ .name = "vams", .root = try std.fs.path.join(a, &.{ tree, "lib", "std", "vams.zig" }) },
    };
}

/// Every run diagnostic's blame, relocated to the file the user wrote:
/// `Lowered.pc_sites` (one per `Program.insts` row, T3) and
/// `Lowered.check_sites` (one per `Program.checks` row, W1199's site).
fn runSites(comp: *Compilation) !struct { pc: []const vams.Diag.Loc, check: []const vams.Diag.Loc } {
    const l = &comp.lowered.?;
    const pp = comp.pp.output();
    const pc = try comp.arena().alloc(vams.Diag.Loc, l.pc_sites.len);
    for (pc, l.pc_sites) |*o, site| o.* = errors.relocate(pp, site, site);
    const check = try comp.arena().alloc(vams.Diag.Loc, l.check_sites.len);
    for (check, l.check_sites) |*o, site| o.* = errors.relocate(pp, site, site);
    return .{ .pc = pc, .check = check };
}

/// The modules a device compiles against: the caller's `contract` first,
/// then `std_kernels` and the Gompute math it imports, from the compiler's
/// runtime tree (`runtimeTree`): the emitted device calls `std_kernels` by
/// name, so they are the compiler's, as `compiler_rt` is Zig's.
/// `Config.runtime`, or the tree `contract` sits in (`<tree>/lib/std/contract.zig`).
fn runtimeTree(c: Compilation.Config) []const u8 {
    const contract = c.contract.?;
    const std_dir = std.fs.path.dirname(contract) orelse ".";
    const lib_dir = std.fs.path.dirname(std_dir) orelse ".";
    return c.runtime orelse std.fs.path.dirname(lib_dir) orelse ".";
}

fn engineModules(a: Allocator, c: Compilation.Config) ![3]link_mod.Module {
    const tree = runtimeTree(c);
    return .{
        .{ .name = "contract", .root = c.contract.? },
        .{ .name = "std_kernels", .root = try std.fs.path.join(a, &.{ tree, "lib", "std", "kernels.zig" }), .deps = &.{ "contract", "gompute_math" } },
        .{ .name = "gompute_math", .root = try std.fs.path.join(a, &.{ tree, "gompute", "math.zig" }) },
    };
}

/// `--emit-exe`/`--run`: the runner over the device (`codegen.bench`),
/// built beside it through `link` as the old spine did (under
/// `--work-dir`, default `.zig-cache/vera-tb`, named for the top module);
/// `main` prints the binary's path or runs it.
fn testbench(comp: *Compilation) !?Job {
    const c = comp.config;
    const a = comp.arena();
    const bench = codegen_mod.bench;
    const spec = &comp.bench.?;
    const an = &comp.analysis.?;
    // The mixed runner places a point at each event; the fixed grid does not.
    if (!an.mixed) if (bench.gridEvent(&an.air)) |i| {
        try comp.wip.add(.codegen, .W0750, instLoc(comp, i), "the testbench inserts no timepoint at it", .{});
        // `--deny=W0750` refuses before anything is built.
        if (comp.wip.failed()) return null;
    };
    var facts = try bench.facts(a, &an.device);
    facts.validate_contract = c.validate_contract;
    facts.report_domain = displayMode(comp) == .emit;
    // The old rule (tests/suite/Analog.zig): a `//! fd-exempt` fixture's gates do not apply.
    facts.certify = c.certify and spec.harness.fd_exempt == null;
    if (an.mixed) {
        const low = &an.digital.?;
        // The mixed runner counts time in ticks of the finest precision, in a
        // `u64` (the old `testbench.build`'s refusal, before the build).
        const tick = std_sim.time.secondsAt(1, low.program.finest);
        const last = spec.bench.times_s[spec.bench.times_s.len - 1];
        if (!(last / tick < 0x1p64)) return refuse(comp, 2, try a.print("error: {s}: `//!` directive: the last time, {e} s, is at or past 2^64 ticks of the design's finest time precision, {e} s\n", .{ c.paths[0], last, tick }));
        const names = try a.alloc(bench.Digital.Name, low.names.len);
        for (names, low.names) |*n, x| n.* = .{ .path = x.path, .slot = x.slot, .real = x.ty.real, .a2d = x.a2d };
        var unresolved: []const u8 = "";
        facts.mixed = bench.digital(a, &low.program, names, &an.device, &comp.zcu.intern_pool, &unresolved) catch |e| {
            if (e == error.UnknownProbe) try comp.wip.add(.lower, .E0901, .none, "`{s}` names no net or branch in the elaborated design", .{unresolved});
            return if (e == error.UnknownProbe) null else error.OutOfMemory;
        };
        // §7.3.4 the explicit D2A sites Sema numbered (`__d2a<k>`): the
        // digital value and edge each waits on, and the variables only D2A
        // statements assign.
        const ip = &comp.zcu.intern_pool;
        if (an.d2a_events.len > 64) {
            try comp.wip.add(.codegen, .E0437, .none, "{d} explicit D2A event terms; the mixed-signal runner holds at most {d}", .{ an.d2a_events.len, 64 });
            return null;
        }
        const events = try a.alloc(bench.Digital.Event, an.d2a_events.len);
        for (events, an.d2a_events) |*e, x| {
            const path = ip.stringToSlice(x.path);
            const named = for (low.names) |n| {
                if (std.mem.eql(u8, n.path, path)) break n;
            } else unreachable; // Sema made the site's value a digital row
            e.* = .{ .slot = named.slot, .edge = switch (x.edge) {
                .any => .any,
                .posedge => .posedge,
                .negedge => .negedge,
            } };
        }
        const held = try a.alloc([]const u8, an.d2a_held.len);
        for (held, an.d2a_held) |*h, x| h.* = ip.stringToSlice(x);
        const params = try a.alloc(bench.Digital.Name, low.params.len);
        for (params, low.params) |*n, x| n.* = .{ .path = x.path, .slot = x.slot, .real = x.ty.real };
        facts.mixed.?.params = params;
        const folded = try a.alloc(bench.Digital.Name, low.folded.len);
        for (folded, low.folded) |*n, x| n.* = .{ .path = x.path, .slot = x.slot, .real = x.ty.real };
        facts.mixed.?.folded = folded;
        facts.mixed.?.events = events;
        facts.mixed.?.d2a_held = held;
    }
    var runner: Io.Writer.Allocating = .init(a);
    bench.writeRunner(&runner.writer, std.fs.path.stem(c.paths[0]), &spec.bench, facts) catch |e| switch (e) {
        error.TooManyPoints => return refuse(comp, 2, try a.print("error: {s}: `//!` directive: the sweeps expand to more than {d} points\n", .{ c.paths[0], bench.points_max })),
        error.OutOfMemory, error.WriteFailed => return error.OutOfMemory,
    };
    const slots = try a.alloc(link_mod.Server, c.thread_limit);
    var q: link_mod.Queue = .init(slots);
    const engine = try engineModules(a, c);
    // The runner is `std_sim.bench`, from the same tree as the contract.
    const sim_mods = engine ++ try simModules(a, c);
    const top = comp.zcu.intern_pool.stringToSlice(comp.zcu.instances.items(.name)[0]);
    const f: link_mod.File = .{ .kind = .exe, .work_dir = c.work_dir orelse ".zig-cache/vera-tb", .name = top, .optimize = c.optimize, .modules = &sim_mods, .zig_exe = c.zig_exe, .debug_info = c.debug_info, .out_path = c.out_path, .backend = c.zig_backend };
    var built = link_mod.buildExe(f, comp.gpa, comp.io, &q, comp.device.?.text, runner.written()) catch |e| {
        try comp.outputs.err.print(a, "error: {s}: building the testbench failed: {t}\n", .{ c.paths[0], e });
        comp.outputs.status = 1;
        return null;
    };
    defer built.deinit(comp.gpa);
    switch (built) {
        .ok => |p| {
            comp.outputs.exe = try a.dupe(u8, p);
            comp.outputs.plusargs = spec.harness.plusargs;
        },
        .failed => |bundle| {
            try comp.outputs.err.print(a, "error: {s}: the generated testbench does not compile — this is an engine bug, not a problem with the model:\n", .{c.paths[0]});
            var w: Io.Writer.Allocating = .init(a);
            try bundle.renderToWriter(.{}, &w.writer);
            try comp.outputs.err.appendSlice(a, w.written());
            comp.outputs.status = 1;
        },
    }
    return null;
}

/// The Clause 12 analog host library (`testbench`'s sibling, old
/// `host.zig` `buildAnalogLib`): `writeVpiLib`'s root over the device,
/// built as a shared library at `<work>/<libPrefix><top><dynamicLibSuffix>`,
/// its path in `outputs.exe`.
fn vpiLib(comp: *Compilation) !?Job {
    const c = comp.config;
    const a = comp.arena();
    const bench = codegen_mod.bench;
    var facts = try bench.facts(a, &comp.analysis.?.device);
    facts.validate_contract = true;
    var root: Io.Writer.Allocating = .init(a);
    bench.writeVpiLib(&root.writer, std.fs.path.stem(c.paths[0]), &comp.bench.?.bench, facts) catch |e| switch (e) {
        error.TooManyPoints => return refuse(comp, 2, try a.print("error: {s}: `//!` directive: the sweeps expand to more than {d} points\n", .{ c.paths[0], bench.points_max })),
        error.OutOfMemory, error.WriteFailed => return error.OutOfMemory,
    };
    const slots = try a.alloc(link_mod.Server, c.thread_limit);
    var q: link_mod.Queue = .init(slots);
    const sim_mods = try engineModules(a, c) ++ try simModules(a, c);
    const top = comp.zcu.intern_pool.stringToSlice(comp.zcu.instances.items(.name)[0]);
    const wd = c.work_dir orelse ".zig-cache/vera-vpi";
    const t = @import("builtin").target;
    const out = try a.print("{s}/{s}{s}{s}", .{ wd, t.libPrefix(), top, t.dynamicLibSuffix() });
    const f: link_mod.File = .{ .kind = .so, .work_dir = wd, .name = top, .optimize = c.optimize, .modules = &sim_mods, .zig_exe = c.zig_exe, .debug_info = c.debug_info, .out_path = out };
    var built = link_mod.buildExe(f, comp.gpa, comp.io, &q, comp.device.?.text, root.written()) catch |e| {
        try comp.outputs.err.print(a, "error: {s}: building the analog library failed: {t}\n", .{ c.paths[0], e });
        comp.outputs.status = 1;
        return null;
    };
    defer built.deinit(comp.gpa);
    switch (built) {
        .ok => |p| comp.outputs.exe = try a.dupe(u8, p),
        .failed => |bundle| {
            var w: Io.Writer.Allocating = .init(a);
            try bundle.renderToWriter(.{}, &w.writer);
            try comp.outputs.err.appendSlice(a, w.written());
            comp.outputs.status = 1;
        },
    }
    return null;
}

/// Appends each `//! param` card naming one of the root's shape
/// parameters (`Zcu.shape_params`), or any card of a mixed design, that no
/// override names to the config's overrides; whether it appended one.
fn shapeCards(comp: *Compilation) Allocator.Error!bool {
    const spec = comp.bench orelse return false;
    const ip = &comp.zcu.intern_pool;
    var all: std.ArrayList(Compilation.Config.Override) = .empty;
    try all.appendSlice(comp.arena(), comp.config.overrides);
    // VAMS §7: a mixed design's digital half reads its parameters folded
    // (an A2D element's `cross`/`absdelta` arguments), so every card is a
    // compile-time value there, as the old spine's mixed runner made it.
    const mixed = if (comp.analysis) |*an| an.mixed else false;
    for (spec.bench.params) |card| {
        const shape = mixed or for (comp.zcu.shape_params.keys()) |n| {
            if (std.mem.eql(u8, ip.stringToSlice(n), card.name)) break true;
        } else false;
        if (!shape) continue;
        const given = for (all.items) |o| {
            if (std.mem.eql(u8, o.name, card.name)) break true;
        } else false;
        if (!given) try all.append(comp.arena(), .{ .name = card.name, .text = try comp.arena().print("{d}", .{card.value}), .value = card.value });
    }
    assert(all.items.len >= comp.config.overrides.len);
    if (all.items.len == comp.config.overrides.len) return false;
    comp.config.overrides = all.items;
    return true;
}

/// §9.4 what the device does with its display tasks: a testbench file's
/// `//! display record` beats the command line.
fn displayMode(comp: *const Compilation) Compilation.Config.Display {
    if (comp.bench) |spec| if (spec.harness.display_record) return .record;
    return comp.config.display;
}

/// W0850 for every display or file task a device built for `displayMode`
/// will not perform (the old `warnDroppedDisplays`); `.emit` drops none.
fn warnDropped(comp: *Compilation) !void {
    const mode = displayMode(comp);
    if (mode == .emit) return;
    const displays = comp.analysis.?.device.displays.slice();
    for (displays.items(.name), displays.items(.call)) |n, call| {
        const name = comp.zcu.intern_pool.stringToSlice(n);
        const tag = vams.SysFn.Tag.fromName(name) orelse continue;
        // §9.7.3: a device reports these through its status channel.
        if (tag == .@"$fatal" or tag == .@"$error") continue;
        // §9.4: a `.record` device's `say` records these.
        if (mode == .record and codegen_mod.zig.say.records(tag)) continue;
        const loc = instLoc(comp, call);
        switch (vams.SysFn.get(tag).family) {
            // §9.5: a file task keeps its place, and answers §9.5.1's zero descriptor.
            .file_out, .file_func => try comp.wip.add(.lower, .W0850, loc, "`{s}` — a device has no host file table, so §9.5.1's zero descriptor is the answer", .{name}),
            // else: a print, or a simulation control.
            else => if (mode == .record)
                try comp.wip.add(.lower, .W0850, loc, "`{s}` — a device's `say` records the printing tasks, not this one", .{name})
            else
                try comp.wip.add(.lower, .W0850, loc, "`{s}`", .{name}),
        }
    }
}

/// Where the user wrote what Sema lowered to Air instruction `i`.
fn instLoc(comp: *Compilation, i: Air.Inst.Index) vams.Diag.Loc {
    const s = comp.analysis.?.srcs[@backingInt(i)];
    if (s.src == .none) return .none;
    return errors.instLoc(comp.pp.output(), &comp.units.items[@backingInt(s.file)], s.src);
}

fn refuse(comp: *Compilation, status: u8, line: []const u8) !?Job {
    try comp.outputs.err.appendSlice(comp.arena(), line);
    comp.outputs.status = status;
    return null;
}

fn notBuilt(comp: *Compilation, b: Compilation.Backend, what: []const u8) !?Job {
    try frontend.notBuilt(comp, b, what);
    return null;
}

fn notBuiltFmt(comp: *Compilation, stage: []const u8, why: []const u8) !?Job {
    const what = try comp.arena().print("{s} of {s}", .{ stage, why });
    try frontend.notBuilt(comp, .digital_lowering, what);
    return null;
}

/// `--emit-zig`: the device to `-o`, else on stdout.
fn writeText(comp: *Compilation) !void {
    const text = comp.device.?.text;
    const p = comp.config.out_path orelse return comp.outputs.out.appendSlice(comp.arena(), text);
    Io.Dir.cwd().writeFile(comp.io, .{ .sub_path = p, .data = text }) catch |e| {
        try comp.outputs.err.print(comp.arena(), "error: cannot write `{s}`: {t}\n", .{ p, e });
        comp.outputs.status = 1;
    };
}

/// §9.21.1: `name` as written, then under each include directory; null
/// when none is there.
fn findData(comp: *Compilation, name: []const u8) !?[]const u8 {
    switch (try comp.read(name)) {
        .bytes => |b| return b,
        .failed => {},
    }
    for (comp.config.include_dirs) |d| switch (try comp.read(try std.fs.path.join(comp.arena(), &.{ d, name }))) {
        .bytes => |b| return b,
        .failed => {},
    };
    return null;
}

/// The old driver's checks of the analysed root: `--param` names a
/// parameter the card may set and gives a numeric one a number;
/// `--expect-module` names the root. A refusal is written on `err`.
fn checkTop(comp: *Compilation) !bool {
    const c = comp.config;
    const a = comp.arena();
    const ip = &comp.zcu.intern_pool;
    const dev = &comp.analysis.?.device;
    const top = ip.stringToSlice(comp.zcu.instances.items(.name)[0]);
    for (c.overrides) |ov| {
        const k = for (dev.params.items(.name), dev.params.items(.local), 0..) |n, local, k| {
            if (!local and std.mem.eql(u8, ip.stringToSlice(n), ov.name)) break k;
        } else {
            try comp.outputs.err.print(a, "error: --param {s}: `{s}` declares no parameter `{s}` that --param may set\n", .{ ov.name, top, ov.name });
            comp.outputs.status = 2;
            return false;
        };
        if (dev.params.items(.ty)[k] != .string and std.math.isNan(ov.value)) {
            try comp.outputs.err.print(a, "error: --param {s}={s}: `{s}` is not a number\n", .{ ov.name, ov.text, ov.text });
            comp.outputs.status = 2;
            return false;
        }
    }
    // The old spine returned before this check for a lint and for
    // `--emit-verilog`.
    if (c.target != .lint and c.target != .verilog) if (c.expect_module) |want| if (!std.mem.eql(u8, top, want)) {
        try comp.outputs.err.print(a, "error: {s}: Verilog-A module is `{s}` but `{s}` was expected — rename one of them\n", .{ c.paths[0], top, want });
        comp.outputs.status = 1;
        return false;
    };
    return true;
}
