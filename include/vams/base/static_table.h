// Compile-time tables. Every table derived from a .def file is built by a `consteval`
// function: it can only run inside the C++ compiler, and when a table is malformed it
// fails the build right there (a `throw` in a consteval function is a compile error
// whose text is the message).
#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <string_view>

#include "vams/base/hash.h"

namespace vams {

struct StrEntry {
  std::string_view key;
  uint32_t value = 0;
};

// String -> u32 map built at compile time: the entries sorted and checked for
// duplicates, plus an open-addressing index over them (load <= 1/2), so a lookup hashes
// the key once and compares it with, nearly always, one entry. (The binary search it
// replaced did about seven string comparisons per lookup; sema looks up every call.)
template <size_t N>
struct StaticStringMap {
  static constexpr size_t kSlots = std::bit_ceil(2 * N + 2);
  std::array<StrEntry, N> entries{};
  std::array<uint16_t, kSlots> slots{};  // entry index + 1; 0 = empty
  static_assert(N < 65535, "StaticStringMap: too many entries for 16-bit slots");

  static constexpr uint64_t keyHash(std::string_view key) {  // FNV-1a, usable at compile time
    uint64_t h = 0xcbf29ce484222325ull;
    for (char c : key) h = (h ^ static_cast<uint8_t>(c)) * 0x100000001b3ull;
    return h ^ (h >> 29);
  }

  consteval explicit StaticStringMap(const std::array<StrEntry, N>& in) : entries(in) {
    std::ranges::sort(entries, {}, &StrEntry::key);
    for (size_t i = 1; i < N; ++i)
      if (entries[i].key == entries[i - 1].key) throw "StaticStringMap: duplicate key in a .def table";
    for (size_t i = 0; i < N; ++i) {
      size_t s = keyHash(entries[i].key) & (kSlots - 1);
      while (slots[s] != 0) s = (s + 1) & (kSlots - 1);
      slots[s] = static_cast<uint16_t>(i + 1);
    }
  }
  constexpr uint32_t find(std::string_view key, uint32_t notFound = kNone32) const {
    for (size_t s = keyHash(key) & (kSlots - 1);; s = (s + 1) & (kSlots - 1)) {
      uint16_t e = slots[s];
      if (e == 0) return notFound;
      if (entries[e - 1].key == key) return entries[e - 1].value;
    }
  }
};

// A key of up to 16 significant bytes as two machine words: the first 8 bytes and the
// last 8 bytes (they overlap for lengths 8..15 and coincide below 8). Two keys of length
// <= 16 are equal exactly when first, last and len are. Hashing and comparing a keyword
// candidate is then a handful of instructions with no loop.
struct ShortKey {
  uint64_t first = 0, last = 0;
  uint32_t len = 0;
  friend constexpr bool operator==(const ShortKey&, const ShortKey&) = default;
};
constexpr ShortKey shortKey(std::string_view s) {  // usable at compile time, never reads past s
  ShortKey k{0, 0, static_cast<uint32_t>(s.size())};
  size_t n = s.size() < 8 ? s.size() : 8;
  for (size_t i = 0; i < n; ++i) k.first |= static_cast<uint64_t>(static_cast<uint8_t>(s[i])) << (8 * i);
  k.last = k.first;
  if (s.size() > 8) {
    k.last = 0;
    for (size_t i = 0; i < 8; ++i)
      k.last |= static_cast<uint64_t>(static_cast<uint8_t>(s[s.size() - 8 + i])) << (8 * i);
  }
  return k;
}
// The same key, read with two unaligned loads. Reads 8 bytes at p whatever len is, so p
// must be followed by padding (source text is: see kSourcePadding).
inline ShortKey shortKeyAt(const char* p, size_t len) {
  if (std::endian::native != std::endian::little) return shortKey(std::string_view(p, len));
  uint64_t first;
  std::memcpy(&first, p, 8);
  if (len < 8) {
    first &= (1ull << (8 * len)) - 1;
    return ShortKey{first, first, static_cast<uint32_t>(len)};
  }
  uint64_t last;
  std::memcpy(&last, p + len - 8, 8);
  return ShortKey{first, last, static_cast<uint32_t>(len)};
}
constexpr uint64_t shortKeyHash(const ShortKey& k, uint64_t seed) {
  return (k.first ^ seed) * 0x9e3779b97f4a7c15ull + (k.last ^ k.len) * 0xc2b2ae3d27d4eb4full;
}

// Collision-free hash table over a fixed key set. slot[h] holds key index + 1, or 0 for
// "no key hashes here". The seed is found by search inside the C++ compiler.
template <size_t N, size_t TableSize>
  requires((TableSize & (TableSize - 1)) == 0 && N < 255)
struct PerfectHash {
  uint64_t seed = 0;
  std::array<uint8_t, TableSize> slot{};
  constexpr uint32_t find(const ShortKey& k) const {
    return slot[shortKeyHash(k, seed) >> (64 - std::countr_zero(TableSize))];
  }
  constexpr uint32_t find(std::string_view s) const { return find(shortKey(s)); }
};

template <size_t N, size_t TableSize>
consteval PerfectHash<N, TableSize> makePerfectHash(const std::array<std::string_view, N>& keys) {
  PerfectHash<N, TableSize> ph{};
  for (uint64_t attempt = 1; attempt <= 65536; ++attempt) {
    ph.seed = mix64(attempt * 0x9e3779b97f4a7c15ull);
    ph.slot.fill(0);
    bool collision = false;
    for (size_t i = 0; i < N && !collision; ++i) {
      uint8_t& s = ph.slot[shortKeyHash(shortKey(keys[i]), ph.seed) >> (64 - std::countr_zero(TableSize))];
      if (s != 0)
        collision = true;
      else
        s = static_cast<uint8_t>(i + 1);
    }
    if (!collision) return ph;
  }
  throw "makePerfectHash: no collision-free seed found; raise TableSize";
}

// Cheap edit distance for "did you mean ...?" suggestions (cold path only).
inline size_t editDistance(std::string_view a, std::string_view b) {
  size_t prev[64], cur[64];
  if (a.size() >= 63 || b.size() >= 63) return 99;
  for (size_t j = 0; j <= b.size(); ++j) prev[j] = j;
  for (size_t i = 1; i <= a.size(); ++i) {
    cur[0] = i;
    for (size_t j = 1; j <= b.size(); ++j)
      cur[j] = std::min({prev[j - 1] + (a[i - 1] != b[j - 1]), prev[j] + 1, cur[j - 1] + 1});
    std::copy(cur, cur + b.size() + 1, prev);
  }
  return prev[b.size()];
}

}  // namespace vams
