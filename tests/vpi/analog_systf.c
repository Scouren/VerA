/* The applications of tests/vpi/analog_systf.va:
 *! analysis tran 0 3m 0.5m
 *! print none
 */
#include <math.h>
#include "check.h"

static PLI_INT32 of0 = 0, of1 = 1, wrt1 = 1, wrt2 = 2;
static s_vpi_stf_partials sq_parts, cube_parts;
static int sq_calls, compiles, holds;
static double held, period, captured[8];
static vpiHandle hold_x, hold_period;

static double real_of(vpiHandle h) {
  s_vpi_value v;
  v.format = vpiRealVal;
  vpi_get_value(h, &v);
  return v.value.real;
}
static void put_real(vpiHandle h, double x) {
  s_vpi_value v;
  v.format = vpiRealVal;
  v.value.real = x;
  vpi_put_value(h, &v, NULL, vpiNoDelay);
}

static p_vpi_stf_partials sq_derivtf(p_cb_data d) {
  (void)d;
  CHECK(sq_calls == 0);   /* while the design is built */
  sq_parts.count = 1;
  sq_parts.derivative_of = &of0;
  sq_parts.derivative_wrt = &wrt1;
  return &sq_parts;
}
static PLI_INT32 sq_calltf(p_cb_data d) {
  vpiHandle call = vpi_handle(vpiSysTfCall, NULL), x = vpi_handle_by_index(call, 1), k = vpi_handle_by_index(call, 2);
  vpiHandle dx = vpi_handle_multi(vpiDerivative, call, x);
  double xv = real_of(x), kv = real_of(k);
  (void)d;
  if (sq_calls++ == 0) {
    CHECK(vpi_get(vpiType, call) == vpiSysFuncCall && strcmp(vpi_get_str(vpiName, call), "$sq") == 0);
    CHECK(vpi_handle_by_index(call, 0) == call);   /* 12.32.2: argument 0 is the returned value */
    CHECK(dx != NULL);
    CHECK(vpi_handle_multi(vpiDerivative, call, k) == NULL);   /* not declared */
    ERROR();
    CHECK(vpi_handle_multi(vpiDerivative, call, call) == NULL);   /* with respect to the call */
    ERROR();
    CHECK(vpi_get(vpiType, x) == vpiAccessFunc && vpi_get(vpiType, k) == vpiConstant);
  }
  put_real(call, kv * xv * xv);
  put_real(dx, 2 * kv * xv);
  return 0;
}

static p_vpi_stf_partials cube_derivtf(p_cb_data d) {
  (void)d;
  cube_parts.count = 1;
  cube_parts.derivative_of = &of1;
  cube_parts.derivative_wrt = &wrt2;
  return &cube_parts;
}
static PLI_INT32 cube_calltf(p_cb_data d) {
  vpiHandle call = vpi_handle(vpiSysTfCall, NULL), out = vpi_handle_by_index(call, 1), x = vpi_handle_by_index(call, 2);
  double xv = real_of(x);
  (void)d;
  put_real(out, pow(xv + 1, 3) - 1);
  put_real(vpi_handle_multi(vpiDerivative, out, x), 3 * pow(xv + 1, 2));
  return 0;
}

static PLI_INT32 capture(p_cb_data d);
static void arm(double at) {
  static s_vpi_time t;
  s_cb_data cb = {0};
  t.type = vpiScaledRealTime;
  t.real = at;
  cb.reason = acbAbsTime;
  cb.cb_rtn = capture;
  cb.time = &t;
  CHECK(vpi_register_cb(&cb) != NULL);
}
static PLI_INT32 capture(p_cb_data d) {
  double t = vpi_get_analog_time();
  (void)d;
  held = real_of(hold_x);   /* the argument as the last call read it */
  if (holds < 8) captured[holds++] = held;
  printf("capture at t=%g: %g\n", t, held);
  if (t + period <= 3e-3 + 1e-12) arm(t + period);
  return 0;
}
static PLI_INT32 hold_compiletf(p_cb_data d) {
  vpiHandle call = vpi_handle(vpiSysTfCall, NULL);
  (void)d;
  ++compiles;
  hold_x = vpi_handle_by_index(call, 1);
  hold_period = vpi_handle_by_index(call, 2);
  return 0;
}
static PLI_INT32 hold_calltf(p_cb_data d) {
  (void)d;
  put_real(vpi_handle(vpiSysTfCall, NULL), held);
  return 0;
}

