// The math library for an x86-64 CPU with a fused multiply-add (compiled with -mavx2 -mfma).
#include "gm_native.h"

#ifdef __FMA__
extern "C" {
#define VAMS_GM_DEFINE(name, args)                                                        \
  __attribute__((visibility("hidden"))) double vams_gm_fma_##name(VAMS_GM_PARAMS##args) { \
    return K::name(VAMS_GM_PASS##args);                                                   \
  }
VAMS_GM_FUNCTIONS(VAMS_GM_DEFINE)
}
#endif
