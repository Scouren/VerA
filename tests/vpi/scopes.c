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
static int named(vpiHandle h, const char* name) { return h && strcmp(vpi_get_str(vpiName, h), name) == 0; }
static double value(vpiHandle h) {
  s_vpi_value v = {vpiRealVal};
  vpi_get_value(h, &v);
  return v.value.real;
}
static int near(double a, double b) { return fabs(a - b) < 1e-9; }

static void structure(void) {
  vpiHandle top = by("top"), s1 = by("top.stage[1]"), all = by("top.stage"), h[16];
  int n, k;
  CHECK(scan(vpi_iterate(vpiInternalScope, top), h, 16) == 5);   /* stage[0..2], extra, main */
  CHECK(full(h[0], "top.stage[0]") && vpi_get(vpiType, h[0]) == vpiGenScope);
  CHECK(full(h[4], "top.main") && vpi_get(vpiType, h[4]) == vpiNamedBegin);
  CHECK(scan(vpi_iterate(vpiGenScope, top), h, 16) == 4 && named(h[3], "extra"));
  CHECK(scan(vpi_iterate(vpiNamedBegin, top), h, 16) == 1);
  CHECK(scan(vpi_iterate(vpiInternalScope, h[0]), h, 16) == 1 && full(h[0], "top.main.inner"));
  CHECK(scan(vpi_iterate(vpiGenScopeArray, top), h, 16) == 1 && full(h[0], "top.stage") && vpi_get(vpiSize, h[0]) == 3);
  CHECK(vpi_compare_objects(all, h[0]) && vpi_compare_objects(vpi_handle(vpiGenScopeArray, s1), all));
  CHECK(scan(vpi_iterate(vpiGenScope, all), h, 16) == 3 && vpi_compare_objects(h[1], s1));
  CHECK(vpi_compare_objects(vpi_handle_by_index(all, 1), s1));
  CHECK(vpi_get(vpiArray, s1) == 1 && vpi_get(vpiArray, by("top.extra")) == 0);
  CHECK(value(vpi_handle(vpiIndex, s1)) == 1);
  CHECK(vpi_compare_objects(vpi_handle(vpiScope, s1), top) && vpi_compare_objects(vpi_handle(vpiModule, s1), top));
  NO_ERROR();
  /* what a scope declares */
  CHECK(scan(vpi_iterate(vpiNet, top), h, 16) == 3);
  CHECK(scan(vpi_iterate(vpiNet, s1), h, 16) == 1 && full(h[0], "top.stage[1].mid") && named(h[0], "mid"));
  CHECK(vpi_compare_objects(vpi_handle(vpiScope, h[0]), s1) && vpi_compare_objects(vpi_handle(vpiModule, h[0]), top));
  CHECK(scan(vpi_iterate(vpiVariables, top), h, 16) == 0);
  CHECK(scan(vpi_iterate(vpiVariables, s1), h, 16) == 1 && full(h[0], "top.stage[1].level") && vpi_compare_objects(vpi_handle(vpiScope, h[0]), s1));
  CHECK(scan(vpi_iterate(vpiVariables, by("top.main")), h, 16) == 1 && full(h[0], "top.main.total"));
  CHECK(scan(vpi_iterate(vpiVariables, by("top.main.inner")), h, 16) == 1 && full(h[0], "top.main.inner.total"));
  CHECK(scan(vpi_iterate(vpiVariables, by("top.stage[2].l.load")), h, 16) == 1 && named(h[0], "g"));
  CHECK(scan(vpi_iterate(vpiBranch, s1), h, 16) == 1 && full(h[0], "top.stage[1].store"));
  CHECK(scan(vpi_iterate(vpiProcess, s1), h, 16) == 1 && scan(vpi_iterate(vpiProcess, top), h, 16) == 1);
  CHECK(scan(vpi_iterate(vpiModule, top), h, 16) == 3 && scan(vpi_iterate(vpiModule, s1), h, 16) == 1 && full(h[0], "top.stage[1].l"));
  CHECK(vpi_compare_objects(vpi_handle(vpiScope, h[0]), s1) && vpi_compare_objects(vpi_handle(vpiModule, h[0]), top));
  NO_ERROR();
  /* the statement of the process is the named block, and that iterates its statements */
  scan(vpi_iterate(vpiProcess, top), h, 16);
  CHECK(vpi_compare_objects(vpi_handle(vpiStmt, h[0]), by("top.main")));
  n = scan(vpi_iterate(vpiStmt, by("top.main")), h, 16);
  CHECK(n == 3 && vpi_get(vpiType, h[0]) == vpiAssignment && vpi_compare_objects(h[1], by("top.main.inner")) && vpi_get(vpiType, h[2]) == vpiContrib);
  CHECK(vpi_compare_objects(vpi_handle(vpiScope, h[0]), by("top.main")));
  CHECK(full(vpi_handle(vpiLhs, h[0]), "top.main.total"));
  scan(vpi_iterate(vpiStmt, by("top.main.inner")), h, 16);
  CHECK(full(vpi_handle(vpiLhs, h[0]), "top.main.inner.total"));
  for (k = 0; k < 1; ++k) NO_ERROR();
}
static PLI_INT32 point(p_cb_data d) {
  static const char* const from[] = {"top.main", "top.stage[0]", "top.stage[1]", "top.stage[2]"};
  static const double amps[] = {-12e-3, 2e-3, 4e-3, 6e-3};
  vpiHandle in, h[8];
  s_vpi_analog_value v = {vpiRealVal};
  char name[32];
  int k, n;
  (void)d;
  structure();
  /* the unnamed branch (in, gnd) is one of the module: four contributions from four scopes */
  n = scan(vpi_iterate(vpiBranch, by("top")), h, 8);
  for (in = NULL, k = 0; k < n; ++k)
    if (named(vpi_handle(vpiPosNode, h[k]), "in")) in = h[k];
  CHECK(in != NULL && scan(vpi_iterate(vpiContrib, in), h, 8) == 4);
  for (k = 0; k < 4; ++k) CHECK(full(vpi_handle(vpiScope, h[k]), from[k]) && near(value(h[k]), amps[k]));
  vpi_get_analog_value(vpi_handle(vpiPotential, in), &v);
  CHECK(near(v.real.real, 2.0));
  vpi_get_analog_value(vpi_handle(vpiFlow, in), &v);
  CHECK(near(v.real.real, 0.0));
  for (k = 0; k < 3; ++k) {
    sprintf(name, "top.stage[%d]", k);
    CHECK(near(value(vpi_handle_by_name("level", by(name))), 0.5 * (k + 1)));
    vpi_get_analog_value(vpi_handle(vpiPotential, vpi_handle_by_name("store", by(name))), &v);
    CHECK(near(v.real.real, 0.5 * (k + 1)));
    CHECK(scan(vpi_iterate(vpiContrib, vpi_handle_by_name("store", by(name))), h, 8) == 1 && full(vpi_handle(vpiScope, h[0]), name));
    CHECK(near(value(h[0]), 0.5 * (k + 1)));
    CHECK(near(value(vpi_handle_by_name("l.load.g", by(name))), 0.01 / (k + 1)));
  }
  CHECK(near(value(by("top.main.total")), 2.0) && value(by("top.main.inner.total")) == 7);
  NO_ERROR();
  done("scopes");
  return 0;
}
static PLI_INT32 compiled(p_cb_data d) {
  s_cb_data cb = {0};
  (void)d;
  cb.reason = acbAcceptedPoint;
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
