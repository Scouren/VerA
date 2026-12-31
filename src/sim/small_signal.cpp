// Small-signal analyses and the directives about them (sim/small_signal.h). Noise: noise.cpp.
#include "vams/sim/small_signal.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <numeric>

#include "vams/sim/filters.h"

namespace vams {

int SmallSignal::usage(const std::string& what) {
  err += "vamsc: --run: " + what + "\n";
  return kRunUsage;
}

// ---- small signal -------------------------------------------------------------------------------
// The device's small-signal admittance at the accepted point x (DevicePoint::smallSignal):
// n rows of 2 (n + 1) columns, real parts then imaginary parts, column n the stimulus.
bool SmallSignal::smallSignalEval(double time, double f, uint8_t mode, DeviceResult& r, AnalysisKind analysis) {
  DevicePoint p;
  p.x = x;
  p.temperature = tb.temperature;
  p.abstime = time;
  p.analysis = analysis;
  p.analysisName = tb.analysisName;
  p.tangents = true;
  p.smallSignal = mode;
  p.freq = f;
  p.iteration = 1;
  device.eval(p, r);
  if (!r.failure.empty()) {
    out += "error: " + r.failure + "\n";
    status = kRunFailed;
    return false;
  }
  if (r.jacobian.size() != x.size() * 2 * (x.size() + 1)) {
    status = runUnsupported(err, "a small-signal evaluation of module `" + module + "`");
    return false;
  }
  return true;
}

std::vector<size_t> SmallSignal::freeUnknowns() const {
  std::vector<size_t> freeIdx;
  for (size_t i = 0; i < x.size() && tb.solve; ++i)
    if (!held[i]) freeIdx.push_back(i);
  return freeIdx;
}
bool SmallSignal::index(const std::string& name, size_t& k) const {
  for (k = 0; k < unknowns.size(); ++k)
    if (unknowns[k].name == name || (unknowns[k].kind == DeviceUnknown::Potential && unknowns[k].pos == name))
      return true;
  return false;
}

SmallSignal::RealSystem::RealSystem(size_t unknowns, const std::vector<size_t>& free, bool transposed,
                                    std::span<const uint32_t> cells)
    : free_(free),
      columns_(unknowns + 1),
      n_(free.size()),
      transposed_(transposed),
      listed_(!cells.empty()),
      a_(4 * n_ * n_, 0.0) {
  std::vector<uint32_t> number(columns_, UINT32_MAX);  // of a free unknown among them
  for (uint32_t k = 0; k < n_; ++k) number[free[k]] = k;
  for (uint32_t cell : cells) {
    const Element e{number[cell / (2 * columns_)], number[cell % columns_]};  // (a row is two parts of columns_)
    if (e.row != UINT32_MAX && e.column != UINT32_MAX) elements_.push_back(e);
  }
  const auto place = [&](Element e) {
    return size_t(e.row) * n_ + e.column;
  };
  std::ranges::sort(elements_, {}, place);
  elements_.erase(
      std::unique(elements_.begin(), elements_.end(), [&](Element a, Element b) { return place(a) == place(b); }),
      elements_.end());
  placeElements();
  std::vector<uint32_t> all(2 * n_);
  std::iota(all.begin(), all.end(), 0u);
  solver_.select(all, 2 * n_);
}

void SmallSignal::RealSystem::assemble(const std::vector<double>& jac) {
  const size_t n = n_, width = 2 * columns_;
  if (!listed_) {
    uint64_t set = 0, known = 0;  // as wide as the elements: the loop runs in vectors
    for (size_t row : free_)
      for (const double *p = jac.data() + row * width, *end = p + width; p != end; ++p) set += *p != 0.0 ? 1u : 0u;
    for (uint32_t at : known_) known += jac[at] != 0.0 ? 1u : 0u;
    if (set != known) findElements(jac);
  }
  for (const Element e : elements_) {
    const double* row = jac.data() + free_[e.row] * width;
    const double re = row[free_[e.column]], im = row[columns_ + free_[e.column]];
    const size_t r = transposed_ ? e.column : e.row, c = transposed_ ? e.row : e.column;
    a_[r * 2 * n + c] = re;
    a_[r * 2 * n + n + c] = -im;
    a_[(n + r) * 2 * n + c] = im;
    a_[(n + r) * 2 * n + n + c] = re;
  }
  scan_ = scanMatrix(a_, cells_);
}

// An element of `jac` is not 0 for the first time. (Its 2^32 elements would take 32 GB: 32 bits number them.)
void SmallSignal::RealSystem::findElements(const std::vector<double>& jac) {
  const size_t n = n_, width = 2 * columns_;
  std::vector<uint8_t> seen(jac.size(), 0);
  for (uint32_t at : known_) seen[at] = 1;
  known_.clear(), elements_.clear();
  for (uint32_t i = 0; i < n; ++i) {
    const size_t row = free_[i] * width;
    for (size_t at = row; at < row + width; ++at)
      if (seen[at] |= jac[at] != 0.0; seen[at]) known_.push_back(static_cast<uint32_t>(at));
    for (uint32_t j = 0; j < n; ++j) {
      if (seen[row + free_[j]] || seen[row + columns_ + free_[j]]) elements_.push_back({i, j});
    }
  }
  placeElements();
}

// Where the elements are in a_.
void SmallSignal::RealSystem::placeElements() {
  const size_t n = n_;
  cells_.clear();
  for (const Element e : elements_) {
    const size_t r = transposed_ ? e.column : e.row, c = transposed_ ? e.row : e.column;
    for (const size_t at : {r * 2 * n + c, r * 2 * n + n + c, (n + r) * 2 * n + c, (n + r) * 2 * n + n + c})
      cells_.push_back(static_cast<uint32_t>(at));
  }
  std::ranges::sort(cells_);
}

// An ac analysis at each `//! frequencies` value around the accepted operating point: the
// free unknowns solve Y(j w) X = -stimulus (a held unknown is a source without ac part).
bool SmallSignal::acSweep(double time) {
  const size_t N = x.size(), W = N + 1;
  const std::vector<size_t> freeIdx = freeUnknowns();
  const size_t n = freeIdx.size();
  RealSystem system(N, freeIdx, false, device.smallSignalCells());
  DeviceResult at;
  const std::vector<double>& jac = at.jacobian;
  std::vector<double> b(2 * n);
  for (double f : tb.frequencies) {
    if (!smallSignalEval(time, f, 1, at)) return false;
    system.assemble(jac);
    for (size_t i = 0; i < n; ++i) {
      const double* row = jac.data() + freeIdx[i] * 2 * W;
      b[i] = -row[N];
      b[n + i] = -row[W + N];
    }
    system.solve(b);
    std::vector<double> re(N, 0.0), im(N, 0.0);
    for (size_t j = 0; j < n; ++j) re[freeIdx[j]] = b[j], im[freeIdx[j]] = b[n + j];
    if (tb.print == TbPrint::Residual) {
      out += "--- ac f = " + formatShortest(f) + " ---\n";
      for (size_t i = 0; i < N; ++i)
        out += "  x[" + unknowns[i].name + "] = (" + sci(re[i]) + ", " + sci(im[i]) + ")\n";
    }
    if (options.observer) options.observer->smallSignal(f, re, im);
    for (const TbAcRow& a : tb.acsol) {
      if (a.f != f) continue;
      double got[2] = {0.0, 0.0};
      for (const std::string* name : {&a.row, &a.col}) {
        if (name->empty()) continue;
        size_t k;
        if (!index(*name, k))
          return status = usage("line " + std::to_string(a.line) + ": `acsol " + a.head + "`: module `" + module +
                                "` has no such unknown"),
                 false;
        double sign = name == &a.row ? 1.0 : -1.0;
        got[0] += sign * re[k];
        got[1] += sign * im[k];
      }
      double want[2] = {a.re, a.im};
      double tol = a.tolGiven ? a.tol : 1e-9 * std::max(std::hypot(a.re, a.im), 1e-300);
      for (int part = 0; part < 2; ++part)
        out += "acsol " + a.head + " f=" + a.fText + (part ? " im" : " re") + " got=" + formatShortest(got[part]) +
               " want=" + formatShortest(want[part]) + " ok=" + (std::fabs(got[part] - want[part]) <= tol ? "1" : "0") +
               "\n";
    }
  }
  return true;
}

// The small signal between the unknowns the source names: every net sema has added for an operator's value (isOwnNet)
// taken out of the others' rows of `jac`, columns of the stimulus included.
void SmallSignal::withoutOwnNets(std::vector<double>& jac) const {
  using Entry = std::complex<double>;
  const size_t N = x.size(), W = N + 1;
  auto entry = [&](size_t row, size_t column) {
    return Entry(jac[row * 2 * W + column], jac[row * 2 * W + W + column]);
  };
  for (size_t k = 0; k < N; ++k) {
    if (!sim::isOwnNet(unknowns[k].name)) continue;
    const Entry pivot = entry(k, k);
    if (pivot == Entry(0.0)) continue;  // an idt in the static part: nothing depends on it there
    for (size_t row = 0; row < N; ++row) {
      const Entry factor = entry(row, k) / pivot;
      if (row == k || factor == Entry(0.0)) continue;
      for (size_t column = 0; column < W; ++column) {
        const Entry left = entry(row, column) - factor * entry(k, column);
        jac[row * 2 * W + column] = left.real();
        jac[row * 2 * W + W + column] = left.imag();
      }
    }
  }
}

// `//! acdyn` and `//! acstim` at the last accepted point: two `ok=` lines per acdyn row
// (real and imaginary part), one per acstim source.
bool SmallSignal::acChecks(double time) {
  if (tb.acdyn.empty() && tb.acstim.empty()) return true;
  const size_t N = x.size(), W = N + 1;
  auto verdict = [](double got, double want, double tol) {
    return std::fabs(got - want) <= tol || (got == want);
  };
  for (const TbAcRow& a : tb.acdyn) {
    size_t row, col;
    if (!index(a.row, row) || !index(a.col, col))
      return status = usage("line " + std::to_string(a.line) + ": `acdyn " + a.head + "`: module `" + module +
                            "` has no such unknown"),
             false;
    DeviceResult whole, still;
    if (!smallSignalEval(time, a.f, 1, whole) || !smallSignalEval(time, a.f, 2, still)) return false;
    std::vector<double>&full = whole.jacobian, &flat = still.jacobian;
    withoutOwnNets(full);
    withoutOwnNets(flat);
    double got[2] = {full[row * 2 * W + col] - flat[row * 2 * W + col],
                     full[row * 2 * W + W + col] - flat[row * 2 * W + W + col]};
    double want[2] = {a.re, a.im};
    for (int part = 0; part < 2; ++part) {
      double tol = a.tolGiven ? a.tol : 1e-9 * std::max(1.0, std::fabs(want[part]));
      out += "acdyn " + a.head + " f=" + a.fText + (part ? " im" : " re") + " got=" + formatShortest(got[part]) +
             " want=" + formatShortest(want[part]) + " ok=" + (verdict(got[part], want[part], tol) ? "1" : "0") + "\n";
    }
  }
  if (!tb.acstim.empty()) {
    DeviceResult whole;
    if (!smallSignalEval(time, 0.0, 1, whole)) return false;
    std::vector<double>& jac = whole.jacobian;
    withoutOwnNets(jac);
    std::vector<double> wantRe(N, 0.0), wantIm(N, 0.0);
    std::vector<std::pair<size_t, size_t>> at;
    for (const TbAcRow& a : tb.acstim) {
      size_t row = SIZE_MAX, col = SIZE_MAX;
      if (!index(a.row, row) && !index(a.col, col))
        return status = usage("line " + std::to_string(a.line) + ": `acstim " + a.head + "`: module `" + module +
                              "` has no such unknown"),
               false;
      index(a.col, col);
      double re = a.mag * std::cos(a.phase), im = a.mag * std::sin(a.phase);
      if (row < N) wantRe[row] += re, wantIm[row] += im;
      if (col < N) wantRe[col] -= re, wantIm[col] -= im;
      at.emplace_back(row, col);
    }
    for (size_t k = 0; k < tb.acstim.size(); ++k) {
      bool ok = true;
      for (size_t i : {at[k].first, at[k].second}) {
        if (i >= N) continue;
        double gr = jac[i * 2 * W + N], gi = jac[i * 2 * W + W + N];
        ok = ok && verdict(gr, wantRe[i], 1e-12 * std::max(1.0, std::fabs(wantRe[i]))) &&
             verdict(gi, wantIm[i], 1e-12 * std::max(1.0, std::fabs(wantIm[i])));
      }
      out += "acstim[" + std::to_string(k) + "] got=" + tb.acstim[k].head + " name=" + tb.acstim[k].name +
             " ok=" + (ok ? "1" : "0") + "\n";
    }
  }
  return true;
}

}  // namespace vams
