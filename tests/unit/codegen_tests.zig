//! The codegen module's spec examples: a small module lowered by Sema, its
//! device written by the Zig backend, and the text checked: it passes
//! `std.zig.AstGen` (no unused local or parameter: what a build would
//! refuse first), and it has the shape the spec names (no kernel
//! text, the versioned unit's entry check). The behaviour oracle is
//! `tests/devices.zig`, which builds and runs the devices.
//!
//! Contents: tests only.

const std = @import("std");
const vams = @import("vams");
const Air = @import("air");
const sema = @import("sema");
const codegen = @import("codegen");

const prelude =
    \\nature Voltage; access = V; units = "V"; abstol = 1e-6; endnature
    \\nature Current; access = I; units = "A"; abstol = 1e-12; endnature
    \\discipline electrical; potential Voltage; flow Current; enddiscipline
    \\
;

// ---- private ----

/// The device text of `body`'s first module (strict), or the failure.
fn emit(gpa: std.mem.Allocator, comptime body: []const u8) !codegen.Result {
    return emitWith(gpa, body, true);
}

/// `emit`, with the units versioned by `Air.Float`'s verdict over
/// `Air.Float.roots` when `strict` is false.
fn emitWith(gpa: std.mem.Allocator, comptime body: []const u8, strict: bool) !codegen.Result {
    return emitOpts(gpa, body, .{ .strict = strict });
}

/// `emit` with `options` (`strict` false versions the units).
fn emitOpts(gpa: std.mem.Allocator, comptime body: []const u8, options: codegen.Options) !codegen.Result {
    const src: [:0]const u8 = prelude ++ body;
    var ast = try vams.Ast.parse(gpa, src, .{});
    defer ast.deinit(gpa);
    var vir = try vams.AstGen.generate(gpa, &ast, .{});
    defer vir.deinit(gpa);
    var zcu: sema.Zcu = try .init(gpa);
    defer zcu.deinit();
    _ = try zcu.addFile("t.va", vir, 0);
    try sema.Sema.elaborate(&zcu, .{ .roots = .first });
    var a = (try sema.Sema.analyze(&zcu)).?;
    defer a.deinit(gpa);
    var arena: std.heap.ArenaAllocator = .init(gpa);
    defer arena.deinit();
    const roots = try Air.Float.roots(arena.allocator(), &a.air, &a.device);
    const params = try arena.allocator().alloc(Air.Float.Param, a.device.params.len);
    for (params, 0..) |*p, k| {
        var rs: std.ArrayList(Air.Interval.Range) = .empty;
        for (a.device.paramRanges(@fromBackingInt(@intCast(k)))) |r| try rs.append(arena.allocator(), .{ .kind = if (r.exclude) .exclude else .from, .lo = r.lo, .hi = r.hi, .lo_inclusive = r.lo_closed, .hi_inclusive = r.hi_closed });
        p.* = .{ .ranges = rs.items };
    }
    var f = try Air.Float.analyze(gpa, a.air, &zcu.intern_pool, .{ .params = params, .roots = roots });
    defer f.deinit(gpa);
    var live = try Air.Liveness.analyze(gpa, a.air);
    defer live.deinit(gpa);
    var inv = try Air.Setup.dataInvariance(gpa, a.air, &zcu.intern_pool, &Air.call_facts.table.values);
    defer inv.deinit(gpa);
    return codegen.generate(gpa, .zig, .{ .air = &a.air, .ip = &zcu.intern_pool, .device = &a.device, .liveness = &live, .setup = &inv, .verdict = &f.verdict }, options);
}

/// Fails unless `text` parses as a Zig file and passes `std.zig.AstGen`:
/// the per-file checks a build makes first (an unused local or parameter,
/// a discarded value, a shadowed name), without building the device.
fn expectAstGen(gpa: std.mem.Allocator, text: []const u8) !void {
    const z = try gpa.dupeSentinel(u8, text, 0);
    defer gpa.free(z);
    var tree = try std.zig.Ast.parse(gpa, z, .{});
    defer tree.deinit(gpa);
    if (tree.errors.len != 0) {
        std.debug.print("{s}\n", .{text});
        return error.DeviceDoesNotParse;
    }
    var zir = try std.zig.AstGen.generate(gpa, tree);
    defer zir.deinit(gpa);
    if (!zir.hasCompileErrors()) return;
    var wip: std.zig.ErrorBundle.Wip = try .init(gpa);
    defer wip.deinit();
    try wip.addZirErrorMessages(zir, tree, z, "device.zig");
    var eb = try wip.toOwnedBundle("");
    defer eb.deinit(gpa);
    var out: std.Io.Writer.Allocating = .init(gpa);
    defer out.deinit();
    try eb.renderToWriter(.{}, &out.writer);
    std.debug.print("{s}\n{s}", .{ text, out.written() });
    return error.DeviceFailsAstGen;
}

test "a diode and its junction charge: the device parses and imports its kernels" {
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(a, c);
        \\  inout a, c;
        \\  electrical a, c;
        \\  parameter real is = 1e-15 from (0:inf);
        \\  parameter real cj = 1e-12 from [0:inf);
        \\  real vt;
        \\  analog begin
        \\    vt = $vt;
        \\    I(a, c) <+ is * (limexp(V(a, c) / vt) - 1.0);
        \\    I(a, c) <+ ddt(cj * V(a, c));
        \\    if (V(a,c) > 0) I(a,c) <+ V(a,c)*V(a,c); else I(a,c) <+ $temperature;
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    const text = r.ok.text;
    try expectAstGen(gpa, text);
    try std.testing.expect(std.mem.find(u8, text, "@import(\"std_kernels\")") != null);
    // No kernel text: no device-local transcendental.
    try std.testing.expect(std.mem.find(u8, text, "fn zLog10") == null);
}

test "CP7 a value that already has its slot's type is assigned without a widening" {
    // Oracle: Zig's type checker in the device build (the old differential gate) when a
    // wrap is dropped between different types; here, the text: a probe
    // difference over lanes 0x3 into a 0x3 slot needs no `F.zTo`.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(a, c);
        \\  inout a, c;
        \\  electrical a, c;
        \\  real vd;
        \\  analog begin
        \\    vd = V(a, c);
        \\    I(a, c) <+ vd * vd;
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    const text = r.ok.text;
    try expectAstGen(gpa, text);
    try std.testing.expect(std.mem.find(u8, text, "F.zTo(S, 0x3, (x[0]).sub(x[1]))") == null);
    try std.testing.expect(std.mem.find(u8, text, " = (x[0]).sub(x[1]);") != null);
}

test "§9.4/§9.5 a printing device performs its tasks: prints, severities, a monitor, file I/O" {
    // The shapes `--display=emit` writes (the old device's: `cg_display.zig`,
    // `cg_file_io.zig`); what they print is held by the old differential gate and
    // tests/host/emit_print_host.zig. Each source passes AstGen.
    const gpa = std.testing.allocator;
    inline for (.{
        // §4.7.2.3 strings a function wrote, printed under `%s`
        // (ch04_expressions/function_string_output_starts_empty.va).
        \\module d(a); inout a; electrical a;
        \\  analog function real relabel; input kind; output label, spare; string kind, label, spare;
        \\    begin label = kind; relabel = 1.0; end
        \\  endfunction
        \\  analog function string blank; input x; real x; begin end endfunction
        \\  string label, spare, b; real r;
        \\  analog begin
        \\    spare = "stale"; r = relabel("x", label, spare); b = blank(1.0);
        \\    $strobe("label=%s spare=[%s] blank=[%s]", label, spare, b);
        \\    I(a) <+ r * V(a);
        \\  end
        \\endmodule
        ,
        \\module d(a); inout a; electrical a; integer fd, c; string line;
        \\  analog begin
        \\    @(initial_step) fd = $fopen("x", "r");
        \\    c = $fgets(line, fd);
        \\    $fdisplay(fd, "%d %s", c, line);
        \\    $debug("d=%g", V(a)); $warning("w"); $monitor("%g", V(a));
        \\    if (V(a) > 1) $finish(2);
        \\    I(a) <+ c * V(a);
        \\  end
        \\endmodule
    }) |src| {
        var r = try emitOpts(gpa, src, .{ .strict = true, .display = .emit });
        defer r.deinit(gpa);
        if (r == .fail) std.debug.print("{s}\n", .{r.fail.msg});
        try expectAstGen(gpa, r.ok.text);
        try std.testing.expect(std.mem.find(u8, r.ok.text, "pub fn display(") != null);
    }
}

test "a construct the backend refuses fails with its reason, never writes a device" {
    // §4.5.11 a filter whose denominator is identically zero is refused (`ops/filter.zig`).
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(a, c);
        \\  inout a, c;
        \\  electrical a, c;
        \\  analog begin
        \\    I(a, c) <+ laplace_nd(V(a, c), '{1.0}, '{0.0});
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    try std.testing.expect(r == .fail);
    try std.testing.expect(std.mem.find(u8, r.fail.msg, "denominator") != null);
}

test "D1 a probe read through a comparison keeps its lane" {
    // Oracle: lib/std/sim/bench/gates.zig `narrowAssert` steps every unknown
    // outside `deriv_reads` and requires the row to move by `jac_const`
    // only (none here); the comparison moves the row with no derivative.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p, n); inout p, n; electrical p, n; analog I(p, n) <+ (V(p, n) >= 1.0); endmodule
    );
    defer r.deinit(gpa);
    try std.testing.expect(std.mem.find(u8, r.ok.text, "pub const deriv_reads: u64 = 0x3;") != null);
}

test "§3.6.3.2 a net initializer is the unknown's nodeset" {
    // Oracle: the old backend's `u_nodeset` (the old differential gate compares the
    // declaration, conformance square_law.va's x[q]). `q`'s 1.0 and `r`'s
    // parameter fold; the port without one stays null.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p); inout p; electrical p; electrical q = 1.0; parameter real k = 2.5; electrical r = k;
        \\  analog begin I(p) <+ V(p); I(q) <+ V(q); I(r) <+ V(r); end
        \\endmodule
    );
    defer r.deinit(gpa);
    try std.testing.expect(std.mem.find(u8, r.ok.text, "pub const u_nodeset = [n_u]?f64{ null, 1e0, 2.5e0, };") != null);
}

