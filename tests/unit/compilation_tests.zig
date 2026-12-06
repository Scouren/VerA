//! The spine's own tests: a source on disk through `Compilation.update`,
//! held to the stages chained by hand (the differential harnesses' way:
//! `vams` Preprocessor, Parse, AstGen, `Sema`, `Air.Float`, `codegen`),
//! and the scratch directory `--check` takes.
//! No LRM clause: each stage cites its own.
//!
//! Contents: tests only.

const std = @import("std");
const Io = std.Io;
const vams = @import("vams");
const sema = @import("sema");
const Air = @import("air");
const codegen = @import("codegen");
const Compilation = @import("vera");

const resistor =
    \\`include "disciplines.vams"
    \\module res(p, n);
    \\  inout p, n;
    \\  electrical p, n;
    \\  parameter real r = 1000.0 from (0.0:inf);
    \\  analog I(p, n) <+ V(p, n) / r;
    \\endmodule
    \\
;

// ---- private ----

/// Compiles `text` written to `name` under `tmp` with `config` (its
/// `paths` filled in, in `arena`); the caller destroys the result before
/// freeing `arena`.
fn compileText(arena: std.mem.Allocator, tmp: *std.testing.TmpDir, name: []const u8, text: []const u8, config: Compilation.Config) !*Compilation {
    const io = std.testing.io;
    try tmp.dir.writeFile(io, .{ .sub_path = name, .data = text });
    var c = config;
    c.paths = try arena.dupe([]const u8, &.{try tmp.dir.realPathFileAlloc(io, name, arena)});
    const comp = try Compilation.create(std.testing.allocator, io, c);
    errdefer comp.destroy();
    try comp.update();
    return comp;
}

fn backendRanges(a: std.mem.Allocator, ranges: []const Air.Device.Range) ![]const Air.Interval.Range {
    var out: std.ArrayList(Air.Interval.Range) = .empty;
    for (ranges) |r| {
        if (r.strings) continue;
        try out.append(a, .{ .kind = if (r.exclude) .exclude else .from, .lo = r.lo, .hi = r.hi, .lo_inclusive = r.lo_closed, .hi_inclusive = r.hi_closed });
    }
    return out.items;
}

test "--emit-zig through the spine is the stages chained by hand, byte for byte" {
    // Oracle: the same source through each merged stage called directly,
    // as tests/devices/sides.zig chains them.
    const gpa = std.testing.allocator;
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var paths: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer paths.deinit();
    const comp = try compileText(paths.allocator(), &tmp, "res.va", resistor, .{ .target = .zig });
    defer comp.destroy();
    var errors = try comp.getAllErrors();
    defer errors.deinit(gpa);
    try std.testing.expect(!errors.failed());
    const got = comp.outputs.out.items;

    var pp: vams.Preprocessor = .init(gpa, .{ .spice_primitives = true, .require_std_includes = true });
    defer pp.deinit();
    try pp.addUnit("res.va", resistor);
    // Only annex D is included, and no file of that name is beside it.
    while (try pp.run()) |_| try pp.answer(null);
    const text = try gpa.dupeSentinel(u8, pp.output().text, 0);
    defer gpa.free(text);
    var tree = try vams.Ast.parse(gpa, text, .{});
    defer tree.deinit(gpa);
    var vir = try vams.AstGen.generate(gpa, &tree, .{ .directives = pp.output().directives });
    defer vir.deinit(gpa);
    var zcu: sema.Zcu = try .init(gpa);
    defer zcu.deinit();
    _ = try zcu.addFile("res.va", vir, comp.units.items[0].builtins);
    try sema.Sema.elaborate(&zcu, .{ .roots = .first });
    var a = (try sema.Sema.analyze(&zcu)).?;
    defer a.deinit(gpa);
    var arena: std.heap.ArenaAllocator = .init(gpa);
    defer arena.deinit();
    const roots = try Air.Float.roots(arena.allocator(), &a.air, &a.device);
    const params = try arena.allocator().alloc(Air.Float.Param, a.device.params.len);
    for (params, 0..) |*p, k| p.* = .{ .ranges = try backendRanges(arena.allocator(), a.device.paramRanges(@fromBackingInt(@intCast(k)))) };
    var f = try Air.Float.analyze(gpa, a.air, &zcu.intern_pool, .{ .params = params, .roots = roots });
    defer f.deinit(gpa);
    var live = try Air.Liveness.analyze(gpa, a.air);
    defer live.deinit(gpa);
    var inv = try Air.Setup.dataInvariance(gpa, a.air, &zcu.intern_pool, &Air.call_facts.table.values);
    defer inv.deinit(gpa);
    var r = try codegen.generate(gpa, .zig, .{ .air = &a.air, .ip = &zcu.intern_pool, .device = &a.device, .liveness = &live, .setup = &inv, .verdict = &f.verdict }, .{});
    defer r.deinit(gpa);
    try std.testing.expectEqualStrings(r.ok.text, got);
    try std.testing.expect(std.mem.find(u8, got, "module res") == null);
}

test "§9.4 W0850 names each task the requested device drops, and no other" {
    // Oracle: the old compiler's table of the same name (src/Compilation.zig),
    // its sources and its counts.
    const strobe =
        \\`include "disciplines.vams"
        \\module d(p, n); inout p, n; electrical p, n;
        \\  analog begin
        \\    I(p, n) <+ V(p, n);
        \\    $strobe("v=%g", V(p, n));
        \\  end
        \\endmodule
        \\
    ;
    const monitor =
        \\`include "disciplines.vams"
        \\module d(p, n); inout p, n; electrical p, n;
        \\  analog begin
        \\    I(p, n) <+ V(p, n);
        \\    $monitor("%g", V(p));
        \\  end
        \\endmodule
        \\
    ;
    const severity =
        \\`include "disciplines.vams"
        \\module d(p, n); inout p, n; electrical p, n;
        \\  analog begin
        \\    if (V(p, n) > 1.0) $error("v=%g", V(p, n));
        \\    I(p, n) <+ V(p, n);
        \\  end
        \\endmodule
        \\
    ;
    const file =
        \\`include "disciplines.vams"
        \\module d(p, n); inout p, n; electrical p, n;
        \\  integer fd;
        \\  analog begin
        \\    fd = $fopen("vera_never_written.dat");
        \\    I(p, n) <+ V(p, n);
        \\  end
        \\endmodule
        \\
    ;
    const Row = struct { usize, []const u8, codegen.Display, []const u8 };
    const rows = [_]Row{
        .{ 1, strobe, .drop, "`$strobe`" },
        .{ 0, strobe, .drop, "records" },
        .{ 0, strobe, .record, "" },
        .{ 1, monitor, .record, "records the printing tasks" },
        .{ 0, strobe, .emit, "" },
        .{ 0, monitor, .emit, "" },
        // §9.7.3: the status channel, whatever the mode.
        .{ 0, severity, .drop, "" },
        .{ 0, severity, .record, "" },
        // §9.5.1: no file table, the zero descriptor.
        .{ 1, file, .drop, "zero descriptor" },
        .{ 1, file, .record, "zero descriptor" },
        .{ 0, file, .emit, "" },
    };
    for (rows) |r| {
        const want, const src, const mode, const needle = r;
        var tmp = std.testing.tmpDir(.{});
        defer tmp.cleanup();
        var paths: std.heap.ArenaAllocator = .init(std.testing.allocator);
        defer paths.deinit();
        const comp = try compileText(paths.allocator(), &tmp, "d.va", src, .{ .display = mode });
        defer comp.destroy();
        var errors = try comp.getAllErrors();
        defer errors.deinit(std.testing.allocator);
        try std.testing.expect(!errors.failed());
        var n: usize = 0;
        for (errors.messages()) |i| {
            const m = errors.message(i);
            if (m.tag.code != .W0850 or std.mem.find(u8, errors.string(m.msg), needle) == null) continue;
            n += 1;
            // The caret is the task's name.
            try std.testing.expectEqual('$', src[m.loc.start]);
        }
        errdefer std.debug.print("{t} `{s}`:\n{s}", .{ mode, needle, src });
        try std.testing.expectEqual(want, n);
    }
}

test "--display and --jac-f32 reach the device text" {
    // Oracle: §9.4 a `.drop` device has nothing to say; the old device's two
    // permission declarations (device/codegen/unknowns.zig).
    const src = "`include \"disciplines.vams\"\nmodule d(p); inout p; electrical p;\n  analog begin I(p) <+ V(p); $strobe(\"v=%g\", V(p)); end\nendmodule\n";
    for ([_]struct { Compilation.Config, bool, bool, bool }{
        .{ .{ .target = .zig }, true, false, false },
        .{ .{ .target = .zig, .display = .drop, .jac_f32 = true }, false, true, false },
        .{ .{ .target = .zig, .jac_f32_host = true }, true, true, true },
    }) |r| {
        const config, const say, const jac, const host = r;
        var tmp = std.testing.tmpDir(.{});
        defer tmp.cleanup();
        var paths: std.heap.ArenaAllocator = .init(std.testing.allocator);
        defer paths.deinit();
        const comp = try compileText(paths.allocator(), &tmp, "d.va", src, config);
        defer comp.destroy();
        const text = comp.outputs.out.items;
        try std.testing.expectEqual(say, std.mem.find(u8, text, "pub const say_sites") != null);
        try std.testing.expectEqual(say, std.mem.find(u8, text, "pub fn say(") != null);
        try std.testing.expectEqual(jac, std.mem.find(u8, text, "pub const jac_f32 = true;") != null);
        try std.testing.expectEqual(host, std.mem.find(u8, text, "pub const jac_f32_host = true;") != null);
    }
}

