//! The digital lowering of a VAMS §7 mixed module: its digital half in,
//! one `std_sim.Program` out. Oracle (a metamorphic relation): the analog
//! half adds nothing to the Program, so blanking it out of the source (each
//! `/*<*/ ... /*>*/` span replaced by as many spaces, every other byte where
//! it was) and lowering the digital module left standing gives the same
//! Program, row for row.
//! Cites: VAMS-2023 §7.1, §7.2.1 (a continuous port is no digital port),
//! §7.2.2.
//!
//! Contents: tests only.

const std = @import("std");
const vams = @import("vams");
const std_sim = @import("std_sim");
const Zcu = @import("sema").Zcu;
const Sema = @import("sema").Sema;
const digital = @import("sema").digital;
const Program = std_sim.Program;

/// The disciplines the mixed examples' nets take: a continuous one and a
/// discrete one (VAMS §3.6.2.2).
const prelude =
    \\`timescale 1ns/1ns
    \\nature Voltage; access = V; units = "V"; abstol = 1e-6; endnature
    \\nature Current; access = I; units = "A"; abstol = 1e-12; endnature
    \\discipline electrical; potential Voltage; flow Current; enddiscipline
    \\discipline ddiscrete; domain discrete; enddiscipline
    \\
;

/// A connect module on `n` that drives its own discrete port (§9.22.6's
/// `assign d = out`), two ordinary drivers and two ordinary receivers.
const driver_bench =
    \\connectmodule c2e(d, a);
    \\  input d; output a; ddiscrete d; electrical a;
    \\  reg out; assign d = out;
    \\  wire w; assign w = out;
    \\  initial begin out = 1'b0; #1 $display("%0d %0d %0d", $driver_count(d), $receiver_count(d), $driver_count(w)); end
    \\  analog V(a) <+ 0.0;
    \\endmodule
    \\module drv(o); output o; ddiscrete o; reg o; initial o = 1'b0; endmodule
    \\module ear(i); input i; ddiscrete i; endmodule
    \\module top; electrical n; drv hi(.o(n)); drv lo(.o(n)); ear e1(.i(n)); ear e2(.i(n)); endmodule
    \\connectrules r; connect c2e merged inout ddiscrete, inout electrical; endconnectrules
    \\
;

/// `oneTask`'s result: the pc of the one `.task` row found, and its
/// `Program.Task.a` payload index.
const TaskRow = struct { pc: u32, a: u32 };

// ---- private ----

/// Lowers `mixed` and its twin with the analog half blanked; both must
/// lower, to equal Programs.
fn expectSameProgram(comptime mixed: []const u8) !void {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const twin = try blank(a, mixed);
    try std.testing.expectEqual(mixed.len, twin.len);
    const m = try lowerSource(a, mixed, true);
    const t = try lowerSource(a, twin, false);
    try expectEqualPrograms(&t.program, &m.program);
}

/// `src` with every `/*<*/ ... /*>*/` span, markers included, spaces.
fn blank(a: std.mem.Allocator, src: []const u8) ![]u8 {
    const out = try a.dupe(u8, src);
    var at: usize = 0;
    while (std.mem.findPos(u8, out, at, "/*<*/")) |open| {
        const close = std.mem.findPos(u8, out, open, "/*>*/").? + "/*>*/".len;
        @memset(out[open..close], ' ');
        at = close;
    }
    return out;
}

/// `src` through the vams front end, elaboration (one root, as a device
/// compile has) and the digital lowering (of a `mixed` design's digital
/// half, or of a digital design); a refusal fails the test with its reason.
fn lowerSource(a: std.mem.Allocator, src: []const u8, mixed: bool) !digital.Lowered {
    var pp: vams.Preprocessor = .init(a, .{ .std_defs = false });
    try pp.addUnit("mixed.vams", src);
    while (try pp.run()) |_| return error.UnexpectedInclude;
    const out = try a.create(vams.Preprocessor.Output);
    out.* = pp.output();
    try std.testing.expect(!out.failed);
    const text = try a.dupeSentinel(u8, out.text, 0);
    const tree = try a.create(vams.Ast);
    tree.* = try vams.Ast.parse(a, text, .{});
    try std.testing.expectEqual(@as(usize, 0), tree.errors.len);
    const vir = try vams.AstGen.generate(a, tree, .{ .directives = out.directives });
    var zcu: Zcu = try .init(a);
    _ = try zcu.addFile("mixed.vams", vir, 0);
    try Sema.elaborate(&zcu, .{ .roots = .first });
    for (zcu.failed.items(.code)) |code| if (@tagName(code)[0] == 'E') {
        std.debug.print("elaboration refuses it: {t}\n", .{code});
        return error.TestUnexpectedResult;
    };
    var why: digital.Why = .{};
    const lowered = digital.lower(a, &zcu, .{ .sources = &.{.{ .tree = tree, .pp = out }}, .mixed = mixed }, &why) catch |e| {
        std.debug.print("lowering ({s}) {t}: {s} (at {d})\n", .{ if (mixed) "mixed" else "twin", e, why.text, why.at });
        return error.TestUnexpectedResult;
    };
    return lowered;
}

/// Every table of `got` equals `want`'s: each `MultiArrayList` column and
/// each other field compared deep.
fn expectEqualPrograms(want: *const Program, got: *const Program) !void {
    inline for (comptime std.meta.fieldNames(Program)) |name| {
        const w = @field(want, name);
        const g = @field(got, name);
        if (comptime isMultiArrayList(@FieldType(Program, name))) {
            try std.testing.expectEqual(w.len, g.len);
            inline for (comptime std.meta.fieldNames(@TypeOf(w.get(0)))) |col| {
                std.testing.expectEqualDeep(w.items(@field(@TypeOf(w).Field, col)), g.items(@field(@TypeOf(g).Field, col))) catch |e| {
                    std.debug.print("Program.{s}.{s} differs\n", .{ name, col });
                    return e;
                };
            }
        } else std.testing.expectEqualDeep(w, g) catch |e| {
            std.debug.print("Program.{s} differs\n", .{name});
            return e;
        };
    }
}

/// Whether slot `src` drives the net whose slot is `net_slot` through a
/// port (a `.bridge` driver, §12.3.9.2).
fn drives(p: *const Program, src: u32, net_slot: u32) bool {
    for (p.drivers) |d| {
        if (p.nets[d.net].slot != net_slot) continue;
        if (d.source == .bridge and d.source.bridge.src == src) return true;
    }
    return false;
}

/// The §17 transcript of running `p` in std_sim to its end.
fn transcript(a: std.mem.Allocator, p: *const Program) ![]const u8 {
    var out: std.Io.Writer.Allocating = .init(a);
    var st: std_sim.State = try .init(a, p, &out.writer);
    try std_sim.Interp.run(&st);
    return out.written();
}

/// The rejection lowering `src` (mixed) raises; any other outcome fails.
fn rejection(a: std.mem.Allocator, src: []const u8) !digital.Why {
    var pp: vams.Preprocessor = .init(a, .{ .std_defs = false });
    try pp.addUnit("mixed.vams", src);
    while (try pp.run()) |_| return error.UnexpectedInclude;
    const out = try a.create(vams.Preprocessor.Output);
    out.* = pp.output();
    const text = try a.dupeSentinel(u8, out.text, 0);
    const tree = try a.create(vams.Ast);
    tree.* = try vams.Ast.parse(a, text, .{});
    const vir = try vams.AstGen.generate(a, tree, .{ .directives = out.directives });
    var zcu: Zcu = try .init(a);
    _ = try zcu.addFile("mixed.vams", vir, 0);
    try Sema.elaborate(&zcu, .{ .roots = .first });
    var why: digital.Why = .{};
    _ = digital.lower(a, &zcu, .{ .sources = &.{.{ .tree = tree, .pp = out }}, .mixed = true }, &why) catch |e| switch (e) {
        error.Rejected => return why,
        else => return e,
    };
    return error.TestExpectedError;
}

/// The rejection the IEEE 1364 route's lowering of `src` (one root, no
/// analog half) raises; any other outcome fails.
fn rejection1364(a: std.mem.Allocator, src: []const u8) !digital.Why {
    var pp: vams.Preprocessor = .init(a, .{ .std_defs = false });
    try pp.addUnit("ieee1364.v", src);
    while (try pp.run()) |_| return error.UnexpectedInclude;
    const out = try a.create(vams.Preprocessor.Output);
    out.* = pp.output();
    const text = try a.dupeSentinel(u8, out.text, 0);
    const tree = try a.create(vams.Ast);
    tree.* = try vams.Ast.parse(a, text, .{ .discrete = true });
    const vir = try vams.AstGen.generate(a, tree, .{ .directives = out.directives, .ieee1364 = true });
    var zcu: Zcu = try .init(a);
    _ = try zcu.addFile("ieee1364.v", vir, 0);
    try Sema.elaborate(&zcu, .{ .roots = .all, .ieee1364 = true });
    for (zcu.failed.items(.code)) |code| if (@tagName(code)[0] == 'E') {
        std.debug.print("elaboration refuses it: {t}\n", .{code});
        return error.TestUnexpectedResult;
    };
    var why: digital.Why = .{};
    _ = digital.lower(a, &zcu, .{ .sources = &.{.{ .tree = tree, .pp = out }} }, &why) catch |e| switch (e) {
        error.Rejected => return why,
        else => return e,
    };
    return error.TestExpectedError;
}

/// The slot `name` (its first) declares in `lowered`, or a test failure.
fn slotNamed(lowered: *const digital.Lowered, name: []const u8) !u32 {
    for (lowered.slot_names, 0..) |n, k| if (std.mem.eql(u8, n, name)) return @intCast(k);
    std.debug.print("no slot named `{s}`\n", .{name});
    return error.TestUnexpectedResult;
}

/// `src` through the IEEE 1364 route (one root, no analog half), to a
/// successful `Lowered` (dlower.md T3's `pc_sites`/`Check.name` tests): a
/// refusal or an elaboration error fails the test with its reason.
fn lowerSource1364With(a: std.mem.Allocator, src: []const u8, options: digital.Options) !digital.Lowered {
    var pp: vams.Preprocessor = .init(a, .{ .std_defs = false });
    try pp.addUnit("ieee1364.v", src);
    while (try pp.run()) |_| return error.UnexpectedInclude;
    const out = try a.create(vams.Preprocessor.Output);
    out.* = pp.output();
    try std.testing.expect(!out.failed);
    const text = try a.dupeSentinel(u8, out.text, 0);
    const tree = try a.create(vams.Ast);
    tree.* = try vams.Ast.parse(a, text, .{ .discrete = true });
    try std.testing.expectEqual(@as(usize, 0), tree.errors.len);
    const vir = try vams.AstGen.generate(a, tree, .{ .directives = out.directives, .ieee1364 = true });
    var zcu: Zcu = try .init(a);
    _ = try zcu.addFile("ieee1364.v", vir, 0);
    try Sema.elaborate(&zcu, .{ .roots = .all, .ieee1364 = true });
    for (zcu.failed.items(.code)) |code| if (@tagName(code)[0] == 'E') {
        std.debug.print("elaboration refuses it: {t}\n", .{code});
        return error.TestUnexpectedResult;
    };
    var why: digital.Why = .{};
    var o = options;
    o.sources = &.{.{ .tree = tree, .pp = out }};
    return digital.lower(a, &zcu, o, &why) catch |e| {
        std.debug.print("lowering {t}: {s} (at {d})\n", .{ e, why.text, why.at });
        return error.TestUnexpectedResult;
    };
}

fn lowerSource1364(a: std.mem.Allocator, src: []const u8) !digital.Lowered {
    var pp: vams.Preprocessor = .init(a, .{ .std_defs = false });
    try pp.addUnit("ieee1364.v", src);
    while (try pp.run()) |_| return error.UnexpectedInclude;
    const out = try a.create(vams.Preprocessor.Output);
    out.* = pp.output();
    try std.testing.expect(!out.failed);
    const text = try a.dupeSentinel(u8, out.text, 0);
    const tree = try a.create(vams.Ast);
    tree.* = try vams.Ast.parse(a, text, .{ .discrete = true });
    try std.testing.expectEqual(@as(usize, 0), tree.errors.len);
    const vir = try vams.AstGen.generate(a, tree, .{ .directives = out.directives, .ieee1364 = true });
    var zcu: Zcu = try .init(a);
    _ = try zcu.addFile("ieee1364.v", vir, 0);
    try Sema.elaborate(&zcu, .{ .roots = .all, .ieee1364 = true });
    for (zcu.failed.items(.code)) |code| if (@tagName(code)[0] == 'E') {
        std.debug.print("elaboration refuses it: {t}\n", .{code});
        return error.TestUnexpectedResult;
    };
    var why: digital.Why = .{};
    return digital.lower(a, &zcu, .{ .sources = &.{.{ .tree = tree, .pp = out }} }, &why) catch |e| {
        std.debug.print("lowering {t}: {s} (at {d})\n", .{ e, why.text, why.at });
        return error.TestUnexpectedResult;
    };
}

/// The §17 transcript of `src` through the IEEE 1364 route, its `Zcu` on
/// `std.testing.allocator` and the lowering on the arena `a`, as the driver
/// splits them: a table the lowering grows with the arena fails `deinit`.
fn run1364(a: std.mem.Allocator, src: []const u8) ![]const u8 {
    var pp: vams.Preprocessor = .init(a, .{ .std_defs = false });
    try pp.addUnit("ieee1364.v", src);
    while (try pp.run()) |_| return error.UnexpectedInclude;
    const out = try a.create(vams.Preprocessor.Output);
    out.* = pp.output();
    const text = try a.dupeSentinel(u8, out.text, 0);
    const tree = try a.create(vams.Ast);
    tree.* = try vams.Ast.parse(a, text, .{ .discrete = true });
    try std.testing.expectEqual(@as(usize, 0), tree.errors.len);
    const vir = try vams.AstGen.generate(a, tree, .{ .directives = out.directives, .ieee1364 = true });
    var zcu: Zcu = try .init(std.testing.allocator);
    defer zcu.deinit();
    _ = try zcu.addFile("ieee1364.v", vir, 0);
    try Sema.elaborate(&zcu, .{ .roots = .all, .ieee1364 = true });
    try std.testing.expectEqual(@as(usize, 0), zcu.failed.len);
    var why: digital.Why = .{};
    const lowered = digital.lower(a, &zcu, .{ .sources = &.{.{ .tree = tree, .pp = out }}, .std_1364 = true }, &why) catch |e| {
        std.debug.print("lowering {t}: {s} (at {d})\n", .{ e, why.text, why.at });
        return error.TestUnexpectedResult;
    };
    return transcript(a, &lowered.program);
}

/// The one `.task` row of `p.insts` whose `Program.Task.kind` is `kind`:
/// its pc and its `Task.a` payload index. A test failure when there is
/// none or more than one (dlower.md T3's blame tests want exactly one
/// call to attribute a `pc_sites` entry to).
fn oneTask(p: *const Program, kind: Program.Task.Kind) !TaskRow {
    var found: ?TaskRow = null;
    for (p.insts.items(.tag), p.insts.items(.data), 0..) |tg, d, idx| {
        if (tg != .task) continue;
        const t = p.extraData(Program.Task, d.a);
        if (t.kind != kind) continue;
        try std.testing.expect(found == null);
        found = .{ .pc = @intCast(idx), .a = t.a };
    }
    return found orelse error.TestUnexpectedResult;
}

fn isMultiArrayList(comptime T: type) bool {
    return @typeInfo(T) == .@"struct" and @hasDecl(T, "Field") and @hasDecl(T, "Slice");
}

test "§7.2.2 a continuous assignment and an initial beside an analog block: the digital half's Program" {
    try expectSameProgram(prelude ++
        \\module mx(/*<*/vo/*>*/);
        \\  /*<*/inout vo; electrical vo;/*>*/
        \\  reg a; wire b;
        \\  initial a = 1'b1;
        \\  assign b = ~a;
        \\  /*<*/analog V(vo) <+ b ? 1.0 : 0.0;/*>*/
        \\endmodule
        \\
    );
}

test "§7.2.2 an initialized variable and a real no discrete process writes are the analog block's" {
    try expectSameProgram(prelude ++
        \\module mx(/*<*/vo/*>*/);
        \\  /*<*/inout vo; electrical vo;/*>*/
        \\  /*<*/real gain = 2.0; real x;/*>*/
        \\  integer count;
        \\  reg clk;
        \\  initial begin clk = 0; count = 0; end
        \\  always #5 clk = ~clk;
        \\  always @(posedge clk) count = count + 1;
        \\  /*<*/analog begin x = V(vo); V(vo) <+ gain * count; end/*>*/
        \\endmodule
        \\
    );
}

test "§7.3.6.4 a real the analog block writes and a discrete process reads is declared without its initializer" {
    try expectSameProgram(prelude ++
        \\module mx(/*<*/vo/*>*/);
        \\  /*<*/inout vo; electrical vo;/*>*/
        \\  real level/*<*/ = 0.25/*>*/;
        \\  reg hi;
        \\  always #1 hi = level > 0.5;
        \\  /*<*/analog level = V(vo);/*>*/
        \\endmodule
        \\
    );
}

test "§7.3.5 an analog event in a digital event control: one monitor row, its event slot the term the process waits on" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const lowered = try lowerSource(arena_state.allocator(), prelude ++
        \\module mx(p); inout p; electrical p;
        \\  integer n;
        \\  initial n = 0;
        \\  always @(cross(V(p) - 0.5, 1)) n = n + 1;
        \\  analog I(p) <+ 0.0;
        \\endmodule
        \\
    , true);
    const p = &lowered.program;
    // §7.3.5 `cross(expr, dir)`: one monitor, its two arguments as real
    // rows: `V(p) - 0.5` (a probe of `p` alone) and the direction 1.
    try std.testing.expectEqual(@as(usize, 1), p.monitors.len);
    const m = p.monitors[0];
    try std.testing.expectEqual(Program.A2d.Kind.cross, m.kind);
    const args = p.list(m.args);
    try std.testing.expectEqual(@as(usize, 2), args.len);
    const tags = p.exprs.items(.tag);
    const data = p.exprs.items(.data);
    try std.testing.expectEqual(Program.Expr.Tag.real_sub, tags[args[0]]);
    try std.testing.expectEqual(Program.Expr.Tag.probe, tags[data[args[0]].a]);
    const probe = p.extraData(Program.Probe, data[data[args[0]].a].a);
    try std.testing.expectEqualStrings("p", p.str(probe.a));
    try std.testing.expectEqual(@as(u32, 0), probe.b.len);
    try std.testing.expectEqual(Program.Expr.Tag.real_of_int, tags[args[1]]);
    try std.testing.expect(p.has_probes);
    // The `always` waits on exactly the monitor's event slot.
    const insts = p.insts.items(.tag);
    const waits = for (insts, 0..) |t, k| {
        if (t == .wait_event) break p.insts.items(.data)[k].a;
    } else return error.TestUnexpectedResult;
    // `wait_event`'s `a` is the `List` of its terms; a term's first word is
    // the slot it watches.
    try std.testing.expectEqual(m.event, p.list(p.extraData(Program.List, waits))[0]);
}

test "§5.10.4 an analog `@(timer) -> ev` of a digitally waited event: one monitor row waking `ev` itself" {
    // Oracle: VAMS §5.10.4 / §7.3.6.1 and the old old-final:lib/sim/digital
    // `analogTriggers`: the trigger runs exactly when its analog event
    // occurs, so that event, monitored, wakes `ev`'s waiters. An event no
    // discrete process names (`quiet`) gets no row, so the analog grid of a
    // design that never reads it does not move.
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const lowered = try lowerSource(arena_state.allocator(), prelude ++
        \\module mx(p); inout p; electrical p;
        \\  event ev, quiet;
        \\  integer hits;
        \\  initial hits = 0;
        \\  always @(ev) hits = hits + 1;
        \\  analog begin
        \\    @(timer(1n, 2n)) -> ev;
        \\    @(timer(0, 3n)) begin -> quiet; end
        \\    I(p) <+ 0.0;
        \\  end
        \\endmodule
        \\
    , true);
    const p = &lowered.program;
    try std.testing.expectEqual(@as(usize, 1), p.monitors.len);
    const m = p.monitors[0];
    try std.testing.expectEqual(Program.A2d.Kind.timer, m.kind);
    try std.testing.expectEqual(@as(usize, 2), p.list(m.args).len);
    const insts = p.insts.items(.tag);
    const waits = for (insts, 0..) |t, k| {
        if (t == .wait_event) break p.insts.items(.data)[k].a;
    } else return error.TestUnexpectedResult;
    try std.testing.expectEqual(m.event, p.list(p.extraData(Program.List, waits))[0]);
}

test "VAMS §7.3.6.3 a hierarchical probe terminal lowers to its dotted name" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const lowered = try lowerSource(arena_state.allocator(), prelude ++
        \\module child; electrical p, g; ground g; branch (p, g) sense; analog V(sense) <+ 2.0; endmodule
        \\module mx; child u(); real r;
        \\  initial begin r = V(u.p); r = V(u.sense); end
        \\endmodule
        \\
    , true);
    const p = &lowered.program;
    // Oracle: the source text. §6.7.1 a hierarchical name's parts joined
    // by `.`, in source order, the one-argument form (`b` empty).
    var names: [2][]const u8 = undefined;
    var n: usize = 0;
    for (p.exprs.items(.tag), p.exprs.items(.data)) |t, d| if (t == .probe) {
        const probe = p.extraData(Program.Probe, d.a);
        try std.testing.expectEqual(@as(u32, 0), probe.b.len);
        try std.testing.expect(n < names.len);
        names[n] = p.str(probe.a);
        n += 1;
    };
    try std.testing.expectEqual(@as(usize, 2), n);
    try std.testing.expectEqualStrings("u.p", names[0]);
    try std.testing.expectEqualStrings("u.sense", names[1]);
}

test "§7.3 the mixed host's names: each variable and net by its path below the root, as Sema's card rows spell it" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const lowered = try lowerSource(arena_state.allocator(), prelude ++
        \\module child(clk); output clk; reg clk; initial clk = 0; always #5 clk = ~clk; endmodule
        \\module mx(vo); inout vo; electrical vo; wire c; real r; child u(c); analog begin r = V(vo); V(vo) <+ c; end endmodule
        \\
    , true);
    // `vo` is continuous and `r` the analog block's (§7.2.1, §7.2.2):
    // neither is the digital half's. `c` is the root's, `clk` the child `u`'s.
    const n = lowered.names;
    try std.testing.expectEqual(@as(usize, 2), n.len);
    try std.testing.expectEqualStrings("c", n[0].path);
    try std.testing.expectEqualStrings("u.clk", n[1].path);
    for (n) |x| try std.testing.expectEqual(Program.Ty.int(1, false), x.ty);
    try std.testing.expect(n[0].slot != n[1].slot);
}

test "§7.3.4 a named event an analog event control waits on is one of the mixed host's names (regression: named_event_from_digital_reaches_analog.va crashed vera)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const lowered = try lowerSource(arena_state.allocator(), prelude ++
        \\module mx(p); inout p; electrical p; event ev; integer n;
        \\  initial #10 -> ev;
        \\  analog begin @(ev) n = n + 1; I(p) <+ 1m * n; end
        \\endmodule
        \\
    , true);
    // The backend resolves each D2A site's path (`__d2a0` waits on `ev`)
    // among these names; a missing one is its `unreachable`.
    for (lowered.names) |x| {
        if (std.mem.eql(u8, x.path, "ev")) break;
    } else return error.TestUnexpectedResult;
}

test "§7.2.1 a net of a discrete discipline and a reg's discipline declaration are the digital half's (regression: driver_state_histogram.va crashed)" {
    try expectSameProgram(prelude ++
        \\module mx(/*<*/vo/*>*/);
        \\  /*<*/inout vo; electrical vo;/*>*/
        \\  /*<*/ddiscrete d;/*>*/ wire d;
        \\  /*<*/ddiscrete o;/*>*/ reg o;
        \\  assign d = o;
        \\  initial o = 1'b1;
        \\  /*<*/analog V(vo) <+ d;/*>*/
        \\endmodule
        \\
    );
}

test "§7.3.6.4 an analog variable a continuous assignment reads is the digital half's to receive (analog_event_variable_drives_continuous_assign.va)" {
    try expectSameProgram(prelude ++
        \\module mx(/*<*/vo/*>*/);
        \\  /*<*/inout vo; electrical vo;/*>*/
        \\  real level;
        \\  wire hi;
        \\  assign hi = level > 0.5;
        \\  /*<*/analog begin @(initial_step) level = 0.75; V(vo) <+ hi; end/*>*/
        \\endmodule
        \\
    );
}

test "§19.8 a mixed design's modules ahead of its first `timescale take it (old-final:lib/sim/digital's mixedTimescales)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    // `ana` and the disciplines come before any directive, as the shipped
    // prelude's modules do; the source's `timescale is 1ns/1ps.
    const lowered = try lowerSource(arena_state.allocator(),
        \\nature Voltage; access = V; units = "V"; abstol = 1e-6; endnature
        \\nature Current; access = I; units = "A"; abstol = 1e-12; endnature
        \\discipline electrical; potential Voltage; flow Current; enddiscipline
        \\module ana(p); inout p; electrical p; analog V(p) <+ 0.0; endmodule
        \\`timescale 1ns/1ps
        \\module mx(vo); inout vo; electrical vo; reg r; initial #1 r = 1; ana u(vo); endmodule
        \\
    , true);
    // The design's tick is the finest precision: 1 ps, 10^-12 s.
    try std.testing.expectEqual(@as(i32, -12), lowered.program.finest);
}

test "§7.8 an inserted connect module's discrete port joins the digital net it bridges (net_read_by_digital_code_resolves_digital.va)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const lowered = try lowerSource(arena_state.allocator(), prelude ++
        \\connectmodule a2d(el, cm);
        \\  input el; output cm; electrical el; ddiscrete cm; reg cm;
        \\  analog I(el) <+ V(el) / 1000.0;
        \\  initial cm = 1'b0;
        \\endmodule
        \\module src(p); output p; electrical p; analog I(p) <+ -1.0e-3; endmodule
        \\module top;
        \\  ddiscrete n; wire n;
        \\  reg seen;
        \\  src u1(n);
        \\  always @(n) seen = n;
        \\endmodule
        \\connectrules rules; connect a2d; endconnectrules
        \\
    , true);
    // §7.8.3 one bridge under `top` on `n`. Its `cm` is an output `reg`
    // port: its own slot, driving `n` through the port (§12.3.9.2). `el`
    // and `u1.p` are continuous, not the digital half's.
    var n_slot: ?u32 = null;
    var cm_slot: ?u32 = null;
    for (lowered.names) |x| {
        if (std.mem.eql(u8, x.path, "n")) n_slot = x.slot;
        if (std.mem.endsWith(u8, x.path, ".cm")) cm_slot = x.slot;
        try std.testing.expect(!std.mem.endsWith(u8, x.path, ".el") and !std.mem.eql(u8, x.path, "u1.p"));
    }
    try std.testing.expect(drives(&lowered.program, cm_slot.?, n_slot.?));
}

test "§7.2.2 a process naming fewer instructions than the names read before it (regression: specify_paths_design_runs.va crashed)" {
    try expectSameProgram(prelude ++
        \\module mx(/*<*/vo/*>*/);
        \\  /*<*/inout vo; electrical vo;/*>*/
        \\  reg a, b, c, d, e, f, g, h, i, j;
        \\  initial begin a = 0; b = 0; c = 0; d = 0; e = 0; f = 0; g = 0; h = 0; i = 0; j = 0; end
        \\  always #1 ;
        \\  /*<*/analog V(vo) <+ a;/*>*/
        \\endmodule
        \\
    );
}

test "§7.8 a digital port meeting a continuous net: the bridge's segment joins them, the net stays analog (both_halves_of_the_bridge_execute.va)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const lowered = try lowerSource(arena_state.allocator(), prelude ++
        \\connectmodule d2a(cm, el);
        \\  input cm; output el; ddiscrete cm; electrical el;
        \\  reg lvl; always @(cm) lvl = cm;
        \\  analog I(el) <+ 0.0;
        \\endmodule
        \\module inv(d, q); input d; output q; ddiscrete d, q; reg q; initial q = 1'b0; always @(d) q = ~d; endmodule
        \\module top;
        \\  electrical y1; ddiscrete s; reg r;
        \\  assign s = r;
        \\  inv u1(s, y1);
        \\  analog I(y1) <+ V(y1) / 1000.0;
        \\endmodule
        \\connectrules rules; connect d2a; endconnectrules
        \\
    , true);
    // `y1` is continuous: not the digital half's. The bridge's input net
    // `cm` is its segment, which `u1.q` (an output reg) drives (§12.3.9.2).
    var q: ?u32 = null;
    var cm: ?u32 = null;
    for (lowered.names) |x| {
        try std.testing.expect(!std.mem.eql(u8, x.path, "y1"));
        if (std.mem.eql(u8, x.path, "u1.q")) q = x.slot;
        if (std.mem.endsWith(u8, x.path, ".cm")) cm = x.slot;
    }
    try std.testing.expect(drives(&lowered.program, q.?, cm.?));
}

test "§7.8.3.2 split: each port's own bridge and segment, so one port's driver reaches only its bridge (split_one_instance_per_port.va)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const lowered = try lowerSource(arena_state.allocator(), prelude ++
        \\connectmodule d2a(cm, el);
        \\  input cm; output el; ddiscrete cm; electrical el;
        \\  reg lvl; always @(cm) lvl = cm;
        \\  analog I(el) <+ 0.0;
        \\endmodule
        \\module src(q); output q; ddiscrete q; reg q; initial q = 1'b0; endmodule
        \\module top;
        \\  electrical a;
        \\  src u1(a);
        \\  src u2(a);
        \\  analog I(a) <+ V(a) / 1000.0;
        \\endmodule
        \\connectrules rules; connect d2a split; endconnectrules
        \\
    , true);
    // §7.8.3.2 "one connect module per port": `a__u1__q` and `a__u2__q`
    // (§7.8.5's split names), each `cm` the segment its own port drives.
    var q1: ?u32 = null;
    var q2: ?u32 = null;
    var cm1: ?u32 = null;
    var cm2: ?u32 = null;
    for (lowered.names) |x| {
        if (std.mem.eql(u8, x.path, "u1.q")) q1 = x.slot;
        if (std.mem.eql(u8, x.path, "u2.q")) q2 = x.slot;
        if (std.mem.eql(u8, x.path, "a__u1__q.cm")) cm1 = x.slot;
        if (std.mem.eql(u8, x.path, "a__u2__q.cm")) cm2 = x.slot;
    }
    try std.testing.expect(cm1.? != cm2.?);
    const p = &lowered.program;
    try std.testing.expect(drives(p, q1.?, cm1.?) and drives(p, q2.?, cm2.?));
    try std.testing.expect(!drives(p, q1.?, cm2.?) and !drives(p, q2.?, cm1.?));
}

test "§7.8.5.1 a primitive's terminal on a continuous net: the gate drives its bridge's segment (prim_connect_* fixtures)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const lowered = try lowerSource(arena_state.allocator(), prelude ++
        \\connectmodule d2a(cm, el);
        \\  input cm; output el; ddiscrete cm; electrical el;
        \\  reg lvl; always @(cm) lvl = cm;
        \\  analog I(el) <+ 0.0;
        \\endmodule
        \\`default_discipline ddiscrete
        \\module top;
        \\  electrical y; reg r;
        \\  initial r = 1'b1;
        \\  buf b1(y, r);
        \\  analog I(y) <+ V(y) / 1000.0;
        \\endmodule
        \\`default_discipline
        \\connectrules rules; connect d2a; endconnectrules
        \\
    , true);
    // `y` stays analog; the buffer's output terminal is the bridge's `cm`.
    var cm: ?u32 = null;
    for (lowered.names) |x| {
        try std.testing.expect(!std.mem.eql(u8, x.path, "y"));
        if (std.mem.endsWith(u8, x.path, ".cm")) cm = x.slot;
    }
    const p = &lowered.program;
    const gate_drives = for (p.drivers) |d| {
        if (d.source == .gate and p.nets[d.net].slot == cm.?) break true;
    } else false;
    try std.testing.expect(gate_drives);
}

test "§7.8.5.1/§7.9 every switch reads a bridged input terminal through its a2d (prim_connect_mos_switch.va)" {
    // Oracle: IEEE 1364-2005 §7.5 Table 7-7, §7.6 and §8: each switch below
    // conducts at the control level its a2d drives (`lvl`), so it passes
    // x = 1 to its output's bridge, which reports the `vh` it drives (VAMS
    // §7.8.5.1 split names; `cm === 1`, else 0 V). A terminal read as the
    // analog net instead of its a2d's receivers is x: its bridge reports 0.
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const a2d =
        \\connectmodule a2d(el, cm); input el; output cm; electrical el; ddiscrete cm; reg cm;
        \\  parameter integer lvl = 1;
        \\  initial cm = lvl;
        \\  analog I(el) <+ 0.0;
        \\endmodule
        \\
    ;
    const mos = try lowerSource(a, prelude ++ a2d ++
        \\connectmodule d2a(cm, el); input cm; output el; ddiscrete cm; electrical el;
        \\  parameter real vh = 1.0;
        \\  initial #1 $display("%m %g", (cm === 1'b1) ? vh : 0.0);
        \\  analog V(el) <+ 0.0;
        \\endmodule
        \\`default_discipline ddiscrete
        \\module top;
        \\  electrical o1, o2, o3, o4, o5, o6, g1, g2, g3, g4, g5, g6;
        \\  reg x, n;
        \\  initial begin x = 1'b1; n = 1'b0; end
        \\  nmos m1(o1, x, g1);
        \\  pmos m2(o2, x, g2);
        \\  cmos m3(o3, x, g3, x);
        \\  rnmos m4(o4, x, g4);
        \\  rpmos m5(o5, x, g5);
        \\  rcmos m6(o6, x, n, g6);
        \\  defparam g2__m2__gate.lvl = 0, g5__m5__gate.lvl = 0, g6__m6__pgate.lvl = 0;
        \\  defparam o1__m1__source.vh = 0.1, o2__m2__source.vh = 0.2, o3__m3__source.vh = 0.3;
        \\  defparam o4__m4__source.vh = 0.4, o5__m5__source.vh = 0.5, o6__m6__source.vh = 0.6;
        \\endmodule
        \\`default_discipline
        \\connectrules rules; connect d2a split; connect a2d split; endconnectrules
        \\
    , true);
    try std.testing.expectEqualStrings(
        \\top.o1__m1__source 0.1
        \\top.o2__m2__source 0.2
        \\top.o3__m3__source 0.3
        \\top.o4__m4__source 0.4
        \\top.o5__m5__source 0.5
        \\top.o6__m6__source 0.6
        \\
    , try transcript(a, &mos.program));
    // A pass switch's control (§7.6 Table 7-8): its data terminals stay
    // digital, so the a2d on the control is the only bridge.
    const tran = try lowerSource(a, prelude ++ a2d ++
        \\`default_discipline ddiscrete
        \\module top;
        \\  electrical g7, g8;
        \\  reg x; wire y, w7, w8;
        \\  assign y = x;
        \\  initial begin x = 1'b1; #1 $display("%b %b", w7, w8); end
        \\  tranif1 t7(w7, y, g7);
        \\  tranif0 t8(w8, y, g8);
        \\  defparam g8__t8__gate.lvl = 0;
        \\endmodule
        \\`default_discipline
        \\connectrules rules; connect a2d split; endconnectrules
        \\
    , true);
    try std.testing.expectEqualStrings("1 1\n", try transcript(a, &tran.program));
}

test "§7.8.5.1 split on a gate array: each lane reads its own bridge's segment (prim_connect_gate_array.va)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const lowered = try lowerSource(arena_state.allocator(), prelude ++
        \\connectmodule a2d(el, cm);
        \\  input el; output cm; electrical el; ddiscrete cm; reg cm;
        \\  analog I(el) <+ V(el) / 1000.0;
        \\  initial cm = 1'b1;
        \\endmodule
        \\`default_discipline ddiscrete
        \\module top;
        \\  electrical a;
        \\  wire [1:0] y; reg [1:0] b;
        \\  and g[1:0] (y, a, b);
        \\  initial b = 2'b10;
        \\  analog I(a) <+ V(a) / 1000.0;
        \\endmodule
        \\`default_discipline
        \\connectrules rules; connect a2d split; endconnectrules
        \\
    , true);
    // §7.8.5 split names `a__g[1]__in1` and `a__g[0]__in1`; §12.1.2 `g[1]`
    // is the array's most significant lane, bit 1. Each bridge's `cm` is an
    // output reg: it drives its segment, which its lane's gate reads.
    var cm = [2]?u32{ null, null };
    for (lowered.names) |x| {
        if (std.mem.eql(u8, x.path, "a__g[0]__in1.cm")) cm[0] = x.slot;
        if (std.mem.eql(u8, x.path, "a__g[1]__in1.cm")) cm[1] = x.slot;
    }
    try std.testing.expect(cm[0].? != cm[1].?);
    const p = &lowered.program;
    const tags = p.exprs.items(.tag);
    const data = p.exprs.items(.data);
    var seen = [2]bool{ false, false };
    for (p.drivers) |d| {
        if (d.source != .gate) continue;
        const lane = d.source.gate.lane.?;
        const first_in = p.list(d.source.gate.ins)[0]; // `and`'s first input, `a`
        try std.testing.expectEqual(Program.Expr.Tag.slot, tags[first_in]);
        try std.testing.expect(drives(p, cm[lane].?, data[first_in].a));
        try std.testing.expect(!drives(p, cm[1 - lane].?, data[first_in].a));
        seen[lane] = true;
    }
    try std.testing.expect(seen[0] and seen[1]);
}

test "§7.8.5.1 split on a gate array's output: each lane drives its own bridge's segment (old-final:lib/sim/digital's lane rows)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const lowered = try lowerSource(arena_state.allocator(), prelude ++
        \\connectmodule d2a(cm, el);
        \\  input cm; output el; ddiscrete cm; electrical el;
        \\  reg lvl; always @(cm) lvl = cm;
        \\  analog I(el) <+ 0.0;
        \\endmodule
        \\`default_discipline ddiscrete
        \\module top;
        \\  electrical a;
        \\  reg [1:0] b, c;
        \\  and g[1:0] (a, b, c);
        \\  initial begin b = 2'b11; c = 2'b10; end
        \\  analog I(a) <+ V(a) / 1000.0;
        \\endmodule
        \\`default_discipline
        \\connectrules rules; connect d2a split; endconnectrules
        \\
    , true);
    // §7.8.5 split names `a__g[L]__out`; §12.1.2 `g[1]` is bit 1. Each
    // lane's gate drives the bridge input `cm` of its own name, one bit.
    var cm = [2]?u32{ null, null };
    for (lowered.names) |x| {
        if (std.mem.eql(u8, x.path, "a__g[0]__out.cm")) cm[0] = x.slot;
        if (std.mem.eql(u8, x.path, "a__g[1]__out.cm")) cm[1] = x.slot;
    }
    try std.testing.expect(cm[0].? != cm[1].?);
    const p = &lowered.program;
    var seen = [2]bool{ false, false };
    for (p.drivers) |d| {
        if (d.source != .gate) continue;
        const lane = d.source.gate.lane.?;
        try std.testing.expectEqual(cm[lane].?, p.nets[d.net].slot);
        try std.testing.expectEqual(@as(?u32, null), d.source.gate.out_bit);
        seen[lane] = true;
    }
    try std.testing.expect(seen[0] and seen[1]);
}

test "§7.2.2 a mixed design's string parameter is the analog block's (supply_sensitive_bridge_via_connect_rule.va)" {
    try expectSameProgram(prelude ++
        \\module mx(/*<*/vo/*>*/);
        \\  /*<*/inout vo; electrical vo;/*>*/
        \\  /*<*/parameter string name = "(not_given)";/*>*/
        \\  reg r; initial r = 1'b1;
        \\  /*<*/analog V(vo) <+ r;/*>*/
        \\endmodule
        \\
    );
}

test "A.8.5 a one-operand concatenation as a switch, pull or MOS terminal is its operand (concatenation_as_switch_terminal.va)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    // The same text with each `{x}` written ` x `: every offset equal.
    const braced = try lowerSource(a, prelude ++
        \\module mx(p); inout p; electrical p;
        \\  reg d, en; wire a, b, u, q;
        \\  assign a = 1'b1;
        \\  tran ({a}, b); pullup ({u}); nmos ({q}, d, en);
        \\  initial begin d = 1'b0; en = 1'b1; end
        \\  analog I(p) <+ V(p);
        \\endmodule
        \\
    , true);
    const plain = try lowerSource(a, prelude ++
        \\module mx(p); inout p; electrical p;
        \\  reg d, en; wire a, b, u, q;
        \\  assign a = 1'b1;
        \\  tran ( a , b); pullup ( u ); nmos ( q , d, en);
        \\  initial begin d = 1'b0; en = 1'b1; end
        \\  analog I(p) <+ V(p);
        \\endmodule
        \\
    , true);
    try expectEqualPrograms(&plain.program, &braced.program);
    try std.testing.expectEqual(@as(usize, 1), braced.program.trans.len);
}

test "§9.22.1/§9.22.2 the counts: ordinary drivers and receivers only, the connect module's own driver not one (driver_count_excludes_connectmodule.va)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const lowered = try lowerSource(a, prelude ++ driver_bench, true);
    // `hi.o` and `lo.o` drive; `e1.i` and `e2.i` receive. §9.22 ¶3 leaves
    // out `assign d = out` (§7.9 puts it on the receivers' net) and the
    // connect module's own `assign w = out`: `w` has no ordinary driver.
    try std.testing.expectEqualStrings("2 2 0\n", try transcript(a, &lowered.program));
}

test "§9.22 a driver access function outside a connect module is E0818" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const why = try rejection(arena_state.allocator(), prelude ++
        \\module top; wire w; assign w = 1'b1; initial $display("%0d", $driver_count(w)); endmodule
        \\
    );
    try std.testing.expectEqual(vams.Diag.Code.E0818, why.code);
}

test "§7.9/§9.22.6 segregation: the connect module reads the ordinary drivers, an ordinary input reads the connect module's driver (receiver_value_set_by_connectmodule.va)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const lowered = try lowerSource(a, prelude ++
        \\connectmodule c2e(d, a);
        \\  input d; output a; ddiscrete d; electrical a;
        \\  reg out; assign d = out;
        \\  initial begin out = 1'b1; #1 $display("d=%b", d); end
        \\  analog V(a) <+ 0.0;
        \\endmodule
        \\module drv(o); output o; ddiscrete o; reg o; initial o = 1'b0; endmodule
        \\module ear(i); input i; ddiscrete i; initial #2 $display("i=%b", i); endmodule
        \\module top; electrical n; drv hi(.o(n)); ear e1(.i(n)); endmodule
        \\connectrules r; connect c2e merged inout ddiscrete, inout electrical; endconnectrules
        \\
    , true);
    // §9.22.6: `d` "will be used to read the driver values" (hi's 0) and the
    // connect module's `assign d = out` "will drive the receivers" (1).
    // One shared net would resolve 0 against 1 to x for both.
    try std.testing.expectEqualStrings("d=0\ni=1\n", try transcript(a, &lowered.program));
}

test "§9.22.3/§9.22.4/§9.23 a driver's state, strength, type, pending state and delay (driver_delay_and_next_state.va)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const lowered = try lowerSource(a, prelude ++
        \\connectmodule c2e(d, a);
        \\  input d; output a; ddiscrete d; electrical a;
        \\  reg out; assign d = out;
        \\  initial begin
        \\    out = 1'b0;
        \\    #25 $display("%b %0.1f %b %0d %0d", $driver_state(d, 0), $driver_delay(d, 0), $driver_next_state(d, 0), $driver_strength(d, 0), $driver_type(d, 0));
        \\    #10 $display("%b %0.1f %b", $driver_state(d, 0), $driver_delay(d, 0), $driver_next_state(d, 0));
        \\    #10 $display("%b %0.1f %b", $driver_state(d, 0), $driver_delay(d, 0), $driver_next_state(d, 0));
        \\    #11 $display("%b %0.1f %b %b", $driver_state(d, 0), $driver_delay(d, 0), $driver_next_state(d, 0), $driver_state(d, 1));
        \\  end
        \\  analog V(a) <+ 0.0;
        \\endmodule
        \\module drv(o); output o; ddiscrete o; reg o; initial begin o = 1'b0; #30 o <= #20 1'b1; end endmodule
        \\module top; electrical n; drv dr(.o(n)); endmodule
        \\connectrules r; connect c2e merged input ddiscrete, output electrical; endconnectrules
        \\
    , true);
    // `dr.o <= #20 1'b1` at 30 lands at 50: pending from 30, 15 then 5 ns
    // away at 35 and 45, active at 56. §9.22.4 a strong 0: 6 << 3 | 6; Annex
    // D.3 a port window: DRIVER_ASSIGN's 16. Index 1 names no driver: x.
    try std.testing.expectEqualStrings(
        \\0 -1.0 0 54 16
        \\0 15.0 1
        \\0 5.0 1
        \\1 -1.0 1 x
        \\
    , try transcript(a, &lowered.program));
}

test "§9.22.5 driver_update fires on every assignment of a port's reg, a change or not, and not for the connect module's own driver (driver_update_without_resolved_change.va)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const lowered = try lowerSource(a, prelude ++
        \\connectmodule c2e(d, a);
        \\  input d; output a; ddiscrete d; electrical a;
        \\  reg out; integer updates;
        \\  assign d = out;
        \\  always @(driver_update d) updates = updates + 1;
        \\  initial begin
        \\    updates = 0; out = 1'b0;
        \\    #15 $display("%0d", updates);
        \\    #20 $display("%0d", updates);
        \\    #20 out = 1'b1;
        \\    #1 $display("%0d", updates);
        \\    #10 $display("%0d", updates);
        \\  end
        \\  analog V(a) <+ 0.0;
        \\endmodule
        \\module drv(o); output o; ddiscrete o; reg o;
        \\  initial begin #10 o = 1'b1; #20 o = 1'b1; #30 o <= #5 1'b0; end
        \\endmodule
        \\module top; electrical n; drv dr(.o(n)); endmodule
        \\connectrules r; connect c2e merged input ddiscrete, output electrical; endconnectrules
        \\
    , true);
    // t=10 `o = 1`: 1. t=30 `o = 1` again, no change: 2 (§9.22.5 "whether
    // or not there is a change"). t=55 the connect module's own `out = 1`:
    // still 2 (§9.22 ¶3, its driver is no ordinary one). t=60 `o <= #5 0`
    // is queued: 3, and landing at 65 is no second update: still 3.
    try std.testing.expectEqualStrings("1\n2\n2\n3\n", try transcript(a, &lowered.program));
}

