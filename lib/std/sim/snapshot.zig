//! A `State` at a tick boundary as bytes and back: a contract device
//! (`Device`) keeps its two boundaries as these bytes in the host's
//! `Instance`, so a host's byte copy of an instance is a deep copy. The
//! form is `Device/Run.zig`'s `dupe` cut in two: a plain value as its raw
//! bytes, a slice or map as a length then its elements, a list as its
//! capacity then its items. A boundary
//! never leaves the process, so the form is not portable, and a field left
//! `undefined` (`Row.handle`, `ZfSlot.f`) round-trips untouched.
//! Cites: IEEE 1364-2005 §11.4 (a tick boundary: nothing mid-step).
//!
//! Contents:
//! - `pub const LoadError`, `pub const pending_base`, `pub const pending_each`, `pub const io_extra`
//! - `pub fn save(s: *const State, w: *std.Io.Writer) std.Io.Writer.Error!void`
//! - `pub fn load(arena: Allocator, p: *const Program, out: *std.Io.Writer, bytes: []const u8) LoadError!State`
//! - `pub fn bound(gpa: Allocator, p: *const Program) Allocator.Error!usize`
//! - `pub fn quiet(p: *const Program) bool`
//! - `pub fn isList(comptime T: type) bool`, `pub fn isHashMap(comptime T: type) bool`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const Program = @import("Program.zig");
const State = @import("State.zig");

/// `load`'s failures: the bytes end early, or the arena runs out.
pub const LoadError = Allocator.Error || error{Corrupt};

/// `bound`'s allowance for what is pending at a boundary: the old device's
/// (old-final:lib/sim/rt/snapshot.zig `bound`), a base and so much per start, driver
/// and net.
pub const pending_base: usize = 4096;
pub const pending_each: usize = 256;
/// `bound`'s allowance for a design that runs a file or dump task
/// (`quiet` false): its descriptor table and dump codes.
pub const io_extra: usize = 64 << 10;

/// Every field of `s` that is state: the scheduler in its own form
/// (`Scheduler.save`), the rest by type. `s` is at a tick boundary, with
/// no native code, no host file table, no failure and no analog link (a
/// device has none).
pub fn save(s: *const State, w: *std.Io.Writer) std.Io.Writer.Error!void {
    assert(s.native == null);
    assert(s.file_io == null);
    assert(s.vpi == null);
    assert(s.failure == null);
    assert(s.analog.watch.len == 0);
    assert(s.analog.sites.items.len == 0);
    assert(s.analog.probe == null);
    try s.scheduler.save(w);
    inline for (kept) |name| try put(w, @field(s, name));
}

/// The state `save` wrote into `bytes`, every slice in `arena`, bound to
/// `p` and `out` again; the fields that are not state as `State.init` lays
/// them out (`io` null: the caller sets it).
pub fn load(arena: Allocator, p: *const Program, out: *std.Io.Writer, bytes: []const u8) LoadError!State {
    var r: std.Io.Reader = .fixed(bytes);
    var s = State.init(arena, p, out) catch |e| switch (e) {
        error.OutOfMemory => return error.OutOfMemory,
        error.SimFailed, error.WriteFailed => unreachable, // `init` lays out tables
    };
    s.scheduler = .empty;
    s.scheduler.restore(arena, &r) catch |e| switch (e) {
        error.OutOfMemory => return error.OutOfMemory,
        else => return error.Corrupt,
    };
    inline for (kept) |name| @field(s, name) = try get(@FieldType(State, name), arena, &r);
    if (r.seek != bytes.len) return error.Corrupt;
    assert(s.p == p);
    return s;
}

/// The most bytes `save` writes for `p`: the time-0 state's bytes exactly
/// (every per-slot, per-driver and per-net table at its length), plus the
/// pending allowance, plus `io_extra` when `p` is not `quiet`. No static
/// bound exists (queued events, `$q_add` jobs and parked activations are
/// the run's): a save past it fails, and the device stops there.
pub fn bound(gpa: Allocator, p: *const Program) Allocator.Error!usize {
    var arena: std.heap.ArenaAllocator = .init(gpa);
    defer arena.deinit();
    var none: std.Io.Writer.Discarding = .init(&.{});
    var count: std.Io.Writer.Discarding = .init(&.{});
    const s = State.init(arena.allocator(), p, &none.writer) catch |e| switch (e) {
        error.OutOfMemory => return error.OutOfMemory,
        error.SimFailed, error.WriteFailed => unreachable, // `init` lays out tables
    };
    save(&s, &count.writer) catch unreachable; // A discarding writer takes every byte.
    const pending = pending_base + pending_each * (p.starts.len + p.drivers.len + p.nets.len);
    return @as(usize, @intCast(count.fullCount())) + pending + if (quiet(p)) 0 else io_extra;
}