test "§3.4.2 a range bound that reads a parameter is checked over the final card (HiSIM's `from [-L:L)`)" {
    // Oracle: §3.4.2, "an error only if the value of the parameter is out of
    // range during simulation": each bound reads the card's own row (`L`),
    // never a folded default, and the row stays a test (not `true`).
    // tests/refused/run/range_bound_reads_a_parameter.va runs one.
    const src = "`include \"disciplines.vams\"\nmodule d(p); inout p; electrical p;\n" ++
        "  parameter real L = 1; parameter real x = 0 from [-L:L);\n" ++
        "  parameter real r = 1 from (0:inf) exclude 2 * L;\n" ++
        "  analog I(p) <+ V(p) * (L + x) / r;\nendmodule\n";
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var paths: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer paths.deinit();
    const comp = try compileText(paths.allocator(), &tmp, "d.va", src, .{ .target = .zig });
    defer comp.destroy();
    const text = comp.outputs.out.items;
    const at = std.mem.find(u8, text, "pub fn checkRange(model: *const Model) ?[]const u8 {").?;
    const end = at + std.mem.find(u8, text[at..], "\n}\n").?;
    const body = text[at..end];
    try std.testing.expect(std.mem.find(u8, body, "return \"x\";") != null);
    try std.testing.expect(std.mem.find(u8, body, "return \"r\";") != null);
    try std.testing.expect(std.mem.find(u8, body, "model.L") != null);
    try std.testing.expect(std.mem.find(u8, body, "true") == null);
}

test "--emit-verilog: an RC's delay is tau·ln2, and a non-finite charge is refused by node" {
    // Oracle: tests/beh_verilog/rc_charge.va's hand derivation (R = 1k,
    // c = 1p: tau = R·c = 1 ns, each edge ln2 ns), the pinned lines of
    // build/external.zig; under c = inf the charge at 0 V is NaN.
    const src = "`include \"disciplines.vams\"\nmodule rc(a, y, vdd, vss); inout a, y, vdd, vss; electrical a, y, vdd, vss;\n" ++
        "  parameter real c = 1p;\n  analog I(y, vss) <+ (V(y, vss) - V(a, vss)) / 1k + ddt(c * V(y, vss));\nendmodule\n";
    for ([_]struct { []const Compilation.Config.Override, u8, []const u8 }{
        .{ &.{}, 0, "parameter real vera_fall_y = 0.693147; // ns" },
        .{ &.{.{ .name = "c", .text = "inf", .value = std.math.inf(f64) }}, 1, "--emit-verilog: node `y`: its delay is not finite" },
    }) |r| {
        const overrides, const status, const want = r;
        var tmp = std.testing.tmpDir(.{});
        defer tmp.cleanup();
        var paths: std.heap.ArenaAllocator = .init(std.testing.allocator);
        defer paths.deinit();
        const comp = try compileText(paths.allocator(), &tmp, "rc.va", src, .{ .target = .verilog, .overrides = overrides, .verilog = .{ .digital_pins = "a,y" } });
        defer comp.destroy();
        try std.testing.expectEqual(status, comp.outputs.status);
        const text = if (status == 0) comp.outputs.out.items else comp.outputs.err.items;
        try std.testing.expect(std.mem.find(u8, text, want) != null);
    }
}

test "--emit-verilog: a transition whose td is inf is refused by node, not printed (#47)" {
    // Provenance: tests/unit/verilog_tests.zig:171 (#47). Oracle: §4.5.8 a
    // delay is a number of seconds; before #47 td = inf printed `inf` and
    // td = NaN was dropped to 0 ns by `@max`. The legal neighbour, td = 1n,
    // is the same device's 1 ns. A NaN td (no card text spells one) is
    // `sample.zig`'s `test later`.
    const src = "`include \"disciplines.vams\"\nmodule tr(a, y, vdd, vss); inout a, y, vdd, vss; electrical a, y, vdd, vss;\n" ++
        "  parameter real td = 1n;\n  analog I(y, vss) <+ V(y, vss) - transition(V(a, vss), td);\nendmodule\n";
    for ([_]struct { []const Compilation.Config.Override, u8, []const u8 }{
        .{ &.{}, 0, "parameter real vera_rise_y = 1.000000; // ns" },
        .{ &.{.{ .name = "td", .text = "inf", .value = std.math.inf(f64) }}, 1, "--emit-verilog: node `y`: its delay is not finite" },
    }) |r| {
        const overrides, const status, const want = r;
        var tmp = std.testing.tmpDir(.{});
        defer tmp.cleanup();
        var paths: std.heap.ArenaAllocator = .init(std.testing.allocator);
        defer paths.deinit();
        const comp = try compileText(paths.allocator(), &tmp, "tr.va", src, .{ .target = .verilog, .overrides = overrides, .verilog = .{ .digital_pins = "a,y" } });
        defer comp.destroy();
        const text = if (comp.outputs.status == 0) comp.outputs.out.items else comp.outputs.err.items;
        std.testing.expectEqual(status, comp.outputs.status) catch |e| {
            std.debug.print("{s}\n", .{text});
            return e;
        };
        try std.testing.expect(std.mem.find(u8, text, want) != null);
    }
}

