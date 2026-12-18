#include "check.h"

static int accepted, initial, final_, forced;
static vpiHandle out;

static double value_of(vpiHandle h) {
  s_vpi_analog_value v;
  v.format = vpiRealVal;
  vpi_get_analog_value(h, &v);
  return v.real.real;
}
static PLI_INT32 on_initial(p_cb_data d) {
  (void)d;
  ++initial;
  CHECK(vpi_get_analog_time() == 0.0 && vpi_get_analog_delta() == 0.0);
  CHECK(vpi_get_real(vpiEndTime, NULL) == 3e-3 && vpi_get_real(vpiStartTime, NULL) == 0.0);
  return 0;
}
static PLI_INT32 on_point(p_cb_data d) {
  double t = vpi_get_analog_time();
  ++accepted;
  CHECK(d->time && d->time->type == vpiAnalogTime && d->time->real == t);
  printf("t=%g V(out)=%g dt=%g\n", t, value_of(out), vpi_get_analog_delta());
  CHECK(vpi_get_analog_freq() == 0.0);
  return 0;
}
static PLI_INT32 on_abs(p_cb_data d) {
  s_vpi_time t = {vpiAnalogTime};
  (void)d;
  ++forced;
  vpi_get_time(NULL, &t);
  printf("forced at %g, V(out)=%g\n", t.real, value_of(out));
  return 0;
}
static PLI_INT32 on_final(p_cb_data d) {
  s_vpi_analog_value v;
  (void)d;
  ++final_;
  v.format = vpiExpStrVal;
  vpi_get_analog_value(out, &v);
  printf("final V(out) = %s\n", v.real.str);
  return 0;
}
static PLI_INT32 end_of_compile(p_cb_data d) {
  static s_vpi_time at = {vpiScaledRealTime, 0, 0, 2.5e-3};
  s_cb_data cb = {0};
  vpiHandle top, it;
  (void)d;
  it = vpi_iterate(vpiModule, NULL);
  top = vpi_scan(it);
  CHECK(top && strcmp(vpi_get_str(vpiName, top), "ramp") == 0);
  out = vpi_handle_by_name((PLI_BYTE8 *)"ramp.out", NULL);
  CHECK(out != NULL);
  CHECK(vpi_get_real(vpiEndTime, NULL) == (double)vpiUndefined);   /* 12.18: no analysis runs at cbEndOfCompile */
  ERROR();
  cb.reason = acbInitialStep;
  cb.cb_rtn = on_initial;
  CHECK(vpi_register_cb(&cb) != NULL);
  cb.reason = acbAcceptedPoint;
  cb.cb_rtn = on_point;
  CHECK(vpi_register_cb(&cb) != NULL);
  cb.reason = acbFinalStep;
  cb.cb_rtn = on_final;
  CHECK(vpi_register_cb(&cb) != NULL);
  cb.reason = acbAbsTime;
  cb.cb_rtn = on_abs;
  cb.time = &at;
  CHECK(vpi_register_cb(&cb) != NULL);
  return 0;
}
static PLI_INT32 end(p_cb_data d) {
  (void)d;
  CHECK(initial == 1 && final_ == 1 && forced == 1 && accepted == 4);
  done("analog");
  return 0;
}
static void startup(void) {
  s_cb_data cb = {0};
  cb.reason = cbEndOfCompile;
  cb.cb_rtn = end_of_compile;
  CHECK(vpi_register_cb(&cb) != NULL);
  cb.reason = cbEndOfSimulation;
  cb.cb_rtn = end;
  CHECK(vpi_register_cb(&cb) != NULL);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
