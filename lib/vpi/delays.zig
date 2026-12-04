//! §12.11 vpi_get_delays and §12.29 vpi_put_delays over the run's live delays.
//! Stub until card V7 (research/plan/vpi.md): every export returns its
//! failure value after a NOTBUILT error (`status.notBuilt`).
//! Cites: VAMS-2023 §12.11; IEEE 1364-2005 §27.10, §27.31.
//!
//! Contents:
//! - `pub fn live(index: u32, gen: u32) bool`
//! - `pub fn reset() void`
//! - `pub fn vpi_get_delays`
//! - `pub fn vpi_put_delays`

const std = @import("std");
const abi = @import("abi.zig");
const status = @import("status.zig");
const session = @import("session.zig");

/// Whether row `index` at generation `gen` is a live handle of this kind
/// (`Handles.vpi_compare_objects`, `vpi_free_object`). None before the card.
pub fn live(index: u32, gen: u32) bool {
    _ = index;
    _ = gen;
    return false;
}

/// `session.close`: frees this file's state and every handle it issued.
pub fn reset() void {}

/// Stub: NOTBUILT.
pub export fn vpi_get_delays(obj: abi.vpiHandle, delay_p: ?*abi.Delay) void {
    _ = obj;
    _ = delay_p;
    status.notBuilt("vpi_get_delays");
}

/// Stub: NOTBUILT.
pub export fn vpi_put_delays(obj: abi.vpiHandle, delay_p: ?*abi.Delay) void {
    _ = obj;
    _ = delay_p;
    status.notBuilt("vpi_put_delays");
}
