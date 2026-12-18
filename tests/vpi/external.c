/* The banner of tests/vpi/external.va's run:
 *! external tran 2m 1u 0
 *! external ac 2m 1u 1k
 *! external op 0 0 0
 */
#include "check.h"

static PLI_INT32 probe(p_cb_data u) {
  vpiHandle call = vpi_handle(vpiSysTfCall, NULL), a = vpi_handle_by_name("external.a", NULL);
  s_vpi_analog_value v;
  s_vpi_error_info e;
  s_vpi_value arg = {vpiRealVal};
  (void)u;
  vpi_get_value(vpi_handle_by_index(call, 2), &arg);
  v.format = vpiRealVal;
  vpi_get_analog_value(a, &v);
  CHECK(vpi_chk_error(&e) == vpiError && !strcmp(e.code, "NOSOLUTION"));
  printf("t=%g dt=%g f=%g arg=%g\n", vpi_get_analog_time(), vpi_get_analog_delta(), vpi_get_analog_freq(), arg.value.real);
  return 0;
}
static PLI_INT32 ended(p_cb_data d) {
  (void)d;
  done("external");
  return 0;
}
static void startup(void) {
  static s_vpi_analog_systf_data f;
  s_cb_data cb;
  f.type = vpiAnalogSysFunc;
  f.sysfunctype = vpiRealFunc;
  f.tfname = "$probe";
  f.calltf = probe;
  vpi_register_analog_systf(&f);
  memset(&cb, 0, sizeof cb);
  cb.reason = cbEndOfSimulation;
  cb.cb_rtn = ended;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
