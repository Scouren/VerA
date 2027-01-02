// Project-wide basics: the internal-error path and the two assertion macros.
// This is C++23. std::span, std::bit_cast, std::source_location, [[likely]], concepts,
// consteval, std::expected, std::to_underlying, std::unreachable and `if consteval` are
// used directly; there are no home-grown stand-ins for them.
#pragma once
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <source_location>
#include <span>
#include <type_traits>
#include <utility>

namespace vams {

constexpr uint32_t kNone32 = 0xFFFFFFFFu;

// Internal compiler error: a bug in the compiler, never the user's fault.
[[noreturn]] inline void ice(const char* msg, std::source_location where = std::source_location::current()) {
  std::fprintf(stderr,
               "vera: internal compiler error: %s\n  at %s:%u in %s\n"
               "  this is a bug in the compiler, not an error in your source\n",
               msg, where.file_name(), static_cast<unsigned>(where.line()), where.function_name());
  std::abort();
}

// The std::new_handler of the compiler and of the programs it makes: no fault of the compiler.
[[noreturn]] inline void outOfMemory() {
  std::fflush(stdout);
  std::fputs("vera: out of memory\n", stderr);
  std::_Exit(2);
}
// What `operator new` does where there is no memory, for who calls malloc: the handler that the program has set (vera and what it
// compiles have set outOfMemory), and where there is none, in a library, an exception.
[[noreturn]] inline void allocationFailed() {
  if (const std::new_handler handler = std::get_new_handler()) handler();
  throw std::bad_alloc();
}

// An assertion that works in both worlds: during constant evaluation a failure is a
// compile error (the throw), at run time it is an internal compiler error.
constexpr void check(bool ok, const char* what, std::source_location where = std::source_location::current()) {
  if (ok) [[likely]]
    return;
  if consteval {
    throw what;
  } else {
    ice(what, where);
  }
}

// Index of an enumerator, for table lookups: `kTable[idx(kind)]`.
template <class E>
  requires std::is_enum_v<E>
constexpr size_t idx(E e) {
  return static_cast<size_t>(std::to_underlying(e));
}

}  // namespace vams

// The only reason these are macros: stringising the condition, and compiling the
// hot-path variant away in release builds.
#define VAMS_ASSERT(c) ::vams::check(static_cast<bool>(c), "assertion failed: " #c)
#ifdef NDEBUG
#define VAMS_DASSERT(c) ((void)0)
#else
#define VAMS_DASSERT(c) VAMS_ASSERT(c)
#endif
