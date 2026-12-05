# List: features (what full conformance and the product surfaces still need)

Planner: transition. Read at 89406dba. Starts after `transition.md` Wave 3 (paths below are the
TARGET paths: `transition.md` §1.4; `file:line` is a raise site at 89406dba before the renames).
`fixes.md` holds what exists and is wrong or limited; `perf.md` what is slow. Nothing is repeated.

**What a feature is here.** A legal construct or a product capability the new compiler refuses.
Sources mined: `tools/vera.xfail` (3 lines), `tests/suite.xfail` (the same 3),
`tools/diag_gaps.xfail` (DG7's 30 "misuse" fixtures: the suite demands a refusal of legal
source), the 99 `unsup` rows of `codes.zon`, 28 E0512 "not lowered yet" sites, the Zig backend's
`dg.fail` sites, about 150 refusal messages of `src/Sema/digital/` (exit 126 today), the 6
`notBuilt` sites, `lib/vpi/status.zig`'s unanswered tables, switch.md P11, drivers.md O1, vpi.md
Q4-Q6, the rulings (which hide no further missing feature: `transition.md` §2). Conformance at
the last run: 2 FAIL (both suite manifests, FX29) and these 3 xfails.

**The rule every item follows** (`transition.md` §3.4): the refusal is an `unsup` row raised
where the construct would be lowered; the item deletes that raise site, moves the
`tests/refused/` fixture into the suite as a positive with a hand-derived check, and removes the
list line (an unexpected pass forces it). Red first = that fixture, failing with the code.
Sizes: S under a day, M one to three days, L more. `Z7a` = the one-type-system card.

## A. Regressions against the old compiler, and the three xfails (do first)

