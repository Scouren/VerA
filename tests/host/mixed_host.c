/* A small simulator for one mixed design of --emit=core (docs/core-mixed.md): a module without ports, its device and its digital file
 * linked with this as `dut`. Newton's method, one implicit Euler step from point to point, steps that end at levels, timers and the
 * digital half's `next`, and the rounds of one time as the page has them. It prints what the two halves print.
 *
 *     vera --emit=core --name=dut -o a.ll x.vams;  the same with --digital -o d.ll, with --messages -o m.ll
 *     cc mixed_host.c a.o d.o m.o -lvamscore -lm;  ./a.out STOP LONGEST_STEP */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vams_core.h"

#define DUT(entry) VAMS_CORE_DIGITAL_SYMBOL(dut, entry)
extern const vams_core_layout DUT(layout);
extern const vams_core_digital DUT(digital);
vams_core_initialize DUT(initialize);
vams_core_finish DUT(finish);
vams_core_prepare DUT(prepare);
vams_core_collapse DUT(collapse);
vams_core_evaluate DUT(linearize), DUT(accept);
__attribute__((weak)) vams_core_evaluate DUT(watch);
vams_core_open DUT(open);
vams_core_turns DUT(turn);
vams_core_close DUT(close);
extern const vams_core_messages DUT(messages);
vams_core_say DUT(say);

enum { kUnknowns = 64, kOutputs = 4096, kRounds = 100, kIterations = 60 };
#define L DUT(layout)
#define D DUT(digital)
static double *card, *field, *state, *next, out[kOutputs], digital[kOutputs], told[kOutputs], level[256];
static double x[kUnknowns], charge[kUnknowns],
    before[kUnknowns]; /* the unknowns; the charge of each row, and at the last point */
static const double* inputs[1024];

