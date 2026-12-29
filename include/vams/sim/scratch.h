// The temporaries of one call of a run-time library function: a buffer of the thread, taken from the front and given
// back as a whole when the call ends (ScratchScope). What does not fit comes from the heap. The buffer has no
// destructor: a library that a simulator unloads leaves nothing behind that a thread would call at its end.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace vams::sim {

struct ScratchBuffer {
  static constexpr size_t kBytes = 16384;
  alignas(std::max_align_t) std::byte bytes[kBytes];
  size_t used = 0;
};
inline constinit thread_local ScratchBuffer scratch{};

struct ScratchScope {
  size_t was = scratch.used;
  ScratchScope() = default;
  ScratchScope(const ScratchScope&) = delete;
  ~ScratchScope() { scratch.used = was; }
};

template <class T>
struct ScratchAlloc {
  using value_type = T;
  ScratchAlloc() = default;
  template <class U>
  ScratchAlloc(const ScratchAlloc<U>&) {}
  T* allocate(size_t n) {
    constexpr size_t kAlign = alignof(std::max_align_t);
    const size_t size = (n * sizeof(T) + kAlign - 1) & ~(kAlign - 1);
    if (n > ScratchBuffer::kBytes / sizeof(T) || size > ScratchBuffer::kBytes - scratch.used)
      return std::allocator<T>().allocate(n);
    T* p = reinterpret_cast<T*>(scratch.bytes + scratch.used);
    scratch.used += size;
    return p;
  }
  void deallocate(T* p, size_t n) {
    const auto at = reinterpret_cast<uintptr_t>(p), first = reinterpret_cast<uintptr_t>(scratch.bytes);
    if (at < first || at >= first + ScratchBuffer::kBytes) std::allocator<T>().deallocate(p, n);
  }
  friend bool operator==(const ScratchAlloc&, const ScratchAlloc&) { return true; }
};

// Only below a ScratchScope.
template <class T>
using ScratchVec = std::vector<T, ScratchAlloc<T>>;

}  // namespace vams::sim
