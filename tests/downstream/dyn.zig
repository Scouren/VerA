//! The `dyn` `tests/downstream/espice.zig` links a device under, as ESPice
//! links one under its own: one C function, `downstream_row`, the residual
//! row of unknown `x` at the DC point where every unknown is `v`, for the
//! default card. `docs/examples/host/dyn.zig` is the full pattern.
//!
//! Contents:
//! - `pub fn exportDevice(comptime D: type, comptime name: []const u8) void`

const contract = @import("contract");

/// Exports `downstream_row` for `D`; `link`'s shim calls it once.
pub fn exportDevice(comptime D: type, comptime name: []const u8) void {
    _ = name;
    @export(&Export(D).row, .{ .name = "downstream_row" });
}

// ---- private ----

fn Export(comptime D: type) type {
    return struct {
        const n = @typeInfo(D.U).@"enum".field_names.len;
        const S = contract.RefFamily(f64, &@as([n]u8, @splat(contract.no_lane)), .{});

        fn row(v: f64) callconv(.c) f64 {
            var model: D.Model = .{};
            if (@hasDecl(D, "derive")) D.derive(S, &model);
            if (@hasDecl(D, "setup")) D.setup(S, &model);
            var inst: D.Instance = .{};
            const x: [n]f64 = @splat(v);
            return D.eval(S, &x, &model, &inst, .{})[@backingInt(D.U.x)].v;
        }
    };
}