test "§7.4.4 a testbench's `//! discipline-resolution detail` reaches Sema's option" {
    // Oracle: the old spine's rule (src/Compilation.zig `compile`): the
    // directive sets detail; without it the command line's mode stands.
    const comp = try Compilation.create(std.testing.allocator, std.testing.io, .{ .paths = &.{"x.va"} });
    defer comp.destroy();
    try std.testing.expectEqual(.basic, Compilation.disciplineResolution(comp));
    comp.bench = try codegen.exe.Spec.parse(comp.arena(), "//! discipline-resolution detail\n//! time 0\n", null);
    try std.testing.expectEqual(.detail, Compilation.disciplineResolution(comp));
}

test "an error stops the queue and is located in the file the user wrote" {
    // Oracle: the text itself: the undeclared name sits on line 3 of the
    // source, after a 1-line `include whose expansion moves every
    // preprocessed offset.
    const gpa = std.testing.allocator;
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var paths: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer paths.deinit();
    const src = "`include \"disciplines.vams\"\nmodule m(p); inout p; electrical p;\n  analog V(p) <+ nope;\nendmodule\n";
    const comp = try compileText(paths.allocator(), &tmp, "bad.va", src, .{ .target = .zig });
    defer comp.destroy();
    var errors = try comp.getAllErrors();
    defer errors.deinit(gpa);
    try std.testing.expect(errors.failed());
    try std.testing.expect(comp.stopped);
    try std.testing.expectEqual(@as(usize, 0), comp.outputs.out.items.len);
    const m = errors.message(errors.messages()[0]);
    try std.testing.expectEqual(@as(u32, 0), @backingInt(m.loc.file));
    try std.testing.expectEqualStrings("nope", src[m.loc.start..m.loc.end]);
}

test "a §4.3.2 error from the air passes is located at the operator the user wrote" {
    // Oracle: the text itself (the old driver points E0601 at the `%`):
    // Sema records where each Air instruction came from and `Air.Float`
    // reports there.
    const gpa = std.testing.allocator;
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var paths: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer paths.deinit();
    const src = "`include \"disciplines.vams\"\nmodule m(p, n); inout p, n; electrical p, n; real f;\n  analog begin f = 5.5 % 0.0; I(p, n) <+ f; end\nendmodule\n";
    const comp = try compileText(paths.allocator(), &tmp, "mod.va", src, .{ .target = .zig });
    defer comp.destroy();
    var errors = try comp.getAllErrors();
    defer errors.deinit(gpa);
    try std.testing.expect(errors.failed());
    const m = errors.message(errors.messages()[0]);
    try std.testing.expectEqual(vams.Diag.Code.E0601, m.tag.code);
    try std.testing.expect(!m.loc.isNone());
    try std.testing.expectEqualStrings("%", src[m.loc.start..m.loc.end]);
}

test "§3.2 the air passes verify Sema's Air first: a hand-built invalid body is named" {
    // Oracle: `Air.zig`'s invariant "every body ends with exactly one
    // noreturn instruction", broken by hand: a main body of one `arg`.
    // A well-formed resistor's Air passes; the bad one names `arg`'s
    // index and `body_end` (in a safety build).
    const gpa = std.testing.allocator;
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var paths: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer paths.deinit();
    const comp = try compileText(paths.allocator(), &tmp, "res.va", resistor, .{ .target = .zig });
    defer comp.destroy();
    try std.testing.expectEqual(@as(?Air.Verify.Violation, null), try Compilation.verifyAir(comp));
    var b: Air.Builder = try .init(gpa);
    defer b.deinit(gpa);
    const arg = try b.addInst(gpa, .{ .tag = .arg, .data = .{ .ty_index = .{ .ty = .real_type, .index = 0 } } });
    const an = &comp.analysis.?;
    an.air.deinit(gpa);
    an.air = try b.finish(gpa, &.{arg});
    // A release build skips the walk (`verify`'s contract).
    const want: ?Air.Verify.Violation = if (std.debug.runtime_safety) .{ .inst = arg, .rule = .body_end } else null;
    try std.testing.expectEqual(want, try Compilation.verifyAir(comp));
}

test "a .v design with no top-level module is refused, never a silent success" {
    // Oracle: IEEE 1364-2005 §12.1.1 (a top is a module no other instantiates)
    // and the fixture verilog/12_hierarchy/self_instantiation_rejected.v's
    // //! reject: the old engine's E1100 at the first token.
    const gpa = std.testing.allocator;
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var paths: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer paths.deinit();
    const src = "// a comment\nmodule m;\n  m u();\nendmodule\n";
    const comp = try compileText(paths.allocator(), &tmp, "self.v", src, .{ .target = .elab });
    defer comp.destroy();
    var errors = try comp.getAllErrors();
    defer errors.deinit(gpa);
    try std.testing.expect(errors.failed());
    const m = errors.message(errors.messages()[0]);
    try std.testing.expectEqual(vams.Diag.Code.E1100, m.tag.code);
    try std.testing.expectEqualStrings("module", src[m.loc.start..][0.."module".len]);
}

test "a stage that is not built is its coded row, with exit status 126" {
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var paths: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer paths.deinit();
    const comp = try compileText(paths.allocator(), &tmp, "inv.v", "module inv(input a, output y); assign y = ~a; endmodule\n", .{ .target = .osdi });
    defer comp.destroy();
    var errors = try comp.getAllErrors();
    defer errors.deinit(comp.gpa);
    try std.testing.expectEqual(@as(u32, 1), errors.count());
    try std.testing.expectEqual(vams.Diag.Code.E1110, errors.message(errors.messages()[0]).tag.code);
    try std.testing.expectEqual(@as(u8, 126), Compilation.exitStatus(errors));
}

test "exitStatus: 126 only when every error is a stage not built" {
    // Oracle: AA12's rule (research/plan/transition.md §4), one bundle per case.
    const gpa = std.testing.allocator;
    for ([_]struct { []const vams.Diag.Code, u8 }{
        .{ &.{.E1106}, 126 },
        .{ &.{ .E1109, .E1110 }, 126 },
        .{ &.{ .E1106, .E1100 }, 1 },
        .{ &.{.E1100}, 1 },
    }) |case| {
        var w: vams.Diag.Wip = .init(gpa);
        defer w.deinit();
        for (case[0]) |c| try w.add(.codegen, c, .none, "x", .{});
        var d = try w.toOwnedBundle();
        defer d.deinit(gpa);
        try std.testing.expectEqual(case[1], Compilation.exitStatus(d));
    }
}

