// A table that only grows, for one that a run appends to while somebody holds a reference
// into it: a VPI application binds expressions (vpi_handle, vpi_put_delays) from a calltf,
// in the middle of the evaluation of another expression.
//
// Until keepOld() it is a std::vector. After it, growing copies the entries and keeps the
// buffer they were in: a reference stays readable. (It sees no later change of the entry.)
#pragma once
#include <cstddef>
#include <utility>
#include <vector>

namespace vams {

template <class T>
class GrowOnly {
 public:
  using value_type = T;
  using const_iterator = typename std::vector<T>::const_iterator;

  T& operator[](size_t i) { return v_[i]; }
  const T& operator[](size_t i) const { return v_[i]; }
  size_t size() const { return v_.size(); }
  bool empty() const { return v_.empty(); }
  T* data() { return v_.data(); }
  const T* data() const { return v_.data(); }
  auto begin() { return v_.begin(); }
  auto end() { return v_.end(); }
  const_iterator begin() const { return v_.begin(); }
  const_iterator end() const { return v_.end(); }
  T& back() { return v_.back(); }

  void push_back(const T& x) {
    if (keep_) [[unlikely]]
      room(1);
    v_.push_back(x);
  }
  void push_back(T&& x) {
    if (keep_) [[unlikely]]
      room(1);
    v_.push_back(std::move(x));
  }
  template <class It>
  void append(It first, It last) {
    if (keep_) [[unlikely]]
      room(static_cast<size_t>(last - first));
    v_.insert(v_.end(), first, last);
  }

  void keepOld() { keep_ = true; }
  std::vector<T>& vec() { return v_; }  // to read or write the whole table (dig/image.cpp)

 private:
  void room(size_t n) {
    if (v_.capacity() - v_.size() >= n) return;
    std::vector<T> bigger;
    bigger.reserve(2 * v_.size() + n);
    bigger.assign(v_.begin(), v_.end());
    old_.push_back(std::exchange(v_, std::move(bigger)));
  }
  std::vector<T> v_;
  std::vector<std::vector<T>> old_;
  bool keep_ = false;
};

}  // namespace vams
