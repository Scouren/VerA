#include "check.h"

static void delays(const char *net, double rise, double fall, double decay) {
  vpiHandle h = vpi_handle_by_name((PLI_BYTE8 *)net, NULL), it, e;
  s_vpi_time t[3];
  s_vpi_delay d = {t, 3, vpiScaledRealTime, 0, 0, 0};
  int n = 0;
  memset(t, 0, sizeof t);
  vpi_get_delays(h, &d);
  NO_ERROR();
  CHECK(t[0].real == rise && t[1].real == fall && t[2].real == decay);
  it = vpi_iterate(vpiOperand, vpi_handle(vpiDelay, h));
  while (it && (e = vpi_scan(it))) ++n;
  CHECK(n == (rise > 0 ? 3 : 1));
}
static PLI_INT32 start(p_cb_data d) {
  (void)d;
  delays("top.kept", 0, 0, 50);
  delays("top.own", 3, 4, 60);
  done("trireg_delays");
  return 0;
}
static void startup(void) {
  s_cb_data d;
  memset(&d, 0, sizeof d);
  d.reason = cbStartOfSimulation;
  d.cb_rtn = start;
  vpi_register_cb(&d);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