/// Whether `p` runs no file or dump task or function (§17.2, §18): a
/// device may run it ahead on a copy (`Device.look`).
pub fn quiet(p: *const Program) bool {
    assert(p.insts.len == p.inst_scope.len);
    assert(p.init_v.len == p.init_x.len);
    for (p.insts.items(.tag), p.insts.items(.data)) |tag, d| {
        if (tag != .task) continue;
        switch (p.extraData(Program.Task, d.a).kind) {
            .fshow, .fstrobe, .fclose, .fflush, .dump, .ports, .readmem, .sdf => return false,
            else => {},
        }
    }
    for (p.exprs.items(.tag)) |tag| switch (tag) {
        .file, .scan, .fread, .systf => return false,
        else => {}, // else: no other expression row has what `quiet` looks for
    };
    return true;
}

/// Whether `T` is a `std.ArrayList`.
pub fn isList(comptime T: type) bool {
    return @typeInfo(T) == .@"struct" and @hasField(T, "items") and @hasField(T, "capacity");
}

/// Whether `T` is a `std.HashMapUnmanaged`.
pub fn isHashMap(comptime T: type) bool {
    return @typeInfo(T) == .@"struct" and @hasDecl(T, "KV") and @hasField(T, "metadata");
}

// ---- private ----

/// `State`'s fields that are not state: bound to the process (`p`,
/// `arena`, `out`, `scratch`, `io`), a VPI application's (`vpi` and its
/// watch tables: a device runs none), a mixed or native run's (`native`,
/// `native_pcs`, `analog`, `file_io` the host's descriptor table), or a
/// report a device never makes (`failure`; `diags`, left out on purpose: a device reports no run diagnostic, and a
/// fork once copied all of them, up to 65,536). `scheduler` has its own
/// form. A field in neither list is saved by type, or fails to compile.
const not_state = [_][]const u8{ "p", "arena", "out", "scratch", "io", "native", "native_pcs", "analog", "failure", "diags", "diags_dropped", "file_io", "vpi", "vpi_slots", "vpi_pcs", "vpi_done" };

/// `State`'s fields `put`/`get` write, in declaration order.
const kept = blk: {
    @setEvalBranchQuota(100_000);
    const names_all = @typeInfo(State).@"struct".field_names;
    var names: [names_all.len][]const u8 = undefined;
    var n: usize = 0;
    for (names_all) |name| {
        if (std.mem.eql(u8, name, "scheduler")) continue;
        if (for (not_state) |skip| {
            if (std.mem.eql(u8, name, skip)) break true;
        } else false) continue;
        names[n] = name;
        n += 1;
    }
    const out = names[0..n].*;
    break :blk out;
};

/// A value whose raw bytes are its form: no pointer reaches out of it.
fn plain(comptime T: type) bool {
    @setEvalBranchQuota(100_000);
    if (T == std.Io.File) return true; // An OS handle: valid for the process.
    return switch (@typeInfo(T)) {
        .int, .float, .bool, .@"enum", .void => true,
        .array => |a| plain(a.child),
        .optional => |o| plain(o.child),
        .@"struct" => |s| if (isList(T) or isHashMap(T)) false else inline for (s.field_types) |F| {
            if (!plain(F)) break false;
        } else true,
        .@"union" => |u| u.tag_type != null and inline for (u.field_types) |F| {
            if (!plain(F)) break false;
        } else true,
        else => false,
    };
}

