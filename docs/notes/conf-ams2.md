# conf-ams2: second conformance pass, Verilog-AMS

Results: docs/conformance/vams-audit.md. For README.md:

* **SPICE primitives** (`stdlib/spice_primitives.vams`): the laws are in the comment above each module. Conventions: `type`
  is 1 or -1 (the card's NPN/PNP, NMOS/PMOS, ... sets it); `tnom`, `temp` in Celsius; 0 is "infinite" where SPICE says so;
  `LEVEL` other than 1 is refused. If anything in a design gives a capacitor or an inductor `ic`, a transient starts from
  all of them, 0 where not given (SPICE's UIC): `spice.cpp` takes the `$uic` modules.
* `//! acsol (x[,y]) f= re= im= [tol=]`: a check of the small-signal solution (ours, not VerA's).
* `tests/lrm/` program kinds: `run` is `ok` without the compiled routes; route `static` links an archive as a host would.
* A static library of a mixed design needs `libvamsdig.a` too when linked.
* `solveDense` returns whether equations contradict; the runners end with an error then. A flow-only net has an infinite
  tolerance (`DeviceUnknown::abstol`): it has no equation.
* Type string, digital half: a variable (`VarType::String`) holds the number of a string in `Kernel::stringTable`, 0 the
  empty one; an expression of that type has `EF_StrId`; the binder makes calls of `$string of/concat/repeat/compare`.
  Across the halves `MixedLinks::Link::text`: AnalogCells::text/setText (compiled cells: pointer bits and a length cell).
* `$mx$word(count, cells..., index...[, low])` in the split analog program: a word of a discrete array or bits of it.
* VA0639 (group `contribution-net`): a contribution to a net that has its discipline from resolution only. `--strict-lrm`
  makes the warnings about source that the standard forbids errors: `kLrmRuleGroups` (`contribution-net`, `portability`).
  The connect pass notes the nets it writes a declaration for in `Compilation::resolvedNets`; the flattener looks there.
* VPI of analog modules: `hier::FlatInstance::nets` gives each instance its own nets; with an application loaded every
  module variable is kept in memory (`HVar::output`) and, in a mixed design, sent to the digital half. Handles:
  the comment at the top of `src/vpi/analog_host.cpp`. New constants (ours, the LRM gives no numbers): `vpiSource`,
  `vpiEquationTarget`, `vpiDomain` with `vpiContinuous` and `vpiDiscrete`.
* Callbacks with `acb...` reasons are registered from cbEndOfCompile on, not in a startup routine.
* `Flattener::joinTops`: top-level modules that name each other become one flat module, of the last one that names the rest.
* A vector of `wreal` is a net of 64 bits per element in the digital program and an array of cells in the analog one
  (`DeclInfo::wrealRange`, src/mixed/splitter.h).
* `python3 tests/lrm/inputs/grammar_forms.py <vamsc>`: the grammar table; a new syntax rule gets its forms there.
