//! §12.10 vpi_get_analog_value and §12.7-§12.9 the analog time, delta and
//! frequency at the current point (`analog.zig`). The values themselves
//! are V9b's (a solution bound by `Binding`); with none bound a quantity's
//! read is NOANALYSIS, and the refusals are old `analog_value.zig`'s.
//! Cites: VAMS-2023 §12.7-§12.10.
//!
//! Contents:
//! - `pub fn vpi_get_analog_value`
//! - `pub fn vpi_get_analog_time`
//! - `pub fn vpi_get_analog_delta`
//! - `pub fn vpi_get_analog_freq`

const std = @import("std");
const user = @import("vpi_user");
const abi = @import("abi.zig");
const status = @import("status.zig");
const session = @import("session.zig");
const property = @import("property.zig");

/// "the simulation value of VPI analog vpiFlow or vpiPotential (node or
/// branch) quantity objects ... placed in an s_vpi_analog_value structure,
/// which has been allocated by the user": a non-quantity or a NULL
/// structure is refused.
pub export fn vpi_get_analog_value(obj: abi.vpiHandle, value_p: ?*abi.AnalogValue) void {
    const t = status.enter("vpi_get_analog_value") orelse return;
    const o = status.object("vpi_get_analog_value", obj) orelse return;
    if (t.rows.items(.vtype)[@backingInt(o)] != user.vpiQuantity) {
        status.fail("NOTQUANTITY", "vpi_get_analog_value: a {s} is not a vpiFlow or vpiPotential quantity", .{property.kindName(t, o)});
        return;
    }
    _ = value_p orelse {
        status.fail("BADVALUE", "vpi_get_analog_value: value_p is NULL", .{});
        return;
    };
    status.fail("NOANALYSIS", "vpi_get_analog_value: no analysis has solved this quantity in this process", .{});
}

/// §12.9 "the time of the solution attempted or of the latest converged and
/// accepted solution otherwise ... zero (0) during DC or the time zero
/// transient solution."
pub export fn vpi_get_analog_time() f64 {
    if (status.refused("vpi_get_analog_time")) return 0;
    const p = session.s.point;
    if (p.current) |a| if (a.kind != .tran) return 0;
    return p.t;
}

/// §12.7 "the elapsed time between the latest converged and accepted
/// solution and the solution being calculated ... zero (0) during DC".
pub export fn vpi_get_analog_delta() f64 {
    if (status.refused("vpi_get_analog_delta")) return 0;
    const p = session.s.point;
    if (p.current) |a| if (a.kind != .tran) return 0;
    return p.dt;
}

/// §12.8 "the current frequency used in the small-signal analysis ...
/// zero (0) during DC or transient analysis."
pub export fn vpi_get_analog_freq() f64 {
    if (status.refused("vpi_get_analog_freq")) return 0;
    return session.s.point.freq;
}
