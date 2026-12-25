#include "check.h"

enum { ROUNDS = 30000 };
static vpiHandle c, r, v, first;
static int rounds, level;

static vpiHandle put(vpiHandle h, int x, unsigned delay, int mode) {
  s_vpi_value value = {vpiIntVal};
  s_vpi_time t = {vpiSimTime, 0, 0, 0};
  value.value.integer = x;
  t.low = delay;
  return vpi_put_value(h, &value, &t, mode);
}
static int value(const char* name) {
  s_vpi_value x = {vpiIntVal};
  vpi_get_value(vpi_handle_by_name((PLI_BYTE8*)name, NULL), &x);
  return x.value.integer;
}
static void after(unsigned delay, PLI_INT32 (*f)(p_cb_data)) {
  static s_vpi_time t = {vpiSimTime, 0, 0, 0};
  s_cb_data d;
  memset(&d, 0, sizeof d);
  t.low = delay;
  d.reason = cbAfterDelay, d.cb_rtn = f, d.time = &t;
  vpi_free_object(vpi_register_cb(&d));
}
static PLI_INT32 finish(p_cb_data d) {
  (void)d;
  CHECK(value("t.edges") == ROUNDS / 2);
  CHECK(value("t.writes") == 1 + 2 + 3);   /* the initial value, the transport puts that stay, the pure ones */
  done("puts_many");
  vpi_control(vpiFinish, 0);
  return 0;
}
static PLI_INT32 last(p_cb_data d) {
  vpiHandle a, b, e;
  (void)d;
  /* The first event happened long ago; its place has had thousands of others since. */
  CHECK(vpi_get(vpiScheduled, first) == 0);
  CHECK(vpi_compare_objects(vpi_handle(vpiParent, first), c) == 1);
  a = put(r, 1, 50, vpiInertialDelay | vpiReturnEvent);
  CHECK(vpi_get(vpiScheduled, a) == 1);
  vpi_put_value(first, NULL, NULL, vpiCancelEvent);   /* must not cancel the one in its place */
  CHECK(vpi_get(vpiScheduled, a) == 1);
  /* Transport: a put cancels those that come later than it does; pure transport none. */
  put(v, 10, 10, vpiTransportDelay);
  b = put(v, 30, 30, vpiTransportDelay | vpiReturnEvent);
  e = put(v, 20, 20, vpiTransportDelay | vpiReturnEvent);
  CHECK(vpi_get(vpiScheduled, b) == 0 && vpi_get(vpiScheduled, e) == 1);
  put(v, 41, 60, vpiPureTransportDelay), put(v, 40, 40, vpiPureTransportDelay), put(v, 42, 70, vpiPureTransportDelay);
  /* Cancelled, and put again for the same time. */
  a = put(r, 0, 80, vpiPureTransportDelay | vpiReturnEvent);
  vpi_put_value(a, NULL, NULL, vpiCancelEvent);
  CHECK(vpi_get(vpiScheduled, a) == 0);
  after(100, finish);
  return 0;
}
static PLI_INT32 tick(p_cb_data d) {
  (void)d;
  level ^= 1;
  if (rounds == 0) {
    first = put(c, level, 1, vpiInertialDelay | vpiReturnEvent);
    CHECK(vpi_get(vpiScheduled, first) == 1);
  } else {
    put(c, level, 1, vpiInertialDelay);
  }
  if (++rounds < ROUNDS) after(5, tick);
  else after(5, last);
  return 0;
}
static PLI_INT32 start(p_cb_data d) {
  (void)d;
  c = vpi_handle_by_name((PLI_BYTE8*)"t.c", NULL), r = vpi_handle_by_name((PLI_BYTE8*)"t.r", NULL), v = vpi_handle_by_name((PLI_BYTE8*)"t.v", NULL);
  after(5, tick);
  return 0;
}
static void startup(void) {
  s_cb_data d;
  memset(&d, 0, sizeof d);
  d.reason = cbStartOfSimulation, d.cb_rtn = start;
  vpi_register_cb(&d);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
