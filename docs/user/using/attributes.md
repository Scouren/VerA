# Attributes

An **attribute** is a `(* name = value *)` annotation on a declaration, a
statement or an operator (LRM §2.9). The LRM defines a few and leaves the
rest to the tool: a tool reads the attributes it knows and ignores the
others. So a model that uses an attribute of one simulator still compiles in
any other, which simply does not get what the attribute asks for.

An attribute value must be a constant expression (LRM §2.9; VA0401
otherwise), and an attribute written with no value is 1. VerA reads these:

| Attribute | On | What it does |
|---|---|---|
| `desc`, `units` | a parameter, a variable, a net | a description and a unit for the user of the model ([below](#desc-and-units)) |
| `op`, `multiplicity` | a parameter, a variable | their values are checked (LRM §2.9.2); nothing else reads them |
| `type = "instance"` | a parameter | the parameter differs between instances ([below](#type--instance)) |
| `port_discipline` | an instance of a SPICE primitive, or one of its connections | the discipline of its ports ([below](#port_discipline)) |
| `vera_scratch` | a variable of an analog block | the variable keeps nothing from point to point ([below](#vera_scratch-a-variable-that-is-not-state)) |
| `full_case`, `parallel_case`, `blackbox`, `mem2reg` | Verilog | read by `--emit=rtlil` ([below](#attributes-for-synthesis)) |

Every other attribute is parsed, checked for a constant value and ignored. A
VPI application can read all of them, the unknown ones too (IEEE 1364-2005
§26.6.42).

## `desc` and `units`

Both take a string (VA0317 otherwise). A parameter's description and unit,
and a net's description, reach the simulator with the model. On a variable of
the module they do more: a module-level variable with `desc` or `units` is an
**output variable** (LRM §3.2.1), a value that the simulator can report at an
operating point. A variable without them is the model's own business.

```verilog
{{#include ../examples/attributes/describe.va}}
```

```console
{{#include ../examples/attributes/describe.out}}
```

The second command builds an OSDI library and lists what a simulator finds
in it. `vera-osdi-host`, installed beside `vera`, loads such a library without
a simulator. The device of `--emit=core` carries the output variables that
state a unit.

## `type = "instance"`

`type = "instance"` marks a parameter that the netlist gives per instance,
such as a transistor's width, rather than per model card. The LRM does not
define it; compact models use it, and OpenVAF reads it too. VerA needs no
mark: as the listing above shows, an OSDI library offers every parameter both
on the instance and on the model. The attribute tells VerA which ones to
expect there, and so what to compute once per card and what once per
instance. It changes speed and memory, never a value. In a module without
any, VerA takes the usual names of a transistor's instance line for it: `w`,
`l`, `nf`, `ad`, `as`, `pd`, `ps`, `area` and their kin.

## `port_discipline`

The SPICE primitives of LRM Annex E (`resistor`, `vcvs`, ...) have
electrical ports, but `port_discipline` connects one to another domain (LRM
§E.3.2.1). On the instance it holds for all ports; on one connection, for
that port:

```verilog
{{#include ../examples/attributes/motor.va}}
```

```console
{{#include ../examples/attributes/motor.out}}
```

The value is the name of a declared, continuous discipline (VA1303
otherwise), and it must be compatible with the net (VA1301). Without the
attribute the primitive takes the discipline of the nets connected to it, and
electrical where they have none. On an instance of any other module the
attribute means nothing.

## `vera_scratch`: a variable that is not state

An analog variable keeps its value from one evaluation to the next (LRM
§3.2), so a device must carry it in the instance where VerA cannot see that
every read comes after a write in the same evaluation. For a stack or a
scratch buffer indexed at run time it often cannot, and the variable becomes
state that the simulator saves and restores.

`(* vera_scratch *)` before a variable declaration (of the module or of a
named block, a scalar or an array, real or integer) says that the variable is
never held: each evaluation starts it at its initializer, or at zero when it
has none. `= 0` turns it off.

```verilog
{{#include ../examples/attributes/scratch.va}}
```

```console
{{#include ../examples/attributes/scratch.out}}
```

What an event or an `analog initial` block assigns to such a variable is gone
at the next evaluation, so a variable that must remember something does not
get the attribute. In another simulator the attribute is ignored and the
variable keeps its value: write it only where every read follows a write, and
the model means the same everywhere.

## `$prev`: the value at the last point

`$prev(e)` is a function of VerA's own (LRM §2.8.3 leaves `$` names that no
standard defines to the tool). It returns the value that the expression `e`
had at the last accepted point, and 0 before the first:

```verilog
{{#include ../examples/attributes/prev.va}}
```

```console
{{#include ../examples/attributes/prev.out}}
```

The value is kept also where the call does not run at a point. A variable
that is read before it is assigned does the same without leaving the
standard, in two places instead of one.

## Attributes for synthesis

`--emit=rtlil` writes the attributes of a design into the netlist, on the
module, wire, memory, register or instance that they are attached to, and
Yosys sees them there. Four of them VerA reads itself:

| Attribute | On | What it does |
|---|---|---|
| `full_case` | a `case` statement | the listed values are all that come: no latch for the others |
| `parallel_case` | a `case` statement | the items exclude each other: no priority between them |
| `blackbox` | a module | only its ports and parameters are written |
| `mem2reg` | an array | a register per word, not a memory |

```verilog
{{#include ../examples/attributes/select.v}}
```

```verilog
{{#include ../examples/attributes/select_full.v}}
```

```console
{{#include ../examples/attributes/select.out}}
```

`full_case` and `parallel_case` are promises. The simulation does not use
them, so where a promise is broken the netlist and the simulation differ.

## What needs no attribute

Some things that other tools ask attributes for have a place in the language:

- **A charge that should not hold the time step.** `ddt(q, abstol)` names
  the absolute tolerance of the derivative (LRM §4.5.3), and a run under
  [step control](testbenches.md#step-control) judges the charge by it. Write
  it as a real number: `ddt(qbs, 1e-3)`.
- **Work that is done once.** `analog initial` runs before the first point
  (LRM §5.2.1), `@(initial_step)` at the first point of an analysis and
  `@(timer(start, period))` at times that the model names (LRM §5.10).
- **A point at the time where something happens.** `timer` asks for one, and
  so do `cross` and `above` with a time tolerance, as in
  `cross(V(a) - 0.5, 0, 1n)` (LRM §5.10.3); `$bound_step` limits the step (LRM
  §9.17.2). See [events](../learn/events.md).
- **The derivative.** VerA's Jacobian is the exact derivative of what the
  source says, through every operation. No attribute changes that; `ddx` (LRM
  §4.5.6) reads it.
