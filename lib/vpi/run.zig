//! The digital run under VPI: the engine seam (`attach`), the time walk (`simulate`), §12.17 vpi_get_time and §27.3 vpi_control.
//! Stub until card V3 (research/plan/vpi.md): every export returns its
//! failure value after a NOTBUILT error (`status.notBuilt`).
//! Cites: VAMS-2023 §12.17; IEEE 1364-2005 §27.3, §27.11.
//!
//! Contents:
//! - `pub const Clock`
//! - `pub fn live(index: u32, gen: u32) bool`
//! - `pub fn attach(state: *std_sim.State) std.mem.Allocator.Error!void`
//! - `pub fn detach() void`
//! - `pub fn simulate() std_sim.State.Error!void`
//! - `pub fn timeNow(obj: abi.vpiHandle, t: *abi.Time) void`
//! - `pub fn vpi_get_time`

const std = @import("std");
const abi = @import("abi.zig");
const status = @import("status.zig");
const session = @import("session.zig");
const std_sim = @import("std_sim");
const va = @import("va.zig");
const callback_fire = @import("callback_fire.zig");

/// The run's control state (`session.s.clock`).
pub const Clock = struct {
    /// The current time in the design's finest ticks.
    now: u64 = 0,
    /// Time 0's first step has begun.
    started: bool = false,
    /// Inside a cbReadOnlySynch callback: no write, no event (§12.31.2).
    read_only: bool = false,
    /// §12.36 vpiReset asked: keep the values (true) or not.
    reset_request: ?bool = null,
    resets: u32 = 0,
};

/// Whether row `index` at generation `gen` is a live handle of this kind
/// (`Handles.vpi_compare_objects`, `vpi_free_object`). None before the card.
pub fn live(index: u32, gen: u32) bool {
    _ = index;
    _ = gen;
    return false;
}

/// Installs the engine seam on `state` (`State.vpi`, V3).
pub fn attach(state: *std_sim.State) std.mem.Allocator.Error!void {
    std.debug.assert(session.s.state == state);
}

/// Removes the seam `attach` installed.
pub fn detach() void {
    session.s.clock = .{};
}

/// Runs the attached design to completion between §12.31.4's
/// cbStartOfSimulation and cbEndOfSimulation (the time walk is V3's).
pub fn simulate() std_sim.State.Error!void {
    callback_fire.startOfSimulation();
    const result = std_sim.Interp.run(session.s.state.?);
    callback_fire.endOfSimulation();
    return result;
}

/// The current time into `t` in its own format (`t.type`), for `obj`'s
/// module time unit (V3); time 0 until the time walk lands.
pub fn timeNow(obj: abi.vpiHandle, t: *abi.Time) void {
    _ = obj;
    t.high = 0;
    t.low = 0;
    t.real = 0;
}

/// Stub: NOTBUILT.
pub export fn vpi_get_time(obj: abi.vpiHandle, time_p: ?*abi.Time) void {
    _ = obj;
    _ = time_p;
    status.notBuilt("vpi_get_time");
}

// ---- private ----

/// IEEE 1364-2005 §27.3 vpi_control, from `varargs.c` (`va.zig` reads the
/// operation's arguments).
export fn vera_vpi_control(operation: c_int, ap: *va.List) c_int {
    _ = operation;
    _ = ap;
    status.notBuilt("vpi_control");
    return 0;
}
