//! §4.6.4 `noisePsd`'s numbers on the new backend's device, against values
//! worked by hand. Oracle: §4.6.4.6, the factor of `c * white_noise(...)`
//! in a contribution is `c`, exactly, whatever deterministic addend shares
//! the sum (`(V/r + c) - V/r` is not `c` at V/r = 2e-3); a PSD argument is
//! its expression's value with every noise call at 0 (`y = V(p, n)/r`).
//! Device: tests/host/noise_psd.va, the new backend's only (build/rewrite.zig
//! `codegenHosts`). Not a `//! device` line: the old driver's device loses
//! a factor reached through a variable (it gives `a` coeff 1), and is
//! frozen.

const std = @import("std");
const contract = @import("contract");
const D = @import("device");

const n_u = @typeInfo(D.U).@"enum".field_names.len;
const S = contract.RefFamily(f64, &@as([n_u]u8, @splat(contract.no_lane)), .{});

// ---- private ----

/// The PSD term of the generator named `name` at V(p) = `vp`, V(q) = `vq`.
fn term(name: []const u8, vp: f64, vq: f64) !contract.PsdTerm {
    var model: D.Model = .{};
    if (@hasDecl(D, "derive")) D.derive(S, &model);
    if (@hasDecl(D, "setup")) D.setup(S, &model);
    const inst: D.Instance = .{};
    var x: [n_u]f64 = @splat(0.0);
    x[@backingInt(D.U.p)] = vp;
    x[@backingInt(D.U.q)] = vq;
    const psd = D.noisePsd(S, x, &model, &inst, .{ .kind = .noise });
    for (D.noise_gens, psd) |g, t| if (std.mem.eql(u8, g.name, name)) return t;
    return error.NoGenerator;
}

test "§4.6.4.6 a factor beside an addend is the factor, bit for bit" {
    for ([_]f64{ 2.0, 3.0, 0.7 }) |v| {
        const a = try term("a", v, v);
        try std.testing.expectEqual(@as(f64, 2.0), a.coeff);
        try std.testing.expectEqual(@as(f64, 1e-18), a.white);
        try std.testing.expectEqual(@as(f64, 0), a.flicker);
        const c = try term("c", v, v);
        try std.testing.expectEqual(@as(f64, 5.0), c.coeff);
        try std.testing.expectEqual(@as(f64, 4e-18), c.white);
    }
}

test "§4.6.4 a PSD argument is its value at the point, the noise terms at 0" {
    for ([_]f64{ 2.0, 3.0, 0.7 }) |v| {
        const b = try term("b", v, 0);
        try std.testing.expectEqual(@as(f64, 3.0), b.coeff);
        try std.testing.expectEqual(v / 1000.0, b.white);
        try std.testing.expectEqual(@as(f64, 0), b.flicker);
    }
}
