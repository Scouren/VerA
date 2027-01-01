/* A library of system tasks, as one that writes wave files is: the design calls none of them, and it registers no callback. */
#include "vpi_user.h"

static PLI_INT32 call(PLI_BYTE8* data) {
  (void)data;
  vpi_printf((PLI_BYTE8*)"BAD: nobody calls this\n");
  return 0;
}

static void startup(void) {
  s_vpi_systf_data task = {vpiSysTask, 0, (PLI_BYTE8*)"$waves_on", call, 0, 0, 0};
  s_vpi_systf_data function = {vpiSysFunc, vpiIntFunc, (PLI_BYTE8*)"$waves_written", call, 0, 0, 0};
  vpi_register_systf(&task);
  vpi_register_systf(&function);
  vpi_printf((PLI_BYTE8*)"loaded\n");
}

void (*vlog_startup_routines[])(void) = {startup, 0};
