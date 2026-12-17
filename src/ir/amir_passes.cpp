#include "amir_rebuild.h"

namespace vams {

// simplify: constant folding, algebraic identities and CSE. All of the logic lives in
// AmirBuilder::value(); re-emitting the module through it applies it everywhere. Every
// rewrite is exact (same bits as the interpreter for every input) unless the caller
// passes the fast-math permission in ctx.fp.
void runSimplify(AmirModule& m, PassContext& ctx) {
  rebuildAmir(m, [](AmirBuilder&, const AmirModule&, uint32_t, uint32_t, const std::vector<uint32_t>&) {}, ctx.fp);
}

// dce: drop pure instructions that no contribution, Jacobian entry or branch depends on.
void runDce(AmirModule& m, PassContext&) { ir::removeDeadCode(m.body, kAmirDialect); }

}  // namespace vams
