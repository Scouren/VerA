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
* `src/elab/elaborate.cpp`: `Param::source`, `valueNode`, `valueScope` were documented
  but never set; set now. A discipline given after the port declaration (`inout a;
  electrical a;`) is now kept on the port's `Decl`.
* `include/vams/defs/diagnostics.def`: VA1300-VA1304; `docs/diag/VA130*.md`.
* Tests changed because behaviour changed: `tests/consteval/elaboration_errors.vams`
  (split; `elaboration_ranges.vams` new), `tests/sema/parsed_not_analyzed.vams`,
  `unittests/test_frontend.cpp` (`elaboration_applies_overrides_per_instance` checks the
  flat parameters).

## Known gaps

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
* `$mfactor` overrides (`.$mfactor(3)`) need the parser to accept a system parameter
  name in an override; the scaling itself (flow contributions times m) is in place.
* Port expressions, part-selects and concatenations as connections, vector ports bound
  to vectors of another range: `VA1300`.
