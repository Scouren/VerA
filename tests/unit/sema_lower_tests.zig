//! The analog lowering's spec examples (the old `old-final:src/analog` tests and
//! `Lower.Harness` cases, ported): a small module in; its `Air.Device`
//! tables, its codes, or its contribution values at chosen unknowns out.
//! Each expected table, code and value is derived by hand from the clause
//! it cites; the oracle over the corpus is `old-final:tests/differential/lower.zig`.
//!
//! Contents: tests only.

const std = @import("std");
const vams = @import("vams");
const Air = @import("air");
const Zcu = @import("sema").Zcu;
const Sema = @import("sema").Sema;
const Diag = vams.Diag;
const Vir = vams.Vir;
const locate = @import("sema").locate;

/// The natures and discipline every example declares (annex D's electrical).
const prelude =
    \\nature Voltage; access = V; units = "V"; abstol = 1e-6; endnature
    \\nature Current; access = I; units = "A"; abstol = 1e-12; endnature
    \\discipline electrical; potential Voltage; flow Current; enddiscipline
    \\
;

/// One lowering: its tables as text, its codes, and its body to run.
const Out = struct {
    arena: std.heap.ArenaAllocator,
    tables: []const u8,
    codes: []const Diag.Code,
    analysis: ?Sema.Analysis,
    zcu: *Zcu,
    vir: *vams.Vir,

    fn deinit(o: *Out) void {
        const gpa = std.testing.allocator;
        if (o.analysis) |*a| a.deinit(gpa);
        o.zcu.deinit();
        gpa.destroy(o.zcu);
        o.vir.deinit(gpa);
        gpa.destroy(o.vir);
        o.arena.deinit();
    }

    /// Contribution `k`'s resistive (`half` 0) or reactive (1) sum with the
    /// unknowns at `probes` and the parameters at their defaults.
    fn valueWith(o: *Out, k: usize, half: u1, probes: []const f64, sets: []const struct { []const u8, Air.interp.Value }) !f64 {
        const a = &o.analysis.?;
        const gpa = std.testing.allocator;
        var arena: std.heap.ArenaAllocator = .init(gpa);
        defer arena.deinit();
        const args = try arena.allocator().alloc(Air.interp.Value, a.device.params.len);
        for (args, a.device.params.items(.default)) |*x, d| x.* = switch (o.zcu.intern_pool.indexToKey(d)) {
            .float => |f| .{ .real = f },
            .int => |i| .{ .int = i.storage.small },
            else => unreachable, // the examples' defaults fold
        };
        for (sets) |set| {
            const row = for (a.device.params.items(.name), 0..) |n, i| {
                if (std.mem.eql(u8, o.zcu.intern_pool.stringToSlice(n), set[0])) break i;
            } else return error.TestUnexpectedResult;
            args[row] = set[1];
        }
        const finals = try arena.allocator().alloc(?Air.interp.Value, a.air.instructions.len);
        @memset(finals, null);
        var obs: Watch = .{ .finals = finals, .air = &a.air };
        _ = try Air.interp.run(arena.allocator(), a.air, &o.zcu.intern_pool, .{
            .args = args,
            .probes = probes,
            .loop_cap = 1000,
            .observe = .{ .ctx = &obs, .seen = Watch.seen },
            .calls = .{ .ctx = &obs, .value = Watch.call },
        });
        const slot = if (half == 0) a.device.contributions.items(.resist)[k] else a.device.contributions.items(.react)[k];
        const v = finals[@backingInt(slot)] orelse return 0;
        return v.real;
    }

    fn value(o: *Out, k: usize, half: u1, probes: []const f64) !f64 {
        const a = &o.analysis.?;
        const gpa = std.testing.allocator;
        var arena: std.heap.ArenaAllocator = .init(gpa);
        defer arena.deinit();
        const args = try arena.allocator().alloc(Air.interp.Value, a.device.params.len);
        for (args, a.device.params.items(.default)) |*x, d| x.* = switch (o.zcu.intern_pool.indexToKey(d)) {
            .float => |f| .{ .real = f },
            .int => |i| .{ .int = i.storage.small },
            else => unreachable, // the examples' defaults fold
        };
        const finals = try arena.allocator().alloc(?Air.interp.Value, a.air.instructions.len);
        @memset(finals, null);
        var obs: Watch = .{ .finals = finals, .air = &a.air };
        _ = try Air.interp.run(arena.allocator(), a.air, &o.zcu.intern_pool, .{
            .args = args,
            .probes = probes,
            .loop_cap = 1000,
            .observe = .{ .ctx = &obs, .seen = Watch.seen },
            .calls = .{ .ctx = &obs, .value = Watch.call },
        });
        const slot = if (half == 0) a.device.contributions.items(.resist)[k] else a.device.contributions.items(.react)[k];
        const v = finals[@backingInt(slot)] orelse return 0;
        return v.real;
    }
};

/// The last value each slot was assigned; every call is a 0 of its
/// `SysFn` type (a user call's is real).
const Watch = struct {
    finals: []?Air.interp.Value,
    air: *const Air,
    fn seen(ctx: *anyopaque, inst: Air.Inst.Index, v: Air.interp.Value) void {
        const w: *Watch = @ptrCast(@alignCast(ctx));
        const i = @backingInt(inst);
        if (w.air.instructions.items(.tag)[i] != .assign) return;
        w.finals[@backingInt(w.air.instructions.items(.data)[i].bin_op.lhs.toIndex().?)] = v;
    }
    fn call(_: *anyopaque, callee: u32, args: []const Air.interp.Value) Air.interp.Error!Air.interp.Value {
        if (callee > std.math.maxInt(@typeInfo(vams.SysFn.Tag).@"enum".tag_type)) return .{ .real = 0 };
        // The host's §17.11.1 `$clog2`: its value read at its width argument.
        if (callee == @backingInt(vams.SysFn.Tag.@"$clog2") and args.len == 2)
            return .{ .int = @import("std_kernels").fold.clog2(args[0].int, @intCast(args[1].int)) };
        // The host's string order (§3.3), for a run-time `$simprobe` name.
        if (callee == @backingInt(vams.SysFn.Tag.@"str$cmp") and args.len == 2) return .{ .int = switch (std.mem.order(u8, args[0].str, args[1].str)) {
            .lt => -1,
            .eq => 0,
            .gt => 1,
        } };
        return switch (vams.SysFn.get(@fromBackingInt(@intCast(callee))).ty) {
            .int => .{ .int = 0 },
            .str => .{ .str = "" },
            .real, .none => .{ .real = 0 },
        };
    }
};

// ---- private ----

fn lower(comptime body: []const u8) !Out {
    return lowerWith(body, .{});
}

/// `lower` under the directive events `directives` (offsets into the
/// prelude and `body`).
fn lowerWith(comptime body: []const u8, directives: vams.Preprocessor.events.Directives) !Out {
    return lowerShipped(body, directives, 0);
}

/// `lowerWith`, the first `builtins` modules of `body` shipped ones (Table
/// E.1 primitives, `Zcu.isBuiltin`).
fn lowerShipped(comptime body: []const u8, directives: vams.Preprocessor.events.Directives, builtins: u32) !Out {
    const gpa = std.testing.allocator;
    const src: [:0]const u8 = prelude ++ body;
    var out: Out = .{ .arena = .init(gpa), .tables = "", .codes = &.{}, .analysis = null, .zcu = undefined, .vir = undefined };
    errdefer out.arena.deinit();
    const arena = out.arena.allocator();
    var ast = try vams.Ast.parse(gpa, src, .{});
    defer ast.deinit(gpa);
    try std.testing.expectEqual(@as(usize, 0), ast.errors.len);
    out.vir = try gpa.create(vams.Vir);
    out.vir.* = try vams.AstGen.generate(gpa, &ast, .{ .directives = directives });
    out.zcu = try gpa.create(Zcu);
    out.zcu.* = try .init(gpa);
    _ = try out.zcu.addFile("test.va", out.vir.*, builtins);
    try Sema.elaborate(out.zcu, .{ .roots = .first });
    out.analysis = try Sema.analyze(out.zcu);
    out.codes = try arena.dupe(Diag.Code, out.zcu.failed.items(.code));
    const a = &(out.analysis orelse return out);
    const ip = &out.zcu.intern_pool;
    var text: std.Io.Writer.Allocating = .init(arena);
    const d = &a.device;
    for (d.nodes.items(.name), d.nodes.items(.kind)) |n, k| try text.writer.print("node {s} {t}\n", .{ ip.stringToSlice(n), k });
    for (d.params.items(.name)) |n| try text.writer.print("param {s}\n", .{ip.stringToSlice(n)});
    for (0..d.contributions.len) |k| {
        const c = d.contributions.get(k);
        try text.writer.print("contrib {t} {s} {s}\n", .{ c.access, nodeName(ip, d, c.hi), nodeName(ip, d, c.lo) });
    }
    for (d.charge_sites.items(.sign)) |sign| try text.writer.print("charge {d}\n", .{sign});
    for (d.held.items(.name)) |n| try text.writer.print("held {s}\n", .{ip.stringToSlice(n)});
    for (d.displays.items(.name)) |n| try text.writer.print("display {s}\n", .{ip.stringToSlice(n)});
    out.tables = text.written();
    return out;
}

fn nodeName(ip: *const @import("intern_pool"), d: *const Air.Device, n: Air.Device.Node.Index) []const u8 {
    return if (n == .ground) "gnd" else ip.stringToSlice(d.nodes.items(.name)[@backingInt(n)]);
}

fn expectTables(comptime body: []const u8, want: []const u8) !void {
    var o = try lower(body);
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expectEqualStrings(want, o.tables);
}

fn expectCode(comptime body: []const u8, want: Diag.Code) !void {
    var o = try lower(body);
    defer o.deinit();
    if (std.mem.findScalar(Diag.Code, o.codes, want) == null) {
        std.debug.print("want {t}, got {any}\n", .{ want, o.codes });
        return error.TestUnexpectedResult;
    }
}

/// Lowers `body` and expects one report of `want` whose message (the text
/// after the catalogue title) is `text`.
fn expectMessage(comptime body: []const u8, want: Diag.Code, text: []const u8) !void {
    var o = try lower(body);
    defer o.deinit();
    for (o.zcu.failed.items(.code), o.zcu.failed.items(.message)) |c, m| {
        if (c != want) continue;
        try std.testing.expectEqualStrings(text, o.zcu.intern_pool.stringToSlice(m));
        return;
    }
    std.debug.print("want {t}, got {any}\n", .{ want, o.codes });
    return error.TestUnexpectedResult;
}

/// Lowers `marked` without its markers and expects a report of `want`
/// whose place starts where the `/*^*/` marker stood, and whose label
/// (`Failure.label_src`) starts where a `/*L*/` stood when there is one
/// (else none).
fn expectAt(comptime marked: []const u8, want: Diag.Code) !void {
    const gpa = std.testing.allocator;
    const caret_at = comptime std.mem.indexOf(u8, marked, "/*^*/").?;
    const label_at = comptime std.mem.indexOf(u8, marked, "/*L*/");
    // The markers out, the later first: the earlier one's offset holds.
    const body = comptime blk: {
        var b: []const u8 = marked;
        if (label_at) |l| if (l > caret_at) {
            b = b[0..l] ++ b[l + 5 ..];
        };
        b = b[0..caret_at] ++ b[caret_at + 5 ..];
        if (label_at) |l| if (l < caret_at) {
            b = b[0..l] ++ b[l + 5 ..];
        };
        break :blk b;
    };
    var o = try lower(body);
    defer o.deinit();
    const src: [:0]const u8 = prelude ++ body;
    var ast = try vams.Ast.parse(gpa, src, .{});
    defer ast.deinit(gpa);
    const caret: u32 = prelude.len + caret_at - if (label_at) |l| (if (l < caret_at) 5 else 0) else 0;
    const label: ?u32 = if (label_at) |l| prelude.len + l - (if (caret_at < l) 5 else 0) else null;
    const f = o.zcu.failed.slice();
    for (f.items(.code), f.items(.src), f.items(.part), f.items(.label_src)) |c, at, part, label_src| {
        if (c != want) continue;
        const span = locate.part(&ast, o.vir, at, part) orelse return error.TestUnexpectedResult;
        try std.testing.expectEqual(caret, span.bytes(&ast).start);
        if (label) |l| {
            const ls = locate.inst(&ast, o.vir, label_src) orelse return error.TestUnexpectedResult;
            try std.testing.expectEqual(l, ls.bytes(&ast).start);
        } else try std.testing.expectEqual(Vir.Inst.Ref.none, label_src);
        return;
    }
    std.debug.print("want {t}, got {any}\n", .{ want, o.codes });
    return error.TestUnexpectedResult;
}

/// How many instructions of `tag` the body holds.
fn countTag(o: *const Out, tag: Air.Inst.Tag) usize {
    var n: usize = 0;
    for (o.analysis.?.air.instructions.items(.tag)) |t| n += @intFromBool(t == tag);
    return n;
}

test "A.8.9 an access function of three nets is E0207 at the `,` that opens the third" {
    // Oracle: the old parser's `E0207 unexpected token: found `,`` at the
    // second comma of `V(a, b, c)` (access_three_nets_rejected.va).
    try expectCode(
        \\module d(p, n, q); inout p, n, q; electrical p, n, q;
        \\  analog I(p, n) <+ V(p, n, q);
        \\endmodule
    , .E0207);
}

test "TX1 the old words: a nature's attribute, a string, a bound, a tolerance, a distribution, a conversion, a genvar" {
    // Oracle: the old driver's reports on the fixtures of research/plan/rest.md
    // TX1 rows 4, 5, 6, 7, 8, 9, 17, 18, 19, 21 (old-final:tests/differential/comp.xfail's old column).
    try expectMessage(
        \\nature tx_na; units="V"; abstol=1u; endnature
        \\discipline tx_nd; potential tx_na; enddiscipline
        \\module d(p); output p; tx_nd p; analog begin end endmodule
    , .E0332, "`tx_na` has no `access`");
    try expectMessage(
        \\module d(p, n); inout p, n; electrical p, n; string label = "hi"; integer code = 1;
        \\  analog begin code = label; I(p, n) <+ code * V(p, n); end
        \\endmodule
    , .E0354, "assigning a string to integer");
    try expectMessage(
        \\module d(p, n); inout p, n; electrical p, n; string s = "A"; integer k;
        \\  analog begin k = s + 1; I(p, n) <+ V(p, n); end
        \\endmodule
    , .E0321, "a string variable or parameter is not a number; §3.3 Table 3-3 gives it no arithmetic");
    try expectMessage(
        \\module d(p, n); inout p, n; electrical p, n; string s = "A"; integer k;
        \\  analog begin k = (s == 65); I(p, n) <+ V(p, n); end
        \\endmodule
    , .E0321, "§3.3 Table 3-3 compares a string only with a string or a string literal; the other operand is integer");
    try expectMessage(
        \\module d(p, n); inout p, n; electrical p, n;
        \\  analog I(p, n) <+ transition(V(p, n), -1n);
        \\endmodule
    , .E0516, "`transition()` argument `td` shall be non-negative, got -0.000000001");
    try expectMessage(
        \\module d(p); inout p; electrical p; real x;
        \\  analog begin x = 0.0; @(cross(V(p) - 1.0, +1, -1n)) x = 1.0; I(p) <+ x; end
        \\endmodule
    , .E0517, "`cross()` time_tol shall be non-negative, got -0.000000001");
    try expectMessage(
        \\module d(p, n); inout p, n; electrical p, n; integer seed; real a;
        \\  analog begin seed = 1; a = $rdist_erlang(seed, 0, 1.0); I(p, n) <+ V(p, n) + a; end
        \\endmodule
    , .E0816, "`$rdist_erlang`'s `k_stage` shall be greater than zero, got 0");
    try expectMessage(
        \\module d(p, n); inout p, n; electrical p, n; integer seed; real a;
        \\  analog begin seed = 1; a = $rdist_t(seed, 2.5); I(p, n) <+ V(p, n) + a; end
        \\endmodule
    , .E0816, "`$rdist_t`'s fractional or out-of-range `degree_of_freedom` is unsupported; the reference count domain is 1..2147483647");
    try expectMessage(
        \\module d(p, n); inout p, n; electrical p, n; integer code, value;
        \\  analog begin code = $sscanf("42", "%D", value); I(p, n) <+ V(p, n) + code + value; end
        \\endmodule
    , .E0813, "$sscanf does not support the conversion `%D`");
}

test "TX1 the old words: an escaped `$` name, an unselected generate block, another instance's variable" {
    // Oracle: the old driver's reports (old-final:tests/differential/comp.xfail's old column) on
    // escaped_system_identifier_rejected (row 1),
    // generate_block_unselected_in_a_parent_module_rejected (row 11) and
    // variable_name_stops_at_a_module_boundary_rejected (row 26).
    try expectMessage(
        \\module d(p); inout p; electrical p; real value;
        \\  analog begin value = \$vt ; I(p) <+ value; end
        \\endmodule
    , .E0314, "`\\$vt`");
    try expectMessage(
        \\module top(p, n); inout p, n; electrical p, n;
        \\  generate if (0) begin : gb localparam real k = 2.5; end endgenerate
        \\  kid u(p, n);
        \\endmodule
        \\module kid(a, b); inout a, b; electrical a, b; real kk;
        \\  analog begin kk = gb.k; I(a, b) <+ kk * V(a, b); end
        \\endmodule
    , .E0901, "`gb` is a generate block its scheme does not select (§6.6.2)");
    // nonblocking_assignment_to_a_net_rejected (row 23, a delayed store).
    try expectMessage(
        \\module d(p); inout p; electrical p; wire w;
        \\  initial w <= #5 1'b1;
        \\  analog I(p) <+ V(p) / 1k;
        \\endmodule
    , .E0482, "`w` is a net, and a nonblocking assignment (§8.5.3.4) updates a variable");
    // untyped_child_port_behavioral_use_rejected (row 16).
    try expectMessage(
        \\module top(p); inout p; electrical p; leaf u(p); endmodule
        \\module leaf(c); inout c;
        \\  analog I(c) <+ V(c);
        \\endmodule
    , .E0337, "`c` is a port of `leaf` with no discipline, so `I` names nothing on it (§6.5.2.1: an untyped port is structural only); declare one, e.g. `electrical c;`");
    var o = try lower(
        \\module top(p); inout p; electrical p; mid m(p); endmodule
        \\module mid(p); inout p; electrical p; real b4_shared; kid u(p);
        \\  analog begin b4_shared = 1.0; I(p) <+ 0.0; end
        \\endmodule
        \\module kid(p); inout p; electrical p;
        \\  analog begin : inner real r; r = b4_shared; I(p) <+ r * V(p); end
        \\endmodule
    );
    defer o.deinit();
    for (o.zcu.failed.items(.code), o.zcu.failed.items(.suggest)) |c, near| {
        if (c != .E0314) continue;
        try std.testing.expectEqualStrings("m.b4_shared", o.zcu.intern_pool.stringToSlice(near));
        return;
    }
    return error.TestUnexpectedResult;
}

