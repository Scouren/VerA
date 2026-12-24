/* The application of tests/vpi/print_order.v: its lines and the
 * design's go to one standard output, in the order of the calls. */
#include "check.h"

static PLI_INT32 say_calltf(PLI_BYTE8* data) {
  (void)data;
  vpi_printf("vpi_printf\n");
  vpi_mcd_printf(1, "vpi_mcd_printf\n");
  return 0;
}
static void setup(void) {
  s_vpi_systf_data t = {vpiSysTask, 0, "$say", say_calltf, NULL, NULL, NULL};
  vpi_register_systf(&t);
}
void (*vlog_startup_routines[])(void) = {setup, 0};