static void die(const char* why, double t) {
  printf("host: %s at %.9g\n", why, t);
  exit(1);
}
static unsigned place(const char* name) { /* a field, or field_count */
  unsigned k = 0;
  while (k < L.field_count && strcmp(L.field_names[k], name)) ++k;
  return k;
}
static void put(const char* name, double v) {
  const unsigned k = place(name);
  if (k < L.field_count) field[k] = v;
}
static uint32_t ask(vams_core_evaluate* entry, double* to) { /* one element, every column a number */
  double* columns[kOutputs];
  for (unsigned k = 0; k < kOutputs; ++k) columns[k] = to + k;
  unsigned n = 0;
  for (unsigned k = 0; k < L.unknown_count; ++k) inputs[n++] = &x[k];
  for (unsigned k = 0; k < L.field_count; ++k) inputs[n++] = &field[k];
  for (unsigned k = 0; k < L.state_count; ++k) inputs[n++] = &state[k];
  vams_core_chunk c = {inputs, columns, card, 0, 1, 1, NULL, NULL, NULL};
  return entry(&c);
}
/* f + (q - before) / h = 0, h = 0: where time stands still. Whether there is a solution. */
static int solve(double h) {
  const unsigned n = L.unknown_count;
  for (int iteration = 0; iteration < kIterations; ++iteration) {
    double a[kUnknowns][kUnknowns + 1] = {{0}}, most = 0;
    if (ask(DUT(linearize), out) & VAMS_CORE_FATAL) return 0;
    memset(charge, 0, sizeof charge);
    for (unsigned k = 0; k < L.linearize_count; ++k) {
      const vams_core_output o = L.outputs[k];
      if (o.plane == VAMS_CORE_F) a[o.row][n] -= out[k];
      if (o.plane == VAMS_CORE_G) a[o.row][o.column] += out[k];
      for (unsigned s = 0; s < L.q_stamp_count; ++s) {
        if ((o.plane != VAMS_CORE_Q && o.plane != VAMS_CORE_C) || L.q_stamps[s].site != o.row) continue;
        const double v = L.q_stamps[s].minus ? -out[k] : out[k];
        if (o.plane == VAMS_CORE_Q) charge[L.q_stamps[s].row] += v;
        if (o.plane == VAMS_CORE_C && h > 0) a[L.q_stamps[s].row][o.column] += v / h;
      }
    }
    for (unsigned r = 0; r < n && h > 0; ++r) a[r][n] -= (charge[r] - before[r]) / h;
    for (unsigned k = 0; k < n; ++k) { /* a net that nothing leads to, or that is declared `ground`: at 0 V */
      int used = 0;
      for (unsigned r = 0; r < n; ++r) used |= a[r][k] != 0 || a[k][r] != 0;
      if (!used) a[k][k] = 1, a[k][n] = -x[k];
    }
    for (unsigned k = 0; k < n; ++k) { /* Gauss, the largest pivot of the column */
      unsigned p = k;
      for (unsigned r = k; r < n; ++r)
        if (fabs(a[r][k]) > fabs(a[p][k])) p = r;
      if (a[p][k] == 0) return 0;
      for (unsigned c = 0; c <= n; ++c) {
        const double v = a[k][c];
        a[k][c] = a[p][c], a[p][c] = v;
      }
      for (unsigned r = 0; r < n; ++r) {
        const double by = r == k ? 0 : a[r][k] / a[k][k];
        for (unsigned c = k; by != 0 && c <= n; ++c) a[r][c] -= by * a[k][c];
      }
    }
    for (unsigned k = 0; k < n; ++k) {
      const double d = a[k][n] / a[k][k];
      x[k] += d;
      if (fabs(d) > most * 1.0 && fabs(d) > 1e-12 * fabs(x[k]) + 1e-15) most = fabs(d);
    }
    if (most == 0) return !(ask(DUT(linearize), out) & VAMS_CORE_FATAL);
  }
  return 0;
}
/* The levels that are reached, as a set. */
static uint64_t reached(void) {
  uint64_t set = 0;
  if (!L.watch_count) return 0;
  ask(DUT(watch), level);
  for (unsigned k = 0; k < L.watch_count; ++k)
    if (L.watches[k].kind == VAMS_CORE_LEVEL && level[k] >= 0) set |= 1ull << L.watches[k].site;
  return set;
}
static double soonest(double t, double longest) { /* where the next step ends at the latest */
  double to = t + longest;
  for (unsigned k = 0; k < L.watch_count; ++k) {
    if (L.watches[k].kind == VAMS_CORE_UNTIL && level[k] < to) to = level[k];
    if (L.watches[k].kind == VAMS_CORE_LONGEST && t + level[k] < to) to = t + level[k];
  }
  return to;
}
/* What the analog block prints at the accepted point: numbers alone, in the formats that C has too. */
static void say(void) {
  static double records[4096], *columns[1];
  unsigned n = 0;
  for (unsigned k = 0; k < L.unknown_count; ++k) inputs[n++] = &x[k];
  for (unsigned k = 0; k < L.field_count; ++k) inputs[n++] = &field[k];
  for (unsigned k = 0; k < L.state_count; ++k) inputs[n++] = &state[k];
  const vams_core_chunk c = {inputs, columns, card, 0, 1, 1, NULL, NULL, NULL};
  const uint64_t some = DUT(say)(&c, records, 4096);
  for (uint64_t at = 0; at < some;) {
    const vams_core_message* m = &DUT(messages).list[(unsigned)records[at + 1]];
    const double* v = records + at + 2;
    const uint8_t* kind = m->kinds;
    at += 2 + m->count;
    if (m->task == VAMS_CORE_FINISH_TEXT || m->task == VAMS_CORE_STOP_TEXT) continue;
    for (const char* f = m->format; *f; ++f) {
      char spec[40] = "%";
      const size_t width = strspn(f + 1, "-+ 0123456789.");
      if (*f != '%') {
        putchar(*f);
      } else if (f[1] == '%') {
        putchar(*f++);
      } else if (width < 30 && strchr("defg", f[1 + width])) {
        memcpy(spec + 1, f + 1, width);
        strcpy(spec + 1 + width, f[1 + width] == 'd' ? "lld" : (char[]){f[1 + width], 0});
        f[1 + width] == 'd' ? printf(spec, (long long)*v) : printf(spec, *v);
        ++v, ++kind, f += 1 + width;
      } else {
        die("a format that this host has not", field[0]);
      }
    }
    if (m->task != VAMS_CORE_WRITE) putchar('\n');
  }
}
static int over;
static double turn(void* half, double t) { /* at the accepted point `next`; the flags are in `over` */
  vams_core_turn now = {t, told, digital, 0, 0, 0, NULL};
  for (uint32_t k = 0; k < D.in_count; ++k) told[k] = next[D.in_states[k]];
  DUT(turn)(half, &now);
  for (uint32_t at = 0, head[2]; at < now.text_bytes; at += 8 + head[1]) {
    memcpy(head, now.text + at, sizeof head);
    fwrite(now.text + at + 8, 1, head[1], head[0] == VAMS_CORE_TURN_PRINTED ? stdout : stderr);
  }
  if (now.flags & VAMS_CORE_TURN_FAILED) die("the digital half has failed", t);
  for (uint32_t k = 0; k < D.out_count; ++k) field[D.out_fields[k]] = digital[k];
  over = (int)now.flags;
  return now.next;
}
/* All rounds of the time t, whose first solution stands in x; then it is the last point. */
static double rounds(void* half, double t, double stop) {
  const size_t bytes = L.state_count * sizeof *state;
  uint64_t landed = reached();
  for (int round = 0;; ++round) {
    if (landed) put("$landed", (double)landed);
    if (ask(DUT(accept), next) & VAMS_CORE_FATAL) die("$fatal", t);
    const double then = turn(half, t);
    if (!(over & VAMS_CORE_TURN_CHANGED)) {
      if (t >= stop || (over & (VAMS_CORE_TURN_FINISH | VAMS_CORE_TURN_STOP))) put("$final", 1), ask(DUT(accept), next);
      say();
      if (D.no_value != VAMS_CORE_NO_STATE && next[D.no_value] != 0) die("an x or z is used", t);
      memcpy(state, next, bytes), memcpy(before, charge, sizeof before);
      put("$landed", 0);
      reached(); /* (what the next step has to end at, from here) */
      return then;
    }
    if (round == kRounds) die("the digital values do not settle", t);
    for (uint32_t k = 0; k < D.carried_count && round == 0; ++k) state[D.carried[k]] = next[D.carried[k]];
    for (uint32_t k = 0; k < D.kept_count && (over & VAMS_CORE_TURN_KEEP); ++k) state[D.kept[k]] = next[D.kept[k]];
    memcpy(before, charge, sizeof before);
    if (!solve(t > 0 ? 1e-9 * (t + 1e-9) : 0)) die("no solution after a digital change", t);
    landed |= reached();
  }
}

