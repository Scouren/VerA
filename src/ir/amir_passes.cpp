#include <array>

#include "amir_rebuild.h"

namespace vams {

// simplify: constant folding, algebraic identities and CSE. All of the logic lives in
// AmirBuilder::value(); re-emitting the module through it applies it everywhere. Every
// rewrite is exact (same bits as the interpreter for every input) unless the caller
// passes the fast-math permission in ctx.fp.
void runSimplify(AmirModule& m, PassContext& ctx) {
  rebuildAmir(m, kNothingAfter, kNoReplacement, ctx.fp);
}

// dce: drop pure instructions that no contribution, Jacobian entry or branch depends on.
// An operation that can fail at run time (LRM 4.2.4 `%` by zero, 4.3.2 the domains of the
// math functions: vams_sys_domain_error) is kept even when nothing reads its value: the
// failure is its effect, in the interpreter (unoptimised AMIR) and in compiled code alike.
// Autodiff's tangent instructions never fail (they are not domain-checked).
//
// kFails[op]: 1 = may fail, 2 = may fail if built-in `a` may (kBuiltinFails).
namespace {
constexpr auto kFails = [] {
  std::array<uint8_t, idx(AOp::Count_)> t{};
  t[idx(AOp::Mod)] = t[idx(AOp::Pow)] = 1;
  t[idx(AOp::Call)] = t[idx(AOp::CallN)] = 2;
  return t;
}();
constexpr auto kBuiltinFails = [] {
  std::array<uint8_t, 256> t{};
  for (Builtin b : {Builtin::Sqrt, Builtin::Ln, Builtin::Log, Builtin::Ln1p, Builtin::Pow, Builtin::Asin, Builtin::Acos,
                    Builtin::Acosh, Builtin::Atanh})
    t[idx(b)] = 2;
  return t;
}();
void pinFailing(ir::Body& body) {
  static_assert(ir::kPinned == 1);
  for (ir::Inst& in : body.insts) {
    uint32_t fails = kFails[in.op] & (1u | kBuiltinFails[in.a & 0xff]);
    in.flags |= static_cast<uint16_t>((fails != 0) & !(in.flags & ir::kTangent));
  }
}
}  // namespace

void runDce(AmirModule& m, PassContext&) {
  pinFailing(m.body);
  ir::removeDeadCode(m.body, kAmirDialect);
}

void runAutoDiff(AmirModule& m, PassContext& ctx) {
  AmirModule fresh;
  differentiate(m, fresh, ctx.fp);
  m.body = std::move(fresh.body);
  m.consts = std::move(fresh.consts);
}

void runDefaultPasses(AmirModule& m, PassContext& ctx) {
  runFoldBranches(m, ctx);
  static thread_local AmirModule work;  // its body and constant table: reused from module to module
  differentiate(m, work, ctx.fp);
  pinFailing(work.body);
  ir::removeDeadCode(work.body, kAmirDialect, m.body);
  m.consts.assign(work.consts.begin(), work.consts.end());
  constexpr size_t kKeptInsts = 1u << 16;  // one huge module does not hold its memory for the rest of the run
  if (work.body.insts.capacity() > kKeptInsts) work = AmirModule();
}

}  // namespace vams
