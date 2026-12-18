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
// An operation that can fail at run time (LRM 4.2.4 `%` by zero, 4.3.2 the domains of the
// math functions: vams_sys_domain_error) is kept even when nothing reads its value: the
// failure is its effect, in the interpreter (unoptimised AMIR) and in compiled code alike.
// Autodiff's tangent instructions never fail (they are not domain-checked).
static bool mayFail(const ir::Inst& in) {
  if (in.flags & ir::kTangent) return false;
  switch (static_cast<AOp>(in.op)) {
    case AOp::Mod:
    case AOp::Pow: return true;
    case AOp::Call:
    case AOp::CallN:
      switch (static_cast<Builtin>(in.a)) {
        case Builtin::Sqrt:
        case Builtin::Ln:
        case Builtin::Log:
        case Builtin::Ln1p:
        case Builtin::Pow:
        case Builtin::Asin:
        case Builtin::Acos:
        case Builtin::Acosh:
        case Builtin::Atanh: return true;
        default: return false;
      }
    default: return false;
  }
}
void runDce(AmirModule& m, PassContext&) {
  for (ir::Inst& in : m.body.insts)
    if (mayFail(in)) in.flags |= ir::kPinned;
  ir::removeDeadCode(m.body, kAmirDialect);
}

}  // namespace vams
