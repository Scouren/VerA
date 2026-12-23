#include <math.h>

#include "check.h"

static int scan(vpiHandle it, vpiHandle* out, int max) {
  int n = 0;
  vpiHandle h;
  while (it && (h = vpi_scan(it)) != NULL) {
    if (n < max) out[n] = h;
    ++n;
  }
  return n;
}
static vpiHandle by(const char* name) { return vpi_handle_by_name((PLI_BYTE8*)name, NULL); }
static int full(vpiHandle h, const char* name) { return h && strcmp(vpi_get_str(vpiFullName, h), name) == 0; }

static PLI_INT32 point(p_cb_data d) {
  vpiHandle top = by("top"), ch = by("top.ch[1]"), h[8], out;
  s_vpi_analog_value v = {vpiRealVal};
  s_vpi_value x = {vpiRealVal};
  (void)d;
  CHECK(scan(vpi_iterate(vpiGenScope, top), h, 8) == 3 && vpi_compare_objects(h[1], ch));
  CHECK(scan(vpi_iterate(vpiGenScopeArray, top), h, 8) == 1 && full(h[0], "top.ch") && !vpi_get(vpiArray, by("top.once")));   /* a conditional block is no array */
  CHECK(scan(vpi_iterate(vpiInternalScope, ch), h, 8) == 2 && full(h[0], "top.ch[1].drive") && full(h[1], "top.ch[1].drain"));
  CHECK(scan(vpi_iterate(vpiNamedBegin, ch), h, 8) == 2);
  CHECK(vpi_get(vpiType, h[1]) == vpiNamedBegin && vpi_compare_objects(vpi_handle(vpiScope, h[1]), ch) && vpi_compare_objects(vpi_handle(vpiModule, h[1]), top));
  CHECK(scan(vpi_iterate(vpiBranch, ch), h, 8) == 1 && full(h[0], "top.ch[1].out") && vpi_compare_objects(vpi_handle(vpiScope, h[0]), ch));
  out = vpi_handle_by_name("out", ch);
  CHECK(vpi_compare_objects(out, h[0]));
  CHECK(scan(vpi_iterate(vpiContrib, out), h, 8) == 1 && full(vpi_handle(vpiScope, h[0]), "top.ch[1].drain"));
  vpi_get_analog_value(vpi_handle(vpiPotential, out), &v);
  CHECK(v.real.real == 3.0);
  CHECK(scan(vpi_iterate(vpiVariables, vpi_handle_by_name("drain", ch)), h, 8) == 1 && full(h[0], "top.ch[1].drain.want"));
  vpi_get_value(h[0], &x);
  CHECK(x.value.real == 3.0);
  CHECK(scan(vpi_iterate(vpiReg, ch), h, 8) == 1 && full(h[0], "top.ch[1].on"));
  NO_ERROR();
  done("mixed_scopes");
  return 0;
}
static PLI_INT32 compiled(p_cb_data d) {
  s_cb_data cb = {0};
  (void)d;
  cb.reason = acbFinalStep;
  cb.cb_rtn = point;
  vpi_register_cb(&cb);
  return 0;
}
static void startup(void) {
  s_cb_data cb = {0};
  cb.reason = cbEndOfCompile;
  cb.cb_rtn = compiled;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
