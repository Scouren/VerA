// The small-signal analyses of nres.va alone between p and ground: its stimulus drives it, its noise stands at p.
#include <complex.h>

#include "device.h"

int main(void) {
  device d = load("./libnres.so", "vams_model_nres");
  finish(&d);
  const vams_model* m = d.m;
  const uint32_t n = m->num_nodes, entries = m->num_jac_entries, p = unknown(&d, "p");
  const double x[2] = {0, 0}, pi = 3.14159265358979323846;  // the operating point
  double f[n], q[n], g[entries], c[entries], source[2 * m->num_ac], density[m->num_noise];
  memset(g, 0, sizeof g), memset(c, 0, sizeof c);

  for (uint32_t k = 0; k < m->num_noise; ++k)
    printf("noise \"%s\" from %s to %s\n", m->noise[k].name, m->node_names[m->noise[k].pos],
           m->node_names[m->noise[k].neg]);
  printf("    f (Hz)   |V(p)| (V)  closed form   noise (V^2/Hz)  closed form\n");
  const double corner = 1 / (2 * pi * 1e3 * 1e-9), frequency[3] = {1e3, corner, 1e6};
  for (int i = 0; i < 3; ++i) {
    // G and C are the partials at the operating point; the device's own sources come from two more calls.
    d.c->eval(d.inst, x, (vams_sim_state){.kind = VAMS_SIM_AC, .iteration = 1}, 0, f, q, g, c);
    double complex Y = 0, in = 0;
    for (uint32_t e = 0; e < entries; ++e)
      if (m->jac_entries[e].row == p && m->jac_entries[e].col == p) Y += g[e] + 2 * pi * frequency[i] * I * c[e];
    d.c->ac_stim(d.inst, source);
    for (uint32_t k = 0; k < m->num_ac; ++k) in += source[2 * k] * cexp(I * source[2 * k + 1]);
    const double complex V = -in / Y;  // the stimulus is a current out of p, as every contribution is

    d.c->eval(d.inst, x, (vams_sim_state){.kind = VAMS_SIM_NOISE, .iteration = 1}, 0, f, q, g, c);
    d.c->noise_psd(d.inst, frequency[i], density);
    double noise = 0;
    for (uint32_t k = 0; k < m->num_noise; ++k) noise += density[k] / (cabs(Y) * cabs(Y));

    const double rolloff = 1 + (frequency[i] / corner) * (frequency[i] / corner);
    printf("%10.0f %12.6f %12.6f %16.5e %12.5e\n", frequency[i], cabs(V), 1 / sqrt(rolloff), noise,
           4 * 1.380649e-23 * 300.15 * 1e3 / rolloff);
  }
  return 0;
}
