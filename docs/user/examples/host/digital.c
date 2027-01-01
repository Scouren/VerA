// Clocks count4.v: reset in the first cycle, then count.
#include <dlfcn.h>
#include <stdio.h>

#include "vams_model.h"

int main(void) {
  void* library = dlopen("./libcount4.so", RTLD_NOW);
  const vams_model* m = library ? dlsym(library, "vams_model_count4") : NULL;
  if (!m || !vams_contract_compatible(m)) return 1;
  const vams_digital* d = m->digital;
  void* inst = d->create(d);
  enum { CLK, RST, Q };  // the ports, in the order of the list
  const uint64_t bit[2] = {0, 1}, known = 0;
  for (uint64_t t = 0; t < 10; ++t) {  // clk rises at 1, 3, 5, ...
    d->set(inst, RST, &bit[t < 3], &known, t);
    d->set(inst, CLK, &bit[t % 2], &known, t);
    d->run_until(inst, t);
    uint64_t value, unknown;
    d->get(inst, Q, &value, &unknown);
    if (t % 2 == 1) continue;
    if (unknown) printf("t = %d: q = x\n", (int)t);
    else printf("t = %d: q = %d\n", (int)t, (int)value);
  }
  d->destroy(inst);
  return 0;
}
