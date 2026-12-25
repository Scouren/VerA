# Memory safety (Dec 24)

* **Tables that grow during a run** (`include/vams/base/grow_only.h`): a VPI application binds expressions from a calltf, in the
  middle of another expression. `Design::exprs, extra, consts, realConsts` and `Kernel::lvals` are `GrowOnly`: from `keepOld()` on
  (`Sim::vpiEndOfCompile`) growing copies the entries and keeps the old buffer, so a reference stays readable. Without an
  application they are ordinary vectors: no cost.
* **force and assign** (`src/dig/force.cpp`): a slot of `overrides` is used again when its override ends. A watch or an event
  carries the serial number of the override it is for. `objOverrides` has an entry only for an object that is held now:
  `objOverrides.empty()` turns the run-time fast paths on again after the last release. (A design whose source has a `force`,
  `release`, `assign` or `deassign` statement still gets no static schedule at all: `possible()`, src/dig/plan.cpp.) No two forces hold the same bit of a net: a new
  one cuts the older ones (`cutOverrides`), as a release does.
* **Watchers**: a list is cleaned of ended watches when it is full, also if its object never changes; never while a `notify` walks it.
* **Recursion** (`include/vams/base/stack_limit.h`): functions, constant functions and the RTLIL writer stop when seven eighths of
  the stack are used, or at the old number of calls. The message has no depth in it: that depends on the build.
* **Standard input** is a file like the others in `FileTable`. A test names its input with `//@ stdin: file`.

## What keeps it that way

* **Dev build**: `-D_GLIBCXX_ASSERTIONS` (an index past the end, `back()` of nothing). It costs 5 % of the instructions in the
  compiler and 4 % in compiled digital programs, at most 26 % (`analog/run`, the reference interpreter); Release has none of it.
* **`./check.sh --sanitize-quick`**: about two minutes after the build. The suites that reach the kernel, the preprocessor and the VPI,
  the pool with 1,000,000 jobs, `tools/hostile.py`, one random design of each kind, 40 damaged sources; other seeds with every commit.
* **`tools/hostile.py`**: sources made to break the compiler, each with its message or its output, a limit of memory and of time.
  A new limit gets a line there. The ordinary gate runs it too, with compiled programs.
* **`tools/mutate.py`**: damaged copies of the sources of tests/. A seed is a source, a damage and a use, always the same.
* **Arena**: under AddressSanitizer what has not been given out, and 8 bytes behind what has, may not be touched.

Limits: 2^24 tokens out of macros (VA0115), fields of 2^20 characters, 1,000,000 turns of a generate loop, memory (exit status 2).
A line of more than 240 columns is shown 200 columns wide around the label.
