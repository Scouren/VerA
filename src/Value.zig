//! A value (Zig's `src/Value.zig`): a view of one `InternPool.Index`.
//! Cites no LRM clause: it only names a pool row.
//!
//! Contents:
//! - field `ip`

const Value = @This();
const InternPool = @import("intern_pool");

/// The interned value this views.
ip: InternPool.Index,
