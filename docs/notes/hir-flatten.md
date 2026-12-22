# hir-flatten: one analysis per module and shape, instances by index mapping

## Before
Every instance was flattened by copying the tokens of its module, renamed; the copy was parsed and analysed. Dev build,
-j1, ms per stage (load about 5):

| | hier | sema | lower | opt | total |
|---|---|---|---|---|---|
| ladder, 10,000 cells | 250 | 65 | 52 | 57 | 434 |
| generate loop, 10,000 | 457 | 92 | 115 | 101 | 770 |
| SPICE netlist, 10,000 cells | 1,137 | 145 | 174 | 101 | 1,567 |
| tree, 11,111 modules | 351 | 83 | 93 | 89 | 622 |

## Design (item 1; not built yet)
A **template** is not a new form of a module. It is the first instance of a class of instances: that instance is copied
as tokens and analysed as before, inside the flat module. Every other instance of the class is a **clone**: the flattener
writes only where it stands, and after sema the rows of the template (`HModule`'s tables) are copied for it with their
indices moved. So the rules of the flattener and of sema exist once, sema does not know about instances, and the flat
`HModule` is equal to the one the token path gives, row for row; only the syntax nodes differ (a clone's rows name the
template's nodes, which are the same source text).

    elaborate -> classes -> flat tokens of templates + clone marks -> parse, sema -> instantiate -> flat HModule

* **Layout.** The flattener walks the hierarchy four times (parameters, nets, declarations, behaviour), and a subtree's
  output is one interval of tokens per walk. The rows sema makes from an interval are an interval of every table. A clone
  is therefore at most four intervals per table and one difference per interval.
* **Indices.** An operand that points into the template's intervals moves by the difference. One that points outside is a
  net the ports connect: looked up in the clone's port map (an array). Anything else outside refuses the class.
* **Names** are the only strings: prefix of the clone + rest of the template's name, interned once per declaration.

## What depends on an instance
| | |
|---|---|
| final parameter values | not in the class. A parameter whose value expression is not the template's own (an override in another place) is a *hole*: written as tokens for this clone, in its place. The values of the others are evaluated again from HIR (`evalConst`) |
| parameters that size vectors, bound analog genvar loops, or are read by a check of sema | sema records every parameter whose *value* it reads outside parameter declarations. A clone whose value differs there is no clone: the class is split by parameter values and the flattening repeated |
| generate branches and loops | in the class: the block scopes of the elaborated instance (definition, genvar value) |
| defparams, named and ordered overrides | in the class: where each value comes from, relative to the instance. A value from above the instance other than its own overrides refuses the class |
| paramsets, SPICE models | the paramset scopes of an instance belong to it: same chain, same sources |
| port connections | in the class: which ports share a net, are open, are ground, are bits; discipline of each net |
| disciplines resolved from neighbours | in the class: the resolved discipline of every net |
| aliases (`$analog_node_alias`), `I(<p>)` in an instance, out-of-context declarations, hierarchical names, `%m`, `$simprobe`, `$simparam$str`, `unconnected_drive` | token path (per module, or the whole design where the construct reaches across instances) |
| branches shared by instances (`isolateBranches`) | the accesses of a clone to nets of its ports are derived from the template's; an instance that needs a net of its own is copied as tokens |
| `$mfactor`, geometry | in the class when constant; else token path |
| connect modules | inserted in the source before flattening: ordinary instances here |
| source locations | the template's nodes: the same text. A diagnostic (error or warning) in a flattened hierarchy with clones makes the compiler start over on the token path, whose text is the reference |
| VPI | token path: its object model reads the flat tokens |

`AmirDevice` numbers `ddt$k` by syntax node and token order: it needs the intervals of `HModule`'s expressions as well.

## Migration
1. The token path stays, whole. The template path is taken when nothing above refuses it, per instance.
2. `VAMSC_TEMPLATES=off|on|check`: `check` runs both in one process and compares every column of every table; a difference
   is an internal error. The suites and the conformance run are done with it.
3. Digital modules keep their elaborator (`src/elab`); this uses its result and adds nothing to it.
