// Sixteen bytes compared at once, for loops that are inlined everywhere: the hash table's probe (flat_index.h) and the
// length of an identifier (lex/lexer.h). One SSE2 or NEON register, by the vector types that GCC and Clang have built in.
//
// Not base/simd.h, because nearly every file includes this one: the header of the data-parallel types takes 1.7 s to
// compile, and as much again where they are used. Only src/simd/kernels.cpp needs those.
#pragma once
#include <cstdint>
#include <cstring>

namespace vams {

using Bytes16 = uint8_t __attribute__((vector_size(16)));

[[gnu::always_inline]] inline Bytes16 load16(const void* p) {
  Bytes16 v;
  std::memcpy(&v, p, sizeof v);
  return v;
}
// Lane i of a comparison becomes bit i. `lanes`: 0 or all ones each.
template <class Mask>
[[gnu::always_inline]] inline uint32_t bits16Portable(const Mask& lanes) {
  static_assert(sizeof lanes == 16);
  uint64_t half[2];
  std::memcpy(half, &lanes, sizeof half);
  auto gather = [](uint64_t h) {
    return static_cast<uint32_t>((h & 0x8040201008040201u) * 0x0101010101010101u >> 56);
  };
  return gather(half[0]) | gather(half[1]) << 8;
}
template <class Mask>
[[gnu::always_inline]] inline uint32_t bits16(const Mask& lanes) {
#ifdef __SSE2__
  using Chars = char __attribute__((vector_size(16)));
  return static_cast<uint32_t>(__builtin_ia32_pmovmskb128(reinterpret_cast<Chars>(lanes)));
#else
  return bits16Portable(lanes);
#endif
}

}  // namespace vams
