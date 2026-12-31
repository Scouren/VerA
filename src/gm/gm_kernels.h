// The transcendental functions of vamsc, once: a template over the arithmetic.
//
//   O = Native (gm.cpp)          double: the constant folder, the interpreter, the run-time libraries
//   O = IrOps (src/backend/gm_ir.cpp)   LLVM values of 1, 2, 4 or 8 lanes: what compiled kernels call,
//                                 on x86-64 of any level, other CPUs, NVPTX and AMDGPU
//
// Every instance gives the same bits (docs/backend.md). What makes it so:
//   * + - * / sqrt and the fused multiply-add round once, as IEEE 754 says. A fused operation is
//     written fma(); the compiler contracts nothing by itself.
//   * A CPU without the instruction (x86-64 before 2013) computes fma() in software, to the same
//     bits; compiled kernels for such a target call the native library.
//   * Estimates (1/x, 1/sqrt x) come from integer arithmetic, not from a CPU's own tables.
//   * Where a branch is taken (the special cases of one lane, the reduction of large angles, the
//     loop of fmod), both sides give the same bits or the lanes are merged one by one.
// Errors are below 1 ulp (measured: mathlib.md); special values are those of C99 annex F. A NaN
// result is always the same quiet NaN.
//
// Notation: a double-double is (hi, lo) with |lo| <= ulp(hi) / 2 or so; *R is a remainder.
#pragma once
#include "gm_tables.h"

// Every function of the library: its name and its number of arguments.
#define VAMS_GM_FUNCTIONS(X)                                                                                  \
  X(exp, 1)                                                                                                   \
  X(expm1, 1) X(log, 1) X(log10, 1) X(log1p, 1) X(pow, 2) X(fmod, 2) X(sin, 1) X(cos, 1) X(tan, 1) X(asin, 1) \
      X(acos, 1) X(atan, 1) X(atan2, 2) X(sinh, 1) X(cosh, 1) X(tanh, 1) X(asinh, 1) X(acosh, 1) X(atanh, 1)  \
          X(hypot, 2)

#ifndef VAMS_GM_INLINE
#define VAMS_GM_INLINE
#endif

namespace vams::gm {

template <class O>
struct Kernels {
  using F = typename O::F;
  using I = typename O::I;
  using M = typename O::M;
  struct DD {
    F hi, lo;
  };
  struct Reduced {  // x = n pi / 2 + r + rl
    F r, rl;
    I n;
  };

  static constexpr uint64_t kSign = 0x8000000000000000ull, kExpMask = 0x7ff0000000000000ull,
                            kTopMask = 0xfff0000000000000ull;
  static constexpr double kInf = __builtin_inf(), kShift = 0x1.8p52;
  static F nan() { return O::dbl(I(0x7ff8000000000000ull)); }
  static F abs(F x) { return O::abs(x); }
  static I signOf(F x) { return O::bits(x) & I(kSign); }
  static F withSign(F y, F x) { return O::withSign(y, x); }      // y >= 0 with the sign of x
  static F orNan(F x, F y) { return O::sel(x == x, y, nan()); }  // y, unless x is no number
  static F flip(F x, I sign) { return O::dbl(O::bits(x) ^ sign); }

  static F fma(F a, F b, F c) { return O::fma(a, b, c); }      // a b + c
  static F fnma(F a, F b, F c) { return O::fma(-a, b, c); }    // c - a b
  static F mulErr(F a, F b, F p) { return O::fma(a, b, -p); }  // a b - p, exact for p = a * b

  // ---- double-double pieces ----
  static DD fastTwoSum(F a, F b) {  // |a| >= |b| or a = 0
    F s = a + b;
    return {s, (a - s) + b};
  }
  static DD twoSum(F a, F b) {
    F s = a + b, t = s - a;
    return {s, (a - (s - t)) + (b - t)};
  }
  // 1/d within 0.3 %, and 1/sqrt(d) within 0.2 %, for d > 0 far from the ends of the range: enough
  // to scale the last correction of a quotient or a square root.
  static F rcp(F d) {
    F y = O::dbl(I(0x7fde623822835eeaull) - O::bits(d));
    return y * fnma(d, y, F(2.0));
  }
  static F rsqrt(F d) {
    F y = O::dbl(I(0x5fe6eb50c7b537a9ull) - (O::bits(d) >> 1));
    return y * fnma(0.5 * d, y * y, F(1.5));
  }
  // (n + nl) / (d + dl)
  VAMS_GM_INLINE static DD quotient(F n, F nl, F d, F dl) {
    F q = n / d;
    return {q, (fnma(q, d, n) + fnma(q, dl, nl)) * rcp(d)};
  }
  // sqrt(a + al)
  VAMS_GM_INLINE static DD root(F a, F al) {
    F s = O::sqrt(a);
    return {s, (fnma(s, s, a) + al) * (0.5 * rsqrt(a))};
  }

