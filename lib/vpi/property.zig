//! Properties: a handle and a property -> the integer or string the open
//! `Table` holds for it (§12.12 vpi_get, §12.13 vpi_get_str), or §12.18
//! vpi_get_real's analysis numbers. A property the object does not have is
//! vpiUndefined (NULL for a string) plus an error, never a zero. Computed
//! here only: vpiType, vpiSize, vpiLineNo, vpiFile, vpiProtected, vpiName,
//! vpiFullName; every other answer is a prop the emitter wrote. Every
//! vpi_get_str answer is in one static buffer the next call overwrites.
//! Cites: VAMS-2023 §12.12, §12.13, §12.18, §11.6; IEEE 1364-2005 §26.3.2,
//! §26.3.3, §26.3.5, §27.6-§27.8.
//!
//! Contents:
//! - `pub const name_buf_len`
//! - `pub fn typeName(t: c_int) []const u8`
//! - `pub fn kindName(t: *const Table, o: Table.Obj) []const u8`
//! - `pub fn writeFull(w: *std.Io.Writer, t: *const Table, o: Table.Obj) std.Io.Writer.Error!void`
//! - `pub fn fullName(buf: []u8, t: *const Table, o: Table.Obj) []const u8`
//! - `pub fn otherType(h: abi.vpiHandle) ?c_int`
//! - `pub fn vpi_get(prop: c_int, obj: abi.vpiHandle) c_int`
//! - `pub fn vpi_get_real(prop: c_int, obj: abi.vpiHandle) f64`
//! - `pub fn vpi_get_str(prop: c_int, obj: abi.vpiHandle) [*c]u8`

const std = @import("std");
const assert = std.debug.assert;
const Table = @import("vpi_table");
const user = @import("vpi_user");
const abi = @import("abi.zig");
const status = @import("status.zig");
const session = @import("session.zig");
const Handles = @import("Handles.zig");
const traverse = @import("traverse.zig");
const callback = @import("callback.zig");
const value_put = @import("value_put.zig");
const systf = @import("systf.zig");
const run = @import("run.zig");
const delays = @import("delays.zig");
const analog = @import("analog.zig");
const Obj = Table.Obj;

/// §12.12's buffer, and the bound on a §6.7 name everywhere.
///
/// ponytail: 4 KiB, truncating (old `schema.name_buf_len`): far past the
/// hierarchical names real designs make.
pub const name_buf_len = 4096;

/// §12.12's single shared buffer.
var str_buf: [name_buf_len]u8 = undefined;

