// FlatIndex: the hash table of this compiler. An open-addressing "Swiss table" (the
// design behind Rust's HashMap and Abseil's flat_hash_map), reduced to what a
// data-oriented compiler needs: it maps a hash to a 4-byte payload, normally the index
// of an entity that already lives in some array. Keys are not stored again; equality is
// a callback that looks at that array.
//
//   * One control byte per slot holds 7 bits of the hash (or "empty"). A probe loads a
//     group of 16 control bytes into a SIMD register and compares all 16 at once, so a
//     lookup that misses usually costs one compare and no key comparison at all.
//   * No per-entry allocation, no pointers, no tombstones (entries are never removed
//     one by one; clear() empties the table and keeps its memory).
//
// The group probe is inlined everywhere, so it uses the baseline register width
// (VecN<uint8_t, 16> is one SSE2 or NEON register); no dispatch is involved.
#pragma once
#include <cstring>
#include <vector>

#include "vams/base/config.h"
#include "vams/base/simd.h"

namespace vams {

class FlatIndex {
 public:
  static constexpr uint32_t kAbsent = 0xFFFFFFFFu;

  FlatIndex() = default;
  FlatIndex(const FlatIndex&) = default;
  FlatIndex& operator=(const FlatIndex&) = default;
  FlatIndex(FlatIndex&& o) noexcept
      : ctrl_(std::move(o.ctrl_)), slots_(std::move(o.slots_)), groupMask_(o.groupMask_), size_(o.size_) {
    o.groupMask_ = 0;
    o.size_ = 0;
  }
  FlatIndex& operator=(FlatIndex&& o) noexcept {
    ctrl_ = std::move(o.ctrl_);
    slots_ = std::move(o.slots_);
    groupMask_ = o.groupMask_;
    size_ = o.size_;
    o.ctrl_.clear();
    o.slots_.clear();
    o.groupMask_ = 0;
    o.size_ = 0;
    return *this;
  }

  uint32_t size() const { return size_; }
  size_t capacity() const { return ctrl_.size(); }  // slots
  void clear() {
    if (size_ == 0) return;
    std::memset(ctrl_.data(), kEmpty, ctrl_.size());
    size_ = 0;
  }

  // Payload of the entry with hash `h` for which eq(payload) holds, or kAbsent.
  template <class Eq>
  uint32_t find(uint64_t h, Eq&& eq) const {
    if (ctrl_.empty()) return kAbsent;
    uint8_t tag = static_cast<uint8_t>(h & 0x7F);
    for (size_t g = (h >> 7) & groupMask_;; g = (g + 1) & groupMask_) {
      Group c = simd::load<Group>(ctrl_.data() + g * kGroup);
      for (uint64_t m = simd::bits(c == tag); m != 0; m &= m - 1) {
        uint32_t payload = slots_[g * kGroup + static_cast<size_t>(__builtin_ctzll(m))];
        if (eq(payload)) return payload;
      }
      if (simd::bits(c == kEmpty) != 0) return kAbsent;  // an empty slot ends the probe sequence
    }
  }

  // Adds an entry known to be absent. hashOf(payload) must return the hash an existing
  // entry was inserted with; it is only called when the table grows.
  template <class HashOf>
  void insert(uint64_t h, uint32_t payload, HashOf&& hashOf) {
    if ((size_ + 1) * 8 > ctrl_.size() * 7) grow(hashOf);  // keep the load at or below 7/8
    place(h, payload);
    ++size_;
  }

 private:
  using Group = simd::VecN<uint8_t, 16>;
  static constexpr size_t kGroup = 16;
  static constexpr uint8_t kEmpty = 0x80;

  void place(uint64_t h, uint32_t payload) {
    for (size_t g = (h >> 7) & groupMask_;; g = (g + 1) & groupMask_) {
      uint64_t empty = simd::bits(simd::load<Group>(ctrl_.data() + g * kGroup) == kEmpty);
      if (empty == 0) continue;
      size_t slot = g * kGroup + static_cast<size_t>(__builtin_ctzll(empty));
      ctrl_[slot] = static_cast<uint8_t>(h & 0x7F);
      slots_[slot] = payload;
      return;
    }
  }
  template <class HashOf>
  void grow(HashOf&& hashOf) {
    std::vector<uint8_t> oldCtrl = std::move(ctrl_);
    std::vector<uint32_t> oldSlots = std::move(slots_);
    size_t groups = oldCtrl.empty() ? 4 : (oldCtrl.size() / kGroup) * 2;
    ctrl_.assign(groups * kGroup, kEmpty);
    slots_.assign(groups * kGroup, 0);
    groupMask_ = groups - 1;
    for (size_t i = 0; i < oldCtrl.size(); ++i)
      if (oldCtrl[i] != kEmpty) place(hashOf(oldSlots[i]), oldSlots[i]);
  }

  std::vector<uint8_t> ctrl_;    // one byte per slot: 7 hash bits, or kEmpty
  std::vector<uint32_t> slots_;  // the payloads
  size_t groupMask_ = 0;
  uint32_t size_ = 0;
};

}  // namespace vams
