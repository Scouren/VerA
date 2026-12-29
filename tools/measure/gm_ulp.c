/* The error of src/gm against libquadmath (113 bits), and its special values against the C
 * library's. cc -O2 -Iruntime tools/measure/gm_ulp.c <build>/libvamsdev.a -lquadmath -lm; a.out [points]
 * [function]. a.out --refs N: N points of every range with the function's value as a sum of two
 * doubles, for unittests/math_refs.inc. */
#include <math.h>
#include <quadmath.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vams_gm.h"
typedef double (*f1)(double);
typedef double (*f2)(double, double);
typedef __float128 (*q1)(__float128);
typedef __float128 (*q2)(__float128, __float128);
static uint64_t s0 = 88172645463325252ull;
static uint64_t rnd(void) {
  s0 ^= s0 << 13;
  s0 ^= s0 >> 7;
  s0 ^= s0 << 17;
  return s0 * 2685821657736338717ull;
}
static double u01(void) {
  return (double)(rnd() >> 11) * 0x1p-53;
}
static double fromb(uint64_t b) {
  double d;
  memcpy(&d, &b, 8);
  return d;
}
static uint64_t tob(double d) {
  uint64_t b;
  memcpy(&b, &d, 8);
  return b;
}
/* lo .. hi: uniform, or uniform in the exponent from 2^elo to 2^ehi with either sign */
static double pick(double lo, double hi, int elo, int ehi, int k) {
  if (k & 1) return lo + (hi - lo) * u01();
  double v = ldexp(1 + u01(), elo + (int)(u01() * (ehi - elo)));
  if (lo < 0 && (rnd() & 1)) v = -v;
  return v;
}
static double ulps(double got, __float128 want) {
  double w = (double)want;
  if (isnan(got) || isnan(w)) return isnan(got) && isnan(w) ? 0 : 1e9;
  if (isinf(w) || isinf(got)) return w == got || fabsq(want) > 0x1.fffffffffffffp1023Q ? (got == w ? 0 : 1) : 1e9;
  int e;
  frexpq(want, &e);
  if (want == 0) return got == 0 ? 0 : 1e9;
  if (e < -1021) e = -1021;
  return (double)fabsq(((__float128)got - want) * scalbnq(1, 53 - e));
}
static int fails = 0;
static void report(const char* n, double w, double x, double y, double g, long cnt) {
  printf("%-6s max %.4f ulp at (%a, %a), C library there %.4f, %ld points\n", n, w, x, y, g, cnt);
  if (w >= 1) fails++;
}
struct One {
  const char* n;
  f1 f;
  q1 q;
  f1 c;
  double lo, hi;
  int elo, ehi;
} ones[] = {{"exp", vams_gm_exp, expq, exp, -745.5, 710, -60, 9},
            {"expm1", vams_gm_expm1, expm1q, expm1, -40, 710, -60, 9},
            {"exp+", vams_gm_exp, expq, exp, -1, 1, -10, 1},
            {"expm1+", vams_gm_expm1, expm1q, expm1, -.5, .5, -10, 1},
            {"log", vams_gm_log, logq, log, 0, 4, -1074, 1023},
            {"log+", vams_gm_log, logq, log, .9, 1.1, -3, 3},
            {"log10", vams_gm_log10, log10q, log10, 0, 4, -1074, 1023},
            {"log10+", vams_gm_log10, log10q, log10, .9, 1.1, -3, 3},
            {"log1p", vams_gm_log1p, log1pq, log1p, -1, 4, -100, 1023},
            {"log1p+", vams_gm_log1p, log1pq, log1p, -.1, .1, -60, -1},
            {"sin", vams_gm_sin, sinq, sin, -10, 10, -30, 17},
            {"sin+", vams_gm_sin, sinq, sin, -1e6, 1e6, 15, 1023},
            {"cos", vams_gm_cos, cosq, cos, -10, 10, -30, 17},
            {"cos+", vams_gm_cos, cosq, cos, -1e6, 1e6, 15, 1023},
            {"tan", vams_gm_tan, tanq, tan, -10, 10, -30, 17},
            {"tan+", vams_gm_tan, tanq, tan, -1e6, 1e6, 15, 1023},
            {"asin", vams_gm_asin, asinq, asin, -1, 1, -30, 0},
            {"acos", vams_gm_acos, acosq, acos, -1, 1, -30, 0},
            {"atan", vams_gm_atan, atanq, atan, -20, 20, -30, 60},
            {"atan+", vams_gm_atan, atanq, atan, -1, 1, -5, 5},
            {"sinh", vams_gm_sinh, sinhq, sinh, -711, 711, -30, 9},
            {"sinh+", vams_gm_sinh, sinhq, sinh, -1, 1, -3, 4},
            {"cosh", vams_gm_cosh, coshq, cosh, -711, 711, -30, 9},
            {"cosh+", vams_gm_cosh, coshq, cosh, -1, 1, -3, 4},
            {"tanh", vams_gm_tanh, tanhq, tanh, -25, 25, -30, 5},
            {"tanh+", vams_gm_tanh, tanhq, tanh, -1, 1, -3, 4},
            {"asinh", vams_gm_asinh, asinhq, asinh, -10, 10, -60, 1023},
            {"asinh+", vams_gm_asinh, asinhq, asinh, -1, 1, -5, 5},
            {"acosh", vams_gm_acosh, acoshq, acosh, 1, 10, 0, 1023},
            {"acosh+", vams_gm_acosh, acoshq, acosh, 1, 1.1, 0, 3},
            {"atanh", vams_gm_atanh, atanhq, atanh, -1, 1, -60, 0},
            {"atanh+", vams_gm_atanh, atanhq, atanh, -.1, .1, -5, 0}};