  // ---- exp ----
  // x + xl = k ln2 / 16 + r (kd = k, ki = k in its low bits); e^r = 1 + r + p
  struct ExpParts {
    F kd, r;
    I ki;
  };
  VAMS_GM_INLINE static ExpParts expReduce(F x, F xl = F(0.0), bool tail = false) {
    F kd = fma(x, F(tab::kInvLn2x16), F(kShift));
    I ki = O::bits(kd);
    kd = kd - kShift;
    F high = fnma(kd, F(tab::kLn2o16Hi), x);  // exact
    return {kd, tail ? high + fnma(kd, F(tab::kLn2o16Lo), xl) : fnma(kd, F(tab::kLn2o16Lo), high), ki};
  }
  // e^r - 1 + t. The low terms join r at once: one step less to wait for than r^2 expm1Tail(r).
  VAMS_GM_INLINE static F expm1Small(F r, F t) {
    using tab::kExpP;
    F r2 = r * r, high = fma(r2, fma(r, F(kExpP[5]), F(kExpP[4])), fma(r, F(kExpP[3]), F(kExpP[2])));
    return fma(r2 * r2, high, fma(r2, fma(r, F(kExpP[1]), F(kExpP[0])), r + t));
  }
  // One lane on a CPU: a branch (ordinary arguments) and the special cases out of line cost less
  // than carrying both; several lanes, or a GPU's threads, take no branch. The bits are the same.
  static F exp(F x) {
    return O::branches() ? O::choose(
                               abs(x) <= F(708.0), [&] { return expCore(x, F(0.0), false, false); },
                               [&] { return O::outOfLine("exp_full", &expFull, x); })
                         : expFull(x);
  }
  VAMS_GM_INLINE static F expCore(F x, F xl, bool tail, bool wide) {  // |x| <= 800; not `wide`: 708
    ExpParts e = expReduce(x, xl, tail);
    F r = e.r, T = O::table16(tab::kExpT, e.ki), t = O::table16(tab::kExpTail, e.ki);
    if (!wide) {  // the result is normal: scale first, the integers are early
      F s = O::dbl(O::bits(T) + ((e.ki & I(~15ull)) << 48));
      return fma(s, expm1Small(r, t), s);
    }
    // below, the result is 0: from an exact 0, since a CPU takes hundreds of cycles to underflow
    F m = O::sel(x < F(-745.14), F(0.0), fma(T, expm1Small(r, t), T));
    return O::scale16(m, e.kd, e.ki);
  }
  static F clampExp(F x) {  // NaN stays
    F y = O::sel(x > F(800.0), F(800.0), x);
    return O::sel(y < F(-800.0), F(-800.0), y);
  }
  static F expFull(F x) { return orNan(x, expCore(clampExp(x), F(0.0), false, true)); }

  // For many lanes in a long straight line (kernels by shape): no table, which a CPU without a permutation of 16 numbers reads
  // lane by lane, and no special case. Below -600 it is e^-600, above 709.78 e^709.78; what a NaN gives is any number. (Down at
  // e^-708 a saturation current of 1e-14 times it is a denormal number, which costs a CPU over a hundred cycles, in every lane
  // of a diode that is off.)
  static F expStraight(F x) {
    using tab::kExpStraight;
    const auto& p = kExpStraight;
    x = O::sel(x > F(709.78), F(709.78), x);
    x = O::sel(x < F(-600.0), F(-600.0), x);
    F kd = fma(x, F(tab::kInvLn2), F(kShift));
    I scale = O::bits(kd) << 52;
    kd = kd - kShift;
    F r = fnma(kd, F(tab::kLn2Rest), fnma(kd, F(tab::kLn2), x)), r2 = r * r, r4 = r2 * r2;
    F a = fma(r2, fma(r, F(p[3]), F(p[2])), fma(r, F(p[1]), F(p[0])));
    F b = fma(r2, fma(r, F(p[7]), F(p[6])), fma(r, F(p[5]), F(p[4])));
    F q = fma(r4, fma(r4, fma(r, F(p[9]), F(p[8])), b), a);
    return O::dbl(O::bits(fma(r2, q, r) + 1.0) + scale);
  }

