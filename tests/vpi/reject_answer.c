/* The digital half has been at a time: an application that refuses the next solution there gets it again, for the analog half cannot go
 * back before what the other one has done (acbConvergenceTest, Verilog-AMS 12.31.3).
 *! design   reject_answer.vams
 *! analysis tran 0 3n 1n
 *! print    none
 */
#include "check.h"

static double last = -1.0;
static int rejected;
static PLI_INT32 on_converge(p_cb_data d) {
  double t = vpi_get_analog_time();
  int again = t > 0.0 && t == last; /* the second solution of this time */
  (void)d;
  last = t;
  if (!again || rejected) return 0;
  ++rejected;
  printf("reject t=%g\n", t);
  return 1;
}
static PLI_INT32 on_end(p_cb_data d) {
  (void)d;
  CHECK(rejected == 1);
  done("reject_answer");
  return 0;
}
static PLI_INT32 on_compiled(p_cb_data d) {
  s_cb_data cb = {0};
  (void)d;
  cb.reason = acbConvergenceTest;
  cb.cb_rtn = on_converge;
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