test "§9.22.5 a driver_update waiter reads the driver's new state, not the one before the update (receiver_value_set_by_connectmodule.va)" {
    // Oracle: VAMS §9.22.5 "an update is defined as the addition of a new
    // pending value to the driver" and §9.22.3 `$driver_state` is "the
    // current state of the driver": with no delay the new value is current
    // when the waiter runs. o = 1 at 10 gives out = 0; o = 0 at 30, out = 1.
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const lowered = try lowerSource(a, prelude ++
        \\connectmodule c2e(d, a);
        \\  input d; output a; ddiscrete d; electrical a;
        \\  reg out; assign d = out;
        \\  initial out = 1'b1;
        \\  always @(driver_update d) out = ($driver_state(d, 0) === 1'b1) ? 1'b0 : 1'b1;
        \\  analog V(a) <+ 0.0;
        \\endmodule
        \\module drv(o); output o; ddiscrete o; reg o;
        \\  initial begin #10 o = 1'b1; #20 o = 1'b0; end
        \\endmodule
        \\module ear(i); input i; ddiscrete i;
        \\  initial begin #5 $display("%b", i); #15 $display("%b", i); #20 $display("%b", i); end
        \\endmodule
        \\module top; electrical n; drv dr(.o(n)); ear e(.i(n)); endmodule
        \\connectrules r; connect c2e merged inout ddiscrete, inout electrical; endconnectrules
        \\
    , true);
    try std.testing.expectEqualStrings("1\n0\n1\n", try transcript(a, &lowered.program));
}

test "§8.4.3.2/§17.1.3 a $monitor of V() reports at an analog-only solution (monitor_at_analog_only_solutions.va), through std_sim.mixed.run" {
    // Oracle: a fake solver whose V(vo) is 2 V per ns of the solved time, by
    // construction; no digital event after time 0, so only the analog
    // solutions at 1 and 2 ns move what the monitor reads (VAMS §8.4.3.2
    // "accept at wake-up time", IEEE 1364-2005 §17.1.3 "whenever ... changes").
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const lowered = try lowerSource(a, prelude ++
        \\`timescale 1ns/1ns
        \\module m(vo); inout vo; electrical vo;
        \\  initial $monitor("t=%0t v=%g", $realtime, V(vo));
        \\  analog V(vo) <+ 0.0;
        \\endmodule
        \\
    , true);
    const Fake = struct {
        t: f64 = 0,
        pub fn setInputs(_: *@This(), _: *std_sim.State, _: u64) !void {}
        pub fn snapshot(_: *@This(), _: *std_sim.State) !void {}
        pub fn latch(_: *@This()) !void {}
        pub fn solveAt(f: *@This(), t: f64, _: f64, _: bool, _: bool) !void {
            f.t = t;
        }
        pub fn finish(_: *@This()) !void {}
        pub fn probe(f: *@This(), _: ?f64, _: []const u8, _: ?[]const u8) !f64 {
            return @round(f.t * 2e9);
        }
    };
    var out: std.Io.Writer.Allocating = .init(a);
    var st: std_sim.State = try .init(a, &lowered.program, &out.writer);
    var f: Fake = .{};
    try std_sim.mixed.run(Fake, &f, &st, .{ .times = &.{ 0, 1e-9, 2e-9 }, .tick = 1e-9 });
    try std.testing.expectEqualStrings("t=0 v=0\nt=1 v=2\nt=2 v=4\n", out.written());
}

test "§8.5.1 a $monitor of V() reports the re-solve a D2A event causes in its own tick (monitor_after_macro_process.va), through std_sim.mixed.run" {
    // Oracle: a fake solver whose V(vo) is 7 V while `q` is 1, by
    // construction: `#4 q = 1` re-solves at 4 ns in region 3b, which
    // precedes the monitor region, so the report is at 4, not at the next
    // analog point (6).
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const lowered = try lowerSource(a, prelude ++
        \\`timescale 1ns/1ns
        \\module m(vo); inout vo; electrical vo; reg q;
        \\  initial begin q = 1'b0; $monitor("t=%0t v=%g", $realtime, V(vo)); #4 q = 1'b1; end
        \\  analog V(vo) <+ (q ? 7.0 : 0.0);
        \\endmodule
        \\
    , true);
    const Fake = struct {
        q: u32,
        in: bool = false,
        v: f64 = 0,
        pub fn setInputs(f: *@This(), dig: *std_sim.State, _: u64) !void {
            f.in = dig.v[dig.p.slots.items(.word)[f.q]] & 1 == 1;
        }
        pub fn snapshot(_: *@This(), _: *std_sim.State) !void {}
        pub fn latch(_: *@This()) !void {}
        pub fn solveAt(f: *@This(), _: f64, _: f64, _: bool, _: bool) !void {
            f.v = if (f.in) 7 else 0;
        }
        pub fn finish(_: *@This()) !void {}
        pub fn probe(f: *@This(), _: ?f64, _: []const u8, _: ?[]const u8) !f64 {
            return f.v;
        }
    };
    var out: std.Io.Writer.Allocating = .init(a);
    var st: std_sim.State = try .init(a, &lowered.program, &out.writer);
    const q = try slotNamed(&lowered, "q");
    try std_sim.analog.watchAnalog(&st, q);
    var f: Fake = .{ .q = q };
    try std_sim.mixed.run(Fake, &f, &st, .{ .times = &.{ 0, 2e-9, 4e-9, 6e-9 }, .tick = 1e-9 });
    try std.testing.expectEqualStrings("t=0 v=0\nt=4 v=7\n", out.written());
}

test "§12.3.2/§12.3.3 the root's ports for a device host: list-of-ports order, direction, slot, type, range and kind; top_at at `module`" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    // No directive: the preprocessed text is the source, offset for offset.
    const src =
        \\module top(a, b, c, n);
        \\  input [3:0] a; output b; reg b; inout c; output n; integer n;
        \\endmodule
        \\
    ;
    const lowered = try lowerSource(arena_state.allocator(), src, false);
    const p = lowered.ports;
    try std.testing.expectEqual(@as(usize, 4), p.len);
    // `a`: an input vector [3:0]; `b`: a scalar output reg; `c`: a scalar
    // inout net; `n`: an `integer` output, 32 bits signed, [31:0].
    try std.testing.expectEqualStrings("a", p[0].name);
    try std.testing.expect(p[0].dir == .input and p[0].msb == 3 and p[0].lsb == 0 and !p[0].scalar and !p[0].integer);
    try std.testing.expectEqual(Program.Ty.int(4, false), p[0].ty);
    try std.testing.expectEqualStrings("b", p[1].name);
    try std.testing.expect(p[1].dir == .output and p[1].scalar and !p[1].integer);
    try std.testing.expectEqualStrings("c", p[2].name);
    try std.testing.expect(p[2].dir == .inout and p[2].scalar);
    try std.testing.expectEqualStrings("n", p[3].name);
    try std.testing.expect(p[3].dir == .output and p[3].integer and !p[3].scalar and p[3].msb == 31 and p[3].lsb == 0);
    try std.testing.expectEqual(Program.Ty.int(32, true), p[3].ty);
    for (p, 0..) |x, k| for (p[0..k]) |y| try std.testing.expect(x.slot != y.slot);
    try std.testing.expectEqualStrings("module top", src[lowered.top_at..][0.."module top".len]);
}

test "§12.2 the backends' tables: one spec per (module, parameters), each scope's spec, each slot's declared name and offset, each process's offset" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const src =
        \\module top; wire w; reg r;
        \\  sub #(.P(1)) a(.x(w)); sub #(.P(1)) b(.x(w)); sub #(.P(2)) c(.x(w));
        \\  initial r = 0; assign w = r;
        \\endmodule
        \\module sub(x); parameter P = 0; input x; reg [P:0] q; always @(x) q = x; endmodule
        \\
    ;
    const lowered = try lowerSource(arena_state.allocator(), src, false);
    const p = &lowered.program;
    // Three specs, by hand: top; sub with P = 1 (a and b share it); sub with P = 2.
    const s = lowered.specs;
    try std.testing.expectEqual(@as(usize, 3), s.len);
    try std.testing.expectEqualStrings("top", s[0].module);
    try std.testing.expectEqual(@as(usize, 0), s[0].ports.len);
    for (s[1..]) |x| {
        try std.testing.expectEqualStrings("sub", x.module);
        try std.testing.expectEqual(@as(usize, 1), x.ports.len);
        try std.testing.expectEqualStrings("x", x.ports[0].name);
        try std.testing.expect(x.ports[0].dir == .input);
    }
    try std.testing.expect(s[1].key.params != s[2].key.params);
    try std.testing.expectEqual(p.scopes.len, lowered.scope_spec.len);
    const want = [_]struct { []const u8, u32 }{ .{ "top", 0 }, .{ "a", 1 }, .{ "b", 1 }, .{ "c", 2 } };
    for (want) |w| {
        var found = false;
        for (p.scopes, lowered.scope_spec) |sc, spec| if (std.mem.eql(u8, p.str(sc.name), w[0])) {
            try std.testing.expectEqual(w[1], spec);
            found = true;
        };
        try std.testing.expect(found);
    }
    // Every declared slot carries its name and its declaration's offset:
    // `r` once, `q` once per instance.
    try std.testing.expectEqual(p.slots.len, lowered.slot_names.len);
    var qs: u32 = 0;
    var rs: u32 = 0;
    for (lowered.slot_names, lowered.slot_at) |nm, at| {
        if (std.mem.eql(u8, nm, "q")) qs += 1;
        if (std.mem.eql(u8, nm, "r")) rs += 1;
        if (nm.len != 0 and at != digital.none) try std.testing.expectEqualStrings(nm, src[at..][0..nm.len]);
    }
    try std.testing.expectEqual(@as(u32, 3), qs);
    try std.testing.expectEqual(@as(u32, 1), rs);
    // Processes: one `initial`, three `always` (one per instance), one
    // continuous driver, at its value `r`.
    var initials: u32 = 0;
    var always: u32 = 0;
    var drivers: u32 = 0;
    for (lowered.proc_sites) |ps| {
        try std.testing.expect(ps.pc < p.insts.len);
        if (std.mem.startsWith(u8, src[ps.at..], "initial")) initials += 1;
        if (std.mem.startsWith(u8, src[ps.at..], "always")) always += 1;
        if (std.mem.startsWith(u8, src[ps.at..], "r;")) drivers += 1;
    }
    try std.testing.expectEqual(@as(u32, 1), initials);
    try std.testing.expectEqual(@as(u32, 3), always);
    try std.testing.expectEqual(@as(u32, 1), drivers);
}

test "§12.2/A.1.3/§5.5 the netlist tables: each slot's scope and declared range, each scope's instance, each instance's ports and spec, a port's header position, a spec's defaults" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    // By hand: `leaf(a, , , y)` puts y at position 4; `d` has no override,
    // `e` a `#(2)` and `f` a defparam; `NIB - 4'd4` is 4 bits wide (§5.5:
    // self-determined, max(4, 4)), so 3 - 4 is 4'hf and `u` is [15:0].
    const src =
        \\module top; wire i, o1, o2, o3; wire [-2:5] asc; wire [4:-3] desc;
        \\  localparam NIB = 4'd3; wire [NIB - 4'd4 : 0] u;
        \\  leaf d(i, , , o1); leaf #(2) e(i, , , o2); leaf f(i, , , o3);
        \\  defparam f.P = 3;
        \\endmodule
        \\module leaf(a, , , y); parameter P = 1; input a; output y; reg [P:0] r; assign y = a; endmodule
        \\
    ;
    const lowered = try lowerSource(arena_state.allocator(), src, false);
    const p = &lowered.program;
    try std.testing.expectEqual(p.slots.len, lowered.slot_scope.len);
    try std.testing.expectEqual(p.slots.len, lowered.slot_msb.len);
    try std.testing.expectEqual(p.slots.len, lowered.slot_lsb.len);
    try std.testing.expectEqual(p.scopes.len, lowered.scope_instance.len);
    // Ranges as declared, reversed and negative ones kept.
    const asc = try slotNamed(&lowered, "asc");
    try std.testing.expect(lowered.slot_msb[asc] == -2 and lowered.slot_lsb[asc] == 5);
    const desc = try slotNamed(&lowered, "desc");
    try std.testing.expect(lowered.slot_msb[desc] == 4 and lowered.slot_lsb[desc] == -3);
    const u = try slotNamed(&lowered, "u");
    try std.testing.expect(lowered.slot_msb[u] == 15 and lowered.slot_lsb[u] == 0);
    try std.testing.expectEqual(Program.Ty.int(16, false), p.slots.items(.ty)[u]);
    // `top`'s slots are in the root scope, row 0 of instance 0.
    try std.testing.expectEqual(@as(u32, 0), lowered.slot_scope[asc]);
    try std.testing.expectEqual(@as(u32, 0), lowered.scope_instance[0]);
    // Instances in `Zcu.instances` order: top, d, e, f.
    try std.testing.expectEqual(@as(usize, 4), lowered.instance_ports.len);
    try std.testing.expectEqual(@as(usize, 4), lowered.instance_spec.len);
    for (lowered.instance_ports[1..]) |ports| {
        try std.testing.expectEqual(@as(usize, 2), ports.len);
        try std.testing.expectEqual(@as(u32, 1), ports[0].position);
        try std.testing.expectEqualStrings("y", ports[1].name);
        try std.testing.expectEqual(@as(u32, 4), ports[1].position);
    }
    // Each leaf's `r` sits in its own instance's scope.
    for (p.slots.items(.ty), 0..) |_, k| if (std.mem.eql(u8, lowered.slot_names[k], "r")) {
        const inst = lowered.scope_instance[lowered.slot_scope[k]];
        try std.testing.expect(inst >= 1 and inst <= 3);
    };
    // Specs: top, leaf P=1 (d: defaults), leaf P=2 (e), leaf P=3 (f).
    const spec = lowered.specs;
    try std.testing.expectEqual(@as(usize, 4), spec.len);
    try std.testing.expect(spec[lowered.instance_spec[0]].defaults);
    try std.testing.expect(spec[lowered.instance_spec[1]].defaults);
    try std.testing.expect(!spec[lowered.instance_spec[2]].defaults);
    try std.testing.expect(!spec[lowered.instance_spec[3]].defaults);
}

test "§12.7 a task name is searched for in the enclosing instances, and a name no root declares is refused" {
    // Provenance: P7 harvest, old-final:lib/sim/digital/compile.zig:456 (the old
    // engine's case). Oracle: IEEE 1364-2005 §12.7 "continues to search
    // higher level modules until found" (ivtest sv_task_call_instance_lookup);
    // each root is its own top, so the search ends there.
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const lowered = try lowerSource1364(a,
        \\module c; initial t; endmodule
        \\module m; task t; $display("%m"); endtask c u(); endmodule
    );
    try std.testing.expectEqualStrings("m.t\n", try transcript(a, &lowered.program));
    _ = try rejection1364(a, "module a; initial t; endmodule module b; initial t; endmodule");
}

test "§10.4.5 a constant function's disable of its own named block ends the block" {
    // Provenance: P7 harvest, old-final:lib/sim/digital/elab.zig:948 and
    // old-final:lib/sim/digital/compile.zig:514 (the old engine's cases). Oracle:
    // iverilog -g2005 prints 8 and 4 (ivtest constfunc9/10's form): §11
    // `disable` ends the innermost enclosing block of that name, and a
    // `disable loop` inside the loop body continues with the next iteration.
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    for ([_]struct { []const u8, []const u8 }{
        .{
            \\module m;
            \\  function [31:0] g(input [5:0] x);
            \\  begin : body
            \\    g = 1;
            \\    while (1) begin : loop
            \\      if (x == 0) disable body;
            \\      g = 2 * g;
            \\      x = x - 1;
            \\      disable loop;
            \\      g = 0;
            \\    end
            \\  end
            \\  endfunction
            \\  localparam q = g(3);
            \\  initial $display("%0d", q);
            \\endmodule
            ,
            "8\n",
        },
        .{
            \\module top;
            \\function integer f; input integer a; begin : b begin : b f = a; disable b; f = 0; end f = f + 1; end endfunction
            \\parameter P = f(3);
            \\initial $display("%0d", P);
            \\endmodule
            ,
            "4\n",
        },
    }) |c| {
        const src, const want = c;
        const lowered = try lowerSource1364(a, src);
        try std.testing.expectEqualStrings(want, try transcript(a, &lowered.program));
    }
}

test "IEEE 1364-2005 §3.7.1 a defparam names an escaped parameter whose name holds a `.`" {
    // Provenance: P7 harvest, tests/unit/sim_digital_tests.zig:390 and :394
    // (the old engine printed 7 for both). Oracle: §3.7.1 an escaped
    // identifier's characters are its name, `.` included, so `\$4.n ` is one
    // segment of the path, not a scope `$4` and a parameter `n`.
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    for ([_][]const u8{
        "module m; parameter \\$4.n  = 1; initial #1 $display(\"%0d\", \\$4.n ); endmodule\nmodule top; m u (); defparam u.\\$4.n  = 7; endmodule\n",
        "module m; parameter \\a.n  = 1; initial #1 $display(\"%0d\", \\a.n ); endmodule\nmodule top; m \\b[0]  (); defparam \\b[0] .\\a.n  = 7; endmodule\n",
    }) |src| {
        const lowered = try lowerSource1364(a, src);
        try std.testing.expectEqualStrings("7\n", try transcript(a, &lowered.program));
    }
}

test "§10.4.5 a parameter's late value calls a function reading a name that is neither its own nor a parameter: rejected" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const why = try rejection1364(arena_state.allocator(),
        \\module top;
        \\  reg r;
        \\  function integer f; input a; begin f = a + r; end endfunction
        \\  parameter integer p = f(1);
        \\  initial $display(p);
        \\endmodule
    );
    try std.testing.expect(std.mem.indexOf(u8, why.text, "constant function") != null);
}

test "§5.2.1 a part-select bound with an x bit is rejected (native_wide_index_bound_limit)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const why = try rejection1364(arena_state.allocator(),
        \\module top;
        \\  localparam [3:0] m = 4'bx001;
        \\  reg [15:0] v;
        \\  initial v[m:0] = 1;
        \\endmodule
    );
    try std.testing.expect(std.mem.indexOf(u8, why.text, "x or z") != null);
}

