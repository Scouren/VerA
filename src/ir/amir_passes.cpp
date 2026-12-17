#include "amir_rebuild.h"

namespace vams {

// simplify: constant folding, algebraic identities and CSE. All of the logic lives in
// AmirBuilder::value(); re-emitting the module through it applies it everywhere.
void runSimplify(AmirModule& m, PassContext&) {
  rebuildAmir(m, [](AmirBuilder&, const AmirModule&, uint32_t, uint32_t, const std::vector<uint32_t>&) {});
}

// dce: drop pure instructions that no contribution, Jacobian entry or branch depends on.
void runDce(AmirModule& m, PassContext&) { ir::removeDeadCode(m.body, kAmirDialect); }

}  // namespace vams