static double quantity(const char* inst, int tag) {
  vpiHandle m = vpi_handle_by_name((PLI_BYTE8*)inst, NULL), it, br;
  s_vpi_analog_value v;
  if (!m) return -999;
  it = vpi_iterate(vpiBranch, m);
  br = it ? vpi_scan(it) : NULL;
  if (it) vpi_free_object(it);
  if (!br) return -998;
  v.format = vpiRealVal;
  vpi_get_analog_value(vpi_handle(tag, br), &v);
  return v.real.real;
}
static PLI_INT32 on_point(p_cb_data d) {
  double t = vpi_get_analog_time();
  (void)d;
  printf("t=%g V(ld)=%g I(ld)=%g\n", t, quantity("top.ld", vpiPotential), quantity("top.ld", vpiFlow));
  return 0;
}
static PLI_INT32 on_final(p_cb_data d) {
  vpiHandle top = vpi_handle_by_name("top", NULL), it, b;
  int branches = 0;
  (void)d;
  it = vpi_iterate(vpiBranch, top);
  while ((b = vpi_scan(it)) != NULL) {
    s_vpi_analog_value v;
    vpiHandle p = vpi_handle(vpiPosNode, b);
    ++branches;
    v.format = vpiRealVal;
    vpi_get_analog_value(vpi_handle(vpiPotential, b), &v);
    printf("branch %s", vpi_get_str(vpiName, b));
    printf(" from %s: V=%.9g\n", vpi_get_str(vpiName, p), v.real.real);
  }
  CHECK(branches == 5);
  CHECK(compiles == 1 && holds == 4 && captured[2] == 2.0);
  it = vpi_iterate(vpiModule, top);
  while ((b = vpi_scan(it)) != NULL) {
    printf("instance %s", vpi_get_str(vpiFullName, b));   /* one vpi_get_str buffer: one call per printf */
    printf(" of %s\n", vpi_get_str(vpiDefName, b));
  }
  done("analog_systf");
  return 0;
}
static PLI_INT32 on_compiled(p_cb_data d) {
  s_cb_data cb = {0};
  (void)d;
  CHECK(compiles == 1);
  period = real_of(hold_period);   /* a constant argument reads before any call */
  NO_ERROR();
  CHECK(period == 1e-3);
  arm(0.0);
  cb.reason = acbFinalStep;
  cb.cb_rtn = on_final;
  CHECK(vpi_register_cb(&cb) != NULL);
  cb.reason = acbAcceptedPoint;
  cb.cb_rtn = on_point;
  CHECK(vpi_register_cb(&cb) != NULL);
  return 0;
}
static void startup(void) {
  static s_vpi_analog_systf_data sq = {vpiAnalogSysFunc, vpiRealFunc, "$sq", sq_calltf, NULL, NULL, sq_derivtf, NULL};
  static s_vpi_analog_systf_data cube = {vpiAnalogSysTask, 0, "$cube", cube_calltf, NULL, NULL, cube_derivtf, NULL};
  static s_vpi_analog_systf_data hold = {vpiAnalogSysFunc, vpiRealFunc, "$hold", hold_calltf, hold_compiletf, NULL, NULL, NULL};
  s_cb_data cb = {0};
  CHECK(vpi_register_analog_systf(&sq) != NULL);
  CHECK(vpi_register_analog_systf(&cube) != NULL);
  CHECK(vpi_register_analog_systf(&hold) != NULL);
  cb.reason = cbEndOfCompile;
  cb.cb_rtn = on_compiled;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
