// Bump allocator. One arena per compilation unit (and per worker thread): allocation is
// a pointer increment and everything is freed at once when the arena dies.
#pragma once
#include <algorithm>
#include <cstring>
#include <new>
#include <string_view>
#include <utility>
#include <vector>

#include "vams/base/config.h"

#if defined(__SANITIZE_ADDRESS__)
#define VAMS_ARENA_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define VAMS_ARENA_ASAN 1
#endif
#endif
#ifdef VAMS_ARENA_ASAN
#include <sanitizer/asan_interface.h>
#endif

namespace vams {

class Arena {
 public:
  explicit Arena(size_t chunkSize = 64 * 1024) : chunkSize_(chunkSize) {}
  ~Arena() { release(); }
  Arena(const Arena&) = delete;
  Arena& operator=(const Arena&) = delete;
  Arena(Arena&& o) noexcept { *this = std::move(o); }
  Arena& operator=(Arena&& o) noexcept {
    if (this != &o) {
      release();
      chunks_ = std::move(o.chunks_);
      cur_ = o.cur_;
      end_ = o.end_;
      used_ = o.used_;
      chunkSize_ = o.chunkSize_;
      o.chunks_.clear();
      o.cur_ = o.end_ = nullptr;
      o.used_ = 0;
    }
    return *this;
  }

  void* allocate(size_t n, size_t align = alignof(std::max_align_t)) {
    uintptr_t p = (reinterpret_cast<uintptr_t>(cur_) + (align - 1)) & ~(uintptr_t(align) - 1);
    if (cur_ == nullptr || p + n + kGap > reinterpret_cast<uintptr_t>(end_)) [[unlikely]]
      return allocateSlow(n, align);
    cur_ = reinterpret_cast<char*>(p + n + kGap);
    allow(reinterpret_cast<void*>(p), n);
    used_ += n;
    return reinterpret_cast<void*>(p);
  }

  // n uninitialised elements of plain data.
  template <class T>
  T* array(size_t n) {
    static_assert(std::is_trivially_destructible_v<T>, "arena objects are never destroyed");
    return static_cast<T*>(allocate(n * sizeof(T), alignof(T)));
  }
  // Gives back [p, p + n) if it is the last allocation (else it stays until the reset).
  void release(const void* p, size_t n) {
    if (static_cast<const char*>(p) + n + kGap == cur_) {
      cur_ -= n + kGap;
      forbid(cur_, n);
      used_ -= n;
    }
  }
  // Extends the last allocation, which ends at `end`, by n bytes, if it is the last one
  // and there is room.
  bool extend(const void* end, size_t n) {
    if (static_cast<const char*>(end) + kGap != cur_ || n > static_cast<size_t>(end_ - cur_)) return false;
    allow(cur_ - kGap, n);
    cur_ += n;
    used_ += n;
    return true;
  }

  template <class T, class... A>
  T* make(A&&... args) {
    static_assert(std::is_trivially_destructible_v<T>, "arena objects are never destroyed");
    return new (allocate(sizeof(T), alignof(T))) T{std::forward<A>(args)...};
  }

  // Copies `s` into the arena; the returned view stays valid for the arena's lifetime.
  std::string_view copy(std::string_view s) {
    if (s.empty()) return {};
    char* p = static_cast<char*>(allocate(s.size(), 1));
    std::memcpy(p, s.data(), s.size());
    return {p, s.size()};
  }

  // Forgets every object and keeps the memory: the next allocations reuse it. After a
  // round that needed several chunks, one chunk of their total size replaces them.
  void reset() {
    if (chunks_.size() > 1) {
      size_t total = used_ + used_ / 4;
      release();
      cur_ = end_ = nullptr;
      if (total > chunkSize_) chunkSize_ = total;
      if (chunkSize_ > kKeptBytes) chunkSize_ = kKeptBytes;
    } else if (!chunks_.empty()) {
      cur_ = chunks_[0];
      forbid(cur_, static_cast<size_t>(end_ - cur_));
      if (size_t(end_ - cur_) > kKeptBytes) {
        release();
        cur_ = end_ = nullptr;
      }
    }
    used_ = 0;
  }

  size_t bytesUsed() const { return used_; }
  size_t chunkCount() const { return chunks_.size(); }

 private:
  // Under AddressSanitizer what the arena has not given out, and 8 bytes behind what it has, may not be touched.
#ifdef VAMS_ARENA_ASAN
  static constexpr size_t kGap = 8;
  static void allow(void* p, size_t n) { ASAN_UNPOISON_MEMORY_REGION(p, n); }
  static void forbid(void* p, size_t n) { ASAN_POISON_MEMORY_REGION(p, n); }
#else
  static constexpr size_t kGap = 0;
  static void allow(void*, size_t) {}
  static void forbid(void*, size_t) {}
#endif
  static constexpr size_t kKeptBytes = 16 * 1024 * 1024;  // reset() does not hold on to more than this
  void* allocateSlow(size_t n, size_t align) {
    size_t size = std::max(n + align + kGap, chunkSize_);
    chunks_.push_back(nullptr);  // first: this may fail too, and then the chunk would be nobody's
    char* chunk = static_cast<char*>(std::malloc(size));
    if (!chunk) {
      chunks_.pop_back();
      allocationFailed();
    }
    chunks_.back() = chunk;
    cur_ = chunk;
    end_ = chunk + size;
    forbid(chunk, size);
    return allocate(n, align);
  }
  void release() {
    for (char* c : chunks_) std::free(c);
    chunks_.clear();
  }