test "VAMS-2023 §6.5.7.1 a port and the net connected to it of different sizes is rejected (port_width_mismatch_vams)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const why = try rejection1364(arena_state.allocator(),
        \\module m(y); output y; wire [1:0] y; endmodule
        \\module top; wire y; m u(y); endmodule
    );
    try std.testing.expect(std.mem.indexOf(u8, why.text, "6.5.7.1") != null);
}

test "§19.8 a `timescale written inside a module is rejected (timescale_inside_module)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const why = try rejection1364(arena_state.allocator(),
        \\module top;
        \\`timescale 1ns/1ps
        \\endmodule
    );
    try std.testing.expect(std.mem.indexOf(u8, why.text, "outside a module") != null);
}

test "§12.4.3 an unnamed generate block's `genblk<n>` name is unreachable by a hierarchical name" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const why = try rejection1364(arena_state.allocator(),
        \\module top;
        \\  if (1) begin
        \\    wire w;
        \\  end
        \\  initial $display(genblk1.w);
        \\endmodule
    );
    try std.testing.expect(std.mem.indexOf(u8, why.text, "undeclared instance") != null);
}

test "§3.7.3 an escaped name enabled as an undeclared task is quoted as written" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const why = try rejection1364(arena_state.allocator(),
        \\module top;
        \\  initial \$foo ;
        \\endmodule
    );
    try std.testing.expect(std.mem.indexOf(u8, why.text, "$foo") != null);
}

test "VAMS §9.2 Table 9-12: $temperature is supported in the digital context, which VerA's digital engine does not run" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const why = try rejection1364(arena_state.allocator(),
        \\module top;
        \\  initial $display($temperature);
        \\endmodule
    );
    try std.testing.expect(std.mem.indexOf(u8, why.text, "9-12") != null);
}

test "§18.3.1 a $dumpports scope named twice is rejected (dumpports_duplicate_scope)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const why = try rejection1364(arena_state.allocator(),
        \\module top;
        \\  initial $dumpports(top, top);
        \\endmodule
    );
    try std.testing.expect(std.mem.indexOf(u8, why.text, "unique") != null);
}

/// `src` run straight through (the oracle, never saved) and run again one
/// event tick at a time, saved, checked against `snapshot.bound` and
/// loaded after every tick: the two transcripts must be equal.
fn snapshotRun(src: []const u8) !void {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    errdefer std.debug.print("snapshotRun failed on:\n{s}\n", .{src});
    const lowered = try lowerSource1364(a, src);
    const p = &lowered.program;
    const cap = try std_sim.snapshot.bound(std.testing.allocator, p);
    var want: std.Io.Writer.Allocating = .init(a);
    var straight: std_sim.State = try .init(a, p, &want.writer);
    try std_sim.Interp.run(&straight);
    var got: std.Io.Writer.Allocating = .init(a);
    var s: std_sim.State = try .init(a, p, &got.writer);
    var bytes: std.Io.Writer.Allocating = .init(a);
    var ticks: u32 = 0;
    while (s.scheduler.peekTime()) |k| : (ticks += 1) {
        try std.testing.expect(ticks < 10_000);
        _ = try std_sim.Interp.runUntil(&s, k);
        if (s.scheduler.phase == .stopped) break;
        bytes.clearRetainingCapacity();
        try std_sim.snapshot.save(&s, &bytes.writer);
        try std.testing.expect(bytes.written().len <= cap);
        s = try std_sim.snapshot.load(a, p, &got.writer, bytes.written());
    }
    try std.testing.expect(ticks > 1);
    try std.testing.expectEqualStrings(want.written(), got.written());
}

test "std_sim.snapshot: a run saved and loaded at every tick prints what the run straight through prints, each boundary within bound" {
    // Oracle: the same program run straight through (L15b, DG-D). One
    // source per family of `State` fields.
    // scheduler, susps, terms, rows
    try snapshotRun(
        \\module top; reg clk; reg [3:0] q, d;
        \\  initial begin clk = 0; d = 3; q = 0; end
        \\  always #5 clk = ~clk;
        \\  always @(posedge clk) begin q <= d; d <= d + 1; $display("%0t q=%0d", $time, q); end
        \\  initial #47 $finish;
        \\endmodule
    );
    // monitor, time_format
    try snapshotRun(
        \\`timescale 1ns/1ps
        \\module top; reg [3:0] q;
        \\  initial begin $timeformat(-9, 2, " ns", 10); $monitor("%t q=%0d", $realtime, q); q = 0; #3 q = 1; #4 q = 2; end
        \\endmodule
    );
    // random_seed
    try snapshotRun(
        \\module top; integer seed, r;
        \\  initial begin seed = 7; r = $random(seed); $display("%0d", r); #1 r = $random(seed); $display("%0d", r); end
        \\endmodule
    );
    // counters
    try snapshotRun(
        \\module top; reg clk;
        \\  initial begin clk = 0; forever #2 clk = ~clk; end
        \\  initial begin repeat (3) @(posedge clk); $display("third at %0t", $time); $finish; end
        \\endmodule
    );
    // holds (intra-assignment delays)
    try snapshotRun(
        \\module top; reg a, b, q, d;
        \\  initial begin b = 1; d = 1; q <= #2 d; a = #1 b; $display("%0t a=%b", $time, a); #3 $display("%0t q=%b", $time, q); end
        \\endmodule
    );
    // joins
    try snapshotRun(
        \\module top;
        \\  initial begin fork #3 $display("a %0t", $time); #1 $display("b %0t", $time); join $display("joined %0t", $time); end
        \\endmodule
    );
    // acts, resident
    try snapshotRun(
        \\module top;
        \\  task automatic down(input integer n); begin #1 $display("n=%0d at %0t", n, $time); if (n > 0) down(n - 1); end endtask
        \\  initial down(3);
        \\endmodule
    );
    // holds_by_slot
    try snapshotRun(
        \\module top; reg r;
        \\  initial begin r = 0; #1 force r = 1; #1 r = 0; $display("%0t r=%b", $time, r); #1 release r; r = 0; #1 $display("%0t r=%b", $time, r); end
        \\endmodule
    );
    // queues
    try snapshotRun(
        \\module top; integer st, job, info;
        \\  initial begin
        \\    $q_initialize(1, 1, 4, st);
        \\    $q_add(1, 5, 6, st);
        \\    #1 $q_remove(1, job, info, st);
        \\    $display("%0d %0d %0d", job, info, st);
        \\  end
        \\endmodule
    );
    // capacitive, decay_event
    try snapshotRun(
        \\module top; reg en, d; trireg (small) #(0, 0, 5) t;
        \\  bufif1 g(t, d, en);
        \\  initial begin en = 1; d = 1; #1 en = 0; #2 $display("%0t t=%b", $time, t); #6 $display("%0t t=%b", $time, t); end
        \\endmodule
    );
    // drv_trans
    try snapshotRun(
        \\module top; reg a; wire #(2, 3) w = a;
        \\  initial begin a = 0; #4 a = 1; #1 $display("%0t w=%b", $time, w); #3 $display("%0t w=%b", $time, w); end
        \\endmodule
    );
}

