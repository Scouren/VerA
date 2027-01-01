// Built-in functions (defs/builtins.def) and their compile-time lookup table.
#pragma once
#include <limits>
#include <span>

#include "vams/base/language.h"
#include "vams/base/static_table.h"

namespace vams {

enum class Builtin : uint8_t {
#define BUILTIN(name, spelling, minArgs, maxArgs, cls, langs) name,
#include "vams/defs/builtins.def"
  Count_
};
enum class BuiltinClass : uint8_t { Math, MathN, AnalogOp, SysFunc, Event, Noise, Impure };
struct BuiltinInfo {
  std::string_view name, spelling;
  uint8_t minArgs, maxArgs;
  BuiltinClass cls;
  uint8_t langs;
};
inline constexpr BuiltinInfo kBuiltins[] = {
#define BUILTIN(name, spelling, minArgs, maxArgs, cls, langs) \
  {#name, spelling, minArgs, maxArgs, BuiltinClass::cls, langs},
#include "vams/defs/builtins.def"
};
constexpr size_t kNumBuiltins = static_cast<size_t>(Builtin::Count_);
constexpr const BuiltinInfo& info(Builtin b) {
  return kBuiltins[idx(b)];
}

namespace detail {
consteval std::array<StrEntry, kNumBuiltins> builtinEntries() {
  std::array<StrEntry, kNumBuiltins> a{};
  for (size_t i = 0; i < kNumBuiltins; ++i) a[i] = StrEntry{kBuiltins[i].spelling, static_cast<uint32_t>(i)};
  return a;
}
consteval bool builtinAritiesValid() {
  for (size_t i = 0; i < kNumBuiltins; ++i) {
    if (kBuiltins[i].minArgs > kBuiltins[i].maxArgs) return false;
    if (kBuiltins[i].cls == BuiltinClass::Math && kBuiltins[i].maxArgs > 2)
      return false;  // the AMIR `call` has two operand slots
  }
  return true;
}
}  // namespace detail
inline constexpr StaticStringMap<kNumBuiltins> kBuiltinMap{
    detail::builtinEntries()};  // sorted and de-duplicated at compile time
static_assert(detail::builtinAritiesValid(),
              "builtins.def: need minArgs <= maxArgs, and at most 2 arguments for class Math");

// Returns kNone32 when `name` is not a built-in.
constexpr uint32_t findBuiltin(std::string_view name) {
  return kBuiltinMap.find(name);
}

// The system-function spelling of a mathematical function (LRM 4.3.1, 4.3.2: `$sin`,
// `$log10`, `$pow`, ...): the built-in it names, or kNone32. `$limexp` is not one
// (the Verilog-A 1.0 name no longer exists).
constexpr uint32_t findMathAlias(std::string_view name) {
  if (name.size() < 2 || name[0] != '$' || name == "$limexp") return kNone32;
  if (name == "$log10") return findBuiltin("log");
  uint32_t b = findBuiltin(name.substr(1));
  if (b == kNone32 || name == "$log") return kNone32;
  return kBuiltins[b].cls == BuiltinClass::Math ||
                 (kBuiltins[b].cls == BuiltinClass::MathN && kBuiltins[b].spelling[0] != '$')
             ? b
             : kNone32;
}
constexpr bool isZiFilter(Builtin b) {
  return b == Builtin::ZiZp || b == Builtin::ZiZd || b == Builtin::ZiNp || b == Builtin::ZiNd;
}
constexpr bool isPureMath(Builtin b) {
  return info(b).cls == BuiltinClass::Math || info(b).cls == BuiltinClass::MathN;
}

// Value of a Math-class built-in. One implementation, shared by the constant evaluator,
// the AMIR simplifier and the AMIR interpreter, so all three always agree.
double evalBuiltin(Builtin b, double x, double y);
// Value of a Math or MathN built-in on any number of arguments (the same definition).
double evalBuiltinN(Builtin b, std::span<const double> args);
// Partial derivatives of a Math or MathN built-in at `args`, where v is its value there.
// Written independently of builtinDerivative in src/ir/autodiff.cpp on purpose: the
// reference interpreter uses this one, and the two are compared.
void builtinPartials(Builtin b, std::span<const double> args, double v, std::span<double> partials);
// d pow(x, y) / dx where v = pow(x, y): one call of pow, not two (it is the dearest function of a compact
// model). At x == 0, where y v / x is 0 / 0, the limit of y pow(0, y - 1). The interpreter and the kernels
// (src/backend/kernel/arithmetic.cpp powSlope) compute exactly this; autodiff.cpp has it with 0 for an infinite slope.
inline double powSlope(double x, double y, double v) {
  if (y == 2.0) return y * x;
  if (x != 0.0) return y * v / x;
  return y == 1.0 ? 1.0 : y < 1.0 && y != 0.0 ? std::numeric_limits<double>::infinity() : 0.0;
}

// How sema types a call (src/sema/builtins.cpp, builtinSignature).
enum class ArgKind : uint8_t {
  Real,          // converted to real
  Integer,       // converted to integer
  String,        // a string expression
  Literal,       // a string literal (ac_stim's analysis name, LRM A.8.2)
  Tolerance,     // a constant real, or the name of a nature (its abstol): ddt, idt, idtmod (LRM 4.5.4)
  Seed,          // an integer seed, inout when it is a variable: $random, $rdist_* (LRM 9.13)
  Any,           // a number or a string, as written
  Param,         // the name of a parameter ($param_given)
  Port,          // the name of a port ($port_connected)
  Access,        // a branch access: V(a,b), I(a,b), V(a) (ddx, $limit)
  Output,        // a variable the call assigns ($sscanf, $fscanf)
  OutputString,  // a string variable the call assigns ($fgets, $ferror)
};
// Kind of argument `index` of built-in `b`.
ArgKind builtinArgKind(Builtin b, size_t index);
// The position of the type string ("global" / "instance", LRM 9.13) of $arandom, $rdist_*
// and $dist_*; SIZE_MAX for other built-ins.
size_t randomTypeArg(Builtin b);
// Is the result an integer (events, queries) rather than a real?
bool builtinReturnsInteger(Builtin b);
// Does the call assign this argument (so it is not part of the values passed in)?
constexpr bool isOutput(ArgKind k) {
  return k == ArgKind::Output || k == ArgKind::OutputString;
}

}  // namespace vams
