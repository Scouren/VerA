// Built-in functions (defs/builtins.def) and their compile-time lookup table.
#pragma once
#include "vams/base/language.h"
#include "vams/base/static_table.h"

namespace vams {

enum class Builtin : uint8_t {
#define BUILTIN(name, spelling, minArgs, maxArgs, cls, langs) name,
#include "vams/defs/builtins.def"
  Count_
};
enum class BuiltinClass : uint8_t { Math, AnalogOp, SysFunc };
struct BuiltinInfo {
  std::string_view name, spelling;
  uint8_t minArgs, maxArgs;
  BuiltinClass cls;
  uint8_t langs;
};
inline constexpr BuiltinInfo kBuiltins[] = {
#define BUILTIN(name, spelling, minArgs, maxArgs, cls, langs) {#name, spelling, minArgs, maxArgs, BuiltinClass::cls, langs},
#include "vams/defs/builtins.def"
};
constexpr size_t kNumBuiltins = static_cast<size_t>(Builtin::Count_);
constexpr const BuiltinInfo& info(Builtin b) { return kBuiltins[idx(b)]; }

namespace detail {
consteval std::array<StrEntry, kNumBuiltins> builtinEntries() {
  std::array<StrEntry, kNumBuiltins> a{};
  for (size_t i = 0; i < kNumBuiltins; ++i) a[i] = StrEntry{kBuiltins[i].spelling, static_cast<uint32_t>(i)};
  return a;
}
consteval bool builtinAritiesValid() {
  for (size_t i = 0; i < kNumBuiltins; ++i)
    if (kBuiltins[i].minArgs > kBuiltins[i].maxArgs || kBuiltins[i].maxArgs > 2) return false;   // IR Call has two operand slots
  return true;
}
}  // namespace detail
inline constexpr StaticStringMap<kNumBuiltins> kBuiltinMap{detail::builtinEntries()};   // sorted and de-duplicated at compile time
static_assert(detail::builtinAritiesValid(), "builtins.def: need minArgs <= maxArgs <= 2");

// Returns kNone32 when `name` is not a built-in.
constexpr uint32_t findBuiltin(std::string_view name) { return kBuiltinMap.find(name); }

// Value of a Math-class built-in. One implementation, shared by the constant evaluator,
// the AMIR simplifier and the AMIR interpreter, so all three always agree.
double evalBuiltin(Builtin b, double x, double y);

}  // namespace vams