  // ---- log ----
  struct LogParts {  // x = 2^k z, z c - 1 = r + rl exactly, -ln c = hi + lo, w = k ln2hi + hi exactly
    F w, lo, r, rl, c;
    F sum;  // r + rl, rounded
    I e;    // the bits of k << 52
  };
  VAMS_GM_INLINE static LogParts logReduce(F x, bool subnormal, F kExtra = F(0.0)) {  // x > 0, finite
    if (subnormal) {
      M tiny = x < F(0x1p-1022);
      x = O::sel(tiny, x * 0x1p54, x);
      kExtra = O::sel(tiny, F(-54.0), kExtra);
    }
    I ix = O::bits(x), t = ix - I(tab::kLogOff), i = t >> 48, e = t & I(kTopMask);
    F kd = O::exponent(t) + kExtra;  // t >> 52, signed
    F z = O::dbl(ix - e);
    F c = O::table16(tab::kLogC, i);
    F p = z * c;
    return {fma(kd, F(tab::kLn2Hi), O::table16(tab::kLogHi, i)),
            fma(kd, F(tab::kLn2Lo), O::table16(tab::kLogLo, i)),
            p - 1.0,
            mulErr(z, c, p),
            c,
            fma(z, c, F(-1.0)),
            e};
  }
  VAMS_GM_INLINE static F logTail(F r, F r2) {  // (ln(1 + r) - r) / r^2
    using tab::kLogP;
    F a = fma(r, F(kLogP[1]), F(kLogP[0])), b = fma(r, F(kLogP[3]), F(kLogP[2])), c = fma(r, F(kLogP[5]), F(kLogP[4]));
    return fma(r, fma(r2 * r2, fma(r2, F(kLogP[6]), c), fma(r2, b, a)), F(-0.5));
  }
  VAMS_GM_INLINE static DD logSum(const LogParts& p) {
    F r = p.sum, r2 = r * r, hi = p.w + p.r;
    F lo = ((p.w - hi) + p.r) + fma(r2, logTail(r, r2), p.rl + p.lo);
    return {hi, lo};
  }
  // y = ln x at x > 0; the other arguments
  static F logSpecials(F x, F y) {
    y = O::sel(x < F(kInf), y, x);
    return O::sel(x > F(0.0), y, O::sel(x == F(0.0), F(-kInf), nan()));
  }
  static M ordinaryLog(F x) { return O::normalPositive(x); }
  static F log(F x) {
    return O::branches() ? O::choose(
                               ordinaryLog(x), [&] { return logCore(x, false); },
                               [&] { return O::outOfLine("log_full", &logFull, x); })
                         : logFull(x);
  }
  VAMS_GM_INLINE static F logCore(F x, bool subnormal) {
    DD l = logSum(logReduce(x, subnormal));
    return l.hi + l.lo;
  }
  static F logFull(F x) { return logSpecials(x, logCore(x, true)); }
  static F logPositive(F x) {
    return O::sel(x < F(kInf), logCore(x, false), x);
  }  // x normal and positive, or infinite or a NaN
  // The same for a logarithm; `any`: with -inf below 2^-1022 and NaN below 0, else for ordinary positive numbers alone.
  VAMS_GM_INLINE static F logOf(F x, bool any) {
    using tab::kLogStraight;
    const auto& p = kLogStraight;
    I ix = O::bits(x), t = ix - I(tab::kRootHalf);
    F kd = O::exponent(t), f = O::dbl(ix - (t & I(kTopMask))) - 1.0;
    F s = f / (f + 2.0), z = s * s, w = z * z;
    F R = z * fma(w, fma(w, fma(w, F(p[6]), fma(z, F(p[5]), F(p[4]))), fma(z, F(p[3]), F(p[2]))), fma(z, F(p[1]), F(p[0])));
    // f - s (f - R) + k ln 2, the large terms first and what their sum loses with the small ones
    F high = kd * tab::kLn2Hi, sum = high + f, lost = (high - sum) + f;
    F y = sum + (lost + fma(s, R - f, kd * tab::kLn2Lo));
    return any ? O::sel(x >= F(0x1p-1022), y, O::sel(x >= F(0.0), F(-kInf), nan())) : y;
  }
  static F logStraight(F x) { return logOf(x, true); }
  static F logStraightPositive(F x) { return logOf(x, false); }
  static F log10(F x) {
    return O::branches() ? O::choose(
                               ordinaryLog(x), [&] { return log10Core(x, false); },
                               [&] { return O::outOfLine("log10_full", &log10Full, x); })
                         : log10Full(x);
  }
  VAMS_GM_INLINE static F log10Core(F x, bool subnormal) {
    DD l = logSum(logReduce(x, subnormal));
    F a(tab::kInvLn10Hi), p = l.hi * a;
    return p + fma(l.lo, a, fma(l.hi, F(tab::kInvLn10Lo), mulErr(l.hi, a, p)));
  }
  static F log10Full(F x) { return logSpecials(x, log10Core(x, true)); }
  // ln x to about 2^-67, for pow
  VAMS_GM_INLINE static DD logExtra(F x, bool subnormal) {
    using tab::kLogQ;
    LogParts p = logReduce(x, subnormal);
    DD n{p.sum, (p.r - p.sum) + p.rl};  // rl can be as large as r: then r is 0 or the sum is exact
    F r = n.hi, t2 = p.w + r, lo2 = (p.w - t2) + r;
    F ar = -0.5 * r, ar2 = r * ar, hi = t2 + ar2;
    F lo3 = mulErr(r, ar, ar2), lo4 = (t2 - hi) + ar2;
    F r2 = r * r, r4 = r2 * r2;
    F a = fma(r2, fma(r, F(kLogQ[3]), F(kLogQ[2])), fma(r, F(kLogQ[1]), F(kLogQ[0])));
    F b = fma(r2, fma(r, F(kLogQ[7]), F(kLogQ[6])), fma(r, F(kLogQ[5]), F(kLogQ[4])));
    F q = fma(r4, fma(r4, fma(r, F(kLogQ[9]), F(kLogQ[8])), b), a);
    F lo = lo4 + fma(r * r2, q, lo3 + (lo2 + (p.lo + fnma(n.lo, r, n.lo))));  // lo4 is the last to be known
    return fastTwoSum(hi, lo);
  }
  // ln(1 + w + wl) for w >= 0 or small
  VAMS_GM_INLINE static LogParts log1pReduce(F w, F wl) {
    DD u = twoSum(F(1.0), w);
    return withTail(u.hi, u.lo + wl, F(0.0));
  }
  VAMS_GM_INLINE static LogParts withTail(F u, F ul, F kExtra) {  // ln(u + ul) + kExtra ln 2
    LogParts p = logReduce(u, false, kExtra);
    F down =
        O::sel(u < F(0x1p100), O::dbl(I(0x3ff0000000000000ull) - p.e), F(0.0));  // 2^-k; ul is nothing beside 2^100
    DD r = fastTwoSum(p.r, fma(ul * down, p.c, p.rl));
    p.r = p.sum = r.hi;
    p.rl = r.lo;
    return p;
  }
  static F log1p(F x) {
    DD l = logSum(log1pReduce(x, F(0.0)));
    F y = O::dbl(O::bits(l.hi + l.lo) | signOf(x));  // the sign of x, also at -0
    y = O::sel(x < F(kInf), y, x);
    return O::sel(x > F(-1.0), y, O::sel(x == F(-1.0), F(-kInf), nan()));
  }

