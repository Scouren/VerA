//! Callback registration: §12.31 vpi_register_cb, §12.34 vpi_remove_cb, §12.14 vpi_get_cb_info, and §12.15/§12.29 vpi_get_data and vpi_put_data.
//! Stub until card V1 (phase reasons), V3 (research/plan/vpi.md): every export returns its
//! failure value after a NOTBUILT error (`status.notBuilt`).
//! Cites: VAMS-2023 §12.14, §12.15, §12.29, §12.31, §12.34.
//!
//! Contents:
//! - `pub const Registry` (`empty`)
//! - `pub fn live(index: u32, gen: u32) bool`
//! - `pub fn reset() void`
//! - `pub fn vpi_register_cb`
//! - `pub fn vpi_remove_cb`
//! - `pub fn vpi_get_cb_info`
//! - `pub fn vpi_get_data`
//! - `pub fn vpi_put_data`

const std = @import("std");
const abi = @import("abi.zig");
const status = @import("status.zig");
const session = @import("session.zig");
const Handles = @import("Handles.zig");

/// The session's registry (`session.s`); filled by its card.
pub const Registry = struct {
    pub const empty: Registry = .{};
};

/// Whether row `index` at generation `gen` is a live handle of this kind
/// (`Handles.vpi_compare_objects`, `vpi_free_object`). None before the card.
pub fn live(index: u32, gen: u32) bool {
    _ = index;
    _ = gen;
    return false;
}

/// `session.close`: frees this file's state and every handle it issued.
pub fn reset() void {
    session.s.cbs = .empty;
}

/// Stub: NOTBUILT.
pub export fn vpi_register_cb(cb_data_p: ?*const abi.CbData) abi.vpiHandle {
    _ = cb_data_p;
    status.notBuilt("vpi_register_cb");
    return null;
}

/// Stub: NOTBUILT.
pub export fn vpi_remove_cb(cb_obj: abi.vpiHandle) c_int {
    _ = cb_obj;
    status.notBuilt("vpi_remove_cb");
    return 0;
}

/// Stub: NOTBUILT.
pub export fn vpi_get_cb_info(obj: abi.vpiHandle, cb_data_p: ?*abi.CbData) void {
    _ = obj;
    _ = cb_data_p;
    status.notBuilt("vpi_get_cb_info");
}

/// Stub: NOTBUILT.
pub export fn vpi_get_data(id: c_int, data_loc: ?[*]u8, num_bytes: c_int) c_int {
    _ = id;
    _ = data_loc;
    _ = num_bytes;
    status.notBuilt("vpi_get_data");
    return 0;
}

/// Stub: NOTBUILT.
pub export fn vpi_put_data(id: c_int, data_loc: ?[*]u8, num_bytes: c_int) c_int {
    _ = id;
    _ = data_loc;
    _ = num_bytes;
    status.notBuilt("vpi_put_data");
    return 0;
}
