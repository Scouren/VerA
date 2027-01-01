// A unit-test harness in one header: no dependency to fetch, nothing to configure.
// (Swap in doctest or GoogleTest if you prefer; the tests only use TEST / CHECK / CHECK_EQ.)
#pragma once
#include <concepts>
#include <cstdio>
#include <format>
#include <string>
#include <string_view>
#include <vector>

namespace ut {

struct Test {
  const char* name;
  void (*fn)();
};
inline std::vector<Test>& registry() {
  static std::vector<Test> tests;
  return tests;
}
struct Register {
  Register(const char* name, void (*fn)()) { registry().push_back({name, fn}); }
};
inline int failures = 0;
inline void fail(const char* file, int line, const std::string& what) {
  ++failures;
  std::fputs(std::format("    {}:{}: {}\n", file, line, what).c_str(), stdout);
}

template <class T>
std::string show(const T& v) {
  if constexpr (std::is_enum_v<T>)
    return std::to_string(static_cast<long long>(v));
  else if constexpr (std::same_as<T, bool>)
    return v ? "true" : "false";
  else if constexpr (std::is_arithmetic_v<T>)
    return std::format("{}", v);
  else if constexpr (std::convertible_to<T, std::string_view>)
    return "\"" + std::string(std::string_view(v)) + "\"";
  else
    return "<value>";
}

}  // namespace ut

#define TEST(name)                                        \
  static void ut_##name();                                \
  static ::ut::Register ut_reg_##name(#name, &ut_##name); \
  static void ut_##name()

#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) ::ut::fail(__FILE__, __LINE__, "CHECK(" #c ") failed"); \
  } while (0)

#define CHECK_EQ(a, b)                                                                                             \
  do {                                                                                                             \
    const auto& ut_a = (a);                                                                                        \
    const auto& ut_b = (b);                                                                                        \
    if (!(ut_a == ut_b))                                                                                           \
      ::ut::fail(__FILE__, __LINE__, "CHECK_EQ(" #a ", " #b "): " + ::ut::show(ut_a) + " != " + ::ut::show(ut_b)); \
  } while (0)
