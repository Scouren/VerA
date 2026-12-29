// System tasks (defs/systasks.def) and their compile-time lookup table. A task enable
// `$name(args);` resolves to a SysTask id in sema; the id is what the HIR statement and
// the AMIR effect instruction carry.
#pragma once
#include "vams/base/language.h"
#include "vams/base/static_table.h"

namespace vams {

enum class SysTask : uint8_t {
#define SYSTASK(name, spelling, minArgs, maxArgs, kind, radix, context) name,
#include "vams/defs/systasks.def"
  Count_
};
enum class SysTaskKind : uint8_t { Display, Severity, Control, Solver, FileDisplay, FileControl };
// Where LRM 9.2 allows a task: in analog blocks, in digital processes, or in both.
enum class SysTaskContext : uint8_t { Both, Analog, Digital };
struct SysTaskInfo {
  std::string_view name, spelling;
  uint8_t minArgs, maxArgs;  // maxArgs 255 = any number
  SysTaskKind kind;
  char radix;  // default format of an integer argument without a conversion
  SysTaskContext context;
  // The languages that have the task: an analog-only task is not Verilog, a digital-only one not Verilog-A.
  constexpr uint8_t langs() const {
    return context == SysTaskContext::Analog    ? lang::Analog
           : context == SysTaskContext::Digital ? lang::Digital
                                                : lang::All;
  }
};
inline constexpr SysTaskInfo kSysTasks[] = {
#define SYSTASK(name, spelling, minArgs, maxArgs, kind, radix, context) \
  {#name, spelling, minArgs, maxArgs, SysTaskKind::kind, radix, SysTaskContext::context},
#include "vams/defs/systasks.def"
};
constexpr size_t kNumSysTasks = static_cast<size_t>(SysTask::Count_);
constexpr const SysTaskInfo& info(SysTask t) {
  return kSysTasks[idx(t)];
}

namespace detail {
consteval std::array<StrEntry, kNumSysTasks> sysTaskEntries() {
  std::array<StrEntry, kNumSysTasks> a{};
  for (size_t i = 0; i < kNumSysTasks; ++i) {
    if (kSysTasks[i].spelling.empty() || kSysTasks[i].spelling[0] != '$')
      throw "systasks.def: a system task name starts with `$`";
    if (kSysTasks[i].minArgs > kSysTasks[i].maxArgs) throw "systasks.def: need minArgs <= maxArgs";
    a[i] = StrEntry{kSysTasks[i].spelling, static_cast<uint32_t>(i)};
  }
  return a;
}
}  // namespace detail
inline constexpr StaticStringMap<kNumSysTasks> kSysTaskMap{
    detail::sysTaskEntries()};  // sorted and de-duplicated at compile time

// Returns kNone32 when `name` is not a system task of the table.
constexpr uint32_t findSysTask(std::string_view name) {
  return kSysTaskMap.find(name);
}

}  // namespace vams
