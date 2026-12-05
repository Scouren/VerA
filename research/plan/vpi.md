# vpi: the VPI backend of the new pipeline (TODO L14), cards V0a-V10

Planned 2026-12-03 against `cand7` (60db6428). Supersedes the task table of
`research/vpi.md` (kept as background; §5 below lists where this plan departs
from it and why). No code of V0-V10 exists yet: no `lib/vpi`, no
`src/vpi_host.zig`, no `src/codegen/vpi*`, and `tests/differential/comp.zig`
`one` returns `.not_built = "backend vpi"` for every `.vpi` fixture.

**How to hand out a card.** Give the implementer the card and §C (the
contract). §C is part of every card: it fixes the files, modules, table
layouts and the exported C ABI, so two cards never need each other's text.
A card that must change §C edits §C in this file in the same commit and tells
the lead (the contract has one owner at a time).

Every card obeys: `zig` skill + `~/Documents/Notes/OmarSiwy.github.io/Resources/skills/zig-performance-fundamentals/SKILL.md`;
builds only through `tools/build-slot.sh <wt> <step> [args]`, exit code read
as `cmd > log 2>&1; echo $?`; never `git add -A` in a worktree; `comp.xfail`
is the lead's (a card reports the lines it clears, it does not edit the list).
The old pipeline (`src/vpi`, `lib/sim`, `src/codegen/exe`) is read-only: it is
the oracle.

## 1. Coverage

