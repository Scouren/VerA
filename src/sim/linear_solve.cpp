// Sparse LU of the runners (vams/sim/linear_solve.h).
#include "vams/sim/linear_solve.h"

#include <algorithm>
#include <cmath>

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
    for (size_t at : from_) seen += matrix[at] != 0.0;
    for (size_t at : other_) seen += matrix[at] != 0.0;
  }
  if (!known_ || seen != scan.nonZeros) findPattern(matrix, cells);
  bool regular = rowId_.size() == colId_.size();
  for (uint32_t r : emptyRow_) regular = regular && b[r] == 0.0;  // else 0 = b: a contradiction
  if (!regular || !scaleRows(matrix)) return dense(matrix, b);
  if (!(ordered_ && refactor(b)) && !(analyse() && refactor(b))) {
    ordered_ = false;
    return dense(matrix, b);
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
  for (size_t at : from_) was[at] = 1;
  for (size_t at : other_) was[at] = 1;
  std::vector<uint32_t> number(width_, UINT32_MAX);  // of the system's rows and columns
  for (uint32_t k = 0; k < n_; ++k) number[index_[k]] = k;
  std::vector<uint32_t> row;
  col_.clear(), from_.clear(), other_.clear();
  auto look = [&](size_t at) {
    if (matrix[at] == 0.0 && !was[at]) return;
    const size_t r = at / width_;
    const uint32_t i = r < width_ ? number[r] : UINT32_MAX, j = number[at % width_];
    if (i == UINT32_MAX || j == UINT32_MAX) {
      other_.push_back(at);
      return;
    }
    row.push_back(i), col_.push_back(j), from_.push_back(at);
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
  rowCount_.resize(n), colCount_.resize(n), place_.assign(n, kDone);
  for (uint32_t k = 0; k < n; ++k) {
    rowCount_[k] = static_cast<uint32_t>(rows_[k].size());
    colCount_[k] = static_cast<uint32_t>(cols_[k].size());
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

// The active rows, or columns, with the fewest entries, those with fewer first.
uint32_t LinearSolver::fewest(const std::vector<uint32_t>& count, uint32_t (&found)[kSearch]) {
  uint32_t used = 0;
  for (uint32_t k = 0; k < count.size(); ++k) {
    if (count[k] == kDone || (used == kSearch && count[k] >= count[found[kSearch - 1]])) continue;
    uint32_t at = used < kSearch ? used++ : kSearch - 1;
    for (; at > 0 && count[k] < count[found[at - 1]]; --at) found[at] = found[at - 1];
    found[at] = k;
  }
  return used;
}

// Pivot.row is kDone where no entry looked at is large enough.
LinearSolver::Pivot LinearSolver::choosePivot() const {
  Pivot best;
  uint64_t bestCost = UINT64_MAX;
  double bestSize = 0.0;
  auto offer = [&](uint32_t r, uint32_t c, double size, double big) {
    if (!(size >= kThreshold * big) || !(size > kPivot)) return;
    const uint64_t cost = uint64_t(rowCount_[r] - 1) * (colCount_[c] - 1);
    if (cost > bestCost || (cost == bestCost && size <= bestSize)) return;
    bestCost = cost, bestSize = size, best = {r, c};
  };
  uint32_t found[kSearch];
  for (uint32_t k = 0, used = fewest(colCount_, found); k < used; ++k) {
    const double big = largestIn(found[k]);
    for (uint32_t r : cols_[found[k]]) offer(r, found[k], sizeOf(r, found[k]), big);
  }
  for (uint32_t k = 0, used = fewest(rowCount_, found); k < used; ++k)
    for (const Entry& e : rows_[found[k]]) offer(found[k], e.col, std::fabs(e.value), largestIn(e.col));
  return best;
}

// The pivot's row goes to `upper_`, its column out of the rows below it, with the entries that fills in.
void LinearSolver::eliminate(uint32_t step, Pivot at) {
  double pivot = 0.0;
  for (const Entry& e : rows_[at.row]) {
    std::erase(cols_[e.col], at.row);
    --colCount_[e.col];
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
        ++colCount_[e.col];
      }
    }
    for (const Entry& e : row) place_[e.col] = kDone;
    row.erase(row.begin() + own);
    rowCount_[r] = static_cast<uint32_t>(row.size());
  }
  rowCount_[at.row] = colCount_[at.col] = kDone;
}

// The flat arrays of refactor(), in pivot order.
void LinearSolver::layOutFactors() {
  const uint32_t n = static_cast<uint32_t>(rowId_.size());
  aStart_.assign(1, 0), lStart_.assign(1, 0), uStart_.assign(1, 0);
  aCol_.clear(), aFrom_.clear(), lCol_.clear(), uCol_.clear();
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t r = rowOf_[i];
    for (uint32_t p = rowStart_[r]; p < rowStart_[r + 1]; ++p)
      aCol_.push_back(stepOfCol_[col_[p]]), aFrom_.push_back(p);
    lCol_.insert(lCol_.end(), lower_[r].begin(), lower_[r].end());
    const auto first = static_cast<std::ptrdiff_t>(uCol_.size());
    for (const Entry& e : upper_[i]) uCol_.push_back(stepOfCol_[e.col]);
    std::sort(uCol_.begin() + first, uCol_.end());
    aStart_.push_back(static_cast<uint32_t>(aCol_.size()));
    lStart_.push_back(static_cast<uint32_t>(lCol_.size()));
    uStart_.push_back(static_cast<uint32_t>(uCol_.size()));
  }
  u_.resize(uCol_.size());
  inverse_.resize(n), y_.resize(n);
  work_.assign(n, 0.0);
}

