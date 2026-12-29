// $table_model (LRM 9.21): table based interpolation and lookup.
//
// Arguments (sema lays them out; runtime/vams_sim.h):
//   N, mode (0 a file, 1 arrays), M (the number of arrays), the N table inputs, then
//   mode 0: the file name; mode 1: each of the M arrays as its length and its elements;
//   last: the control string ("" when omitted).
//
// Two steps:
//   * `capture`, at the first executed call of the site (9.21.1:1001: a later change of the arrays or the file is not
//     seen): the samples are read. `prepare`, then and where the control string is another one: the string is parsed
//     (Table 9-30..9-32), the independent columns and the dependent one are taken, the points sorted, and identical
//     ones dropped (a point with the same independents and another dependent is an error). Both results are the
//     site's state, laid out as `Table` says; it is not copied from state to state (vams/sim/op_state.h).
//   * `Lookup`, at every evaluation: recursive interpolation (Figure 9-2). The isolines of the outermost dimension are
//     each interpolated in the remaining dimensions at the lookup point, and the values so found in the outermost
//     dimension. Every scheme is linear in the sample values, so the derivative with respect to an inner input is the
//     same interpolation of the isolines' derivatives.
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <numeric>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "vams/sim/context.h"
#include "vams/sim/op_state.h"
#include "vams/sim/scratch.h"
#include "vams_sim.h"

