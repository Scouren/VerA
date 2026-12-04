//! The code half of the VPI object model (`src/codegen/vpi.zig`): empty until
//! card V6 (research/plan/vpi.md).
//!
//! Contents:
//! - `pub fn emit(b: *Table.Builder, cx: *vpi.Ctx) vpi.EmitError!void`

const Table = @import("vpi_table");
const vpi = @import("../vpi.zig");

/// Card V6's rows; none yet.
pub fn emit(b: *Table.Builder, cx: *vpi.Ctx) vpi.EmitError!void {
    _ = b;
    _ = cx;
}