/// §26.3.2's string form of a type: `vpi_get_str(vpiType, o)` (old
/// `schema.typeName` and `code_tables.typeName` as one table).
pub fn typeName(t: c_int) []const u8 {
    const name: []const u8 = switch (t) {
        user.vpiModule => "vpiModule",
        user.vpiPort => "vpiPort",
        user.vpiNet => "vpiNet",
        user.vpiReg => "vpiReg",
        user.vpiParameter => "vpiParameter",
        user.vpiIntegerVar => "vpiIntegerVar",
        user.vpiRealVar => "vpiRealVar",
        user.vpiRegArray => "vpiRegArray",
        user.vpiTimeVar => "vpiTimeVar",
        user.vpiNetArray => "vpiNetArray",
        user.vpiVarSelect => "vpiVarSelect",
        user.vpiModuleArray => "vpiModuleArray",
        user.vpiConstant => "vpiConstant",
        user.vpiDiscipline => "vpiDiscipline",
        user.vpiNature => "vpiNature",
        user.vpiNode => "vpiNode",
        user.vpiBranch => "vpiBranch",
        user.vpiQuantity => "vpiQuantity",
        user.vpiIterator => "vpiIterator",
        user.vpiCallback => "vpiCallback",
        user.vpiSchedEvent => "vpiSchedEvent",
        user.vpiUserSystf => "vpiUserSystf",
        user.vpiTimeQueue => "vpiTimeQueue",
        user.vpiInterModPath => "vpiInterModPath",
        user.vpiAlways => "vpiAlways",
        user.vpiRange => "vpiRange",
        user.vpiGenScopeArray => "vpiGenScopeArray",
        user.vpiGenScope => "vpiGenScope",
        user.vpiAssignStmt => "vpiAssignStmt",
        user.vpiAssignment => "vpiAssignment",
        user.vpiBegin => "vpiBegin",
        user.vpiCase => "vpiCase",
        user.vpiCaseItem => "vpiCaseItem",
        user.vpiContAssign => "vpiContAssign",
        user.vpiDeassign => "vpiDeassign",
        user.vpiDelayControl => "vpiDelayControl",
        user.vpiDisable => "vpiDisable",
        user.vpiEventControl => "vpiEventControl",
        user.vpiEventStmt => "vpiEventStmt",
        user.vpiFor => "vpiFor",
        user.vpiForce => "vpiForce",
        user.vpiForever => "vpiForever",
        user.vpiFork => "vpiFork",
        user.vpiFuncCall => "vpiFuncCall",
        user.vpiFunction => "vpiFunction",
        user.vpiIf => "vpiIf",
        user.vpiIfElse => "vpiIfElse",
        user.vpiInitial => "vpiInitial",
        user.vpiAttribute => "vpiAttribute",
        user.vpiIODecl => "vpiIODecl",
        user.vpiNamedBegin => "vpiNamedBegin",
        user.vpiNamedEvent => "vpiNamedEvent",
        user.vpiNamedEventArray => "vpiNamedEventArray",
        user.vpiNamedFork => "vpiNamedFork",
        user.vpiNetBit => "vpiNetBit",
        user.vpiNullStmt => "vpiNullStmt",
        user.vpiOperation => "vpiOperation",
        user.vpiPartSelect => "vpiPartSelect",
        user.vpiIndexedPartSelect => "vpiIndexedPartSelect",
        user.vpiRegBit => "vpiRegBit",
        user.vpiRelease => "vpiRelease",
        user.vpiRepeat => "vpiRepeat",
        user.vpiRepeatControl => "vpiRepeatControl",
        user.vpiSysFuncCall => "vpiSysFuncCall",
        user.vpiSysTaskCall => "vpiSysTaskCall",
        user.vpiTask => "vpiTask",
        user.vpiTaskCall => "vpiTaskCall",
        user.vpiWait => "vpiWait",
        user.vpiGate => "vpiGate",
        user.vpiSwitch => "vpiSwitch",
        user.vpiPrimTerm => "vpiPrimTerm",
        user.vpiTableEntry => "vpiTableEntry",
        user.vpiUdp => "vpiUdp",
        user.vpiUdpDefn => "vpiUdpDefn",
        user.vpiWhile => "vpiWhile",
        user.vpiParamAssign => "vpiParamAssign",
        user.vpiAnalog => "vpiAnalog",
        user.vpiContrib => "vpiContrib",
        user.vpiAccessFunc => "vpiAccessFunc",
        user.vpiModPath => "vpiModPath",
        user.vpiPathTerm => "vpiPathTerm",
        user.vpiTchk => "vpiTchk",
        user.vpiTchkTerm => "vpiTchkTerm",
        // else: every type a row or a handle carries has a prong above.
        else => "vpiUndefined",
    };
    assert(std.mem.startsWith(u8, name, "vpi"));
    return name;
}

/// The old model's class name of row `o` (`schema.Kind`'s tag), which every
/// old refusal text names: computed from its type and, for the classes
/// one type shares, its relationships.
pub fn kindName(t: *const Table, o: Obj) []const u8 {
    const vtype: c_int = t.rows.items(.vtype)[@backingInt(o)];
    return switch (vtype) {
        user.vpiModule => "module",
        user.vpiPort => "port",
        user.vpiNet => "net",
        user.vpiReg => if (t.edgeTo(o, @intCast(user.vpiParent)) != .none) "word" else "reg",
        user.vpiParameter => "parameter",
        user.vpiIntegerVar => if (t.hasList(o, @intCast(user.vpiVarSelect))) "var_array" else "integer",
        user.vpiRealVar => if (t.hasList(o, @intCast(user.vpiVarSelect))) "var_array" else "real_var",
        user.vpiTimeVar => "time_var",
        user.vpiRegArray => "reg_array",
        user.vpiNetArray => "net_array",
        user.vpiVarSelect => "var_select",
        user.vpiModuleArray => "module_array",
        user.vpiConstant => "constant",
        user.vpiDiscipline => "discipline",
        user.vpiNature => "nature",
        user.vpiNode => "node",
        user.vpiBranch => "branch",
        user.vpiQuantity => "quantity",
        // else: every other type is a behavioural row, old's `.code`.
        else => "code",
    };
}

