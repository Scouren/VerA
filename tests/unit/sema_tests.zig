//! Elaboration's spec examples: small sources in, their instance tree (one
//! `path module` line per instance, depth first) or their codes out. Each
//! expected tree is written by hand from the clause it cites; the oracle
//! for the corpus is `old-final:tests/differential/elab.zig`.
//!
//! Contents: tests only.

const std = @import("std");
const vams = @import("vams");
const Zcu = @import("sema").Zcu;
const Sema = @import("sema").Sema;
const locate = @import("sema").locate;
const Diag = vams.Diag;

/// What one elaboration gave: the tree as text and the codes, in order.
const Out = struct {
    arena: std.heap.ArenaAllocator,
    tree: []const u8,
    codes: []const Diag.Code,
    /// Each `codes[k]`'s `Zcu.Failure.name`, the rule's quoted text (`""`
    /// when a failure names no rule).
    names: []const []const u8,
    /// Each `codes[k]`'s `Zcu.Failure.message`, rendered.
    messages: []const []const u8,
    /// Distinct instance keys: the analyses the design needs.
    keys: usize,

    fn deinit(o: *Out) void {
        o.arena.deinit();
    }
};

// ---- private ----

fn elab(src: [:0]const u8, config: Sema.Config) !Out {
    return elabUnder(src, config, &.{}, 0);
}

fn elabUnder(src: [:0]const u8, config: Sema.Config, defaults: []const vams.Preprocessor.events.DefaultDiscipline, builtins: u32) !Out {
    const gpa = std.testing.allocator;
    var out: Out = .{ .arena = .init(gpa), .tree = "", .codes = &.{}, .names = &.{}, .messages = &.{}, .keys = 0 };
    errdefer out.arena.deinit();
    const arena = out.arena.allocator();
    var ast = try vams.Ast.parse(gpa, src, .{});
    defer ast.deinit(gpa);
    if (ast.errors.len != 0) std.debug.print("parse error {t} at token {d}\n", .{ ast.errors[0].tag, ast.errors[0].token });
    try std.testing.expectEqual(@as(usize, 0), ast.errors.len);
    var vir = try vams.AstGen.generate(gpa, &ast, .{ .directives = .{ .disciplines = defaults } });
    defer vir.deinit(gpa);
    var zcu: Zcu = try .init(gpa);
    defer zcu.deinit();
    _ = try zcu.addFile("test.va", vir, builtins);
    try Sema.elaborate(&zcu, config);
    var text: std.Io.Writer.Allocating = .init(arena);
    for (0..zcu.instances.len) |k| {
        const i: Zcu.Instance.Index = @fromBackingInt(@intCast(k));
        const d = zcu.instances.items(.module)[k];
        try text.writer.print("{f} {s}", .{ zcu.fmtPath(i), zcu.fileVir(d.file).string(zcu.declRow(d).name) });
        const ps = zcu.instances.items(.paramset)[k];
        if (!std.meta.eql(ps, Zcu.Decl.none)) try text.writer.print(" (paramset row {d})", .{@backingInt(ps.index)});
        try text.writer.writeByte('\n');
    }
    out.tree = text.written();
    out.codes = try arena.dupe(Diag.Code, zcu.failed.items(.code));
    const names = try arena.alloc([]const u8, zcu.failed.len);
    for (names, zcu.failed.items(.name)) |*n, s| n.* = try arena.dupe(u8, zcu.intern_pool.stringToSlice(s));
    out.names = names;
    const messages = try arena.alloc([]const u8, zcu.failed.len);
    for (messages, zcu.failed.items(.message)) |*m, s| m.* = try arena.dupe(u8, zcu.intern_pool.stringToSlice(s));
    out.messages = messages;
    out.keys = zcu.instance_map.count();
    return out;
}

/// `expectCodes` with `default_discipline <discipline>` in force from the
/// first byte (§10.2).
fn expectCodesUnder(src: [:0]const u8, default: []const u8, want: []const Diag.Code) !void {
    var o = try elabUnder(src, .{}, &.{.{ .at = 0, .qualifier = null, .discipline = default }}, 0);
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, want, o.codes);
}

/// `elab` with the file's first module shipped (Annex E), as the prelude's
/// Table E.1 primitives are.
fn elabBuiltins(src: [:0]const u8) !Out {
    return elabUnder(src, .{}, &.{}, 1);
}

fn expectTree(src: [:0]const u8, config: Sema.Config, want: []const u8) !void {
    var o = try elab(src, config);
    defer o.deinit();
    try std.testing.expectEqualStrings(want, o.tree);
    try std.testing.expectEqualSlices(Diag.Code, &.{}, o.codes);
}

fn expectCodes(src: [:0]const u8, config: Sema.Config, want: []const Diag.Code) !void {
    var o = try elab(src, config);
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, want, o.codes);
}

