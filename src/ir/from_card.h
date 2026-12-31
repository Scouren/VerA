#pragma once
#include "vams/ir/amir.h"

namespace vams {

// What the card alone decides, without a look at branches or variables in memory.
struct FromCard {
  const AmirModule& m;
  std::vector<int8_t> memo = std::vector<int8_t>(m.body.insts.size(), -1);
  bool operator()(uint32_t i) {
    if (i >= memo.size()) return false;
    if (memo[i] >= 0) return memo[i] != 0;
    memo[i] = 0;
    const ir::Inst& in = m.body.insts[i];
    const uint32_t traits = kAmirTraits[in.op];
    const AOp op = static_cast<AOp>(in.op);
    bool ok = op == AOp::Const || op == AOp::Param;
    if (op == AOp::SysQuery)
      ok = static_cast<Builtin>(in.a) == Builtin::Temperature || static_cast<Builtin>(in.a) == Builtin::Vt;
    else if (op == AOp::CallN) {
      ok = isPureMath(static_cast<Builtin>(in.a)) || static_cast<Builtin>(in.a) == Builtin::ParamGiven;
      for (uint32_t c = in.b; c != kNone32 && ok; c = m.body.insts[c].b)
        ok = m.body.insts[c].a == kNone32 || (*this)(m.body.insts[c].a);
    } else if (!ok && op != AOp::Phi && op != AOp::Potential && !(traits & (ir::kRoot | ir::kLeaf))) {
      ok = (!(traits & ir::kRefA) || in.a == kNone32 || (*this)(in.a)) &&
           (!(traits & ir::kRefB) || in.b == kNone32 || (*this)(in.b)) &&
           (!(traits & ir::kRefC) || in.c == kNone32 || (*this)(in.c));
    }
    memo[i] = ok;
    return ok;
  }
};

}  // namespace vams
