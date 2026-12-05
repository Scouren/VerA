//! §5.6.8.1 potential-source loops across module instances (the old
//! `analog/source_check.zig` `checkHierParallel`/`checkSourceLoops`): "a
//! hierarchical net reference creates a new branch in the writing module",
//! so `V(drv.x) <+ ...` beside `drv`'s own `V(x) <+ ...` is two potential
//! sources in parallel, which one contribution row (keyed on the node pair)
//! would silently sum. Every unnamed-branch potential source is an edge
//! between its two nodes, tagged with the writing instance; an edge whose
//! nodes are already joined closes a loop, refused (E0477) when the loop
//! holds two instances' edges and one came through a hierarchical name. A
//! loop inside one instance is the solver's matter, not this check's.
//! Cites: VAMS-2023 §5.6.8.1.
//!
//! Contents:
//! - `pub const Edge = struct`
//! - `pub fn add(s: *Sema, b: *const Sema.Block, t: contrib.Target, hier: bool, src: Inst.Ref) Allocator.Error!bool`

const std = @import("std");
const assert = std.debug.assert;
const Allocator = std.mem.Allocator;
const vams = @import("vams");
const Air = @import("air");
const Sema = @import("../Sema.zig");
const Zcu = @import("../Zcu.zig");
const contrib = @import("contrib.zig");
const access = @import("access.zig");
const Inst = vams.Vir.Inst;
const Node = Air.Device.Node;

/// One unnamed-branch potential source: its nodes, its writing instance,
/// whether it named a node through a hierarchical name, and its `<+`
/// target's access call (a report's label).
pub const Edge = struct { hi: Node.Index, lo: Node.Index, instance: Zcu.Instance.Index, hier: bool, file: Zcu.File.Index, src: Inst.Ref };

/// The most potential sources one design holds before the check stops
/// looking (a bound on the path search).
const edges_max: u32 = 1 << 16;

/// Records `t`'s potential source; true when it closes a loop across
/// instances (reported, E0477): the caller lowers no row for it.
pub fn add(s: *Sema, b: *const Sema.Block, t: contrib.Target, hier: bool, src: Inst.Ref) Allocator.Error!bool {
    assert(t.access == .potential and t.branch == .unnamed);
    const e: Edge = .{ .hi = t.hi, .lo = t.lo, .instance = b.unit.instance, .hier = hier, .file = b.unit.file, .src = src };
    for (s.potential_edges.items) |o| if (o.instance == e.instance and samePair(o, e)) return false; // the same source again
    if (s.potential_edges.items.len >= edges_max) return false;
    // The old `checkHierParallel`: another instance's source on the same
    // pair, one of the two through a hierarchical name, labelled there.
    for (s.potential_edges.items) |o| if (o.instance != e.instance and (o.hier or e.hier) and samePair(o, e)) {
        const here = o.file == e.file;
        try s.failRule(.{
            .label_src = if (here) o.src else .none,
            .label = if (here) "the other potential source on the same two nets" else "",
            .note = "a hierarchical net reference creates a new branch in the writing module (5.6.8.1), in parallel with this one",
        }, .E0477, b.unit.file, src, "`V({s},{s})` closes a loop of potential sources with a contribution from another module instance", .{ access.nodeName(s, t.hi), access.nodeName(s, t.lo) });
        return true;
    };
    // The old `checkSourceLoops`: a longer loop, by the other instance's path.
    if (try loopAcross(s, e)) |other| {
        const path = try std.fmt.allocPrint(s.arena, "{f}", .{s.zcu.fmtPathBelowRoot(other)});
        try s.failRule(.{ .note = "a loop of potential sources fixes its potentials twice and leaves its flows undetermined" }, .E0477, b.unit.file, src, "`V({s},{s})` closes a loop of potential sources with a contribution from `{s}`", .{ access.nodeName(s, t.hi), access.nodeName(s, t.lo), if (path.len != 0) path else "the top-level module" });
        return true;
    }
    try s.potential_edges.append(s.arena, e);
    return false;
}

// ---- private ----

fn samePair(a: Edge, b: Edge) bool {
    return (a.hi == b.hi and a.lo == b.lo) or (a.hi == b.lo and a.lo == b.hi);
}

/// The instance of the first edge from `e.hi` of another instance than
/// `e`'s, on some path of recorded edges from `e.hi` to `e.lo` with a
/// hierarchical edge among them and `e`; null when there is none. A
/// depth-first search over the recorded edges (no edge reused), bounded by
/// their count.
fn loopAcross(s: *Sema, e: Edge) Allocator.Error!?Zcu.Instance.Index {
    const edges = s.potential_edges.items;
    if (edges.len == 0) return null;
    // On `gpa`, freed per search: one per potential source in `s.arena`
    // would hold n²/2 bytes until Sema ends (4 GiB of the harness's peak
    // on the corpus).
    const used = try s.gpa.alloc(bool, edges.len);
    defer s.gpa.free(used);
    @memset(used, false);
    var budget: u32 = steps_max;
    return walk(edges, used, e.hi, e.lo, e, null, e.hier, &budget, 0);
}

/// The most edge visits one search makes (a path search is exponential in
/// the worst case); past it the loop goes unreported.
const steps_max: u32 = 1 << 16;

/// The longest path a search follows (a bound on its recursion).
const depth_max: u32 = 256;

fn walk(edges: []const Edge, used: []bool, at: Node.Index, goal: Node.Index, e: Edge, other: ?Zcu.Instance.Index, hier: bool, budget: *u32, depth: u32) ?Zcu.Instance.Index {
    if (at == goal) return if (hier) other else null;
    if (depth >= edges.len or depth >= depth_max) return null;
    for (edges, used) |x, *u| {
        if (u.*) continue;
        const next = if (x.hi == at) x.lo else if (x.lo == at) x.hi else continue;
        if (budget.* == 0) return null;
        budget.* -= 1;
        u.* = true;
        const mine = other orelse if (x.instance != e.instance) x.instance else null;
        if (walk(edges, used, next, goal, e, mine, hier or x.hier, budget, depth + 1)) |found| return found;
        u.* = false;
    }
    return null;
}
