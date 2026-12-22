// Verilog designs the digital simulator is measured on (digital_sources.cpp).
#pragma once
#include <string>

namespace vams::bench {
// `dig-<kind>:N:CYCLES` (kind: lfsr, cpu, fifo, gates, small, soc; obs-<kind> and drv-<kind>: a bench that reads its
// output, and drives an input, every cycle). Empty: no such kind.
std::string digitalSource(const std::string& spec);
}  // namespace vams::bench