/// Writes `o`'s vpiFullName: the names up its scope chain joined with `.`,
/// each name holding a `.` or led by `$` or `\` written escaped
/// (`\m.1 `, §3.7.1) so `vpi_handle_by_name` reads it back. An unnamed row's
/// full name is empty.
pub fn writeFull(w: *std.Io.Writer, t: *const Table, o: Obj) std.Io.Writer.Error!void {
    const names = t.rows.items(.name);
    const scopes = t.rows.items(.scope);
    if (names[@backingInt(o)] == .empty) return;
    var chain: [64]Obj = undefined;
    var n: usize = 0;
    var at = o;
    // Bound: a scope chain is shorter than the table; past 64 the name is
    // cut at its top (the buffer it lands in is 4 KiB anyway).
    while (at != .none and n < chain.len) : (at = scopes[@backingInt(at)]) {
        chain[n] = at;
        n += 1;
    }
    var first = true;
    while (n > 0) {
        n -= 1;
        const seg = t.string(names[@backingInt(chain[n])]);
        if (seg.len == 0) continue;
        if (!first) try w.writeByte('.');
        first = false;
        const escaped = std.mem.findScalar(u8, seg, '.') != null or seg[0] == '$' or seg[0] == '\\';
        if (escaped) {
            try w.writeByte('\\');
            try w.writeAll(seg);
            try w.writeByte(' ');
        } else try w.writeAll(seg);
    }
}

/// `writeFull` into `buf`, cut at its end.
pub fn fullName(buf: []u8, t: *const Table, o: Obj) []const u8 {
    var w: std.Io.Writer = .fixed(buf);
    writeFull(&w, t, o) catch {}; // the buffer is full: the name is cut there
    return w.buffered();
}

/// The type of a live handle VerA issued that is no table row (§12.23's
/// iterator, §11.6.25's callback, ...), or null.
pub fn otherType(h: abi.vpiHandle) ?c_int {
    const d = Handles.decode(h) orelse return null;
    return switch (d.kind) {
        .iter => if (traverse.live(d.index, d.gen)) user.vpiIterator else null,
        .cb => if (callback.live(d.index, d.gen)) user.vpiCallback else null,
        .event => if (value_put.live(d.index, d.gen)) user.vpiSchedEvent else null,
        .systf => if (systf.live(d.index, d.gen)) user.vpiUserSystf else null,
        .queue => if (run.live(d.index, d.gen)) user.vpiTimeQueue else null,
        .impath => if (delays.live(d.index, d.gen)) user.vpiInterModPath else null,
        .object, .deriv => null,
        .invalid => unreachable, // `decode` never yields it
    };
}

/// "Should an error occur, `vpi_get()` shall return `vpiUndefined`."
/// A property the class does not have is an error, not a zero (§11.6.8
/// gives a net no direction, and 0 would read as vpiNoDirection).
pub export fn vpi_get(prop: c_int, obj: abi.vpiHandle) c_int {
    if (status.refused("vpi_get")) return user.vpiUndefined;
    const other = otherType(obj);
    // IEEE 1364-2005 §26.3.5: "All objects have a vpiIsProtected property".
    if (prop == user.vpiProtected) {
        if (Handles.asObject(obj)) |o| return @intFromBool(session.s.table.?.isProtected(o));
        if (other != null) return 0;
    }
    if (status.unansweredProp(prop)) |u| {
        status.failUnanswered("vpi_get", u);
        return user.vpiUndefined;
    }
    if (other) |ty| {
        if (prop == user.vpiType) return ty;
        if (prop == user.vpiIteratorType and ty == user.vpiIterator) return traverse.iterType(obj);
        if (prop == user.vpiScheduled and ty == user.vpiSchedEvent) return @intFromBool(value_put.scheduledHandle(obj));
        status.fail("NOPROP", "vpi_get: a {s} has no property {d}", .{ typeName(ty), prop });
        return user.vpiUndefined;
    }
    // §12.5's NULL-object case: IEEE 1364-2005 §26.6.1 Details b.
    if (obj == null and (prop == user.vpiTimeUnit or prop == user.vpiTimePrecision)) {
        if (session.s.table) |t| if (!t.analog) return t.finest;
    }
    const o = status.object("vpi_get", obj) orelse return user.vpiUndefined;
    const t = session.s.table.?;
    const r = @backingInt(o);
    const kind = kindName(t, o);
    // §11.6.16 a system call's computed properties (its registration's).
    if (prop != user.vpiType and prop != user.vpiLineNo) if (systf.callProp(o, prop)) |v| return v;
    switch (prop) {
        user.vpiType => return t.rows.items(.vtype)[r],
        user.vpiLineNo => return if (t.lineOf(o)) |l| @intCast(l.line) else propFail(prop, kind),
        user.vpiSize => {
            const size = t.rows.items(.size)[r];
            if (size == 0) return propFail(prop, kind);
            return std.math.cast(c_int, size) orelse {
                var buf: [name_buf_len]u8 = undefined;
                status.fail("RANGE", "vpi_get: `{s}` is {d} bits wide, past a PLI_INT32", .{ fullName(&buf, t, o), size });
                return user.vpiUndefined;
            };
        },
        else => {},
    }
    if (prop >= 0 and prop < Table.k.array_low) if (t.propOf(o, @intCast(prop))) |v| return @bitCast(v);
    // §11.6.12: a parameter declared with no type keyword.
    if (prop == user.vpiConstType and std.mem.eql(u8, kind, "parameter")) {
        var buf: [name_buf_len]u8 = undefined;
        status.fail("NOTYPE", "vpi_get: `{s}` has no declared type; its constant type follows its value", .{fullName(&buf, t, o)});
        return user.vpiUndefined;
    }
    if (std.mem.eql(u8, kind, "code") or isClassProp(prop)) return propFail(prop, kind);
    status.fail("NOPROP", "vpi_get: property {d} is not answered for a {s}", .{ prop, kind });
    return user.vpiUndefined;
}

