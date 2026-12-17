#include "vams/sema/builtins.h"

#include <cmath>

namespace vams {

// EXTEND(builtin): the value of a new Math built-in goes here. The switch is exhaustive
// (-Werror=switch), so a new row in builtins.def does not compile until it is handled.
double evalBuiltin(Builtin b, double x, double y) {
  switch (b) {
    case Builtin::Sin: return std::sin(x);
    case Builtin::Cos: return std::cos(x);
    case Builtin::Tan: return std::tan(x);
    case Builtin::Tanh: return std::tanh(x);
    case Builtin::Atan: return std::atan(x);
    case Builtin::Exp: return std::exp(x);
    case Builtin::Limexp: return std::exp(x);   // EXTEND: convergence limiting is a simulator-side concern
    case Builtin::Ln: return std::log(x);
    case Builtin::Log: return std::log10(x);
    case Builtin::Sqrt: return std::sqrt(x);
    case Builtin::Abs: return std::fabs(x);
    case Builtin::Pow: return std::pow(x, y);
    case Builtin::Min: return x < y ? x : y;
    case Builtin::Max: return x > y ? x : y;
    // Not Math-class: these have no compile-time value.
    case Builtin::Ddt:
    case Builtin::Idt:
    case Builtin::Temperature:
    case Builtin::Vt:
    case Builtin::Abstime:
    case Builtin::Count_:
      return 0.0;
  }
  return 0.0;
}

}  // namespace vams
