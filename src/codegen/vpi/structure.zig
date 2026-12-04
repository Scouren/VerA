//! The structure half of the VPI object model (`src/codegen/vpi.zig`): empty until
//! card V7 (research/plan/vpi.md).
//!
//! Contents:
//! - `pub fn emit(b: *Table.Builder, cx: *vpi.Ctx) vpi.EmitError!void`

const Table = @import("vpi_table");
const vpi = @import("../vpi.zig");

/// Card V7's rows; none yet.
pub fn emit(b: *Table.Builder, cx: *vpi.Ctx) vpi.EmitError!void {
    _ = b;
    _ = cx;
}
