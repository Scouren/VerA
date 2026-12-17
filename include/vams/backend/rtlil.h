// Yosys RTLIL output for digital-only designs (--emit=rtlil): the synthesis hand-off.
//
// One RTLIL module per source module, written from DMIR (the processes) and HIR (what
// DMIR does not carry: instances, and the analog content that makes a module
// unsuitable). Either the whole design is written or nothing is: anything RTLIL cannot
// express is reported in `diags` (VA0903, or VA0902 for what is merely not done yet)
// and `out` is left untouched.
//
// What is emitted for each construct, the limits, and how it is tested:
// docs/notes/rtlil.md. The structural checker and evaluator for the emitted text:
// tools/rtlil_check.py.
#pragma once
#include <string>

#include "vams/diag/diagnostic.h"
#include "vams/ir/dmir.h"
#include "vams/sema/elaborate.h"

namespace vams {

// `dmir.modules` is parallel to `hir.modules` (it is empty for a Verilog-A input, which
// is refused). `elab` names the top module, which gets the `top` attribute.
void emitRtlil(const Hir& hir, const Dmir& dmir, const Elaboration& elab, const Ast& ast, const StringInterner& strings,
               DiagSink& diags, std::string& out);

}  // namespace vams