test "§3.6.3.2 a bus initializer seeds each element; a hole seeds none" {
    // Oracle: the old backend's `u_nodeset` (conformance
    // nodeset_02_nodeset_bus_null_element.va): `n[1]`'s hole is null, an
    // explicit 0.0 is a nodeset.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(g); inout g; electrical g; electrical [0:2] n = '{2.75, , 0.0};
        \\  analog begin I(n[0], g) <+ V(n[0], g); I(n[1], g) <+ V(n[1], g); I(n[2], g) <+ V(n[2], g); end
        \\endmodule
    );
    defer r.deinit(gpa);
    try std.testing.expect(std.mem.find(u8, r.ok.text, "pub const u_nodeset = [n_u]?f64{ null, 2.75e0, null, 0e0, };") != null);
}

test "Annex F.2.1 an out-of-context initializer is the child net's nodeset, folded in the parent's scope" {
    // Oracle: the old elaborator's `applyOocInits` (conformance
    // nodeset_hierarchical_declaration.va): `u.w = k` replaces the child's
    // own 1.25, and `k` is the parent's parameter.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module c(g); inout g; electrical g; electrical w = 1.25; analog I(w, g) <+ V(w, g); endmodule
        \\module t(g); inout g; electrical g; parameter real k = 2.75; c u(g); electrical u.w = k; endmodule
    );
    defer r.deinit(gpa);
    try std.testing.expect(std.mem.find(u8, r.ok.text, "pub const u_nodeset = [n_u]?f64{ null, 2.75e0, };") != null);
}

test "§7.2.1 a ddt of a value constant within a solve has no charge; a ddt of time keeps one" {
    // Oracle: the old backend drops `ddt(p)` (no `n_q`) and keeps
    // `ddt($abstime)`'s site; conformance digital_value_has_zero_derivative.va
    // holds the digital-read case (a digital value is an `arg` too).
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(k); inout k; electrical k; parameter real p = 2.0;
        \\  analog I(k) <+ V(k) / 1k - 1p * ddt(p) + 1p * ddt($abstime);
        \\endmodule
    );
    defer r.deinit(gpa);
    try std.testing.expect(std.mem.find(u8, r.ok.text, "pub const n_q: usize = 1;") != null);
}

test "D6 $vera_reject_step: updateState asks the host to reject the step" {
    // Oracle: the old backend's state.zig (`request_reject_at` when the
    // retry time is before this transient point); lib/std/contract/sim_state.zig.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p, n); inout p, n; electrical p, n;
        \\  analog begin I(p, n) <+ V(p, n); if ($abstime > 1.5) $vera_reject_step(1.5); end
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    try std.testing.expect(std.mem.find(u8, r.ok.text, "return .{ .request_reject_at = m.reject_step.val() };") != null);
}

test "D2 the tables a host reads: u_abstol, u_nodeset, q_lte, decl_meta" {
    // Oracle: the old backend's text for the same source (codegen/device
    // unknowns.zig, dispatch_q.zig), by hand: p's nature says 1e-3; the
    // flow unknown of branch (q, n) Current's 1e-12; ddt's own 1e-9; q's
    // nodeset 2.75; the second charge site out of the LTE check; p's desc.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\nature V3; access = VV; units = "V"; abstol = 1e-3; endnature
        \\discipline e3; potential V3; flow Current; enddiscipline
        \\module d(p, n); (* desc = "input" *) inout p, n; e3 p; electrical n; electrical q = 2.75;
        \\  real x;
        \\  analog begin
        \\    x = ddt(V(n), 1e-9);
        \\    I(p, n) <+ VV(p) + ddt(V(n)) + x;
        \\    (* vera_lte = 0 *) I(n) <+ ddt(V(n));
        \\    V(q, n) <+ 1.0;
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    const t = r.ok.text;
    try std.testing.expect(std.mem.find(u8, t, "pub const u_abstol = [n_u]f64{ 1e-3, 1e-6, 1e-6, 1e-9, 1e-12, };") != null);
    try std.testing.expect(std.mem.find(u8, t, "pub const u_nodeset = [n_u]?f64{ null, null, 2.75e0, null, null, };") != null);
    try std.testing.expect(std.mem.find(u8, t, "pub const q_lte = [n_q]bool{ true, true, false, };") != null);
    try std.testing.expect(std.mem.find(u8, t, ".{ .kind = .net, .name = \"p\", .desc = \"input\" },\n    .{ .kind = .net, .name = \"n\", .desc = \"input\" },") != null);
}

test "OSDI instance parameters: only the `(* type = \"instance\" *)` ones are on the instance side (EKV 2.6: 92 records, not 159)" {
    // Oracle: the old backend's `instance_params` (codegen/device
    // unknowns.zig `emitInstanceParams`) and lib/std/osdi's record order
    // (`inst_idx`, `$mfactor`, then every parameter), by hand: `w` marked,
    // `k` not, `kk` an aliasparam of `k` (a card name of its own, after the
    // parameters): records w, $mfactor, w, k, kk.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p, n); inout p, n; electrical p, n;
        \\  (* type = "instance" *) parameter real w = 1.0;
        \\  parameter real k = 2.0;
        \\  aliasparam kk = k;
        \\  analog I(p, n) <+ w * k * V(p, n);
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    const t = r.ok.text;
    try std.testing.expect(std.mem.find(u8, t, "pub const instance_params = [_][]const u8{\n    \"w\",\n};") != null);
    try std.testing.expect(std.mem.find(u8, t, "pub const osdi_param_names = \"w\\x00$mfactor\\x00w\\x00k\\x00kk\\x00\";") != null);
}

test "D7 §3.4.7 an aliasparam is a card field that writes its original" {
    // Oracle: the old backend's text for this source (alias_card_write_
    // sets_original_given.va's): `trise` a field, `derive` copying it to
    // `dtemp` and marking `dtemp` given when the card named `trise`.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p, n); inout p, n; electrical p, n;
        \\  parameter real dtemp = 0; aliasparam trise = dtemp;
        \\  analog I(p, n) <+ dtemp * V(p, n);
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    const t = r.ok.text;
    try std.testing.expect(std.mem.find(u8, t, "    trise: f64 = 0, // §3.4.7 alias of `dtemp`") != null);
    try std.testing.expect(std.mem.find(u8, t, "pub const given_params = [_][]const u8{ \"dtemp\", \"trise\", };") != null);
    try std.testing.expect(std.mem.find(u8, t, "    if (model.given__.isSet(1)) {\n        model.dtemp = model.trise;\n        model.given__.set(0);\n    }") != null);
}

test "D7 §3.4.2 checkRange refuses a card value outside its ranges" {
    // Oracle: the old backend's text for range_card_value_below_from_
    // rejected.va's declaration, by hand.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p, n); inout p, n; electrical p, n;
        \\  parameter real r = 1.0 from (0:inf) exclude 2.0;
        \\  analog I(p, n) <+ V(p, n) / r;
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    const t = r.ok.text;
    try std.testing.expect(std.mem.find(u8, t, "pub fn checkRange(model: *const Model) ?[]const u8 {") != null);
    try std.testing.expect(std.mem.find(u8, t, "if (!((v > 0e0 and v < @as(f64, @bitCast(@as(u64, 0x7ff0000000000000))))) or (v >= 2e0 and v <= 2e0)) return \"r\";") != null);
}

test "D4 a laplace filter's slot is in ac_dyn_slots, and acDyn evaluates it" {
    // Oracle: the old backend's text for laplace_ac_response.va's `I(a)`
    // row, by hand: row a (1) column in (0) of n_u = 2 is slot 2.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(in, a); inout in, a; electrical in, a;
        \\  analog I(a) <+ laplace_nd(V(in), '{1.0}, '{1.0, 1e-7});
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    try std.testing.expect(std.mem.find(u8, r.ok.text, "pub const ac_dyn_slots = [_]u32{ 2, };") != null);
    try std.testing.expect(std.mem.find(u8, r.ok.text, "pub fn acDyn(comptime Fw: type,") != null);
}

test "C2 a filter root with no conjugate is refused as E0540 at the call" {
    // Oracle: the old backend's `call_operator.zig` (`abort(.E0540, ...)`),
    // LRM §4.5.11 "If a root is complex, its conjugate shall also be present".
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p, n); inout p, n; electrical p, n;
        \\  analog I(p, n) <+ laplace_zp(V(p, n), '{-1.0, 0.0}, '{-1.0, 1.0});
        \\endmodule
    );
    defer r.deinit(gpa);
    try std.testing.expect(r == .fail);
    try std.testing.expectEqual(vams.Diag.Code.E0540, r.fail.code.?);
    try std.testing.expect(r.fail.inst != null);
}

test "C2 a noise table with one frequency twice is refused as E0519" {
    // Oracle: the old backend's `plan/noise.zig` `foldTable` (`refuseNoise`,
    // E0519), LRM §4.6.4.3 "each frequency value ... shall be unique".
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p, n); inout p, n; electrical p, n;
        \\  analog I(p, n) <+ noise_table('{1.0, 1.0e-18, 1.0, 1.0e-24});
        \\endmodule
    );
    defer r.deinit(gpa);
    try std.testing.expect(r == .fail);
    try std.testing.expectEqual(vams.Diag.Code.E0519, r.fail.code.?);
    try std.testing.expect(std.mem.find(u8, r.fail.msg, "appears twice") != null);
}

test "C2 a $limit seed that reads the solution is refused as E0527, a card-fixed one is not" {
    // Oracle: the old `cg_limit.emit` (`xDep(lc.seed)`, E0527), §9.17.3:
    // `seed` runs before any solve, so there is no x for a seed to read.
    // The second seed reads the probe only through a condition: no Jacobian
    // lane, still not fixed.
    const gpa = std.testing.allocator;
    inline for (.{ "V(ai, c) * 0.5", "(V(ai, c) > 0.3) ? 0.6 : 0.0" }) |seed| {
        var r = try emit(gpa,
            \\module d(a, c); inout a, c; electrical a, c, ai; real vd;
            \\  analog begin
            \\    vd = $limit(V(ai, c), "pnjlim", 0.025, 0.6, 1.0,
        ++ seed ++
            \\);
            \\    I(a, ai) <+ V(a, ai) / 10.0;
            \\    I(ai, c) <+ 1e-14 * (limexp(vd / 0.025) - 1.0);
            \\  end
            \\endmodule
        );
        defer r.deinit(gpa);
        try std.testing.expect(r == .fail);
        try std.testing.expectEqual(vams.Diag.Code.E0527, r.fail.code.?);
        try std.testing.expect(r.fail.inst != null);
    }
    var ok = try emit(gpa,
        \\module d(a, c); inout a, c; electrical a, c, ai; real vd;
        \\  parameter real s = 0.6;
        \\  analog begin
        \\    vd = $limit(V(ai, c), "pnjlim", 0.025, 0.6, 1.0, s > 0.5 ? s : 0.0);
        \\    I(a, ai) <+ V(a, ai) / 10.0;
        \\    I(ai, c) <+ 1e-14 * (limexp(vd / 0.025) - 1.0);
        \\  end
        \\endmodule
    );
    defer ok.deinit(gpa);
    try std.testing.expect(ok == .ok);
}

