// Which of n words of eight bytes differ, for the run time (vamsdig).
#pragma once
#include "vams/simd/kernels.h"

namespace vams {

// Bit i of `changed` (n / 64 + 1 words): whether the i-th word does.
inline void differ(const uint64_t* a, const void* b, size_t n, uint64_t* changed) { simd::kernels().differ(a, b, n, changed); }

}  // namespace vams
