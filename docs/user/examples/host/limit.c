// The circuit of host.c with ldiode.va, from 0 V: Newton's method with $limit. `limit RS [plain]`; plain: no limiting.
#include "device.h"

// J y = b by Gaussian elimination; y is left in b.
static void solve(uint32_t n, double J[n][n], double* b) {
  for (uint32_t k = 0; k < n; ++k) {
    uint32_t p = k;
    for (uint32_t i = k + 1; i < n; ++i)
      if (fabs(J[i][k]) > fabs(J[p][k])) p = i;
    double row[n], t = b[k];
    memcpy(row, J[k], sizeof row), memcpy(J[k], J[p], sizeof row), memcpy(J[p], row, sizeof row);
    b[k] = b[p], b[p] = t;
    for (uint32_t i = 0; i < n; ++i) {
      if (i == k) continue;
      const double factor = J[i][k] / J[k][k];
      for (uint32_t j = k; j < n; ++j) J[i][j] -= factor * J[k][j];
      b[i] -= factor * b[k];
    }
  }
  for (uint32_t k = 0; k < n; ++k) b[k] /= J[k][k];
}

int main(int argc, char** argv) {
  device d = load("./libldiode.so", "vams_model_ldiode");
  if (argc > 1) set(&d, "rs", atof(argv[1]));
  const int limiting = argc < 3;
  finish(&d);
  const vams_model* m = d.m;
  const uint32_t n = m->num_nodes, a = unknown(&d, "a"), k = unknown(&d, "k"), ai = unknown(&d, "ai");
  double x[n], f[n], f_lim[n], g[m->num_jac_entries], J[n][n];
  memset(x, 0, sizeof x), memset(g, 0, sizeof g);

  uint32_t into[n];  // which unknowns this card's shorts join; using it is the host's choice
  d.c->collapse(d.inst, into);
  for (uint32_t i = 0; i < n; ++i)
    if (into[i] != i) printf("%s is %s\n", m->node_names[i], into[i] == VAMS_GROUND ? "0" : m->node_names[into[i]]);

  for (uint32_t it = 1; it <= 200; ++it) {
    const vams_sim_state point = {.kind = VAMS_SIM_DC, .iteration = it};
    const uint32_t how = !limiting ? 0 : it == 1 ? VAMS_EVAL_INIT_LIM : VAMS_EVAL_LIMIT;
    d.c->eval(d.inst, x, point, VAMS_EVAL_RESIST_ONLY | how, f, NULL, g, NULL);
    // f is the residual at the limited point; carry it back to x along the tangent.
    d.c->limit_rhs(d.inst, f_lim, NULL);
    for (uint32_t i = 0; i < n; ++i) f[i] -= f_lim[i];

    memset(J, 0, sizeof J);
    for (uint32_t e = 0; e < m->num_jac_entries; ++e) J[m->jac_entries[e].row][m->jac_entries[e].col] += g[e];
    f[a] += (x[a] - 1) / 1000;
    J[a][a] += 1e-3;
    memset(J[k], 0, sizeof J[k]);  // ground: V(k) = 0
    J[k][k] = 1, f[k] = x[k];

    const int settled = d.c->check_convergence(d.inst);
    d.c->advance_iteration(d.inst);
    solve(n, J, f);
    double moved = 0;
    for (uint32_t i = 0; i < n; ++i) x[i] -= f[i], moved += fabs(f[i]);
    if (settled && moved < 1e-12) {
      printf("%u iterations: V(a) = %.6f V, V(ai) = %.6f V, I = %.3f uA\n", it, x[a], x[ai], (1 - x[a]) * 1e3);
      return 0;
    }
  }
  printf("no solution after 200 iterations: V(ai) = %g V\n", x[ai]);
  return 0;
}
