//! §4.5.7 absdelay's small-signal phase, held to a reference computed
//! another way: `acDyn`'s (a, in) slot at 375 MHz, where ωτ = 3π/4. Row `a`
//! is 2·V(in) + absdelay(V(in), 1n), so the slot is e^(−jωτ) and its real
//! part cos(ωτ). old-final:tests/differential/comp.rulings cited this test for absdelay_ac_phase.va:
//! the fixture's own rows cannot tell the two sides apart (their tolerance
//! is wider than the 3 ulp between them).
//! device tests/verilog-a/ch04_expressions/absdelay_ac_phase.va

const std = @import("std");
const D = @import("device");

const n_u = @typeInfo(D.U).@"enum".field_names.len;
const in = @backingInt(D.U.in);
const a = @backingInt(D.U.a);

test "§4.5.7 at 375 MHz acDyn's (a, in) is cos(3π/4) at fl(3π/4), correctly rounded" {
    // The bench's ω, `2.0 * std.math.pi * r.f_hz` with `f_hz` an f64 (2π
    // rounds to f64 first), times τ = 1e-9 is fl(3π/4) = 0x1.2d97c7f3321d2p+1:
    // the argument the reference below was computed at.
    var f_hz: f64 = 375e6;
    _ = &f_hz;
    const w = 2.0 * std.math.pi * f_hz;
    try std.testing.expectEqual(@as(f64, 0x1.2d97c7f3321d2p+1), w * 1e-9);
    // Oracle: cos(0x1.2d97c7f3321d2p+1), its exact binary value summed as a
    // Taylor series in Python's `decimal` at 80 digits, cross-checked by
    // `bc -l` `c(x)` at scale 80: -0.70710678118654745945414014444285...,
    // which rounds to -0x1.6a09e667f3bccp-1 (2.3e-18 away; half an ulp is
    // 5.6e-17), 0.56 ulp from the clause's cos(3π/4). The old device printed
    // -0x1.6a09e667f3bcfp-1, the correctly rounded cos of the next f64 up
    // (its ω rounds once, its phase then lands one ulp past fl(3π/4)):
    // 2.44 ulp from cos(3π/4).
    const model: D.Model = .{};
    var inst: D.Instance = .{};
    var x: [n_u]f64 = @splat(0.0);
    x[in] = 0.75;
    var out: [D.ac_dyn_slots.len]std.math.Complex(f64) = undefined;
    D.acDyn(f64, &model, &inst, &x, .{ .kind = .ac }, w, &out);
    const k = for (D.ac_dyn_slots, 0..) |s, k| {
        if (s == a * n_u + in) break k;
    } else return error.TestExpectedSlot;
    try std.testing.expectEqual(@as(f64, -0x1.6a09e667f3bccp-1), out[k].re);
}
