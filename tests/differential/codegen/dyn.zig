//! diff-codegen's host: a bundle of devices in (`devices`, a tuple of the
//! library root's, named by `names`: `o<k>` the old pipeline's, `n<k>` the new one's), one C
//! entry per device out, `cg_<decl>`, that sets a card by name, runs
//! `derive`/`setup` as a host does, and evaluates `eval` and `q` at one
//! point with every lane carried: the residual rows, their dense Jacobian,
//! the reactive rows (`contract.qRows`) and theirs; then what a host reads
//! beside them: the breakpoints and step bound after the accept, the noise
//! PSDs and AC phasors per branch. Each device is also held to itself: a
//! rejected step's `stateCtl(.revert)` must give back the point's rows,
//! and every lane must be its row's central-difference slope, except a row
//! the bundle's `fd_skip` names (research/codegen.md T0d): one `u64` row
//! mask per device, computed off its fixture's `Air` (`sides.zig`'s
//! `fdSkipMask`) for a row that reaches an op VerA's Jacobian defines by
//! rule, never by the fixture's name. A device with §9.17.3 limiter state
//! (`advanceIteration`) is differenced at its limiters' fixed point
//! (`settle`). The §4.5.15/§9.17.3 limiting hooks are compared too: `limit`
//! from the point to a quarter of it (`limit_old`, a step that clamps), its
//! `converged`, `seed`, and `limit_writes`; and each device's `limit` must
//! give the same corrections with every unknown outside `limit_reads`
//! poisoned (`checkReads`). A device that calls a §12.32 systf gets a fixed
//! linear `SystfHost` (`stub_systf`).
//! Cites: VAMS-2023 §5.6, §5.6.1.2 (the rows and charges a host reads),
//! §4.5.15, §4.6.3, §4.6.4, §9.17.2, §9.17.3, §12.32.
//!
//! Contents:
//! - `pub const vera_validate_contract`
//! - `pub fn exportDevice(comptime B: type, comptime name: []const u8) void`
//!
//! Each device also exports `cg_<decl>_facts`, a hash per `fact_names` entry
//! of the declaration's value (0 when the device does not declare it), and
//! the library `cg_fact_name(i)`, so diff-codegen names the fact that differs;
//! and `cg_<decl>_field_use`, `field_use` per `Instance` field by name.

const std = @import("std");
const assert = std.debug.assert;
const contract = @import("contract");
const osdi_tables = @import("osdi_dyn").tables;
/// The family's transcendentals: Gompute's, the rewrite's (`RefOptions.math`).
const math = @import("std_kernels").math;

/// Every device of the bundle is held to `contract.validate` (link's shim
/// reads this from the dyn).
pub const vera_validate_contract = true;

/// The noise analysis' sample frequencies [Hz]: a flicker corner below,
/// near and above the usual 1 kHz.
const noise_freqs = [_]f64{ 1, 1e3, 1e6 };
/// A central difference's bound, relative to the larger slope: its
/// truncation error at `h` = cbrt(eps) is ~eps^(2/3)·f'''/f' (1e-5 for
/// exp(x/vt) at vt = 26 mV); a dropped or flipped term is order 1.
const fd_rel = 1e-3;
/// How many rounding errors of each row value the difference may carry.
const fd_round = 16;
/// The most Newton iterates `settle` runs a point's limiters for: a clamp
/// of 0.5 V per iterate walks the widest drawn point (40 V) home in 80.
const settle_max = 256;
/// `limit`'s previous iterate, as a fraction of the point: a step of three
/// quarters of it, past pnjlim's 2·vt and a fetlim/limvds band at the
/// wide points, so the clamps fire.
const limit_old = 0.25;
/// `seed`'s "no value" (a NaN no arithmetic makes).
const seed_none: f64 = @bitCast(@as(u64, 0x7ff8_0000_0005_eed0));

/// §9.12 the invocation's arguments an odd step's instance gets (an even
/// step's gets none), so `$test$plusargs`/`$value$plusargs` see both a
/// match and a miss: prefixes, a repeated key, an empty value, and an
/// argument with no `+` that no search may match.
const plusargs = [_][:0]const u8{ "plain", "+feature", "+HELLO", "+unused=3", "+gain=7", "+gain=8", "+empty=" };
/// §9.19 step k's port connection mask, rotated left by k: port p is
/// connected at every other step, so `$port_connected` sees both answers.
const port_mask: u64 = 0x5555_5555_5555_5555;

/// §12.32 the host of every `systf_calls` entry: fixed linear functions
/// (`call`: k + Σ j·args[j−1], partial j; `out`: k + j + Σ (i + j)·args[i−1],
/// partial i + j), so both sides of a fixture see one application and a finite
/// difference checks both return and output-argument derivative lanes.
var stub_ctx: u8 = 0;
const stub_systf: contract.SystfHost = .{ .ctx = &stub_ctx, .call = stubCall, .out = stubOut };

