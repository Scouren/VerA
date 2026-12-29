// The linear solver of the runners (src/sim/linear_solve.cpp).
#include <cmath>
#include <cstdint>
#include <format>
#include <random>
#include <vector>

#include "ut.h"
#include "vams/sim/linear_solve.h"

using namespace vams;

namespace {
struct System {
  uint32_t n;
  std::vector<double> a;
  explicit System(uint32_t size) : n(size), a(size_t(size) * size, 0.0) {}
  double& at(uint32_t r, uint32_t c) { return a[size_t(r) * n + c]; }
  void conductance(uint32_t i, uint32_t j, double g) { at(i, i) += g, at(j, j) += g, at(i, j) -= g, at(j, i) -= g; }
};
std::vector<uint32_t> all(uint32_t n) {
  std::vector<uint32_t> v(n);
  for (uint32_t k = 0; k < n; ++k) v[k] = k;
  return v;
}
Contradiction dense(const System& s, std::vector<double>& b) {
  DenseWork w;
  w.a = s.a;
  return solveDense(w, b.data(), s.n);
}
// The largest residual, against its row times the largest unknown (volts and picoamperes
// share a system: against a row's own terms both solvers are at times 1e-8 off).
double backwardError(const System& s, const std::vector<double>& x, const std::vector<double>& b) {
  double worst = 0.0, big = 0.0;
  for (double v : x) big = std::max(big, std::fabs(v));
  for (uint32_t r = 0; r < s.n; ++r) {
    double sum = -b[r], size = std::fabs(b[r]);
    for (uint32_t c = 0; c < s.n; ++c)
      sum += s.a[size_t(r) * s.n + c] * x[c], size += std::fabs(s.a[size_t(r) * s.n + c]) * big;
    if (size > 0.0) worst = std::max(worst, std::fabs(sum) / size);
  }
  return worst;
}
}  // namespace

TEST(sparse_solutions_solve_their_systems) {
  std::mt19937_64 gen(1);
  auto real = [&](double lo, double hi) {
    return std::uniform_real_distribution<double>(lo, hi)(gen);
  };
  for (uint32_t n : {1u, 2u, 3u, 7u, 20u, 60u, 150u})
    for (int round = 0; round < 10; ++round) {
      System s(n);  // a random net of conductances over nine decades, and flow unknowns of sources
      const uint32_t nodes = n < 4 ? n : n - n / 5;
      for (uint32_t i = 0; i < nodes; ++i) s.at(i, i) += std::pow(10.0, real(-9, -3));
      for (uint32_t i = 1; i < nodes; ++i)
        s.conductance(i, static_cast<uint32_t>(gen() % i), std::pow(10.0, real(-9, 0)));
      for (uint32_t k = nodes; k < n; ++k) s.at(k - nodes, k) = s.at(k, k - nodes) = 1.0;
      LinearSolver solver;
      const std::vector<uint32_t> index = all(n);
      solver.select(index, n);
      for (int step = 0; step < 4; ++step) {  // the same pattern, other numbers
        std::vector<double> b(n);
        for (double& v : b) v = real(-1, 1);
        std::vector<double> x = b;
        const Contradiction left = solver.solve(s.a, scanMatrix(s.a), x);
        CHECK_EQ(left.excess, 0.0);
        const double error = backwardError(s, x, b);
        if (!(error < 1e-14)) ut::fail(__FILE__, __LINE__, std::format("n = {}: backward error {}", n, error));
        for (uint32_t i = 0; i < nodes; ++i) s.at(i, i) *= real(1.0, 2.0);
      }
      CHECK_EQ(solver.counts().dense, 0u);
      CHECK_EQ(solver.counts().sparse, 4u);
    }
}

// The old order is no order for the new numbers, and an entry appears that was zero so far.
// A device may name the elements it can write: the solver looks at no other, and finds the same order and the same bits.
TEST(the_named_elements_are_enough) {
  std::mt19937_64 gen(2);
  for (int round = 0; round < 50; ++round) {
    const uint32_t n = 2 + static_cast<uint32_t>(gen() % 40);
    System s(n);
    std::vector<uint32_t> cells;
    for (uint32_t at = 0; at < n * n; ++at)
      if (at % (n + 1) == 0 || gen() % 5 == 0) cells.push_back(at);
    LinearSolver whole, named;
    whole.select(all(n), n), named.select(all(n), n);
    for (int step = 0; step < 5; ++step) {
      for (uint32_t at : cells)  // some come and go
        s.a[at] = gen() % 4 == 0 && at % (n + 1) != 0 ? 0.0 : static_cast<double>(gen() % 1000 + 1) / 7.0;
      std::vector<double> x(n, 1.0), y(n, 1.0);
      const MatrixScan one = scanMatrix(s.a), other = scanMatrix(s.a, cells);
      CHECK_EQ(one.nonZeros, other.nonZeros);
      whole.solve(s.a, one, x);
      named.solve(s.a, other, y, cells);
      CHECK(x == y);
    }
    CHECK_EQ(whole.counts().analyses, named.counts().analyses);
  }
}

