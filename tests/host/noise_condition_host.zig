//! §4.6.4, §4.6.3, §5.8 A source under a condition is heard where its
//! statement runs and nowhere else, wherever its density was worked out.
//! Oracle: the module read by hand, a coefficient for every source at every
//! card and bias, 0 where its `<+` does not run; the densities are 3·level.
//! device tests/host/noise_condition.va

const std = @import("std");
const contract = @import("contract");
const D = @import("device");

const n_u = contract.nU(D);
const S0 = contract.RefFamily(f64, &@as([n_u]u8, @splat(contract.no_lane)), .{});

// ---- private ----

/// One card and one bias.
const Point = struct { sel: i32 = 0, mode: i32 = 0, volts: f64 = 0.0 };

/// What the host is handed at `at`.
const Heard = struct {
    psd: [D.noise_gens.len]contract.PsdTerm,
    ac: [D.ac_gens.len]contract.AcPhasor,

    fn init(at: Point) Heard {
        var m: D.Model = .{ .sel = at.sel, .mode = at.mode };
        if (@hasDecl(D, "derive")) D.derive(S0, &m);
        if (@hasDecl(D, "setup")) D.setup(S0, &m);
        var inst: D.Instance = .{};
        if (@hasDecl(D, "setupInstance")) D.setupInstance(&m, &inst);
        var x: [n_u]f64 = @splat(0.0);
        x[@backingInt(D.U.p)] = at.volts;
        return .{
            .psd = D.noisePsd(S0, x, &m, &inst, .{ .kind = .noise }),
            .ac = D.acStim(S0, x, &m, &inst, .{ .kind = .ac }),
        };
    }

    /// The row of the source `name`, the `nth` of those that carry it.
    fn row(name: []const u8, nth: usize) usize {
        var left = nth;
        for (D.noise_gens, 0..) |g, k| {
            if (!std.mem.eql(u8, g.name, name)) continue;
            if (left == 0) return k;
            left -= 1;
        }
        unreachable; // every name asked for is in the module
    }

    fn expect(h: Heard, name: []const u8, nth: usize, want: f64) !void {
        const k = row(name, nth);
        errdefer std.debug.print("`{s}`, row {d}: {any}\n", .{ name, nth, h.psd[k] });
        try std.testing.expectApproxEqAbs(want, h.psd[k].coeff, 1e-15);
        // A source that is heard has its density; the table has its own.
        const density = h.psd[k].white + h.psd[k].flicker;
        if (want != 0 and D.noise_gens[k].table == null) try std.testing.expectApproxEqRel(6e-18, density, 1e-14);
    }
};

const Row = struct { at: Point, want: f64, nth: usize = 0 };

fn expectAll(name: []const u8, rows: []const Row) !void {
    for (rows) |r| {
        errdefer std.debug.print("sel={d} mode={d} V(p)={d}\n", .{ r.at.sel, r.at.mode, r.at.volts });
        try Heard.init(r.at).expect(name, r.nth, r.want);
    }
}

test "one arm or the other" {
    try expectAll("then", &.{ .{ .at = .{}, .want = 0 }, .{ .at = .{ .sel = 1 }, .want = 1 } });
    try expectAll("else", &.{ .{ .at = .{}, .want = 1 }, .{ .at = .{ .sel = 1 }, .want = 0 } });
}

test "alone under a false condition" {
    try expectAll("alone", &.{ .{ .at = .{}, .want = 0 }, .{ .at = .{ .sel = 2 }, .want = 1 } });
}

test "a condition on the bias" {
    try expectAll("bias", &.{ .{ .at = .{}, .want = 0 }, .{ .at = .{ .volts = 1 }, .want = 1 } });
}

test "one generator on two branches, with signs" {
    // Row 0 is (a), row 1 the pair b, c: `I(c,b) <+ -3n` is `I(b,c) <+ 3n`.
    try expectAll("shared", &.{
        .{ .at = .{}, .want = 0 },           .{ .at = .{}, .want = 0, .nth = 1 },
        .{ .at = .{ .sel = 1 }, .want = 2 }, .{ .at = .{ .sel = 1 }, .want = 3, .nth = 1 },
        .{ .at = .{ .sel = 2 }, .want = 0 }, .{ .at = .{ .sel = 2 }, .want = 5, .nth = 1 },
    });
    const gens = D.noise_gens;
    try std.testing.expectEqual(gens[Heard.row("shared", 0)].source, gens[Heard.row("shared", 1)].source);
}

