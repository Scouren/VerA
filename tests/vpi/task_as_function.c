#include "check.h"
static PLI_INT32 never(p_cb_data d) {
  (void)d;
  printf("the refused design reached time 0\n");
  return 0;
}
static void startup(void) {
  static s_vpi_systf_data t = {vpiSysTask, 0, (PLI_BYTE8 *)"$random", NULL, NULL, NULL, NULL};
  s_cb_data s = {0};
  CHECK(vpi_register_systf(&t) != NULL);
  s.reason = cbStartOfSimulation;
  s.cb_rtn = never;
  CHECK(vpi_register_cb(&s) != NULL);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
