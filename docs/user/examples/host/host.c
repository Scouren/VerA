// A minimal host: one VerA device (diode.va) in a circuit that the host owns, solved by Newton's method.
//
//     1 V --[ R = 1 kOhm ]-- a --[ diode.va: rs, then the junction ]-- k = ground
//
// The device's unknowns are its two ports and its internal node: a, k, ai. The host grounds k and solves for a and ai.
#include "device.h"

int main(int argc, char** argv) {
  device d = load("./libdiode.so", "vams_model_diode");
  set(&d, "rs", argc > 1 ? atof(argv[1]) : 10);
  finish(&d);

  const vams_model* m = d.m;
  const uint32_t n = m->num_nodes, a = unknown(&d, "a"), ai = unknown(&d, "ai");
  const double source = 1.0, R = 1000.0;
  double x[n], f[n];             // the unknowns; the current that leaves each node through the device
  double g[m->num_jac_entries];  // the partials of f, entry by entry
  double J[n][n];                // ... and as a matrix
  memset(x, 0, sizeof x);
  x[a] = x[ai] = 0.6;  // near the junction's knee, as SPICE begins

  for (uint32_t k = 1; k < 50; ++k) {
    const vams_sim_state point = {.kind = VAMS_SIM_DC, .iteration = k};
    if (d.c->eval(d.inst, x, point, VAMS_EVAL_RESIST_ONLY, f, NULL, g, NULL) & VAMS_STATUS_FATAL)
      stop("eval", "the model gave up");
    memset(J, 0, sizeof J);
    for (uint32_t e = 0; e < m->num_jac_entries; ++e) J[m->jac_entries[e].row][m->jac_entries[e].col] += g[e];
    // The host's own element: R from the source to a.
    f[a] += (x[a] - source) / R;
    J[a][a] += 1 / R;

    // Newton: J dx = -f for the free unknowns a and ai.
    const double det = J[a][a] * J[ai][ai] - J[a][ai] * J[ai][a];
    const double da = (-f[a] * J[ai][ai] + f[ai] * J[a][ai]) / det;
    const double dai = (-f[ai] * J[a][a] + f[a] * J[ai][a]) / det;
    printf("iteration %u: |f| = %.3e A\n", k, fabs(f[a]) + fabs(f[ai]));
    x[a] += da;
    x[ai] += dai;
    if (fabs(da) + fabs(dai) < 1e-12) break;
  }
  printf("V(a) = %.6f V, V(ai) = %.6f V, I = %.3f uA\n", x[a], x[ai], (source - x[a]) / R * 1e6);
  d.c->instance_free(d.inst);
  return 0;
}
