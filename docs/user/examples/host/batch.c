// 1000 junction diodes, each with its own card and its own bias: in one call, then one by one. The bits are the same.
#include "device.h"

enum { N = 1000 };

static double* column(uint64_t count) {  // zeros, so that the padding lanes hold finite numbers
  double* x = calloc(count, sizeof *x);
  if (!x) stop("batch", "out of memory");
  return x;
}
static void gather(double* one, const double* all, uint32_t count, uint64_t stride, uint64_t i) {
  for (uint32_t k = 0; k < count; ++k) one[k] = all[k * stride + i];
}

int main(void) {
  device d = load("./libcdiode.so", "vams_model_cdiode");
  const vams_model* m = d.m;
  const uint32_t nodes = m->num_nodes, params = m->num_params, cells = m->num_cache, entries = m->num_jac_entries;
  const double T = 300.15;
  // Element k of instance i is X[k * stride + i].
  const uint64_t s = vams_batch_stride(N, m->vector_width);
  double *V = column(nodes * s), *P = column(params * s), *cache = column(cells * s);
  double *f = column(nodes * s), *q = column(nodes * s), *g = column(entries * s), *c = column(entries * s);
  double v1[nodes], p1[params], cache1[cells], f1[nodes], q1[nodes], g1[entries], c1[entries];

  for (uint64_t i = 0; i < N; ++i) {
    set(&d, "is", 1e-14 * (1 + i * 1e-3));
    if (d.c->card_prepare(d.card, NULL, 0) != VAMS_CARD_OK) stop("card", "refused");
    for (uint32_t k = 0; k < params; ++k) p1[k] = P[k * s + i] = d.c->card_get(d.card, k);
    m->setup(p1, T, cache1);  // what follows from the card and the temperature alone
    for (uint32_t k = 0; k < cells; ++k) cache[k * s + i] = cache1[k];
    V[unknown(&d, "a") * s + i] = 0.5 + i * 2e-4;
    V[unknown(&d, "ai") * s + i] = 0.499 + i * 2e-4;
  }
  m->eval_nodes_batch(N, s, V, P, cache, T, 0, f, q, g, c, NULL, NULL, NULL);

  uint64_t differ = 0;
  memset(c1, 0, sizeof c1);
  for (uint64_t i = 0; i < N; ++i) {
    gather(v1, V, nodes, s, i), gather(p1, P, params, s, i), gather(cache1, cache, cells, s, i);
    m->eval_nodes(v1, p1, cache1, T, 0, f1, q1, g1, c1, NULL, NULL, NULL);
    for (uint32_t k = 0; k < nodes; ++k) differ += f1[k] != f[k * s + i] || q1[k] != q[k * s + i];
    for (uint32_t k = 0; k < entries; ++k) differ += g1[k] != g[k * s + i] || c1[k] != c[k * s + i];
  }
  printf("one instance per SIMD lane: %s\n", m->flags & VAMS_FLAG_BATCH_OK ? "yes" : "no");
  printf("%d instances: %llu numbers differ\n", N, (unsigned long long)differ);
  return differ != 0;
}
