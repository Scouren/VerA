// Every Jacobian entry of cdiode.va beside a central difference of the residual, and when its value is known.
#include "device.h"

int main(void) {
  device d = load("./libcdiode.so", "vams_model_cdiode");
  finish(&d);
  const vams_model* m = d.m;
  const uint32_t n = m->num_nodes, entries = m->num_jac_entries;
  const vams_sim_state point = {.kind = VAMS_SIM_DC, .iteration = 1};
  const double x[3] = {0.65, 0, 0.62}, step = 1e-5;  // a, k, ai
  double f[n], q[n], g[entries], c[entries], no_g[entries], no_c[entries];
  double up_f[n], up_q[n], down_f[n], down_q[n], fixed_g[entries], fixed_c[entries];
  memset(c, 0, sizeof c);
  d.c->eval(d.inst, x, point, 0, f, q, g, c);
  d.c->const_jacobian(d.inst, fixed_g, fixed_c);

  printf("entry          G from eval  by difference  known by   C from eval  by difference\n");
  for (uint32_t e = 0; e < entries; ++e) {
    const vams_jacobian_entry at = m->jac_entries[e];
    double moved[3];
    memcpy(moved, x, sizeof moved);
    moved[at.col] = x[at.col] + step;
    d.c->eval(d.inst, moved, point, 0, up_f, up_q, no_g, no_c);
    moved[at.col] = x[at.col] - step;
    d.c->eval(d.inst, moved, point, 0, down_f, down_q, no_g, no_c);
    const uint32_t when = VAMS_JAC_RESIST_TIME(at.flags);
    printf("(%-2s, %-2s)  %14.6e %14.6e  %-8s", m->node_names[at.row], m->node_names[at.col], g[e],
           (up_f[at.row] - down_f[at.row]) / (2 * step), when == VAMS_TIME_BIAS ? "bias" : "card");
    if (at.flags & VAMS_JAC_REACT) printf(" %13.4e %14.4e", c[e], (up_q[at.row] - down_q[at.row]) / (2 * step));
    printf("\n");
    if (when != VAMS_TIME_BIAS && fixed_g[e] != g[e]) printf("  const_jacobian differs\n");
  }
  return 0;
}