/// "shall return the value of object properties, for properties of type
/// real ... This function is available to analog tasks and functions only.
/// Should an error occur, vpi_get_real() shall return vpiUndefined." So it
/// answers only inside an analog system task or function's callback: the
/// §12.18 properties are the analysis's (`analog.analysis`), asked of NULL.
pub export fn vpi_get_real(prop: c_int, obj: abi.vpiHandle) f64 {
    const undef: f64 = @floatFromInt(user.vpiUndefined);
    if (status.refused("vpi_get_real")) return undef;
    if (systf.activeAnalog() == null) {
        if (systf.activeCall() != null) {
            status.fail("NOTANALOG", "vpi_get_real: the running system task or function is a digital one", .{});
        } else status.fail("NOTANALOG", "vpi_get_real: available to analog tasks and functions only, and none is running", .{});
        return undef;
    }
    switch (prop) {
        user.vpiStartTime, user.vpiEndTime, user.vpiTransientMaxStep, user.vpiStartFrequency, user.vpiEndFrequency => {
            if (obj != null) {
                status.fail("BADHANDLE", "vpi_get_real: property {d} is the analysis's, asked of NULL", .{prop});
                return undef;
            }
            const a = analog.analysis() orelse {
                status.fail("NOANALYSIS", "vpi_get_real: no analysis is set up in this process", .{});
                return undef;
            };
            return switch (prop) {
                user.vpiStartTime => a.start,
                user.vpiEndTime => a.stop,
                user.vpiTransientMaxStep => a.max_step,
                // §12.18 "for the start/end frequency of AC analysis".
                else => if (a.kind == .ac) (if (prop == user.vpiStartFrequency) a.fstart else a.fstop) else {
                    status.fail("NOANALYSIS", "vpi_get_real: property {d} is an AC analysis's, and none is running", .{prop});
                    return undef;
                },
            };
        },
        else => {
            status.fail("NOPROP", "vpi_get_real: {d} is not a real property", .{prop});
            return undef;
        },
    }
}

