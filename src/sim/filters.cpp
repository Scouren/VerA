// The Laplace and Z-transform filters of runtime/vams_sim.h (LRM 4.5.11, 4.5.12).
//
// Arguments: x, then the two coefficient vectors, each as its length followed by its
// elements (a null vector has length 0), then the remaining arguments of the call
// (laplace: eps; zi: T, tau, t0; NaN where omitted), then the level of a static solve
// (below) if sema gave the call an unknown.
//
// The coefficients are sampled at the first point of an analysis (LRM 4.5.14: a dynamic
// value where a constant is expected is read at the start of the analysis) and kept in
// the state with the filter's own state, so every later point uses the same transfer
// function.
//
// A Laplace filter H(s) = N(s)/D(s) runs as continuous-time states stepped by the
// trapezoidal rule (the bilinear transform, without its ill-conditioned z-domain
// coefficients): common powers of s are cancelled, the polynomial part of an improper
// H is a chain of trapezoidal differentiators, the strictly proper rest a state-space
// model in controllable canonical form. A static solve gives H(0) times the input and
// seeds the states with their steady state, so the first transient step starts
// consistent. With a pole at s = 0 (z = 1) only an input of 0 has a steady state, at any
// level: the last argument is that level, an unknown of the equations, and the result is
// the level plus the input, so that "level = result" says "input = 0". A Z filter
// H(z) = N(1/z)/D(1/z) samples its input every T seconds from t0 and holds (or, with
// tau > 0, ramps to) the result; at a sample instant the output is that sample's (no
// delay); a static solve gives H(1) times the input.
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <vector>

#include "vams/sim/filters.h"
#include "vams/sim/op_state.h"
#include "vams/sim/scratch.h"
#include "vams_sim.h"

