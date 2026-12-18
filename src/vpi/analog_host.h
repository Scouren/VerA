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

namespace vams::vpi {

std::unique_ptr<RunObserver> makeAnalogHost();   // attaches itself to Vpi::get() in begin()

}  // namespace vams::vpi
