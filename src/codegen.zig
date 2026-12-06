//! The `codegen` module (Zig's `src/codegen.zig`): one analysed device
//! (`Air`, its `Air.Device` tables, the float verdict) in, one device's
//! source out as a `link.Output`, through the backend the caller names.
//! It reads nothing else: no AST, no elaboration (docs/rewrite/codegen.md).
//! `generate` writes the `zig` backend (`codegen/zig.zig`); the other
//! `Backend` tags have their own entry points.
//!
//! ```zig
//! const roots = try codegen.floatRoots(arena, &a.air, &a.device);
//! var f = try Air.Float.analyze(gpa, a.air, ip, .{ .params = params, .roots = roots }, &wip);
//! var r = try codegen.generate(gpa, .zig, .{ .air = &a.air, .ip = ip, .device = &a.device, .verdict = &f.verdict }, .{});
//! defer r.deinit(gpa);
//! switch (r) { .ok => |out| ... link.File.flush(..., out, ...), .fail => |why| ... }
//! ```
//!
//! Cites: VAMS-2023 §5.6 and §5.6.1.3 (a contribution is a float unit).
//!
//! Contents:
//! - `pub const zig`: the Zig backend; `pub const exe`: the analog testbench backend; `pub const digital`: the `.v` backends; `pub const rtlil`: the RTLIL backend; `pub const verilog`: the `--emit-verilog` backend; `pub const vpi`: the VPI object model; `pub const examples`: hand-built devices (test support)
//! - `pub const Backend = enum { zig, exe, verilog, rtlil, digital_device, digital_exe }`
//! - `pub const Input = struct`, `pub const Options = struct`, `pub const Display = enum { record, drop, emit }`, `pub const Facts = struct`
//! - `pub const Result = union(enum) { ok: link.Output, fail: Failure }`, `Result.deinit`, `pub const Failure` (`Failure.Also`)
//! - `pub fn generate(gpa: Allocator, backend: Backend, in: Input, options: Options) Allocator.Error!Result`
//! - `pub fn floatRoots(arena: Allocator, air: *const Air, device: *const Air.Device) Allocator.Error![]Air.Float.Root`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const Air = @import("air");
const InternPool = @import("intern_pool");
const link = @import("link");
const Diag = @import("vams").Diag;
/// The Zig backend.
pub const zig = @import("codegen/zig.zig");
/// Hand-built devices for shapes Sema does not lower yet (test support).
pub const examples = @import("codegen/examples.zig");
/// The analog testbench backend (`--run`, `--emit-exe`).
pub const exe = @import("codegen/exe.zig");
/// The `--emit-rtlil` backend: its refusals and its text.
pub const rtlil = @import("codegen/rtlil.zig");
/// The `.v` backends over `std_sim.Program` (`--emit-exe` today).
pub const digital = @import("codegen/digital.zig");
/// The `--emit-verilog` backend: a behavioural IEEE 1364 module of a device.
pub const verilog = @import("codegen/verilog.zig");
/// A lowered design's VPI object model (`vpi_table`), for `src/vpi_host.zig`.
pub const vpi = @import("codegen/vpi.zig");

/// Every backend: `zig` is the only one `generate` dispatches; the others
/// write through their own entry points (`exe`, `verilog`, `rtlil`,
/// `digital`), and this tag names them for the spine and its refusals.
pub const Backend = enum { zig, exe, verilog, rtlil, digital_device, digital_exe };

/// One analysed device. Borrowed for the call.
pub const Input = struct {
    air: *const Air,
    ip: *const InternPool,
    device: *const Air.Device,
    /// `Air.Float`'s verdict over `floatRoots`' roots, in their order; null
    /// writes every unit strict.
    verdict: ?*const Air.Float.Verdict = null,
};

/// What the caller decides beyond the input.
pub const Options = struct {
    /// Every unit strict, whatever the verdict: the oracle's bit-identity
    /// mode (docs/rewrite/codegen.md, oracle step 3).
    strict: bool = false,
    /// §9.4 what becomes of the display tasks.
    display: Display = .record,
    /// `--jac-f32`: the device declares that its derivative half may be f32.
    jac_f32: bool = false,
    /// `--jac-f32-host`: and that a host should take it on its CPU path too.
    jac_f32_host: bool = false,
    /// Filled on `.ok`: what the caller's host must know of the device.
    facts: ?*Facts = null,
    /// Clause 12: the device publishes its contribution rows and each
    /// instance's share of a shared one (`zig/vpi.zig`), for the VPI host.
    vpi_contribs: bool = false,
};