struct Two {
  const char* n;
  f2 f;
  q2 q;
  f2 c;
  double lo, hi;
  int elo, ehi;
  double lo2, hi2;
  int elo2, ehi2;
} twos[] = {{"pow", vams_gm_pow, powq, pow, 0, 20, -100, 100, -10, 10, -5, 7},
            {"pow+", vams_gm_pow, powq, pow, .9, 1.1, -1, 1, -5000, 5000, 5, 14},
            {"pow1", vams_gm_pow, powq, pow, .99999, 1.00001, 0, 1, -7e7, 7e7, 22, 26},
            {"atan2", vams_gm_atan2, atan2q, atan2, -5, 5, -300, 300, -5, 5, -300, 300},
            {"atan2+", vams_gm_atan2, atan2q, atan2, -5, 5, -5, 5, -5, 5, -5, 5},
            {"atan2x", vams_gm_atan2, atan2q, atan2, -5, 5, -1074, 1023, -5, 5, -1074, 1023},
            {"hypot", vams_gm_hypot, hypotq, hypot, -5, 5, -1074, 1023, -5, 5, -1074, 1023},
            {"hypot+", vams_gm_hypot, hypotq, hypot, -5, 5, -2, 2, -5, 5, -2, 2}};
static int same(double a, double b) {
  return (isnan(a) && isnan(b)) || tob(a) == tob(b);
}
static void ref(const char* n, double x, double y, __float128 q) {
  double hi = (double)q;
  if (!isfinite(hi) || fabs(hi) < 0x1p-960) return;
  int len = (int)strcspn(n, "+1x");
  if (!strncmp(n, "expm1", 5)) len = 5;
  if (!strncmp(n, "log1", 4)) len = 5;
  if (!strcmp(n, "exp") || !strcmp(n, "exp+")) len = 3;
  printf("{\"%.*s\", %a, %a, %a, %a},\n", len, n, x, y, hi, (double)(q - hi));
}
static int refs(int n) {
  puts("// function, x, y, its value as hi + lo; written by tools/measure/gm_ulp.c --refs (libquadmath)");
  for (size_t t = 0; t < sizeof ones / sizeof *ones; t++)
    for (int k = 0; k < n; k++) {
      double x = pick(ones[t].lo, ones[t].hi, ones[t].elo, ones[t].ehi, k);
      ref(ones[t].n, x, 0, ones[t].q(x));
    }
  for (size_t t = 0; t < sizeof twos / sizeof *twos; t++)
    for (int k = 0; k < n; k++) {
      struct Two* o = &twos[t];
      double x = pick(o->lo, o->hi, o->elo, o->ehi, k), y = pick(o->lo2, o->hi2, o->elo2, o->ehi2, k >> 1);
      ref(o->n, x, y, o->q(x, y));
    }
  return 0;
}
int main(int argc, char** argv) {
  if (argc > 2 && !strcmp(argv[1], "--refs")) return refs(atoi(argv[2]));
  long n = argc > 1 ? atol(argv[1]) : 200000;
  const char* only = argc > 2 ? argv[2] : "";
  for (size_t t = 0; t < sizeof ones / sizeof *ones; t++) {
    struct One* o = &ones[t];
    if (strncmp(o->n, only, strlen(only))) continue;
    double w = 0, at = 0, lib = 0;
    for (long k = 0; k < n; k++) {
      double x = pick(o->lo, o->hi, o->elo, o->ehi, (int)k);
      __float128 q = o->q(x);
      double e = ulps(o->f(x), q);
      if (e > w) w = e, at = x, lib = ulps(o->c(x), q);
    }
    report(o->n, w, at, 0, lib, n);
  }
  for (size_t t = 0; t < sizeof twos / sizeof *twos; t++) {
    struct Two* o = &twos[t];
    if (strncmp(o->n, only, strlen(only))) continue;
    double w = 0, ax = 0, ay = 0, lib = 0;
    for (long k = 0; k < n; k++) {
      double x = pick(o->lo, o->hi, o->elo, o->ehi, (int)k), y = pick(o->lo2, o->hi2, o->elo2, o->ehi2, (int)(k >> 1));
      __float128 q = o->q(x, y);
      double e = ulps(o->f(x, y), q);
      if (e > w) w = e, ax = x, ay = y, lib = ulps(o->c(x, y), q);
    }
    report(o->n, w, ax, ay, lib, n);
  }
  long bad = 0;
  for (long k = 0; k < n * 4; k++) {
    double x = k & 1 ? fromb(rnd()) : pick(-1e3, 1e3, -60, 60, (int)(k >> 1)),
           y = k & 2 ? fromb(rnd()) : pick(-10, 10, -60, 60, (int)(k >> 2));
    if (!same(vams_gm_fmod(x, y), fmod(x, y)) && bad++ < 5)
      printf("fmod(%a, %a) = %a, not %a\n", x, y, vams_gm_fmod(x, y), fmod(x, y));
  }
  /* special values: the C library's */
  double sp[] = {0.0,
                 -0.0,
                 1,
                 -1,
                 INFINITY,
                 -INFINITY,
                 NAN,
                 0x1p-1074,
                 -0x1p-1074,
                 0x1p-1022,
                 0x1.fffffffffffffp1023,
                 -0x1.fffffffffffffp1023,
                 0.5,
                 -0.5,
                 2,
                 -2,
                 3,
                 -3,
                 1e300,
                 -1e300,
                 1e-300,
                 0x1p52,
                 0x1p53,
                 0x1p54,
                 -0x1.0000000000001p52,
                 -0x1.0000000000001p53,
                 1.5,
                 -2.5,
                 709.9,
                 -745.2,
                 -800,
                 800,
                 0x1.fffffffffffffp-1,
                 0x1.0000000000001p0,
                 0x1p-60,
                 -0x1p-60};
  int m = sizeof sp / sizeof *sp;
  for (size_t t = 0; t < sizeof ones / sizeof *ones; t++)
    for (int i = 0; i < m; i++) {
      double g = ones[t].f(sp[i]), c = ones[t].c(sp[i]);
      if (!same(g, c) && !(isfinite(g) && isfinite(c) && ulps(g, ones[t].q(sp[i])) < 1 && signbit(g) == signbit(c)))
        printf("%s(%a) = %a, not %a\n", ones[t].n, sp[i], g, c), bad++;
    }
  twos[sizeof twos / sizeof *twos - 1].n = "hypot";
  for (size_t t = 0; t < sizeof twos / sizeof *twos; t++)
    for (int i = 0; i < m; i++)
      for (int j = 0; j < m; j++) {
        double g = twos[t].f(sp[i], sp[j]), c = twos[t].c(sp[i], sp[j]);
        if (!same(g, c) &&
            !(isfinite(g) && isfinite(c) && ulps(g, twos[t].q(sp[i], sp[j])) < 1 && signbit(g) == signbit(c)))
          printf("%s(%a, %a) = %a, not %a\n", twos[t].n, sp[i], sp[j], g, c), bad++;
      }
  for (int i = 0; i < m; i++)
    for (int j = 0; j < m; j++)
      if (!same(vams_gm_fmod(sp[i], sp[j]), fmod(sp[i], sp[j])))
        printf("fmod(%a, %a) = %a, not %a\n", sp[i], sp[j], vams_gm_fmod(sp[i], sp[j]), fmod(sp[i], sp[j])), bad++;
  printf("%d function ranges at or above 1 ulp, %ld wrong special values or remainders\n", fails, bad);
  return fails || bad;
}
