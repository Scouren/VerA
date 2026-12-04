//! Properties: §12.12 vpi_get, vpi_get_real and §12.13 vpi_get_str of a `Table` row.
//! Stub until card V1 (research/plan/vpi.md): every export returns its
//! failure value after a NOTBUILT error (`status.notBuilt`).
//! Cites: VAMS-2023 §12.12, §12.13; IEEE 1364-2005 §27.6-§27.8.
//!
//! Contents:
//! - `pub fn vpi_get`
//! - `pub fn vpi_get_real`
//! - `pub fn vpi_get_str`

const std = @import("std");
const abi = @import("abi.zig");
const status = @import("status.zig");

/// Stub: NOTBUILT.
pub export fn vpi_get(prop: c_int, obj: abi.vpiHandle) c_int {
    _ = prop;
    _ = obj;
    status.notBuilt("vpi_get");
    return -1;
}

/// Stub: NOTBUILT.
pub export fn vpi_get_real(prop: c_int, obj: abi.vpiHandle) f64 {
    _ = prop;
    _ = obj;
    status.notBuilt("vpi_get_real");
    return 0;
}

/// Stub: NOTBUILT.
pub export fn vpi_get_str(prop: c_int, obj: abi.vpiHandle) [*c]u8 {
    _ = prop;
    _ = obj;
    status.notBuilt("vpi_get_str");
    return null;
}
