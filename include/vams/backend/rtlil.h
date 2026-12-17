// Yosys RTLIL output for digital-only designs (--emit=rtlil): the synthesis hand-off.
// Text is appended to `out`; anything that cannot be expressed is reported in `diags`.
#pragma once
#include <string>

#include "vams/diag/diagnostic.h"
#include "vams/ir/dmir.h"

namespace vams {

void emitRtlil(const Dmir& dmir, const StringInterner& strings, DiagSink& diags, std::string& out);

}  // namespace vams