test "W1153: arguments left over blame the first leftover, a format short of arguments blames the format" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const src =
        \\module top;
        \\  reg [8*8:1] s;
        \\  reg [8*5:1] fmt;
        \\  initial begin
        \\    fmt = "%0d";
        \\    $sformat(s, fmt, 1, 22);
        \\    fmt = "%h+%h";
        \\    $sformat(s, fmt, 4'hc);
        \\  end
        \\endmodule
    ;
    const lowered = try lowerSource1364(a, src);
    var out: std.Io.Writer.Allocating = .init(a);
    var st: std_sim.State = try .init(a, &lowered.program, &out.writer);
    try std_sim.Interp.run(&st);
    try std.testing.expectEqual(@as(usize, 2), st.diags.items.len);
    try std.testing.expectEqual(@as(u32, @intCast(std.mem.indexOf(u8, src, "22").?)), lowered.pc_sites[st.diags.items[0].at]);
    try std.testing.expectEqual(@as(u32, @intCast(std.mem.indexOf(u8, src, "fmt, 4'hc").?)), lowered.pc_sites[st.diags.items[1].at]);
}

test "§3.8: an attribute value naming a variable is rejected at the value on a process, a declaration and an instance" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const rows = [_][]const u8{
        "module m; integer N; (* a = N *) initial $display(N); endmodule",
        "module m; integer N; (* a = N *) always @(N) ; endmodule",
        "module m; integer N; (* a = N *) reg r; endmodule",
        "module c; endmodule module m; integer N; (* a = N *) c u(); endmodule",
    };
    for (rows) |src| {
        const why = try rejection1364(a, src);
        try std.testing.expectEqualStrings("§3.8: an attribute value must be a constant expression", why.text);
        try std.testing.expectEqual(@as(u32, @intCast(std.mem.indexOf(u8, src, "= N *)").? + 2)), why.at);
    }
    _ = try lowerSource1364(a, "module m; parameter P = 1; (* a = P + 1 *) initial $finish; endmodule");
    _ = try lowerSource1364(a, "module m; (* a = nowhere *) initial $finish; endmodule");
}