namespace {

using cplx = std::complex<double>;
using vams::sim::ScratchScope;
template <class T>
using Vec = vams::sim::ScratchVec<T>;

void clearPartials(double* partials, uint32_t nargs) {
  if (partials)
    for (uint32_t k = 0; k < nargs; ++k) partials[k] = 0.0;
}

void histSet(vams_op_state* s, const Vec<double>& v) {
  std::copy(v.begin(), v.end(), vams::sim::histWrite(s, static_cast<uint32_t>(v.size())));
}

// The call's arguments, the two vectors taken apart.
struct Call {
  bool ok = false;
  double x = 0.0;
  Vec<double> first, second, rest;
  // The argument after all the call can have, `optional` in number: the level.
  bool hasLevel(size_t optional) const { return rest.size() > optional; }
};
// The static solve of a filter with a pole at DC: its value, and the derivatives by the input and by the level.
struct Steady {
  double y = 0.0, gain = 0.0, byLevel = 0.0;
};
Steady integrator(const Call& c, size_t optional) {
  if (!c.hasLevel(optional)) return {std::nan(""), 0.0, 0.0};  // (the card alone has put the pole there)
  return {c.rest.back() + c.x, 1.0, 1.0};
}
Call parse(const double* args, uint32_t nargs) {
  Call c;
  uint32_t k = 0;
  if (nargs < 3) return c;
  c.x = args[k++];
  for (Vec<double>* v : {&c.first, &c.second}) {
    double len = k < nargs ? args[k++] : -1.0;
    if (!(len >= 0.0) || k + static_cast<uint32_t>(len) > nargs) return c;
    v->assign(args + k, args + k + static_cast<uint32_t>(len));
    k += static_cast<uint32_t>(len);
  }
  c.rest.assign(args + k, args + nargs);
  c.ok = true;
  return c;
}

// The polynomial (ascending powers of X) whose roots are the (re, im) pairs: a factor
// (1 - X/r) per root of a Laplace filter (X = s; a root at the origin is the factor s),
// (1 - r X) per root of a Z filter (X = 1/z).
Vec<double> fromRoots(const Vec<double>& pairs, bool z) {
  Vec<cplx> p{1.0};
  for (size_t k = 0; k + 1 < pairs.size(); k += 2) {
    cplx r(pairs[k], pairs[k + 1]);
    cplx f0, f1;
    if (z)
      f0 = 1.0, f1 = -r;
    else if (r == cplx(0.0))
      f0 = 0.0, f1 = 1.0;
    else
      f0 = 1.0, f1 = -1.0 / r;
    Vec<cplx> q(p.size() + 1, 0.0);
    for (size_t i = 0; i < p.size(); ++i) {
      q[i] += p[i] * f0;
      q[i + 1] += p[i] * f1;
    }
    p.swap(q);
  }
  Vec<double> out;
  for (const cplx& c : p) out.push_back(c.real());  // conjugate pairs: the imaginary parts cancel
  return out;
}

void trim(Vec<double>& p) {
  while (!p.empty() && p.back() == 0.0) p.pop_back();
}

// Numerator and denominator of the call (ascending powers). `zerosFirst`/`polesSecond`:
// which vectors are roots. A null zero vector is the numerator 1.
void transfer(const Call& c, bool rootsFirst, bool rootsSecond, bool z, Vec<double>& num, Vec<double>& den) {
  num = rootsFirst ? fromRoots(c.first, z) : c.first;
  den = rootsSecond ? fromRoots(c.second, z) : c.second;
  if (rootsFirst && c.first.empty()) num = {1.0};
}

// Solves a x = b (n x n, row-major) by Gaussian elimination with partial pivoting.
bool solve(Vec<double> a, Vec<double>& b, size_t n) {
  for (size_t col = 0; col < n; ++col) {
    size_t piv = col;
    for (size_t r = col + 1; r < n; ++r)
      if (std::fabs(a[r * n + col]) > std::fabs(a[piv * n + col])) piv = r;
    if (a[piv * n + col] == 0.0) return false;
    if (piv != col) {
      for (size_t k = 0; k < n; ++k) std::swap(a[col * n + k], a[piv * n + k]);
      std::swap(b[col], b[piv]);
    }
    for (size_t r = col + 1; r < n; ++r) {
      double f = a[r * n + col] / a[col * n + col];
      if (f == 0.0) continue;
      for (size_t k = col; k < n; ++k) a[r * n + k] -= f * a[col * n + k];
      b[r] -= f * b[col];
    }
  }
  for (size_t col = n; col-- > 0;) {
    double s = b[col];
    for (size_t k = col + 1; k < n; ++k) s -= a[col * n + k] * b[k];
    b[col] = s / a[col * n + col];
  }
  return true;
}

// ---- Laplace filters ------------------------------------------------------------------------
// hist = [valid, q, K, a[q], r[q], c[K+1], x[q], u, w[K]]: a the monic denominator (a_q = 1
// omitted), r the numerator of the strictly proper part, c the polynomial part, x the
// states, u the input of the point, w the derivatives s^k u (k = 1..K).
struct Laplace {
  static constexpr size_t kOptional = 1;  // eps
  bool valid = false;  // a denominator that is not zero
  size_t q = 0, K = 0;
  Vec<double> a, r, c, x, w;
  double u = 0.0;