| ID | What, evidence | Where the code goes (file: function; pattern to follow) | Oracle (red first) | Size, deps |
|---|---|---|---|---|
| FE1 | `.v --emit-osdi` is not built; the old driver builds it (99bb2847; drivers.md O1 `.v` half) | `src/Compilation.zig` `digitalDevice` (the refusal at `backend.zig:470`): write the device with `codegen.digital.writeDevice`, then take `link`'s OSDI route as `codegen(.zig)` does for a `.va`; `lib/std/osdi/descriptor.zig` reads a `std_sim.Device` through the same contract declarations | `build/devices.zig:211-219`'s `--emit-osdi` rows stop skipping `.v` for the driver (`v_seconds.v`: builds, W1155); `tools/external_analog.py` loads it in ngspice | M |
| FE2 | E0329: an indexed part-select, or a select with non-constant bounds, of a digital vector read from analog (`verilog-ams/ch07_mixed_signal/indexed_part_select_read_in_analog.va`; vera.xfail:9) | `src/Sema/regsel.zig` `read` (:132, :138): the variable base becomes a shift and mask on the vector's carrier, as the constant part-select arm of the same function reads it; widths from `Type` | the fixture; delete its line in `tools/vera.xfail` and `tests/suite.xfail` | M, Z7a |
| FE3 | E0437: a digital `string` read by the analog block (`digital_string_read_in_analog.va`; vera.xfail:7) | `src/Sema/discrete.zig` `declare` (:354): a string A2D crossing as a held string slot (`Sema/string.zig`'s slots; `Sema/held.zig` for the sample at the crossing) | the fixture; both list lines go | M |
| FE4 | E0823: a `$simprobe` name known only at run time (`simprobe_name_from_string_variable.va`; vera.xfail:8, comp.xfail:5; the old driver said E0817) | `src/Sema/simprobe.zig` `noValue` (:194): lower to a choice among the elaborated design's (instance, parameter) names by `str$cmp`, the shape of `Sema/alias.zig`'s `AliasChoice`; no match takes the fallback argument | the fixture re-kinded in the suite (FX29's F2a), then both list lines go | M |
| FE5 | A mixed-signal design under the VPI host is refused; the old host runs the transient case (vpi.md Q5; `backend.zig:129`, `vpi_host.zig:207-211`) | `src/vpi_host.zig` (the analysis loop): drive `lib/std/sim/mixed/coordinator.zig` as `lib/std/sim/bench/mixed.zig` does; `lib/vpi/analog*.zig` answers through it | a `.c` application of `verilog-ams/ch11_vpi` on a mixed design with its `.expected.txt` (first: the one the old host passed, found with `old-final`) | L |
| FE6 | The mixed testbench's two refused shapes: a digital half the lowering refuses (`backend.zig:78`), a mixed design with no digital half (:131) | `src/Compilation.zig` `testbench`, `semaAnalog`; `lib/std/sim/bench/mixed.zig` (run with an empty program) | a fixture per shape under `tests/refused/run/` first (AA12), then positive | S-M |

## B. Legal source the suite's fixtures still demand be refused (DG7 "make positive")

Each needs its fixtures re-kinded in the suite (a submodule commit and a pin move: the lead).

| ID | What, evidence | Where | Oracle | Size, deps |
|---|---|---|---|---|
| FE7 | E0528: a changed timer control whose input has a side effect (5 fixtures `ch05_analog_behavior/timer_changed_effectful_*_rejected.va`) | `src/Sema/control.zig` `eventWait` (:572; its ceilings :598, :636), `src/Sema/timer.zig`: evaluate the control once per timepoint into a held slot (`Sema/held_writes.zig`) instead of replaying the call | the 5 fixtures as positives; `tests/host/timer_host.zig` gains the effect-count case | M |
| FE8 | E0893: analog `$clog2` and arithmetic whose intermediate needs more than the carrier (3 fixtures `ch09_system_tasks/reject_clog2_wide_*`) | `src/Sema/sign.zig` `clog2Check` (:120, :125) and the carrier rule (:158, :192): a multi-word carrier through `lib/std/kernels/wide.zig`, as `Sema/eval_1364.zig` folds wide integers | the 3 fixtures positive, values by hand | M, Z7a |
| FE9a | E0929: no connect module at a UDP terminal (`connect.zig:309`; queue card UDPCM, VAMS §7.8.5.1) | `src/Sema/connect.zig` `udpTerminals` → judged as `gateTerminals` judges (roles from the primitive's port declarations, output first) → `zcu.inserts` rows → `src/Sema/digital/domain.zig` `primitiveTerminals` → `src/Sema/digital/nets.zig` `compileDrivers` `.udp` sets `gate_lane` as `.gate` does (bfb7806f) | the UDPBR inverter (a2d 0/1 → y 1/0), value by hand | M |
| FE9b | E0929 at a vector bit, a part-select, a switch array (`connect.zig:267`; `prim_connect_vector_terminal_rejected.va`); primitive arrays and array-element terminals (`digital/domain.zig:353-357, 429-454`); primitives inside a generate block (`connect.zig:210`) | the same four files; one insert row per bit | the fixture positive; one value test per shape, over every switch primitive (WRONG2's test extended) | M |
| FE10 | E0829: system functions §9.2's tables mark supported in a digital context and the engine does not run: `$temperature $vt $simparam $simparam$str $mfactor $xposition $yposition $angle $hflip $vflip $arandom $rdist_* $min $max $abs $table_model` (`vams_digital_temperature_refused.v`) | `src/Sema/digital/sysfn.zig` `sysOf` (:345, the `vams_digital_unrun` table) → a `std_sim` call per family in `lib/std/sim/calls.zig`, over `lib/std/kernels/{rng,table,math}.zig`, as `$random` and `$dist_*` are lowered there; the environment values from the mixed coordinator's analog side | one `.expected.txt` fixture per family; the refusing fixture positive | M (rng S, math S, environment M, table M) |
| FE11 | E0515: a `ddt`/`idt` abstol that moves during the analysis (2 fixtures `ch04_expressions/{ddt,idt}_abstol_dynamic_rejected.va`; the LRM says "sampled") | `src/Sema/op.zig` `abstolArg` (:178): sample into the operator's instance state at each accepted point; `src/codegen/zig/ops.zig` reads the field | the 2 fixtures positive | S-M |
| FE36 | E0146: protected envelopes beyond `des-cbc`, md5/sha1 digests, base64/uuencode/raw (2 fixtures `verilog/28_protected_envelopes/protect_{decryption,encryption}_envelope_rejected.v`) | `lib/std/vams/Preprocessor/protect.zig` (:269-349): one row per cipher in its method table; `aes128-cbc` and `aes256-cbc` first (§28.3's required set) | the suite's known-key vectors (`known_keys.json`), checked against OpenSSL as its README says | M |

## C. Analog constructs "not lowered yet" (E0512 and the Zig backend's refusals)

First card of this group is FX16b (`fixes.md`): each site gets its own `unsup` code and a
`tests/refused/` row. Then:

| ID | What, evidence | Where | Oracle | Size, deps |
|---|---|---|---|---|
| FE12 | Port access: `<u.p>` of an instance's port (`access.zig:764, 768` `portOf`), in an instance below the root (:884 `portFlow`); a select of a select (:692); a select in a hierarchical branch (:352); E0997, a hierarchical port flow read before the instance's own contributions or driven through a potential branch (:810, :828 `primitivePortFlow`); a primitive's port flow with a reactive contribution (:833) | `src/Sema/access.zig`, the functions named; the sum over the instance's contributions is built after `decl.run` has visited every instance (an existence table of port sums, not an order of visits) | new fixtures per shape under `ch05_analog_behavior` (§5.4.3), each a hand-derived flow | L (two cards: port access; flow order) |
| FE13 | Hierarchical names of other shapes (`hier.zig:61` `resolveAs`); the §6.7 upward search is FX24 | `src/Sema/hier.zig` `resolveAs` | fixtures from p7-harvest's hierarchical rows | M |
| FE14 | A reactive term of another shape (`reactive.zig:214` `term`); a read of a reactive flow source (verify first: `docs/examples/ddt-idt/cap.out` no longer shows it on dfcb6422) | `src/Sema/reactive.zig` `term` | the doc transcript; a fixture per shape | S |
| FE15 | Sized integers in analog: a concatenation of sized integers (`string.zig:702`; p7-harvest `{b,b}`), an integer literal past 64 bits (`expr.zig:152`), slices `regsel` does not read (:192), a whole array as a value (:302), arrays past the dimension cap (`array.zig:60`), a run-time replication count (`string.zig:637`), numeric `%s` sizing (E0819, `format.zig:117`) | `src/Type.zig` gains the declared-width integer (`InternPool.Key.int_type` exists); `src/Sema/{expr,string,array,format}.zig` at the sites named; values through `lib/std/kernels/wide.zig` | a fixture per construct with a bit-exact `%b`/`%h` check | L (one card per construct), Z7a |
| FE16 | Event expressions of other shapes (`control.zig:831` `eventExpr`) | `src/Sema/control.zig` `eventExpr` | list the shapes first (grep the suite for the code after FX16b) | S-M |
| FE17 | `$limit` with a user-defined function, with no or an unknown algorithm, under `if`/function/loop, with an incomplete `fetlimds`/`pnjlimds` ladder (W0853, `limit.zig:46-56, 87, 107-108`); seeds not applied (W0854, :267-292) | `src/Sema/limit.zig` `site`; `src/codegen/zig/limit.zig`; `lib/std/kernels/limit.zig` (a user function is a call through the contract's `limit` slot) | `tests/host` limit hosts; `docs/examples/limit/*.out`; `test-probe`'s clamp ladders stay branchless | M |
| FE18a | Strings in a device: a string-typed slot or array slot (`Function.zig:807, 1185` `genArraySlot`), `%c` of a string and the conversions `strings.zig:490, 523` refuses, `%l` (`say.zig:217`), a §9.5 file task with no spelling (`calls.zig:88`, `files.zig:203`) | `src/codegen/zig/{Function,strings,say,files}.zig` at the sites named, over `lib/std/kernels/{str,fmt,file}.zig` | `tests/host/say_host.zig` rows; `test-format` modules | M |
| FE18b | A derived parameter default that reads state, or calls a user or system function (`Function.zig:665, 709, 714` `treeInst`) | `src/codegen/zig/Function.zig` `treeInst`; `DeclGen.genDerive` orders it with `localDeriveOrder` (d1510e92) | `tests/host/block_param_derive_host.zig` gains a function-valued default | M |
| FE18c | `ddx` along a non-constant unknown (`calls.zig:285, 287`); an `ac_stim` name that is not a literal (:226); `$port_connected` past port 64 (:168); a `setup` that reads the solution (`setup.zig:200`); any `SysFn` tag `calls.gen` does not spell (:369: make the switch exhaustive and the compiler lists them) | `src/codegen/zig/calls.zig` `gen` | a `tests/refused/emit-zig/` row each, then positive | S each |
| FE18d | A `noise_table` whose knots are computed during the solve (E0519, `noise.zig:1005` `foldTable`) | `src/codegen/zig/noise.zig` `foldTable`: a run-time table through `lib/std/kernels/table.zig` | `tests/host/noise_psd_host.zig` gains the case | M |
| FE20 | Operator capacities: a filter cascade past 256 sections (E0540, `Sema/filter.zig:224`), a root's imaginary part that is not constant (:374); absdelay history past 16,384 samples (W1051); `` `default_transition`` as a full constant expression (`Preprocessor/handlers.zig:45`); `laplace_*` as internal unknowns (`contract/validate.zig:259`) | `src/Air/filter.zig`, `src/Sema/filter.zig` `plan`; `lib/std/kernels/ops.zig` | value tests against the closed form | S each, low |

## D. Mixed-signal

| ID | What, evidence | Where | Oracle | Size |
|---|---|---|---|---|
| FE21 | `--discipline-resolution=detail` (Annex F.2.2) is not built (`cli/args.zig:577-580, 689`) | `src/Sema/discipline.zig`, `src/Sema/net.zig` (the resolution pass takes a mode) | Annex F's own examples as fixtures | M |
| FE22 | No §8.4.6 rollback: the coordinator synchronizes conservatively (`mixed/coordinator.zig:48, 190, 214, 296, 304`); the testbench fires an event on its fixed grid (W0750, `backend.zig:574`) | `lib/std/sim/mixed/coordinator.zig`; `lib/std/sim/bench/{step,solve}.zig` (a step ends at the event's own time) | `ch08_scheduling` fixtures with hand-derived crossing times; W0750 disappears from the transcripts | L |
| FE23 | Capacities across the boundary: a digital array read by analog with more than one dimension, past 4,096 elements, or in an explicit D2A body (E0437, `regsel.zig:80` `declareArray`); more than 64 explicit D2A events (`backend.zig:602`, `sim/bench/mixed.zig:226`) | `src/Sema/regsel.zig` `declareArray`; `lib/std/sim/bench/mixed.zig` (a bitset sized from the count, not a `u64`) | `array_past_2_20_elements`-style scale fixtures | M |

## E. IEEE 1364 constructs the digital lowering refuses

First: FX16c gives each of the roughly 150 `l.refuse` messages a code, so the table below
becomes `diag_gaps.py report`'s "refused" column. Until then the sites are the list.

| ID | Family (sites in `src/Sema/digital/`) | Where | Oracle | Size |
|---|---|---|---|---|
| FE24 | VAMS strings in a digital context: a string variable (`vars.zig:90`), string parameters (:142, :444), a string function (`sub.zig:339`) | `vars.zig` `variable`, `sub.zig`; values in `lib/std/sim/State.zig` as `std_kernels.str` handles | `.expected.txt` fixtures | M |
| FE25 | Parameter arrays (`vars.zig:123, 432`), an array formal (`sub.zig:325`), mixed real and integer parameter values (`vars.zig:181, 185`) | `vars.zig`, `sub.zig` | the same | M |
| FE26 | Hierarchical task and function names (`sub.zig:374, 388`), `disable` of a hierarchical name (`stmt.zig:230`), a scope read as a value or unnamed (`hier.zig:44-124`), multidimensional instance arrays (:102), `$dumpvars` of an instance array (`vcd.zig:348-394`) | `hier.zig`, `sub.zig`, `stmt.zig`, `vcd.zig` | ivtest rows of g0-early's "hierarchical name" shape | M |
| FE27 | Ports and nets: a real output port (`ports.zig:273`), a net delay that does not fold (:361), a net array with an assignment (:379), a continuous assignment to a hierarchical net or an expression (`nets.zig:343-377`), an instance array of a module with port expressions (`ports.zig:91`) | `ports.zig`, `nets.zig` | `.expected.txt` fixtures | M |
| FE28 | Statements and expressions: a whole unpacked array read (`expr.zig:171, 314`), lvalue forms (`place.zig:91, 118`), an event control on a whole array (:288), `assign`/`deassign` of an array, expression or net (`holds.zig:37-105`), other intra-assignment timing controls (`stmt.zig:316`), constants past 64 bits and selects or calls that do not fold (`digital.zig:785-790`), a generate step or case operand that does not fold (`decl.zig:514`; p7-harvest) | the files named | ivtest rows of g0-early D1/D2 by shape | L (by file) |
| FE29 | Timing: a negative `$nochange` end offset (E1149, `tchk.zig:127`), event selects past 64 bits and real or array events (:348-386), path delays of other than 1, 2, 3, 6, 12 values (`specify.zig:62`); SDF constructs read and not applied (W1105, `lib/std/sim/sdf.zig:45`): PORT, DEVICE, NETDELAY, COND, PATHPULSEPERCENT, SKEW, NOCHANGE, TIMINGENV; INTERCONNECT on the load side (:295) | `src/Sema/digital/{tchk,specify,sdf}.zig`; `lib/std/sim/{tchk,sdf}.zig` | `verilog/15_timing_checks`, `16_sdf` fixtures; iverilog on the same SDF | M each |
| FE30 | Runtime: delays wider than 64 bits (`Interp.zig:146`); a forced select (`resolve.zig:429`); switch groups with charge decay, wired logic and net delay (:410); per-bit vector path delays (:548); `%v` and `%m` in a scan (`scan.zig:37`) | `lib/std/sim/{Interp,resolve,scan}.zig` | `verilog/07_gate_switch`, `09`, `14`, `17` fixtures | M each |
| FE31 | Configurations without a library map bind one level and `liblist` binds nothing (`Sema.zig:732`); per-library include paths (`frontend.zig:265`); the VPI object model's unanswered rows is FE32 | `src/Sema/library.zig`; `src/Compilation.zig` `preprocess` | `verilog/13_configuration` positives | M |

## F. Product surfaces

| ID | What, evidence | Where | Oracle | Size |
|---|---|---|---|---|
| FE19a | OSDI reports correlated noise rows as independent sources (W1098; queue card OSDICORR; VD-102): model a probed noise branch as a flow unknown, as OpenVAF does (`psp103.snap`: noise "igig" (flow(NOII), gnd)) | `src/codegen/zig/noise.zig` (the generator table), `lib/std/osdi/tables.zig` | the suite's `noise1-flow-probe` fixture (103f3b4) through an OSDI host; ngspice noise analysis against the correlated closed form | L |
| FE19b | OSDI carries no operating-point variables, no late-event query, no display records, no accept callback (`osdi_dyn.zig:66-77`); the remaining 0.4 slots are null (`abi.zig:198`) | `lib/std/osdi/{descriptor,eval,abi}.zig` | `tools/external_analog.py`: ngspice `show` prints the opvars; `tests/osdi` decks | M |
| FE32 | VPI: 17 object types, 20 properties and 8 callback reasons unanswered (`lib/vpi/status.zig:107-185`, `callback.zig:442-451`); `vpi_put_delays` pulse limits (`delays.zig:202, 502`); a put to an automatic event reference or a sequential UDP (`value_put.zig:151, 415`); bit-level objects and multi-index (`traverse.zig:276, 304`); source locations and `vpiDecompile` (`property.zig:366-379`); analog-side arrays and §3.12.1 port branches (`codegen/vpi/analog.zig:659-664, 750`) | `lib/vpi/{status,property,traverse,callback,delays,value_put}.zig`; the tables in `src/codegen/vpi/structure.zig` | IEEE 1364 clause 26's object diagrams, one `.c` application per diagram; `tests/vpi_negative` `known[]` rows leave as they pass | L (one card per diagram) |
| FE33 | `--emit-verilog` refuses vector nets (`behavioural.zig:132`), an indirect branch (`drive.zig:82`), an `I()` probe or `ddt`/`idt` outside a contribution (:85), run-time arrays (`sample.zig:372`), a call with no static value (:406, :428), more than 20 variables (`drive.zig:114`) | `src/codegen/verilog/{drive,sample,ports}.zig` | `test-external` (verilator and iverilog read the text); `tests/beh_verilog` | M each |
| FE34 | `--emit-rtlil`'s subset: 70 E12xx refusals. By use: functions and tasks inlined (E1206-07, E1228), constant-bound loops (E1263), `casex`/`casez` (E1262), memories (E1217), generate (E1204), instance arrays (E1269-70), block locals (E1255), indexed part-selects (E1237-50), initial values (E1251-54) | `src/codegen/rtlil/{proc,expr,Module,emit}.zig`; the refusal order stays in `src/Sema/digital/sites*` until vbackends T8 | `rtlil-equiv` (Yosys) on a `tests/rtlil/lifted/` design per code | L (one card per family) |
| FE35 | SPICE (Annex E, implementation-defined): `.MODEL` of a Table E.1 semiconductor type has no behaviour (E0953; the five primitives are interface-only in `spice_primitives.vams` by E.2); nested `.subckt`, other cards inside one, `K`, POLY/VALUE/TABLE/LAPLACE sources (E0928); unknown model types (E0952) (10 DG7 fixtures) | `lib/std/vams/spice/{card,emit,model}.zig`; behaviours as modules of `lib/std/vams/spice_primitives.vams` | ngspice on the same deck (`tools/external_analog.py`) | L; needs a user decision on which models VerA ships |
| FE37 | Driver: more than one `.va` input (`main.zig:160-177`); the LSP gives a `.v` document no diagnostics (`lsp.zig:14-15`); an analog compile elaborates only the first root (`frontend.zig:226`) | `src/main.zig`, `src/lsp.zig`, `src/Compilation.zig` `semaTop` | `tests/argv.zig` rows; the LSP session tests of `test-cli` | S-M |
| FE38 | The testbench solver: backward Euler at a fixed step, no LTE control or step rejection (`sim/bench/solve.zig:100`), no gmin or source stepping (:86) | `lib/std/sim/bench/{solve,step}.zig` | hand-derived RC and LC responses at a tolerance the method's order gives | L, low (ESPice is the simulator) |

## Not features (boundaries; each stays a coded refusal)

SystemVerilog and VHDL sources (E1104); 2-state `.v` executables (decided: the engine is
4-state); `$vera_reject_step` under OSDI 0.4 (E1099: the ABI has no slot); VPI save and restart
(`cbStartOfSave`…, `vpi_put_data`); license-managed envelopes (`protect.zig:400`);
`--std=VAMS-2.3`; W0251-W0253 (specify blocks, gates and configs read by an analog-only compile).