/// The tree of `src` elaborated under a library map: `libs[k]` the library
/// of declaration row `k` (null: `work`), `order` the search order.
fn treeUnderMap(src: [:0]const u8, libs: []const ?[]const u8, order: []const []const u8) ![]u8 {
    const gpa = std.testing.allocator;
    var ast = try vams.Ast.parse(gpa, src, .{});
    defer ast.deinit(gpa);
    try std.testing.expectEqual(@as(usize, 0), ast.errors.len);
    var vir = try vams.AstGen.generate(gpa, &ast, .{});
    defer vir.deinit(gpa);
    var zcu: Zcu = try .init(gpa);
    defer zcu.deinit();
    const file = try zcu.addFile("test.v", vir, 0);
    for (libs, 0..) |lib, k| if (lib) |l| {
        try zcu.decl_lib.put(gpa, .{ .file = file, .index = @fromBackingInt(@intCast(k)) }, try zcu.intern_pool.getString(gpa, l));
    };
    var interned: [4]@import("intern_pool").String = undefined;
    for (order, 0..) |l, k| interned[k] = try zcu.intern_pool.getString(gpa, l);
    zcu.lib_order = interned[0..order.len];
    try Sema.elaborate(&zcu, .{});
    try std.testing.expectEqualSlices(Diag.Code, &.{}, zcu.failed.items(.code));
    var text: std.Io.Writer.Allocating = .init(gpa);
    errdefer text.deinit();
    for (0..zcu.instances.len) |k| {
        const d = zcu.instances.items(.module)[k];
        try text.writer.print("{f} {s}.{s}\n", .{ zcu.fmtPath(@fromBackingInt(@intCast(k))), zcu.libraryOf(d), zcu.fileVir(d.file).string(zcu.declRow(d).name) });
    }
    return text.toOwnedSlice();
}

test "§6.2.2 the root is the module nothing instantiates, whatever the source order; children depth first" {
    try expectTree(
        \\module kid(a); inout a; endmodule
        \\module mid(a); inout a; kid k1(a); kid k2(a); endmodule
        \\module top(p); inout p; mid m1(p); kid k(p); endmodule
    , .{},
        \\top top
        \\top.m1 mid
        \\top.m1.k1 kid
        \\top.m1.k2 kid
        \\top.k kid
        \\
    );
}

test "IEEE 1364-2005 §12.1.1 every uninstantiated module is a root; a device takes the first" {
    const src =
        \\module a; endmodule
        \\module b; a u(); endmodule
        \\module c; endmodule
    ;
    try expectTree(src, .{}, "b b\nb.u a\nc c\n");
    try expectTree(src, .{ .roots = .first }, "b b\nb.u a\n");
}

test "§6.2.2 an instance array is one instance per element, lowest index first" {
    try expectTree(
        \\module kid; endmodule
        \\module top; parameter n = 2; kid u[n:1](); kid v[0:0](); endmodule
    , .{}, "top top\ntop.u[1] kid\ntop.u[2] kid\ntop.v[0] kid\n");
}

test "§6.6 generate schemes unroll with genvars as constants; IEEE 1364-2005 §12.4.3 names the scopes" {
    try expectTree(
        \\module kid; parameter k = 0; endmodule
        \\module top;
        \\  parameter n = 3;
        \\  genvar i;
        \\  for (i = 0; i < n; i = i + 1) begin : blk
        \\    kid u();
        \\  end
        \\  if (n > 2) kid hi(); else kid lo();
        \\  case (n) 1: kid one(); 3: begin : three kid t(); end default: kid other(); endcase
        \\endmodule
    , .{},
        \\top top
        \\top.blk[0].u kid
        \\top.blk[1].u kid
        \\top.blk[2].u kid
        \\top.genblk2.hi kid
        \\top.three.t kid
        \\
    );
}

test "§6.3 overrides fold into the instance key: equal tuples are one analysis" {
    var o = try elab(
        \\module kid; parameter real g = 1.0; parameter integer n = 2; endmodule
        \\module top; kid #(.g(2.0)) a(); kid #(2.0, 2) b(); kid c(); kid #(.n(2.5)) d(); endmodule
    , .{});
    defer o.deinit();
    try std.testing.expectEqual(@as(usize, 0), o.codes.len);
    try std.testing.expectEqualStrings("top top\ntop.a kid\ntop.b kid\ntop.c kid\ntop.d kid\n", o.tree);
    // `top`; `a` and `b` (g 2.0, n 2); `c` (the defaults); `d` (2.5 rounds
    // to the integer 3, §4.2.1.1).
    try std.testing.expectEqual(@as(usize, 4), o.keys);
}

test "§6.3.1 a defparam reaches down the tree and from the root; the last in the source wins (IEEE 1364-2005 §12.2.1)" {
    try expectTree(
        \\module leaf; parameter w = 1; genvar i; for (i = 0; i < w; i = i + 1) begin : g kid k(); end endmodule
        \\module kid; endmodule
        \\module mid; leaf l(); defparam l.w = 2; endmodule
        \\module top; mid m(); defparam top.m.l.w = 3; endmodule
    , .{},
        \\top top
        \\top.m mid
        \\top.m.l leaf
        \\top.m.l.g[0].k kid
        \\top.m.l.g[1].k kid
        \\top.m.l.g[2].k kid
        \\
    );
}

test "§6.3 an override naming no parameter is E0907; one given twice is E0908; an unknown module is E0904" {
    try expectCodes(
        \\module kid; parameter a = 1; localparam b = 2; endmodule
        \\module top; kid #(.zz(1)) u1(); kid #(.b(1)) u2(); kid #(1, 2) u3(); kid #(.a(1), .a(2)) u4(); nosuch u5(); endmodule
    , .{}, &.{ .E0907, .E0907, .E0907, .E0908, .E0904 });
}

test "§6.3.1 a defparam below an instance that names no module is no second error" {
    // Provenance: P7 harvest, tests/unit/parser_tests.zig:104, where the old
    // side reported E0904 alone. Oracle: the old elaborator; the defparam
    // names a parameter inside `child`, which E0904 already refuses.
    try expectCodes(
        \\module top; child #(.a(1)) u[1:0] (); defparam u[0].a = 3; endmodule
    , .{}, &.{ .E0904, .E0904 });
}

