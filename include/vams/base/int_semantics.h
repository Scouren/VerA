// The arithmetic of the Verilog-A `integer` type (LRM 3.2: 32-bit signed, two's
// complement), shared by constant evaluation and the AMIR interpreter so that a folded
// constant and a value computed at run time agree. Standard library only.
#pragma once
#include <bit>
#include <cmath>
#include <cstdint>

namespace vams {

// The low 32 bits of an integral value, as a signed integer (two's complement wrap).
inline int64_t wrapInt32(int64_t v) {
  return static_cast<int32_t>(static_cast<uint32_t>(static_cast<uint64_t>(v)));
}
inline double wrapInt32(double v) {
  if (!std::isfinite(v)) return 0.0;
  if (std::fabs(v) < 9.2e18) return static_cast<double>(wrapInt32(static_cast<int64_t>(v)));
  return 0.0;  // beyond 64 bits the low 32 bits are 0
}

// A real converted to integer (LRM 4.2.1.1): rounded half away from zero; a value beyond
// the 32-bit range saturates; NaN is 0.
inline int64_t realToInt32(double v) {
  if (!(v == v)) return 0;
  v = std::round(v);
  if (v >= 2147483647.0) return 2147483647;
  if (v <= -2147483648.0) return -2147483648LL;
  return static_cast<int64_t>(v);
}

// x ** y for integers (LRM 4.2.4, table 4-7): a negative exponent gives 0 except for a
// base of 1 or -1; 0 ** negative is taken as 0.
inline int64_t powInt32(int64_t x, int64_t y) {
  if (y < 0) {
    if (x == 1) return 1;
    if (x == -1) return (y % 2) ? -1 : 1;
    return 0;
  }
  uint32_t result = 1, base = static_cast<uint32_t>(static_cast<uint64_t>(x));
  for (uint64_t e = static_cast<uint64_t>(y); e != 0; e >>= 1) {
    if (e & 1) result *= base;
    base *= base;
  }
  return static_cast<int32_t>(result);
}

// ---- Type::Long: integers wider than 32 bits, held as 64 two's complement bits ----------------
// An AMIR value of type Long carries the bits in its double slot.
inline int64_t longOf(double slot) {
  return std::bit_cast<int64_t>(slot);
}
inline double longSlot(int64_t v) {
  return std::bit_cast<double>(v);
}

// A real converted to a 64-bit integer: rounded half away from zero, saturating; NaN is 0.
inline int64_t realToInt64(double v) {
  if (!(v == v)) return 0;
  v = std::round(v);
  if (v >= 9223372036854775807.0) return INT64_MAX;
  if (v <= -9223372036854775808.0) return INT64_MIN;
  return static_cast<int64_t>(v);
}

// A real that becomes the value of an integer parameter: a whole number of at most 64 bits keeps its low 32 bits (4294967295 is the
// pattern of -1), anything else is rounded and saturates.
inline int64_t realToIntParam(double v) {
  return v == std::trunc(v) && std::fabs(v) < 9.2e18 ? wrapInt32(static_cast<int64_t>(v)) : realToInt32(v);
}

// The 64-bit operations (wrapping; a division by 0 is 0, as for 32-bit integers).
inline int64_t addInt64(int64_t x, int64_t y) {
  return static_cast<int64_t>(static_cast<uint64_t>(x) + static_cast<uint64_t>(y));
}
inline int64_t subInt64(int64_t x, int64_t y) {
  return static_cast<int64_t>(static_cast<uint64_t>(x) - static_cast<uint64_t>(y));
}
inline int64_t mulInt64(int64_t x, int64_t y) {
  return static_cast<int64_t>(static_cast<uint64_t>(x) * static_cast<uint64_t>(y));
}
inline int64_t divInt64(int64_t x, int64_t y) {
  return y == 0 ? 0 : y == -1 ? subInt64(0, x) : x / y;
}
inline int64_t modInt64(int64_t x, int64_t y) {
  return y == 0 || y == -1 ? 0 : x % y;
}
inline int64_t udivInt64(int64_t x, int64_t y) {
  return y == 0 ? 0 : static_cast<int64_t>(static_cast<uint64_t>(x) / static_cast<uint64_t>(y));
}
inline int64_t umodInt64(int64_t x, int64_t y) {
  return y == 0 ? 0 : static_cast<int64_t>(static_cast<uint64_t>(x) % static_cast<uint64_t>(y));
}
inline int64_t powInt64(int64_t x, int64_t y) {
  if (y < 0) {
    if (x == 1) return 1;
    if (x == -1) return (y % 2) ? -1 : 1;
    return 0;
  }
  uint64_t result = 1, base = static_cast<uint64_t>(x);
  for (uint64_t e = static_cast<uint64_t>(y); e != 0; e >>= 1) {
    if (e & 1) result *= base;
    base *= base;
  }
  return static_cast<int64_t>(result);
}
// Shifts: the count is unsigned (a negative count is a huge one); 64 or more vacates every bit.
inline int64_t shlInt64(int64_t x, int64_t n) {
  return static_cast<uint64_t>(n) >= 64 ? 0 : static_cast<int64_t>(static_cast<uint64_t>(x) << n);
}
inline int64_t lshrInt64(int64_t x, int64_t n) {
  return static_cast<uint64_t>(n) >= 64 ? 0 : static_cast<int64_t>(static_cast<uint64_t>(x) >> n);
}
inline int64_t ashrInt64(int64_t x, int64_t n) {
  return static_cast<uint64_t>(n) >= 64 ? (x < 0 ? -1 : 0) : x >> n;
}

}  // namespace vams
