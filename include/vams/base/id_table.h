// IdTable: "have I seen this key before?" for entities numbered 0, 1, 2, ... that already
// live in an array. Open addressing over plain 4-byte ids, linear probing, load at most
// 1/2: find-or-insert is one probe sequence, and the slot it ends at is the slot to fill.
//
// Against FlatIndex (flat_index.h): no control bytes and no SIMD group, so the common
// probe is one load and one key comparison. That wins where the keys are cheap to compare
// (16 bytes, no string) and the table is small and short-lived (one IR body, one
// constant table); FlatIndex wins for large, long-lived tables with expensive keys.
//
// The memory comes from a per-thread pool: a pass builds a table per module, and the
// pool makes that a memset instead of an allocation.
#pragma once
#include <bit>
#include <memory>
#include <vector>

#include "vams/base/config.h"

namespace vams {

class IdTable {
 public:
  static constexpr uint32_t kEmpty = 0xFFFFFFFFu;

  // Room for `expected` ids before the first rehash.
  explicit IdTable(size_t expected) { reset(std::bit_ceil(expected * 2 < 64 ? size_t(64) : expected * 2)); }
  ~IdTable() { give(slots_, alloc_); }
  IdTable(const IdTable&) = delete;
  IdTable& operator=(const IdTable&) = delete;

  // The slot of the entry for which same(id) holds, or the empty slot where it belongs:
  // the caller writes the new id there and calls added(). The hash is used from the top
  // bits, so a multiplicative hash is enough.
  template <class Same>
  uint32_t& probe(uint64_t hash, Same&& same) {
    for (size_t s = hash >> shift_;; s = (s + 1) & (cap_ - 1)) {
      uint32_t id = slots_[s];
      if (id == kEmpty || same(id)) return slots_[s];
    }
  }
  // After filling an empty slot. hashOf(id): the hash an entry was inserted with.
  template <class HashOf>
  void added(HashOf&& hashOf) {
    if (++used_ * 2 > cap_) [[unlikely]]
      grow(hashOf);
  }
  size_t size() const { return used_; }

 private:
  static constexpr size_t kPooled = 6, kPooledSlots = 1u << 16;
  struct Free {
    std::unique_ptr<uint32_t[]> slots;
    size_t cap = 0;
  };
  static std::vector<Free>& pool() {
    static thread_local std::vector<Free> p;
    return p;
  }
  static void give(uint32_t* slots, size_t alloc) {
    std::unique_ptr<uint32_t[]> own(slots);
    if (alloc <= kPooledSlots && pool().size() < kPooled) pool().push_back(Free{std::move(own), alloc});
  }
  void reset(size_t cap) {
    std::vector<Free>& p = pool();
    if (!p.empty() && p.back().cap >= cap) {
      slots_ = p.back().slots.release();
      alloc_ = p.back().cap;
      p.pop_back();
    } else {
      if (!p.empty()) p.pop_back();  // too small: replaced, so the pool converges on what the thread needs
      slots_ = new uint32_t[cap];
      alloc_ = cap;
    }
    cap_ = cap;
    shift_ = 64 - std::countr_zero(cap);
    std::memset(slots_, 0xFF, cap * sizeof(uint32_t));
  }
  template <class HashOf>
  void grow(HashOf&& hashOf) {
    uint32_t* old = slots_;
    size_t oldCap = cap_, oldAlloc = alloc_;
    reset(cap_ * 2);
    for (size_t s = 0; s < oldCap; ++s)
      if (old[s] != kEmpty) probe(hashOf(old[s]), [](uint32_t) { return false; }) = old[s];
    give(old, oldAlloc);
  }

  uint32_t* slots_ = nullptr;
  size_t cap_ = 0, alloc_ = 0;
  int shift_ = 0;
  size_t used_ = 0;
};

}  // namespace vams
