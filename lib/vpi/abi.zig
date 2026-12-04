//! vpi_user.h's structs and handle type, laid out for C: what crosses the
//! ABI in each direction. No code.
//! Cites: IEEE 1364-2005 §27 Figures 27-1..27-11 (s_vpi_error_info,
//! s_vpi_vlog_info, s_vpi_time, s_vpi_value, s_vpi_vecval, s_vpi_strengthval,
//! s_cb_data, s_vpi_delay, s_vpi_systf_data); VAMS-2023 §12.10 (s_vpi_analog_value)
//! and §12.32 (s_vpi_analog_systf_data); §12.33.2 (vlog_startup_routines).
//!
//! Contents:
//! - `pub const AnalogValue = extern struct`
//! - `pub const Time = extern struct`
//! - `pub const VecVal = extern struct`
//! - `pub const StrengthVal = extern struct`
//! - `pub const Value = extern struct`
//! - `pub const Routine = *const fn (*CbData) callconv(.c) c_int`
//! - `pub const CbData = extern struct`
//! - `pub const Delay = extern struct`
//! - `pub const vpiHandle = ?*anyopaque`
//! - `pub const ErrorInfo = extern struct`
//! - `pub const StartupFn = *const fn () callconv(.c) void`
//! - `pub const VlogInfo = extern struct`
//! - `pub const SystfData = extern struct`
//! - `pub const Partials = extern struct`
//! - `pub const AnalogSystfData = extern struct`

const std = @import("std");

/// Figure 12-3, laid out for C.
pub const AnalogValue = extern struct {
    format: c_int,
    real: extern union { str: [*c]u8, real: f64, misc: [*c]u8 },
    imaginary: extern union { str: [*c]u8, real: f64, misc: [*c]u8 },
};

/// Figure 12-5 `s_vpi_time`. `type` picks the live member: `vpiSimTime`,
/// the 64-bit tick count in `high`:`low`; `vpiScaledRealTime`, `real`.
pub const Time = extern struct {
    type: c_int,
    high: c_uint,
    low: c_uint,
    real: f64,
};

/// Figure 12-10 `s_vpi_vecval`: 32 bits of a four-state vector, `aval` and
/// `bval` per bit (0/0 = 0, 1/0 = 1, 0/1 = z, 1/1 = x).
pub const VecVal = extern struct { aval: c_int, bval: c_int };

/// Figure 12-11 `s_vpi_strengthval`.
pub const StrengthVal = extern struct { logic: c_int, s0: c_int, s1: c_int };

/// Figure 12-9 `s_vpi_value`: `format` (Table 12-4) picks the live member.
pub const Value = extern struct {
    format: c_int,
    value: extern union {
        str: [*c]u8,
        scalar: c_int,
        integer: c_int,
        real: f64,
        time: ?*Time,
        vector: [*c]VecVal,
        strength: ?*StrengthVal,
        misc: [*c]u8,
    },
};

/// An application's `cb_rtn`, called with the `CbData` of the firing.
pub const Routine = *const fn (*CbData) callconv(.c) c_int;

/// Figure 12-17 `s_cb_data`, with the `index` member Figure 12-2 omits
/// (§12.31.1 requires it).
pub const CbData = extern struct {
    reason: c_int,
    cb_rtn: ?Routine,
    obj: vpiHandle,
    time: ?*Time,
    value: ?*Value,
    index: c_int,
    user_data: [*c]u8,
};

/// Figure 12-4, laid out as Annex G does (its `bool`s are PLI_INT32).
pub const Delay = extern struct {
    da: [*c]Time,
    no_of_delays: c_int,
    time_type: c_int,
    mtm_flag: c_int,
    append_flag: c_int,
    pulsere_flag: c_int,
};

/// §11.3.1. Opaque to the application: 64 bits `Handles.decode` validates
/// before anything is read through them, never a pointer.
pub const vpiHandle = ?*anyopaque;

/// Figure 12-1 `s_vpi_error_info`, laid out for C.
pub const ErrorInfo = extern struct {
    state: c_int,
    level: c_int,
    message: [*c]u8,
    product: [*c]u8,
    code: [*c]u8,
    file: [*c]u8,
    line: c_int,
};

/// One `vlog_startup_routines` entry.
pub const StartupFn = *const fn () callconv(.c) void;

/// Figure 12-12 `s_vpi_vlog_info`, laid out for C.
pub const VlogInfo = extern struct {
    argc: c_int,
    argv: [*c][*c]u8,
    product: [*c]u8,
    version: [*c]u8,
};

/// Figure 12-19, laid out for C.
pub const SystfData = extern struct {
    type: c_int,
    sysfunctype: c_int,
    tfname: [*c]u8,
    calltf: ?*const fn ([*c]u8) callconv(.c) c_int,
    compiletf: ?*const fn ([*c]u8) callconv(.c) c_int,
    sizetf: ?*const fn ([*c]u8) callconv(.c) c_int,
    user_data: [*c]u8,
};

/// §12.32.2 `t_vpi_stf_partials`, what derivtf returns: `count` pairs of
/// (derivative_of, derivative_wrt), 0 = returned value, 1 = first argument.
pub const Partials = extern struct {
    count: c_int,
    derivative_of: [*c]c_int,
    derivative_wrt: [*c]c_int,
};

/// Figure 12-18, laid out for C.
pub const AnalogSystfData = extern struct {
    type: c_int,
    sysfunctype: c_int,
    tfname: [*c]u8,
    calltf: ?*const fn (*CbData) callconv(.c) c_int,
    compiletf: ?*const fn (*CbData) callconv(.c) c_int,
    sizetf: ?*const fn (*CbData) callconv(.c) c_int,
    derivtf: ?*const fn (*CbData) callconv(.c) ?*Partials,
    user_data: [*c]u8,
};
