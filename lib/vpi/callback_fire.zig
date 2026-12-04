//! Callback dispatch: an occurrence (an action reason today; time, value,
//! statement and override reasons with V3, the analog ones with V9b) ->
//! each live registered callback for it, called with a fresh `CbData`, in
//! registration order. A callback registered during a dispatch waits for
//! the next occurrence; one removed during it does not fire.
//! Cites: VAMS-2023 §12.31.4; IEEE 1364-2005 §27.33.3.
//!
//! Contents:
//! - `pub fn fireAll(reason: c_int) void`
//! - `pub fn endOfCompile() void`
//! - `pub fn startOfSimulation() void`
//! - `pub fn endOfSimulation() void`
//! - `pub fn pliError() void`

const std = @import("std");
const assert = std.debug.assert;
const user = @import("vpi_user");
const abi = @import("abi.zig");
const session = @import("session.zig");
const status = @import("status.zig");
const callback = @import("callback.zig");
const systf = @import("systf.zig");
const run = @import("run.zig");
const CbData = abi.CbData;

/// Calls every live callback of `reason` registered before this dispatch
/// began, then sweeps the removed ones.
pub fn fireAll(reason: c_int) void {
    const r = &session.s.cbs;
    const n = r.order.items.len;
    const depth = r.depth;
    for (0..n) |i| {
        const at = r.order.items[i];
        const cb = r.pool.items.items[at];
        if (!cb.dead and cb.reason == reason) _ = call(cb);
    }
    assert(r.depth == depth);
    assert(r.order.items.len >= n);
    callback.sweep();
}

/// §12.31.4 cbEndOfCompile, after the registered systfs' compiletf at each
/// call site (§12.32.1).
pub fn endOfCompile() void {
    assert(session.s.cbs.depth == 0);
    systf.buildCalls();
    fireAll(user.cbEndOfCompile);
}

/// §12.31.4 cbStartOfSimulation.
pub fn startOfSimulation() void {
    assert(session.s.cbs.depth == 0);
    fireAll(user.cbStartOfSimulation);
}

/// §12.31.4 cbEndOfSimulation.
pub fn endOfSimulation() void {
    assert(session.s.cbs.depth == 0);
    fireAll(user.cbEndOfSimulation);
}

/// IEEE 1364-2005 §27.33.3 cbPLIError, after a routine recorded its
/// error; not from inside a cbPLIError routine's own failing call.
pub fn pliError() void {
    if (session.s.cbs.active == user.cbPLIError) return;
    if (session.s.cbs.order.items.len == 0) return;
    fireAll(user.cbPLIError);
}

// ---- private ----

/// Calls `cb`'s routine with a fresh `CbData` (its time in its own format
/// when it asked for one).
fn call(cb: callback.Cb) c_int {
    const r = &session.s.cbs;
    var t: abi.Time = std.mem.zeroes(abi.Time);
    var data: CbData = .{
        .reason = cb.reason,
        .cb_rtn = cb.routine,
        .obj = cb.obj,
        .time = null,
        .value = null,
        .index = cb.index,
        .user_data = cb.user_data,
    };
    if (cb.time_type != user.vpiSuppressTime) {
        t.type = cb.time_type;
        run.timeNow(cb.obj, &t);
        data.time = &t;
    }
    const depth = r.depth;
    r.depth += 1;
    defer r.depth -= 1;
    const outer = r.active;
    r.active = cb.reason;
    defer r.active = outer;
    const verdict = cb.routine(&data);
    assert(r.depth == depth + 1);
    return verdict;
}