  static Laplace build(Vec<double> num, Vec<double> den) {
    Laplace f;
    trim(num);
    trim(den);
    if (den.empty()) return f;
    f.valid = true;
    if (num.empty()) num = {0.0};
    size_t off = 0;  // common powers of s cancel (LRM 4.5.11.4)
    while (off < num.size() && off < den.size() && num[off] == 0.0 && den[off] == 0.0) ++off;
    if (off >= num.size())
      num = {0.0};
    else
      num.erase(num.begin(), num.begin() + static_cast<std::ptrdiff_t>(off));
    den.erase(den.begin(), den.begin() + static_cast<std::ptrdiff_t>(off));
    trim(num);
    if (num.empty()) num = {0.0};
    double lead = den.back();
    f.q = den.size() - 1;
    for (size_t k = 0; k < f.q; ++k) f.a.push_back(den[k] / lead);
    Vec<double> rem;
    for (double v : num) rem.push_back(v / lead);
    // Polynomial division by the monic denominator: rem = c * den + r.
    if (rem.size() > f.q) {
      f.K = rem.size() - 1 - f.q;
      f.c.assign(f.K + 1, 0.0);
      for (size_t k = rem.size(); k-- > f.q;) {
        double coef = rem[k];
        f.c[k - f.q] = coef;
        rem[k] = 0.0;
        for (size_t j = 0; j < f.q; ++j) rem[k - f.q + j] -= coef * f.a[j];
      }
    } else {
      f.c.assign(1, 0.0);
    }
    rem.resize(f.q, 0.0);
    f.r = rem;
    f.x.assign(f.q, 0.0);
    f.w.assign(f.K, 0.0);
    return f;
  }
  Vec<double> save() const {
    Vec<double> h{valid ? 1.0 : 0.0, static_cast<double>(q), static_cast<double>(K)};
    h.insert(h.end(), a.begin(), a.end());
    h.insert(h.end(), r.begin(), r.end());
    h.insert(h.end(), c.begin(), c.end());
    h.insert(h.end(), x.begin(), x.end());
    h.push_back(u);
    h.insert(h.end(), w.begin(), w.end());
    return h;
  }
  static bool load(const vams_op_state* s, Laplace& f) {
    if (s->hist_len < 3) return false;
    const double* h = s->hist;
    f.valid = h[0] != 0.0;
    f.q = static_cast<size_t>(h[1]);
    f.K = static_cast<size_t>(h[2]);
    if (s->hist_len != 3 + 3 * f.q + 2 * f.K + 2) return false;
    size_t k = 3;
    auto take = [&](Vec<double>& v, size_t n) {
      v.assign(h + k, h + k + n);
      k += n;
    };
    take(f.a, f.q);
    take(f.r, f.q);
    take(f.c, f.K + 1);
    take(f.x, f.q);
    f.u = h[k++];
    take(f.w, f.K);
    return true;
  }
  // The steady state (a static solve): x0 = u / a0, the derivatives 0; with a pole at s = 0, u = 0 and any x0.
  Steady steady(const Call& call) {
    u = call.x;
    std::fill(w.begin(), w.end(), 0.0);
    std::fill(x.begin(), x.end(), 0.0);
    if (q == 0 || (a[0] == 0.0 && r[0] == 0.0)) return {c[0] * u, c[0], 0.0};
    if (a[0] == 0.0) {
      const Steady s = integrator(call, kOptional);
      x[0] = (s.y - u - c[0] * u) / r[0];
      return s;
    }
    x[0] = u / a[0];
    return {r[0] * x[0] + c[0] * u, c[0] + r[0] / a[0], 0.0};
  }
  // One trapezoidal step of length h to input uin, or backward Euler's (`afresh`: what the input
  // was before does not count). Returns y; *gain = dy/du.
  double step(double h, double uin, bool afresh, double* gain) {
    const double hh = afresh ? h : 0.5 * h;
    double g = 0.0, y = 0.0;
    if (q > 0) {
      // (I - hh A) x = (I + hh A) x_prev + hh B (u_prev + u); A x = shift(x) + e_q (-a.x)
      Vec<double> m(q * q, 0.0), rhs(q), b(q, 0.0);
      auto ax = [&](size_t i) {  // (A x_prev)_i
        if (i + 1 < q) return x[i + 1];
        double s = 0.0;
        for (size_t j = 0; j < q; ++j) s -= a[j] * x[j];
        return s;
      };
      for (size_t i = 0; i < q; ++i) {
        m[i * q + i] = 1.0;
        if (i + 1 < q)
          m[i * q + i + 1] -= hh;
        else
          for (size_t j = 0; j < q; ++j) m[i * q + j] += hh * a[j];
        rhs[i] = afresh ? x[i] : x[i] + hh * ax(i);
      }
      rhs[q - 1] += hh * (afresh ? uin : u + uin);
      b[q - 1] = hh;
      if (!solve(m, rhs, q) || !solve(m, b, q)) return 0.0;
      x = rhs;
      for (size_t j = 0; j < q; ++j) {
        y += r[j] * x[j];
        g += r[j] * b[j];
      }
    }
    // The polynomial part: s^k u by k trapezoidal differentiators.
    double prev = u, cur = uin, dcur = 1.0;
    y += c[0] * uin;
    g += c[0];
    for (size_t k = 0; k < K; ++k) {
      double wk = afresh ? (cur - prev) / h : 2.0 / h * (cur - prev) - w[k];
      dcur *= afresh ? 1.0 / h : 2.0 / h;
      prev = w[k];
      w[k] = wk;
      cur = wk;
      y += c[k + 1] * wk;
      g += c[k + 1] * dcur;
    }
    u = uin;
    *gain = g;
    return y;
  }
};

double laplace(const vams_step* step, const vams_op_state* acc, vams_op_state* next, const double* args, uint32_t nargs,
               double* partials, bool rootsFirst, bool rootsSecond) {
  clearPartials(partials, nargs);
  const ScratchScope scope;
  Call c = parse(args, nargs);
  if (!c.ok) return 0.0;
  Laplace f;
  bool have = acc->valid && Laplace::load(acc, f);
  if (!have) {  // the start of the analysis: sample the coefficients
    Vec<double> num, den;
    transfer(c, rootsFirst, rootsSecond, false, num, den);
    f = Laplace::build(num, den);
  }
  Steady s;
  if (f.valid && have && step->dt > 0.0)
    s.y = f.step(step->dt, c.x, step->afresh != 0, &s.gain);
  else if (f.valid)
    s = f.steady(c);
  const double y = s.y;
  if (partials) partials[0] = s.gain;
  if (partials && c.hasLevel(Laplace::kOptional)) partials[nargs - 1] = s.byLevel;
  next->valid = 1;
  next->flags |= VAMS_OP_DYNAMIC;
  next->a = y;
  histSet(next, f.save());
  return y;
}

// ---- Z filters ------------------------------------------------------------------------------
// hist = [valid, nn, nd, n[nn], d[nd], next sample index, from, to, ts, uh[nn - 1], yh[nd - 1]]
struct Zi {
  static constexpr size_t kOptional = 3;  // T, tau, t0
  bool valid = false;
  Vec<double> n, d, uh, yh;
  double next = 0.0, from = 0.0, to = 0.0, ts = -1.0;