// The factors of the scaled entries and the solution, row by row. `b` is written only if
// the pivots were good.
bool LinearSolver::refactor(std::span<double> b) {
  const uint32_t n = static_cast<uint32_t>(rowId_.size());
  double* const w = work_.data();  // the row at work; all zero between rows
  double* const u = u_.data();
  double* const inverse = inverse_.data();
  double* const y = y_.data();
  const uint32_t* const uCol = uCol_.data();
  const uint32_t* const uStart = uStart_.data();
  double largest = 0.0, smallest = INFINITY, given = 0.0;
  for (uint32_t i = 0; i < n; ++i) {
    for (uint32_t p = aStart_[i]; p < aStart_[i + 1]; ++p) w[aCol_[p]] = value_[aFrom_[p]];
    double rhs = b[rowId_[rowOf_[i]]] * scale_[rowOf_[i]];
    given = std::max(given, std::fabs(rhs));
    for (uint32_t p = lStart_[i]; p < lStart_[i + 1]; ++p) {
      const uint32_t k = lCol_[p];
      const double f = w[k] * inverse[k];
      w[k] = 0.0;
      largest = std::max(largest, std::fabs(f));
      rhs -= f * y[k];
      for (uint32_t q = uStart[k]; q < uStart[k + 1]; ++q) w[uCol[q]] -= f * u[q];
    }
    const double pivot = w[i];
    w[i] = 0.0;
    smallest = std::min(smallest, std::fabs(pivot));
    inverse[i] = 1.0 / pivot;
    y[i] = rhs;
    for (uint32_t q = uStart[i]; q < uStart[i + 1]; ++q) {
      u[q] = w[uCol[q]];
      w[uCol[q]] = 0.0;
    }
  }
  // A pivot that is not a number makes a multiplier or a later pivot so; min and max keep
  // their first argument then, but the solution shows it.
  if (!(largest <= kMultiplier) || !(smallest > kPivot)) return false;
  for (uint32_t i = n; i-- > 0;) {
    double sum = y[i];
    for (uint32_t q = uStart[i]; q < uStart[i + 1]; ++q) sum -= u[q] * y[uCol[q]];
    y[i] = sum * inverse[i];
  }
  double check = 0.0, size = 0.0;
  // check: 0 if all are finite
  for (uint32_t i = 0; i < n; ++i) check += y[i] - y[i], size = std::max(size, std::fabs(y[i]));
  if (!(check == 0.0) || size > kGain * given) return false;
  std::ranges::fill(b, 0.0);
  for (uint32_t i = 0; i < n; ++i) b[colId_[colOf_[i]]] = y[i];
  return true;
}

}  // namespace vams
