//! §12.16 vpi_get_value: a `Table` row's live value in the format asked.
//! Stub until card V2 (research/plan/vpi.md): every export returns its
//! failure value after a NOTBUILT error (`status.notBuilt`).
//! Cites: VAMS-2023 §12.16; IEEE 1364-2005 §27.14.
//!
//! Contents:
//! - `pub fn vpi_get_value`

const std = @import("std");
const abi = @import("abi.zig");
const status = @import("status.zig");

/// Stub: NOTBUILT.
pub export fn vpi_get_value(obj: abi.vpiHandle, value_p: ?*abi.Value) void {
    _ = obj;
    _ = value_p;
    status.notBuilt("vpi_get_value");
}
