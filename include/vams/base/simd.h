// Portable SIMD, in the style of Zig's @Vector: a vector is an ordinary value with
// element-wise operators, and the compiler picks the instructions.
//
// The library is the C++ data-parallel types (<experimental/simd>, Parallelism TS v2; it
// becomes std::simd in C++26). These aliases are the only place the compiler names it,
// so moving to <simd> later is a change to this file alone.
//
//   Vec<T>      the widest register the *current translation unit* is compiled for:
//               16 lanes of u8 with SSE2/NEON, 32 with AVX2, 64 with AVX-512.
//   VecN<T, N>  exactly N lanes on every target (the library splits or widens). Use it
//               when the result must not depend on the machine, e.g. in a hash.
//   bits(mask)  lane i -> bit i of an integer: the bridge to count-trailing-zeros loops.
//
// Width is a compile-time property, so code that should use the best instructions of the
// machine it *runs* on lives in src/simd/kernels.cpp, which is compiled once per
// instruction set and selected at start-up (see vams/simd/kernels.h). Code that is
// always inlined (the hash-table group probe in flat_table.h) uses the baseline width.
#pragma once
#include <cstddef>
#include <cstdint>
#include <experimental/simd>

namespace vams::simd {

namespace stdx = std::experimental;

template <class T>
using Vec = stdx::native_simd<T>;
template <class T, int N>
using VecN = stdx::fixed_size_simd<T, N>;

template <class V>
[[gnu::always_inline]] inline V load(const void* p) {
  return V(static_cast<const typename V::value_type*>(p), stdx::element_aligned);
}
template <class V>
[[gnu::always_inline]] inline void store(const V& v, void* p) {
  v.copy_to(static_cast<typename V::value_type*>(p), stdx::element_aligned);
}

// Lane i of the mask becomes bit i. At most 64 lanes.
template <class M>
[[gnu::always_inline]] inline uint64_t bits(const M& mask) {
#ifdef __GLIBCXX__
  return mask.__to_bitset().to_ullong();   // one movemask / kmov
#else
  uint64_t r = 0;
  for (size_t i = 0; i < M::size(); ++i) r |= static_cast<uint64_t>(mask[i]) << i;
  return r;
#endif
}

}  // namespace vams::simd