test "T2 the old words: an unknown call, a literal, an arity, a child's parameter, a signal twice" {
    // Oracle: old-final:src/analog's reports, by fixture (old-final:tests/differential/comp.xfail's old
    // column): delay_v1_spelling_rejected, four_state_literal_rejected,
    // sysfn_arity, range_override_rejected, branch_same_node.
    try expectMessage(
        \\module d(p, n); inout p, n; electrical p, n;
        \\  analog I(p, n) <+ delay(V(p, n), 1n);
        \\endmodule
    , .E0512, "`delay`");
    try expectMessage(
        \\module d(p, n); inout p, n; electrical p, n;
        \\  analog I(p, n) <+ 4'b0x1z;
        \\endmodule
    , .E0130, "`4'b0x1z`: the analog backend cannot execute this 4-bit four-state literal");
    try expectMessage(
        \\module d(p, n); inout p, n; electrical p, n; integer f;
        \\  analog begin f = $fopen("x"); $fclose(f, 1); I(p, n) <+ 0; end
        \\endmodule
    , .E0887, "`$fclose` takes 1 argument, got 2");
    try expectMessage(
        \\module d(p, n); inout p, n; electrical p, n;
        \\  kid #(.r(-1)) u(p, n);
        \\endmodule
        \\module kid(p, n); inout p, n; electrical p, n; parameter real r = 1 from (0:inf);
        \\  analog I(p, n) <+ V(p, n) / r;
        \\endmodule
    , .E0361, "`u.r` is -1, outside the declared range");
    try expectMessage(
        \\module d(p, n); inout p, n; electrical p, n;
        \\  analog I(p, p) <+ 1.0;
        \\endmodule
    , .E0315, "`I(p, p)` names one signal twice");
}

test "a did-you-mean carries its rewrite: E0314 names the nearest variable" {
    // Oracle: the old `expr_name.zig` (`suggestHere` over `self.vars`):
    // `voltge` -> `voltage`.
    var o = try lower(
        \\module d(p, n); inout p, n; electrical p, n; real voltage, x;
        \\  analog begin voltage = V(p, n); x = voltge; I(p, n) <+ x; end
        \\endmodule
    );
    defer o.deinit();
    for (o.zcu.failed.items(.code), o.zcu.failed.items(.suggest)) |c, sug| {
        if (c != .E0314) continue;
        try std.testing.expectEqualStrings("voltage", o.zcu.intern_pool.stringToSlice(sug));
        return;
    }
    return error.TestExpectedE0314;
}

