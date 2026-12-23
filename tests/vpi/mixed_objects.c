/* The application of tests/vpi/mixed_objects.vams. */
#include "check.h"
#include <math.h>
static int is(const char *got, const char *want) { return got && !strcmp(got, want); }
static vpiHandle by(const char *n) { return vpi_handle_by_name((PLI_BYTE8 *)n, NULL); }
static int has(PLI_INT32 type, vpiHandle ref, const char *name) {
  vpiHandle it = vpi_iterate(type, ref), h;
  int n = 0;
  while (it && (h = vpi_scan(it))) n += is(vpi_get_str(vpiName, h), name);
  return n;
}
static double real(vpiHandle h) {
  s_vpi_value v = {vpiRealVal};
  v.value.real = -99;
  if (h) vpi_get_value(h, &v);
  return v.value.real;
}
static int changes;
static double changed_to;
static PLI_INT32 change(p_cb_data d) {   /* an analog variable waits for changes like any other */
  ++changes;
  changed_to = d->value->value.real;
  return 0;
}
static PLI_INT32 ended(p_cb_data d) {
  vpiHandle top = by("top"), b = by("top.ba"), h;
  s_vpi_analog_value av;
  (void)d;
  CHECK(has(vpiVariables, top, "level") == 1 && has(vpiVariables, top, "seen") == 1 && has(vpiVariables, top, "n") == 1);
  CHECK(has(vpiReg, top, "q") == 1 && has(vpiParameter, top, "g") == 1);
  CHECK(has(vpiNode, top, "a") == 1 && has(vpiBranch, top, "ba") == 1 && has(vpiNet, top, "a") == 1);
  CHECK(real(by("top.level")) == 1.5 && real(by("top.g")) == 2.0 && real(by("top.n")) == 5);
  CHECK(fabs(real(by("top.seen")) - 6) < 1e-9);
  av.format = vpiRealVal;
  vpi_get_analog_value(vpi_handle(vpiPotential, b), &av);
  CHECK(fabs(av.real.real - 3) < 1e-9);
  CHECK(changes == 1 && fabs(changed_to - 6) < 1e-9);
  h = by("top.a");
  CHECK(is(vpi_get_str(vpiName, vpi_handle(vpiDiscipline, h)), "electrical") && vpi_get(vpiDomain, h) == vpiContinuous);
  CHECK(vpi_get(vpiDomain, by("top.level")) == vpiDiscrete && vpi_get(vpiDomain, by("top.seen")) == vpiContinuous);
  NO_ERROR();
  CHECK(is(vpi_get_str(vpiFullName, vpi_handle(vpiModule, b)), "top"));
  done("mixed_objects");
  return 0;
}
static PLI_INT32 compiled(p_cb_data d) {
  s_cb_data cb = {0};
  static s_vpi_time t = {vpiSuppressTime};
  static s_vpi_value v = {vpiRealVal};
  (void)d;
  cb.reason = cbValueChange;
  cb.cb_rtn = change;
  cb.obj = by("top.seen");
  cb.time = &t;
  cb.value = &v;
  CHECK(vpi_register_cb(&cb) != NULL);
  cb.obj = NULL;
  cb.reason = acbFinalStep;
  cb.cb_rtn = ended;
  CHECK(vpi_register_cb(&cb) != NULL);
  return 0;
}
static void startup(void) {
  s_cb_data cb = {0};
  cb.reason = cbEndOfCompile;
  cb.cb_rtn = compiled;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
