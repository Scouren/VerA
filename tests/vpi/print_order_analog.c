/* The application of tests/vpi/print_order_analog.va: a line at each call of $say. */
#include <stddef.h>
#include "vpi_user.h"

static PLI_INT32 say_calltf(p_cb_data d) {
  (void)d;
  vpi_printf("vpi_printf\n");
  return 0;
}
static void setup(void) {
  s_vpi_analog_systf_data t = {vpiAnalogSysTask, 0, "$say", say_calltf, NULL, NULL, NULL, NULL};
  vpi_register_analog_systf(&t);
}
void (*vlog_startup_routines[])(void) = {setup, 0};
