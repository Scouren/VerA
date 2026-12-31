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
#include <span>
#include <vector>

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
// `analyses`: how many analyses the run makes, one after the other: cbEndOfCompile and
// cbStartOfSimulation come with the first, cbEndOfSimulation after the last.
std::unique_ptr<RunObserver> makeAnalogHost(const Compilation& c, size_t top, AmirDevice* device,
                                            int analyses = 1);  // attaches itself to Vpi::get() in begin()

// The host of a mixed-signal run (mixed_host.cpp): the analog host of `top` and the digital
// simulator's host of each analysis's digital half, as one. It is Vpi::get()'s host from
// its construction to its destruction; the mixed runner feeds it as its RunObserver.
std::unique_ptr<RunObserver> makeMixedHost(const Compilation& c, size_t top, AmirDevice* device);

// The testbench a VPI application's banner gives an analog run (`vera --vpi-testbench`):
// its ` *! ` lines as `//!` directives. The banner forms of the suite's VPI applications
// (VerA 0.23's) become the reference runner's: `*! analysis op` a solved operating point,
// `*! analysis tran <start> <stop> [<max step>]` a solved transient on a grid of
// <max step> (default (stop - start)/50), `*! analysis ac <fstart> <fstop> <points>`
// an ac analysis. `design`, `expect`, `library`, `instances` and `external` are the
// harness's and are dropped. Empty: the banner has no testbench line. On an error
// `err` names the line.
std::string bannerTestbench(const std::string& app, std::string& err);
// The same, one testbench per `*! analysis` line, in order (each with the banner's other
// lines): a run of several analyses, one after the other, with one VPI host.
std::vector<std::string> bannerTestbenches(const std::string& app, std::string& err);

// `*! external <tran|ac|op> <time> <step> <frequency>` (VerA 0.23's harness): a host that solves
// nothing and only calls every analog system task and function call once per point, at
// that point's time, step and frequency; a quantity then reads as no solution (12.10,
// code NOSOLUTION). The points of the banner, in order.
struct ExternalPoint {
  AnalysisKind analysis = AnalysisKind::Tran;
  double time = 0.0, dt = 0.0, freq = 0.0;
};
std::vector<ExternalPoint> bannerExternalPoints(const std::string& app, std::string& err);
// `*! library <design>` (a further design the host attaches, with its own calls and
// objects) and `*! instances <n>` (every call is called once per host instance, each
// instance's call its own object): the banner's, for an external host.
struct ExternalHost {
  std::vector<std::string> libraries;
  uint32_t instances = 1;
};
ExternalHost bannerExternalHost(const std::string& app, std::string& err);
std::string externalLibraryPath(const std::string& testbench,
                                const std::string& library);  // beside the application's source, or as it is written
// One design of an external run: its host (makeAnalogHost) and the analog call sites its
// compilation added, [firstSite, endSite).
struct ExternalLibrary {
  RunObserver* host = nullptr;
  std::span<const DeviceUnknown> unknowns;
  std::string module;
  uint32_t firstSite = 0, endSite = 0;
};
// Runs the points (the whole run: compile, the points, the end). Per point, each library
// in order and each of its instances in order; while a library's calls run, its host is
// Vpi::get()'s (its design is what the application sees). The first library's host makes
// the simulator actions (cbEndOfCompile, cbStartOfSimulation, cbEndOfSimulation).
void runExternalPoints(std::span<const ExternalLibrary> libs, uint32_t instances,
                       const std::vector<ExternalPoint>& points);

}  // namespace vams::vpi
