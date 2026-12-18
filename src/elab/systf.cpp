// The table of system tasks and functions (elab/systf.h).
#include "vams/elab/systf.h"

#include "vams/elab/design.h"

namespace vams::elab {

namespace {
constexpr bool kKind_T = false, kKind_F = true;
constexpr uint8_t kFlag_S = EF_Signed, kFlag_R = EF_Real | EF_Signed, kFlag_U = 0;
}  // namespace

const SysInfo kSysTable[] = {
#define DSYS(e, n, k, w, f) {n, kKind_##k, w, kFlag_##f},
#include "vams/defs/digital_systf.def"
#undef DSYS
};
const size_t kNumSys = sizeof(kSysTable) / sizeof(kSysTable[0]);

uint32_t sysTaskId(std::string_view name) {
  for (size_t i = 0; i < kNumSys; ++i)
    if (!kSysTable[i].isFunction && kSysTable[i].name == name) return static_cast<uint32_t>(i);
  return kNone32;
}
uint32_t sysFuncId(std::string_view name) {
  for (size_t i = 0; i < kNumSys; ++i)
    if (kSysTable[i].isFunction && kSysTable[i].name == name) return static_cast<uint32_t>(i);
  return kNone32;
}

}  // namespace vams::elab