test "§18.3.1: a literal file_pathname given to two $dumpports calls is rejected at the second, before the run" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const src =
        \\module dev(a, y); input a; output y; assign y = ~a; endmodule
        \\module top;
        \\  reg a; wire y, w;
        \\  dev u(a, y);
        \\  dev v(a, w);
        \\  initial begin
        \\    $dumpports(u, "same.evcd");
        \\    $dumpports(v, "same.evcd");
        \\  end
        \\endmodule
    ;
    const why = try rejection1364(a, src);
    try std.testing.expectEqualStrings("§18.3.1: the same file_pathname shall not be given to two $dumpports calls", why.text);
    try std.testing.expectEqual(@as(u32, @intCast(std.mem.lastIndexOf(u8, src, "\"same.evcd\"").?)), why.at);
    const other = try std.mem.replaceOwned(u8, a, src, "(v, \"same.evcd\")", "(v, \"other.evcd\")");
    _ = try lowerSource1364(a, other);
}

test "§18.3.1: one $dumpports call in a task inlined at two enables is one call, not two" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    _ = try lowerSource1364(arena_state.allocator(),
        \\module dev(a, y); input a; output y; assign y = ~a; endmodule
        \\module top;
        \\  reg a; wire y;
        \\  dev u(a, y);
        \\  task dump; begin #1 $dumpports(u, "t.evcd"); end endtask
        \\  initial begin a = 0; if (a) dump; else dump; end
        \\endmodule
    );
}

