# The command line

`vera` takes one or more source files and says what to do with them by an
option. Without one it checks them: it reads the source, applies every rule
of the language, and writes nothing but diagnostics.

```text
vera [options] FILE...                 check
vera --run [options] FILE...           run the testbench, or the Verilog design
vera --emit=KIND [-o OUT] FILE...      compile
vera --explain CODE                    the long text of a diagnostic
vera --version | --help
```

The language comes from the file's extension: `.v` is digital Verilog (IEEE
1364), `.va` Verilog-A, `.vams` Verilog-AMS. `-x verilog`, `-x verilog-a` or
`-x verilog-ams` names it instead. Several Verilog files are one design, read
in their order: a macro of the first holds in the second. Several analog
files are compiled apart and, with `--emit`, go into one output; `--run` runs
the testbench of the first.

An option with a value is written `--name=value` or `--name value`; `-I`,
`-D`, `-o`, `-x`, `-j`, `-L`, `-y` and `-v` take it with or without a blank.

## Exit status

| Status | Meaning |
|---|---|
| 0 | success; warnings do not fail |
| 1 | an error in the source, or a run that failed |
| 2 | a usage error: an unknown or malformed option, two options that conflict, a testbench line that is unknown or malformed |
| 3 | a run-time error of a Verilog design |
| 77 | the testbench asks for something that the runner cannot do |

`$fatal` ends an analog run with status 1, `$fatal(2)` with 2 (LRM §9.7.3).

Diagnostics go to **stderr**, what a run prints and what an option asks to
see go to **stdout**. Options that conflict are refused by name, whatever
order they come in.

## What `vera` does with a source

| Option | What it does |
|---|---|
| none | check the source and report; generate nothing |
| `--run` | run the testbench in the source's `//!` lines and print its transcript ([Testbenches](testbenches.md)); of a `.v` design, simulate it |
| `--emit=exe` | an executable. Of a source with a testbench it prints what `--run` prints; of a model without one it evaluates the model at a point: `./model a=0.6 c=0` |
| `--emit=osdi` | a library for ngspice and other simulators that load OSDI ([OSDI](../host/osdi.md)) |
| `--emit=shared`, `--emit=lib` | a shared or a static library with a C interface ([Shared libraries](../host/linking.md)) |
| `--emit=core` | a device for a circuit simulator, as LLVM IR text ([The device at a glance](../host/device.md)) |
| `--emit=rtlil` | a netlist of a digital design for Yosys, as RTLIL text |
| `--gpu=TARGET` | the model's kernels for a graphics card: `nvptx64` or `amdgcn` |
| `--eval=NAME=VALUE,...` | evaluate the model once at these potentials and parameters, and print its contributions and their derivatives |
| `--watch` | check again whenever an input file changes, reusing what the edit left alone |
| `--explain CODE` | the long explanation of a diagnostic ([Diagnostics](diagnostics.md)) |
| `--version`, `--help` | the version and the commit it was made of; the options |

`-o FILE` names the output. Without it, an output takes the name of the first
source file: a program that name alone, a library `lib` before it and `.a` or
`.so` behind, an OSDI library `.osdi` behind. RTLIL and LLVM IR go to
standard output. A release links `--emit=exe`, `shared` and `osdi` itself; a
VerA built from source does it with `cc`. `--linker=CC` names a C compiler that
links in place of either, and `--ar=AR` another archiver.

An executable takes the run's options itself. `./model --param r=2000` or
`./model --tolerance=reltol=1e-4` runs an analog testbench again with another
value, and a compiled Verilog design takes `+plusargs`.

A compiled Verilog design runs on one thread. `VERA_DIG_THREADS=8 ./design`
lets eight share its work. That helps where the design falls into parts that
know nothing of one another, such as several processors, and the testbench lets
the clock run for many cycles without looking at them. A bench that reads an
output after every cycle gains nothing. The results are the same.

## Source options

