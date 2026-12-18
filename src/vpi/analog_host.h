// The analog runner as a VPI host (Verilog-AMS LRM 2023 clauses 11 and 12): the top
// module, its nets and branch flows as objects, vpi_get_analog_value, the analog time
// routines, the analysis properties of vpi_get_real, and the analog callbacks of 12.31.3
// (acbInitialStep, acbFinalStep, acbAbsTime, acbElapsedTime, acbAcceptedPoint), seen
// through the runner's RunObserver (sim/run_observer.h).
//
// What it does not do yet: analog system tasks and functions registered with
// vpi_register_analog_systf are kept, but an analog block cannot call one (analog
// semantic analysis has no rule for a user system function); acbConvergenceTest cannot
// reject a step (the reference runner has a fixed time grid); small-signal analyses
// report frequency 0.
#pragma once
#include <memory>
#include <string>

#include "vams/sim/run_observer.h"
#include "vpi.h"

namespace vams {
struct Compilation;
class AmirDevice;
}  // namespace vams

namespace vams::vpi {

// The host of an analog run of module `top` of `c` (the flat module of a hierarchy:
// c.flatInstances gives its instances). `device`, if given, is traced so the flows of
// branches without a flow unknown can be read.
std::unique_ptr<RunObserver> makeAnalogHost(const Compilation& c, size_t top, AmirDevice* device);   // attaches itself to Vpi::get() in begin()

// The host of a mixed-signal run (mixed_host.cpp): the analog host of `top` and the digital
// simulator's host of each analysis's digital half, as one. It is Vpi::get()'s host from
// its construction to its destruction; the mixed runner feeds it as its RunObserver.
std::unique_ptr<RunObserver> makeMixedHost(const Compilation& c, size_t top, AmirDevice* device);

// The testbench a VPI application's banner gives an analog run (`vamsc --vpi-testbench`):
// its ` *! ` lines as `//!` directives. The banner forms of the suite's VPI applications
// (VerA's) become the reference runner's: `*! analysis op` a solved operating point,
// `*! analysis tran <start> <stop> [<max step>]` a solved transient on a grid of
// <max step> (default (stop - start)/50), `*! analysis ac <fstart> <fstop> <points>`
// an ac analysis. `design`, `expect`, `library`, `instances` and `external` are the
// harness's and are dropped. Empty: the banner has no testbench line. On an error
// `err` names the line.
std::string bannerTestbench(const std::string& app, std::string& err);

}  // namespace vams::vpi
