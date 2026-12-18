/* The banner of tests/vpi/mixed.vams's run:
 *! analysis tran 0 1m 0.1m
 *! print    none
 */
#include "check.h"

static int rejected, accepted;
static PLI_INT32 convergence(p_cb_data d) {
  double t = vpi_get_analog_time();
  (void)d;
  if (!rejected && t > 0.55e-3) {   /* past the crossing: reject it once */
    rejected = 1;
    CHECK(vpi_sim_control(vpiRejectTransientStep, vpi_get_analog_delta()) == 1);
  }
  return 0;
}
static PLI_INT32 point(p_cb_data d) {
  (void)d;
  accepted++;
  return 0;
}
static PLI_INT32 ended(p_cb_data d) {
  vpiHandle n = vpi_handle_by_name("mixed.n", NULL), a = vpi_handle_by_name("mixed.a", NULL), va = potential_of("mixed");
  s_vpi_value v = {vpiIntVal};
  s_vpi_analog_value av;
  (void)d;
  CHECK(n && vpi_get(vpiType, n) == vpiIntegerVar);
  vpi_get_value(n, &v);
  CHECK(v.value.integer == 1);   /* one crossing, though its first solution was rejected */
  CHECK(a && vpi_get(vpiType, a) == vpiNet);
  av.format = vpiRealVal;
  vpi_get_analog_value(va, &av);
  NO_ERROR();
  CHECK(av.real.real > 0.99 && av.real.real < 1.01);
  CHECK(!vpi_compare_objects(n, a));
  CHECK(rejected == 1 && accepted >= 10);
  done("mixed");
  return 0;
}
static PLI_INT32 compiled(p_cb_data d) {
  s_cb_data cb;
  (void)d;
  memset(&cb, 0, sizeof cb);
  cb.reason = acbConvergenceTest;
  cb.cb_rtn = convergence;
  CHECK(vpi_register_cb(&cb) != NULL);
  cb.reason = acbAcceptedPoint;
  cb.cb_rtn = point;
  CHECK(vpi_register_cb(&cb) != NULL);
  return 0;
}
static void startup(void) {
  s_cb_data cb;
  memset(&cb, 0, sizeof cb);
  cb.reason = cbEndOfCompile;
  cb.cb_rtn = compiled;
  vpi_register_cb(&cb);
  cb.reason = cbEndOfSimulation;
  cb.cb_rtn = ended;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
