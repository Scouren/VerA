// The dense linear solve behind LinearSolver (linear_solve.h).
#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace vams {

// Solves A dx = b for the n unknowns in place (the solution is left in b, indexed by
// column). Each row is first divided by its largest entry; pivoting is partial; a column
// without a usable pivot keeps dx = 0. Circuit matrices are mostly zero: a row is
// eliminated over the columns in which the pivot row is not.
// The result says whether the equations contradict each other: an equation without a pivot
// is `0 = excess` (of that equation, divided by its largest entry).
struct Contradiction {
  double excess = 0.0;
  size_t equation = 0;
  // against the size of the unknowns: rounding
  bool significant(double size) const { return excess > 1e-9 * (1.0 + size); }
};
struct DenseWork {  // kept between solves: no allocation once it has its size
  std::vector<double> a, dx;
  std::vector<size_t> pivotRow, equation;
};
// `w.a` holds the matrix (n * n, row-major) and is destroyed.
inline Contradiction solveDense(DenseWork& w, double* b, size_t n) {
  std::vector<double>& a = w.a;
  for (size_t r = 0; r < n; ++r) {
    double big = 0.0;
    for (size_t c = 0; c < n; ++c) big = std::max(big, std::fabs(a[r * n + c]));
    if (big == 0.0 || !std::isfinite(big)) continue;
    for (size_t c = 0; c < n; ++c) a[r * n + c] /= big;
    b[r] /= big;
  }
  std::vector<size_t>&pivotRow = w.pivotRow, &equation = w.equation;
  pivotRow.assign(n, SIZE_MAX);
  equation.resize(n);
  for (size_t r = 0; r < n; ++r) equation[r] = r;
  size_t row = 0;
  for (size_t col = 0; col < n && row < n; ++col) {
    size_t best = row;
    for (size_t r = row + 1; r < n; ++r)
      if (std::fabs(a[r * n + col]) > std::fabs(a[best * n + col])) best = r;
    double pivot = a[best * n + col];
    if (!(std::fabs(pivot) > 1e-13)) continue;  // no usable pivot: this unknown is not determined
    if (best != row) {
      std::swap_ranges(a.begin() + static_cast<std::ptrdiff_t>(row * n),
                       a.begin() + static_cast<std::ptrdiff_t>((row + 1) * n),
                       a.begin() + static_cast<std::ptrdiff_t>(best * n));
      std::swap(b[row], b[best]);
      std::swap(equation[row], equation[best]);
    }
    double* p = &a[row * n];
    size_t lo = 0, hi = n;      // the pivot row's columns that are not zero
    while (p[lo] == 0.0) ++lo;  // ends at `col` at the latest
    while (p[hi - 1] == 0.0) --hi;
    for (size_t c = lo; c < hi; ++c) p[c] /= pivot;
    b[row] /= pivot;
    for (size_t r = 0; r < n; ++r) {
      if (r == row) continue;
      double* q = &a[r * n];
      const double f = q[col];
      if (f == 0.0) continue;
      const bool finite = std::isfinite(f);  // else 0 * f is no zero
      for (size_t c = finite ? lo : 0, end = finite ? hi : n; c < end; ++c) q[c] -= f * p[c];
      b[r] -= f * b[row];
    }
    pivotRow[col] = row++;
  }
  std::vector<double>& dx = w.dx;
  dx.assign(n, 0.0);
  for (size_t col = 0; col < n; ++col)
    if (pivotRow[col] != SIZE_MAX) dx[col] = b[pivotRow[col]];
  Contradiction left;
  for (size_t r = row; r < n; ++r)
    if (std::fabs(b[r]) > left.excess) left = {std::fabs(b[r]), equation[r]};
  std::copy(dx.begin(), dx.end(), b);
  return left;
}

}  // namespace vams
