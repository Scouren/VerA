/* The application of tests/vpi/reject_state.va:
 *! design   reject_state.va
 *! analysis tran 0 3.5 0.5
 *! print    none
 */
#include "check.h"

static int rejected;
static PLI_INT32 on_converge(p_cb_data d) {
  double t = vpi_get_analog_time();
  (void)d;
  if ((t > 1.2 && rejected == 0) || (t >= 2.0 && rejected == 1)) {   /* the table's first call; the timer's second event */
    ++rejected;
    printf("reject t=%g\n", t);
    return 1;
  }
  return 0;
}
static PLI_INT32 on_end(p_cb_data d) {
  (void)d;
  CHECK(rejected == 2);
  done("reject_state");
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
  FILE *f = fopen("reject_state.dat", "w");
  int k;
  for (k = 1; k <= 5; k++) fprintf(f, "%d\n", 10 * k);
  fclose(f);
  cb.reason = cbEndOfCompile;
  cb.cb_rtn = on_compiled;
  vpi_register_cb(&cb);
  cb.reason = cbEndOfSimulation;
  cb.cb_rtn = on_end;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
