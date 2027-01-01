// Hashing. Everything here is deterministic across runs and platforms, because the
// results are used as fingerprints for incremental compilation and as stable ids.
#pragma once
#include <string_view>

#include "vams/base/config.h"
#include "vams/simd/kernels.h"

namespace vams {

constexpr uint64_t kFnvOffset = 14695981039346656037ull;
constexpr uint64_t kFnvPrime = 1099511628211ull;

constexpr uint64_t mix64(uint64_t x) {
  x ^= x >> 30;
  x *= 0xbf58476d1ce4e5b9ull;
  x ^= x >> 27;
  x *= 0x94d049bb133111ebull;
  x ^= x >> 31;
  return x;
}

// constexpr so that tables (keyword perfect hash, stable ids of built-ins) are computed
// by the C++ compiler, not at start-up.
constexpr uint64_t fnv1a(std::string_view s, uint64_t seed = kFnvOffset) {
  uint64_t h = seed;
  for (size_t i = 0; i < s.size(); ++i) {
    h ^= static_cast<uint8_t>(s[i]);
    h *= kFnvPrime;
  }
  return h;
}

constexpr uint64_t hashCombine(uint64_t a, uint64_t b) {
  return mix64(a ^ (b + 0x9e3779b97f4a7c15ull + (a << 6) + (a >> 2)));
}

// Bulk hash, eight bytes per step. Used for file contents and flat SoA columns.
// Short keys (identifiers, table keys) are hashed inline, 8 bytes at a time. Anything
// larger (file contents, SoA columns) goes to the 8-lane SIMD kernel, which is the same
// function on every machine. The split is by length only, so a hash is always a pure
// function of (bytes, seed).
constexpr size_t kBulkHashBytes = 128;
template <class T>
uint64_t loadWord(const unsigned char* p) {
  T w;
  std::memcpy(&w, p, sizeof w);
  return w;
}
inline uint64_t hashBytes(const void* data, size_t n, uint64_t seed = 0) {
  if (n >= kBulkHashBytes) return simd::kernels().hash(data, n, seed);
  const unsigned char* p = static_cast<const unsigned char*>(data);
  uint64_t h = seed ^ (static_cast<uint64_t>(n) * kFnvPrime);
  while (n >= 8) {
    h = mix64(h ^ loadWord<uint64_t>(p));
    p += 8;
    n -= 8;
  }
  // The last 0 to 7 bytes as a little-endian number: two halves that overlap, or three bytes that may be the same one.
  uint64_t tail = 0;
  if (n >= 4)
    tail = loadWord<uint32_t>(p) | loadWord<uint32_t>(p + n - 4) << (8 * (n - 4));
  else if (n != 0)
    tail = p[0] | uint64_t(p[n / 2]) << (8 * (n / 2)) | uint64_t(p[n - 1]) << (8 * (n - 1));
  return mix64(h ^ tail ^ (static_cast<uint64_t>(n) << 56));
}

inline uint64_t hashString(std::string_view s, uint64_t seed = 0) {
  return hashBytes(s.data(), s.size(), seed);
}

}  // namespace vams