test "W0650 names each unit and points at its access call" {
    // Oracle: the old driver's exact headline (old-final:tests/differential/comp.xfail, deleted,
    // e.g. spice/instance_override_beats_the_model_card.va: "unit 0 —
    // I(a,b) — compiles with @setFloatMode(.strict)") and
    // src/Sema/locate.zig's rule that a call locates at its callee's name:
    // each unit names its own `I(hi,lo)` and points at "I", never the other
    // unit's and never `.none` (research/airpasses.md T1's bug: both were
    // empty, and Diag.Wip's (code,file,start) dedupe then collapsed the two
    // warnings into one).
    const gpa = std.testing.allocator;
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var paths: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer paths.deinit();
    const src =
        \\`include "disciplines.vams"
        \\module m(p, n, a, b);
        \\  inout p, n, a, b;
        \\  electrical p, n, a, b;
        \\  parameter real r = 1.0;
        \\  analog begin
        \\    I(p, n) <+ V(p, n) / r;
        \\    I(a, b) <+ V(a, b) / r;
        \\  end
        \\endmodule
        \\
    ;
    const comp = try compileText(paths.allocator(), &tmp, "m.va", src, .{ .target = .zig });
    defer comp.destroy();
    var errors = try comp.getAllErrors();
    defer errors.deinit(gpa);

    var w0650: [2]vams.Diag.MessageIndex = undefined;
    var n: usize = 0;
    for (errors.messages()) |i| {
        if (errors.message(i).tag.code != .W0650) continue;
        if (n < w0650.len) w0650[n] = i;
        n += 1;
    }
    try std.testing.expectEqual(@as(usize, 2), n);

    const want = [_][]const u8{ "I(p,n)", "I(a,b)" };
    for (w0650, want) |i, headline| {
        const m = errors.message(i);
        try std.testing.expect(std.mem.indexOf(u8, errors.string(m.msg), headline) != null);
        try std.testing.expect(!m.loc.isNone());
        try std.testing.expectEqualStrings("I", src[m.loc.start..m.loc.end]);
        const lbls = errors.labels(i);
        // Old (`message.valueSpan`) always resolves a real span for a
        // computed culprit (never the no-location `.point` fallback): a
        // `<+` statement's resist/react sum must have its own source, not
        // `.none` (research/airpasses.md T1's `contrib.zig` bug, caught
        // only by the old differential gate, not by the text check below, since naming
        // does not need a location: `s.expr_src` was never scoped for
        // `contribute()`, so every sum it built inherited a stale, usually
        // `.none`, source).
        try std.testing.expect(lbls.len != 0);
        const body = if (m.point != .none) errors.string(m.point) else errors.string(lbls[0].text);
        try std.testing.expect(std.mem.indexOf(u8, body, "an expression of parameter `r`") != null);
    }
    try std.testing.expect(errors.message(w0650[0]).loc.start != errors.message(w0650[1]).loc.start);
}

test "W0650's probe culprit names the node, through probe_names" {
    // Oracle: Who.format's `.probe` arm ("a probe of node `{s}`") reading
    // `Float.Input.probe_names`, which `airPassesJob` fills from
    // `Air.Device.nodeName`; `--unknown-bound=inf` forces the probe past
    // `Float.default_unknown_bound` so a bare probe (no parameter in the
    // expression to blame instead) is the one unbounded leaf. `V(p)`
    // (ground-relative, one argument) gives one probe; `V(p, n)` lowers to
    // `fsub(probe(p), probe(n))` and `unboundedLeaf`'s stack pops the rhs
    // first, so a two-terminal probe would name `n`, not `p`.
    const gpa = std.testing.allocator;
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var paths: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer paths.deinit();
    const src =
        \\`include "disciplines.vams"
        \\module m(p, n);
        \\  inout p, n;
        \\  electrical p, n;
        \\  analog I(p, n) <+ V(p);
        \\endmodule
        \\
    ;
    const comp = try compileText(paths.allocator(), &tmp, "m.va", src, .{ .target = .zig, .unknown_bound = std.math.inf(f64) });
    defer comp.destroy();
    var errors = try comp.getAllErrors();
    defer errors.deinit(gpa);

    var found: ?vams.Diag.MessageIndex = null;
    var n: usize = 0;
    for (errors.messages()) |i| {
        if (errors.message(i).tag.code != .W0650) continue;
        found = i;
        n += 1;
    }
    try std.testing.expectEqual(@as(usize, 1), n);
    const m = errors.message(found.?);
    try std.testing.expect(std.mem.indexOf(u8, errors.string(m.msg), "I(p,n)") != null);

    const lbls = errors.labels(found.?);
    // Same regression as above: a real label, never the `.point` fallback.
    try std.testing.expect(lbls.len != 0);
    const body = if (m.point != .none) errors.string(m.point) else errors.string(lbls[0].text);
    try std.testing.expect(std.mem.indexOf(u8, body, "a probe of node `p`") != null);
}

test "W0650's culprit inside an idt names its parameter, not a computed expression" {
    // Oracle: old vera on spice/primitive_capacitor.va (old-final:tests/differential/comp.xfail, rw-zero):
    // `an expression of parameter `x1.c` is not provably finite`. `idt`'s
    // held/initial choice lowers to a `select`; the culprit walk once stopped
    // there and named "a computed expression".
    const gpa = std.testing.allocator;
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var paths: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer paths.deinit();
    const src =
        \\`include "disciplines.vams"
        \\module m(p, n);
        \\  inout p, n;
        \\  electrical p, n;
        \\  parameter real c = 1.0 from (0:inf);
        \\  analog V(p, n) <+ idt(I(p, n) / c, 0.0);
        \\endmodule
        \\
    ;
    const comp = try compileText(paths.allocator(), &tmp, "m.va", src, .{ .target = .zig });
    defer comp.destroy();
    var errors = try comp.getAllErrors();
    defer errors.deinit(gpa);

    var found: ?vams.Diag.MessageIndex = null;
    for (errors.messages()) |i| {
        if (errors.message(i).tag.code == .W0650) found = i;
    }
    const m = errors.message(found orelse return error.TestExpectedW0650);
    const lbls = errors.labels(found.?);
    const body = if (m.point != .none) errors.string(m.point) else errors.string(lbls[0].text);
    try std.testing.expect(std.mem.indexOf(u8, body, "an expression of parameter `c`") != null);
}

/// The W0650 of `body` in a two-terminal module with `decls`: its label (or
/// point) text and the source line its label stands on.
fn w0650Of(arena: std.mem.Allocator, decls: []const u8, body: []const u8) !struct { text: []const u8, line: []const u8 } {
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    const src = try std.fmt.allocPrint(arena, "`include \"disciplines.vams\"\nmodule m(p, n); inout p, n; electrical p, n;\n{s}\n  analog begin\n{s}\n  end\nendmodule\n", .{ decls, body });
    const comp = try compileText(arena, &tmp, "m.va", src, .{ .target = .zig });
    defer comp.destroy();
    var errors = try comp.getAllErrors();
    defer errors.deinit(std.testing.allocator);
    const i = for (errors.messages()) |i| {
        if (errors.message(i).tag.code == .W0650) break i;
    } else return error.TestExpectedW0650;
    const m = errors.message(i);
    const lbls = errors.labels(i);
    const text = try arena.dupe(u8, if (m.point != .none) errors.string(m.point) else errors.string(lbls[0].text));
    if (lbls.len == 0) return .{ .text = text, .line = "" };
    const at = lbls[0].loc.start;
    const from = if (std.mem.lastIndexOfScalar(u8, src[0..at], '\n')) |k| k + 1 else 0;
    const to = std.mem.indexOfScalarPos(u8, src, at, '\n') orelse src.len;
    return .{ .text = text, .line = src[from..to] };
}

test "W0650: a string compare costs a unit no fast rating" {
    // Oracle: §3.3 a string is never inf or NaN, and a comparison is 0 or 1,
    // so `V(p, n) * ((s == w) + 1)` is finite wherever `V(p, n)` is, which
    // the old driver proves (harvest of old-final:src/codegen/device/cg_display.zig:830:
    // old silent, new W0650 "a computed expression is not provably finite").
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    for ([_][]const u8{
        "    s = \"a\"; w = \"b\";\n    I(p, n) <+ V(p, n) * ((s == w) + 1);",
        "    $sformat(s, \"%d\", 1); $sformat(w, \"%d\", 2);\n    I(p, n) <+ V(p, n) * ((s < w) ? 2.0 : 1.0);",
    }) |body| {
        const src = try std.fmt.allocPrint(arena.allocator(), "`include \"disciplines.vams\"\nmodule m(p, n); inout p, n; electrical p, n;\n  string s, w;\n  analog begin\n{s}\n  end\nendmodule\n", .{body});
        const comp = try compileText(arena.allocator(), &tmp, "m.va", src, .{ .target = .zig });
        defer comp.destroy();
        var errors = try comp.getAllErrors();
        defer errors.deinit(std.testing.allocator);
        for (errors.messages()) |i| try std.testing.expect(errors.message(i).tag.code != .W0650);
    }
}

