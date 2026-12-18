# analog-hier: module hierarchy for analog and mixed designs, Annex E (SPICE)

Branch `analog-hier` owns `src/hier/`, `include/vams/hier/`, diagnostics VA1300-VA1399
and this note.

## Design: flattening at the token level

A design with a hierarchy (module instances, generate constructs, genvars, defparams)
is turned, right after parsing, into **one flat module per top-level instance**
(`hier::flatten`, `src/hier/flatten.cpp`). Everything after parsing (items, sema, HIR,
AMIR, the interpreter, the `//!` runner, the LLVM back end, OSDI) sees ordinary modules
and needed no change.

    parse -> elab::Elaborator (src/elab: instance tree, parameter values, generate,
             instance arrays, port bindings)
          -> Flattener: a new TokenStream, one module per top
          -> parse again -> items -> sema -> ... (unchanged)

Why at the token level, and not by merging AMIR modules or HIR: the HIR is one module
analysed once, with no generate constructs and no hierarchical names; generate blocks
contain analog blocks that read genvars, and a child's parameters may depend on the
top's. Copying tokens with renaming lets sema check the flat module with all its rules,
keeps a child parameter that depends on a top parameter dependent (a `psweep` of the
top still moves it), and costs one more parse.

* **Names.** Every declaration of an instance is renamed by its path relative to the top:
  `u1.r`, `g[2].u.x`; the top's names are unchanged (the testbench names them). A name
  that itself is an escaped identifier with a period keeps its escape (`u.\x.y `), so it
  cannot meet the net `y` of an instance `u.x`.
* **Locations.** Each output token keeps the source location of the token it comes from,
  so diagnostics point into the original source. A token whose meaning changed (a renamed
  name, a genvar become a number, `%m` become a path) is a `hier::TokenPatch`, applied
  to `TokenValues` after `resolveTokens` (`Compilation::tokenPatches`; one call in
  `runPipeline`).
* **Ports.** A child's port net *is* the net its parent connects (`Alias`): references to
  it are written as the parent's net (or `net[k]` for a bit of a vector). The class of
  nets joined this way takes the most specific discipline (one that binds natures beats a
  natureless or domainless one), and incompatible disciplines on a connection are
  `VA1301` (LRM 3.11, 7.4.3). Connections must be nets or bits of nets (`VA1302`).
* **Parameters.** Each parameter keeps its declaration (type, `from`/`exclude` range) and
  gets the expression of its final value, copied from the scope that wrote it (default,
  ordered or named override, defparam). Sema then checks the range at the override
  (`VA0403` points at `#(.r(0))`). `$param_given`, `$port_connected`, `$mfactor`,
  `$simparam$str("module"/"instance")` and `%m` of a child are replaced by their values.
* **Generate.** Loops, conditionals and case are replaced by the blocks the elaborator
  selected; a genvar is its value.
* **Order.** Per flat module: parameters, nets, other declarations, then the behaviour
  (analog blocks and processes) of all instances in pre-order.
* **`vamsc --run`.** A value the testbench gives a top parameter (`//! param`,
  `--param`) is that parameter's value at elaboration too, so a generate construct that
  depends on it follows (its default is replaced in the token stream before elaboration).
* `--dump=flat` prints the flat design as source text. `--dump=ast` shows the source as
  written; `--dump=elab` shows the hierarchy (no flattening then).

## Paramsets (LRM 6.4) — `src/hier/paramset.cpp`

The parser reads `paramset NAME TARGET; ... endparamset` into a `Paramset` node (its
`.name = value;` statements gathered in one `ParamAssigns` child). `HierElab`, a subclass
of the language-neutral elaborator, takes an instance of a name that is no module through
`Elaborator::externalInstance`: every paramset of that name is a candidate; one is
rejected when an overridden parameter is not one of its `parameter`s, when a value
(overridden or not, localparams included) is outside its range, or when a port
connected by name is not a port of the module it leads to; of the rest the one with the
fewest parameters left at their defaults wins, a tie is an error. Its parameters are
evaluated in a Module-kind scope of their own (flattened as `inst$ps0.name`), its
`.name = value` statements become the overrides of the module (or of the next paramset
of a chain), its variables become output variables that hide the module's, and its
other statements become an analog block of the flat module. A defparam of `inst.p`
reaches the paramset's parameter p; defparams inside the hierarchy a paramset
instantiates, and of the module's parameters behind it, are errors.