test "§12.32.3 W0852 at every function call of a $name the compiler does not define" {
    // Oracle: the old backend's `emitUnregistered`, one report per function
    // call site and none for a task statement (env_probe.va,
    // systf_name_repeated_call_sites.va).
    var o = try lower(
        \\module d(p, n); inout p, n; electrical p, n; real x;
        \\  analog begin x = $my_fn(V(p, n)) + $my_fn(1.0); $my_task(x); I(p, n) <+ x; end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqual(@as(usize, 2), std.mem.count(Diag.Code, o.codes, &.{.W0852}));
}

test "§9.17.3 a $limit the device does not honour says why (W0853), the algorithm first" {
    // Oracle: the old `plan.limit`'s `Site.decline`: the algorithm is judged
    // before the `if` (limit_unknown_algorithm_returns_probe.va's words).
    var o = try lower(
        \\module d(a, n); inout a, n; electrical a, n; real v, w;
        \\  analog begin
        \\    v = $limit(V(a, n), "nosuchlim", 1.0);
        \\    if (V(a, n) > 0) w = $limit(V(a, n), "pnjlim", 0.025, 0.7);
        \\    I(a, n) <+ v + w;
        \\  end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqual(@as(usize, 2), std.mem.count(Diag.Code, o.codes, &.{.W0853}));
    const msgs = o.zcu.failed.items(.message);
    var seen: u32 = 0;
    for (o.codes, msgs) |c, m| if (c == .W0853) {
        const text = o.zcu.intern_pool.stringToSlice(m);
        if (std.mem.eql(u8, text, "$limit(V(a,n), \"nosuchlim\"): names no algorithm VerA implements, so VerA applies none")) seen += 1;
        if (std.mem.eql(u8, text, "$limit(V(a,n), \"pnjlim\"): it is under an `if`, and the clamp list carries no control flow")) seen += 1;
    };
    try std.testing.expectEqual(@as(u32, 2), seen);
}

test "§6.5 the ports are the first rows, in header order, a vector msb first; then the nets" {
    try expectTables(
        \\module m(a, b);
        \\  inout a; inout [1:0] b;
        \\  electrical a; electrical [1:0] b;
        \\  electrical n;
        \\  analog I(a) <+ V(a);
        \\endmodule
    ,
        \\node a net
        \\node b[1] net
        \\node b[0] net
        \\node n net
        \\contrib flow a gnd
        \\
    );
}

test "§5.6.1.3 two `<+` to one branch are one row, their values summed" {
    var o = try lower(
        \\module m(p, n);
        \\  inout p, n; electrical p, n;
        \\  analog begin I(p, n) <+ V(p, n); I(p, n) <+ 2 * V(p, n); end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualStrings("node p net\nnode n net\ncontrib flow p n\n", o.tables);
    // V(p, n) = 1 - 0.25 = 0.75; 0.75 + 2 * 0.75 = 2.25, exact in binary.
    try std.testing.expectEqual(@as(f64, 2.25), try o.value(0, 0, &.{ 1.0, 0.25 }));
}

test "§1.3.1.2 the reversed spelling of a branch is the same row, negated" {
    var o = try lower(
        \\module m(p, n);
        \\  inout p, n; electrical p, n;
        \\  analog I(n, p) <+ 0.5 * V(p, n);
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualStrings("node p net\nnode n net\ncontrib flow p n\n", o.tables);
    // I(n, p) = -I(p, n): the row (p, n) carries -(0.5 * (2 - 1)) = -0.5.
    try std.testing.expectEqual(@as(f64, -0.5), try o.value(0, 0, &.{ 2.0, 1.0 }));
}

test "§5.6.1.2 a linear ddt term is the reactive half, with its charge site" {
    var o = try lower(
        \\module m(p, n);
        \\  inout p, n; electrical p, n;
        \\  parameter real c = 2.0;
        \\  analog I(p, n) <+ V(p, n) / 4.0 + ddt(c * V(p, n));
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualStrings("node p net\nnode n net\nparam c\ncontrib flow p n\ncharge 1\n", o.tables);
    // V(p, n) = 3: resistive 3 / 4 = 0.75, the charge c * V = 6.
    try std.testing.expectEqual(@as(f64, 0.75), try o.value(0, 0, &.{ 3.0, 0.0 }));
    try std.testing.expectEqual(@as(f64, 6.0), try o.value(0, 1, &.{ 3.0, 0.0 }));
}

test "§4.5.2 a ddt off the contribution spine is an unknown of its own, with its row" {
    try expectTables(
        \\module m(p);
        \\  inout p; electrical p;
        \\  real q;
        \\  analog begin q = ddt(V(p)); I(p) <+ q * q; end
        \\endmodule
    ,
        \\node p net
        \\node ddt$0 op_state
        \\contrib flow ddt$0 gnd
        \\contrib flow p gnd
        \\charge -1
        \\
    );
}

test "§5.10 a variable an event body writes is held; one written before read is not" {
    try expectTables(
        \\module m(p);
        \\  inout p; electrical p;
        \\  real x, y;
        \\  analog begin
        \\    @(initial_step) x = 1.0;
        \\    y = 2.0;
        \\    I(p) <+ x + y;
        \\  end
        \\endmodule
    ,
        \\node p net
        \\contrib flow p gnd
        \\held x
        \\
    );
}

test "§4.7 an analog function is inlined; its output argument is written back" {
    var o = try lower(
        \\module m(p);
        \\  inout p; electrical p;
        \\  real r;
        \\  analog function real sq;
        \\    input x; output y; real x, y;
        \\    begin y = x + 1.0; sq = x * x; end
        \\  endfunction
        \\  analog begin I(p) <+ sq(V(p), r) + r; end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    // V(p) = 3: sq = 9 and r = 4, so 13.
    try std.testing.expectEqual(@as(f64, 13.0), try o.value(0, 0, &.{3.0}));
}

test "A.6.2 a constant `initial` assignment is the variable's start value" {
    var o = try lower(
        \\module m(p);
        \\  inout p; electrical p;
        \\  integer level;
        \\  initial level = 10;
        \\  analog I(p) <+ level * V(p);
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    // The block runs once before the analysis: level is 10 throughout.
    try std.testing.expectEqual(@as(f64, 20.0), try o.value(0, 0, &.{2.0}));
}

test "§4.2.9 an unsigned operand makes the comparison unsigned, each extended from its own width" {
    var o = try lower(
        \\module m(p);
        \\  inout p; electrical p;
        \\  integer a;
        \\  analog begin
        \\    a = -1;
        \\    I(p) <+ V(p) * ((a < 32'd1) + 2 * (a < 1) + 4 * (a == 40'hFF_FFFF_FFFF) + 8 * (a == 32'hFFFF_FFFF));
        \\  end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    // a < 32'd1: 4294967295 < 1 is 0; a < 1 (both signed) is 1; a against
    // 40'hFF_FFFF_FFFF: 40'h00_FFFF_FFFF is not it, 0; against the same 32
    // bits, 1. So 2 + 8 = 10 times V(p) = 1.
    try std.testing.expectEqual(@as(f64, 10.0), try o.value(0, 0, &.{1.0}));
}

test "§10.3 each transition takes the `default_transition` in force at it" {
    // Two directives in one module: the first transition follows the first
    // (offset 0), the second the one placed just before it.
    const body =
        \\module m(p, q);
        \\  inout p, q; electrical p, q;
        \\  analog begin V(p) <+ transition(V(p), 0); V(q) <+ transition(V(q), 0); end
        \\endmodule
    ;
    const second = prelude.len + comptime std.mem.indexOf(u8, body, "V(q) <+").?;
    var o = try lowerWith(body, .{ .transitions = &.{ .{ .at = 0, .value = 1e-9 }, .{ .at = second, .value = 3e-9 } } });
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    var rises: std.ArrayList(f64) = .empty;
    defer rises.deinit(std.testing.allocator);
    const a = &o.analysis.?;
    for (a.air.instructions.items(.tag), a.air.instructions.items(.data)) |t, d| {
        if (t != .call) continue;
        const x = a.air.extraData(Air.Call, d.ty_pl.payload);
        if (x.data.callee != @backingInt(vams.SysFn.Tag.transition)) continue;
        const args: []const Air.Inst.Ref = @ptrCast(a.air.extra[x.end..][0..x.data.args_len]);
        if (args.len < 4) continue;
        try rises.append(std.testing.allocator, if (args[2].toInterned()) |r| o.zcu.intern_pool.indexToKey(r).float else 0);
    }
    try std.testing.expectEqualSlices(f64, &.{ 1e-9, 3e-9 }, rises.items);
}

test "§10.3 `default_transition` fills a transition's absent rise and fall times" {
    var o = try lowerWith(
        \\module m(p);
        \\  inout p; electrical p;
        \\  analog V(p) <+ transition(V(p), 0, 0);
        \\endmodule
    , .{ .transitions = &.{.{ .at = 0, .value = 2e-9 }} });
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    // Hand-derived: the rise time written is 0, so it is the directive's
    // 2 ns; no fall time is written, so it is the rise time, 2 ns.
    var rise: ?f64 = null;
    var fall: ?f64 = null;
    const a = &o.analysis.?;
    for (a.air.instructions.items(.tag), a.air.instructions.items(.data)) |t, d| {
        if (t != .call) continue;
        const x = a.air.extraData(Air.Call, d.ty_pl.payload);
        if (x.data.callee != @backingInt(vams.SysFn.Tag.transition)) continue;
        const args: []const Air.Inst.Ref = @ptrCast(a.air.extra[x.end..][0..x.data.args_len]);
        if (args.len < 4) continue;
        rise = if (args[2].toInterned()) |r| o.zcu.intern_pool.indexToKey(r).float else null;
        fall = if (args[3].toInterned()) |f| o.zcu.intern_pool.indexToKey(f).float else null;
    }
    try std.testing.expectEqual(@as(?f64, 2e-9), rise);
    try std.testing.expectEqual(@as(?f64, 2e-9), fall);
}

test "§4.7.1 an analog function with no type returns real" {
    var o = try lower(
        \\module m(p);
        \\  inout p; electrical p;
        \\  analog function halve;
        \\    input x; real x;
        \\    halve = 0.5 * x;
        \\  endfunction
        \\  analog I(p) <+ halve(V(p));
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    // "if unspecified, the default is real": 0.5 * 3 = 1.5, not rounded to 2.
    try std.testing.expectEqual(@as(f64, 1.5), try o.value(0, 0, &.{3.0}));
}

test "§6.6 a loop generate scheme unrolls its analog block once per genvar value" {
    var o = try lower(
        \\module m(p);
        \\  inout p; electrical p;
        \\  genvar k;
        \\  generate for (k = 0; k < 3; k = k + 1) analog I(p) <+ k * V(p); endgenerate
        \\endmodule
    );
    defer o.deinit();
    // 0 * V + 1 * V + 2 * V at V(p) = 0.5 is 1.5.
    try std.testing.expectEqual(@as(f64, 1.5), try o.value(0, 0, &.{0.5}));
}

test "§3.2.2 an array element at a run-time index reads and writes its slot" {
    var o = try lower(
        \\module m(p);
        \\  inout p; electrical p;
        \\  real a[0:2];
        \\  integer i;
        \\  analog begin
        \\    a[0] = 1.0; a[1] = 10.0; a[2] = 100.0;
        \\    i = V(p);
        \\    a[i] = a[i] + 0.5;
        \\    I(p) <+ a[0] + a[1] + a[2];
        \\  end
        \\endmodule
    );
    defer o.deinit();
    // V(p) = 1 rounds to i = 1: a = {1, 10.5, 100}, sum 111.5.
    try std.testing.expectEqual(@as(f64, 111.5), try o.value(0, 0, &.{1.0}));
}

test "§5.8.1/§5.10/§5.9/§4.7 a contribution may not stand in an event, a loop or a function" {
    try expectCode(
        \\module m(p); inout p; electrical p;
        \\  analog @(initial_step) I(p) <+ V(p);
        \\endmodule
    , .E0406);
    try expectCode(
        \\module m(p); inout p; electrical p; integer k;
        \\  analog for (k = 0; k < 2; k = k + 1) I(p) <+ V(p);
        \\endmodule
    , .E0426);
}

test "§5.8.1 an analog operator under a condition that moves is E0514; a static one is not" {
    try expectCode(
        \\module m(p); inout p; electrical p;
        \\  analog if (V(p) > 0) I(p) <+ ddt(V(p));
        \\endmodule
    , .E0514);
    var o = try lower(
        \\module m(p); inout p; electrical p; parameter real g = 1.0;
        \\  analog if (g > 0) I(p) <+ ddt(V(p));
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
}

test "§5.6.1.2 a flow read of a source branch with a reactive half differentiates the retained charge again (asmhemt101_0.va:1196)" {
    // Oracle: the old `expr_access` flow read, by hand: the retained value
    // is resist + ddt(charge), the ddt a second operator instance of its own
    // (one op-state node, one more charge site), and no E0512.
    var o = try lower(
        \\module m(p, n); inout p, n; electrical p, n; real r;
        \\  analog begin
        \\    I(p, n) <+ V(p, n) / 1k + ddt(1p * V(p, n));
        \\    r = I(p, n);
        \\    I(p) <+ 1u * r;
        \\  end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expectEqual(@as(usize, 2), std.mem.count(u8, o.tables, "charge "));
    try std.testing.expectEqual(@as(usize, 1), std.mem.count(u8, o.tables, " op_state\n"));
}

test "§4.5.3 a sum of ddt terms under a factor is one charge site (ekv3.va:935, L_UTSOI_102_module.include:2564)" {
    // Oracle: the old `reactive.lowerReactive` `.add, .sub` arm, by hand:
    // ddt is linear, so `k * (g * ddt(V(p)) - ddt(V(n)))` is one reactive
    // term whose charge is k·(g·V(p) − V(n)): one site, no E0512.
    var o = try lower(
        \\module m(p, n); inout p, n; electrical p, n; parameter real k = 2.0; real g;
        \\  analog begin
        \\    g = V(p, n);
        \\    I(p, n) <+ k * (g * ddt(V(p)) - ddt(V(n))) * 3.0;
        \\  end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expectEqual(@as(usize, 1), std.mem.count(u8, o.tables, "charge "));
}

test "§5.8.1 an analog operator under `&&`/`||` of parameters is static; one operand that moves is E0514 (bsimcmg_body.include:3015)" {
    // Oracle: VAMS-2023 §5.8.1 / §4.5.15, by hand: `SHMOD != 0 && RTH0 > 0.0`
    // reads two parameters, fixed for the whole analysis (BSIM-CMG's
    // self-heating branch); `&&` with a probe operand can change.
    var o = try lower(
        \\module m(p); inout p; electrical p; parameter integer sh = 1; parameter real r = 1.0;
        \\  analog begin
        \\    if (sh != 0 && r > 0.0) I(p) <+ ddt(V(p));
        \\    if (sh == 0 || r <= 0.0) I(p) <+ ddt(2 * V(p));
        \\  end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try expectCode(
        \\module m(p); inout p; electrical p; parameter integer sh = 1;
        \\  analog if (sh != 0 && V(p) > 0.0) I(p) <+ ddt(V(p));
        \\endmodule
    , .E0514);
}

test "§7.2.2/§6.6 a digital process a generate scheme brings in is judged; one it leaves out is not" {
    // §4.5.15 an analog operator "can not be used inside an initial or
    // always block": the old checker saw the flattened design, every
    // active generate scope's process included (E0422).
    try expectCode(
        \\module m(p); inout p; electrical p; real x;
        \\  generate if (1) begin : g
        \\    always x = ddt(V(p));
        \\  end endgenerate
        \\  analog I(p) <+ V(p);
        \\endmodule
    , .E0422);
    var o = try lower(
        \\module m(p); inout p; electrical p; real x;
        \\  generate if (0) begin : g
        \\    always x = ddt(V(p));
        \\  end endgenerate
        \\  analog I(p) <+ V(p);
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
}

test "§4.4 a net is no value (E0315); §9.2 a digital-only task is refused in analog (E0806)" {
    try expectCode(
        \\module m(p); inout p; electrical p; real x;
        \\  analog begin x = p; I(p) <+ x; end
        \\endmodule
    , .E0315);
    try expectCode(
        \\module m(p); inout p; electrical p;
        \\  analog begin $monitoron; I(p) <+ V(p); end
        \\endmodule
    , .E0806);
}

test "§9.4/§9.5.9/§9.7 tasks are minted in the order a run performs them; a monitor reports at the end" {
    // §9.5.9: the write comes between its `$fopen` and its `$fclose`; §9.7.1:
    // the print before `$finish` comes first. §9.4.1: `$monitor` is set up
    // under its guard (`monitor$arm`) and reports outside it.
    var o = try lower(
        \\module m(p); inout p; electrical p; integer fd;
        \\  analog initial $strobe("i");
        \\  analog begin
        \\    @(initial_step) $monitor("%g", V(p));
        \\    fd = $fopen("x"); $fwrite(fd, "y"); $fclose(fd);
        \\    $strobe("a"); $finish(2);
        \\    I(p) <+ V(p);
        \\  end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    const an = &o.analysis.?;
    const air = &an.air;
    const want = [_]vams.SysFn.Tag{ .@"$strobe", .@"monitor$arm", .@"$fopen", .@"$fwrite", .@"$fclose", .@"$monitor", .@"$strobe", .@"$finish" };
    var n: usize = 0;
    for (air.instructions.items(.tag), air.instructions.items(.data)) |t, d| {
        if (t != .call) continue;
        const callee = air.extraData(Air.Call, d.ty_pl.payload).data.callee;
        if (std.mem.findScalar(vams.SysFn.Tag, &want, @fromBackingInt(@intCast(callee))) == null) continue;
        try std.testing.expect(n < want.len);
        try std.testing.expectEqual(want[n], @as(vams.SysFn.Tag, @fromBackingInt(@intCast(callee))));
        n += 1;
    }
    try std.testing.expectEqual(want.len, n);
    // The report is a statement of the main body, its arm is not.
    const rows = an.device.displays.slice();
    const main = air.mainBody();
    for (rows.items(.name), rows.items(.call), rows.items(.analog_initial), 0..) |name, call, init, k| {
        try std.testing.expectEqual(k == 0, init);
        if (std.mem.eql(u8, o.zcu.intern_pool.stringToSlice(name), "$monitor"))
            try std.testing.expect(std.mem.findScalar(Air.Inst.Index, main, call) != null);
    }
}

test "§2.9 vera_pin and vera_delay on a top-level port or net reach Device.decl_attrs, in source order" {
    // Oracle: the old lowering's `decl_attrs` rule (src/codegen/verilog/
    // ports.zig `readAttrs` reads only these two names), written by hand:
    // two rows, the delay folded to its seconds, a value that does not fold
    // `.none`, every other attribute no row.
    var o = try lower(
        \\module m(a, y); (* vera_pin = "digital" *) inout a; (* desc = "out" *) inout y;
        \\  electrical a, y; (* vera_delay = 2n *) electrical n;
        \\  analog begin V(n) <+ V(a); I(y) <+ V(n); end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    const ip = &o.zcu.intern_pool;
    const rows = o.analysis.?.device.decl_attrs.items;
    try std.testing.expectEqual(@as(usize, 2), rows.len);
    try std.testing.expectEqualStrings("a", ip.stringToSlice(rows[0].decl));
    try std.testing.expectEqualStrings("vera_pin", ip.stringToSlice(rows[0].name));
    try std.testing.expectEqualStrings("digital", ip.stringToSlice(ip.indexToKey(rows[0].value).str));
    try std.testing.expectEqualStrings("n", ip.stringToSlice(rows[1].decl));
    try std.testing.expectEqualStrings("vera_delay", ip.stringToSlice(rows[1].name));
    try std.testing.expectEqual(@as(f64, 2e-9), ip.indexToKey(rows[1].value).float);
}

test "§3.4.2 a parameter outside its declared range is E0361" {
    try expectCode(
        \\module m(p); inout p; electrical p;
        \\  parameter real r = -1.0 from (0:inf);
        \\  analog I(p) <+ V(p) / r;
        \\endmodule
    , .E0361);
}

test "§9.4.1 an unconditional print is a row in source order, minted after the blocks" {
    try expectTables(
        \\module m(p); inout p; electrical p;
        \\  analog begin $strobe("a"); I(p) <+ V(p); $display("b"); end
        \\endmodule
    ,
        \\node p net
        \\contrib flow p gnd
        \\display $strobe
        \\display $display
        \\
    );
}

test "§3.2 a variable no evaluation writes reads its declaration initializer" {
    var o = try lower(
        \\module m(p); inout p; electrical p;
        \\  integer count = 3; real gain = 2.5;
        \\  analog I(p) <+ count * gain * V(p);
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    // 3 * 2.5 * 1.0, exact in binary.
    try std.testing.expectEqual(@as(f64, 7.5), try o.value(0, 0, &.{1.0}));
}

test "§3.4 a default over another parameter keeps its expression for the host (Param.derive)" {
    var o = try lower(
        \\module m(p); inout p; electrical p;
        \\  parameter real a = 2.0; parameter real b = a * 3.0;
        \\  analog I(p) <+ b * V(p);
        \\endmodule
    );
    defer o.deinit();
    const d = o.analysis.?.device.params.items(.derive);
    try std.testing.expectEqual(Air.Inst.Ref.none, d[0]);
    // b's derive is a * 3.0 over a's arg: an fmul, not the folded 6.0.
    const i = d[1].toIndex().?;
    try std.testing.expectEqual(Air.Inst.Tag.fmul, o.analysis.?.air.instructions.items(.tag)[@backingInt(i)]);
}

test "§2.9 vera_nodiff stops an assigned real's derivative; a nearer spec turns it back on" {
    var o = try lower(
        \\module m(p); inout p; electrical p; real a, b;
        \\  analog begin
        \\    (* vera_nodiff *) a = V(p) * V(p);
        \\    (* vera_nodiff *) begin (* vera_nodiff = 0 *) b = V(p); end
        \\    I(p) <+ a + b;
        \\  end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    // `a` only: `b`'s nearer spec is off.
    try std.testing.expectEqual(@as(usize, 1), countTag(&o, .dstop));
}

test "§5.2.1 an analog initial body runs under the host's first-evaluation flag" {
    var o = try lower(
        \\module m(p); inout p; electrical p; real r;
        \\  analog initial r = 1.0;
        \\  analog I(p) <+ r * V(p);
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    // The body sits in a `cond_br` on `analog$initial`, so with the host
    // answering 0 (not the first evaluation) r keeps its zero start.
    try std.testing.expectEqual(@as(usize, 1), countTag(&o, .cond_br));
    try std.testing.expectEqual(@as(f64, 0), try o.value(0, 0, &.{1.0}));
}

test "§7.3.1/A.2.7 a variable only a task writes is digital-owned: a card row the host writes, not an analog zero" {
    // The old side's discrete_input.zig: a task is enabled only from the
    // discrete context, so its body's writes are the digital half's.
    var o = try lower(
        \\module m(p); inout p; electrical p; integer level;
        \\  task set_twice; input integer k; level = 2 * k; endtask
        \\  initial set_twice(5);
        \\  analog I(p) <+ V(p) * level;
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expect(std.mem.find(u8, o.tables, "param level\n") != null);
}

test "§4.2.13 a sized concatenation prints at its operands' summed width, unsigned" {
    var o = try lower(
        \\module m(p); inout p; electrical p;
        \\  analog begin $strobe("%d", {4'h1, 16'h5}); I(p) <+ V(p); end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    // 4 + 16 bits (IEEE 1364 §5.5.1: a concatenation is unsigned).
    const air = &o.analysis.?.air;
    const ip = &o.zcu.intern_pool;
    var widths: u32 = 0;
    for (air.instructions.items(.tag), air.instructions.items(.data)) |t, d| {
        if (t != .call) continue;
        const x = air.extraData(Air.Call, d.ty_pl.payload);
        if (x.data.callee != @backingInt(vams.SysFn.Tag.@"display$width")) continue;
        const args: []const Air.Inst.Ref = @ptrCast(air.extra[x.end..][0..x.data.args_len]);
        try std.testing.expectEqual(@as(usize, 3), args.len);
        try std.testing.expectEqual(@as(i64, 20), ip.indexToKey(args[1].toInterned().?).int.storage.small);
        try std.testing.expectEqual(@as(i64, 0), ip.indexToKey(args[2].toInterned().?).int.storage.small);
        widths += 1;
    }
    try std.testing.expectEqual(@as(u32, 1), widths);
}

test "IEEE 1364 §17.1.1.3 an `output reg [3:0]` port prints at its 4 bits, unsigned (output_variable_port_written)" {
    // Oracle: the old device's `%2d` for the fixture's `r` (the old differential gate).
    var o = try lower(
        \\module m(p, r); inout p; electrical p; output reg [3:0] r;
        \\  initial r = 4'b1001;
        \\  analog begin $strobe("%d", r); I(p) <+ V(p); end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    const air = &o.analysis.?.air;
    const ip = &o.zcu.intern_pool;
    var widths: u32 = 0;
    for (air.instructions.items(.tag), air.instructions.items(.data)) |t, d| {
        if (t != .call) continue;
        const x = air.extraData(Air.Call, d.ty_pl.payload);
        if (x.data.callee != @backingInt(vams.SysFn.Tag.@"display$width")) continue;
        const args: []const Air.Inst.Ref = @ptrCast(air.extra[x.end..][0..x.data.args_len]);
        try std.testing.expectEqual(@as(i64, 4), ip.indexToKey(args[1].toInterned().?).int.storage.small);
        try std.testing.expectEqual(@as(i64, 0), ip.indexToKey(args[2].toInterned().?).int.storage.small);
        widths += 1;
    }
    try std.testing.expectEqual(@as(u32, 1), widths);
}

test "§4.2.1.1/§9.11 `$rtoi` truncates toward zero and `$itor` converts, folded in a constant" {
    var o = try lower(
        \\module m(p); inout p; electrical p;
        \\  localparam integer a = $rtoi(1.75), b = $rtoi(-1.75);
        \\  localparam real c = $itor(-2147483647);
        \\  (* vera_note = $rtoi(2.5) *) real x;
        \\  analog I(p) <+ (a * 100 + b + c / 2147483647.0) * V(p);
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    // 1 * 100 - 1 - 1, exact in binary.
    try std.testing.expectEqual(@as(f64, 98), try o.value(0, 0, &.{1.0}));
}

test "§6.5.2.2 the two declarations of a port carry identical ranges once folded" {
    // The clause's own pair of examples.
    var ok = try lower(
        \\module m(a);
        \\  input [0:3] a;
        \\  electrical [0:4-1] a;
        \\  analog I(a[0]) <+ V(a[0]);
        \\endmodule
    );
    defer ok.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, ok.codes);
    try expectCode(
        \\module m(a);
        \\  input [3:0] a;
        \\  electrical [0:3] a;
        \\  analog I(a[0]) <+ V(a[0]);
        \\endmodule
    , .E0350);
}

test "§6.5.7.1/IEEE 1364-2005 §12.3.9.2 a vector child port binds positionally, msb to msb, across a concatenated connection" {
    // The child's `v[1]` binds `s1` and `v[0]` binds `s0`: a reversed
    // concatenation or bit order would swap which row each contribution
    // lands on. (A branch's own row is canonicalized to its lower-index
    // node first, §1.3.1.2's "reversed spelling" test above: `p` (node 0)
    // leads both rows here, not the written `V(v[k], c)` order.)
    try expectTables(
        \\module parent(p);
        \\  inout p; electrical p;
        \\  electrical s1, s0;
        \\  child u({s1, s0}, p);
        \\endmodule
        \\module child(v, c);
        \\  inout [1:0] v; inout c;
        \\  electrical [1:0] v; electrical c;
        \\  analog begin
        \\    V(v[1], c) <+ 0.5;
        \\    V(v[0], c) <+ 0.25;
        \\  end
        \\endmodule
    ,
        \\node p net
        \\node s1 net
        \\node s0 net
        \\contrib potential p s1
        \\contrib potential p s0
        \\
    );
}

test "§6.5.7.1 a vector child port connected to a narrower net is E0925, not a crash" {
    try expectCode(
        \\module parent(p);
        \\  inout p; electrical p;
        \\  electrical s0;
        \\  child u(s0, p);
        \\endmodule
        \\module child(v, c);
        \\  inout [1:0] v; inout c;
        \\  electrical [1:0] v; electrical c;
        \\  analog V(v[1], c) <+ 0.5;
        \\endmodule
    , .E0925);
}

test "§5.5.2 a genvar-indexed child port connection binds each unrolled instance to its own element" {
    // B1-G1/G2: `g[i].u`'s scalar member `r[i]` and `h[j].u`'s sub-range
    // `q[2j+1:2j]` each name a different net per generate iteration, IEEE
    // 1364-2005 §5.5.2's "The index must be a constant expression, though
    // it may include genvar variables". `bindChildren` runs once every
    // instance already exists (`decl.zig`'s spine), after the `gen_for`
    // that unrolled them has let its genvar go (`decl.eachItem`'s own
    // `defer`), so `foldConn`'s fallback re-walks `top`'s scheme to fold
    // `i`/`j` as that walk first had them, one instance at a time
    // (`ordinalOf`): every element gets its own branch, not every instance
    // grounded onto the same one.
    try expectTables(
        \\module top(p);
        \\  inout p; electrical p;
        \\  electrical [3:0] r, q;
        \\  genvar i, j;
        \\  generate
        \\    for (i = 0; i < 4; i = i + 1) begin : g
        \\      one #(.val(0.25 * (i + 1))) u(.v(r[i]), .c(p));
        \\    end
        \\    for (j = 0; j < 2; j = j + 1) begin : h
        \\      pair #(.hi(2 * j + 2), .lo(2 * j + 1)) u(.w(q[2 * j + 1:2 * j]), .c(p));
        \\    end
        \\  endgenerate
        \\endmodule
        \\module one(v, c);
        \\  inout v, c; electrical v, c;
        \\  parameter real val = 0.0;
        \\  analog V(v, c) <+ val;
        \\endmodule
        \\module pair(w, c);
        \\  inout [1:0] w; inout c;
        \\  electrical [1:0] w; electrical c;
        \\  parameter real hi = 0.0, lo = 0.0;
        \\  analog begin
        \\    V(w[1], c) <+ hi;
        \\    V(w[0], c) <+ lo;
        \\  end
        \\endmodule
    ,
        \\node p net
        \\node r[3] net
        \\node r[2] net
        \\node r[1] net
        \\node r[0] net
        \\node q[3] net
        \\node q[2] net
        \\node q[1] net
        \\node q[0] net
        \\param g[0].u.val
        \\param g[1].u.val
        \\param g[2].u.val
        \\param g[3].u.val
        \\param h[0].u.hi
        \\param h[0].u.lo
        \\param h[1].u.hi
        \\param h[1].u.lo
        \\contrib potential p r[0]
        \\contrib potential p r[1]
        \\contrib potential p r[2]
        \\contrib potential p r[3]
        \\contrib potential p q[1]
        \\contrib potential p q[0]
        \\contrib potential p q[3]
        \\contrib potential p q[2]
        \\
    );
}

test "§3.2.2 multidimensional runtime array write with out-of-bounds inner index preserves adjacent row" {
    // Oracle: VAMS-2023 §3.2.2 (`dynamic_multidim_numeric.va`): `a[3][1] = 999`
    // has inner index 1 outside `[-2:0]` and must not carry into `a[2][-2]`.
    var out = try lower(
        \\module m(p);
        \\  inout p; electrical p;
        \\  real a[3:2][-2:0];
        \\  integer row, col;
        \\  analog begin
        \\    a[2][-2] = 20;
        \\    row = 2 + V(p);
        \\    col = V(p);
        \\    a[row][col] = 999;
        \\    I(p) <+ a[2][-2];
        \\  end
        \\endmodule
    );
    defer out.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, out.codes);
    try std.testing.expectEqual(@as(f64, 20.0), try out.value(0, 0, &.{1.0}));
}

test "§6.6.2/§6.6.3/§9.15 `$simparam$str(\"path\")` tracks direct nesting, begin/end scopes and loop indices" {
    // Oracle: VAMS-2023 §6.6.2, §6.6.3, §9.15 (`conditional_direct_nesting_is_not_a_scope.va`).
    var out = try lower(
        \\module top(p);
        \\  inout p; electrical p;
        \\  genvar i;
        \\  real ok;
        \\  if (1)
        \\    if (1) analog ok = ok + ($simparam$str("path") == "top.genblk1");
        \\  if (1) begin
        \\    if (1) analog ok = ok + ($simparam$str("path") == "top.genblk2.genblk1");
        \\  end
        \\  if (0) analog ok = ok;
        \\  else if (1) analog ok = ok + ($simparam$str("path") == "top.genblk3");
        \\  for (i = 0; i < 1; i = i + 1) begin : g1
        \\    analog ok = ok + ($simparam$str("path") == "top.g1[0]");
        \\  end
        \\  analog I(p) <+ ok;
        \\endmodule
    );
    defer out.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, out.codes);
    try std.testing.expectEqual(@as(f64, 4.0), try out.value(0, 0, &.{0.0}));
}

test "§9.15 Table 9-27 `$simparam(\"timeUnit\")` and `\"timePrecision\"` fold from `timescale" {
    // Oracle: VAMS-2023 §9.15 Table 9-27 (`simparam_timescale.va`):
    // `timescale 1ns/1ps -> timeUnit = 1e-9 s, timePrecision = 1e-12 s.
    var out = try lowerWith(
        \\module m(p, q);
        \\  inout p, q; electrical p, q;
        \\  analog begin
        \\    I(p) <+ $simparam("timeUnit");
        \\    I(q) <+ $simparam("timePrecision");
        \\  end
        \\endmodule
    , .{ .timescales = &.{.{ .at = 0, .value = .{ .unit = 1e-9, .precision = 1e-12 } }} });
    defer out.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, out.codes);
    try std.testing.expectEqual(@as(f64, 1e-9), try out.value(0, 0, &.{ 0.0, 0.0 }));
    try std.testing.expectEqual(@as(f64, 1e-12), try out.value(1, 0, &.{ 0.0, 0.0 }));
}

test "§3.2/§4.6.4.6 a block-local variable declaration initializer runs and carries noise generators" {
    // §3.2: a declaration initializer inside a named block assigns its slot
    // at the declaration site, so both a numeric initializer and a §4.6.4.6
    // `white_noise` initializer take effect (previously `control.local`
    // dropped `v.init` silently).
    var o = try lower(
        \\module m(p, n);
        \\  inout p, n; electrical p, n;
        \\  analog begin : b
        \\    real k = 3.0;
        \\    real w = white_noise(4e-21, "dec");
        \\    real u;
        \\    u = white_noise(2e-21, "asg");
        \\    I(p, n) <+ k * V(p, n) + w + u;
        \\  end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expectEqual(@as(usize, 2), o.analysis.?.device.noise.len);
    try std.testing.expectEqual(@as(f64, 6.0), try o.value(0, 0, &.{ 2.0, 0.0 }));
}

test "§6.6/§6.6.1 a generate scheme that is no constant expression, or never ends, is refused" {
    // Oracle: the old analog/loop.zig `tryUnrollFor` and control.zig
    // `checkGenScheme`, through the va/ch06 fixtures
    // generate_mismatched_genvar, generate_nonconstant_init,
    // generate_nonterminating, generate_nonconstant, genvar_set_to_x.
    try expectCode(
        \\module m(p); inout p; electrical p; genvar i, j;
        \\  generate for (i = 0; i < 2; j = j + 1) begin end endgenerate
        \\  analog I(p) <+ V(p);
        \\endmodule
    , .E0419);
    try expectCode(
        \\module m(p); inout p; electrical p; genvar i; integer rv;
        \\  generate for (i = rv; i < 3; i = i + 1) begin end endgenerate
        \\  analog I(p) <+ V(p);
        \\endmodule
    , .E0417);
    try expectCode(
        \\module m(p); inout p; electrical p; genvar i;
        \\  generate for (i = 0; i < 3; i = (i + 1) % 3) begin end endgenerate
        \\  analog I(p) <+ V(p);
        \\endmodule
    , .E0420);
    try expectCode(
        \\module m(p); inout p; electrical p; integer rv;
        \\  generate if (rv) begin end endgenerate
        \\  analog I(p) <+ V(p);
        \\endmodule
    , .E0428);
    try expectCode(
        \\module m(p); inout p; electrical p; genvar i;
        \\  generate for (i = 1'bx; i < 1; i = i + 1) begin end endgenerate
        \\  analog I(p) <+ V(p);
        \\endmodule
    , .E0486);
    try expectCode(
        \\module m(p); inout p; electrical p; genvar i;
        \\  generate for (i = 0; i < 2; i = i + 1)
        \\    for (i = 0; i < 2; i = i + 1) begin : inner analog I(p) <+ 0.0; end
        \\  endgenerate
        \\endmodule
    , .E0419);
    // Only the lowering walk reports: one scheme, one E0419.
    var o = try lower(
        \\module m(p); inout p; electrical p; genvar i, j;
        \\  generate for (i = 0; i < 2; j = j + 1) begin end endgenerate
        \\  analog I(p) <+ V(p);
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{.E0419}, o.codes);
}

test "§6.4/§6.4.1 no defparam below a paramset instance; no paramset variable or access function in its overrides" {
    // Oracle: the va/ch06 fixtures paramset_defparam_direct_rejected and
    // reject_6_4_1_paramset_{variable_assigns_parameter,access_function}
    // (the old elab/paramset.zig `readsVar`, parser/paramset.zig).
    try expectCode(
        \\module top(p); inout p; electrical p; card u(p); endmodule
        \\paramset card body; parameter real x = 0; .gain = 2.0; endparamset
        \\module body(p); inout p; electrical p; parameter real gain = 1.0;
        \\  leaf child(p); defparam child.gain = gain;
        \\endmodule
        \\module leaf(p); inout p; electrical p; parameter real gain = 1.0; analog I(p) <+ gain * V(p); endmodule
    , .E0926);
    try expectCode(
        \\module top(p); inout p; electrical p; card #(.rr(3.0)) u(p); endmodule
        \\paramset card res; parameter real rr = 2.0; real t; t = rr * 2.0; .r = t; endparamset
        \\module res(p); inout p; electrical p; parameter real r = 1.0; analog I(p) <+ V(p) / r; endmodule
    , .E0237);
    try expectCode(
        \\module top(p); inout p; electrical p; card #(.rr(3.0)) u(p); endmodule
        \\paramset card res; parameter real rr = 2.0; real t; t = V(top.p); .r = rr; endparamset
        \\module res(p); inout p; electrical p; parameter real r = 1.0; analog I(p) <+ V(p) / r; endmodule
    , .E0237);
}

test "C1: §9 system-call argument rules the old lowering judged" {
    // Oracle: the old analog/sysfunc.zig, sysfunc_args.zig, systask.zig,
    // status.zig and clog2.zig rules, through the va/annex_g, va/ch04,
    // va/ch06 and va/ch09 fixtures each case names by its code.
    const head = "module m(p); inout p; electrical p;";
    try expectCode(head ++ " analog I(p) <+ $limexp(V(p)); endmodule", .E0808);
    try expectCode(head ++ " real r; analog begin r = $held_real(1.0); I(p) <+ r * V(p); end endmodule", .E1014);
    try expectCode(head ++ " integer k; analog begin k = analysis(1); I(p) <+ k * V(p); end endmodule", .E0574);
    try expectCode(head ++ " real x; analog I(p) <+ ($param_given(x) ? x : 1.0) * V(p); endmodule", .E0822);
    try expectCode(head ++ " real w; analog begin $fwrite(w, \"%g\\n\", V(p)); I(p) <+ V(p); end endmodule", .E0888);
    try expectCode(head ++ " integer fd; analog begin @(initial_step) fd = $fopen(\"f.dat\", \"x\"); I(p) <+ V(p); end endmodule", .E0889);
    try expectCode(head ++ " analog begin $fatal(3, \"x\"); I(p) <+ V(p); end endmodule", .E0824);
    try expectCode(head ++ " analog initial begin $stop; end analog I(p) <+ V(p); endmodule", .E0807);
    try expectCode(head ++ " real vd; analog begin vd = $limit(V(p), , 0.025, 0.6); I(p) <+ vd; end endmodule", .E0894);
    try expectCode(head ++ " integer r; analog begin r = $clog2(8.5); I(p) <+ r * V(p); end endmodule", .E0892);
    try expectCode(head ++ " parameter [39:0] q = 1; integer r; analog begin r = $clog2(q + 40'h1); I(p) <+ r * V(p); end endmodule", .E0893);
    try expectCode(head ++ " parameter [127:0] w = 64'h8000000000000000; integer r; analog begin r = $clog2(w); I(p) <+ r * V(p); end endmodule", .E0893);
    try expectCode(head ++ " parameter integer bad = $clog2(8.0); analog I(p) <+ V(p); endmodule", .E0892);
    try expectCode(head ++
        \\ real lim; analog function real f; input vnew, vold; output vc; real vnew, vold, vc;
        \\ begin f = vnew; vc = vnew; end endfunction
        \\ analog begin lim = $limit(V(p), f, 0.7); I(p) <+ lim; end endmodule
    , .E0814);
    try expectCode(head ++ " integer fd; initial begin fd = $fopen(\"x.log\", \"w\"); $fwrite(fd, \"%r\"); end analog I(p) <+ V(p); endmodule", .E0810);
    // The legal neighbours: no code.
    var o = try lower(head ++ " integer r; analog begin r = $clog2((64'h100000000 ^ 64'h1) & 64'h1ffffffff); r = $clog2(~63'h0) + $clog2(33'h1ffffffff); $fatal(1, \"stop\"); I(p) <+ r * V(p); end endmodule");
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
}

test "C2: §5.10/§5.11/§4.2 control, event and expression rules" {
    // Oracle: the old analog/stmt.zig `lowerJump`, event.zig, expr.zig,
    // expr_op.zig, expr_select.zig, indirect.zig and timer.zig, through the
    // va/ch03, ch04, ch05 and annex_a fixtures each case names by its code.
    const head = "module m(p); inout p; electrical p;";
    try expectCode(head ++ " analog begin return; I(p) <+ V(p); end endmodule", .E0403);
    try expectCode(head ++ " analog begin break; I(p) <+ V(p); end endmodule", .E0404);
    try expectCode(head ++ " real y; analog begin y = cross(V(p), 1); I(p) <+ y; end endmodule", .E0701);
    try expectCode(head ++ " analog function real f; input x; real x; begin @(cross(x, 1)) f = 1.0; end endfunction analog I(p) <+ f(V(p)); endmodule", .E0702);
    try expectCode(head ++ " real y; analog initial begin @(initial_step) y = 1; end analog I(p) <+ V(p); endmodule", .E0702);
    try expectCode(head ++ " real y; analog begin @(tick) y = 1.0; I(p) <+ y; end endmodule", .E0705);
    try expectCode(head ++ " real y; analog begin @(absdelta(V(p), 0.1)) y = 1.0; I(p) <+ y; end endmodule", .E0513);
    try expectCode(head ++ " string sv; integer k; analog begin sv = \"a\"; k = sv & 3; I(p) <+ k; end endmodule", .E0322);
    try expectCode(head ++ " real r; integer k; analog begin r = V(p); k = &r; I(p) <+ k; end endmodule", .E0319);
    try expectCode(head ++ " real y; analog begin y = V(p, p)[0]; I(p) <+ y; end endmodule", .E0330);
    try expectCode(head ++
        \\ analog function real effect; input x; real x; integer fd; begin fd = $fopen("t.log", "a"); $fclose(fd); effect = x; end endfunction
        \\ real rate; analog begin @(initial_step) rate = 1; @(timer(0, 2 * effect(rate))) rate = 1.5; I(p) <+ rate; end endmodule
    , .E0528);
    // A pure control is recomputed freely: no code.
    var t = try lower(head ++
        \\ analog function real same; input x; real x; begin same = x; end endfunction
        \\ real rate; analog begin @(initial_step) rate = 1; @(timer(0, 2 * same(rate))) rate = 1.5; I(p) <+ rate; end endmodule
    );
    defer t.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, t.codes);
    // §5.6.7 an indirect contribution under a static (parameter) condition.
    var h = try lower("module m(p, c); inout p, c; electrical p, c; parameter integer sel = 1; analog if (sel) V(p) : V(c) == 2.0 * V(p); endmodule");
    defer h.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, h.codes);
    // A 5,000-term left chain is no nesting (E0241 is the nesting cap).
    const terms: [5000][5]u8 = @splat("+ 1.0".*);
    const chain: [5000 * 5]u8 = @bitCast(terms);
    var g = try lower(head ++ " real y; analog begin y = 0.0" ++ chain ++ "; I(p) <+ y * V(p); end endmodule");
    defer g.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, g.codes);
}

test "A.6.2 an `initial` that is no constant shape is a process (#57); its refusals name their own clause" {
    // Provenance: tests/unit/lower_tests.zig:1035 (#57): every body that is
    // not the constant shape (a non-constant right-hand side, a loop, an
    // array element, a system task) is a process that makes the module mixed,
    // never refused; what stays refused is §5.10's `initial_step` in the
    // digital context (E0708) and §6.8's undeclared name (E0313).
    const head = "module m(p); inout p; electrical p; integer q; real v; integer arr[0:3]; initial begin ";
    const tail = " end analog begin v = V(p); I(p) <+ v + q; end endmodule";
    inline for (.{ "q = v;", "for (q = 0; q < 2; q = q + 1) arr[q] = q;", "$display(\"x\");" }) |body| {
        var o = try lower(head ++ body ++ tail);
        defer o.deinit();
        try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    }
    try expectCode(head ++ "@(initial_step) q = 1;" ++ tail, .E0708);
    try expectMessage(head ++ "nope = 1;" ++ tail, .E0313, "`nope`");
}

test "§4.2.4 a localparam zero divisor of `%` or an integer `/` is E0601; a card parameter's zero is not" {
    // Provenance: P7 harvest, tests/unit/proof_tests.zig:497 (the old
    // prover's "class-6 errors carry a real source span"), which the new
    // side accepted. Oracle: §4.2.4 "It shall be an error to pass zero (0)
    // as the second argument to the modulus operator"; a §3.4.5 localparam
    // is on no card, so 0 is its only value, while a parameter's 0 default
    // can be overridden.
    try expectMessage(
        \\module m(p, n); inout p, n; electrical p, n;
        \\  localparam integer d = 0;
        \\  analog I(p, n) <+ V(p, n) * (10 % d);
        \\endmodule
    , .E0601, "`%` divisor is the localparam `d`, the constant 0");
    try expectCode(
        \\module m(p, n); inout p, n; electrical p, n;
        \\  localparam integer d = 0;
        \\  analog I(p, n) <+ V(p, n) * (10 / d);
        \\endmodule
    , .E0601);
    var o = try lower(
        \\module m(p, n); inout p, n; electrical p, n;
        \\  parameter integer d = 0;
        \\  analog I(p, n) <+ V(p, n) * (10 % d);
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
}

test "§3.4.1 W1050 is for a default that is otherwise accepted: a refused default is its error alone" {
    // Oracle: the old driver (the old differential gate on parameter_default_not_constant_
    // rejected.va and variable_in_parameter_initializer.va): its W1050 is a
    // backend warning, so a default refused E0363/E0314 prints that error
    // alone. §3.4.1: such a default is no constant expression; there is no
    // run-time field to warn about.
    var o = try lower(
        \\module m(p, n); inout p, n; electrical p, n;
        \\  parameter real bad = $abstime;
        \\  real scratch;
        \\  parameter real slope = scratch;
        \\  analog I(p, n) <+ V(p, n) * (bad + slope);
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expect(std.mem.findScalar(Diag.Code, o.codes, .E0363) != null);
    try std.testing.expect(std.mem.findScalar(Diag.Code, o.codes, .W1050) == null);
}

test "§4.4 two ports an instance ties to one net are a zero-length branch, not one signal named twice" {
    // Provenance: P7 harvest, old-final:src/elab/elaborate.zig:763 (the old
    // elaborator's §7.1 hand-inserted connect module `bridge u(p, p)`),
    // which the old side accepted. Oracle: §4.4 constrains the access call
    // as written, `I(a, b)`; a resistor with both terminals on one net is a
    // legal netlist, so only `I(p, p)` in the source is E0315 (the T2 row).
    var o = try lower(
        \\module top(p, q); inout p, q; electrical p, q; r u(p, p); r w(p, q); endmodule
        \\module r(a, b); inout a, b; electrical a, b; analog I(a, b) <+ V(a, b) / 1k; endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
}

test "§5.10.3.4 absdelta bounds read from card parameters are not frozen at their defaults" {
    // Provenance: P7 harvest, tests/unit/lower_tests.zig:920 (the old
    // lowering's "absdelta bounds do not freeze card defaults"). Oracle:
    // §5.10.3.4 constrains the values the monitor runs with; a host can
    // replace every default below with legal values, so only a literal
    // bound is refused at compile time (ch07 event_bounds_absdelta_*_rejected).
    var o = try lower(
        \\module ad(p);
        \\  inout p; electrical p;
        \\  parameter real delta = -1.0, ttol = -1.0, etol = -1.0, en = 0.5;
        \\  real sampled;
        \\  always @(absdelta(V(p), delta, ttol, etol, en)) sampled = V(p);
        \\  analog I(p) <+ 0.0;
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try expectCode(
        \\module ad(p);
        \\  inout p; electrical p;
        \\  localparam real delta = -1.0;
        \\  real sampled;
        \\  always @(absdelta(V(p), delta)) sampled = V(p);
        \\  analog I(p) <+ 0.0;
        \\endmodule
    , .E0517);
}

test "§5.10.4 a name that is no declared event is E0705 in both positions, `@(v)` and `-> v`" {
    // Provenance: P7 harvest, tests/unit/lower_tests.zig:878 and :898 (the
    // old lowering's E0705 cases). Oracle: §5.10.4 "An event name shall be
    // declared explicitly before it is used"; §2.8 gives an event a name and
    // no value, so a real variable is no event, and an undeclared trigger
    // target is no hierarchical one (E0235).
    try expectMessage(
        \\module ev(p);
        \\  inout p; electrical p; real v; event tick;
        \\  analog begin
        \\    @(initial_step) -> tick;
        \\    @(tick) v = 1.0;
        \\    @(v) v = 2.0;
        \\    I(p) <+ v;
        \\  end
        \\endmodule
    , .E0705, "`v`");
    try expectMessage(
        \\module ev2(p);
        \\  inout p; electrical p; event tick;
        \\  analog begin
        \\    @(initial_step) -> tock;
        \\    I(p) <+ V(p);
        \\  end
        \\endmodule
    , .E0705, "`tock`");
}

test "§5.10.3.3 a timer's controls are read again at the end when its body moved them, an effect once" {
    // By the clause: `tn` and `rate` are assigned after their events, `t0` is
    // not; `f`'s copy-out (§4.7.2.3) happens at the call alone, so the body
    // holds one addition for it, and none for a second evaluation.
    var o = try lower(
        \\module m(p);
        \\  inout p; electrical p;
        \\  parameter real per = 1u;
        \\  real tn, t0, rate; integer n;
        \\  analog function real f;
        \\    input v; inout c; real v; integer c;
        \\    begin c = c + 1; f = v; end
        \\  endfunction
        \\  analog begin
        \\    t0 = per;
        \\    @(timer(tn)) tn = tn + per;
        \\    @(timer(t0, per)) n = 0;
        \\    @(timer(0, rate * f(per, n))) rate = 2;
        \\  end
        \\endmodule
    );
    defer o.deinit();
    const a = &o.analysis.?;
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    var timers: [3]Air.Inst.Index = undefined;
    var k: usize = 0;
    for (a.air.instructions.items(.tag), a.air.instructions.items(.data), 0..) |tag, data, i| {
        if (tag != .call or a.air.extraData(Air.Call, data.ty_pl.payload).data.callee != @backingInt(vams.SysFn.Tag.timer)) continue;
        timers[k] = @fromBackingInt(@intCast(i));
        k += 1;
    }
    try std.testing.expectEqual(timers.len, k);
    try std.testing.expectEqual(2, a.device.timers.items.len);
    try std.testing.expectEqual(timers[0], a.device.timers.items[0].call);
    try std.testing.expectEqual(timers[2], a.device.timers.items[1].call);
    try std.testing.expectEqual(1, countTag(&o, .iadd));
}

test "§9.5 an unconditional file write in an inlined function is minted in its block" {
    // timer_effectful_file_leaf.va: `$fwrite` deferred to the end read the
    // formal's load inside the function's `block`, out of scope there
    // (`Air.Verify` operand).
    var o = try lower(
        \\module m(p);
        \\  inout p; electrical p;
        \\  analog function real one_write;
        \\    input f; integer f;
        \\    begin $fwrite(f, "x\n"); one_write = 1; end
        \\  endfunction
        \\  real rate; integer fd, fires;
        \\  analog begin
        \\    @(initial_step) begin rate = 1; fd = $fopen("t.log", "w"); end
        \\    @(timer(0, 2 * rate * one_write(fd))) begin
        \\      fires = fires + 1;
        \\      if (fires == 2) rate = 1.5;
        \\    end
        \\    I(p) <+ 0;
        \\  end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    const a = &o.analysis.?;
    try std.testing.expect((try Air.Verify.verify(std.testing.allocator, a.air, &o.zcu.intern_pool)) == null);
}

test "§7.3.6.1 an event-assigned variable a digital process reads counts its assignments (`$assigned.<x>`)" {
    // analog_event_variable_drives_continuous_assign.va: the digital
    // `assign` sees an event at every analog assignment, changed or not;
    // the old rows `held level`, `held $assigned.level`, and one increment
    // per assignment.
    var o = try lower(
        \\module m(p);
        \\  inout p; electrical p;
        \\  real level;
        \\  wire hi;
        \\  assign hi = (level > 0.5);
        \\  analog begin
        \\    @(initial_step) level = 0.75;
        \\    V(p) <+ hi;
        \\  end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    const a = &o.analysis.?;
    const ip = &o.zcu.intern_pool;
    const names = a.device.held.items(.name);
    try std.testing.expectEqual(@as(usize, 2), names.len);
    try std.testing.expectEqualStrings("level", ip.stringToSlice(names[0]));
    try std.testing.expectEqualStrings("$assigned.level", ip.stringToSlice(names[1]));
    try std.testing.expectEqual(@as(usize, 1), countTag(&o, .iadd));
}

test "§5.3.2 a named block's array read before written is held, with its initializer" {
    // dynamic_multidim_scope.va's `inner.a` (the old `held inner.a`).
    var o = try lower(
        \\module m(p);
        \\  inout p; electrical p;
        \\  integer i;
        \\  real r;
        \\  analog begin
        \\    begin : inner
        \\      real a[0:1] = '{10.0, 11.0};
        \\      i = 1;
        \\      r = a[i];
        \\      a[i] = 33.0;
        \\    end
        \\    I(p) <+ r * V(p);
        \\  end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    const a = &o.analysis.?;
    const ip = &o.zcu.intern_pool;
    const k = for (a.device.held.items(.name), 0..) |n, k| {
        if (std.mem.eql(u8, ip.stringToSlice(n), "inner.a")) break k;
    } else return error.TestUnexpectedResult;
    try std.testing.expectEqual(@as(u32, 2), a.device.held.items(.count)[k]);
    const elems = ip.indexToKey(a.device.held.items(.init)[k]).aggregate.elems;
    try std.testing.expectEqual(@as(usize, 2), elems.len);
    for (elems, [_]f64{ 10, 11 }) |e, want| try std.testing.expectEqual(want, ip.indexToKey(e).float);
}

test "§4.7.2.3 a string function's unassigned return is the empty string, an Air string" {
    var o = try lower(
        \\module m(p);
        \\  inout p; electrical p;
        \\  string t;
        \\  analog function string f; input x; real x; begin end endfunction
        \\  analog begin t = f(1.0); I(p) <+ V(p); end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    const a = &o.analysis.?;
    try std.testing.expect((try Air.Verify.verify(std.testing.allocator, a.air, &o.zcu.intern_pool)) == null);
}

/// The `net` rows of `body`, in order, against `want`.
fn expectNets(comptime body: []const u8, want: []const []const u8) !void {
    var o = try lower(body);
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    const d = &o.analysis.?.device;
    var got: std.ArrayList([]const u8) = .empty;
    for (d.nodes.items(.name), d.nodes.items(.kind)) |n, k| if (k == .net) try got.append(o.arena.allocator(), o.zcu.intern_pool.stringToSlice(n));
    try std.testing.expectEqual(want.len, got.items.len);
    for (want, got.items) |w, g| try std.testing.expectEqualStrings(w, g);
}

test "§2.7.1 an escaped name's `.` is no path: `u.\\x.y ` and `u.x.y` are two nodes" {
    // escaped_period_is_not_a_path.va (the old parser's space for the `.`).
    try expectNets(
        \\module leaf(q); inout q; electrical q; electrical y;
        \\  analog I(q, y) <+ V(q, y);
        \\endmodule
        \\module mid(p); inout p; electrical p; electrical \x.y ;
        \\  leaf x(p);
        \\  analog I(p, \x.y ) <+ V(p, \x.y );
        \\endmodule
        \\module top(a); inout a; electrical a;
        \\  mid u(a);
        \\  analog V(a) <+ 3.0;
        \\endmodule
    , &.{ "a", "u.x y", "u.x.y" });
}

test "§2.7.1 an escaped `\\bus[0] ` is no element of the vector `bus`" {
    // escaped_name_vs_vector_element.va (the old `netKey` keeps its `\`).
    try expectNets(
        \\module top(a); inout a; electrical a;
        \\  electrical [0:1] bus;
        \\  electrical \bus[0] ;
        \\  analog begin I(a, bus[0]) <+ V(a, bus[0]); I(a, \bus[0] ) <+ V(a, \bus[0] ); end
        \\endmodule
    , &.{ "a", "bus[0]", "bus[1]", "\\bus[0]" });
}

test "Annex F.2.1 an out-of-context declaration declares no net of its own" {
    // out_of_context_declaration.va: `ca.p` is the child's port, no row here.
    try expectNets(
        \\module c(p); inout p; electrical p; endmodule
        \\module top(a); inout a; electrical a;
        \\  c ca(a);
        \\  electrical ca.p;
        \\  analog I(a) <+ V(a);
        \\endmodule
    , &.{"a"});
}

test "§7.2.2 a child port on a parent variable or a digital-owned net is no node" {
    // specify_paths_design_runs.va's `reg a` and real_value_inout_port_accepted.va's
    // `wreal w` (the old flattener renames the port to the parent's name).
    try expectNets(
        \\module kid(a); input a; endmodule
        \\module top(p); inout p; electrical p;
        \\  reg a;
        \\  kid u(a);
        \\  analog I(p) <+ V(p);
        \\endmodule
    , &.{"p"});
    try expectNets(
        \\module top(p); inout p; electrical p;
        \\  wreal w;
        \\  io u(w);
        \\  analog I(p) <+ w * V(p);
        \\endmodule
        \\module io(p); inout wreal p; assign p = 2.25; endmodule
    , &.{"p"});
}

test "§7.8.5.1 a primitive terminal's connect module has its discrete net" {
    // digital_primitive_on_mixed_net_with_default_discipline.va: the old
    // `insert.plan` adds the bridge's segment net after the declared ones.
    // `default_discipline logic` over the whole source, as the fixture's.
    var o = try lowerWith(
        \\discipline logic; domain discrete; enddiscipline
        \\connectmodule br(d, e); inout d, e; logic d; electrical e; endmodule
        \\module top(p, n); inout p, n; electrical p, n;
        \\  wire a, b;
        \\  and g1(p, a, b);
        \\  analog I(p, n) <+ 0.0;
        \\endmodule
        \\connectrules r; connect br; endconnectrules
    , .{ .disciplines = &.{.{ .at = 0, .qualifier = null, .discipline = "logic" }} });
    defer o.deinit();
    const d = &(o.analysis orelse return error.TestUnexpectedResult).device;
    var last: []const u8 = "";
    for (d.nodes.items(.name), d.nodes.items(.kind)) |n, k| if (k == .net) {
        last = o.zcu.intern_pool.stringToSlice(n);
    };
    try std.testing.expectEqualStrings("p__br__logic.d", last);
}

test "§3.6.5/Annex F an implicit net is a row where the first disciplined port reaches it" {
    // The old binary's rows (`resolveDiscipline` adds the net while binding
    // that port, depth first); research/plan/lower-numbers.md LN3.
    try expectNets(
        \\module top; leaf u1(n1); leaf u2(n2); endmodule
        \\module leaf(out); inout out; electrical out, x;
        \\  analog I(out, x) <+ V(out, x);
        \\endmodule
    , &.{ "n1", "u1.x", "n2", "u2.x" });
    try expectNets(
        \\module top; mid m(n1); endmodule
        \\module mid(out); inout out; electrical y;
        \\  leaf l(out);
        \\  analog I(y) <+ V(y);
        \\endmodule
        \\module leaf(out); inout out; electrical out, x;
        \\  analog I(out, x) <+ V(out, x);
        \\endmodule
    , &.{ "m.y", "n1", "m.l.x" });
}

/// The `param` rows of `body`'s tables, in order, against `want`.
fn expectParams(comptime body: []const u8, want: []const []const u8) !void {
    var o = try lower(body);
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    var got: std.ArrayList([]const u8) = .empty;
    var lines = std.mem.tokenizeScalar(u8, o.tables, '\n');
    while (lines.next()) |l| if (std.mem.cutPrefix(u8, l, "param ")) |n| try got.append(o.arena.allocator(), n);
    try std.testing.expectEqual(want.len, got.items.len);
    for (want, got.items) |w, g| try std.testing.expectEqualStrings(w, g);
}

test "§7.3.1 the digital rows come by owner kind over the whole design: assignments, then processes" {
    // The old `declareDiscreteInputs` over the flattened design: `u.w`, `a`, `u.r`.
    try expectParams(
        \\module top(p); inout p; electrical p;
        \\  reg a;
        \\  initial #1 a = 1;
        \\  kid u();
        \\  analog I(p) <+ a * V(p);
        \\endmodule
        \\module kid;
        \\  wire w; reg r; real x;
        \\  assign w = r;
        \\  initial #1 r = 1;
        \\  analog x = w + r;
        \\endmodule
    , &.{ "u.w", "a", "u.r" });
}

test "§7.2.2/§6.6 an `always` inside a generate block makes the module mixed" {
    // generate_block_event_declaration.va: `hits` is a digital row.
    try expectParams(
        \\module top(p); inout p; electrical p;
        \\  integer hits;
        \\  initial hits = 0;
        \\  generate if (1) begin : g
        \\    always #1 hits = hits + 1;
        \\  end endgenerate
        \\  analog I(p) <+ hits * V(p);
        \\endmodule
    , &.{"hits"});
}

test "IEEE 1364-2005 §5.4.1/§5.5 a run-time `$clog2` argument is evaluated at its own width" {
    // clog2_nested_contexts.va with `a` a card value, by hand: at signed 4
    // bits 7 + 1 wraps to -8, / 2 is -4 = 1100b, ceiling log 4 (32-bit
    // arithmetic masked after gives 8 / 2 = 4, ceiling log 2). A shift count
    // is self-determined: with `c = 4'hf`, c + 1 wraps to 0 at 4 bits, so
    // 80 >> 0 = 128, ceiling log 7 (at the parent's 8 bits it is 16: 0).
    var o = try lower(
        \\module m(p); inout p; electrical p;
        \\  parameter signed [3:0] a = 4'sh6;
        \\  parameter [3:0] c = 4'h1;
        \\  integer r, k;
        \\  analog begin r = $clog2((a + 4'sh1) / 4'sh2); k = $clog2(8'h80 >> (c + 4'h1)); I(p) <+ (100 * r + k) * V(p); end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expectEqual(@as(f64, 407.0), try o.valueWith(0, 0, &.{1.0}, &.{ .{ "a", .{ .int = 7 } }, .{ "c", .{ .int = 15 } } }));
}

test "A.6.2 an `initial` whose value is a `$clog2` call is a constant start value" {
    // ieee_1364_system_functions_in_both_contexts.va: no row, k starts at 4.
    var o = try lower(
        \\module top(p); inout p; electrical p;
        \\  integer k;
        \\  initial k = $clog2(9);
        \\  analog I(p) <+ k * V(p);
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expect(std.mem.find(u8, o.tables, "param") == null);
    try std.testing.expectEqual(@as(f64, 4.0), try o.value(0, 0, &.{1.0}));
}

test "C3: §4.5 operator arguments, §7.3.2.1 finite contributions, §2.9 statement attributes" {
    // Oracle: the old analog/analog_op.zig, contrib.zig, finite.zig,
    // reactive.zig, param.zig and var.zig rules, through the va/ch03, ch04,
    // ch05, ams/ch07 and spice fixtures each case names by its code.
    const head = "module m(p); inout p; electrical p;";
    try expectCode(head ++ " analog I(p) <+ absdelay(V(p)); endmodule", .E0505);
    try expectCode(head ++ " analog I(p) <+ laplace_np(V(p), , '{1.0, 1n}); endmodule", .E0505);
    try expectCode(head ++ " analog I(p) <+ laplace_nd(V(p), {6.0}, {3.0, 1n}); endmodule", .E0572);
    try expectCode(head ++ " analog I(p) <+ laplace_nd(V(p), 1.0, '{1.0, 1.0}); endmodule", .E0572);
    try expectCode(head ++ " analog V(p) <+ zi_nd(V(p), '{1.0}, '{1.0}, 1n, 0); endmodule", .E0518);
    try expectCode(head ++ " real bad; analog begin bad = 1.0/0.0; I(p) <+ bad + 0.0*V(p); end endmodule", .E0424);
    try expectCode(head ++ " analog begin (* vera_nodiff *) I(p) <+ V(p); end endmodule", .E0526);
    try expectCode(head ++ " parameter integer check = 0; analog begin (* vera_lte = check *) I(p) <+ ddt(1e-12 * V(p)); end endmodule", .E0523);
    try expectCode(head ++ " (* vera_scratch *) genvar i; analog I(p) <+ V(p); endmodule", .E0535);
    try expectCode(head ++ " (* vera_scratch *) real level; initial level = 1.25; analog I(p) <+ level * V(p); endmodule", .E0537);
    // The legal neighbours: a null zeros slot of `_zd`, a finite constant.
    var o = try lower(head ++ " real y, ok; analog begin ok = 1.0/2.0; y = laplace_zd(V(p), , '{4.0, 1.0}); I(p) <+ y + ok * V(p); end endmodule");
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
}

test "§3.4.7/§9.18 the root's `$mfactor` alias row follows the digital rows" {
    // The old `declareAliasParams` runs after `declareDiscreteInputs`.
    try expectParams(
        \\module top(p); inout p; electrical p;
        \\  aliasparam m = $mfactor;
        \\  reg a;
        \\  initial #1 a = 1;
        \\  analog I(p) <+ a * V(p);
        \\endmodule
    , &.{ "a", "m" });
}

test "§6.4/§7.8.4 a paramset instance keeps its level rows when connect insertion renumbers the instances" {
    // The bridge under `m` is appended last and `connect.preorder` moves it
    // before `u`: `Zcu.ps_levels` must follow `u` to its new index.
    try expectParams(
        \\module top(p); inout p; electrical p;
        \\  mid m(p);
        \\  fast u(p);
        \\  analog I(p) <+ V(p);
        \\endmodule
        \\discipline logic; domain discrete; enddiscipline
        \\connectmodule d2a(c, e); input c; output e; logic c; electrical e; endmodule
        \\module dleaf(o); output o; logic o; endmodule
        \\module mid(o); output o; electrical o; dleaf x(o); endmodule
        \\paramset fast core; parameter real g = 2.0; .k = g; endparamset
        \\module core(p); inout p; electrical p; parameter real k = 1.0; analog I(p) <+ k * V(p); endmodule
        \\connectrules r; connect d2a; endconnectrules
    , &.{ "u.fast.g", "u.k" });
}

test "C4: §3.4/§4.7.1/§6.3/§6.6.1/§6.8 parameter and name rules" {
    // Oracle: the old analog/expr_name.zig, param.zig, assign.zig, var.zig
    // and elab/override.zig rules, through the va/ch03, ch04, ch06 and ch09
    // fixtures each case names by its code.
    const head = "module m(p); inout p; electrical p;";
    try expectCode(head ++ " parameter real slope = offset; parameter real offset = 1.0; analog I(p) <+ slope * V(p); endmodule", .E0314);
    try expectCode(head ++ " real scratch; parameter real slope = scratch; analog begin scratch = 1.0; I(p) <+ slope * V(p); end endmodule", .E0314);
    try expectCode(head ++ " parameter real gain = 1.0; analog begin gain = 3.0; I(p) <+ gain * V(p); end endmodule", .E0312);
    try expectCode(head ++ " real outer; analog function real f; input x; real x; begin f = x + outer; end endfunction analog I(p) <+ f(V(p)); endmodule", .E0314);
    try expectCode(head ++ " genvar i; analog I(p) <+ i * V(p); endmodule", .E0314);
    try expectCode(head ++ " parameter real k = 1.0; parameter real k = 2.0; analog I(p) <+ k * V(p); endmodule", .E0362);
    try expectCode(head ++ " parameter real dtemp = 0; parameter real trise = 1; aliasparam trise = dtemp; analog I(p) <+ dtemp * V(p); endmodule", .E0331);
    try expectCode(head ++ " parameter real r = 1.0; aliasparam res = rr; analog I(p) <+ V(p) / r; endmodule", .E0303);
    try expectCode(
        \\module top(p); inout p; electrical p; leaf u(p); defparam u.g = $abstime; analog I(p) <+ V(p); endmodule
        \\module leaf(a); inout a; electrical a; parameter real g = 1.0; analog I(a) <+ g * V(a); endmodule
    , .E0363);
    // The legal neighbours: an earlier parameter, a function's own local.
    var o = try lower(head ++ " parameter real a = 1.0; parameter real b2 = a * 2; analog function real f; input x; real x, t; begin t = x; f = t + a; end endfunction analog I(p) <+ f(V(p)) * b2; endmodule");
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
}

test "§2.9 a `vera_scratch` array of a named block is no held state" {
    // vera_scratch_starts_each_evaluation.va's `body.ct` (the old held.mark).
    var o = try lower(
        \\module m(p); inout p; electrical p;
        \\  integer w; real r;
        \\  analog begin : body
        \\    (* vera_scratch *) integer ct[0:3];
        \\    w = ($abstime < 0.5) ? 1 : 2;
        \\    ct[w] = 3;
        \\    r = ct[1];
        \\    I(p) <+ r * V(p);
        \\  end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expect(std.mem.find(u8, o.tables, "held body.ct") == null);
}

test "§3.4.4 a default over a constant array-parameter element re-derives from the element's row" {
    // integer_parameter_precision_real_dependents_host.va's `c = aa[1] / 2`:
    // a host card that moves `aa[1]` moves `c`.
    var o = try lower(
        \\module m(p); inout p; electrical p;
        \\  parameter integer aa[1:0] = '{7, 9};
        \\  parameter real c = aa[1] / 2;
        \\  analog I(p) <+ c * V(p);
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    const d = &o.analysis.?.device;
    for (d.params.items(.name), d.params.items(.derive)) |n, r| {
        if (std.mem.eql(u8, o.zcu.intern_pool.stringToSlice(n), "c")) return std.testing.expect(r != .none);
    }
    return error.TestUnexpectedResult;
}

test "§9.7.3 `$fatal`'s finish_number is 0, 1 or 2 (E0824); a message first is no number" {
    try expectCode(
        \\module m(p); inout p; electrical p;
        \\  analog begin if (V(p) > 10.0) $fatal(3, "x"); I(p) <+ V(p); end
        \\endmodule
    , .E0824);
    var o = try lower(
        \\module m(p); inout p; electrical p;
        \\  analog begin if (V(p) > 10.0) $fatal(2, "x"); if (V(p) > 20.0) $fatal("y"); I(p) <+ V(p); end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
}

test "A.9.3 a defparam path's index is a constant_expression (E0231)" {
    try expectCode(
        \\module c(a); inout a; electrical a; parameter real r = 1.0;
        \\  analog I(a) <+ V(a) / r;
        \\endmodule
        \\module m(p); inout p; electrical p; integer v;
        \\  c u[1:0](p);
        \\  defparam u[v].r = 2.0;
        \\endmodule
    , .E0231);
}

test "§4.2.13 a concatenation with a call is packed at run time, each operand once (replication_zero_effect)" {
    // Oracle: IEEE 1364-2005 §5.1.14 by hand. {1'b1, {0{f}}, 4'b0101} is
    // 1_0101 = 21; a zero replication still calls f once. {4{f}} of a 32-bit
    // f = 7 keeps the low word, 7, and calls f once: count ends 2.
    var o = try lower(
        \\module m(p, n); inout p, n; electrical p, n; integer count, a, c;
        \\  analog function integer bump; inout calls; integer calls;
        \\    begin calls = calls + 1; bump = 7; end
        \\  endfunction
        \\  analog begin
        \\    count = 0;
        \\    a = {1'b1, {0{bump(count)}}, 4'b0101};
        \\    c = {4{bump(count)}};
        \\    I(p, n) <+ a * 1000000 + c * 1000 + count;
        \\  end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expect(o.analysis != null);
    try std.testing.expectEqual(@as(f64, 21_007_002), try o.value(0, 0, &.{ 0, 0 }));
}

test "§4.2.13 an unsized operand has no bit width (E0216)" {
    try expectCode(
        \\module m(p); inout p; electrical p; integer x;
        \\  analog begin x = {1, 4'b0101}; I(p) <+ x * V(p); end
        \\endmodule
    , .E0216);
}

test "§7.3.3 an access function of a discrete net in a digital process is E0501" {
    try expectCode(
        \\discipline logic; domain discrete; enddiscipline
        \\module m(p, dn); inout p; electrical p; input dn; logic dn; wire dn; real r;
        \\  always @(dn) r = V(dn);
        \\  analog I(p) <+ V(p);
        \\endmodule
    , .E0501);
}

/// Lowers `body`, no codes, and holds its tables to every `has` line and
/// none of `lacks` (the tables printed on a miss).
fn expectRows(comptime body: []const u8, has: []const []const u8, lacks: []const []const u8) !void {
    var o = try lower(body);
    defer o.deinit();
    if (o.codes.len != 0) {
        std.debug.print("codes {any}\n", .{o.codes});
        return error.TestUnexpectedResult;
    }
    for (has) |h| if (std.mem.find(u8, o.tables, h) == null) {
        std.debug.print("tables lack `{s}`:\n{s}\n", .{ h, o.tables });
        return error.TestUnexpectedResult;
    };
    for (lacks) |h| if (std.mem.find(u8, o.tables, h) != null) {
        std.debug.print("tables hold `{s}`:\n{s}\n", .{ h, o.tables });
        return error.TestUnexpectedResult;
    };
}

test "§3.7.1 a wire merged through a port with a child's wreal is a wreal: no node (wreal_wire_port_merge)" {
    // Oracle: the old side's tables, `param link real` and no `link` node.
    try expectRows(
        \\module top(out); output out; electrical out; wire link;
        \\  drv d(link); probe p(link, out);
        \\endmodule
        \\module drv(o); output o; wreal o; assign o = 2.5; endmodule
        \\module probe(in, out); input in; output out; wreal in; electrical out;
        \\  analog V(out) <+ in;
        \\endmodule
    , &.{"link"}, &.{ "node link", "node d.o" });
}

test "§7.2.2 a child's discrete input driven by a parent reg reads the parent's row by its name (x_case_equality_input_net)" {
    // Oracle: the old side's tables, `param d integer` (not `u.dnet`).
    try expectRows(
        \\discipline logic; domain discrete; enddiscipline
        \\module top(p); inout p; electrical p; reg d; electrical a;
        \\  initial d = 1'b1;
        \\  leaf u(d, a);
        \\  analog I(p) <+ V(p);
        \\endmodule
        \\module leaf(dnet, anet); input dnet; output anet; wire dnet; logic dnet; electrical anet;
        \\  analog V(anet) <+ (dnet === 1'b1) ? 5.0 : 0.0;
        \\endmodule
    , &.{"param d\n"}, &.{"u.dnet"});
}

test "§3.2 an output variable port is no node, read or not: time, integer" {
    // Oracle: A.2.1.2 `output_declaration ::= output output_variable_type
    // list_of_variable_port_identifiers` declares a variable, not a net (the
    // old side's `x[t]`, output_variable_port_written, is a ruling).
    try expectRows(
        \\module m(p, t, o); inout p; electrical p;
        \\  output time t; output integer o;
        \\  initial begin t = 12; o = 3; end
        \\  analog I(p) <+ V(p);
        \\endmodule
    , &.{"node p"}, &.{ "node t", "node o" });
}

test "§9.4.1 a flow read inside an assignment-pattern actual of a strobe reads the retained sum (strobe_flow_read_inside_array_pattern_argument)" {
    // Oracle: the old side's tables: no `flow(p,n)` unknown; the plain read
    // beside it is the control.
    try expectRows(
        \\module m(p, n); inout p, n; electrical p, n; branch (p, n) br;
        \\  analog function real first; input [0:1] a; real a[0:1]; first = a[0]; endfunction
        \\  analog begin
        \\    $strobe("%g %g", I(br), first('{I(br), 0.0}));
        \\    I(br) <+ 2.0;
        \\  end
        \\endmodule
    , &.{"contrib flow"}, &.{"branch_flow"});
}

test "§4.2.13/§3.2.1 an integer concatenation is at most 32 bits (E0217)" {
    try expectCode(
        \\module m(p); inout p; electrical p;
        \\  parameter integer k = {32'd1, 1'b1};
        \\  analog I(p) <+ k * V(p);
        \\endmodule
    , .E0217);
    try expectCode(
        \\module m(p); inout p; electrical p; integer x;
        \\  analog begin x = {32'd1, 1'b1}; I(p) <+ x * V(p); end
        \\endmodule
    , .E0217);
}

test "§7.3.2 a digital initial value the analog block reads folds, or is E0433 (IEEE 5.1.5: 1 / 0 is x)" {
    try expectCode(
        \\module m(p); inout p; electrical p; integer d;
        \\  initial d = 1 / 0;
        \\  analog I(p) <+ d * V(p);
        \\endmodule
    , .E0433);
}

test "C7: §4.4/§3.6.2/§5.5.1 access functions: generic spelling, discipline match, nets with no node" {
    // Oracle: the old analog/branch.zig (`generic_potential`/`generic_flow`,
    // `checkAccessMatch`, `branchOf`), through the va/ch03-05, annex_d and
    // ams/ch07 fixtures each case names by its code; the generic spelling
    // against the `I`/`V` spelling of the same resistor (a metamorphic pair).
    var named = try lower("module m(p, n); inout p, n; electrical p, n; analog I(p, n) <+ V(p, n) / 1e3; endmodule");
    defer named.deinit();
    var generic = try lower("module m(p, n); inout p, n; electrical p, n; analog flow(p, n) <+ potential(p, n) / 1e3; endmodule");
    defer generic.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, generic.codes);
    try std.testing.expectEqualStrings(named.tables, generic.tables);
    try expectCode("discipline dd; domain discrete; enddiscipline module m(p); inout p; electrical p; dd n; analog begin V(n) <+ 0.0; I(p) <+ V(p); end endmodule", .E0501);
    try expectCode("module m(p); inout p; electrical p; wire w; analog I(p) <+ V(w); endmodule", .E0337);
    try expectCode("module m(p); inout p; electrical p; parameter real V = 1.0; analog I(p) <+ V(p); endmodule", .E0501);
    try expectCode("nature Charge; access = Q; units = \"C\"; abstol = 1e-14; endnature module m(p); inout p; electrical p; analog I(p) <+ Q(p); endmodule", .E0501);
    try expectCode("module m(p); inout p; electrical p; analog I(p) <+ foo(p); endmodule", .E0512);
    // `ground g;` before `electrical g;` is one continuous net.
    var g = try lower("module m(p); inout p; electrical p; ground g; electrical g; analog I(p) <+ V(p, g); endmodule");
    defer g.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, g.codes);
}

test "C15: §3.4/§6.6.2 a block parameter is a card row; a generate block's localparam a constant" {
    // Oracle: the old side's rows (desc_units_parameter_rows: a block
    // `parameter` prints after the module's, by its bare name) and §6.6.2
    // (only the selected arm's localparam exists, no row).
    try expectTables(
        \\module m(p); inout p; electrical p;
        \\  analog begin : calc parameter real scale = 2.0; I(p) <+ scale * V(p); end
        \\endmodule
    , "node p net\nparam scale\ncontrib flow p gnd\n");
    var o = try lower(
        \\module m(p); inout p; electrical p; parameter integer sel = 1;
        \\  if (sel) begin : on localparam real ww = 2.0; analog I(p) <+ ww * V(p); end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expect(std.mem.find(u8, o.tables, "param ww") == null);
}

test "C6: §3.6.3/§3.6.4/§3.12 net and branch declarations" {
    // Oracle: the old analog/node.zig, node_discipline.zig and node_ref.zig
    // rules, through the va/ch03, ch04, ch05, ch10, annex_a and ams/ch03
    // fixtures each case names by its code; a branch array's elements are
    // distinct branches (two contribution rows over one pair).
    var o = try lower(
        \\module m(p, n); inout p, n; electrical p, n; branch (p, n) pair[0:1];
        \\  analog begin I(pair[0]) <+ V(pair[0]); I(pair[1]) <+ 2 * V(pair[1]); end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expectEqual(@as(usize, 2), std.mem.count(u8, o.tables, "contrib flow"));
    const head = "module m(p); inout p; electrical p;";
    try expectCode(head ++ " electrical [3:0] a; electrical z; branch (a[1:2], z) bad; analog I(p) <+ V(p); endmodule", .E0352);
    try expectCode(head ++ " electrical [3:0] a; electrical [1:0] c; branch (a, c) bad; analog I(p) <+ V(p); endmodule", .E0353);
    try expectCode(head ++ " electrical mid; branch (<mid>) pb; analog I(p) <+ V(p); endmodule", .E0372);
    try expectCode(head ++ " real v; electrical q = v; analog I(p) <+ V(p); endmodule", .E0365);
    try expectCode(head ++ " electrical [1:0] v; integer k; analog begin k = 1; I(v[k]) <+ V(p); end endmodule", .E0352);
    try expectCode(head ++ " electrical [1:0] v; analog I(p) <+ V(v); endmodule", .E0351);
}

test "C16: §3.2.2/§5.7/A.8.1 aggregates: whole arrays, patterns, sub-arrays, part-selects" {
    // Oracle: the old analog/slice.zig, shape.zig, assign.zig and
    // expr_concat.zig rules through the va/ch03-05 and annex_a fixtures each
    // case names by its code; values by hand: the swap moves 2.0 into A[0].
    const head = "module m(p); inout p; electrical p;";
    var o = try lower(head ++ " real A[0:1], B[0:1]; analog begin B = '{1.0, 2.0}; A = B; A = '{A[1], A[0]}; I(p) <+ A[0] * V(p); end endmodule");
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expectEqual(@as(f64, 1.0), try o.value(0, 0, &.{0.5}));
    try expectCode(head ++ " real A[0:2]; analog begin A = '{1.0, 2.0}; I(p) <+ A[0] * V(p); end endmodule", .E0429);
    try expectCode(head ++ " real A[0:2]; analog begin A = '{1.0, , 2.0}; I(p) <+ A[0] * V(p); end endmodule", .E0894);
    try expectCode(head ++ " real A[0:3]; integer n; analog begin n = 2; A = '{n{1.0, 2.0}}; I(p) <+ A[0] * V(p); end endmodule", .E0223);
    try expectCode(head ++ " analog I(p) <+ '{1.0, 2.0} * V(p); endmodule", .E0509);
    try expectCode(head ++ " parameter real c[0:1] = '{1.0, 2.0}; analog begin c = '{3.0, 4.0}; I(p) <+ c[0] * V(p); end endmodule", .E0312);
    try expectCode(head ++ " integer a, b; analog begin b = 1; {2{a}} = b; I(p) <+ a * V(p); end endmodule", .E0317);
    try expectCode(head ++ " real x; integer k; analog begin x = 1.0; k = {x}; I(p) <+ k * V(p); end endmodule", .E0327);
    // A replicated parameter initializer folds element by element.
    var r = try lower(head ++ " parameter real c[0:2] = '{3{1.5}}; analog I(p) <+ c[2] * V(p); endmodule");
    defer r.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, r.codes);
}

test "C9: §7.2/§7.3.1 a discrete, wreal or variable port read by an analog block is a host row" {
    // Oracle: the old elab/ports.zig `bindNet` and analog/discrete_input.zig
    // rows (ams/ch06 real_valued_wreal_port, annex_c real_value_port_accepted):
    // the child's `wreal` port reads the parent's `w` row, no node `u.p`.
    var o = try lower(
        \\module top(out); output out; electrical out; wreal w; assign w = 0.375; kid u(w, out); endmodule
        \\module kid(p, out); input wreal p; output out; electrical out; analog V(out) <+ p; endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expect(std.mem.find(u8, o.tables, "u.p") == null);
    try std.testing.expect(std.mem.find(u8, o.tables, "param w") != null);
    // A root's variable port the analog block reads.
    var r = try lower("module m(o, p); output integer o; inout p; electrical p; initial o = -7; analog I(p) <+ o * V(p); endmodule");
    defer r.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, r.codes);
}

test "§3.4.4 a multidimensional array parameter's nested pattern default is of its size" {
    // Oracle: ch03_data_types/dynamic_multidim_parameter_index.va, which the
    // old side elaborates (no E0921): the default's 2 x 2 elements fill
    // `[5:4][0:1]` row-major.
    var o = try lower("module m(p); inout p; electrical p; parameter real src[5:4][0:1] = '{'{10,11},'{20,21}}; analog I(p) <+ src[4][1] * V(p); endmodule");
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expectEqual(@as(f64, 10.5), try o.value(0, 0, &.{0.5}));
}

test "C10: §7.3.2 four-state comparison over a digital input's `__xz` row" {
    // Oracle: the old analog/expr_case.zig planes and discrete_input.zig's
    // `<name>__xz` row (receiver_reads_loaded_analog_state, xz_* fixtures);
    // values by hand: `drive === 1'b1` takes 2.0 when drive = 1 and its
    // unknown plane is 0, and 0.0 when the plane says x.
    const head = "module m(p); inout p; electrical p; reg drive; initial drive = 0; always #1 drive = ~drive; ";
    var o = try lower(head ++ "analog I(p) <+ (V(p) - ((drive === 1'b1) ? 2.0 : 0.0)) / 1000.0; endmodule");
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    const at = std.mem.find(u8, o.tables, "param drive\n") orelse return error.TestUnexpectedResult;
    try std.testing.expect(std.mem.startsWith(u8, o.tables[at..], "param drive\nparam drive__xz\n"));
    // Read another way too: no unknown plane.
    var t = try lower(head ++ "analog I(p) <+ ((drive === 1'b1) ? 1.0 : 0.0) * drive * V(p); endmodule");
    defer t.deinit();
    try std.testing.expect(std.mem.find(u8, t.tables, "drive__xz") == null);
    // `!==` counts too.
    var n = try lower(head ++ "analog I(p) <+ ((drive !== 1'bz) ? 1.0 : 0.0) * V(p); endmodule");
    defer n.deinit();
    try std.testing.expect(std.mem.find(u8, n.tables, "drive__xz") != null);
    try expectCode(head ++ "analog I(p) <+ ((drive == 1'bx) ? 1.0 : 0.0) * V(p); endmodule", .E0130);
    var c = try lower(head ++ "analog case (drive) 1'bx: I(p) <+ V(p); 1'bz: I(p) <+ 2 * V(p); default: I(p) <+ 3 * V(p); endcase endmodule");
    defer c.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, c.codes);
}

test "C13: §5.4.3 a port's flow below the root reads its ammeter" {
    // Oracle: the old elab/ports.zig `PortAmmeter` and analog/expr_access.zig
    // `ammeterFlow`: each instance's read port keeps a node of its own, and
    // the pair (net, port) gets a flow unknown.
    var o = try lower(
        \\module top(p); inout p; electrical p; kid u1(p); kid u2(p); endmodule
        \\module kid(a); inout a; electrical a; parameter real r = 1k;
        \\  analog begin I(a) <+ V(a) / r; $strobe("%g", I(<a>)); end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    inline for (.{ "node u1.a", "node u2.a", "node flow(p,u1.a)", "node flow(p,u2.a)" }) |row|
        try std.testing.expect(std.mem.find(u8, o.tables, row) != null);
    try expectCode("module m(p); inout [1:0] p; electrical [1:0] p; integer k; analog begin k = 1; I(p[0]) <+ V(p[0]); $strobe(\"%g\", I(<p[k]>)); end endmodule", .E0352);
}

test "C17: §4.7.2.3 array formals take an array or a pattern, and write an output back" {
    // Oracle: the old analog/func.zig `inlineUserFuncPre` (one cell per
    // element, copied in and back); values by hand: sum2 of {1, 2} is a
    // conductance of 3, read at V(p) = 0.5 as 1.5.
    const fns = "module m(p); inout p; electrical p; analog function real sum2; input a; real a[0:1]; sum2 = a[0] + a[1]; endfunction ";
    var o = try lower(fns ++ "real v[0:1]; analog begin v[0] = 1; v[1] = 2; I(p) <+ sum2(v) * V(p); end endmodule");
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expectEqual(@as(f64, 1.5), try o.value(0, 0, &.{0.5}));
    var q = try lower(fns ++ "analog I(p) <+ sum2('{1.0, 2.0}) * V(p); endmodule");
    defer q.deinit();
    try std.testing.expectEqual(@as(f64, 1.5), try q.value(0, 0, &.{0.5}));
    // An output array formal written back to the caller's array.
    var w = try lower("module m(p); inout p; electrical p; analog function real fill; input x; output a; real x, a[0:1]; begin a[0] = x; a[1] = 2 * x; fill = 0; end endfunction real v[0:1], d; analog begin d = fill(1.0, v); I(p) <+ v[1] * V(p); end endmodule");
    defer w.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, w.codes);
    try std.testing.expectEqual(@as(f64, 1.0), try w.value(0, 0, &.{0.5}));
    try expectCode(fns ++ "real x; analog begin x = 1; I(p) <+ sum2(x) * V(p); end endmodule", .E0511);
    try expectCode(fns ++ "analog I(p) <+ sum2('{1.0, 2.0, 3.0}) * V(p); endmodule", .E0511);
}

test "C11: §7.3.4 a named event a digital process triggers is a D2A site: its `__d2a0` row runs the body" {
    var o = try lower(
        \\module top(p); inout p; electrical p;
        \\  event e; integer n;
        \\  initial begin #10 -> e; end
        \\  analog begin @(e) n = n + 1; I(p) <+ 1m * n; end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expect(std.mem.find(u8, o.tables, "param __d2a0\n") != null);
    try std.testing.expectEqual(@as(usize, 1), std.mem.count(u8, o.tables, "param "));
    try std.testing.expectEqual(@as(f64, 1e-3), try o.valueWith(0, 0, &.{0}, &.{.{ "__d2a0", .{ .int = 1 } }}));
    try std.testing.expectEqual(@as(f64, 0), try o.valueWith(0, 0, &.{0}, &.{.{ "__d2a0", .{ .int = 0 } }}));
    // The runner flips `__d2a0` per tick: `n` is no held value codegen may prune.
    try std.testing.expectEqualSlices(bool, &.{false}, o.analysis.?.device.held.items(.prunable));
}

test "C11: §7.3.4 `@(posedge clk)` over a digital reg is a site; the body reads `d`'s region-1b snapshot" {
    try expectParams(
        \\module top(p); inout p; electrical p;
        \\  reg clk, d; real x;
        \\  initial begin clk = 0; d = 0; end
        \\  always #1 clk = ~clk;
        \\  analog begin @(posedge clk) x = d; I(p) <+ x; end
        \\endmodule
    , &.{ "__d2a0", "d__1b" });
}

test "C11: §7.3.4 sites number in lowering order (child first), value rows in unit order" {
    var o = try lower(
        \\module top(p); inout p; electrical p;
        \\  parameter real g = 1.0; reg c1, q; integer n; real x, z;
        \\  initial begin c1 = 0; n = 5; q = 0; end
        \\  always #1 c1 = ~c1;
        \\  kid u(p);
        \\  analog begin @(posedge c1) x = n; @(negedge c1) x = 2 * n; z = (q === 1'b1) ? g : 0.0; I(p) <+ x * 1e-3 + n * 1e-6 + z; end
        \\endmodule
        \\module kid(a); inout a; electrical a;
        \\  parameter real h = 2.0; reg c2; integer m; real y;
        \\  initial begin c2 = 0; m = 3; end
        \\  always #2 c2 = ~c2;
        \\  analog begin @(posedge c2) y = m; I(a) <+ y * 1e-3; end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    var got: std.ArrayList(u8) = .empty;
    var lines = std.mem.tokenizeScalar(u8, o.tables, '\n');
    while (lines.next()) |l| if (std.mem.cutPrefix(u8, l, "param ")) |n| try got.print(o.arena.allocator(), "{s} ", .{n});
    try std.testing.expectEqualStrings("g u.h __d2a0 __d2a1 __d2a2 n__1b n q q__xz u.m__1b ", got.items);
    // `__d2a0` guards the child's body: `y` takes `u.m__1b`, the root's `x` stays 0.
    const v = try o.valueWith(0, 0, &.{0}, &.{ .{ "__d2a0", .{ .int = 1 } }, .{ "u.m__1b", .{ .int = 3 } }, .{ "n", .{ .int = 0 } } });
    try std.testing.expectApproxEqAbs(@as(f64, 3e-3), v, 1e-15);
}

test "C11: §5.8.1 a contribution under a D2A site is E0406, not E0704" {
    var o = try lower(
        \\module top(p); inout p; electrical p;
        \\  reg clk;
        \\  initial clk = 0;
        \\  always #1 clk = ~clk;
        \\  analog @(posedge clk) I(p) <+ 1m;
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expect(std.mem.findScalar(Diag.Code, o.codes, .E0406) != null);
    try std.testing.expect(std.mem.findScalar(Diag.Code, o.codes, .E0704) == null);
}

test "C14: §6.6.3 a path into an unnamed generate block from outside it is E0998" {
    try expectCode(
        \\module top(p); inout p; electrical p;
        \\  parameter integer s = 1;
        \\  if (s) begin localparam real tag = 2.0; end
        \\  analog I(p) <+ genblk1.tag * V(p);
        \\endmodule
    , .E0998);
}

test "C14: §6.7 from inside an unnamed generate block its instance needs no block prefix; a block's parameter by path" {
    try expectParams(
        \\module top(p, n); inout p, n; electrical p, n;
        \\  parameter integer big = 1;
        \\  real r;
        \\  if (big) begin
        \\    leaf #(.gain(2.0)) u1(p, n);
        \\    analog r = u1.gain;
        \\  end
        \\  analog begin
        \\    begin : blk parameter real k = 3.0; end
        \\    I(p, n) <+ r * blk.k * V(p, n);
        \\  end
        \\endmodule
        \\module leaf(a, b); inout a, b; electrical a, b; parameter real gain = 1.0;
        \\  analog I(a, b) <+ gain * V(a, b);
        \\endmodule
    , &.{ "big", "genblk1.u1.gain", "k" });
}

test "C14: §6.7 a child's analog function by hierarchical name inlines in the child's scope" {
    var o = try lower(
        \\module top(p); inout p; electrical p;
        \\  kid u(p);
        \\  analog I(p) <+ u.half(V(p));
        \\endmodule
        \\module kid(a); inout a; electrical a; parameter real bias = 0.25;
        \\  analog function real half; input x; real x; half = x / 2 + bias; endfunction
        \\  analog I(a) <+ 0.0;
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expectEqual(@as(f64, 1.25), try o.value(0, 0, &.{2.0}));
}

test "C14: §6.7 a path to a variable is no net (E0901); one in a parameter default is E0924" {
    try expectCode(
        \\module top(p); inout p; electrical p;
        \\  kid c(p);
        \\  analog I(p) <+ V(c.r);
        \\endmodule
        \\module kid(a); inout a; electrical a; real r;
        \\  analog begin r = 1.0; I(a) <+ V(a); end
        \\endmodule
    , .E0901);
    try expectCode(
        \\module top(p); inout p; electrical p;
        \\  kid other(p);
        \\  parameter real g = other.gain;
        \\  analog I(p) <+ g * V(p);
        \\endmodule
        \\module kid(a); inout a; electrical a; parameter real gain = 2.0;
        \\  analog I(a) <+ gain * V(a);
        \\endmodule
    , .E0924);
}

test "C14: §5.6.8.1 a hierarchical potential source in parallel with the child's own is E0477; §6.7.1 a switch branch E0439" {
    try expectCode(
        \\module top(g); inout g; electrical g;
        \\  kid drv(g);
        \\  analog begin V(drv.x) <+ 1.8; I(g) <+ 0.0; end
        \\endmodule
        \\module kid(t); inout t; electrical t, x;
        \\  analog begin V(x) <+ 1.0; I(t) <+ 0.0; end
        \\endmodule
    , .E0477);
    try expectCode(
        \\module top(g); inout g; electrical g;
        \\  kid drv(g);
        \\  analog begin I(drv.br) <+ 1m; I(g) <+ 0.0; end
        \\endmodule
        \\module kid(b); inout b; electrical b, x; branch (x, b) br;
        \\  analog begin V(br) <+ 1.0; I(b) <+ 0.0; end
        \\endmodule
    , .E0439);
}

test "C14: §5.6.8.1 two potential sources of one instance in a loop are no E0477" {
    var o = try lower(
        \\module top(g); inout g; electrical g;
        \\  kid drv(g);
        \\  analog I(g) <+ 0.0;
        \\endmodule
        \\module kid(t); inout t; electrical t, x;
        \\  analog begin V(x) <+ 1.0; V(x, t) <+ 0.5; V(t) <+ 0.2; end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expect(std.mem.findScalar(Diag.Code, o.codes, .E0477) == null);
}

test "C14: §5.4.1/§6.7.1 `I(u.branch(p, n))` reads instance `u`'s own share of a row two instances write" {
    var o = try lower(
        \\module top(a, b); inout a, b; electrical a, b;
        \\  res1 r1(a, b);
        \\  res2 r2(a, b);
        \\  real one, two;
        \\  analog begin one = I(r1.branch(p, n)); two = I(r2.branch(p, n)); I(a) <+ one + 10 * two; end
        \\endmodule
        \\module res1(p, n); inout p, n; electrical p, n; analog I(p, n) <+ 1.0; endmodule
        \\module res2(p, n); inout p, n; electrical p, n; analog I(p, n) <+ 2.0; endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    // The (a, b) row sums both (3); the root's row is r1's 1 plus 10 x r2's 2.
    try std.testing.expectEqual(@as(f64, 3.0), try o.value(0, 0, &.{ 0, 0 }));
    try std.testing.expectEqual(@as(f64, 21.0), try o.value(1, 0, &.{ 0, 0 }));
}

test "C14: §6.5.4 a hierarchical name reaches an implicit net and its nature's attribute" {
    var o = try lower(
        \\module top(n); inout n; electrical n;
        \\  kid u(link, n);
        \\  analog I(n) <+ V(top.link, n) * link.potential.abstol;
        \\endmodule
        \\module kid(a, b); inout a, b; electrical a, b;
        \\  analog V(a, b) <+ 1.25;
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
}

test "C13b: §5.4.3/§6.7.1 `I(<r.p>)` on a Table E.1 primitive is its own share of the flow at the port" {
    // Oracle: KCL at the port (the old `instancePortFlow`): r1 and r2 both
    // write the (a, b) row; `<r1.p>` is r1's 1 A, `<r2.n>` minus r2's 2 A.
    var o = try lowerShipped(
        \\module resistor(p, n); inout p, n; electrical p, n; parameter real r = 1.0;
        \\  analog I(p, n) <+ V(p, n) / r;
        \\endmodule
        \\module top(a, b); inout a, b; electrical a, b;
        \\  resistor #(.r(1.0)) r1(a, b);
        \\  resistor #(.r(0.5)) r2(a, b);
        \\  real one, two;
        \\  analog begin one = I(<r1.p>); two = I(<r2.n>); I(a) <+ one + 10 * two; end
        \\endmodule
    , .{}, 1);
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expectEqual(@as(f64, 3.0), try o.value(0, 0, &.{ 1, 0 }));
    try std.testing.expectEqual(@as(f64, -19.0), try o.value(1, 0, &.{ 1, 0 }));
}

test "C18: §3.2.2 array declaration and subscript codes" {
    // Oracle: the old analog/shape.zig, lvalue.zig and expr_select.zig, by
    // the va/ch03-04 fixtures each case names.
    try expectCode("module m(p); inout p; electrical p; real n; real a[0:n]; analog begin n = 2; I(p) <+ a[0]; end endmodule", .E0308);
    try expectCode("module m(p); inout p; electrical p; real a[0:1]; analog begin a[0] = 1; I(p) <+ a[0][1]; end endmodule", .E0356);
    try expectCode("module m(p); inout p; electrical p; real r; analog begin r = 1; I(p) <+ r[0]; end endmodule", .E0309);
    try expectCode("module m(p); inout p; electrical p; real a[0:1]; analog begin a[0] = 1; I(p) <+ a[1.0/0.0]; end endmodule", .E0310);
}

test "C18: §3.2.2 a nine-dimensional array element reads its slot" {
    var o = try lower(
        \\module m(p); inout p; electrical p;
        \\  parameter real a[0:1][0:0][0:0][0:0][0:0][0:0][0:0][0:0][0:1] = '{'{'{'{'{'{'{'{'{1.0, 2.0}}}}}}}}, '{'{'{'{'{'{'{'{3.0, 4.0}}}}}}}}};
        \\  analog I(p) <+ a[1][0][0][0][0][0][0][0][1] * V(p);
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expectEqual(@as(f64, 8.0), try o.value(0, 0, &.{2.0}));
}

test "C18: §7.3.1 a select of a digital reg past 32 bits reads its word rows; a grouping past 31 bits is E0222" {
    var o = try lower(
        \\module m(p); inout p; electrical p;
        \\  reg [39:0] w;
        \\  always #1 w = w + 1;
        \\  analog I(p) <+ w[35:33] * V(p);
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expect(std.mem.find(u8, o.tables, "param w\nparam w__w1\n") != null);
    // Bits 35:33 are bits 3:1 of word 1: word 1 = 0b1010 reads 0b101 = 5.
    try std.testing.expectEqual(@as(f64, 10.0), try o.valueWith(0, 0, &.{2.0}, &.{.{ "w__w1", .{ .int = 0b1010 } }}));
    try expectCode("module m(p); inout p; electrical p; reg [31:0] r; always #1 r = r + 1; analog I(p) <+ r; endmodule", .E0222);
}

test "C19: §5.4.2.2 a reactive flow source read back is its whole value, through one `ddt`" {
    var o = try lower(
        \\module m(p, n); inout p, n; electrical p, n; branch (p, n) cap;
        \\  analog begin I(cap) <+ 1n * ddt(V(cap)); $strobe("%g", I(cap)); end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expect(std.mem.find(u8, o.tables, "ddt$0 op_state") != null);
}

test "C19: §5.8.1 a `&&` of a parameter and `analysis()` is static: no E0514" {
    var o = try lower(
        \\module m(p); inout p; electrical p; parameter integer use_cap = 1;
        \\  analog if (use_cap && analysis("tran")) I(p) <+ 1n * ddt(V(p));
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
}

test "C19: §5.8.1 a `?:` of a parameter and `analysis()` is static: no E0514" {
    var o = try lower(
        \\module m(p); inout p; electrical p; parameter integer use_cap = 1;
        \\  analog if (use_cap ? analysis("tran") : 0) I(p) <+ 1n * ddt(V(p));
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
}

test "C19: §5.6.1.2 a factor over a sum of `ddt` terms is one charge site of the scaled sum" {
    // Oracle: the old side's rows (reactive_sum_under_a_factor.va: one
    // site per scaled sum), and the charge against the hand-distributed sum.
    var o = try lower(
        \\module m(p, q); inout p, q; electrical p, q;
        \\  analog I(p) <+ 2 * (ddt(V(p)) - ddt(V(q)));
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expectEqual(@as(usize, 1), std.mem.count(u8, o.tables, "charge "));
    try std.testing.expectEqual(@as(f64, 2.0 * (3.0 - 0.5)), try o.value(0, 1, &.{ 3.0, 0.5 }));
}

test "§2.9 a vera_timepoint statement that assigns nothing is no E0531 region" {
    // Oracle: the old `timepoint.zig` `lowerTimepoint` ("Nothing assigned,
    // nothing to cache"), over status_ops.va's `$error` statement; the same
    // statement beside an assignment is still judged.
    const head = "module m(p); inout p; electrical p; parameter integer mode = 0; real y; analog begin ";
    inline for (.{
        .{ "(* vera_timepoint *) if (mode == 3) $error(\"e\");", 0 },
        .{ "(* vera_timepoint *) begin y = 1.0; if (mode == 3) $error(\"e\"); end", 1 },
    }) |c| {
        var o = try lower(head ++ c[0] ++ " I(p) <+ V(p); end endmodule");
        defer o.deinit();
        try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
        try std.testing.expectEqual(@as(usize, c[1]), o.analysis.?.device.timepoints.items.len);
    }
}

test "TX2 a: an `inout` port of a one-nature discipline is reported at the port list's name (sf_flow_on_inout)" {
    // Oracle: the old driver's report, `18:30` on the fixture (the old differential gate).
    try expectAt(
        \\discipline current; flow Current; enddiscipline
        \\module m(/*^*/p); inout p; current p; analog I(p) <+ 1.0e-3; endmodule
    , .E0360);
}

test "TX2 b, c: a genvar assigned outside a loop at its target; a step that does not fold at the condition (genvar_*)" {
    // Oracle: the old driver's reports, `32:9` and `26:31` on the fixtures.
    try expectAt("module m(p, n); inout p, n; electrical p, n; genvar index; analog begin /*^*/index = 3; I(p, n) <+ 0.0; end endmodule", .E0313);
    try expectAt(
        \\module m(p, n); inout p, n; electrical p, n; genvar index; real acc;
        \\analog begin acc = 0.0; for (index = 0; index /*^*/< 3; index = index + V(p, n)) acc = acc + 1.0; I(p, n) <+ acc * V(p, n); end endmodule
    , .E0419);
}

test "TX2 d, e: a refused replication count at the count; a too-wide concatenation at its brace (replication_*, integer_concatenation_*)" {
    // Oracle: the old driver's reports, `18:10` and `11:25` on the fixtures.
    try expectAt("module m(p); inout p; electrical p; string k; analog begin k = {/*^*/-1{\"ab\"}}; I(p) <+ V(p); end endmodule", .E0327);
    try expectAt("module m(p); inout p; electrical p; parameter integer k = /*^*/{32'd1, 1'b1}; analog I(p) <+ V(p); endmodule", .E0217);
}

test "TX2 f: a literal part-select bound out of range at its token (noise_table_part_select_out_of_range)" {
    // Oracle: the old driver's report, `16:60` on the fixture.
    try expectAt(
        \\module m(p, n); inout p, n; electrical p, n;
        \\parameter real tbl[0:5] = '{1.0, 1e-18, 1e3, 1e-21, 1e6, 1e-24};
        \\analog I(p, n) <+ V(p, n) / 1000.0 + noise_table(tbl[2:/*^*/7], "tbl"); endmodule
    , .E0310);
}

test "TX2 g, h, i: `vera_interp` at its name, a second `default` at its `case`, an event on a system function at the function (reject_absdelay_*, case_duplicate_default_invalid, event_on_a_system_function)" {
    // Oracle: the old driver's reports, `11:21`, `22:5` and `12:7` on the fixtures.
    try expectAt("module m(p, n); inout p, n; electrical p, n; real y; analog begin y = absdelay (* /*^*/vera_interp = 3 *) (V(p, n), 1n); I(p, n) <+ y; end endmodule", .E0524);
    try expectAt("module m(p); inout p; electrical p; integer s; real x; analog begin s = 1; /*^*/case (s) 0: x = 1.0; default: x = 2.0; default: x = 3.0; endcase I(p) <+ x; end endmodule", .E0427);
    try expectAt("module m(p); inout p; electrical p; real x; analog begin @(/*^*/$abstime) x = 1.0; I(p) <+ x; end endmodule", .E0706);
}

test "TX2 j, k: a defparam's state read at the parameter it overrides; a hierarchical variable read at the path's first name (defparam_rhs_not_constant, oomr_variable_read)" {
    // Oracle: the old driver's reports, `34:18` and `20:18` on the fixtures.
    try expectAt(
        \\module top(p, n); inout p, n; electrical p, n; leaf u(p, n); defparam u.g = $abstime; analog I(p, n) <+ V(p, n); endmodule
        \\module leaf(a, b); inout a, b; electrical a, b; parameter real /*^*/g = 1.0; analog I(a, b) <+ g * V(a, b); endmodule
    , .E0363);
    try expectAt(
        \\module top(p); inout p; electrical p; child device(p); analog I(p) <+ /*^*/device.local_value; endmodule
        \\module child(a); inout a; electrical a; real local_value; analog begin local_value = 1.0; I(a) <+ V(a); end endmodule
    , .E0910);
}

test "TX2 l, m: a literal operand of a refused conversion, and `$sscanf`'s real source, at the argument (numeric_string_real, sscanf_from_real)" {
    // Oracle: the old driver's reports, `10:26` and `23:20` on the fixtures.
    try expectAt("module m(p); inout p; electrical p; string text; analog begin $sformat(text, \"%s\", /*^*/1.5); I(p) <+ V(p); end endmodule", .E0819);
    try expectAt("module m(p); inout p; electrical p; real src; integer k, code; analog begin src = 42.0; code = $sscanf(/*^*/src, \"%d\", k); I(p) <+ V(p); end endmodule", .E0813);
}

test "TX2 n, o: both contexts' writer labelled at its process; a digital function called from analog at the call, labelled at its declaration (both_contexts_*, digital_function_from_analog_*)" {
    // Oracle: the old driver's reports (their second snippet the label) on the fixtures.
    try expectAt("module m(p); inout p; electrical p; real sampled; /*L*/initial sampled = 1.25; analog begin /*^*/sampled = V(p); I(p) <+ sampled; end endmodule", .E0432);
    try expectAt(
        \\module m(p); inout p; electrical p;
        \\/*L*/function real digital_scale; input real value; digital_scale = 2.0 * value; endfunction
        \\analog I(p) <+ /*^*/digital_scale(V(p)); endmodule
    , .E0436);
}

test "TX2 p, q, r: a digital string at its write, an absdelta argument at the argument, a non-constant initial value at its target (digital_string_read_in_analog, event_bounds_absdelta_*, initial_value_does_not_fold)" {
    // Oracle: the old driver's reports, `11:14`, `13:27` and `11:11` on the fixtures.
    try expectAt("module m(p); inout p; electrical p; string s; real x; initial #1 /*^*/s = \"a\"; analog begin x = (s == \"a\") ? 1.0 : 0.0; I(p) <+ x * V(p); end endmodule", .E0437);
    try expectAt("module m(p); inout p; electrical p; real sampled; always @(absdelta(V(p), /*^*/-0.25, 1p, 1m, 1)) sampled = V(p); analog I(p) <+ 0.0; endmodule", .E0517);
    try expectAt("module m(p); inout p; electrical p; integer d; initial /*^*/d = 1 / 0; analog I(p) <+ d * V(p); endmodule", .E0433);
}

test "TX2 s: a third access argument says what was expected and what to insert (access_three_nets_rejected)" {
    // Oracle: the old driver's report: `^ expected \`)\`` and `insert \`)\` after the previous item`.
    var o = try lower("module m(p, n, q); inout p, n, q; electrical p, n, q; analog I(p, n) <+ V(p, n, q); endmodule");
    defer o.deinit();
    const f = o.zcu.failed.slice();
    const row = std.mem.findScalar(Diag.Code, f.items(.code), .E0207) orelse return error.TestUnexpectedResult;
    try std.testing.expectEqualStrings("expected `)`", o.zcu.intern_pool.stringToSlice(f.items(.point)[row]));
    try std.testing.expectEqualStrings(")", o.zcu.intern_pool.stringToSlice(f.items(.insert)[row]));
}

test "§9.16 a `$simprobe` name a string variable holds is matched at run time; with no fallback it is E0823" {
    // The siblings u_a (gain 3) and u_b (gain 5); `nm` names one by V(c)'s
    // sign, and none at 0.
    var o = try lower(
        \\module top(p); inout p; electrical p; dev #(.gain(3.0)) u_a(p); dev #(.gain(5.0)) u_b(p); mon u_m(p); endmodule
        \\module dev(c); inout c; electrical c; parameter real gain = 1.0; analog I(c) <+ 0.0; endmodule
        \\module mon(c); inout c; electrical c; string nm;
        \\  analog begin
        \\    nm = (V(c) > 0.0) ? "u_b" : (V(c) < 0.0 ? "u_a" : "u_none");
        \\    I(c) <+ $simprobe(nm, "gain", -1.0);
        \\  end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    const k = o.analysis.?.device.contributions.len - 1;
    try std.testing.expectEqual(@as(f64, 5.0), try o.value(k, 0, &.{1.0}));
    try std.testing.expectEqual(@as(f64, 3.0), try o.value(k, 0, &.{-1.0}));
    try std.testing.expectEqual(@as(f64, -1.0), try o.value(k, 0, &.{0.0}));
    try expectCode(
        \\module m(p); inout p; electrical p; string nm; real got;
        \\  analog begin
        \\    nm = (V(p) > 0.0) ? "u_a" : "u_b";
        \\    got = $simprobe(nm, "gain");
        \\    I(p) <+ got * V(p);
        \\  end
        \\endmodule
    , .E0823);
}

test "C8: §9.20 an alias rebinds the net: a later read is the target's probe, its own row kept" {
    var o = try lower(
        \\module m(p); inout p; electrical p; electrical local, other; integer st;
        \\  analog initial st = $analog_node_alias(local, "other");
        \\  analog begin V(other) <+ 2.0; I(p) <+ V(local); end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expect(std.mem.find(u8, o.tables, "node local net") != null);
    // Rows: p, local, other. Only `other` carries 2 V.
    try std.testing.expectEqual(@as(f64, 2.0), try o.value(1, 0, &.{ 0.0, 0.0, 2.0 }));
}

test "C8: §9.20 an alias to nothing returns 0 and leaves the net its own probe" {
    var o = try lower(
        \\module m(p); inout p; electrical p; electrical local; integer st;
        \\  analog initial st = $analog_node_alias(local, "nowhere");
        \\  analog begin I(p) <+ V(local) + st; end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expectEqual(@as(f64, 3.0), try o.value(0, 0, &.{ 0.0, 3.0 }));
}

test "C8: §9.20 the six E0812 rules" {
    try expectMessage(
        \\module m(p); inout p; electrical p, n; integer st; analog begin st = $analog_node_alias(n, "p"); I(p) <+ 0; end endmodule
    , .E0812, "`$analog_node_alias` is used outside an analog initial block");
    try expectMessage(
        \\module m(p); inout p; electrical p, n; integer st; analog initial if ($abstime > 0) st = $analog_node_alias(n, "p"); analog I(p) <+ 0; endmodule
    , .E0812, "`$analog_node_alias` is used inside conditional statement whose condition can change during the simulation");
    try expectMessage(
        \\module m(p); inout p; electrical p; electrical [1:0] n; integer st; analog initial st = $analog_node_alias(n[0], "p"); analog I(p) <+ 0; endmodule
    , .E0812, "a vector analog_net_reference must be the whole vector, not a bit select or part select");
    try expectMessage(
        \\module m(p); inout p; electrical p; integer st, v; analog initial st = $analog_node_alias(v, "p"); analog I(p) <+ 0; endmodule
    , .E0812, "the analog_net_reference of `$analog_node_alias` is not a continuous node declared in this module");
    try expectMessage(
        \\module m(p, q); inout p, q; electrical p, q; integer st; analog initial st = $analog_node_alias(p, "q"); analog I(p) <+ 0; endmodule
    , .E0812, "§9.20 does not allow the analog_net_reference to be a port: `p`");
    try expectMessage(
        \\module m(p); inout p; electrical p, n; integer st; analog initial st = $analog_node_alias(n, $abstime); analog I(p) <+ 0; endmodule
    , .E0812, "the hierarchical_reference_string of `$analog_node_alias` is not a constant string (a string literal or a string parameter)");
    try expectMessage(
        \\module m(p); inout p; electrical p, a, b; integer s1, s2;
        \\  analog initial begin s1 = $analog_node_alias(a, "p"); s2 = $analog_node_alias(b, "a"); end
        \\  analog I(p) <+ 0;
        \\endmodule
    , .E0812, "`\"a\"` is already the analog_net_reference of another $analog_node_alias/$analog_port_alias call");
}

test "C8: §9.20 an alias a parameter chooses is chosen at every read; a contribution to it is E0812" {
    var o = try lower(
        \\module m(p); inout p; electrical p; electrical a, b, n1; parameter integer sel = 0; integer st;
        \\  analog initial if (sel) st = $analog_node_alias(n1, "b"); else st = $analog_node_alias(n1, "a");
        \\  analog begin V(a) <+ 2.0; V(b) <+ 5.0; I(p) <+ V(n1); end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    // Rows: p, a, b, n1.
    const probes = [_]f64{ 0.0, 2.0, 5.0, 0.0 };
    try std.testing.expectEqual(@as(f64, 2.0), try o.valueWith(2, 0, &probes, &.{.{ "sel", .{ .int = 0 } }}));
    try std.testing.expectEqual(@as(f64, 5.0), try o.valueWith(2, 0, &probes, &.{.{ "sel", .{ .int = 1 } }}));
    try expectMessage(
        \\module m(p); inout p; electrical p; electrical a, n1; parameter integer sel = 0; integer st;
        \\  analog initial if (sel) st = $analog_node_alias(n1, "a");
        \\  analog begin I(n1) <+ 1.0; I(p) <+ 0; end
        \\endmodule
    , .E0812, "`n1` is aliased under a parameter condition; VerA answers only a potential probe of it, not a contribution, a flow or a ddx");
}

test "§3.2.2 a run-time subscript costs one instruction, whatever the array's length" {
    // Oracle: the instruction count itself. Every element is one `alloc`;
    // past those, a read and a write at run-time subscripts must not grow
    // with the length (they were a `select` chain over every element and
    // an `assign` per element: ESPice's ltra, 6 arrays of 8,192, lowered
    // to 2.85 M instructions and took 523 s, research/plan/g0-measure.md).
    var o = try lower(
        \\module m(p, n); inout p, n; electrical p, n;
        \\  real h[0:65535]; integer k;
        \\  analog begin
        \\    @(initial_step) for (k = 0; k < 65536; k = k + 1) h[k] = 0.0;
        \\    k = V(p, n) > 0.0;
        \\    h[k] = V(p, n);
        \\    I(p, n) <+ h[k] + h[2];
        \\  end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    const air = o.analysis.?.air;
    var allocs: usize = 0;
    for (air.instructions.items(.tag)) |t| allocs += @intFromBool(t == .alloc);
    try std.testing.expect(allocs >= 65536);
    try std.testing.expect(air.instructions.len - allocs < 1000);
}

test "§3.2.2 an array past `Air.array_slots_max` is one buffer slot (array_past_2_20_elements)" {
    // Oracle: the counts themselves. 2^20 + 1 elements were E1015, and a
    // slot each ran 10 min at 7 GB; one buffer `alloc`, one `Device.arrays`
    // row and one held row of every element, its accesses (constant
    // subscripts too) an `eload`/`eassign` each.
    var o = try lower(
        \\module m(p); inout p; electrical p;
        \\  real x[0:1048576]; integer i;
        \\  analog begin
        \\    @(initial_step) for (i = 0; i < 1048577; i = i + 1) x[i] = 0.5;
        \\    x[0] = 1.5;
        \\    i = V(p) > 0.0;
        \\    x[i] = V(p);
        \\    I(p) <+ x[i] + x[1048576];
        \\  end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    const a = o.analysis.?;
    var allocs: usize = 0;
    var elems: usize = 0;
    for (a.air.instructions.items(.tag)) |t| {
        allocs += @intFromBool(t == .alloc);
        elems += @intFromBool(t == .eload or t == .eassign);
    }
    try std.testing.expect(allocs < 16);
    try std.testing.expect(a.air.instructions.len < 1000);
    try std.testing.expectEqual(@as(usize, 5), elems);
    try std.testing.expectEqual(@as(usize, 1), a.device.arrays.items.len);
    try std.testing.expectEqual(@as(u32, 1048577), a.device.arrays.items[0].count);
    const k = std.mem.findScalar(Air.Inst.Index, a.device.held.items(.slot), a.device.arrays.items[0].slot).?;
    try std.testing.expectEqual(@as(u32, 1048577), a.device.held.items(.count)[k]);
}

test "§3.2.2 a buffer array filled in a loop is one alloc and a few instructions (buffer_loop.va)" {
    // Oracle: the counts. 2^17 elements, filled in a `for` and read back:
    // one buffer `alloc` (plus `i`'s), the loop's one `eassign`, no
    // instruction per element.
    var o = try lower(
        \\module m(p); inout p; electrical p;
        \\  real x[0:131071]; integer i;
        \\  analog begin
        \\    for (i = 0; i < 131071; i = i + 1) x[i] = i * 0.5;
        \\    x[131071] = x[131071] + 1.0;
        \\    I(p) <+ x[131071] + x[65536] + x[i - 1] + V(p);
        \\  end
        \\endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    const air = o.analysis.?.air;
    var allocs: usize = 0;
    for (air.instructions.items(.tag)) |t| allocs += @intFromBool(t == .alloc);
    try std.testing.expect(allocs < 8);
    try std.testing.expect(air.instructions.len < 300);
}

test "§3.2.2 a buffer array takes no initializer, and past 2^24 elements none is lowered: E1015" {
    try expectCode("module m(p); inout p; electrical p; real x[0:1048576] = '{1048577{0.0}}; analog I(p) <+ x[1] * V(p); endmodule", .E1015);
    try expectCode("module m(p); inout p; electrical p; real x[0:16777216]; analog I(p) <+ x[1] * V(p); endmodule", .E1015);
}

test "§7.3.6.1 an A2D event control may wait on a variable the analog block assigns only in an analog event (changed_analog_assignment_fires)" {
    // Oracle: the old driver accepts the fixture and VAMS §7.3.6.1 admits
    // "analog variables that are only assigned values in analog event
    // statements"; one assigned outside every event is still E0484.
    const head = "module m(out); inout out; electrical out; real smpl; integer n; initial n = 0; always @(smpl) n = n + 1; analog begin ";
    var o = try lower(head ++ "@(timer(5n, 10n)) begin smpl = 1.0; end V(out) <+ smpl; end endmodule");
    defer o.deinit();
    try std.testing.expect(std.mem.findScalar(Diag.Code, o.codes, .E0484) == null);
    try expectCode(head ++ "smpl = 2.0; V(out) <+ smpl; end endmodule", .E0484);
}

test "A.3.3 a variable on a switch's net terminal is E0483, at the terminal (switch_terminal_is_a_variable_rejected)" {
    // Oracle: the old driver's report: "`r` is a variable, on a terminal of `tran`" at 40:11.
    try expectAt("module m(p); inout p; electrical p; reg r; wire w; initial r = 1'b1; tran t0(/*^*/r, w); analog I(p) <+ V(p) / 1k; endmodule", .E0483);
}

test "MX2: §7.3.6.1 a digital event control waits on an analog variable only assigned in analog event statements" {
    // Oracle: the old `discrete_check.zig` `freeVarOutsideEventFn` (rest.md
    // MX2's four probes, old column), and `@(initial_step)` as an event.
    const head = "module m(out); output out; electrical out; real smpl; integer n; initial n = 0; always @(smpl) n = n + 1; analog begin ";
    inline for (.{
        .{ "V(out) <+ 1.0;", true },
        .{ "smpl = 2.0; V(out) <+ 1.0;", true },
        .{ "@(timer(5n, 10n)) smpl = 1.0; V(out) <+ 1.0;", false },
        .{ "V(out) <+ smpl;", true },
        .{ "@(initial_step) smpl = 1.0; V(out) <+ 1.0;", false },
    }) |c| {
        var o = try lower(head ++ c[0] ++ " end endmodule");
        defer o.deinit();
        const got = std.mem.findScalar(Diag.Code, o.codes, .E0484) != null;
        if (got != c[1]) {
            std.debug.print("`{s}`: want E0484 {}, got {any}\n", .{ c[0], c[1], o.codes });
            return error.TestUnexpectedResult;
        }
    }
}

test "C12: §3.9 a gate terminal on a continuous net with no `default_discipline` in force is E0960" {
    // Oracle: the old `node_discipline.zig` `checkPrimitiveTerminal`.
    try expectMessage("module m(p, n); inout p, n; electrical p, n; wire a, b; and g1(p, a, b); analog I(p, n) <+ V(p, n); endmodule", .E0960, "`p` is of continuous discipline `electrical` and a terminal of a digital gate");
    var o = try lower("module m(p, n); inout p, n; electrical p, n; wire a, b, q; and g1(q, a, b); analog I(p, n) <+ V(p, n); endmodule");
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
}

test "C12: §8.5.3.5 a variable on a switch terminal is E0483; on a gate input it is not" {
    // Oracle: the old `context.zig` switch-terminal rule.
    const head = "module m(p); inout p; electrical p; reg r; wire w, y; initial r = 1'b1; ";
    try expectCode(head ++ "tran t0(r, w); analog I(p) <+ V(p) / 1k; endmodule", .E0483);
    inline for (.{ "tran t0(y, w);", "and g0(y, r, w);" }) |g| {
        var o = try lower(head ++ g ++ " analog I(p) <+ V(p) / 1k; endmodule");
        defer o.deinit();
        try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    }
}

test "C12: §7.8.5.1 a gate terminal on a continuous net: the net stays a node, the connect module's ports bind" {
    // Oracle: the old rows of gate_connect_bridge_drives_gate_input.va
    // (the old differential gate's dump): `a`, `y`, then the bridge's discrete net.
    const body =
        \\discipline ddiscrete; domain discrete; enddiscipline
        \\connectmodule b5(el, cm); input el; output cm; electrical el; ddiscrete cm; reg cm;
        \\  analog I(el) <+ V(el) / 1000.0;
        \\  initial cm = 1'b1;
        \\endmodule
        \\module top; electrical a; wire y; reg b, yr;
        \\  and g1(y, a, b);
        \\  always @(y) yr = y;
        \\  initial b = 1'b1;
        \\  analog begin I(a) <+ -1.0e-3; $strobe("%g", V(a)); end
        \\endmodule
        \\connectrules r; connect b5; endconnectrules
    ;
    const at = comptime prelude.len + std.mem.find(u8, body, "module top").?;
    var o = try lowerWith(body, .{ .disciplines = &.{ .{ .at = at, .qualifier = null, .discipline = "ddiscrete" }, .{ .at = comptime prelude.len + std.mem.find(u8, body, "connectrules").?, .qualifier = null, .discipline = "" } } });
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expectEqualStrings("node a net\nnode y net\nnode a__b5__ddiscrete.cm net\ncontrib flow a gnd\ndisplay $strobe\n", o.tables);
}

test "C12: §7.8.5.1 a gate output's d2a bridge reads its discrete port as a row, not a node" {
    // Oracle: the old rows of prim_connect_enable_gate.va (`a__e1__out.cm`
    // is a param row and no node).
    const body =
        \\discipline ddiscrete; domain discrete; enddiscipline
        \\connectmodule d2a(cm, el); input cm; output el; ddiscrete cm; electrical el;
        \\  analog V(el) <+ (cm == 1) ? 1.0 : 0.0;
        \\endmodule
        \\module top; electrical a; reg b, c;
        \\  and g1(a, b, c);
        \\  initial begin b = 1'b1; c = 1'b1; end
        \\  analog $strobe("%g", V(a));
        \\endmodule
        \\connectrules r; connect d2a; endconnectrules
    ;
    const at = comptime prelude.len + std.mem.find(u8, body, "module top").?;
    var o = try lowerWith(body, .{ .disciplines = &.{ .{ .at = at, .qualifier = null, .discipline = "ddiscrete" }, .{ .at = comptime prelude.len + std.mem.find(u8, body, "connectrules").?, .qualifier = null, .discipline = "" } } });
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
    try std.testing.expect(std.mem.find(u8, o.tables, "node a__d2a__ddiscrete.cm") == null);
    try std.testing.expect(std.mem.find(u8, o.tables, "param a__d2a__ddiscrete.cm") != null);
}

test "MX2: §9.2 an always block refused for `$bound_step` (E0821) is not also E0484 for its event control" {
    // Oracle: kernel_control_in_digital_context_rejected.va's `//! reject
    // E0821` (old-final:tests/differential/lower.rulings: the old side's extra E0484 is its bug).
    var o = try lower("module m(p, n); inout p, n; electrical p, n; reg clk; always @(clk) $bound_step(1.0e-6); analog I(p, n) <+ V(p, n); endmodule");
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{.E0821}, o.codes);
}

test "TX3 a: a hierarchical path's refusal at its first name (external_genblk_reference_unsupported, oomr_in_parameter_declaration_rejected, hierarchical_reference_to_a_variable_rejected)" {
    // Oracle: the old driver's reports, `48:19`, `29:22` and `36:20` on the
    // fixtures: each on the path's first name, not its `.` or the access call.
    try expectAt(
        \\module top(p); inout p; electrical p; if (1) begin real tag; end analog I(p) <+ /*^*/genblk1.tag * V(p); endmodule
    , .E0998);
    try expectAt(
        \\module top(p); inout p; electrical p; parameter real g = /*^*/other.gain; analog I(p) <+ g * V(p); endmodule
    , .E0924);
    try expectAt(
        \\module top(p); inout p; electrical p; child c(p); analog I(p) <+ V(/*^*/c.r); endmodule
        \\module child(a); inout a; electrical a; real r; analog I(a) <+ V(a); endmodule
    , .E0901);
}

test "TX3 b: an array store refused at its target's `[` (nonconstant_array_dimension)" {
    // Oracle: the old driver's report, `28:13` on the fixture: the select's
    // `[`, as a read of it is.
    try expectAt("module m(p, n); inout p, n; electrical p, n; integer size; real vals[0:size]; analog begin size = 2; vals/*^*/[0] = 1.0; I(p, n) <+ V(p, n); end endmodule", .E0309);
}

test "TX3 c: two instances' parallel potential sources labelled at the other; a loop across instances names the other instance (hierarchical_contribution_voltage_loop_rejected, hierarchical_switch_branch_rejected, hierarchical_contribution_closes_a_source_triangle_rejected)" {
    // Oracle: the old driver's reports (`old-final:src/analog/source_check.zig`
    // `checkHierParallel`, `checkSourceLoops`; `old-final:src/analog/contrib.zig`'s
    // E0439): the label at the other instance's `<+` target, and the loop's
    // other instance by its path.
    try expectAt(
        \\module top(g); inout g; electrical g; child drv(g); analog /*^*/V(drv.x) <+ 1.8; endmodule
        \\module child(t); inout t; electrical t, x; analog /*L*/V(x) <+ 1.0; endmodule
    , .E0477);
    try expectAt(
        \\module top(g); inout g; electrical g; child drv(g); analog /*^*/I(drv.br) <+ 1m; endmodule
        \\module child(b); inout b; electrical b, x; branch (x, b) br; analog /*L*/V(br) <+ 1.0; endmodule
    , .E0439);
    try expectMessage(
        \\module top(g); inout g; electrical g; child drv(g); analog V(drv.x, drv.y) <+ 1.2; endmodule
        \\module child(t); inout t; electrical t, x, y; analog begin V(x) <+ 3.0; V(y) <+ 1.0; end endmodule
    , .E0477, "`V(drv.x,drv.y)` closes a loop of potential sources with a contribution from `drv`");
}
