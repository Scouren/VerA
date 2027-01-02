# Getting started

This chapter installs VerA, checks a first model, and runs it. Along the
way it shows the four things you will do with every model in this book:
check it, run it in a testbench, compile it, and read a diagnostic.

## Installing

You need `vera`, and for the programs that it compiles a C compiler (`cc`).
[Installing](../using/install.md) has the details; the short version, from a
checkout:

```sh
cmake -S . -B build -G Ninja && cmake --build build
export PATH=$PWD/build:$PATH
```

## A first model

Verilog-AMS describes a circuit element by the equations it adds to the
circuit. A resistor says that the current through it is the voltage across it
divided by its resistance. Save this as `resistor.va`:

```verilog
{{#include ../examples/getting-started/resistor.va}}
```

Line by line:

- `` `include "disciplines.vams" `` brings in the standard **disciplines**
  (LRM Annex D.1). `electrical` is one: it says a node carries a potential
  `V` in volts and a flow `I` in amperes. VerA brings the file with it.
- `module resistor(p, n);` declares a module with two **ports**, `p` and `n`
  (LRM §6.2).
- `inout p, n;` gives the ports a direction, and `electrical p, n;` gives them
  the discipline, which makes them analog nodes (LRM §3.6).
- `parameter real r = 1k from (0:inf);` declares a parameter with a default of
  1 kΩ (`1k` is a scale factor, LRM §2.6.2) and a **range**: any positive
  value (LRM §3.4.2). A simulator's model card may change it; a value outside
  the range is refused.
- `analog I(p, n) <+ V(p, n) / r;` is the model. `V(p, n)` reads the voltage
  from `p` to `n`, and `I(p, n) <+` **contributes** a current through the
  branch between them (LRM §5.6). The `analog` keyword makes this the
  module's analog block, evaluated at every iteration of the simulator's
  solver.

Check that it is legal Verilog-AMS:

```console
{{#include ../examples/getting-started/check.out}}
```

No output and exit status 0: the model parses, elaborates, and passes VerA's
checks. Without another option `vera` stops there and writes nothing. The
file's extension names the language: `.va` is Verilog-A, the analog part of
Verilog-AMS (LRM Annex C).

## Running it

To see a model compute, VerA can run it in a **testbench**: a small simulator
that sets the model's unknowns, evaluates the model, and prints what it
reports. Directives in `//!` comments say where to evaluate it. Here,
`//! bias V(p) = 2.0` holds `p` at 2 V; `n` is not named, so the testbench
ties it to 0 V:

```verilog
{{#include ../examples/getting-started/hello.va}}
```

`$strobe` prints a line at each point that the testbench solves (LRM §9.4).
Run it:

```console
{{#include ../examples/getting-started/hello.out}}
```

2 V across 1 kΩ is 2 mA, as the model says. Around the `$strobe` line the
testbench lists what a simulator works with. `x[...]` are the unknowns, here
the two node voltages. `res[p]` is the current that leaves node `p` into the
model, and `res[n]` the one that leaves `n`. The `d res[...]/d x[...]` lines
are their derivatives, the Jacobian matrix: ±1/r = ±1 mS. You wrote none of
them; VerA derives them from the contribution. The line `//! print none`
leaves the listing out, and most examples from here on have it.
[Testbenches and `//!` directives](../using/testbenches.md) lists every
directive; later chapters introduce them as they need them.

## Compiling it

`--run` interprets the model. `--emit=exe` compiles the same testbench into a
native program, which prints the same lines and takes the same `--param`:

```console
{{#include ../examples/getting-started/compile.out}}
```

Half the resistance draws twice the current. A program is one of several
outputs. `--emit=osdi` makes a library that ngspice loads, and
[The command line](../using/cli.md) lists the others. If you write a circuit
simulator yourself, [the last part of this book](../host/why.md) says how it
can use a compiled model directly; you do not need it to write models.

## When something is wrong

Misspell the parameter:

```verilog
{{#include ../examples/getting-started/typo.va}}
```

```console
{{#include ../examples/getting-started/typo.out}}
```

Every diagnostic has a code, a location, and often a suggestion.
`vera --explain CODE` prints the long form, with an example and a way to fix
it.
Exit status 1 means the source has an error; 2 means the command line does.

## Exercises

1. Change the bias to `V(p) = -1.5` and predict the current before you run
   it.
2. Give `r` a value outside its range with `vera --run --param r=-5
   hello.va`. What does VerA say, and what is the exit status?
3. Add a second parameter `g`, a conductance in siemens, and make the
   contribution `V(p, n) * g + V(p, n) / r`. Run it with `--param g=0.001`.

<details>
<summary>Solutions</summary>

1. −1.5 mA: the contribution is linear, so the sign follows the bias.

```console
{{#include ../examples/getting-started/negative.out}}
```

2. A parameter outside its declared range is an error (LRM §3.4.2), so the
   run ends before it evaluates the model, with exit status 1:

```console
{{#include ../examples/getting-started/range.out}}
```

3. With `r` = 1 kΩ and `g` = 1 mS, the two halves add: 2 V gives 4 mA.

```verilog
{{#include ../examples/getting-started/hello_g.va}}
```

```console
{{#include ../examples/getting-started/hello_g.out}}
```

</details>
