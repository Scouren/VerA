//! A host whose family has no `Fast` trait (ESPice's today): the device
//! runs every unit on the family itself (`lib/std/contract/family.zig`, the
//! optional trait). Oracle: the same device under `RefFamily`, whose `Fast`
//! a proven unit may take. With `con`, `probe`, `sel`, `Of` re-exported and
//! nothing else, the device must build, and each row's value and Jacobian
//! must equal the strict family's bit for bit (measured: they do, on the
//! old and the new backend's device).
//! device tests/bench/diode.va

const std = @import("std");
const contract = @import("contract");
const D = @import("device");
const n_u = @typeInfo(D.U).@"enum".field_names.len;
const S = contract.RefFamily(f64, &std.simd.iota(u8, n_u), .{});

/// `S` without `Fast` and `fromFast`.
const NoFast = struct {
    pub const collapse_applied = S.collapse_applied;
    pub const V = S.V;
    pub const con = S.con;
    pub const probe = S.probe;
    pub const sel = S.sel;
    pub const Of = S.Of;
};

// ---- private ----

fn rows(comptime F: type, x: *const [n_u]f64) [n_u][n_u + 1]f64 {
    var model: D.Model = .{};
    if (@hasDecl(D, "derive")) D.derive(F, &model);
    if (@hasDecl(D, "setup")) D.setup(F, &model);
    var inst: D.Instance = .{};
    const r = D.eval(F, x, &model, &inst, .{});
    var out: [n_u][n_u + 1]f64 = undefined;
    inline for (0..n_u) |k| out[k] = .{r[k].v} ++ contract.denseRow(n_u, r[k]);
    return out;
}

test "a family without Fast evaluates the device: every row and derivative is the strict family's" {
    comptime std.debug.assert(!@hasDecl(NoFast, "Fast"));
    var x: [n_u]f64 = @splat(0.0);
    x[@backingInt(D.U.a)] = 0.7;
    x[@backingInt(D.U.x)] = 0.6;
    const want = rows(S, &x);
    const got = rows(NoFast, &x);
    for (want, got) |w, g| for (w, g) |a, b| try std.testing.expectEqual(a, b);
}
