//! §12.10 vpi_get_analog_value and the analog time, delta and frequency at the current point.
//! Stub until card V9b (research/plan/vpi.md): every export returns its
//! failure value after a NOTBUILT error (`status.notBuilt`).
//! Cites: VAMS-2023 §12.10, §12.17.
//!
//! Contents:
//! - `pub fn vpi_get_analog_value`
//! - `pub fn vpi_get_analog_time`
//! - `pub fn vpi_get_analog_delta`
//! - `pub fn vpi_get_analog_freq`

const std = @import("std");
const abi = @import("abi.zig");
const status = @import("status.zig");

/// Stub: NOTBUILT.
pub export fn vpi_get_analog_value(obj: abi.vpiHandle, value_p: ?*abi.AnalogValue) void {
    _ = obj;
    _ = value_p;
    status.notBuilt("vpi_get_analog_value");
}

/// Stub: NOTBUILT.
pub export fn vpi_get_analog_time() f64 {
    status.notBuilt("vpi_get_analog_time");
    return 0;
}

/// Stub: NOTBUILT.
pub export fn vpi_get_analog_delta() f64 {
    status.notBuilt("vpi_get_analog_delta");
    return 0;
}

/// Stub: NOTBUILT.
pub export fn vpi_get_analog_freq() f64 {
    status.notBuilt("vpi_get_analog_freq");
    return 0;
}
