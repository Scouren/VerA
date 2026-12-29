# The files of src/elab, src/run and src/vpi (for README.md)

`elab/elaborator.h`, `run/digital_sim.h`, `run/digital_vpi.h` and `vpi/analog_host_impl.h` each list which file defines
which members. Pointers of README.md that move:

| in README.md | now |
|---|---|
| declarations, hierarchy, parameters, generate: `src/elab/elaborate.cpp` | `elaborate.cpp` is the walk from the top; `declarations.cpp`, `parameters.cpp`, `instances.cpp`, `generate.cpp`, `names.cpp` are its steps |
| expressions: `src/elab/bind.cpp` | the walk and the sizes; names and selects: `bind_names.cpp`; operators, `{}`, `{{}}`: `bind_operators.cpp`; calls: `bind_calls.cpp` |
| a statement: `src/run/digital_stmt.cpp` | the same; gates, switches and UDPs: `digital_gates.cpp`; port connections: `digital_ports.cpp` |
| timing checks: `src/run/digital_specify.cpp` | `digital_timing_checks.cpp`; module paths stay |
| the C entry points: `src/vpi/vpi.cpp` | `vpi_routines.cpp`; `vpi.cpp` keeps the state behind them (handles, callbacks, iterators, applications), `vpi_names.cpp` the names of types and properties |
| the digital object model: `src/run/digital_vpi.cpp` | class `Sim::VpiHost` in `digital_vpi.h`; one file per subject, `digital_vpi_*.cpp` |
| the analog object model: `src/vpi/analog_host.cpp` | class in `analog_host_impl.h`; `analog_*.cpp`; the banner: `analog_banner.cpp` |

## How many implementations of VPI

The routines, their argument checks, `vpi_chk_error`, iterators, callback records and released handles exist once
(`src/vpi/vpi*.cpp`). The object model exists twice, because two different designs are described: the digital host reads
the elaborated Verilog design and serves `--run` and compiled programs alike; the analog host reads the flattened analog
design. A mixed run composes the two and has no rules of its own.

## Rules that are easy to break

* A handle's `kind` says what its numbers mean. Only `isObject(h)` handles index `Design::objects`; bits, words
  selected by a variable and port bits do not.
* A target (`LVal`) of a bit, an indexed part or an array element holds the *expression* of its index: its place is what
  `Kernel::resolveLval` says (`VpiHost::lvalParts`), in the range of the name it is written with, which may run against
  that of a net joined to it through a port.
* `abs`, `min` and `max` of Verilog-AMS are functions: an argument that contains a call is evaluated once (`Sys::Abs`).
* A walk over a design asks for everything once per scope and per net: use the tables of `digital_vpi_index.cpp`, not a
  loop over all objects.
* An expression that acts when it is read (`$random`, `$fscanf`, a function that writes) cannot be watched by a
  value-change callback (`elab::actsOnCall`): the simulator would change the design by looking at it.
* `vpiReset` ends the handles of expressions the application had bound (`Vpi::forget`); handles of declared objects stay.
* Of several defparams for one parameter the last in the source text wins (IEEE 1364-2005 12.2.1), not the last one the
  walk reaches. A defparam whose target was elaborated before it is met is settled on the side first
  (`Elaborator::settledDefparams`).
