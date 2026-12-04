//! Codegen probe of emitted code (research/plan/switch.md P16, F9): the
//! strict `eval` of `tests/bench/diode.va` as `vera-next --emit-zig` writes
//! it, over `contract.RefFamily(f64, …)`, as x86_64_v3 ReleaseFast assembly,
//! judged by `tools/asm_probe.py` (`zig build test-probe`). The source makes
//! one §4.3 `exp` call; every family helper (`add`, `mul`, `div`, the lanes)
//! must fold into the caller, so the body holds at most one `call`. The bound
//! comes from the source, not from what the assembly shows today.
//!
//! No LRM clause: this checks VerA's own emitter.

const std = @import("std");
const contract = @import("contract");
const D = @import("device");

// expect: probe_diode_eval calls<=1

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