  static Zi build(Vec<double> num, Vec<double> den) {
    Zi f;
    trim(num);
    trim(den);
    if (den.empty() || den[0] == 0.0) return f;
    if (num.empty()) num = {0.0};
    f.valid = true;
    f.n = num;
    f.d = den;
    f.uh.assign(num.size() - 1, 0.0);
    f.yh.assign(den.size() - 1, 0.0);
    return f;
  }
  Vec<double> save() const {
    Vec<double> h{valid ? 1.0 : 0.0, static_cast<double>(n.size()), static_cast<double>(d.size())};
    h.insert(h.end(), n.begin(), n.end());
    h.insert(h.end(), d.begin(), d.end());
    h.push_back(next);
    h.push_back(from);
    h.push_back(to);
    h.push_back(ts);
    h.insert(h.end(), uh.begin(), uh.end());
    h.insert(h.end(), yh.begin(), yh.end());
    return h;
  }
  static bool load(const vams_op_state* s, Zi& f) {
    if (s->hist_len < 3) return false;
    const double* h = s->hist;
    f.valid = h[0] != 0.0;
    size_t nn = static_cast<size_t>(h[1]), nd = static_cast<size_t>(h[2]);
    if (nn == 0 || nd == 0 || s->hist_len != 3 + 2 * nn + 2 * nd + 2) return false;
    size_t k = 3;
    f.n.assign(h + k, h + k + nn);
    k += nn;
    f.d.assign(h + k, h + k + nd);
    k += nd;
    f.next = h[k++];
    f.from = h[k++];
    f.to = h[k++];
    f.ts = h[k++];
    f.uh.assign(h + k, h + k + nn - 1);
    k += nn - 1;
    f.yh.assign(h + k, h + k + nd - 1);
    return true;
  }
  // The steady state (a static solve): H(1) u, H at z = 1 after common factors (1 - 1/z) are cancelled. With a pole
  // left there, u = 0 and any level; the samples of the past are those of the state.
  Steady steady(const Call& call) {
    Vec<double> num = n, den = d;
    bool numZero = false, denZero = false;
    double sn = 0.0, sd = 0.0;
    while (true) {
      sn = atOne(num, numZero);
      sd = atOne(den, denZero);
      if (!numZero || !denZero || num.size() == 1) break;
      dropRootAtOne(num);
      dropRootAtOne(den);
    }
    Steady s;
    if (!numZero && (sd == 0.0 || (denZero && call.hasLevel(kOptional))))
      s = integrator(call, kOptional);
    else if (sd != 0.0)
      s.gain = sn / sd, s.y = s.gain * call.x;
    from = to = s.byLevel != 0.0 ? call.rest.back() : s.y;
    ts = -1.0;
    std::fill(uh.begin(), uh.end(), call.x);
    std::fill(yh.begin(), yh.end(), to);
    return s;
  }
  // The polynomial at 1, and whether that is 0 but for the rounding of the sum.
  static double atOne(const Vec<double>& p, bool& zero) {
    double sum = 0.0, size = 0.0;
    for (double v : p) sum += v, size += std::fabs(v);
    zero = vams::sim::isRoundingOf(sum, size);
    return sum;
  }
  // p(X) / (1 - X) for a p that is 0 at 1.
  static void dropRootAtOne(Vec<double>& p) {
    for (size_t k = 1; k < p.size(); ++k) p[k] += p[k - 1];
    p.pop_back();
  }
  // One sample of the recurrence d0 y = sum n_j u_{-j} - sum_{j>0} d_j y_{-j}.
  double sample(double u) {
    double s = n[0] * u;
    for (size_t j = 1; j < n.size(); ++j) s += n[j] * uh[j - 1];
    for (size_t j = 1; j < d.size(); ++j) s -= d[j] * yh[j - 1];
    double y = s / d[0];
    if (!uh.empty()) {
      uh.insert(uh.begin(), u);
      uh.pop_back();
    }
    if (!yh.empty()) {
      yh.insert(yh.begin(), y);
      yh.pop_back();
    }
    return y;
  }
};

double zi(const vams_step* step, const vams_op_state* acc, vams_op_state* next, const double* args, uint32_t nargs,
          double* partials, bool rootsFirst, bool rootsSecond) {
  clearPartials(partials, nargs);
  const ScratchScope scope;
  Call c = parse(args, nargs);
  if (!c.ok || c.rest.empty()) return 0.0;
  double period = c.rest[0];
  double tau = c.rest.size() > 1 && !std::isnan(c.rest[1]) ? c.rest[1] : 0.0;
  double t0 = c.rest.size() > 2 && !std::isnan(c.rest[2]) ? c.rest[2] : 0.0;
  if (!(period > 0.0)) return 0.0;
  Zi f;
  bool have = acc->valid && Zi::load(acc, f);
  if (!have) {
    Vec<double> num, den;
    transfer(c, rootsFirst, rootsSecond, true, num, den);
    f = Zi::build(num, den);
  }
  double t = step->abstime, y = 0.0, gain = 0.0, byLevel = 0.0;
  double eps = 1e-9 * period;
  if (f.valid) {
    if (!have || step->dt <= 0.0) {  // a static solve: the steady state H(1) u, the samples up to now taken
      const Steady s = f.steady(c);
      y = s.y, gain = s.gain, byLevel = s.byLevel;
      f.next = t + eps >= t0 ? std::floor((t - t0 + eps) / period) + 1.0 : 0.0;
    } else {
      bool now = false;
      for (int guard = 0; guard < 1000000 && t0 + f.next * period <= t + eps; ++guard) {
        double at = t0 + f.next * period;
        double current =
            (tau > 0.0 && f.ts >= 0.0 && at < f.ts + tau) ? f.from + (f.to - f.from) * (at - f.ts) / tau : f.to;
        f.from = current;
        f.to = f.sample(c.x);
        f.ts = at;
        f.next += 1.0;
        now = std::fabs(at - t) <= eps;
      }
      if (tau > 0.0 && f.ts >= 0.0 && t < f.ts + tau) {
        y = f.from + (f.to - f.from) * std::max(0.0, t - f.ts) / tau;
      } else {
        y = f.to;
        if (now) gain = f.n[0] / f.d[0];
      }
    }
  }
  if (partials) partials[0] = gain;
  if (partials && c.hasLevel(Zi::kOptional)) partials[nargs - 1] = byLevel;
  next->valid = 1;
  histSet(next, f.save());
  if (f.valid) {  // the next sample, and the end of a ramp under way, are corners of the output
    double at = t0 + f.next * period;
    if (tau > 0.0 && f.ts >= 0.0 && f.ts + tau > t + eps) at = std::min(at, f.ts + tau);
    if (at > t + eps) next->breakpoint = at, next->flags |= VAMS_OP_BREAKPOINT;
  }
  return y;
}

}  // namespace

