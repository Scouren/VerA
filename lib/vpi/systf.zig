//! User system tasks and functions: §12.32 vpi_register_systf and its analog twin, §12.18 vpi_get_systf_info, §27.31 vpi_put_userdata and vpi_get_userdata.
//! Stub until card V4, V8, V9d (research/plan/vpi.md): every export returns its
//! failure value after a NOTBUILT error (`status.notBuilt`).
//! Cites: VAMS-2023 §12.18, §12.32; IEEE 1364-2005 §27.31, §27.36.
//!
//! Contents:
//! - `pub const Registry` (`empty`)
//! - `pub fn live(index: u32, gen: u32) bool`
//! - `pub fn buildCalls() void`, `pub fn activeCall() ?Table.Obj`, `pub fn activeAnalog() ?Table.Obj`, `pub fn userSystfOf(o: Table.Obj) ?abi.vpiHandle`, `pub fn callValue`, `pub fn putResult`
//! - `pub fn reset() void`
//! - `pub fn vpi_register_systf`
//! - `pub fn vpi_get_systf_info`
//! - `pub fn vpi_put_userdata`
//! - `pub fn vpi_get_userdata`
//! - `pub fn vpi_register_analog_systf`
//! - `pub fn vpi_get_analog_systf_info`

const std = @import("std");
const abi = @import("abi.zig");
const status = @import("status.zig");
const session = @import("session.zig");
const Handles = @import("Handles.zig");
const Table = @import("vpi_table");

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

/// §12.32.1 the registered systfs' compiletf at each call site, before
/// cbEndOfCompile; none before V4.
pub fn buildCalls() void {}

/// The call row whose compiletf, sizetf or calltf is running, or null.
pub fn activeCall() ?Table.Obj {
    return null;
}

/// The analog call row whose calltf is running, or null (V9d).
pub fn activeAnalog() ?Table.Obj {
    return null;
}

/// The returned value a call row reads while its calltf runs, or null (V4).
pub fn callValue(o: Table.Obj, a: std.mem.Allocator) ?@import("value.zig").Source {
    _ = o;
    _ = a;
    return null;
}

/// IEEE 1364-2005 §20.3 a put onto the call whose calltf runs: its
/// returned value; false when `o` is no such call (V4).
pub fn putResult(o: Table.Obj, value_p: ?*abi.Value) bool {
    _ = o;
    _ = value_p;
    return false;
}

/// The `Vpi.systf` hook: the Program.Systf at `extra` index `at` (V4).
pub fn callDigital(s: *@import("std_sim").State, at: u32) @import("std_sim").State.Error!void {
    _ = s;
    _ = at;
}

/// §12.32 every registration's handle, in registration order (V4).
pub fn all(a: std.mem.Allocator) std.mem.Allocator.Error![]abi.vpiHandle {
    return a.alloc(abi.vpiHandle, 0);
}

/// §11.6.16 a system call row's vpiUserSystf handle, or null (V4).
pub fn userSystfOf(o: Table.Obj) ?abi.vpiHandle {
    _ = o;
    return null;
}

/// `session.close`: frees this file's state and every handle it issued.
pub fn reset() void {
    session.s.systfs = .empty;
}

/// Stub: NOTBUILT.
pub export fn vpi_register_systf(systf_data_p: ?*const abi.SystfData) abi.vpiHandle {
    _ = systf_data_p;
    status.notBuilt("vpi_register_systf");
    return null;
}

/// Stub: NOTBUILT.
pub export fn vpi_get_systf_info(obj: abi.vpiHandle, systf_data_p: ?*abi.SystfData) void {
    _ = obj;
    _ = systf_data_p;
    status.notBuilt("vpi_get_systf_info");
}

/// Stub: NOTBUILT.
pub export fn vpi_put_userdata(obj: abi.vpiHandle, data: ?*anyopaque) c_int {
    _ = obj;
    _ = data;
    status.notBuilt("vpi_put_userdata");
    return 0;
}

/// Stub: NOTBUILT.
pub export fn vpi_get_userdata(obj: abi.vpiHandle) ?*anyopaque {
    _ = obj;
    status.notBuilt("vpi_get_userdata");
    return null;
}

/// Stub: NOTBUILT.
pub export fn vpi_register_analog_systf(systf_data_p: ?*const abi.AnalogSystfData) abi.vpiHandle {
    _ = systf_data_p;
    status.notBuilt("vpi_register_analog_systf");
    return null;
}

/// Stub: NOTBUILT.
pub export fn vpi_get_analog_systf_info(obj: abi.vpiHandle, systf_data_p: ?*abi.AnalogSystfData) void {
    _ = obj;
    _ = systf_data_p;
    status.notBuilt("vpi_get_analog_systf_info");
}
