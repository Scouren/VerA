/* A host of the digital files of --emit=core (docs/core-mixed.md): four Verilog designs behind bridges in small circuits whose
 * voltages can be written down, and many instances on several threads, each beside itself alone. The bridges are straight ramps
 * behind a resistance, and a threshold with a band; the host owns the steps and the rounds, as a simulator does.
 *
 *     vera --emit=core --digital --name=adder -o adder.ll adder.v      (and toggle, pulse, count)
 *     cc turn_host.c adder.o toggle.o pulse.o count.o -lvamscore -lm -lpthread */
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vams_core.h"

#define DIGITAL(name)                                                                                        \
  extern const vams_core_digital VAMS_CORE_DIGITAL_SYMBOL(name, digital);                                    \
  vams_core_open VAMS_CORE_DIGITAL_SYMBOL(name, open);                                                       \
  vams_core_turns VAMS_CORE_DIGITAL_SYMBOL(name, turn);                                                      \
  vams_core_close VAMS_CORE_DIGITAL_SYMBOL(name, close);                                                     \
  static const Model name = {&VAMS_CORE_DIGITAL_SYMBOL(name, digital), VAMS_CORE_DIGITAL_SYMBOL(name, open), \
                             VAMS_CORE_DIGITAL_SYMBOL(name, turn), VAMS_CORE_DIGITAL_SYMBOL(name, close)}
typedef struct Model {
  const vams_core_digital* digital;
  vams_core_open* open;
  vams_core_turns* turn;
  vams_core_close* close;
} Model;
DIGITAL(adder);
DIGITAL(toggle);
DIGITAL(pulse);
DIGITAL(count);

enum { kPins = 16, kRounds = 100 };
static int failed;
static void check(const char* what, double is, double wanted, double tolerance) {
  const int good = fabs(is - wanted) <= tolerance;
  failed += !good;
  printf("  %-28s %.9g%s\n", what, is, good ? "" : "   WRONG");
  if (!good) printf("  %-28s %.9g\n", "  wanted", wanted);
}

typedef struct Circuit {
  const Model* model;
  void* instance;
  double vdd, rout, rise, fall, low, high; /* the band of the threshold */
  double in[kPins], out[kPins];
  double level[kPins], from[kPins], since[kPins]; /* of an output's ramp */
  double next;
} Circuit;
static double source(const Circuit* c, unsigned pin, double t) { /* the voltage of an output before its resistance */
  const double to = c->level[pin], from = c->from[pin], over = to > from ? c->rise : c->fall;
  const double share = over > 0 ? (t - c->since[pin]) / over : 1;
  return share >= 1 ? to : from + (to - from) * share;
}
static void hear(Circuit* c, unsigned pin, double v) {
  if (v >= c->high) c->in[pin] = 1;
  if (v <= c->low) c->in[pin] = 0;
}
static void say(const vams_core_turn* t) { /* its records */
  for (uint32_t at = 0, head[2]; at < t->text_bytes; at += 8 + head[1]) {
    memcpy(head, t->text + at, 8);
    printf("  %s%.*s", head[0] == VAMS_CORE_TURN_PRINTED ? "" : "told: ", (int)head[1], t->text + at + 8);
  }
}
/* The digital half at an accepted point: until nothing changes. The circuits here are so simple that a changed output moves no input. */
static void turns(Circuit* c, double t) {
  vams_core_turn now = {t, c->in, c->out, 0, 0, 0, NULL};
  for (int round = 0;; ++round) {
    c->model->turn(c->instance, &now);
    for (unsigned k = 0; k < c->model->digital->out_count; ++k) {
      const double to = c->out[k] == 1 ? c->vdd : 0;
      if (to == c->level[k]) continue;
      c->from[k] = t == 0 ? to : source(c, k, t), c->level[k] = to, c->since[k] = t;
    }
    if (now.flags & VAMS_CORE_TURN_FAILED) say(&now), ++failed;
    if (!(now.flags & VAMS_CORE_TURN_CHANGED)) break;
    if (round == kRounds) {
      printf("  the outputs do not settle\n"), ++failed;
      break;
    }
  }
  c->next = now.next;
}
static Circuit begin(const Model* m, double vdd, double rout, double rise, double fall, double band) {
  Circuit c;
  memset(&c, 0, sizeof c);
  c.model = m, c.instance = m->open("x1");
  c.vdd = vdd, c.rout = rout, c.rise = rise, c.fall = fall, c.low = (vdd - band) / 2, c.high = (vdd + band) / 2;
  return c;
}