namespace {

using vams::sim::ScratchScope, vams::sim::ScratchVec;

struct Scheme {
  char degree = '1';  // 'D', '1', '2', '3' ('I': the column is ignored)
  char lo = 'L', hi = 'L';
};

double num(const vams_arg& a) {
  return a.kind == VAMS_ARG_INTEGER ? static_cast<double>(a.integer) : a.real;
}
std::string_view str(const vams_arg& a) {
  return a.kind == VAMS_ARG_STRING ? vams::view(a.string) : std::string_view();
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

// ---- the state of a site --------------------------------------------------------------------------------------------
// Behind the header, in this order:
//   the samples as captured, row by row; the control string (packed into doubles) and per dimension its Scheme;
//   the points, column by column, in ascending order of their independents (the outermost first): `dims` columns of
//   independents, the dependent one, and `bend`: what a spline needs in the innermost dimension (see bends).
struct Table {
  enum : uint32_t { Columns, Samples, ControlLength, Dims, Points, kHeader };
  double* h;

  size_t at(uint32_t field) const { return static_cast<size_t>(h[field]); }
  size_t dims() const { return at(Dims); }
  size_t points() const { return at(Points); }
  double* samples() const { return h + kHeader; }
  char* control() const { return reinterpret_cast<char*>(samples() + at(Columns) * at(Samples)); }
  double* schemes() const { return samples() + at(Columns) * at(Samples) + packed(at(ControlLength)); }
  double* column(size_t k) const { return schemes() + dims() + k * points(); }
  double* values() const { return column(dims()); }
  double* bend() const { return column(dims() + 1); }

  static size_t packed(size_t chars) { return (chars + sizeof(double) - 1) / sizeof(double); }

  bool preparedFor(std::string_view text) const {
    return dims() > 0 && at(ControlLength) == text.size() && std::memcmp(control(), text.data(), text.size()) == 0;
  }
  Scheme scheme(size_t dim) const {
    Scheme s;
    std::memcpy(static_cast<void*>(&s), schemes() + dim, sizeof s);
    return s;
  }
};

// ---- one dimension --------------------------------------------------------------------------------------------------

// What a spline over (xs, ys) needs beside the samples, into bend[n]: the second derivatives at the samples of a cubic
// one, the first ones of a quadratic one. work[n]: scratch.
void bends(const double* xs, const double* ys, size_t n, Scheme s, double* bend, double* work) {
  if (n < 2 || s.degree == 'D' || s.degree == '1') return;
  auto h = [&](size_t i) {
    return xs[i + 1] - xs[i];
  };
  auto secant = [&](size_t i) {
    return (ys[i + 1] - ys[i]) / h(i);
  };
  if (s.degree == '2') {
    // C1 quadratic spline with its one end condition at the low end: `C` S'(x0) = 0,
    // otherwise the first piece is the secant (S'' = 0 there).
    bend[0] = s.lo == 'C' ? 0.0 : secant(0);
    for (size_t i = 0; i + 1 < n; ++i) bend[i + 1] = 2.0 * (ys[i + 1] - ys[i]) / h(i) - bend[i];
    return;
  }
  // The tridiagonal system of the second derivatives by the Thomas algorithm: work holds its diagonal, bend the right
  // side. An end with `C` is clamped (S' = 0), otherwise natural (S'' = 0).
  const bool clampLow = s.lo == 'C', clampHigh = s.hi == 'C';
  auto above = [&](size_t i) {
    return i == 0 && !clampLow ? 0.0 : h(i) / 6.0;
  };
  work[0] = clampLow ? h(0) / 3.0 : 1.0;
  bend[0] = clampLow ? secant(0) : 0.0;
  for (size_t i = 1; i < n; ++i) {
    double below = h(i - 1) / 6.0, diagonal, right;
    if (i + 1 < n)
      diagonal = (h(i - 1) + h(i)) / 3.0, right = secant(i) - secant(i - 1);
    else if (clampHigh)
      diagonal = h(i - 1) / 3.0, right = -(ys[i] - ys[i - 1]) / h(i - 1);
    else
      below = 0.0, diagonal = 1.0, right = 0.0;
    const double w = below / work[i - 1];
    work[i] = diagonal - w * above(i - 1);
    bend[i] = right - w * bend[i - 1];
  }
  bend[n - 1] /= work[n - 1];
  for (size_t i = n - 1; i-- > 0;) bend[i] = (bend[i] - above(i) * bend[i + 1]) / work[i];
}

// The interpolation of (xs, ys), xs strictly increasing, at q; *slope its derivative. An extrapolation that is an error
// has been told before (Lookup::check).
double along(const double* xs, const double* ys, const double* bend, size_t n, double q, Scheme s, double* slope) {
  *slope = 0.0;
  if (n == 1) return ys[0];
  size_t i = static_cast<size_t>(std::upper_bound(xs, xs + n, q) - xs);  // the interval that q is in
  i = i == 0 ? 0 : std::min(i - 1, n - 2);
  if (s.degree == 'D') {  // the closest point; of two the one away from zero (9.21.4:1001)
    const double below = std::fabs(xs[i] - q), above = std::fabs(xs[i + 1] - q);
    return above < below || (above == below && std::fabs(xs[i + 1]) > std::fabs(xs[i])) ? ys[i + 1] : ys[i];
  }
  const double h = xs[i + 1] - xs[i];
  auto piece = [&](double x) {  // the interpolant of that interval
    const double u = x - xs[i];
    if (s.degree == '3') {
      const double A = (xs[i + 1] - x) / h, B = u / h;
      *slope = (ys[i + 1] - ys[i]) / h - (3.0 * A * A - 1.0) / 6.0 * h * bend[i] +
               (3.0 * B * B - 1.0) / 6.0 * h * bend[i + 1];
      return A * ys[i] + B * ys[i + 1] + ((A * A * A - A) * bend[i] + (B * B * B - B) * bend[i + 1]) * h * h / 6.0;
    }
    if (s.degree == '2') {
      const double c2 = (ys[i + 1] - ys[i] - bend[i] * h) / (h * h);
      *slope = bend[i] + 2.0 * c2 * u;
      return ys[i] + bend[i] * u + c2 * u * u;
    }
    *slope = (ys[i + 1] - ys[i]) / h;
    return ys[i] + *slope * u;
  };
  if (!(q < xs[0] || q > xs[n - 1])) return piece(q);
  const size_t end = q < xs[0] ? 0 : n - 1;
  if ((end == 0 ? s.lo : s.hi) == 'C') return ys[end];
  piece(xs[end]);  // the slope the interpolation has at that end
  return ys[end] + *slope * (q - xs[end]);
}

// ---- all dimensions -------------------------------------------------------------------------------------------------
struct Lookup {
  const Table& table;
  const double* q;       // the lookup point
  bool outside = false;  // outside the table in a dimension where extrapolation is an error

  void check(const double* xs, size_t first, size_t last, size_t dim) {
    const Scheme s = table.scheme(dim);
    if (xs[first] == xs[last - 1]) return;  // one sample or isoline: nothing to extrapolate
    outside |= (s.lo == 'E' && q[dim] < xs[first]) || (s.hi == 'E' && q[dim] > xs[last - 1]);
  }

  // The value at q[dim..] of the points [first, last), which share the coordinates before `dim`.
  // grad[k], k >= dim: its derivative with respect to q[k].
  double value(size_t dim, size_t first, size_t last, double* grad) {
    const double* xs = table.column(dim);
    const Scheme s = table.scheme(dim);
    check(xs, first, last, dim);
    if (dim + 1 == table.dims())
      return along(xs + first, table.values() + first, table.bend() + first, last - first, q[dim], s, &grad[dim]);
    const ScratchScope scope;
    ScratchVec<size_t> begin = isolines(xs, first, last, q[dim], s);
    const size_t n = begin.size() - 1, inner = table.dims();
    ScratchVec<double> at(n), ys(n), bend(n), work(n), slopes(n * inner);
    for (size_t i = 0; i < n; ++i) {
      at[i] = xs[begin[i]];
      ys[i] = value(dim + 1, begin[i], begin[i + 1], &slopes[i * inner]);
    }
    bends(at.data(), ys.data(), n, s, bend.data(), work.data());
    const double v = along(at.data(), ys.data(), bend.data(), n, q[dim], s, &grad[dim]);
    for (size_t k = dim + 1; k < inner; ++k) {
      for (size_t i = 0; i < n; ++i) ys[i] = slopes[i * inner + k];
      bends(at.data(), ys.data(), n, s, bend.data(), work.data());
      double unused;
      grad[k] = along(at.data(), ys.data(), bend.data(), n, q[dim], s, &unused);
    }
    return v;
  }

  // Where the isolines of [first, last) that the value at `at` depends on begin, and where the last one ends: all of
  // them for a spline, the two around `at` otherwise.
  static ScratchVec<size_t> isolines(const double* xs, size_t first, size_t last, double at, Scheme s) {
    auto endOf = [&](size_t p) {
      return static_cast<size_t>(std::upper_bound(xs + p, xs + last, xs[p]) - xs);
    };
    auto beginOf = [&](size_t p) {
      return static_cast<size_t>(std::lower_bound(xs + first, xs + p, xs[p]) - xs);
    };
    size_t from = first, many = 2;
    if (s.degree == '2' || s.degree == '3') {
      many = last - first;
    } else {
      const size_t above = static_cast<size_t>(std::upper_bound(xs + first, xs + last, at) - xs);
      if (above > first) from = beginOf(above - 1);
      if (above == last && from > first) from = beginOf(from - 1);  // beyond the last one: the last two
    }
    ScratchVec<size_t> begin{from};
    for (size_t k = 0; k < many && begin.back() < last; ++k) begin.push_back(endOf(begin.back()));
    return begin;
  }
};

// ---- capture and preparation ----------------------------------------------------------------------------------------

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

// The M data arrays of the call: each its length and its elements.
bool readArrays(const vams_arg* args, const vams_arg* end, size_t M, std::vector<double>& data, size_t& cols,
                std::string& error) {
  cols = M;
  for (size_t c = 0; c < M; ++c) {
    const size_t rows = args < end ? static_cast<size_t>(num(*args++)) : 0;
    if (c == 0) data.resize(M * rows);
    if (rows * M != data.size()) return error = "the data arrays have different lengths", false;
    if (rows > static_cast<size_t>(end - args)) return error = "too few arguments", false;
    for (size_t r = 0; r < rows; ++r) data[r * M + c] = num(*args++);
  }
  if (std::ranges::all_of(data, [](double v) { return std::isfinite(v); })) return true;
  return error = "a sample of the data arrays is not a finite number", false;
}

// The points of the samples `data` for a control string, into the site's state.
bool prepare(vams_op_state* state, const std::vector<double>& data, size_t cols, size_t N, std::string_view control,
             std::string& error) {
  std::vector<Scheme> sub;
  int selector = 1;
  if (!parseControl(std::string(control), sub, selector, error)) return false;
  // Columns: with sub-strings, one leading column per sub-string; without, N.
  if (sub.empty()) sub.assign(N, Scheme{});
  std::vector<size_t> take;  // the columns of the independents, then the dependent one
  std::vector<Scheme> schemes;
  for (size_t k = 0; k < sub.size(); ++k)
    if (sub[k].degree != 'I') take.push_back(k), schemes.push_back(sub[k]);
  if (take.size() != N)
    return error = "the control string names " + std::to_string(take.size()) + " dimensions, but " + std::to_string(N) +
                   " table inputs are given",
           false;
  take.push_back(sub.size() + static_cast<size_t>(selector) - 1);
  if (take.back() >= cols)
    return error = "dependent variable " + std::to_string(selector) + " is beyond the " + std::to_string(cols) +
                   " columns of the data",
           false;

  const size_t rows = data.size() / cols;
  auto cell = [&](uint32_t row, size_t k) {
    return data[row * cols + take[k]];
  };
  auto differ = [&](uint32_t a, uint32_t b) {  // the first independent in which two rows differ, N: none
    size_t k = 0;
    while (k < N && cell(a, k) == cell(b, k)) ++k;
    return k;
  };
  std::vector<uint32_t> order(rows);
  std::iota(order.begin(), order.end(), 0u);
  std::ranges::stable_sort(order, [&](uint32_t a, uint32_t b) {
    const size_t k = differ(a, b);
    return k < N && cell(a, k) < cell(b, k);
  });
  bool conflict = false;
  const auto same = std::ranges::unique(order, [&](uint32_t a, uint32_t b) {
    if (differ(a, b) < N) return false;
    conflict |= cell(a, N) != cell(b, N);
    return true;
  });
  order.erase(same.begin(), same.end());
  if (conflict) return error = "two samples have the same independent values and different dependent values", false;
  if (order.empty()) return error = "the table holds no samples", false;

  double header[Table::kHeader];
  header[Table::Columns] = static_cast<double>(cols), header[Table::Samples] = static_cast<double>(rows);
  header[Table::ControlLength] = static_cast<double>(control.size());
  header[Table::Dims] = static_cast<double>(N), header[Table::Points] = static_cast<double>(order.size());
  const size_t size = Table::kHeader + data.size() + Table::packed(control.size()) + N + (N + 2) * order.size();
  const Table t{vams::sim::histWrite(state, static_cast<uint32_t>(size))};
  std::ranges::copy(header, t.h);
  std::ranges::copy(data, t.samples());
  std::memset(t.control(), 0, Table::packed(control.size()) * sizeof(double));
  std::ranges::copy(control, t.control());
  for (size_t k = 0; k < N; ++k) t.schemes()[k] = 0.0, std::memcpy(t.schemes() + k, &schemes[k], sizeof(Scheme));
  for (size_t k = 0; k <= N; ++k)
    for (size_t p = 0; p < order.size(); ++p) t.column(k)[p] = cell(order[p], k);
  // The splines of the innermost dimension: one for each run of points that share the coordinates before it.
  std::vector<double> work(order.size());
  std::ranges::fill(t.bend(), t.bend() + order.size(), 0.0);
  for (size_t first = 0, last; first < order.size(); first = last) {
    for (last = first + 1; last < order.size() && differ(order[last - 1], order[last]) == N - 1;) ++last;
    bends(t.column(N - 1) + first, t.values() + first, last - first, schemes[N - 1], t.bend() + first, work.data());
  }
  vams::sim::histMark(state, {vams::sim::newContent(), 0});  // nothing writes it any more
  return true;
}

}  // namespace

double vams_op_table_model(vams_ctx* ctx, const vams_step*, const vams_op_state*, vams_op_state* next,
                           const vams_arg* args, uint32_t nargs, double* partials) {
  if (partials) std::fill_n(partials, nargs, 0.0);
  auto fail = [&](const std::string& what) {
    if (ctx->failure.empty()) ctx->failure = "$table_model: " + what;
    return 0.0;
  };
  if (nargs < 4) return fail("too few arguments");
  constexpr size_t kInputs = 3;  // where the inputs begin
  const size_t N = static_cast<size_t>(num(args[0])), M = static_cast<size_t>(num(args[2]));
  const bool arrays = num(args[1]) != 0.0;
  if (N == 0 || nargs < kInputs + N + 1) return fail("too few arguments");
  const std::string_view control = str(args[nargs - 1]);
  const bool captured = next->hist_len != 0;
  Table table{next->hist};
  if (!captured || !table.preparedFor(control)) {
    std::string error;
    std::vector<double> data;
    size_t cols = 0;
    const vams_arg* source = args + kInputs + N;
    if (captured)
      cols = table.at(Table::Columns), data.assign(table.samples(), table.samples() + cols * table.at(Table::Samples));
    else if (!(arrays ? readArrays(source, args + nargs - 1, M, data, cols, error)
                      : readFile(std::string(str(*source)), data, cols, error)))
      return fail(error);
    if (cols == 0 || !prepare(next, data, cols, N, control, error))
      return fail(error.empty() ? "the table holds no samples" : error);
    table.h = next->hist;
  }
  next->valid = 1;
  const ScratchScope scope;
  ScratchVec<double> q(N), grad(N, 0.0);
  for (size_t k = 0; k < N; ++k) q[k] = num(args[kInputs + k]);
  Lookup lookup{table, q.data()};
  const double v = lookup.value(0, 0, table.points(), grad.data());
  if (lookup.outside) return fail("the lookup point is outside the table and extrapolation is an error");
  if (partials) std::ranges::copy(grad, partials + kInputs);
  return v;
}
