//! A buffer array (2^17 elements, past `Air.array_slots_max`) written in a
//! `for` loop: its working copy is `Instance` field `work<k>`, refilled from
//! the held field at every evaluation, committed by `updateState`.
//! Oracle, by hand from buffer_loop.va: the loop leaves x[k] = k/2 for
//! k < 131071, so x[65536] = 32768 and x[i - 1] = x[131070] = 65535; the
//! held x[131071] starts at 0 and gains 1 per evaluation, kept only by an
//! accepted point. At V(p) = 1/4 the residual is (accepted + 1) + 32768 +
//! 65535 + 0.25, every term dyadic, so exact.
//! device tests/host/buffer_loop.va

const std = @import("std");
const contract = @import("contract");
const D = @import("device");
const n_u = @typeInfo(D.U).@"enum".field_names.len;
const S = contract.RefFamily(f64, &@as([n_u]u8, @splat(contract.no_lane)), .{});

test "a loop-filled buffer array reads its elements, and its held element moves only on accept" {
    const gpa = std.testing.allocator;
    var model: D.Model = .{};
    if (@hasDecl(D, "derive")) D.derive(S, &model);
    if (@hasDecl(D, "setup")) D.setup(S, &model);
    // Two 2^17-element fields: on the heap, not the test's stack.
    const inst = try gpa.create(D.Instance);
    defer gpa.destroy(inst);
    inst.* = .{};
    const state = try gpa.create(D.State);
    defer gpa.destroy(state);
    state.* = D.initState(&model, inst);
    var x: [n_u]f64 = @splat(0.0);
    x[@backingInt(D.U.p)] = 0.25;
    const base: f64 = 32768 + 65535 + 0.25;
    // Two evaluations with no accept between: the same value (the working
    // copy is refilled from the held field, so the first leaves nothing).
    try std.testing.expectEqual(1 + base, D.eval(S, &x, &model, inst, .{})[@backingInt(D.U.p)].v);
    try std.testing.expectEqual(1 + base, D.eval(S, &x, &model, inst, .{})[@backingInt(D.U.p)].v);
    _ = D.updateState(S, &model, inst, x, state, .{});
    try std.testing.expectEqual(2 + base, D.eval(S, &x, &model, inst, .{})[@backingInt(D.U.p)].v);
    _ = D.updateState(S, &model, inst, x, state, .{});
    try std.testing.expectEqual(3 + base, D.eval(S, &x, &model, inst, .{})[@backingInt(D.U.p)].v);
}
