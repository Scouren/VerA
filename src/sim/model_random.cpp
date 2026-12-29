// The random functions of a model (LRM 9.13): $random, $dist_*, $rdist_* over the algorithms of vams/sim/dist.h.
#include <cmath>
#include <cstdint>
#include <string>

#include "vams/sim/context.h"
#include "vams/sim/dist.h"
#include "vams/sim/task_args.h"

using vams::ScanItem;
using vams::sim::number;

// The random functions (LRM 9.13): the algorithm of IEEE 1364-2005 17.9.3 (vams::dist),
// which Verilog-AMS 9.13.3 names for its own as well (Table 9-26). With a seed argument
// (an integer, inout) the value is a function of the seed, which the listing advances and
// which is handed back as item 0 of the context's scan list for the caller to store in
// the seed variable (sema gives a literal seed a hidden variable of its own). Without one
// the seed is drawn from the context's own sequence (xorshift64), restarted by
// vams_ctx_reset. An argument outside a function's domain (9.13.2: a mean or a count
// that is not greater than zero, a count that is not an integer) fails the evaluation.
namespace {
uint32_t nextRandom(vams_ctx* ctx) {
  uint64_t& x = ctx->random;
  x ^= x << 13;
  x ^= x >> 7;
  x ^= x << 17;
  return static_cast<uint32_t>(x >> 16);
}
struct Draw {
  vams_ctx* ctx;
  bool seeded = false;
  int32_t seed = 0;
  ~Draw() {
    if (!seeded) return;
    ScanItem item;
    item.kind = ScanItem::Integer;
    item.i = seed;
    ctx->scanned.assign(1, item);
  }
};
Draw draw(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d{ctx};
  if (nargs > 0 && args[0].kind == VAMS_ARG_INTEGER) {
    d.seeded = true;
    d.seed = static_cast<int32_t>(args[0].integer);
  } else {
    d.seed = static_cast<int32_t>(nextRandom(ctx));
  }
  return d;
}
bool domainFail(vams_ctx* ctx, const char* fn, const char* what) {
  if (ctx->failure.empty())
    ctx->failure = std::string(fn) + ": the " + what + " shall be greater than zero (LRM 9.13.2)";
  return false;
}
// A mean: greater than zero.
bool mean(vams_ctx* ctx, const char* fn, double m) {
  return m > 0.0 || domainFail(ctx, fn, "mean");
}
// A count (degrees of freedom, Erlang's k): a positive integer of 32 bits.
bool count(vams_ctx* ctx, const char* fn, double x, const char* what, int32_t& out) {
  if (!(x > 0.0)) return domainFail(ctx, fn, what);
  if (x != std::floor(x) || x > 2147483647.0) {
    if (ctx->failure.empty())
      ctx->failure = std::string(fn) + ": the " + what + " shall be an integer that 32 bits can hold (LRM 9.13.2)";
    return false;
  }
  out = static_cast<int32_t>(x);
  return true;
}
int32_t intArg(const vams_arg* args, uint32_t nargs, uint32_t k) {
  double x = number(args, nargs, k, 0.0);
  if (!(x >= -2147483648.0)) return INT32_MIN;
  if (!(x <= 2147483647.0)) return INT32_MAX;
  return static_cast<int32_t>(std::round(x));  // half away from zero (LRM 4.2.1.1)
}
}  // namespace

