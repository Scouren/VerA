// vams_gm_*: what the constant folder, the interpreter and the run-time libraries call, and
// kernels compiled for an x86-64 without a fused multiply-add. No C++ library, so the objects are
// members of the C run-time archives too. On x86-64 the CPU decides between the two builds.
#include "vams_gm.h"

#include "gm_native.h"

#if defined(__x86_64__) && !defined(__FMA__)
extern "C" {
#define VAMS_GM_DECLARE(name, args) \
  __attribute__((visibility("hidden"))) double vams_gm_fma_##name(VAMS_GM_PARAMS##args);
VAMS_GM_FUNCTIONS(VAMS_GM_DECLARE)
}
namespace {
inline bool cpuHasFma() {
  return __builtin_cpu_supports("fma") && __builtin_cpu_supports("avx2");
}
bool useSoftware = false;
}  // namespace
extern "C" void vams_gm_software(int on) {
  useSoftware = on != 0;
}  // tests: as on a CPU without the instruction
#define VAMS_GM_DEFINE(name, args)                                                                   \
  __attribute__((noinline)) static double soft_##name(VAMS_GM_PARAMS##args) {                        \
    return K::name(VAMS_GM_PASS##args);                                                              \
  }                                                                                                  \
  double vams_gm_##name(VAMS_GM_PARAMS##args) {                                                      \
    return __builtin_expect(cpuHasFma() && !useSoftware, 1) ? vams_gm_fma_##name(VAMS_GM_PASS##args) \
                                                            : soft_##name(VAMS_GM_PASS##args);       \
  }
#else
extern "C" void vams_gm_software(int) {}
#define VAMS_GM_DEFINE(name, args)              \
  double vams_gm_##name(VAMS_GM_PARAMS##args) { \
    return K::name(VAMS_GM_PASS##args);         \
  }
#endif
VAMS_GM_FUNCTIONS(VAMS_GM_DEFINE)
