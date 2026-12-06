//! Codegen probes: one `export fn` per loop the device kernels must keep
//! branchless, so a later edit that
//! undoes one shows in the assembly. `zig build test` (and `test-probe`)
//! builds this file for x86_64_v3, ReleaseFast, with `-femit-asm`, and
//! `tools/asm_probe.py` holds each function to its `expect:` line below:
//! `vector>=N` counts packed (`ymm`) instructions (the per-element loop each
//! one replaced has none), `branches==0` conditional jumps. By hand:
//!
//!   zig build-obj -OReleaseFast -target x86_64-linux -mcpu=x86_64_v3 -fstrip -femit-asm=k.s -fno-emit-bin \
//!     --dep std_kernels -Mroot=tests/codegen_probe.zig --dep contract --dep gompute_math -Mstd_kernels=lib/std/kernels.zig \
//!     --dep gompute_math -Mcontract=lib/std/contract.zig -Mgompute_math=<gompute>/src/math.zig
//!   python3 tools/asm_probe.py tests/codegen_probe.zig k.s
//!
//! No LRM clause: these check VerA's own code.

const limit = @import("std_kernels").limit;

// ---- private ----

// Deleted with the old pipeline they guarded (research/plan/switch.md P16):
// `fill_f64`, `fill_dual` (old-final:src/codegen/device's array fill; the new backend
// writes no fill, docs/ARCHITECTURE.md decision 10's written-element mask); `meet_plain`,
// `anyx_plain`, `cond_plain`, `not_vector`, `orx_vector` (old-final:lib/sim/rt and
// src/codegen/digital plane loops; lib/std/sim has no `@Vector` loop, its
// speed claim is F10's benchmark); `ident_end`, `find_stop` (old-final:lib/frontend
// scans; lib/std/vams has none, its speed claim is F6's `measure`).

// ---------------------------------------------------------------------------
// lib/std/kernels/
// ---------------------------------------------------------------------------

// `limit.zig`'s §4.5.15 ladders. Each public name is a branchy
// transparent test and a never-inline call to its `*Clamp` ladder, which
// `sel`'s asm barrier keeps free of conditional jumps (a dead arm's `@log`
// is evaluated, not jumped over). An `if` or a bare `select` in a ladder
// comes back as `ja`/`jbe` here. The values are held to ngspice's
// `devsup.c` control flow, bit for bit, by the oracles in `tests/unit.zig`.
//
// expect: limit.zPnjlimClamp branches==0
// expect: limit.zFetlimClamp branches==0
// expect: limit.zLimvdsClamp branches==0

/// `DEVpnjlim`: emits `zPnjlimClamp` out of line.
export fn pnjlim(vnew: f64, vold: f64, vt: f64, vcrit: f64) f64 {
    return limit.zPnjlim(vnew, vold, vt, vcrit);
}

/// `DEVfetlim`: emits `zFetlimClamp` out of line.
export fn fetlim(vnew: f64, vold: f64, vto: f64) f64 {
    return limit.zFetlim(vnew, vold, vto);
}

/// `DEVlimvds`: emits `zLimvdsClamp` out of line.
export fn limvds(vnew: f64, vold: f64) f64 {
    return limit.zLimvds(vnew, vold);
}