extern "C" {

int vams_op_ac_gain(const vams_step* step, uint32_t op, const vams_op_state* acc, const double* args, uint32_t nargs,
                    double omega, double* re, double* im) {
  (void)step;
  *re = *im = 0.0;
  if (op == VAMS_AC_NONE) return 0;
  if (omega < 0.0) return 1;  // the static part: no dynamic operator in it
  cplx h;
  switch (op) {
    case VAMS_AC_IDT:
      // held at its initial condition (idt's assert): the large-signal partials
      if (nargs > 2 && !std::isnan(args[2]) && args[2] != 0.0) return 0;
      [[fallthrough]];
    case VAMS_AC_IDTMOD:
      if (omega == 0.0) return 0;
      h = 1.0 / cplx(0.0, omega);
      break;
    case VAMS_AC_ABSDELAY: {
      // as vams_op_absdelay freezes it
      double td = nargs > 1 && std::isfinite(args[1]) ? std::max(0.0, args[1]) : 0.0;
      if (nargs > 2 && !std::isnan(args[2]))
        td = std::min(td, std::max(0.0, args[2]));
      else if (acc && acc->valid)
        td = acc->b;
      h = std::exp(cplx(0.0, -omega * td));
      break;
    }
    default: {
      const ScratchScope scope;
      Call c = parse(args, nargs);
      if (!c.ok) return 0;
      bool z = op >= VAMS_AC_ZI_ZP;                                      // (VAMS_AC_IDTMOD, above them, has its case)
      uint32_t form = z ? op - VAMS_AC_ZI_ZP : op - VAMS_AC_LAPLACE_ZP;  // zp, zd, np, nd
      Vec<double> num, den;
      transfer(c, form == 0 || form == 1, form == 0 || form == 2, z, num, den);
      double T = z && !c.rest.empty() ? c.rest[0] : 0.0;
      cplx x = z ? std::exp(cplx(0.0, -omega * T)) : cplx(0.0, omega);  // X = 1/z, or s
      cplx n(0.0), d(0.0), pw(1.0);
      for (size_t k = 0; k < std::max(num.size(), den.size()); ++k, pw *= x) {
        if (k < num.size()) n += num[k] * pw;
        if (k < den.size()) d += den[k] * pw;
      }
      if (d == cplx(0.0)) return 0;
      h = n / d;
    }
  }
  *re = h.real();
  *im = h.imag();
  return 1;
}

double vams_op_laplace_zp(const vams_step* s, const vams_op_state* a, vams_op_state* n, const double* args,
                          uint32_t nargs, double* p) {
  return laplace(s, a, n, args, nargs, p, true, true);
}
double vams_op_laplace_zd(const vams_step* s, const vams_op_state* a, vams_op_state* n, const double* args,
                          uint32_t nargs, double* p) {
  return laplace(s, a, n, args, nargs, p, true, false);
}
double vams_op_laplace_np(const vams_step* s, const vams_op_state* a, vams_op_state* n, const double* args,
                          uint32_t nargs, double* p) {
  return laplace(s, a, n, args, nargs, p, false, true);
}
double vams_op_laplace_nd(const vams_step* s, const vams_op_state* a, vams_op_state* n, const double* args,
                          uint32_t nargs, double* p) {
  return laplace(s, a, n, args, nargs, p, false, false);
}
double vams_op_zi_zp(const vams_step* s, const vams_op_state* a, vams_op_state* n, const double* args, uint32_t nargs,
                     double* p) {
  return zi(s, a, n, args, nargs, p, true, true);
}
double vams_op_zi_zd(const vams_step* s, const vams_op_state* a, vams_op_state* n, const double* args, uint32_t nargs,
                     double* p) {
  return zi(s, a, n, args, nargs, p, true, false);
}
double vams_op_zi_np(const vams_step* s, const vams_op_state* a, vams_op_state* n, const double* args, uint32_t nargs,
                     double* p) {
  return zi(s, a, n, args, nargs, p, false, true);
}
double vams_op_zi_nd(const vams_step* s, const vams_op_state* a, vams_op_state* n, const double* args, uint32_t nargs,
                     double* p) {
  return zi(s, a, n, args, nargs, p, false, false);
}

}  // extern "C"