extern "C" {

double vams_sys_random(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  return static_cast<double>(vams::dist::random(d.seed));
}

double vams_sys_rdist_uniform(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  const double start = number(args, nargs, 1, 0.0), end = number(args, nargs, 2, 1.0);
  if (start < end) return vams::dist::uniformR(d.seed, start, end);
  if (ctx->failure.empty())
    ctx->failure = "$rdist_uniform: the start value shall be smaller than the end value (LRM 9.13.2)";
  return 0.0;
}

double vams_sys_rdist_normal(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  return vams::dist::normalR(d.seed, number(args, nargs, 1, 0.0), number(args, nargs, 2, 1.0));
}

double vams_sys_rdist_exponential(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  double m = number(args, nargs, 1, 1.0);
  return mean(ctx, "$rdist_exponential", m) ? vams::dist::exponentialR(d.seed, m) : 0.0;
}

double vams_sys_rdist_poisson(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  double m = number(args, nargs, 1, 1.0);
  return mean(ctx, "$rdist_poisson", m) ? vams::dist::poissonR(d.seed, m) : 0.0;
}

double vams_sys_rdist_chi_square(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  int32_t df = 0;
  return count(ctx, "$rdist_chi_square", number(args, nargs, 1, 1.0), "degree of freedom", df)
             ? vams::dist::chiSquareR(d.seed, df)
             : 0.0;
}

double vams_sys_rdist_t(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  int32_t df = 0;
  return count(ctx, "$rdist_t", number(args, nargs, 1, 1.0), "degree of freedom", df) ? vams::dist::tR(d.seed, df)
                                                                                      : 0.0;
}

double vams_sys_rdist_erlang(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  int32_t k = 0;
  double m = number(args, nargs, 2, 1.0);
  if (!count(ctx, "$rdist_erlang", number(args, nargs, 1, 1.0), "k-stage count", k) || !mean(ctx, "$rdist_erlang", m))
    return 0.0;
  return vams::dist::erlangR(d.seed, k, m);
}

// The integer family (IEEE 1364 17.9.2, in the analog context by Verilog-AMS Table 9-10).
double vams_sys_dist_uniform(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  return vams::dist::uniform(d.seed, intArg(args, nargs, 1), intArg(args, nargs, 2));
}

double vams_sys_dist_normal(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  return vams::dist::normal(d.seed, intArg(args, nargs, 1), intArg(args, nargs, 2));
}

// 17.9.3 rounds the listing's double half away from zero; a value 32 bits cannot hold
// (an Erlang product that underflowed to 0: an infinite draw) fails.
static double rounded(vams_ctx* ctx, const char* fn, double r) {
  if (!(std::fabs(r) < 2147483647.5)) {
    if (ctx->failure.empty())
      ctx->failure = std::string(fn) + ": the drawn value cannot be represented as an integer (LRM 9.13.2)";
    return 0.0;
  }
  return r >= 0 ? std::floor(r + 0.5) : -std::floor(-r + 0.5);
}

double vams_sys_dist_exponential(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  int32_t m = intArg(args, nargs, 1);
  return mean(ctx, "$dist_exponential", m) ? rounded(ctx, "$dist_exponential", vams::dist::exponentialR(d.seed, m))
                                           : 0.0;
}

double vams_sys_dist_poisson(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  int32_t m = intArg(args, nargs, 1);
  return mean(ctx, "$dist_poisson", m) ? vams::dist::poissonR(d.seed, m) : 0.0;
}

double vams_sys_dist_chi_square(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  int32_t df = 0;
  return count(ctx, "$dist_chi_square", intArg(args, nargs, 1), "degree of freedom", df)
             ? rounded(ctx, "$dist_chi_square", vams::dist::chiSquareR(d.seed, df))
             : 0.0;
}

double vams_sys_dist_t(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  int32_t df = 0;
  return count(ctx, "$dist_t", intArg(args, nargs, 1), "degree of freedom", df)
             ? rounded(ctx, "$dist_t", vams::dist::tR(d.seed, df))
             : 0.0;
}

double vams_sys_dist_erlang(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  int32_t k = 0, m = intArg(args, nargs, 2);
  if (!count(ctx, "$dist_erlang", intArg(args, nargs, 1), "k-stage count", k) || !mean(ctx, "$dist_erlang", m))
    return 0.0;
  return rounded(ctx, "$dist_erlang", vams::dist::erlangR(d.seed, k, m));
}

}  // extern "C"