/// What `generate` learnt of a device that a host format must carry.
pub const Facts = struct {
    /// §4.6.4.6 two noise rows share one generator (correlated noise).
    shared_noise: bool = false,
    /// §12.32.3 the user system task calls whose output arguments the
    /// device reads afterwards, in source order (W0852 at each, as the old
    /// device warned of the calls it kept). Allocated with `generate`'s
    /// `gpa`; the caller frees it.
    live_tasks: []Air.Inst.Index = &.{},
};

/// §9.4's modes: the device's `say` records the prints, nothing does, or
/// the device performs them itself (`display`).
pub const Display = enum { record, drop, emit };

/// A device's text, or why the backend cannot write it yet. Both payloads
/// are the `gpa`'s passed to `generate`; free with `deinit`.
pub const Result = union(enum) {
    ok: link.Output,
    fail: Failure,

    /// Frees the payload.
    pub fn deinit(r: *Result, gpa: Allocator) void {
        switch (r.*) {
            .ok => |o| gpa.free(o.text),
            .fail => |f| {
                gpa.free(f.msg);
                for (f.also) |a| gpa.free(a.msg);
                gpa.free(f.also);
            },
        }
        r.* = undefined;
    }
};

/// Why the backend refused: its words, and, for a refusal the catalogue
/// names, the code and the instruction it is about (`Analysis.srcs`
/// locates it).
pub const Failure = struct {
    msg: []u8,
    code: ?Diag.Code = null,
    inst: ?Air.Inst.Index = null,
    /// Further refusals of the same `code`, each at its own instruction, in
    /// source order (§4.5.12: every `zi_*` call with a bad period, E0540).
    also: []Also = &.{},

    pub const Also = struct { inst: Air.Inst.Index, msg: []u8 };
};

/// Writes `in`'s device with `backend`.
pub fn generate(gpa: Allocator, backend: Backend, in: Input, options: Options) Allocator.Error!Result {
    assert(in.air.instructions.len != 0);
    if (in.verdict) |v| assert(v.modes.len == in.device.contributions.len);
    return switch (backend) {
        .zig => zig.generate(gpa, in, options),
        .exe, .verilog, .rtlil, .digital_device, .digital_exe => unreachable, // their own entry points, not `generate`
    };
}

/// The float units `generate` reads a verdict for: one per §5.6.1.3
/// contribution, its slice every `assign` to its resistive and reactive
/// sums and to its charge sites' slots. Allocated in `arena`; the caller
/// (`air_passes.run`) names and locates each row's `Root` in place.
pub fn floatRoots(arena: Allocator, air: *const Air, device: *const Air.Device) Allocator.Error![]Air.Float.Root {
    const n = device.contributions.len;
    const of = try arena.alloc(u32, air.instructions.len);
    @memset(of, std.math.maxInt(u32));
    for (device.contributions.items(.resist), device.contributions.items(.react), 0..) |r, q, k| {
        of[@backingInt(r)] = @intCast(k);
        of[@backingInt(q)] = @intCast(k);
    }
    for (device.charge_sites.items(.slot), device.charge_sites.items(.contrib)) |s, c| of[@backingInt(s)] = @backingInt(c);
    const refs = try arena.alloc(std.ArrayList(Air.Inst.Ref), n);
    @memset(refs, .empty);
    for (air.instructions.items(.tag), air.instructions.items(.data), 0..) |tag, data, i| {
        if (tag != .assign) continue;
        const k = of[@backingInt(data.bin_op.lhs.toIndex().?)];
        if (k == std.math.maxInt(u32)) continue;
        try refs[k].append(arena, .fromIndex(@fromBackingInt(@intCast(i))));
    }
    const roots = try arena.alloc(Air.Float.Root, n);
    for (roots, refs) |*r, l| r.* = .{ .refs = l.items };
    assert(roots.len == n);
    return roots;
}

test {
    _ = zig;
    _ = exe;
    _ = digital;
    _ = verilog;
    _ = vpi;
    _ = @import("codegen/test.zig");
}
