// How much stack is left. A recursion of the design's (functions, constant functions) runs on
// the C++ stack, and how much one level takes depends on the expression the call is in: a
// limit on the number of calls alone does not keep it inside.
#pragma once
#include <pthread.h>

#include <cstddef>

namespace vams {

// Whether less than an eighth of this thread's stack is left (64 MB of the 512 that everything
// here runs on: enough for the deepest expression the parser takes). False where the system
// does not say how large the stack is.
inline bool stackNearlyGone() {
  static thread_local const char* const low = [] {
    const char* limit = nullptr;
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
      void* base = nullptr;
      size_t size = 0;
      if (pthread_attr_getstack(&attr, &base, &size) == 0) limit = static_cast<const char*>(base) + size / 8;
      pthread_attr_destroy(&attr);
    }
    return limit;
  }();
  return static_cast<const char*>(__builtin_frame_address(0)) < low;
}

}  // namespace vams
