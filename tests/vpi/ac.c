/* The banner of tests/vpi/ac.va's run:
 *! design   ac.va
 *! analysis op
 *! analysis ac 1000 2000 2
 *! print    none
 */
#include "check.h"

static int dc, ac;
static PLI_INT32 on_point(p_cb_data d) {
  s_vpi_analog_value v;
  vpiHandle it = vpi_iterate(vpiBranchObj, vpi_handle_by_name("rc", NULL));   /* 11.6.6: the branch (a) */
  vpiHandle a = vpi_handle(vpiPotential, vpi_scan(it));
  double f = vpi_get_analog_freq();
  (void)d;
  vpi_free_object(it);
  v.format = vpiRealVal;
  vpi_get_analog_value(a, &v);
  printf("f=%g re=%.12g im=%.12g\n", f, v.real.real, v.imaginary.real);
  if (f == 0.0) {
    ++dc;
    CHECK(v.real.real == 0.0 && v.imaginary.real == 0.0);
  } else {
    ++ac;
    if (f == 1000.0) CHECK(v.real.real > 499.999999 && v.real.real < 500.000001 && v.imaginary.real < -499.999999 && v.imaginary.real > -500.000001);
  }
  return 0;
}
static PLI_INT32 on_end(p_cb_data d) {
  (void)d;
  CHECK(dc == 2 && ac == 2);
  done("ac");
  return 0;
}
static PLI_INT32 on_compiled(p_cb_data d) {
  s_cb_data cb = {0};
  (void)d;
  cb.reason = acbAcceptedPoint;
  cb.cb_rtn = on_point;
  CHECK(vpi_register_cb(&cb) != NULL);
  cb.reason = cbEndOfSimulation;
  cb.cb_rtn = on_end;
  CHECK(vpi_register_cb(&cb) != NULL);
  return 0;
}
static void startup(void) {
  s_cb_data cb = {0};
  cb.reason = cbEndOfCompile;
  cb.cb_rtn = on_compiled;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
