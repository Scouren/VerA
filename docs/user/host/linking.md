# Libraries, core text and GPUs

There are four ways to put a VerA device into a program:

- load a **shared library** while the program runs;
- link a **library**, shared or static, when you build it;
- compile the **core text** with your own sources, or open the library that
  VerA makes of it;
- send a **GPU image** to a graphics card.

## A library loaded at run time

This is what the [minimal host](minimal-host.md) does, and what a simulator
wants whose users bring their own models:

```sh
vera --emit=shared model.va                 # writes libmodel.so
vera --emit=shared -o models.so a.va b.va   # several sources, one library
```

`dlopen` it, take `vams_model_<module>` or go through the table `vams_models`
with its `vams_model_count` entries, and check the version. The library brings
the run-time library along and needs the C library of the system, nothing else.
A release of VerA makes it without a C compiler; your host needs one.
Load it with `RTLD_LOCAL`, the default: every library exports a `vams_models`,
and the names should not meet.

By default the code is for the processor that `vera` runs on. To give a
library to others, name theirs: `--target-cpu=x86-64-v3`, `x86-64-v2` or the
name of a processor as LLVM knows it.

A parameter that decides the structure of a model, such as the bound of an
array or the condition of a generate construct, is fixed when the library is
built. `--param NAME=VALUE` builds it with another value.

## A library linked in

The same library can be linked when the program is built. Nothing needs
`dlopen` then; the descriptor is an ordinary constant:

```c
{{#include ../examples/host/point.c}}
```

```console
{{#include ../examples/host/shared.out}}
```

The point is the one that the minimal host found, rounded to a microvolt. Each
row is the current leaving that node into the device: at the anode +367.2 µA,
the series resistor's (0.632872 − 0.629200) V / 10 Ω; at the cathode −367.1
µA, the junction current, negative because it flows out of the device into
`k`. The internal node's row would be exactly zero at the unrounded solution;
here it is −76 nA, the 0.114 S of `d f[ai] / d x[ai]` (the series 0.1 S and
the junction's I/V<sub>T</sub>) times the rounding.

`--emit=lib` writes a static library with the models alone. You link the
run-time library yourself. Its archives lie in `<prefix>/lib/vera`, where the
program is `<prefix>/bin/vera`:

```console
{{#include ../examples/host/static.out}}
```

| Archive | Needed for |
|---|---|
| `libvamsdev.a` | the functions of the contract, `$limit`, batches |
| `libvamssim.a` | analog operators, events, display tasks, files. It is C++, hence `-lstdc++` |
| `libvamsdig.a` | Verilog and mixed designs |

The order matters to most linkers: the models first, then `vamsdev`, then
`vamssim`. With several static libraries in one program, take each descriptor
by its name: the table `vams_models` is then that of the first library alone.

## The core text

`--emit=core` writes the model as LLVM IR, a text that a compiler built on
LLVM takes like a C file. Here is the circuit of the minimal host once more,
with the device compiled in:

```c
{{#include ../examples/host/core.c}}
```

```console
{{#include ../examples/host/core.out}}
```

The header `vams_core.h` is installed beside `vams_model.h`. Some remarks on
the program and its commands:

- **The compiler.** clang 18 to 22 and `zig cc` of Zig 0.16 have compiled the
  text above, with the same answer. GCC does not read LLVM IR. `-w` silences
  the remark that the text names no machine. It is written for none, so choose
  yours with `-target` and `-march` as for C.
- **`fma`.** The mathematical functions use it. Name a processor that has the
  instruction (`-march=x86-64-v3`), or each one is a call into the C library.
- **Names.** Every symbol is `vera_v15_<name>__<entry>`, with the name that
  `--name` gave. So any number of models goes into one program, and a text of
  another interface version fails at the link.
- **A card** is `prepared_words` doubles. `initialize` fills it with the
  defaults, `set` changes a parameter by name, `finish` checks ranges and
  computes dependent defaults, and `prepare` computes what follows from the
  card for all its evaluations.
- **Columns.** An evaluation reads and writes columns, one pointer for each
  input and output. The program evaluates one element, so each column is one
  number. [Batching](batching.md#the-core) is the same call with a larger
  range.
- **Inputs** are the unknowns, then the fields of an instance (`mfactor`, and
  the time for a model that reads it), then its state.

Any language that calls C can do the same. In a build of `make` or Ninja,
`--depfile=diode.d` writes the rule with every file that the text was made of.

### As a library

With `--shared`, VerA compiles the text itself. Your users then need neither
clang nor a C compiler, and a model may come while the program runs: call
`vera` and open the result with `dlopen`. The same program, linked with the
library:

```console
{{#include ../examples/host/coreshared.out}}
```

- **The processor** has to be named, for a library is kept and opened on other
  machines: `--target-cpu=x86-64-v3`, say. Without it VerA makes none.
  `--target-cpu=native` is for a library that stays on this machine.
- **Nothing else is in the file, and nothing else is needed.** It has no
  library behind it, no symbol that your program must supply, and nothing that
  runs when it is opened. Its names are those of the text, for `dlsym`.
- **`--values` and `--messages`** add the operating-point values and what the
  source prints, which as texts are objects of their own.

A simulator that carries an LLVM can also compile the text in memory.

## Graphics cards

A model's kernels also come as images for NVIDIA's and AMD's cards:

```console
{{#include ../examples/host/gpu.out}}
```

| Command | Result |
|---|---|
| `vera --gpu=nvptx64 -o model.ptx model.va` | PTX, a text that NVIDIA's driver compiles when it loads it. `nvptx64:sm_90` asks for a later card than `sm_75` |
| `vera --gpu=amdgcn:gfx1100 -o model.hsaco model.va` | a code object for that one AMD card |
| `vera --emit=shared --gpu=nvptx64,amdgcn:gfx90a model.va` | a library with both images inside, in `gpu_images`. The descriptor names the kernels |

The kernels are `setup`, `eval_nodes` and `eval_nodes_resist`, over the same
struct of arrays as a [batch](batching.md#the-arrays), one thread per
instance. Each instance can name the model card that it uses, and a structure
`vams_lane_env` carries what else the model reads or writes: the limited
voltages, noise, `$simparam`, a status per instance. Stamping is yours.

A graphics card has no run-time library. A model with events, operators with a
history, tables, files or strings has no image: as the only output that is an
error (VA0905), in a library a warning (VA0906), and the library keeps the
kernels for the processor.

On an NVIDIA RTX 3070, 17 device models, BSIM3 among them, gave the
processor's numbers to the last bit. **No AMD card has run an image yet.**
VerA's tests compile the same device code for a processor and compare it
there. Two programs to begin with,
[`launch_cuda.c` and
`launch_hip.c`](https://github.com/Scouren/VerA/tree/main/docs/gpu), load a
library, evaluate a batch on the card, and compare every double with the
processor's.

The core has images too, of one kernel by shape: `vera --emit=core
--shape=cards.shape --gpu=nvptx64`. Those for NVIDIA have run on a card, with
the bits of the processor; those for AMD have not.
