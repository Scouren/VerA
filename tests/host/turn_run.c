/* Runs a Verilog design through its digital file (docs/core-mixed.md): `turn` at each time it asks for, from 0 on, with nothing at its
 * pins. So it prints what `vera --run` prints, and ends with a status other than 0 where that does.
 *
 *     vera --emit=core --digital --name=design -o design.ll design.v;  cc turn_run.c design.o -lvamscore -lm */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vams_core.h"

extern const vams_core_digital VAMS_CORE_DIGITAL_SYMBOL(design, digital);
vams_core_open VAMS_CORE_DIGITAL_SYMBOL(design, open);
vams_core_turns VAMS_CORE_DIGITAL_SYMBOL(design, turn);
vams_core_close VAMS_CORE_DIGITAL_SYMBOL(design, close);

int main(void) {
  enum { kOver = VAMS_CORE_TURN_FINISH | VAMS_CORE_TURN_STOP | VAMS_CORE_TURN_FAILED };
  void* const x = VAMS_CORE_DIGITAL_SYMBOL(design, open)(NULL);
  const vams_core_digital* const d = &VAMS_CORE_DIGITAL_SYMBOL(design, digital);
  double *const in = calloc(d->in_count + 1, sizeof *in), *const out = calloc(d->out_count + 1, sizeof *out);
  vams_core_turn t = {0, in, out, 0, 0, 0, NULL};
  if (d->version != VAMS_CORE_DIGITAL_VERSION || !x) return 2;
  for (uint32_t k = 0; k < d->in_count; ++k) in[k] = d->in_kinds[k] == VAMS_CORE_TURN_BIT ? 2 : 0; /* z */
  do {
    VAMS_CORE_DIGITAL_SYMBOL(design, turn)(x, &t);
    for (uint32_t at = 0, head[2]; at < t.text_bytes; at += 8 + head[1]) {
      memcpy(head, t.text + at, sizeof head);
      fwrite(t.text + at + 8, 1, head[1], head[0] == VAMS_CORE_TURN_PRINTED ? stdout : stderr);
    }
    t.time = t.next;
  } while (!(t.flags & kOver) && isfinite(t.next));
  VAMS_CORE_DIGITAL_SYMBOL(design, close)(x);
  return (t.flags & VAMS_CORE_TURN_FAILED) != 0;
}
