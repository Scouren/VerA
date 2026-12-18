/* The banner of tests/vpi/banner.va's run:
 *! design   banner.va
 *! analysis tran 0 1m 0.25m
 *! expect   nothing (dropped)
 *! print    none
 */
#include "check.h"

static int points;
static PLI_INT32 on_point(p_cb_data d) {
  s_vpi_analog_value v;
  vpiHandle out = vpi_handle_by_name("ramp.out", NULL);
  (void)d;
  ++points;
  v.format = vpiRealVal;
  vpi_get_analog_value(out, &v);
  printf("t=%g V(out)=%g\n", vpi_get_analog_time(), v.real.real);
  CHECK(vpi_get_real(vpiEndTime, NULL) == 1e-3);
  if (points == 3) {
    CHECK(vpi_sim_control(vpiFinish, 0) == 1);   /* ends the run after this point */
    NO_ERROR();
  }
  return 0;
}
static PLI_INT32 on_end(p_cb_data d) {
  (void)d;
  CHECK(points == 3);
  CHECK(vpi_sim_control(12345) == 0);
  ERROR();
  done("banner");
  return 0;
}
static PLI_INT32 on_compiled(p_cb_data d) {
  s_cb_data cb = {0};
  (void)d;
  cb.reason = acbAcceptedPoint;
  cb.cb_rtn = on_point;
  CHECK(vpi_register_cb(&cb) != NULL);
  return 0;
}
static void startup(void) {
  s_cb_data cb = {0};
  cb.reason = cbEndOfCompile;
  cb.cb_rtn = on_compiled;
  vpi_register_cb(&cb);
  cb.reason = cbEndOfSimulation;
  cb.cb_rtn = on_end;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