/// "The string shall be placed in a temporary buffer which shall be used by
/// every call to this routine." A failing call returns NULL.
pub export fn vpi_get_str(prop: c_int, obj: abi.vpiHandle) [*c]u8 {
    const t = status.enter("vpi_get_str") orelse return null;
    if (status.unansweredProp(prop)) |u| {
        status.failUnanswered("vpi_get_str", u);
        return null;
    }
    // IEEE 1364-2005 §26.3.2: every object has a type, a handle that is no
    // table row included.
    if (prop == user.vpiType and Handles.asObject(obj) == null) if (otherType(obj)) |ty| return copyStr(typeName(ty));
    const o = status.object("vpi_get_str", obj) orelse return null;
    const r = @backingInt(o);
    const kind = kindName(t, o);
    const vtype: c_int = t.rows.items(.vtype)[r];
    const s: []const u8 = switch (prop) {
        user.vpiName, user.vpiFullName => {
            // A behavioural object has the names its diagram lists only.
            if (t.rows.items(.name)[r] == .empty and std.mem.eql(u8, kind, "code")) {
                status.fail("NOPROP", "vpi_get_str: a {s} has no name property {d}", .{ typeName(vtype), prop });
                return null;
            }
            if (vtype == user.vpiQuantity) {
                status.fail("NOPROP", "vpi_get_str: a quantity has no name property {d}", .{prop});
                return null;
            }
            if (prop == user.vpiName) return copyStr(t.string(t.rows.items(.name)[r]));
            const name = fullName(str_buf[0 .. str_buf.len - 1], t, o);
            str_buf[name.len] = 0;
            return @ptrCast(&str_buf);
        },
        user.vpiType => typeName(vtype),
        user.vpiDefName => blk: {
            if (strPropOf(t, o, prop)) |v| break :blk t.string(@fromBackingInt(v));
            status.fail("NOPROP", "vpi_get_str: a {s} has no vpiDefName", .{kind});
            return null;
        },
        user.vpiFile => blk: {
            const l = t.lineOf(o) orelse {
                status.fail("NOPROP", "vpi_get_str: no source location is recorded for a {s}", .{kind});
                return null;
            };
            break :blk t.string(l.file);
        },
        user.vpiDecompile => blk: {
            if (strPropOf(t, o, prop)) |v| break :blk t.string(@fromBackingInt(v));
            status.fail("NOPROP", "vpi_get_str: a {s} has no vpiDecompile", .{typeName(vtype)});
            return null;
        },
        // IEEE 1364-2005 §13.6: vpiModule's library binding; no config is NULL.
        user.vpiLibrary, user.vpiCell, user.vpiConfig => blk: {
            if (vtype != user.vpiModule) {
                status.fail("NOPROP", "vpi_get_str: a {s} has no library binding", .{kind});
                return null;
            }
            const v = strPropOf(t, o, prop) orelse return null;
            break :blk t.string(@fromBackingInt(v));
        },
        else => blk: {
            if (strPropOf(t, o, prop)) |v| break :blk t.string(@fromBackingInt(v));
            status.fail("NOPROP", "vpi_get_str: string property {d} is not answered for a {s}", .{ prop, kind });
            return null;
        },
    };
    return copyStr(s);
}

// ---- private ----

/// The properties old `vpi_get` answered per class (its `switch`): asked of
/// a class without one, the refusal is `propFail`'s, not "not answered".
fn isClassProp(prop: c_int) bool {
    return switch (prop) {
        user.vpiArray, user.vpiImplicitDecl, user.vpiAutomatic, user.vpiIsMemory, user.vpiTopModule, user.vpiTimeUnit, user.vpiTimePrecision, user.vpiSize, user.vpiScalar, user.vpiVector, user.vpiDirection, user.vpiPortIndex, user.vpiLocalParam, user.vpiConstType, user.vpiSigned, user.vpiNetType, user.vpiLineNo => true,
        else => false,
    };
}

/// String property `prop` of `o` (`Table.k.str_bit`), or null.
fn strPropOf(t: *const Table, o: Obj, prop: c_int) ?u32 {
    if (prop < 0 or prop >= Table.k.array_low) return null;
    return t.propOf(o, Table.k.str_bit | @as(u16, @intCast(prop)));
}

fn propFail(prop: c_int, kind: []const u8) c_int {
    assert(prop != user.vpiType); // every class answers vpiType
    status.fail("NOPROP", "vpi_get: a {s} has no property {d}", .{ kind, prop });
    return user.vpiUndefined;
}

fn copyStr(s: []const u8) [*c]u8 {
    assert(@intFromPtr(s.ptr) != @intFromPtr(&str_buf));
    const n = @min(s.len, str_buf.len - 1);
    @memcpy(str_buf[0..n], s[0..n]);
    str_buf[n] = 0;
    return @ptrCast(&str_buf);
}

test "vpi_get_real refuses outside an analog call" {
    try std.testing.expectEqual(@as(f64, @floatFromInt(user.vpiUndefined)), vpi_get_real(user.vpiStartTime, null));
    try std.testing.expectEqual(user.vpiError, status.vpi_chk_error(null));
}