| Option | Meaning |
|---|---|
| `-I DIR` | add a directory to the `` `include `` search path (repeatable, in order). The folder of the including file is searched first |
| `-D NAME[=TEXT]` | define a macro |
| `--top=MODULE` | the module to start from, where the source has several. For a Verilog design also `LIBRARY.CELL` and `CONFIG:config` |
| `--param NAME=VALUE` | give a parameter of the top module a value (LRM §3.4). With `--run` it overrides the card for this run; with `--emit` it becomes the default in the output. A parameter that sizes an array or selects a generate arm is fixed in the output at that value. VALUE is a plain number: a scale factor such as `4k` is source syntax (LRM §2.6.2) |
| `--std=STANDARD` | `1364-1995`, `1364-2001`, `1364-2005`, `VAMS-2.3`, `VAMS-2.4` or `VAMS-2023` (the default): the keyword set a source begins with (IEEE 1364-2005 §19.11, LRM §10.6), and the rules a design is checked against |
| `--protect-keys=FILE`, `--protect-key=[OWNER:]NAME=HEX`, `--protect-iv=HEX` | the keys of encrypted sources (IEEE 1364-2005 §28): a JSON file with `keys`, each `{owner, name, key_hex}`, and `profile.iv_hex`; or one key and the initial vector. `des-cbc` takes 8 bytes, `3des-cbc` 16 or 24 |
| `--license-library=LIB.so` | a library that a `decrypt_license` or `runtime_license` of such a source may name (§28.4.28) |

The default standard holds for `.v` files too. Verilog-AMS is stricter than
IEEE 1364 in places: a port and the net connected to it must have one size
(LRM §6.5.7.1), where IEEE 1364-2005 §12.3.9.2 extends or truncates. A design
written for the older rule wants `--std=1364-2005`.

`` `include "disciplines.vams" `` and `` `include "constants.vams" `` resolve
to the copies of LRM Annex D that come with VerA, so a model needs no files
beside it.

The macro `__VERA__` is predefined, the tool-specific macro LRM §10.5 asks
every simulator to provide: text under `` `ifdef __VERA__ `` is compiled by
VerA and skipped by any other tool, and `` `ifndef __VERA__ `` the reverse.
The LRM's own `__VAMS_ENABLE__` and `__VAMS_COMPACT_MODELING__` are predefined
too.

## Options of a run

| Option | Meaning |
|---|---|
| `--param NAME=VALUE` | as above; it wins over the testbench's `//! param` |
| `--tolerance=OPERANDS` | let the error decide the time step, as the line `//! tolerance` does ([Step control](testbenches.md#step-control)) |
| `+NAME[=VALUE]` | a plusarg of a Verilog design, for `$test$plusargs` and `$value$plusargs`. An analog testbench has the line `//! plusargs` |
| `--vpi=LIB.so` | load a VPI application (IEEE 1364-2005 §26, LRM §11; repeatable) |
| `--vpi-testbench=FILE` | take the testbench lines of an analog design from this file, a VPI application's source, where they begin with ` *! ` |
| `--event-budget=N` | end a Verilog run whose time step runs more statements than this (VA1202; default 50000000). It catches a loop without a delay |

An application can go into a program too: `--emit=exe --vpi=LIB.so` loads it
for its system tasks while compiling, and the program loads it again, or
another that `./program --vpi=OTHER.so` names. `--vpi-access=full` makes such
a program without an application, and `--vpi-systf=FILE` describes the tasks
of one instead of loading it. These programs carry the text of their source.
With an application loaded, the transcript of an analog run goes to standard
error. The header `vpi_user.h` is in `<prefix>/include/vera`, where `<prefix>`
is the folder that VerA is installed in.

## Verilog designs

| Option | Meaning |
|---|---|
| `-v FILE`, `-y DIR` | a library file, and a directory with a file per module, named as the module. Only what the sources do not define comes from there |
| `+libext+.v+.vg` | the extensions that `-y` tries |
| `--libmap=FILE` | a library map (IEEE 1364-2005 §13.2) |
| `-L LIB` | search this library next for an instance's cell (§13.7.1; repeatable, in order) |
| `--delay-mode=MODE` | `path`, `distributed`, `unit` or `zero`, in place of the `` `delay_mode_* `` directives of the source (Annex D). `zero` drops the delays, paths and timing checks of a cell library |
| `--negative-timing` | `$setuphold` and `$recrem` take negative limits (§15.5.4) |

## Code generation

| Option | Meaning |
|---|---|
| `-O0` to `-O3` | how much LLVM optimises (default `-O2`). `-O0` compiles fastest |
| `--target-cpu=CPU` | `native` (the default), one of the levels `x86-64`, `x86-64-v2`, `x86-64-v3` and `x86-64-v4`, or a processor by LLVM's name; features may follow, each with its sign: `x86-64-v3,+avx512f,-fma`. An output for other machines names one that they all have |
| `--freeze-params` | bake the parameters' defaults in, so that everything that hangs on them alone is computed at compile time |
| `--fast-math` | let LLVM reorder and contract operations. Without it compiled code gives the numbers of `--run`, to the last bit |
| `--vector-width=N` | 2, 4 or 8 instances in one vector of a batch kernel (default: the widest the processor has) |
| `--lto=MODE` | inline the run-time library at link time: `auto`, `all` or `off` |
| `--no-order`, `--no-vector-math` | leave out an optimisation of compact models; the results are the same |
| `--small-signal`, `--point-kernel`, `--domain-errors`, `--skip-systasks`, `--testbench-device` | put more, or less, into a library; each is explained in the list below |

Options of single outputs:

| Option | Of | Meaning |
|---|---|---|
| `--osdi-version=V` | `osdi` | `0.4` (the default: ngspice 44 and later), `0.3` (ngspice 43) or `0.5` |
| `--osdi-absdelay=M` | `osdi` | how a delay that the card decides is made: `history` (the default, exact in time) or `pade[:N]` (a rational filter, in every analysis) |
| `--osdi-calc=MODE` | `osdi` | `flags` (what the simulator asks for; the default) or `all` |
| `--name=NAME` | `core` | the model's name in the symbols (default: the module's) |
| `--values` | `core` | an object with the operating-point values alone |
| `--messages` | `core` | an object with what the source prints alone: the formats of its `$strobe` and so on, and an entry that gives the numbers |
| `--digital` | `core` | the digital file of a Verilog design, which links with `libvamscore.a` ([core-mixed.md](https://github.com/Scouren/VerA/blob/main/docs/core-mixed.md)) |
| `--shared` | `core` | a shared library instead of the text, for the processor that `--target-cpu` has to name; `--values` and `--messages` add their entries to it |
| `--shape=FILE` | `core` | a straight-line kernel for the cards of this file |
| `--gpu=TARGET[:CPU],...` | `shared`, `lib` | put images for graphics cards into the library (VA0906 names a module that cannot have one) |

## Diagnostics

| Option | Meaning |
|---|---|
| `--error-format=FORMAT` | `human`, `json` or `short` |
| `--color=WHEN` | `auto`, `always` or `never` |
| `-Wno-GROUP`, `-w` | switch off one group of warnings, or all |
| `-Werror=GROUP`, `-Werror` | make one group, or all, errors |
| `-WGROUP`, `-Wextra` | switch on one, or all, of the warnings that are off by default |
| `--strict-lrm` | errors for what the standard forbids and VerA accepts with a warning |
| `--error-limit=N` | keep at most N errors (default 500) |

[Diagnostics](diagnostics.md) explains the formats and the groups.

## Builds: make, threads, the cache

| Option | Meaning |
|---|---|
| `--depfile=FILE` | beside `-o`, a rule of make or Ninja with every file that the output was made of |
| `-j N` | worker threads (default 1; 0 takes one per core). The output does not depend on it |
| `--cache-dir=DIR` | where compiled objects are kept and found again (default `$VERA_CACHE_DIR`, else `~/.cache/vera`) |
| `--no-cache` | neither read nor write it |
| `--cache-size=MiB` | its limit (default 1024). An entry unused for two weeks goes too |
| `--cache-stats` | hits and misses of this run, and what the folder holds |
| `--cache-verify` | compile everything again and compare; a difference is an error |
| `--codegen-units=N` | at most N pieces per compilation |

## Looking inside

These are for people who change VerA or want to see what it makes of a
source. `--dump=FORM` prints an intermediate form and stops: `tokens`, `pp`
(after preprocessing), `ast`, `flat` (an analog hierarchy flattened into one
module, as source text), `items`, `hir`, `consts` (the parameters and their
values), `elab` (the instances), `amir`, `kernel` (what the kernels compute,
and how often), `llvm` and `llvm-opt`. `--stop-after=STAGE` stops without
printing, `--passes`, `--dump-after` and `--verify-each` steer the passes of
the analog IR, `--time` and `--stats` measure an analog input, and
`--simd=SET` chooses the instructions that the compiler itself runs on.

`--dump=consts` is the one a model writer wants most: it shows each
parameter's value and range after every default and override.

## Editors

There is no language server. `--error-format=json` gives an editor the place
of every diagnostic and the text of every fix, and `--error-format=short` one
line each, in the `file:line:column:` form that most editors already parse.

## The full list

This is `vera --help`:

```console
{{#include ../examples/using/help.out}}
```
