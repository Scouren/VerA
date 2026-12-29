// $table_model (LRM 9.21): table based interpolation and lookup.
//
// Arguments (sema lays them out; runtime/vams_sim.h):
//   N, mode (0 a file, 1 arrays), M (the number of arrays), the N table inputs, then
//   mode 0: the file name; mode 1: each of the M arrays as its length and its elements;
//   last: the control string ("" when omitted).
//
// The data source is captured at the first executed call of the site (9.21.1:1001) and
// kept in the site's state (hist = columns, rows, the samples row by row), so a later
// change of the arrays or the file is not seen. Each evaluation parses the control string
// (Table 9-30..9-32), takes the independent columns and the dependent one, drops identical
// duplicate points (a point with the same independents and another dependent is an
// error), and interpolates recursively (Figure 9-2): the outermost dimension's isolines
// are each interpolated in the remaining dimensions at the lookup point, and the values
// so found are interpolated in the outermost dimension. Every scheme is linear in the
// sample values, so the derivative with respect to an inner input is the same
// interpolation of the isolines' derivatives.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "vams/sim/context.h"
#include "vams/sim/op_state.h"
#include "vams_sim.h"

namespace {

struct Scheme {
  char degree = '1';  // 'D', '1', '2', '3' ('I': the column is ignored)
  char lo = 'L', hi = 'L';
};

struct Failure {
  std::string what;
};

double num(const vams_arg& a) {
  return a.kind == VAMS_ARG_INTEGER ? static_cast<double>(a.integer) : a.real;
}
std::string str(const vams_arg& a) {
  return a.kind == VAMS_ARG_STRING ? std::string(a.string.ptr, a.string.len) : std::string();
}

// The control string: sub-strings (one per leading column) and the dependent selector.
bool parseControl(const std::string& control, std::vector<Scheme>& out, int& selector, std::string& error) {
  std::string interp = control, sel;
  if (size_t semi = control.find(';'); semi != std::string::npos) {
    interp = control.substr(0, semi);
    sel = control.substr(semi + 1);
  }
  selector = 1;
  if (!sel.empty()) {
    char* end = nullptr;
    long v = std::strtol(sel.c_str(), &end, 10);
    if (*end != '\0' || v < 1) {
      error = "the dependent selector `" + sel + "` is not a column number from 1";
      return false;
    }
    selector = static_cast<int>(v);
  }
  out.clear();
  if (interp.empty()) return true;
  size_t start = 0;
  while (true) {
    size_t comma = interp.find(',', start);
    std::string sub = interp.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
    sub.erase(std::remove(sub.begin(), sub.end(), ' '), sub.end());
    if (sub.size() > 3) {
      error = "the control sub-string `" + sub + "` has more than 3 characters";
      return false;
    }
    Scheme s;
    size_t k = 0;
    if (k < sub.size() && std::strchr("ID123", sub[k])) s.degree = sub[k++];
    std::string ext = sub.substr(k);
    for (char ch : ext)
      if (!std::strchr("CLE", ch)) {
        error = std::string("`") + ch + "` in the control sub-string `" + sub +
                "` is no interpolation or extrapolation character";
        return false;
      }
    if (s.degree == 'I' && !ext.empty()) {
      error = "an ignored column `I` takes no extrapolation characters";
      return false;
    }
    if (ext.size() == 1) s.lo = s.hi = ext[0];
    if (ext.size() == 2) s.lo = ext[0], s.hi = ext[1];
    out.push_back(s);
    if (comma == std::string::npos) break;
    start = comma + 1;
  }
  return true;
}

// One-dimensional interpolation of (xs, ys), xs strictly increasing, at q.
// Returns the value; *dq its derivative with respect to q.
double interp1(const std::vector<double>& xs, const std::vector<double>& ys, double q, const Scheme& s, double* dq) {
  const size_t n = xs.size();
  *dq = 0.0;
  if (n == 1) return ys[0];
  if (s.degree == 'D') {  // closest point; equidistant: away from zero (9.21.4:1001)
    if ((q < xs[0] && s.lo == 'E') || (q > xs[n - 1] && s.hi == 'E'))
      throw Failure{"the lookup point is outside the table and extrapolation is an error"};
    size_t best = 0;
    for (size_t i = 1; i < n; ++i) {
      double d = std::fabs(xs[i] - q), b = std::fabs(xs[best] - q);
      if (d < b || (d == b && std::fabs(xs[i]) > std::fabs(xs[best]))) best = i;
    }
    return ys[best];
  }
  // Slopes at the samples (splines) or per interval (linear).
  std::vector<double> h(n - 1);
  for (size_t i = 0; i + 1 < n; ++i) h[i] = xs[i + 1] - xs[i];
  std::vector<double> M;  // cubic: second derivatives at the samples
  std::vector<double> d;  // quadratic: first derivatives at the samples
  if (s.degree == '3') {
    // Tridiagonal system for M; an end with `C` is clamped (S' = 0), otherwise natural (M = 0).
    std::vector<double> a(n, 0.0), b(n, 0.0), c(n, 0.0), r(n, 0.0);
    if (s.lo == 'C') {
      b[0] = h[0] / 3.0, c[0] = h[0] / 6.0, r[0] = (ys[1] - ys[0]) / h[0];
    } else {
      b[0] = 1.0;
    }
    for (size_t i = 1; i + 1 < n; ++i) {
      a[i] = h[i - 1] / 6.0, b[i] = (h[i - 1] + h[i]) / 3.0, c[i] = h[i] / 6.0;
      r[i] = (ys[i + 1] - ys[i]) / h[i] - (ys[i] - ys[i - 1]) / h[i - 1];
    }
    if (s.hi == 'C') {
      a[n - 1] = h[n - 2] / 6.0, b[n - 1] = h[n - 2] / 3.0, r[n - 1] = -(ys[n - 1] - ys[n - 2]) / h[n - 2];
    } else {
      b[n - 1] = 1.0;
    }
    for (size_t i = 1; i < n; ++i) {  // Thomas algorithm
      double w = a[i] / b[i - 1];
      b[i] -= w * c[i - 1];
      r[i] -= w * r[i - 1];
    }
    M.assign(n, 0.0);
    M[n - 1] = r[n - 1] / b[n - 1];
    for (size_t i = n - 1; i-- > 0;) M[i] = (r[i] - c[i] * M[i + 1]) / b[i];
  } else if (s.degree == '2') {
    // C1 quadratic spline with its one end condition at the low end: `C` S'(x0) = 0,
    // otherwise the first piece is the secant (S'' = 0 there).
    d.assign(n, 0.0);
    d[0] = s.lo == 'C' ? 0.0 : (ys[1] - ys[0]) / h[0];
    for (size_t i = 0; i + 1 < n; ++i) d[i + 1] = 2.0 * (ys[i + 1] - ys[i]) / h[i] - d[i];
  }
  auto piece = [&](size_t i, double x, double* slope) {  // the interpolant on interval i
    double u = x - xs[i];
    if (s.degree == '3') {
      double A = (xs[i + 1] - x) / h[i], B = u / h[i];
      *slope = (ys[i + 1] - ys[i]) / h[i] - (3.0 * A * A - 1.0) / 6.0 * h[i] * M[i] +
               (3.0 * B * B - 1.0) / 6.0 * h[i] * M[i + 1];
      return A * ys[i] + B * ys[i + 1] + ((A * A * A - A) * M[i] + (B * B * B - B) * M[i + 1]) * h[i] * h[i] / 6.0;
    }
    if (s.degree == '2') {
      double c2 = (ys[i + 1] - ys[i] - d[i] * h[i]) / (h[i] * h[i]);
      *slope = d[i] + 2.0 * c2 * u;
      return ys[i] + d[i] * u + c2 * u * u;
    }
    *slope = (ys[i + 1] - ys[i]) / h[i];
    return ys[i] + *slope * u;
  };
  if (q < xs[0] || q > xs[n - 1]) {
    bool low = q < xs[0];
    char e = low ? s.lo : s.hi;
    if (e == 'E') throw Failure{"the lookup point is outside the table and extrapolation is an error"};
    size_t end = low ? 0 : n - 1;
    if (e == 'C') return ys[end];
    double slope = 0.0;
    piece(low ? 0 : n - 2, xs[end], &slope);  // the slope the interpolation has at that end
    *dq = slope;
    return ys[end] + slope * (q - xs[end]);
  }
  size_t i = static_cast<size_t>(std::upper_bound(xs.begin(), xs.end(), q) - xs.begin());
  i = i == 0 ? 0 : std::min(i - 1, n - 2);
  return piece(i, q, dq);
}

struct Point {
  std::vector<double> x;
  double y;
};

// The value at q[dim..] of the points (all of which share q's coordinates before dim);
// grad[k] for k >= dim: its derivative with respect to q[k].
double lookup(std::vector<Point>& pts, size_t dim, const std::vector<double>& q, const std::vector<Scheme>& sch,
              std::vector<double>& grad) {
  const size_t N = q.size();
  std::map<double, std::vector<Point>> iso;
  for (Point& p : pts) iso[p.x[dim]].push_back(p);
  // Only a spline depends on every isoline; the others on the two around q (beyond an end: the two there). What an
  // isoline that is not used would say of its own extrapolation is no error (9.21.4).
  const char degree = sch[dim].degree;
  if (dim + 1 < N && degree != '2' && degree != '3' && iso.size() > 2) {
    auto from = iso.upper_bound(q[dim]);
    if (from != iso.begin()) --from;
    if (std::next(from) == iso.end()) --from;
    iso.erase(iso.begin(), from);
    iso.erase(std::next(from, 2), iso.end());
  }
  std::vector<double> xs, ys;
  std::vector<std::vector<double>> g;  // per isoline: the derivatives with respect to the inner inputs
  for (auto& [x, sub] : iso) {
    xs.push_back(x);
    if (dim + 1 == N) {
      ys.push_back(sub[0].y);
      continue;
    }
    std::vector<double> gi(N, 0.0);
    ys.push_back(lookup(sub, dim + 1, q, sch, gi));
    g.push_back(gi);
  }
  double dq = 0.0;
  double v = interp1(xs, ys, q[dim], sch[dim], &dq);
  grad[dim] = dq;
  for (size_t k = dim + 1; k < N; ++k) {
    std::vector<double> col(xs.size());
    for (size_t i = 0; i < xs.size(); ++i) col[i] = g[i][k];
    double unused;
    grad[k] = interp1(xs, col, q[dim], sch[dim], &unused);
  }
  return v;
}

// Reads a table file (9.21.1): numbers separated by white space, one sample per line,
// `#` comments, blank lines ignored.
bool readFile(const std::string& path, std::vector<double>& data, size_t& cols, std::string& error) {
  std::ifstream in(path);
  if (!in) {
    error = "cannot open the table file `" + path + "`";
    return false;
  }
  std::string line;
  size_t lineNo = 0;
  cols = 0;
  while (std::getline(in, line)) {
    ++lineNo;
    if (size_t hash = line.find('#'); hash != std::string::npos) line.erase(hash);
    std::istringstream ls(line);
    std::vector<double> row;
    std::string word;
    while (ls >> word) {
      char* end = nullptr;
      double v = std::strtod(word.c_str(), &end);
      if (end == word.c_str() || *end != '\0' || !std::isfinite(v)) {
        error = "`" + path + "` line " + std::to_string(lineNo) + ": `" + word + "` is not a " +
                (std::isfinite(v) ? "number" : "finite number");
        return false;
      }
      row.push_back(v);
    }
    if (row.empty()) continue;
    if (cols == 0) cols = row.size();
    if (row.size() != cols) {
      error = "`" + path + "` line " + std::to_string(lineNo) + " has " + std::to_string(row.size()) +
              " columns, the first sample " + std::to_string(cols);
      return false;
    }
    data.insert(data.end(), row.begin(), row.end());
  }
  if (cols == 0) {
    error = "the table file `" + path + "` holds no samples";
    return false;
  }
  return true;
}

}  // namespace

