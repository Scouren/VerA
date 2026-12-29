// The algorithm of IEEE 1364-2005 17.9.3, written for 32-bit integers.
#include "vams/sim/dist.h"

#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

namespace vams::dist {
namespace {

const int32_t kMax = std::numeric_limits<int32_t>::max();
const int32_t kMin = std::numeric_limits<int32_t>::min();

double uniformReal(int32_t& seed, double start, double end) {
  const double d = 0.00000011920928955078125;
  double a, b, c;
  if (seed == 0) seed = 259341593;
  if (start >= end) {
    a = 0.0;
    b = 2147483647.0;
  } else {
    a = start;
    b = end;
  }
  uint32_t s = 69069u * static_cast<uint32_t>(seed) + 1u;
  seed = static_cast<int32_t>(s);
  // The 23 high bits become the mantissa of a float in [1, 2).
  uint32_t bits = (s >> 9) | 0x3f800000u;
  float f;
  std::memcpy(&f, &bits, sizeof f);
  c = static_cast<double>(f);
  c = c + (c * d);
  c = ((b - a) * (c - 1.0)) + a;
  return c;
}

int32_t roundHalfAway(double r) {
  if (r >= 0) return static_cast<int32_t>(static_cast<int64_t>(r + 0.5));
  r = -r;
  return static_cast<int32_t>(-static_cast<int64_t>(r + 0.5));
}

double normalReal(int32_t& seed, double mean, double deviation) {
  double v1 = 0.0, v2 = 0.0, s = 1.0;
  while (s >= 1.0 || s == 0.0) {
    v1 = uniformReal(seed, -1, 1);
    v2 = uniformReal(seed, -1, 1);
    s = v1 * v1 + v2 * v2;
  }
  s = v1 * std::sqrt(-2.0 * std::log(s) / s);
  return s * deviation + mean;
}

double exponentialReal(int32_t& seed, double mean) {
  double n = uniformReal(seed, 0, 1);
  if (n != 0) n = -std::log(n) * mean;
  return n;
}

double chiSquareReal(int32_t& seed, int32_t degrees) {
  double x;
  if (degrees % 2) {
    x = normalReal(seed, 0, 1);
    x = x * x;
  } else {
    x = 0.0;
  }
  for (int32_t k = 2; k <= degrees; k = k + 2) x = x + 2 * exponentialReal(seed, 1);
  return x;
}

double poissonReal(int32_t& seed, double mean) {
  int32_t n = 0;
  double q = -mean;
  double p = std::exp(q);
  q = uniformReal(seed, 0, 1);
  while (p < q) {
    n++;
    q = uniformReal(seed, 0, 1) * q;
  }
  return n;
}

double tReal(int32_t& seed, int32_t degrees) {
  double chi2 = chiSquareReal(seed, degrees);
  double root = std::sqrt(chi2 / static_cast<double>(degrees));
  return normalReal(seed, 0, 1) / root;
}

double erlangReal(int32_t& seed, int32_t k, double mean) {
  double x = 1.0;
  for (int32_t i = 1; i <= k; i++) x = x * uniformReal(seed, 0, 1);
  return -mean * std::log(x) / static_cast<double>(k);
}

}  // namespace

// The real-valued forms (Verilog-AMS 9.13.2, Table 9-26): the listing's doubles before
// they are rounded to an integer.
double uniformR(int32_t& seed, double start, double end) {
  return uniformReal(seed, start, end);
}
double normalR(int32_t& seed, double mean, double deviation) {
  return normalReal(seed, mean, deviation);
}
double exponentialR(int32_t& seed, double mean) {
  return exponentialReal(seed, mean);
}
double poissonR(int32_t& seed, double mean) {
  return poissonReal(seed, mean);
}
double chiSquareR(int32_t& seed, int32_t degrees) {
  return chiSquareReal(seed, degrees);
}
double tR(int32_t& seed, int32_t degrees) {
  return tReal(seed, degrees);
}
double erlangR(int32_t& seed, int32_t k, double mean) {
  return erlangReal(seed, k, mean);
}

int32_t uniform(int32_t& seed, int32_t start, int32_t end) {
  double r;
  int64_t i;
  if (start >= end) return start;
  if (end != kMax) {
    int64_t e = int64_t(end) + 1;
    r = uniformReal(seed, start, static_cast<int32_t>(e));
    i = r >= 0 ? static_cast<int64_t>(r) : static_cast<int64_t>(r - 1);
    if (i < start) i = start;
    if (i >= e) i = e - 1;
  } else if (start != kMin) {
    int64_t s = int64_t(start) - 1;
    r = uniformReal(seed, static_cast<int32_t>(s), end) + 1.0;
    i = r >= 0 ? static_cast<int64_t>(r) : static_cast<int64_t>(r - 1);
    if (i <= s) i = s + 1;
    if (i > end) i = end;
  } else {
    r = (uniformReal(seed, start, end) + 2147483648.0) / 4294967295.0;
    r = r * 4294967296.0 - 2147483648.0;
    i = r >= 0 ? static_cast<int64_t>(r) : static_cast<int64_t>(r - 1);
  }
  return static_cast<int32_t>(i);
}

int32_t random(int32_t& seed) {
  return uniform(seed, kMin, kMax);
}

int32_t normal(int32_t& seed, int32_t mean, int32_t deviation) {
  return roundHalfAway(normalReal(seed, mean, deviation));
}

int32_t exponential(int32_t& seed, int32_t mean, bool& ok) {
  ok = mean > 0;
  return ok ? roundHalfAway(exponentialReal(seed, mean)) : 0;
}

int32_t poisson(int32_t& seed, int32_t mean, bool& ok) {
  ok = mean > 0;
  return ok ? static_cast<int32_t>(poissonReal(seed, mean)) : 0;
}

int32_t chiSquare(int32_t& seed, int32_t degrees, bool& ok) {
  ok = degrees > 0;
  return ok ? roundHalfAway(chiSquareReal(seed, degrees)) : 0;
}

int32_t t(int32_t& seed, int32_t degrees, bool& ok) {
  ok = degrees > 0;
  return ok ? roundHalfAway(tReal(seed, degrees)) : 0;
}

int32_t erlang(int32_t& seed, int32_t k, int32_t mean, bool& ok) {
  ok = k > 0;
  return ok ? roundHalfAway(erlangReal(seed, k, mean)) : 0;
}

double drawReal(RealDist d, int32_t& seed, double a, double b) {
  switch (d) {
    case RealDist::Uniform: return uniformR(seed, a, b);
    case RealDist::Normal: return normalR(seed, a, b);
    case RealDist::Exponential: return exponentialR(seed, a);
    case RealDist::Poisson: return poissonR(seed, a);
    case RealDist::ChiSquare: return chiSquareR(seed, static_cast<int32_t>(a));
    case RealDist::T: return tR(seed, static_cast<int32_t>(a));
    case RealDist::Erlang: return erlangR(seed, static_cast<int32_t>(a), b);
  }
  std::unreachable();
}

DomainError outsideDomain(RealDist d, double a, double b) {
  constexpr const char* kMeanRule = "shall be greater than 0 (LRM 9.13.2)";
  const auto isCount = [](double x) {
    return x >= 1 && x <= 2147483647.0 && x == std::floor(x);
  };
  constexpr const char* kCountRule = "shall be an integer: a fractional or out-of-range count (LRM 9.13.2)";
  switch (d) {
    case RealDist::Uniform:
      if (!(a < b)) return {1, "start", "shall be smaller than the end value (LRM 9.13.2)"};
      return {};
    case RealDist::Normal: return {};
    case RealDist::Exponential:
    case RealDist::Poisson:
      if (!(a > 0)) return {1, "mean", kMeanRule};
      return {};
    case RealDist::ChiSquare:
    case RealDist::T:
      if (!isCount(a)) return {1, "degree_of_freedom", kCountRule};
      return {};
    case RealDist::Erlang:
      if (!isCount(a)) return {1, "k", kCountRule};
      if (!(b > 0)) return {2, "mean", kMeanRule};
      return {};
  }
  std::unreachable();
}

}  // namespace vams::dist
