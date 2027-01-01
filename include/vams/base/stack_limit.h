// The stack of the calling thread. The recursions of the compiler (the parser, the walks over its
// trees) and of a design (functions, constant functions) run on it, and how much one level takes
// depends on the expression it is in: a limit on the number of levels alone does not keep them inside.
#pragma once
#include <pthread.h>

#include <cstddef>

namespace vams {

struct Stack {
  const char* low = nullptr;
  size_t size = 0;  // 0 where the system does not say
};
inline Stack threadStack() {
  Stack s;
  pthread_attr_t attr;
  if (pthread_getattr_np(pthread_self(), &attr) == 0) {
    void* base = nullptr;
    size_t size = 0;
    if (pthread_attr_getstack(&attr, &base, &size) == 0) s = {static_cast<const char*>(base), size};
    pthread_attr_destroy(&attr);
  }
  return s;
}

// Whether less than an eighth of this thread's stack is left (64 MB of the 512 that everything
// here runs on: enough for the deepest expression the parser takes).
inline bool stackNearlyGone() {
  static thread_local const Stack stack = threadStack();
  return static_cast<const char*>(__builtin_frame_address(0)) < stack.low + stack.size / 8;
}

}  // namespace vams