  // ---- pow ----
  struct Exponent {  // y ln x = e + el
    F e, el;
  };
  VAMS_GM_INLINE static Exponent powLog(F ax, F y, bool subnormal) {
    DD l = logExtra(ax, subnormal);
    F e = y * l.hi;
    return {e, fma(y, l.lo, mulErr(y, l.hi, e))};
  }
  // x^2 is x * x (gm_ir.cpp knows it of a literal 2).
  static F pow(F x, F y) {
    if (O::several()) {  // x normal and positive, the result normal (|y| beyond 2^65 only at x = 1: 1)
      Exponent p = powLog(x, y, false);
      M rare = !(ordinaryLog(x) & (abs(p.e) <= F(708.0)));
      return O::rareLanes(rare, O::sel(y == F(2.0), x * x, expCore(p.e, p.el, true, false)), "pow_full", &powFull, x,
                          y);
    }
    if (!O::branches()) return powFull(x, y);
    auto full = [&] {
      return O::outOfLine("pow_full", &powFull, x, y);
    };
    return O::choose(
        y != F(2.0),
        [&] {
          return O::choose(
              ordinaryLog(x) & (abs(y) <= F(0x1p65)),
              [&] {
                Exponent p = powLog(x, y, false);
                return O::choose(abs(p.e) <= F(708.0), [&] { return expCore(p.e, p.el, true, false); }, full);
              },
              full);
        },
        [&] { return x * x; });
  }
  static F powFull(F x, F y) {
    F ax = abs(x), ay = abs(y);
    // y beyond 2^65: the result is 0, 1 or infinity as at 2^65
    Exponent p = powLog(ax, O::sel(ay > F(0x1p65), withSign(F(0x1p65), y), y), true);
    F ec = clampExp(p.e), r = expCore(ec, O::sel(ec == p.e, p.el, F(0.0)), true, true);
    // 0 and infinity: 0 or infinity
    M zero = ax == F(0.0), ends = zero | (ax == F(kInf));
    r = O::sel(ends, O::sel(zero ^ (y < F(0.0)), F(0.0), F(kInf)), r);
    // the sign: y an odd integer
    M wide = ay >= F(0x1p52);
    F t = ay + 0x1p52;
    M isInt = wide | ((t - 0x1p52) == ay);
    M odd = (isInt & (ay < F(0x1p53))) & O::odd(O::bits(O::sel(wide, ay, t)));
    r = O::dbl(O::bits(r) | O::sel(odd, signOf(x), I(0)));
    r = O::sel(((x < F(0.0)) & (ax < F(kInf))) & !isInt, nan(), r);
    r = O::sel(O::unordered(x, y), nan(), r);
    r = O::sel(y == F(2.0), x * x, r);
    return O::sel((x == F(1.0)) | (y == F(0.0)), F(1.0), r);
  }