/// `link`'s hook: exports `Run(D, skip).run` as `cg_<decl>` for every device
/// `D` of bundle `B`'s `devices`, named by its `names`, with the matching
/// row-skip mask of `B.fd_skip` (research/codegen.md T0d; all zero, every
/// row checked, when `B` declares none). `name` is the library's, unused.
pub fn exportDevice(comptime B: type, comptime name: []const u8) void {
    _ = name;
    @export(&pinMath, .{ .name = "cg_pin_math" });
    @export(&factName, .{ .name = "cg_fact_name" });
    const skips: [B.devices.len]u64 = if (@hasDecl(B, "fd_skip")) B.fd_skip else @splat(0);
    inline for (B.devices, B.names, skips) |D, n, skip| {
        @export(&Run(D, skip).run, .{ .name = "cg_" ++ n });
        @export(&Run(D, skip).unknowns, .{ .name = "cg_" ++ n ++ "_nu" });
        @export(&Run(D, skip).unknownName, .{ .name = "cg_" ++ n ++ "_u_name" });
        @export(&Run(D, skip).ports, .{ .name = "cg_" ++ n ++ "_ports" });
        @export(&Run(D, skip).site, .{ .name = "cg_" ++ n ++ "_site" });
        @export(&Facts(D).facts, .{ .name = "cg_" ++ n ++ "_facts" });
        @export(&Facts(D).masks, .{ .name = "cg_" ++ n ++ "_masks" });
        @export(&Facts(D).acDynSlots, .{ .name = "cg_" ++ n ++ "_ac_dyn_slots" });
        @export(&Facts(D).fieldUse, .{ .name = "cg_" ++ n ++ "_field_use" });
        @export(&Literal(D).literal, .{ .name = "cg_" ++ n ++ "_literal" });
    }
}

// ---- private ----

/// The contract declarations whose values diff-codegen compares when both
/// sides declare them (research/plan/switch.md P13a).
const fact_names = [_][:0]const u8{ "u_abstol", "u_kinds", "u_nodeset", "q_lte", "jac_const", "constant", "sim_reads", "limit_sim_reads", "lane_masks", "jac_rows", "q_rows", "q_pattern", "jac_pattern", "q_site_pattern", "deriv_reads", "ddx_reads", "state_class", "num_ports", "batch_ok", "ac_dyn_slots" };
const facts_n = fact_names.len;
/// `masks`' room: `deriv_reads` and 64 `jac_pattern` rows.
const masks_cap = 65;
/// `acDynSlots`' room; a longer list is judged by its `facts` hash alone.
const ac_dyn_cap = 1024;
comptime {
    assert(facts_n <= 32);
}

/// `fact_names[i]`, or null past the last.
fn factName(i: u32) callconv(.c) ?[*:0]const u8 {
    return if (i < facts_n) fact_names[i].ptr else null;
}

/// `cg_<decl>_literal`: the first difference between the OSDI host tables
/// `D` carries (`osdi_entries`, `osdi_param_fields`) and the ones the host
/// derives from its patterns and `Model` (`Tables(D).literal_error`), or
/// null when they agree or `D` carries neither.
fn Literal(comptime D: type) type {
    return struct {
        // A device with no unknown is no OSDI device (`Tables` asserts one).
        const text: ?[:0]const u8 = if (contract.nU(D) == 0 or (!@hasDecl(D, "osdi_entries") and !@hasDecl(D, "osdi_param_fields"))) null else if (osdi_tables.Tables(D).literal_error) |m| std.fmt.comptimePrint("{s}", .{m}) else null;
        fn literal() callconv(.c) ?[*:0]const u8 {
            return if (text) |t| t.ptr else null;
        }
    };
}

fn Facts(comptime D: type) type {
    return struct {
        /// Per `fact_names` entry: a hash of the value's `{any}` text, 0
        /// when `D` does not declare it. Text, not bytes: a struct's padding
        /// is undefined and `autoHash` refuses floats, while the text names
        /// enum tags and prints an `f64` by its shortest round trip, so two
        /// texts differ exactly when two values do.
        /// `deriv_reads` then each `jac_pattern` row into `out`, and their
        /// count; 0 when `D` declares either one not at all or past 64
        /// unknowns (diff-codegen then judges them by `facts` alone).
        fn masks(out: *[masks_cap]u64) callconv(.c) u32 {
            if (comptime (!@hasDecl(D, "deriv_reads") or !@hasDecl(D, "jac_pattern"))) return 0;
            if (comptime @TypeOf(D.deriv_reads) != u64) return 0;
            const n = D.jac_pattern.len;
            comptime assert(n + 1 <= masks_cap);
            out[0] = D.deriv_reads;
            for (D.jac_pattern, out[1..][0..n]) |row, *o| o.* = row;
            return n + 1;
        }

        /// `ac_dyn_slots` into `out` (as many as fit), and its length; 0
        /// when `D` declares none.
        fn acDynSlots(out: *[ac_dyn_cap]u32) callconv(.c) u32 {
            if (comptime !@hasDecl(D, "ac_dyn_slots")) return 0;
            const k = @min(D.ac_dyn_slots.len, ac_dyn_cap);
            @memcpy(out[0..k], D.ac_dyn_slots[0..k]);
            return @intCast(D.ac_dyn_slots.len);
        }

        /// `field_use[i]`'s bits into `bits` and its `Instance` field's
        /// name, or null past the last field or when `D` declares none:
        /// diff-codegen holds the new bits to the old per field name, as a
        /// superset (the two `Instance` layouts differ).
        fn fieldUse(i: u32, bits: *u8) callconv(.c) ?[*:0]const u8 {
            if (comptime !@hasDecl(D, "field_use")) return null;
            const names = @typeInfo(D.Instance).@"struct".field_names;
            const uses: [names.len]u8 = @bitCast(D.field_use);
            if (i >= names.len) return null;
            bits.* = uses[i];
            return names[i].ptr;
        }

        /// `sim_reads` and `limit_sim_reads` are their bits instead
        /// (`simBits`): diff-codegen holds the new set to the old as a
        /// superset, not equal.
        fn facts(out: *[facts_n]u64) callconv(.c) void {
            inline for (fact_names, out) |name, *o| {
                const bits = comptime std.mem.eql(u8, name, "sim_reads") or std.mem.eql(u8, name, "limit_sim_reads");
                o.* = if (!@hasDecl(D, name)) 0 else if (bits) simBits(@field(D, name)) else hashOf(@field(D, name));
            }
        }
    };
}

