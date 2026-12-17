// Lowering: HIR -> the two mid-level IRs. Analog behaviour goes to AMIR, digital
// processes to DMIR. Both functions read one HModule and write one IR module, and touch
// no shared mutable state, so the driver runs them for all modules in parallel.
#pragma once
#include "vams/ir/amir.h"
#include "vams/ir/dmir.h"

namespace vams {

void lowerModuleToAmir(const HModule& h, const Ast& ast, const InternPool& pool, const StringInterner& strings, DiagSink& diags, AmirModule& out);
void lowerModuleToDmir(const HModule& h, const Ast& ast, const InternPool& pool, DiagSink& diags, DmirModule& out);

}  // namespace vams