  // ---- sin, cos, tan ----
  static constexpr double kTrigFast = 0x1p30;
  // |x| above: x = m 2^e; the 192 bits of 2/pi that matter, times m, modulo 4 (Payne, Hanek).
  static Reduced reduceLarge(F x) {
    constexpr uint64_t low = 0xffffffffull;
    I ix = O::bits(x), biased = (ix >> 52) & I(0x7ff);
    // the first bit of 2/pi wanted, in the padded table; lanes that are not large: any
    I at = O::sel(abs(x) <= F(kTrigFast), I(0), biased - I(1075 - 62)), j = at >> 5, sh = at & I(31);
    I ml = ix & I(low), mh = ((ix >> 32) & I(0xfffff)) | I(0x100000);
    I a[6], R[6];
    for (unsigned i = 0; i < 6; ++i) a[5 - i] = (O::table(tab::k2oPiBits, j + I(i)) << sh) >> 32;
    I carry(0), next(0), high(0);
    for (unsigned i = 0; i < 6; ++i) {
      I p = ml * a[i], q = mh * a[i], t = (p & I(low)) + next + carry;
      R[i] = t & I(low);
      carry = t >> 32;
      next = (p >> 32) + (q & I(low)) + high;
      high = q >> 32;
    }
    // two bits of quadrant, then a signed fraction
    I n = R[5] >> 30;
    for (unsigned i = 5; i > 0; --i) R[i] = ((R[i] << 2) | (R[i - 1] >> 30)) & I(low);
    R[0] = (R[0] << 2) & I(low);
    I neg = R[5] >> 31, flipAll = (I(0) - neg) & I(low);
    n = (n + neg) & I(3);
    F s(0.0), c(0.0);
    double weight = 0x1p-32;
    for (unsigned i = 6; i-- > 1;) {
      F d = (O::dbl((R[i] ^ flipAll) | I(0x4330000000000000ull)) - 0x1p52) * weight;
      weight *= 0x1p-32;
      DD t = fastTwoSum(s, d);
      s = t.hi;
      c = c + t.lo;
    }
    DD f = fastTwoSum(s, c);
    F pi(tab::kPio2Hi), r = f.hi * pi;
    DD y = fastTwoSum(r, fma(f.lo, pi, fma(f.hi, F(tab::kPio2Lo), mulErr(f.hi, pi, r))));
    I sign = (neg << 63) ^ (ix & I(kSign));
    // x < 0: -(n pi / 2 + y) = (-n) pi / 2 - y
    n = O::sel(x < F(0.0), I(4) - n, n);
    return {flip(y.hi, sign), flip(y.lo, sign), n};
  }
  VAMS_GM_INLINE static Reduced reduceFast(F x) {  // |x| <= kTrigFast
    F fn = fma(x, F(tab::k2oPi), F(kShift));
    I n = O::bits(fn);
    fn = fn - kShift;
    F a = fnma(fn, F(tab::kPio2_1), x);  // exact: a multiple of 2^-53 below 1
    F r = fnma(fn, F(tab::kPio2_2), a);
    return {r, fnma(fn, F(tab::kPio2_3), fnma(fn, F(tab::kPio2_2), a - r)), n};
  }
  static M largeAngle(F x) { return !(abs(x) <= F(kTrigFast)); }  // or no number
  VAMS_GM_INLINE static Reduced reduce(F x) { return O::reduceRare(largeAngle(x), reduceFast(x), x); }
  // sin(r + rl + n pi / 2)
  VAMS_GM_INLINE static F sinCos(const Reduced& q, I n) {
    using tab::kCosP;
    using tab::kSinP;
    F r = q.r, z = r * r, z2 = z * z, w = fnma(F(0.5), z, F(1.0));
    // one polynomial with the coefficients of either
    M c = O::odd(n);
    auto k = [&](unsigned i) {
      return O::sel(c, F(kCosP[i]), F(kSinP[i]));
    };
    F p = fma(z2, fma(z2, fma(z, k(5), k(4)), fma(z, k(3), k(2))), fma(z, k(1), k(0)));
    // sin: r + (r z p + rl w);  cos: w + ((1 - w) - z / 2 + z z p - r rl)
    F base = O::sel(c, w, r), rest = O::sel(c, fnma(r, q.rl, fnma(F(0.5), z, 1.0 - w)), q.rl * w);
    F y = base + fma(z * O::sel(c, z, r), p, rest);
    return flip(y, (n >> 1) << 63);
  }
  static F unlessInf(F x, F y) { return O::sel(abs(x) < F(kInf), y, nan()); }  // or NaN
  static F unlessTiny(F x, F y) { return O::sel(abs(x) < F(0x1p-27), x, y); }
  VAMS_GM_INLINE static F sinOf(F x, const Reduced& q) { return unlessTiny(x, sinCos(q, q.n)); }
  VAMS_GM_INLINE static F cosOf(F, const Reduced& q) { return sinCos(q, q.n + I(1)); }
  static F sinFull(F x) { return unlessInf(x, sinOf(x, reduce(x))); }
  static F cosFull(F x) { return unlessInf(x, cosOf(x, reduce(x))); }
  static F tanFull(F x) { return unlessInf(x, tanOf(x, reduce(x))); }
  static F sin(F x) {
    return O::several() ? O::rareLanes(largeAngle(x), sinOf(x, reduceFast(x)), "sin_full", &sinFull, x) : sinFull(x);
  }
  static F cos(F x) {
    return O::several() ? O::rareLanes(largeAngle(x), cosOf(x, reduceFast(x)), "cos_full", &cosFull, x) : cosFull(x);
  }
  static F tan(F x) {
    return O::several() ? O::rareLanes(largeAngle(x), tanOf(x, reduceFast(x)), "tan_full", &tanFull, x) : tanFull(x);
  }
  VAMS_GM_INLINE static F tanOf(F x, const Reduced& q) {  // with t = tan(r / 2): 2 t / (1 - t^2), or minus its inverse
    using tab::kTanP;
    F h = 0.5 * q.r, z = h * h, z2 = z * z, z4 = z2 * z2;
    F a = fma(z2, fma(z, F(kTanP[3]), F(kTanP[2])), fma(z, F(kTanP[1]), F(kTanP[0])));
    F b = fma(z4, F(kTanP[8]), fma(z2, fma(z, F(kTanP[7]), F(kTanP[6])), fma(z, F(kTanP[5]), F(kTanP[4]))));
    DD t = fastTwoSum(h, (h * z) * fma(z4, b, a));
    F sq = t.hi * t.hi;
    t.lo = fma(0.5 * q.rl, 1.0 + sq, t.lo);
    F n = 2.0 * t.hi, nl = 2.0 * t.lo;
    F d = 1.0 - sq, dl = fnma(n, t.lo, ((1.0 - d) - sq) - mulErr(t.hi, t.hi, sq));
    M inv = O::odd(q.n);
    DD y = quotient(O::sel(inv, -d, n), O::sel(inv, -dl, nl), O::sel(inv, n, d), O::sel(inv, nl, dl));
    return unlessTiny(x, y.hi + y.lo);
  }

