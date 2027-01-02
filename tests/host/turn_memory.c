/* The digital half without memory (docs/core-mixed.md): one allocation after another fails, alone or with all that come after it, in `open`
 * and in every `turn`. `open` answers null then and `turn` FAILED, now and from then on, with a text; and `close` has given back every piece.
 *
 *     vera --emit=core --digital --name=memory -o memory.ll memory.v       (ports: clk, then inputs; some tasks, forks and text)
 *     cc turn_memory.c memory.o -lvamscore -lm -Wl,--wrap=malloc,--wrap=realloc,--wrap=free,--wrap=posix_memalign,--wrap=aligned_alloc
 *     ./a.out 1           (each of them; 100: the first thousand, then every hundredth) */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vams_core.h"

extern const vams_core_digital VAMS_CORE_DIGITAL_SYMBOL(memory, digital);
vams_core_open VAMS_CORE_DIGITAL_SYMBOL(memory, open);
vams_core_turns VAMS_CORE_DIGITAL_SYMBOL(memory, turn);
vams_core_close VAMS_CORE_DIGITAL_SYMBOL(memory, close);

/* ---- malloc, with a count of the pieces that are out ---- */
void* __real_malloc(size_t n);
void* __real_realloc(void* p, size_t n);
void __real_free(void* p);
int __real_posix_memalign(void** p, size_t align, size_t n);
void* __real_aligned_alloc(size_t align, size_t n);
static long asked, failing = -1, out; /* the allocation that fails: counted from 0; -1: none */
static int andAfter;
static int fails(void) {
  const long k = asked++;
  return failing >= 0 && (k == failing || (andAfter && k > failing));
}
static void* given(void* p) {
  out += p != NULL;
  return p;
}
void* __wrap_malloc(size_t n) {
  return fails() ? NULL : given(__real_malloc(n));
}
void* __wrap_realloc(void* p, size_t n) {
  if (!p) return __wrap_malloc(n);
  return fails() ? NULL : __real_realloc(p, n);
}
void* __wrap_aligned_alloc(size_t align, size_t n) {
  return fails() ? NULL : given(__real_aligned_alloc(align, n));
}
int __wrap_posix_memalign(void** p, size_t align, size_t n) {
  const int bad = fails() ? 12 : __real_posix_memalign(p, align, n);
  out += !bad;
  return bad;
}
void __wrap_free(void* p) {
  out -= p != NULL;
  __real_free(p);
}

/* ---- one life of an instance: how it ended ---- */
typedef enum End { kNull, kFailed, kWhole, kWrong } End;
static End live(void) {
  const vams_core_digital* const d = &VAMS_CORE_DIGITAL_SYMBOL(memory, digital);
  void* const x = VAMS_CORE_DIGITAL_SYMBOL(memory, open)("top");
  if (!x) return kNull;
  double in[32] = {0}, to[32];
  vams_core_turn t = {0, in, to, 0, 0, 0, NULL};
  End end = kWhole;
  int told = 0;
  if (d->in_count > 32 || d->out_count > 32) return kWrong;
  for (int edge = 1; edge <= 12 && end == kWhole;) {
    VAMS_CORE_DIGITAL_SYMBOL(memory, turn)(x, &t);
    for (uint32_t at = 0, head[2]; at < t.text_bytes; at += 8 + head[1]) {
      memcpy(head, t.text + at, sizeof head);
      if (head[0] > VAMS_CORE_TURN_TOLD || head[1] > t.text_bytes - at - 8) return kWrong;
      told = head[0] == VAMS_CORE_TURN_TOLD && head[1] > 16 && !memcmp(t.text + at + 8, "error: there is ", 16);
    }
    if (t.flags & VAMS_CORE_TURN_FAILED) end = told && isinf(t.next) ? kFailed : kWrong;
    if (t.flags & VAMS_CORE_TURN_CHANGED) continue;
    if (t.time >= edge * 5e-9)
      in[0] = ++edge % 2 == 0; /* clk, at this time */
    else
      t.time = fmin(t.next, edge * 5e-9);
  }
  if (end == kFailed) { /* from then on */
    VAMS_CORE_DIGITAL_SYMBOL(memory, turn)(x, &t);
    if (t.flags != VAMS_CORE_TURN_FAILED || !isinf(t.next)) end = kWrong;
  }
  VAMS_CORE_DIGITAL_SYMBOL(memory, close)(x);
  return end;
}

int main(int argc, char** argv) {
  const long step = argc > 1 ? atol(argv[1]) : 1;
  long ends[4] = {0}, left = 0;
  live(); /* what is made once and stays */
  asked = 0;
  if (live() != kWhole) return 1;
  const long all = asked;
  for (andAfter = 0; andAfter < 2; ++andAfter)
    for (long k = 0; k < all; k += k < 1000 ? 1 : step) {
      const long before = out;
      asked = 0, failing = k;
      ++ends[live()];
      failing = -1, left += out != before;
    }
  printf("open answered null, turn FAILED: %s; whole %ld, wrong %ld, something left %ld\n",
         ends[kNull] && ends[kFailed] ? "both" : "NOT BOTH", ends[kWhole], ends[kWrong], left);
  fprintf(stderr, "%ld allocations; null %ld, failed %ld\n", all, ends[kNull], ends[kFailed]);
  return 0;
}
