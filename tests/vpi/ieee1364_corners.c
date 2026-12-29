#include "check.h"

static vpiHandle by(const char *name) { return vpi_handle_by_name((PLI_BYTE8 *)name, NULL); }
static vpiHandle first(PLI_INT32 type, vpiHandle of) {
  vpiHandle it = vpi_iterate(type, of), h = it ? vpi_scan(it) : NULL;
  if (h) vpi_free_object(it);
  return h;
}
static int bits(vpiHandle h) {
  s_vpi_value v;
  v.format = vpiIntVal;
  vpi_get_value(h, &v);
  return v.value.integer;
}
static vpiHandle put(vpiHandle h, int value, PLI_UINT32 high, PLI_UINT32 low, PLI_INT32 flags) {
  s_vpi_value v;
  s_vpi_time t;
  v.format = vpiIntVal;
  v.value.integer = value;
  t.type = vpiSimTime;
  t.high = high;
  t.low = low;
  return vpi_put_value(h, &v, &t, flags);
}

static PLI_INT32 never(p_cb_data d) {
  (void)d;
  printf("FAIL: a callback of the end of time ran\n");
  return 0;
}
static PLI_INT32 at_20(p_cb_data d) {
  (void)d;
  /* 27.32: an inertial put removes what is scheduled on the same object; another bit of the vector is another
     object, the whole vector holds them all. */
  CHECK(bits(by("top.v")) == 3);
  CHECK(bits(by("top.w")) == 0x3f0);
  return 0;
}

/* A port of ten bits: the relations of a bit do not depend on which one it is. */
static void port_bits(void) {
  vpiHandle port = by("top.u.a"), it = vpi_iterate(vpiBit, port), bit;
  int n = 0;
  CHECK(vpi_get(vpiType, port) == vpiPort);
  while ((bit = vpi_scan(it))) {
    s_vpi_value v;
    CHECK(vpi_get(vpiType, bit) == vpiPortBit);
    CHECK(vpi_handle(vpiParent, bit) == port);
    CHECK(vpi_handle(vpiModule, bit) == by("top.u"));
    CHECK(vpi_get(vpiDirection, bit) == vpiInput);
    CHECK(vpi_handle(vpiHighConn, bit) != NULL && vpi_get(vpiType, vpi_handle(vpiHighConn, bit)) == vpiRegBit);
    v.format = vpiScalarVal;
    vpi_get_value(bit, &v);
    NO_ERROR();
    vpi_handle(vpiStmt, bit);
    ERROR();
    ++n;
  }
  CHECK(n == 10);
  CHECK(vpi_handle(vpiHighConn, port) == vpi_handle(vpiHighConn, port));   /* one handle per object */
}

/* m[k]: what it is called with is an expression, not a declared object. */
static void word_by_variable(void) {
  vpiHandle stmt = first(vpiStmt, vpi_handle(vpiStmt, first(vpiProcess, by("top")))), word = vpi_handle(vpiLhs, stmt), call = vpi_handle(vpiRhs, stmt);
  CHECK(vpi_get(vpiType, word) == vpiMemoryWord);
  CHECK(vpi_handle(vpiParent, word) == by("top.m"));
  CHECK(vpi_iterate(vpiDriver, word) == NULL);
  ERROR();
  CHECK(vpi_iterate(vpiBit, word) == NULL);
  ERROR();
  CHECK(vpi_get(vpiLineNo, word) == 27);
  CHECK(vpi_get(vpiType, call) == vpiSysFuncCall);
  CHECK(vpi_get(vpiLineNo, call) == 27);
  CHECK(vpi_get_str(vpiFile, call) != NULL);
  CHECK(vpi_get(vpiLineNo, by("top.count[0]")) == 22);
  CHECK(vpi_get(vpiLineNo, by("top.count[1]")) == 22);
}