System parameters (Table 9-29): `.$mfactor(m)` and the geometry parameters on an
instance or in a paramset; relative to the parent (positions add, angles add modulo 360,
flips and multiplicities multiply), checked (`$mfactor > 0`, `0 <= $angle < 360`, flips
±1, constant values), and substituted where a child reads them. Flow contributions of an
instance are multiplied by its `$mfactor`; multiplying one by `$mfactor` explicitly is an
error (double scaling, LRM 6.3.6).

## SPICE (Annex E) — `src/hier/spice.cpp`, `stdlib/spice_primitives.vams`

* **Primitives.** Table E.1 as modules in `stdlib/spice_primitives.vams` (found in the
  include directories, else next to the binary in `../stdlib`). The modules a design
  needs are spliced in front of its tokens. An exact Verilog-AMS module of the same name
  wins (E.3.3). A primitive's ports take the discipline of their net (E.3.2.2), or the
  `port_discipline` attribute of the instance or of one connection (E.3.2.1; a string
  naming a continuous discipline); `V`/`I` in a primitive become the potential and flow
  access functions of that discipline.
* **`//! spice` lines** of the root file are a netlist: `.SUBCKT` (ports, `PARAMS:`) with
  R C L V I E G cards (primitive instances), F H (current-controlled, inside a subcircuit
  only, E.3.1), D Q M J (instances of model cards), X (subcircuit instances, `M=` is
  `$mfactor`); `.MODEL` cards become paramsets of the Table E.1 primitive their type names
  (or of a `.HDL` / design module of that name), one parameter per module parameter, the
  card's values as defaults; `.INCLUDE`, `.LIB file entry` and `.HDL` are read relative to
  the source. SPICE numbers take SPICE scale factors (`MEG`, `M` = milli). An unsupported
  model type, a MOS card of the interface-only `mosfet`, and a missing `.lib` entry are
  errors; a design module that shadows a card or subcircuit is a warning (VA1304).
* **Names** (E.2.1): an instance of a name no module or paramset defines exactly takes the
  SPICE definition of that name in any case (the instance's token gets the definition's
  symbol before elaboration). Everything SPICE is lower case.

## Branches shared by instances

