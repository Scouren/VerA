#include "check.h"

static int begun, finished_resets;

static vpiHandle arg(void) { return vpi_scan(vpi_iterate(vpiArgument, vpi_handle(vpiSysTfCall, NULL))); }
static PLI_INT32 tell(PLI_BYTE8 *u) {
  s_vpi_value v = {vpiStringVal};
  (void)u;
  vpi_get_value(arg(), &v);
  vpi_printf("%s says so\n", v.value.str);
  return 0;
}
static PLI_INT32 again(PLI_BYTE8 *u) {
  s_vpi_value v = {vpiIntVal};
  (void)u;
  vpi_get_value(arg(), &v);
  CHECK(vpi_control(vpiReset, 1, v.value.integer, 0) == 1);
  return 0;
}
static PLI_INT32 setscope(PLI_BYTE8 *u) {
  (void)u;
  CHECK(vpi_control(vpiSetInteractiveScope, arg(), 1) == 1);
  return 0;
}
static PLI_INT32 reason(p_cb_data d) {
  if (d->reason == cbStartOfReset) begun++;
  if (d->reason == cbEndOfReset) finished_resets++;
  if (d->reason == cbEndOfSimulation) {
    CHECK(begun == 2 && finished_resets == 2);
    done("reset_task");
  }
  return 0;
}
static void startup(void) {
  static PLI_INT32 (*const rtn[])(PLI_BYTE8 *) = {tell, again, setscope};
  static const char *const names[] = {"$tell", "$again", "$setscope"};
  static const PLI_INT32 reasons[] = {cbStartOfReset, cbEndOfReset, cbEndOfSimulation};
  int i;
  for (i = 0; i < 3; ++i) {
    s_vpi_systf_data t;
    s_cb_data cb;
    memset(&t, 0, sizeof t);
    t.type = vpiSysTask;
    t.tfname = (PLI_BYTE8 *)names[i];
    t.calltf = rtn[i];
    vpi_register_systf(&t);
    memset(&cb, 0, sizeof cb);
    cb.reason = reasons[i];
    cb.cb_rtn = reason;
    vpi_register_cb(&cb);
  }
}
void (*vlog_startup_routines[])(void) = {startup, 0};