test "§18.3.1 a $dumpports scope naming a variable is rejected (dumpports_variable_scope)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const why = try rejection1364(arena_state.allocator(),
        \\module top;
        \\  reg r;
        \\  initial $dumpports(r, "f.vcd");
        \\endmodule
    );
    try std.testing.expect(std.mem.indexOf(u8, why.text, "not variables") != null);
}

test "dlower T3: a $readmemb's file name argument is pc_sites' blame, not the call (readmem.zig:381's W1150/W1156/W1157)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const src =
        \\module top;
        \\  reg [7:0] mem[0:3];
        \\  initial $readmemb("data.mem", mem);
        \\endmodule
    ;
    const lowered = try lowerSource1364(a, src);
    const row = try oneTask(&lowered.program, .readmem);
    const want: u32 = @intCast(std.mem.indexOf(u8, src, "\"data.mem\"").?);
    try std.testing.expectEqual(want, lowered.pc_sites[row.pc]);
}

test "dlower T3: a $swrite's format argument is pc_sites' blame, not the call (display.zig:485's W1153)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const src =
        \\module top;
        \\  reg [8*8-1:0] outstr;
        \\  initial $swrite(outstr, "hello %d", 1);
        \\endmodule
    ;
    const lowered = try lowerSource1364(a, src);
    const row = try oneTask(&lowered.program, .swrite);
    const want: u32 = @intCast(std.mem.indexOf(u8, src, "\"hello %d\"").?);
    try std.testing.expectEqual(want, lowered.pc_sites[row.pc]);
}