  // ---- asin, acos ----
  VAMS_GM_INLINE static F asinTail(F z) {  // asin s = s + s asinTail(s^2)
    using tab::kAsinP;
    F z2 = z * z, z4 = z2 * z2;
    F a = fma(z2, fma(z, F(kAsinP[3]), F(kAsinP[2])), fma(z, F(kAsinP[1]), F(kAsinP[0])));
    F b = fma(z2, fma(z, F(kAsinP[7]), F(kAsinP[6])), fma(z, F(kAsinP[5]), F(kAsinP[4])));
    F c = fma(z4, fma(z, F(kAsinP[13]), F(kAsinP[12])),
              fma(z2, fma(z, F(kAsinP[11]), F(kAsinP[10])), fma(z, F(kAsinP[9]), F(kAsinP[8]))));
    return z * fma(z4, fma(z4, c, b), a);
  }
  struct AsinParts {  // |x| <= 1/2: asin |x| = s + sl;  above: asin |x| = pi / 2 - 2 (s + sl)
    F s, sl;
    M big;
  };
  VAMS_GM_INLINE static AsinParts asinParts(F ax) {
    M big = ax > F(0.5);
    F z = O::sel(big, 0.5 * (1.0 - ax), ax * ax);
    DD q = root(z, F(0.0));
    F s = O::sel(big, q.hi, ax);
    return {s, fma(s, asinTail(z), O::sel(big, q.lo, F(0.0))), big};
  }
  static F asin(F x) {
    F ax = abs(x);
    AsinParts p = asinParts(ax);
    DD h = fastTwoSum(F(tab::kPio2Hi), -2.0 * p.s);
    F y = O::sel(p.big, h.hi + (h.lo + fnma(F(2.0), p.sl, F(tab::kPio2Lo))), p.s + p.sl);
    return O::sel(ax <= F(1.0), withSign(y, x), nan());
  }
  static F acos(F x) {
    F ax = abs(x);
    AsinParts p = asinParts(ax);
    M neg = x < F(0.0);
    // |x| <= 1/2: pi/2 -+ asin;  x > 1/2: 2 (s + sl);  x < -1/2: pi - 2 (s + sl)
    F two = O::sel(p.big, F(2.0), F(1.0));
    I sign = O::sel(p.big, signOf(x), signOf(x) ^ I(kSign));
    F s = flip(two * p.s, sign), sl = flip(two * p.sl, sign);
    F base = O::sel(p.big, O::sel(neg, F(tab::kPiHi), F(0.0)), F(tab::kPio2Hi));
    F baseLo = O::sel(p.big, O::sel(neg, F(tab::kPiLo), F(0.0)), F(tab::kPio2Lo));
    DD h = fastTwoSum(base, s);
    return O::sel(ax <= F(1.0), h.hi + (h.lo + (baseLo + sl)), nan());
  }

  // ---- atan, atan2 ----
  VAMS_GM_INLINE static F atanSmall(F t, F tl) {  // atan t - t + tl
    using tab::kAtanP;
    F z = t * t, z2 = z * z;
    return fma(t * z,
               fma(z2, fma(z2, fma(z, F(kAtanP[5]), F(kAtanP[4])), fma(z, F(kAtanP[3]), F(kAtanP[2]))),
                   fma(z, F(kAtanP[1]), F(kAtanP[0]))),
               tl);
  }
  static I atanInterval(F a) {  // NaN: any
    a = O::sel(a < F(0.0625), F(0.0625), a);
    a = O::sel(a > F(15.5), F(15.5), a);
    return O::bits(a) >> 51;
  }
  static F atan(F x) {
    F a = abs(x);
    I i = atanInterval(a);
    F c = O::table16(tab::kAtanC, i);
    M top = a >= F(12.0);
    F n = O::sel(top, F(-1.0), a - c), d = O::sel(top, a, fma(a, c, F(1.0)));
    F dl = O::sel(top, F(0.0), fma(a, c, 1.0 - d));  // what d lost
    F t = n / d, tl = fnma(t, dl, fnma(t, d, n)) * rcp(d);
    tl = O::sel(a < F(1e300), tl, F(0.0));  // t is nothing, and rcp(d) no estimate
    F y = O::table16(tab::kAtanHi, i) + (t + atanSmall(t, O::table16(tab::kAtanLo, i) + tl));
    return orNan(x, withSign(y, x));
  }
  static F atan2(F y, F x) {
    F ay = abs(y), ax = abs(x);
    F mx = O::sel(ay > ax, ay, ax);
    F s = O::sel(mx > F(0x1p1000), F(0x1p-60), O::sel(mx < F(0x1p-400), F(0x1p600), F(1.0)));
    // infinity: as a number so large that a finite one beside it is 0 (two of them: pi / 4)
    M inf = mx == F(kInf);
    F b = O::sel(inf, O::sel(ay == F(kInf), F(1.0), F(0.0)), ay * s);
    F a = O::sel(inf, O::sel(ax == F(kInf), F(1.0), F(0.0)), ax * s);
    a = O::sel(mx == F(0.0), F(1.0), a);  // (0, 0) as (0, 1)
    // which interval b / a is in, from 1/a within 0.3 %; a = 0 or far below b: the last one
    M steep = a * 15.0 < b;
    F ratio = O::sel(steep, F(16.0), b * rcp(O::sel(steep, F(1.0), a)));
    I i = atanInterval(ratio);
    F c = O::table16(tab::kAtanC, i);
    M top = ratio >= F(12.0);
    F n = O::sel(top, -a, fnma(a, c, b)), d = O::sel(top, b, fma(c, b, a));  // n: b and c a are close, or c = 0
    F t = n / d;
    F tl = fnma(t, d, n) * rcp(d);
    tl = O::sel(abs(n) > F(0x1p-500), tl, F(0.0));  // t is tiny: right as it is (and t d may be subnormal)
    F hi = O::table16(tab::kAtanHi, i), lo = t + atanSmall(t, O::table16(tab::kAtanLo, i) + tl);
    DD r = fastTwoSum(hi, lo);
    // x < 0 (or -0): pi - r
    DD l = fastTwoSum(F(tab::kPiHi), -r.hi);
    F v = O::sel(O::isNeg(x), l.hi + (l.lo + (tab::kPiLo - r.lo)), r.hi);
    return O::sel(O::unordered(x, y), nan(), withSign(v, y));
  }