/// A `contract.SimReads` as bits (`t` 1, `dt` 2, `iteration` 4) under bit
/// 63, so it is never 0 ("not declared").
fn simBits(r: anytype) u64 {
    return @as(u64, 1) << 63 | @as(u64, @intFromBool(r.t)) | @as(u64, @intFromBool(r.dt)) << 1 | @as(u64, @intFromBool(r.iteration)) << 2;
}

fn hashOf(value: anytype) u64 {
    const v = if (@typeInfo(@TypeOf(value)) == .pointer and @typeInfo(@TypeOf(value)).pointer.size == .one) value.* else value;
    var buffer: [256]u8 = undefined;
    var h: std.Io.Writer.Hashing(std.hash.Wyhash) = .initHasher(.init(0), &buffer);
    h.writer.print("{any}", .{v}) catch unreachable; // unreachable: the hashing drain never fails
    h.writer.flush() catch unreachable; // unreachable: as above
    const got = h.hasher.final();
    assert(h.writer.end == 0);
    return got | 1; // never 0, which means "not declared"
}

/// Pins which libm both sides' libraries call. A shared library whose code
/// needs any compiler_rt helper (an `i128` division, a stack probe) links
/// compiler_rt's archive member, and with it compiler_rt's musl-ported
/// `cos`, `sincos` and `exp`, which then bind every math call in the
/// library; one that needs none binds glibc's libm. The two differ in the
/// last bit (cos.va at point 82: glibc correctly rounded, musl 1 ulp off),
/// so a batch's old library and new library computed different `cos`
/// values from the same source. This `__divti3` makes every library pull
/// compiler_rt, so both sides call one `cos`.
fn pinMath(a: *const i128, b: *const i128) callconv(.c) i128 {
    return @divTrunc(a.*, b.*);
}

fn stubCall(_: *anyopaque, k: usize, args: []const f64, partials: []f64) f64 {
    var v: f64 = @floatFromInt(k);
    for (args, partials, 1..) |a, *p, j| {
        p.* = @floatFromInt(j);
        v += p.* * a;
    }
    return v;
}

fn stubOut(_: *anyopaque, k: usize, j: usize, args: []const f64, partials: []f64) f64 {
    var v: f64 = @floatFromInt(k + j);
    for (args, partials, 1..) |a, *p, i| {
        p.* = @floatFromInt(i + j);
        v += p.* * a;
    }
    return v;
}