test "§9.17.3 a seed reading a scratch slot written before it is fixed, though a later write moves the slot (ESPice bsim3.va's t0)" {
    // Oracle: the old `cg_limit.emit` accepts this (`xDep` reads the old
    // IR's SSA: a read is its reaching definitions), and its reduction of
    // ESPice bsim3.va: `t0` is written from a parameter just before the
    // seed's chain reads it, and again from the limited vds afterwards.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(g, s, b); inout g, s, b; electrical g, s, b, si, di;
        \\  parameter real type = 1.0; parameter real nch = 1.7e17;
        \\  real t0, npeakx, phi, vth, vgs, vgd, vds, vbd, vbsx, vbseff;
        \\  analog begin
        \\    if ($param_given(nch)) begin
        \\      t0 = nch * 1.0e-20;
        \\      npeakx = 3.021e22 * t0 * t0;
        \\    end else npeakx = 1.7e17;
        \\    phi = 0.05 * ln(npeakx / 1.45e10);
        \\    vth = type * phi;
        \\    vgs = type * $limit(V(g, si), "fetlimds", type * vth, type, type * vth + 0.1);
        \\    vgd = type * $limit(V(g, di), "fetlimds", type * vth, type);
        \\    vds = type * $limit(V(di, si), "limvds", type, 0.1);
        \\    if (vds >= 0.0) vbsx = vbd;
        \\    if (vbseff < vbsx) vbseff = vbsx;
        \\    if (vbseff > 0.0) t0 = phi / (phi + vbseff);
        \\    I(g, s) <+ 1e-3 * (vgs + vgd + vds) * t0;
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    if (r == .fail) std.debug.print("{s}\n", .{r.fail.msg});
    try std.testing.expect(r == .ok);
}

test "a print's operands are dead in the residual and live in `say`" {
    // §9.4 a `$strobe` runs in the display phase, so the value only it
    // reads is not emitted in `core` (Zig refuses an unused local), and
    // `say` records it (`say.zig`).
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(a, c);
        \\  inout a, c;
        \\  electrical a, c;
        \\  analog begin
        \\    $strobe("%g", exp(V(a, c)));
        \\    I(a, c) <+ V(a, c);
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    const at = std.mem.find(u8, r.ok.text, "pub fn say(").?;
    try std.testing.expect(std.mem.find(u8, r.ok.text[0..at], ".exp()") == null);
    try std.testing.expect(std.mem.find(u8, r.ok.text[at..], ".exp()") != null);
    try std.testing.expect(std.mem.find(u8, r.ok.text[at..], "out.put(0, &.{") != null);
    try std.testing.expect(std.mem.find(u8, r.ok.text, ".fmt = \"%g\\n\"") != null);
}

test "SAYHOIST a domain check `core` already ran is not repeated in `say` or the noise bodies" {
    // Oracle: the contract (display_records.zig): a host calls `say` at a
    // point `eval` already evaluated, and the noise PSDs at an evaluated
    // operating point, so a §4.3.2 domain stop (`Lanes.mayStop`) at that
    // x has already happened in `core`. `say` and `noiseCore` then need
    // only what a print or a PSD reads: no `sqrt` here, where `core` keeps
    // it (ESPice diode_cmc: `say` 0.42 MB of such cones, old's 8.8 KB).
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(a, c);
        \\  inout a, c;
        \\  electrical a, c;
        \\  real v, w;
        \\  analog begin
        \\    v = V(a, c);
        \\    w = sqrt(v * v + 1.0);
        \\    I(a, c) <+ w * v + white_noise(1e-20, "n");
        \\    $strobe("%g", v);
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    const at = std.mem.find(u8, r.ok.text, "pub fn say(").?;
    const say = r.ok.text[at..][0..std.mem.find(u8, r.ok.text[at..], "\n}\n").?];
    const core_at = std.mem.find(u8, r.ok.text, "fn core(").?;
    try std.testing.expect(std.mem.find(u8, r.ok.text[core_at..][0..std.mem.find(u8, r.ok.text[core_at..], "\n}\n").?], "zSqrtD") != null);
    try std.testing.expect(std.mem.find(u8, say, "zSqrtD") == null);
    if (std.mem.find(u8, r.ok.text, "fn noiseCore(")) |n_at| {
        try std.testing.expect(std.mem.find(u8, r.ok.text[n_at..][0..std.mem.find(u8, r.ok.text[n_at..], "\n}\n").?], "zSqrtD") == null);
    }
}

test "SAYHOIST a path latch stages its operand in `core` only: `say` reads no unread latch's operand" {
    // Oracle: §5.6.1.2 the latch's value is the operand at the last accepted
    // solve, which `core` stages and the commit stores (`paths.zig`); `say`
    // runs at that point and stages nothing, so an operand no print reads
    // has no reader there (asmhemt: 14,000 of `say`'s 15,700 lines were
    // `idt`/`ddt` latch operands after its last print).
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(a, c);
        \\  inout a, c;
        \\  electrical a, c;
        \\  analog begin
        \\    I(a, c) <+ $prev(exp(V(a, c)));
        \\    $strobe("%g", V(a, c));
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    const at = std.mem.find(u8, r.ok.text, "pub fn say(").?;
    const say = r.ok.text[at..][0..std.mem.find(u8, r.ok.text[at..], "\n}\n").?];
    try std.testing.expect(std.mem.find(u8, r.ok.text[0..at], ".exp()") != null);
    try std.testing.expect(std.mem.find(u8, say, ".exp()") == null);
    try std.testing.expect(std.mem.find(u8, say, "out.put(0, &.{") != null);
}

test "CP3a `say` writes only what a print reads: no contribution, no `exp`" {
    // Oracle: the source. `$strobe` reads V(a, c) alone; the contribution
    // through `exp` is the residual's (`Lanes.kept`: an assign is
    // written when its slot is read). Red before CP3a: `say` repeated the
    // whole body.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(a, c);
        \\  inout a, c;
        \\  electrical a, c;
        \\  real v;
        \\  analog begin
        \\    v = V(a, c);
        \\    I(a, c) <+ 1e-12 * (exp(v / 0.025) - 1.0);
        \\    $strobe("%g", v);
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    const at = std.mem.find(u8, r.ok.text, "pub fn say(").?;
    const say = r.ok.text[at..][0..std.mem.find(u8, r.ok.text[at..], "\n}\n").?];
    try std.testing.expect(std.mem.find(u8, r.ok.text[0..at], ".exp()") != null);
    try std.testing.expect(std.mem.find(u8, say, ".exp()") == null);
    try std.testing.expect(std.mem.find(u8, say, "out.put(0, &.{") != null);
}

test "CP3b `core` writes only what its return reads: a printed sum is not computed" {
    // Oracle: the source. `x` is read by `$strobe` alone, so the nested
    // `if`s and their adds are `say`'s (the shape of `nested_ifs_500`);
    // `core` returns the contribution `V(p) / 1e3`. Red before CP3b: `core`
    // repeated every `if`.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p);
        \\  inout p;
        \\  electrical p;
        \\  real x;
        \\  analog begin
        \\    x = 0.0;
        \\    if (V(p) > -1.0) begin x = x + 1.0;
        \\      if (V(p) > -2.0) begin x = x + 1.0;
        \\        if (V(p) > -3.0) x = x + 1.5;
        \\      end
        \\    end
        \\    I(p) <+ V(p) / 1e3;
        \\    $strobe("%g", x);
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    const at = std.mem.find(u8, r.ok.text, "fn core(").?;
    const core = r.ok.text[at..][0..std.mem.find(u8, r.ok.text[at..], "\n}\n").?];
    try std.testing.expect(std.mem.find(u8, core, "if (") == null);
    try std.testing.expect(std.mem.find(u8, core, "1.5e0") == null);
    try std.testing.expect(std.mem.find(u8, core, "1e3") != null);
    const say_at = std.mem.find(u8, r.ok.text, "pub fn say(").?;
    try std.testing.expect(std.mem.find(u8, r.ok.text[say_at..], "1.5e0") != null);
}

test "§4.2.4 a modulus whose value nothing reads still runs: a zero divisor stops the evaluation" {
    // Oracle: §4.2.4 ("It shall be an error to pass zero as the second
    // argument to the modulus operator") and the old device, which stops at
    // a zero `d` (the old differential gate `modulo_integer_unused_zero`). `unused` is
    // read by nothing, so CP3b's pruning dropped the `%` with its store:
    // `Lanes.mayStop` keeps it. Red before the fix: no `zm_f` in `core`.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p, n);
        \\  inout p, n;
        \\  electrical p, n;
        \\  integer d, unused;
        \\  analog begin
        \\    d = V(p, n);
        \\    unused = 11 % d;
        \\    I(p, n) <+ V(p, n);
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    const at = std.mem.find(u8, r.ok.text, "fn core(").?;
    const core = r.ok.text[at..][0..std.mem.find(u8, r.ok.text[at..], "\n}\n").?];
    try std.testing.expect(std.mem.find(u8, core, "zm_f") != null);
}

test "CP4 the card is computed once: `setup` stores `exp(p1)`, `core` reads it" {
    // Oracle: the source. `exp(p1)` reads the card alone (`Air.Setup`:
    // invariant and placeable), so `core` reads it from `Model.su` and only
    // `exp(V(a))` stays per evaluation. Red before CP4: no `setup`.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(a);
        \\  inout a;
        \\  electrical a;
        \\  parameter real p1 = 0.5;
        \\  analog I(a) <+ exp(p1) * exp(V(a));
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    const at = std.mem.find(u8, r.ok.text, "fn core(").?;
    const core = r.ok.text[at..][0..std.mem.find(u8, r.ok.text[at..], "\n}\n").?];
    try std.testing.expect(std.mem.find(u8, core, "model.su.r[0]") != null);
    try std.testing.expect(std.mem.count(u8, core, ".exp()") == 1);
    const su = std.mem.find(u8, r.ok.text, "pub fn setup(comptime S: type, model: *Model) void {").?;
    const setup = r.ok.text[su..][0..std.mem.find(u8, r.ok.text[su..], "\n}\n").?];
    try std.testing.expect(std.mem.find(u8, setup, ".exp()") != null);
    try std.testing.expect(std.mem.find(u8, setup, "model.su.r[0] = (v") != null);
    try std.testing.expect(std.mem.find(u8, r.ok.text, "su: Setup = .{},") != null);
}