  // ---- sinh, cosh, tanh, expm1 ----
  // a >= 0: 2 sinh = s + sl, 2 cosh = c + cl, from A = 2^(k/16), B = 2^(-k/16) and e^r. Beyond
  // 2^64 (B is nothing) the caller takes halfExp.
  struct Hyper {
    F s, sl, c, cl;
    ExpParts e;
    F T, u;  // e^a = 2^(k div 16) T (1 + u)
  };
  VAMS_GM_INLINE static Hyper hyper(F a) {
    using tab::kCoshR;
    using tab::kSinhR;
    Hyper h;
    h.e = expReduce(a);
    F r = h.e.r, z = r * r;
    F so = fma(r * z, fma(z, fma(z, F(kSinhR[2]), F(kSinhR[1])), F(kSinhR[0])), r);
    F ce = z * fma(z, fma(z, F(kCoshR[2]), F(kCoshR[1])), F(kCoshR[0]));
    I ki = h.e.ki, nk = I(0) - ki;
    h.T = O::table16(tab::kExpT, ki);
    F Tt = O::table16(tab::kExpTail, ki), B = O::table16(tab::kExpT, nk), Bt = O::table16(tab::kExpTail, nk);
    h.u = Tt + (so + ce);
    F A = O::dbl(O::bits(h.T) + ((ki & I(~15ull)) << 48));
    B = O::dbl(O::bits(B) + ((nk & I(~15ull)) << 48));
    F At = A * Tt;
    DD d = fastTwoSum(A, -B), p = fastTwoSum(A, B);
    h.s = d.hi;
    h.sl = fma(p.hi, so, fma(d.hi, ce, d.lo + fnma(B, Bt, At)));
    h.c = p.hi;
    h.cl = fma(d.hi, so, fma(p.hi, ce, p.lo + fma(B, Bt, At)));
    return h;
  }
  static constexpr double kSinhSmall = 0.35;
  static F sinhTail(F a) {  // sinh a - a
    using tab::kSinhP;
    F z = a * a, z2 = z * z;
    return (a * z) *
           fma(z2, fma(z2, F(kSinhP[4]), fma(z, F(kSinhP[3]), F(kSinhP[2]))), fma(z, F(kSinhP[1]), F(kSinhP[0])));
  }
  static F halfExp(const Hyper& h) { return O::scale16(fma(h.T, h.u, h.T), h.e.kd - 16.0, h.e.ki - I(16)); }
  static F sinh(F x) {
    F a = abs(x);
    Hyper h = hyper(O::sel(a > F(800.0), F(800.0), a));
    F y = O::sel(a > F(40.0), halfExp(h), 0.5 * (h.s + h.sl));
    y = O::sel(a < F(kSinhSmall), a + sinhTail(a), y);
    return orNan(x, withSign(y, x));
  }
  static F cosh(F x) {
    F a = abs(x);
    Hyper h = hyper(O::sel(a > F(800.0), F(800.0), a));
    return orNan(x, O::sel(a > F(40.0), halfExp(h), 0.5 * (h.c + h.cl)));
  }
  static F tanh(F x) {
    F a = abs(x), ac = O::sel(a > F(24.0), F(24.0), a);
    Hyper h = hyper(ac);
    M small = a < F(kSinhSmall);
    DD u = fastTwoSum(O::sel(small, 2.0 * ac, h.s), O::sel(small, 2.0 * sinhTail(ac), h.sl)), v = fastTwoSum(h.c, h.cl);
    DD q = quotient(u.hi, u.lo, v.hi, v.lo);
    return orNan(x, withSign(q.hi + q.lo, x));
  }
  static F expm1(F x) {
    using tab::kExpm1P;
    F xc = O::sel(x > F(800.0), F(800.0), x);
    xc = O::sel(xc < F(-44.0), F(-44.0), xc);  // -1 from there on
    ExpParts e = expReduce(xc);
    F T = O::table16(tab::kExpT, e.ki), u = expm1Small(e.r, O::table16(tab::kExpTail, e.ki));
    F s = O::dbl(O::bits(T) + ((e.ki & I(~15ull)) << 48));
    DD h = twoSum(s, F(-1.0));
    F y = h.hi + fma(s, u, h.lo);
    y = O::sel(x > F(44.0), O::scale16(fma(T, u, T), e.kd, e.ki), y);
    F r = x, r2 = r * r, r4 = r2 * r2;
    F a = fma(r2, fma(r, F(kExpm1P[3]), F(kExpm1P[2])), fma(r, F(kExpm1P[1]), F(kExpm1P[0])));
    F b = fma(r2, fma(r, F(kExpm1P[7]), F(kExpm1P[6])), fma(r, F(kExpm1P[5]), F(kExpm1P[4])));
    F small = fma(r2, fma(r, fma(r4, b, a), F(0.5)), r);
    y = O::sel(abs(x) < F(0.17), small, y);
    return orNan(x, O::sel(x == F(0.0), x, y));
  }