test "§6.2.2 a recursion that repeats a key is E0905; one a generate scheme ends elaborates" {
    try expectCodes(
        \\module a; b u(); endmodule
        \\module b; a v(); endmodule
        \\module top; a x(); endmodule
    , .{}, &.{.E0905});
    try expectTree(
        \\module r; parameter n = 2; if (n > 0) r #(n - 1) u(); endmodule
        \\module top; r t(); endmodule
    , .{}, "top top\ntop.t r\ntop.t.genblk1.u r\ntop.t.genblk1.u.genblk1.u r\n");
}

test "§6.4.2 a paramset is selected by its ranges and tie-breaks to the fewest un-overridden parameters" {
    var o = try elab(
        \\module dev; parameter real l = 1; parameter real w = 1; endmodule
        \\paramset nch dev; parameter real l = 1 from [0:10); parameter real w = 1; .l = l; .w = w; endparamset
        \\paramset nch dev; parameter real l = 10 from [10:inf); .l = l; endparamset
        \\paramset nch dev; parameter real l = 1 from [0:inf); parameter real w = 1 from [0:inf); parameter real ad = 0; .l = l; .w = w; endparamset
        \\module top; nch #(.l(20)) long(); nch #(.l(2), .w(3)) short(); endmodule
    , .{});
    defer o.deinit();
    // `long`: rows 2 and 3 admit l = 20; row 2 leaves none un-overridden,
    // row 3 two. `short`: rows 1 and 3 admit; row 1 leaves none.
    try std.testing.expectEqualStrings("top top\ntop.long dev (paramset row 2)\ntop.short dev (paramset row 1)\n", o.tree);
    try std.testing.expectEqual(@as(usize, 0), o.codes.len);
}

test "§6.4.2 no admitting paramset is E0911" {
    try expectCodes(
        \\module dev; parameter real l = 1; endmodule
        \\paramset nch dev; parameter real l = 1 from [0:10); .l = l; endparamset
        \\module top; nch #(.l(20)) u(); endmodule
    , .{}, &.{.E0911});
}

test "§6.5.5 a connection list is all ordered or all named, no longer than the ports, each port once (E0906)" {
    try expectCodes(
        \\module kid(a, b); inout a, b; endmodule
        \\module top(p, n); inout p, n;
        \\  kid u1(p, n, n); kid u2(p, .b(n)); kid u3(.a(p), n); kid u4(.zz(p)); kid u5(.a(p), .a(n));
        \\  kid ok1(p, n); kid ok2(.b(n), .a(p)); kid ok3(p);
        \\endmodule
    , .{}, &.{ .E0906, .E0906, .E0906, .E0906, .E0906 });
}

test "§9.18 Table 9-29 composes the hierarchical system parameters; one outside its domain is E0890" {
    try expectTree(
        \\module leaf; endmodule
        \\module kid; if ($mfactor > 5 && $angle == 30) leaf big(); endmodule
        \\module mid; kid #(.$mfactor(3), .$angle(10)) k(); endmodule
        \\module top; mid #(.$mfactor(2), .$angle(380 - 360)) m(); endmodule
    , .{}, "top top\ntop.m mid\ntop.m.k kid\ntop.m.k.genblk1.big leaf\n");
    try expectCodes(
        \\module kid; endmodule
        \\module top; kid #(.$angle(360)) a(); kid #(.$mfactor(0)) b(); kid #(.$hflip(2)) c(); kid #(.$vflip(-1)) d(); endmodule
    , .{}, &.{ .E0890, .E0890, .E0890 });
}

test "§6.3.3/§9.18 a hierarchical system parameter given twice in one override list is E0908, as an ordinary one is" {
    // Provenance: P7 harvest, old-final:src/elab/override.zig:309 (the old elaborator's
    // E0908 case), where the old side refused and the new one accepted.
    // Oracle: the old elaborator, and this file's §6.3 E0908 row for `.a`.
    try expectCodes(
        \\module kid; endmodule
        \\module top; kid #(.$mfactor(2.0), .$mfactor(3.0)) u(); kid #(.$angle(0.0), .$hflip(-1.0), .$mfactor(0.5)) v(); endmodule
    , .{}, &.{.E0908});
}

test "A.2.1.3 a net names a declared discipline (E0371); a module defined again is W1152" {
    try expectCodes(
        \\discipline ca; domain continuous; enddiscipline
        \\module top(p); inout p; ca p; kid c1; nowhere n; endmodule
        \\module kid(a); inout a; ca a; endmodule
        \\module kid(a); inout a; ca a; endmodule
    , .{}, &.{ .W1152, .E0371, .E0371 });
}

test "§3.4.2 a paramset range's first bound is below its second (E0347)" {
    try expectCodes(
        \\module dev; parameter real l = 1; endmodule
        \\paramset p dev; parameter real l = 1 from [10:2); .l = l; endparamset
        \\paramset p dev; parameter real l = 1 from [2:10); .l = l; endparamset
        \\module top; endmodule
    , .{}, &.{.E0347});
}

test "§7.7 a connect statement names a connect module (E0915) and one discrete, one continuous discipline (E0923); Table 7-2 (E0982)" {
    try expectCodes(
        \\discipline el; potential V; enddiscipline
        \\nature V; access = V; endnature
        \\discipline dg; domain discrete; enddiscipline
        \\connectmodule cm(a, d); input a; output d; el a; dg d; endmodule
        \\connectmodule bad(a, d); input a; input d; el a; dg d; endmodule
        \\module plain(a); input a; endmodule
        \\connectrules r; connect cm; connect plain; connect nowhere; connect cm el, el; connect bad; connect el, dg resolveto nothing; endconnectrules
        \\module top; endmodule
    , .{}, &.{ .E0915, .E0915, .E0923, .E0982, .E0916 });
}

