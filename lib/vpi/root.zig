//! The VPI library of the new pipeline (`vera-vpi-next`): a frozen object
//! model (`vpi_table`'s `Table`) and the run it watches -> the `vpi_*`
//! routines a C application calls. Re-exports only, and the list of every
//! file with an `export fn`, so each C entry point is emitted.
//! Cites: IEEE 1364-2005 §26-§27 and Annex G; VAMS-2023 §11.6, §12.
//!
//! The spine, in the order a host (`src/vpi_host.zig`) drives it:
//!
//!   session.init / runStartupRoutines   §12.33.2: the application registers
//!   session.open(table)                 the emitter's table, verified
//!   session.attachDigital               the run's State, its channels and seam
//!   callback_fire.endOfCompile          §12.31.4
//!   run.simulate                        the digital run
//!   session.close                       every registry reset
//!
//! Contents:
//! - one `pub const` per file of the library: `Table`, `user`, `abi`, `va`, `Handles`, `session`, `status`, `print`, `traverse`, `property`, `callback`, `callback_fire`, `value`, `value_text`, `value_put`, `run`, `systf`, `delays`, `analog`, `analog_value`, `analog_walk`, `analog_call`, `Binding`

pub const Table = @import("vpi_table");
pub const user = @import("vpi_user");
pub const abi = @import("abi.zig");
pub const va = @import("va.zig");
pub const Handles = @import("Handles.zig");
pub const session = @import("session.zig");
pub const status = @import("status.zig");
pub const print = @import("print.zig");
pub const traverse = @import("traverse.zig");
pub const property = @import("property.zig");
pub const callback = @import("callback.zig");
pub const callback_fire = @import("callback_fire.zig");
pub const value = @import("value.zig");
pub const value_text = @import("value_text.zig");
pub const value_put = @import("value_put.zig");
pub const run = @import("run.zig");
pub const systf = @import("systf.zig");
pub const delays = @import("delays.zig");
pub const analog = @import("analog.zig");
pub const analog_value = @import("analog_value.zig");
pub const analog_walk = @import("analog_walk.zig");
pub const analog_call = @import("analog_call.zig");
pub const Binding = @import("Binding.zig");

// Every file that has or may gain an `export fn`, so each C entry point is
// emitted. Final: a later card fills these files, never this list.
comptime {
    _ = Handles;
    _ = analog;
    _ = analog_walk;
    _ = analog_call;
    _ = Binding;
    _ = value_text;
    _ = callback_fire;
    _ = session;
    _ = status;
    _ = print;
    _ = traverse;
    _ = property;
    _ = callback;
    _ = value;
    _ = value_put;
    _ = run;
    _ = systf;
    _ = delays;
    _ = analog_value;
}

test {
    @import("std").testing.refAllDecls(@This());
}