TEST(sparse_order_follows_the_numbers_and_the_pattern) {
  System s(3);
  s.at(0, 0) = 1.0, s.at(0, 1) = 1.0, s.at(1, 0) = 1.0, s.at(1, 1) = 3.0, s.at(2, 2) = 1.0;
  LinearSolver solver;
  const std::vector<uint32_t> index = all(3);
  solver.select(index, 3);
  auto solve = [&] {
    std::vector<double> x{1.0, 2.0, 3.0};
    solver.solve(s.a, scanMatrix(s.a), x);
    CHECK(backwardError(s, x, {1.0, 2.0, 3.0}) < 1e-14);
  };
  solve();
  CHECK_EQ(solver.counts().analyses, 1u);
  s.at(0, 0) = 1e-9, s.at(1, 1) = 1e-9;
  solve();
  s.at(0, 0) = 1.0, s.at(1, 1) = 3.0;
  solve();
  const uint64_t before = solver.counts().analyses;
  s.at(2, 0) = 5.0;
  solve();
  CHECK_EQ(solver.counts().analyses, before + 1);
  s.at(2, 0) = 0.0;  // the pattern keeps it
  solve();
  CHECK_EQ(solver.counts().analyses, before + 1);
  CHECK_EQ(solver.counts().dense, 0u);
}

// Singular systems, nearly singular ones and those that are not finite are the dense solve's, bit for bit.
TEST(systems_without_a_clear_solution_are_solved_densely) {
  for (int kind = 0; kind < 5; ++kind) {
    System s(4);
    s.conductance(0, 1, 1e-3), s.conductance(1, 2, 2e-3);
    s.at(3, 3) = 1.0;
    if (kind == 1) s.at(0, 0) += 1e-15;  // floating but for rounding
    if (kind == 2) s.at(3, 3) = 0.0;     // an equation of nothing
    if (kind == 3) s.at(0, 0) = INFINITY;
    if (kind == 4) s.at(2, 1) = NAN;
    LinearSolver solver;
    const std::vector<uint32_t> index = all(4);
    solver.select(index, 4);
    std::vector<double> x{1.0, 2.0, 3.0, 4.0}, y = x;
    const Contradiction a = solver.solve(s.a, scanMatrix(s.a), x), b = dense(s, y);
    CHECK_EQ(solver.counts().dense, 1u);
    CHECK_EQ(a.equation, b.equation);
    CHECK(a.excess == b.excess);
    for (int k = 0; k < 4; ++k) CHECK(x[k] == y[k] || (std::isnan(x[k]) && std::isnan(y[k])));
    if (kind == 0) CHECK(a.significant(1.0));
  }
}

// Held unknowns are left out; what is in their rows and columns does not count as new.
TEST(a_system_is_a_selection_of_rows_and_columns) {
  System s(4);
  s.conductance(0, 1, 1.0), s.conductance(1, 2, 1.0), s.conductance(2, 3, 1.0);
  LinearSolver solver;
  const std::vector<uint32_t> index{1, 2};
  solver.select(index, 4);
  for (int k = 0; k < 3; ++k) {
    std::vector<double> x{3.0, 0.0};  // [2 -1; -1 2] x = (3, 0)
    solver.solve(s.a, scanMatrix(s.a), x);
    CHECK(std::fabs(x[0] - 2.0) < 1e-15 && std::fabs(x[1] - 1.0) < 1e-15);
  }
  CHECK_EQ(solver.counts().analyses, 1u);
}

// An unknown without an equation, and nothing that names it (a ground net): it stays where it is.
TEST(empty_equations_are_left_out) {
  System s(4);
  s.conductance(0, 2, 1.0), s.at(0, 0) += 1.0, s.at(3, 3) = 2.0;  // nothing in row and column 1
  LinearSolver solver;
  const std::vector<uint32_t> index = all(4);
  solver.select(index, 4);
  std::vector<double> x{1.0, 0.0, 1.0, 4.0};
  CHECK_EQ(solver.solve(s.a, scanMatrix(s.a), x).excess, 0.0);
  CHECK_EQ(solver.counts().sparse, 1u);
  CHECK(std::fabs(x[0] - 2.0) < 1e-15 && x[1] == 0.0 && std::fabs(x[2] - 3.0) < 1e-15 && x[3] == 2.0);
  x = {1.0, 5.0, 1.0, 4.0};  // 0 = 5
  const Contradiction left = solver.solve(s.a, scanMatrix(s.a), x);
  CHECK_EQ(solver.counts().dense, 1u);
  CHECK_EQ(left.equation, 1u);
  CHECK_EQ(left.excess, 5.0);
}

// Twenty stages of gain 10: every pivot is 1 before the scaling, and the solution 1e20.
TEST(a_huge_solution_is_a_nearly_singular_system) {
  const uint32_t n = 21;
  System s(n);
  for (uint32_t k = 0; k < n; ++k) s.at(k, k) = 1.0;
  for (uint32_t k = 1; k < n; ++k) s.at(k, k - 1) = -10.0;
  LinearSolver solver;
  const std::vector<uint32_t> index = all(n);
  solver.select(index, n);
  std::vector<double> x(n, 0.0), y;
  x[0] = 1.0, y = x;
  const Contradiction a = solver.solve(s.a, scanMatrix(s.a), x), b = dense(s, y);
  CHECK_EQ(solver.counts().dense, 1u);
  CHECK(x == y);
  CHECK_EQ(a.excess, b.excess);
}
