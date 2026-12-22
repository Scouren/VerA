// InternPool: types and constant values are interned to 4-byte InternIds (the idea is
// Zig's InternPool). Two values are equal iff their ids are equal, so discipline
// compatibility, constant comparison and parameter-environment lookup are integer
// compares. Storage is SoA: a tag column, an offset column, and one flat word array.
#pragma once
#include <vector>

#include "vams/base/interner.h"
#include "vams/base/soa.h"
#include "vams/base/types.h"

namespace vams {

class InternPool {
 public:
  enum class Tag : uint8_t { SimpleType, Int, Real, String, Nature, Discipline, ParamEnv, Long };

  struct NatureKey {
    Symbol name, access, units;
    InternId abstol;   // interned real
  };
  struct DisciplineKey {
    Symbol name;
    InternId potential, flow;   // interned natures (invalid when absent)
    uint32_t continuous = 1;
  };
  struct Binding {
    Symbol name;
    InternId value;
  };

  InternPool() {
    table_.assign(256, 0);
    // The simple types occupy ids 0..4 so that InternId(n) == Type(n).
    for (uint32_t t = 0; t <= static_cast<uint32_t>(Type::Void); ++t) intern(Tag::SimpleType, &t, 1);
  }

  InternId typeId(Type t) const { return InternId(static_cast<uint32_t>(t)); }
  InternId getInt(int64_t v) {
    uint64_t u = static_cast<uint64_t>(v);
    uint32_t w[2] = {static_cast<uint32_t>(u), static_cast<uint32_t>(u >> 32)};
    return intern(Tag::Int, w, 2);
  }
  InternId getReal(double v) {
    uint64_t u = std::bit_cast<uint64_t>(v);
    uint32_t w[2] = {static_cast<uint32_t>(u), static_cast<uint32_t>(u >> 32)};
    return intern(Tag::Real, w, 2);
  }
  InternId getLong(int64_t v) {   // a Long constant (Type::Long): an integer wider than 32 bits
    uint64_t u = static_cast<uint64_t>(v);
    uint32_t w[2] = {static_cast<uint32_t>(u), static_cast<uint32_t>(u >> 32)};
    return intern(Tag::Long, w, 2);
  }
  InternId getString(Symbol s) { return intern(Tag::String, &s.v, 1); }
  InternId get(const ConstValue& v) {
    switch (v.type) {
      case Type::Real: return getReal(v.r);
      case Type::Integer: return getInt(v.i);
      case Type::Long: return getLong(v.i);
      case Type::String: return getString(v.s);
      default: return typeId(Type::Error);
    }
  }
  InternId getNature(const NatureKey& k) {
    uint32_t w[4] = {k.name.v, k.access.v, k.units.v, k.abstol.v};
    return intern(Tag::Nature, w, 4);
  }
  InternId getDiscipline(const DisciplineKey& k) {
    uint32_t w[4] = {k.name.v, k.potential.v, k.flow.v, k.continuous};
    return intern(Tag::Discipline, w, 4);
  }
  // A parameter environment: the (name, value) overrides applied to one module instance.
  InternId getParamEnv(std::span<const Binding> bindings) {
    std::vector<uint32_t> w;
    w.reserve(bindings.size() * 2);
    for (const Binding& b : bindings) {
      w.push_back(b.name.v);
      w.push_back(b.value.v);
    }
    return intern(Tag::ParamEnv, w.data(), static_cast<uint32_t>(w.size()));
  }

  Tag tag(InternId id) const { return items_.at<0>(id.v); }
  std::span<const uint32_t> words(InternId id) const {
    uint32_t off = items_.at<1>(id.v);
    return std::span<const uint32_t>(words_.data() + off + 1, words_[off]);
  }
  ConstValue value(InternId id) const {
    std::span<const uint32_t> w = words(id);
    switch (tag(id)) {
      case Tag::Int: return ConstValue::integer(static_cast<int64_t>(uint64_t(w[0]) | (uint64_t(w[1]) << 32)));
      case Tag::Long: return ConstValue::wide(static_cast<int64_t>(uint64_t(w[0]) | (uint64_t(w[1]) << 32)));
      case Tag::Real: return ConstValue::real(std::bit_cast<double>(uint64_t(w[0]) | (uint64_t(w[1]) << 32)));
      case Tag::String: return ConstValue::string(Symbol(w[0]));
      default: return ConstValue();
    }
  }
  NatureKey nature(InternId id) const {
    std::span<const uint32_t> w = words(id);
    VAMS_ASSERT(tag(id) == Tag::Nature);
    return NatureKey{Symbol(w[0]), Symbol(w[1]), Symbol(w[2]), InternId(w[3])};
  }
  DisciplineKey discipline(InternId id) const {
    std::span<const uint32_t> w = words(id);
    VAMS_ASSERT(tag(id) == Tag::Discipline);
    return DisciplineKey{Symbol(w[0]), InternId(w[1]), InternId(w[2]), w[3]};
  }
  void freeze(bool on) { frozen_ = on; }
  uint32_t size() const { return items_.size(); }
  size_t bytesUsed() const { return items_.bytesUsed() + words_.size() * 4; }

 private:
  InternId intern(Tag tag, const uint32_t* w, uint32_t n) {
    uint64_t h = hashBytes(w, size_t(n) * 4, static_cast<uint64_t>(tag) + 1);
    size_t mask = table_.size() - 1;
    for (size_t i = h & mask;; i = (i + 1) & mask) {
      uint32_t e = table_[i];
      if (e == 0) {
        if (frozen_) [[unlikely]] {   // see StringInterner: the task is run again
          ++internMisses;
          return InternId(0);
        }
        uint32_t off = static_cast<uint32_t>(words_.size());
        words_.push_back(n);
        words_.insert(words_.end(), w, w + n);
        uint32_t idx = items_.push(tag, off);
        hashes_.push_back(h);
        table_[i] = idx + 1;
        if (size_t(items_.size()) * 2 > table_.size()) grow();
        return InternId(idx);
      }
      uint32_t idx = e - 1;
      if (hashes_[idx] != h || items_.at<0>(idx) != tag) continue;
      uint32_t off = items_.at<1>(idx);
      if (words_[off] == n && (n == 0 || std::memcmp(&words_[off + 1], w, size_t(n) * 4) == 0)) return InternId(idx);
    }
  }
  void grow() {
    std::vector<uint32_t> t(table_.size() * 2, 0);
    size_t mask = t.size() - 1;
    for (uint32_t idx = 0; idx < items_.size(); ++idx) {
      size_t i = hashes_[idx] & mask;
      while (t[i] != 0) i = (i + 1) & mask;
      t[i] = idx + 1;
    }
    table_.swap(t);
  }

  bool frozen_ = false;
  MultiArray<Tag, uint32_t> items_;   // column 0: tag, column 1: offset into words_
  std::vector<uint32_t> words_;       // per item: [count, payload words...]
  std::vector<uint64_t> hashes_;
  std::vector<uint32_t> table_;
};

}  // namespace vams
