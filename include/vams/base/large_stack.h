// The LRM bounds no nesting depth, and the parser, the walks over its trees and the execution of a
// design recurse: they run on a stack of their own (reserved, not committed until it is used).
#pragma once
#include <pthread.h>

#include <cstddef>
#include <type_traits>

namespace vams {

inline constexpr size_t kLargeStack = size_t(512) << 20;

// Calls f() on a thread with kLargeStack bytes of stack and waits for it; on this thread if none can be made.
template <class F>
void onLargeStack(F&& f) {
  pthread_attr_t attributes;
  pthread_t thread;
  const auto call = [](void* function) -> void* {
    (*static_cast<std::remove_reference_t<F>*>(function))();
    return nullptr;
  };
  const bool started = pthread_attr_init(&attributes) == 0 &&
                       pthread_attr_setstacksize(&attributes, kLargeStack) == 0 &&
                       pthread_create(&thread, &attributes, call, &f) == 0;
  pthread_attr_destroy(&attributes);
  if (started)
    pthread_join(thread, nullptr);
  else
    f();
}

}  // namespace vams
