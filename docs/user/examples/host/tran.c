// A transient: 1 mA switched into rcwatch.va at t = 0. Trapezoidal rule; the step follows the truncation error of the
// charges, the events of the device and what it asks for. Closed form: V = 1 V (1 - exp(-t / 1 us)).
#include "device.h"

int main(void) {
  device d = load("./librcwatch.so", "vams_model_rcwatch");
  finish(&d);
  const vams_model* m = d.m;
  const uint32_t n = m->num_nodes, p = unknown(&d, "p");
  const double source = 1e-3, end = 3e-6, reltol = 1e-3, chgtol = 1e-15;
  double x[n], f[n], q[n], g[m->num_jac_entries], c[m->num_jac_entries];
  memset(x, 0, sizeof x), memset(g, 0, sizeof g), memset(c, 0, sizeof c);

  // The first point: nothing flows, the capacitor is empty.
  d.c->init_state(d.inst);
  d.c->update_state(d.inst, x, (vams_sim_state){.kind = VAMS_SIM_STATIC, .initial_step = 1, .analog_initial = 1, .iteration = 1});
  d.c->state_ctl(d.inst, VAMS_STATE_COMMIT);

  double t = 0, h = end / 10, q0 = 0, i0 = source, i1 = source, h1 = h;  // the last point: charge, its current; the one before
  double worst = 0;
  uint32_t accepted = 0, late = 0, coarse = 0;
  while (t < end) {
    const double v0 = x[p];
    const vams_sim_state point = {.t = t + h, .dt = h, .kind = VAMS_SIM_TRAN, .iteration = 1};
    double i = 0, dv = 1;
    for (int k = 0; k < 20 && fabs(dv) > 1e-12; ++k) {  // f + dq/dt = source, with dq/dt = 2 (q - q0) / h - i0
      d.c->eval(d.inst, x, point, 0, f, q, g, c);
      double slope = 0;
      for (uint32_t e = 0; e < m->num_jac_entries; ++e)
        if (m->jac_entries[e].row == p && m->jac_entries[e].col == p) slope = g[e] + 2 / h * c[e];
      i = 2 * (q[p] - q0) / h - i0;
      dv = (source - f[p] - i) / slope;
      x[p] += dv;
    }
    // Does an event lie inside the step? Then the device names the time of a point to solve first.
    const double retry = d.c->update_state(d.inst, x, point);
    // The truncation error, h^3 / 12 times the third derivative of the charge, from three points of its current.
    const double q3 = 2 * ((i - i0) / h - (i0 - i1) / h1) / (h + h1), error = h * h * h / 12 * fabs(q3);
    const double allowed = reltol * fmax(fabs(q[p]), fabs(q0)) + chgtol;
    if (!isnan(retry) || error > 2 * allowed) {
      d.c->state_ctl(d.inst, VAMS_STATE_REVERT);
      x[p] = v0;
      isnan(retry) ? ++coarse : ++late;
      h = isnan(retry) ? h / 2 : retry - t;
      continue;
    }
    uint32_t length;
    const char* text = d.c->display(d.inst, &length);  // what $strobe and its like printed there
    fwrite(text, 1, length, stdout);
    d.c->state_ctl(d.inst, VAMS_STATE_COMMIT);
    ++accepted;

    t += h, h1 = h, q0 = q[p], i1 = i0, i0 = i;
    worst = fmax(worst, fabs(x[p] - (1 - exp(-t / 1e-6))));
    h *= fmin(2, 0.9 * cbrt(allowed / (error + 1e-30)));
    h = fmin(h, d.c->bound_step(d.inst));
    h = fmin(h, d.c->next_breakpoint(d.inst, t) - t);
    h = fmin(h, end - t);
  }
  printf("%u points; steps taken back: %u for an event, %u for the error\n", accepted, late, coarse);
  printf("V(%.1f us) = %.6f V, largest error %.1e V\n", t * 1e6, x[p], worst);
  for (uint32_t k = 0; k < m->num_opvars; ++k) {
    double value[m->num_opvars];
    d.c->op_vars(d.inst, value);
    printf("%s = %.2f ns (%s)\n", m->opvars[k].name, value[k] * 1e9, m->opvars[k].desc);
  }
  d.c->instance_free(d.inst);
  return 0;
}
