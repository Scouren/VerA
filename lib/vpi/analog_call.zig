//! The calltf and derivtf of an analog system function at a solution point, and the partials it returns.
//! Stub until card V9d (research/plan/vpi.md): every export returns its
//! failure value after a NOTBUILT error (`status.notBuilt`).
//! Cites: VAMS-2023 §12.32.2.
//!
//! Contents:
//! - `pub fn live(index: u32, gen: u32) bool`

const std = @import("std");
const session = @import("session.zig");

/// Whether row `index` at generation `gen` is a live handle of this kind
/// (`Handles.vpi_compare_objects`, `vpi_free_object`). None before the card.
pub fn live(index: u32, gen: u32) bool {
    _ = index;
    _ = gen;
    return false;
}