  std::vector<char*> chunks_;
  char* cur_ = nullptr;
  char* end_ = nullptr;
  size_t used_ = 0;
  size_t chunkSize_ = 64 * 1024;
};

// A growing array of plain data in an arena: std::vector's interface where the compiler's
// temporaries need it, but no destructor, no allocator call, and growing the array that
// was allocated last extends it in place. The memory comes back when the arena is reset.
template <class T>
class ArenaVec {
  static_assert(std::is_trivially_copyable_v<T> && std::is_trivially_destructible_v<T>);

 public:
  explicit ArenaVec(Arena& arena) : arena_(&arena) {}
  ArenaVec(Arena& arena, size_t n, const T& v) : arena_(&arena) { assign(n, v); }

  T* data() { return data_; }
  const T* data() const { return data_; }
  uint32_t size() const { return size_; }
  bool empty() const { return size_ == 0; }
  T& operator[](size_t i) { return data_[i]; }
  const T& operator[](size_t i) const { return data_[i]; }
  T* begin() { return data_; }
  T* end() { return data_ + size_; }
  const T* begin() const { return data_; }
  const T* end() const { return data_ + size_; }
  T& back() { return data_[size_ - 1]; }
  const T& back() const { return data_[size_ - 1]; }
  void clear() { size_ = 0; }
  void pop_back() { --size_; }
  void reserve(size_t n) {
    if (n > cap_) grow(n);
  }
  void push_back(const T& v) {
    if (size_ == cap_) [[unlikely]] {
      T copy = v;  // v may live in the array
      grow(size_ + 1);
      data_[size_++] = copy;
      return;
    }
    data_[size_++] = v;
  }
  template <class... A>
  T& emplace_back(A&&... args) {
    push_back(T{std::forward<A>(args)...});
    return back();
  }
  void resize(size_t n) {  // new elements are uninitialised
    reserve(n);
    size_ = static_cast<uint32_t>(n);
  }
  void assign(size_t n, const T& v) {
    T copy = v;
    resize(n);
    std::fill_n(data_, n, copy);
  }
  template <class It>
  void append(It first, It last) {
    reserve(size_ + static_cast<size_t>(last - first));
    for (; first != last; ++first) data_[size_++] = *first;
  }

 private:
  void grow(size_t need) {
    size_t cap = cap_ == 0 ? 8 : size_t(cap_) * 2;
    if (cap < need) cap = need;
    if (data_ && arena_->extend(data_ + cap_, (cap - cap_) * sizeof(T))) {
      cap_ = static_cast<uint32_t>(cap);
      return;
    }
    T* p = static_cast<T*>(arena_->allocate(cap * sizeof(T), alignof(T)));
    if (size_) std::memcpy(static_cast<void*>(p), data_, size_ * sizeof(T));
    data_ = p;
    cap_ = static_cast<uint32_t>(cap);
  }

  Arena* arena_;
  T* data_ = nullptr;
  uint32_t size_ = 0, cap_ = 0;
};

// Temporaries of one unit of work (a module) in the standard containers: std::vector and
// friends over an arena that belongs to the thread and is reset when the next unit
// starts. ScratchScope opens the unit; every ScratchVec must be gone before it ends.
class ScratchScope {
 public:
  ScratchScope() : outer_(current) {
    static thread_local Arena own;
    if (outer_ == nullptr) {  // a scope inside another uses the same arena and leaves it alone
      own.reset();
      current = &own;
    }
  }
  ~ScratchScope() { current = outer_; }
  ScratchScope(const ScratchScope&) = delete;
  ScratchScope& operator=(const ScratchScope&) = delete;
  static Arena& arena() {
    VAMS_DASSERT(current != nullptr);
    return *current;
  }

 private:
  static constinit inline thread_local Arena* current = nullptr;
  Arena* outer_;
};
template <class T>
struct ScratchAlloc {
  using value_type = T;
  ScratchAlloc() = default;
  template <class U>
  ScratchAlloc(const ScratchAlloc<U>&) {}
  T* allocate(size_t n) { return static_cast<T*>(ScratchScope::arena().allocate(n * sizeof(T), alignof(T))); }
  void deallocate(T* p, size_t n) { ScratchScope::arena().release(p, n * sizeof(T)); }
  friend bool operator==(const ScratchAlloc&, const ScratchAlloc&) { return true; }
};
template <class T>
using ScratchVec = std::vector<T, ScratchAlloc<T>>;

}  // namespace vams
