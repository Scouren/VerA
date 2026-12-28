// MultiArray<Ts...>: struct-of-arrays storage (the C++ counterpart of Zig's
// MultiArrayList). One allocation holds one contiguous column per field, so:
//   * there is no per-row padding (a {u8, u32, u32, u32} row costs 13 bytes, not 16);
//   * a loop that reads only the `kind` column touches 1 byte per row;
//   * every column is a flat POD array, so hashing and serialising are memcpy-shaped.
// Columns are addressed by index; containers name them with an enum (see Ast, TokenStream).
#pragma once
#include <algorithm>
#include <array>
#include <string>
#include <tuple>
#include <utility>

#include "vams/base/hash.h"

namespace vams {

// A column type: plain data that can be moved with memcpy.
template <class T>
concept SoaColumn = std::is_trivially_copyable_v<T> && alignof(T) <= 16;

template <SoaColumn... Ts>
  requires(sizeof...(Ts) >= 1)
class MultiArray {
 public:
  static constexpr size_t kColumns = sizeof...(Ts);
  static constexpr size_t kBytesPerRow = (sizeof(Ts) + ...);
  template <size_t I>
  using ColT = std::tuple_element_t<I, std::tuple<Ts...>>;

  MultiArray() = default;
  ~MultiArray() { std::free(block_); }
  MultiArray(const MultiArray&) = delete;
  MultiArray& operator=(const MultiArray&) = delete;
  MultiArray(MultiArray&& o) noexcept { steal(o); }
  MultiArray& operator=(MultiArray&& o) noexcept {
    if (this != &o) {
      std::free(block_);
      steal(o);
    }
    return *this;
  }

  uint32_t size() const { return size_; }
  bool empty() const { return size_ == 0; }
  void clear() { size_ = 0; }
  void reserve(uint32_t n) {
    if (n > cap_) regrow(n);
  }

  // Appends one row and returns its index.
  uint32_t push(const Ts&... values) {
    if (size_ == cap_) [[unlikely]]
      regrow(cap_ ? cap_ * 2 : 64);
    assign(size_, std::index_sequence_for<Ts...>{}, values...);
    return size_++;
  }

  // Appends n uninitialised rows and returns the index of the first: for bulk copies
  // straight into the columns (see the preprocessor's fast path).
  uint32_t grow(uint32_t n) {
    if (size_ + n > cap_) [[unlikely]]
      regrow(std::max(cap_ * 2, size_ + n));
    uint32_t first = size_;
    size_ += n;
    return first;
  }

  // Makes this a copy of `o` in a table of exactly its size.
  void assignExact(const MultiArray& o) {
    clear();
    if (o.size_ == 0) return;
    if (cap_ != o.size_) regrow(o.size_);
    for (size_t i = 0; i < kColumns; ++i) std::memcpy(cols_[i], o.cols_[i], kSizes[i] * o.size_);
    size_ = o.size_;
  }

  template <size_t I>
  ColT<I>* col() {
    return reinterpret_cast<ColT<I>*>(cols_[I]);
  }
  template <size_t I>
  const ColT<I>* col() const {
    return reinterpret_cast<const ColT<I>*>(cols_[I]);
  }
  template <size_t I>
  ColT<I>& at(uint32_t row) {
    VAMS_DASSERT(row < size_);
    return col<I>()[row];
  }
  template <size_t I>
  const ColT<I>& at(uint32_t row) const {
    VAMS_DASSERT(row < size_);
    return col<I>()[row];
  }
  template <size_t I>
  std::span<const ColT<I>> column() const {
    return std::span<const ColT<I>>(col<I>(), size_);
  }

  size_t bytesUsed() const { return size_t(size_) * kBytesPerRow; }

  // Content hash over all columns (used for query fingerprints).
  uint64_t hash(uint64_t seed = 0) const {
    uint64_t h = hashCombine(seed, size_);
    for (size_t i = 0; i < kColumns; ++i) h = hashBytes(cols_[i], kSizes[i] * size_, h);
    return h;
  }

  // Flat binary form: [u32 rows][column 0 bytes][column 1 bytes]... This is the hook the
  // on-disk incremental cache builds on; a SoA table round-trips without any per-row work.
  void serialize(std::string& out) const {
    out.append(reinterpret_cast<const char*>(&size_), sizeof(size_));
    for (size_t i = 0; i < kColumns; ++i) out.append(reinterpret_cast<const char*>(cols_[i]), kSizes[i] * size_);
  }
  // Returns bytes consumed, or 0 if `in` is too short.
  size_t deserialize(std::string_view in) {
    uint32_t n = 0;
    if (in.size() < sizeof(n)) return 0;
    std::memcpy(&n, in.data(), sizeof(n));
    size_t need = sizeof(n) + size_t(n) * kBytesPerRow;
    if (in.size() < need) return 0;
    clear();
    reserve(n);
    size_t off = sizeof(n);
    for (size_t i = 0; i < kColumns; ++i) {
      if (n) std::memcpy(cols_[i], in.data() + off, kSizes[i] * n);
      off += kSizes[i] * n;
    }
    size_ = n;
    return need;
  }

 private:
  static constexpr std::array<size_t, kColumns> kSizes = {sizeof(Ts)...};
  static constexpr size_t columnOffset(size_t column, size_t cap) {
    size_t off = 0;
    for (size_t i = 0; i < column; ++i) off = (off + kSizes[i] * cap + 15) & ~size_t(15);
    return off;
  }
  template <size_t... Is>
  void assign(uint32_t row, std::index_sequence<Is...>, const Ts&... values) {
    ((col<Is>()[row] = values), ...);
  }
  void regrow(uint32_t newCap) {
    size_t total = columnOffset(kColumns, newCap);
    unsigned char* block = static_cast<unsigned char*>(std::malloc(total ? total : 16));
    if (!block) outOfMemory();
    for (size_t i = 0; i < kColumns; ++i) {
      unsigned char* c = block + columnOffset(i, newCap);
      if (size_) std::memcpy(c, cols_[i], kSizes[i] * size_);
      cols_[i] = c;
    }
    std::free(block_);
    block_ = block;
    cap_ = newCap;
  }
  void steal(MultiArray& o) {
    block_ = o.block_;
    cols_ = o.cols_;
    size_ = o.size_;
    cap_ = o.cap_;
    o.block_ = nullptr;
    o.cols_ = {};
    o.size_ = o.cap_ = 0;
  }

  unsigned char* block_ = nullptr;
  std::array<unsigned char*, kColumns> cols_ = {};
  uint32_t size_ = 0;
  uint32_t cap_ = 0;
};

}  // namespace vams
