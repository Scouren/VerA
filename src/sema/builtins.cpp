#include "vams/sema/builtins.h"

#include <cmath>
#include <cstdint>

#include "vams_gm.h"

namespace vams {

// EXTEND(builtin): the value of a new Math built-in goes here. The switch is exhaustive
// over the Math rows (-Werror=switch), so a new one does not compile until it is handled.
double evalBuiltin(Builtin b, double x, double y) {
  switch (b) {
    case Builtin::Sin: return vams_gm_sin(x);
    case Builtin::Cos: return vams_gm_cos(x);
    case Builtin::Tan: return vams_gm_tan(x);
    case Builtin::Tanh: return vams_gm_tanh(x);
    case Builtin::Atan: return vams_gm_atan(x);
    case Builtin::Exp: return vams_gm_exp(x);
    case Builtin::Limexp: return vams_gm_exp(x);  // EXTEND: convergence limiting is a simulator-side concern
    case Builtin::Ln: return vams_gm_log(x);
    case Builtin::Log: return vams_gm_log10(x);
    case Builtin::Sqrt: return std::sqrt(x);
    case Builtin::Abs: return std::fabs(x);
    case Builtin::Pow: return vams_gm_pow(x, y);
    case Builtin::Min: return x < y ? x : y;
    case Builtin::Max:
      return x > y ? x : y;
      // Not Math-class: MathN functions are evaluated by evalBuiltinN; the rest have no
      // compile-time value.
#include "vams/sema/builtin_non_math_cases.inc"
      break;
  }
  if (info(b).cls == BuiltinClass::MathN) {
    double args[2] = {x, y};
    return evalBuiltinN(b, std::span<const double>(args, info(b).maxArgs < 2 ? 1 : 2));
  }
  return 0.0;
}

// EXTEND(builtin): the value of a new MathN built-in.
double evalBuiltinN(Builtin b, std::span<const double> a) {
  auto arg = [&](size_t i) {
    return i < a.size() ? a[i] : 0.0;
  };
  double x = arg(0), y = arg(1);
  switch (b) {
    case Builtin::Sinh: return vams_gm_sinh(x);
    case Builtin::Cosh: return vams_gm_cosh(x);
    case Builtin::Asin: return vams_gm_asin(x);
    case Builtin::Acos: return vams_gm_acos(x);
    case Builtin::Atan2: return vams_gm_atan2(x, y);
    case Builtin::Hypot: return vams_gm_hypot(x, y);
    case Builtin::Asinh: return vams_gm_asinh(x);
    case Builtin::Acosh: return vams_gm_acosh(x);
    case Builtin::Atanh: return vams_gm_atanh(x);
    case Builtin::Floor: return std::floor(x);
    case Builtin::Ceil: return std::ceil(x);
    case Builtin::Ln1p: return vams_gm_log1p(x);
    case Builtin::Expm1: return vams_gm_expm1(x);
    case Builtin::Clog2: {  // LRM 9.14 / 1364 17.11.1: ceil(log2(n)), 0 for n = 0 and n = 1; the argument is unsigned
      // Sema passes an argument wider than 32 bits as two integers: its low and its high half.
      auto half = [](double v) {
        return static_cast<uint64_t>(static_cast<uint32_t>(static_cast<int64_t>(v)));
      };
      uint64_t n = half(y) << 32 | half(x);
      unsigned r = 0;
      for (uint64_t v = n > 0 ? n - 1 : 0; v > 0; v >>= 1) ++r;
      return static_cast<double>(r);
    }
    case Builtin::Rtoi: return std::trunc(x);  // LRM 9.3: truncation, not rounding
    case Builtin::Itor: return x;
    case Builtin::KnownBits: return x;
    default: return info(b).cls == BuiltinClass::Math ? evalBuiltin(b, x, y) : 0.0;
  }
}

// EXTEND(builtin): the derivative the reference interpreter uses for a Math or MathN row.
void builtinPartials(Builtin b, std::span<const double> a, double v, std::span<double> d) {
  for (double& p : d) p = 0.0;
  auto arg = [&](size_t i) {
    return i < a.size() ? a[i] : 0.0;
  };
  double x = arg(0), y = arg(1);
  double dx = 0.0, dy = 0.0;
  switch (b) {
    case Builtin::Sin: dx = vams_gm_cos(x); break;
    case Builtin::Cos: dx = -vams_gm_sin(x); break;
    case Builtin::Tan: dx = 1.0 + v * v; break;
    case Builtin::Tanh: dx = 1.0 - v * v; break;
    case Builtin::Atan: dx = 1.0 / (1.0 + x * x); break;
    case Builtin::Exp:
    case Builtin::Limexp: dx = v; break;
    case Builtin::Ln: dx = 1.0 / x; break;
    case Builtin::Log: dx = 1.0 / (x * vams_gm_log(10.0)); break;
    case Builtin::Sqrt: dx = 0.5 / v; break;
    case Builtin::Abs: dx = x > 0.0 ? 1.0 : -1.0; break;  // abs(x) = x > 0 ? x : -x: the -x arm at zero
    case Builtin::Pow:
      dx = powSlope(x, y, v);
      dy = x > 0.0 ? v * vams_gm_log(x) : 0.0;
      break;
    case Builtin::Min:
      dx = x < y ? 1.0 : 0.0;
      dy = 1.0 - dx;
      break;
    case Builtin::Max:
      dx = x > y ? 1.0 : 0.0;
      dy = 1.0 - dx;
      break;
    case Builtin::Sinh: dx = vams_gm_cosh(x); break;
    case Builtin::Cosh: dx = vams_gm_sinh(x); break;
    case Builtin::Asin: dx = 1.0 / std::sqrt(1.0 - x * x); break;
    case Builtin::Acos: dx = -1.0 / std::sqrt(1.0 - x * x); break;
    case Builtin::Atan2:  // atan2(x, y): the angle of the point (y, x)
      dx = y / (x * x + y * y);
      dy = -x / (x * x + y * y);
      break;
    case Builtin::Hypot:
      dx = v != 0.0 ? x / v : 0.0;
      dy = v != 0.0 ? y / v : 0.0;
      break;
    case Builtin::Asinh: dx = 1.0 / vams_gm_hypot(x, 1.0); break;  // no overflow of x * x
    case Builtin::Acosh: dx = 1.0 / (std::sqrt(x - 1.0) * std::sqrt(x + 1.0)); break;
    case Builtin::Atanh: dx = 1.0 / (1.0 - x * x); break;
    case Builtin::Ln1p: dx = 1.0 / (1.0 + x); break;
    case Builtin::Expm1: dx = v + 1.0; break;
    case Builtin::Itor: dx = 1.0; break;
    default: break;  // piecewise constant (floor, ceil, $rtoi, $clog2) or not a function of reals
  }
  if (!d.empty()) d[0] = dx;
  if (d.size() > 1) d[1] = dy;
}

// EXTEND(builtin): how the arguments of a new built-in are typed, when not all are reals.
ArgKind builtinArgKind(Builtin b, size_t index) {
  switch (b) {
    case Builtin::Clog2: return ArgKind::Integer;
    case Builtin::Itor: return ArgKind::Integer;
    case Builtin::KnownBits: return ArgKind::Integer;
    case Builtin::Ddx: return index == 1 ? ArgKind::Access : ArgKind::Real;
    case Builtin::Ddt: return index == 1 ? ArgKind::Tolerance : ArgKind::Real;
    case Builtin::Idt: return index == 3 ? ArgKind::Tolerance : ArgKind::Real;
    case Builtin::Idtmod: return index == 4 ? ArgKind::Tolerance : ArgKind::Real;
    case Builtin::Limit: return index == 0 ? ArgKind::Access : ArgKind::Any;
    case Builtin::InitialStep:
    case Builtin::FinalStep:
    case Builtin::Analysis: return ArgKind::String;
    case Builtin::Cross: return index == 1 || index == 4 ? ArgKind::Integer : ArgKind::Real;
    case Builtin::Above:
    case Builtin::Timer: return index == 3 ? ArgKind::Integer : ArgKind::Real;
    case Builtin::LastCrossing: return index == 1 ? ArgKind::Integer : ArgKind::Real;
    case Builtin::WhiteNoise: return index == 1 ? ArgKind::String : ArgKind::Real;
    case Builtin::FlickerNoise: return index == 2 ? ArgKind::String : ArgKind::Real;
    case Builtin::AcStim: return index == 0 ? ArgKind::Literal : ArgKind::Real;
    case Builtin::Simparam: return index == 0 ? ArgKind::String : ArgKind::Real;
    case Builtin::SimparamStr: return ArgKind::String;
    case Builtin::ParamGiven: return ArgKind::Param;
    case Builtin::SFormat: return index == 0 ? ArgKind::String : ArgKind::Any;
    case Builtin::SWrite:
    case Builtin::TableModel:
    case Builtin::StrRepeat: return ArgKind::Any;
    case Builtin::SScanf: return index < 2 ? ArgKind::String : ArgKind::Output;
    case Builtin::Fscanf: return index == 0 ? ArgKind::Integer : index == 1 ? ArgKind::String : ArgKind::Output;
    case Builtin::Fopen: return ArgKind::String;
    case Builtin::Fgets: return index == 0 ? ArgKind::OutputString : ArgKind::Integer;
    case Builtin::Ferror: return index == 0 ? ArgKind::Integer : ArgKind::OutputString;
    case Builtin::Feof:
    case Builtin::Ftell:
    case Builtin::Fseek:
    case Builtin::Rewind:
    case Builtin::ScanItem: return ArgKind::Integer;
    case Builtin::Random:
    case Builtin::Arandom: return index == 0 ? ArgKind::Seed : ArgKind::Any;
    case Builtin::RdistUniform:
    case Builtin::RdistNormal:
    case Builtin::RdistExponential:
    case Builtin::RdistPoisson:
    case Builtin::RdistChiSquare:
    case Builtin::RdistT:
    case Builtin::RdistErlang:
    case Builtin::DistUniform:
    case Builtin::DistNormal:
    case Builtin::DistExponential:
    case Builtin::DistPoisson:
    case Builtin::DistChiSquare:
    case Builtin::DistT:
    case Builtin::DistErlang:
      return index == 0 ? ArgKind::Seed : index == randomTypeArg(b) ? ArgKind::Any : ArgKind::Real;
    case Builtin::PortConnected: return ArgKind::Port;
    case Builtin::TestPlusargs: return ArgKind::String;
    case Builtin::ValuePlusargs: return index == 0 ? ArgKind::String : ArgKind::Output;
    default: return ArgKind::Real;
  }
}

size_t randomTypeArg(Builtin b) {
  switch (b) {
    case Builtin::Arandom: return 1;
    case Builtin::RdistExponential:
    case Builtin::RdistPoisson:
    case Builtin::RdistChiSquare:
    case Builtin::RdistT:
    case Builtin::DistExponential:
    case Builtin::DistPoisson:
    case Builtin::DistChiSquare:
    case Builtin::DistT: return 2;
    case Builtin::RdistUniform:
    case Builtin::RdistNormal:
    case Builtin::RdistErlang:
    case Builtin::DistUniform:
    case Builtin::DistNormal:
    case Builtin::DistErlang: return 3;
    default: return SIZE_MAX;
  }
}

bool builtinReturnsInteger(Builtin b) {
  switch (b) {
    case Builtin::AnalogNodeAlias:
    case Builtin::AnalogPortAlias:
    case Builtin::Clog2:
    case Builtin::Rtoi:
    case Builtin::KnownBits:
    case Builtin::Analysis:
    case Builtin::ParamGiven:
    case Builtin::PortConnected:
    case Builtin::InitialStep:
    case Builtin::FinalStep:
    case Builtin::Cross:
    case Builtin::Above:
    case Builtin::Timer:
    case Builtin::Absdelta:
    case Builtin::SScanf:
    case Builtin::Fopen:
    case Builtin::Fgets:
    case Builtin::Fscanf:
    case Builtin::Feof:
    case Builtin::Ftell:
    case Builtin::Fseek:
    case Builtin::Rewind:
    case Builtin::Ferror:
    case Builtin::Random:
    case Builtin::Arandom:
    case Builtin::DistUniform:
    case Builtin::DistNormal:
    case Builtin::DistExponential:
    case Builtin::DistPoisson:
    case Builtin::DistChiSquare:
    case Builtin::DistT:
    case Builtin::DistErlang:
    case Builtin::TestPlusargs:
    case Builtin::ValuePlusargs: return true;
    default: return false;
  }
}

}  // namespace vams
