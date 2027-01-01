// The spectra of twonoise.va at 100 Hz: what flows out of each node, and how the two hang together.
#include "device.h"

int main(void) {
  device d = load("./libtwonoise.so", "vams_model_twonoise");
  finish(&d);
  const vams_model* m = d.m;
  const double x[2] = {0, 0};
  const vams_sim_state point = {.kind = VAMS_SIM_NOISE, .iteration = 1};
  double f[2], g[m->num_jac_entries], density[m->num_noise];
  d.c->eval(d.inst, x, point, VAMS_EVAL_RESIST_ONLY, f, NULL, g, NULL);
  d.c->noise_psd(d.inst, 100, density);
  for (uint32_t k = 0; k < m->num_noise; ++k)
    printf("call %u \"%s\" at %s: %.3g A^2/Hz\n", m->noise[k].site, m->noise[k].name, m->node_names[m->noise[k].pos],
           density[k]);

  // The signed amplitude of every generator: what the sums change by when its call gives 1 instead of nothing.
  double quiet[m->num_noise_keys], loud[m->num_noise_keys], args[2 * m->num_noise_cells];
  memset(quiet, 0, sizeof quiet);
  d.c->noise_probe(d.inst, x, point, -1, quiet, args);
  for (uint32_t k = 0; k < m->num_noise_gens; ++k) {
    const vams_noise_gen* gen = &m->noise_gens[k];
    memset(loud, 0, sizeof loud);
    d.c->noise_probe(d.inst, x, point, (int32_t)gen->source, loud, args);
    printf("call %u into (%s, %s): %+g\n", gen->source, gen->row, gen->col, loud[gen->key] - quiet[gen->key]);
  }
  d.c->instance_free(d.inst);
  return 0;
}
