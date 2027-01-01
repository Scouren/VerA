/* The banner of tests/vpi/analyses.va's run:
 *! analysis tran 0 1m 0.25m
 *! analysis tran 0 1m 0.25m
 *! print    none
 */
#include "check.h"

static int compiles, starts, initials, finals, late;
static double late_t;
static PLI_INT32 count(p_cb_data d) {
  if (d->reason == cbEndOfCompile) compiles++;
  if (d->reason == cbStartOfSimulation) starts++;
  if (d->reason == acbInitialStep) initials++;
  return 0;
}
static PLI_INT32 at_late(p_cb_data d) {
  (void)d;
  late++;
  late_t = vpi_get_analog_time();
  return 0;
}
static PLI_INT32 final_step(p_cb_data d) {
  static s_cb_data cb;
  static s_vpi_time t;
  (void)d;
  if (++finals == 1) {   /* set during the first analysis, for the second */
    t.type = vpiScaledRealTime;
    t.real = 0.6e-3;
    cb.reason = acbAbsTime;
    cb.cb_rtn = at_late;
    cb.time = &t;
    CHECK(vpi_register_cb(&cb) != NULL);
  }
  return 0;
}
static PLI_INT32 ended(p_cb_data d) {
  (void)d;
  CHECK(compiles == 1 && starts == 1 && initials == 2 && finals == 2);
  CHECK(late == 1 && late_t > 0.6e-3 - 1e-12 && late_t < 0.6e-3 + 1e-12);
  done("analyses");
  return 0;
}
static PLI_INT32 compiled(p_cb_data d) {
  s_cb_data cb;
  count(d);
  memset(&cb, 0, sizeof cb);
  cb.reason = acbInitialStep;
  cb.cb_rtn = count;
  CHECK(vpi_register_cb(&cb) != NULL);
  cb.reason = acbFinalStep;
  cb.cb_rtn = final_step;
  CHECK(vpi_register_cb(&cb) != NULL);
  return 0;
}
static void startup(void) {
  s_cb_data cb;
  memset(&cb, 0, sizeof cb);
  cb.reason = cbEndOfCompile;
  cb.cb_rtn = compiled;
  vpi_register_cb(&cb);
  cb.reason = cbStartOfSimulation;
  cb.cb_rtn = count;
  vpi_register_cb(&cb);
  cb.reason = cbEndOfSimulation;
  cb.cb_rtn = ended;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
