#include "check.h"

static int changes, resets, starts, ends;

static PLI_INT32 changed(p_cb_data d) {
  printf("t=%u r=%d\n", (unsigned)d->time->low, (int)d->value->value.integer);
  changes++;
  return 0;
}
static PLI_INT32 at3(p_cb_data d) {
  (void)d;
  if (resets++ == 0) {
    CHECK(vpi_control(vpiReset, 1, 0, 0) == 1);
    NO_ERROR();
  }
  return 0;
}
static PLI_INT32 started(p_cb_data d) {
  (void)d;
  starts++;
  return 0;
}
static PLI_INT32 ended(p_cb_data d) {
  s_vpi_time t = {vpiSimTime};
  (void)d;
  ends++;
  vpi_get_time(NULL, &t);
  CHECK(t.low == 10);
  CHECK(changes == 5);   /* 1, 2 before the reset; 1, 2, 3 after it */
  CHECK(resets == 1 && starts == 1 && ends == 1);
  done("reset");
  return 0;
}
static PLI_INT32 compiled(p_cb_data d) {
  static s_vpi_time t = {vpiSimTime}, vt = {vpiSimTime};
  static s_vpi_value v = {vpiIntVal};
  s_cb_data cb;
  (void)d;
  memset(&cb, 0, sizeof cb);
  cb.reason = cbValueChange;
  cb.cb_rtn = changed;
  cb.obj = vpi_handle_by_name("reset.r", NULL);
  cb.time = &vt;
  cb.value = &v;
  CHECK(vpi_register_cb(&cb) != NULL);
  memset(&cb, 0, sizeof cb);
  t.low = 3;
  cb.reason = cbAfterDelay;
  cb.cb_rtn = at3;
  cb.time = &t;
  CHECK(vpi_register_cb(&cb) != NULL);
  memset(&cb, 0, sizeof cb);
  cb.reason = cbStartOfSimulation;
  cb.cb_rtn = started;
  vpi_register_cb(&cb);
  cb.reason = cbEndOfSimulation;
  cb.cb_rtn = ended;
  vpi_register_cb(&cb);
  return 0;
}
static void startup(void) {
  s_cb_data cb;
  memset(&cb, 0, sizeof cb);
  cb.reason = cbEndOfCompile;
  cb.cb_rtn = compiled;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