  // ---- asinh, acosh, atanh: through ln(1 + w), w to double-double ----
  static F asinh(F x) {  // asinh a = ln(1 + 2 a (a + sqrt(1 + a^2))) / 2, or ln(2 a)
    F a = abs(x);
    M big = a > F(0x1p30);
    F b = O::sel(big, F(1.0), a);
    F p = b * b;
    DD u = twoSum(F(1.0), p);
    DD s = root(u.hi, u.lo + mulErr(b, b, p));
    DD g = fastTwoSum(s.hi, b);
    F b2 = 2.0 * b, w = b2 * g.hi, wl = fma(b2, g.lo + s.lo, mulErr(b2, g.hi, w));
    DD l = logSum(chooseLog(a, big, w, wl));
    F y = (l.hi + l.lo) * O::sel(big, F(1.0), F(0.5));
    return orNan(x, withSign(O::sel(a < F(kInf), y, a), x));
  }
  static F acosh(F x) {  // acosh x = ln(1 + t + sqrt(t (t + 2))), t = x - 1, or ln(2 x)
    M big = x > F(0x1p30);
    F t = O::sel(big, F(1.0), x - 1.0);
    // t (t + 2) = t^2 + 2 t: the larger first
    F t2 = t * t, tt = 2.0 * t;
    DD p = twoSum(tt, t2);
    DD s = root(p.hi, p.lo + mulErr(t, t, t2));
    DD w = fastTwoSum(s.hi, t);
    DD l = logSum(chooseLog(x, big, w.hi, w.lo + s.lo));
    F y = O::sel(x < F(kInf), l.hi + l.lo, x);
    y = O::sel(x == F(1.0), F(0.0), y);
    return O::sel(x >= F(1.0), y, nan());
  }
  // big: ln(2 x); else ln(1 + w + wl)
  VAMS_GM_INLINE static LogParts chooseLog(F x, M big, F w, F wl) {
    DD u = twoSum(F(1.0), w);
    F xc = O::sel(x < F(kInf), x, F(1.0));
    return withTail(O::sel(big, xc, u.hi), O::sel(big, F(0.0), u.lo + wl), O::sel(big, F(1.0), F(0.0)));
  }
  static F atanh(F x) {  // ln(1 + 2 a / (1 - a)) / 2
    F a = abs(x);
    F ac = O::sel(a < F(1.0), a, F(0.5));
    DD d = fastTwoSum(F(1.0), -ac);
    DD q = quotient(2.0 * ac, F(0.0), d.hi, d.lo);
    DD l = logSum(log1pReduce(q.hi, q.lo));
    F y = 0.5 * (l.hi + l.lo);
    y = withSign(O::sel(a < F(1.0), y, F(kInf)), x);
    return O::sel(a <= F(1.0), y, nan());
  }

  // ---- hypot ----
  static F hypot(F x, F y) {
    F ax = abs(x), ay = abs(y);
    M swap = ay > ax;
    F a = O::sel(swap, ay, ax), b = O::sel(swap, ax, ay);  // a >= b
    M high = a > F(0x1p500), small = a < F(0x1p-400);
    F s = O::sel(high, F(0x1p-600), O::sel(small, F(0x1p600), F(1.0)));
    F t = O::sel(high, F(0x1p600), O::sel(small, F(0x1p-600), F(1.0)));
    b = O::sel(b < a * 0x1p-60, F(0.0), b);
    a = a * s;
    b = b * s;
    F p = a * a, q = b * b;
    DD h = fastTwoSum(p, q);
    DD r = root(h.hi, h.lo + (mulErr(a, a, p) + mulErr(b, b, q)));
    F v = (r.hi + r.lo) * t;
    v = O::sel(O::unordered(x, y), nan(), v);
    v = O::sel((ax == F(kInf)) | (ay == F(kInf)), F(kInf), v);
    return O::sel((ax == F(0.0)) & (ay == F(0.0)), F(0.0), v);
  }

  // ---- fmod, exact ----
  struct Rem {
    F a, b, back;  // the remainder so far, the divisor, and the factor that undoes their scaling
  };
  static F take(F a, F b) {                  // a mod b for a < 2^51 b: the quotient rounded may be one too large
    F q = a / b, t = (q + 0x1p52) - 0x1p52;  // to the nearest integer: up to one too large
    F r = fnma(t, b, a);
    return O::sel(r < F(0.0), r + b, r);
  }
  static M remMore(const Rem& s) {
    return (s.a >= s.b * 0x1p50) | (((s.a < F(0x1p-700)) & (s.a >= s.b)) & (s.back == F(1.0)));
  }
  static Rem remStep(const Rem& s) {
    // near the subnormals: first both times 2^200; else a loses some 48 bits against b 2^j
    M low = (s.a < F(0x1p-700)) & (s.back == F(1.0)), high = s.a > F(0x1p900);
    I bb = O::bits(O::sel(s.b < F(0x1p-1022), s.b * 0x1p54, s.b));
    F down = O::sel(high, F(0x1p-200), F(1.0)), up = O::sel(high, F(0x1p200), F(1.0));  // no product overflows
    F scaled = O::dbl((bb & I(~kExpMask)) | ((O::bits(s.a) & I(kExpMask)) - I(48ull << 52)));
    F a = take(s.a * down, scaled * down) * up;
    M go = remMore(s);
    a = O::sel(low, s.a * 0x1p200, a);
    return {O::sel(go, a, s.a), O::sel(go & low, s.b * 0x1p200, s.b), O::sel(go & low, F(0x1p-200), s.back)};
  }
  static F fmod(F x, F y) {
    if (!O::branches()) return fmodFull(x, y);
    F a = abs(x), b = abs(y);
    return O::choose(
        a < b, [&] { return x; },
        [&] {
          return O::choose(((b > F(0x1p-900)) & (a < F(0x1p900))) & (a < b * 0x1p50),
                           [&] { return withSign(take(a, b), x); },
                           [&] { return O::outOfLine("fmod_full", &fmodFull, x, y); });
        });
  }
  static F fmodFull(F x, F y) {
    F a = abs(x), b = abs(y);
    M good = ((a < F(kInf)) & (b > F(0.0))) & (y == y), less = a < b;
    M divide = good & !less, high = b > F(0x1p900);
    F down = O::sel(high, F(0x1p-200), F(1.0));
    Rem s{O::sel(divide, a, F(0.0)) * down, O::sel(divide, b, F(1.0)) * down,
          O::sel(divide & high, F(0x1p200), F(1.0))};
    s = O::remLoop(s);
    F r = O::sel(less, a, take(s.a, s.b) * s.back);
    return O::sel(good, withSign(r, x), nan());
  }
};

}  // namespace vams::gm
