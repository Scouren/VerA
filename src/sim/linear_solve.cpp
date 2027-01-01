// Sparse LU of the runners (vams/sim/linear_solve.h).
#include "vams/sim/linear_solve.h"

#include <algorithm>
#include <cmath>
#include <ranges>

namespace vams {
namespace {

constexpr double kThreshold = 0.1;     // a pivot is at least this part of its column's largest entry
constexpr double kMultiplier = 100.0;  // past this multiplier the old order is a bad one for the new numbers
constexpr double kPivot = 1e-10;       // of rows scaled to 1: below, the dense solve judges the system
// a solution this many times larger than the scaled right-hand side: nearly singular, though no pivot is small (a chain
// of gain stages)
constexpr double kGain = 1e12;

}  // namespace

MatrixScan scanMatrix(std::span<const double> m, std::span<const uint32_t> cells) {
  // Counters as wide as the entries, so that the loops run in vectors.
  uint64_t bad = 0, nonZeros = 0;
  auto count = [&](double v) {
    nonZeros += v != 0.0 ? 1u : 0u;
    bad += v - v == 0.0 ? 0u : 1u;  // inf - inf and nan are not 0
  };
  const double* p = m.data();
  if (cells.empty())
    for (size_t i = 0, n = m.size(); i < n; ++i) count(p[i]);
  else
    for (uint32_t at : cells) count(p[at]);
  return {bad == 0, static_cast<size_t>(nonZeros)};
}

void LinearSolver::select(std::span<const uint32_t> index, size_t width) {
  if (width == width_ && std::ranges::equal(index, index_)) return;
  index_.assign(index.begin(), index.end());
  n_ = static_cast<uint32_t>(index.size());
  width_ = width;
  known_ = ordered_ = false;
  from_.clear();
  other_.clear();
}

Contradiction LinearSolver::solve(std::span<const double> matrix, const MatrixScan& scan, std::span<double> b,
                                  std::span<const uint32_t> cells) {
  size_t seen = 0;
  if (known_) {
    for (uint32_t at : from_) seen += matrix[at] != 0.0;
    for (uint32_t at : other_) seen += matrix[at] != 0.0;
  }
  if (!known_ || seen != scan.nonZeros) findPattern(matrix, cells);
  bool regular = rowId_.size() == colId_.size();
  for (uint32_t r : emptyRow_) regular = regular && b[r] == 0.0;  // else 0 = b: a contradiction
  if (!regular) return dense(matrix, b);
  if (!(ordered_ && refactor(matrix, b))) {
    if (!scaleRows(matrix)) return dense(matrix, b);
    if (!(analyse() && refactor(matrix, b))) {
      ordered_ = false;
      return dense(matrix, b);
    }
  }
  ++counts_.sparse;
  return {};
}

Contradiction LinearSolver::dense(std::span<const double> matrix, std::span<double> b) {
  ++counts_.dense;
  dense_.a.resize(size_t(n_) * n_);
  for (uint32_t r = 0; r < n_; ++r) {
    const double* row = matrix.data() + index_[r] * width_;
    double* to = dense_.a.data() + size_t(r) * n_;
    for (uint32_t c = 0; c < n_; ++c) to[c] = row[index_[c]];
  }
  return solveDense(dense_, b.data(), n_);
}

// The entries that are not zero now, and those of the pattern so far. An equation without
// entries (of a ground net, say) and an unknown that no equation names are left out: the
// rest is numbered through.
void LinearSolver::findPattern(std::span<const double> matrix, std::span<const uint32_t> cells) {
  std::vector<uint8_t> was(matrix.size(), 0), rowUsed(n_, 0), colUsed(n_, 0);
  for (uint32_t at : from_) was[at] = 1;
  for (uint32_t at : other_) was[at] = 1;
  std::vector<uint32_t> number(width_, UINT32_MAX);  // of the system's rows and columns
  for (uint32_t k = 0; k < n_; ++k) number[index_[k]] = k;
  std::vector<uint32_t> row;
  col_.clear(), from_.clear(), other_.clear();
  auto look = [&](size_t at) {
    if (matrix[at] == 0.0 && !was[at]) return;
    const size_t r = at / width_;
    const uint32_t i = r < width_ ? number[r] : UINT32_MAX, j = number[at % width_];
    if (i == UINT32_MAX || j == UINT32_MAX) {
      other_.push_back(static_cast<uint32_t>(at));
      return;
    }
    row.push_back(i), col_.push_back(j), from_.push_back(static_cast<uint32_t>(at));
    rowUsed[i] = colUsed[j] = 1;
  };
  // index_ ascends: the system's rows come in order
  if (cells.empty())
    for (size_t at = 0; at < matrix.size(); ++at) look(at);
  else
    for (uint32_t at : cells) look(at);
  rowId_.clear(), colId_.clear(), emptyRow_.clear();
  for (uint32_t k = 0; k < n_; ++k) {
    (rowUsed[k] ? rowId_ : emptyRow_).push_back(k);
    number[k] = static_cast<uint32_t>(colId_.size());  // n_ <= width_
    if (colUsed[k]) colId_.push_back(k);
  }
  for (uint32_t& c : col_) c = number[c];
  rowStart_.assign(1, 0);
  for (uint32_t p = 0, k = 0; k < rowId_.size(); ++k) {
    while (p < row.size() && row[p] == rowId_[k]) ++p;
    rowStart_.push_back(p);
  }
  value_.resize(col_.size());
  scale_.resize(rowId_.size());
  known_ = true;
  ordered_ = false;
}

// Each row divided by its largest entry. False: a row without one.
bool LinearSolver::scaleRows(std::span<const double> matrix) {
  bool ok = true;
  for (uint32_t r = 0; r < rowId_.size(); ++r) {
    double big = 0.0;
    for (uint32_t p = rowStart_[r]; p < rowStart_[r + 1]; ++p) {
      value_[p] = matrix[from_[p]];
      big = std::max(big, std::fabs(value_[p]));
    }
    const double s = 1.0 / big;
    ok &= s <= 1e300;  // not for an empty row, nor for one of denormal numbers
    scale_[r] = s;
    for (uint32_t p = rowStart_[r]; p < rowStart_[r + 1]; ++p) value_[p] *= s;
  }
  return ok;
}

// The order of the pivots, by elimination on lists: each step takes, among the columns and
// the rows with the fewest entries, the pivot that can fill least and is large enough in
// its column. An entry that cancels stays in the pattern.
bool LinearSolver::analyse() {
  ++counts_.analyses;
  const uint32_t n = static_cast<uint32_t>(rowId_.size());
  startElimination();
  rowOf_.resize(n), colOf_.resize(n), stepOfCol_.resize(n);
  for (uint32_t step = 0; step < n; ++step) {
    const Pivot pivot = choosePivot();
    if (pivot.row == kDone) return false;
    rowOf_[step] = pivot.row;
    colOf_[step] = pivot.col;
    stepOfCol_[pivot.col] = step;
    eliminate(step, pivot);
  }
  layOutFactors();
  return ordered_ = true;
}

// The active submatrix: everything.
void LinearSolver::startElimination() {
  const uint32_t n = static_cast<uint32_t>(rowId_.size());
  rows_.resize(n), cols_.resize(n), lower_.resize(n), upper_.resize(n);
  for (uint32_t k = 0; k < n; ++k) rows_[k].clear(), cols_[k].clear(), lower_[k].clear(), upper_[k].clear();
  for (uint32_t r = 0; r < n; ++r)
    for (uint32_t p = rowStart_[r]; p < rowStart_[r + 1]; ++p) {
      rows_[r].push_back({col_[p], value_[p]});
      cols_[col_[p]].push_back(r);
    }
  place_.assign(n, kDone);
  rowCounts_.clear(), colCounts_.clear();
  for (uint32_t k = 0; k < n; ++k) {
    rowCounts_.add(static_cast<uint32_t>(rows_[k].size()));
    colCounts_.add(static_cast<uint32_t>(cols_[k].size()));
  }
}

// Of the active entries: size of (r, c), and the largest of column c.
double LinearSolver::sizeOf(uint32_t r, uint32_t c) const {
  for (const Entry& e : rows_[r])
    if (e.col == c) return std::fabs(e.value);
  return 0.0;
}
double LinearSolver::largestIn(uint32_t c) const {
  double big = 0.0;
  for (uint32_t r : cols_[c]) big = std::max(big, sizeOf(r, c));
  return big;
}

// Pivot.row is kDone where no entry looked at is large enough.
LinearSolver::Pivot LinearSolver::choosePivot() const {
  Pivot best;
  uint64_t bestCost = UINT64_MAX;
  double bestSize = 0.0;
  auto offer = [&](uint32_t r, uint32_t c, double size, double big) {
    if (!(size >= kThreshold * big) || !(size > kPivot)) return;
    const uint64_t cost = uint64_t(rowCounts_.count[r] - 1) * (colCounts_.count[c] - 1);
    if (cost > bestCost || (cost == bestCost && size <= bestSize)) return;
    bestCost = cost, bestSize = size, best = {r, c};
  };
  for (const auto& [entries, c] : colCounts_.order | std::views::take(kSearch)) {
    const double big = largestIn(c);
    for (uint32_t r : cols_[c]) offer(r, c, sizeOf(r, c), big);
  }
  for (const auto& [entries, r] : rowCounts_.order | std::views::take(kSearch))
    for (const Entry& e : rows_[r]) offer(r, e.col, std::fabs(e.value), largestIn(e.col));
  return best;
}

// The pivot's row goes to `upper_`, its column out of the rows below it, with the entries that fills in.
void LinearSolver::eliminate(uint32_t step, Pivot at) {
  double pivot = 0.0;
  for (const Entry& e : rows_[at.row]) {
    std::erase(cols_[e.col], at.row);
    if (e.col == at.col)
      pivot = e.value;
    else
      upper_[step].push_back(e);
  }
  for (uint32_t r : cols_[at.col]) {
    std::vector<Entry>& row = rows_[r];
    uint32_t own = 0;
    for (uint32_t k = 0; k < row.size(); ++k) {
      place_[row[k].col] = k;
      if (row[k].col == at.col) own = k;
    }
    const double f = row[own].value / pivot;
    lower_[r].push_back(step);
    for (const Entry& e : upper_[step]) {
      if (place_[e.col] != kDone) {
        row[place_[e.col]].value -= f * e.value;
      } else {
        row.push_back({e.col, -f * e.value});
        cols_[e.col].push_back(r);
      }
    }
    for (const Entry& e : row) place_[e.col] = kDone;
    row.erase(row.begin() + own);
    rowCounts_.set(r, static_cast<uint32_t>(row.size()));
  }
  rowCounts_.set(at.row, kDone), colCounts_.set(at.col, kDone);
  for (const Entry& e : upper_[step]) colCounts_.set(e.col, static_cast<uint32_t>(cols_[e.col].size()));
}

// The flat arrays of refactor(), in pivot order.
void LinearSolver::layOutFactors() {
  const uint32_t n = static_cast<uint32_t>(rowId_.size());
  steps_.clear(), moves_.clear(), fill_.clear(), column_.clear(), target_.clear();
  std::vector<uint32_t> placeOf(n, kDone);  // of a column in the row at hand
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t r = rowOf_[i];
    Row row{0, static_cast<uint32_t>(column_.size()), 0, 0, rowId_[r], colId_[colOf_[i]]};
    column_.insert(column_.end(), lower_[r].begin(), lower_[r].end());
    row.pivot = static_cast<uint32_t>(column_.size());
    column_.push_back(i);
    for (const Entry& e : upper_[i]) column_.push_back(stepOfCol_[e.col]);
    std::sort(column_.begin() + row.pivot + 1, column_.end());
    row.end = static_cast<uint32_t>(column_.size());
    for (uint32_t at = row.first; at < row.end; ++at) placeOf[column_[at]] = at;
    const size_t moves = moves_.size();
    for (uint32_t p = rowStart_[r]; p < rowStart_[r + 1]; ++p)
      moves_.push_back({from_[p], placeOf[stepOfCol_[col_[p]]]});
    row.movesEnd = static_cast<uint32_t>(moves_.size());
    for (uint32_t at = row.first; at < row.end; ++at)
      if (std::none_of(moves_.begin() + static_cast<std::ptrdiff_t>(moves), moves_.end(),
                       [&](Move m) { return m.to == at; }))
        fill_.push_back(at);
    for (uint32_t at = row.first; at < row.pivot; ++at)
      for (uint32_t q = steps_[column_[at]].pivot + 1; q < steps_[column_[at]].end; ++q)
        target_.push_back(placeOf[column_[q]]);
    for (uint32_t at = row.first; at < row.end; ++at) placeOf[column_[at]] = kDone;
    steps_.push_back(row);
  }
  factors_.resize(column_.size());
  inverse_.resize(n), y_.resize(n);
}

