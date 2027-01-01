// The circuit of host.c with the device of `vera --emit=core` compiled in: no library to load, no pointer in the card.
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "vams_core.h"

// What the object of diode.ll exports: vera_v15_<name>__<entry>.
#define ENTRY(entry) VAMS_CORE_SYMBOL(diode, entry)
extern const vams_core_layout ENTRY(layout);
vams_core_initialize ENTRY(initialize);
vams_core_set ENTRY(set);
vams_core_finish ENTRY(finish);
vams_core_prepare ENTRY(prepare);
vams_core_evaluate ENTRY(linearize_static);

int main(void) {
  const vams_core_layout* at = &ENTRY(layout);
  if (at->version != VAMS_CORE_VERSION) return 1;
  double card[at->prepared_words];
  ENTRY(initialize)(card);
  if (ENTRY(set)(card, "rs", 2, 10) != VAMS_CORE_OK || ENTRY(finish)(card) != VAMS_CORE_OK) return 1;
  ENTRY(prepare)(card);

  // One element: a column of length 1 for every input (the unknowns a, k, ai, then the fields) and every output.
  enum { A = 0, K = 1, AI = 2 };
  double in[at->unknown_count + at->field_count], out[at->linearize_count];
  const double* inputs[at->unknown_count + at->field_count];
  double* outputs[at->linearize_count];
  for (uint32_t k = 0; k < at->unknown_count + at->field_count; ++k) inputs[k] = &in[k];
  for (uint32_t k = 0; k < at->linearize_count; ++k) outputs[k] = &out[k];
  in[A] = in[AI] = 0.6, in[K] = 0;
  for (uint32_t k = 0; k < at->field_count; ++k) in[at->unknown_count + k] = at->field_defaults[k];  // mfactor = 1
  const vams_core_chunk one = {.inputs = inputs, .outputs = outputs, .card = card, .end = 1, .width = 1};

  for (int it = 1; it < 50; ++it) {
    if (ENTRY(linearize_static)(&one) & VAMS_CORE_FATAL) return 1;
    double f[3] = {0}, J[3][3] = {{0}};
    for (uint32_t k = 0; k < at->linearize_count; ++k) {
      const vams_core_output o = at->outputs[k];
      if (o.plane == VAMS_CORE_F) f[o.row] += out[k];
      if (o.plane == VAMS_CORE_G) J[o.row][o.column] += out[k];
    }
    f[A] += (in[A] - 1) / 1000;
    J[A][A] += 1e-3;
    const double det = J[A][A] * J[AI][AI] - J[A][AI] * J[AI][A];
    const double da = (-f[A] * J[AI][AI] + f[AI] * J[A][AI]) / det;
    const double dai = (-f[AI] * J[A][A] + f[A] * J[AI][A]) / det;
    in[A] += da, in[AI] += dai;
    if (fabs(da) + fabs(dai) < 1e-12) {
      printf("%d iterations: V(a) = %.6f V, V(ai) = %.6f V, I = %.3f uA\n", it, in[A], in[AI], (1 - in[A]) * 1e3);
      return 0;
    }
  }
  return 1;
}
