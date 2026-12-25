# Designs with many copies of a module (branch hierarchy, December 25)

The specification is `swarm/specs/hierarchy.md`. Done: H1 (quadratic steps), H2 (the state table), H6 (digital literals). The unit of the front end is still the
flat module (H3), and a body with control flow or memory is still compiled once per instance (H4).

## Rules that keep it linear
* **Dominators** are a tree (`ir::Dominators`, ir_core.h), of the graph or, with `reverse`, of its exits; the one implementation for all bodies of AMIR. "On every path" is
  `Dominators(body, true).dominates(k, 0)`. A block that nothing leads to is dominated by itself alone.
* **`VarSet`** (lower/assigned.h) is a window over another set. An analog block writes to the variables it mentions, which in a flat design are neighbours: an
  `if` copies the window. Never a loop over `h.vars` per statement or loop.
* **The flattener's tables by top-level module** (`ByTop`, `ofFlat`): a flat module takes its rows, it does not look through the design. `mine(scope)` is two array reads.
* **The connection of an array of instances** is listed once per array (`connectedBits`).
* **The node table** (`cfgNodeTable`) makes one pass over the instructions for all flows, one for all delays; branches are found in maps (`flowOf`, `probeOf`).
* **`AmirModule::ddts`** says of a ddt() what a runner and OSDI ask (tolerance, whether it is an unknown for the host). Nothing behind lowering reads HIR expressions.
* **A digital literal** is read once per syntax node (`Elaborator::literal`); every use has a row of its own, as `fixWidth` changes rows in place, but one constant, and one more per
  width it is extended to. The constant of a parameter stays its own: an SDF file changes it. So "more digits than its size" is said once, not per instance.

`vamsc-bench --check` holds four shapes of design ("scale.*") to it: four times the parts, at most five times the instructions and allocations. No baseline: the two counts are compared
with each other. `vamsc-bench --source scale-SHAPE:N` prints one.

## README
* The table of recommendations: `ir/dataflow.h` is gone, its last client was the bit matrix of dominators.
