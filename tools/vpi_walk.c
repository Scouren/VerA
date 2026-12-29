/* A VPI application that asks everything about everything: from the top modules it follows every relation of every
 * object (vpi_handle, vpi_iterate, vpi_handle_by_index), and asks each object for every property, its value in every
 * format, its delays and its time. Most questions make no sense for most objects: the answer is then an error of
 * vpi_chk_error, never a crash. tools/vpi_walk.py loads it into the sources of tests/ and reads its last line.
 *
 * The walk is made before the simulation, at time 1 of it and after it. An object met twice is not entered again. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vpi_user.h"

enum { kMostObjects = 6000, kTable = 1 << 15 };
static const int kRanges[][2] = {{1, 140}, {600, 760}}; /* the numbers of vpi_user.h: types and properties */

static uint64_t seen[kTable];
static vpiHandle work[kMostObjects];
static int objects, asked, errors;
static size_t characters;

static uint64_t hash(uint64_t h, const char *s) {
  while (s && *s) h = (h ^ (unsigned char)*s++) * 1099511628211u;
  return (h ^ 255) * 1099511628211u;
}
static const char *text(PLI_INT32 property, vpiHandle h) {
  const char *s = vpi_get_str(property, h);
  ++asked;
  errors += vpi_chk_error(NULL) != 0;
  if (s) characters += strlen(s);
  return s;
}
static PLI_INT32 number(PLI_INT32 property, vpiHandle h) {
  PLI_INT32 v = vpi_get(property, h);
  ++asked;
  errors += vpi_chk_error(NULL) != 0;
  return v;
}
static int is_new(vpiHandle h) {
  uint64_t key = hash(14695981039346656037u, text(vpiFullName, h));
  key = hash(key, text(vpiName, h));
  key = hash(key, text(vpiDecompile, h));
  key = (key ^ (uint64_t)number(vpiType, h)) * 1099511628211u;
  key = (key ^ (uint64_t)number(vpiLineNo, h)) * 1099511628211u;
  for (uint64_t at = key;; ++at) {
    uint64_t *slot = &seen[at % kTable];
    if (*slot == key) return 0;
    if (*slot == 0) return *slot = key, 1;
  }
}
/* Takes the handle: into the work list, or released. */
static void found(vpiHandle h) {
  ++asked;
  errors += vpi_chk_error(NULL) != 0;
  if (!h) return;
  if (objects < kMostObjects && is_new(h))
    work[objects++] = h;
  else
    vpi_free_object(h);
}
static void values(vpiHandle h) {
  for (PLI_INT32 format = 1; format <= 14; ++format) {
    s_vpi_value v;
    memset(&v, 0, sizeof v);
    v.format = format;
    vpi_get_value(h, &v);
    ++asked;
    if (vpi_chk_error(NULL)) {
      ++errors;
      continue;
    }
    if (format == vpiBinStrVal || format == vpiOctStrVal || format == vpiDecStrVal || format == vpiHexStrVal ||
        format == vpiStringVal)
      characters += v.value.str ? strlen(v.value.str) : 0;
    if (format == vpiVectorVal && v.value.vector)
      for (PLI_INT32 k = 0, size = vpi_get(vpiSize, h); k < (size + 31) / 32; ++k)
        characters += (size_t)(v.value.vector[k].aval & 1);
  }
  s_vpi_analog_value a;
  for (PLI_INT32 format = vpiRealVal; format <= vpiObjTypeVal; ++format) {
    memset(&a, 0, sizeof a);
    a.format = format;
    vpi_get_analog_value(h, &a);
    ++asked;
    errors += vpi_chk_error(NULL) != 0;
  }
}
static void delays(vpiHandle h) {
  static s_vpi_time times[12 * 9];
  static const PLI_INT32 counts[] = {1, 2, 3, 6, 12};
  static const PLI_INT32 types[] = {vpiScaledRealTime, vpiSimTime};
  for (int k = 0; k < 5; ++k)
    for (int t = 0; t < 2; ++t)
      for (int form = 0; form < 4; ++form) {
        s_vpi_delay d = {times, counts[k], types[t], form & 1, 0, form >> 1};
        memset(times, 0, sizeof times);
        vpi_get_delays(h, &d);
        ++asked;
        errors += vpi_chk_error(NULL) != 0;
      }
  s_vpi_time now = {vpiScaledRealTime, 0, 0, 0.0};
  vpi_get_time(h, &now);
  now.type = vpiSimTime;
  vpi_get_time(h, &now);
  errors += vpi_chk_error(NULL) != 0;
}
static void ask(vpiHandle h) {
  static const PLI_INT32 indices[] = {-2147483647 - 1, -1, 0, 1, 7, 2147483647};
  values(h);
  delays(h);
  for (size_t r = 0; r < sizeof kRanges / sizeof *kRanges; ++r)
    for (PLI_INT32 n = kRanges[r][0]; n <= kRanges[r][1]; ++n) {
      number(n, h);
      text(n, h);
      (void)vpi_get_real(n, h);
      errors += vpi_chk_error(NULL) != 0;
      found(vpi_handle(n, h));
      vpiHandle each = vpi_iterate(n, h);
      ++asked;
      errors += vpi_chk_error(NULL) != 0;
      if (each)
        for (vpiHandle one; (one = vpi_scan(each));) found(one);
    }
  for (size_t k = 0; k < sizeof indices / sizeof *indices; ++k) {
    PLI_INT32 two[2] = {0, indices[k]};
    found(vpi_handle_by_index(h, indices[k]));
    found(vpi_handle_by_multi_index(h, 2, two));
  }
  found(vpi_handle_by_name((PLI_BYTE8 *)"clk", h));
  (void)vpi_compare_objects(h, work[0]);
  vpi_chk_error(NULL);
}
static void walk(const char *when) {
  memset(seen, 0, sizeof seen);
  objects = asked = errors = 0;
  for (size_t r = 0; r < sizeof kRanges / sizeof *kRanges; ++r) /* from the design itself */
    for (PLI_INT32 n = kRanges[r][0]; n <= kRanges[r][1]; ++n) {
      number(n, NULL);
      text(n, NULL);
      found(vpi_handle(n, NULL));
      vpiHandle each = vpi_iterate(n, NULL);
      errors += vpi_chk_error(NULL) != 0;
      if (each)
        for (vpiHandle one; (one = vpi_scan(each));) found(one);
    }
  for (int k = 0; k < objects; ++k) ask(work[k]);
  for (int k = 0; k < objects; ++k) vpi_free_object(work[k]);
  fprintf(stderr, "vpi_walk: %s: %d objects%s, %d questions, %d errors\n", when, objects,
          objects == kMostObjects ? " (the most it follows)" : "", asked, errors);
}
static PLI_INT32 at_start(p_cb_data d) {
  (void)d;
  walk("before");
  return 0;
}
static PLI_INT32 at_one(p_cb_data d) {
  (void)d;
  walk("at 1");
  return 0;
}
static PLI_INT32 at_end(p_cb_data d) {
  (void)d;
  walk("after");
  return 0;
}
static void start(void) {
  static s_vpi_time one = {vpiSimTime, 0, 1, 0.0};
  s_cb_data d;
  memset(&d, 0, sizeof d);
  d.reason = cbStartOfSimulation;
  d.cb_rtn = at_start;
  vpi_register_cb(&d);
  d.reason = cbEndOfSimulation;
  d.cb_rtn = at_end;
  vpi_register_cb(&d);
  d.reason = cbReadOnlySynch;
  d.cb_rtn = at_one;
  d.time = &one;
  vpi_register_cb(&d);
  vpi_chk_error(NULL);
}
void (*vlog_startup_routines[])(void) = {start, 0};
