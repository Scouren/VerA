// VERA_TIME_MODULES=1: what each stage of a compilation took, in this thread's processor time, on stderr (measurements).
#pragma once
#include <ctime>

#include <cstdio>
#include <cstdlib>

namespace vams {
inline void endStage(const char* name) {  // ... since the last one
  static const bool on = std::getenv("VERA_TIME_MODULES") != nullptr;
  if (!on) return;
  static thread_local double last = 0;
  timespec t;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
  const double now = double(t.tv_sec) + 1e-9 * double(t.tv_nsec);
  std::fprintf(stderr, "vera stage: %7.3f s %s\n", now - last, name);
  last = now;
}
}  // namespace vams
