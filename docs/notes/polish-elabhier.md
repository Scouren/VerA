# The files of src/hier, src/mixed and src/lower (for README.md)

`flattener.h`, `splitter.h` and `lowering.h` each list which file defines which members. Pointers of README.md that move:

| in README.md | now |
|---|---|
| directives the flattener passes on: `src/hier/flatten.cpp` | no such marker there (nor before): `driveUnconnectedPorts` in `flatten.cpp` is an example |
| a new declaration or name in an instance: `src/hier/flatten.cpp` | `declarations.cpp` (what is declared), `rewrite.cpp` (what a name becomes) |
| a construct one half must get: `src/mixed/split.cpp` | `analog_program.cpp`, `digital_program.cpp` |
| the rules `VA14xx`: `src/mixed/split.cpp` | `src/mixed/rules.cpp`; which half assigns and reads what: `modules.cpp` |
| new tokens with real text: `src/mixed/mixed_impl.h` (`Rewriter`) | `src/mixed/rewriter.h` |
| `isolateBranches`, `$mfactor`, `$analog_node_alias`, `$simprobe` | `branches.cpp`, `system_values.cpp`, `node_alias.cpp`, `system_values.cpp` |
| testbench values at elaboration, parameters that decide the structure | `testbench_params.cpp`, `shape_params.cpp` |
| Annex E netlists: `src/hier/spice.cpp` | also `spice_netlist.cpp` (cards), `spice_subckt.cpp` (subcircuits) |

Token ranges of a syntax node are asked for in one place, `src/hier/token_extent.h`: the tree has no parentheses, so the
tokens between a node's first and last are not always the expression.
