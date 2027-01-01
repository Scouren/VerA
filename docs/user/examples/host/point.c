// The residual of diode.va at the point that host.c found. The library is linked in, shared or static.
#include <stdio.h>
#include <stdlib.h>

#include "vams_model.h"

extern const vams_model vams_model_diode;

int main(void) {
  const vams_model* m = &vams_model_diode;
  if (!vams_contract_compatible(m)) return 1;
  void *card = calloc(1, m->card_size), *inst = calloc(1, m->instance_size);
  m->contract->card_init(m, card);
  m->contract->card_prepare(card, NULL, 0);
  m->contract->instance_create(m, inst);
  m->contract->instance_init(inst, card, m->num_terminals, NULL, 0);

  const double x[3] = {0.632872, 0, 0.629200};  // a, k, ai
  double f[3], g[7];
  m->contract->eval(inst, x, (vams_sim_state){.kind = VAMS_SIM_DC}, VAMS_EVAL_RESIST_ONLY, f, NULL, g, NULL);
  printf("f = { %.4e, %.4e, %.4e }\n", f[0], f[1], f[2]);
  printf("d f[ai] / d x[ai] = %.4e S\n", g[6]);
  m->contract->instance_free(inst);
  return 0;
}