test "§4.5.8 an operator only a print reads still runs in the residual, its value discarded" {
    // `transition` keeps state between points, so `core` evaluates it even
    // though only `say` reads the value: AstGen refuses the local unless
    // it is discarded (red-checked: dropping `calls.zig`'s `_ = v` fails
    // here, as a device without it fails to build).
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(a, c);
        \\  inout a, c;
        \\  electrical a, c;
        \\  analog begin
        \\    $strobe("%g", transition(V(a, c), 0, 1n));
        \\    I(a, c) <+ V(a, c);
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
}

test "§11.10 the bsource stack: no memset, a one-word reset, every read behind its written bit" {
    // The text half of the oracle; the old differential gate builds this device and holds
    // it to `Air.interp` (st[5] read before a write, st[20] and st[-1]
    // outside the array, all 0).
    const gpa = std.testing.allocator;
    var ip: @import("intern_pool") = try .init(gpa);
    defer ip.deinit(gpa);
    var e = try codegen.examples.stack(gpa, &ip);
    defer e.deinit(gpa);
    try std.testing.expectEqual(@as(?Air.Verify.Violation, null), try Air.Verify.verify(gpa, e.air, &ip));
    var live = try Air.Liveness.analyze(gpa, e.air);
    defer live.deinit(gpa);
    var inv = try Air.Setup.dataInvariance(gpa, e.air, &ip, &Air.call_facts.table.values);
    defer inv.deinit(gpa);
    var r = try codegen.generate(gpa, .zig, .{ .air = &e.air, .ip = &ip, .device = &e.device, .liveness = &live, .setup = &inv }, .{ .strict = true });
    defer r.deinit(gpa);
    const text = r.ok.text;
    try expectAstGen(gpa, text);
    for ([_][]const u8{ "@memset", "@splat(" }) |zeroing| try std.testing.expect(std.mem.find(u8, text, zeroing) == null);
    try std.testing.expect(std.mem.find(u8, text, "[16]F.zOf(S, 0x3) = undefined") != null);
    try std.testing.expectEqual(@as(usize, 1), std.mem.count(u8, text, "_m = 0;"));
    try std.testing.expectEqual(@as(usize, 5), std.mem.count(u8, text, "_m >> @intCast(k)) & 1 != 0"));
}

test "§11.9 a versioned unit: the box checked at entry, the fast body inside it, the strict one outside" {
    // exp(V(p,n)/r) with r from [1:1e6] is finite for |V| <= 10 (Float's
    // default unknown bound): Float rates the root `.optimized` under that
    // box and the body holds a transcendental, so the entry checks each probe and the parameter, one compare pair each,
    // `&`ed into one branch; the fast body runs on the family's `Fast` twin
    // and the strict one is out of line.
    const gpa = std.testing.allocator;
    const src =
        \\module r(p, n);
        \\  inout p, n;
        \\  electrical p, n;
        \\  parameter real r = 1k from [1:1e6];
        \\  analog I(p, n) <+ exp(V(p, n) / r);
        \\endmodule
    ;
    var r = try emitWith(gpa, src, false);
    defer r.deinit(gpa);
    const text = r.ok.text;
    try expectAstGen(gpa, text);
    for ([_][]const u8{
        "zIn(x[0], -1e1, false, 1e1, false, false)",
        "zIn(x[1], -1e1, false, 1e1, false, false)",
        "zIn(model.r, 1e0, false, 1e6, false, false)",
        ") != 0) return fast(S, x, xs, model, inst, sim);",
        "const f = @call(.always_inline, core, .{ S.Fast, .optimized, D.zProbe(S.Fast, x), model, inst, sim });",
        "return @call(.never_inline, core, .{ S, .strict, xs, model, inst, sim });",
    }) |want| {
        if (std.mem.find(u8, text, want) == null) {
            std.debug.print("missing `{s}` in\n{s}\n", .{ want, text });
            return error.TestExpectedText;
        }
    }
    // Forced strict: one body, no check.
    var s = try emitWith(gpa, src, true);
    defer s.deinit(gpa);
    try expectAstGen(gpa, s.ok.text);
    try std.testing.expect(std.mem.find(u8, s.ok.text, "zIn(") == null);
    try std.testing.expect(std.mem.find(u8, s.ok.text, ".optimized") == null);
}

test "§11.9 a polynomial body is not versioned: its entry check costs more than fast-math saves" {
    // The same box proves V(p,n)/r, but the body holds no transcendental
    // (`bench-fast`: a square law and abs ran slower versioned).
    const gpa = std.testing.allocator;
    const src =
        \\module r(p, n);
        \\  inout p, n;
        \\  electrical p, n;
        \\  parameter real r = 1k from [1:1e6];
        \\  analog I(p, n) <+ V(p, n) / r;
        \\endmodule
    ;
    var r = try emitWith(gpa, src, false);
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    try std.testing.expect(std.mem.find(u8, r.ok.text, "zIn(") == null);
    try std.testing.expect(std.mem.find(u8, r.ok.text, ".optimized") == null);
}

test "T5 regression (dependent_control_rg.va): a derived default's shared parameter read is visible to every branch that reads it" {
    // `ok`'s `||` chain reads `r` from two different alternatives. Sema's
    // lowering hands back the same `arg` Air instruction (one per row,
    // `s.param_args`) every time a parameter is read, so `Function.zig`'s
    // `genTree` meets it twice, from two different `cond_br` branches. A
    // naive "render where first met" walk declares its `const` inside one
    // branch's `{}`, leaving the other an undeclared identifier (`v0` in
    // the real fixture); `expectAstGen` is the same check a real build
    // makes first, and catches it here too.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(a, c);
        \\  inout a, c;
        \\  electrical a, c;
        \\  parameter real r = 0;
        \\  parameter real g = 0;
        \\  localparam integer ok = ((r > 0) && (g == 0)) || ((r > 0) && (g > 0));
        \\  analog I(a, c) <+ ok * V(a, c);
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
}

test "K5 a conditional accumulation: a select under .optimized, the branch as written under .strict" {
    // The numbers are the old differential gate's (a versioned unit held to the strict
    // one within its ulp bound; red-checked: adding the term whatever the
    // condition fails it). This checks the shape: the `.optimized` form
    // reads the condition in a select, the strict form keeps its block, and
    // a then-body with a call (`exp`, not speculated) keeps only the block,
    // also past its first `assign` (red-checked: the old differential gate crashed on a
    // corpus fixture of that shape before `condAcc` checked every statement).
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(a, c);
        \\  inout a, c;
        \\  electrical a, c;
        \\  real v, acc;
        \\  analog begin
        \\    v = V(a, c);
        \\    acc = v;
        \\    if (v > 0.5) acc = acc + v * v;
        \\    if (v > 0.7) acc = acc + exp(v);
        \\    if (v > 0.9) begin acc = acc + v; acc = acc * exp(v); end
        \\    I(a, c) <+ acc;
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    const text = r.ok.text;
    try std.testing.expectEqual(@as(usize, 1), std.mem.count(u8, text, "if (comptime mode == .optimized) {"));
    try std.testing.expect(std.mem.find(u8, text, " != 0) F.zTo(S, 0x3, ") != null);
    try std.testing.expect(std.mem.find(u8, text, "else F.zTo(S, 0x3, S.con(0.0))));") != null);
    // The strict form: three branches, each on its comparison (DV3).
    try std.testing.expectEqual(@as(usize, 3), std.mem.count(u8, text, "if ((M.zCmp(S, .gt, s0, "));
}

test "T20 §12.32 user system functions: 0-arg, mixed args, repeated sites and say-only pass AstGen" {
    // Oracle: `expectAstGen` catches any unused local/parameter or unmutated
    // `var` (e.g. `var zsr` on a 0-arg call); `systf_calls` and `Instance.systf`
    // shapes are held to `contract.host_callbacks.systfError`.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(a, c);
        \\  inout a, c;
        \\  electrical a, c;
        \\  integer n;
        \\  analog begin
        \\    n = 3;
        \\    $strobe("%g", $say_only(V(a, c)));
        \\    I(a, c) <+ $zero_arg() + $mixed(V(a, c), n, "ok") + $mixed(V(a, c), 1);
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    const text = r.ok.text;
    try expectAstGen(gpa, text);
    for ([_][]const u8{
        "systf: ?*const contract.SystfHost = null,",
        "+ @sizeOf(?*const contract.SystfHost)",
        "pub const systf_calls = [_]contract.Systf{",
        ".{ .name = \"$say_only\" },",
        ".{ .name = \"$zero_arg\" },",
        ".{ .name = \"$mixed\" },",
        "zsh.call(zsh.ctx, 0, &zsv, &zsp)",
        "zsh.call(zsh.ctx, 1, &zsv, &zsp)",
        "zsh.call(zsh.ctx, 2, &zsv, &zsp)",
        "zsh.call(zsh.ctx, 3, &zsv, &zsp)",
    }) |want| {
        if (std.mem.find(u8, text, want) == null) {
            std.debug.print("missing `{s}` in\n{s}\n", .{ want, text });
            return error.TestExpectedText;
        }
    }
}

test "T19 §5.6.1.2 path latch: pb/pq fields, staged wb/wq, and accumulating commit" {
    // Oracle: VAMS-2023 §5.6.1.2 (q = path_acc + A*(B - path_prev(B))), plus
    // the old differential gate bit-for-bit against old device (red-checked with pq = wq).
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(a, c);
        \\  inout a, c;
        \\  electrical a, c;
        \\  analog begin
        \\    I(a, c) <+ (1.0 + V(a, c)) * ddt(V(a, c));
        \\    I(a, c) <+ 1e-3 * $prev(V(a, c));
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    const text = r.ok.text;
    try expectAstGen(gpa, text);
    for ([_][]const u8{
        "pb__0: f64 = 0.0,",
        "pq__0: f64 = 0.0,",
        "wb__0: f64 = 0.0,",
        "wq__0: f64 = 0.0,",
        "state.wb__0 = m.pl",
        "state.wq__0 = m.pl",
        "inst.pb__0 = state.wb__0;",
        "inst.pq__0 += state.wq__0;",
        "state.wq__0 = 0.0;",
    }) |want| {
        if (std.mem.find(u8, text, want) == null) {
            std.debug.print("missing `{s}` in\n{s}\n", .{ want, text });
            return error.TestExpectedText;
        }
    }
}