/* 27.16: a scaled time is in the time unit of the module the object is in. */
static void times(void) {
  static const PLI_INT32 kinds[] = {vpiPrimitive, vpiContAssign, vpiProcess};
  s_vpi_time t;
  unsigned i;
  t.type = vpiScaledRealTime;
  vpi_get_time(by("top.c"), &t);
  CHECK(t.real == 1.0);
  for (i = 0; i < 3; ++i) {
    vpiHandle h = first(kinds[i], by("top.c"));
    vpi_get_time(h, &t);
    CHECK(t.real == 1.0);
  }
  vpi_get_time(first(vpiStmt, by("top.c.blk")), &t);
  CHECK(t.real == 1.0);
  vpi_get_time(vpi_handle(vpiRhs, first(vpiContAssign, by("top.c"))), &t);
  CHECK(t.real == 1.0);
  vpi_get_time(by("top.v"), &t);
  CHECK(t.real == 100.0);
}

static void no_handle(void) {
  s_cb_data d;
  s_vpi_value v;
  long none[32];
  memset(none, 0x5a, sizeof none);
  memset(&d, 0, sizeof d);
  d.reason = cbValueChange;
  d.cb_rtn = never;
  d.obj = (vpiHandle)none;
  v.format = vpiIntVal;
  d.value = &v;
  CHECK(vpi_register_cb(&d) == NULL);
  ERROR();
  d.obj = (vpiHandle)8;
  d.reason = cbStmt;
  CHECK(vpi_register_cb(&d) == NULL);
  ERROR();
}

static PLI_INT32 check_calltf(PLI_BYTE8 *data) {
  s_vpi_time t;
  s_cb_data d;
  (void)data;
  /* time 100 */
  port_bits();
  word_by_variable();
  times();
  no_handle();
  put(by("top.v[0]"), 1, 0, 5, vpiInertialDelay);
  put(by("top.v[1]"), 1, 0, 5, vpiInertialDelay);
  put(by("top.w[0]"), 1, 0, 9, vpiInertialDelay);
  put(by("top.w[1]"), 1, 0, 3, vpiTransportDelay);
  put(by("top.w"), 0x3f0, 0, 4, vpiInertialDelay);
  put(by("top.v[2]"), 1, 0xffffffffu, 0xffffffffu, vpiInertialDelay);   /* later than any time */
  NO_ERROR();
  memset(&d, 0, sizeof d);
  d.time = &t;
  t.type = vpiSimTime;
  t.high = t.low = 0xffffffffu;
  d.reason = cbAfterDelay;
  d.cb_rtn = never;
  CHECK(vpi_register_cb(&d) != NULL);
  t.high = 0;
  t.low = 20;
  d.cb_rtn = at_20;
  CHECK(vpi_register_cb(&d) != NULL);
  return 0;
}
/* 27.33.1: a value change callback on an event statement, with no other value watched. */
static int triggered;
static PLI_INT32 on_trigger(p_cb_data d) {
  CHECK(vpi_get(vpiType, d->obj) == vpiEventStmt);
  ++triggered;
  return 0;
}
static PLI_INT32 start(p_cb_data x) {
  vpiHandle it = vpi_iterate(vpiStmt, vpi_handle(vpiStmt, first(vpiProcess, by("top")))), s, e = NULL;
  s_cb_data d;
  (void)x;
  while ((s = vpi_scan(it)))
    if (vpi_get(vpiType, s) == vpiDelayControl && vpi_get(vpiType, vpi_handle(vpiStmt, s)) == vpiEventStmt) e = vpi_handle(vpiStmt, s);
  memset(&d, 0, sizeof d);
  d.reason = cbValueChange;
  d.cb_rtn = on_trigger;
  d.obj = e;
  CHECK(e && vpi_register_cb(&d) != NULL);
  return 0;
}
static PLI_INT32 end(p_cb_data d) {
  (void)d;
  CHECK(triggered == 1);
  done("corners");
  return 0;
}
static void startup(void) {
  s_vpi_systf_data f;
  s_cb_data d;
  memset(&f, 0, sizeof f);
  memset(&d, 0, sizeof d);
  f.type = vpiSysTask;
  f.tfname = (PLI_BYTE8 *)"$check";
  f.calltf = check_calltf;
  vpi_register_systf(&f);
  d.reason = cbEndOfSimulation;
  d.cb_rtn = end;
  vpi_register_cb(&d);
  d.reason = cbStartOfSimulation;
  d.cb_rtn = start;
  vpi_register_cb(&d);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