int main(int argc, char** argv) {
  const double stop = argc > 1 ? atof(argv[1]) : 1, longest = argc > 2 ? atof(argv[2]) : stop / 50;
  if (L.version != VAMS_CORE_DIGITAL_VERSION || D.version != L.version || L.unknown_count > kUnknowns ||
      L.terminal_count)
    die("not a device for this host", 0);
  card = calloc(L.prepared_words + 1, sizeof *card), field = calloc(L.field_count + 1u, sizeof *field);
  state = calloc(L.state_count + 1, sizeof *state), next = calloc(L.state_count + 1, sizeof *next);
  memcpy(field, L.field_defaults, L.field_count * sizeof *field),
      memcpy(state, L.state_defaults, L.state_count * sizeof *state);
  uint8_t roots[kUnknowns];
  DUT(initialize)(card);
  if (DUT(finish)(card)) die("the card is refused", 0);
  DUT(prepare)(card);
  const uint64_t grounded = DUT(collapse)(card, roots);
  for (unsigned k = 0; k < L.unknown_count; ++k)
    if (roots[k] != k || grounded >> k & 1) die("this host joins no unknowns", 0);
  void* const half = DUT(open)(NULL);
  put("$static", 1), put("$analysis", 4), put("$abstime", 0);
  if (!solve(0)) die("no operating point", 0);
  double t = 0, then = rounds(half, 0, stop);
  put("$static", 0);
  while (t < stop && !(over & (VAMS_CORE_TURN_FINISH | VAMS_CORE_TURN_STOP))) {
    double to = soonest(t, longest), was[kUnknowns];
    if (then < to) to = then;
    if (stop < to) to = stop;
    memcpy(was, x, sizeof was);
    /* A level that is passed: the step ends where it is reached, which is between `low`, where it is not, and `high`. */
    for (double low = t, high = INFINITY;;) {
      put("$abstime", to);
      memcpy(x, was, sizeof was);
      if (!solve(to - t)) die("no solution", to);
      const int passed = reached() != 0;
      if (passed)
        high = to;
      else
        low = to;
      if (high == INFINITY) break;
      const double middle = low + (high - low) / 2;
      const int found = high - low <= 1e-15 * high || middle <= low || middle >= high;
      if (found && passed) break;
      to = found ? high : middle;
    }
    t = to;
    then = rounds(half, t, stop);
  }
  DUT(close)(half);
  return 0;
}
