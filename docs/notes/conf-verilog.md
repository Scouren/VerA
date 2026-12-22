# IEEE 1364-2005 by clause (branch `conf-verilog`)

The findings are in `docs/conformance/ieee1364-audit.md`. What changed in the code, for who works on it next:

| what | where |
|---|---|
| module paths by bit: `PathRt::dstLo/dstWidth/full/srcTime`, pulses for each bit (`PathBit`), one event for the bits that move together (`Event::DrivePath`) | `Kernel::evalPath`, `sendDelayed`, `pathDelay`, `activePaths` in `src/dig/specify.cpp` |
| delays into input ports, by source: `ContAssign::loads` (SDF INTERCONNECT, PORT, NETDELAY; `vpiInterModPath`) | `Kernel::evalLoad`, `loadDelay` |
| a module path onto an inout port: what the module drives goes through a net of its own | `Sim::pathOntoInout`, `src/run/digital_elab.cpp` |
| SDF: one function an entry kind (`delayEntry`, `device`, `checkEntry`, `pulseEntry`, `labelEntry`), `splitPath` for single bits | `src/dig/sdf.cpp` |
| strengths through port connections: `passStrength`, `netBitStrength`; nets that may carry another strength than strong stay out of the static schedule (`Planner::findWeak`) | `src/dig/kernel.cpp`, `src/dig/plan.cpp` |
| sequential primitives step at each input change | `Kernel::udpInputs`, called from `notify` |
| instances are names of their scope before they are elaborated | `Elaborator::itemInstances`, `registerDefparams` |
| one element's share of a select or concatenation at an array of instances | `Sim::sliceLval` |
| the model of the standard: `Env` (values, expressions, statements), `program`, `Clocks`, `Races` | `tools/verilog_model.py`, run by `tools/digital_fuzz.py --kind` and by `check.sh` |

`VAMS_JOBS=1 ./check.sh --dev` builds with one job.
