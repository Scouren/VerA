# Three ways into your simulator

This part of the book is for people writing a circuit simulator, or adding
compact-model support to one. It explains how to run VerA's devices inside
your own solver.

VerA writes a device in three forms. The source, its equations and its exact
derivatives are the same in all three. What differs is how the device gets
into your program, and what the two can say to each other.

| | `--emit=shared`, `--emit=lib` | `--emit=core` | `--emit=osdi` |
|---|---|---|---|
| What you get | a library with a C interface of VerA's own | the model as LLVM IR text, which you compile into your program, or as a library that needs no other (`--shared`) | a library with the OSDI interface |
| The interface | `vams_model.h`, installed in `<prefix>/include/vera` | `vams_core.h`, installed in the same folder | OSDI 0.3, 0.4 or 0.5 |
| Your side | any language that calls C | any language that calls C; for the text a compiler that reads LLVM IR (clang, `zig cc`) | a simulator that loads OSDI libraries |
| Run-time library | inside the shared library; linked beside the static one | none: numbers in, numbers out | inside the library |
| The analog language | all that VerA compiles | no tables, no random numbers, no strings, no files | all, with the limits listed below |
| Verilog and mixed designs | yes | no | no |
| Several instances in one call | yes, one per SIMD lane | yes, four at a time | no |
| Graphics cards | kernels inside the library, or alone | a kernel per shape of cards | no |

## Which one to take

**Take the library** to have everything a model can do, or to start. One
header describes it, one page of C loads it and solves a circuit with it ([a
minimal host](minimal-host.md)), and it is the only form with events that are
located in time, `ac` stimuli, the frequency response of every operator, and
digital code.

**Take the core** when your simulator evaluates large numbers of compact
models. As a text, the device becomes part of your program, if its build has
LLVM or clang. As a library, it is one file that your program opens, made by
VerA alone. Either way there is no library behind it, no allocation, no thread
and no global that is written. A card is an array of doubles without a
pointer, which you may copy with `memcpy`. What a compact model for SPICE uses
is in it: charges, `$limit`, collapsed branches, noise, output variables.

**Take OSDI** when your simulator loads OSDI libraries already, as ngspice
does. That needs no code at all ([OSDI](osdi.md)).

You can change later. The same circuit, a diode with a series resistance
behind 1 kΩ at 1 V, appears in this part with the library ([a minimal
host](minimal-host.md)), with the core ([linking](linking.md#the-core-text)),
with OSDI in ngspice ([OSDI](osdi.md#in-ngspice)) and under `vera --run`. All
four find 0.632872 V at its anode.

## What only the library can say

- **When a point is accepted.** A device keeps state from one accepted point
  to the next: variables, events, the history of a delay. The library has a
  call for an accepted point and one for a step taken back
  ([state](state.md)). OSDI has none before version 0.5: the library must
  guess from the time it is asked for.
- **Where an event lies.** A device whose `cross` or `above` fires inside a
  step names the time of the event, and the host solves that point first. OSDI
  has no such answer, so the event happens at the first point after it.
- **Frequency responses.** OSDI gives a simulator two real matrices, G and C.
  What is no charge has no place in them: the phase of an `absdelay`, a `zi_*`
  filter, an `ac_stim` source. VerA warns (VA0907).
- **Correlated noise.** In the library's tables, sources of one noise call
  carry the same number, and their amplitudes have signs ([noise](tables.md)).
  OSDI gives a density per source and nothing about two of them.
- **The analysis.** `@(final_step)`, the name of the analysis and the time in
  messages need fields that OSDI does not have.

## What the core leaves out

What needs a run-time library is refused by name, before you link anything.
This resistor takes its current from a table in a file:

```verilog
{{#include ../examples/host/measured.va}}
```

```console
{{#include ../examples/host/refuses.out}}
```

The same holds for files, random numbers, string parameters, `ac_stim` and
`idtmod`. Events, `transition`, `slew`, `absdelay`, the `zi_*` filters and
`$bound_step` are there, but the work is divided differently: the device says
what it waits for, and you find the time. Every evaluation is one of a DC
analysis, and that of the noise one of a noise analysis, so what a source does
under `analysis("tran")` alone never runs.
[`docs/core.md`](https://github.com/Scouren/VerA/blob/main/docs/core.md) has
the complete rules.

## What each of them costs

- **The library's interface is versioned, not stable.** A release of VerA may
  change it. Each library carries a version string, and a host accepts exactly
  the one it was compiled with ([the version](device.md#the-version)). Build
  the models with the `vera` whose header you compiled against.
- **The core's interface has a number**, and the number is in every symbol
  (`vera_v15_diode__linearize`), so a text of another version fails at the
  link. It is planned that the core replaces the library for analog models,
  once it passes every test that the library passes.
- **OSDI belongs to others** and changes slowly. An `.osdi` file built once
  loads into every simulator that speaks its version.

A machine-code library also fits a kind of processor. By default that is the
machine `vera` runs on; `--target-cpu=x86-64-v3` or another name makes one for
others.