// The factors of the entries, each row divided by its largest one, and the solution, row by row. `b` is written
// only if the pivots were good.
bool LinearSolver::refactor(std::span<const double> matrix, std::span<double> b) {
  const double* const m = matrix.data();
  double* const f = factors_.data();
  double* const inverse = inverse_.data();
  double* const y = y_.data();
  const uint32_t* const column = column_.data();
  const Row* const steps = steps_.data();
  const size_t n = steps_.size();
  const Move* move = moves_.data();
  const uint32_t* target = target_.data();
  for (uint32_t at : fill_) f[at] = 0.0;
  double largest = 0.0, smallest = INFINITY, given = 0.0, steepest = 0.0;
  for (size_t i = 0; i < n; ++i) {
    const Row row = steps[i];
    const Move* const end = moves_.data() + row.movesEnd;
    double big = 0.0;
    for (const Move* p = move; p != end; ++p) big = std::max(big, std::fabs(m[p->from]));
    const double scale = 1.0 / big;
    steepest = std::max(steepest, scale);  // infinite for an empty row
    for (; move != end; ++move) f[move->to] = m[move->from] * scale;
    double rhs = b[row.equation] * scale;
    given = std::max(given, std::fabs(rhs));
    for (uint32_t at = row.first; at < row.pivot; ++at) {
      const uint32_t k = column[at];
      const double l = f[at] * inverse[k];
      largest = std::max(largest, std::fabs(l));
      rhs -= l * y[k];
      for (uint32_t q = steps[k].pivot + 1, end = steps[k].end; q < end; ++q) f[*target++] -= l * f[q];
    }
    const double pivot = f[row.pivot];
    smallest = std::min(smallest, std::fabs(pivot));
    inverse[i] = 1.0 / pivot;
    y[i] = rhs;
  }
  // A pivot that is not a number makes a multiplier or a later pivot so; min and max keep
  // their first argument then, but the solution shows it.
  if (!(largest <= kMultiplier) || !(smallest > kPivot) || !(steepest <= 1e300)) return false;
  double check = 0.0, size = 0.0;  // check: 0 if all are finite
  for (size_t i = n; i-- > 0;) {
    double sum = y[i];
    for (uint32_t q = steps[i].pivot + 1; q < steps[i].end; ++q) sum -= f[q] * y[column[q]];
    const double v = sum * inverse[i];
    y[i] = v;
    check += v - v, size = std::max(size, std::fabs(v));
  }
  if (!(check == 0.0) || size > kGain * given) return false;
  if (n < b.size()) std::ranges::fill(b, 0.0);
  for (size_t i = 0; i < n; ++i) b[steps[i].unknown] = y[i];
  return true;
}

}  // namespace vams
