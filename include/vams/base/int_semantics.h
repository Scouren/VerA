// The arithmetic of the Verilog-A `integer` type (LRM 3.2: 32-bit signed, two's
// complement), shared by constant evaluation and the AMIR interpreter so that a folded
// constant and a value computed at run time agree. Standard library only.
#pragma once
#include <cmath>
#include <cstdint>

namespace vams {

// The low 32 bits of an integral value, as a signed integer (two's complement wrap).
inline int64_t wrapInt32(int64_t v) { return static_cast<int32_t>(static_cast<uint32_t>(static_cast<uint64_t>(v))); }
inline double wrapInt32(double v) {
  if (!std::isfinite(v)) return 0.0;
  if (std::fabs(v) < 9.2e18) return static_cast<double>(wrapInt32(static_cast<int64_t>(v)));
  return 0.0;   // beyond 64 bits the low 32 bits are 0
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

}  // namespace vams
