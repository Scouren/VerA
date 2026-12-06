//! A type as lowering tracks it (Zig's `src/Type.zig`): a view of one
//! `InternPool.Index`. The §3.2 `real` and `integer` and the §2.7 `string`
//! are the well-known indexes; no other type is formed yet.
//! Cites: VAMS-2023 §3.2 (value types), §2.7 (strings).
//!
//! Contents:
//! - field `ip`
//! - `pub const real_type`, `pub const integer_type`, `pub const string_type`
//! - `pub fn eql(a: Type, b: Type) bool`
//! - `pub fn name(t: Type) []const u8`

const Type = @This();
const InternPool = @import("intern_pool");

/// The interned type this views.
ip: InternPool.Index,

/// §3.2 `real`.
pub const real_type: Type = .{ .ip = .real_type };
/// §3.2 `integer`.
pub const integer_type: Type = .{ .ip = .integer_type };
/// §2.7 `string`.
pub const string_type: Type = .{ .ip = .string_type };

/// Whether `a` and `b` are the same type.
pub fn eql(a: Type, b: Type) bool {
    return a.ip == b.ip;
}

/// The type's name as a diagnostic writes it.
pub fn name(t: Type) []const u8 {
    return switch (t.ip) {
        .real_type => "real",
        .integer_type => "integer",
        .string_type => "string",
        else => unreachable,
    };
}