test "T20 §12.22.2 user system task: .task, .outs bitmask and zsh.output pass AstGen" {
    // Oracle: `$task(curr, count, V(a, c), r)` reads back scalar real `curr`
    // (arg 1 -> bit 0) and scalar integer `count` (arg 2 -> bit 1), so
    // `.outs = 0x3, .task = true` and `zsh.output(0, 1|2, &zsv, &zsp)`.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(a, c);
        \\  inout a, c;
        \\  electrical a, c;
        \\  parameter real r = 1k;
        \\  real curr;
        \\  integer count;
        \\  analog begin
        \\    curr = 0.0;
        \\    count = 0;
        \\    $p_resistor(curr, count, V(a, c), r);
        \\    I(a, c) <+ curr + count;
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    const text = r.ok.text;
    try expectAstGen(gpa, text);
    for ([_][]const u8{
        ".{ .name = \"$p_resistor\", .outs = 0x3, .task = true },",
        "zsh.call(zsh.ctx, 0, &zsv, &zsp)",
        "zsh.output(0, 1, &zsv, &zsp)",
        "zsh.output(0, 2, &zsv, &zsp)",
    }) |want| {
        if (std.mem.find(u8, text, want) == null) {
            std.debug.print("missing `{s}` in\n{s}\n", .{ want, text });
            return error.TestExpectedText;
        }
    }
}

test "§9.13 random: omitted, explicit variable, held-only, and constant/parameter seeds pass AstGen" {
    const gpa = std.testing.allocator;
    // Omitted seeds: per-site `rng<k>__seed` with 1 + 7919*ordinal and stateCtl commit/revert.
    {
        var r = try emit(gpa,
            \\module d(a, c);
            \\  inout a, c;
            \\  electrical a, c;
            \\  integer x, y;
            \\  analog begin
            \\    x = $random;
            \\    y = $arandom;
            \\    $strobe("%d %d", x, y);
            \\    I(a, c) <+ V(a, c) + x + y;
            \\  end
            \\endmodule
        );
        defer r.deinit(gpa);
        try expectAstGen(gpa, r.ok.text);
        try std.testing.expect(std.mem.find(u8, r.ok.text, "rng0__seed: i32 = 1,") != null);
        try std.testing.expect(std.mem.find(u8, r.ok.text, "rng1__seed: i32 = 7920,") != null);
        try std.testing.expect(std.mem.find(u8, r.ok.text, "state.rng0__seed = inst.rng0__seed;") != null);
        try std.testing.expect(std.mem.find(u8, r.ok.text, "inst.rng0__seed = state.rng0__seed;") != null);
    }
    // Held seed written ONLY by `$random(seed)` inside an event (must be `var`, not `const`).
    {
        var r = try emit(gpa,
            \\module d(a, c);
            \\  inout a, c;
            \\  electrical a, c;
            \\  integer seed = 7;
            \\  integer r;
            \\  analog begin
            \\    @(timer(0, 1n)) r = $random(seed);
            \\    $strobe("%d %d", r, seed);
            \\    I(a, c) <+ V(a, c) + r;
            \\  end
            \\endmodule
        );
        defer r.deinit(gpa);
        try expectAstGen(gpa, r.ok.text);
        try std.testing.expect(std.mem.find(u8, r.ok.text, "K.rng.zRngRandNext(zr_s)") != null);
    }
    // Constant/parameter seed: internal seed + ready latch in Instance/State/Core/say.
    {
        var r = try emit(gpa,
            \\module d(a, c);
            \\  inout a, c;
            \\  electrical a, c;
            \\  parameter integer pseed = 7;
            \\  integer x, y;
            \\  analog begin
            \\    x = $arandom(7);
            \\    y = $arandom(pseed);
            \\    $strobe("%d %d", x, y);
            \\    I(a, c) <+ V(a, c) + x + y;
            \\  end
            \\endmodule
        );
        defer r.deinit(gpa);
        try expectAstGen(gpa, r.ok.text);
        try std.testing.expect(std.mem.find(u8, r.ok.text, "rng0__ready: bool = false,") != null);
        try std.testing.expect(std.mem.find(u8, r.ok.text, "rng1__ready: bool = false,") != null);
    }
}

test "L10: $param_given and $simparam with known host param leave no unused local" {
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p, n);
        \\  inout p, n;
        \\  electrical p, n;
        \\  parameter real gain = 1.0;
        \\  parameter real untouched = 7.0;
        \\  parameter real fallback = 1e-12;
        \\  analog begin
        \\    if ($param_given(gain) && $port_connected(p)) I(p, n) <+ gain * V(p, n);
        \\    else I(p, n) <+ $simparam("gmin", fallback) * V(p, n);
        \\    $strobe("%d", $param_given(untouched));
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
}

test "L10: transition with parameter td beside $strobe leaves no unused local in say" {
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p, n);
        \\  inout p, n;
        \\  electrical p, n;
        \\  parameter real dly = 0.0, ttime = 10n;
        \\  analog begin
        \\    V(p, n) <+ transition(V(p, n) > 0.5, dly, ttime);
        \\    $strobe("%g", V(p, n));
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
}

test "L10: noise inside analysis guard beside $strobe leaves no unused local" {
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p, n);
        \\  inout p, n;
        \\  electrical p, n;
        \\  parameter real resistance = 1k from (0:inf);
        \\  analog begin
        \\    $strobe("%d", analysis("dc"));
        \\    I(p, n) <+ V(p, n) / resistance;
        \\    if (analysis("noise"))
        \\      I(p, n) <+ white_noise(4.0 * 1.3806503e-23 * $temperature / resistance, "thermal");
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
}

test "§4.6.4.6: noiseCore drops a contribution's deterministic addend, and keeps the one a PSD reads" {
    // Oracle: by hand. `V/r` is no part of the factor 2 of `n`, so the body
    // that probes the factor must not read the unknowns: `(V/r + 2) - V/r`
    // rounds (`va_noise.assets/coeff_res.va`, bit for bit in the old differential gate).
    // In the second module the same sum is a PSD argument, where `V` counts.
    const gpa = std.testing.allocator;
    const bodies = [_]struct { text: []const u8, reads: bool }{
        .{ .reads = false, .text = "I(p, n) <+ V(p, n) / r + 2.0 * white_noise(1e-18, \"a\");" },
        .{ .reads = true, .text = "y = V(p, n) / r + 2.0 * white_noise(1e-18, \"a\"); I(p, n) <+ y + 3.0 * white_noise(y, \"b\");" },
    };
    inline for (bodies) |b| {
        var r = try emit(gpa, "module d(p, n); inout p, n; electrical p, n; parameter real r = 1k; real y; analog begin " ++ b.text ++ " end endmodule");
        defer r.deinit(gpa);
        try expectAstGen(gpa, r.ok.text);
        const at = std.mem.find(u8, r.ok.text, "fn noiseCore(").?;
        const end = std.mem.find(u8, r.ok.text[at..], "\npub fn noisePsd(").? + at;
        try std.testing.expectEqual(b.reads, std.mem.find(u8, r.ok.text[at..end], "x[0]") != null);
    }
}

test "L10: $table_model beside noise/ac_stim does not mutate *const Instance in noiseCore" {
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(a, k);
        \\  inout a, k;
        \\  electrical a, k;
        \\  parameter real r = 1k;
        \\  real xs[0:2], fs[0:2], g;
        \\  analog begin
        \\    xs[0] = 0.0; fs[0] = 0.0;
        \\    xs[1] = 0.5; fs[1] = 0.25;
        \\    xs[2] = 1.0; fs[2] = 1.0;
        \\    g = $table_model(V(a, k), xs, fs, "1L");
        \\    I(a, k) <+ g / r + white_noise(4e-21, "th") + ac_stim("ac", 1.0);
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    // `noiseCore` takes `*const Instance`, so it must not mutate `inst` directly
    // (and is not written at all when every factor is a static ±1).
    const at = std.mem.find(u8, r.ok.text, "fn noiseCore(") orelse return;
    const end = std.mem.find(u8, r.ok.text[at..], "\npub fn noisePsd(").? + at;
    try std.testing.expect(std.mem.find(u8, r.ok.text[at..end], "inst: *const Instance") == null or
        std.mem.find(u8, r.ok.text[at..end], "inst.table_ready =") == null);
}

test "§4.6.4.6: a branch contributed to twice keeps the static noise factor" {
    // Oracle: by hand, and the old device's `noisePsd` (`.coeff = 1`
    // constants). `I <+ V/r; I <+ white_noise(...)` is the generator added
    // once: its factor is exactly 1, so no `noiseCore` probe is written.
    // A second carrier (`x` twice, factor 2) or a reset between the two
    // statements is not ±1 off the structure and keeps the probe. With no
    // probe one body is still written, for the arguments: `noiseCore`, as
    // `noiseArgs` would render the same (NARGS).
    const gpa = std.testing.allocator;
    const cases = [_]struct { text: []const u8, static: bool, core: bool }{
        .{ .static = true, .core = true, .text = "I(a, b) <+ V(a, b) / r; I(a, b) <+ white_noise(4.0 * 1.3806503e-23 * $temperature / r, \"th\");" },
        .{ .static = true, .core = true, .text = "I(a, b) <+ V(a, b) / r; I(a, b) <+ -flicker_noise(1e-20, 1.0, \"fl\");" },
        .{ .static = false, .core = true, .text = "x = white_noise(1.0, \"n\"); I(a, b) <+ x; I(a, b) <+ x;" },
        .{ .static = false, .core = true, .text = "I(a, b) <+ white_noise(1.0, \"n\"); V(a, b) <+ 0.0; I(a, b) <+ V(a, b) / r;" },
    };
    inline for (cases) |c| {
        var r = try emit(gpa, "module d(a, b); inout a, b; electrical a, b; parameter real r = 1k; real x; analog begin " ++ c.text ++ " end endmodule");
        defer r.deinit(gpa);
        try expectAstGen(gpa, r.ok.text);
        const psd = std.mem.find(u8, r.ok.text, "pub fn noisePsd(").?;
        try std.testing.expectEqual(c.static, std.mem.find(u8, r.ok.text, "const hot = noiseCore(") == null);
        try std.testing.expectEqual(c.core, std.mem.find(u8, r.ok.text, "noiseCore(") != null);
        try std.testing.expectEqual(c.static, std.mem.find(u8, r.ok.text[psd..], "const coeff: f64 = ") != null);
        try std.testing.expect(std.mem.find(u8, r.ok.text, "fn noiseArgs(") == null);
    }
}