/* a = b = 1, cin = 0 at the operating point: s = 2, into 10 kohm through 1 ohm. */
static void adders(void) {
  Circuit c = begin(&adder, 3.3, 1, 0, 0, 0);
  const char* names[] = {"a", "b", "cin", "s[1]", "s[0]"};
  printf("adder: %u pins in, %u out\n", adder.digital->in_count, adder.digital->out_count);
  for (unsigned k = 0; k < 5; ++k) {
    const char* is = k < 3 ? adder.digital->in_names[k] : adder.digital->out_names[k - 3];
    if (strcmp(is, names[k])) printf("  pin %u is %s, not %s\n", k, is, names[k]), ++failed;
  }
  hear(&c, 0, 3.3), hear(&c, 1, 3.3), hear(&c, 2, 0);
  turns(&c, 0);
  check("s1", source(&c, 0, 0) * 10e3 / (10e3 + c.rout), 3.3 * 10000 / 10001, 1e-9);
  check("s0", source(&c, 1, 0) * 10e3 / (10e3 + c.rout), 0, 1e-9);
  adder.close(c.instance);
}

/* A clock that dips into the band and not through it: the flip-flop turns at 6 ns and at 28 ns. */
static double pwl(double t) {
  static const double at[] = {0, 10e-9, 14e-9, 18e-9, 22e-9, 32e-9, 42e-9, 1}, v[] = {0, 5, 2.2, 5, 0, 5, 0, 0};
  int k = 0;
  while (t > at[k + 1]) ++k;
  return v[k] + (v[k + 1] - v[k]) * (t - at[k]) / (at[k + 1] - at[k]);
}
static void toggles(void) {
  static const double when[] = {5e-9, 6.5e-9, 10e-9, 16e-9, 24e-9, 28.5e-9, 30e-9, 44e-9}, high = 5 * 1000.0 / 1001;
  const double wanted[] = {0, high / 2, high, high, high, high / 2, 0, 0};
  Circuit c = begin(&toggle, 5, 1, 1e-9, 1e-9, 1);
  printf("toggle\n");
  hear(&c, 0, pwl(0)), turns(&c, 0);
  unsigned k = 0;
  const double step = 0.25e-12; /* so fine that the crossing needs no search */
  for (long n = 1; k < 8; ++n) {
    const double t = (double)n * step, was = c.in[0];
    while (k < 8 && when[k] <= t) {
      char name[32];
      snprintf(name, sizeof name, "q at %.1f ns", when[k] * 1e9);
      check(name, source(&c, 0, when[k]) * 1000 / 1001, wanted[k], 0.005), ++k;
    }
    hear(&c, 0, pwl(t));
    if (c.in[0] != was || c.next <= t) turns(&c, c.next <= t ? c.next : t);
  }
  toggle.close(c.instance);
}

/* #10 up, #50 down, ramps of 4 ns and 2 ns, through 1 kohm into 1 pF. */
static double charged(double v0, double v1, double over,
                      double s) { /* s after the ramp from v0 to v1 began, at rest before */
  const double tau = 1e-9, slope = (v1 - v0) / over, r = s < over ? s : over;
  const double v = v0 + slope * (r - tau * (1 - exp(-r / tau)));
  return s <= over ? v : v1 + (v - v1) * exp(-(s - over) / tau);
}
static void pulses(void) {
  static const double when[] = {5, 11, 12, 14, 16, 20, 40, 61, 62, 63, 65, 69};
  Circuit c = begin(&pulse, 5, 1e3, 4e-9, 2e-9, 0);
  printf("pulse\n");
  turns(&c, 0);
  double v = 0, t = 0;
  unsigned k = 0;
  while (k < 12) { /* C dv/dt = (source - v) / R, exact where the source is a straight line */
    double to = when[k] * 1e-9;
    const double over = c.level[0] > c.from[0] ? c.rise : c.fall, corner = c.since[0] + over;
    if (c.next < to) to = c.next;
    if (corner > t && corner < to) to = corner;
    const double tau = c.rout * 1e-12, h = to - t, s0 = source(&c, 0, t), s1 = source(&c, 0, to),
                 slope = h > 0 ? (s1 - s0) / h : 0;
    if (h > 0) v = s1 - slope * tau + (v - s0 + slope * tau) * exp(-h / tau);
    t = to;
    if (t == c.next) turns(&c, t);
    while (k < 12 && when[k] * 1e-9 <= t) {
      char name[32];
      snprintf(name, sizeof name, "y at %.0f ns", when[k]);
      const double s = t - 10e-9, down = t - 60e-9;
      const double wanted = s <= 0      ? 0
                            : down <= 0 ? charged(0, 5, 4e-9, s)
                                        : charged(charged(0, 5, 4e-9, 50e-9), 0, 2e-9, down);
      check(name, v, wanted, 1e-6), ++k;
    }
  }
  pulse.close(c.instance);
}

