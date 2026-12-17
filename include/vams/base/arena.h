// Bump allocator. One arena per compilation unit (and per worker thread): allocation is
// a pointer increment and everything is freed at once when the arena dies.
#pragma once
#include <new>
#include <string_view>
#include <utility>
#include <vector>

#include "vams/base/config.h"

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
    if (cur_ == nullptr || p + n > reinterpret_cast<uintptr_t>(end_)) [[unlikely]] return allocateSlow(n, align);
    cur_ = reinterpret_cast<char*>(p + n);
    used_ += n;
    return reinterpret_cast<void*>(p);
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

  size_t bytesUsed() const { return used_; }
  size_t chunkCount() const { return chunks_.size(); }

 private:
  void* allocateSlow(size_t n, size_t align) {
    size_t size = n + align > chunkSize_ ? n + align : chunkSize_;
    char* chunk = static_cast<char*>(std::malloc(size));
    if (!chunk) ice("out of memory");
    chunks_.push_back(chunk);
    cur_ = chunk;
    end_ = chunk + size;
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

}  // namespace vams