test "L10: §4.6.4.3 noise_table with array-parameter and card-knot patterns emits noiseTablePoints and derive" {
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p, n);
        \\  inout p, n;
        \\  electrical p, n;
        \\  parameter real r = 1000.0 from (0:inf);
        \\  parameter real tbl[0:3] = '{1000.0, 1.0e-18, 9000.0, 9.0e-18};
        \\  parameter real f1 = 100.0 from (0:inf);
        \\  parameter real f2 = f1 + 400.0;
        \\  analog begin
        \\    I(p, n) <+ V(p, n) / r + noise_table(tbl, "arr") + noise_table('{f1, 1e-18, f2, 2e-18}, "card");
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    const text = r.ok.text;
    try expectAstGen(gpa, text);
    try std.testing.expect(std.mem.find(u8, text, "noise_table_points__: [4][2]f64") != null);
    try std.testing.expect(std.mem.find(u8, text, "pub fn noiseTablePoints(model: *const Model) [4][2]f64") != null);
    try std.testing.expect(std.mem.find(u8, text, "model.noise_table_points__ = noiseTablePoints(model);") != null);
    try std.testing.expect(std.mem.find(u8, text, "contract.sortNoiseTable(pts[0..2]);") != null);
    try std.testing.expect(std.mem.find(u8, text, "contract.sortNoiseTable(pts[2..4]);") != null);
}

test "§6.3.4/§9.15 derived `$simparam(\"gmin\")` and `$clog2` emit host field on Model" {
    // Oracle: VAMS-2023 §3.4.5, §6.3.4, §9.15; `dependent_control_unknown_local.va`.
    // `derive` must render before `Model` so `gmin__` lands on `Model` and K6's `@sizeOf`.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p);
        \\  inout p; electrical p;
        \\  parameter integer amount = $simparam("gmin");
        \\  localparam integer size = $clog2(amount);
        \\  analog I(p) <+ V(p) + size;
        \\endmodule
    );
    defer r.deinit(gpa);
    const text = r.ok.text;
    try expectAstGen(gpa, text);
    try std.testing.expect(std.mem.find(u8, text, "gmin__: f64 = 1e-12,") != null);
    try std.testing.expect(std.mem.find(u8, text, "M.zClog2(") != null);
}

test "§3.4.1/§9.4.3 wide localparam keeps all 64 bits (not truncated to i32 in derive)" {
    // Oracle: VAMS-2023 §3.4.1, §9.4.3; `numeric_string_local_width.va`.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p);
        \\  inout p; electrical p;
        \\  localparam wide = 64'h4142434445464748;
        \\  string text;
        \\  analog begin
        \\    $sformat(text, "%s", wide);
        \\    I(p) <+ V(p);
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    const text = r.ok.text;
    try expectAstGen(gpa, text);
    try std.testing.expect(std.mem.find(u8, text, "wide: i64 = 4702394921427289928,") != null);
    try std.testing.expect(std.mem.find(u8, text, "@truncate(model.wide)") == null);
}

test "§1.3.4.2 a flow-only signal-flow output port stamps its defining equation xs[u] - c" {
    // §1.3.4.2: a flow-only discipline (`current`) has no potential, so its
    // directional port's one unknown carries its flow and `I(out) <+ e`
    // stamps `res[out] = xs[out] - e` (not a bare KCL injection `+= e`).
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\discipline current; flow Current; enddiscipline
        \\module currmir(in, out);
        \\  input in;
        \\  output out;
        \\  current in, out;
        \\  analog I(out) <+ -I(in);
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    try std.testing.expect(std.mem.find(u8, r.ok.text, "res[1] = D.zRow(S, .out, xs[1].sub(m.r0));") != null);
}

test "§5.6.5 collapsible zero-short switch branch emits collapse hooks and splits eval; probed or x-steered does not" {
    const gpa = std.testing.allocator;
    // Unprobed parameter-controlled 0 V short: collapsible.
    var c = try emit(gpa,
        \\module sw(p, n);
        \\  inout p, n; electrical p, n, ai;
        \\  parameter real rs = 1000.0 from [0:inf);
        \\  analog begin
        \\    I(ai, n) <+ V(ai, n) / 1000.0;
        \\    if (rs > 0.0) I(p, ai) <+ V(p, ai) / rs;
        \\    else V(p, ai) <+ 0.0;
        \\  end
        \\endmodule
    );
    defer c.deinit(gpa);
    try expectAstGen(gpa, c.ok.text);
    try std.testing.expect(std.mem.find(u8, c.ok.text, "pub fn collapse(") != null);
    try std.testing.expect(std.mem.find(u8, c.ok.text, "pub const collapse_full: [n_u]?u8") != null);
    try std.testing.expect(std.mem.find(u8, c.ok.text, "collapse_applied") != null);

    // Probed branch current (`I(p, ai)` read): must NOT collapse.
    var probed = try emit(gpa,
        \\module swp(p, n);
        \\  inout p, n; electrical p, n, ai;
        \\  parameter real rs = 1000.0 from [0:inf);
        \\  real obs;
        \\  analog begin
        \\    obs = I(p, ai);
        \\    I(ai, n) <+ V(ai, n) / 1000.0 + 0.0 * obs;
        \\    if (rs > 0.0) I(p, ai) <+ V(p, ai) / rs;
        \\    else V(p, ai) <+ 0.0;
        \\  end
        \\endmodule
    );
    defer probed.deinit(gpa);
    try expectAstGen(gpa, probed.ok.text);
    try std.testing.expect(std.mem.find(u8, probed.ok.text, "pub fn collapse(") == null);

    // Unknown-steered switch (`V(p, n) > 0`): must NOT collapse.
    var xsteered = try emit(gpa,
        \\module swx(p, n);
        \\  inout p, n; electrical p, n, ai;
        \\  analog begin
        \\    I(ai, n) <+ V(ai, n) / 1000.0;
        \\    if (V(p, n) > 0.0) I(p, ai) <+ V(p, ai) / 1000.0;
        \\    else V(p, ai) <+ 0.0;
        \\  end
        \\endmodule
    );
    defer xsteered.deinit(gpa);
    try expectAstGen(gpa, xsteered.ok.text);
    try std.testing.expect(std.mem.find(u8, xsteered.ok.text, "pub fn collapse(") == null);
}

test "§3.2 a string written before every read under card-fixed control is not held" {
    // fgets_line_over_4096.va: `line` is written by `$fgets` before its
    // one read on every evaluation, so no evaluation can observe a held
    // value (`Air.Setup.pruneHeld`, the old `prove.held.prune`): it is a
    // local, not a `ZStrHeldN` field on `Instance`.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(a, c);
        \\  inout a, c;
        \\  electrical a, c;
        \\  integer fd, n, same;
        \\  string line;
        \\  analog begin
        \\    @(initial_step) fd = $fopen("t.dat", "r");
        \\    n = $fgets(line, fd);
        \\    same = (line == "ab\n");
        \\    I(a, c) <+ same * V(a, c);
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    try std.testing.expect(std.mem.find(u8, r.ok.text, "line__held") == null);
}

test "§4.3.2 core does not run a domain check proven for every input whose value nothing reads (F8)" {
    // sequential_ifs_10000's shape. Oracle: §4.3.2 a domain error stops the
    // evaluation only for an input outside the domain; under `V(p) > -1.0`
    // the argument `V(p) + 1.0` is positive for every input, so the `sqrt`
    // cannot stop it, and core, whose outputs never read `x`, need not run
    // it (10,000 of them doubled the device's build). An unguarded
    // `sqrt(V(p))` can stop it for V(p) < 0 and stays.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p); inout p; electrical p; real x, y;
        \\  analog begin
        \\    x = 0.0;
        \\    if (V(p) > -1.0) x = x + sqrt(V(p) + 1.0);
        \\    y = sqrt(V(p));
        \\    $strobe("%g %g", x, y);
        \\    I(p) <+ V(p);
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    const t = r.ok.text;
    const core = t[std.mem.find(u8, t, "\nfn core(").?..std.mem.find(u8, t, "\nfn run(").?];
    try std.testing.expectEqual(@as(usize, 1), std.mem.count(u8, core, "M.zSqrtD("));
}

test "§3.2.2 an array written at a run-time index stays held: the elements it does not name keep the last evaluation's values" {
    // vera_timepoint_held_history.va's shape. Oracle: §3.2.2 a write
    // `h[k] = v` names one element, so `h[0]`, read after it, is the value
    // an earlier evaluation left whenever `k` is not 0; `pruneHeld` may not
    // drop `h` (an `eassign` is no write of every element).
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p, n);
        \\  inout p, n;
        \\  electrical p, n;
        \\  integer k;
        \\  real h[0:3];
        \\  analog begin
        \\    h[k] = V(p, n);
        \\    k = k + 1;
        \\    I(p, n) <+ h[0];
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    try std.testing.expect(std.mem.find(u8, r.ok.text, "h__held") != null);
}

test "§3.2.2 a buffer array (past `Air.array_slots_max`) is read and written in its field, never copied to the stack" {
    // array_past_2_20_elements.va's shape. Oracle: the text. A frame copy
    // of 2^20 + 1 elements is 8 MiB of stack and more with lanes; the
    // patched store sites (#82) keep it in `Instance`. A store in a loop
    // works in an `Instance` work field (buffer_loop_host.zig), a value and
    // a lane per element when it stores a derivative (`V(p)`,
    // buffer_lanes_host.zig).
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p);
        \\  inout p;
        \\  electrical p;
        \\  real x[0:1048576];
        \\  integer i;
        \\  analog begin
        \\    x[0] = 1.5;
        \\    x[1048576] = V(p);
        \\    i = 1048575;
        \\    I(p) <+ x[i] + x[1048576];
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    if (r == .fail) std.debug.print("{s}\n", .{r.fail.msg});
    try std.testing.expect(r == .ok);
    try expectAstGen(gpa, r.ok.text);
    try std.testing.expect(std.mem.find(u8, r.ok.text, "x__held: [1048577]f64") != null);
    try std.testing.expect(std.mem.find(u8, r.ok.text, "[1048577]F.") == null);
    var looped = try emit(gpa,
        \\module d(p);
        \\  inout p;
        \\  electrical p;
        \\  real x[0:1048576];
        \\  integer i;
        \\  analog begin
        \\    for (i = 0; i < 4; i = i + 1) x[i] = V(p);
        \\    I(p) <+ x[i];
        \\  end
        \\endmodule
    );
    defer looped.deinit(gpa);
    if (looped == .fail) std.debug.print("{s}\n", .{looped.fail.msg});
    try std.testing.expect(looped == .ok);
    try expectAstGen(gpa, looped.ok.text);
    try std.testing.expect(std.mem.find(u8, looped.ok.text, "[1048577]F.") == null);
    try std.testing.expect(std.mem.find(u8, looped.ok.text, "[1048577][2]f64") != null);
}