test "§7.8.4 a mixed port gets a connect module in its upper connection's module: merged by default, one per port when split (§7.8.5 names)" {
    const src =
        \\nature V; access = V; endnature
        \\discipline ca; potential V; enddiscipline
        \\discipline dd; domain discrete; enddiscipline
        \\module top; ca a; din u1(a); din u2(a); endmodule
        \\connectmodule a2d(el, cm); input el; output cm; ca el; dd cm; endmodule
        \\module din(d); input d; dd d; endmodule
        \\connectrules r; connect a2d{s}; endconnectrules
    ;
    var buf: [1024]u8 = undefined;
    try expectTree(try std.mem.printSentinel(&buf, src, .{""}, 0), .{}, "top top\ntop.u1 din\ntop.u2 din\ntop.a__a2d__dd a2d\n");
    try expectTree(try std.mem.printSentinel(&buf, src, .{" split"}, 0), .{}, "top top\ntop.u1 din\ntop.u2 din\ntop.a__u1__d a2d\ntop.a__u2__d a2d\n");
}

test "§7.8.4 a mixed port no statement bridges is E0927; one two statements match is E0922" {
    try expectCodes(
        \\nature V; access = V; endnature
        \\discipline ca; potential V; enddiscipline
        \\discipline dd; domain discrete; enddiscipline
        \\module top; ca a; din u1(a); endmodule
        \\module din(d); output d; dd d; endmodule
        \\connectmodule a2d(el, cm); input el; output cm; ca el; dd cm; endmodule
        \\connectrules r; connect a2d; endconnectrules
    , .{}, &.{.E0927});
    try expectCodes(
        \\nature V; access = V; endnature
        \\discipline ca; potential V; enddiscipline
        \\discipline dd; domain discrete; enddiscipline
        \\module top; ca a; din u1(a); endmodule
        \\module din(d); input d; dd d; endmodule
        \\connectmodule a2d(el, cm); input el; output cm; ca el; dd cm; endmodule
        \\connectmodule b2d(el, cm); input el; output cm; ca el; dd cm; endmodule
        \\connectrules r; connect a2d; connect b2d; endconnectrules
    , .{}, &.{.E0922});
}

