/* A VPI application: the system task $hello, which prints the value of its argument. */
#include "vpi_user.h"

static PLI_INT32 hello(PLI_BYTE8* data) {
  (void)data;
  vpiHandle call = vpi_handle(vpiSysTfCall, 0), arguments = vpi_iterate(vpiArgument, call);
  s_vpi_value value = {vpiIntVal};
  vpi_get_value(vpi_scan(arguments), &value);
  vpi_free_object(arguments);
  vpi_printf("hello, %d\n", value.value.integer);
  return 0;
}
static void startup(void) {
  s_vpi_systf_data task = {vpiSysTask, 0, "$hello", hello, 0, 0, 0};
  vpi_register_systf(&task);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
