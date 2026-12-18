/* The banner of tests/vpi/external_lib.va's run:
 *! library   external_lib.va
 *! instances 2
 *! external  tran 1m 1u 0
 *! external  tran 2m 1u 0
 */
#include "check.h"

static int counts[8], handed;

static PLI_INT32 slot(p_cb_data u) {
  vpiHandle call = vpi_handle(vpiSysTfCall, NULL), it = vpi_iterate(vpiModule, NULL), top = it ? vpi_scan(it) : NULL;
  int *s = (int *)vpi_get_userdata(call);
  (void)u;
  if (it && top) vpi_free_object(it);
  if (!s) {
    CHECK(handed < 8);
    s = &counts[handed++];
    CHECK(vpi_put_userdata(call, s) == 1);
  }
  ++*s;
  printf("t=%g top=%s slot=%d n=%d\n", vpi_get_analog_time(), top ? vpi_get_str(vpiName, top) : "?", (int)(s - counts) + 1, *s);
  return 0;
}
static PLI_INT32 ended(p_cb_data d) {
  (void)d;
  CHECK(handed == 4);
  done("external_lib");
  return 0;
}
static void startup(void) {
  static s_vpi_analog_systf_data f;
  s_cb_data cb;
  f.type = vpiAnalogSysFunc;
  f.sysfunctype = vpiRealFunc;
  f.tfname = "$slot";
  f.calltf = slot;
  vpi_register_analog_systf(&f);
  memset(&cb, 0, sizeof cb);
  cb.reason = cbEndOfSimulation;
  cb.cb_rtn = ended;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
