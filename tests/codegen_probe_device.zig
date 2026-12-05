//! Codegen probe of emitted code (research/plan/switch.md P16, F9): the
//! strict `eval` of `tests/bench/diode.va` as `vera-next --emit-zig` writes
//! it, over `contract.RefFamily(f64, …)`, as x86_64_v3 ReleaseFast assembly,
//! judged by `tools/asm_probe.py` (`zig build test-probe`). The source makes
//! one §4.3 `exp` call; every family helper (`add`, `mul`, `div`, the lanes)
//! must fold into the caller, so the body holds at most one `call`. The bound
//! comes from the source, not from what the assembly shows today.
//! `probe_addc_eval` is `tests/bench/addc.va`'s `eval`: a constant added to
//! a lane-carrying value is `addC`, which adds no zero lane (CP5). One
//! unknown, `(x·x + 1.0)·x`: the lane of `x·x` (`x + x`), the value add
//! `+ 1.0`, the product rule's sum, and the contribution's accumulation from
//! +0 are four. The fifth, `d + 0.0` for the constant's lane, `.strict`
//! keeps (`d` may be −0) when `add` writes it: the old emitter's assembly
//! had it, so the bound is that assembly less the add CP5 removes. The
//! accumulation's lane add folds in both.
//! `probe_card_eval` is `tests/bench/card.va`'s `eval`: the source makes two
//! `exp` calls, one over the card alone, which `setup` computes (CP4), so
//! `eval` makes one.
//! `probe_diode_fast_eval` is the versioned `tests/bench/diode.va`'s `eval`
//! over the OSDI host's family (default math): the box compares each
//! unknown's two bounds, four, and tests the bit `setup` left for the
//! card's four guards (CP6), which are not compared again (eight more).
//! Branches do not show it: LLVM folds the `&` chain either way.
//!
//! No LRM clause: this checks VerA's own emitter.

const std = @import("std");
const contract = @import("contract");
const D = @import("device");
const A = @import("device_addc");
const C = @import("device_card");
const V = @import("device_fast");

// expect: probe_diode_eval calls<=1
// expect: probe_addc_eval fadd<=4
// expect: probe_card_eval calls<=1
// expect: probe_diode_fast_eval fcmp<=4

const n = contract.nU(D);
const S = contract.RefFamily(f64, &std.simd.iota(u32, n), .{ .math = @import("std_kernels").math });

/// The residual rows and their dense Jacobian of `D.eval` at `x`.
export fn probe_diode_eval(x: *const [n]f64, m: *const anyopaque, inst: *anyopaque, sim: *const contract.SimState, out: *[n + n * n]f64) void {
    const r = D.eval(S, x, @as(*const D.Model, @ptrCast(@alignCast(m))), @as(*D.Instance, @ptrCast(@alignCast(inst))), sim.*);
    inline for (0..n) |i| {
        out[i] = r[i].val();
        out[n + i * n ..][0..n].* = contract.denseRow(n, r[i]);
    }
}

const na = contract.nU(A);
const SA = contract.RefFamily(f64, &std.simd.iota(u32, na), .{ .math = @import("std_kernels").math });

/// `probe_diode_eval` for `tests/bench/addc.va`.
export fn probe_addc_eval(x: *const [na]f64, m: *const anyopaque, inst: *anyopaque, sim: *const contract.SimState, out: *[na + na * na]f64) void {
    const r = A.eval(SA, x, @as(*const A.Model, @ptrCast(@alignCast(m))), @as(*A.Instance, @ptrCast(@alignCast(inst))), sim.*);
    inline for (0..na) |i| {
        out[i] = r[i].val();
        out[na + i * na ..][0..na].* = contract.denseRow(na, r[i]);
    }
}

const nc = contract.nU(C);
const SC = contract.RefFamily(f64, &std.simd.iota(u32, nc), .{ .math = @import("std_kernels").math });

/// `probe_diode_eval` for `tests/bench/card.va`.
export fn probe_card_eval(x: *const [nc]f64, m: *const anyopaque, inst: *anyopaque, sim: *const contract.SimState, out: *[nc + nc * nc]f64) void {
    const r = C.eval(SC, x, @as(*const C.Model, @ptrCast(@alignCast(m))), @as(*C.Instance, @ptrCast(@alignCast(inst))), sim.*);
    inline for (0..nc) |i| {
        out[i] = r[i].val();
        out[nc + i * nc ..][0..nc].* = contract.denseRow(nc, r[i]);
    }
}

const nv = contract.nU(V);
const SV = contract.RefFamily(f64, &std.simd.iota(u32, nv), .{});

/// `probe_diode_eval` for the versioned `tests/bench/diode.va`.
export fn probe_diode_fast_eval(x: *const [nv]f64, m: *const anyopaque, inst: *anyopaque, sim: *const contract.SimState, out: *[nv + nv * nv]f64) void {
    const r = V.eval(SV, x, @as(*const V.Model, @ptrCast(@alignCast(m))), @as(*V.Instance, @ptrCast(@alignCast(inst))), sim.*);
    inline for (0..nv) |i| {
        out[i] = r[i].val();
        out[nv + i * nv ..][0..nv].* = contract.denseRow(nv, r[i]);
    }
}