double vams_op_table_model(vams_ctx* ctx, const vams_step*, const vams_op_state*, vams_op_state* next,
                           const vams_arg* args, uint32_t nargs, double* partials) {
  for (uint32_t k = 0; partials && k < nargs; ++k) partials[k] = 0.0;
  auto fail = [&](const std::string& what) {
    if (ctx->failure.empty()) ctx->failure = "$table_model: " + what;
    return 0.0;
  };
  if (nargs < 4) return fail("too few arguments");
  const size_t N = static_cast<size_t>(num(args[0]));
  const int mode = static_cast<int>(num(args[1]));
  const size_t M = static_cast<size_t>(num(args[2]));
  if (nargs < 3 + N + 1) return fail("too few arguments");
  std::vector<double> q(N);
  for (size_t k = 0; k < N; ++k) q[k] = num(args[3 + k]);
  std::string control = str(args[nargs - 1]);
  // Capture the data source at the first executed call (hist: columns, rows, samples).
  if (next->hist_len < 2) {
    std::vector<double> data;
    size_t cols = 0;
    if (mode == 0) {
      std::string error;
      if (!readFile(str(args[3 + N]), data, cols, error)) return fail(error);
    } else {
      size_t at = 3 + N, rows = 0;
      std::vector<std::vector<double>> columns;
      for (size_t a = 0; a < M; ++a) {
        if (at >= nargs) return fail("too few arguments");
        size_t len = static_cast<size_t>(num(args[at++]));
        if (a == 0) rows = len;
        if (len != rows) return fail("the data arrays have different lengths");
        std::vector<double> col;
        for (size_t i = 0; i < len && at < nargs; ++i) col.push_back(num(args[at++]));
        columns.push_back(col);
      }
      cols = M;
      for (size_t r = 0; r < rows; ++r)
        for (size_t cI = 0; cI < cols; ++cI) data.push_back(columns[cI][r]);
    }
    vams::sim::histWrite(next, static_cast<uint32_t>(2 + data.size()));
    next->hist[0] = static_cast<double>(cols);
    next->hist[1] = static_cast<double>(cols ? data.size() / cols : 0);
    std::copy(data.begin(), data.end(), next->hist + 2);
  }
  next->valid = 1;
  const size_t cols = static_cast<size_t>(next->hist[0]), rows = static_cast<size_t>(next->hist[1]);
  const double* data = next->hist + 2;
  std::vector<Scheme> sub;
  int selector = 1;
  std::string error;
  if (!parseControl(control, sub, selector, error)) return fail(error);
  // Columns: with sub-strings, one leading column per sub-string; without, N.
  size_t leading = sub.empty() ? N : sub.size();
  if (sub.empty()) sub.assign(N, Scheme{});
  std::vector<size_t> indep;
  std::vector<Scheme> sch;
  for (size_t k = 0; k < sub.size(); ++k)
    if (sub[k].degree != 'I') indep.push_back(k), sch.push_back(sub[k]);
  if (indep.size() != N)
    return fail("the control string names " + std::to_string(indep.size()) + " dimensions, but " + std::to_string(N) +
                " table inputs are given");
  size_t dep = leading + static_cast<size_t>(selector) - 1;
  if (dep >= cols)
    return fail("dependent variable " + std::to_string(selector) + " is beyond the " + std::to_string(cols) +
                " columns of the data");
  std::vector<Point> pts;
  for (size_t r = 0; r < rows; ++r) {
    Point p;
    for (size_t k : indep) p.x.push_back(data[r * cols + k]);
    p.y = data[r * cols + dep];
    bool dup = false;
    for (const Point& o : pts)
      if (o.x == p.x) {
        if (o.y != p.y) return fail("two samples have the same independent values and different dependent values");
        dup = true;
      }
    if (!dup) pts.push_back(p);
  }
  if (pts.empty()) return fail("the table holds no samples");
  try {
    std::vector<double> grad(N, 0.0);
    double v = lookup(pts, 0, q, sch, grad);
    for (size_t k = 0; partials && k < N; ++k) partials[3 + k] = grad[k];
    return v;
  } catch (const Failure& f) {
    return fail(f.what);
  }
}
