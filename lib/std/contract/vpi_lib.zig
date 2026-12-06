//! The Clause 12 analog host library's C interface: one exported symbol,
//! `vera_vpi_lib`, of type `VpiLib` (a device and the fixed solver behind
//! it, stepped by a VPI host that owns the time walk, since §12.31.3 lets an
//! application force or reject a solution time). `std_sim.bench.vpi.lib`
//! is the one implementation; `vpi_rt.Binding` the one caller.
//! Cites: VAMS-2023 §5.4.1, §5.6, §5.10.3.3, §12.7-§12.10, §12.22, §12.31.3, §12.32.
//!
//! Contents:
//! - `pub const HostCall`, `pub const HostOut`, `pub const VpiLib`

/// The C function the library forwards `contract.SystfHost.call` to:
/// `(ctx, inst, k, args, n, partials)`. `ctx` is the one `VpiLib.systf`
/// handed over; `inst` the host's instance of the device (a key only).
pub const HostCall = *const fn (?*anyopaque, usize, usize, [*]const f64, usize, [*]f64) callconv(.c) f64;

/// The C function the library forwards `contract.SystfHost.out` to:
/// `(ctx, inst, k, j, args, n, partials)`.
pub const HostOut = *const fn (?*anyopaque, usize, usize, usize, [*]const f64, usize, [*]f64) callconv(.c) f64;

/// The library's entry points (old `old-final:src/vpi/analog.zig` `Lib`, one symbol).
pub const VpiLib = extern struct {
    /// Opens an analysis of device `AnalysisKind` ordinal `kind`: the card,
    /// the instance and the unknowns afresh.
    open: *const fn (kind: u8) callconv(.c) void,
    /// Solves at `t`, `dt` after the last accepted point, tentatively;
    /// whether Newton converged.
    solve: *const fn (t: f64, dt: f64, first: bool, last: bool) callconv(.c) bool,
    /// The last solution is final: its §9.4 output and history.
    accept: *const fn () callconv(.c) void,
    /// The last solution, `n_u` unknowns.
    x: *const fn () callconv(.c) [*]const f64,
    n_u: *const fn () callconv(.c) usize,
    /// §5.6 the contribution rows (0 without `vpi_contribs`).
    n_rows: *const fn () callconv(.c) usize,
    /// Row k's access (0 potential, 1 flow), terminals and flow unknown, -1 for ground / none.
    row: *const fn (k: usize, out: *[4]i32) callconv(.c) void,
    /// Every row's (resistive, reactive) value at the last solution, 2 per row.
    rows: *const fn (out: [*]f64) callconv(.c) void,
    /// §5.4.1 the per-instance shares of shared rows.
    n_shares: *const fn () callconv(.c) usize,
    shares: *const fn (out: [*]f64) callconv(.c) void,
    /// Hands the library the host's call and output hops and its `ctx`.
    systf: *const fn (ctx: ?*anyopaque, call: ?HostCall, out: ?HostOut) callconv(.c) void,
    n_systf: *const fn () callconv(.c) usize,
    /// `systf_calls[k].outs`.
    systf_outs: *const fn (k: usize) callconv(.c) u64,
    /// §4.6.3/§12.8 the small-signal solution at angular frequency `w`.
    ac: *const fn (w: f64, re: [*]f64, im: [*]f64) callconv(.c) bool,
    /// §5.10.3.3 the next timer instant after `t`, or inf.
    breakpoint: *const fn (t: f64) callconv(.c) f64,
    /// The `x` index of the unknown named so, or -1.
    node: *const fn (name: [*]const u8, len: usize) callconv(.c) isize,
};
