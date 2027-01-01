/* Hashes every net, variable and memory word of the design every STEP time units, in the region of the callback
 * reason REASON, and asks for value changes and (STATEMENTS) statements (tools/digital_fuzz.py --vpi). */
#include <stdlib.h>
#include "vpi_user.h"

static vpiHandle *objects;
static int count, room, step, reason;
static long samples, changes, statements;
static unsigned long hash = 1469598103934665603ul;

static void mix(const char *p) {
  for (; p && *p; ++p) hash = (hash ^ (unsigned char)*p) * 1099511628211ul;
}
static void add(vpiHandle h) {
  if (count == room) objects = realloc(objects, (room = room ? 2 * room : 1024) * sizeof *objects);
  objects[count++] = h;
}
static void walk(vpiHandle module) {
  static const int kinds[] = {vpiNet, vpiReg, vpiVariables, vpiMemory};
  vpiHandle it, h, w;
  for (int k = 0; k < 4; ++k)
    for (it = vpi_iterate(kinds[k], module); it && (h = vpi_scan(it));) {
      const int type = vpi_get(vpiType, h);
      if (type == vpiMemory || type == vpiRegArray) {
        vpiHandle words = vpi_iterate(vpiMemoryWord, h);
        while (words && (w = vpi_scan(words))) add(w);
      } else if (!vpi_get(vpiArray, h)) {
        add(h);
      }
    }
  for (it = vpi_iterate(vpiModule, module); it && (h = vpi_scan(it));) walk(h);
}
static void arm(void);
static PLI_INT32 sample(p_cb_data d) {
  s_vpi_value v;
  (void)d;
  for (int i = 0; i < count; ++i) {
    v.format = vpiHexStrVal;
    vpi_get_value(objects[i], &v);
    mix(v.value.str);
  }
  if (++samples < 5000) arm();   /* (a design may have no $finish) */
  return 0;
}
static void arm(void) {
  s_vpi_time t = {vpiSimTime, 0, 0, 0.0};
  s_cb_data cb = {0};
  if (reason == cbAtStartOfSimTime) vpi_get_time(NULL, &t);   /* the others count from now */
  t.low += step;
  cb.reason = reason, cb.cb_rtn = sample, cb.time = &t;
  vpi_register_cb(&cb);
}
static PLI_INT32 changed(p_cb_data d) {
  ++changes;
  mix(d->value->value.str);
  return 0;
}
static PLI_INT32 statement(p_cb_data d) {
  hash = (hash ^ (unsigned)vpi_get(vpiLineNo, d->obj)) * 1099511628211ul;
  ++statements;
  return 0;
}
static int asked(const char *name, int otherwise) { return getenv(name) ? atoi(getenv(name)) : otherwise; }
static PLI_INT32 begin(p_cb_data d) {
  vpiHandle it = vpi_iterate(vpiModule, NULL), h;
  s_vpi_time none = {vpiSuppressTime, 0, 0, 0.0};
  s_vpi_value v;
  s_cb_data cb = {0};
  (void)d;
  step = asked("STEP", 7), reason = asked("REASON", cbReadOnlySynch);
  while (it && (h = vpi_scan(it))) walk(h);
  v.format = vpiHexStrVal;
  cb.time = &none, cb.value = &v;
  cb.reason = cbValueChange, cb.cb_rtn = changed;
  for (int i = 0; i < count; i += 5) cb.obj = objects[i], vpi_register_cb(&cb);
  cb.reason = cbStmt, cb.cb_rtn = statement;
  if (asked("STATEMENTS", 0))
    for (it = vpi_iterate(vpiModule, NULL); it && (cb.obj = vpi_scan(it));) vpi_register_cb(&cb);
  arm();
  return 0;
}
static PLI_INT32 end(p_cb_data d) {
  (void)d;
  vpi_printf("%d objects, %ld samples, %ld changes, %ld statements: %lx\n", count, samples, changes, statements, hash);
  return 0;
}
static void start(void) {
  s_cb_data cb = {0};
  cb.reason = cbStartOfSimulation, cb.cb_rtn = begin;
  vpi_register_cb(&cb);
  cb.reason = cbEndOfSimulation, cb.cb_rtn = end;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {start, 0};