test "§2.7 a string given to a ranged parameter is its characters' integer" {
    try expectTree(
        \\module kid; endmodule
        \\module top; parameter [15:0] s = "hi"; if (s == 16'h6869) kid k(); endmodule
    , .{}, "top top\ntop.genblk1.k kid\n");
}

test "IEEE 1364-2005 §12.8.1 a defparam of the module's own parameter is in force before the generate scheme reads it" {
    try expectTree(
        \\module kid; endmodule
        \\module top; parameter n = 1; if (n == 2) kid k(); defparam n = 2; endmodule
    , .{}, "top top\ntop.genblk1.k kid\n");
}

test "§7.8.5.1 a gate terminal on a continuous vector net gets no bridge (E0929)" {
    try expectCodesUnder(
        \\nature V; access = V; endnature
        \\discipline el; potential V; enddiscipline
        \\discipline dd; domain discrete; enddiscipline
        \\connectmodule a2d(e, c); input e; output c; el e; dd c; endmodule
        \\module top; el [1:0] a; wire [1:0] y; reg [1:0] b; and g[1:0] (y, a, b); endmodule
        \\connectrules r; connect a2d split; endconnectrules
    , "dd", &.{.E0929});
}

test "§7.8.5.1 a UDP's terminal on a continuous net gets no connect module yet (E0929, UDPBR)" {
    // VAMS-2023 §7.8.5.1 "In the cases of ... instances of UDPs, port names
    // are well defined": the terminal takes a connect module (`b__i__a`),
    // which VerA does not insert (queue card UDPCM). The old driver runs
    // the UDP on an x input (a wrong value); the new one refused uncoded
    // ("a name declared by `net` that has no slot") in digital lowering.
    try expectCodesUnder(
        \\nature V; access = V; endnature
        \\discipline el; potential V; enddiscipline
        \\discipline dd; domain discrete; enddiscipline
        \\connectmodule a2d(e, c); input e; output c; el e; dd c; endmodule
        \\primitive inv(y, a); output y; input a; table 0 : 1; 1 : 0; endtable endprimitive
        \\module top; el b; wire y; inv i(y, b); endmodule
        \\connectrules r; connect a2d split; endconnectrules
    , "dd", &.{ .W0252, .E0929 });
}

test "§7.4.4 a net's second discipline declaration in one scope is E0902; §3.11 a branch or access joining incompatible disciplines is E0355; §3.7 a port joining a wreal to a wand is E0919" {
    const prelude =
        \\nature V; units = "V"; access = V; endnature
        \\nature R; units = "rad"; access = R; endnature
        \\discipline ea; potential V; enddiscipline
        \\discipline eb; potential V; enddiscipline
        \\discipline rot; potential R; enddiscipline
        \\
    ;
    try expectCodes(prelude ++ "module top(p); inout p; ea p; eb p; endmodule", .{}, &.{.E0902});
    try expectCodes(prelude ++ "module top(p); inout p; ea p; endmodule", .{}, &.{});
    try expectCodes(prelude ++ "module top; ea a; rot b; branch (a, b) br; endmodule", .{}, &.{.E0355});
    try expectCodes(prelude ++ "module top; ea a; eb b; branch (a, b) br; endmodule", .{}, &.{});
    // §3.7 a wreal joins only a wire, tri or wreal (E0919).
    const kid = "module kid(o); output o; wreal o; endmodule\n";
    try expectCodes(kid ++ "module top; wand n; kid u(.o(n)); endmodule", .{}, &.{.E0919});
    try expectCodes(kid ++ "module top; wire n; kid u(n); endmodule", .{}, &.{});
    // IEEE 1364-2005 §12.3.10 Table 12-1: a wand port on a wor net warns
    // (W1160), whole or through a select; a wire port does not.
    const wand = "module m(y); output y; wand y; endmodule\n";
    try expectCodes(wand ++ "module top; wor w; m u(w); endmodule", .{ .ieee1364 = true }, &.{.W1160});
    try expectCodes(wand ++ "module top; wor [1:0] w; m u(w[0]); endmodule", .{ .ieee1364 = true }, &.{.W1160});
    try expectCodes("module m(y); output y; endmodule module top; wor w; m u(w); endmodule", .{ .ieee1364 = true }, &.{});
}

test "IEEE 1364-2005 §12.2.1 a one-name defparam naming nothing is E0901, one reaching out of its array element E1100; §12.8.2 one that resolves differently once the hierarchy is complete E1100" {
    const v: Sema.Config = .{ .ieee1364 = true };
    try expectCodes("module t; parameter foo = 1; endmodule module top; t u(); defparam foo = 3; endmodule", v, &.{.E0901});
    try expectCodes("module leaf; parameter p = 1; endmodule module blk; leaf x(); defparam u[1].x.p = 5; endmodule module top; blk u[0:1](); endmodule", v, &.{ .E1100, .E1100 });
    try expectCodes(
        \\module m; m1 n(); endmodule
        \\module m1; parameter p = 2; defparam m.n.p = 1;
        \\  generate if (p == 1) begin : m m2 n(); end endgenerate
        \\endmodule
        \\module m2; parameter p = 3; endmodule
    , v, &.{.E1100});
    // The neighbour: an upward name that resolves the same either way.
    try expectCodes("module m; m1 n(); endmodule module m1; parameter p = 2; defparam m.n.p = 1; endmodule", v, &.{});
}

test "IEEE 1364-2005 §12.2.1 a defparam reaching out of its array element or generate block instance is E1100, however the path is spelled (absolute, relative, generate): named at the element or block it may not leave" {
    const v: Sema.Config = .{ .ieee1364 = true };
    // Absolute: `top.u[1].x.p` from `u[0]` leaves its own element; the
    // report names `u[0]`, not the target `u[1]`.
    {
        var o = try elab("module leaf; parameter p = 99; endmodule module blk; leaf x(); defparam top.u[1].x.p = 5; endmodule module top; blk u[0:1](); endmodule", v);
        defer o.deinit();
        try std.testing.expectEqualSlices(Diag.Code, &.{.E1100}, o.codes);
        try std.testing.expectEqualStrings("u[0]", o.names[0]);
    }
    // Generate: `somename[1]` from inside `somename[0]` leaves its own
    // block instance (IEEE 1364-2005 §12.2.1's own example).
    {
        var o = try elab("module flop; parameter xyz = 0; endmodule module top; genvar i; generate for (i = 0; i < 2; i = i + 1) begin : somename flop f(); defparam somename[1 - i].f.xyz = i; end endgenerate endmodule", v);
        defer o.deinit();
        try std.testing.expectEqualSlices(Diag.Code, &.{ .E1100, .E1100 }, o.codes);
        try std.testing.expectEqualStrings("somename[0]", o.names[0]);
        try std.testing.expectEqualStrings("somename[1]", o.names[1]);
    }
    // Relative: a same-named sibling array element that `upwardAnchor`
    // cannot resolve (no `Zcu.instances` row is named `u` alone) is judged
    // by name, from every element (`u[0]`'s report included).
    {
        var o = try elab("module leaf; parameter p = 1; endmodule module blk; leaf x(); defparam u[1].x.p = 5; endmodule module top; blk u[0:1](); endmodule", v);
        defer o.deinit();
        try std.testing.expectEqualSlices(Diag.Code, &.{ .E1100, .E1100 }, o.codes);
        try std.testing.expectEqualStrings("u[0]", o.names[0]);
        try std.testing.expectEqualStrings("u[1]", o.names[1]);
    }
    // The legal neighbours: a defparam targeting its own element or block
    // instance, however the path is spelled, stays inside it.
    try expectCodes("module leaf; parameter p = 99; endmodule module blk; leaf x(); defparam top.u[1].x.p = 5; endmodule module top; blk u[1:1](); endmodule", v, &.{});
    try expectCodes("module leaf; parameter p = 99; endmodule module top; genvar i; generate for (i = 0; i < 2; i = i + 1) begin : g leaf l(); defparam l.p = i; end endgenerate endmodule", v, &.{});
}

test "§6.3.1 a defparam of a `$` name that is no §9.18 system parameter claims nothing: E0907 names its path in the design" {
    // Oracle: the old driver on ch06_hierarchy/unknown_geometry_system_
    // parameter_rejected.va (the old differential gate): no module declares a `$` name, so
    // no instance claims `child.$temperature` and it "names no parameter of
    // the elaborated design".
    var o = try elab("module child; endmodule module top; child c(); defparam c.$temperature = 300; endmodule", .{});
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{.E0907}, o.codes);
    try std.testing.expectEqualStrings("`c.$temperature` names no parameter of the elaborated design", o.messages[0]);
}

test "IEEE 1364-2005 §12.8.1 a self-targeting defparam whose value reads its own target back through another parameter's declared default (`y` -> `x` -> `y`, named) is E0907" {
    // `w.x = y` (upward, self-targeting: the instance is named `w`) and
    // `y`'s own declared default reads `x` back.
    var o = try elab("module leaf; parameter x = 0; parameter y = x; defparam w.x = y; endmodule module top; leaf w(); endmodule", .{});
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{.E0907}, o.codes);
    try std.testing.expect(std.mem.indexOf(u8, o.messages[0], "`w.y` → `w.x` → `w.y`") != null);
    // The legal neighbour: `y`'s default does not read `x` back, so no cycle.
    try expectCodes("module leaf; parameter x = 0; parameter y = 1; defparam w.x = y; endmodule module top; leaf w(); endmodule", .{}, &.{});
}