test "dlower T3: a $fdisplay's descriptor argument is pc_sites' blame, not the call (files.zig's W1154)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const src =
        \\module top;
        \\  integer fd;
        \\  initial $fdisplay(fd, "hi");
        \\endmodule
    ;
    const lowered = try lowerSource1364(a, src);
    const row = try oneTask(&lowered.program, .fshow);
    const want: u32 = @intCast(std.mem.indexOf(u8, src, "$fdisplay(").? + "$fdisplay(".len);
    try std.testing.expectEqual(want, lowered.pc_sites[row.pc]);
}

test "dlower T3: the first $dist_uniform call in a statement is pc_sites' blame (sysfn.zig's dist_site, the old engine's own call-site convention)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const src =
        \\module top;
        \\  integer seed;
        \\  reg [31:0] r;
        \\  initial r = $dist_uniform(seed, 0, 10);
        \\endmodule
    ;
    const lowered = try lowerSource1364(a, src);
    try std.testing.expect(lowered.program.insts.len > 0);
    const want: u32 = @intCast(std.mem.indexOf(u8, src, "$dist_uniform(").?);
    try std.testing.expectEqual(want, lowered.pc_sites[0]);
}

test "dlower T3: a timing check's Program.Check.name is W1199's quoted text, old-final:lib/sim/digital's own words ($width in top)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const src =
        \\module top(clk);
        \\  input clk;
        \\  specify
        \\    $width(posedge clk, 2);
        \\  endspecify
        \\endmodule
    ;
    const lowered = try lowerSource1364(a, src);
    try std.testing.expectEqual(@as(usize, 1), lowered.program.checks.len);
    const got = lowered.program.str(lowered.program.checks[0].name);
    try std.testing.expectEqualStrings("`$width` in top", got);
}

test "dlower T3: a $sdf_annotate's pc_sites blame is its own name token, not the call's `(` (sdf.zig's E1102, the old engine's own convention)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const src =
        \\module top;
        \\  initial $sdf_annotate("missing.sdf");
        \\endmodule
    ;
    const lowered = try lowerSource1364(a, src);
    const row = try oneTask(&lowered.program, .sdf);
    const want: u32 = @intCast(std.mem.indexOf(u8, src, "$sdf_annotate(").?);
    try std.testing.expectEqual(want, lowered.pc_sites[row.pc]);
}

test "dlower T3: a $dumpvars statement's pc_sites blame is its own name token, not the call's `(` (vcd.zig's run-time E1100, the old engine's own convention)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const src =
        \\module top;
        \\  reg r;
        \\  initial $dumpvars(0, r);
        \\endmodule
    ;
    const lowered = try lowerSource1364(a, src);
    const row = try oneTask(&lowered.program, .dump);
    const want: u32 = @intCast(std.mem.indexOf(u8, src, "$dumpvars(").?);
    try std.testing.expectEqual(want, lowered.pc_sites[row.pc]);
}

test "dlower T3: a $sformat blames arg 1, the format argument, even when it is a dynamic (non-literal) variable (old's \"too few\" sub-case blames the format expression itself regardless of whether it is a literal; only \"too many\" is run-time text one static byte cannot reproduce, and the override is no worse than the default there either)" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const src =
        \\module top;
        \\  reg [8*8:1] s, fmt;
        \\  initial begin
        \\    fmt = "%0d";
        \\    $sformat(s, fmt, 1);
        \\  end
        \\endmodule
    ;
    const lowered = try lowerSource1364(a, src);
    const row = try oneTask(&lowered.program, .swrite);
    const call = std.mem.indexOf(u8, src, "$sformat(").?;
    const want: u32 = @intCast(std.mem.indexOfPos(u8, src, call, "fmt").?);
    try std.testing.expectEqual(want, lowered.pc_sites[row.pc]);
}

test "IEEE 1364-2005 §15.3.6 a $nochange with a negative end edge offset is E1149, not an uncoded refusal" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const why = try rejection1364(arena_state.allocator(),
        \\module t;
        \\  reg clk, d;
        \\  specify
        \\    $nochange(posedge clk, d, 0, -1);
        \\  endspecify
        \\  initial begin clk = 0; d = 0; #5 clk = 1; #5 $finish; end
        \\endmodule
    );
    try std.testing.expectEqual(vams.Diag.Code.E1149, why.code);
}

test "§15.5.3: with negative timing on, a shared delayed reference detects a violation late" {
    // Oracle: old-final:lib/sim/digital/tchk.zig's test of the same name, source and
    // both transcripts copied. Its derivation: `$setuphold(posedge clk, d,
    // -2, 5, na)` needs clk's one delayed signal at least 2 ticks (1 more for
    // the margin) after d's, so the second check, `$setuphold(posedge clk, e,
    // 3, 3, nb)`, sees e's change at 99 against clk's edge at 100 only at the
    // delayed edge, after 101. With the option off the limit is 0 and the
    // violation is at 100.
    const src =
        \\`timescale 1ns/1ns
        \\module c(input clk, input d, input e);
        \\  reg na, nb;
        \\  initial #1 begin na = 0; nb = 0; end
        \\  specify
        \\    $setuphold(posedge clk, d, -2, 5, na);
        \\    $setuphold(posedge clk, e, 3, 3, nb);
        \\  endspecify
        \\endmodule
        \\module t;
        \\  reg clk = 0, d = 0, e = 0;
        \\  c u(clk, d, e);
        \\  initial begin
        \\    #99 e = 1;
        \\    #1 clk = 1;
        \\    #1 $display("%0d %b %b", $time, u.na, u.nb);
        \\    #39 $display("%0d %b %b", $time, u.na, u.nb);
        \\  end
        \\endmodule
        \\
    ;
    for ([_]struct { on: bool, want: []const u8 }{
        .{ .on = true, .want = "101 0 0\n140 0 1\n" },
        .{ .on = false, .want = "101 0 1\n140 0 1\n" },
    }) |case| {
        var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
        defer arena.deinit();
        const a = arena.allocator();
        const lowered = try lowerSource1364With(a, src, .{ .sources = &.{}, .negative_timing = case.on });
        try std.testing.expectEqualStrings(case.want, try transcript(a, &lowered.program));
        try std.testing.expectEqual(@as(usize, 0), lowered.tchk_relaxed.len);
    }
}

test "§15.5.1: limits no delays can meet relax the most negative to 0 (W1162), as if written 0" {
    // Oracle: §15.5.1 "changing the smallest negative limit value to 0", and
    // the design with the negative limit written 0 (option off) as its
    // transcript: S + H = -5 + 2 < 0, so no delay pair meets both limits;
    // and -3 + 3 = 0, limits that meet exactly: delays put the window's two
    // ends on one tick, which §15.5.1 a)'s exclusive end points leave empty,
    // so the solve's one-tick margin rejects it too (the old
    // tchk_build.solveNegative's answer).
    const body =
        \\`timescale 1ns/1ns
        \\module c(input clk, input d);
        \\  reg n;
        \\  initial #1 n = 0;
        \\  specify
        \\    $setuphold(posedge clk, d, `SETUP, `HOLD, n);
        \\  endspecify
        \\endmodule
        \\module t;
        \\  reg clk = 0, d = 0;
        \\  c u(clk, d);
        \\  initial begin
        \\    #10 d = 1;
        \\    #1 clk = 1;
        \\    #1 d = 0;
        \\    #5 $display("%0d %b", $time, u.n);
        \\  end
        \\endmodule
        \\
    ;
    for ([_][]const u8{ "`define SETUP -5\n`define HOLD 2\n", "`define SETUP -3\n`define HOLD 3\n" }, [_][]const u8{ "`define SETUP 0\n`define HOLD 2\n", "`define SETUP 0\n`define HOLD 3\n" }) |limits, written| {
        var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
        defer arena.deinit();
        const a = arena.allocator();
        const on = try lowerSource1364With(a, try std.mem.concat(a, u8, &.{ limits, body }), .{ .sources = &.{}, .negative_timing = true });
        const zero = try lowerSource1364With(a, try std.mem.concat(a, u8, &.{ written, body }), .{ .sources = &.{} });
        try std.testing.expectEqualSlices(u32, &.{0}, on.tchk_relaxed);
        try std.testing.expectEqualStrings(try transcript(a, &zero.program), try transcript(a, &on.program));
    }
}

// G-D3/G-D5 (conformance ivtest rows). Oracle: each design's own
// self-check as ivtest's gold and the old `vera` print it.

test "a top parameter and a child instance intern their names on the Zcu's allocator, not the lowering's arena (ivtest pr2913927 freed with the wrong one)" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    try std.testing.expectEqualStrings("3 1\n", try run1364(arena.allocator(),
        \\module kid(o); output o; assign o = 1'b1; endmodule
        \\module top; parameter p = 3; wire w; kid k(w); initial #1 $display("%0d %b", p, w); endmodule
    ));
}

test "IEEE 1364-2005 §10.2.3 a task formal completing an earlier `real x` is bound at it (ivtest task_nonansi_real2 crashed)" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    try std.testing.expectEqualStrings("1\n", try run1364(arena.allocator(),
        \\module top;
        \\  task t; real x; input x; $display("%0d", x == 1.25); endtask
        \\  initial t(1.25);
        \\endmodule
    ));
}

