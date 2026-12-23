/* A variable of type string (Verilog-AMS 3.3) through the VPI. */
#include "check.h"

static int changes;
static PLI_INT32 changed(p_cb_data d) {
  s_vpi_value v = {vpiStringVal};
  vpi_get_value(d->obj, &v);
  printf("change %d: %s\n", ++changes, v.value.str);
  return 0;
}
static PLI_INT32 late(p_cb_data d) {
  vpiHandle s = vpi_handle_by_name("strings.s", NULL), e = vpi_handle_by_index(vpi_handle_by_name("strings.a", NULL), 1);
  s_vpi_value v = {vpiObjTypeVal};
  (void)d;
  vpi_get_value(s, &v);
  CHECK(v.format == vpiStringVal && !strcmp(v.value.str, "three"));
  CHECK(vpi_get(vpiSize, s) == 40);
  v.format = vpiStringVal;
  vpi_get_value(e, &v);
  CHECK(!strcmp(v.value.str, "elem"));
  v.format = vpiIntVal;
  vpi_get_value(s, &v);   /* a string is no number */
  ERROR();
  vpi_put_value(s, &v, NULL, vpiNoDelay);
  ERROR();
  v.format = vpiStringVal;
  v.value.str = (PLI_BYTE8 *)"put";
  vpi_put_value(s, &v, NULL, vpiNoDelay);
  NO_ERROR();
  done("strings");
  return 0;
}
static PLI_INT32 start(p_cb_data d) {
  static s_vpi_time t = {vpiSimTime, 0, 3, 0}, now = {vpiSimTime, 0, 0, 0};
  static s_vpi_value v = {vpiStringVal};
  s_cb_data cb = {cbValueChange, changed, NULL, &now, &v, 0, NULL};
  s_cb_data at = {cbAfterDelay, late, NULL, &t, NULL, 0, NULL};
  (void)d;
  cb.obj = vpi_handle_by_name("strings.s", NULL);
  CHECK(cb.obj && vpi_get(vpiType, cb.obj) == vpiStringVar);
  vpi_register_cb(&cb);
  NO_ERROR();
  vpi_register_cb(&at);
  NO_ERROR();
  return 0;
}
static void setup(void) {
  s_cb_data cb = {cbStartOfSimulation, start, NULL, NULL, NULL, 0, NULL};
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {setup, 0};
