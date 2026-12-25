# Memory safety (Dec 24)

* **Tables that grow during a run** (`include/vams/base/grow_only.h`): a VPI application binds expressions from a calltf, in the
  middle of another expression. `Design::exprs, extra, consts, realConsts` and `Kernel::lvals` are `GrowOnly`: from `keepOld()` on
  (`Sim::vpiEndOfCompile`) growing copies the entries and keeps the old buffer, so a reference stays readable. Without an
  application they are ordinary vectors: no cost.
* **force and assign** (`src/dig/force.cpp`): a slot of `overrides` is used again when its override ends. A watch or an event
  carries the serial number of the override it is for. `objOverrides` has an entry only for an object that is held now:
  `objOverrides.empty()` turns the fast paths on again after the last release. No two forces hold the same bit of a net: a new
  one cuts the older ones (`cutOverrides`), as a release does.
* **Watchers**: a list is cleaned of ended watches when it is full, also if its object never changes; never while a `notify` walks it.
* **Recursion** (`include/vams/base/stack_limit.h`): functions, constant functions and the RTLIL writer stop when seven eighths of
  the stack are used, or at the old number of calls. The message has no depth in it: that depends on the build.
* **Standard input** is a file like the others in `FileTable`. A test names its input with `//@ stdin: file`.
