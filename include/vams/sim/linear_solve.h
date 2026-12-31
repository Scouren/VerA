// The linear solve of the runners' Newton iterations (runner.cpp, mixed_runner.cpp) and of
// their ac sweeps (small_signal.cpp): sparse LU, and dense elimination (dense_solve.h) for
// systems without a clear solution. (Dense is not faster at any size.)
//
// The pattern of a system is the set of entries that were ever non-zero, so it depends on
// values alone: `vamsc --run` and a compiled program, whose devices compute the same
// Jacobians, choose the same order and get the same bits.
//
// analyse(), once per pattern: an order of rows and columns with little fill (Markowitz
// counts, pivots at least a tenth of their column), then the flat arrays of L and U.
// refactor(), once per iterate: the numbers in that order, no search, no allocation. It
// notes the largest multiplier and the smallest pivot; where the old order is a bad one
// for the new numbers, analyse() runs again, and where that finds no usable pivot either
// the system is singular or nearly so: solveDense decides (and words the diagnosis).
#pragma once
#include <cstddef>
#include <cstdint>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "vams/sim/dense_solve.h"

namespace vams {

// One pass over a matrix: is every entry finite, and how many are not zero?
struct MatrixScan {
  bool finite = true;
  size_t nonZeros = 0;
};
// `cells`: the elements that can differ from 0, ascending; empty: every one can. Here and below.
MatrixScan scanMatrix(std::span<const double> m, std::span<const uint32_t> cells = {});

class LinearSolver {
 public:
  // The system: rows and columns `index` of a row-major matrix with `width` columns. The
  // same system as before keeps its analysis.
  void select(std::span<const uint32_t> index, size_t width);
  void forget() { known_ = ordered_ = false, from_.clear(), other_.clear(); }  // the pattern
  // Solves matrix[index, index] dx = b in place. `scan` is scanMatrix(matrix, cells); a matrix that is
  // not finite goes to the dense solve.
  Contradiction solve(std::span<const double> matrix, const MatrixScan& scan, std::span<double> b,
                      std::span<const uint32_t> cells = {});

  struct Counts {
    uint64_t dense = 0, sparse = 0, analyses = 0;
  };
  const Counts& counts() const { return counts_; }

 private:
  void findPattern(std::span<const double> matrix, std::span<const uint32_t> cells);
  bool scaleRows(std::span<const double> matrix);
  bool analyse();
  bool refactor(std::span<const double> matrix, std::span<double> b);
  Contradiction dense(std::span<const double> matrix, std::span<double> b);

  uint32_t n_ = 0;
  size_t width_ = 0;
  std::vector<uint32_t> index_;
  Counts counts_;

  // Rows and columns with entries (the numbers in every array below), and rows without.
  std::vector<uint32_t> rowId_, colId_, emptyRow_;

  // The pattern, by row: column and place in the matrix. `other_`: the non-zeros of the
  // matrix outside the system (held unknowns), for the count that finds new entries.
  bool known_ = false, ordered_ = false;
  std::vector<uint32_t> rowStart_, col_;
  std::vector<uint32_t> from_, other_;  // (a matrix of 2^32 elements would take 32 GB)
  std::vector<double> value_, scale_;   // the scaled entries; per row 1 / its largest entry

  // The factors, in pivot order: row i of the factors is row rowOf_[i] of the system, and column i its unknown
  // colOf_[i]. Every place in `factors_` that a step reads or writes is worked out once, by layOutFactors:
  // a row is its entries of L (unit diagonal), its pivot, its entries of U.
  std::vector<uint32_t> rowOf_, colOf_;
  struct Row {
    uint32_t movesEnd;           // into moves_: its entries of the matrix, which start where the last row's end
    uint32_t first, pivot, end;  // its entries in factors_
    uint32_t equation, unknown;  // in the right-hand side, and in the solution
  };
  struct Move {
    uint32_t from, to;  // from the matrix into factors_
  };
  std::vector<Row> steps_;
  std::vector<Move> moves_;
  std::vector<uint32_t> fill_;  // entries of factors_ that the matrix does not have
  std::vector<uint32_t> column_,
      target_;  // per entry its column; per product of L and U, in order, the entry it goes to
  std::vector<double> factors_, inverse_, y_;

  // analyse(): the active submatrix, and its steps.
  static constexpr uint32_t kDone = UINT32_MAX;
  static constexpr uint32_t kSearch = 4;  // columns, and rows, looked at for a pivot
  struct Entry {
    uint32_t col;
    double value;
  };
  struct Pivot {
    uint32_t row = kDone, col = kDone;
  };
  void startElimination();
  double sizeOf(uint32_t r, uint32_t c) const;
  double largestIn(uint32_t c) const;
  // The active rows, or columns, by how many active entries they have: (that number, the row).
  struct ByCount {
    std::vector<uint32_t> count;  // kDone: not active
    std::set<std::pair<uint32_t, uint32_t>> order;
    void clear() { count.clear(), order.clear(); }
    void add(uint32_t entries) {
      order.emplace_hint(order.end(), entries, static_cast<uint32_t>(count.size()));
      count.push_back(entries);
    }
    void set(uint32_t k, uint32_t entries) {
      if (count[k] == entries) return;
      auto node = order.extract({count[k], k});
      count[k] = node.value().first = entries;
      if (entries != kDone) order.insert(std::move(node));
    }
  };
  Pivot choosePivot() const;
  void eliminate(uint32_t step, Pivot at);
  void layOutFactors();
  std::vector<std::vector<Entry>> rows_, upper_;
  std::vector<std::vector<uint32_t>> cols_, lower_;
  ByCount rowCounts_, colCounts_;
  std::vector<uint32_t> place_, stepOfCol_;

  DenseWork dense_;
};

}  // namespace vams
