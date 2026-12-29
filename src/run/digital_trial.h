// The compiler's look at a design by running it for a moment (digital_trial.cpp).
#pragma once
#include <memory>

#include "digital_sim.h"
#include "vams/dig/trial.h"

namespace vams::dig {
// Null: it does not elaborate alone, or it is too large to be looked at.
std::unique_ptr<TrialRun> tryDesign(const Ast& ast, const TokenStream& ts, const SourceManager& sm,
                                    StringInterner& strings, const TokenValues& tokenValues,
                                    const DigitalRunOptions& options, const elab::Options& eo);
}  // namespace vams::dig