test "IEEE 1364-2005 §12.8.1 a cycle that exists only through a defparam's own given value (not through any declared default) is read by every defparam that reaches it, self-targeting or not" {
    // Neither `x`'s nor `y`'s declared default reads the other: the cycle
    // exists only once `w.x`'s own given value (`y`) and `w.y`'s own given
    // value (`x`) stand for their defaults (`w.own`, `cycleOf`'s `pending`).
    // Both defparams are self-targeting here (the instance is named `w`).
    var o = try elab("module leaf; parameter real x = 1.0; parameter real y = 2.0; defparam w.x = y; defparam w.y = x; endmodule module top; leaf w(); endmodule", .{});
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{ .E0907, .E0907 }, o.codes);
    try std.testing.expect(std.mem.indexOf(u8, o.messages[0], "→") != null);
    try std.testing.expect(std.mem.indexOf(u8, o.messages[1], "→") != null);
    // The legal neighbour: given values that do not read each other back.
    try expectCodes("module leaf; parameter real x = 1.0; parameter real y = 2.0; defparam w.x = 3.0; defparam w.y = 4.0; endmodule module top; leaf w(); endmodule", .{}, &.{});
}

test "IEEE 1364-2005 §12.8.1's own example: a defparam to a sibling's already-elaborated parameter reads the same cycle as a self-targeting one, and both report it (VAMS §6.3.1 inherits defparam)" {
    // `cyc.u.g = y` is not self-targeting (`u`, not `w`); `u` is elaborated
    // before `w` (source order), so its target exists already and the
    // value is read now. `y`'s declared default reads `x`, and `w.x`'s own
    // given value is `y`: `u.g`'s read of `y` closes the same cycle `w.x`'s
    // own check does, so both are reported (the real corpus fixture,
    // `defparam_upward_value_cycle_rejected.va`, `//! reject-only the cycle`).
    var o = try elab("module leaf; parameter real g = 0.0; endmodule module writer; parameter real x = 1.0; parameter real y = x; defparam cyc.u.g = y; defparam w.x = y; endmodule module cyc; leaf u(); writer w(); endmodule", .{});
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{ .E0907, .E0907 }, o.codes);
    try std.testing.expect(std.mem.indexOf(u8, o.messages[0], "u.g") != null);
    try std.testing.expect(std.mem.indexOf(u8, o.messages[1], "w.x") != null);
}

test "§6.4.1 a paramset statement reaches out of module only to a localparam (E0907)" {
    const src = "module base; parameter real k = 0; endmodule\nmodule lib; parameter real tox = 3; localparam real lox = 4; endmodule\n";
    try expectCodes(src ++ "paramset ps base; parameter real w = 1; .k = lib.tox * w; endparamset\nmodule top; ps u(); endmodule", .{}, &.{.E0907});
    try expectCodes(src ++ "paramset ps base; parameter real w = 1; .k = lib.lox * w; endparamset\nmodule top; ps u(); endmodule", .{}, &.{});
}

test "Annex F.2.1 step 3 an out-of-context declaration overrides a net's discipline: twice for one segment is E0902, an incompatible override E0375" {
    const prelude =
        \\nature V; units = "V"; access = V; endnature
        \\nature R; units = "rad"; access = R; endnature
        \\discipline ea; potential V; enddiscipline
        \\discipline eb; potential V; enddiscipline
        \\discipline rot; potential R; enddiscipline
        \\module leaf(p); inout p; ea p; endmodule
        \\
    ;
    try expectCodes(prelude ++ "module top; leaf u(n); eb u.p; endmodule", .{}, &.{});
    try expectCodes(prelude ++ "module top; leaf u(n); eb u.p; ea u.p; endmodule", .{}, &.{.E0902});
    try expectCodes(prelude ++ "module top; leaf u(n); rot u.p; endmodule", .{}, &.{.E0375});
    try expectCodes(prelude ++ "module top; leaf u(n); rot $root.top.u.p; endmodule", .{}, &.{.E0375});
    // §3.11.1 Domainless Discipline Rule: no nature, no domain, compatible
    // with all. Provenance: P7 harvest, old-final:src/elab/elaborate.zig:599 (the old
    // elaborator's Annex F.2 case, which accepted it).
    try expectCodes(prelude ++ "discipline dl; enddiscipline\nmodule top; leaf u(n); dl u.p; endmodule", .{}, &.{});
}

test "§3.9 a digital gate's terminal on a continuous net with no default_discipline in force is E0960" {
    // Provenance: P7 harvest, old-final:src/elab/insert.zig:439 (the old elaborator's
    // §7.8.5.1 case without its `default_discipline), and the fixture
    // ch03_data_types/digital_primitive_on_mixed_net_rejected.va. Oracle:
    // §3.9 "If not specified, an error will result during discipline
    // resolution": one report per mixed terminal, none for a wire.
    try expectCodes(
        \\discipline ca; domain continuous; enddiscipline
        \\module top; ca a, b; wire y; and g1(y, a, b); buf g2(a, y); endmodule
    , .{}, &.{ .E0960, .E0960, .E0960 });
}