/// The entry of device `D`; `fd_skip`'s bit `r` (research/codegen.md T0d)
/// skips `checkJacobian`'s check of row `r` entirely: a central difference
/// is no oracle for a row that reaches `ddx`, `vera_nodiff`, an
/// `integer`<->`real` cast, `$realtobits`/`$bitstoreal` or `%`/`fmod`,
/// whose Jacobian VerA defines by rule rather than as that limit. Every
/// other row is still checked, so a planted fault on a smooth row still
/// goes red.
fn Run(comptime D: type, comptime fd_skip: u64) type {
    return struct {
        const n = contract.nU(D);
        // `u32` lanes: a `u8` table holds 255 unknowns (`RefFamily`).
        const S = contract.RefFamily(f64, &std.simd.iota(u32, n), .{ .math = math });
        const V = contract.RefFamily(f64, &@as([n]u32, @splat(std.math.maxInt(u32))), .{ .math = math });
        /// The rows, their Jacobian, the reactive rows and theirs.
        const len = 2 * n + 2 * n * n;
        /// The reals past `len`: 3 breakpoint values, `stateCtl(.query)`'s
        /// answer after `updateState` (1 or 0), the noise PSD per
        /// (row, col) at each of `noise_freqs`, the AC stimuli's real
        /// and imaginary parts per (row, col), `acDyn`'s real and imaginary
        /// parts per slot at each of `ac_dyn_omegas`, then `limiting`'s.
        const extras = 4 + (noise_freqs.len + 2 + 2 * ac_dyn_omegas.len) * n * n + limit_len;
        /// `limiting`'s reals: `limit`'s `x`, its `converged` (2 without a
        /// `limit`), `seed` (`seed_none` for null) and `limit_writes`' bits.
        const limit_len = 3 * n + 1;
        /// `acDyn`'s angular frequencies: 1 kHz and 1 GHz (a 1 ns delay's
        /// phase is small at one and a quarter turn past at the other).
        const ac_dyn_omegas = [_]f64{ 2.0 * std.math.pi * 1e3, 2.0 * std.math.pi * 1e9 };
        /// `eval` writes `Instance` (§9.7.3 status, table samples), so a
        /// second evaluation at one point is not the first's twin.
        const mutable = @hasDecl(D, "mutable_eval") and D.mutable_eval;
        /// `slopes`' answer: per row, a central difference and its rounding.
        const Slopes = struct { fd: [2 * n]f64, round: [2 * n]f64 };

        /// |U|.
        fn unknowns() callconv(.c) u32 {
            return n;
        }

        /// `num_ports`: an `unknowns: old drops` ruling holds it exactly.
        fn ports() callconv(.c) u32 {
            return D.num_ports;
        }

        /// `U`'s unknown `i` by name, or null past the last: what a
        /// `codegen.rulings` `unknowns: old drops` names.
        fn unknownName(i: u32) callconv(.c) ?[*:0]const u8 {
            const names = @typeInfo(D.U).@"enum".field_names;
            return if (i < names.len) names[i].ptr else null;
        }

        /// §9.4 `say_sites[i]`'s format, its length in `fmt_len`, the
        /// values its records carry in `nargs` and which are i64s in `ints`
        /// (`nargs` flags, null when none is), or null past the last site.
        fn site(i: u32, fmt_len: *usize, nargs: *u32, ints: *?[*]const bool) callconv(.c) ?[*]const u8 {
            const sites: []const contract.SaySite = if (@hasDecl(D, "say_sites")) &D.say_sites else &.{};
            if (i >= sites.len) return null;
            fmt_len.* = sites[i].fmt.len;
            nargs.* = sites[i].nargs;
            ints.* = if (sites[i].ints.len != 0) sites[i].ints.ptr else null;
            return sites[i].fmt.ptr;
        }

        /// A status record's cells: marker, code, 4 arguments, int mask.
        const status_cells = 7;

        /// The instance and state a transient carries from one step to the next.
        var inst: D.Instance = .{};
        var state: if (@hasDecl(D, "State")) D.State else void = undefined;
        /// Whether this process ran a step: the oracle's child that
        /// resumes past a point where every side stopped starts there.
        var started = false;
        /// Whether §5.2.1 `analog initial` completed without latching a
        /// §9.7.3 status: while false, simulation has not proceeded past
        /// initialization (§9.7.3).
        var initialized = false;
        /// Whether a `settle` of this step's Jacobian check ran out of
        /// iterates: the step fails (-9), never skips.
        var unsettled = false;

        /// Step `step` of a transient: sets the card (`names[k]` =
        /// `vals[k]`), evaluates at `x` and time `t`, writes `len + extras`
        /// reals to `out` (`rowsAt`'s, then the breakpoints after the
        /// accept, `stateCtl(.query)` and `smallSignal`'s), then accepts the point
        /// (`updateState`, `stateCtl .commit`), as a host does. Step 0
        /// starts a fresh instance (`initState`) in `analog initial`
        /// (§5.2.1), and so does a process's first step; a fresh instance
        /// gets `stub_systf` as its §12.32 host. Each step's card connects
        /// `port_mask` rotated by `step` and an odd step's instance gets
        /// `plusargs`. Returns 0; -1 when `n_x` is
        /// not |U|, -2 when `out` is short, -3 when a name is no field of
        /// `Model`, -4 when the display records pass `say_cap`, -5 when a
        /// rejected step moved the rows (`checkRevert`), -6 when a lane
        /// is not its row's slope (`checkJacobian`), -7 when `evalQ`
        /// is not `eval` and `q` (`checkFused`) and -8 when `limit` reads
        /// an unknown outside `limit_reads` (`checkReads`), the why in
        /// `out[0..5]`; -9 when the point's limiters did not settle in
        /// `settle_max` iterates (`settle`); -10 when a unit step on a
        /// column outside `deriv_reads` moves a row by other than its
        /// `jac_const` partial (`checkAffine`).
        /// `say_buf[0..say_len]` holds the point's §9.4 records (`D.say`),
        /// then its §9.7.3 status latch when one is set (`status_cells`).
        fn run(names: [*]const [*:0]const u8, vals: [*]const f64, n_params: u32, x: [*]const f64, n_x: u32, t: f64, step: u32, out: [*]f64, out_len: u32, say_buf: [*]f64, say_cap: u32, say_len: *u32) callconv(.c) i32 {
            if (n_x != n) return -1;
            if (out_len < len + extras) return -2;
            var m: D.Model = .{};
            // A host names every card entry it writes (§9.19, `setGiven`).
            for (names[0..n_params], vals[0..n_params]) |nm, v| {
                if (!set(&m, std.mem.span(nm), v)) return -3;
                if (@hasDecl(D.Model, "setGiven")) D.Model.setGiven(&m, std.mem.span(nm));
            }
            // §9.19 the host writes the card's connections before `derive`.
            if (@hasField(D.Model, "port_connected__")) m.port_connected__ = std.math.rotl(u64, port_mask, step);
            if (@hasDecl(D, "derive")) D.derive(V, &m);
            if (@hasDecl(D, "setup")) D.setup(V, &m);
            // A fresh instance's first point is a transient's operating
            // point, which a host solves at dt = 0; so is every eighth
            // point from 5 on, with history present: what each device's
            // `dt > 0` and `dt == 0` guards tell apart (L11 T12b).
            const fresh = step == 0 or !started;
            const dt: f64 = if (fresh or step % 8 == 5) 0 else 1e-9;
            if (fresh) {
                started = true;
                initialized = false;
                inst = .{};
                if (@hasField(D.Instance, "systf")) inst.systf = &stub_systf;
                if (@hasDecl(D, "initState")) state = D.initState(&m, &inst);
            }
            if (@hasField(D.Instance, "plusargs")) inst.plusargs = if (step % 2 == 1) &plusargs else &.{};
            if (@hasDecl(D, "setupInstance")) D.setupInstance(&m, &inst);
            // §5.2.1: each parameter-sweep card change re-executes `analog
            // initial`, and §9.7.3: while initialization aborted on a status
            // latch, simulation has not proceeded past initialization.
            const sim: contract.SimState = .{ .t = t, .dt = dt, .kind = .tran, .analog_initial = !initialized or n_params != 0, .initial_step = step == 0, .iteration = 2 };
            const xv: [n]f64 = x[0..n].*;
            const before = inst;
            const r = rowsAt(&xv, &m, &inst, sim, false);
            out[0..len].* = r;
            if (!checkFused(&r, &xv, &m, before, sim, out)) return -7;
            if (!mutable) {
                // Every 7th point is first rejected, as a host's retry.
                if (step % 7 == 6 and !checkRevert(&r, &xv, &m, sim, out)) return -5;
                unsettled = false;
                if (!checkJacobian(&r, &xv, &m, sim, out)) return -6;
                if (unsettled) return -9;
                if (!checkAffine(&r, &xv, &m, sim, out)) return -10;
            }
            const e = out[len..][0..extras];
            e[3] = 0;
            smallSignal(e[4..][0 .. extras - 4 - limit_len], &xv, &m, sim);
            if (!limiting(e[extras - limit_len ..], &xv, &m, sim, out)) return -8;
            // §9.4.6 the display records at the accepted point, before
            // its state moves (as the runner's `sayPoint`).
            say_len.* = 0;
            if (@hasDecl(D, "say")) {
                var s: contract.Say = .{ .buf = say_buf[0..say_cap] };
                D.say(S, &xv, &m, &inst, sim, &s);
                if (s.lost != 0) return -4;
                say_len.* = @intCast(s.len);
            }
            // §9.7.3 the point's status latch, after the records: `-1`,
            // the code, the 4 arguments and the mask of those that are
            // i64 bits (`contract.StatusSite.ints`), so the oracle compares
            // a `$fatal`/`$error` argument as it does a record value.
            if (@hasField(D.Instance, "vera_status__") and inst.vera_status__ != 0) {
                if (say_cap - say_len.* < status_cells) return -4;
                const latched = contract.statusSite(D, &inst) orelse unreachable; // a code `D` latched names its site
                var mask: u32 = 0;
                for (latched.ints, 0..) |int, j| mask |= @as(u32, @intFromBool(int)) << @intCast(j);
                const cells = say_buf[say_len.*..][0..status_cells];
                cells[0] = -1;
                cells[1] = @floatFromInt(inst.vera_status__);
                cells[2..6].* = inst.vera_status_args__;
                cells[6] = @floatFromInt(mask);
                say_len.* += status_cells;
            }
            if (@hasDecl(D, "updateState")) {
                _ = D.updateState(V, &m, &inst, xv, &state, sim);
                // A host asks before it accepts: a flipped latch rejects.
                if (@hasDecl(D, "stateCtl")) e[3] = @floatFromInt(@intFromBool(D.stateCtl(&m, &inst, &state, .query)));
                if (@hasDecl(D, "stateCtl")) _ = D.stateCtl(&m, &inst, &state, .commit);
            }
            if (!(@hasField(D.Instance, "vera_status__") and inst.vera_status__ != 0)) initialized = true;
            // §9.17.2 what a host reads after the accepted step: the next
            // breakpoints and the step bound, +inf for none.
            const inf = std.math.inf(f64);
            e[0] = if (@hasDecl(D, "nextBreakpoint")) D.nextBreakpoint(&m, t) orelse inf else inf;
            e[1] = if (@hasDecl(D, "pendingBreakpoint")) D.pendingBreakpoint(&inst, t) orelse inf else inf;
            e[2] = if (@hasField(D.Instance, "bound_step")) inst.bound_step else inf;
            return 0;
        }

        /// `len` reals at `xv`: the rows, their Jacobian row-major with
        /// `jac_const` added (a host adds the constant partials of the
        /// columns outside `deriv_reads`), the reactive rows and theirs.
        /// `fused`: both from one `evalQ`, else `eval` then `q`.
        fn rowsAt(xv: *const [n]f64, m: *const D.Model, in: *D.Instance, sim: contract.SimState, comptime fused: bool) [len]f64 {
            var o: [len]f64 = undefined;
            const both = if (fused) D.evalQ(S, xv, m, in, sim) else {};
            const r = if (fused) both.res else D.eval(S, xv, m, in, sim);
            inline for (0..n) |i| {
                o[i] = r[i].val();
                o[n + i * n ..][0..n].* = contract.denseRow(n, r[i]);
            }
            const qo = o[n + n * n ..];
            if (@hasDecl(D, "q") and contract.nQ(D) != 0) {
                const qr = contract.qRows(D, S, if (fused) both.q else D.q(S, xv, m, in, sim));
                inline for (0..n) |i| {
                    qo[i] = qr[i].val();
                    qo[n + i * n ..][0..n].* = contract.denseRow(n, qr[i]);
                }
            } else @memset(qo[0 .. n + n * n], 0);
            inline for (comptime contract.jacConst(D)) |c| if (contract.jacConstApplies(D, c, m, false)) {
                const at = @as(usize, @backingInt(c.row)) * n + @backingInt(c.col);
                o[n + at] += c.g;
                qo[n + at] += c.c;
            };
            return o;
        }

        /// Whether a rejected step leaves the point's rows as they were:
        /// `updateState` on a copy, `stateCtl(.revert)`, then `rowsAt`
        /// again must give `r` bit for bit (the contract's revert:
        /// "working := accepted, for every field `updateState` advances").
        /// On a miss `out[0..3]` is the value's index and the two values.
        fn checkRevert(r: *const [len]f64, xv: *const [n]f64, m: *const D.Model, sim: contract.SimState, out: [*]f64) bool {
            if (!@hasDecl(D, "updateState") or !@hasDecl(D, "stateCtl")) return true;
            var c = inst;
            var s = state;
            _ = D.updateState(V, m, &c, xv.*, &s, sim);
            _ = D.stateCtl(m, &c, &s, .revert);
            const b = rowsAt(xv, m, &c, sim, false);
            for (r, &b, 0..) |va, vb, i| {
                if (@as(u64, @bitCast(va)) == @as(u64, @bitCast(vb)) or (va != va and vb != vb)) continue;
                out[0..3].* = .{ @floatFromInt(i), va, vb };
                return false;
            }
            return true;
        }

        /// Whether `evalQ` from the instance `before` the point gives `r`,
        /// `eval` then `q`'s values, bit for bit: one core evaluation must
        /// pair the rows with the charges of the same point (a host calls
        /// `evalQ`, lib/osdi_dyn). On a miss `out[0..3]` is the value's
        /// index, `r`'s value and `evalQ`'s.
        fn checkFused(r: *const [len]f64, xv: *const [n]f64, m: *const D.Model, before: D.Instance, sim: contract.SimState, out: [*]f64) bool {
            if (!@hasDecl(D, "evalQ")) return true;
            var c = before;
            const b = rowsAt(xv, m, &c, sim, true);
            for (r, &b, 0..) |va, vb, i| {
                if (@as(u64, @bitCast(va)) == @as(u64, @bitCast(vb)) or (va != va and vb != vb)) continue;
                out[0..3].* = .{ @floatFromInt(i), va, vb };
                return false;
            }
            return true;
        }

        /// Whether every derivative lane is its row's slope, by a central
        /// difference (spice-engine §5) at `h` = cbrt(eps)·max(1, |x_j|)
        /// and again at h/2, extrapolated (Richardson): within `fd_rel` of the largest of the two and
        /// of the row's lanes, plus `fd_round` rounding errors of the rows
        /// the difference subtracts. Where the two differences disagree
        /// with each other the row is not smooth at this scale (a jump, a
        /// pole): no slope to check. A non-finite value passes too, and so
        /// does a row `fd_skip` names (research/codegen.md T0d): a central
        /// difference is no oracle for a row whose declared Jacobian is a
        /// VerA rule, not that limit. On a miss `out[0..5]` is the row
        /// (from `n` on, reactive row k − n), the column, the lane, the
        /// difference and `h`.
        fn checkJacobian(r_point: *const [len]f64, xv: *const [n]f64, m: *const D.Model, sim: contract.SimState, out: [*]f64) bool {
            var base = inst;
            var settled: [len]f64 = undefined;
            const r = if (comptime @hasDecl(D, "advanceIteration")) blk: {
                settled = settle(xv, m, &base, sim) orelse return true; // `unsettled` is set
                break :blk &settled;
            } else r_point;
            for (0..n) |j| {
                const h = std.math.cbrt(std.math.floatEps(f64)) * @max(1.0, @abs(xv[j]));
                const a = slopes(xv, m, &base, sim, j, h);
                const b = slopes(xv, m, &base, sim, j, h / 2);
                for (0..2 * n) |k| {
                    // `fd_skip` names rows below 64 only (`fdSkipMask`).
                    if (k % n < 64 and (fd_skip >> @intCast(k % n)) & 1 != 0) continue;
                    // Row k's lanes: resistive, then reactive.
                    const lanes = if (k < n) r[n + k * n ..][0..n] else r[2 * n + n * n + (k - n) * n ..][0..n];
                    const d = lanes[j];
                    // Richardson: the h² truncation term cancels.
                    const fd = (4 * b.fd[k] - a.fd[k]) / 3;
                    if (!std.math.isFinite(fd) or !std.math.isFinite(d)) continue;
                    var big = @max(@abs(d), @abs(fd));
                    for (lanes) |l| big = @max(big, @abs(l));
                    const tol = fd_rel * big + 2 * @max(a.round[k], b.round[k]);
                    if (@abs(a.fd[k] - b.fd[k]) > tol) continue;
                    if (@abs(fd - d) <= tol) continue;
                    out[0..5].* = .{ @floatFromInt(k), @floatFromInt(j), d, fd, h };
                    return false;
                }
            }
            return true;
        }

        /// Whether every column outside `deriv_reads` is what
        /// `contract.derivReads` promises: each row affine in it, with
        /// `jac_const`'s partial as the slope. Certificate: a unit step on
        /// that column, from the point, must move every row (resistive, then
        /// reactive) by exactly the partial `r` already holds (`rowsAt`
        /// added `jac_const`), to the rows' rounding; no lane is read, so a
        /// jump or a kink the lanes cannot see is caught too (gates.zig's
        /// `narrowCheck`, run at every drawn point instead of a testbench's).
        /// A device with §9.17.3 limiters is not stepped: its rows at an
        /// unsettled iterate are a clamp's. A non-finite row passes. On a
        /// miss `out[0..5]` is the row (from `n` on, reactive row k − n), the
        /// column, the declared partial, the move and 1.
        fn checkAffine(r: *const [len]f64, xv: *const [n]f64, m: *const D.Model, sim: contract.SimState, out: [*]f64) bool {
            if (comptime @hasDecl(D, "advanceIteration")) return true;
            const reads = contract.derivReads(D);
            for (0..n) |j| {
                if ((reads >> @intCast(j)) & 1 != 0) continue;
                var xs = xv.*;
                xs[j] += 1;
                var c = inst;
                const b = rowsAt(&xs, m, &c, sim, false);
                for (0..2 * n) |k| {
                    const v = if (k < n) k else n + n * n + (k - n);
                    const partial = if (k < n) r[n + k * n + j] else r[2 * n + n * n + (k - n) * n + j];
                    const moved = b[v] - r[v];
                    if (!std.math.isFinite(moved) or !std.math.isFinite(partial)) continue;
                    if (@abs(moved - partial) <= 1e-9 * @max(@abs(r[v]), @abs(b[v])) + 1e-300) continue;
                    out[0..5].* = .{ @floatFromInt(k), @floatFromInt(j), partial, moved, 1 };
                    return false;
                }
            }
            return true;
        }

        /// Per row (resistive, then reactive), the central difference of
        /// its value along unknown `j` at step `h`, and the rounding it may
        /// carry (`fd_round` ulps of each value it subtracts, over 2h).
        /// Each side is evaluated from `base` (settled at each side again
        /// when the device limits; one that does not settle sets
        /// `unsettled`, and the step fails).
        fn slopes(xv: *const [n]f64, m: *const D.Model, base: *const D.Instance, sim: contract.SimState, j: usize, h: f64) Slopes {
            var xp = xv.*;
            var xm = xv.*;
            xp[j] += h;
            xm[j] -= h;
            const nan: [len]f64 = @splat(std.math.nan(f64));
            var cp = base.*;
            var cm = base.*;
            const rp = if (comptime @hasDecl(D, "advanceIteration")) settle(&xp, m, &cp, sim) orelse nan else rowsAt(&xp, m, &cp, sim, false);
            const rm = if (comptime @hasDecl(D, "advanceIteration")) settle(&xm, m, &cm, sim) orelse nan else rowsAt(&xm, m, &cm, sim, false);
            var o: Slopes = undefined;
            for (0..2 * n) |k| {
                const v = if (k < n) k else n + n * n + (k - n);
                o.fd[k] = (rp[v] - rm[v]) / (2 * h);
                o.round[k] = fd_round * std.math.floatEps(f64) * (@abs(rp[v]) + @abs(rm[v])) / h;
            }
            return o;
        }

        /// §9.17.3 the rows at `xv` once its limiters have settled: Newton
        /// iterates at the fixed point `xv` (`advanceIteration` on `c`,
        /// then `rowsAt`) until two in a row give the same bits, or null
        /// past `settle_max`, which sets `unsettled`: the step fails. A central difference across a limiter that
        /// is still clamping measures the clamp (its value parks at the
        /// previous iterate's, slope 0), while the lane is by §9.17.3's
        /// Newton linearization the access function's (`zLimitUf`); at the
        /// fixed point "the return value of the $limit() function is the
        /// value of the access function", so there the difference is the
        /// lane's oracle and every row is still checked.
        fn settle(xv: *const [n]f64, m: *const D.Model, c: *D.Instance, sim: contract.SimState) ?[len]f64 {
            var prev = rowsAt(xv, m, c, sim, false);
            for (0..settle_max) |_| {
                D.advanceIteration(V, m, c, xv.*, sim);
                const now = rowsAt(xv, m, c, sim, false);
                if (std.mem.eql(u64, @ptrCast(&prev), @ptrCast(&now))) return now;
                prev = now;
            }
            unsettled = true;
            return null;
        }

        /// §4.5.15/§9.17.3 the limiting hooks at the point, into `e`
        /// (`limit_len` reals): `limit` from `xv` to `limit_old`·`xv`'s
        /// limited image, its verdict, `seed`, and `limit_writes`' bits.
        /// False when `checkReads` fails, the why in `out[0..3]`.
        fn limiting(e: []f64, xv: *const [n]f64, m: *const D.Model, sim: contract.SimState, out: [*]f64) bool {
            std.debug.assert(e.len == limit_len);
            @memset(e, 0);
            const writes = contract.limitWrites(D);
            for (0..n) |u| e[2 * n + 1 + u] = @floatFromInt((writes >> @intCast(u)) & 1);
            if (@hasDecl(D, "seed")) {
                for (D.seed(V, m, &inst, sim), e[n + 1 ..][0..n]) |v, *o| o.* = v orelse seed_none;
            } else @memset(e[n + 1 ..][0..n], seed_none);
            if (!@hasDecl(D, "limit")) {
                e[n] = 2;
                return true;
            }
            var old: [n]f64 = undefined;
            for (&old, xv) |*o, v| o.* = limit_old * v;
            const res = D.limit(V, m, &inst, xv.*, old, sim);
            e[0..n].* = res.x;
            e[n] = @floatFromInt(@intFromBool(res.converged));
            return checkReads(xv, &old, res.x, m, sim, out);
        }

        /// Whether `limit` gives `x`, its corrections from `cur` and `old`,
        /// with every unknown outside `limit_reads` a NaN (a host gathers
        /// only those): `limit_reads` is a superset. On a miss `out[0..3]`
        /// is the unknown and the two values.
        fn checkReads(cur: *const [n]f64, old: *const [n]f64, x: [n]f64, m: *const D.Model, sim: contract.SimState, out: [*]f64) bool {
            const reads = contract.limitReads(D);
            const writes = contract.limitWrites(D);
            var c = cur.*;
            var o = old.*;
            for (0..n) |u| if ((reads >> @intCast(u)) & 1 == 0) {
                c[u] = std.math.nan(f64);
                o[u] = std.math.nan(f64);
            };
            const y = D.limit(V, m, &inst, c, o, sim).x;
            for (0..n) |u| {
                if ((writes >> @intCast(u)) & 1 == 0) continue;
                if (@as(u64, @bitCast(x[u])) == @as(u64, @bitCast(y[u]))) continue;
                out[0..3].* = .{ @floatFromInt(u), x[u], y[u] };
                return false;
            }
            return true;
        }

        /// §4.6.3/§4.6.4 what a small-signal host reads at the point,
        /// binned by branch (row, col): the noise PSD at each of
        /// `noise_freqs` (coeff²·(white + flicker/f^ef), or the table at
        /// f), then the AC stimuli's real and imaginary parts.
        // ponytail: correlation (`corr_with`, shared `source`) is not
        // compared; add it with the first fixture whose generators correlate.
        fn smallSignal(e: []f64, xv: *const [n]f64, m: *const D.Model, sim: contract.SimState) void {
            @memset(e, 0);
            if (@hasDecl(D, "noisePsd")) {
                var sn = sim;
                sn.kind = .noise;
                const psd = D.noisePsd(V, xv.*, m, &inst, sn);
                for (D.noise_gens, psd) |g, p| for (noise_freqs, 0..) |f, fi| {
                    // `noise_tables` is `[_]contract.NoiseTable{...}`: a
                    // device with no table-kind generator emits it at
                    // length 0, and `D.noise_tables[k]` (`noiseTable`'s
                    // own body) is a compile error on a `[0]T` regardless
                    // of `g.table`'s runtime value, so the length (not
                    // just the decl) must be comptime-false first.
                    const table: ?f64 = if (comptime @hasDecl(D, "noise_tables") and D.noise_tables.len != 0) if (g.table) |k| contract.noiseTableAt(contract.noiseTable(D, m, k), f) else null else null;
                    const shape = table orelse p.white + p.flicker / std.math.pow(f64, f, p.ef);
                    e[(fi * n + g.row) * n + g.col] += p.coeff * p.coeff * shape;
                };
            }
            if (@hasDecl(D, "acStim")) {
                var sa = sim;
                sa.kind = .ac;
                const ac = e[noise_freqs.len * n * n ..];
                for (D.ac_gens, D.acStim(V, xv.*, m, &inst, sa)) |g, p| {
                    ac[@as(usize, g.row) * n + g.col] += p.mag * @cos(p.phase);
                    ac[n * n + @as(usize, g.row) * n + g.col] += p.mag * @sin(p.phase);
                }
            }
            // §4.5.7/§4.5.11/§4.5.12 the frequency-dependent slots (NX3:
            // a delay under `ddt` had none, and nothing compared them).
            if (@hasDecl(D, "acDyn")) {
                var sa = sim;
                sa.kind = .ac;
                const dyn_out = e[(noise_freqs.len + 2) * n * n ..];
                for (ac_dyn_omegas, 0..) |w, k| {
                    var z: [D.ac_dyn_slots.len]std.math.Complex(f64) = undefined;
                    D.acDyn(f64, m, &inst, xv, sa, w, &z);
                    for (D.ac_dyn_slots, z) |s, v| {
                        dyn_out[2 * k * n * n + s] = v.re;
                        dyn_out[(2 * k + 1) * n * n + s] = v.im;
                    }
                }
            }
        }

        /// Writes `v` to `Model` field `name` when it is a number. A
        /// runtime search of a comptime table, one setter per field: the
        /// unrolled `inline for` of `eql`s it replaces cost Zig's Sema time
        /// quadratic in the fields (a 4096-parameter card: 49 of 52 s).
        fn set(m: *D.Model, name: []const u8, v: f64) bool {
            comptime assert(setters.len == @typeInfo(D.Model).@"struct".field_names.len);
            assert(name.len <= std.math.maxInt(u16));
            for (setters) |e| if (std.mem.eql(u8, e.name, name)) {
                const f = e.set orelse return false;
                f(m, v);
                return true;
            };
            return false;
        }

        const Setter = struct { name: []const u8, set: ?*const fn (*D.Model, f64) void };
        const setters = blk: {
            @setEvalBranchQuota(100_000);
            const info = @typeInfo(D.Model).@"struct";
            var out: [info.field_names.len]Setter = undefined;
            for (&out, info.field_names, info.field_types) |*o, f, T| o.* = .{
                .name = f,
                .set = switch (@typeInfo(T)) {
                    .float, .int => &setterOf(f).write,
                    else => null, // else: a field the oracle does not draw (a string, a table)
                },
            };
            const final = out;
            break :blk final;
        };

        fn setterOf(comptime f: []const u8) type {
            return struct {
                fn write(m: *D.Model, v: f64) void {
                    const T = @FieldType(D.Model, f);
                    @field(m, f) = switch (@typeInfo(T)) {
                        .float => @floatCast(v),
                        .int => std.math.lossyCast(T, v),
                        else => comptime unreachable, // else: `setters` names only numbers
                    };
                }
            };
        }
    };
}
