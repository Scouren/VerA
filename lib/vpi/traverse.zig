//! Traversal: §12.5 vpi_handle, §12.7 vpi_handle_by_name, §12.6 vpi_handle_by_index (and the multi-index forms), §12.8 vpi_iterate and §12.9 vpi_scan over the open `Table`.
//! Stub until card V1 (research/plan/vpi.md): every export returns its
//! failure value after a NOTBUILT error (`status.notBuilt`).
//! Cites: VAMS-2023 §12.5-§12.9; IEEE 1364-2005 §27.14-§27.18, §27.33.
//!
//! Contents:
//! - `pub const Iters` (`empty`)
//! - `pub fn live(index: u32, gen: u32) bool`
//! - `pub fn freeIter(index: u32) void`
//! - `pub fn reset() void`
//! - `pub fn vpi_handle`
//! - `pub fn vpi_handle_by_name`
//! - `pub fn vpi_handle_by_index`
//! - `pub fn vpi_handle_by_multi_index`
//! - `pub fn vpi_handle_multi`
//! - `pub fn vpi_iterate`
//! - `pub fn vpi_scan`

const std = @import("std");
const abi = @import("abi.zig");
const status = @import("status.zig");
const session = @import("session.zig");
const Handles = @import("Handles.zig");

/// The session's iters (`session.s`); filled by its card.
pub const Iters = struct {
    pub const empty: Iters = .{};
};

/// Whether row `index` at generation `gen` is a live handle of this kind
/// (`Handles.vpi_compare_objects`, `vpi_free_object`). None before the card.
pub fn live(index: u32, gen: u32) bool {
    _ = index;
    _ = gen;
    return false;
}

/// `vpi_free_object` of a live handle of this kind: frees row `index`.
pub fn freeIter(index: u32) void {
    _ = index;
}

/// `session.close`: frees this file's state and every handle it issued.
pub fn reset() void {
    session.s.iters = .empty;
}

/// Stub: NOTBUILT.
pub export fn vpi_handle(obj_type: c_int, ref: abi.vpiHandle) abi.vpiHandle {
    _ = obj_type;
    _ = ref;
    status.notBuilt("vpi_handle");
    return null;
}

/// Stub: NOTBUILT.
pub export fn vpi_handle_by_name(name: [*c]const u8, scope: abi.vpiHandle) abi.vpiHandle {
    _ = name;
    _ = scope;
    status.notBuilt("vpi_handle_by_name");
    return null;
}

/// Stub: NOTBUILT.
pub export fn vpi_handle_by_index(obj: abi.vpiHandle, index: c_int) abi.vpiHandle {
    _ = obj;
    _ = index;
    status.notBuilt("vpi_handle_by_index");
    return null;
}

/// Stub: NOTBUILT.
pub export fn vpi_handle_by_multi_index(obj: abi.vpiHandle, num_index: c_int, index_array: ?[*]const c_int) abi.vpiHandle {
    _ = obj;
    _ = num_index;
    _ = index_array;
    status.notBuilt("vpi_handle_by_multi_index");
    return null;
}

/// Stub: NOTBUILT.
pub export fn vpi_handle_multi(obj_type: c_int, ref1: abi.vpiHandle, ref2: abi.vpiHandle, ...) callconv(.c) abi.vpiHandle {
    _ = obj_type;
    _ = ref1;
    _ = ref2;
    status.notBuilt("vpi_handle_multi");
    return null;
}

/// Stub: NOTBUILT.
pub export fn vpi_iterate(obj_type: c_int, ref: abi.vpiHandle) abi.vpiHandle {
    _ = obj_type;
    _ = ref;
    status.notBuilt("vpi_iterate");
    return null;
}

/// Stub: NOTBUILT.
pub export fn vpi_scan(itr: abi.vpiHandle) abi.vpiHandle {
    _ = itr;
    status.notBuilt("vpi_scan");
    return null;
}
