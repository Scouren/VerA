// StringInterner: every identifier becomes a 4-byte Symbol, so name comparison is an
// integer compare and symbol tables can be direct-mapped arrays.
#pragma once
#include <string_view>
#include <vector>

#include "vams/base/arena.h"
#include "vams/base/flat_index.h"
#include "vams/base/hash.h"
#include "vams/base/ids.h"

namespace vams {

// Interning from several threads. While tasks run in parallel the interners are frozen:
// looking up is a read and safe, and a text or value that is not there yet is not added
// (ids would depend on scheduling); the lookup returns id 0 and counts a miss for the
// thread. A task that missed anything throws its result away and is run again after the
// others, one at a time and in order, with the interners thawed. So ids are assigned in
// the order a single thread would have assigned them.
inline thread_local uint32_t internMisses = 0;

class StringInterner {
 public:
  StringInterner() { intern(""); }  // Symbol(0) is always the empty string

  Symbol intern(std::string_view s) {
    uint64_t h = hashString(s);
    uint32_t found = lookup(s, h);
    if (found != FlatIndex::kAbsent) return Symbol(found);
    if (frozen_) [[unlikely]] {
      ++internMisses;
      return Symbol(0);
    }
    uint32_t idx = static_cast<uint32_t>(strs_.size());
    strs_.push_back(arena_.copy(s));
    hashes_.push_back(h);
    index_.insert(h, idx, [this](uint32_t i) { return hashes_[i]; });
    return Symbol(idx);
  }

  // Lookup without inserting; returns an invalid Symbol when absent.
  Symbol find(std::string_view s) const {
    uint32_t found = lookup(s, hashString(s));
    return found != FlatIndex::kAbsent ? Symbol(found) : Symbol();
  }

  std::string_view str(Symbol s) const { return s.v < strs_.size() ? strs_[s.v] : std::string_view("<invalid>"); }
  uint32_t size() const { return static_cast<uint32_t>(strs_.size()); }
  size_t bytesUsed() const { return arena_.bytesUsed(); }
  void freeze(bool on) { frozen_ = on; }

 private:
  uint32_t lookup(std::string_view s, uint64_t h) const {
    return index_.find(h, [&](uint32_t i) { return strs_[i] == s; });
  }

  bool frozen_ = false;
  Arena arena_;
  std::vector<std::string_view> strs_;
  std::vector<uint64_t> hashes_;  // for index_, when it grows
  FlatIndex index_;               // hash -> symbol; the strings themselves are the keys
};

// Direct-mapped scope: Symbol -> T with O(1) lookup and O(entries) reset. Symbols are
// dense small integers, so a scope is just an array indexed by Symbol; no hashing.
template <class T>
class ScopeTable {
 public:
  T* find(Symbol s) { return (s.v < slots_.size() && present_[s.v]) ? &slots_[s.v] : nullptr; }
  const T* find(Symbol s) const { return (s.v < slots_.size() && present_[s.v]) ? &slots_[s.v] : nullptr; }
  void insert(Symbol s, const T& v) {
    if (s.v >= slots_.size()) {
      slots_.resize(s.v + 64);
      present_.resize(s.v + 64, 0);
    }
    if (!present_[s.v]) touched_.push_back(s.v);
    present_[s.v] = 1;
    slots_[s.v] = v;
  }
  void erase(Symbol s) {  // a name that goes out of scope (it stays in symbols())
    if (s.v < present_.size()) present_[s.v] = 0;
  }
  void clear() {
    for (uint32_t i : touched_) present_[i] = 0;
    touched_.clear();
  }
  const std::vector<uint32_t>& symbols() const { return touched_; }  // insertion order

 private:
  std::vector<T> slots_;
  std::vector<uint8_t> present_;
  std::vector<uint32_t> touched_;
};

}  // namespace vams