test "FLAT: a void block whose arms end in an omitted `br` is written in place, one indent per nesting level" {
    // nested_ifs_500.va's shape at 10 levels. Oracle: the text's deepest
    // indent. Each `if` was `{ if (...) {` (two levels): an `if`'s Air
    // `block` ends in a `cond_br` whose arms `br` to its end, and DV3
    // omits those `br`s, so the block falls through and needs no braces.
    const gpa = std.testing.allocator;
    var r = try emit(gpa, "module d(p); inout p; electrical p; real x; analog begin x = 0.0; if (V(p) > -1.0) begin x = x + 1.0; if (V(p) > -2.0) begin x = x + 1.0; if (V(p) > -3.0) begin x = x + 1.0; if (V(p) > -4.0) begin x = x + 1.0; if (V(p) > -5.0) begin x = x + 1.0; if (V(p) > -6.0) begin x = x + 1.0; if (V(p) > -7.0) begin x = x + 1.0; if (V(p) > -8.0) begin x = x + 1.0; if (V(p) > -9.0) begin x = x + 1.0; if (V(p) > -10.0) begin x = x + 1.0; end end end end end end end end end end  I(p) <+ x * V(p); end endmodule");
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    var deepest: usize = 0;
    var lines = std.mem.splitScalar(u8, r.ok.text, '\n');
    while (lines.next()) |l| deepest = @max(deepest, l.len - std.mem.trimStart(u8, l, " ").len);
    // `core`'s body at 4, ten `if`s at 4 each, their statements one more.
    try std.testing.expect(deepest <= 4 * 12);
}

test "§4.6.4 noiseArgs is not written when it would be noiseCore again" {
    // spice_noise_rc_white.va's shape. Oracle: the text. Its coefficient
    // and argument linearity sets differ, yet both bodies render the same
    // statements (66 of 66 devices, research/plan/f7.md): one body serves
    // both, its reads `base`.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p, n);
        \\  inout p, n;
        \\  electrical p, n;
        \\  parameter real r = 1000.0 from (0:inf);
        \\  parameter real pwr = 1e-20 from [0:inf);
        \\  analog begin
        \\    I(p, n) <+ V(p, n) / r;
        \\    I(p, n) <+ white_noise(pwr, "w");
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    if (r == .fail) std.debug.print("{s}\n", .{r.fail.msg});
    try std.testing.expect(r == .ok);
    try expectAstGen(gpa, r.ok.text);
    try std.testing.expect(std.mem.find(u8, r.ok.text, "fn noiseCore(") != null);
    try std.testing.expect(std.mem.find(u8, r.ok.text, "fn noiseArgs(") == null);
}

test "§9.4.3 a `%s` of a string variable whose value is a known constant records its text" {
    // function_string_output_starts_empty.va's shape, by hand: `s` was last
    // set to "abc" on every path; `f` copies its input "x" to `t`. The old
    // device's two sites, `direct=abc` and `viafn=x`.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(a);
        \\  inout a; electrical a;
        \\  analog function real f; input i; output o; string i, o; begin o = i; f = 1.0; end endfunction
        \\  string s, t; real k;
        \\  analog begin
        \\    s = "abc"; k = f("x", t);
        \\    $strobe("direct=%s", s); $strobe("viafn=%s", t);
        \\    I(a) <+ k * V(a);
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    if (r == .fail) std.debug.print("{s}\n", .{r.fail.msg});
    try std.testing.expect(std.mem.find(u8, r.ok.text, ".fmt = \"direct=abc\\n\"") != null);
    try std.testing.expect(std.mem.find(u8, r.ok.text, ".fmt = \"viafn=x\\n\"") != null);
}

test "§9.4.3 a string variable set on one path, or later in a loop, is no known constant" {
    // `if (c) s = "a"; else s = "b";` has no one value; in the loop the
    // second pass reads "b" (a read inside the loop is not the write before it).
    const gpa = std.testing.allocator;
    inline for (.{
        \\    if (V(a) > 0) s = "a"; else s = "b";
        \\    $strobe("%s", s);
        ,
        \\    s = "a";
        \\    for (n = 0; n < 2; n = n + 1) begin $strobe("%s", s); s = "b"; end
    }) |stmts| {
        var r = try emit(gpa,
            \\module d(a);
            \\  inout a; electrical a;
            \\  string s; integer n;
            \\  analog begin
            \\
        ++ stmts ++
            \\
            \\    I(a) <+ V(a);
            \\  end
            \\endmodule
        );
        defer r.deinit(gpa);
        if (r == .fail) std.debug.print("{s}\n", .{r.fail.msg});
        try std.testing.expect(std.mem.find(u8, r.ok.text, "say_sites") == null);
    }
}

test "§4.6.4 a noise generator on a ground-ground branch is refused as E0520 at the source" {
    // Oracle: the old backend's `plan/noise.zig` (`refuseNoise(.E0520, ...)`):
    // ground is no unknown (§1.3.1.1), so the PSD has no row or column.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p); inout p; electrical p;
        \\  ground g1, g2; electrical g1, g2;
        \\  analog begin I(p) <+ V(p); I(g1, g2) <+ white_noise(1.0e-20); end
        \\endmodule
    );
    defer r.deinit(gpa);
    try std.testing.expect(r == .fail);
    try std.testing.expectEqual(vams.Diag.Code.E0520, r.fail.code.?);
    try std.testing.expect(r.fail.inst != null);
}

test "§4.5.12 every `zi_*` call with a period that is not positive is refused, in source order" {
    // Oracle: the old device's one E0540 per call (z_filter_period_rejected.va).
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module d(p, n); inout p, n; electrical p, n; real a, b;
        \\  analog begin
        \\    a = zi_zd(V(p, n), '{0.0, 0.0}, '{1.0, -0.5}, 0.0);
        \\    b = zi_zd(V(p, n), '{0.0, 0.0}, '{1.0, -0.5}, -1.0);
        \\    I(p, n) <+ a + b;
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    try std.testing.expect(r == .fail);
    try std.testing.expectEqual(vams.Diag.Code.E0540, r.fail.code.?);
    try std.testing.expectEqual(@as(usize, 1), r.fail.also.len);
    try std.testing.expect(@backingInt(r.fail.inst.?) < @backingInt(r.fail.also[0].inst));
}

test "§12.32.3 a user task whose output the device reads is reported live (W0852), one whose output nothing reads is not" {
    // Oracle: the old backend's `emitUnregistered`, which warned of the
    // task calls its codegen kept: analog_systf_resistor_call.va (`current`
    // read after the call) has W0852, systf_name_repeated_call_sites.va
    // (`cur` never read) has none.
    const gpa = std.testing.allocator;
    inline for (.{
        .{ " $my_task(x, V(p, n)); I(p, n) <+ x;", 1 },
        .{ " $my_task(x, V(p, n)); I(p, n) <+ V(p, n);", 0 },
    }) |c| {
        var facts: codegen.Facts = .{};
        var r = try emitOpts(gpa,
            \\module d(p, n); inout p, n; electrical p, n; real x;
            \\  analog begin
        ++ c[0] ++
            \\ end
            \\endmodule
        , .{ .strict = true, .facts = &facts });
        defer r.deinit(gpa);
        defer gpa.free(facts.live_tasks);
        if (r == .fail) std.debug.print("{s}\n", .{r.fail.msg});
        try std.testing.expectEqual(@as(usize, c[1]), facts.live_tasks.len);
    }
}

test "§4.2.12 a checked ln under a condition stays in the arm the source runs it in (#81, #59)" {
    // Provenance: tests/unit/codegen_tests.zig:1315 (#81: a speculated ln
    // of a probe) and :4355 (#59: a card value's ln speculated into setup).
    // Oracle: §4.3.2 "Input values outside of the valid range for the
    // operator shall report an error": only values the source evaluates, so
    // the checked ln runs only where `V > 0` holds (r = -1 on the card with
    // the arm never taken reports nothing). The device's one body (both
    // float modes) keeps it inside that `if`, never hoisted or speculated.
    const gpa = std.testing.allocator;
    inline for (.{
        \\module ml(p, n);
        \\  inout p, n;
        \\  electrical p, n;
        \\  analog begin : body
        \\    real y;
        \\    y = 0.0;
        \\    if (V(p, n) > 0.0) begin : arm
        \\      real t;
        \\      t = ln(V(p, n));
        \\      y = t + 2.0 * t;
        \\    end
        \\    I(p, n) <+ y * 1.0e-3;
        \\  end
        \\endmodule
        ,
        \\module gd(p, n);
        \\  inout p, n; electrical p, n;
        \\  parameter real r = 2.0;
        \\  real x;
        \\  analog begin
        \\    if (V(p, n) > 0.0) x = ln(r); else x = 0.0;
        \\    I(p, n) <+ (x + $simparam("gmin") * r) * V(p, n);
        \\  end
        \\endmodule
    }) |src| {
        var r = try emitWith(gpa, src, false);
        defer r.deinit(gpa);
        try expectAstGen(gpa, r.ok.text);
        const t = r.ok.text;
        try std.testing.expectEqual(@as(usize, 1), std.mem.count(u8, t, "M.zLnD("));
        const guard = std.mem.find(u8, t, "if ((M.zCmp(S, .gt, ") orelse return error.TestUnexpectedResult;
        const ln = std.mem.find(u8, t, "M.zLnD(") orelse return error.TestUnexpectedResult;
        try std.testing.expect(guard < ln);
        // No block closes between the guard and the ln: it is in the arm.
        try std.testing.expect(std.mem.findScalar(u8, t[guard..ln], '}') == null);
    }
}

test "§3.4.2 checkRange: several `from` ranges are a union, `exclude` removes, a bound the card moves is not frozen (#80)" {
    // Provenance: tests/unit/codegen_tests.zig:3140 (#80); the behaviour is
    // ch03_data_types/range_card_value_{inside,below_from_rejected,
    // excluded_rejected}.va. Oracle: §3.4.2 "It shall be an error only if the
    // value of the parameter is out of range during simulation": `r` outside
    // (0:inf) or at 2, `k` outside [1:5] ∪ [10:12]; `s`'s lower bound reads
    // `lo`, which the card can move, so `s` is checked against the card's
    // `lo` (b5d66655), never the default 0 frozen into a literal.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module rg(p, n);
        \\  inout p, n;
        \\  electrical p, n;
        \\  parameter real r = 1 from (0:inf) exclude 2;
        \\  parameter integer k = 3 from [1:5] from [10:12];
        \\  parameter real lo = 0;
        \\  parameter real s = 1 from [lo:10];
        \\  analog I(p, n) <+ V(p, n) * (k + s + lo) / r;
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    const t = r.ok.text;
    try std.testing.expect(std.mem.find(u8, t, "        const v: f64 = model.r;\n        if (!((v > 0e0 and v < @as(f64, @bitCast(@as(u64, 0x7ff0000000000000))))) or (v >= 2e0 and v <= 2e0)) return \"r\";\n") != null);
    try std.testing.expect(std.mem.find(u8, t, "        const v: f64 = @floatFromInt(model.k);\n        if (!((v >= 1e0 and v <= 5e0) or (v >= 1e1 and v <= 1.2e1))) return \"k\";\n") != null);
    const s_at = std.mem.find(u8, t, "return \"s\";") orelse return error.TestUnexpectedResult;
    const s_block = t[std.mem.findLast(u8, t[0..s_at], "    {\n").?..s_at];
    try std.testing.expect(std.mem.find(u8, s_block, "S.con(model.lo)") != null);
    try std.testing.expect(std.mem.find(u8, s_block, "v >= 0e0") == null);
    try std.testing.expect(std.mem.find(u8, t, "return \"lo\";") == null);
}

