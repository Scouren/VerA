//! §12.30 vpi_put_value: a value written now, delayed, forced or released, and the scheduled events it returns.
//! Stub until card V2, V3 (research/plan/vpi.md): every export returns its
//! failure value after a NOTBUILT error (`status.notBuilt`).
//! Cites: VAMS-2023 §12.30; IEEE 1364-2005 §27.34.
//!
//! Contents:
//! - `pub const Events` (`empty`)
//! - `pub fn live(index: u32, gen: u32) bool`
//! - `pub fn scheduledHandle(h: abi.vpiHandle) bool`
//! - `pub fn freeEvent(index: u32) void`
//! - `pub fn reset() void`
//! - `pub fn vpi_put_value`

const std = @import("std");
const abi = @import("abi.zig");
const status = @import("status.zig");
const session = @import("session.zig");
const Handles = @import("Handles.zig");

/// The session's events (`session.s`); filled by its card.
pub const Events = struct {
    pub const empty: Events = .{};
};

/// Whether row `index` at generation `gen` is a live handle of this kind
/// (`Handles.vpi_compare_objects`, `vpi_free_object`). None before the card.
pub fn live(index: u32, gen: u32) bool {
    _ = index;
    _ = gen;
    return false;
}

/// §12.30 vpiScheduled of live event handle `h` (V3).
pub fn scheduledHandle(h: abi.vpiHandle) bool {
    _ = h;
    return false;
}

/// `vpi_free_object` of a live handle of this kind: frees row `index`.
pub fn freeEvent(index: u32) void {
    _ = index;
}

/// `session.close`: frees this file's state and every handle it issued.
pub fn reset() void {
    session.s.events = .empty;
}

/// Stub: NOTBUILT.
pub export fn vpi_put_value(obj: abi.vpiHandle, value_p: ?*abi.Value, time_p: ?*const abi.Time, flags: c_int) abi.vpiHandle {
    _ = obj;
    _ = value_p;
    _ = time_p;
    _ = flags;
    status.notBuilt("vpi_put_value");
    return null;
}
