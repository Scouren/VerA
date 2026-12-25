// The generated sources of the benchmark, the speed gate and the measurements in docs/notes.
#pragma once
#include <string>

namespace vams::bench {

std::string modelsSource(size_t lines);               // many small compact models, about `lines` lines
std::string ladderSource(size_t cells);               // an RC-diode ladder: one module flattened from `cells` instances
std::string generateSource(size_t steps);             // ... of 2 * steps instances made by a generate loop
std::string treeSource(size_t fan, size_t depth);     // ... of fan^depth instances, `depth` levels of hierarchy
std::string spiceSource(size_t cells);                // ... from a `//! spice` netlist: subcircuits and model cards
std::string wideSource(size_t n);                     // one module of n parameters, variables and conditionals
std::string mixedSource(size_t pairs);                // inverters on a clock driving analog loads through connect modules
// Designs of n equal parts, each of a shape some step was once quadratic for: "conditions" (`if`s, variables and a ddt()
// in every instance), "sources" (0 V sources that join cells), "array" (one array of instances), "tops" (top-level modules).
std::string scaleSource(const std::string& shape, size_t n);
std::string runSource(size_t points);                 // an analog testbench: a transient of that many points
std::string lfsrSource(size_t n, size_t cycles);      // n 32-bit LFSRs on one clock for `cycles` cycles (the digital kernel)
std::string stagesSource(size_t n);                   // n registers in a row (digital elaboration)

}  // namespace vams::bench
