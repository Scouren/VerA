# IEEE 1364-2005, second round (branch `conf-verilog2`)

The findings are in `docs/conformance/ieee1364-audit.md`. For the README and for who works on it next:

## Options

| option | meaning |
|---|---|
| `--libmap=<file>` | library map (13.2); `-incdir`, `include`, `...` and wildcards work |
| `--top=[lib.]cell[:config]` | a top cell or a configuration |
| `-L <lib>` | the search order of libraries (13.7.1), before the declaration order of the map |
| `-y <dir>`, `-v <file>`, `+libext+.v+.vg` | library files: their cells define what the sources do not, and are never top modules |
| `--license-library=<file>` | repeatable: the only libraries a license of a protected envelope (28.4.28) is asked of; without it the answer is "not licensed" |

## Where things are

| what | where |
|---|---|
| choice of a cell: instance clause, cell clause, inherited liblist, default | `src/elab/config.cpp` |
| library maps, `-y`/`-v` | `src/run/digital_libmap.cpp`; `digitalParseOptions` in `digital_run.cpp` (shared with `--emit=exe`) |
| licenses | `src/pp/protect_license.cpp` |
| Annex C tasks | `src/dig/annexc.cpp`; which take what: `checkSystemCall` in `src/elab/systf_check.cpp` |
| `$reset`: `Kernel::resetRun` ends the run, its host starts another (`simulateDigital`, `runProgram` in `runtime/vams_dig_program.cpp`), `Kernel::continueFrom` hands over count, value and log. `vpi_control(vpiReset)` is the same | `restartable` is false where no host does it (mixed-signal runs, library models) |
| the log file (`$log`, mcd 4 of the VPI) | `sim::FileTable::startLog`, `toLog` |
| Annex D: marks of the token stream, `Scope::delayMode/triregStrength/decayTime`, `Sim::delayExprs` | `kOneTick` as a delay is one simulation time unit whatever the module's precision |
| module path on the port's own net | `Sim::pathOntoPort`: only where something reads the port, a dump or an application may look; else the delay stays on the connection, one assignment less |
| SDF conditions: `1`, `1'b1`, `'b1` are one | `Kernel::normalCondition` |

## Choices

* `` `delay_mode_* ``: path: a module with a module path has no delays of gates, assignments and nets; distributed:
  no module paths; unit, zero: neither paths nor timing checks, a delay that is not 0 is one simulation time unit,
  or 0. The decay time of a trireg net stays in every mode. Procedural delays are never touched.
* `` `default_trireg_strength ``: 0 to 83 is small, to 166 medium, above it large.
* `$list` does not show the text of a protected envelope.
* Paths in `//@ args:` of a test are written from the root of the tree; `vamsc-test --exe-vs-run` resolves them.