test "§3.6.2.4 an undeclared net digital behavioral code drives is discrete, so its analog port gets a bridge" {
    try expectTree(
        \\nature V; access = V; endnature
        \\discipline el; potential V; enddiscipline
        \\discipline dd; domain discrete; enddiscipline
        \\connectmodule d2a(c, e); input c; output e; dd c; el e; endmodule
        \\module load(p); input p; el p; endmodule
        \\module top; reg s; assign w = s; load l(w); endmodule
        \\connectrules r; connect d2a; endconnectrules
    , .{}, "top top\ntop.l load\ntop.w__d2a__el d2a\n");
}

test "§3.4.4 an array parameter's override is of its exact size, and a resize brings an array of the new size (E0921)" {
    const target =
        \\module t; parameter integer n = 2; parameter real c[0:n-1] = '{1.0, 2.0}; endmodule
        \\
    ;
    try expectCodes(target ++ "module top; t #(.c('{4.0, 5.0})) a(); t #(.n(3), .c('{1.0, 2.0, 3.0})) b(); endmodule", .{}, &.{});
    try expectCodes(target ++ "module top; t #(.c('{4.0, 5.0, 6.0})) a(); t #(.c('{4.0})) b(); t #(.n(3)) c(); endmodule", .{}, &.{ .E0921, .E0921, .E0921 });
}

test "Annex E.3.2.1 port_discipline on a shipped primitive names a continuous discipline (E0358); two incompatible segments of one domain are E0355" {
    const prelude =
        \\nature V; units = "V"; access = V; endnature
        \\nature R; units = "rad"; access = R; endnature
        \\discipline electrical; potential V; enddiscipline
        \\discipline rot; potential R; enddiscipline
        \\discipline dd; domain discrete; enddiscipline
        \\module resistor(p, n); inout p, n; electrical p, n; endmodule
        \\
    ;
    var o = try elabBuiltins(prelude ++
        \\module top; (* port_discipline = "rot" *) resistor a(x, y); (* port_discipline = "dd" *) resistor b(x, y);
        \\  (* port_discipline = 3 *) resistor c(x, y); (* port_discipline = "nowhere" *) resistor d(x, y); endmodule
    );
    defer o.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{ .E0358, .E0358, .E0358 }, o.codes);
    try expectCodes(
        \\nature V; units = "V"; access = V; endnature
        \\nature R; units = "rad"; access = R; endnature
        \\discipline el; potential V; enddiscipline
        \\discipline rot; potential R; enddiscipline
        \\module a(x); inout x; el x; endmodule
        \\module b(x); inout x; rot x; endmodule
        \\module top; a u(q); b v(q); endmodule
    , .{}, &.{.E0355});
}

test "§2.6.2 a scale factor in a UDP's delay is E0247 (each UDP instance's W0252 beside it); IEEE 1364-2005 §12.8.1 a defparam of its own parameter that reads it is E0907" {
    try expectCodes(
        \\primitive buf1(q, a); output q; input a; table 0 : 0; 1 : 1; endtable endprimitive
        \\module top; wire q; buf1 #(0 ? 2u : 0.25) g(q, 1'b0); buf1 #(1) h(q, 1'b0); endmodule
    , .{}, &.{ .E0247, .W0252, .W0252 });
    try expectCodes(
        \\module w; parameter real x = 1.0; parameter real y = x; defparam w.x = y; endmodule
        \\module top; w w(); endmodule
    , .{}, &.{.E0907});
}

test "§2.6.2 the IEEE 1364 route runs a UDP's instance (no W0252: it computes something there)" {
    try expectCodes(
        \\primitive buf1(q, a); output q; input a; table 0 : 0; 1 : 1; endtable endprimitive
        \\module top; wire q; buf1 #(0 ? 2u : 0.25) g(q, 1'b0); endmodule
    , .{ .ieee1364 = true }, &.{.E0247});
}

test "§2.6.2 E0247 on a UDP delay: one caret (the literal's first byte) on the IEEE 1364 route, the whole literal otherwise" {
    const gpa = std.testing.allocator;
    const src =
        \\primitive buf1(q, a); output q; input a; table 0 : 0; 1 : 1; endtable endprimitive
        \\module top; wire q; buf1 #(0 ? 2u : 0.25) g(q, 1'b0); endmodule
    ;
    for ([_]bool{ true, false }) |ieee1364| {
        var ast = try vams.Ast.parse(gpa, src, .{});
        defer ast.deinit(gpa);
        var vir = try vams.AstGen.generate(gpa, &ast, .{});
        defer vir.deinit(gpa);
        var zcu: Zcu = try .init(gpa);
        defer zcu.deinit();
        _ = try zcu.addFile("test.va", vir, 0);
        try Sema.elaborate(&zcu, .{ .ieee1364 = ieee1364 });
        const row = std.mem.findScalar(Diag.Code, zcu.failed.items(.code), .E0247).?;
        const span = locate.part(&ast, &vir, zcu.failed.items(.src)[row], zcu.failed.items(.part)[row]).?.bytes(&ast);
        try std.testing.expectEqual(@as(u32, @intCast(std.mem.indexOf(u8, src, "2u").?)), span.start);
        try std.testing.expectEqual(span.start + @as(u32, if (ieee1364) 0 else 2), span.end);
    }
}

test "§2.7.1 an escaped instance name is one path segment" {
    try expectTree(
        \\module kid; endmodule
        \\module top; kid \a.b (); kid plain(); endmodule
    , .{}, "top top\ntop.\\a.b  kid\ntop.plain kid\n");
}

