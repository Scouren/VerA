// The math library on doubles (gm_kernels.h with O = Native). Compiled twice on x86-64: with the
// fused multiply-add of the CPU (gm_fma.cpp) and with one in software (gm.cpp), to the same bits.
#pragma once
#define VAMS_GM_INLINE [[gnu::always_inline]]
#include "gm_kernels.h"

#if defined(__FAST_MATH__)
#error "src/gm must be compiled without fast-math"
#endif

namespace {

struct Native {
  using F = double;
  using I = uint64_t;
  using M = bool;
  static I bits(F x) { return __builtin_bit_cast(I, x); }
  static F dbl(I x) { return __builtin_bit_cast(F, x); }
  static F sel(M m, F a, F b) { return m ? a : b; }
  static I sel(M m, I a, I b) { return m ? a : b; }
  static M odd(I x) { return (x & 1) != 0; }
  static M isNeg(F x) { return (bits(x) >> 63) != 0; }
  static M normalPositive(F x) { return (x >= 0x1p-1022) & (x < __builtin_inf()); }
  static M unordered(F a, F b) { return a != a || b != b; }
  static F abs(F x) { return __builtin_fabs(x); }
  static F withSign(F y, F x) { return __builtin_copysign(y, x); }
  static F sqrt(F x) { return __builtin_sqrt(x); }
  static F exponent(I t) { return static_cast<double>(static_cast<int64_t>(t) >> 52); }
  static F table16(const double (&t)[16], I i) { return t[i & 15]; }
  template <unsigned N>
  static I table(const uint64_t (&t)[N], I i) {
    return t[i];
  }
#if defined(__FMA__) || defined(__aarch64__)
  static F fma(F a, F b, F c) { return __builtin_fma(a, b, c); }
#else
  // a b + c rounded once (Boldo, Melquiond: the last sum on a term rounded to odd); near the ends
  // of the range, the C library's.
  static bool middling(F x) { return ((bits(x) >> 52) & 0x7ff) - (1023 - 480) <= 960; }
  static F fma(F a, F b, F c) {
    if (!(middling(a) && middling(b) && middling(c))) return __builtin_fma(a, b, c);
    auto high = [](F x) {
      return dbl((bits(x) + (1ull << 26)) & ~((1ull << 27) - 1));
    };
    F p = a * b, ah = high(a), al = a - ah, bh = high(b), bl = b - bh;
    F e = (((ah * bh - p) + ah * bl) + al * bh) + al * bl;
    auto sum = [](F x, F y, F& err) {
      F s = x + y, t = s - x;
      err = (x - (s - t)) + (y - t);
      return s;
    };
    F tl, vl, ze;
    F th = sum(c, e, tl), vh = sum(p, th, vl), z = sum(tl, vl, ze);
    I zb = bits(z);
    if (ze != 0 && (zb & 1) == 0) zb = (ze > 0) == (z > 0) ? zb + 1 : zb - 1;
    return vh + dbl(zb);
  }
#endif
  // m 2^(floor(k / 16)), m in [0.5, 2), kd = k, ki = k in its low 16 bits; rounded once
  static F scale16(F m, F, I ki) {
    I k = ((ki + (2048u << 4)) >> 4) & 0xfff, k1 = k >> 1, k2 = k - k1;
    return m * dbl((k1 - 1) << 52) * dbl((k2 - 1) << 52);
  }
  using K = vams::gm::Kernels<Native>;
  static K::Reduced reduceRare(M large, const K::Reduced& fast, F x) {
    return __builtin_expect(large, 0) ? K::reduceLarge(x) : fast;
  }
  static bool branches() { return true; }
  static bool several() { return false; }
  template <class... A>
  static F rareLanes(M, F fast, const char*, F (*)(A...), A...) {  // of several lanes only
    return fast;
  }
  template <class... A>
  __attribute__((noinline, cold)) static F outOfLine(const char*, F (*f)(A...), A... a) {
    return f(a...);
  }
  template <class A, class B>
  static F choose(M m, A&& likely, B&& other) {
    return __builtin_expect(m, 1) ? likely() : other();
  }
  static K::Rem remLoop(K::Rem s) {
    while (__builtin_expect(K::remMore(s), 0)) s = K::remStep(s);
    return s;
  }
};
using K = vams::gm::Kernels<Native>;

}  // namespace

#define VAMS_GM_PARAMS1 double x
#define VAMS_GM_PARAMS2 double x, double y
#define VAMS_GM_PASS1 x
#define VAMS_GM_PASS2 x, y