test "IEEE 1364-2005 §12.3.3 a task's second `input x` is a duplicate (ivtest task_nonansi_fail1 crashed)" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    const why = try rejection1364(arena.allocator(),
        \\module top;
        \\  task t; input x; input x; $display("x"); endtask
        \\  reg y;
        \\  initial t(y, y);
        \\endmodule
    );
    try std.testing.expectEqualStrings("duplicate digital variable", why.text);
}

test "IEEE 1364-2005 §12.2.1 a defparam below an instance in a generate loop resolves (ivtest pr2909414 hit an assert)" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    try std.testing.expectEqualStrings("ff\n", try run1364(arena.allocator(),
        \\module sub2(o); parameter w = 4; output [w-1:0] o; assign o = {w{1'b1}}; endmodule
        \\module sub1; wire [7:0] v; sub2 s2(v); defparam s2.w = 8; initial #1 $display("%h", v); endmodule
        \\module top; genvar i; for (i = 0; i < 1; i = i + 1) begin sub1 s1(); end endmodule
    ));
}

test "IEEE 1364-2005 §3.5.1 an unsized literal wider than 32 bits keeps its digits' bits in a parameter (ivtest pr2913927)" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    try std.testing.expectEqualStrings("ffffffffffff 1 x\n", try run1364(arena.allocator(),
        \\module top;
        \\  parameter big = 'hffffffffffff;
        \\  integer i;
        \\  initial begin i = 48; $display("%h %b %b", big, big[40], big[i]); end
        \\endmodule
    ));
}

test "IEEE 1364-2005 §12.1.2 an instance array element's `output reg` drives its own bit of the connection (ivtest ga_mod2, pr1353345, pr1581580)" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    try std.testing.expectEqualStrings("10\n01\n", try run1364(arena.allocator(),
        \\module dff(output reg q, input d, input c); always @(posedge c) q <= d; endmodule
        \\module top;
        \\  reg c; reg [1:0] d; wire [1:0] q;
        \\  dff u[1:0] (q, d, c);
        \\  initial begin
        \\    c = 0; d = 2'b10; #1 c = 1; #1 $display("%b", q);
        \\    c = 0; d = 2'b01; #1 c = 1; #1 $display("%b", q);
        \\  end
        \\endmodule
    ));
}

test "IEEE 1364-2005 §9.7.2 `@(array[j])` with an automatic `j` waits on the element each activation's own `j` names (ivtest automatic_task3)" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    try std.testing.expectEqualStrings("3 woke 1 0\n3 woke 2 0\n5 again 1 0\n5 again 2 0\n7 woke 1 1\n7 woke 2 1\n9 again 1 1\n9 again 2 1\n", try run1364(arena.allocator(),
        \\module top;
        \\  reg [7:0] array[3:0];
        \\  task automatic t; input integer k; integer j;
        \\    for (j = 0; j < 2; j = j + 1) begin
        \\      @(array[j]) $display("%0t woke %0d %0d", $time, k, j);
        \\      @(array[j]) $display("%0t again %0d %0d", $time, k, j);
        \\    end
        \\  endtask
        \\  initial t(1);
        \\  initial #1 t(2);
        \\  initial begin #3 array[0] = 1; #2 array[0] = 2; #2 array[1] = 1; #2 array[1] = 2; end
        \\endmodule
    ));
}

test "IEEE 1364-2005 §12.2 a 64-bit signed parameter folds at its own width: minimum / -1 wraps (ivtest br_gh199b)" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    try std.testing.expectEqualStrings("8000000000000000 0000000000000000\n", try run1364(arena.allocator(),
        \\module top;
        \\  localparam signed [63:0] n = 64'h8000_0000_0000_0000;
        \\  localparam signed [63:0] d = 64'hFFFF_FFFF_FFFF_FFFF;
        \\  localparam signed [63:0] q = n / d;
        \\  localparam signed [63:0] m = n % d;
        \\  initial $display("%h %h", q, m);
        \\endmodule
    ));
}

test "IEEE 1364-2005 §10.4.5 a constant function reading its local array out of range gives x (ivtest br_gh674)" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    try std.testing.expectEqualStrings("1 -1 1 1\n", try run1364(arena.allocator(),
        \\module top;
        \\  function integer f(input integer idx);
        \\    reg [31:0] a[1:-1]; integer i;
        \\    begin for (i = -2; i <= 2; i = i + 1) a[i] = i; f = a[idx]; end
        \\  endfunction
        \\  localparam m2 = f(-2);
        \\  localparam m1 = f(-1);
        \\  localparam p1 = f(1);
        \\  localparam p2 = f(2);
        \\  initial $display("%0d %0d %0d %0d", m2 === 'bx, m1, p1, p2 === 'bx);
        \\endmodule
    ));
}

test "IEEE 1364-2005 §4.10.1 a parameter whose value reads itself is rejected (ivtest pr3061015c ran cleanly)" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    const why = try rejection1364(arena.allocator(),
        \\module top;
        \\  parameter real p = p + 1.0;
        \\  initial $display("%f", p);
        \\endmodule
    );
    try std.testing.expect(std.mem.indexOf(u8, why.text, "§4.10.1") != null);
}

test "§9.7.5 `@*` reads a task enable's arguments, through a `#` statement and an intra-assignment delay (pr2470181a, pr1008, br_gh277a)" {
    // Oracle: old-final:lib/sim/digital (vera --run) prints `0 1 1 1` for this source (2026-12-04).
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const lowered = try lowerSource1364(a,
        \\module t; reg a, b, c, d; reg y, z, w, v;
        \\  function f(input x); f = ~x; endfunction
        \\  task tk(input x); v = x; endtask
        \\  always @* y = f(a);
        \\  always @* begin #1; z = b; end
        \\  always @* w = #1 c;
        \\  always @* tk(d);
        \\  initial begin a = 0; b = 0; c = 0; d = 0; #5 a = 1; b = 1; c = 1; d = 1; #5 $display("%b %b %b %b", y, z, w, v); end
        \\endmodule
        \\
    );
    try std.testing.expectEqualStrings("0 1 1 1\n", try transcript(a, &lowered.program));
}

test "§4.3.1/§5.1.14 a bound or a replication count with an x bit, and an undeclared name in a bound: rejected as old-final:lib/sim/digital rejects them (br_gh1140a, pr1971662a, br961a)" {
    // Oracle: old-final:lib/sim/digital's messages for these sources (vera --run, 2026-12-04).
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const cases = [_]struct { src: []const u8, msg: []const u8 }{
        .{ .src = "module t; localparam integer P = 32'b01x; reg [P:0] r; endmodule\n", .msg = "a declaration bound cannot contain x or z" },
        .{ .src = "module t; parameter rep = 4'bx; reg [31:0] a; initial a = {rep{8'hab}}; endmodule\n", .msg = "replication count cannot contain X or Z" },
        .{ .src = "module t; function [w-1:0] f; input [w-1:0] z; f = z; endfunction endmodule\n", .msg = "undeclared digital variable" },
    };
    for (cases) |c| try std.testing.expectEqualStrings(c.msg, (try rejection1364(a, c.src)).text);
}

test "§12.4.2 a generate case and a loop generate condition the IEEE 1364 mode folds: a 64-bit operand, a constant function (br_gh345, test_12_04_02_4)" {
    // Oracle: old-final:lib/sim/digital (vera --run) prints these lines (2026-12-04).
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const lowered = try lowerSource1364(a,
        \\module t;
        \\  function [7:0] inc(input [7:0] x); inc = x + 1; endfunction
        \\  parameter [31:0] A = 8, B = 16;
        \\  case ({A, B})
        \\    {32'd8, 32'd16}: begin : g initial $display("wide"); end
        \\    default: begin : g initial $display("default"); end
        \\  endcase
        \\  case (inc(1))
        \\    2: begin : h initial #1 $display("fn"); end
        \\  endcase
        \\  genvar i;
        \\  for (i = 0; i < inc(1); i = i + 1) begin : l initial #2 $display("i=%0d", i); end
        \\endmodule
        \\
    );
    try std.testing.expectEqualStrings("wide\nfn\ni=0\ni=1\n", try transcript(a, &lowered.program));
}

test "a gate instance's name: before the instance, the enclosing scope's; after it, no value (gate_instance_reference_order, gate_instance_shadow_fail)" {
    // Oracle: old-final:lib/sim/digital (vera --run, 2026-12-04): `23 1`, and the rejection.
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const lowered = try lowerSource1364(a,
        \\module t; parameter i_g = 23;
        \\  if (1) begin : g wire out;
        \\    initial #1 $display("%0d %b", i_g, out);
        \\    and i_g(out, 1'b1, 1'b1);
        \\  end
        \\endmodule
        \\
    );
    try std.testing.expectEqualStrings("23 1\n", try transcript(a, &lowered.program));
    const why = try rejection1364(a,
        \\module t; integer i_g = 23;
        \\  if (1) begin : g wire out;
        \\    and i_g(out, 1'b1, 1'b1);
        \\    initial $display("%0d", i_g);
        \\  end
        \\endmodule
        \\
    );
    try std.testing.expectEqualStrings("undeclared digital variable", why.text);
}

test "§4.10.1 a parameter's value names only parameters declared before it; a specify parameter may name a later one (pr3061015b, specparam_specify_reference_order)" {
    // Oracle: old-final:lib/sim/digital (vera --run, 2026-12-04): the rejection, and `42`.
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const why = try rejection1364(a, "module t; parameter P = Q; parameter Q = 1; endmodule\n");
    try std.testing.expectEqualStrings("§4.10.1: a parameter's value is a constant expression of numbers and previously defined parameters, and this name is neither", why.text);
    const lowered = try lowerSource1364(a,
        \\module t;
        \\  specify specparam a = b + 1; specparam b = 41; endspecify
        \\  initial $display("%0d", a);
        \\endmodule
        \\
    );
    try std.testing.expectEqualStrings("42\n", try transcript(a, &lowered.program));
}

test "IEEE 1364-2005 §12.5 a hierarchical name's head naming a gate instance after it is undeclared, not the outer module instance (ivtest gate_instance_hierarchy_shadow_fail)" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    const why = try rejection1364(arena.allocator(),
        \\module m; parameter value = 23; endmodule
        \\module top;
        \\  m i_g();
        \\  if (1) begin : g
        \\    wire out;
        \\    and i_g(out, 1'b1, 1'b1);
        \\    initial $display("%0d", i_g.value);
        \\  end
        \\endmodule
    );
    try std.testing.expectEqualStrings("undeclared instance in a hierarchical reference", why.text);
}

test "IEEE 1364-2005 §8.5 a sequential UDP's initial value is an event at time 0 that an armed `always @(q)` sees (ivtest br_ml20190806a)" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    try std.testing.expectEqualStrings("0\n", try run1364(arena.allocator(),
        \\primitive latch(q, e, d);
        \\  output q; input e, d; reg q;
        \\  initial q = 1'b0;
        \\  table
        \\    1 1 : ? : 1;
        \\    1 0 : ? : 0;
        \\    0 ? : ? : -;
        \\  endtable
        \\endprimitive
        \\module top;
        \\  wire q; reg e, d, r;
        \\  latch u(q, e, d);
        \\  always @(q) r = q;
        \\  initial #1 $display("%b", r);
        \\endmodule
    ));
}

test "IEEE 1364-2005 §12.3.8 a port of another width than its net, used the other way, is coerced to inout (ivtest br_gh127c, br_gh127f)" {
    // Oracle: old-final:lib/sim/digital's elab.zig test of the same rule, iverilog's line.
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    try std.testing.expectEqualStrings("0010 1110 zz01 z11\n", try run1364(arena.allocator(),
        \\module lo(output [1:0] o, output signed [1:0] so, inout [1:0] io, input [1:0] ci);
        \\  assign o = 2'b10; assign so = 2'b10; assign io = 2'b01; assign ci = 2'b11;
        \\endmodule
        \\module top;
        \\  wire [3:0] o, so, io; wire [2:0] ci;
        \\  lo u(o, so, io, ci);
        \\  initial #1 $display("%b %b %b %b", o, so, io, ci);
        \\endmodule
    ));
}

test "IEEE 1364-2005 §12.3.8 an output port its module never drives carries its net's value in (ivtest br_gh127c)" {
    var arena: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena.deinit();
    try std.testing.expectEqualStrings("z1\n", try run1364(arena.allocator(),
        \\module copy(input [1:0] out, output [1:0] in); assign out = in; endmodule
        \\module top;
        \\  wire [0:0] i; wire [1:0] o;
        \\  assign i = 1'b1;
        \\  copy c(o, i);
        \\  initial #1 $display("%b", o);
        \\endmodule
    ));
}
