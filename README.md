# VerA: a compiler for Verilog, Verilog-A and Verilog-AMS

`vera` reads Verilog (IEEE 1364-2005), Verilog-A and Verilog-AMS (LRM 2023), runs a design, or compiles it: into a native program, a library for a
circuit simulator, or a netlist for synthesis. One driver, one front end, one LLVM back end, written in C++23.

**Documentation: <https://scouren.github.io/VerA/>**, from a first model to a device in a simulator of your own. What changed: [CHANGELOG.md](CHANGELOG.md).
Licence: Apache 2.0 ([LICENSE](LICENSE), [NOTICE](NOTICE)). "VerA 0.23" in these documents is the program before this one, in Zig; the two share no code.

* **Run**: `vera --run` simulates Verilog on an event-driven four-state kernel, and analog or mixed testbenches with Newton's method, transients, ac and noise.
* **Compile**: `--emit=exe` makes a program that prints the same. Both are compared byte for byte on every testbench in `tests/`.
* **Export**: `--emit=osdi` for ngspice and other OSDI simulators, `--emit=shared` for a C interface of our own, `--emit=rtlil` for Yosys.
* **Conform**: of the VAMS Conformance Suite 1,273 of 1,274 Verilog, 2,044 of 2,065 Verilog-A and 730 of 739 Verilog-AMS sources pass by a judge that also asks for the reason
  of a refusal ([docs/conformance](docs/conformance/README.md)). By the suite's own, with the tests of Icarus Verilog and five other projects, 6,700 of 6,733 do; each other one is explained in
  [suite.md](docs/conformance/suite.md).

