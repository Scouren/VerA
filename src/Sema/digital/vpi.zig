//! The VPI side tables of the digital lowering (§C5 of research/plan/vpi.md):
//! a site per construct the object model places (`site`, written only under
//! `Options.vpi`) -> `Lowered.vpi` (`finish`) -> what the emitter
//! (`src/codegen/vpi.zig`) asks of it (`lookup`, `sitesOf`, `siteOf`). The
//! emitter never resolves a name, folds a constant or re-elaborates: the
//! frames and names that bound every declaration are kept as they were.
//! Cites: IEEE 1364-2005 §26.6, §12.4, §12.5.
//!
//! Contents:
//! - `pub fn site(l: *Lower, kind: VpiSite.Kind, inst: Inst.Index, value: u32) Error!void`
//! - `pub fn siteIn(l: *Lower, frame: u32, kind: VpiSite.Kind, inst: Inst.Index, value: u32) Error!void`
//! - `pub fn retain(l: *Lower, r: Inst.Ref) Error!void`
//! - `pub fn finish(l: *Lower) Error!?Vpi`
//! - `pub fn lookup(v: *const Vpi, vir: *const Vir, from: u32, decl: Inst.Index) ?*const Name`
//! - `pub fn sitesOf(v: *const Vpi, frame: u32, inst: Inst.Index, kind: VpiSite.Kind) []const VpiSite`
//! - `pub fn siteOf(v: *const Vpi, frame: u32, inst: Inst.Index, kind: VpiSite.Kind) ?u32`

const std = @import("std");
const assert = std.debug.assert;
const vams = @import("vams");
const digital = @import("../digital.zig");
const canonical = @import("../decl.zig").canonical;
const expr = @import("expr.zig");
const Lower = digital.Lower;
const Error = digital.Error;
const Vpi = digital.Vpi;
const VpiSite = digital.VpiSite;
const ImplicitNet = digital.ImplicitNet;
const Name = digital.Name;
const Vir = vams.Vir;
const Inst = Vir.Inst;

/// Records a site in the frame being compiled; a no-op unless `l.options.vpi`.
pub fn site(l: *Lower, kind: VpiSite.Kind, inst: Inst.Index, value: u32) Error!void {
    return siteIn(l, l.frame, kind, inst, value);
}

/// Records a site keyed by frame `frame`; a no-op unless `l.options.vpi`.
pub fn siteIn(l: *Lower, frame: u32, kind: VpiSite.Kind, inst: Inst.Index, value: u32) Error!void {
    if (!l.options.vpi) return;
    assert(frame < l.frames.items.len);
    try l.vpi_sites.append(l.a, .{ .frame = frame, .inst = inst, .kind = kind, .value = value });
}

/// Lowers `r` self-determined in `l.frame` and records an `.expr` site for
/// it: the row a §26.6.19(e) argument handle evaluates on each read. A
/// form with no value on its own (Unsupported or Rejected) gets none.
/// A no-op unless `l.options.vpi`.
pub fn retain(l: *Lower, r: Inst.Ref) Error!void {
    if (!l.options.vpi) return;
    const i = r.toIndex() orelse return;
    const row = expr.self_(l, r, 0) catch |e| switch (e) {
        error.Unsupported, error.Rejected => return,
        error.OutOfMemory => return error.OutOfMemory,
    };
    try site(l, .expr, i, row);
}

/// `Lowered.vpi`: the frames, names and implicit nets as bound, and the
/// sites sorted by (frame, inst, kind), stable. Null unless `l.options.vpi`.
pub fn finish(l: *Lower) Error!?Vpi {
    if (!l.options.vpi) return null;
    const implicit = try l.a.alloc(ImplicitNet, l.implicit.count());
    var it = l.implicit.iterator();
    var k: usize = 0;
    while (it.next()) |e| : (k += 1) implicit[k] = .{ .frame = e.key_ptr.frame, .name = e.key_ptr.name, .row = e.value_ptr.* };
    assert(k == implicit.len);
    // The order they were made: each one's `names` row.
    std.mem.sort(ImplicitNet, implicit, {}, struct {
        fn lt(_: void, a: ImplicitNet, b: ImplicitNet) bool {
            if (a.frame != b.frame) return a.frame < b.frame;
            return a.row < b.row;
        }
    }.lt);
    const sites = l.vpi_sites.items;
    std.sort.block(VpiSite, sites, {}, siteLess);
    return .{
        .frames = l.frames.items,
        .names = l.names.items,
        .instance_frame = l.instance_frame,
        .implicit = implicit,
        .sites = sites,
    };
}

/// The name declaration `decl` is bound to from frame `from` (its first
/// declaration's, `canonical`), climbing `parent`; null when none binds it.
pub fn lookup(v: *const Vpi, vir: *const Vir, from: u32, decl: Inst.Index) ?*const Name {
    const d = canonical(vir, decl);
    var f = from;
    var steps: usize = 0;
    while (f != digital.none) : (f = v.frames[f].parent) {
        assert(steps <= v.frames.len);
        steps += 1;
        if (v.frames[f].names.get(d)) |n| return &v.names[n];
    }
    return null;
}

/// The sites of (`frame`, `inst`, `kind`), in emission order: a binary search.
pub fn sitesOf(v: *const Vpi, frame: u32, inst: Inst.Index, kind: VpiSite.Kind) []const VpiSite {
    const key: VpiSite = .{ .frame = frame, .inst = inst, .kind = kind, .value = 0 };
    const lo = std.sort.partitionPoint(VpiSite, v.sites, key, struct {
        fn before(k: VpiSite, s: VpiSite) bool {
            return siteLess({}, s, k);
        }
    }.before);
    var hi = lo;
    while (hi < v.sites.len and !siteLess({}, key, v.sites[hi])) hi += 1;
    assert(lo <= hi);
    return v.sites[lo..hi];
}

/// The first site's value of (`frame`, `inst`, `kind`), or null.
pub fn siteOf(v: *const Vpi, frame: u32, inst: Inst.Index, kind: VpiSite.Kind) ?u32 {
    const s = sitesOf(v, frame, inst, kind);
    return if (s.len == 0) null else s[0].value;
}

// ---- private ----

fn siteLess(_: void, a: VpiSite, b: VpiSite) bool {
    if (a.frame != b.frame) return a.frame < b.frame;
    if (@backingInt(a.inst) != @backingInt(b.inst)) return @backingInt(a.inst) < @backingInt(b.inst);
    return @backingInt(a.kind) < @backingInt(b.kind);
}