Lowering keys an unnamed branch by its two nets, so two instances' branches between the
same nets are one branch of the flat module. Where an instance contributes a *potential*
to a pair other instances also use, every other instance reaches the pair through a net
of its own tied to it by a 0 V source (`Flattener::isolateBranches`), so the source does
not take over their flow contributions. Flows add as in parallel branches, and a flow
probe of a shared pair reads their sum (VerA's reading). A run without `solve` holds such a
net at 0 like any net the testbench does not name. Whose branch an access is: `inst.branch(a, b)`
names it; an access on nets named hierarchically is the writer's own new branch when the
writer contributes to it (LRM 5.6.8.1), else the branch of the instance the nets belong to.

## Also handled while flattening

* A genvar that indexes an analog `for` loop becomes an integer of the flat module; a
  genvar read outside a loop that it indexes is an error (LRM 6.6).
* `$simparam$str("path")` is the path of the (generate) scope of the call.
* A flow probe in an instance with `$mfactor` m reads 1/m of the flow (LRM 6.3.6).
* Paramset tie-break: fewest parameters left at default, then fewest module ports left
  unconnected.
* ANSI port declarations with a discipline (`inout electrical p`) in the header.
* A variable may drive a digital input port.

## Rules implemented with the hierarchy

LRM 6.6 (a generate block only as a loop or conditional body, no nested generate
regions, no `parameter` in a generate block, generate block names unique per scope);
6.6.3 (an unnamed generate block is not reachable by a path); 6.7.1 (no hierarchical
reference to a variable or function, none in a parameter's default, upward references by
instance name only); 3.4.5 (the body parameters of a module with a parameter port list
are local); 3.6.2.4 (a net without a discipline of its own cannot be used in analog
behaviour, `VA0313`); 5.6.8.1 (a potential contribution a module makes between nets of
another instance must not close a loop of potential sources; a branch must not become a
switch branch across instances); 3.11/7.4.3 (port disciplines).

## Hooks in files owned by other tracks

* `src/driver/compilation.cpp`: `hier::flatten` after parse; `hier::applyTokenPatches`
  after `resolveTokens`.
* `include/vams/driver/compilation.h`: `Compilation::tokenPatches`.
* `include/vams/driver/options.h`: `--dump=flat`.
* `src/elab/elaborate.cpp`, `include/vams/elab/elaborator.h`: `Param::source`,
  `valueNode`, `valueScope` were documented but never set; set now. A discipline given
  after the port declaration (`inout a; electrical a;`) is kept on the port's `Decl`. A
  virtual `Elaborator::externalInstance` is asked before an unknown module is reported. A
  module a paramset names is not a top-level module. A named override of a system
  parameter (`.$mfactor(2)`) is not reported as an unknown parameter.
* `include/vams/defs/ast_nodes.def` (`Paramset`), `src/parser/parser.cpp`,
  `parser_impl.h`, `parser_inst.cpp`: `parseParamset`; `.$name(value)` in an override list.
* `src/sim/testbench.cpp`: `//! spice` is read by the compiler; the runner skips it.
* `src/elab/elaborate.cpp`: a discipline name as a port-declaration qualifier
  (`inout electrical p`) sets `Decl::discipline` instead of being "not supported".
* `include/vams/defs/diagnostics.def`: VA1300-VA1304; `docs/diag/VA130*.md`.
* Tests changed because behaviour changed: `tests/consteval/elaboration_errors.vams`
  (split; `elaboration_ranges.vams` new), `tests/sema/parsed_not_analyzed.vams`,
  `unittests/test_frontend.cpp` (`elaboration_applies_overrides_per_instance` checks the
  flat parameters).

## Known gaps

* `ch06_hierarchy/generate_loop_4097_instances.va` runs in 0.3 s but `--emit=exe` of
  its flat module (4097 parameters) takes about 3 minutes in the back end, past the
  conformance runner's timeout on a loaded machine.
* Named branches of several instances between the same two nets are one branch too
  (`defparam_precedence_over_instance_override.va`): needs branches keyed by declaration.

* **Branches per instance.** Lowering keys an unnamed branch by its two nets
  (`lower_amir.cpp`, the flows table), and named branches between the same two nets
  share it too. So two instances' branches across the same nets are one branch in the
  flat module: parallel potential sources add, and a potential source of one instance
  and a flow contribution of another on the same nets make a switch branch
  (`ch03_data_types/natureless_domainless_port_compatibility.va`,
  `ch05_analog_behavior/hierarchical_contribution_creates_a_new_branch.va`). Fix in
  lowering: key branches by declaration; then flattening gives every instance's
  unnamed branches named branches of their own (the access rewrite is in
  `Flattener::accessCall`).
* `$mfactor` divides flow probes and scales noise power (LRM 6.3.6): not done.
* The parser does not read `inst.branch(<p>)`, `'{...}` array values (vpwl, ipwl), vector
  discipline nets (`electrical [0:3] b`), or `cell`/`small`/`large` as names (keywords).
* `` `default_nettype none `` is found by reading the files' text (the preprocessor skips
  the directive); paramset output variables read by `$simprobe` and `.module_output` reads
  in paramset statements are not done; SPICE `.PARAM`, PWL sources and device cards
  outside a subcircuit are not read.
* Port expressions, part-selects and concatenations as connections, vector ports bound
  to vectors of another range: `VA1300`.