Contents: [Install](#install) · [Use](#use) · [How it works](#how-it-works) · [Where to change what](#where-to-change-what) · [Speed](#speed) · [Limits](#limits) ·
[Documents](#documents)

## Install

On Linux, x86-64 or 64-bit ARM, glibc 2.35 or later (Ubuntu 22.04, Debian 12, Fedora 36 and what came after):

    curl -fsSL https://raw.githubusercontent.com/Scouren/VerA/main/tools/install.sh | sh

installs the latest release below your home directory, with the LLVM it needs. Or take a package from the [releases](https://github.com/Scouren/VerA/releases):

    sudo apt install ./vera_0.30.3-1_amd64.deb            # Debian, Ubuntu, Mint
    sudo dnf install ./vera-0.30.3-1.x86_64.rpm           # Fedora
    sudo pacman -U ./vera-0.30.3-1-x86_64.pkg.tar.zst     # Arch

With Nix, `nix profile add github:Scouren/VerA` builds and installs it. An installed release needs nothing else to run designs and to make
libraries of them (`--emit=osdi`, `--emit=shared`); programs (`--emit=exe`) are linked by a C compiler (`cc`).

**From source** it takes GCC 13 or Clang 19 (or later), CMake, and the LLVM shared library, version 18 to 23 (`libLLVM`; its headers are optional). Ninja and lld are used when they are
there. Python 3 runs the checks. `nix develop` has all of it.

    cmake -S . -B build -G Ninja && cmake --build build      # build/vera
    ./check.sh                                               # the same build, then every check
    ./build.sh                                               # without CMake: the compiler and its libraries, in build-plain/

`-DVAMS_INSTALL=ON -DCMAKE_INSTALL_PREFIX=/usr`, then `cmake --install build`, installs it. A release is a tag `vX.Y.Z` on `main`: `.github/workflows/release.yml` builds the packages
(`tools/release/`), runs every check and publishes them.

An installation works wherever its folder lies. The program alone can be copied with the folder `stdlib` beside it: it looks there first for `disciplines.vams` and the others. `vera --version` says which commit it was made of and which
version the interface of `--emit=core` has.

`-DVAMS_LLVM_LIBRARY=/path/to/libLLVM.so` chooses one of several LLVMs. LLVM 23 gives the best code; versions below 23 miscompile a pattern that VerA works around
([docs/backend.md](docs/backend.md)).

## Use

The language comes from the extension (`.v`, `.va`, `.vams`) or from `-x`. The sources below are in [docs/examples](docs/examples) and the checks run these commands.

**Run an analog testbench.** The lines of [diode.va](docs/examples/diode.va) that start with `//!` say what to do:

```console
$ vera --run docs/examples/diode.va
V = 0.50 V: I = 2.4832e-06 A
V = 0.60 V: I = 1.1362e-04 A
V = 0.70 V: I = 2.3160e-03 A
```

**Change a parameter, compile, run the program:**

```console
$ vera --run --param rs=100 docs/examples/diode.va
V = 0.50 V: I = 2.4621e-06 A
$ vera --emit=exe -O3 -o diode docs/examples/diode.va && ./diode --param rs=100
V = 0.50 V: I = 2.4621e-06 A
```

**A library for ngspice** (`pre_osdi diode.osdi` in a `.control` block, or `osdi diode.osdi`), and a look at it without a simulator:

```console
$ vera --emit=osdi -o diode.osdi docs/examples/diode.va
$ vera-osdi-host diode.osdi a=0.6
OSDI 0.4 library, 1 descriptor(s) of 352 bytes
```

**Verilog**, run, compiled, and as a netlist:

```console
$ vera --run docs/examples/counter.v
   0  q =  x
$ vera --emit=exe -o counter docs/examples/counter.v && ./counter
   0  q =  x
$ vera --emit=rtlil -DSYNTHESIS -o counter.il docs/examples/counter.v
```

    yosys -p 'read_rtlil counter.il; synth; stat'

**Both languages in one module**: [sampler.vams](docs/examples/sampler.vams), an RC circuit that a clocked process samples:

```console
$ vera --run docs/examples/sampler.vams
t = 10 ns: out = 63 %
t = 30 ns: out = 95 %
t = 50 ns: out = 99 %
```

**A VPI application** ([hello_vpi.c](docs/examples/hello_vpi.c)) in a run, or in a program made for it:

```console
$ cc -shared -fPIC -I include/vams/vpi docs/examples/hello_vpi.c -o hello.so
$ vera --run --vpi=./hello.so docs/examples/hello.v
hello, 42
```

**When something is wrong**, a diagnostic has a code, and `vera --explain VA0310` says more, with the clause of the standard. `--dump=flat`, `hir`, `amir`, `kernel`, `llvm` print the stages.
`vera --help` lists every option; the ones used most:

| | |
|---|---|
| `-I DIR`, `-D NAME[=TEXT]`, `-x LANG`, `--std=1364-2005` | include directories, macros, language, the keywords and rules of one Verilog standard |
| `--param NAME=VALUE`, `--top=MODULE` | a parameter of the top module (with `--emit` its default in the output), the top module |
| `-O0` to `-O3`, `--target-cpu=CPU`, `--fast-math`, `--freeze-params` | code generation; the default is `-O2` for this machine |
| `--depfile=FILE` | beside `-o`: a rule of make or Ninja with every file that the output was made of |
| `--tolerance=reltol=1e-4` | step control for a transient |
| `+NAME=VALUE`, `-y DIR`, `-v FILE`, `--libmap=FILE` | for Verilog: plusargs and libraries |
| `--protect-keys=FILE` | keys for encrypted sources ([docs/protected.md](docs/protected.md)) |
| `-j N`, `--watch`, `--cache-dir=DIR`, `--no-cache` | threads, compile again after each edit, the object cache (`~/.cache/vera`) |
| `-Wno-GROUP`, `-Werror=GROUP`, `--error-format=json` | warnings; diagnostics for other programs |

Exit status: 0; 1 an error in the source or a failed run; 2 wrong options or files; 3 a run-time error of Verilog; 77 a testbench line that cannot be done.

## How it works

```
        source text ──▶ src/lex ──▶ src/pp ──▶ src/parser ──▶ syntax tree
                                                                   │
     ┌──────────── Verilog ───────────────────────────── Verilog-A ┤
     │                                                             │
     ◀────────── Verilog-AMS: src/mixed splits it in two ──────────▶
     ▼                                                             ▼
  src/elab     the design tree ──▶ src/rtlil ──▶ RTLIL          src/hier     one flat module per top
     │                                                          src/sema     HIR: names, types, constants
  src/run      tables of the kernel                             src/lower    AMIR: SSA, control-flow graph
     │                                                             │
     ├──▶ --run:  src/dig, the event kernel                        ├──▶ --run:  src/ir/amir_eval.cpp, the interpreter
     │                                                             │
     ▼                                                             ▼
  src/backend/digital_*   the processes as machine code         src/ir, src/backend/kernel   kernels: point, node, batch
     │                                                             │
     └────────────────────────▶ LLVM, linker ◀─────────────────────┘
                                     │
           program · contract library · OSDI library · GPU image

  src/sim, src/dig: the run time (operators, system tasks, files, Newton's method, events), once for --run, programs and libraries
```

Four ideas carry the design; the reasons and the rest are in [docs/architecture.md](docs/architecture.md):

1. **There is a reference.** `vera --run` defines what a source means, and it is held to the standards by goldens checked by hand and the conformance suite. Everything compiled is compared with it.
2. **A run-time rule is written once.** `$strobe`, `transition`, Newton's method, the event queue: libraries (`src/sim`, `src/dig`) that the interpreter, programs and libraries call. Generated code
   does arithmetic only.
3. **Compiled numbers are the interpreter's numbers**, bit for bit: one math library for all, no silent rewriting. `--fast-math` gives that up.
4. **Tables, not code**: keywords, syntax nodes, functions, instructions, diagnostics are rows of `.def` files, and the build names the places a new row needs.

An analog hierarchy is flattened as source tokens, so the rules of the language are checked in one place. A mixed design becomes an analog and a digital program that a runner lets exchange
values. A Verilog program is the simulator's own kernel with machine code for the processes; clocked parts run without the event queue.

| Directory | |
|---|---|
| `include/vams/` | headers, by the same names as `src/`; `defs/` the tables, `base/` containers and four-state logic |
| `src/` | the stages above; `driver/` options, the order of the stages, sessions; `vpi/` the VPI; `gm/` the math library; `simd/`, `query/`, `diag/` |
| `runtime/` | what generated code is linked with, in C and C++; `vams_model.h` is the contract library's interface |
| `stdlib/` | `disciplines.vams`, `constants.vams`, SPICE primitives |
| `tests/`, `unittests/` | [tests/README.md](tests/README.md): a line per directory, how to write a test |
| `tools/` | test runner, benchmark, random-design generators, comparisons with other tools |
| `docs/` | [the documents](#documents); `diag/` what `--explain` prints |

## Where to change what

The first file to open. The order of work for each kind of change, with the tests to add, is in [docs/changing.md](docs/changing.md).

| To change | Open | Then |
|---|---|---|
| a keyword, operator, directive | `include/vams/defs/tokens.def`, `operators.def` | `src/pp/directives.cpp` |
| syntax | `include/vams/defs/ast_nodes.def` | `src/parser/parser_impl.h` says which file |
| a diagnostic | `include/vams/defs/diagnostics.def` | `docs/diag/` |
| names, types and rules of analog code | `src/sema/analyzer.h` says which file | `include/vams/sema/hir.h` |
| what analog code means | `src/lower/lower_amir.cpp` | `src/ir/amir_eval.cpp`, `src/backend/kernel/` |
| an analog function | `include/vams/defs/builtins.def` | its class says what else |
| an analog operator, a system task | `src/sim/analog_ops.cpp`, `filters.cpp`, `sys_tasks.cpp` | `include/vams/ir/runtime_calls.h` |
| Newton's method, time steps, analyses | `src/sim/runner.cpp`, `runner_core.cpp`, `step_control.cpp` | `mixed_runner.cpp` |
| a testbench line `//! ...` | `src/sim/testbench.cpp` | `src/sim/runner.cpp` |
| analog hierarchy, paramsets, SPICE | `src/hier/flattener.h` says which file | `src/elab/paramset.cpp`, `src/hier/spice.cpp` |
| connect modules, what goes to which half | `src/mixed/splitter.h` says which file | `src/mixed/run.cpp` |
| Verilog declarations, generate, ports, expressions | `include/vams/elab/elaborator.h` says which file | `src/elab/eval.cpp` |
| a Verilog statement | `src/run/digital_stmt.cpp` | `src/dig/kernel.cpp` |
| a Verilog system task | `include/vams/defs/digital_systf.def` | `src/dig/systf.cpp` |
| speed of compiled Verilog | `src/dig/plan.cpp`, `src/backend/digital_cycle.cpp`, `digital_flow.cpp` | [docs/digital.md](docs/digital.md) |
| analog kernels | `src/backend/kernel/kernels.cpp` | [docs/backend.md](docs/backend.md) |
| an optimisation of AMIR | `include/vams/defs/passes.def`, `src/ir/amir.cpp` | exact for every input |
| the contract library | `runtime/vams_model.h`, `vams_device.c` | `src/backend/descriptor.cpp` |
| OSDI | `runtime/vams_osdi.c`, `src/backend/osdi.cpp` | [docs/osdi.md](docs/osdi.md) |
| RTLIL | `src/rtlil/gen.h` says which file | [docs/rtlil.md](docs/rtlil.md) |
| VPI | `src/vpi/vpi_routines.cpp`, `src/run/digital_vpi.h`, `src/vpi/analog_host_impl.h` | [docs/vpi.md](docs/vpi.md) |
| an option | `src/driver/options.cpp` | `src/driver/compilation.cpp` |
| the order of the stages, linking | `src/driver/front_end.cpp`, `emit.cpp`, `output.cpp` | `src/backend/link.cpp` |

Work with `./check.sh --dev` (an `-O1` build and every check). It counts instructions as well: growth of more than 4 % fails.

## Speed

Measured in December 2026 with LLVM 23 on two cores of a shared 2.1 GHz Xeon with AVX-512; one thread unless said. Conditions, all the tables and what loses:
[docs/performance.md](docs/performance.md).

| Compiled Verilog | against Verilator 5.054 |
|---|---|
| 119 designs, most of them not tuned for, output read every cycle | faster on 100, slower on 19; 2.5 times on average (geometric) |
| an RV32I system, read every cycle | 24.4 against 8.1 million cycles a second |
| slowest | netlists with path delays, `#` delays, value change dumps |

| Compact models | against openvaf-r 0.4 |
|---|---|
| time of an evaluation, one instance (BSIM3, 4, BULK, CMG, PSP103, HICUM, HiSIM2, diodes) | 0.39 to 0.89 |
| the same, 1,024 instances with a card each | 0.61 to 1.1 |
| processor seconds to compile BSIM4 | 3.5 against 9.4 |

200 models compile in 5.2 s, after an edit of one in 0.3 s. A circuit of 10,000 equal cells compiles in 1.4 s.

## Limits

* **What nobody has checked**: no AMD card has run a GPU image (an NVIDIA one has: [docs/gpu](docs/gpu/README.md)); no simulator but ngspice has loaded an OSDI library; no program outside this repository uses the contract library, whose
  interface is versioned, not stable. On 64-bit ARM the tests run; speed was measured on x86-64 alone.
* **Verilog** is complete for IEEE 1364-2005 as far as the suite and our own audit reach ([docs/conformance/ieee1364-audit.md](docs/conformance/ieee1364-audit.md)). SystemVerilog is not read.
  RTLIL takes the synthesisable part and refuses the rest by name.
* **Analog**: integers of more than 64 bits only in comparisons and with reals; step control only where a testbench asks for it. A parameter the structure depends on is fixed
  when a library is built.
* **OSDI** has no event location, `$final_step`, domain errors or small-signal sources ([docs/osdi.md](docs/osdi.md)).
* **A program with a VPI application** carries its source text and runs its analog half in the interpreter.
* **Encrypted sources**: DES and triple DES; no asymmetric methods, no AES. VerA does not encrypt.

## Documents

| | |
|---|---|
| [docs/user](docs/user/README.md) | the user documentation, which the website shows: a course in Verilog-AMS, the reference, VerA in a simulator of your own |
| [architecture.md](docs/architecture.md) | the rules of the design and their reasons; sessions, threads, SIMD |
| [changing.md](docs/changing.md) | the order of work for each kind of change |
| [outputs.md](docs/outputs.md) | transcript, program, contract library and node form |
| [standard.md](docs/standard.md) | where the standards leave a choice or contradict themselves, and what VerA does |
| [analog.md](docs/analog.md) | flattening, the runner, how the LRM's open points are read |
| [mixed.md](docs/mixed.md) | the split, connect modules, how the halves run together |
| [digital.md](docs/digital.md) | elaboration, the event kernel, the static schedule, compiled Verilog |
| [backend.md](docs/backend.md) | kernels, repeated cells, the math library, LLVM, the object cache, what was tried |
| [core.md](docs/core.md), [core-mixed.md](docs/core-mixed.md) | devices and digital files for a simulator that reads LLVM IR |
| [osdi.md](docs/osdi.md), [rtlil.md](docs/rtlil.md), [gpu/](docs/gpu/README.md) | the interfaces to other tools |
| [vpi.md](docs/vpi.md), [protected.md](docs/protected.md) | VPI applications, encrypted sources |
| [performance.md](docs/performance.md) | measurements and how to repeat them |
| [conformance/](docs/conformance/README.md) | the score, every failing source explained, two audits of the standards |
| [tests/README.md](tests/README.md) | the checks, writing a test |