/* Instances of one design, each with inputs of its own: on eight threads at once what they are one after the other. */
enum { kInstances = 2000, kThreads = 8 };
static unsigned long long alone[kInstances], together[kInstances];
static unsigned long long life(unsigned k) {
  void* const x = count.open("top.many");
  double in[kPins] = {0}, out[kPins] = {0};
  unsigned long long h = 1469598103934665603ull;
  double next = 0;
  for (unsigned n = 0; n < 300;) { /* an input every 5 ns, and whatever the design asks for between */
    const double at = (double)n * 5e-9;
    vams_core_turn t = {next < at ? next : at, in, out, 0, 0, 0, NULL};
    if (t.time == at) {
      in[0] = n & 1;
      for (unsigned b = 0; b < 8; ++b) in[1 + b] = (n * 7 + k) >> b & 1;
      ++n;
    }
    do {
      count.turn(x, &t);
      if (t.flags & VAMS_CORE_TURN_FAILED) return 0;
      for (unsigned b = 0; b < count.digital->out_count; ++b) h = (h ^ (unsigned long long)out[b]) * 1099511628211ull;
      for (unsigned b = 0; b < t.text_bytes; ++b) h = (h ^ (unsigned char)t.text[b]) * 1099511628211ull;
    } while (t.flags & VAMS_CORE_TURN_CHANGED);
    next = t.next;
  }
  count.close(x);
  return h;
}
static void* some(void* first) {
  for (size_t k = (size_t)first; k < kInstances; k += kThreads) together[k] = life((unsigned)k);
  return NULL;
}
static void many(void) {
  pthread_t threads[kThreads];
  for (unsigned k = 0; k < kInstances; ++k) alone[k] = life(k);
  for (size_t k = 0; k < kThreads; ++k) pthread_create(&threads[k], NULL, some, (void*)k);
  for (size_t k = 0; k < kThreads; ++k) pthread_join(threads[k], NULL);
  int same = !memcmp(alone, together, sizeof alone);
  for (unsigned k = 0; k < kInstances; ++k) same = same && alone[k]; /* 0: one that failed */
  failed += !same;
  printf("%d instances on %d threads: %s\n", kInstances, kThreads, same ? "as one by one" : "NOT as one by one");
}

/* What the caller does wrong is said, and an instance that has failed stays so. */
static void faults(void) {
  double in[kPins] = {0}, out[kPins] = {0};
  void* const x = pulse.open("x1");
  vams_core_turn t = {0, in, out, 0, 0, 0, NULL};
  printf("faults\n");
  while (pulse.turn(x, &t), t.flags & VAMS_CORE_TURN_CHANGED) {
  }
  check("the first event, ns", t.next * 1e9, 10, 0);
  t.time = 11e-9, pulse.turn(x, &t);
  say(&t);
  t.time = 10e-9, pulse.turn(x, &t);
  printf("  flags %u, %u bytes\n", t.flags, t.text_bytes);
  failed += t.flags != VAMS_CORE_TURN_FAILED || t.text_bytes != 0;
  pulse.close(x);
}

int main(void) {
  adders(), toggles(), pulses(), many(), faults();
  printf("%s\n", failed ? "FAILED" : "all right");
  return failed != 0;
}
