// Lowering: HIR -> AMIR, analog behaviour. Reads one HModule and writes one IR module, and
// touches no shared mutable state, so the driver runs it for all modules in parallel. (Digital
// behaviour is elaborated and bound by src/elab and src/run.)
#pragma once
#include "vams/ir/amir.h"

namespace vams {

// `paramSetup`: make AmirModule::setup too. Only a run and machine code need it.
void lowerModuleToAmir(const HModule& h, const Ast& ast, const InternPool& pool, const StringInterner& strings,
                       DiagSink& diags, AmirModule& out, bool paramSetup);

}  // namespace vams
