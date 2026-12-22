// A set of unordered pairs of 32-bit ids, each with a dense index in order of first
// appearance: the branches of a module by the two nets they join. What belongs to a pair
// lives in arrays indexed by it. For "is there an access on the same two nets?", which a
// search answers in time quadratic in the size of a flattened design.
#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

#include "vams/base/id_table.h"

namespace vams {

class PairTable {
 public:
  static constexpr uint32_t kNone = IdTable::kEmpty;

  explicit PairTable(size_t expected = 0) : slots_(expected) {}

  // The index of {a, b}, new or not.
  uint32_t add(uint32_t a, uint32_t b) {
    const uint64_t k = key(a, b);
    uint32_t& slot = probe(k);
    if (slot != IdTable::kEmpty) return slot;
    const uint32_t id = slot = static_cast<uint32_t>(keys_.size());
    keys_.push_back(k);
    slots_.added([&](uint32_t i) { return hash(keys_[i]); });
    return id;
  }
  // The index of {a, b}, or kNone.
  uint32_t find(uint32_t a, uint32_t b) { return keys_.empty() ? kNone : probe(key(a, b)); }
  size_t size() const { return keys_.size(); }

 private:
  static uint64_t key(uint32_t a, uint32_t b) { return (uint64_t(std::min(a, b)) << 32) | std::max(a, b); }
  static uint64_t hash(uint64_t k) { return (k ^ (k >> 32)) * 0x9E3779B97F4A7C15ull; }
  uint32_t& probe(uint64_t k) {
    return slots_.probe(hash(k), [&](uint32_t i) { return keys_[i] == k; });
  }

  IdTable slots_;
  std::vector<uint64_t> keys_;
};

}  // namespace vams