test "a case inside an if" {
    try expectAll("case one", &.{ .{ .at = .{ .mode = 1 }, .want = 0 }, .{ .at = .{ .sel = 1 }, .want = 0 }, .{ .at = .{ .sel = 1, .mode = 1 }, .want = 1 } });
    try expectAll("case two", &.{
        .{ .at = .{ .mode = 3, .volts = 1 }, .want = 0 },
        .{ .at = .{ .sel = 1, .mode = 3 }, .want = 0 },
        .{ .at = .{ .sel = 1, .mode = 3, .volts = 1 }, .want = 1 },
        .{ .at = .{ .sel = 1, .mode = 1, .volts = 1 }, .want = 0 },
    });
    try expectAll("case other", &.{ .{ .at = .{}, .want = 0 }, .{ .at = .{ .sel = 1 }, .want = 1 }, .{ .at = .{ .sel = 1, .mode = 2 }, .want = 0 } });
}

test "a table" {
    try expectAll("table", &.{ .{ .at = .{}, .want = 0 }, .{ .at = .{ .sel = 2 }, .want = 1 } });
}

test "one generator in both arms on one branch is one arm's factor, never their sum" {
    try expectAll("both", &.{ .{ .at = .{}, .want = 4 }, .{ .at = .{ .sel = 1 }, .want = 1 } });
}

test "a shape without a factor is 1 where it runs and 0 where not" {
    try expectAll("shared", &.{ .{ .at = .{}, .want = 0, .nth = 2 }, .{ .at = .{ .sel = 1 }, .want = 1, .nth = 2 } });
}

test "a genvar loop's copies each keep their own condition" {
    try expectAll("loop", &.{ .{ .at = .{}, .want = 1 }, .{ .at = .{ .mode = 1 }, .want = 2 }, .{ .at = .{ .mode = 2 }, .want = 0 } });
}

test "§5.6.1.3 a discarded flow takes its noise with it" {
    try expectAll("discarded", &.{ .{ .at = .{}, .want = 1 }, .{ .at = .{ .sel = 2 }, .want = 0 } });
}

test "a variable that was given another value carries no source" {
    try expectAll("overwritten", &.{.{ .at = .{}, .want = 0 }});
}

test "a factor of minus zero is a literal Zig takes" {
    try expectAll("minus zero", &.{.{ .at = .{}, .want = 0 }});
}

test "§5.4.2.2 the noise of a branch whose flow another reads is on both" {
    // Row 0 is the pair b, c, which the module met first; row 1 the branch itself.
    try expectAll("read back", &.{
        .{ .at = .{}, .want = 0 },            .{ .at = .{}, .want = 1, .nth = 1 },
        .{ .at = .{ .sel = 1 }, .want = -4 }, .{ .at = .{ .sel = 1 }, .want = 1, .nth = 1 },
    });
    const gens = D.noise_gens;
    try std.testing.expectEqual(gens[Heard.row("read back", 0)].source, gens[Heard.row("read back", 1)].source);
}

test "§4.6.3 a stimulus" {
    const rows = [_]struct { at: Point, a: f64, b: f64 }{
        .{ .at = .{}, .a = 0, .b = 0 },
        .{ .at = .{ .sel = 1 }, .a = 4, .b = 0 },
        .{ .at = .{ .volts = 1 }, .a = 0, .b = 8 },
    };
    for (rows) |r| {
        const h = Heard.init(r.at);
        try std.testing.expectApproxEqAbs(r.a, h.ac[0].mag, 1e-15);
        try std.testing.expectApproxEqAbs(r.b, h.ac[1].mag, 1e-15);
        for (h.ac) |s| if (s.mag != 0) try std.testing.expectEqual(0.5, s.phase);
    }
}
