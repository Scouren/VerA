// Opens a model of a library that `vera --emit=shared` made, and sets up one instance of it.
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vams_model.h"

typedef struct device {
  const vams_model* m;     // the descriptor: tables
  const vams_contract* c;  // the functions
  void* card;              // what a .model line sets
  void* inst;              // one device on that card
} device;

static inline void stop(const char* what, const char* why) {
  fprintf(stderr, "%s: %.*s\n", what, (int)strcspn(why, "\n"), why);  // the first line
  exit(1);
}

// The library, its descriptor, and a card with every parameter at its default.
static inline device load(const char* path, const char* symbol) {
  void* library = dlopen(path, RTLD_NOW);
  if (!library) stop(path, dlerror());
  device d = {.m = dlsym(library, symbol)};
  if (!d.m) stop(path, dlerror());
  if (!vams_contract_compatible(d.m)) stop(path, "made by another release of vera");
  d.c = d.m->contract;
  d.card = calloc(1, d.m->card_size);
  d.inst = calloc(1, d.m->instance_size);
  if (!d.card || !d.inst) stop(path, "out of memory");
  d.c->card_init(d.m, d.card);
  d.c->instance_create(d.m, d.inst);
  return d;
}

static inline void set(const device* d, const char* name, double value) {
  for (uint32_t i = 0; i < d->m->num_params; ++i)
    if (strcmp(d->m->param_names[i], name) == 0) {
      d->c->card_set(d->card, i, value);
      return;
    }
  stop(name, "no such parameter");
}

// The defaults that depend on other parameters, the ranges, then the instance.
static inline void finish(const device* d) {
  char report[1024];
  if (d->c->card_prepare(d->card, report, sizeof report) != VAMS_CARD_OK) stop("card refused", report);
  if (d->c->instance_init(d->inst, d->card, d->m->num_terminals, report, sizeof report) != VAMS_CARD_OK)
    stop("instance refused", report);
}

static inline uint32_t unknown(const device* d, const char* name) {
  for (uint32_t i = 0; i < d->m->num_nodes; ++i)
    if (strcmp(d->m->node_names[i], name) == 0) return i;
  stop(name, "no such unknown");
  return 0;
}
