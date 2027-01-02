// What the two outputs of --emit=core share: the whole model (core.cpp) and a kernel of it by shape (core_kernel.cpp).
#pragma once
#include <array>
#include <format>
#include <map>

#include "core_limit.h"
#include "llvm_unit.h"

namespace vams::be {

// What a kernel has to know of its model's text.
struct CoreFacts {
  std::string made;  // the symbol only a text of this source by this compiler defines
  uint32_t words = 0, given = 0, temperature = 0, simparams = 0;  // the card's size, and where it has what (core.cpp)
  uint32_t fields = 1;                                            // of an instance, the multiplier first
  std::vector<std::string> fieldNames;                            // ... by which they are set
  std::vector<double> fieldValues;                                // ... before anybody does
  uint64_t seeds = 0;
  bool limits = false;
  std::vector<LimitStep> limitPlan;
  std::vector<uint32_t> nodeOf;  // per unknown: its net, or behind the nets the flow of a branch
  struct Generator {
    std::string name;
    uint8_t row, back;
    uint8_t kind;  // vams_core_generator.kind
    uint8_t first;
  };
  std::vector<Generator> generators;
  std::vector<uint32_t> cellOf;  // per state: its cell of the memory
  std::vector<double> state;     // its first value
  uint8_t returnRow = 255;       // vams_core_layout.return_row
  bool copies = true;            // ... .copies
  int remembers = 0;             // ... .remembers
  std::vector<std::string> unknownNames;
  std::array<uint32_t, 3> bounding{kNone32, kNone32, kNone32};        // boundingStates: by the number of a state
  std::vector<std::pair<uint32_t, uint32_t>> conductive, capacitive;  // the partials the model declares: row and column
  CoreAcross across;
};
// vams_core_layout.bounding_states.
inline std::string boundingText(const std::array<uint32_t, 3>& states) {
  auto field = [](uint32_t s) {
    return s < 255 ? s : 255;
  };
  return std::format("[3 x i8] [i8 {}, i8 {}, i8 {}]", field(states[0]), field(states[1]), field(states[2]));
}
// A unit for a machine nobody has: what every one can compile. (A Unit refers to its options and its target.)
struct CoreMachine {
  CodegenOptions options;
  TargetInfo target;
  CoreMachine(const CodegenOptions& o, const TargetInfo& host);
};
struct CoreUnit : private CoreMachine, Unit {
  CoreUnit(const CodegenOptions& o, const TargetInfo& host)
      : CoreMachine(o, host), Unit(CoreMachine::options, CoreMachine::target) {
    core = true;
  }
};
std::expected<CoreText, std::string> makeCore(const ModelInput& in, const StringInterner& strings,
                                              const CodegenOptions& options, const TargetInfo& host,
                                              const std::string& name, CoreFacts* facts);

// vams_core_layout.remembers of a module with that many states (core_remembers.cpp).
int remembers(const AmirModule& m, size_t states);

// The private constants of a text, `@core.<name>`.
struct CoreTables {
  std::string tables;
  uint32_t texts = 0;
  void table(std::string_view name, std::string_view constant);
  std::string text(std::string_view s);  // the address of a string of its own
};

// What `$simparam(name)` reads in a card before the simulator says otherwise; NaN: it has to say.
double simparamStandard(std::string_view name);

// core_text.cpp. `number`: a double as LLVM IR writes it, with its type.
std::string number(double v);
std::string arrayOf(std::string_view type, const std::vector<std::string>& elements);
template <class T>
std::string numbers(std::string_view type, const std::vector<T>& values) {
  std::vector<std::string> e;
  for (const T& v : values)
    if constexpr (std::is_same_v<T, double>)
      e.push_back(number(v));
    else
      e.push_back(std::format("{} {}", type, v));
  return arrayOf(type, e);
}
std::string coreFilled(std::string_view text, const std::map<std::string, std::string>& values);  // ${key}
std::string portableIr(std::string_view printed);
std::string mistakeInIr(const std::string& text);  // why it is no module on its own, or empty

}  // namespace vams::be
