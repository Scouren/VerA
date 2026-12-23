// Yosys RTLIL for a digital design (`--emit=rtlil`): the synthesis hand-off.
//
// The design is elaborated as `vamsc --run` elaborates it (src/elab, src/run); every module
// and parameter set is written as one RTLIL module of finished cells (src/rtlil/). What
// cannot be hardware is an error (VA1600) and nothing is written; what is left out or may
// differ from a simulation is a warning (VA1601 to VA1604). docs/notes/rtlil.md.
#pragma once
#include <string>

#include "vams/driver/options.h"

namespace vams {

// Text on `out`, or in `options.output`. Returns the exit status.
int emitRtlil(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal);

}  // namespace vams