fn put(w: *std.Io.Writer, v: anytype) std.Io.Writer.Error!void {
    const T = @TypeOf(v);
    if (comptime plain(T)) return w.writeAll(std.mem.asBytes(&v));
    if (comptime isList(T)) {
        // The capacity too: the engine appends with `AssumeCapacity` where
        // it reserved before (`free_susps` beside `susps`), as `dupe` keeps.
        try w.writeInt(u64, v.capacity, .little);
        return put(w, v.items);
    }
    if (comptime isHashMap(T)) {
        try w.writeInt(u32, v.count(), .little);
        var it = v.iterator();
        while (it.next()) |e| {
            try put(w, e.key_ptr.*);
            try put(w, e.value_ptr.*);
        }
        return;
    }
    switch (@typeInfo(T)) {
        .pointer => |ptr| {
            if (comptime ptr.size != .slice) @compileError("snapshot: no byte form for " ++ @typeName(T));
            try w.writeInt(u64, v.len, .little);
            if (comptime plain(ptr.child)) return w.writeAll(std.mem.sliceAsBytes(v));
            for (v) |x| try put(w, x);
        },
        .optional => if (v) |x| {
            try w.writeByte(1);
            try put(w, x);
        } else try w.writeByte(0),
        .array => for (v) |x| try put(w, x),
        .@"struct" => |s| inline for (s.field_names) |name| try put(w, @field(v, name)),
        .@"union" => |u| {
            const tag: u.tag_type.? = v;
            try w.writeAll(std.mem.asBytes(&tag));
            switch (v) {
                inline else => |x| try put(w, x),
            }
        },
        else => @compileError("snapshot: no byte form for " ++ @typeName(T)),
    }
}

fn get(comptime T: type, arena: Allocator, r: *std.Io.Reader) LoadError!T {
    if (comptime plain(T)) {
        var v: T = undefined;
        r.readSliceAll(std.mem.asBytes(&v)) catch return error.Corrupt;
        return v;
    }
    if (comptime isList(T)) {
        const cap = r.takeInt(u64, .little) catch return error.Corrupt;
        const items = try get(@FieldType(T, "items"), arena, r);
        if (cap < items.len) return error.Corrupt;
        var out: T = .empty;
        try out.ensureTotalCapacityPrecise(arena, @intCast(cap));
        out.appendSliceAssumeCapacity(items);
        return out;
    }
    if (comptime isHashMap(T)) {
        const n = r.takeInt(u32, .little) catch return error.Corrupt;
        var out: T = .empty;
        try out.ensureTotalCapacity(arena, n);
        for (0..n) |_| {
            const k = try get(@FieldType(T.KV, "key"), arena, r);
            const v = try get(@FieldType(T.KV, "value"), arena, r);
            out.putAssumeCapacityNoClobber(k, v);
        }
        return out;
    }
    switch (@typeInfo(T)) {
        .pointer => |ptr| {
            if (comptime ptr.size != .slice) @compileError("snapshot: no byte form for " ++ @typeName(T));
            const n = r.takeInt(u64, .little) catch return error.Corrupt;
            // Every element takes a byte or more: a corrupt length fails here.
            if (n > r.buffer.len - r.seek) return error.Corrupt;
            const out = try arena.alloc(ptr.child, @intCast(n));
            if (comptime plain(ptr.child)) {
                r.readSliceAll(std.mem.sliceAsBytes(out)) catch return error.Corrupt;
            } else for (out) |*x| {
                x.* = try get(ptr.child, arena, r);
            }
            return out;
        },
        .optional => |o| return switch (r.takeByte() catch return error.Corrupt) {
            0 => null,
            else => try get(o.child, arena, r),
        },
        .array => |a| {
            var out: T = undefined;
            for (&out) |*x| x.* = try get(a.child, arena, r);
            return out;
        },
        .@"struct" => |s| {
            var out: T = undefined;
            inline for (s.field_names, s.field_types) |name, F| @field(out, name) = try get(F, arena, r);
            return out;
        },
        .@"union" => |u| {
            var tag: u.tag_type.? = undefined;
            r.readSliceAll(std.mem.asBytes(&tag)) catch return error.Corrupt;
            switch (tag) {
                inline else => |t| return @unionInit(T, @tagName(t), try get(@FieldType(T, @tagName(t)), arena, r)),
            }
        },
        else => @compileError("snapshot: no byte form for " ++ @typeName(T)),
    }
}