test "IEEE 1364-2005 §13.5.1 under a library map a cell binds from the search order's first library; §13.3.1.5 a config's default liblist first, inherited" {
    const gpa = std.testing.allocator;
    const cells =
        \\module a_kid; endmodule
        \\module b_kid; endmodule
        \\module leaf; a_kid k(); endmodule
        \\module leaf; b_kid k(); endmodule
        \\module top; leaf u(); endmodule
        \\
    ;
    const libs: []const ?[]const u8 = &.{ null, null, "libA", "libB", null, null };
    // The search order's libA, not the last `leaf` written (libB's).
    const by_order = try treeUnderMap(cells, libs, &.{ "libA", "libB", "work" });
    defer gpa.free(by_order);
    try std.testing.expectEqualStrings("top work.top\ntop.u libA.leaf\ntop.u.k work.a_kid\n", by_order);
    const by_config = try treeUnderMap(cells ++ "config cfg; design work.top; default liblist libB work; endconfig\n", libs, &.{ "libA", "libB", "work" });
    defer gpa.free(by_config);
    try std.testing.expectEqualStrings("top work.top\ntop.u libB.leaf\ntop.u.k work.b_kid\n", by_config);
}

test "IEEE 1364-2005 §13.3.1.1 a config's design statement naming no module is E0904, in the old engine's words (G7, dlower T4); a config is no cell" {
    // No library map: `Sema.zig`'s `configRoots` binds `design` cells by
    // plain name. `missing` is declared nowhere; `cfg` is a config, which
    // `Zcu.modules` never holds (`namespace` populates it from
    // module/macromodule/connectmodule/primitive decls only), so a design
    // statement naming a config names no cell either.
    var missing = try elab(
        "module top; initial $display(\"top\"); endmodule\nconfig cfg; design work.missing; endconfig\n",
        .{ .ieee1364 = true },
    );
    defer missing.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{.E0904}, missing.codes);
    try std.testing.expectEqualStrings("undeclared module in instantiation: library `work` holds no cell `missing`", missing.messages[0]);

    var names_config = try elab(
        "module top; initial $display(\"top\"); endmodule\nconfig cfg; design work.cfg; endconfig\n",
        .{ .ieee1364 = true },
    );
    defer names_config.deinit();
    try std.testing.expectEqualSlices(Diag.Code, &.{.E0904}, names_config.codes);
    try std.testing.expectEqualStrings("undeclared module in instantiation: library `work` holds no cell `cfg`", names_config.messages[0]);
}

test "IEEE 1364-2005 §13.2.3 under a library map, a config's design cell no library holds is E0904, in the old engine's words (G7, dlower T4)" {
    // `top` is mapped to `rtlLib`; `cfg`'s design statement asks for it from
    // `gateLib`, which holds no cell `top` (§13.2.3's per-source-file
    // mapping means a library map does not search; `library.zig:roots`).
    const gpa = std.testing.allocator;
    const src = "module top; endmodule\nconfig cfg; design gateLib.top; endconfig\n";
    var ast = try vams.Ast.parse(gpa, src, .{});
    defer ast.deinit(gpa);
    try std.testing.expectEqual(@as(usize, 0), ast.errors.len);
    var vir = try vams.AstGen.generate(gpa, &ast, .{});
    defer vir.deinit(gpa);
    var zcu: Zcu = try .init(gpa);
    defer zcu.deinit();
    const file = try zcu.addFile("test.v", vir, 0);
    try zcu.decl_lib.put(gpa, .{ .file = file, .index = @fromBackingInt(0) }, try zcu.intern_pool.getString(gpa, "rtlLib"));
    try zcu.decl_lib.put(gpa, .{ .file = file, .index = @fromBackingInt(1) }, try zcu.intern_pool.getString(gpa, "rtlLib"));
    var order: [1]@import("intern_pool").String = .{try zcu.intern_pool.getString(gpa, "rtlLib")};
    zcu.lib_order = &order;
    try Sema.elaborate(&zcu, .{});
    try std.testing.expectEqualSlices(Diag.Code, &.{.E0904}, zcu.failed.items(.code));
    try std.testing.expectEqualStrings("undeclared module in instantiation: library `gateLib` holds no cell `top`", zcu.intern_pool.stringToSlice(zcu.failed.items(.message)[0]));
}

test "Annex F.2.2 step 5 pushes a continuous parent's discipline down an undeclared port" {
    // Hand-derived from F.2.2 step 5 (§7.4.4.2 Figure 7-4, "Continuous
    // down"); the old binary places the bridges the same way on this source.
    const head =
        \\nature V; access = V; endnature
        \\discipline el; potential V; enddiscipline
        \\discipline dd; domain discrete; enddiscipline
        \\connectmodule d2a(c, e); input c; output e; dd c; el e; endmodule
        \\module dleaf(o); output o; dd o; endmodule
        \\module aleaf(o); output o; el o; endmodule
        \\
    ;
    const tail =
        \\module top; dblk d(n); aleaf a(n); endmodule
        \\connectrules r; connect d2a; endconnectrules
        \\
    ;
    const plain = head ++ "module dblk(o); output o; dleaf b1(o); endmodule\n" ++ tail;
    const basic = "top top\ntop.d dblk\ntop.d.b1 dleaf\ntop.a aleaf\ntop.n__d2a__dd d2a\n";
    try expectTree(plain, .{}, basic);
    try expectTree(plain, .{ .discipline_resolution = .detail }, "top top\ntop.d dblk\ntop.d.b1 dleaf\ntop.d.o__d2a__dd d2a\ntop.a aleaf\n");
    // Kept: a port the child declares, and one its digital behavioural code uses.
    try expectTree(head ++ "module dblk(o); output o; dd o; dleaf b1(o); endmodule\n" ++ tail, .{ .discipline_resolution = .detail }, basic);
    try expectTree(head ++ "module dblk(o); output o; reg r; initial r = o; dleaf b1(o); endmodule\n" ++ tail, .{ .discipline_resolution = .detail }, basic);
}
