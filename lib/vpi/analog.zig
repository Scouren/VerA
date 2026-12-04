//! The analog side of the session: the solution point a value read answers at (`Point`).
//! Stub until card V8, V9b (research/plan/vpi.md): every export returns its
//! failure value after a NOTBUILT error (`status.notBuilt`).
//! Cites: VAMS-2023 §12.10, §12.17.
//!
//! Contents:
//! - `pub const Point`
//! - `pub fn reset() void`

const std = @import("std");
const session = @import("session.zig");

/// The analog point a read answers at (`session.s.point`); filled by V8/V9b.
pub const Point = struct {};

/// `session.close`: frees this file's state and every handle it issued.
pub fn reset() void {
    session.s.point = .{};
}