test "W0650: a scan or plusargs item into an integer costs a unit no fast rating; into a real it still warns" {
    // Oracle: §3.2 an integer is never inf or NaN, and §9.5.4.2's item into
    // an integer destination is the integer item (C's truncation, the
    // kernels' saturating `zScanNulI`), so `V(p, n) + code + value` is finite
    // wherever `V(p, n)` is; test-float finds no witness for the W0650 on
    // ch09_system_tasks/sscanf.va (and fscanf, value_plusargs, ...). A real
    // destination's item may be inf ("1e999"), and exp(100 V) beside an
    // integer item is unbounded: both still warn.
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    for ([_]struct { body: []const u8, warns: bool }{
        .{ .body = "    code = $sscanf(\"42\", \"%d\", value);\n    I(p, n) <+ V(p, n) + code + value;", .warns = false },
        .{ .body = "    code = $value$plusargs(\"gain=%d\", value);\n    I(p, n) <+ V(p, n) + code + value;", .warns = false },
        .{ .body = "    code = $sscanf(\"1e999\", \"%f\", x);\n    I(p, n) <+ V(p, n) * x;", .warns = true },
        .{ .body = "    code = $sscanf(\"42\", \"%d\", value);\n    I(p, n) <+ value + exp(100.0 * V(p, n));", .warns = true },
    }) |c| {
        const src = try std.fmt.allocPrint(arena.allocator(), "`include \"disciplines.vams\"\nmodule m(p, n); inout p, n; electrical p, n;\n  integer code, value; real x;\n  analog begin\n{s}\n  end\nendmodule\n", .{c.body});
        const comp = try compileText(arena.allocator(), &tmp, "m.va", src, .{ .target = .zig });
        defer comp.destroy();
        var errors = try comp.getAllErrors();
        defer errors.deinit(std.testing.allocator);
        var warned = false;
        for (errors.messages()) |i| warned = warned or errors.message(i).tag.code == .W0650;
        try std.testing.expectEqual(c.warns, warned);
    }
}

test "W0650 names the parameter behind a variable" {
    // Oracle: the old `old-final:src/prove/message.zig` `unboundedLeaf` walks SSA, so a
    // variable is its value: `an expression of parameter `r``
    // (annex_a_syntax/expressions.va, old-final:tests/differential/comp.xfail, Z2).
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    const w = try w0650Of(arena.allocator(), "parameter real r = 1.0; real v;", "    v = V(p, n) / r;\n    I(p, n) <+ v;");
    try std.testing.expect(std.mem.indexOf(u8, w.text, "an expression of parameter `r`") != null);
    // Two writes under a branch are the old IR's phi: the search stops.
    const phi = try w0650Of(arena.allocator(), "parameter real r = 1.0; real v;", "    if (V(p, n) > 0.0) v = V(p, n) / r; else v = 1.0 / r;\n    I(p, n) <+ v;");
    try std.testing.expect(std.mem.indexOf(u8, phi.text, "a computed expression") != null);
}

test "W0650 points at the contribution, not at the condition around it" {
    // Oracle: the old `old-final:src/prove/verdict.zig` `firstNotFinite` pops the
    // unit's own value first (spice/primitive_ipulse.va: old labels the `<+`).
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    // `tanh` is bounded, so the unit's value is finite and the culprit is a
    // member: its operand `V(p, n) / r2` is popped before the condition.
    const w = try w0650Of(arena.allocator(), "parameter real r = 1.0; parameter real r2 = 1.0;", "    if (V(p, n) / r > 0.0)\n      I(p, n) <+ tanh(V(p, n) / r2);");
    try std.testing.expect(std.mem.indexOf(u8, w.line, "<+") != null);
}

test "C2 a vera_timepoint statement reading the iterate is E0531 at the statement" {
    // Oracle: the old `prepare.reportTimepoints` (E0531, label "this value
    // can change between iterations"); reject_vera_timepoint_reads_iterate.va
    // and its legal neighbour vera_timepoint_cache.va (a value of the
    // timepoint, `$abstime` and a timer's counter, is no iterate).
    const gpa = std.testing.allocator;
    const cases = [_]struct { body: []const u8, rejected: bool }{
        .{ .body = "    if (V(p) > 0.0) y = 1.0; else y = 2.0;\n    (* vera_timepoint *) w = y * 2.0;", .rejected = true },
        .{ .body = "    (* vera_timepoint *) begin w = 10.0 * k + $abstime; y = 2.0 * w; end\n    @(timer(0, 1.0)) k = k + 1;", .rejected = false },
    };
    for (cases) |c| {
        var tmp = std.testing.tmpDir(.{});
        defer tmp.cleanup();
        var paths: std.heap.ArenaAllocator = .init(gpa);
        defer paths.deinit();
        const src = try std.fmt.allocPrint(paths.allocator(), "`include \"disciplines.vams\"\nmodule m(p, n); inout p, n; electrical p, n; real w, y; integer k;\n  analog begin\n{s}\n    I(p, n) <+ V(p, n) / 1k + 1u * w;\n  end\nendmodule\n", .{c.body});
        const comp = try compileText(paths.allocator(), &tmp, "m.va", src, .{ .target = .zig });
        defer comp.destroy();
        var errors = try comp.getAllErrors();
        defer errors.deinit(gpa);
        var n: u32 = 0;
        for (errors.messages()) |i| {
            const m = errors.message(i);
            if (m.tag.code != .E0531) continue;
            n += 1;
            try std.testing.expect(!m.loc.isNone());
            try std.testing.expectEqual(@as(usize, 1), errors.labels(i).len);
        }
        try std.testing.expectEqual(@as(u32, @intFromBool(c.rejected)), n);
    }
}

