#pragma once
#include "vams/ir/amir.h"
#include "vams/sema/builtins.h"
#include "vams_sim.h"

namespace vams {

// The operations whose operands have a domain (LRM 4.2.4, 4.3.2).
inline bool domainFn(Builtin bi, uint32_t& fn) {
  switch (bi) {
    case Builtin::Sqrt: fn = VAMS_DOMAIN_SQRT; return true;
    case Builtin::Ln: fn = VAMS_DOMAIN_LN; return true;
    case Builtin::Log: fn = VAMS_DOMAIN_LOG; return true;
    case Builtin::Ln1p: fn = VAMS_DOMAIN_LN1P; return true;
    case Builtin::Pow: fn = VAMS_DOMAIN_POW; return true;
    case Builtin::Asin: fn = VAMS_DOMAIN_ASIN; return true;
    case Builtin::Acos: fn = VAMS_DOMAIN_ACOS; return true;
    case Builtin::Acosh: fn = VAMS_DOMAIN_ACOSH; return true;
    case Builtin::Atanh: fn = VAMS_DOMAIN_ATANH; return true;
    case Builtin::KnownBits: fn = VAMS_DOMAIN_UNKNOWN; return true;
    default: return false;
  }
}
inline bool domainChecked(const ir::Inst& in) {
  uint32_t fn;
  if (in.flags & ir::kTangent) return false;
  switch (static_cast<AOp>(in.op)) {
    case AOp::Mod:
    case AOp::Pow: return true;
    case AOp::Call: return domainFn(static_cast<Builtin>(in.a), fn);
    case AOp::CallN: return isPureMath(static_cast<Builtin>(in.a)) && domainFn(static_cast<Builtin>(in.a), fn);
    default: return false;
  }
}

}  // namespace vams
