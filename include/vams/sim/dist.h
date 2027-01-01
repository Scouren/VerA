// `$random` and the probabilistic distribution functions of IEEE 1364-2005 17.9. The
// standard fixes their algorithm (17.9.3) so that every simulator draws the same
// sequence from the same seed; these are those functions, on 32-bit integers.
//
// Plain functions over a seed the caller owns: the reference simulator and compiled
// code call the same ones.
#pragma once
#include <cstdint>

namespace vams::dist {

// 17.9.1: `$random(seed)`: a signed 32-bit number; the seed is updated.
int32_t random(int32_t& seed);
// 17.9.2. Each returns the drawn number and updates the seed. `ok` is set to false when
// an argument is outside the function's domain (a mean or a degree of freedom that is
// not positive); the result is then 0 and the caller warns.
int32_t uniform(int32_t& seed, int32_t start, int32_t end);
int32_t normal(int32_t& seed, int32_t mean, int32_t deviation);
int32_t exponential(int32_t& seed, int32_t mean, bool& ok);
int32_t poisson(int32_t& seed, int32_t mean, bool& ok);
int32_t chiSquare(int32_t& seed, int32_t degrees, bool& ok);
int32_t t(int32_t& seed, int32_t degrees, bool& ok);
int32_t erlang(int32_t& seed, int32_t k, int32_t mean, bool& ok);

// Verilog-AMS 9.13.2 ($rdist_*, Table 9-26): the same listing, its doubles before they
// are rounded to an integer; real bounds and means. The caller checks the domain
// (outsideDomain, or a positive mean and a positive integer count).
double uniformR(int32_t& seed, double start, double end);
double normalR(int32_t& seed, double mean, double deviation);
double exponentialR(int32_t& seed, double mean);
double poissonR(int32_t& seed, double mean);
double chiSquareR(int32_t& seed, int32_t degrees);
double tR(int32_t& seed, int32_t degrees);
double erlangR(int32_t& seed, int32_t k, double mean);

// The same by number: `b` is the second argument after the seed of those that have two.
enum class RealDist : uint8_t { Uniform, Normal, Exponential, Poisson, ChiSquare, T, Erlang };
constexpr uint32_t parameterCount(RealDist d) {
  return d == RealDist::Uniform || d == RealDist::Normal || d == RealDist::Erlang ? 2 : 1;
}
double drawReal(RealDist d, int32_t& seed, double a, double b);
// The argument of the call (1: the first after the seed) that 9.13.2 does not allow, and why; 0: none.
struct DomainError {
  uint32_t argument = 0;
  const char* name = "";
  const char* rule = "";
};
DomainError outsideDomain(RealDist d, double a, double b);

}  // namespace vams::dist