114 lines, all in `tests/differential/comp.xfail`, all `not built: backend vpi`
(109 `.c` + 5 `.v` whose same-stem `.c` names them: conform's `app_of`).
No other list holds a VPI line. One root cause for all of them (VERIFIED,
`tests/differential/comp.zig` `one`: `if (f.lang == .vpi) return .{ .main = .{ .not_built = "backend vpi" } };`),
so they are grouped by the **last card a fixture's application needs**.
Sidecar: `research/plan/vpi.tsv` (list, path, card), written by the script
below; 114 rows, nothing left over (3+3+26+11+13+24+7+15+12 = 114).

```sh
# scratchpad/vpi/cover.sh <repo> > research/plan/vpi.tsv   (the rule, in order)
#   design *.va: no `*! analysis|external` banner line -> V8; else `vpi_register_analog_systf` or an
#                `*! external|library|instances` line -> V9d; else V9b
#   design *.v : first match of the application's .c (a .v fixture: its same-stem .c):
#     V7  vpiPrimitive|vpiUdp|vpiGate|vpiSwitch|vpiPrimTerm|vpiModPath|vpiPathTerm|vpiTchk|vpiSpecParam|vpi_get_delays|
#         vpi_put_delays|vpiInterModPath|vpiAttribute|vpiModuleArray|vpiDefParam|vpiParamAssign|vpiProtected|
#         vpi_handle_multi|cbTchkViolation|vpiDriver|vpiLoad|vpiHighConn|vpiLowConn|vpiGenScope|vpiLocalLoad|vpiLocalDriver
#     V6  cbStmt|cbForce|cbRelease|cbAssign|cbDeassign|cbDisable|vpiProcess|vpiStmt|vpiDecompile|vpiOperation|vpiAssignment|
#         vpiInitial|vpiAlways|vpiTask\b|vpiFunction|vpiNamedBegin|vpiFrame|vpiContAssign|vpiExpr|vpiLhs|vpiRhs|vpiOperand|
#         vpiCondition|vpiEventControl|vpiDelayControl|vpiTaskFunc|vpiTfCall|vpiIODecl
#     V4  vpi_register_systf|vpi_get_systf_info|vpiSysTfCall|vpiSysFuncCall|vpiSysTaskCall|vpi_put_userdata|vpi_get_userdata
#     V3  cbValueChange|cbAtStartOfSimTime|cbReadWriteSynch|cbReadOnlySynch|cbNextSimTime|cbAfterDelay|vpi_get_time|
#         vpi_sim_control|vpi_control|vpi_remove_cb|vpi_get_cb_info|vpiTimeQueue|vpiSchedEvent|vpi*Delay|vpiForceFlag|vpiReleaseFlag
#     V2  vpi_get_value|vpi_put_value
#     V1  otherwise
```

| Card | Lines | Fixtures (ch11 = `verilog-ams/ch11_vpi`, ch12 = `verilog-ams/ch12_vpi_routines`, pli = `verilog/pli`) |
|---|---:|---|
| V1 object model, phase callbacks, printf | 3 | ch11/printf_mcd, ch12/printf_log, pli/end_compile_objects |
| V2 values | 3 | pli/array_object_kinds, pli/vpi_value_formats `.c` `.v` |
| V3 run and callbacks | 26 | ch11/cb_remove_and_info, cb_time_regions, cb_value_change, get_time_scaling, get_value_formats, get_value_unknown, instance_scopes, object_refusals, object_traversal, put_value_delays, value_time_refusals; ch12/buffers, objtype_time, readwrite_inactive, sim_control_reset, sim_control_reset_every_run_rejected, sim_control_reset_run, sim_control_scope, sim_control_stop, time_scaling; pli/mcd, values, vpi_event_handles `.c` `.v`, vpi_invalid_time_callback `.c` `.v` |
| V4 digital systf | 11 | ch11/systf_digital, vlog_info; pli/argument_handle_delays_evaluation `.c` `.v`, builtin_override `.c` `.v`, retained_arguments_evaluate_on_each_read, startup_phase, systf, task_as_function, utilities |
| V6 behaviour | 13 | ch11/force_release; ch12/assign_cb, cb_fields, force_cb; pli/behaviour, callback_object_relations, callback_registration_and_removal, event_array, frames, repeat_control, stmt_registration_during_call, subroutines, timeformat |
| V7 structure | 24 | ch11/behaviour_objects, callback_systf_refusals, cb_action_sim_control, primitives, put_delays, specify_objects; ch12/intermod_path, path_delays, pulse_limits, pulse_retain, seq_udp, tchk_violation; pli/attributes, b_G_vpi_user, delays, module_array, objects, prim_review, primitives, protected, protected_envelope, specify, structure, timing_checks |
| V8 analog model | 7 | ch11/analog_behaviour, analog_objects, empty_analog_port_relation, indexed_analog_net_bit, instance_source_line, systf_build, systf_domains |
| V9b analog run: walk, values, analog callbacks | 15 | ch12/ac_freq_and_imaginary, accepted_point_sequence, analog_time, analog_value_formats, convergence_test_rejection, fail_converge, forced_solution_points, reactive_branch_flow, reject_analog_callback_times, reject_stale_callback_handle, remove_cb_during_dispatch, repeated_analyses, sim_control_reject_step, time_delta_freq_at_zero; pli/analog_attributes |
| V9d analog calltf/derivtf, external host | 12 | ch11/systf_analog; ch12/calltf_sites, derivtf_partials, external_host_point, function_partials, functype, get_real_in_calltf, registration_roundtrip, reject_underivative_handle, sampler_plugin, task_output_jacobian, two_libraries_two_instances |
| V0a, V0b, V5, V9a, V9c, V10 | 0 | enablers and the gate |

The attribution is by need, not by first difference: once V0b compares, a
fixture may clear one card early or late. Each card reports the names it
cleared (`comm` of the vpi lines before and after), never a count.

Spot checks (2026-12-03, `scratchpad/bin/vera-next` and `vera`, one design at a time):
- every one of the 61 distinct designs: all 45 `.v` but six elaborate
  (`--elab`, exit 0) on both sides; all 16 `.va` lint (exit 0) on both sides.
- the six: `protected_envelope.v` needs its key file (both sides E0152 without
  `--protect-keys`, same bytes); the other five call a user systf and the new
  side answers exit 126 `the digital lowering of the system function
  `$p02_sum` is not built in vera-next yet` (`verilog-ams/digital/systf.v`,
  `pli/event_array.v`, `argument_handle_delays_evaluation.v`,
  `stmt_registration_during_call.v`, `retained_arguments_evaluate_on_each_read.v`):
  V4's Sema half.
- blockers owned elsewhere on designs V9b/V9d run: `comp.xfail` holds 16
  `ch11_vpi`/`ch12_vpi_routines` `.va` lines of other owners. 15 are
  diagnostic text (`W0650`/`W0852` wording), which the VPI host never
  prints for a design that compiles; one is a number:
  `ch12_vpi_routines/square_law.va rw-codegen (run): old x[q] = 1.000000e0, new 0.000000e0`
  (design of `function_partials.c`). V9d re-checks that fixture last.

## C. Contract (part of every card)

### C1. Files, modules, artifacts

| Path | Module (`build/common.zig` `module_specs` row) | Created by | Later editors |
|---|---|---|---|
| `lib/vpi/Table.zig` | `vpi_table` (imports nothing) | V0a | none (contract) |
| `lib/vpi/root.zig` (re-exports + the `comptime` export list) | `vpi_rt`, imports `vpi_table`, `std_sim`, `kernels`, `contract`, `vams`; `.c = "lib/vpi/varargs.c"`, `.libc = true` | V0a | none |
| `lib/vpi/include/vpi_user.h` | (C header; byte copy of `src/vpi/vpi_user.h`) | V0a | none |
| `lib/vpi/varargs.c`, `va.zig` | `vpi_rt` | V0a | none |
| `lib/vpi/abi.zig` | `vpi_rt` (copy of `src/vpi/abi.zig`) | V0a | none |
| `lib/vpi/user.zig` | `vpi_user` (imports nothing; `vpi_rt` and `codegen` import it: the emitter writes Annex G numbers too; V1) | V0a | none |
| `lib/vpi/Handles.zig`, `session.zig`, `status.zig`, `print.zig` | `vpi_rt` | V0a | none |
| `lib/vpi/traverse.zig`, `property.zig` | `vpi_rt` | V0a stub, V1 | none |
| `lib/vpi/callback.zig`, `callback_fire.zig` | `vpi_rt` | V0a stub, V1 (phase reasons) | V3 (all else; the analog reasons' registration too), V9b (`fireAnalog` and its kin) |
| `lib/vpi/value.zig`, `value_text.zig`, `value_put.zig` | `vpi_rt` | V0a stub, V2 | V3 (delays, events, force) |
| `lib/vpi/run.zig` | `vpi_rt` | V0a stub, V3 | none |
| `lib/vpi/systf.zig` | `vpi_rt` | V0a stub, V4 | V8 (analog registration), V9d (partials) |
| `lib/vpi/delays.zig` | `vpi_rt` | V0a stub, V7 | none |
| `lib/vpi/analog.zig`, `analog_value.zig`, `analog_walk.zig`, `Binding.zig` | `vpi_rt` | V0a stub, V8 (refusals), V9b | V9d (`Binding.call`/`output`) |
| `lib/vpi/analog_call.zig` | `vpi_rt` | V0a stub, V9d | none |
| `lib/contract/vpi_lib.zig` (+ one line in `lib/contract.zig`) | `contract` | V9a | none |
| `lib/std/sim/bench/vpi.zig` | `std_sim` | V9a | none |
| `lib/std/vams/render.zig` (+ one line in `lib/std/vams.zig`) | `vams` | V5 | none |
| `src/Sema/digital/vpi.zig` | `sema` | V1 | none (later cards only call `site`) |
| `src/Sema/vpi.zig` | `sema` | V8 | V9c (shares) |
| `src/codegen/vpi.zig` | `codegen` (gains import `vpi_table`) | V1 | V4 (systf call rows) |
| `src/codegen/vpi/code.zig` | `codegen` | V1 stub, V6 | none |
| `src/codegen/vpi/structure.zig` | `codegen` | V1 stub, V7 | none |
| `src/codegen/vpi/analog.zig` | `codegen` | V1 stub, V8 | none |
| `src/codegen/bench/vpi.zig` | `codegen` | V9a | none |
| `src/vpi_host.zig` | root of `libvera-vpi-next.a` | V0a | V1 (one line), V4 (systf rows), V8, V9a, V9b, V9d (the analog half only) |
| `build/vpi_next.zig` | build | V0a | V10 |
| `tests/differential/comp/vpi.zig` | diff-comp | V0b | none |

Dependency direction: `vpi_table` <- {`codegen` (writer), `vpi_rt` (reader)};
`vpi_rt` never imports `src/`; `codegen` never imports `vpi_rt` (its `export fn`s
must not reach `vera-next`); only `src/vpi_host.zig` imports both. `lib/vpi/`
is excluded from `common.simSources` (no `zig` child compiles it).

Artifact: `b.addLibrary(.{ .name = "vera-vpi-next", .linkage = .static })`,
step `vera-vpi-next`; header include dir `lib/vpi/include`. Nothing of the old
library moves before V10.

### C2. `lib/vpi/Table.zig`: the object model, frozen, SoA + CSR

The six questions: in, the emitter's appended rows; out, what every routine
reads. One row per VPI object, `objects_max = 1 << 28` (a handle's index
field), built once per design, read per C call (cold: no SIMD, no hot loop),
lives until `session.close`, single-threaded (the C ABI has no context).

```zig
pub const Obj = enum(u32) { none = std.math.maxInt(u32), _ };
/// Byte offset of a NUL-terminated string in `strings`; offset 0 is "".
pub const Str = enum(u32) { empty = 0, _ };
pub const Span = struct { start: u32, len: u32 };

/// What `Row.payload` indexes. Closed: every reader switches exhaustively.
pub const Class = enum(u8) {
    none,     // payload unused
    scope,    // std_sim.Program.scopes row: module, gen scope, named block, task/function scope
    slot,     // Program.slots row: net, reg, variable, named event, memory word, array element
    select,   // `sels` row: a constant bit- or part-select of a slot
    constant, // `consts` row: vpiConstant, vpiParameter, vpiSpecParam, attribute value, folded bound
    expr,     // Program.exprs row, evaluated on every read (IEEE 1364-2005 §26.6.19(e))
    stmt,     // Program.insts row: the statement's first pc
    process,  // Program.insts row: the process's first pc
    sub,      // Program.subs row
    driver,   // Program.drivers row: continuous assignment, gate, UDP instance
    tran,     // Program.trans row
    path,     // Program.paths row
    check,    // Program.checks row
    systf,    // digital: `extra` index of a Program.Systf; analog: Air.Device.systf row k
    node,     // analog: Air.Device.nodes row (the solver unknown's index)
    branch,   // analog: `branches` row
    quantity, // analog: `branches` row; prop `k.quantity_flow` says which of the two
};

/// One VPI object. Stored as `std.MultiArrayList(Row)` (one array per field).
/// No per-row flags: what a row "is" beyond its type is an existence table
/// (`name_*`, `line_*`) or a property (vpiAutomatic).
pub const Row = struct {
    vtype: u16,   // Annex G object type (vpiModule = 32, ...; the header's largest is < 1 << 16)
    class: Class,
    _pad: u8 = 0,
    scope: Obj,   // the lexical scope object (vpiScope); a top module's is .none.
                  // vpiModule of a row = the first vpiModule row up this chain.
    name: Str,    // vpiName; .empty when unnamed. vpiFullName is computed up `scope`.
    size: u32,    // vpiSize; 0 = vpiUndefined
    payload: u32, // by `class`
};
comptime { std.debug.assert(@sizeOf(Row) == 20); }

/// Folded value: `ty` is a `std_sim.Program.Ty` as its u32; `words` = v plane then x plane.
pub const Const = struct { ty: u32, words: Span };
pub const Sel = struct { slot: u32, lo: u32, width: u32 };
/// Analog branch facts (old `schema.Cold`): node rows (`none` = ground), the
/// Air.Device.contributions rows carrying its potential and flow, its share row.
pub const Branch = struct { hi: u32, lo: u32, contrib_pot: u32, contrib_flow: u32, share: u32, flags: packed struct(u32) { flow_unknowable: bool = false, flow_neg: bool = false, _: u30 = 0 } };
pub const none: u32 = std.math.maxInt(u32);

rows: std.MultiArrayList(Row).Slice,
/// rows[0..n_modules) are the vpiModule rows; row i is `Zcu.instances` row i.
n_modules: u32,
// CSR, each `*_start` holds rows.len + 1 offsets; within a row, emission order.
edge_start: []const u32, edge_tag: []const u16, edge_to: []const Obj,          // vpi_handle(tag, row)
list_start: []const u32, list_tag: []const u16, list_span: []const Span, items: []const Obj, // vpi_iterate(tag, row)
prop_start: []const u32, prop_key: []const u16, prop_val: []const u32,          // int props (an i32's bits) and string props (a Str)
strings: []const u8,
consts: []const Const, const_words: []const u64,
sels: []const Sel,
branches: []const Branch,
/// IEEE §26.3.3, an existence table: only rows with a source location, sorted by `line_obj`.
line_obj: []const Obj, line_file: []const Str, line_no: []const u32,
/// The file a §28 envelope's cleartext is registered as, `.empty` when the design has
/// none: a row is vpiProtected exactly when its `line_file` is this (old property.zig:58).
protected_file: Str,
/// The vpi_handle_by_name index, an existence table: only the nameable rows, sorted by
/// (`name_scope`, the bytes of `name_str`).
name_scope: []const Obj, name_str: []const Str, name_obj: []const Obj,
/// An analog design's table: values route to analog_value.zig. One design, one domain
/// (the host refuses a mixed one), so this is the table's, not a row's.
analog: bool,
/// The NULL-reference iterations: vpiModule, vpiDiscipline, vpiNature, vpiUdpDefn.
top: []const Obj, disciplines: []const Obj, natures: []const Obj, udp_defns: []const Obj,
/// vpiTimePrecision of a NULL object (the design's finest), 0 for an analog design.
finest: i8,
/// vpi_handle_by_name climbs scopes (VAMS §12.21) or not (IEEE §27.19, a `.v` design).
search_up: bool,

/// Private property keys (never a vpi_get argument): 0x7000 and up.
pub const k = struct {
    pub const array_low: u16 = 0x7000;     // i32: the index of an array's first member in its member list
    pub const done_pc: u16 = 0x7001;       // the override instruction's pc of an assign/force/deassign/release stmt
    pub const quantity_flow: u16 = 0x7002; // 1: the flow quantity; 0: the potential
    pub const net_slot: u16 = 0x7003;      // a vpiPort row: the Program.slots row behind it
    pub const systf_site: u16 = 0x7004;    // a tf-call row: its call index in source order (compiletf order)
    pub const delays: u16 = 0x7005;        // V7: a list tag, an object's written delays as real vpiConstant rows (old Obj.delays)
    pub const drivers: u16 = 0x7006;       // V7: a primitive or cont assign: its Program.drivers rows from payload on
    pub const entry_text: u16 = 0x7007;    // V7: a vpiTableEntry's symbols, a string prop at str_bit | entry_text
    pub const src_offset: u16 = 0x7008;    // V7: a vpiPort row: its header port's preprocessed offset (W0251's location)
    pub const absent: u16 = 0x7400;        // V7: prop `absent + tag` (tag < absent_max 0x400): relationship `tag` drawn and absent (vpi_handle NULL, no error)
    pub const str_bit: u16 = 0x8000;       // V1: a string prop is written and read at `str_bit | prop`, so vpi_get(9) never reads vpiDefName's offset
};

pub const Error = std.mem.Allocator.Error || error{TooManyObjects};
pub const objects_max: u32 = 1 << 28;
pub const edges_per_row_max: u32 = 32;
pub const props_per_row_max: u32 = 64;

/// Append-only writer; any file of the emitter may add edges, lists and props
/// to a row another file made. `finish` sorts them into the CSR arrays.
pub const Builder = struct {
    pub fn init(arena: std.mem.Allocator) Builder;
    pub fn str(b: *Builder, bytes: []const u8) Error!Str;          // deduplicated
    pub fn row(b: *Builder, r: Row) Error!Obj;                     // error.TooManyObjects past objects_max
    pub fn setScope(b: *Builder, of: Obj, scope: Obj) void;        // the module rows come first; one inside a gen scope learns its scope later
    pub fn edge(b: *Builder, from: Obj, tag: u16, to: Obj) Error!void;
    pub fn list(b: *Builder, from: Obj, tag: u16, members: []const Obj) Error!void; // a second call with the same (from, tag) appends
    pub fn prop(b: *Builder, of: Obj, key: u16, value: i32) Error!void;
    pub fn strProp(b: *Builder, of: Obj, key: u16, value: Str) Error!void;
    pub fn constant(b: *Builder, ty: u32, v: []const u64, x: []const u64) Error!u32;
    pub fn sel(b: *Builder, s: Sel) Error!u32;
    pub fn branch(b: *Builder, br: Branch) Error!u32;
    pub fn line(b: *Builder, of: Obj, file: Str, line_no: u32) Error!void;
    pub fn nameable(b: *Builder, of: Obj) Error!void;              // `finish` enters (rows.scope[of], rows.name[of]) -> of in the name index
    pub fn finish(b: *Builder, sets: struct { n_modules: u32, top: []const Obj, disciplines: []const Obj = &.{}, natures: []const Obj = &.{}, udp_defns: []const Obj = &.{}, finest: i8 = 0, search_up: bool, analog: bool = false, protected_file: Str = .empty }) Error!Table;
};
/// Asserts every invariant (offsets monotone, every Obj < rows.len, per-row caps,
/// rows[0..n_modules) all vpiModule, `line_obj` sorted, the name index sorted and free of
/// duplicate keys, strings[0] == 0). `session.open` calls it.
pub fn verify(t: *const Table) void;
pub fn byName(t: *const Table, scope: Obj, name: []const u8) Obj;      // binary search; .none when absent
pub fn isProtected(t: *const Table, o: Obj) bool;
pub fn edgeTo(t: *const Table, o: Obj, tag: u16) Obj;                 // first match or .none
pub fn listOf(t: *const Table, o: Obj, tag: u16) []const Obj;         // empty when absent
pub fn hasList(t: *const Table, o: Obj, tag: u16) bool;               // an empty list that exists differs from none
pub fn propOf(t: *const Table, o: Obj, key: u16) ?u32;
pub fn string(t: *const Table, s: Str) [:0]const u8;
pub fn lineOf(t: *const Table, o: Obj) ?struct { file: Str, line: u32 };
pub fn moduleOf(t: *const Table, o: Obj) Obj;                          // bounded by rows.len
```

V1 settled from the code: a parameter row is `Class.slot` over its folded
slot (read live, never written; `consts` holds only the emitter's own
constants); a port's net collapses into the net it connects to (§12.3.10),
so two declared rows may share one slot and `Ctx.slot_obj` keeps the first;
vpiScope of a vpiModule row is its parent module (old `handle.zig`), of any
other row its `scope`; named blocks, tasks and functions get their scope rows
with V6 (old built them in `code_module.zig`); the emitter's halves enter
names through `vpi.zig`'s name index, never `Builder.nameable` directly.

Rule for every emitter file: an object's type-specific facts are **props,
edges and lists the emitter writes**, never a reader special case. A reader
special-cases only what is computed (vpiType, vpiSize, vpiFullName, vpiLineNo,
vpiFile, live values, delays, time).

### C3. `lib/vpi/Handles.zig`: `vpiHandle`

```zig
pub const Kind = enum(u4) { invalid = 0, object, iter, cb, event, systf, queue, impath, deriv };
/// A vpiHandle's 64 bits. Kind 0 is never issued, so no handle is NULL.
pub const Handle = packed struct(u64) { kind: Kind, index: u28, gen: u32 };
comptime { std.debug.assert(@bitSizeOf(usize) == 64); } // the library is not built for 32-bit or wasm targets
pub fn encode(kind: Kind, index: u32, gen: u32) abi.vpiHandle;
pub fn decode(h: abi.vpiHandle) ?Handle;              // null: NULL, or a kind outside the enum
pub fn object(o: Table.Obj) abi.vpiHandle;            // gen `object_gen` (V6: not 0, so `(vpiHandle)1` is no object): one object, one handle value
pub fn asObject(h: abi.vpiHandle) ?Table.Obj;         // null unless kind == .object, gen == object_gen, index < rows.len
/// A generation-checked table of `T` (iterators, callbacks, events, ...): a live row
/// has an odd generation; `remove` makes it even and puts the row on the free list.
pub fn Pool(comptime T: type) type; // .empty, add(gpa, T) Error!struct{ index: u32, gen: u32 } (error.TooManyHandles past `capacity` 1 << 20), get(index, gen) ?*T, remove(index) void, deinit(gpa)
// exports here: vpi_compare_objects, vpi_free_object, vpi_release_handle (old trust.zig:88,127,151)
// V0a: the owner of each kind answers for its rows, so this file never changes:
//   iter traverse.live / traverse.freeIter, cb callback.live, event value_put.live / value_put.freeEvent,
//   systf systf.live, queue run.live, impath delays.live, deriv analog_call.live
//   (each `pub fn live(index: u32, gen: u32) bool`, `pub fn freeX(index: u32) void`)
```

### C4. The runtime: one session, file ownership, the C ABI

`lib/vpi/session.zig` (a namespace, as old `session.zig`, so ESPice's
`vpi.session.open/close/runStartupTable` keep their names):

```zig
pub const Phase = enum(u8) { closed, startup, compiled, running, ended };
pub const Session = struct {
    gpa: std.mem.Allocator = undefined,      // `init`'s; the library names no global allocator
    phase: Phase = .closed,
    table: ?*const Table = null,
    program: ?*const std_sim.Program = null, // a digital design's
    state: ?*std_sim.State = null,
    iters: traverse.Iters = .empty,
    cbs: callback.Registry = .empty,
    systfs: systf.Registry = .empty,
    events: value_put.Events = .empty,
    clock: run.Clock = .{},
    point: analog.Point = .{},
};
pub var s: Session = .{};                               // the C ABI passes no context
pub fn init(gpa: std.mem.Allocator) void;               // the host's first call: every registry allocates from `gpa`
pub fn open(gpa: std.mem.Allocator, table: *const Table) std.mem.Allocator.Error!void; // `init` if not yet; verify; phase = .compiled
pub fn attachDigital(program: *const std_sim.Program, state: *std_sim.State) std.mem.Allocator.Error!void; // sets State.vpi (C6)
pub fn close() void;                                    // frees every registry; phase = .closed
pub fn runStartupRoutines() void;                       // the application's `vlog_startup_routines` (`@extern`, as old session.zig:138), phase .startup around it
pub fn runStartupTable(table: ?[*]const ?abi.StartupFn) void;
pub fn setInvocation(argc: c_int, argv: [*c][*c]u8) void;
// export: vpi_get_vlog_info
```

Each sub-state type (`traverse.Iters`, `callback.Registry`, ...) is declared
in its owner's file with an `.empty`/default value; V0a writes each as an
empty struct, its card fills it. `Session` itself never changes.

Every export begins `const t = status.enter("vpi_x") orelse return <failure value>;`
(old `status.zig:enter`: clears the §12.2 error, refuses in the wrong phase
with the old text) and reports failures through `status.fail("CODE", fmt, args)`.
The error texts are part of the oracle: port them byte for byte.

The 46 exported routines + `main`, by owning file (signatures are the header's;
Zig spellings as in `src/vpi/<old file>`):

| File | Exports | Old source |
|---|---|---|
| `status.zig` | `vpi_chk_error` | `status.zig:225` |
| `print.zig` | `vpi_mcd_open`, `vpi_mcd_close`, `vpi_mcd_name`, `vpi_flush`, `vpi_mcd_flush`, `vera_vpi_refused`, `vera_vpi_emit` | `print.zig:87,123,143,193,205,391,414` |
| `varargs.c` | `vpi_printf`, `vpi_mcd_printf`, `vpi_vprintf`, `vpi_mcd_vprintf`, `vpi_sim_control`, `vpi_control` | `varargs.c` |
| `Handles.zig` | `vpi_compare_objects`, `vpi_free_object`, `vpi_release_handle` | `trust.zig` |
| `session.zig` | `vpi_get_vlog_info` | `session.zig:192` |
| `traverse.zig` | `vpi_handle`, `vpi_handle_by_name`, `vpi_handle_by_index`, `vpi_handle_by_multi_index`, `vpi_handle_multi`, `vpi_iterate`, `vpi_scan` | `handle.zig:40,169,230,285`, `systf.zig:435`, `iterate.zig:42,84` |
| `property.zig` | `vpi_get`, `vpi_get_real`, `vpi_get_str` | `property.zig:45,240,290` |
| `value.zig` | `vpi_get_value` | `value.zig:184` |
| `value_put.zig` | `vpi_put_value` | `value_put.zig:114` |
| `callback.zig` | `vpi_register_cb`, `vpi_remove_cb`, `vpi_get_cb_info`, `vpi_get_data`, `vpi_put_data` | `callback.zig:206,416,438,391,401` |
| `run.zig` | `vpi_get_time`, `vera_vpi_control` | `run.zig:323,571` |
| `systf.zig` | `vpi_register_systf`, `vpi_get_systf_info`, `vpi_put_userdata`, `vpi_get_userdata`, `vpi_register_analog_systf`, `vpi_get_analog_systf_info` | `systf.zig:305,359,403,419,332,380` |
| `delays.zig` | `vpi_get_delays`, `vpi_put_delays` | `delays.zig:81,166` |
| `analog_value.zig` | `vpi_get_analog_value`, `vpi_get_analog_time`, `vpi_get_analog_delta`, `vpi_get_analog_freq` | `analog_value.zig:63,116,130,142` |
| `src/vpi_host.zig` | `main` | `host.zig:96` |

V0a's stub of a routine not yet built returns its failure value after
`status.notBuilt("<routine>")` (= `status.fail("NOTBUILT", "<routine>: not built in vera-vpi-next yet", .{})`), so
an unported path is a visible first difference, never a crash or a silent 0.

Added by V0a so `session.zig`, `Handles.zig` and `print.zig` never change again:
`session.close` calls `traverse.reset`, `callback.reset`, `value_put.reset`,
`systf.reset`, `delays.reset`, `analog.reset`, `print.reset` (each owner frees
its own state); `session.attachDigital` calls `print.attach(&state.files, state.arena)`
then `run.attach(state)` (V3 sets `State.vpi` there) and `close` calls `run.detach`
then `print.detach`; `callback_fire.pliError()` (status.fail calls it);
`session.version` (the host sets it from its `build_options`, Q7). `varargs.c`
formats and calls `vera_vpi_emit(mcd, text, len)`, or `vera_vpi_emit_refused(mcd, why)`
(why 0: NULL format, 1: `%n`) or `vera_vpi_emit_nomem()` (print.zig).
`comp.Compilation.reportRun(comp, state, result)` (backend.reportRun) puts a run's
diagnostics into the compilation's, blamed through `pc_sites`/`check_sites`.

Names ESPice imports (module `vpi` after V10) keep their spelling and
signature: `abi.StartupFn`, `user`, `analog.{HostCall, HostOut, Kind, setPoint, time}`,
`Binding`, `callback_fire.{convergenceRejected, endOfCompile, nextForced, startOfSimulation}`,
`session.{open, close, runStartupTable}`, `systf.{find, intAnalogNames}`.
Two change (CHANGELOG line with V9d): `session.open(gpa, table)` takes a
`Table`; `analog.Lib` is `contract.VpiLib` (one symbol, C8).

### C5. Sema -> emitter: the side tables (written only under `Options.vpi`)

`src/Sema/digital.zig` gains (V1 writes all of it; later cards only add
`vpi.site(...)` calls in the Sema file that lowers their construct):

```zig
// Options
vpi: bool = false,
user_systfs: ?UserSystfs = null,

pub const UserSystf = struct {
    name: []const u8, // with its `$`
    kind: enum(u8) { task, function },
    functype: enum(u8) { int, real, time, sized, sized_signed },
};
pub const UserSystfs = struct {
    rows: []const UserSystf,
    ctx: ?*anyopaque = null,
    /// IEEE 1364-2005 §26.1.1: the width of sized function `reg`, asked when its
    /// first call is typed and at most once per registration (the host caches it).
    width: *const fn (ctx: ?*anyopaque, reg: u32) u32,
};

// Lowered
vpi: ?Vpi = null,

pub const Vpi = struct {
    frames: []const Frame,        // Lower.frames.items
    names: []const Name,          // Lower.names.items
    instance_frame: []const u32,  // per Zcu.instances row
    implicit: []const ImplicitNet,// §4.5, sorted by frame
    sites: []const VpiSite,       // sorted by (frame, inst, kind); equal keys keep emission order
    /// A registered system task the design calls as a function (§20.3): the first, "" for none.
    misuse: []const u8 = "",
};
pub const ImplicitNet = struct { frame: u32, name: Vir.String, row: u32 }; // `names` row
/// One fact about Vir instruction `inst` as compiled in frame `frame`.
pub const VpiSite = struct {
    frame: u32,
    inst: Inst.Index,
    kind: Kind,
    value: u32,
    pub const Kind = enum(u8) {
        frame,     // gen_block (one row per iteration, in order), named block, function, task -> its `frames` row
        instance,  // `instance` -> Zcu.instances row (an instance array: one row per element, in index order)
        process,   // initial / always / a §6.2.1 declaration assignment -> first pc
        stmt,      // a statement -> first pc
        stmt_done, // assign / force / deassign / release -> the pc of its override_on / override_off
        expr,      // an expression -> a Program.exprs row lowered self-determined (expr.self_(l, r, 0))
        driver,    // assign, gate, UDP instance -> Program.drivers row (one per driven terminal, in order)
        tran,      // a §7.6 switch instance -> Program.trans row
        path,      // a specify path -> Program.paths row (one per source/destination pair, in order)
        check,     // a timing check -> Program.checks row
        sub,       // function / task -> Program.subs row
        block,     // a named block -> Program.blocks row
        systf,     // a user call_sys -> the `extra` index of its Program.Systf
        udp,       // a UDP instance -> Program.udps row
    };
};
comptime { assert(@sizeOf(VpiSite) == 16); }
```

`src/Sema/digital/vpi.zig` (V1):

```zig
/// Records a site in the frame being compiled; a no-op unless `l.options.vpi`.
pub fn site(l: *Lower, kind: VpiSite.Kind, inst: Inst.Index, value: u32) Error!void;
pub fn siteIn(l: *Lower, frame: u32, kind: VpiSite.Kind, inst: Inst.Index, value: u32) Error!void;
/// Lowers `r` and every operand below it self-determined and records an `.expr`
/// site for each; a form with no value on its own (Unsupported/Rejected) gets none.
pub fn retain(l: *Lower, r: Inst.Ref) Error!u32; // V4: the row, or `none` (Systf.args takes it)
// V4: userOf(l, name) ?u32, userType(l, reg) Type, userCall(l, i, reg, ?ty) Error!u32 (the Systf's extra index);
// a call in statement position has `Systf.result` none and is a vpiSysTaskCall row
/// `Lowered.vpi`: the slices and the sorted sites. Called by `digital.lower` last.
pub fn finish(l: *Lower) Error!?Vpi;
// read side, used by the emitter:
pub fn lookup(v: *const Vpi, vir: *const Vir, from: u32, decl: Inst.Index) ?*const Name; // canonical(decl), then up `parent`
pub fn sitesOf(v: *const Vpi, frame: u32, inst: Inst.Index, kind: VpiSite.Kind) []const VpiSite; // binary search
pub fn siteOf(v: *const Vpi, frame: u32, inst: Inst.Index, kind: VpiSite.Kind) ?u32;
```

The emitter (`src/codegen/vpi.zig`) walks each instance's Vir in source
order and asks these three; it never resolves a name, folds a constant or
re-elaborates. It reads a tree only for `vpiDecompile` text (`vams.render`)
and line numbers.

```zig
// src/codegen/vpi.zig
pub const Input = struct {
    zcu: *const Zcu,
    lowered: ?*const sema.digital.Lowered,   // a `.v` design (its `vpi` set)
    analysis: ?*const sema.Sema.Analysis,    // a `.va` design (its `vpi` set, V8)
    trees: []const *const vams.Ast,          // one per Zcu file
    pp: vams.Preprocessor.Output,            // offsets -> file and line
};
pub const EmitError = Table.Error || error{Unsupported};
pub fn emit(arena: Allocator, in: Input) EmitError!Table;
// the three halves, each `pub fn emit(b: *Table.Builder, cx: *Ctx) EmitError!void`, called by vpi.zig in this order:
//   vpi/structure.zig (V7), vpi/code.zig (V6), vpi/analog.zig (V8)
// V8 (settled from the code): a `.va` design (`lowered == null`) is `vpi/analog.zig`'s
//   `pub fn design(arena, in) EmitError!Table` whole: no `Program`, so none of the digital
//   `Emit`'s scope/slot tables apply; module row k is `Analysis.vpi.units[k]`.
pub const Ctx = struct { in: Input, arena: Allocator, module_of_instance: []const Table.Obj, scope_obj: []const Table.Obj, slot_obj: []const Table.Obj };
```

`scope_obj[s]` is the object of `Program.scopes` row `s`; `slot_obj[k]` the
declared object of `Program.slots` row `k` (`.none` for a cell). V1 fills
both; V6 and V7 read them.

Analog designs (V8 writes the first two blocks, V9c the third):

```zig
// src/Zcu.zig
/// The compilation feeds a VPI object model: the analog Sema keeps its binding tables (`Analysis.vpi`).
vpi: bool = false,
/// VAMS §12.32.1: the analog system functions registered vpiIntFunc, with their `$` (V9c).
int_systfs: []const []const u8 = &.{},

// src/Sema.zig, in Analysis (freed by Analysis.deinit); written by src/Sema/vpi.zig when zcu.vpi
vpi: ?Vpi = null,
pub const Vpi = struct { arena: std.heap.ArenaAllocator.State, units: []const VpiUnit, calls: []const VpiCall }; // units: one per Zcu.instances row lowered, in that order
pub const VpiUnit = struct {
    instance: Zcu.Instance.Index,
    decls: []const Inst.Index, // each declaration's first instruction (its `prev` chain's root), ascending
    binds: []const Bind,       // parallel to `decls`: Sema's own `Bind` (node, vector, param, slot, branch, port, constant, array), deep-copied
    vec_rows: []const Air.Device.Node.Index,
    pub fn bindOf(u: *const VpiUnit, first: Inst.Index) ?Bind; // binary search
};
/// V8 (settled from the code): one per `Device.systf` row, written by `syscall.zig`'s
/// `userCall`/`userTask` through `Sema/vpi.zig` `call` (a Device.systf row keeps no source,
/// and an Air call's `srcs` row is its last argument's for a task).
pub const VpiCall = struct { instance: Zcu.Instance.Index, src: Inst.Index, task: bool };

// src/Air/Device.zig (V9c; written only when zcu.vpi)
/// §5.4.1 one instance's own share of a contribution row that several instances wrote.
shares: std.MultiArrayList(Share) = .empty,
pub const Share = struct { row: Contribution.Index, instance: Instance, resist: Air.Inst.Index, react: Air.Inst.Index };
// src/codegen.zig Options (V9c): the device text gains, as old dispatch.zig:220 emitVpiContribs writes them,
//   pub const vpi_contrib_access = [_]u8{..}; vpi_contrib_hi / _lo / _flow_u = [_]i32{..};   (one per Device.contributions row; -1 = ground / none)
//   pub fn vpiContribs(comptime S: type, x: *const [n_u]S.V, m: *const Model, inst: InstancePtr, sim: contract.SimState) [n][2]f64
//   pub const vpi_share_row = [_]u32{..}; pub fn vpiShares(...) [k][2]f64                    (one per Device.shares row)
vpi_contribs: bool = false,
// V9c (settled from the code): Share's slots are opened by `Sema/vpi.zig` `share`/`accumulate`
// (called from contrib.zig); the reactive half of a row or share is its Sema `react` sum (the
// §5.6.1.2 charge; charge sites repeat parts of it for `q`, so they are not added). `Core` gains
// `x<k>`/`pr<j>`/`px<j>` only under `vpi_contribs` (`codegen/zig/vpi.zig`). `vpi_contrib_flow_u`
// is `DeclGen.branch_u`. Config/Zcu gain `int_systfs`; syscall.zig coerces such a call to integer.
```

### C6. The engine seam (`lib/std/sim/State.zig`, V3 writes all of it)

```zig
/// A VPI application watching the run, or null (`--run`, `--emit-exe`, a device).
vpi: ?*const Vpi = null,
/// Existence tables: a set bit is a live cbValueChange on that slot / a cbStmt at that pc.
/// Empty until `watchInit`; sized `p.slots.len` / `p.insts.len`.
/// V3: plain words, as `native_pcs` (a DynamicBitSetUnmanaged holds a [*]MaskInt,
/// which Device/Run.zig's dupe refuses at compile time).
vpi_slots: []u64 = &.{},
vpi_pcs: []u64 = &.{},
pub const Vpi = struct {
    ctx: *anyopaque,
    changed: *const fn (ctx: *anyopaque, s: *State, slot: u32) Error!void, // after the value landed and its waiters woke
    stmt: *const fn (ctx: *anyopaque, s: *State, pc: u32) Error!void,      // before the instruction at pc
    done: *const fn (ctx: *anyopaque, s: *State, pc: u32) Error!void,      // a §9.3 assign/force/deassign/release finished
    tchk: *const fn (ctx: *anyopaque, s: *State, check: u32) Error!void,   // a timing check's violation
    err: *const fn (ctx: *anyopaque, s: *State) void,                      // a run-time error the run survives (W1157)
    systf: *const fn (ctx: *anyopaque, s: *State, at: u32) Error!void,     // V4: the Program.Systf at `extra` index `at`
};
pub fn watchInit(s: *State) Error!void;
```

`Vpi` is a function-pointer table, which the skill's rule A5 keeps off hot
paths: it is called only when a watch bit is set or at a `systf` row, never
per instruction of an unwatched run (`// tidy: allow` with that reason; the
seam's two cases today are null and the VPI library).

Guard sites (one line each; none costs `--run` more than one null test per
changed store): `State.store`'s last line, after `tchk.changed` (old
`lib/sim/digital/waiters.zig:262`; `State.trigger` gets none, as old; V3 put the tchk guard in `State.warnCheck`, the one
violation path, and the `done` call at `.override_off` only: an assign/force's done at its
first write is V6's, with the statement rows that name it);
V6 settled it: `State.vpi_done` (a holding process's start -> its
`override_on` pc) is filled at `.override_on` and flushed by
`holds.doneFlush` at the process's `.override_eval` (its first write) or
by `holds.doneBefore` when the hold is replaced or undone first (old
`doneFlush`); `.disable_block` calls `done` too (cbDisable). All under
`hooked`.
`Interp.runFrom` (instantiated twice by a `comptime hooked: bool`, chosen once
per process step: `if (s.vpi != null) loop(true) else loop(false)`, so the
unhooked loop is the loop of today, byte for byte); `Interp.runFrom`'s
`.override_on`/`.override_off` prongs and `holds.apply`'s first write (`done`);
`tchk.zig` beside `warnCheck` (`tchk`); `readmem.zig` beside the W1157 `warn`
(`err`). Also V3: `State.schedulePut` returns its `Handle`;
`holds.forceValue(s, slot, value: Literal) Error!void` and
`holds.release(s, a, slot, force: bool) Error!void` (ports of
`lib/sim/digital/waiters.zig:324 forceValue`, `:283 release`).

V4 adds to `lib/std/sim/Program.zig`: `Task.Kind.user` (`Task.a` = a `Systf`
in `extra`) and `Expr.Tag.systf` (`data.a` = a `Systf` in `extra`):

```zig
pub const Systf = struct {
    reg: u32,     // UserSystfs.rows index
    result: u32,  // the hidden slot a function's value is put to and read from; `none` for a task
    args: List,   // one Program.Ref per argument: a retained row, or `none` for a non-value argument (a scope, an array, a named event)
};
```

### C7. The host (`src/vpi_host.zig`)

`export fn main(argc, argv) c_int`, the old spine and the old messages
(`src/vpi/host.zig:96 main`, `:475 digitalHost`, `:131 analogHost`), over one
`comp.Compilation` per design:

```
main: usage (exit 2) | session.init(gpa) | setInvocation | log file `<app>.log` | design.va ? analogHost : digitalHost
digitalHost(path):
  read check ("vpi_host: cannot read `{s}`: {t}", exit 2) -> session.runStartupRoutines()
  VERA_PROTECT_KEYS -> Config.protect_keys (old texts for an unreadable or malformed key file, exit 2)
  Config{ paths = {path}, include_dirs = {dirname}, target = .elab, vpi = true, user_systfs = <vpi_rt.systf.userRows + .width, V4> }
  comp.update(); diagnostics rendered as vera-next renders them; on failure
      "vpi_host: `{s}` did not elaborate: DigitalFailed", exit 1
  table = codegen.vpi.emit(...); session.open(gpa, &table)
  State.init over comp.lowered.?.program (budget = Config.event_budget, io); session.attachDigital(...)
  callback_fire.endOfCompile(); run.simulate()            // on a 1 GiB stack thread, as std_sim.exe.run
  failure: lowered.vpi.misuse -> "vpi_host: `{s}` is registered as a system task and called as a function (IEEE 1364-2005 §20.3)", exit 1
           else std_sim.exe.report + render, then "vpi_host: the run of `{s}` failed: DigitalFailed", exit 1
  success: the surviving warnings rendered (W1157), exit 0
analogHost(path, app): include_dirs = {dir, dir/../../include}; Config{ target = .lint, vpi = true } (V8);
  banner `*! analysis|external|library|instances` (old readAnalyses/readPoints/bannerWord, same errors);
  with analyses or points: target = .vpi_lib, the library loaded with dynlib, Binding.attach (V9a/V9b)
```

`Compilation/Config.zig` gains `vpi: bool = false`,
`user_systfs: ?sema.digital.UserSystfs = null` and `Target.vpi_lib`;
`backend.semaDigital` passes the first two into `sema.digital.lower`'s
options (V1: `vpi`; V4: `user_systfs`). Error names printed with `{t}` by the
old host for engine failures are spelled as literals (`DigitalFailed`): the
new error sets have other names.

### C8. The analog library (V9a; its device rows V9c)

`lib/contract/vpi_lib.zig`, one exported symbol `vera_vpi_lib` of this type
(the 18 `vera_vpi_*` symbols of `src/vpi/analog.zig:56 Lib`, in one table):

```zig
pub const HostCall = *const fn (?*anyopaque, usize, usize, [*]const f64, usize, [*]f64) callconv(.c) f64;
pub const HostOut = *const fn (?*anyopaque, usize, usize, usize, [*]const f64, usize, [*]f64) callconv(.c) f64;
pub const VpiLib = extern struct {
    open: *const fn (kind: u8) callconv(.c) void,
    solve: *const fn (t: f64, dt: f64, first: bool, last: bool) callconv(.c) bool,
    accept: *const fn () callconv(.c) void,
    x: *const fn () callconv(.c) [*]const f64,
    n_u: *const fn () callconv(.c) usize,
    n_rows: *const fn () callconv(.c) usize,
    row: *const fn (k: usize, out: *[4]i32) callconv(.c) void,
    rows: *const fn (out: [*]f64) callconv(.c) void,
    n_shares: *const fn () callconv(.c) usize,
    shares: *const fn (out: [*]f64) callconv(.c) void,
    systf: *const fn (ctx: ?*anyopaque, call: ?HostCall, out: ?HostOut) callconv(.c) void,
    n_systf: *const fn () callconv(.c) usize,
    systf_outs: *const fn (k: usize) callconv(.c) u64,
    ac: *const fn (w: f64, re: [*]f64, im: [*]f64) callconv(.c) bool,
    breakpoint: *const fn (t: f64) callconv(.c) f64,
    node: *const fn (name: [*]const u8, len: usize) callconv(.c) isize,
};
```

`systf_name`/`systf_tok` are gone: the emitter writes each analog call row's
`payload` = its `Air.Device.systf` index `k`, so the runtime needs no name or
token to pair call `k` with its object.

V9a/V9b/V9d (settled from the code): `contract.vpi_lib` holds `VpiLib`,
`HostCall`, `HostOut` (`contract.VpiLib` re-exported); `analog.Lib` is
`contract.VpiLib`; `writeVpiLib` sits beside `writeRunner` in
`src/codegen/bench.zig` (it shares the private `literal`), not in a
`bench/vpi.zig` of its own; `Binding.attach(b, l: *const analog.Lib, own:
?*const Table)` (a `*! library` binding owns a second `Table`, swapped into
`session.s.table` while entered); derivative handles are a `Handles.Pool` in
`analog_call.zig` (kind `.deriv`); `systf` user data is keyed by
`UserKey{ o, table, inst }` (an analog call's per-instance state); the host
builds the library with a second `Compilation` (`target = .vpi_lib`,
`int_systfs` from `systf.intAnalogNames`) against the embedded `lib/` tree it
writes under `$VERA_VPI_WORK/vera-src`.

### C9. Old engine fact -> new fact (for every port)

| Old (`sim.digital.Run r`, `frontend.Ast`) | New |
|---|---|
| `r.values[slot]` (a Literal) | `std_sim.eval.read(state, arena, slot)`; planes at `state.v/x[Program.slots.items(.word)[slot]..]` |
| `vpiEval(r, a, instance, Ast.ExprId)` | `std_sim.eval.eval(state, arena, row)` of a `Class.expr` row (a real row: `eval.real`) |
| a write now | `state.store(slot, literal)`; a select: `eval.write(state, a, slot, sel, literal)` |
| a delayed write, its `sim.scheduler.Handle` | `state.schedulePut(slot, literal, delay)` (inactive region), `state.scheduleWrite` (NBA); `state.cancel(h)`; `state.scheduler.payloadOf(h) != null` = still scheduled |
| `exec.forceValue`, `exec.release` | `holds.forceValue`, `holds.release` (C6) |
| `r.scheduler.{now, phase, peekTime, sync_at, finish, pendingPayloads}` | the same fields and functions of `state.scheduler` (`lib/std/sim/scheduler.zig`: the same scheduler) |
| `r.runUntil(t)` -> `Stop` | `std_sim.Interp.runUntil(state, t)`; the inactive stop is `state.scheduler.synced` |
| `r.reset()` | a fresh `State.init(arena, program, out)` + `attachDigital` (the Program is immutable) |
| `r.fail(0, fmt, args)` | `state.fail(.E1100, fmt, args)` |
| `r.timeOf(scope)` (unit, precision) | `program.times[program.scopes[s].time]` (`Time{ scale, unit_exp }`), `program.finest` |
| `r.hier.scopes`, `r.hier.names` | `Program.scopes` + `Lowered.vpi.frames`/`lookup` (C5) |
| `r.netlist.drivers`, `r.netlist.slot_nets` | `Program.drivers`, `Program.nets`, `Program.slot_net`; live delays `state.drv_delay`, paths `state.paths`, checks `state.checks` |
| `r.host.{change, stmt_hook, done_hook, error_hook}`, `r.checks.hook`, `r.host.systf` | `State.Vpi` (C6) |
| `Ast.ExprId`/`StmtId`/`main_tok` on an `Obj` | none at run time: text is a `vpiDecompile` string prop, lines are `Table.line_*`, values are `Class.expr` rows |
| `frontend.Integer.Literal` | `kernels.Integer.Literal` (`std_sim.logic.Literal`) |
| `Design.objects[i]` / `*Obj` handle | `Table.rows` / `Handles.object(Obj)` |

## 2. Cards

Order: no card is a wrong-number card (every line is "not built"), so the
order is the dependency chain, then lines cleared: V0a, V0b, V5 (enablers),
V1 (3), V2 (3), V3 (26), V4 (11), then V7 (24), V6 (13), V8 (7) side by side,
V9a and V9c (0), V9b (15), V9d (12), V10 (gate). Skills per card: `zig` plus
the one named. Sizes: S under a day, M about a day, L several days of one
agent (L cards are ports of 1,500-3,000 old lines).

---

### V0a. Runtime skeleton, header, host spine, build

- **Clears:** 0. **Size:** L. **Depends on:** none. **Skill:** `api-design`.
- **Root cause (VERIFIED):** nothing of the new library exists: `ls lib/vpi
  src/vpi_host.zig` fails; `build/common.zig` `module_specs` has no VPI row
  besides the old `vpi` (`src/vpi/root.zig`).
- **The edit:**
  1. `lib/vpi/include/vpi_user.h`: `cp src/vpi/vpi_user.h` (byte copy).
     `lib/vpi/abi.zig`: copy of `src/vpi/abi.zig` (structs only; drop its
     imports of `callback`/`delays`/`session`/`status`, which only tests use).
     `lib/vpi/user.zig`: `src/vpi/vpi_user.zig`'s constants (lines 1-352 doc
     list and every `pub const`), without its tests.
  2. `lib/vpi/Table.zig` and `lib/vpi/Handles.zig`: exactly §C2 and §C3, with
     `test` blocks: a Builder round trip (rows, two edges and a list added
     out of row order come back grouped per row in emission order; a string
     interned twice is one `Str`; `byName` finds each `nameable` row and
     nothing else), `verify` on it, `Pool` add/get/remove
     (a removed handle's `get` is null; the reused row has a new generation),
     `encode`/`decode` round trip over every `Kind`.
  3. `lib/vpi/status.zig`: port of `src/vpi/status.zig` whole (`clearError:55`,
     `fail:70`, `noteError:86`, `failUnanswered:99`, `unansweredType:108`,
     `unansweredProp:141`, `refused:179`, `vpi_chk_error:225`), over
     `session.s.phase` instead of `session.design`/`session.starting`:
     `pub inline fn enter(comptime who: []const u8) ?*const Table` (null and
     the old error when no table is open or the phase refuses the routine),
     `pub inline fn object(comptime who: []const u8, h: abi.vpiHandle) ?Table.Obj`.
  4. `lib/vpi/print.zig` + `lib/vpi/varargs.c` + `lib/vpi/va.zig`: port of
     `src/vpi/print.zig`, with two changes. (a) Formatting is libc's:
     `varargs.c` formats with `vsnprintf` into a 4 KiB stack buffer, retries
     on the heap at the returned length, and calls
     `int vera_vpi_emit(unsigned mcd, const char *text, size_t len)`; a format
     holding `%n` is refused before the call (`BADFORMAT`, return EOF); old
     `cformat.zig` is not ported (`vera_vpi_control` keeps old's `va_list *`
     and `va.zig`'s six accessors: its arguments depend on the operation).
     (b) Channels are rows of one
     `kernels.file_table.ZfTable`: `print.zig` keeps
     `var own: ZfTable = .{}`, `var names: [ZfTable.mcd_max]?[:0]u8`,
     `log_name`, `log_file`, and `fn table() *ZfTable` = the attached State's
     `files` when `session.s.state != null`, else `&own`. mcd bit 0 writes
     fd 1 directly and unbuffered (old `channelFile:371`;
     `// tidy: allow(unbuffered-writer)`: the application's output and the
     engine's 4096-byte transcript buffer interleave by flush order, and the
     bytes must match old's), bit 1 fd 2, bit 2 the log file; bits 3.. are `ZfTable` rows 2..: add
     `pub fn reserve(self: *ZfTable, gpa: Allocator, n: u32) Allocator.Error!void`
     to `lib/kernels/file_table.zig` (appends `n` slots with a new
     `ZfSlot.reserved: bool = true`, which `open`'s reuse scan skips) and
     call `own.reserve(gpa, 2)` once, so the first user channel is 8 as old
     (`first_user = 3`) and an HDL `$fopen` mcd under VPI numbers from 8 too.
     `// ponytail: an HDL write to mcd bits 1 and 2 is dropped under VPI (old:
     stderr and the log, print.zig hdlPut); add a State file hook when a fixture writes there.`
  5. `lib/vpi/session.zig`: §C4. `attachDigital` moves `print.own` into
     `state.files` (and `close` moves it back and `freeAll`s it).
  6. Every other `lib/vpi/*.zig` of §C1 as a stub: the file header, its
     sub-state struct (`pub const Registry = struct { pub const empty: Registry = .{}; };` etc.),
     and each of its exports per §C4's table returning its failure value
     (`null`, `0`, `vpiUndefined`, nothing) after `status.fail("NOTBUILT", ...)`.
     `callback_fire.zig` stubs: `pub fn endOfCompile() void {}`,
     `startOfSimulation`, `endOfSimulation`. `run.zig` stub:
     `pub fn simulate() std_sim.State.Error!void` running
     `std_sim.Interp.run(session.s.state.?)` (the design runs, no callbacks).
     `lib/vpi/root.zig`: one `pub const x = @import("x.zig");` per file and a
     `comptime { _ = ...; }` naming every file with an `export fn`.
  7. `src/vpi_host.zig`: §C7's `main` and `digitalHost` complete (it calls
     the stubs), `analogHost` up to the compile and
     `"vpi_host: `{s}`: analog designs are not built in vera-vpi-next yet\n"`, exit 126.
     stdout discipline, copied from old `digitalHost:475`: the engine's
     transcript writer is `Io.File.stdout().writerStreaming(io, &obuf)` with
     `obuf: [4096]u8`, flushed only where old flushes (after `simulate`,
     before each host error line); nothing in the library touches C stdio.
     The `Compilation` runs on an `Io.Threaded` built as old `analogHost`
     builds its own (`.environ` from `std.c.environ`), `thread_limit` = the
     CPU count as `src/next/main.zig` `drive`. Contract tree: not written in
     V0a (no `zig` child before V9a).
     `codegen.vpi.emit` does not exist yet: V0a calls a local
     `fn emptyTable(arena, zcu) !Table` (one vpiModule row per instance,
     named, `scope` = its parent's row) so the spine runs end to end.
  8. `build/common.zig`: rows `vpi_table` (after `contract`) and `vpi_rt`
     (after `std_sim`); a row field `libc: bool = false` honoured in
     `defineModules` (`opts.link_libc = if (spec.libc) true else null`);
     `simSources` skips paths under `lib/vpi/`; `pub fn gomputeSources(b) *Module`
     moved out of `build/rewrite_comp.zig` `nextExe` (which then calls it).
     `varargs.c` includes `"include/vpi_user.h"` (the row's include dir is
     the `.c`'s directory).
  9. `build/vpi_next.zig`: `pub fn library(g: Graph) *Build.Step.Compile`
     (root `src/vpi_host.zig`; imports `comp`, `codegen`, `sema`, `vams`,
     `std_sim`, `kernels`, `contract`, `dynlib`, `vpi_table`, `vpi_rt`,
     `sim_sources`, `gompute_sources`; `link_libc = true`; never `use_llvm`
     in Debug) and `pub fn add(g: Graph, lib: *Build.Step.Compile) void`
     (step `vera-vpi-next` installing it; `build-all` depends on it;
     `vpiApp`-style runs of `tests/vpi_escaped/roundtrip.c` and
     `tests/vpi_negative/negative.c` against it as steps
     `test-vpi-escaped-next`, `test-vpi-negative-next`, NOT in `test` yet).
     `build.zig`: one call after `rewrite.add(g)`; skipped for wasi.
- **Old-side oracle:** `src/vpi/host.zig:96 main` (usage text, exit codes,
  `.log` name, `vpi_host: {t}` lines), `src/vpi/status.zig`, `src/vpi/print.zig`,
  `src/vpi/trust.zig` (`vpi_compare_objects:88`, `vpi_free_object:127`,
  `vpi_release_handle:151` error texts).
- **Red first:** (1) header identity: `build/vpi_next.zig` adds
  `b.addSystemCommand(&.{"cmp"})` with `addFileArg` of both headers and
  `expectExitCode(0)`, in `test` (deleted at the switch-over); and a `test`
  in `lib/vpi/user.zig` that `@embedFile("include/vpi_user.h")`s the copy
  and checks every `pub const` against its `#define` (the port of
  `tests/unit/vpi_tests.zig`'s last test): change one `#define` in the
  copy, both red. (2) `%n`:
  `vpi_printf("%n", &i)` returns EOF with `vpi_chk_error` set; remove the
  scan, red. (3) `Handles`: plant `gen` not bumped on `remove`, the Pool test
  goes red.
- **Commands:** loop `nix develop -c zig build check-vpi_table check-vpi_rt test-vpi_table test-vpi_rt --watch -fincremental --cache-dir .zig-cache-watch`;
  gate `tools/build-slot.sh <wt> check`, `tools/build-slot.sh <wt> test-vpi_rt`,
  `tools/build-slot.sh <wt> test-kernels`, `tools/build-slot.sh <wt> vera-vpi-next`,
  `tools/build-slot.sh <wt> diff-sim` (`ZfTable.reserve` must move no line),
  `python3 tools/check_style.py lib/vpi src/vpi_host.zig build/vpi_next.zig`.
  Lists: none change.
- **Traps:** `lib/kernels/file_table.zig` is shared with the old pipeline:
  add only the new function and field, and `reserved` defaults false on every
  existing path. Do not add `vpi_rt` to `codegen`'s or `comp`'s imports.
  `root.zig`'s export list is final here: later cards never edit it.

---

### V0b. The oracle prong: diff-comp runs VPI applications on both libraries

- **Clears:** 0 (114 lines move from `not built: backend vpi` to
  `rw-vpi (...)`; the lead rebaselines). **Size:** M. **Depends on:** V0a.
  **Skill:** `test-plan`.
- **Root cause (VERIFIED):** `tests/differential/comp.zig` `one`, first line
  after `const f = s.fixtures[k];`; `comp/fixture.zig` `argv` has
  `.vpi => unreachable`; `build/rewrite_comp.zig` passes
  `VERA_VPI_LIB=/nonexistent/vera-next-has-no-vpi.a` to `conformance-next`.
- **The edit:**
  1. `tests/differential/comp/vpi.zig` (new):
     ```zig
     pub const Side = enum { old, new };
     pub const App = struct { c: []const u8, design: []const u8, protect_keys: []const u8 }; // absolute; "" = none
     /// The application of fixture `rel`: itself when a `.c`, else its same-stem `.c`
     /// (conform's `app_of`); `//! design` and `//@ protect-keys` are read from that `.c`.
     pub fn app(arena: Allocator, io: Io, root: []const u8, rel: []const u8) !App;
     /// Compiles `a.c` against `lib`/`include` (`zig cc -std=c99 -I include -I dirname(c) c lib -o <work>/<stem>`)
     /// and runs it in `work` as vera.conf's `run.vpi`: argv `<stem> <design> [<c> when the design is a .va]`,
     /// env `VERA_PROTECT_KEYS`, `VERA_ZIG`, `VERA_VPI_WORK=<work>b/vpi-work`. A compile failure is a Run
     /// with status 255 and the compiler's stderr.
     pub fn run(arena: Allocator, io: Io, zig_exe: []const u8, lib: []const u8, include: []const u8, a: App, work: []const u8, env: *const std.process.Environ.Map) !judge.Run;
     ```
     `judge.run` cannot be reused (it wipes its work directory around one
     child): `vpi.run` makes two `std.process.run` calls as `judge.zig`
     `runWith` makes its one (cwd, `environ_map`, the 300 s timeout, a
     signal or timeout = status 255). The binary and `VERA_VPI_WORK` go in
     a sibling build directory `<work>b` (so `<k>-nb`, `<k>-ob`: add both
     tags to `comp.zig` `worker`'s cleanup list); the application runs in a
     fresh `work`, and `Run.files` = `judge.written(arena, io, work, null)`.
  2. `comp.zig` `one`: replace the `.not_built` line with a `.vpi` branch:
     new side `vpi.run(.., options.vpi_new_lib, <repo>/lib/vpi/include, ..)`
     in `<work>/<k>-n`; a new stderr starting `vpi_host: ` and holding
     `not built in vera-vpi-next yet` is `.not_built = "backend vpi (<the routine or phrase>)"`;
     old side in `<work>/<k>-o` through `oldRun`'s memo (key: `old_base`,
     `"vpi\x00"`, the `.c`'s and design's fixture-relative paths; `"src/vpi"`
     joins `old_inputs`, which already lists `src/codegen/exe`); `judge.compare(arena, old, new, true)`; owner
     `rw-vpi (run)`, or `rw-vpi (build)` when either side's status is 255
     from the compile; rulings through the existing `tiebreak`
     (`.expected.txt` beside the `.c`, else its `//! stdout` lines).
     The `-j1` resample skips `.vpi`.
  3. `build/rewrite_comp.zig`: options `vpi_old_lib` (`g.vpi_host`, a new
     `Graph` field `vpi_host: *Build.Step.Compile` set in `build.zig`),
     `vpi_new_lib` (`vpi_next.library(g)`); the include dirs come from the
     environment (`VERA_VPI_INCLUDE` is old `src/vpi`; the new one is
     `<VERA_REPO_ROOT>/lib/vpi/include`); the zig executable is
     `VERA_ZIG_EXE` (`common.setSuiteEnv` sets all three).
  4. Each side's run timeout is `judge`'s 300 s; the `zig cc` link of one
     application is one child at a time per worker (`-Dcomp-jobs` bounds it).
- **Old-side oracle:** `tests/conformance/tools/vera.conf` `compile.vpi` and
  `run.vpi`; `build/vpi.zig` `vpiApp`/`vpiRuns` (cwd per run, env).
- **Red first:** point `vpi_new_lib` at the old library: all 114 agree
  (XPASS on every line: the prong compares); point it back: every line is
  `not built: backend vpi (...)` or `rw-vpi (...)`. Determinism: one fixture
  (`verilog/pli/end_compile_objects.c`) run twice on the new side, bytes equal.
- **Commands:** `tools/build-slot.sh <wt> diff-comp -Dcomp-filter='verilog/pli/end_compile_objects'`;
  gate `tools/build-slot.sh <wt> diff-comp -Dcomp-filter='ch11_vpi|ch12_vpi_routines|verilog/pli' -Dcomp-rebaseline=true`
  and report the vpi lines of `zig-out/comp.xfail.new` (the lead accepts
  them: `comp.xfail` is space-separated, compare paths with `awk '{print $1}'`).
- **Traps:** `comp.xfail` covers a line only while its owner prefix (text
  before the first `:`) matches. The 34 fixtures over a `.va` design keep
  the prefix `not built` (V0a's host exits 126 for them until V8/V9a), so
  their lines stand; the 80 over a `.v` design become `rw-vpi (run)` lines
  and must be rewritten in the same merge or the gate goes red. `.va` designs under these three directories
  are other owners' lines: the filter matches them too; touch none. The
  analog fixtures spawn `zig` to build a device library: a heavy call, one
  slot.

---

### V5. `vams.render`: an expression's source text

- **Clears:** 0 (V6 and V7 need it for `vpiDecompile`). **Size:** M.
  **Depends on:** none (can start day one). **Skill:** `compiler-construction`.
- **Root cause (VERIFIED):** `lib/std/vams/` has no printer
  (`ls lib/std/vams`: Ast, AstGen, Parse, Preprocessor, Vir, ...); old
  `src/vpi/decompile.zig:174 decompile` prints from `frontend.Ast`, which the
  new pipeline does not build.
- **The edit:** `lib/std/vams/render.zig` (+ `pub const render = @import("vams/render.zig");` in `lib/std/vams.zig`):
  ```zig
  /// Writes expression `node` of `tree` as old `decompile` spells it: operators
  /// with their precedence-minimal parentheses, one space around a binary
  /// operator, literals as written (the token's bytes), a call as `name(a, b)`.
  pub fn expr(w: *std.Io.Writer, tree: *const Ast, node: Ast.Node.Index) std.Io.Writer.Error!void;
  ```
  Port `decompile.zig`'s `binaryPrec:273`, `precOf:294`, `unarySpelling:308`,
  `binarySpelling:326`, `writeLeaf:202`, `decompileCall:187` over
  `vams.Ast.Node.Tag`. Recursion is on input depth: bound it by
  `vams.Parse.max_depth` (assert) as the parser does.
- **Old-side oracle:** `src/vpi/decompile.zig` (IEEE 1364-2005 §26.6.26 b,
  §26.6.19 g: "the same precedence and associativity as the source").
- **Red first / oracle:** `tests/differential/render.zig` (step `diff-render`
  in `build/rewrite.zig`, list `tests/differential/render.xfail`, ends empty):
  for every expression of every `.v` and `.va` fixture under
  `VERA_FIXTURE_ROOT`, `render.expr` of the new tree equals old
  `decompile.decompile` of the old tree (both parsers run in the test; walk
  the two trees' expression lists in source order and compare counts first).
  Plus the round trip with no old side: `Parse(render(e))` is structurally
  `e` (same tags and tokens). Plant: drop the parentheses around a
  lower-precedence operand; both go red.
- **Commands:** loop `zig build check-vams test-vams --watch ...`; gate
  `tools/build-slot.sh <wt> diff-render` (a corpus step: one slot),
  `tools/build-slot.sh <wt> check`.
- **Traps:** `lib/std/vams.zig` is every stage's import: add the one line,
  nothing else. `diff-render` reads the fixture tree: `has_side_effects`.

---

### V1. Object model core: Sema's side tables, the emitter's declarations, traversal, properties, phase callbacks

- **Clears:** 3 (`ch11/printf_mcd.c`, `ch12/printf_log.c`,
  `pli/end_compile_objects.c`). **Size:** L. **Depends on:** V0a (V0b to
  measure). **Skill:** `data-oriented-design`.
- **Root cause (VERIFIED):** `sema.digital.Lowered` exports per-slot names,
  scopes and ranges only (`src/Sema/digital.zig` `Lowered`: `slot_names`,
  `slot_scope`, `slot_msb`, `scope_instance`, `instance_ports`); the frames
  and names that bind a declaration to its slot (`Lower.frames`, `Lower.names`,
  `Lower.instance_frame`) die with `lower`. No emitter exists.
- **The edit:**
  1. `src/Sema/digital.zig`: §C5's `Options.vpi`, `UserSystf(s)`, `Vpi`,
     `ImplicitNet`, `VpiSite` (the whole `Kind` enum now), `Lowered.vpi`;
     `Lower` gains `vpi_sites: std.ArrayList(VpiSite) = .empty`; `lower`
     sets `.vpi = try vpi.finish(&l)` last.
     `src/Sema/digital/vpi.zig`: §C5's functions (`finish` sorts with
     `std.sort.block`, stable, key `(frame, @backingInt(inst), @intFromEnum(kind))`;
     `retain` is written here and first called by V4).
     Sites V1 records: `.frame` in `decl.zig` `genBlock` (its `inner`
     frame, keyed by the parent frame `f` and the block `b`),
     `decl.blockFrame` (`f`, keyed by `outer` and `i`), `sub.declare`
     (`own.frame`, the `Storage`'s; and `.sub` = `row`); `.instance` in
     `decl.zig` `place` (key: frame `f`, instruction `i`; value: `child`).
  2. `src/next/Compilation/Config.zig`: `vpi: bool = false`;
     `backend.semaDigital` passes `.vpi = comp.config.vpi`.
  3. `src/codegen/vpi.zig` `emit` (§C5) for a `.v` design, porting
     `src/vpi/model_digital.zig:45 buildDigital`, `model_arrays.zig:44 addArray`,
     `:114 addRange`, `:133 addBits`, `model.zig:256 freeze` (the per-scope
     lists) and `property.zig`'s per-kind answers as **props**:
     - one vpiModule row per `Zcu.instances` row, in order (`n_modules`);
       `name` = the last component of `Zcu.Instance.name`, `scope` = the
       object of the `Program.scopes` row above its own scope
       (`Lowered.scope_instance`, `Program.scopes[s].parent`; set with
       `Builder.setScope` once that gen scope's row exists); props
       vpiTopModule, vpiCellInstance, vpiTimeUnit, vpiTimePrecision
       (`Program.times[Program.scopes[s].time]`), string props vpiDefName,
       vpiLibrary (`zcu.libraryOf`), vpiConfig, vpiFile; `Class.scope`.
     - per frame, walking its module's Vir `body` in source order and
       asking `vpi.lookup`: ports (vpiPort: vpiDirection, vpiPortIndex,
       vpiScalar/vpiVector, `k.net_slot`, edges vpiLowConn/vpiHighConn left
       to V7), nets (vpiNet: vpiNetType from `Program.nets[name.net]`,
       vpiImplicitDecl from `Vpi.implicit`, vpiSigned, vpiScalar, vpiVector,
       vpiExpanded), regs, integer/time/real variables, named events,
       parameters and localparams (`Class.constant`: the slot's `init_v`/`init_x`
       words; vpiConstType, vpiLocalParam, vpiSigned), arrays (vpiRegArray /
       vpiNetArray / array variables with `k.array_low`, members as rows of
       `Class.slot` in increasing index, each with edges vpiParent, vpiIndex
       to a decimal vpiConstant row), ranges (vpiRange rows with
       vpiLeftRange/vpiRightRange constants from `Name.msb/lsb/dims`), bits
       (`Class.select`) only where old `addBits` makes them.
     - gen scopes (vpiGenScope / vpiGenScopeArray from `.frame` sites),
       named blocks and task/function scopes as `Class.scope` rows with
       their declarations (the same walk over their Vir body); their
       statements are V6's.
     - the per-module lists old `Scope` holds (`ports`, `nets`, `regs`,
       `params`, `integers`, `reals`, `reg_arrays`, `net_arrays`, `variables`,
       `internal`, `children`), as `list(module, vpiX, ...)`; `top`;
       `Ctx.scope_obj`, `Ctx.slot_obj`, `Ctx.module_of_instance`.
     - `Table.line_*` for every declared row (`pp` offset -> file, line),
       through one helper
       `pub fn locate(b: *Table.Builder, cx: *Ctx, obj: Table.Obj, file: Zcu.File.Index, offset: u32) EmitError!void`
       the three halves call too; `protected_file` =
       `b.str(vams.Preprocessor.protect.file_name)` ("<protected envelope>":
       the decrypted cleartext is its own file, as in the old front end);
       `b.nameable(obj)` for every row old enters in `Design.by_name`
       (`model.zig:333 nameTable`).
     - `finest = program.finest`, `search_up = false`.
     Then calls the three stub halves (`vpi/structure.zig`, `vpi/code.zig`,
     `vpi/analog.zig`, each `pub fn emit(b, cx) EmitError!void {}`).
     `src/vpi_host.zig`: replace `emptyTable` by `codegen.vpi.emit`.
  4. `lib/vpi/traverse.zig`: `Iters` (a `Handles.Pool` of
     `Iter{ items: Span, at: u32, use: u64, ty: u16 }` over one
     `iter_items: std.ArrayList(u64)`), and the routines: `vpi_handle` =
     computed relations (vpiScope, vpiModule, vpiParent) then `Table.edgeTo`;
     `vpi_iterate` = NULL-reference sets then `Table.listOf` (an absent or
     empty list is NULL with no error, IEEE §27.21); `vpi_scan` frees the
     iterator at its end; `vpi_handle_by_name` (full names split on `.`,
     one `Table.byName` per component, climbing `scope` when
     `table.search_up`; escaped identifiers as `tests/vpi_escaped` exercises them),
     `vpi_handle_by_index` (`k.array_low`), `vpi_handle_by_multi_index`;
     `vpi_handle_multi` returns `delays.interModPath` / `analog_call.derivative`
     (both stubs). Port every refusal text of `handle.zig:40-320`,
     `iterate.zig:42-125`.
  5. `lib/vpi/property.zig`: `vpi_get` = computed (vpiType, vpiSize,
     vpiLineNo, vpiProtected = `Table.isProtected`) then `Table.propOf`; `vpi_get_str`
     = vpiType (old `schema.typeName:` table, moved here), vpiName,
     vpiFullName (`spellFull:444`, `writeFull:454`: names up `scope`, joined
     with `.`, into the §12.12 buffer of 4096 bytes), vpiFile, then a string
     prop; `vpi_get_real` (old `:240`); `failUnanswered` texts as old.
  6. `lib/vpi/callback.zig` + `callback_fire.zig`, phase reasons only:
     `Registry` = `Handles.Pool(Cb)` with
     `Cb{ reason: u16, time_type: u8, value_fmt: u8, obj: u64, routine: abi.Routine, user_data: ?[*]u8, index: c_int, due: u64 }`
     and `order: std.ArrayList(u32)`, the live rows in registration order
     (a dispatch walks it and filters by reason, as old walks `cbs`; no
     linked list); `vpi_register_cb`,
     `vpi_remove_cb`, `vpi_get_cb_info` for cbEndOfCompile,
     cbStartOfSimulation, cbEndOfSimulation (any other reason:
     `status.fail("NOTBUILT", ...)`); `fireAll:59`, `endOfCompile:77`,
     `startOfSimulation:88`, `endOfSimulation:96` with old's rule for a
     callback registered or removed during dispatch (`callback.zig sweep:465`,
     `retire:483`). `run.simulate` calls `startOfSimulation` before and
     `endOfSimulation` after the run.
- **Old-side oracle:** the files and lines named above; `schema.zig`
  `typeOf`/`typeName`; IEEE 1364-2005 §26.6.1-§26.6.12 object diagrams.
- **Red first:** (1) `tools/build-slot.sh <wt> test-vpi-escaped-next`
  (expects `vpi-escaped=ok objects=32 `) is red before this card. (2) A
  `test` in `src/codegen/vpi.zig` over a three-module design with a generate
  loop and a memory: `Table.verify`, `n_modules == zcu.instances.len`, every
  declared slot has exactly one `slot_obj`; plant "drop each module's last
  port": the port-count assertion goes red. (3) diff-comp on the three
  fixtures: `XPASS` reported.
- **Commands:** loop `zig build check-sema check-codegen check-vpi_rt test-vpi_rt test-codegen --watch ...`;
  `tools/build-slot.sh <wt> test-sema`, `test-codegen`, `test-vpi_rt`,
  `test-vpi-escaped-next`, `test-vpi-negative-next`;
  `tools/build-slot.sh <wt> diff-comp -Dcomp-filter='ch11_vpi/printf_mcd|ch12_vpi_routines/printf_log|pli/end_compile_objects'`;
  then `tools/build-slot.sh <wt> diff-sim` and
  `tools/build-slot.sh <wt> diff-comp -Dcomp-filter='verilog/ch'` (no `.v`
  line may move: `Options.vpi` is false there).
- **Traps:** with `Options.vpi` false, `lower` must allocate nothing new and
  write the same Program bytes (`diff-sim`, `diff-digital-exe` are the proof;
  V1 runs `diff-sim`). `decl.zig`, `sub.zig` are also L15's files: add only
  the `vpi.site` lines. Row order is the oracle's order: `vpi_iterate` walks
  lists in the order emitted, so emit in source order.

---

### V2. Values: `vpi_get_value`, `vpi_put_value` with no delay

- **Clears:** 3 (`pli/array_object_kinds.c`, `pli/vpi_value_formats.c`, `.v`).
  **Size:** M. **Depends on:** V1. **Skill:** `assertions`.
- **Root cause (VERIFIED):** the V0a stubs; old `src/vpi/value.zig:134 read`
  reads `r.values[slot]`, which has no counterpart call yet.
- **The edit:**
  - `lib/vpi/value_text.zig`: port of `src/vpi/value_text.zig` whole
    (`radixString:85`, `binText:173`, `decimal:245`, `toReal:47`, ...): pure
    functions over `kernels.Integer.Literal`.
  - `lib/vpi/value.zig`: `vpi_get_value` (`:184`), `read(o: Obj, v: *abi.Value, st: *Store)`
    (`:134`), `formatInto:373`, `strength:342`, `scalar:360`, `Store` (the
    §12.14 static buffers). The source of bits, by `Row.class`:
    `.slot` -> `std_sim.eval.read`; `.select` -> the `Sel`'s bits of its slot;
    `.constant` -> `Table.consts`; `.expr` -> `std_sim.eval.eval` (a real
    row: `eval.real`); any other class: old's "has no value" refusal for
    that object type. `State.init` has run before cbEndOfCompile (C7), so
    a read there sees the time-0 values, as old sees the elaborated ones.
    A row with prop vpiAutomatic = 1 refuses as old.
  - `lib/vpi/value_put.zig`: `vpi_put_value` (`:114`) for vpiNoDelay:
    `toPlanes:333` (every format -> planes; radix strings through
    `kernels.Integer` parse), `state.store` for `.slot`,
    `std_sim.eval.write(state, a, slot, sel, literal)` for `.select`, a named
    event's toggle (`state.trigger`), the read-only refusal
    (`session.s.clock.read_only`), `badPut:519` texts. Delays, force,
    release, events: `status.fail("NOTBUILT", ...)` until V3.
- **Old-side oracle:** `src/vpi/value.zig`, `value_text.zig`, `value_put.zig`;
  VAMS §12.16, §12.30 (Table 12-4's formats).
- **Red first / oracle:** `tests/differential/vpi_value.zig` (step
  `diff-vpi-value` in `build/rewrite.zig`; imports the old `vpi` module's
  `value_text` and the new `vpi_rt`'s): 10^5 seeded random four-state
  literals (widths 1..200, x and z mixed) times every string format, new
  text == old text. Plant: print `x` for a partially unknown hex nibble
  (it is `X`); red.
- **Commands:** loop `zig build check-vpi_rt test-vpi_rt --watch ...`;
  `tools/build-slot.sh <wt> diff-vpi-value`;
  `tools/build-slot.sh <wt> diff-comp -Dcomp-filter='pli/array_object_kinds|pli/vpi_value_formats'`.
- **Traps:** `value_put.zig` is V3's next: keep the delay arms as one
  `switch (flags & ~vpiReturnEvent)` with `NOTBUILT` prongs V3 replaces.

---

### V3. The run: the engine seam, time walk, every callback reason, delayed puts, force and release

- **Clears:** 26 (the V3 row of §1). **Size:** L. **Depends on:** V2.
  **Skill:** `data-oriented-design` (the seam's cost).
- **Root cause (VERIFIED):** `lib/std/sim/State.zig` has no host hook (grep
  `vpi` there: none); `lib/std/sim/holds.zig` has `on`, `apply`, `off` but no
  constant force (`lib/sim/digital/waiters.zig:324 forceValue` is not ported);
  `State.schedulePut` returns `void`, so a scheduled put cannot be cancelled.
- **The edit:**
  1. `lib/std/sim/State.zig`, `Interp.zig`, `holds.zig`, `tchk.zig`,
     `readmem.zig`: §C6, all of it. `Interp.runFrom` becomes
     `fn loop(comptime hooked: bool, s, scratch, start) Error!void` with
     `if (hooked) if (s.vpi_pcs.isSet(pc)) try s.vpi.?.stmt(s.vpi.?.ctx, s, pc);`
     before the dispatch `switch`, and
     `pub fn runFrom(...) { return if (s.vpi != null) loop(true, ...) else loop(false, ...); }`.
     `holds.forceValue`: the force layer takes the empty range `.{ .start = 0, .end = 0 }`
     and the value is stored past the hold (old sets `assigns.active`; new:
     the same flag `State.holding` that `holds.apply` uses); `holds.release`
     as `waiters.zig:283`.
  2. `lib/vpi/run.zig`: port of `src/vpi/run.zig`: `Clock{ now: u64 = 0, started: bool = false, read_only: bool = false, reset_request: ?bool = null, resets: u32 = 0 }`,
     `simulate:224`, `timeSteps:434` (the pass budget is `state.budget`),
     `runUntil:497`, `ticksOf:275`, `timeNow:301`, `unitsOf:310`,
     `vpi_get_time:323`, `vera_vpi_control:571` (vpiStop, vpiFinish, vpiReset
     with `max_resets = 1000` and old's E1100 text, vpiSetInteractiveScope),
     time queues (`asQueue:352`, `nextTime:363`, `timeQueues:385`; handles of
     kind `.queue`). vpiReset: a fresh `State.init` over the same Program in
     the session arena, `attachDigital` again, `value_put` events dropped.
  3. `lib/vpi/callback.zig`, `callback_fire.zig`: the rest of
     `src/vpi/callback.zig:206 vpi_register_cb` (every reason, every refusal
     text, `unansweredReason:519`, `startupReason:541`),
     `vpi_get_data`/`vpi_put_data` (refused as old), and of
     `callback_fire.zig`: `nextDue:190`, `pendingTimes:208`, `isDue:221`,
     `fireDue:235`, `fireNext:255`, `fireSlot:274`, `fireOverride:315`,
     `onDone:337`, `fireStmt:397`, `onTchk:136`, `runError:157`,
     `onRunError:168`, `pliError:179`, reset reasons. `pub const vtable: std_sim.State.Vpi`
     wires them. Registration maps the object to its key by `Row.class`:
     cbValueChange on `.slot`/`.select` sets `state.vpi_slots`; cbStmt on
     `.stmt` sets `state.vpi_pcs` at `payload`; cbAssign/cbDeassign/cbForce/
     cbRelease on `.stmt` use `k.done_pc`, on `.slot` the slot;
     cbTchkViolation on `.check`. Old `callback_sites.zig` (engine site
     tables) is not ported: `payload` is the site.
  4. `lib/vpi/value_put.zig`: vpiInertialDelay / vpiTransportDelay /
     vpiPureTransportDelay (`:287-330`: which scheduled events each removes),
     vpiForceFlag (`holds.forceValue`), vpiReleaseFlag (`holds.release`, the
     released value written back to the caller), vpiReturnEvent / vpiCancelEvent:
     `Events` = `Handles.Pool(Event{ handle: std_sim.scheduler.Handle, slot: u32 })`,
     `scheduled:76`, `prune:433`, `cancel:448`, `dropScheduled:101`.
- **Old-side oracle:** `src/vpi/run.zig`, `callback.zig`, `callback_fire.zig`,
  `value_put.zig`; `lib/sim/digital/waiters.zig:262,283,324`,
  `lib/sim/digital/exec.zig:463` (the statement hook's place),
  `instructions.zig:218,230,276` (done sites); VAMS §12.31, §8.5.1 (a
  cbReadWriteSynch is an inactive event: `scheduler.sync_at`).
- **Red first:** (1) a `test` in `lib/std/sim/test.zig`: a State with a
  recording `Vpi` whose `vpi_slots` has one bit: `changed` is called once per
  change of that slot and never for another; plant the guard before `wake`:
  the order assertion (waiters queued first) goes red. (2) a model test in
  `lib/vpi/callback.zig`: random register/remove/fire sequences against a
  plain list model, same firing order. (3) plant cbReadOnlySynch before
  cbReadWriteSynch in `timeSteps`: `ch11_vpi/cb_time_regions` goes red.
- **Commands:** loop `zig build check-std_sim check-vpi_rt test-std_sim test-vpi_rt --watch ...`;
  `tools/build-slot.sh <wt> test-std_sim`, `test-vpi_rt`;
  `tools/build-slot.sh <wt> diff-comp -Dcomp-filter='ch11_vpi/cb_|ch12_vpi_routines/sim_control|pli/mcd'`
  then the V3 names of `research/plan/vpi.tsv`; `tools/build-slot.sh <wt> diff-sim`
  and `diff-digital-exe` (no line moves, list `native` stays 0); the seam's
  cost: `tools/bench_exe.sh 5 <vera-next built before this card>`, the
  `lfsr` interpreter row within run-to-run noise (a speed claim cites it).
- **Traps:** `State.zig`, `Interp.zig` are L15's files too: the edits are
  the guard lines and `loop`'s `comptime` parameter, nothing else moves.
  `schedulePut`'s three callers (`lib/std/sim/resolve.zig`, the §14.6 pulse
  edges) take `_ = try`.
  `std_sim.serial` and the native step (`src/codegen/digital_next/native.zig`)
  read `Program`, not `State`: untouched. `pli/mcd` needs V0a's shared
  `ZfTable` after `attachDigital` and after a reset (move it to the fresh State).

---

### V4. Digital user system tasks and functions

- **Clears:** 11 (the V4 row of §1). **Size:** L. **Depends on:** V3.
  **Skill:** `compiler-construction`.
- **Root cause (VERIFIED):** `src/Sema/digital/sysfn.zig` `sysOf`:
  `sys_fns.get(name) orelse { ... return l.refuseFmt("the system function `{s}`", .{name}); }`
  and `src/Sema/digital/task.zig` `task`:
  `tasks.get(name) orelse return l.refuseFmt("the system task `{s}`", .{name});`
  (spot check: `vera-next --elab verilog-ams/digital/systf.v` exits 126,
  `the digital lowering of the system function `$p02_sum` is not built`).
  `Program` has no call row for an application's routine.
- **The edit:**
  1. `lib/std/sim/Program.zig`: §C6's `Systf`, `Task.Kind.user`,
     `Expr.Tag.systf` (documented beside `.file`). `Interp.task`'s switch:
     `.user => try s.vpi.?.systf(s.vpi.?.ctx, s, t.a)`. `eval.evalRow`:
     `.systf => { try s.vpi.?.systf(...); read `Systf.result` (a real row:
     its 64 bits) }`. `Device.zig`'s purity switch (the `.file, .scan, .fread`
     prong): add `.systf`. `serial.zig` round-trips `extra` already.
  2. Sema: `sysfn.zig` and `task.zig` look in `l.options.user_systfs` **before**
     the built-in tables (an application may override `$display`,
     `pli/builtin_override`): a task registration at a statement lowers to
     `.task` with `Task.Kind.user`; a function registration in an expression
     to `Expr.Tag.systf`, typed by `functype` (int: 32 signed; real; time:
     64 unsigned; sized: `user_systfs.width(ctx, reg)` unsigned, signed for
     `sized_signed`), its value read from a hidden result slot (`l.b.slot`).
     Each value argument is lowered with `vpi.retain` and its `.expr` row
     goes into `Systf.args`; a non-value argument (a scope, an array, a named
     event, a module: `expr.nameOf` says which) gets `none`. A task
     registration called as a function (§20.3) still lowers (32 bits) and
     sets `Vpi.misuse` to the first such name; a function called as a
     statement is legal (its value dropped). Site: `vpi.site(l, .systf, call, extra index)`.
     `Compilation/Config.zig`: `user_systfs: ?sema.digital.UserSystfs = null`,
     passed by `backend.semaDigital`.
  3. `lib/vpi/systf.zig`, the digital half of `src/vpi/systf.zig`:
     `Registry` = SoA `{ name, type, functype, calltf, compiletf, sizetf, user_data, width: u32 (0 = not asked) }`
     with capacity 4096; `vpi_register_systf:305` (`checkName:516`, old
     refusal texts, the startup-phase rule), `vpi_get_systf_info:359`,
     `vpi_put_userdata:403`/`vpi_get_userdata:419` (per call object),
     `find:124`, `asSystf:185`, `all:272`. For the compile (`lib/` imports
     no `src/`, so the runtime exports plain data and the host maps it into
     `sema.digital.UserSystfs`):
     `pub const UserRow = struct { name: []const u8, task: bool, functype: u8 };`,
     `pub fn userRows(arena: Allocator) Allocator.Error![]const UserRow` and
     `pub fn width(ctx: ?*anyopaque, reg: u32) u32` (calls the registration's
     sizetf the first time, at most once: `width:464`; 32 with no sizetf, 1
     for an answer of 0). `buildCalls:201`: after `session.open`, for every
     `Class.systf` row in `k.systf_site` order, compiletf with the call
     active (`vpi_handle(vpiSysTfCall, NULL)`). `callDigital:474`: the
     `Vpi.systf` hook: sets the active call, runs calltf; a
     `vpi_put_value` onto the call object writes `Systf.result`.
     `src/vpi_host.zig`: prints old's §20.3 line when `lowered.vpi.misuse.len != 0`
     (exit 1, before the run, where old `run.simulate` refuses).
  4. `src/codegen/vpi.zig`: `pub fn callRows(b, cx) EmitError!void`: one row
     per `.systf` site of `Vpi.sites`, numbered (`k.systf_site`) by
     (instance row of the site's frame, the call's token offset): old
     `buildCalls` runs compiletf in that order. Each is a vpiSysTaskCall /
     vpiSysFuncCall row, `Class.systf` (payload = the site's value),
     `scope` = `cx.scope_obj[frames[site.frame].scope]`, string prop vpiName, edge vpiUserSystf left to the
     runtime (computed from the name), list vpiArgument: per argument a
     `Class.expr` row over its retained row (vpiType by what the argument
     is) or the declared object (`Ctx.slot_obj`/`scope_obj`) for a non-value
     argument; `vpiDecompile` when V5 has landed (else absent).
- **Old-side oracle:** `src/vpi/systf.zig`; `lib/sim/digital/expr_types.zig:260`,
  `compile_stmt.zig:324` (the lookup order), `instructions.zig:109`,
  `evaluate.zig:433`; IEEE 1364-2005 §20.3, §26.1.1, §26.6.19(e), §27.31.
- **Red first:** (1) a Sema test: a design calling `$u(a + 1, b)` with
  `user_systfs = {$u function int}` lowers to an `Expr.Tag.systf` whose two
  `args` rows are non-constant; plant "fold the argument at compile time":
  `pli/retained_arguments_evaluate_on_each_read` goes red (its second read
  must see the new value). (2) `width` is called once for two calls of one
  sized function, and never for a registered function the design does not
  call (assert in the test's callback).
- **Commands:** loop `zig build check-std_sim check-sema check-vpi_rt test-sema test-std_sim --watch ...`;
  `tools/build-slot.sh <wt> test-sema`, `test-std_sim`, `test-vpi_rt`;
  `tools/build-slot.sh <wt> diff-comp -Dcomp-filter='ch11_vpi/systf_digital|ch11_vpi/vlog_info|pli/systf|pli/builtin_override|pli/startup_phase|pli/task_as_function|pli/utilities|pli/argument_handle|pli/retained_arguments'`;
  `tools/build-slot.sh <wt> diff-sim`, `diff-digital-exe`, `diff-rtlil` is
  external (skip), `diff-digital-device`.
- **Traps:** with `user_systfs == null` the two lookups are one `if` on an
  optional: every `.v` list stays put (`diff-sim`, `diff-digital-exe`).
  `Expr.Tag`/`Task.Kind` gain a tag: `zig build check` names every
  exhaustive switch (expected: `eval.zig` `evalRow`, `Interp.zig` `task`).
  `src/codegen/digital_next/native.zig` `pure` and `lib/std/sim/Device.zig`'s
  file-I/O scan both end in `else`: a `.systf` row is interpreter-only and
  needs no line there (VERIFIED). Open question Q3 (the `width` callback).

---

### V7. Structure: primitives, UDPs, specify, timing checks, delays, attributes, connections, module arrays, protected objects

- **Clears:** 24 (the V7 row of §1). **Size:** L. **Depends on:** V4, V5
  (`vpiDecompile` of terminal and delay expressions); side by side with V6
  and V8. **Skill:** `compiler-construction`.
- **Root cause (VERIFIED):** V1's `vpi/structure.zig` is an empty stub;
  `lib/vpi/delays.zig` is a stub; Sema's digital lowering never reads a Vir
  `attrs` list (`grep -rn attrs src/Sema/digital`: none), so no attribute
  value is folded anywhere on the new side.
- **The edit:**
  1. Sema, sites only (each a `try vpi.site(l, kind, inst, row)` where the
     row is appended, or `vpi.retain`): `.driver` for each `Program.Driver`
     of a Vir `assign` and of a gate / UDP / MOS `instance`
     (`l.wires` row `i` is `Program.drivers` row `i`: `drivers.zig` `update`
     asserts the two lengths equal; so the site's value is
     `l.wires.items.len` just before each `l.wires.append` in `gates.zig`
     `instance`/`udp` and in the `assign` lowering of `nets.zig`, in
     terminal order); `.tran` (`gates.zig`'s `TranRow`); `.udp`
     (`gates.zig`, `l.udp_tables`); `.path` (`specify.zig`, one per
     `Program.Path`); `.check` (`tchk.zig`, beside `l.check_sites.append`);
     `vpi.retain` of every delay expression, every gate terminal, every
     port connection (`ports.zig` `group`/`declareNet`'s `Conn`) and, new in
     `src/Sema/digital/vpi.zig`,
     `pub fn attrs(l: *Lower, list: Vir.List(Inst.Attr)) Error!void`
     (retains each attribute's value body's last instruction; an attribute
     with no value is the constant 1, IEEE §3.8), called for the `attrs` of
     `Module`, `Io`, `Net`, `Variable`, `Param`, `Instance`, `Block` payloads
     and `Vir.CallAttrs` where each is lowered.
  2. `src/codegen/vpi/structure.zig` `emit`, porting `src/vpi/code_module.zig`
     (`primitive:332`, `modPath:381`, `timingCheck:416`, `term:449`,
     `delays:509`, `termDir:528`), `udp.zig:34 udpDefns`,
     `attribute.zig:218 attach` (`supports:150`: which classes carry
     attributes), `model_arrays.zig:179 addModuleArrays`,
     `model_digital.zig:271 addConnections` (vpiHighConn/vpiLowConn),
     `reverse_index.zig` (`lowConnPorts:105`, `driversLoads:137`: written
     here as lists vpiDriver/vpiLoad/vpiLocalDriver/vpiLocalLoad from
     `Program.drivers[..].net`, `Driver.sensitivity` and `Program.fan`), and
     `code_tables.zig` (`gateType:189`, `defName:213`, `switchType:232`,
     `drive:255`, `polarity:393`) as props:
     vpiGate/vpiSwitch/vpiUdp rows (`Class.driver` or `.tran`, vpiPrimType,
     vpiStrength0/1, vpiDefName; vpiPrimTerm rows with vpiTermIndex,
     vpiDirection, edge vpiExpr), vpiUdpDefn rows (`udp_defns`, table entries
     as old), vpiModPath (`Class.path`; vpiPathType, vpiPolarity,
     vpiDataPolarity, vpiModPathHasIfNone; vpiPathTerm rows), vpiTchk
     (`Class.check`; vpiTchkType; vpiTchkTerm rows), vpiSpecParam
     (`Class.constant`), vpiAttribute rows (`Class.constant` from the
     retained row: `Program.constOf`, declared width and x/z kept), 
     vpiModuleArray rows over `.instance` sites of one instruction,
     vpiParamAssign / vpiDefParam rows. Every row made here is located
     with V1's `locate` (line and file; vpiProtected follows from the file).
  3. `lib/vpi/delays.zig`: port of `src/vpi/delays.zig` whole
     (`vpi_get_delays:81`, `vpi_put_delays:166`, `fill:343`, `pathDelays:376`,
     `putModelDelays:424`, `putEngineLimits:467`, `getPathDelays:510`,
     `putPathDelays:527`, `interModPath:293` with handles of kind `.impath`,
     pulse limits) over `state.drv_delay[row]` (`Class.driver`),
     `state.tran_delay`, `state.paths[row]` (`Class.path`) and the check's
     limits (`Class.check`): add
     `pub fn putLimits(s: *State, check: u32, limits: []const u64) void` and
     `pub fn limitsOf(s: *const State, check: u32, out: []u64) u32` to
     `lib/std/sim/tchk.zig` (port of `lib/sim/digital/tchk.zig:264`), and
     `pub fn putUdp(s: *State, a: Allocator, driver: u32, bit: Bit) Error!void`
     to `lib/std/sim/resolve.zig` (port of `lib/sim/digital/vpi.zig:110
     vpiPutUdp`), called by `value_put.zig`'s `putUdp:464` arm for a
     `Class.driver` row whose `Driver.source == .udp` and is sequential.
- **Old-side oracle:** the files above; IEEE 1364-2005 §26.6.13-§26.6.15
  (primitives, UDP, specify), §26.6.42 (attributes), §27.9/§27.32 (delays),
  §28 (protected: `vpiProtected`, and what a protected object refuses).
- **Red first:** (1) a put-then-get round trip in `lib/vpi/delays.zig`'s
  tests over a hand-built Program with one gate, one path and one `$setup`:
  `vpi_put_delays` then `vpi_get_delays` returns what was put for every
  `no_of_delays` (1, 2, 3, 6, 12) and `mtm_flag`; plant "ignore the fall
  delay": red. (2) an emitter test: every `Program.drivers` row whose origin
  is a gate or an assign has exactly one row of `Class.driver`.
- **Commands:** loop `zig build check-sema check-codegen check-vpi_rt check-std_sim test-codegen test-vpi_rt --watch ...`;
  `tools/build-slot.sh <wt> test-sema`, `test-codegen`, `test-std_sim`, `test-vpi_rt`;
  `tools/build-slot.sh <wt> diff-comp -Dcomp-filter='ch11_vpi/primitives|ch11_vpi/put_delays|ch11_vpi/specify_objects|ch12_vpi_routines/intermod_path|ch12_vpi_routines/path_delays|ch12_vpi_routines/pulse_|ch12_vpi_routines/seq_udp|ch12_vpi_routines/tchk_violation|pli/attributes|pli/delays|pli/module_array|pli/prim|pli/protected|pli/specify|pli/structure|pli/timing_checks'`,
  then every V7 name of `vpi.tsv`; `diff-sim` and `diff-digital-exe` (no line moves).
- **Traps:** `gates.zig`, `specify.zig`, `tchk.zig`, `nets.zig`, `ports.zig`
  belong to L15 (digital lists): add `vpi.site`/`vpi.retain` lines only; with
  `Options.vpi` false nothing may change (`vpi.retain` returns before
  lowering). `pli/b_G_vpi_user.c` (2,311 lines) and `pli/structure.c` also
  walk behaviour objects: they clear only when V6 has landed too. A UDP
  definition is not a `Zcu.instances` row (`decl.zig` `instance` refuses a
  `.primitive` module there): UDP instances are `instance` instructions with
  a `.udp` site.

---

### V6. Behaviour: processes, statements, expressions, tasks and functions, their callbacks

- **Clears:** 13 (the V6 row of §1). **Size:** L. **Depends on:** V4, V5;
  side by side with V7 and V8. **Skill:** `compiler-construction`.
- **Root cause (VERIFIED):** V1's `vpi/code.zig` is an empty stub; Sema
  records a process's first pc by source offset only (`Lower.proc_sites`,
  `stmt.zig` `process`) and a statement's pc nowhere but `Builder.setSite`'s
  per-pc offset; no expression of a statement has a self-determined row of
  its own.
- **The edit:**
  1. Sema, sites only: `stmt.zig` `process` (`.process`, first pc);
     `stmt.zig` `compileStmt` first line after its depth check
     (`try vpi.site(l, .stmt, i, pc(l))`) and, under `l.options.vpi`, a
     `vpi.retain` of each expression operand the statement holds (the
     private `operands` at `stmt.zig:508` lists them); `holds.zig`
     `statement` (`.stmt_done` = the pc of the `override_on`/`override_off`
     it emits); `stmt.zig` `block` (`.block`, the `Program.blocks` row);
     continuous assignments' right-hand sides (`vpi.retain`, with V7's
     `.driver`). (`.sub` and the subroutine's `.frame` are V1's.)
  2. `src/codegen/vpi/code.zig` `emit`, porting `src/vpi/code_module.zig`
     (`module:105`, `eventDecls:43`, `subIndex:366`), `code_stmt.zig`
     (`stmt:28`, `stmtObj:49`), `code_expr.zig` (`expr:30`, `exprObj:51`,
     `select:168`, `eventIndexValue:249`), `Builder.zig` (`subVars:319`,
     `operation:392`, `constant:381`) and `code_tables.zig` (`typeName:118`,
     `ioProps:282`, `funcType:298`, `literal:326`, `unaryOp:339`,
     `binaryOp:359`) with Vir tags in place of Ast kinds: one
     `std.EnumArray(Vir.Inst.Tag, u16)` each for the object type and for
     vpiOpType (no `else =>`). Rows: vpiInitial/vpiAlways (`Class.process`),
     every statement type (`Class.stmt`, `k.done_pc` from `.stmt_done`),
     vpiContAssign, vpiTask/vpiFunction (`Class.sub`) with vpiIODecl rows and
     their variables, vpiNamedBegin/vpiNamedFork, vpiTaskCall/vpiFuncCall
     and the system calls (V4's `callRows` moves here: one walk makes them),
     expressions: an identifier is the declared object (`cx.slot_obj` through
     `vpi.lookup`), a literal a vpiConstant (`Class.constant`,
     vpiConstType), an operation / select / call a row of `Class.expr` over
     its `.expr` site (`Class.none` when the site is absent: the value read
     refuses as old), vpiOperand lists, string prop `vpiDecompile` =
     `vams.render.expr` of the instruction's `src_node`; lists vpiUse for
     each declared object (old `reverse_index.zig uses:74`, `mentions:330`);
     per-scope lists vpiProcess, vpiContAssign, vpiInternalScope additions.
     Vir -> tree: `vir.instructions.items(.data)[i].pl_node.src_node` (or
     `un_node.src_node`), file by the frame's instance
     (`zcu.instances.items(.module)[k].file`), line through `in.pp`.
  3. No runtime file: V3's `callback.zig` already keys cbStmt, cbAssign,
     cbDeassign, cbForce, cbRelease by `Class.stmt` rows, and V2's
     `value.zig` reads `Class.expr`. A missing reader arm found here is a
     V3/V2 bug: fix it there, with its test.
- **Old-side oracle:** the files above; `src/vpi/status.zig:108
  unansweredType` (vpiFrame and the other unanswered types stay refusals,
  texts unchanged); IEEE 1364-2005 §26.6.16-§26.6.41, Annex G.
- **Red first:** (1) an emitter test over a module with one `always`, an
  `if`/`case`/`for`, a function call and a nonblocking assignment: every
  `.stmt` site has exactly one `Class.stmt` row whose payload is that pc,
  and `vpiDecompile` of each expression parses back to the same tree;
  plant "site at `pc + 1`": the pc assertion goes red and
  `ch12_vpi_routines/cb_fields` (cbStmt) prints a shifted line. (2) diff-comp
  on the thirteen.
- **Commands:** loop `zig build check-sema check-codegen test-codegen test-sema --watch ...`;
  `tools/build-slot.sh <wt> test-sema`, `test-codegen`;
  `tools/build-slot.sh <wt> diff-comp -Dcomp-filter='ch11_vpi/force_release|ch12_vpi_routines/assign_cb|ch12_vpi_routines/cb_fields|ch12_vpi_routines/force_cb|pli/behaviour|pli/callback_|pli/event_array|pli/frames|pli/repeat_control|pli/stmt_registration|pli/subroutines|pli/timeformat'`;
  `diff-sim`, `diff-digital-exe` (no line moves).
- **Traps:** `stmt.zig`, `holds.zig` are L15's: site lines only.
  `vpi.retain` lowers extra rows: they must come after the statement's own
  rows are complete (never between an instruction and its operands) and
  never run when `Options.vpi` is false. An automatic task's variables and
  the expressions over them get prop vpiAutomatic = 1 (old `Obj.automatic`):
  value reads refuse.

---

### V8. Analog object model and analog systf registration

- **Clears:** 7 (the V8 row of §1; `ch11/analog_behaviour` needs V6's
  statement walk too). **Size:** L. **Depends on:** V4 (`systf.zig`), V1;
  side by side with V6 and V7. **Skill:** `spice-engine`.
- **Root cause (VERIFIED):** `sema.Sema.analyze` returns `Analysis{ air,
  device, srcs, mixed }`; the per-instance bindings (`Sema.units[k].binds`,
  `src/Sema.zig` `Unit`) are freed with its arena, so nothing says which
  `Air.Device.nodes` row an instance's net is. `vpi/analog.zig` is a stub;
  `src/vpi_host.zig` `analogHost` exits 126.
- **The edit:**
  1. §C5's analog block: `Zcu.vpi`, `Analysis.vpi`, `VpiUnit`.
     `src/Sema/vpi.zig`: `pub fn exportUnits(s: *Sema, gpa: Allocator) Allocator.Error!Sema.Vpi`
     (copies each unit's `binds` out sorted by declaration; a `Bind.array`'s
     slices are duplicated), called at the end of `Sema.analyze` when
     `zcu.vpi`; `Analysis.deinit` frees it. `Compilation`: `comp.zcu.vpi = config.vpi`
     before `semaTop`.
  2. `src/codegen/vpi.zig` `emit` for a `.va` design (`in.analysis != null`):
     module rows from `Zcu.instances` as V1 (no `Program`: `Class.none`,
     time props absent, `search_up = true`, `finest = 0`), then
     `src/codegen/vpi/analog.zig` `emit`, porting
     `src/vpi/model_analog.zig` (`build:42`, `addAnalogCode:274`,
     `vectorSize:384`, `packedWidth:399`) and `model_branches.zig`
     (`addAnalog:41`, `addBranch:241`, `unnamedBranch:267`, `bindRow:312`,
     `nodeOfRow:337`, `terminalNode:363`): per instance, its Vir
     declarations with `VpiUnit` binds: ports, nets (+ a vpiNode row,
     `Class.node`, per `Bind.node`/`vector` element; edges net -> vpiNode,
     vpiDiscipline; list node ->> net), parameters (`Class.constant` from
     `Zcu.instances.items(.params)` through the InternPool; vpiLocalParam,
     vpiConstType), integer/real variables and arrays, named and unnamed
     branches (`Class.branch` with a `Table.Branch`: `hi`, `lo` from
     `Air.Device.branches` / the contribution's pair, `contrib_pot`,
     `contrib_flow` = the `Device.contributions` rows of that pair by
     `access`, `share` = the `Device.shares` row of this instance or
     `none` until V9c; `flow_unknowable`, `flow_neg` by old's rules), the
     two vpiQuantity rows per branch (`Class.quantity`, `k.quantity_flow`),
     disciplines and natures (design-wide sets, from `Zcu.disciplines` /
     `Zcu.natures` in declaration order with the parent/child/user lists of
     old `Cold`), analog systf call rows (`Class.systf`, payload = the
     `Air.Device.systf` row `k`). `finish(.{ .analog = true, ... })`.
     Analog statements and expressions (`analog` blocks, `contrib`) go
     through V6's `code.zig` walk with an analog flag (old `code_stmt.zig
     contrib:249`, `code_module.zig analogBlocks:307`); until V6 lands only
     the call rows are made.
  3. `lib/vpi/systf.zig`: `vpi_register_analog_systf:332`,
     `vpi_get_analog_systf_info:380`, `find(name, .analog)`,
     `intAnalogNames:154`, `registerIntAnalogs:582`; `buildCalls` runs
     compiletf then derivtf registration order as old (`:201`).
     `lib/vpi/analog_value.zig`: the four routines' refusals with no
     solution bound (old `:63-150`: NOSOLUTION and the object-type refusals);
     `lib/vpi/analog.zig`: `Point{ kind: ?Kind = null, t: f64 = 0, dt: f64 = 0, freq: f64 = 0 }`,
     `Kind`, `Analysis`, `setPoint:375`, `time:396`.
  4. `src/vpi_host.zig` `analogHost`, old order (`host.zig:131`): compile
     (`target = .lint`, `vpi = true`; on failure
     "vpi_host: `{s}` did not compile: {t}" with the old error name
     spelled out, exit 1) -> emit -> `session.open` -> banner -> 
     `session.runStartupRoutines()` -> `callback_fire.endOfCompile()` ->
     no analyses: exit 0; analyses or points: V9a's path (until then the
     exit-126 line).
- **Old-side oracle:** the files above; VAMS-2023 §11.6.2, §11.6.5-§11.6.7
  (discipline, nature, node, branch, quantity diagrams), §12.32, §12.33.
- **Red first:** an emitter test over a two-instance divider: every branch's
  `hi`/`lo` are rows of `Air.Device.nodes` or `none`, every vpiNode's net
  list is non-empty, and the node -> net lists partition the nets; plant
  "swap a branch's pos and neg node": `ch11_vpi/analog_objects` goes red.
- **Commands:** loop `zig build check-sema check-codegen check-vpi_rt test-codegen --watch ...`;
  `tools/build-slot.sh <wt> test-sema`, `test-codegen`, `test-vpi_rt`;
  `tools/build-slot.sh <wt> diff-comp -Dcomp-filter='ch11_vpi/analog_|ch11_vpi/empty_analog|ch11_vpi/indexed_analog|ch11_vpi/instance_source_line|ch11_vpi/systf_build|ch11_vpi/systf_domains'`;
  `tools/build-slot.sh <wt> diff-lower` and `diff-codegen -Dcodegen-filter='ch11_vpi'`
  (with `zcu.vpi` false: no line moves).
- **Traps:** `Sema.analyze`'s output must be byte-identical with `zcu.vpi`
  false (`diff-lower`, `diff-air`). The compile's diagnostics (W0650 etc.)
  are **not** printed for a design that compiles (old `analogHost` passes a
  null bag): other owners' 15 text lines on these designs do not reach here.

---

### V9a. The analog host library: `contract.VpiLib`, `std_sim.bench.vpi`, the `.vpi_lib` target

- **Clears:** 0. **Size:** M. **Depends on:** V8. **Skill:** `spice-engine`.
- **Root cause (VERIFIED):** `src/next/Compilation/Config.zig` `Target` has
  no library-with-runner target; `src/codegen/bench.zig` has `writeRunner`
  only; old `src/codegen/exe/vpi.zig:29 writeVpiLib` splices
  `text/vpi_head.zig.txt` + `vpi_tail.zig.txt` (203 lines) into generated
  source. `src/link/exe.zig` `buildExe` already builds a runner as a shared
  library when `File.kind == .so` (its doc: "`.so` one `renderVpiLib`'s
  runner as a library a Clause 12 analog host loads").
- **The edit:**
  1. `lib/contract/vpi_lib.zig`: §C8; `pub const vpi_lib = @import("contract/vpi_lib.zig");`
     in `lib/contract.zig` (and `VpiLib` re-exported).
  2. `lib/std/sim/bench/vpi.zig` (shipped, never spliced): the 16 functions
     of §C8 as `fn ... callconv(.c)` over `bench.D`, `bench.cfg`,
     `bench.sim_state`, `bench.atPoint`, `solve.zig`'s `solve`/`set`,
     `report.zig`/`step.zig`'s `sayPoint`/`stepPost` (the names
     `vpi_tail.zig.txt` calls), and `pub const lib: contract.VpiLib = .{ .open = open, ... }`.
     Port `vpi_head.zig.txt` (host-call forwarding: `viaHost`, `viaHostOut`,
     `host_systf`), `vpi_tail.zig.txt` (`breakpoint`, `node`, `x`, `accept`,
     `ac`, `row(s)`, `shares`), and `exe/vpi.zig:29`'s `open`/`solve` bodies
     with the bench read from `cfg.bench` at comptime
     (`inline for (cfg.bench.params) |p| setCard(...)`, `bias`, `waves`)
     instead of printed. `n_rows`/`n_shares` are 0 when `D` has no
     `vpiContribs`/`vpiShares` (V9c).
  3. `src/codegen/bench/vpi.zig`:
     `pub fn writeVpiLib(w: *std.Io.Writer, title: []const u8, bench: *const Bench, facts: Facts) RenderError!void`:
     `writeRunner`'s root without `main`, plus
     `export const vera_vpi_lib: contract.VpiLib = bench.vpi.lib;`;
     re-exported from `src/codegen/bench.zig`.
  4. `Config.Target.vpi_lib`. `frontend.zig`'s `bench.Spec.parse` (today
     under `c.target == .exe or c.target == .run`) runs for `.vpi_lib` too
     (old `buildAnalogLib` parses the design's `//!` lines: `param`, `bias`,
     `wave`, `temperature`). `backend.analogBackend`: `.vpi_lib => .{ .codegen = .exe }`;
     `backend.codegen`'s `.exe` prong ends
     `if (c.target == .vpi_lib) return vpiLib(comp);` where `vpiLib` is
     `testbench`'s sibling: the same `bench.facts` with
     `validate_contract = true` (old `host.zig:391 buildAnalogLib`), the
     root written by `writeVpiLib`, `link_mod.buildExe` with
     `File.kind = .so`, `work_dir = c.work_dir.?`,
     `out_path = <work>/<libPrefix><stem><dynamicLibSuffix>`; the path lands
     in `comp.outputs.exe`. A mixed design (`an.mixed`) is refused before
     the build (V9b's trap).
  5. `src/vpi_host.zig`: `simTree` (copy `src/next/main.zig`'s: writes the
     embedded `lib/` and Gompute trees under `<work>/vera-src`), work root
     `$VERA_VPI_WORK` else `.zig-cache/vera-vpi`, per application
     `<work root>/<app stem>` (a second library: `<app stem>-library`),
     `zig_exe = $VERA_ZIG` else `zig`; a second `Compilation` with
     `target = .vpi_lib` (after the startup routines: the registrations
     decide the device, V9c); `dynlib.DynLib.open(path)`, one
     `lookup(*const contract.VpiLib, "vera_vpi_lib")`
     (`error.MissingSymbol` as old `bindLib:460`); old's failure lines
     ("vpi_host: `{s}` has no analog library: {t}", "vpi_host: the analog
     library for `{s}` did not compile:\n{s}").
- **Old-side oracle:** `src/codegen/exe/vpi.zig`, `text/vpi_head.zig.txt`,
  `text/vpi_tail.zig.txt`, `src/vpi/host.zig:391 buildAnalogLib`,
  `build/vpi.zig`'s `test-vpi-mem` (`mem_bytes = 32768`).
- **Red first:** `test-vpi-mem-next` (in `build/vpi_next.zig`): the old
  `tests/vpi_mem/memory_array_library.c` against the new library exits 0 (it
  needs the library built and loaded; the `mem_bytes` grep of the old step
  is replaced by the run's exit code: `Facts.mem_bytes` is `bench.facts`'s);
  red before this card (exit 126). Certificate: the library's op point equals
  `vera-next --run`'s for one design: a test in `tests/differential/bench_run.zig`'s
  style loading the library and comparing `x()` after `open(dc); solve(0, 0, true, true)`
  with the transcript's `x[...]` lines of `ch12_vpi_routines/dc_divider.va`.
- **Commands:** loop `zig build check-std_sim check-codegen check-contract --watch ...`;
  `tools/build-slot.sh <wt> test-std_sim`, `test-codegen`, `test-link`,
  `test-vpi-mem-next`; `tools/build-slot.sh <wt> diff-codegen -Dcodegen-filter='dc_divider|ramp_load'`
  (no line moves: the device text is unchanged here).
- **Traps:** `lib/std/sim/bench/*.zig` read `@import("root")` at comptime:
  `bench/vpi.zig` must be referenced only from a root that declares `D` and
  `vera_bench` (never from `std_sim`'s `test` block). The library is the
  same process as the application: it prints through `std.debug.print`
  (stderr) as the runner does. `// ponytail:` the device is built in record
  mode with `sayPoint` printing at `accept` (as `--run`); old built it with
  `display = .emit`. None of the 13 designs these fixtures use calls a
  display task (VERIFIED: `grep -c 'display\|strobe\|\$write'` is 0 for
  each); `--display=emit` is L16 (TD1).

---

### V9c. Device rows for VPI: `vpi_contribs`, per-instance shares, integer analog systfs

- **Clears:** 0. **Size:** M. **Depends on:** V8 (side by side with V9a).
  **Skill:** `spice-engine`.
- **Root cause (VERIFIED):** `grep -rn 'vpi' src/codegen/zig` finds only
  `systf.zig`'s comments: the new device has `systf_calls` (L7) but no
  `vpiContribs`, `vpi_contrib_*`, `vpiShares`, `vpi_share_row` (old
  `src/codegen/device/codegen/dispatch.zig:220 emitVpiContribs`);
  `Air.Device` has no per-instance share of a shared contribution row (old
  `src/ir/Lowered.zig:583 ContribSharer`, `:589 ContribShare`, built by
  `src/analog/module.zig:449`); `src/Sema/syscall.zig` `userCall` types every
  user function `real` (old `src/analog/sysfunc.zig:418` casts a call of a
  name in `int_systfs` to integer).
- **The edit:**
  1. `src/Sema/contrib.zig` `contribute`: when `s.zcu.vpi` and the unit's
     instance is not the row's `Contribution.instance` (or the row is
     already shared), accumulate the same addend into that instance's
     `Device.shares` row (two more `alloc`s, made on first use; the opener's
     own share row is made when a second instance first writes the row, as
     old `unit_accum`). §C5's `Device.Share`.
  2. `src/Sema/syscall.zig` `userCall`: a name in `s.zcu.int_systfs` yields
     `expr.coerce(..., .integer)` of the call (§4.2.1.1 rounding, the
     `fi_cast` of old) and type `.integer`. `Compilation`:
     `comp.zcu.int_systfs = config.int_systfs` (`Config.int_systfs: []const []const u8 = &.{}`),
     set by the host from `vpi_rt.systf.intAnalogNames`.
  3. `src/codegen/zig/`: `codegen.Options.vpi_contribs`; a new
     `src/codegen/zig/vpi.zig` (`pub fn gen(dg: *DeclGen, w: *std.Io.Writer) DeclGen.Error!void`,
     called from `DeclGen`'s table emission when the option is set) writing
     the four `vpi_contrib_*` tables from `Device.contributions`
     (`access`: 0 potential, 1 flow; `hi`/`lo`/`flow` as `U` indices, -1 for
     ground or none) and `vpiContribs`/`vpiShares` as functions that run the
     body once at `x` and return each row's `[resist, react]` reads (the
     `Contribution.resist`/`react` and `Share.resist`/`react` allocs), as
     old `emitVpiValues`. `backend.codegen` passes
     `.vpi_contribs = c.target == .vpi_lib`.
  4. `src/codegen/vpi/analog.zig`: `Table.Branch.share` from `Device.shares`.
- **Old-side oracle:** the three old sites above; VAMS §5.4.1 (a branch's
  flow is its own instance's), §5.6.8.2, §12.32.1.
- **Red first:** a codegen test (`tests/unit/codegen_tests.zig` style, or
  beside `src/codegen/zig/vpi.zig`): two resistor instances across one node
  pair: `vpiShares` at a known `x` returns each instance's own `V/R` and
  their sum equals the row's `vpiContribs` value (the certificate: shares
  partition the row); plant "omit the reactive half": a capacitor instance's
  share reads 0 and the sum check goes red.
- **Commands:** loop `zig build check-sema check-codegen test-codegen --watch ...`;
  `tools/build-slot.sh <wt> test-sema`, `test-codegen`, `test-air`;
  `tools/build-slot.sh <wt> diff-lower`, `diff-codegen` (both: no line
  moves, `zcu.vpi` false and `vpi_contribs` false are the defaults), then
  `tools/gate.sh <wt>` once: this card edits rw-codegen's and rw-lower's files.
- **Traps:** `src/Sema/contrib.zig`, `syscall.zig`, `src/codegen/zig/DeclGen.zig`
  are L12/L13/L18 territory: the new paths are behind `zcu.vpi` /
  `vpi_contribs`, and `Air.Verify` must pass with shares present (run it in
  the new test). Device text without the option is byte-identical
  (`diff-codegen` compares 1.7 M evaluations).

---

### V9b. The analog run: the walk, values, time, analog callbacks

- **Clears:** 15 (the V9b row of §1). **Size:** L. **Depends on:** V9a, V9c,
  V3 (callback registry). **Skill:** `spice-engine`.
- **Root cause (VERIFIED):** the V0a/V8 stubs: `lib/vpi/Binding.zig`,
  `analog_walk.zig` hold no walk; `analog_value.zig` only refuses.
- **The edit:** ports over `contract.VpiLib` (a `*const` table, one pointer)
  and `Table.Branch`/`Class.node`:
  - `lib/vpi/Binding.zig`: `attach(b: *Binding, l: *const contract.VpiLib, own: ?*const Table) error{...}!void`
    (`:150`: row shapes read once through `l.row`, the systf table sized by
    `l.n_systf()`), `detach:223`; fields as old (`lib`, the last `x`, the
    rows' and shares' values, the AC phasors).
  - `lib/vpi/analog_walk.zig`: `run:192` (op, tran with backups and
    `tran_steps_max`, ac sweep `sweep:303`), `attempt:321`, `accept:337`,
    `refreshRows:362`; forced points (`callback_fire.nextForced:475`),
    rejected points (`convergenceRejected:436`, `analog.rejectStep:341`,
    `failConverge:355`), breakpoints (`l.breakpoint`). `runMixed` is not
    ported: see the trap.
  - `lib/vpi/analog.zig`: the rest of `src/vpi/analog.zig` (`enter:314`,
    `leave:327`, `bound:303`, `analysis:388`, `acceptedTime:404`,
    `sameTime:417`, `Error`, `tran_steps_max`).
  - `lib/vpi/analog_value.zig`: `vpi_get_analog_value:63` (`unknownAt:153`,
    `quantityValue:177`: a potential is `x[hi] - x[lo]`, a flow the row's or
    the share's value, negated under `flow_neg`), the string formats
    (`analogString:230`, `printfE:250`, `printfG:287`: replace by
    `contract.str_real.zCReal`, which `tests/printf_reference.zig` holds to
    glibc), `vpi_get_analog_time/delta/freq`.
  - `lib/vpi/callback_fire.zig`: `fireAnalog:421`, `fireTimed:456`,
    `nextForced:475`, `convergenceRejected:436`; `callback.zig`'s analog
    reasons were registered by V3 (acbInitialStep ... acbAcceptedPoint).
  - `run.zig` `vera_vpi_control`: the analog arms (vpiReject, vpiFinish in
    an analog run) as old.
  - `src/vpi_host.zig` `analogHost`: `Binding.attach`, then
    `startOfSimulation`, each analysis `binding.run(a)` ("vpi_host: the
    {t} analysis of `{s}` failed: {t}", exit 1), `endOfSimulation`.
- **Old-side oracle:** the files above; VAMS §12.7-§12.10, §12.18, §12.31.3,
  §12.36, §5.10.3.3; ngspice is not an oracle here (the old walk is).
- **Red first:** (1) certificate per accepted point in a `lib/vpi` test over
  a hand-written `VpiLib` (a linear RC solved in closed form, no `zig`
  child): `vpi_get_analog_value` of each node equals the library's `x`, a
  resistor branch's flow equals `(x[hi]-x[lo])/R` within `1e-12`; (2) plant
  "accept a rejected tran point": `ch12_vpi_routines/convergence_test_rejection`
  and `sim_control_reject_step` go red; (3) the walk visits the same
  accepted times as old for `ramp_load.va` (`accepted_point_sequence`).
- **Commands:** loop `zig build check-vpi_rt test-vpi_rt --watch ...`;
  `tools/build-slot.sh <wt> test-vpi_rt`; `tools/build-slot.sh <wt> diff-comp -Dcomp-filter='ch12_vpi_routines/ac_freq|ch12_vpi_routines/accepted_point|ch12_vpi_routines/analog_|ch12_vpi_routines/convergence|ch12_vpi_routines/fail_converge|ch12_vpi_routines/forced_solution|ch12_vpi_routines/reactive_branch|ch12_vpi_routines/reject_analog|ch12_vpi_routines/reject_stale|ch12_vpi_routines/remove_cb|ch12_vpi_routines/repeated_analyses|ch12_vpi_routines/sim_control_reject|ch12_vpi_routines/time_delta|pli/analog_attributes'`
  (a heavy call: each fixture builds a device library).
- **Traps:** a mixed-signal design: `// ponytail: every mixed design is
  refused ("vpi_host: `{s}` is a mixed-signal design, and only a transient
  analysis runs a mixed-signal design here; VerA's VPI host does not run
  that yet" is old's text for the non-transient case); old ran the
  transient-only case through Binding.runMixed, which no fixture of the 114
  uses. Port it when one does.` (Q5). A 1-ulp difference between Gompute and
  the old `gm` kernels in a printed digit is a `comp.rulings` matter (the
  f128 tiebreak), not a fix here.

---

### V9d. Analog calltf, derivtf and the external host

- **Clears:** 12 (the V9d row of §1). **Size:** M. **Depends on:** V9b.
  **Skill:** `spice-engine`.
- **Root cause (VERIFIED):** `lib/vpi/analog_call.zig` is a stub;
  `Binding.call`/`output` do not exist, so `VpiLib.systf(ctx, call, out)` is
  handed nulls and the device's `Instance.systf` is `bench.no_vpi_app`
  (every user call answers 0).
- **The edit:**
  - `lib/vpi/analog_call.zig`: port whole (`deviceCall:82`, `deviceOut:91`
    as the `HostCall`/`HostOut` the library forwards to; `putArg:112`,
    `argValue:126`, `putResult:138`, `derivative:164` with handles of kind
    `.deriv`, `putDerivative:201`, `outputOf:232`, `argPosition:252`).
    The call object of device call `k` is the `Class.systf` row whose
    payload is `k` (an index built once at `Binding.attach`; old matched
    `systf_name`/`systf_tok`).
  - `lib/vpi/Binding.zig`: `call:259`, `output:323` (the active call, the
    per-(call, instance) user data key `systf.UserKey`), `attach` hands
    `l.systf(b, analog_call.deviceCall, analog_call.deviceOut)`.
  - `lib/vpi/systf.zig`: `declarePartials:500`, `partialsOf:241`, the
    analog half of `buildCalls:201` (derivtf per call site).
  - `lib/vpi/value.zig`/`value_put.zig`: the `table.analog` arms old has for
    a call's arguments and result (`value.zig activeCall:237`,
    `value_put.zig` -> `analog_call.putArg/putResult/putDerivative`).
  - `src/vpi_host.zig`: old `External` (`host.zig:39-91`: a library with
    `n_u`, `n_rows`, `n_shares`, `x`, `systf` replaced by the no-solution
    stubs; `run(points, bindings, instances)`), `readPoints:346`,
    `*! library <file.va>` (a second `Compilation` with `vpi = true` and its
    own `Table`, a second `Binding` attached with `own` = that table),
    `*! instances <n>`.
  - `CHANGELOG.md` (Unreleased, ESPice migration): `session.open(gpa, table)`,
    `analog.Lib = contract.VpiLib` (one `vera_vpi_lib` symbol).
- **Old-side oracle:** the files above; VAMS §12.22, §12.32.2 (partials),
  ESPice #83/#84 (the external shape).
- **Red first:** a `lib/vpi` test over the hand-written `VpiLib` of V9b
  with one systf call: a calltf that `vpi_put_value`s `2 * arg` and a derivtf
  declaring `d(result)/d(arg1)`: `Binding.call` returns `2 * arg` and
  `partials[0] == 2`; plant "partials left untouched": red (and
  `ch12_vpi_routines/derivtf_partials` diverges in Newton's iterates).
- **Commands:** loop as V9b; `tools/build-slot.sh <wt> diff-comp -Dcomp-filter='ch11_vpi/systf_analog|ch12_vpi_routines/calltf_sites|ch12_vpi_routines/derivtf|ch12_vpi_routines/external_host|ch12_vpi_routines/function_partials|ch12_vpi_routines/functype|ch12_vpi_routines/get_real_in_calltf|ch12_vpi_routines/registration_roundtrip|ch12_vpi_routines/reject_underivative|ch12_vpi_routines/sampler_plugin|ch12_vpi_routines/task_output_jacobian|ch12_vpi_routines/two_libraries'`.
- **Traps:** `function_partials` runs `square_law.va`, whose `--run` op
  point differs today (`comp.xfail`: `rw-codegen (run): old x[q] = 1.000000e0,
  new 0.000000e0`): if it still differs here with the application's calltf
  in place, the line is rw-codegen's, not this card's (report it, do not
  chase it). The two names ESPice's port depends on (`Binding.call`,
  `analog.setPoint`) keep their old signatures.

---

### V10. The switch-over gate

- **Clears:** 0 (the gate that `comp.xfail` holds no `backend vpi` or
  `rw-vpi` line, and the old tests pass on the new library). **Size:** S.
  **Depends on:** V9d, V6, V7. **Skill:** `test-plan`.
- **The edit:** `build/vpi_next.zig`: `test-vpi-negative-next`,
  `test-vpi-escaped-next`, `test-vpi-mem-next` join `test`; the acceptance
  application `tests/conformance/tests/verilog-ams/ch11_vpi/vpi_app.c` on
  `vpi_design.va` against the new library with the old expectation
  (`build/vpi.zig` `add`: stdout `vpi: scopes=5 ports=11 nets=6 regs=2 params=8 checks=702\n`
  and each `// evidence:` line's PASS/XFAIL) as `test-vpi-app-next`;
  `build/rewrite_comp.zig` `conformance-next`: `VERA_VPI_LIB`/`VERA_VPI_INCLUDE`
  = the new library and `lib/vpi/include` (drop
  `/nonexistent/vera-next-has-no-vpi.a`). The renames (`vpi_rt` -> `vpi`,
  `vera-vpi-next` -> `vera-vpi`, header install source, `build/unit.zig`'s
  `vpi_include`, deleting `src/vpi` and `build/vpi.zig`) are switch-over
  steps C1-C8, not this card.
- **Red first:** point `test-vpi-app-next`'s include dir at an empty
  directory: the step fails to compile the application (the gate is wired).
- **Commands:** `tools/build-slot.sh <wt> test-vpi-app-next`, `test-vpi-negative-next`,
  `test-vpi-escaped-next`, `test-vpi-mem-next`; in `nix develop .#external`:
  `conformance-next` (the lead's run; `tools/vera.xfail` only with the lead).
- **Traps:** `vpi_app.c` and `tests/vpi_negative/negative.c` exercise every
  export with bad arguments: a `NOTBUILT` stub left anywhere fails here by
  name. `grep -rn NOTBUILT lib/vpi` must print nothing before this card is done.

## 3. File-conflict order

Serial chain (each edits files the next builds on):
**V0a -> V0b**; **V0a -> V1 -> V2 -> V3 -> V4**; **V8 -> {V9a, V9c} -> V9b -> V9d -> V10**.

| Shared file | Cards, in order | Why they serialize |
|---|---|---|
| `build/common.zig`, `build.zig`, `build/rewrite_comp.zig` | V0a, V0b, V10 | rows, `Graph.vpi_host`, options, the conformance env |
| `build/rewrite.zig` | V5 (`diff-render`), V2 (`diff-vpi-value`) | one `b.step` block each: any order, rebase the later |
| `lib/vpi/callback.zig`, `callback_fire.zig` | V1, V3, V9b | phase reasons, then every reason, then the analog firing |
| `lib/vpi/value.zig`, `value_put.zig` | V2, V3, V9d | no-delay, then delays/force/events, then analog call arguments |
| `lib/vpi/systf.zig` | V4, V8, V9d | digital, analog registration, partials |
| `lib/vpi/run.zig` | V3, V9b | digital control, then the analog arms of `vera_vpi_control` |
| `src/vpi_host.zig` | V0a, V1, V4, V8, V9a, V9b, V9d | the digital spine first; from V8 on only `analogHost` |
| `src/codegen/vpi.zig` | V1, V4, V8 | the declarations, `callRows`, the `.va` entry |
| `src/Sema/digital.zig`, `src/Sema/digital/vpi.zig` | V1, then V4 (`UserSystfs` use), V7 (`attrs`) | V1 writes every type; later cards add one function or one call |
| `src/Sema/digital/{sysfn,task}.zig` | V4 | alone |
| `src/Sema/digital/sub.zig` | V1 | site lines (`.frame`, `.sub`) |
| `src/Sema/digital/{stmt,holds}.zig` | V6 | site lines |
| `src/Sema/digital/{gates,specify,tchk,nets,ports}.zig` | V7 | site lines |
| `src/Sema/digital/decl.zig` | V1, V7 (`attrs` calls) | site lines |
| `lib/std/sim/{State,Interp,holds,tchk,readmem,resolve}.zig` | V3, V7 (`tchk.putLimits`, `resolve.putUdp`) | V3 writes the seam; V7 adds two functions |
| `lib/std/sim/{Program,eval}.zig`, `Interp.zig` | V4 (after V3) | the `Systf` rows |
| `src/next/Compilation/{Config,backend,frontend}.zig` | V1 (`vpi`), V4 (`user_systfs`), V8 (`zcu.vpi`), V9a (`.vpi_lib`), V9c (`int_systfs`, `vpi_contribs`) | one field or one prong each |
| `src/Sema.zig`, `src/Zcu.zig`, `src/Sema/vpi.zig` | V8, V9c | the export, then shares |
| `src/Sema/contrib.zig`, `syscall.zig`, `src/codegen/zig/*`, `src/Air/Device.zig` | V9c | alone (and other lanes' files: L12, L13, L18) |

Can run in parallel (disjoint files):
- **V0b with V5**, and V5 with anything.
- **V6, V7 and V8** after V4: `code.zig` + `{stmt,holds}.zig`;
  `structure.zig` + `delays.zig` + `{gates,specify,tchk,nets,ports}.zig`;
  `analog.zig` + `src/Sema{.zig,/vpi.zig}` + `systf.zig`'s analog half.
  (V8's `ch11/analog_behaviour` and V7's `b_G_vpi_user`/`structure` wait
  for V6's walk; nothing else crosses.)
- **V9a and V9c** after V8: the library and its build path against the
  device rows (`lib/std/sim/bench/vpi.zig` compiles with `n_rows = 0` until
  V9c lands).

Other lanes' files touched here, with what must not move: `lib/std/sim/*`
and `src/Sema/digital/*` (L15: every `.v` list, `diff-sim`,
`diff-digital-exe`, `diff-digital-device`), `src/Sema/contrib.zig`,
`syscall.zig`, `src/codegen/zig/*` (L12/L13/L18: `diff-lower`,
`diff-codegen`), `lib/kernels/file_table.zig` (the old pipeline: `diff-sim`).
Every VPI path there sits behind `Options.vpi`, `State.vpi != null`,
`zcu.vpi` or `Options.vpi_contribs`, all false by default.

## 4. Open questions (each with the decision recommended)

1. **Q1. The Zig spelling of the header: `b.addTranslateC` (research/vpi.md)
   or copies of the old `abi.zig` + `vpi_user.zig`?**
   Decision: copies (V0a). `addTranslateC` exists in the pinned Zig
   (`std/Build.zig:953`), but nothing in the repo uses it, a translated
   module spells every type differently (`s_vpi_value`, `[*c]`), so every
   ported line would be rewritten, and the existing test already holds the
   constants to the header. At the switch-over the old pair is deleted and
   one pair remains: no net lines.
2. **Q2. Where the library's Zig lives: `lib/vpi/` (embedded into `vera` by
   `simSources`) or `src/`?**
   Decision: `lib/vpi/`, excluded from `simSources`. It is what a host links
   and what ESPice imports as a module (the Layout rule for `lib/`), and no
   `zig` child ever compiles it, so embedding it would only cost bytes and a
   file write per `--check`.
3. **Q3. A sized function's width needs the application's sizetf during
   Sema: a callback in `Options` (`UserSystfs.width`) or a value computed
   before the compile?**
   Decision: the callback. IEEE 1364-2005 §26.1.1 calls sizetf at most once
   and old never calls it for a registration the design does not use
   (`src/vpi/systf.zig:464 width` is lazy); a precomputed table would call
   every registered sizetf, and an application that prints from sizetf would
   differ. It is the one place the "requests, not callbacks" rule yields:
   the answer is needed to type the expression being lowered.
4. **Q4. HDL writes to mcd bits 1 and 2 under VPI (old: stderr and the log
   file, through `print.share`'s hook table).**
   Decision: dropped for now, marked `ponytail:` in `print.zig` (V0a). The
   new engine has no file hook; one `ZfTable` shared by the State and the
   library gives §27.25's shared descriptors (the one fixture that needs
   them, `pli/mcd`, opens files) with a 6-line `reserve` instead of a seam.
   **Open until G0** (lead, 2026-12-03): the old side writes these bits; until a
   fixture or G0 decides, the drop is the `ponytail:` in `lib/vpi/print.zig`.
   Also open: the names of files the HDL's `$fopen` opened are not kept, so
   `vpi_mcd_name` of one, and `vpi_mcd_open` of its path, differ from old
   (`pli/mcd`, V3's fixture: V3 records them or the line stays).
5. **Q5. Mixed-signal designs under the VPI host.** Old runs the
   transient-only case (`Binding.runMixed`, `host.zig:240 mixedHost`) and
   refuses the rest by name; none of the 114 fixtures is mixed.
   Decision: V9b refuses every mixed design with old's line; porting
   `runMixed` over `std_sim.mixed` is a card of its own if a fixture or
   ESPice asks (research/vpi.md Q5's decision was the same refusal).
   **Open until G0** (lead, 2026-12-03): the refusal is a named error
   (`vpi_host: ... is a mixed-signal design ...`, exit 1), never a silent
   wrong answer, while the old side runs the transient case.
6. **Q6. `display = .emit` for the analog library** (old builds it so;
   the new driver has no emit mode until L16).
   Decision: record mode + `sayPoint` at `accept`, as `--run`. None of the
   13 designs of V9b/V9d calls a display task (VERIFIED), so no line
   depends on it; revisit with L16.
7. **Q7. `vpi_get_vlog_info`'s strings.** As old: product "VerA", version
   from `build.zig.zon` through a `build_options` module on the library
   (V0a wires it as `common.cliExe` does).
8. **Q8. Splitting research's V9a/V9b into four cards (V9a, V9c, V9b, V9d).**
   Decision: yes. `vpi_contribs` needs a Sema table the new pipeline does
   not have (`Device.shares`), which is its own reviewable change in
   rw-codegen's files; the walk and the calltf path are two ports of about
   1,300 and 900 old lines with disjoint fixtures (15 and 12).

## 5. Departures from research/vpi.md, each checked against the code

| research/vpi.md | Here | Why (what the code shows) |
|---|---|---|
| `vpi_c = b.addTranslateC` | copies `lib/vpi/abi.zig`, `user.zig` | Q1 |
| `Table.rows` `Row{ vtype, flags(u16), owner, name, size, payload }`, names as borrowed `InternPool.String`s, parents borrowed from `Zcu.instances`, a name hash map built at install | `Row{ vtype, class, scope, name: Str, size, payload }` with no flags, the Table owns `strings` and a sorted name index | `lib/` cannot import `src/InternPool.zig`; a `class` byte is what makes the readers generic; `scope` (lexical) gives vpiFullName and vpiModule with one column; owning the bytes makes the Table self-contained (vpiReset, ESPice's `session.open(gpa, table)`) |
| Sema side tables `systf_sites`, `site_args`, `stmt_sites`, `vpi_refs`, `attrs` (five shapes), a new `Sema/digital/attrs.zig` | one `VpiSite` table + the frames and names Sema already has (`Lowered.vpi`) | `Lower.frames`, `Lower.names`, `instance_frame`, `block_frames` already hold every binding (`src/Sema/digital.zig`); one sorted (frame, inst, kind) table is one writer function and one lookup |
| `Inst.Tag.systf_task`, `Expr.Tag.systf_call` | `Task.Kind.user`, `Expr.Tag.systf` | `.task` already dispatches on `Task.Kind` (`Interp.zig` `task`); only `eval.evalRow` gains a prong; `native.zig` and `Device.zig` end in `else` |
| `Pending.vpi` rows for time callbacks | time callbacks stay in the library (`callback_fire.nextDue`), as old | old `run.zig:434 timeSteps` merges `scheduler.peekTime()` with its own due list; the new scheduler is the same one (`sync_at`/`synced` present) |
| the statement guard as a bit test per instruction | `Interp.runFrom` instantiated by a `comptime hooked` | old `exec.zig:324` does exactly this; zero cost for `--run` by construction, not by measurement |
| `State.Vpi` without a timing-check hook | `tchk` member | old `r.checks.hook` (`lib/sim/digital/tchk.zig:620`) |
| `lib/vpi/print.zig` over its own channels | over `kernels.file_table.ZfTable` | Q4 |
| `VpiLib{ ..., systf, systf_outs, n_systf }` plus name/tok lookups | no `systf_name`/`systf_tok` | the emitter writes the call index `k` into the call row |
| V9a one card with `vpi_contribs` "with rw-codegen" | V9a + V9c; `Air.Device.shares` | `grep vpi src/codegen/zig`: nothing; `Air.Device` has no share rows; `src/Sema/syscall.zig` has no `int_systfs` |
| prerequisites T18, T20, T11, T22 | landed (L2, L7; `codegen.xfail` is 0) | TODO §3.0a; the one remaining number on a VPI design is `square_law.va` (§1) |
| `tests/vpi_next/roundtrip_all.c` over every corpus design | `test-vpi-escaped-next` + `Table.verify` at every `session.open` + the emitter tests | the certificate runs on every fixture for free; a corpus-wide C application is a heavy step for the same class |
| "<= 500 code lines per file" | no cap | AGENTS.md: the 500-line rule does not apply here |