test "T3 E0514 under a run-time condition carries the old help line" {
    // Oracle: the old `old-final:src/analog` builder's `b.help` on E0514
    // (operator_in_conditional.va's line: `= help: hoist `transition(...)`
    // onto the spine and make only its USE conditional`).
    const gpa = std.testing.allocator;
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var paths: std.heap.ArenaAllocator = .init(gpa);
    defer paths.deinit();
    const src =
        \\`include "disciplines.vams"
        \\module m(p, n); inout p, n; electrical p, n; real x;
        \\  analog begin
        \\    if (V(p, n) > 0.0) x = transition(V(p, n), 0, 1n);
        \\    I(p, n) <+ x;
        \\  end
        \\endmodule
        \\
    ;
    const comp = try compileText(paths.allocator(), &tmp, "m.va", src, .{ .target = .lint });
    defer comp.destroy();
    var errors = try comp.getAllErrors();
    defer errors.deinit(gpa);
    const i = for (errors.messages()) |i| {
        if (errors.message(i).tag.code == .E0514) break i;
    } else return error.TestExpectedE0514;
    const found = for (errors.notes(i)) |n| {
        if (n.kind == .help and std.mem.eql(u8, errors.string(n.text), "hoist `transition(...)` onto the spine and make only its USE conditional")) break true;
    } else false;
    try std.testing.expect(found);
}

test "§3.4.1 a default that reads `$simparam(\"dt\")` is W1050 and a 0 field, never an uncoded refusal (#51)" {
    // Provenance: tests/unit/codegen_tests.zig:3015 (#51), whose `hot` the
    // new codegen refused with no code. Oracle: the old backend's W1050 (one,
    // at `hot`; `shr` reads `shrink`, which VerA knows), and §3.4.1: the
    // default is no constant expression, so the field is 0 for the host.
    const gpa = std.testing.allocator;
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var paths: std.heap.ArenaAllocator = .init(gpa);
    defer paths.deinit();
    const src = "`include \"disciplines.vams\"\nmodule pd(p, n); inout p, n; electrical p, n;\n  parameter real base = 3.0;\n  parameter real warm = 2.0 * base;\n" ++
        "  parameter real hot = $simparam(\"dt\");\n  parameter real shr = $simparam(\"shrink\", 1e-12);\n  analog I(p, n) <+ V(p, n) * (warm + hot + shr);\nendmodule\n";
    const comp = try compileText(paths.allocator(), &tmp, "pd.va", src, .{ .target = .zig });
    defer comp.destroy();
    var errors = try comp.getAllErrors();
    defer errors.deinit(gpa);
    try std.testing.expect(!errors.failed());
    var hits: u32 = 0;
    for (errors.messages()) |i| hits += @intFromBool(errors.message(i).tag.code == .W1050);
    try std.testing.expectEqual(@as(u32, 1), hits);
    try std.testing.expect(std.mem.find(u8, comp.outputs.out.items, "    hot: f64 = 0") != null);
}

test "§2.6.1 E0130 quotes a based literal as written, underscores and all (TX1 row 20)" {
    // Oracle: the old analog backend's words for
    // ch02_lexical/unknown_decimal_backend_boundary.va, `80'sd?__` as the
    // source spells it; Vir keeps the digits normalised (`?`), so the
    // driver quotes the token at the report's location.
    const gpa = std.testing.allocator;
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var paths: std.heap.ArenaAllocator = .init(gpa);
    defer paths.deinit();
    const comp = try compileText(paths.allocator(), &tmp, "u.va", "module u; integer value; analog value = 80'sd?__; endmodule\n", .{ .target = .zig });
    defer comp.destroy();
    var errors = try comp.getAllErrors();
    defer errors.deinit(gpa);
    const m = errors.message(errors.messages()[0]);
    try std.testing.expectEqual(vams.Diag.Code.E0130, m.tag.code);
    try std.testing.expectEqualStrings("`80'sd?__`: the analog backend cannot execute this 80-bit four-state literal", errors.string(m.msg));
}

test "a call's modelled range lets its root rate .optimized" {
    // Oracle: old `callAbstract` (old-final:src/prove/transfer.zig:75-115): `analysis`
    // is in [0,1] and an integer-typed call is finite, so both roots stay
    // `.optimized` there. Without the callee facts table both are unknown.
    const gpa = std.testing.allocator;
    const bodies = [_][]const u8{ "V(p, n) * analysis(\"dc\")", "V(p, n) + $fopen(\"x\")" };
    for (bodies) |body| {
        var tmp = std.testing.tmpDir(.{});
        defer tmp.cleanup();
        var paths: std.heap.ArenaAllocator = .init(gpa);
        defer paths.deinit();
        const src = try std.fmt.allocPrint(paths.allocator(), "`include \"disciplines.vams\"\nmodule m(p, n); inout p, n; electrical p, n;\n  analog I(p, n) <+ {s};\nendmodule\n", .{body});
        const comp = try compileText(paths.allocator(), &tmp, "m.va", src, .{ .target = .zig });
        defer comp.destroy();
        const modes = comp.float.?.verdict.modes;
        try std.testing.expectEqual(@as(usize, 1), modes.len);
        try std.testing.expectEqual(Air.Float.Mode.optimized, modes[0]);
    }
}

test "§4.5.13 limexp of a probe overflows as exp does, past ln(DBL_MAX) (#52)" {
    // Provenance: tests/unit/proof_tests.zig:779 (#52). Oracle: §4.5.13
    // limexp is "not distinguishable from exp()" (VD-121), so the two rate
    // alike at every bound (a metamorphic pair). With probes in [-1000, 1000]
    // V(p,n) reaches 2000 > ln(DBL_MAX) ~ 709.78, so exp is +inf and the unit
    // is `.strict`; the pre-#52 rule called limexp finite whenever its
    // argument was.
    const gpa = std.testing.allocator;
    for ([_]struct { ?f64, ?Air.Float.Mode }{ .{ null, null }, .{ 1000, .strict } }) |r| {
        const bound, const want = r;
        var modes: [2]Air.Float.Mode = undefined;
        for ([_][]const u8{ "exp", "limexp" }, &modes) |f, *mode| {
            var tmp = std.testing.tmpDir(.{});
            defer tmp.cleanup();
            var paths: std.heap.ArenaAllocator = .init(gpa);
            defer paths.deinit();
            const src = try std.fmt.allocPrint(paths.allocator(), "`include \"disciplines.vams\"\nmodule m(p, n); inout p, n; electrical p, n;\n  analog I(p, n) <+ {s}(V(p, n));\nendmodule\n", .{f});
            const comp = try compileText(paths.allocator(), &tmp, "m.va", src, .{ .target = .zig, .unknown_bound = bound });
            defer comp.destroy();
            const ms = comp.float.?.verdict.modes;
            try std.testing.expectEqual(@as(usize, 1), ms.len);
            mode.* = ms[0];
        }
        try std.testing.expectEqual(modes[0], modes[1]);
        if (want) |w| try std.testing.expectEqual(w, modes[1]);
    }
}

test "§3.2.1 an integer parameter's `from [0:inf]` is no W0651: its type holds no infinity; a real's is" {
    // Provenance: P7 harvest, tests/unit/proof_tests.zig:407 (the old
    // prover's "a `from [0:inf]` integer range is clamped finite by its
    // type"), where the new side warned. Oracle: §3.2.1 an integer is 32
    // bits, so the closed bound admits no value the open one does not.
    const gpa = std.testing.allocator;
    for ([_]struct { []const u8, u32 }{ .{ "integer", 0 }, .{ "real", 1 } }) |r| {
        const ty, const want = r;
        var tmp = std.testing.tmpDir(.{});
        defer tmp.cleanup();
        var paths: std.heap.ArenaAllocator = .init(gpa);
        defer paths.deinit();
        const src = try std.fmt.allocPrint(paths.allocator(), "`include \"disciplines.vams\"\nmodule j(p, n); inout p, n; electrical p, n;\n  parameter {s} m = 1 from [0:inf];\n  analog I(p, n) <+ m * V(p, n);\nendmodule\n", .{ty});
        const comp = try compileText(paths.allocator(), &tmp, "j.va", src, .{ .target = .zig });
        defer comp.destroy();
        var errors = try comp.getAllErrors();
        defer errors.deinit(gpa);
        var n: u32 = 0;
        for (errors.messages()) |i| n += @intFromBool(errors.message(i).tag.code == .W0651);
        try std.testing.expectEqual(want, n);
    }
}

test "every --check scratch directory is its own, under -o's directory" {
    // Oracle: old-final:lib/TODO.md §12 (ESPice's race): two invocations never share
    // a scratch path, and it is never a fixed name.
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var paths: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer paths.deinit();
    const comp = try compileText(paths.allocator(), &tmp, "res.va", resistor, .{ .target = .lint });
    defer comp.destroy();
    const base = try tmp.dir.realPathFileAlloc(std.testing.io, ".", paths.allocator());
    const out = try std.fs.path.join(paths.allocator(), &.{ base, "out" });
    comp.config.out_path = try std.fs.path.join(paths.allocator(), &.{ out, "dev.zig" });
    const a = try Compilation.scratchDir(comp);
    const b = try Compilation.scratchDir(comp);
    try std.testing.expect(!std.mem.eql(u8, a, b));
    try std.testing.expectEqualStrings(out, std.fs.path.dirname(a).?);
    try std.testing.expectEqualStrings(out, std.fs.path.dirname(b).?);
    try Io.Dir.cwd().access(std.testing.io, a, .{});
}

test "§3.6.1/§3.13 the per-file nature rules are judged through the driver, annex D's only when included" {
    // Oracle: the fixtures va/ch03_data_types duplicate_nature_name,
    // duplicate_access_name, nature_discipline_namespace_collision and the
    // VD-096 pair annex_d_access_v_{included_rejected,without_include}
    // (each `//! reject-only` code, or none); the old driver refuses each.
    const gpa = std.testing.allocator;
    const nat = "nature a; units=\"V\"; access=Xa; abstol=1u; endnature\n";
    const cases = [_]struct { src: []const u8, code: ?vams.Diag.Code }{
        .{ .src = nat ++ nat ++ "module m; endmodule\n", .code = .E0342 },
        .{ .src = nat ++ "nature b; units=\"A\"; access=Xa; abstol=1p; endnature\nmodule m; endmodule\n", .code = .E0335 },
        .{ .src = nat ++ "discipline a; domain continuous; enddiscipline\nmodule m; endmodule\n", .code = .E0336 },
        .{ .src = "`include \"disciplines.vams\"\nnature v2; units=\"V\"; access=V; abstol=1m; endnature\nmodule m; endmodule\n", .code = .E0335 },
        .{ .src = "nature v2; units=\"V\"; access=V; abstol=1m; endnature\nmodule m; endmodule\n", .code = null },
        .{ .src = resistor, .code = null },
    };
    for (cases) |c| {
        var tmp = std.testing.tmpDir(.{});
        defer tmp.cleanup();
        var paths: std.heap.ArenaAllocator = .init(gpa);
        defer paths.deinit();
        const comp = try compileText(paths.allocator(), &tmp, "n.va", c.src, .{ .target = .lint });
        defer comp.destroy();
        var errors = try comp.getAllErrors();
        defer errors.deinit(gpa);
        const want = c.code orelse {
            try std.testing.expect(!errors.failed());
            continue;
        };
        try std.testing.expect(errors.failed());
        try std.testing.expectEqual(want, errors.message(errors.messages()[0]).tag.code);
    }
}

test "§9.4/§9.7.3 a recorded task and a status site carry the file and line they are written on" {
    // Oracle: the old device's `say_sites`/`status_sites` (say_host.zig's
    // `say_sites[0].line == 19`, status_host.zig's `status_ops.va:23`): the
    // path the driver was given and the 1-based line of the call.
    const src = "`include \"disciplines.vams\"\nmodule d(p); inout p; electrical p;\n  analog begin\n    I(p) <+ V(p);\n    $strobe(\"v=%g\", V(p));\n    if (V(p) > 1.0) $error(\"e\");\n  end\nendmodule\n";
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var paths: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer paths.deinit();
    const comp = try compileText(paths.allocator(), &tmp, "d.va", src, .{ .target = .zig });
    defer comp.destroy();
    const text = comp.outputs.out.items;
    const say = std.mem.find(u8, text, ".fmt = \"v=%g\\n\", .file = \"") orelse return error.NoSaySite;
    try std.testing.expect(std.mem.startsWith(u8, text[say..][std.mem.findScalar(u8, text[say..], ',').? + 2 ..], ".file = \""));
    try std.testing.expect(std.mem.find(u8, text[say..], "d.va\", .line = 5,") != null);
    try std.testing.expect(std.mem.find(u8, text, "d.va\", .line = 6 }") != null);
}

/// Lints `body` (after the disciplines include) and expects a report of
/// `code` whose primary span is the text `at`, written once in `body`, and,
/// for a non-empty `label`, a second span on the text `label_at` with that
/// text.
fn expectSpan(comptime body: []const u8, code: @import("vams").Diag.Code, at: []const u8, label_at: []const u8, label: []const u8) !void {
    const gpa = std.testing.allocator;
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var paths: std.heap.ArenaAllocator = .init(gpa);
    defer paths.deinit();
    const src = "`include \"disciplines.vams\"\n" ++ body;
    const comp = try compileText(paths.allocator(), &tmp, "m.va", src, .{ .target = .lint });
    defer comp.destroy();
    var errors = try comp.getAllErrors();
    defer errors.deinit(gpa);
    const i = for (errors.messages()) |i| {
        if (errors.message(i).tag.code == code) break i;
    } else return error.TestExpectedCode;
    const loc = errors.message(i).loc;
    try std.testing.expectEqualStrings(at, src[loc.start..loc.end]);
    const labels = errors.labels(i);
    if (label.len == 0) return std.testing.expectEqual(@as(usize, 0), labels.len);
    try std.testing.expectEqual(@as(usize, 1), labels.len);
    try std.testing.expectEqualStrings(label_at, src[labels[0].loc.start..labels[0].loc.end]);
    try std.testing.expectEqualStrings(label, errors.string(labels[0].text));
}

test "TX2 each report sits where the old driver put it" {
    // Oracle: the old driver's `-->` lines on the fixtures of
    // research/plan/rest.md TX2 (old-final:tests/differential/comp.xfail's old column), by row.
    // b genvar_assigned_outside_loop: the target, not the `=`.
    try expectSpan(
        \\module m(p); inout p; electrical p; genvar index;
        \\  analog begin index = 3; I(p) <+ V(p); end
        \\endmodule
    , .E0313, "index", "", "");
    // d replication_negative_count_rejected: the count, not the `{`.
    try expectSpan(
        \\module m(p); inout p; electrical p; integer k;
        \\  analog begin k = {-1{4'd3}}; I(p) <+ V(p) * k; end
        \\endmodule
    , .E0327, "-", "", "");
    // g reject_absdelay_vera_interp_value: the attribute's name.
    try expectSpan(
        \\module m(p, n); inout p, n; electrical p, n; real y;
        \\  analog begin y = absdelay (* vera_interp = 3 *) (V(p, n), 1n); I(p, n) <+ y; end
        \\endmodule
    , .E0524, "vera_interp", "", "");
    // h case_duplicate_default_invalid: the `case`.
    try expectSpan(
        \\module m(p); inout p; electrical p; integer s; real x;
        \\  analog begin s = 1; case (s) 0: x = 1.0; default: x = 2.0; default: x = 3.0; endcase I(p) <+ x; end
        \\endmodule
    , .E0427, "case", "", "");
    // i event_on_a_system_function_rejected: the event expression.
    try expectSpan(
        \\module m(p); inout p; electrical p; real x;
        \\  analog begin @($abstime) x = 1.0; I(p) <+ x; end
        \\endmodule
    , .E0706, "$abstime", "", "");
    // k oomr_variable_read_rejected: the path's first name.
    try expectSpan(
        \\module m(p); inout p; electrical p; kid device(p);
        \\  analog I(p) <+ device.local_value;
        \\endmodule
        \\module kid(q); inout q; electrical q; real local_value;
        \\  analog begin local_value = 1.0; I(q) <+ local_value; end
        \\endmodule
    , .E0910, "device", "", "");
    // q event_bounds_absdelta_negative_delta_rejected: the argument.
    try expectSpan(
        \\module m(p); inout p; electrical p; reg sampled;
        \\  always @(absdelta(V(p), -0.25, 1p, 1m, 1)) sampled = 1;
        \\  analog I(p) <+ 0.0;
        \\endmodule
    , .E0517, "-", "", "");
    // r initial_value_does_not_fold_rejected: the target.
    try expectSpan(
        \\module m(p); inout p; electrical p; integer d;
        \\  initial d = 1 / 0;
        \\  analog I(p) <+ V(p);
        \\endmodule
    , .E0433, "d", "", "");
}

test "TX2 step 0: a failure carries a label, a digital function's declaration" {
    // Oracle: digital_function_from_analog_unsupported's old report (row o):
    // the call, and `digital_scale` is declared here, without `analog`.
    try expectSpan(
        \\module m(p); inout p; electrical p;
        \\  function real digital_scale; input real value; digital_scale = 2.0 * value; endfunction
        \\  analog I(p) <+ digital_scale(V(p));
        \\endmodule
    , .E0436, "digital_scale", "function", "`digital_scale` is declared here, without `analog`");
}

test "getAllErrors reads the same diagnostics every time it is called" {
    // Oracle: the call's own first answer. test-float's label check reads
    // the bundle once per unit, and a second call had lost the air
    // passes' W0650s (`comp.wip` was drained), so units 1 and 2 of
    // charge_sites_two_on_one_pin "printed no W0650" in process while
    // `vera --lint` printed all three.
    const gpa = std.testing.allocator;
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var paths: std.heap.ArenaAllocator = .init(gpa);
    defer paths.deinit();
    const src =
        \\`include "disciplines.vams"
        \\module m(g, s, d); inout g, s, d; electrical g, s, d;
        \\  parameter real cgs = 1p; parameter real cgd = 1p;
        \\  analog begin
        \\    I(g, s) <+ ddt(cgs * V(g, s));
        \\    I(g, d) <+ ddt(cgd * V(g, d));
        \\  end
        \\endmodule
        \\
    ;
    const comp = try compileText(paths.allocator(), &tmp, "m.va", src, .{ .target = .lint });
    defer comp.destroy();
    var counts: [2]usize = .{ 0, 0 };
    for (&counts) |*n| {
        var errors = try comp.getAllErrors();
        defer errors.deinit(gpa);
        for (errors.messages()) |i| n.* += @intFromBool(errors.message(i).tag.code == .W0650);
    }
    try std.testing.expectEqual(@as(usize, 2), counts[0]);
    try std.testing.expectEqual(counts[0], counts[1]);
}

test "W0650 reports one contribution two instances share once, as the old driver did" {
    // Oracle: the old driver on ch06_hierarchy/paramset_outer_defparam_shape.va
    // (the old differential gate): four instances of one leaf rate four `.strict` units at
    // one `<+` of the source, and it keys W0650 on that preprocessed span,
    // so it warns the first unit only ("1 warning(s) emitted").
    const gpa = std.testing.allocator;
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var paths: std.heap.ArenaAllocator = .init(gpa);
    defer paths.deinit();
    const src =
        \\`include "disciplines.vams"
        \\module top(p, q); inout p, q; electrical p, q;
        \\  leaf a(p);
        \\  leaf b(q);
        \\endmodule
        \\module leaf(p); inout p; electrical p; parameter real gain = 1.0;
        \\  analog I(p) <+ gain * V(p);
        \\endmodule
        \\
    ;
    const comp = try compileText(paths.allocator(), &tmp, "m.va", src, .{ .target = .lint });
    defer comp.destroy();
    var n_strict: usize = 0;
    for (comp.float.?.verdict.modes) |m| n_strict += @intFromBool(m == .strict);
    try std.testing.expectEqual(@as(usize, 2), n_strict);
    var errors = try comp.getAllErrors();
    defer errors.deinit(gpa);
    var n: usize = 0;
    for (errors.messages()) |i| n += @intFromBool(errors.message(i).tag.code == .W0650);
    try std.testing.expectEqual(@as(usize, 1), n);
}

test "W0650 reports two units a macro expansion locates at one place, as the old driver did" {
    // Oracle: the old driver on exhaustive/ddt_charge.va, whose `CHECK`
    // expands `ddt(c * V(p, n))` twice at one invocation: it warns units 0
    // and 1 there; the bundle's dedupe (same code, file and start) kept
    // only unit 0 while the prover rated both `.strict`.
    const gpa = std.testing.allocator;
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var paths: std.heap.ArenaAllocator = .init(gpa);
    defer paths.deinit();
    const src =
        \\`include "disciplines.vams"
        \\`define TWICE(e) x = (e) + (e)
        \\module m(p, n); inout p, n; electrical p, n; parameter real c = 1p; real x;
        \\  analog begin
        \\    `TWICE(ddt(c * V(p, n)));
        \\    I(p, n) <+ x;
        \\  end
        \\endmodule
        \\
    ;
    const comp = try compileText(paths.allocator(), &tmp, "m.va", src, .{ .target = .lint });
    defer comp.destroy();
    const strict = for (comp.float.?.verdict.modes) |m| {
        if (m == .strict) break true;
    } else false;
    try std.testing.expect(strict);
    var n_strict: usize = 0;
    for (comp.float.?.verdict.modes) |m| n_strict += @intFromBool(m == .strict);
    var errors = try comp.getAllErrors();
    defer errors.deinit(gpa);
    var n: usize = 0;
    for (errors.messages()) |i| n += @intFromBool(errors.message(i).tag.code == .W0650);
    try std.testing.expect(n_strict >= 2);
    try std.testing.expectEqual(n_strict, n);
}

test "TX3 d: a refusal in each of two expansions of one macro argument is two reports at one place, as the old driver gave" {
    // Oracle: the old driver on unnamed_generate_instance_reference_rejected.va,
    // whose `CHECKX` expands `genblk1.u1.gain` twice at one invocation: two
    // E0998 at `43:5` (the old bag keyed on the preprocessed start); the
    // bundle's dedupe (same code, file and start) kept one.
    const gpa = std.testing.allocator;
    var tmp = std.testing.tmpDir(.{});
    defer tmp.cleanup();
    var paths: std.heap.ArenaAllocator = .init(gpa);
    defer paths.deinit();
    const src =
        \\`include "disciplines.vams"
        \\`define TWICE(e) x = (e) + (e)
        \\module m(p); inout p; electrical p; real x;
        \\  if (1) begin real g; end
        \\  analog begin
        \\    `TWICE(genblk1.g);
        \\    I(p) <+ x;
        \\  end
        \\endmodule
        \\
    ;
    const comp = try compileText(paths.allocator(), &tmp, "m.va", src, .{ .target = .lint });
    defer comp.destroy();
    var errors = try comp.getAllErrors();
    defer errors.deinit(gpa);
    var n: usize = 0;
    for (errors.messages()) |i| n += @intFromBool(errors.message(i).tag.code == .E0998);
    try std.testing.expectEqual(@as(usize, 2), n);
}