test "§3.4.7 a card write through an alias sets the original and its __given, before the guarded default (#76)" {
    // Provenance: tests/unit/codegen_tests.zig:3099 (#76); the behaviour is
    // ch03_data_types/alias_card_write_sets_original_given.va. Oracle:
    // §3.4.7 after `.trise(5)` "the value of the parameter dtemp ... is 5",
    // so §9.19 `$param_given(dtemp)` is 1 and §6.3.4's default (`dtemp = a`)
    // must not erase it: the alias is folded first, then the guarded default.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module al(p, n);
        \\  inout p, n;
        \\  electrical p, n;
        \\  parameter real a = 1.0;
        \\  parameter real dtemp = a;
        \\  parameter real c = 2.0;
        \\  aliasparam trise = dtemp;
        \\  aliasparam cc = c;
        \\  analog I(p, n) <+ V(p, n) * (dtemp + c + $param_given(dtemp));
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    const t = r.ok.text;
    const alias = std.mem.find(u8, t, "    if (model.given__.isSet(2)) {\n        model.dtemp = model.trise;\n        model.given__.set(0);\n    }\n") orelse return error.TestUnexpectedResult;
    const guard = std.mem.find(u8, t, "    if (!model.given__.isSet(0)) {") orelse return error.TestUnexpectedResult;
    try std.testing.expect(alias < guard);
    try std.testing.expect(std.mem.find(u8, t, "    if (model.given__.isSet(3)) {\n        model.c = model.cc;\n") != null);
}

test "§9.15 `$simparam(\"shrink\", fallback)` is 1, never the fallback (#51)" {
    // Provenance: tests/unit/codegen_tests.zig:3015 (#51). Oracle: §9.15
    // returns the simulator's value when it knows the name, and VerA knows
    // `shrink` (1, VD-072), so the fallback 1e-12 is never the default.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module sh(p, n); inout p, n; electrical p, n;
        \\  parameter real shr = $simparam("shrink", 1e-12);
        \\  analog I(p, n) <+ V(p, n) * shr;
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    const t = r.ok.text;
    const d = std.mem.find(u8, t, "pub fn derive(") orelse return error.TestUnexpectedResult;
    const body = t[d..][0..(std.mem.find(u8, t[d..], "\n}\n") orelse return error.TestUnexpectedResult)];
    try std.testing.expect(std.mem.find(u8, body, "S.con(1e0)") != null);
    try std.testing.expect(std.mem.find(u8, t, "1e-12") == null);
}

test "§6.5.2.2 past 256 unknowns `U` widens with the count (#29)" {
    // Provenance: tests/unit/codegen_tests.zig:4721 (#29); the behaviour is
    // ch06_hierarchy/vector_port_past_256_unknowns.va. Oracle: §6.5.2.2 "shall
    // support a minimum of 256 ports": n vector elements and one internal
    // net are n + 1 unknowns, so no count is refused (E1003 was the bug) and
    // every per-unknown mask has a bit for each.
    const gpa = std.testing.allocator;
    inline for (.{ 255, 256, 600 }) |n| {
        const hi = std.fmt.comptimePrint("{d}", .{n - 1});
        var r = try emit(gpa, "module big(b);\n  inout [0:" ++ hi ++ "] b;\n  electrical [0:" ++ hi ++ "] b;\n  electrical m;\n  analog I(b[" ++ hi ++ "], m) <+ V(b[" ++ hi ++ "], m);\nendmodule\n");
        defer r.deinit(gpa);
        try expectAstGen(gpa, r.ok.text);
        errdefer std.debug.print("n = {d}\n", .{n});
        // One mask bit per unknown: n ports and m.
        try std.testing.expect(std.mem.find(u8, r.ok.text, std.fmt.comptimePrint("pub const jac_pattern = [n_u]u{d}{{", .{n + 1})) != null);
    }
}

test "a scratch array stored a constant and a probe is typed by the union of its versions (#89)" {
    // Provenance: tests/unit/codegen_tests.zig:4883 (#89). Oracle: the
    // element type must hold every value stored in it (a constant, no lanes,
    // then V(p), lane 0), so each read is that union and no `zTo` narrows a
    // read below what was stored, which refused at the device's comptime.
    const gpa = std.testing.allocator;
    var r = try emit(gpa,
        \\module md(p, n);
        \\  inout p, n; electrical p, n;
        \\  (* vera_scratch *) real st[0:2];
        \\  real y;
        \\  integer k;
        \\  analog begin
        \\    k = ($abstime < 0.5) ? 1 : 2;
        \\    st[k] = 3.0;
        \\    y = st[k];
        \\    st[k] = V(p);
        \\    I(p, n) <+ y * V(p, n) + st[k];
        \\  end
        \\endmodule
    );
    defer r.deinit(gpa);
    try expectAstGen(gpa, r.ok.text);
    const t = r.ok.text;
    try std.testing.expect(std.mem.find(u8, t, "[3]F.zOf(S, 0x1) = @splat(") != null);
    try std.testing.expect(std.mem.find(u8, t, "F.zTo(S, 0x0, s0[") == null);
}

test "FX47: a hoisted condition or sum is read from Model.su, never respelled from undeclared operands" {
    // Oracle: AstGen's undeclared-identifier check. A card-only comparison
    // (`if (rth)`) or conditional sum (`g = g + rp` under a card flag, read
    // only under a branch on the unknowns, so `g` stays in `core`) is a
    // `Model.su` leaf: Lanes declares none of its operands, so writing
    // it from them names a `v<i>` nothing declares (fbh_hbt's `noiseCore`,
    // HiSIM2's K5 `.optimized` accumulation).
    const gpa = std.testing.allocator;
    const bodies = [_][]const u8{
        "if (rth) I(a, b) <+ V(a, b) / rth; I(a, b) <+ white_noise(1e-18, \"n\");",
        "g = 0.0; if (on) g = g + rp; if (V(a, b) > 0) I(a, b) <+ g * V(a, b);",
    };
    inline for (bodies) |b| {
        var r = try emitWith(gpa, "module d(a, b); inout a, b; electrical a, b; parameter real rth = 0.1; parameter real rp = 2.0; parameter integer on = 1; real g; analog begin " ++ b ++ " end endmodule", false);
        defer r.deinit(gpa);
        try expectAstGen(gpa, r.ok.text);
    }
}

// A resistor and a capacitor instance across one node pair: one flow row
// (§5.4.1, the pair's unnamed branch), written by two instances, so two
// shares. Oracle: the source (r1 writes a resistive term, c1 a linear `ddt`
// term), read by hand: share 0 is r1's (the opener's, seeded when c1 first
// writes), share 1 c1's reactive sum only, and `vpiContribs` reads the
// row's both halves.
test "vpi_contribs: a row two instances write has two shares, each its own half" {
    var arena_state: std.heap.ArenaAllocator = .init(std.testing.allocator);
    defer arena_state.deinit();
    const a = arena_state.allocator();
    const src =
        \\nature Voltage; access = V; units = "V"; abstol = 1e-6; endnature
        \\nature Current; access = I; units = "A"; abstol = 1e-12; endnature
        \\discipline electrical; potential Voltage; flow Current; enddiscipline
        \\module res(a, b); inout a, b; electrical a, b; analog I(a, b) <+ V(a, b) / 1k; endmodule
        \\module cap(a, b); inout a, b; electrical a, b; analog I(a, b) <+ ddt(1n * V(a, b)); endmodule
        \\module top(p, q); inout p, q; electrical p, q; res r1(p, q); cap c1(p, q); endmodule
        \\
    ;
    var tree = try vams.Ast.parse(a, src, .{});
    try std.testing.expectEqual(@as(usize, 0), tree.errors.len);
    const vir = try vams.AstGen.generate(a, &tree, .{});
    var zcu: sema.Zcu = try .init(a);
    _ = try zcu.addFile("t.va", vir, 0);
    try sema.Sema.elaborate(&zcu, .{ .roots = .first });
    zcu.vpi = true;
    var an = (try sema.Sema.analyze(&zcu)) orelse return error.TestUnexpectedResult;
    defer an.deinit(a);
    try std.testing.expectEqual(@as(usize, 1), an.device.contributions.len);
    try std.testing.expectEqual(@as(usize, 2), an.device.shares.len);
    const live = try Air.Liveness.analyze(a, an.air);
    const inv = try Air.Setup.dataInvariance(a, an.air, &zcu.intern_pool, &Air.call_facts.table.values);
    const in: codegen.Input = .{ .air = &an.air, .ip = &zcu.intern_pool, .device = &an.device, .liveness = &live, .setup = &inv };
    var r = try codegen.generate(a, .zig, in, .{ .vpi_contribs = true });
    defer r.deinit(a);
    const text = r.ok.text;
    try std.testing.expect(std.mem.find(u8, text, "pub const vpi_share_row = [_]u32{ 0, 0, };") != null);
    try std.testing.expect(std.mem.find(u8, text, "pub fn vpiContribs(") != null);
    // r1's share: resistive (its reactive one seeded with the row's, 0 so
    // far); c1's: reactive, nothing resistive.
    try std.testing.expect(std.mem.find(u8, text, "        .{ m.pr0.val(), m.px0.val() },\n") != null);
    try std.testing.expect(std.mem.find(u8, text, "        .{ 0.0, m.px1.val() },\n") != null);
    try std.testing.expect(std.mem.find(u8, text, "        .{ m.r0.val(), m.x0.val() },\n") != null);
    // Without the option the device names none of it.
    var plain = try codegen.generate(a, .zig, in, .{});
    defer plain.deinit(a);
    try std.testing.expect(std.mem.find(u8, plain.ok.text, "vpi") == null);
}
